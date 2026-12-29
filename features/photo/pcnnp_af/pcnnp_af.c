#include "pcnnp_af.h"
#include "z52_ui_kit.h"

/*
 * PCNNP AF Core Coordinator:
 *   - State initialization, periodic tick & hot-eject guard
 *   - Pinned SD / QSD2 file reader & single-pass streaming into staging pool
 *   - Zero-SNOR dual-copy SD config merge/flush & boot/warm-wakeup async restore
 *   - Background scan_task dispatcher
 */

#define PCNNP_CACHE_LINE   64u
#define PCNNP_SOURCE_SD    0u
#define PCNNP_SOURCE_QSD2  1u

/* -------------------------------------------------------------------------
 * Feature state and shared metadata helpers.
 * ------------------------------------------------------------------------- */

uint32_t z52_pcnnp_effective_xm6_mode(uint32_t mode) {
    return (mode == Z52_PCNNP_MODE_HIGH_SENS || mode == Z52_PCNNP_MODE_STRICT)
        ? mode : Z52_PCNNP_MODE_STOCK;
}

void z52_pcnnp_clear_slot_meta(z52_pcnnp_ram_t *ram, uint32_t slot) {
    if (!ram || slot >= FW_PCNNP_SLOT_COUNT) return;
    __atomic_store_n(&ram->slot_vol[slot], 0ULL, __ATOMIC_RELEASE);
    z52_mem_zero(ram->slot_name[slot], sizeof(ram->slot_name[slot]));
}

void z52_pcnnp_publish_slot_meta(
    z52_pcnnp_ram_t *ram, uint32_t slot, char drive, uint32_t mount_gen, const char *disp_name) {
    if (!ram || slot >= FW_PCNNP_SLOT_COUNT) return;
    if (disp_name && disp_name[0] != '\0') {
        z52_ui_format_name(disp_name, ram->slot_name[slot], Z52_PCNNP_SLOT_NAME_CAP, 20u, 1);
    }
    __atomic_store_n(&ram->slot_vol[slot], z52_pcnnp_pack_vol(drive, mount_gen), __ATOMIC_RELEASE);
}

static const z52_pcnnp_cfg_io_t *pcnnp_cfg_io_ptr(void) {
#ifdef Z52_PCNNP_HOST_SIM
    return z52_pcnnp_host_cfg_io();
#else
    return NULL;
#endif
}

static int pcnnp_read_cid(char drive, uint8_t out_cid[Z52_FILE_REF_CID_LEN]) {
#ifdef Z52_PCNNP_HOST_SIM
    return z52_pcnnp_host_read_cid(drive, out_cid);
#else
    return z52_browse_read_cid(NULL, drive, out_cid);
#endif
}

static uint32_t pcnnp_cstr_len(const char *s) {
    uint32_t n = 0u;
    if (!s) return 0u;
    while (s[n] != '\0') ++n;
    return n;
}

void z52_pcnnp_init_if_needed(volatile z52_pcnnp_af_state_t *st) {
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) == Z52_PCNNP_MAGIC &&
        st->version == Z52_PCNNP_VERSION) {
        return;
    }
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_mem_zero_vol(st, sizeof(*st));
    z52_mem_zero(ram->selected_rel_path, sizeof(ram->selected_rel_path));
    z52_mem_zero(ram->selected_short_rel, sizeof(ram->selected_short_rel));
    z52_mem_zero(ram->selected_name, sizeof(ram->selected_name));
    z52_mem_zero(ram->slot_vol, sizeof(ram->slot_vol));
    z52_mem_zero(ram->slot_name, sizeof(ram->slot_name));
    ram->rollback_slot_mask = 0u;
    z52_mem_zero(ram->short_label_buf, sizeof(ram->short_label_buf));
    ram->saved_mask = 0u;
    ram->pending_clear_mask = 0u;
    ram->persist_lost_mask = 0u;
    ram->cfg_flush_gen = 0u;
    ram->cfg_bound_gen = 0u;
    ram->user_mode_edit = 0u;
    ram->synced_mode_gen = 0u;
    ram->user_auto_edit = 0u;
    ram->synced_auto_gen = 0u;
    ram->cfg_loaded = 0u;
    ram->cfg_dirty = 0u;
    ram->auto_load_en = 1u;
    ram->boot_restore_state = Z52_PCNNP_RESTORE_IDLE;
    ram->boot_restore_tries = 0u;
    ram->boot_ready_ticks = 0u;
    ram->boot_restore_backoff = 0u;
    ram->cfg_retry_backoff = 0u;
    ram->cfg_bound_drive = '\0';
    z52_mem_zero(ram->restore_slot_err, sizeof(ram->restore_slot_err));
    st->version = Z52_PCNNP_VERSION;
    st->mode = Z52_PCNNP_MODE_STOCK;
    st->applied_mode = Z52_PCNNP_MODE_STOCK;
    st->ipu.last_fail_offset = UINT32_MAX;
    __atomic_store_n(&st->magic, Z52_PCNNP_MAGIC, __ATOMIC_RELEASE);
}

uint32_t z52_pcnnp_selected_mode(volatile z52_pcnnp_af_state_t *st) {
    const uint32_t mode = st->mode;
    return (z52_feature_enabled(Z52_FEAT_PCNNP_AF) && mode <= Z52_PCNNP_MODE_SD_STOCK)
        ? mode : Z52_PCNNP_MODE_STOCK;
}

/* -------------------------------------------------------------------------
 * Pinned SD / QSD2 file reader.
 * ------------------------------------------------------------------------- */

typedef struct pcnnp_source {
    char path[Z52_FILE_REF_FULL_MAX];
    uint32_t request;
    char drive;
    uint8_t is_probe;
    uint32_t kind;
    uint32_t generation;
    uint32_t size;
    uint64_t payload_va;
    uint32_t q_index;
    uint32_t q_generation;
    uint32_t offset;
    int32_t fd;
} pcnnp_source_t;

static uint32_t pcnnp_path_eq_ci(const volatile char *a, const char *b, uint32_t limit) {
    for (uint32_t i = 0u; i < limit; ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca == '/') ca = '\\';
        if (cb == '/') cb = '\\';
        ca = pcnnp_ascii_upper(ca);
        cb = pcnnp_ascii_upper(cb);
        if (ca != cb) return 0u;
        if (ca == '\0') return 1u;
    }
    return 0u;
}

static uint32_t pcnnp_qsd2_path_eq(const volatile char *vfs_rel, const char *target_rel) {
    uint32_t off = 0u;
    if (vfs_rel[0] != '\0' && vfs_rel[1] == ':') off = 2u;
    while (off < Z52_QEMU_VFS_PATH_MAX && (vfs_rel[off] == '\\' || vfs_rel[off] == '/')) {
        off++;
    }
    if (off >= Z52_QEMU_VFS_PATH_MAX) return 0u;
    return pcnnp_path_eq_ci(vfs_rel + off, target_rel, Z52_QEMU_VFS_PATH_MAX - off);
}

uint32_t z52_pcnnp_build_model_path(
    char *out, uint32_t cap, char drive, const char *rel_path) {
    if (!out || !rel_path || rel_path[0] == '\0' || cap < 15u) return 0u;
    const char drv = z52_browse_norm_drive(drive);
    if (drv == '\0') return 0u;

    char norm_rel[Z52_FILE_REF_PATH_MAX];
    if (!z52_path_validate_rel(rel_path, norm_rel, (uint32_t)sizeof(norm_rel)) ||
        norm_rel[0] == '\0') {
        return 0u;
    }
    char full_rel[Z52_FILE_REF_PATH_MAX];
    if (!z52_path_join_bounded(Z52_PCNNP_ROOT_DIR, norm_rel, full_rel, (uint32_t)sizeof(full_rel))) {
        return 0u;
    }
    uint32_t rlen = 0u;
    while (full_rel[rlen] != '\0') rlen++;
    if (rlen + 4u > cap) return 0u;
    out[0] = drv;
    out[1] = ':';
    out[2] = '\\';
    for (uint32_t i = 0u; i <= rlen; ++i) {
        out[3u + i] = full_rel[i];
    }
    return 1u;
}

uint32_t z52_pcnnp_scan_error(uint32_t request) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    if (z52_cam_is_recording()) return Z52_PCNNP_ERR_RECORDING;
    if (__atomic_load_n(&st->sd_request, __ATOMIC_ACQUIRE) != request) {
        return Z52_PCNNP_ERR_CANCELLED;
    }
    if (__atomic_load_n(&ram->boot_restore_state, __ATOMIC_ACQUIRE) != Z52_PCNNP_RESTORE_RUNNING &&
        ram->selected_rel_path[0] == '\0') {
        return Z52_PCNNP_ERR_CANCELLED;
    }
    return Z52_PCNNP_ERR_OK;
}

static uint32_t pcnnp_source_current(const pcnnp_source_t *source) {
    if (source->is_probe) {
        if (z52_cam_is_recording()) return 0u;
    } else if (z52_pcnnp_scan_error(source->request)) {
        return 0u;
    }
    if ((source->generation & 1u) == 0u ||
        z52_fs_mount_gen(source->drive) != source->generation) return 0u;
    if (source->kind == PCNNP_SOURCE_SD) return 1u;

    if (source->payload_va == 0ULL || source->payload_va > UINT64_MAX - source->size ||
        !z52_mem_to_pa((uintptr_t)source->payload_va, source->size)) return 0u;

    volatile z52_qemu_vfs_t *vfs = z52_qemu_vfs();
    if (!vfs || vfs->magic != Z52_QEMU_VFS_MAGIC ||
        vfs->generation != source->q_generation ||
        source->q_index >= Z52_QEMU_VFS_MAX_FILES || source->q_index >= vfs->count) return 0u;

    volatile const z52_qemu_vfs_entry_t *e = &vfs->entries[source->q_index];
    return ((e->flags & Z52_QEMU_VFS_FLAG_VALID) != 0u &&
            (e->flags & Z52_QEMU_VFS_FLAG_DISABLED) == 0u &&
            e->payload_va == source->payload_va &&
            e->payload_size == source->size &&
            pcnnp_qsd2_path_eq(e->rel_path, source->path + 3u) != 0u) ? 1u : 0u;
}

static uint32_t pcnnp_pick_qsd2(pcnnp_source_t *source, const char *rel) {
    const uint32_t generation = z52_fs_mount_gen('Q');
    if ((generation & 1u) == 0u) return 0u;
    volatile z52_qemu_vfs_t *vfs = z52_qemu_vfs();
    if (!vfs || vfs->magic != Z52_QEMU_VFS_MAGIC) return 0u;

    const uint32_t q_gen = vfs->generation;
    const uint32_t count = pcnnp_min_u32(vfs->count, Z52_QEMU_VFS_MAX_FILES);
    for (uint32_t i = 0u; i < count; ++i) {
        volatile const z52_qemu_vfs_entry_t *e = &vfs->entries[i];
        if ((e->flags & Z52_QEMU_VFS_FLAG_VALID) == 0u ||
            (e->flags & Z52_QEMU_VFS_FLAG_DISABLED) != 0u ||
            !pcnnp_qsd2_path_eq(e->rel_path, rel)) continue;
        source->kind = PCNNP_SOURCE_QSD2;
        source->drive = 'Q';
        source->generation = generation;
        source->q_generation = q_gen;
        source->q_index = i;
        source->payload_va = e->payload_va;
        source->size = e->payload_size;
        return 1u;
    }
    return 0u;
}

static int pcnnp_select_file_source(
    pcnnp_source_t *source,
    const char *rel_path,
    const char *short_rel_path,
    uint32_t request,
    char drive,
    uint32_t gen,
    uint8_t is_probe) {
    z52_mem_zero(source, sizeof(*source));
    source->request = request;
    source->drive = drive;
    source->is_probe = is_probe;
    source->generation = gen;
    source->fd = -1;
    if (!z52_pcnnp_build_model_path(source->path, (uint32_t)sizeof(source->path), drive, rel_path)) {
        return -1;
    }
    if ((is_probe ? z52_cam_is_recording() : (z52_pcnnp_scan_error(request) != 0u)) ||
        !(gen & 1u) || z52_fs_mount_gen(drive) != gen) return -1;
    if (drive == 'Q') {
        if (!pcnnp_pick_qsd2(source, source->path + 3u)) return 0;
        return (source->generation == gen && pcnnp_source_current(source)) ? 1 : -1;
    }
    int32_t rc = z52_fs_stat_size(source->path, &source->size);
    if (!pcnnp_source_current(source)) return -1;
    if (rc == Z52_FS_OK) return 1;
    if (rc == Z52_FS_ERR_STAT && short_rel_path && short_rel_path[0] != '\0' &&
        !pcnnp_path_eq_ci(short_rel_path, rel_path, Z52_PCNNP_REL_PATH_CAP)) {
        if (!z52_pcnnp_build_model_path(source->path, (uint32_t)sizeof(source->path), drive, short_rel_path)) {
            return -1;
        }
        if ((is_probe ? z52_cam_is_recording() : (z52_pcnnp_scan_error(request) != 0u)) ||
            z52_fs_mount_gen(drive) != gen) return -1;
        rc = z52_fs_stat_size(source->path, &source->size);
        if (!pcnnp_source_current(source)) return -1;
        if (rc == Z52_FS_OK) return 1;
    }
    return (rc == Z52_FS_ERR_STAT) ? 0 : -1;
}

static uint32_t pcnnp_source_open(pcnnp_source_t *source) {
    source->fd = -1;
    source->offset = 0u;
    if (!pcnnp_source_current(source)) return Z52_PCNNP_ERR_IO_FAIL;
    if (source->kind != PCNNP_SOURCE_SD) return Z52_PCNNP_ERR_OK;

    source->fd = fw_fs_open(source->path, Z52_FS_OPEN_READ, Z52_FS_ATTR_NONE);
    if (source->fd < 0) return Z52_PCNNP_ERR_IO_FAIL;
    if (!pcnnp_source_current(source)) {
        (void)fw_fs_close(source->fd);
        source->fd = -1;
        return Z52_PCNNP_ERR_IO_FAIL;
    }
    return Z52_PCNNP_ERR_OK;
}

static uint32_t pcnnp_source_close(pcnnp_source_t *source) {
    uint32_t valid = pcnnp_source_current(source);
    if (source->fd >= 0) {
        if (fw_fs_close(source->fd) != 0) valid = 0u;
        source->fd = -1;
    }
    if (!pcnnp_source_current(source)) valid = 0u;
    return valid ? Z52_PCNNP_ERR_OK : Z52_PCNNP_ERR_IO_FAIL;
}

static uint32_t pcnnp_read_exact(
    pcnnp_source_t *source, uint8_t *dst, uint32_t dst_cap, uint32_t len) {
    if (!source || !dst || len == 0u ||
        dst_cap == 0u || dst_cap > Z52_PCNNP_STREAM_CHUNK_BYTES ||
        (((uintptr_t)dst & 63u) != 0u) || ((dst_cap & 63u) != 0u) ||
        len > dst_cap || source->offset > source->size ||
        len > source->size - source->offset || !pcnnp_source_current(source)) {
        return Z52_PCNNP_ERR_IO_FAIL;
    }

    if (source->kind == PCNNP_SOURCE_SD) {
        const uint32_t cache_len = (len + 63u) & ~63u;
        uint32_t got = 0u;
        if (source->fd < 0) return Z52_PCNNP_ERR_IO_FAIL;

        z52_mem_dcache_clean_inv(dst, cache_len);
        z52_mem_dsb_sy();
        const int32_t rc = fw_fs_read(source->fd, dst, len, &got);
        z52_mem_dsb_sy();
        z52_mem_dcache_clean_inv(dst, cache_len);
        z52_mem_dsb_sy();

        if (rc != 0 || got != len) return Z52_PCNNP_ERR_IO_FAIL;
    } else {
        const volatile uint8_t *src =
            (const volatile uint8_t *)(uintptr_t)(source->payload_va + source->offset);
        z52_mem_copy_from_vol(dst, src, len);
    }

    if (!pcnnp_source_current(source)) return Z52_PCNNP_ERR_IO_FAIL;
    source->offset += len;
    return Z52_PCNNP_ERR_OK;
}

static uint32_t pcnnp_check_eof(pcnnp_source_t *source, uint8_t *bounce) {
    if (source->offset != source->size || !pcnnp_source_current(source)) {
        return Z52_PCNNP_ERR_IO_FAIL;
    }
    if (source->kind == PCNNP_SOURCE_SD) {
        uint32_t got = 0u;
        if (source->fd < 0 || !bounce || ((uintptr_t)bounce & 63u) != 0u) {
            return Z52_PCNNP_ERR_IO_FAIL;
        }
        z52_mem_dcache_clean_inv(bounce, PCNNP_CACHE_LINE);
        z52_mem_dsb_sy();
        const int32_t rc = fw_fs_read(source->fd, bounce, 1u, &got);
        z52_mem_dsb_sy();
        z52_mem_dcache_clean_inv(bounce, PCNNP_CACHE_LINE);
        z52_mem_dsb_sy();

        uint32_t size = 0u;
        if (rc != 0 || got != 0u || !pcnnp_source_current(source) ||
            z52_fs_stat_size(source->path, &size) != Z52_FS_OK || size != source->size) {
            return Z52_PCNNP_ERR_IO_FAIL;
        }
    }
    return pcnnp_source_current(source) ? Z52_PCNNP_ERR_OK : Z52_PCNNP_ERR_IO_FAIL;
}

/* -------------------------------------------------------------------------
 * Slot resolution, body verification & scan worker dispatch.
 * ------------------------------------------------------------------------- */

static uint32_t resolve_model_slot(
    const char *name, const uint8_t *header, uint32_t hdr_len, uint32_t file_size,
    uint32_t *out_slot, uint64_t *out_rom_va, z52_pcnnp_model_t *model) {
    uint32_t slot = 0u;
    uint32_t cap = 0u;
    if (z52_pcnnp_detect_z8m1_slot(header, hdr_len, &slot)) {
        const uint64_t addr = z52_pcnnp_rom_slot(slot, &cap);
        *out_slot = slot;
        if (!addr) return Z52_PCNNP_ERR_ROM_SLOT;
        *out_rom_va = addr;
        return z52_pcnnp_parse_model((const uint8_t *)(uintptr_t)addr, cap, slot, header, hdr_len, file_size, model);
    }

    const int fn_slot = z52_pcnnp_parse_filename_slot(name);
    if (fn_slot >= 0) {
        slot = (uint32_t)fn_slot;
        *out_slot = slot;
        const uint64_t addr = z52_pcnnp_rom_slot(slot, &cap);
        if (!addr) return Z52_PCNNP_ERR_ROM_SLOT;
        *out_rom_va = addr;
        return z52_pcnnp_parse_model((const uint8_t *)(uintptr_t)addr, cap, slot, header, hdr_len, file_size, model);
    }

    uint32_t first_rc = Z52_PCNNP_ERR_SHAPE_MISMATCH;
    *out_slot = 0u;
    for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
        const uint64_t addr = z52_pcnnp_rom_slot(s, &cap);
        if (!addr) continue;
        const uint32_t rc = z52_pcnnp_parse_model(
            (const uint8_t *)(uintptr_t)addr, cap, s, header, hdr_len, file_size, model);
        if (rc == Z52_PCNNP_ERR_OK) {
            *out_slot = s;
            *out_rom_va = addr;
            return Z52_PCNNP_ERR_OK;
        }
        if (s == 0u) first_rc = rc;
        if (rc == Z52_PCNNP_ERR_BAD_MAGIC || rc == Z52_PCNNP_ERR_BAD_VER || rc == Z52_PCNNP_ERR_BAD_CRC) {
            return rc;
        }
    }
    return first_rc;
}

/* Single-pass body stream: copy already-read header tail, align to 64 B, stream
 * 16 KiB chunks directly into staging pool, verify CRC32 / zero padding / EOF. */
static uint32_t stage_and_verify_body(
    pcnnp_source_t *src, const z52_pcnnp_model_t *m, uint32_t initial_n,
    uint8_t *staging, uint32_t staging_cap,
    uint32_t *out_staged_len, uint32_t *out_crc) {
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    const uint32_t hdr_skip = m->z8m1 ? Z52_PCNNP_Z8M1_HEADER_SIZE : m->end;
    const uint32_t tail_pad = m->z8m1 ? 0u : (m->total - (m->end + m->payload));
    if (hdr_skip > initial_n || m->payload == 0u ||
        m->payload > staging_cap ||
        ((m->payload + 63u) & ~63u) > staging_cap ||
        src->size != hdr_skip + m->payload + tail_pad) {
        return Z52_PCNNP_ERR_BAD_SIZE;
    }

    uint32_t crc = Z52_CRC32_INIT;
    uint32_t pos = 0u;
    uint32_t tail_seen = 0u;

    /* 1. Consume bytes already buffered in ram->header beyond hdr_skip. */
    const uint32_t avail_after_hdr = initial_n - hdr_skip;
    const uint32_t copy_pay = pcnnp_min_u32(avail_after_hdr, m->payload);
    if (copy_pay > 0u) {
        z52_mem_copy64(staging, ram->header + hdr_skip, copy_pay);
        crc = z52_crc32_update(crc, staging, copy_pay);
        pos = copy_pay;
    }
    if (avail_after_hdr > copy_pay) {
        const uint32_t extra = avail_after_hdr - copy_pay;
        if (extra > tail_pad) return Z52_PCNNP_ERR_BAD_SIZE;
        for (uint32_t i = 0u; i < extra; ++i) {
            if (ram->header[hdr_skip + copy_pay + i] != 0u) {
                return Z52_PCNNP_ERR_BAD_PADDING;
            }
        }
        tail_seen = extra;
    }

    /* 2. Bring staging offset to 64 B alignment via aligned bounce buffer. */
    if (pos < m->payload && (pos & 63u) != 0u) {
        const uint32_t align_need = pcnnp_min_u32(m->payload - pos, 64u - (pos & 63u));
        const uint32_t rc = pcnnp_read_exact(
            src, ram->chunk, (uint32_t)sizeof(ram->chunk), align_need);
        if (rc) {
            *out_staged_len = pos;
            return rc;
        }
        z52_mem_copy64(staging + pos, ram->chunk, align_need);
        crc = z52_crc32_update(crc, staging + pos, align_need);
        pos += align_need;
    }

    /* 3. Stream remaining payload directly into 64 B-aligned staging in 16 KiB chunks. */
    while (pos < m->payload) {
        const uint32_t take = pcnnp_min_u32(m->payload - pos, Z52_PCNNP_STREAM_CHUNK_BYTES);
        const uint32_t cap_here = pcnnp_min_u32(staging_cap - pos, Z52_PCNNP_STREAM_CHUNK_BYTES) & ~63u;
        const uint32_t rc = pcnnp_read_exact(src, staging + pos, cap_here, take);
        if (rc) {
            *out_staged_len = pos;
            return rc;
        }
        crc = z52_crc32_update(crc, staging + pos, take);
        pos += take;
        if (pos < m->payload) z52_rtos_sleep_ms(1u);
    }
    *out_staged_len = pos;

    /* 4. Verify any remaining raw PCNNP 16-byte alignment padding is zero. */
    if (tail_pad > tail_seen) {
        const uint32_t rem_pad = tail_pad - tail_seen;
        const uint32_t rc = pcnnp_read_exact(
            src, ram->chunk, (uint32_t)sizeof(ram->chunk), rem_pad);
        if (rc) return rc;
        for (uint32_t i = 0u; i < rem_pad; ++i) {
            if (ram->chunk[i] != 0u) return Z52_PCNNP_ERR_BAD_PADDING;
        }
    }

    const uint32_t final_crc = z52_crc32_final(crc);
    if (m->z8m1 && final_crc != m->expected_crc) return Z52_PCNNP_ERR_BAD_CRC;
    *out_crc = final_crc;
    return pcnnp_check_eof(src, ram->chunk);
}

static void clear_results(volatile z52_pcnnp_af_state_t *st) {
    st->sd_format_mask = st->sd_crc_mask = st->sd_reject_mask = st->sd_stock_mask = 0u;
    for (uint32_t i = 0u; i < FW_PCNNP_SLOT_COUNT; ++i) {
        st->sd_slot_bytes[i] = 0u;
        st->sd_slot_err[i] = 0u;
    }
}

static int32_t pcnnp_cfg_transact_locked(
    volatile z52_pcnnp_af_state_t *st, z52_pcnnp_ram_t *ram,
    int set_slot, const z52_pcnnp_cfg_slot_t *set_ent,
    uint32_t extra_clear_mask, int do_commit,
    int copy_out_slot, z52_pcnnp_cfg_slot_t *copy_out_ent,
    int staging_already_held);

static __attribute__((noinline)) void pcnnp_persist_verified_slot(
    volatile z52_pcnnp_af_state_t *st, z52_pcnnp_ram_t *ram,
    uint32_t slot, char drive, const z52_pcnnp_model_t *model,
    uint32_t file_size, uint32_t staged_crc,
    const char *rel_path, const char *short_rel, int staging_held) {
    const uint32_t bit = 1u << slot;
    if ((__atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE) & bit) == 0u) {
        st->sd_stock_mask |= bit;
        /* Stock-identical model cleared custom slot: remove from SD persistence too. */
        ram->restore_slot_err[slot] = Z52_PCNNP_RERR_NONE;
        __atomic_fetch_and(&ram->saved_mask, ~bit, __ATOMIC_ACQ_REL);
        __atomic_fetch_and(&ram->persist_lost_mask, ~bit, __ATOMIC_ACQ_REL);
        (void)pcnnp_cfg_transact_locked(st, ram, -1, NULL, bit, 1, -1, NULL, staging_held);
        return;
    }

    /* Manual load of a custom model while "Custom Models" was OFF automatically
     * re-enables the master switch so the loaded model stays enabled across reboots. */
    if (__atomic_load_n(&ram->auto_load_en, __ATOMIC_ACQUIRE) == 0u) {
        const uint32_t prev_edit = __atomic_load_n(&ram->user_auto_edit, __ATOMIC_ACQUIRE);
        uint32_t next_gen = (prev_edit >> 8u) + 1u;
        if ((next_gen & 0x00FFFFFFu) == 0u) next_gen = 1u;
        __atomic_store_n(&ram->user_auto_edit, (next_gen << 8u) | 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&ram->auto_load_en, 1u, __ATOMIC_RELEASE);
    }

    /* Persist verified custom slot metadata into dual-copy SD config via already-held staging pool. */
    const uint32_t rlen = pcnnp_cstr_len(rel_path);
    const uint32_t slen = pcnnp_cstr_len(short_rel);
    if (rlen > 0u && rlen < Z52_PCNNP_CFG_REL_MAX) {
        z52_pcnnp_cfg_slot_t ent;
        z52_mem_zero(&ent, sizeof(ent));
        ent.drive = (uint8_t)drive;
        ent.flags = model->z8m1 ? Z52_PCNNP_CFG_SLOT_F_Z8M1 : 0u;
        if (pcnnp_read_cid(drive, ent.cid)) {
            ent.flags |= Z52_PCNNP_CFG_SLOT_F_HAS_CID;
        }
        ent.expected_payload_crc32 = staged_crc;
        ent.expected_file_size = file_size;
        ent.expected_header_end = model->end;
        z52_ui_strlcpy(ent.rel_path, rel_path, Z52_PCNNP_CFG_REL_MAX);
        if (slen > 0u && slen < Z52_PCNNP_CFG_SHORT_MAX) {
            z52_ui_strlcpy(ent.short_rel, short_rel, Z52_PCNNP_CFG_SHORT_MAX);
        }
        ram->restore_slot_err[slot] = Z52_PCNNP_RERR_NONE;
        (void)pcnnp_cfg_transact_locked(st, ram, (int)slot, &ent, 0u, 1, -1, NULL, staging_held);
    } else {
        /* Path too long for persisted slot descriptor: clear stale record and latch UNSAVED. */
        ram->restore_slot_err[slot] = Z52_PCNNP_RERR_NONE;
        __atomic_fetch_and(&ram->saved_mask, ~bit, __ATOMIC_ACQ_REL);
        __atomic_fetch_or(&ram->persist_lost_mask, bit, __ATOMIC_ACQ_REL);
        st->persist_error = 1u;
        (void)pcnnp_cfg_transact_locked(st, ram, -1, NULL, bit, 1, -1, NULL, staging_held);
    }
}

static uint32_t verify_selected_file(volatile z52_pcnnp_af_state_t *st, uint32_t request) {
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    const char drive = (char)st->sd_drive;
    const uint32_t gen = st->sd_mount_gen;
    char rel_path[Z52_PCNNP_REL_PATH_CAP];
    char short_rel[Z52_PCNNP_REL_PATH_CAP];
    z52_ui_strlcpy(rel_path, ram->selected_rel_path, (uint32_t)sizeof(rel_path));
    z52_ui_strlcpy(short_rel, ram->selected_short_rel, (uint32_t)sizeof(short_rel));

    pcnnp_source_t src;
    int found = pcnnp_select_file_source(&src, rel_path, short_rel, request, drive, gen, 0u);
    uint32_t slot = 0u;
    const int fn_slot = z52_pcnnp_parse_filename_slot(rel_path);
    if (fn_slot >= 0) slot = (uint32_t)fn_slot;

    uint32_t rc = Z52_PCNNP_ERR_IO_FAIL;
    z52_pcnnp_model_t model;
    z52_mem_zero(&model, sizeof(model));
    uint32_t staged_len = 0u;
    uint32_t staged_crc = 0u;
    int staging_held = 0;
    uint8_t *staging = z52_staging_pool_ptr();
    const uint32_t staging_cap = z52_staging_pool_size();

    if (found > 0) {
        rc = pcnnp_source_open(&src);
        if (!rc) {
            if (src.size < Z52_PCNNP_Z8M1_HEADER_SIZE) {
                rc = Z52_PCNNP_ERR_BAD_SIZE;
            } else {
                const uint32_t n = pcnnp_min_u32(src.size, (uint32_t)sizeof(ram->header));
                rc = pcnnp_read_exact(&src, ram->header, (uint32_t)sizeof(ram->header), n);
                if (!rc) {
                    uint64_t rom_va = 0ULL;
                    rc = resolve_model_slot(rel_path, ram->header, n, src.size, &slot, &rom_va, &model);
                    if (!rc) {
                        if (model.payload > staging_cap || ((model.payload + 63u) & ~63u) > staging_cap) {
                            rc = Z52_PCNNP_ERR_BAD_SIZE;
                        } else if (!z52_staging_try_acquire(Z52_STAGE_OWNER_PCNNP)) {
                            rc = Z52_PCNNP_ERR_STAGING_BUSY;
                        } else {
                            staging_held = 1;
                            rc = stage_and_verify_body(
                                &src, &model, n, staging, staging_cap, &staged_len, &staged_crc);
                        }
                    }
                }
            }
            if (pcnnp_source_close(&src) && !rc) rc = Z52_PCNNP_ERR_IO_FAIL;
        }
    }

    uint32_t stop = z52_pcnnp_scan_error(request);
    if (!stop && (!(gen & 1u) || z52_fs_mount_gen(drive) != gen)) {
        stop = Z52_PCNNP_ERR_STALE_MOUNT;
    }
    if (stop) {
        if (staging_held) {
            if (staged_len > 0u) z52_mem_zero(staging, staged_len);
            z52_staging_release(Z52_STAGE_OWNER_PCNNP);
        }
        return stop;
    }

    st->sd_slot = slot;
    const uint32_t bit = 1u << slot;
    if (!rc && staging_held) {
        const z52_pcnnp_verified_model_t verified = {
            .drive = drive,
            .mount_gen = gen,
            .target_slot = slot,
            .is_z8m1 = model.z8m1,
            .header_end = model.end,
            .payload_bytes = model.payload,
            .payload_crc32 = staged_crc,
            .request = request,
            .staged_payload = staging,
            .disp_name = ram->selected_name,
        };
        rc = z52_pcnnp_npu_apply_verified(&verified);
    }

    if (staging_held && staged_len > 0u) {
        z52_mem_zero(staging, staged_len);
    }

    if (rc) {
        st->sd_reject_mask |= bit;
        st->sd_slot_err[slot] = (uint8_t)rc;
        st->last_error = rc;
    } else {
        st->sd_slot_bytes[slot] = model.total;
        st->sd_format_mask |= bit;
        if (model.z8m1) st->sd_crc_mask |= bit;
        pcnnp_persist_verified_slot(
            st, ram, slot, drive, &model, src.size, staged_crc, rel_path, short_rel, staging_held);
    }

    if (staging_held) {
        z52_staging_release(Z52_STAGE_OWNER_PCNNP);
    }
    return z52_pcnnp_scan_error(request);
}

/* ---- Zero-SNOR Dual-Copy SD Config Load/Merge/Flush & Boot Async Restore ---- */

static int pcnnp_has_retryable_cfg_edits(const z52_pcnnp_ram_t *ram) {
    const uint32_t um_gen = __atomic_load_n(&ram->user_mode_edit, __ATOMIC_ACQUIRE) >> 8u;
    const uint32_t ua_gen = __atomic_load_n(&ram->user_auto_edit, __ATOMIC_ACQUIRE) >> 8u;
    return (__atomic_load_n(&ram->pending_clear_mask, __ATOMIC_ACQUIRE) != 0u ||
            um_gen != ram->synced_mode_gen ||
            ua_gen != ram->synced_auto_gen) ? 1 : 0;
}

static int32_t pcnnp_cfg_transact_locked(
    volatile z52_pcnnp_af_state_t *st, z52_pcnnp_ram_t *ram,
    int set_slot, const z52_pcnnp_cfg_slot_t *set_ent,
    uint32_t extra_clear_mask, int do_commit,
    int copy_out_slot, z52_pcnnp_cfg_slot_t *copy_out_ent,
    int staging_already_held) {
    if (extra_clear_mask != 0u) {
        __atomic_fetch_or(&ram->pending_clear_mask, extra_clear_mask, __ATOMIC_RELEASE);
    }

    /* Hard gate: never touch SD config files while movie/N-RAW recording is active. */
    if (z52_cam_is_recording()) {
        if (do_commit) {
            if (set_slot >= 0 && set_slot < (int)FW_PCNNP_SLOT_COUNT && set_ent) {
                __atomic_fetch_or(&ram->persist_lost_mask, 1u << (uint32_t)set_slot, __ATOMIC_RELEASE);
            }
            st->persist_error = 1u;
            __atomic_store_n(&ram->cfg_dirty, pcnnp_has_retryable_cfg_edits(ram) ? 1u : 0u, __ATOMIC_RELEASE);
            __atomic_add_fetch(&ram->cfg_flush_gen, 1u, __ATOMIC_RELEASE);
        }
        return Z52_PCNNP_CFG_ERR_RECORDING;
    }

    const z52_pcnnp_cfg_io_t *cio = pcnnp_cfg_io_ptr();
    char drv = ram->cfg_bound_drive;
    uint32_t gen = ram->cfg_bound_gen;
    if (!drv || !(gen & 1u)) {
        if (!z52_pcnnp_cfg_resolve_volume(cio, &drv, &gen)) {
            if (do_commit) {
                if (set_slot >= 0 && set_slot < (int)FW_PCNNP_SLOT_COUNT && set_ent) {
                    __atomic_fetch_or(&ram->persist_lost_mask, 1u << (uint32_t)set_slot, __ATOMIC_RELEASE);
                }
                st->persist_error = 1u;
                __atomic_store_n(&ram->cfg_dirty, 0u, __ATOMIC_RELEASE);
                __atomic_add_fetch(&ram->cfg_flush_gen, 1u, __ATOMIC_RELEASE);
            }
            return Z52_PCNNP_CFG_ERR_STALE_MOUNT;
        }
    } else if ((cio && cio->mount_gen ? cio->mount_gen(cio->user, drv) : z52_fs_mount_gen(drv)) != gen) {
        if (do_commit) {
            if (set_slot >= 0 && set_slot < (int)FW_PCNNP_SLOT_COUNT && set_ent) {
                __atomic_fetch_or(&ram->persist_lost_mask, 1u << (uint32_t)set_slot, __ATOMIC_RELEASE);
            }
            st->persist_error = 1u;
            __atomic_store_n(&ram->cfg_dirty, 0u, __ATOMIC_RELEASE);
            __atomic_add_fetch(&ram->cfg_flush_gen, 1u, __ATOMIC_RELEASE);
        }
        return Z52_PCNNP_CFG_ERR_STALE_MOUNT;
    }

    uint8_t *staging = z52_staging_pool_ptr();
    const uint32_t staging_cap = z52_staging_pool_size();
    const uint32_t need = Z52_PCNNP_CFG_SCRATCH_BYTES + (uint32_t)sizeof(z52_pcnnp_cfg_session_t);
    if (!staging || staging_cap < need) {
        if (do_commit) {
            if (set_slot >= 0 && set_slot < (int)FW_PCNNP_SLOT_COUNT && set_ent) {
                __atomic_fetch_or(&ram->persist_lost_mask, 1u << (uint32_t)set_slot, __ATOMIC_RELEASE);
            }
            st->persist_error = 1u;
            __atomic_store_n(&ram->cfg_dirty, 0u, __ATOMIC_RELEASE);
            __atomic_add_fetch(&ram->cfg_flush_gen, 1u, __ATOMIC_RELEASE);
        }
        return Z52_PCNNP_CFG_ERR_IO;
    }
    if (!staging_already_held && !z52_staging_try_acquire(Z52_STAGE_OWNER_PCNNP)) {
        if (do_commit) {
            if (set_slot >= 0 && set_slot < (int)FW_PCNNP_SLOT_COUNT && set_ent) {
                __atomic_fetch_or(&ram->persist_lost_mask, 1u << (uint32_t)set_slot, __ATOMIC_RELEASE);
                st->persist_error = 1u;
            }
            ram->cfg_retry_backoff = 35u;
            __atomic_store_n(&ram->cfg_dirty, pcnnp_has_retryable_cfg_edits(ram) ? 1u : 0u, __ATOMIC_RELEASE);
            __atomic_add_fetch(&ram->cfg_flush_gen, 1u, __ATOMIC_RELEASE);
        }
        return Z52_PCNNP_CFG_ERR_RECORDING; /* Transient busy -> backoff retry */
    }

    z52_pcnnp_cfg_session_t *disk =
        (z52_pcnnp_cfg_session_t *)(void *)(staging + Z52_PCNNP_CFG_SCRATCH_BYTES);
    int32_t rc = z52_pcnnp_cfg_load(
        disk, drv, gen, cio, staging, Z52_PCNNP_CFG_SCRATCH_BYTES);
    if (rc == Z52_PCNNP_CFG_OK) {
        ram->cfg_bound_drive = disk->drive;
        ram->cfg_bound_gen = disk->bound_mount_gen;

        const int has_disk_vals = (disk->status == Z52_PCNNP_CFG_ST_OK ||
                                   disk->status == Z52_PCNNP_CFG_ST_SINGLE_COPY);
        if (has_disk_vals && !ram->cfg_loaded) {
            if ((__atomic_load_n(&ram->user_mode_edit, __ATOMIC_ACQUIRE) >> 8u) == 0u) {
                const uint32_t dmode = z52_pcnnp_effective_xm6_mode(disk->rec.sensitivity_mode);
                __atomic_store_n(&st->mode, dmode, __ATOMIC_SEQ_CST);
                const uint32_t raced_m = __atomic_load_n(&ram->user_mode_edit, __ATOMIC_SEQ_CST);
                if ((raced_m >> 8u) != 0u) {
                    __atomic_store_n(&st->mode, raced_m & 0xFFu, __ATOMIC_RELEASE);
                } else if (dmode != Z52_PCNNP_MODE_STOCK) {
                    z52_gate_arm_from_menu();
                }
            }
            if ((__atomic_load_n(&ram->user_auto_edit, __ATOMIC_ACQUIRE) >> 8u) == 0u) {
                const uint8_t dal = disk->rec.auto_load ? 1u : 0u;
                __atomic_store_n(&ram->auto_load_en, dal, __ATOMIC_SEQ_CST);
                const uint32_t raced_a = __atomic_load_n(&ram->user_auto_edit, __ATOMIC_SEQ_CST);
                if ((raced_a >> 8u) != 0u) {
                    __atomic_store_n(&ram->auto_load_en, (uint8_t)(raced_a & 1u), __ATOMIC_RELEASE);
                }
            }
        } else if (disk->status == Z52_PCNNP_CFG_ST_ALL_CORRUPT ||
                   disk->status == Z52_PCNNP_CFG_ST_UNSUPPORTED) {
            st->persist_error = 1u;
        }
        __atomic_store_n(&ram->cfg_loaded, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&st->persist_loaded, 1u, __ATOMIC_RELEASE);

        if (copy_out_slot >= 0 && copy_out_slot < (int)FW_PCNNP_SLOT_COUNT && copy_out_ent) {
            const uint32_t s = (uint32_t)copy_out_slot;
            if (has_disk_vals && (disk->rec.active_mask & (1u << s)) != 0u) {
                *copy_out_ent = disk->rec.slots[s];
            } else {
                z52_mem_zero(copy_out_ent, sizeof(*copy_out_ent));
            }
        }

        if (do_commit) {
            if (!disk->allow_overwrite) {
                st->persist_error = 1u;
                __atomic_store_n(&ram->cfg_dirty, 0u, __ATOMIC_RELEASE);
                rc = Z52_PCNNP_CFG_ERR_LOCKED;
            } else {
                __atomic_store_n(&ram->cfg_dirty, 0u, __ATOMIC_RELEASE);
                const uint32_t clr =
                    __atomic_exchange_n(&ram->pending_clear_mask, 0u, __ATOMIC_ACQ_REL);
                const uint32_t m_edit = __atomic_load_n(&ram->user_mode_edit, __ATOMIC_ACQUIRE);
                const uint32_t a_edit = __atomic_load_n(&ram->user_auto_edit, __ATOMIC_ACQUIRE);
                const uint32_t m_gen = m_edit >> 8u;
                const uint32_t a_gen = a_edit >> 8u;
                if (m_gen != ram->synced_mode_gen) {
                    disk->rec.sensitivity_mode = (uint8_t)z52_pcnnp_effective_xm6_mode(m_edit & 0xFFu);
                } else if (!has_disk_vals) {
                    disk->rec.sensitivity_mode = (uint8_t)z52_pcnnp_effective_xm6_mode(st->mode);
                }
                if (a_gen != ram->synced_auto_gen) {
                    disk->rec.auto_load = (a_edit & 1u) ? 1u : 0u;
                } else if (!has_disk_vals) {
                    disk->rec.auto_load = __atomic_load_n(&ram->auto_load_en, __ATOMIC_ACQUIRE) ? 1u : 0u;
                }
                for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
                    if ((clr & (1u << s)) != 0u) {
                        disk->rec.active_mask &= ~(1u << s);
                        z52_mem_zero(&disk->rec.slots[s], sizeof(disk->rec.slots[s]));
                    }
                }
                if (set_slot >= 0 && set_slot < (int)FW_PCNNP_SLOT_COUNT && set_ent) {
                    const uint32_t s = (uint32_t)set_slot;
                    disk->rec.slots[s] = *set_ent;
                    disk->rec.active_mask |= (1u << s);
                }
                rc = z52_pcnnp_cfg_commit(disk, cio, staging, Z52_PCNNP_CFG_SCRATCH_BYTES);
                if (rc == Z52_PCNNP_CFG_OK) {
                    ram->synced_mode_gen = m_gen;
                    ram->synced_auto_gen = a_gen;
                    if (set_slot >= 0 && set_slot < (int)FW_PCNNP_SLOT_COUNT && set_ent) {
                        __atomic_fetch_and(
                            &ram->persist_lost_mask, ~(1u << (uint32_t)set_slot), __ATOMIC_ACQ_REL);
                    }
                    if (__atomic_load_n(&ram->persist_lost_mask, __ATOMIC_ACQUIRE) == 0u) {
                        st->persist_error = 0u;
                    }
                    const uint32_t cur_clr =
                        __atomic_load_n(&ram->pending_clear_mask, __ATOMIC_ACQUIRE);
                    __atomic_store_n(&ram->saved_mask, disk->rec.active_mask & ~cur_clr, __ATOMIC_RELEASE);
                    if (pcnnp_has_retryable_cfg_edits(ram)) {
                        __atomic_store_n(&ram->cfg_dirty, 1u, __ATOMIC_RELEASE);
                    }
                } else if (rc == Z52_PCNNP_CFG_ERR_RECORDING) {
                    st->persist_error = 1u;
                    __atomic_fetch_or(&ram->pending_clear_mask, clr, __ATOMIC_RELEASE);
                    if (set_slot >= 0 && set_slot < (int)FW_PCNNP_SLOT_COUNT && set_ent) {
                        __atomic_fetch_or(
                            &ram->persist_lost_mask, 1u << (uint32_t)set_slot, __ATOMIC_RELEASE);
                    }
                    __atomic_store_n(
                        &ram->cfg_dirty, pcnnp_has_retryable_cfg_edits(ram) ? 1u : 0u, __ATOMIC_RELEASE);
                } else {
                    st->persist_error = 1u;
                    if (set_slot >= 0 && set_slot < (int)FW_PCNNP_SLOT_COUNT && set_ent) {
                        __atomic_fetch_or(
                            &ram->persist_lost_mask, 1u << (uint32_t)set_slot, __ATOMIC_RELEASE);
                    }
                    __atomic_store_n(&ram->cfg_dirty, 0u, __ATOMIC_RELEASE);
                }
            }
        } else {
            const uint32_t clr_now = __atomic_load_n(&ram->pending_clear_mask, __ATOMIC_ACQUIRE);
            const uint32_t mask = has_disk_vals ? (disk->rec.active_mask & ~clr_now) : 0u;
            __atomic_store_n(&ram->saved_mask, mask, __ATOMIC_RELEASE);
        }
    } else if (do_commit) {
        st->persist_error = 1u;
        if (set_slot >= 0 && set_slot < (int)FW_PCNNP_SLOT_COUNT && set_ent) {
            __atomic_fetch_or(&ram->persist_lost_mask, 1u << (uint32_t)set_slot, __ATOMIC_RELEASE);
        }
        if (rc == Z52_PCNNP_CFG_ERR_RECORDING) {
            __atomic_store_n(
                &ram->cfg_dirty, pcnnp_has_retryable_cfg_edits(ram) ? 1u : 0u, __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&ram->cfg_dirty, 0u, __ATOMIC_RELEASE);
        }
    }

    z52_mem_zero(staging, need);
    if (!staging_already_held) {
        z52_staging_release(Z52_STAGE_OWNER_PCNNP);
    }

    if (do_commit) {
        __atomic_add_fetch(&ram->cfg_flush_gen, 1u, __ATOMIC_RELEASE);
    }
    if (rc == Z52_PCNNP_CFG_OK && !do_commit) {
        const uint32_t eff = z52_pcnnp_effective_xm6_mode(z52_pcnnp_selected_mode(st));
        if (eff != st->applied_mode && !st->xm6_foreign) {
            (void)z52_pcnnp_apply_xm6_tables(st, eff);
        }
    }
    return rc;
}

static void pcnnp_cfg_flush_locked(
    volatile z52_pcnnp_af_state_t *st, z52_pcnnp_ram_t *ram) {
    (void)pcnnp_cfg_transact_locked(st, ram, -1, NULL, 0u, 1, -1, NULL, 0);
}

static int pcnnp_cid_equal(const uint8_t a[Z52_FILE_REF_CID_LEN], const uint8_t b[Z52_FILE_REF_CID_LEN]) {
    for (uint32_t i = 0u; i < Z52_FILE_REF_CID_LEN; ++i) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

static uint8_t pcnnp_restore_one_slot_from_cfg(
    volatile z52_pcnnp_af_state_t *st, z52_pcnnp_ram_t *ram,
    uint32_t slot, char drv, const z52_pcnnp_cfg_slot_t *ent, uint32_t gen,
    uint32_t start_req, int *out_transient) {
    (void)st;
    *out_transient = 0;
    pcnnp_source_t src;
    if (pcnnp_select_file_source(
            &src, ent->rel_path, ent->short_rel, start_req, drv, gen, 0u) <= 0) {
        if (z52_pcnnp_scan_error(start_req) != Z52_PCNNP_ERR_OK) {
            *out_transient = 1;
            return Z52_PCNNP_RERR_NONE;
        }
        return Z52_PCNNP_RERR_NOT_FOUND;
    }
    if (pcnnp_source_open(&src) != Z52_PCNNP_ERR_OK) {
        if (z52_pcnnp_scan_error(start_req) != Z52_PCNNP_ERR_OK) {
            *out_transient = 1;
            return Z52_PCNNP_RERR_NONE;
        }
        return Z52_PCNNP_RERR_NOT_FOUND;
    }

    uint8_t rerr = Z52_PCNNP_RERR_INVALID;
    z52_pcnnp_model_t model;
    z52_mem_zero(&model, sizeof(model));
    uint32_t resolved_slot = 0u;
    uint64_t rom_va = 0ULL;
    uint32_t staged_len = 0u;
    uint32_t staged_crc = 0u;
    int staging_held = 0;
    uint8_t *staging = z52_staging_pool_ptr();
    const uint32_t staging_cap = z52_staging_pool_size();

    if (src.size != ent->expected_file_size) {
        rerr = Z52_PCNNP_RERR_MODIFIED;
    } else {
        const uint32_t n = pcnnp_min_u32(src.size, (uint32_t)sizeof(ram->header));
        const uint32_t rd_rc = pcnnp_read_exact(&src, ram->header, (uint32_t)sizeof(ram->header), n);
        if (rd_rc != Z52_PCNNP_ERR_OK) {
            if (z52_pcnnp_scan_error(start_req) != Z52_PCNNP_ERR_OK) {
                *out_transient = 1;
                rerr = Z52_PCNNP_RERR_NONE;
            }
        } else if (resolve_model_slot(
                       ent->rel_path, ram->header, n, src.size, &resolved_slot, &rom_va, &model) ==
                   Z52_PCNNP_ERR_OK) {
            const uint32_t exp_z8m1 = ((ent->flags & Z52_PCNNP_CFG_SLOT_F_Z8M1) != 0u) ? 1u : 0u;
            if (resolved_slot != slot || model.end != ent->expected_header_end ||
                model.z8m1 != exp_z8m1) {
                rerr = Z52_PCNNP_RERR_MODIFIED;
            } else if (model.payload > staging_cap || ((model.payload + 63u) & ~63u) > staging_cap) {
                rerr = Z52_PCNNP_RERR_INVALID;
            } else if (!z52_staging_try_acquire(Z52_STAGE_OWNER_PCNNP)) {
                *out_transient = 1;
                rerr = Z52_PCNNP_RERR_NONE;
            } else {
                staging_held = 1;
                const uint32_t src_rc = stage_and_verify_body(
                    &src, &model, n, staging, staging_cap, &staged_len, &staged_crc);
                if (src_rc != Z52_PCNNP_ERR_OK &&
                    (src_rc == Z52_PCNNP_ERR_CANCELLED ||
                     src_rc == Z52_PCNNP_ERR_RECORDING ||
                     z52_pcnnp_scan_error(start_req) != Z52_PCNNP_ERR_OK)) {
                    *out_transient = 1;
                    rerr = Z52_PCNNP_RERR_NONE;
                } else if (src_rc != Z52_PCNNP_ERR_OK) {
                    rerr = Z52_PCNNP_RERR_INVALID;
                } else if (staged_crc != ent->expected_payload_crc32) {
                    rerr = Z52_PCNNP_RERR_MODIFIED;
                } else {
                    rerr = Z52_PCNNP_RERR_NONE;
                }
            }
        }
    }
    (void)pcnnp_source_close(&src);

    if (staging_held && rerr == Z52_PCNNP_RERR_NONE && !(*out_transient)) {
        const char *bn = pcnnp_basename(ent->rel_path);
        const z52_pcnnp_verified_model_t verified = {
            .drive = drv,
            .mount_gen = gen,
            .target_slot = slot,
            .is_z8m1 = model.z8m1,
            .header_end = model.end,
            .payload_bytes = model.payload,
            .payload_crc32 = staged_crc,
            .request = start_req,
            .staged_payload = staging,
            .disp_name = bn,
        };
        const uint32_t apply_rc = z52_pcnnp_npu_apply_verified(&verified);
        if (apply_rc == Z52_PCNNP_ERR_OK) {
            rerr = Z52_PCNNP_RERR_NONE;
        } else if (apply_rc == Z52_PCNNP_ERR_IPU_BUSY ||
                   apply_rc == Z52_PCNNP_ERR_RECORDING ||
                   apply_rc == Z52_PCNNP_ERR_CANCELLED) {
            *out_transient = 1;
            rerr = Z52_PCNNP_RERR_NONE;
        } else {
            rerr = Z52_PCNNP_RERR_INVALID;
        }
    }

    if (staging_held) {
        if (staged_len > 0u) z52_mem_zero(staging, staged_len);
        z52_staging_release(Z52_STAGE_OWNER_PCNNP);
    }
    return rerr;
}

static void pcnnp_run_boot_restore_locked(
    volatile z52_pcnnp_af_state_t *st, z52_pcnnp_ram_t *ram) {
    ram->boot_restore_backoff = 0u;
    if (z52_cam_is_recording()) {
        return;
    }
    __atomic_store_n(&ram->boot_restore_state, Z52_PCNNP_RESTORE_RUNNING, __ATOMIC_RELEASE);

    if (!__atomic_load_n(&ram->cfg_loaded, __ATOMIC_ACQUIRE)) {
        const int32_t lrc = pcnnp_cfg_transact_locked(st, ram, -1, NULL, 0u, 0, -1, NULL, 0);
        if (lrc != Z52_PCNNP_CFG_OK) {
            if (lrc == Z52_PCNNP_CFG_ERR_RECORDING &&
                (z52_cam_is_recording() ||
                 ram->boot_restore_tries + 1u < Z52_PCNNP_RESTORE_MAX_TRIES)) {
                if (!z52_cam_is_recording()) ram->boot_restore_tries++;
                ram->boot_restore_backoff = 35u;
                __atomic_store_n(&ram->boot_restore_state, Z52_PCNNP_RESTORE_PENDING, __ATOMIC_RELEASE);
            } else {
                __atomic_store_n(&ram->boot_restore_state, Z52_PCNNP_RESTORE_DONE, __ATOMIC_RELEASE);
            }
            return;
        }
    }

    const uint32_t smask = __atomic_load_n(&ram->saved_mask, __ATOMIC_ACQUIRE);
    if (!__atomic_load_n(&ram->auto_load_en, __ATOMIC_ACQUIRE) || smask == 0u) {
        __atomic_store_n(&ram->boot_restore_state, Z52_PCNNP_RESTORE_DONE, __ATOMIC_RELEASE);
        return;
    }

    const uint32_t start_req = __atomic_load_n(&st->sd_request, __ATOMIC_ACQUIRE);
    int need_retry = 0;
    int paused_by_rec = 0;
    int cancelled = 0;

    for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
        if (!__atomic_load_n(&ram->auto_load_en, __ATOMIC_ACQUIRE)) {
            cancelled = 1;
            break;
        }
        const uint32_t bit = 1u << s;
        if ((smask & bit) == 0u) continue;
        if ((__atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE) & bit) != 0u) {
            ram->restore_slot_err[s] = Z52_PCNNP_RERR_NONE;
            continue;
        }
        if (__atomic_load_n(&st->sd_request, __ATOMIC_ACQUIRE) != start_req) {
            cancelled = 1;
            break;
        }
        if (z52_cam_is_recording()) {
            need_retry = 1;
            paused_by_rec = 1;
            break;
        }
        if (__atomic_load_n(&st->ipu.fault_isolated, __ATOMIC_ACQUIRE) != 0u) {
            break;
        }

        /* Read only this single 200 B slot descriptor transiently via staging pool. */
        z52_pcnnp_cfg_slot_t ent;
        z52_mem_zero(&ent, sizeof(ent));
        const int32_t erc = pcnnp_cfg_transact_locked(st, ram, -1, NULL, 0u, 0, (int)s, &ent, 0);
        if (erc == Z52_PCNNP_CFG_ERR_RECORDING) {
            need_retry = 1;
            if (z52_cam_is_recording()) paused_by_rec = 1;
            break;
        }
        if (erc != Z52_PCNNP_CFG_OK || ent.drive == 0u || ent.rel_path[0] == '\0') {
            continue;
        }

        const char drv = z52_browse_norm_drive((char)ent.drive);
        const uint32_t gen = drv ? z52_fs_mount_gen(drv) : 0u;
        if (!drv || (gen & 1u) == 0u) {
            if (drv == 'B' && !z52_fs_slot_init_done(1u) &&
                ram->boot_restore_tries + 1u < Z52_PCNNP_RESTORE_MAX_TRIES) {
                need_retry = 1;
                continue;
            }
            ram->restore_slot_err[s] = Z52_PCNNP_RERR_NO_CARD;
            continue;
        }
        if ((ent.flags & Z52_PCNNP_CFG_SLOT_F_HAS_CID) != 0u) {
            uint8_t cur_cid[Z52_FILE_REF_CID_LEN];
            if (!pcnnp_read_cid(drv, cur_cid) || !pcnnp_cid_equal(cur_cid, ent.cid)) {
                ram->restore_slot_err[s] = Z52_PCNNP_RERR_CID_MISMATCH;
                continue;
            }
        }

        int transient = 0;
        const uint8_t rerr = pcnnp_restore_one_slot_from_cfg(
            st, ram, s, drv, &ent, gen, start_req, &transient);
        if (transient) {
            need_retry = 1;
            if (z52_cam_is_recording()) {
                paused_by_rec = 1;
                break;
            }
            if (__atomic_load_n(&st->sd_request, __ATOMIC_ACQUIRE) != start_req) {
                cancelled = 1;
                break;
            }
        } else {
            ram->restore_slot_err[s] = rerr;
        }
    }

    if (need_retry && !cancelled &&
        (paused_by_rec || ram->boot_restore_tries + 1u < Z52_PCNNP_RESTORE_MAX_TRIES)) {
        if (!paused_by_rec) ram->boot_restore_tries++;
        ram->boot_restore_backoff = 35u;
        __atomic_store_n(&ram->boot_restore_state, Z52_PCNNP_RESTORE_PENDING, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&ram->boot_restore_state, Z52_PCNNP_RESTORE_DONE, __ATOMIC_RELEASE);
    }
}

static void pcnnp_clear_rollback_pending_if_empty(
    volatile z52_pcnnp_af_state_t *st, z52_pcnnp_ram_t *ram) {
    /* Store-load barrier sequence prevents lost wakeup vs concurrent fetch_or(mask) + store(pending=1). */
    __atomic_store_n(&st->ipu.rollback_pending, 0u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&ram->rollback_slot_mask, __ATOMIC_SEQ_CST) != 0u) {
        __atomic_store_n(&st->ipu.rollback_pending, 1u, __ATOMIC_RELEASE);
    }
}

/* Only the background task may consume a published request, run ROM rollback, or sync SD config. */
void z52_pcnnp_scan_pending(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();

    uint32_t queued = Z52_PCNNP_QUEUED;
    if (__atomic_compare_exchange_n(&st->sd_busy, &queued, Z52_PCNNP_RUNNING,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        const uint32_t request = st->sd_queued_request;
        if (ram->selected_rel_path[0] == '\0' &&
            (__atomic_load_n(&ram->rollback_slot_mask, __ATOMIC_ACQUIRE) != 0u ||
             __atomic_load_n(&st->ipu.rollback_pending, __ATOMIC_ACQUIRE) != 0u)) {
            uint32_t mask = __atomic_exchange_n(&ram->rollback_slot_mask, 0u, __ATOMIC_ACQ_REL);
            if (mask == 0u) mask = Z52_PCNNP_ALL_SLOTS_MASK;
            const uint32_t rc = z52_pcnnp_npu_restore_slots(mask);
            if (rc == Z52_PCNNP_ERR_OK) {
                pcnnp_clear_rollback_pending_if_empty(st, ram);
                st->last_error = st->ipu.rollback_reason;
                st->ipu.rollback_reason = Z52_PCNNP_ERR_OK;
                if (st->sd_slot < FW_PCNNP_SLOT_COUNT && (mask & (1u << st->sd_slot)) != 0u) {
                    z52_mem_zero(ram->selected_name, sizeof(ram->selected_name));
                    st->sd_finished = 0u;
                }
            } else {
                __atomic_fetch_or(&ram->rollback_slot_mask, mask, __ATOMIC_RELEASE);
                __atomic_store_n(&st->ipu.rollback_pending, 1u, __ATOMIC_RELEASE);
                st->last_error = rc;
            }
        } else {
            uint32_t rc = verify_selected_file(st, request);
            if (rc) {
                clear_results(st);
                if (rc == Z52_PCNNP_ERR_RECORDING) st->sd_rec_skips++;
                st->last_error = rc;
            }
            st->sd_finished = request;
        }
        if (__atomic_load_n(&ram->cfg_dirty, __ATOMIC_ACQUIRE) != 0u && !z52_cam_is_recording()) {
            pcnnp_cfg_flush_locked(st, ram);
        }
        __atomic_store_n(&st->sd_busy, 0u, __ATOMIC_RELEASE);
        return;
    }

    /* Background conservative rollback retry (driven by rollback_slot_mask OR rollback_pending). */
    if ((__atomic_load_n(&ram->rollback_slot_mask, __ATOMIC_ACQUIRE) != 0u ||
         __atomic_load_n(&st->ipu.rollback_pending, __ATOMIC_ACQUIRE) != 0u) &&
        !z52_cam_is_recording() &&
        __atomic_load_n(&st->ipu.fault_isolated, __ATOMIC_ACQUIRE) == 0u) {
        uint32_t idle = 0u;
        if (__atomic_compare_exchange_n(&st->sd_busy, &idle, Z52_PCNNP_RUNNING,
                                         0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            const uint32_t reason = st->ipu.rollback_reason;
            uint32_t mask = __atomic_exchange_n(&ram->rollback_slot_mask, 0u, __ATOMIC_ACQ_REL);
            if (mask == 0u) mask = Z52_PCNNP_ALL_SLOTS_MASK;
            const uint32_t rc = z52_pcnnp_npu_restore_slots(mask);
            if (rc == Z52_PCNNP_ERR_OK) {
                pcnnp_clear_rollback_pending_if_empty(st, ram);
                if (st->sd_slot < FW_PCNNP_SLOT_COUNT && (mask & (1u << st->sd_slot)) != 0u) {
                    z52_mem_zero(ram->selected_rel_path, sizeof(ram->selected_rel_path));
                    z52_mem_zero(ram->selected_short_rel, sizeof(ram->selected_short_rel));
                    z52_mem_zero(ram->selected_name, sizeof(ram->selected_name));
                    clear_results(st);
                    st->sd_finished = (reason != Z52_PCNNP_ERR_OK) ? st->sd_request : 0u;
                }
                st->last_error = reason;
                st->ipu.rollback_reason = Z52_PCNNP_ERR_OK;
            } else {
                __atomic_fetch_or(&ram->rollback_slot_mask, mask, __ATOMIC_RELEASE);
                __atomic_store_n(&st->ipu.rollback_pending, 1u, __ATOMIC_RELEASE);
                if (rc != Z52_PCNNP_ERR_IPU_BUSY && rc != Z52_PCNNP_ERR_RECORDING) {
                    st->last_error = rc;
                }
            }
            if (__atomic_load_n(&ram->cfg_dirty, __ATOMIC_ACQUIRE) != 0u && !z52_cam_is_recording()) {
                pcnnp_cfg_flush_locked(st, ram);
            }
            __atomic_store_n(&st->sd_busy, 0u, __ATOMIC_RELEASE);
            return;
        }
    }

    /* Priority 3: Boot / warm-wakeup / toggle-ON restore of dual-copy SD config & persisted models.
     * Flush cfg_dirty AFTER restore completes so z52_pcnnp_notify_cfg_wait() wakes up only once
     * both NPU live_mask and PCNNP{0,1}.BIN are final (prevents stale row text on UI redraw). */
    if (__atomic_load_n(&ram->boot_restore_state, __ATOMIC_ACQUIRE) == Z52_PCNNP_RESTORE_PENDING &&
        !z52_cam_is_recording() &&
        __atomic_load_n(&st->ipu.fault_isolated, __ATOMIC_ACQUIRE) == 0u) {
        uint32_t idle = 0u;
        if (__atomic_compare_exchange_n(&st->sd_busy, &idle, Z52_PCNNP_RUNNING,
                                         0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            pcnnp_run_boot_restore_locked(st, ram);
            if (__atomic_load_n(&ram->cfg_dirty, __ATOMIC_ACQUIRE) != 0u && !z52_cam_is_recording()) {
                pcnnp_cfg_flush_locked(st, ram);
            }
            __atomic_store_n(&st->sd_busy, 0u, __ATOMIC_RELEASE);
            return;
        }
    }

    /* Priority 4: Flush pending sensitivity / auto-load / slot-clear edits to dual-copy SD config. */
    if (__atomic_load_n(&ram->cfg_dirty, __ATOMIC_ACQUIRE) != 0u && !z52_cam_is_recording()) {
        uint32_t idle = 0u;
        if (__atomic_compare_exchange_n(&st->sd_busy, &idle, Z52_PCNNP_RUNNING,
                                         0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            ram->cfg_retry_backoff = 0u;
            pcnnp_cfg_flush_locked(st, ram);
            __atomic_store_n(&st->sd_busy, 0u, __ATOMIC_RELEASE);
        }
    }
}

static int pcnnp_extract_open_paths(
    const z52_file_ref_t *ref,
    char *open_rel, uint32_t open_cap,
    char *short_rel, uint32_t short_cap,
    char *disp_name, uint32_t disp_cap) {
    if (!ref || (ref->flags & Z52_FREF_F_DIR) != 0u) return 0;

    char norm_root[Z52_FILE_REF_ROOT_MAX];
    if (!z52_path_validate_rel(ref->root_dir, norm_root, (uint32_t)sizeof(norm_root)) ||
        !pcnnp_path_eq_ci(norm_root, Z52_PCNNP_ROOT_DIR, (uint32_t)sizeof(norm_root))) {
        return 0;
    }

    const char *primary = ref->rel_path;
    const char *fallback = ((ref->flags & Z52_FREF_F_HAS_SHORT) != 0u) ? ref->short_rel_path : "";
    if ((ref->flags & Z52_FREF_F_UNOPENABLE_LFN) != 0u) {
        if ((ref->flags & Z52_FREF_F_HAS_SHORT) == 0u || ref->short_rel_path[0] == '\0') {
            return 0;
        }
        primary = ref->short_rel_path;
        fallback = "";
    }

    if (!primary || primary[0] == '\0') return 0;
    if (!z52_path_validate_rel(primary, open_rel, open_cap) || open_rel[0] == '\0') {
        return 0;
    }
    char full_probe[Z52_FILE_REF_FULL_MAX];
    if (!z52_pcnnp_build_model_path(full_probe, (uint32_t)sizeof(full_probe), ref->drive, open_rel)) {
        return 0;
    }

    short_rel[0] = '\0';
    if (fallback && fallback[0] != '\0') {
        if (z52_path_validate_rel(fallback, short_rel, short_cap) && short_rel[0] != '\0') {
            if (!z52_pcnnp_build_model_path(full_probe, (uint32_t)sizeof(full_probe), ref->drive, short_rel)) {
                short_rel[0] = '\0';
            }
        } else {
            short_rel[0] = '\0';
        }
    }

    if (disp_name && disp_cap > 0u) {
        const char *dn = (ref->display_name[0] != '\0')
            ? pcnnp_basename(ref->display_name)
            : pcnnp_basename(open_rel);
        if (!dn || dn[0] == '\0') dn = pcnnp_basename(open_rel);
        z52_ui_strlcpy(disp_name, dn, disp_cap);
    }
    return 1;
}

int z52_pcnnp_restore_slots_request(
    volatile z52_pcnnp_af_state_t *st, z52_pcnnp_ram_t *ram, uint32_t slot_mask) {
    slot_mask &= Z52_PCNNP_ALL_SLOTS_MASK;
    if (slot_mask == 0u) return Z52_COMMIT_OK;
    if (__atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
        z52_pcnnp_notify_and_wait(500u);
    }
    uint32_t idle = 0u;
    if (!__atomic_compare_exchange_n(&st->sd_busy, &idle, Z52_PCNNP_PREPARING,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (slot_mask == Z52_PCNNP_ALL_SLOTS_MASK) {
            ram->selected_rel_path[0] = '\0';
            ram->selected_short_rel[0] = '\0';
            ram->selected_name[0] = '\0';
        }
        for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
            if ((slot_mask & (1u << s)) != 0u) {
                ram->restore_slot_err[s] = Z52_PCNNP_RERR_NONE;
            }
        }
        __atomic_fetch_and(&ram->saved_mask, ~slot_mask, __ATOMIC_ACQ_REL);
        __atomic_fetch_and(&ram->persist_lost_mask, ~slot_mask, __ATOMIC_ACQ_REL);
        __atomic_fetch_or(&ram->pending_clear_mask, slot_mask, __ATOMIC_ACQ_REL);
        __atomic_store_n(&ram->cfg_dirty, 1u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
        /* Unconditionally schedule rollback so any in-flight commit is reconciled (P1-2). */
        __atomic_fetch_or(&ram->rollback_slot_mask, slot_mask, __ATOMIC_RELEASE);
        st->ipu.rollback_reason = Z52_PCNNP_ERR_OK;
        __atomic_store_n(&st->ipu.rollback_pending, 1u, __ATOMIC_RELEASE);
        return Z52_COMMIT_OK;
    }
    const uint32_t prev_cfg_gen = __atomic_load_n(&ram->cfg_flush_gen, __ATOMIC_ACQUIRE);
    const uint32_t live = __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE);
    const int had_live = (live & slot_mask) != 0u;
    const int had_saved = (__atomic_load_n(&ram->saved_mask, __ATOMIC_ACQUIRE) & slot_mask) != 0u;
    /* Clear persisted SD config records for explicitly restored slots. */
    for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
        if ((slot_mask & (1u << s)) != 0u) {
            ram->restore_slot_err[s] = Z52_PCNNP_RERR_NONE;
        }
    }
    __atomic_fetch_and(&ram->saved_mask, ~slot_mask, __ATOMIC_ACQ_REL);
    __atomic_fetch_and(&ram->persist_lost_mask, ~slot_mask, __ATOMIC_ACQ_REL);
    __atomic_fetch_or(&ram->pending_clear_mask, slot_mask, __ATOMIC_ACQ_REL);
    if (had_live || had_saved) {
        __atomic_store_n(&ram->cfg_dirty, 1u, __ATOMIC_RELEASE);
    }
    /* Publish rollback_slot_mask + rollback_pending BEFORE clearing sd_drive/sd_mount_gen so
     * z52_pcnnp_tick() cannot race and misclassify a manual restore as STALE_MOUNT (P1-4). */
    if (had_live) {
        __atomic_fetch_or(&ram->rollback_slot_mask, slot_mask, __ATOMIC_RELEASE);
        st->ipu.rollback_reason = Z52_PCNNP_ERR_OK;
        __atomic_store_n(&st->ipu.rollback_pending, 1u, __ATOMIC_RELEASE);
    }
    z52_mem_zero(ram->selected_rel_path, sizeof(ram->selected_rel_path));
    z52_mem_zero(ram->selected_short_rel, sizeof(ram->selected_short_rel));
    if (slot_mask == Z52_PCNNP_ALL_SLOTS_MASK ||
        (st->sd_slot < FW_PCNNP_SLOT_COUNT && (slot_mask & (1u << st->sd_slot)) != 0u)) {
        z52_mem_zero(ram->selected_name, sizeof(ram->selected_name));
        clear_results(st);
        st->sd_finished = 0u;
    }
    if ((live & ~slot_mask) == 0u) {
        st->sd_drive = 0u;
        st->sd_mount_gen = 0u;
    }
    st->last_error = 0u;

    if (had_live) {
        uint32_t req = __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
        st->sd_queued_request = req;
        if (z52_pcnnp_ensure_worker() != 0) {
            st->last_error = Z52_PCNNP_ERR_WORKER;
            __atomic_store_n(&st->sd_busy, 0u, __ATOMIC_RELEASE);
            return Z52_COMMIT_ERR_REJECTED;
        }
        __atomic_store_n(&st->sd_busy, Z52_PCNNP_QUEUED, __ATOMIC_RELEASE);
        z52_pcnnp_notify_and_wait(Z52_PCNNP_SCAN_WAIT_MS);
        return (st->last_error == 0u) ? Z52_COMMIT_OK : Z52_COMMIT_ERR_REJECTED;
    }

    for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
        if ((slot_mask & (1u << s)) != 0u) z52_pcnnp_clear_slot_meta(ram, s);
    }
    __atomic_store_n(&st->sd_busy, 0u, __ATOMIC_RELEASE);
    if (had_saved) {
        if (!z52_cam_is_recording() && z52_pcnnp_ensure_worker() == 0) {
            z52_pcnnp_notify_cfg_wait(prev_cfg_gen, 500u);
        } else if (z52_cam_is_recording()) {
            st->persist_error = 1u;
        }
    }
    return Z52_COMMIT_OK;
}

uint32_t z52_pcnnp_request_file_scan_ref(
    volatile z52_pcnnp_af_state_t *st, const z52_file_ref_t *ref) {
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    if (__atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
        z52_pcnnp_notify_and_wait(500u);
    }
    uint32_t idle = 0u;
    if (!__atomic_compare_exchange_n(&st->sd_busy, &idle, Z52_PCNNP_PREPARING,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        st->last_error = Z52_PCNNP_ERR_IPU_BUSY;
        return Z52_PCNNP_ERR_IPU_BUSY;
    }
    /* Prune rollback_slot_mask against actually live slots (no worker is running here)
     * so stale cancel-while-busy bits never wipe a new pick while preserving ejected live slots. */
    const uint32_t live_now = __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE);
    __atomic_fetch_and(&ram->rollback_slot_mask, live_now, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&ram->rollback_slot_mask, __ATOMIC_ACQUIRE) == 0u) {
        pcnnp_clear_rollback_pending_if_empty(st, ram);
        st->ipu.rollback_reason = Z52_PCNNP_ERR_OK;
    }
    clear_results(st);
    st->last_error = 0u;
    st->sd_slot = 0u;
    z52_mem_zero(ram->selected_rel_path, sizeof(ram->selected_rel_path));
    z52_mem_zero(ram->selected_short_rel, sizeof(ram->selected_short_rel));
    z52_mem_zero(ram->selected_name, sizeof(ram->selected_name));

    uint32_t req = __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
    st->sd_queued_request = req;

    const char ref_drive = ref ? z52_browse_norm_drive(ref->drive) : '\0';
    const uint32_t ref_gen = ref ? ref->mount_gen : 0u;
    st->sd_drive = (uint32_t)(uint8_t)ref_drive;
    st->sd_mount_gen = ref_gen;

    uint32_t rc = Z52_PCNNP_ERR_OK;
    if (__atomic_load_n(&st->ipu.fault_isolated, __ATOMIC_ACQUIRE) != 0u) {
        rc = Z52_PCNNP_ERR_FAULT_ISOLATED;
    } else if (z52_cam_is_recording()) {
        rc = Z52_PCNNP_ERR_RECORDING;
    } else if (!ref || !ref_drive || !(ref_gen & 1u) ||
               z52_fs_mount_gen(ref_drive) != ref_gen) {
        rc = Z52_PCNNP_ERR_STALE_MOUNT;
    } else if (!pcnnp_extract_open_paths(
                   ref,
                   ram->selected_rel_path, (uint32_t)sizeof(ram->selected_rel_path),
                   ram->selected_short_rel, (uint32_t)sizeof(ram->selected_short_rel),
                   ram->selected_name, (uint32_t)sizeof(ram->selected_name))) {
        z52_mem_zero(ram->selected_rel_path, sizeof(ram->selected_rel_path));
        z52_mem_zero(ram->selected_short_rel, sizeof(ram->selected_short_rel));
        z52_mem_zero(ram->selected_name, sizeof(ram->selected_name));
        rc = Z52_PCNNP_ERR_IO_FAIL;
    } else {
        rc = z52_pcnnp_scan_error(req);
        if (!rc && z52_fs_mount_gen(ref_drive) != ref_gen) {
            rc = Z52_PCNNP_ERR_STALE_MOUNT;
        }
        if (!rc && z52_pcnnp_ensure_worker() != 0) {
            rc = Z52_PCNNP_ERR_WORKER;
        }
    }

    if (rc) {
        if (rc == Z52_PCNNP_ERR_RECORDING) st->sd_rec_skips++;
        st->last_error = rc;
        st->sd_finished = req;
        __atomic_store_n(&st->sd_busy, 0u, __ATOMIC_RELEASE);
        return rc;
    }
    __atomic_store_n(&st->sd_busy, Z52_PCNNP_QUEUED, __ATOMIC_RELEASE);
    z52_pcnnp_notify_and_wait(Z52_PCNNP_SCAN_WAIT_MS);
    return __atomic_load_n(&st->last_error, __ATOMIC_ACQUIRE);
}

/* -------------------------------------------------------------------------
 * Lifecycle, menu callbacks & ROM loader hooks.
 * ------------------------------------------------------------------------- */

void z52_pcnnp_init(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_init_if_needed(st);
    (void)z52_pcnnp_ipu_try_hook_service(st);
}

void z52_pcnnp_tick(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_init_if_needed(st);
    (void)z52_pcnnp_ipu_try_hook_service(st);
    z52_pcnnp_ipu_retire_if_gapped(st);

    uint32_t mode = z52_pcnnp_effective_xm6_mode(z52_pcnnp_selected_mode(st));
    if (__atomic_load_n(&st->xm6_reload_pending, __ATOMIC_ACQUIRE) ||
        (mode != st->applied_mode && !st->xm6_foreign)) {
        (void)z52_pcnnp_apply_xm6_tables(st, mode);
    }

    /* Trigger async boot / warm-wakeup SD dual-copy config & model restore once IPU + volume are ready. */
    if (ram->boot_restore_backoff > 0u) ram->boot_restore_backoff--;
    if (ram->cfg_retry_backoff > 0u) ram->cfg_retry_backoff--;
    const uint8_t br_st = __atomic_load_n(&ram->boot_restore_state, __ATOMIC_ACQUIRE);
    if ((br_st == Z52_PCNNP_RESTORE_IDLE ||
         (br_st == Z52_PCNNP_RESTORE_PENDING && ram->boot_restore_backoff == 0u)) &&
        !z52_cam_is_recording() &&
        __atomic_load_n(&st->ipu.fault_isolated, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&st->ipu.service_hooked, __ATOMIC_ACQUIRE) != 0u &&
        z52_pcnnp_ipu_boot_ready()) {
        if (ram->boot_ready_ticks < 255u) ram->boot_ready_ticks++;
        char cfg_drv = '\0';
        uint32_t cfg_gen = 0u;
        const int ipu_settled =
            (__atomic_load_n(&st->ipu.completes, __ATOMIC_ACQUIRE) > 0u) ||
            (ram->boot_ready_ticks >= 30u);
        if (ipu_settled &&
            z52_pcnnp_cfg_resolve_volume(pcnnp_cfg_io_ptr(), &cfg_drv, &cfg_gen)) {
            if (br_st == Z52_PCNNP_RESTORE_IDLE) {
                __atomic_store_n(&ram->boot_restore_state, Z52_PCNNP_RESTORE_PENDING, __ATOMIC_RELEASE);
            }
            if (__atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE) == 0u &&
                z52_pcnnp_ensure_worker() == 0) {
                const int32_t tid = z52_rtos_task_id(&ram->state.worker);
                if (tid > 0) (void)z52_rtos_signal(tid);
            }
        }
    }

    /* Deferred SD config flush (e.g. after recording ends or staging pool frees up). */
    if (__atomic_load_n(&ram->cfg_dirty, __ATOMIC_ACQUIRE) != 0u &&
        ram->cfg_retry_backoff == 0u &&
        __atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE) == 0u &&
        !z52_cam_is_recording() &&
        z52_pcnnp_ensure_worker() == 0) {
        const int32_t tid = z52_rtos_task_id(&ram->state.worker);
        if (tid > 0) (void)z52_rtos_signal(tid);
    }

    /* Conservative runtime guard while any custom NPU model is live (per-slot card tracking). */
    const uint32_t live = __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE);
    if (live != 0u && __atomic_load_n(&st->ipu.fault_isolated, __ATOMIC_ACQUIRE) == 0u) {
        if (!z52_pcnnp_ipu_healthy(st)) {
            z52_pcnnp_ipu_isolate(st, Z52_PCNNP_ERR_FAULT_ISOLATED);
        } else {
            uint32_t stale_mask = 0u;
            for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
                if ((live & (1u << s)) == 0u) continue;
                const uint64_t vol = __atomic_load_n(&ram->slot_vol[s], __ATOMIC_ACQUIRE);
                const char drv = (char)((vol >> 32u) & 0xFFu);
                const uint32_t gen = (uint32_t)(vol & 0xFFFFFFFFu);
                if (drv == 0 || !(gen & 1u) || z52_fs_mount_gen(drv) != gen) {
                    stale_mask |= (1u << s);
                }
            }
            if (stale_mask != 0u) {
                const uint32_t prev = __atomic_fetch_or(
                    &ram->rollback_slot_mask, stale_mask, __ATOMIC_ACQ_REL);
                if ((prev & stale_mask) != stale_mask ||
                    __atomic_load_n(&st->ipu.rollback_pending, __ATOMIC_ACQUIRE) == 0u) {
                    st->ipu.rollback_reason = Z52_PCNNP_ERR_STALE_MOUNT;
                    __atomic_store_n(&st->ipu.rollback_pending, 1u, __ATOMIC_RELEASE);
                    st->last_error = Z52_PCNNP_ERR_STALE_MOUNT;
                    const int32_t tid = z52_rtos_task_id(&ram->state.worker);
                    if (tid > 0) (void)z52_rtos_signal(tid);
                }
            }
        }
    }
}

/* Lightweight read-only 256 B header probe on MenuApp to detect whether the
 * picked model targets a slot that already holds a live custom model. */
int z52_pcnnp_probe_live_overwrite_slot(
    volatile z52_pcnnp_af_state_t *st, const z52_file_ref_t *ref, uint32_t *out_slot) {
    if (!st || !ref || !out_slot) return 0;
    const uint32_t live = __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE);
    if (live == 0u ||
        __atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&st->ipu.fault_isolated, __ATOMIC_ACQUIRE) != 0u ||
        z52_cam_is_recording()) {
        return 0;
    }
    const char drv = z52_browse_norm_drive(ref->drive);
    const uint32_t gen = ref->mount_gen;
    if (!drv || !(gen & 1u) || z52_fs_mount_gen(drv) != gen) return 0;

    char open_rel[Z52_PCNNP_REL_PATH_CAP];
    char short_rel[Z52_PCNNP_REL_PATH_CAP];
    if (!pcnnp_extract_open_paths(
            ref, open_rel, (uint32_t)sizeof(open_rel),
            short_rel, (uint32_t)sizeof(short_rel), NULL, 0u)) {
        return 0;
    }

    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    pcnnp_source_t src;
    if (pcnnp_select_file_source(&src, open_rel, short_rel, 0u, drv, gen, 1u) <= 0) return 0;
    if (pcnnp_source_open(&src) != Z52_PCNNP_ERR_OK) return 0;

    int hit = 0;
    if (src.size >= Z52_PCNNP_Z8M1_HEADER_SIZE) {
        const uint32_t n = pcnnp_min_u32(src.size, (uint32_t)sizeof(ram->probe_hdr));
        if (pcnnp_read_exact(&src, ram->probe_hdr, (uint32_t)sizeof(ram->probe_hdr), n) == Z52_PCNNP_ERR_OK) {
            uint32_t slot = 0u;
            uint64_t rom_va = 0ULL;
            z52_pcnnp_model_t model;
            z52_mem_zero(&model, sizeof(model));
            if (resolve_model_slot(open_rel, ram->probe_hdr, n, src.size, &slot, &rom_va, &model) == Z52_PCNNP_ERR_OK &&
                slot < FW_PCNNP_SLOT_COUNT &&
                (live & (1u << slot)) != 0u) {
                *out_slot = slot;
                hit = 1;
            }
        }
    }
    (void)pcnnp_source_close(&src);
    return hit;
}
