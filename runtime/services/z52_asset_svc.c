#include "z52_asset_svc.h"
#include "z52_crc32.h"
#include "z52_str.h"

#ifndef Z52_ASSET_SVC_HOST_STANDALONE
#include "fw_api.h"
#include "fw_platform_backend.h"
#include "z52_fs.h"
#include "z52_mem.h"
#ifndef Z52_RAM_ASSET_SVC_VA
#error "Z52_RAM_ASSET_SVC_VA must be provided by generated z52_ram_slots.h"
#endif
#endif

#define Z52_ASSET_CHUNK_BYTES 512u

/* ---- Pure Internal Helpers ---- */

static void as_zero(void *dst, uint32_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (uint32_t i = 0u; i < n; i++) p[i] = 0u;
}

static void as_copy(void *dst, const void *src, uint32_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0u; i < n; i++) d[i] = s[i];
}

static int as_bytes_eq(const uint8_t *a, const uint8_t *b, uint32_t n) {
    for (uint32_t i = 0u; i < n; i++) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

static uint32_t as_strlen(const char *s) {
    uint32_t n = 0u;
    if (!s) return 0u;
    while (s[n] != '\0') n++;
    return n;
}

#ifndef Z52_ASSET_SVC_HOST_STANDALONE
static int as_path_eq_ci(const char *a, const char *b) {
    if (!a || !b) return 0;
    uint32_t i = 0u;
    for (;;) {
        char ca = a[i];
        char cb = b[i];
        if (ca == '/') ca = '\\';
        if (cb == '/') cb = '\\';
        if (ca >= 'a' && ca <= 'z') ca = (char)(ca - ('a' - 'A'));
        if (cb >= 'a' && cb <= 'z') cb = (char)(cb - ('a' - 'A'));
        if (ca != cb) return 0;
        if (ca == '\0') return 1;
        i++;
    }
}
#endif

uint32_t z52_asset_compute_name_hash(const char *name, const char *short_name) {
    uint32_t crc = Z52_CRC32_INIT;
    if (name) {
        crc = z52_crc32_update(crc, name, as_strlen(name));
    }
    uint8_t sep = 0x1Fu;
    crc = z52_crc32_update(crc, &sep, 1u);
    if (short_name) {
        crc = z52_crc32_update(crc, short_name, as_strlen(short_name));
    }
    return z52_crc32_final(crc);
}

uint8_t z52_asset_next_witness(uint8_t prev_witness) {
    /* 2-bit rolling non-zero witness: 0->1, 1->2, 2->3, 3->1 */
    uint8_t next = (uint8_t)((prev_witness % 3u) + 1u);
    return next;
}

static void as_sleep_1ms(void) {
#if defined(Z52_ASSET_SVC_HOST_SLEEP_HOOK)
    extern void z52_asset_svc_host_sleep_ms(uint32_t ms);
    z52_asset_svc_host_sleep_ms(1u);
#elif !defined(Z52_ASSET_SVC_HOST_STANDALONE) && defined(FW_BE_BARE_METAL) && FW_BE_BARE_METAL
    fw_be_rtos_sleep_ms(1u);
#endif
}

static int as_cfg_lock_wait(z52_asset_svc_ctx_t *ctx) {
    if (!ctx) return 0;
    for (uint32_t i = 0u; i < 2000u; i++) {
        if (z52_asset_cfg_try_lock(ctx)) return 1;
        as_sleep_1ms();
    }
    return 0;
}

void z52_asset_svc_init(z52_asset_svc_ctx_t *ctx) {
    if (!ctx) return;
    for (;;) {
        uint32_t cur = __atomic_load_n(&ctx->magic, __ATOMIC_ACQUIRE);
        if (cur == Z52_ASSET_SVC_MAGIC) return;
        if (cur == Z52_ASSET_SVC_MAGIC_INITING) {
            as_sleep_1ms();
            continue;
        }
        if (__atomic_compare_exchange_n(&ctx->magic, &cur, Z52_ASSET_SVC_MAGIC_INITING, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            break;
        }
    }
    as_zero((uint8_t *)ctx + sizeof(ctx->magic), (uint32_t)(sizeof(*ctx) - sizeof(ctx->magic)));
    ctx->next_req_id        = 1u;
    ctx->next_selection_ver = 1u;
#ifndef Z52_ASSET_SVC_HOST_STANDALONE
    z52_mem_wmb();
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
    __atomic_store_n(&ctx->magic, Z52_ASSET_SVC_MAGIC, __ATOMIC_RELEASE);
}

int z52_asset_is_slot_write_locked(
    const z52_asset_svc_ctx_t *ctx, uint8_t asset_class, uint32_t slot, char drive) {
    if (!ctx || ctx->magic != Z52_ASSET_SVC_MAGIC) return 0;
    if (__atomic_load_n(&ctx->write_lock, __ATOMIC_ACQUIRE) == 0u) return 0;
    char drv = z52_browse_norm_drive(drive);
    return (ctx->locked_class == asset_class &&
            (uint32_t)ctx->locked_slot == slot &&
            (drv == '\0' || ctx->locked_drive == drv)) ? 1 : 0;
}

/* ---- Platform / Host I/O Dispatch Helpers ---- */

static uint32_t aio_drive_count(const z52_asset_io_t *io) {
    if (io && io->drive_count) return io->drive_count(io->user);
#ifndef Z52_ASSET_SVC_HOST_STANDALONE
    return fw_be_manageable_drive_count();
#else
    return 0u;
#endif
}

static char aio_drive_at(const z52_asset_io_t *io, uint32_t idx) {
    if (io && io->drive_at) return z52_browse_norm_drive(io->drive_at(io->user, idx));
#ifndef Z52_ASSET_SVC_HOST_STANDALONE
    return z52_browse_norm_drive(fw_be_manageable_drive_at(idx));
#else
    (void)idx;
    return '\0';
#endif
}

static uint32_t aio_mount_gen(const z52_asset_io_t *io, char drive) {
    if (io && io->mount_gen) return io->mount_gen(io->user, drive);
#ifndef Z52_ASSET_SVC_HOST_STANDALONE
    return z52_fs_mount_gen(drive);
#else
    (void)drive;
    return 0u;
#endif
}

static int aio_read_cid(const z52_asset_io_t *io, char drive, uint8_t out_cid[16]) {
    as_zero(out_cid, 16u);
    if (io && io->read_cid) return io->read_cid(io->user, drive, out_cid);
#ifndef Z52_ASSET_SVC_HOST_STANDALONE
    if (!z52_browse_native_cid_available(drive)) return 0;
    return fw_be_sd_read_cid(drive, out_cid);
#else
    (void)drive;
    return 0;
#endif
}

static int aio_is_recording(const z52_asset_io_t *io) {
    if (io && io->is_recording) return io->is_recording(io->user);
#ifndef Z52_ASSET_SVC_HOST_STANDALONE
    return z52_fs_is_recording_active();
#else
    return 0;
#endif
}

static int aio_get_free_bytes(const z52_asset_io_t *io, char drive, uint64_t *out_free) {
    if (io && io->get_free_bytes) return io->get_free_bytes(io->user, drive, out_free);
#ifndef Z52_ASSET_SVC_HOST_STANDALONE
    return fw_be_fs_get_free_bytes(drive, out_free);
#else
    (void)drive;
    if (out_free) *out_free = 0ULL;
    return 0;
#endif
}

#ifndef Z52_ASSET_SVC_HOST_STANDALONE
static int32_t aio_build_full(char drive, const char *rel_path, char *out, uint32_t cap) {
    char drv = z52_browse_norm_drive(drive);
    if (drv == '\0' || !rel_path || !out) return Z52_ASSET_ERR_ARG;
    char norm[Z52_FILE_REF_PATH_MAX];
    if (!z52_path_validate_rel(rel_path, norm, sizeof(norm))) return Z52_ASSET_ERR_PATH_TOO_LONG;
    uint32_t nlen = as_strlen(norm);
    if (nlen == 0u || nlen + 4u > cap) return Z52_ASSET_ERR_PATH_TOO_LONG;
    out[0] = drv;
    out[1] = ':';
    out[2] = '\\';
    as_copy(out + 3u, norm, nlen + 1u);
    return Z52_ASSET_OK;
}
#endif

static int aio_check_vol(
    const z52_asset_io_t *io,
    char                  drive,
    uint32_t              expected_gen,
    const uint8_t         expected_cid[16],
    uint8_t               expected_has_cid,
    int                   check_rec) {
    if (check_rec && aio_is_recording(io)) return Z52_ASSET_ERR_RECORDING;
    if ((expected_gen & 1u) == 0u || aio_mount_gen(io, drive) != expected_gen) {
        return Z52_ASSET_ERR_STALE_MOUNT;
    }
    uint8_t live_cid[16];
    int live_has = aio_read_cid(io, drive, live_cid);
    if ((uint8_t)live_has != expected_has_cid) {
        return Z52_ASSET_ERR_STALE_MOUNT;
    }
    if (expected_has_cid && expected_cid && !as_bytes_eq(live_cid, expected_cid, 16u)) {
        return Z52_ASSET_ERR_STALE_MOUNT;
    }
    return Z52_ASSET_OK;
}

static int aio_stat_file(
    const z52_asset_io_t *io,
    char                  drive,
    uint32_t              expected_gen,
    const char           *rel_path,
    uint32_t             *out_size,
    uint8_t              *out_readonly) {
    if (out_size) *out_size = 0u;
    if (out_readonly) *out_readonly = 0u;
    if (io && io->stat_file) {
        return io->stat_file(io->user, drive, expected_gen, rel_path, out_size, out_readonly);
    }
#ifndef Z52_ASSET_SVC_HOST_STANDALONE
    if ((expected_gen & 1u) == 0u || z52_fs_mount_gen(drive) != expected_gen) return 0;
    if (drive == 'Q') {
        volatile z52_qemu_vfs_t *vfs = z52_qemu_vfs();
        if (vfs->magic != Z52_QEMU_VFS_MAGIC) return 0;
        uint32_t cnt = vfs->count;
        if (cnt > Z52_QEMU_VFS_MAX_FILES) cnt = Z52_QEMU_VFS_MAX_FILES;
        for (uint32_t i = 0u; i < cnt; i++) {
            volatile const z52_qemu_vfs_entry_t *e = &vfs->entries[i];
            if ((e->flags & Z52_QEMU_VFS_FLAG_VALID) == 0u ||
                (e->flags & Z52_QEMU_VFS_FLAG_DISABLED) != 0u) continue;
            char ep[Z52_QEMU_VFS_PATH_MAX];
            for (uint32_t k = 0u; k < Z52_QEMU_VFS_PATH_MAX; k++) ep[k] = e->rel_path[k];
            ep[Z52_QEMU_VFS_PATH_MAX - 1u] = '\0';
            if (as_path_eq_ci(ep, rel_path)) {
                if (out_size) *out_size = e->payload_size;
                if (out_readonly) *out_readonly = 1u;
                return (z52_fs_mount_gen('Q') == expected_gen) ? 1 : 0;
            }
        }
        return 0;
    }
    char full[Z52_FILE_REF_FULL_MAX];
    if (aio_build_full(drive, rel_path, full, sizeof(full)) != Z52_ASSET_OK) return 0;
    _Alignas(64) uint8_t st_buf[FW_FS_STAT_BUF_SIZE];
    as_zero(st_buf, sizeof(st_buf));
    z52_fs_dcache_clean(st_buf, sizeof(st_buf));
    int32_t rc = fw_fs_stat(full, st_buf);
    z52_fs_dcache_inv(st_buf, sizeof(st_buf));
    if (rc != 0 || z52_fs_mount_gen(drive) != expected_gen) return 0;
    uint32_t lo = *(const uint32_t *)(st_buf + FW_FS_STAT_SIZE_LO_OFF);
    uint32_t hi = *(const uint32_t *)(st_buf + FW_FS_STAT_SIZE_HI_OFF);
    if (out_size) *out_size = (hi != 0u) ? 0xFFFFFFFFu : lo;
    if (out_readonly) *out_readonly = (st_buf[FW_FS_ENTRY_ATTR_OFF] & FW_FS_ATTR_READONLY) ? 1u : 0u;
    return 1;
#else
    (void)drive; (void)expected_gen; (void)rel_path;
    return 0;
#endif
}

static int32_t aio_mkdir_p(
    const z52_asset_io_t *io, char drive, uint32_t expected_gen, const char *rel_dir) {
    if (io && io->mkdir_p) return io->mkdir_p(io->user, drive, expected_gen, rel_dir);
#ifndef Z52_ASSET_SVC_HOST_STANDALONE
    if (drive == 'Q') return Z52_ASSET_ERR_READONLY;
    if ((expected_gen & 1u) == 0u || z52_fs_mount_gen(drive) != expected_gen) {
        return Z52_ASSET_ERR_STALE_MOUNT;
    }
    int32_t rc = z52_fs_mkdir_p(rel_dir, drive);
    if (z52_fs_mount_gen(drive) != expected_gen) return Z52_ASSET_ERR_STALE_MOUNT;
    return (rc == Z52_FS_OK) ? Z52_ASSET_OK : Z52_ASSET_ERR_IO;
#else
    (void)drive; (void)expected_gen; (void)rel_dir;
    return Z52_ASSET_ERR_ARG;
#endif
}

static int32_t aio_read_all(
    const z52_asset_io_t *io,
    char                  drive,
    uint32_t              expected_gen,
    const char           *rel_path,
    void                 *dst,
    uint32_t              cap,
    uint32_t             *out_len) {
    if (out_len) *out_len = 0u;
    if (io && io->read_all) {
        return io->read_all(io->user, drive, expected_gen, rel_path, dst, cap, out_len);
    }
#ifndef Z52_ASSET_SVC_HOST_STANDALONE
    uint32_t got = 0u;
    int32_t rc = z52_fs_read_file_gen(drive, expected_gen, rel_path, dst, cap, &got);
    if (out_len) *out_len = got;
    if (rc == Z52_FS_OK) return Z52_ASSET_OK;
    if (rc == Z52_FS_ERR_STALE_MOUNT) return Z52_ASSET_ERR_STALE_MOUNT;
    if (rc == Z52_FS_ERR_OPEN) return Z52_ASSET_ERR_NOT_FOUND;
    if (rc == Z52_FS_ERR_TOO_LARGE) return Z52_ASSET_ERR_FORMAT;
    return Z52_ASSET_ERR_IO;
#else
    (void)drive; (void)expected_gen; (void)rel_path; (void)dst; (void)cap;
    return Z52_ASSET_ERR_ARG;
#endif
}

static int32_t aio_write_new(
    const z52_asset_io_t *io,
    char                  drive,
    uint32_t              expected_gen,
    const uint8_t         expected_cid[16],
    uint8_t               has_cid,
    const char           *rel_path,
    const void           *src,
    uint32_t              len,
    const volatile uint8_t *cancel_flag) {
    if (drive == 'Q') return Z52_ASSET_ERR_READONLY;
    int32_t vrc = aio_check_vol(io, drive, expected_gen, expected_cid, has_cid, 1);
    if (vrc != Z52_ASSET_OK) return vrc;
    if (cancel_flag && *cancel_flag) return Z52_ASSET_ERR_CANCELLED;

    if (io && io->write_new) {
        int32_t wrc = io->write_new(io->user, drive, expected_gen, rel_path, src, len);
        if (wrc != Z52_ASSET_OK) return wrc;
        return aio_check_vol(io, drive, expected_gen, expected_cid, has_cid, 1);
    }
#ifndef Z52_ASSET_SVC_HOST_STANDALONE
    char full[Z52_FILE_REF_FULL_MAX];
    int32_t prc = aio_build_full(drive, rel_path, full, sizeof(full));
    if (prc != Z52_ASSET_OK) return prc;

    int32_t fd = fw_fs_open(full, FW_FS_O_REPLACE, FW_FS_ATTR_ARCHIVE);
    if (fd < 0) return Z52_ASSET_ERR_IO;

    const uint8_t *p = (const uint8_t *)src;
    uint32_t off = 0u;
    int32_t rc = Z52_ASSET_OK;
    while (off < len) {
        if (cancel_flag && *cancel_flag) {
            rc = Z52_ASSET_ERR_CANCELLED;
            break;
        }
        int32_t chk = aio_check_vol(io, drive, expected_gen, expected_cid, has_cid, 1);
        if (chk != Z52_ASSET_OK) {
            rc = chk;
            break;
        }
        uint32_t chunk = len - off;
        if (chunk > 4096u) chunk = 4096u;
        z52_fs_dcache_clean(p + off, chunk);
        uint32_t written = 0u;
        int32_t wrc = fw_fs_write(fd, p + off, chunk, &written);
        if (wrc != 0 || written != chunk) {
            rc = Z52_ASSET_ERR_IO;
            break;
        }
        off += chunk;
    }
    int32_t crc = fw_fs_close(fd);
    if (rc == Z52_ASSET_OK && crc != 0) rc = Z52_ASSET_ERR_IO;
    if (rc == Z52_ASSET_OK) {
        rc = aio_check_vol(io, drive, expected_gen, expected_cid, has_cid, 1);
    }
    return rc;
#else
    (void)rel_path; (void)src; (void)len;
    return Z52_ASSET_ERR_ARG;
#endif
}

static int32_t aio_rename_same_vol(
    const z52_asset_io_t *io,
    char                  drive,
    uint32_t              expected_gen,
    const uint8_t         expected_cid[16],
    uint8_t               has_cid,
    const char           *old_rel,
    const char           *new_rel) {
    if (drive == 'Q') return Z52_ASSET_ERR_READONLY;
    int32_t vrc = aio_check_vol(io, drive, expected_gen, expected_cid, has_cid, 1);
    if (vrc != Z52_ASSET_OK) return vrc;
    if (io && io->rename_same_vol) {
        int32_t rc = io->rename_same_vol(io->user, drive, expected_gen, old_rel, new_rel);
        if (rc != Z52_ASSET_OK) return rc;
        return aio_check_vol(io, drive, expected_gen, expected_cid, has_cid, 0);
    }
#ifndef Z52_ASSET_SVC_HOST_STANDALONE
    char old_full[Z52_FILE_REF_FULL_MAX];
    char new_full[Z52_FILE_REF_FULL_MAX];
    if (aio_build_full(drive, old_rel, old_full, sizeof(old_full)) != Z52_ASSET_OK ||
        aio_build_full(drive, new_rel, new_full, sizeof(new_full)) != Z52_ASSET_OK) {
        return Z52_ASSET_ERR_PATH_TOO_LONG;
    }
    int32_t rc = fw_fs_rename(old_full, new_full);
    if (rc != 0) return Z52_ASSET_ERR_IO;
    return aio_check_vol(io, drive, expected_gen, expected_cid, has_cid, 0);
#else
    (void)old_rel; (void)new_rel;
    return Z52_ASSET_ERR_ARG;
#endif
}

static int32_t aio_unlink_file(
    const z52_asset_io_t *io,
    char                  drive,
    uint32_t              expected_gen,
    const uint8_t         expected_cid[16],
    uint8_t               has_cid,
    const char           *rel_path) {
    if (drive == 'Q') return Z52_ASSET_ERR_READONLY;
    int32_t vrc = aio_check_vol(io, drive, expected_gen, expected_cid, has_cid, 1);
    if (vrc != Z52_ASSET_OK) return vrc;
    if (io && io->unlink_file) {
        int32_t rc = io->unlink_file(io->user, drive, expected_gen, rel_path);
        if (rc != Z52_ASSET_OK) return rc;
        return aio_check_vol(io, drive, expected_gen, expected_cid, has_cid, 0);
    }
#ifndef Z52_ASSET_SVC_HOST_STANDALONE
    char full[Z52_FILE_REF_FULL_MAX];
    if (aio_build_full(drive, rel_path, full, sizeof(full)) != Z52_ASSET_OK) {
        return Z52_ASSET_ERR_PATH_TOO_LONG;
    }
    int32_t rc = fw_fs_unlink(full);
    if (rc != 0) return Z52_ASSET_ERR_IO;
    return aio_check_vol(io, drive, expected_gen, expected_cid, has_cid, 0);
#else
    (void)rel_path;
    return Z52_ASSET_ERR_ARG;
#endif
}

/* ---- Locked-Volume Streaming Source API (used by pure codecs) ---- */

int32_t z52_asset_stream_open_ref(
    const z52_file_ref_t *ref,
    const z52_asset_io_t *io,
    z52_asset_stream_t   *out_stream) {
    if (!ref || !out_stream) return Z52_ASSET_ERR_ARG;
    as_zero(out_stream, (uint32_t)sizeof(*out_stream));
    char drv = z52_browse_norm_drive(ref->drive);
    if (drv == '\0' || (ref->mount_gen & 1u) == 0u) return Z52_ASSET_ERR_STALE_MOUNT;
    if ((ref->flags & Z52_FREF_F_DIR) != 0u) return Z52_ASSET_ERR_ARG;

    uint8_t has_cid = (ref->flags & Z52_FREF_F_HAS_CID) ? 1u : 0u;
    int32_t vrc = aio_check_vol(io, drv, ref->mount_gen, ref->cid, has_cid, 0);
    if (vrc != Z52_ASSET_OK) return vrc;

    char rel_primary[Z52_FILE_REF_PATH_MAX];
    int32_t prc = z52_file_ref_format_rel(ref, 0, rel_primary, sizeof(rel_primary));
    if (prc != Z52_ASSET_OK) return prc;

    out_stream->drive     = drv;
    out_stream->mount_gen = ref->mount_gen;
    out_stream->has_cid   = has_cid;
    if (has_cid) as_copy(out_stream->cid, ref->cid, 16u);
    out_stream->fd        = -1;
    out_stream->io        = io;

    if (io && io->open_read) {
        int32_t fd = io->open_read(io->user, drv, ref->mount_gen, rel_primary);
        if (fd < 0 && (ref->flags & Z52_FREF_F_HAS_SHORT) != 0u) {
            char rel_short[Z52_FILE_REF_PATH_MAX];
            if (z52_file_ref_format_rel(ref, 1, rel_short, sizeof(rel_short)) == Z52_ASSET_OK) {
                fd = io->open_read(io->user, drv, ref->mount_gen, rel_short);
            }
        }
        if (fd < 0) return Z52_ASSET_ERR_NOT_FOUND;
        out_stream->fd     = fd;
        out_stream->opened = 1u;
        return Z52_ASSET_OK;
    }

#ifndef Z52_ASSET_SVC_HOST_STANDALONE
    if (drv == 'Q') {
        volatile z52_qemu_vfs_t *vfs = z52_qemu_vfs();
        if (vfs->magic != Z52_QEMU_VFS_MAGIC) return Z52_ASSET_ERR_NOT_FOUND;
        uint32_t cnt = vfs->count;
        if (cnt > Z52_QEMU_VFS_MAX_FILES) cnt = Z52_QEMU_VFS_MAX_FILES;
        for (uint32_t i = 0u; i < cnt; i++) {
            volatile const z52_qemu_vfs_entry_t *e = &vfs->entries[i];
            if ((e->flags & Z52_QEMU_VFS_FLAG_VALID) == 0u ||
                (e->flags & Z52_QEMU_VFS_FLAG_DISABLED) != 0u) continue;
            char ep[Z52_QEMU_VFS_PATH_MAX];
            for (uint32_t k = 0u; k < Z52_QEMU_VFS_PATH_MAX; k++) ep[k] = e->rel_path[k];
            ep[Z52_QEMU_VFS_PATH_MAX - 1u] = '\0';
            if (as_path_eq_ci(ep, rel_primary) && e->payload_va != 0ULL && e->payload_size > 0u) {
                out_stream->is_qsd2 = 1u;
                out_stream->q_ptr   = (const uint8_t *)(uintptr_t)e->payload_va;
                out_stream->q_size  = e->payload_size;
                out_stream->q_pos   = 0u;
                out_stream->opened  = 1u;
                return (z52_fs_mount_gen('Q') == ref->mount_gen) ? Z52_ASSET_OK : Z52_ASSET_ERR_STALE_MOUNT;
            }
        }
        return Z52_ASSET_ERR_NOT_FOUND;
    }

    char full[Z52_FILE_REF_FULL_MAX];
    if (z52_file_ref_format_full(ref, 0, full, sizeof(full)) != Z52_ASSET_OK) {
        return Z52_ASSET_ERR_PATH_TOO_LONG;
    }
    int32_t fd = fw_fs_open(full, FW_FS_O_RDONLY, FW_FS_ATTR_NONE);
    if (fd < 0 && (ref->flags & Z52_FREF_F_HAS_SHORT) != 0u) {
        if (z52_file_ref_format_full(ref, 1, full, sizeof(full)) == Z52_ASSET_OK) {
            fd = fw_fs_open(full, FW_FS_O_RDONLY, FW_FS_ATTR_NONE);
        }
    }
    if (fd < 0) return Z52_ASSET_ERR_NOT_FOUND;
    if (aio_check_vol(io, drv, ref->mount_gen, ref->cid, has_cid, 0) != Z52_ASSET_OK) {
        (void)fw_fs_close(fd);
        return Z52_ASSET_ERR_STALE_MOUNT;
    }
    out_stream->fd     = fd;
    out_stream->opened = 1u;
    return Z52_ASSET_OK;
#else
    return Z52_ASSET_ERR_ARG;
#endif
}

int32_t z52_asset_stream_read(
    z52_asset_stream_t *stream,
    void               *dst,
    uint32_t            want,
    uint32_t           *out_got) {
    if (out_got) *out_got = 0u;
    if (!stream || !stream->opened || !dst) return Z52_ASSET_ERR_ARG;
    if (want == 0u) return Z52_ASSET_OK;

    int32_t vrc = aio_check_vol(stream->io, stream->drive, stream->mount_gen, stream->cid, stream->has_cid, 0);
    if (vrc != Z52_ASSET_OK) return vrc;

    if (stream->is_qsd2) {
        uint32_t rem = (stream->q_pos < stream->q_size) ? (stream->q_size - stream->q_pos) : 0u;
        uint32_t n = (want < rem) ? want : rem;
        if (n > 0u) {
            as_copy(dst, stream->q_ptr + stream->q_pos, n);
            stream->q_pos += n;
        }
        if (aio_mount_gen(stream->io, 'Q') != stream->mount_gen) return Z52_ASSET_ERR_STALE_MOUNT;
        if (out_got) *out_got = n;
        return Z52_ASSET_OK;
    }

    if (stream->io && stream->io->read_chunk) {
        uint32_t got = 0u;
        int32_t rc = stream->io->read_chunk(stream->io->user, stream->fd, dst, want, &got);
        if (rc != Z52_ASSET_OK) return rc;
        if (got > want) got = want;
        vrc = aio_check_vol(stream->io, stream->drive, stream->mount_gen, stream->cid, stream->has_cid, 0);
        if (vrc != Z52_ASSET_OK) return vrc;
        if (out_got) *out_got = got;
        return Z52_ASSET_OK;
    }

#ifndef Z52_ASSET_SVC_HOST_STANDALONE
    uint32_t got = 0u;
    z52_fs_dcache_clean(dst, want);
    int32_t rc = fw_fs_read(stream->fd, dst, want, &got);
    if (rc != 0) return Z52_ASSET_ERR_IO;
    if (got > want) got = want;
    if (got > 0u) z52_fs_dcache_inv(dst, got);
    vrc = aio_check_vol(stream->io, stream->drive, stream->mount_gen, stream->cid, stream->has_cid, 0);
    if (vrc != Z52_ASSET_OK) return vrc;
    if (out_got) *out_got = got;
    return Z52_ASSET_OK;
#else
    return Z52_ASSET_ERR_ARG;
#endif
}

void z52_asset_stream_close(z52_asset_stream_t *stream) {
    if (!stream || !stream->opened) return;
    if (!stream->is_qsd2 && stream->fd >= 0) {
        if (stream->io && stream->io->close_fd) {
            stream->io->close_fd(stream->io->user, stream->fd);
        } else {
#ifndef Z52_ASSET_SVC_HOST_STANDALONE
            (void)fw_fs_close(stream->fd);
#endif
        }
    }
    stream->fd     = -1;
    stream->opened = 0u;
}

int32_t z52_asset_verify_file_ref(const z52_file_ref_t *ref, const z52_asset_io_t *io) {
    if (!ref) return Z52_ASSET_ERR_ARG;
    char drv = z52_browse_norm_drive(ref->drive);
    if (drv == '\0' || (ref->mount_gen & 1u) == 0u) return Z52_ASSET_ERR_STALE_MOUNT;
    uint8_t has_cid = (ref->flags & Z52_FREF_F_HAS_CID) ? 1u : 0u;
    int32_t vrc = aio_check_vol(io, drv, ref->mount_gen, ref->cid, has_cid, 0);
    if (vrc != Z52_ASSET_OK) return vrc;

    char rel[Z52_FILE_REF_PATH_MAX];
    if (z52_file_ref_format_rel(ref, 0, rel, sizeof(rel)) != Z52_ASSET_OK) {
        return Z52_ASSET_ERR_PATH_TOO_LONG;
    }
    uint32_t sz = 0u;
    uint8_t ro = 0u;
    int found = aio_stat_file(io, drv, ref->mount_gen, rel, &sz, &ro);
    if (!found && (ref->flags & Z52_FREF_F_HAS_SHORT) != 0u) {
        if (z52_file_ref_format_rel(ref, 1, rel, sizeof(rel)) == Z52_ASSET_OK) {
            found = aio_stat_file(io, drv, ref->mount_gen, rel, &sz, &ro);
        }
    }
    if (!found) {
        if (aio_mount_gen(io, drv) != ref->mount_gen) return Z52_ASSET_ERR_STALE_MOUNT;
        return Z52_ASSET_ERR_SOURCE_CHANGED;
    }
    if (ref->size != 0u && sz != ref->size) {
        return Z52_ASSET_ERR_SOURCE_CHANGED;
    }
    return Z52_ASSET_OK;
}

/* ---- Managed Slot Path Formatters (8.3 Safe for BOTH exFAT and FAT32) ---- */

int32_t z52_asset_format_slot_rel(
    const char *lib_dir, uint32_t slot, const char *ext, char *out, uint32_t cap) {
    if (!lib_dir || !ext || !out || slot == 0u || slot > 99u) return Z52_ASSET_ERR_ARG;
    char fname[16];
    char num[8];
    z52_strlcpy(fname, "S", sizeof(fname));
    z52_fmt_u32(num, sizeof(num), slot, 2u);
    z52_strlcat(fname, num, sizeof(fname));
    z52_strlcat(fname, ".", sizeof(fname));
    z52_strlcat(fname, ext, sizeof(fname));
    if (!z52_path_join_bounded(lib_dir, fname, out, cap)) {
        return Z52_ASSET_ERR_PATH_TOO_LONG;
    }
    return Z52_ASSET_OK;
}

/* Streaming file CRC32 + optional byte-for-byte compare against expected_bytes (zero extra RAM!). */
static int32_t as_stream_verify_file(
    const z52_asset_io_t *io,
    char                  drive,
    uint32_t              expected_gen,
    const uint8_t         expected_cid[16],
    uint8_t               has_cid,
    const char           *rel_path,
    const uint8_t        *expected_bytes,
    uint32_t              expected_len,
    uint32_t             *out_size,
    uint32_t             *out_full_crc32,
    uint32_t             *out_hdr_crc32) {
    if (out_size) *out_size = 0u;
    if (out_full_crc32) *out_full_crc32 = 0u;
    if (out_hdr_crc32) *out_hdr_crc32 = 0u;

    int32_t vrc = aio_check_vol(io, drive, expected_gen, expected_cid, has_cid, 0);
    if (vrc != Z52_ASSET_OK) return vrc;

    z52_file_ref_t tmp_ref;
    as_zero(&tmp_ref, (uint32_t)sizeof(tmp_ref));
    tmp_ref.drive     = drive;
    tmp_ref.mount_gen = expected_gen;
    if (has_cid && expected_cid) {
        tmp_ref.flags |= Z52_FREF_F_HAS_CID;
        as_copy(tmp_ref.cid, expected_cid, 16u);
    }
    /* Split rel_path into root_dir="" + rel_path=rel_path */
    z52_strlcpy(tmp_ref.rel_path, rel_path, sizeof(tmp_ref.rel_path));

    z52_asset_stream_t st;
    int32_t orc = z52_asset_stream_open_ref(&tmp_ref, io, &st);
    if (orc != Z52_ASSET_OK) return orc;

    _Alignas(64) uint8_t chunk[Z52_ASSET_CHUNK_BYTES];
    uint32_t full_crc = Z52_CRC32_INIT;
    uint32_t hdr_crc  = Z52_CRC32_INIT;
    uint32_t total    = 0u;
    int      mismatch = 0;
    int32_t  rc       = Z52_ASSET_OK;

    for (;;) {
        uint32_t got = 0u;
        int32_t rrc = z52_asset_stream_read(&st, chunk, (uint32_t)sizeof(chunk), &got);
        if (rrc != Z52_ASSET_OK) {
            rc = rrc;
            break;
        }
        if (got == 0u) break;
        full_crc = z52_crc32_update(full_crc, chunk, got);
        if (total < 64u) {
            uint32_t hrem = 64u - total;
            uint32_t htake = (got < hrem) ? got : hrem;
            hdr_crc = z52_crc32_update(hdr_crc, chunk, htake);
        }
        if (expected_bytes) {
            if (total + got > expected_len || !as_bytes_eq(chunk, expected_bytes + total, got)) {
                mismatch = 1;
            }
        }
        total += got;
        if (expected_bytes && total > expected_len) {
            mismatch = 1;
            break;
        }
    }
    z52_asset_stream_close(&st);
    if (rc != Z52_ASSET_OK) return rc;
    if (expected_bytes && (mismatch || total != expected_len)) {
        return Z52_ASSET_ERR_VERIFY;
    }
    if (out_size) *out_size = total;
    if (out_full_crc32) *out_full_crc32 = z52_crc32_final(full_crc);
    if (out_hdr_crc32) *out_hdr_crc32 = z52_crc32_final(hdr_crc);
    return Z52_ASSET_OK;
}

int32_t z52_asset_read_slot_file(
    const z52_asset_spec_t *spec,
    char                    drive,
    uint32_t                expected_gen,
    uint32_t                slot,
    const z52_asset_io_t   *io,
    uint8_t                *dst_buf,
    uint32_t                dst_cap,
    uint32_t               *out_len,
    z52_asset_file_meta_t  *out_meta) {
    if (!spec || !dst_buf || dst_cap == 0u) return Z52_ASSET_ERR_ARG;
    if (slot < spec->slot_min || slot > spec->slot_max) return Z52_ASSET_ERR_UNSUPPORTED;
    char drv = z52_browse_norm_drive(drive);
    if (drv == '\0' || (expected_gen & 1u) == 0u) return Z52_ASSET_ERR_STALE_MOUNT;

    uint8_t cid_before[16];
    int has_cid_before = aio_read_cid(io, drv, cid_before);
    if (aio_mount_gen(io, drv) != expected_gen) return Z52_ASSET_ERR_STALE_MOUNT;

    char rel[Z52_FILE_REF_PATH_MAX];
    int32_t prc = z52_asset_format_slot_rel(spec->lib_dir, slot, spec->ext, rel, sizeof(rel));
    if (prc != Z52_ASSET_OK) return prc;

    uint32_t got = 0u;
    int32_t rrc = aio_read_all(io, drv, expected_gen, rel, dst_buf, dst_cap, &got);
    if (rrc != Z52_ASSET_OK) return rrc;

    int32_t vchk = aio_check_vol(io, drv, expected_gen, cid_before, (uint8_t)has_cid_before, 0);
    if (vchk != Z52_ASSET_OK) return vchk;

    z52_asset_file_meta_t meta;
    as_zero(&meta, (uint32_t)sizeof(meta));
    if (spec->validate_buffer) {
        int32_t val_rc = spec->validate_buffer(dst_buf, got, slot, &meta, spec->feat_ctx);
        if (val_rc != Z52_ASSET_OK) return val_rc;
    }
    meta.file_size    = got;
    meta.full_crc32   = z52_crc32(dst_buf, got);
    meta.header_crc32 = (got >= 64u) ? z52_crc32(dst_buf, 64u) : meta.full_crc32;
    meta.name_hash    = z52_asset_compute_name_hash(meta.name, meta.short_name);

    if (out_len) *out_len = got;
    if (out_meta) *out_meta = meta;
    return Z52_ASSET_OK;
}

/* ---- Two-Phase Journal Codec & Interrupted Transaction Recovery (P-FS-01) ---- */

static uint32_t as_jrn_crc(const z52_asset_txn_jrn_t *j) {
    return z52_crc32(j, (uint32_t)offsetof(z52_asset_txn_jrn_t, jrn_crc32));
}

static int as_jrn_valid(
    const z52_asset_txn_jrn_t *j,
    const z52_asset_spec_t    *spec,
    char                       drive,
    uint32_t                   slot,
    const uint8_t              live_cid[16],
    uint8_t                    live_has_cid) {
    if (!j || !spec) return 0;
    if (j->magic != Z52_ASSET_JRN_MAGIC || j->version != Z52_ASSET_JRN_VERSION) return 0;
    if (j->jrn_crc32 != as_jrn_crc(j)) return 0;
    if (j->asset_class != spec->asset_class || (uint32_t)j->slot != slot || j->drive != drive) return 0;
    if (j->op != Z52_ASSET_OP_IMPORT && j->op != Z52_ASSET_OP_REPLACE && j->op != Z52_ASSET_OP_DELETE) {
        return 0;
    }
    if (j->has_cid != live_has_cid) return 0;
    if (j->has_cid && !as_bytes_eq(j->cid, live_cid, 16u)) return 0;
    return 1;
}

int32_t z52_asset_recover_slot(
    z52_asset_svc_ctx_t    *ctx,
    const z52_asset_spec_t *spec,
    char                    drive,
    uint32_t                expected_gen,
    uint32_t                slot,
    const z52_asset_io_t   *io,
    uint8_t                *verify_buf,
    uint32_t                verify_cap) {
    (void)verify_buf;
    (void)verify_cap;
    if (!ctx || !spec) return Z52_ASSET_ERR_ARG;
    z52_asset_svc_init(ctx);
    char drv = z52_browse_norm_drive(drive);
    if (drv == '\0' || (expected_gen & 1u) == 0u) return Z52_ASSET_ERR_STALE_MOUNT;
    if (drv == 'Q') return Z52_ASSET_OK; /* Read-only QSD2 never has write journals */
    if (aio_is_recording(io)) return Z52_ASSET_ERR_RECORDING;

    uint8_t cid[16];
    uint8_t has_cid = (uint8_t)aio_read_cid(io, drv, cid);
    int32_t vchk = aio_check_vol(io, drv, expected_gen, cid, has_cid, 1);
    if (vchk != Z52_ASSET_OK) return vchk;

    char p_off[Z52_FILE_REF_PATH_MAX];
    char p_tmp[Z52_FILE_REF_PATH_MAX];
    char p_bak[Z52_FILE_REF_PATH_MAX];
    char p_del[Z52_FILE_REF_PATH_MAX];
    char p_jrn[Z52_FILE_REF_PATH_MAX];
    if (z52_asset_format_slot_rel(spec->lib_dir, slot, spec->ext, p_off, sizeof(p_off)) != Z52_ASSET_OK ||
        z52_asset_format_slot_rel(spec->lib_dir, slot, "TMP", p_tmp, sizeof(p_tmp)) != Z52_ASSET_OK ||
        z52_asset_format_slot_rel(spec->lib_dir, slot, "BAK", p_bak, sizeof(p_bak)) != Z52_ASSET_OK ||
        z52_asset_format_slot_rel(spec->lib_dir, slot, "DEL", p_del, sizeof(p_del)) != Z52_ASSET_OK ||
        z52_asset_format_slot_rel(spec->lib_dir, slot, "JRN", p_jrn, sizeof(p_jrn)) != Z52_ASSET_OK) {
        return Z52_ASSET_ERR_PATH_TOO_LONG;
    }

    int has_off = aio_stat_file(io, drv, expected_gen, p_off, NULL, NULL);
    int has_tmp = aio_stat_file(io, drv, expected_gen, p_tmp, NULL, NULL);
    int has_bak = aio_stat_file(io, drv, expected_gen, p_bak, NULL, NULL);
    int has_del = aio_stat_file(io, drv, expected_gen, p_del, NULL, NULL);
    int has_jrn = aio_stat_file(io, drv, expected_gen, p_jrn, NULL, NULL);

    if (!has_tmp && !has_bak && !has_del && !has_jrn) {
        return Z52_ASSET_OK; /* Clean slot, nothing to recover */
    }

    /* Try to load and validate Sxx.JRN proof on THIS exact (drive, cid) */
    z52_asset_txn_jrn_t jrn;
    int jrn_ok = 0;
    int cid_mismatch = 0;
    if (has_jrn) {
        uint32_t jlen = 0u;
        as_zero(&jrn, (uint32_t)sizeof(jrn));
        if (aio_read_all(io, drv, expected_gen, p_jrn, &jrn, (uint32_t)sizeof(jrn), &jlen) == Z52_ASSET_OK &&
            jlen == (uint32_t)sizeof(jrn)) {
            if (jrn.magic == Z52_ASSET_JRN_MAGIC &&
                jrn.version == Z52_ASSET_JRN_VERSION &&
                jrn.jrn_crc32 == as_jrn_crc(&jrn) &&
                jrn.has_cid && has_cid && !as_bytes_eq(jrn.cid, cid, 16u)) {
                cid_mismatch = 1;
            } else if (as_jrn_valid(&jrn, spec, drv, slot, cid, has_cid)) {
                jrn_ok = 1;
            }
        }
    }

    if (cid_mismatch) {
        ctx->recoveries_ambiguous++;
        return Z52_ASSET_ERR_STALE_MOUNT;
    }

    /* Without valid proven journal: NEVER delete unknown files or guess! Preserve scene. */
    if (!jrn_ok) {
        ctx->recoveries_ambiguous++;
        return Z52_ASSET_ERR_RECOVERY_NEEDED;
    }

    /* Case 1: Proven DELETE transaction */
    if (jrn.op == Z52_ASSET_OP_DELETE) {
        if (!has_off && has_del && !has_tmp && !has_bak) {
            uint32_t dsz = 0u, dcrc = 0u;
            if (as_stream_verify_file(io, drv, expected_gen, cid, has_cid, p_del, NULL, 0u, &dsz, &dcrc, NULL) == Z52_ASSET_OK &&
                dsz == jrn.old_size && dcrc == jrn.old_full_crc32) {
                /* Legitimate delete interrupted after isolation -> finish cleanup */
                int32_t u1 = aio_unlink_file(io, drv, expected_gen, cid, has_cid, p_del);
                if (u1 != Z52_ASSET_OK) return u1;
                int32_t u2 = aio_unlink_file(io, drv, expected_gen, cid, has_cid, p_jrn);
                if (u2 != Z52_ASSET_OK) return u2;
                ctx->recoveries_done++;
                return Z52_ASSET_OK;
            }
        } else if (has_off && !has_del && !has_tmp && !has_bak) {
            uint32_t osz = 0u, ocrc = 0u;
            if (as_stream_verify_file(io, drv, expected_gen, cid, has_cid, p_off, NULL, 0u, &osz, &ocrc, NULL) == Z52_ASSET_OK &&
                osz == jrn.old_size && ocrc == jrn.old_full_crc32) {
                /* Interrupted BEFORE isolation -> official file intact, clean JRN only */
                int32_t u = aio_unlink_file(io, drv, expected_gen, cid, has_cid, p_jrn);
                if (u != Z52_ASSET_OK) return u;
                ctx->recoveries_done++;
                return Z52_ASSET_OK;
            }
        } else if (!has_off && !has_del && !has_tmp && !has_bak) {
            /* Interrupted after unlinking DEL, before unlinking JRN */
            int32_t u = aio_unlink_file(io, drv, expected_gen, cid, has_cid, p_jrn);
            if (u != Z52_ASSET_OK) return u;
            ctx->recoveries_done++;
            return Z52_ASSET_OK;
        }
        ctx->recoveries_ambiguous++;
        return Z52_ASSET_ERR_RECOVERY_NEEDED;
    }

    /* Case 2: Proven IMPORT / REPLACE transaction */
    if (has_del) {
        ctx->recoveries_ambiguous++;
        return Z52_ASSET_ERR_RECOVERY_NEEDED;
    }

    /* 2a. Official exists AND BAK exists: commit succeeded iff official==new && bak==old */
    if (has_off && has_bak) {
        uint32_t osz = 0u, ocrc = 0u, bsz = 0u, bcrc = 0u;
        if (jrn.old_valid &&
            as_stream_verify_file(io, drv, expected_gen, cid, has_cid, p_off, NULL, 0u, &osz, &ocrc, NULL) == Z52_ASSET_OK &&
            osz == jrn.new_size && ocrc == jrn.new_full_crc32 &&
            as_stream_verify_file(io, drv, expected_gen, cid, has_cid, p_bak, NULL, 0u, &bsz, &bcrc, NULL) == Z52_ASSET_OK &&
            bsz == jrn.old_size && bcrc == jrn.old_full_crc32) {
            if (has_tmp) {
                int32_t ut = aio_unlink_file(io, drv, expected_gen, cid, has_cid, p_tmp);
                if (ut != Z52_ASSET_OK) return ut;
            }
            int32_t ub = aio_unlink_file(io, drv, expected_gen, cid, has_cid, p_bak);
            if (ub != Z52_ASSET_OK) return ub;
            int32_t uj = aio_unlink_file(io, drv, expected_gen, cid, has_cid, p_jrn);
            if (uj != Z52_ASSET_OK) return uj;
            ctx->recoveries_done++;
            return Z52_ASSET_OK;
        }
        ctx->recoveries_ambiguous++;
        return Z52_ASSET_ERR_RECOVERY_NEEDED;
    }

    /* 2b. Official MISSING, BAK exists: crash happened between rename(OFF->BAK) and rename(TMP->OFF) */
    if (!has_off && has_bak) {
        uint32_t bsz = 0u, bcrc = 0u;
        if (!jrn.old_valid ||
            as_stream_verify_file(io, drv, expected_gen, cid, has_cid, p_bak, NULL, 0u, &bsz, &bcrc, NULL) != Z52_ASSET_OK ||
            bsz != jrn.old_size || bcrc != jrn.old_full_crc32) {
            ctx->recoveries_ambiguous++;
            return Z52_ASSET_ERR_RECOVERY_NEEDED;
        }
        /* Restore proven intact old copy BAK -> OFF first (guaranteed safe fallback!) */
        int32_t rr = aio_rename_same_vol(io, drv, expected_gen, cid, has_cid, p_bak, p_off);
        if (rr != Z52_ASSET_OK) return rr;
        if (has_tmp) {
            uint32_t tsz = 0u, tcrc = 0u;
            /* Unlink TMP ONLY if it matches our proven candidate; keep JRN if unlink fails or TMP mismatches! */
            if (as_stream_verify_file(io, drv, expected_gen, cid, has_cid, p_tmp, NULL, 0u, &tsz, &tcrc, NULL) != Z52_ASSET_OK ||
                tsz != jrn.new_size || tcrc != jrn.new_full_crc32) {
                ctx->recoveries_ambiguous++;
                return Z52_ASSET_ERR_RECOVERY_NEEDED;
            }
            int32_t ut = aio_unlink_file(io, drv, expected_gen, cid, has_cid, p_tmp);
            if (ut != Z52_ASSET_OK) return ut;
        }
        int32_t uj = aio_unlink_file(io, drv, expected_gen, cid, has_cid, p_jrn);
        if (uj != Z52_ASSET_OK) return uj;
        ctx->recoveries_done++;
        return Z52_ASSET_OK;
    }

    /* 2c. Official exists, NO BAK: either pre-commit TMP left behind, or post-commit JRN left behind */
    if (has_off && !has_bak) {
        uint32_t osz = 0u, ocrc = 0u;
        if (as_stream_verify_file(io, drv, expected_gen, cid, has_cid, p_off, NULL, 0u, &osz, &ocrc, NULL) != Z52_ASSET_OK) {
            ctx->recoveries_ambiguous++;
            return Z52_ASSET_ERR_RECOVERY_NEEDED;
        }
        if (jrn.old_valid && osz == jrn.old_size && ocrc == jrn.old_full_crc32) {
            /* Interrupted BEFORE commit point: old official intact; clean proven TMP & JRN */
            if (has_tmp) {
                int32_t ut = aio_unlink_file(io, drv, expected_gen, cid, has_cid, p_tmp);
                if (ut != Z52_ASSET_OK) return ut;
            }
            int32_t uj = aio_unlink_file(io, drv, expected_gen, cid, has_cid, p_jrn);
            if (uj != Z52_ASSET_OK) return uj;
            ctx->recoveries_done++;
            return Z52_ASSET_OK;
        }
        if (osz == jrn.new_size && ocrc == jrn.new_full_crc32 && !has_tmp) {
            /* Interrupted AFTER commit & BAK cleanup, before JRN unlink */
            int32_t uj = aio_unlink_file(io, drv, expected_gen, cid, has_cid, p_jrn);
            if (uj != Z52_ASSET_OK) return uj;
            ctx->recoveries_done++;
            return Z52_ASSET_OK;
        }
        ctx->recoveries_ambiguous++;
        return Z52_ASSET_ERR_RECOVERY_NEEDED;
    }

    /* 2d. Official MISSING, NO BAK, fresh IMPORT (!old_valid): interrupted before install */
    if (!has_off && !has_bak && !jrn.old_valid) {
        if (has_tmp) {
            int32_t ut = aio_unlink_file(io, drv, expected_gen, cid, has_cid, p_tmp);
            if (ut != Z52_ASSET_OK) return ut;
        }
        int32_t uj = aio_unlink_file(io, drv, expected_gen, cid, has_cid, p_jrn);
        if (uj != Z52_ASSET_OK) return uj;
        ctx->recoveries_done++;
        return Z52_ASSET_OK;
    }

    ctx->recoveries_ambiguous++;
    return Z52_ASSET_ERR_RECOVERY_NEEDED;
}

/* ---- Two-Phase Managed Import / Replace Transaction ---- */

static int as_try_acquire_write_lock(
    z52_asset_svc_ctx_t *ctx, uint8_t asset_class, uint32_t slot, char drive) {
    if (__atomic_exchange_n(&ctx->write_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        return 0;
    }
    ctx->locked_class = asset_class;
    ctx->locked_slot  = (uint8_t)slot;
    ctx->locked_drive = drive;
    return 1;
}

static void as_release_write_lock(z52_asset_svc_ctx_t *ctx) {
    ctx->locked_class = Z52_ASSET_CLASS_NONE;
    ctx->locked_slot  = 0u;
    ctx->locked_drive = '\0';
    __atomic_store_n(&ctx->write_lock, 0u, __ATOMIC_RELEASE);
}

static int32_t as_exec_import_replace_inner(
    z52_asset_svc_ctx_t    *ctx,
    const z52_asset_spec_t *spec,
    const z52_file_ref_t   *file_ref,
    const z52_slot_ref_t   *slot_ref,
    uint32_t                option_val,
    const z52_asset_io_t   *io,
    uint8_t                *work_buf,
    uint32_t                work_cap,
    uint8_t                *verify_buf,
    uint32_t                verify_cap,
    const volatile uint8_t *cancel_flag,
    uint8_t                *job_state_ptr,
    z52_asset_file_meta_t  *out_meta) {
    if (!ctx || !spec || !file_ref || !slot_ref || !work_buf || work_cap == 0u) {
        return Z52_ASSET_ERR_ARG;
    }
    z52_asset_svc_init(ctx);
    if (slot_ref->asset_class != spec->asset_class ||
        slot_ref->slot < spec->slot_min || slot_ref->slot > spec->slot_max) {
        return Z52_ASSET_ERR_UNSUPPORTED;
    }
    if (!spec->build_candidate) return Z52_ASSET_ERR_ARG;

    char fdrv = z52_browse_norm_drive(file_ref->drive);
    char sdrv = z52_browse_norm_drive(slot_ref->drive);
    if (fdrv == '\0' || sdrv == '\0') return Z52_ASSET_ERR_ARG;
    /* Strict same-volume rule: source, target, and managed drive MUST match */
    if (fdrv != sdrv) return Z52_ASSET_ERR_CROSS_VOLUME;
    if (file_ref->mount_gen != slot_ref->mount_gen) return Z52_ASSET_ERR_STALE_MOUNT;
    if ((file_ref->flags & Z52_FREF_F_HAS_CID) != 0u && slot_ref->has_cid &&
        !as_bytes_eq(file_ref->cid, slot_ref->cid, 16u)) {
        return Z52_ASSET_ERR_CROSS_VOLUME;
    }

    uint32_t gen = slot_ref->mount_gen;
    int32_t vchk = aio_check_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, 1);
    if (vchk != Z52_ASSET_OK) return vchk;

    if (sdrv == 'Q') {
        /* Still check in-use before reporting QSD2 read-only so UI tests see in-use priority */
        if (spec->is_slot_in_use && spec->is_slot_in_use(slot_ref->slot, sdrv, spec->feat_ctx)) {
            return Z52_ASSET_ERR_IN_USE;
        }
        return Z52_ASSET_ERR_READONLY;
    }

    if (!as_try_acquire_write_lock(ctx, spec->asset_class, slot_ref->slot, sdrv)) {
        return Z52_ASSET_ERR_BUSY;
    }

    int32_t rc = Z52_ASSET_OK;
    char p_off[Z52_FILE_REF_PATH_MAX];
    char p_tmp[Z52_FILE_REF_PATH_MAX];
    char p_bak[Z52_FILE_REF_PATH_MAX];
    char p_jrn[Z52_FILE_REF_PATH_MAX];

    if (z52_asset_format_slot_rel(spec->lib_dir, slot_ref->slot, spec->ext, p_off, sizeof(p_off)) != Z52_ASSET_OK ||
        z52_asset_format_slot_rel(spec->lib_dir, slot_ref->slot, "TMP", p_tmp, sizeof(p_tmp)) != Z52_ASSET_OK ||
        z52_asset_format_slot_rel(spec->lib_dir, slot_ref->slot, "BAK", p_bak, sizeof(p_bak)) != Z52_ASSET_OK ||
        z52_asset_format_slot_rel(spec->lib_dir, slot_ref->slot, "JRN", p_jrn, sizeof(p_jrn)) != Z52_ASSET_OK) {
        rc = Z52_ASSET_ERR_PATH_TOO_LONG;
        goto unlock;
    }

    /* 1. In-use protection (must switch to OFF/builtin/other slot first) */
    if (spec->is_slot_in_use && spec->is_slot_in_use(slot_ref->slot, sdrv, spec->feat_ctx)) {
        rc = Z52_ASSET_ERR_IN_USE;
        goto unlock;
    }

    /* 2. Check for interrupted residue on this slot before proceeding */
    rc = z52_asset_recover_slot(ctx, spec, sdrv, gen, slot_ref->slot, io, verify_buf, verify_cap);
    if (rc != Z52_ASSET_OK) goto unlock;

    /* 3. Verify target slot occupancy, readonly attribute, and content version match SlotRef */
    uint32_t old_size = 0u;
    uint8_t  old_ro   = 0u;
    int      old_exists = aio_stat_file(io, sdrv, gen, p_off, &old_size, &old_ro);
    if (old_exists != (slot_ref->occupied ? 1 : 0)) {
        rc = Z52_ASSET_ERR_SLOT_CHANGED;
        goto unlock;
    }
    if (old_exists && old_ro) {
        rc = Z52_ASSET_ERR_READONLY;
        goto unlock;
    }
    uint32_t old_full_crc = 0u;
    if (old_exists) {
        uint32_t chk_sz = 0u;
        rc = as_stream_verify_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_off, NULL, 0u, &chk_sz, &old_full_crc, NULL);
        if (rc != Z52_ASSET_OK) goto unlock;
        if ((slot_ref->file_size != 0u && chk_sz != slot_ref->file_size) ||
            (slot_ref->full_crc32 != 0u && old_full_crc != slot_ref->full_crc32)) {
            rc = Z52_ASSET_ERR_SLOT_CHANGED;
            goto unlock;
        }
        old_size = chk_sz;
    }

    /* 4. Refuse if an unrecognized TMP file already exists */
    if (aio_stat_file(io, sdrv, gen, p_tmp, NULL, NULL)) {
        rc = Z52_ASSET_ERR_RECOVERY_NEEDED;
        goto unlock;
    }

    /* 5. Verify source FileRef BEFORE conversion */
    rc = z52_asset_verify_file_ref(file_ref, io);
    if (rc != Z52_ASSET_OK) goto unlock;
    if (cancel_flag && *cancel_flag) {
        rc = Z52_ASSET_ERR_CANCELLED;
        goto unlock;
    }

    /* 6. Pure codec conversion into isolated work_buf (NEVER touches live playback/imaging buffers!) */
    uint32_t cand_len = 0u;
    z52_asset_file_meta_t meta;
    as_zero(&meta, (uint32_t)sizeof(meta));
    rc = spec->build_candidate(
        file_ref, slot_ref->slot, option_val, io,
        work_buf, work_cap, &cand_len, &meta, spec->feat_ctx);
    if (rc != Z52_ASSET_OK) goto unlock;
    if (cand_len == 0u || cand_len > work_cap) {
        rc = Z52_ASSET_ERR_FORMAT;
        goto unlock;
    }

    /* 7. Re-verify source FileRef AFTER conversion (catches mid-conversion swap/mutation!) */
    rc = z52_asset_verify_file_ref(file_ref, io);
    if (rc != Z52_ASSET_OK) goto unlock;
    if (cancel_flag && *cancel_flag) {
        rc = Z52_ASSET_ERR_CANCELLED;
        goto unlock;
    }

    /* Validate generated candidate buffer & compute full/header CRC32 */
    if (spec->validate_buffer) {
        rc = spec->validate_buffer(work_buf, cand_len, slot_ref->slot, &meta, spec->feat_ctx);
        if (rc != Z52_ASSET_OK) goto unlock;
    }
    meta.file_size    = cand_len;
    meta.full_crc32   = z52_crc32(work_buf, cand_len);
    meta.header_crc32 = (cand_len >= 64u) ? z52_crc32(work_buf, 64u) : meta.full_crc32;
    meta.name_hash    = z52_asset_compute_name_hash(meta.name, meta.short_name);

    /* 8. Check free space on locked volume (candidate + backup + journal headroom) */
    uint64_t free_bytes = 0ULL;
    if (aio_get_free_bytes(io, sdrv, &free_bytes)) {
        uint64_t need = (uint64_t)cand_len * 2ULL + 4096ULL;
        if (free_bytes < need) {
            rc = Z52_ASSET_ERR_NO_SPACE;
            goto unlock;
        }
    }

    /* 9. Ensure managed directory exists strictly on locked drive */
    rc = aio_mkdir_p(io, sdrv, gen, spec->lib_dir);
    if (rc != Z52_ASSET_OK) goto unlock;

    /* 10. Step 1: Write candidate Sxx.TMP + full byte-for-byte & CRC32 readback verification */
    rc = aio_write_new(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_tmp, work_buf, cand_len, cancel_flag);
    if (rc != Z52_ASSET_OK) {
        /* Clean ONLY our proven Sxx.TMP if mount still matches & not recording */
        if (aio_check_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, 1) == Z52_ASSET_OK) {
            (void)aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_tmp);
        }
        goto unlock;
    }
    uint32_t rb_sz = 0u, rb_crc = 0u;
    rc = as_stream_verify_file(
        io, sdrv, gen, slot_ref->cid, slot_ref->has_cid,
        p_tmp, work_buf, cand_len, &rb_sz, &rb_crc, NULL);
    if (rc != Z52_ASSET_OK || rb_sz != cand_len || rb_crc != meta.full_crc32) {
        if (aio_check_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, 1) == Z52_ASSET_OK) {
            (void)aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_tmp);
        }
        rc = (rc == Z52_ASSET_ERR_STALE_MOUNT) ? rc : Z52_ASSET_ERR_VERIFY;
        goto unlock;
    }

    /* 11. Step 2: Write & readback-verify Journal proof Sxx.JRN (still BEFORE commit point) */
    z52_asset_txn_jrn_t jrn;
    as_zero(&jrn, (uint32_t)sizeof(jrn));
    jrn.magic          = Z52_ASSET_JRN_MAGIC;
    jrn.version        = Z52_ASSET_JRN_VERSION;
    jrn.op             = old_exists ? Z52_ASSET_OP_REPLACE : Z52_ASSET_OP_IMPORT;
    jrn.phase          = Z52_ASSET_JRN_PREPARED;
    jrn.asset_class    = spec->asset_class;
    jrn.slot           = slot_ref->slot;
    jrn.drive          = sdrv;
    jrn.has_cid        = slot_ref->has_cid;
    jrn.old_valid      = old_exists ? 1u : 0u;
    jrn.old_size       = old_size;
    jrn.old_full_crc32 = old_full_crc;
    jrn.new_size       = cand_len;
    jrn.new_full_crc32 = meta.full_crc32;
    if (slot_ref->has_cid) as_copy(jrn.cid, slot_ref->cid, 16u);
    jrn.jrn_crc32      = as_jrn_crc(&jrn);

    rc = aio_write_new(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_jrn, &jrn, (uint32_t)sizeof(jrn), cancel_flag);
    if (rc == Z52_ASSET_OK) {
        rc = as_stream_verify_file(
            io, sdrv, gen, slot_ref->cid, slot_ref->has_cid,
            p_jrn, (const uint8_t *)&jrn, (uint32_t)sizeof(jrn), NULL, NULL, NULL);
    }
    if (rc != Z52_ASSET_OK) {
        if (aio_check_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, 1) == Z52_ASSET_OK) {
            (void)aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_jrn);
            (void)aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_tmp);
        }
        goto unlock;
    }

    /* 12. Final pre-commit re-check: recording, mount_gen, cid, in-use, cancel */
    rc = aio_check_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, 1);
    if (rc == Z52_ASSET_OK && spec->is_slot_in_use &&
        spec->is_slot_in_use(slot_ref->slot, sdrv, spec->feat_ctx)) {
        rc = Z52_ASSET_ERR_IN_USE;
    }
    if (rc == Z52_ASSET_OK && cancel_flag && *cancel_flag) {
        rc = Z52_ASSET_ERR_CANCELLED;
    }
    if (rc != Z52_ASSET_OK) {
        if (aio_check_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, 1) == Z52_ASSET_OK) {
            (void)aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_jrn);
            (void)aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_tmp);
        }
        goto unlock;
    }

    /* ======== COMMIT POINT (no longer cancellable by BACK) ======== */
    if (job_state_ptr) *job_state_ptr = Z52_ASSET_JOB_COMMITTING;

    /* 13. Step 3: Preserve existing official copy Sxx.<EXT> -> Sxx.BAK (P-FS-01) */
    if (old_exists) {
        rc = aio_rename_same_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_off, p_bak);
        if (rc != Z52_ASSET_OK) {
            if (aio_check_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, 1) == Z52_ASSET_OK) {
                (void)aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_jrn);
                (void)aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_tmp);
            }
            goto unlock;
        }
    }

    /* 14. Step 4: Install Sxx.TMP -> Sxx.<EXT> + full readback verify */
    rc = aio_rename_same_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_tmp, p_off);
    if (rc == Z52_ASSET_OK) {
        rc = as_stream_verify_file(
            io, sdrv, gen, slot_ref->cid, slot_ref->has_cid,
            p_off, work_buf, cand_len, &rb_sz, &rb_crc, NULL);
        if (rc == Z52_ASSET_OK && (rb_sz != cand_len || rb_crc != meta.full_crc32)) {
            rc = Z52_ASSET_ERR_VERIFY;
        }
    }
    if (rc != Z52_ASSET_OK) {
        /* Roll back ONLY if same card still online & not recording; keep JRN if any rollback step fails! */
        if (aio_check_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, 1) == Z52_ASSET_OK) {
            int rb_ok = 1;
            if (old_exists) {
                if (aio_stat_file(io, sdrv, gen, p_bak, NULL, NULL)) {
                    if (aio_rename_same_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_bak, p_off) != Z52_ASSET_OK) {
                        rb_ok = 0;
                    }
                }
            } else {
                /* Fresh import failed post-install readback verify: remove corrupt unverified official file! */
                if (aio_stat_file(io, sdrv, gen, p_off, NULL, NULL)) {
                    if (aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_off) != Z52_ASSET_OK) {
                        rb_ok = 0;
                    }
                }
            }
            if (aio_stat_file(io, sdrv, gen, p_tmp, NULL, NULL)) {
                if (aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_tmp) != Z52_ASSET_OK) {
                    rb_ok = 0;
                }
            }
            if (rb_ok) {
                (void)aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_jrn);
            }
        }
        goto unlock;
    }

    /* 15. Step 5: Official file verified on disk -> unlink Sxx.BAK first, then Sxx.JRN ONLY if BAK succeeded */
    if (aio_check_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, 1) == Z52_ASSET_OK) {
        int bak_cleaned = 1;
        if (old_exists) {
            if (aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_bak) != Z52_ASSET_OK) {
                bak_cleaned = 0;
            }
        }
        if (bak_cleaned) {
            (void)aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_jrn);
        }
    }

    ctx->txn_commits++;
    if (out_meta) *out_meta = meta;

    /* 16. Step 6: Refresh slot cache; failure here MUST return COMMITTED_STALE (never re-write!) */
    if (spec->on_committed) {
        int32_t crc_cb = spec->on_committed(
            old_exists ? Z52_ASSET_OP_REPLACE : Z52_ASSET_OP_IMPORT,
            slot_ref, &meta, spec->feat_ctx);
        if (crc_cb != 0) {
            rc = Z52_ASSET_ERR_COMMITTED_STALE;
            goto unlock;
        }
    }

unlock:
    if (rc != Z52_ASSET_OK && rc != Z52_ASSET_ERR_COMMITTED_STALE) {
        ctx->txn_failures++;
    }
    as_release_write_lock(ctx);
    return rc;
}

int32_t z52_asset_exec_import_replace(
    z52_asset_svc_ctx_t    *ctx,
    const z52_asset_spec_t *spec,
    const z52_file_ref_t   *file_ref,
    const z52_slot_ref_t   *slot_ref,
    uint32_t                option_val,
    const z52_asset_io_t   *io,
    uint8_t                *work_buf,
    uint32_t                work_cap,
    uint8_t                *verify_buf,
    uint32_t                verify_cap,
    z52_asset_file_meta_t  *out_meta) {
    return as_exec_import_replace_inner(
        ctx, spec, file_ref, slot_ref, option_val, io,
        work_buf, work_cap, verify_buf, verify_cap, NULL, NULL, out_meta);
}

/* ---- Two-Phase Managed Delete Transaction ---- */

static int32_t as_exec_delete_inner(
    z52_asset_svc_ctx_t    *ctx,
    const z52_asset_spec_t *spec,
    const z52_slot_ref_t   *slot_ref,
    const z52_asset_io_t   *io,
    uint8_t                *verify_buf,
    uint32_t                verify_cap,
    const volatile uint8_t *cancel_flag,
    uint8_t                *job_state_ptr) {
    if (!ctx || !spec || !slot_ref) return Z52_ASSET_ERR_ARG;
    z52_asset_svc_init(ctx);
    if (slot_ref->asset_class != spec->asset_class ||
        slot_ref->slot < spec->slot_min || slot_ref->slot > spec->slot_max) {
        return Z52_ASSET_ERR_UNSUPPORTED;
    }
    char sdrv = z52_browse_norm_drive(slot_ref->drive);
    if (sdrv == '\0') return Z52_ASSET_ERR_ARG;
    uint32_t gen = slot_ref->mount_gen;
    int32_t vchk = aio_check_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, 1);
    if (vchk != Z52_ASSET_OK) return vchk;

    if (sdrv == 'Q') {
        if (spec->is_slot_in_use && spec->is_slot_in_use(slot_ref->slot, sdrv, spec->feat_ctx)) {
            return Z52_ASSET_ERR_IN_USE;
        }
        return Z52_ASSET_ERR_READONLY;
    }

    if (!as_try_acquire_write_lock(ctx, spec->asset_class, slot_ref->slot, sdrv)) {
        return Z52_ASSET_ERR_BUSY;
    }

    int32_t rc = Z52_ASSET_OK;
    char p_off[Z52_FILE_REF_PATH_MAX];
    char p_del[Z52_FILE_REF_PATH_MAX];
    char p_jrn[Z52_FILE_REF_PATH_MAX];

    if (z52_asset_format_slot_rel(spec->lib_dir, slot_ref->slot, spec->ext, p_off, sizeof(p_off)) != Z52_ASSET_OK ||
        z52_asset_format_slot_rel(spec->lib_dir, slot_ref->slot, "DEL", p_del, sizeof(p_del)) != Z52_ASSET_OK ||
        z52_asset_format_slot_rel(spec->lib_dir, slot_ref->slot, "JRN", p_jrn, sizeof(p_jrn)) != Z52_ASSET_OK) {
        rc = Z52_ASSET_ERR_PATH_TOO_LONG;
        goto unlock;
    }

    if (spec->is_slot_in_use && spec->is_slot_in_use(slot_ref->slot, sdrv, spec->feat_ctx)) {
        rc = Z52_ASSET_ERR_IN_USE;
        goto unlock;
    }

    rc = z52_asset_recover_slot(ctx, spec, sdrv, gen, slot_ref->slot, io, verify_buf, verify_cap);
    if (rc != Z52_ASSET_OK) goto unlock;

    uint32_t old_size = 0u;
    uint8_t  old_ro   = 0u;
    if (!aio_stat_file(io, sdrv, gen, p_off, &old_size, &old_ro)) {
        rc = Z52_ASSET_ERR_NOT_FOUND;
        goto unlock;
    }
    if (old_ro) {
        rc = Z52_ASSET_ERR_READONLY;
        goto unlock;
    }
    uint32_t old_full_crc = 0u;
    rc = as_stream_verify_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_off, NULL, 0u, &old_size, &old_full_crc, NULL);
    if (rc != Z52_ASSET_OK) goto unlock;
    if ((slot_ref->file_size != 0u && old_size != slot_ref->file_size) ||
        (slot_ref->full_crc32 != 0u && old_full_crc != slot_ref->full_crc32)) {
        rc = Z52_ASSET_ERR_SLOT_CHANGED;
        goto unlock;
    }

    if (cancel_flag && *cancel_flag) {
        rc = Z52_ASSET_ERR_CANCELLED;
        goto unlock;
    }

    /* Step 1: Write & verify Delete Journal Sxx.JRN */
    z52_asset_txn_jrn_t jrn;
    as_zero(&jrn, (uint32_t)sizeof(jrn));
    jrn.magic          = Z52_ASSET_JRN_MAGIC;
    jrn.version        = Z52_ASSET_JRN_VERSION;
    jrn.op             = Z52_ASSET_OP_DELETE;
    jrn.phase          = Z52_ASSET_JRN_PREPARED;
    jrn.asset_class    = spec->asset_class;
    jrn.slot           = slot_ref->slot;
    jrn.drive          = sdrv;
    jrn.has_cid        = slot_ref->has_cid;
    jrn.old_valid      = 1u;
    jrn.old_size       = old_size;
    jrn.old_full_crc32 = old_full_crc;
    if (slot_ref->has_cid) as_copy(jrn.cid, slot_ref->cid, 16u);
    jrn.jrn_crc32      = as_jrn_crc(&jrn);

    rc = aio_write_new(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_jrn, &jrn, (uint32_t)sizeof(jrn), cancel_flag);
    if (rc == Z52_ASSET_OK) {
        rc = as_stream_verify_file(
            io, sdrv, gen, slot_ref->cid, slot_ref->has_cid,
            p_jrn, (const uint8_t *)&jrn, (uint32_t)sizeof(jrn), NULL, NULL, NULL);
    }
    if (rc != Z52_ASSET_OK) {
        if (aio_check_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, 1) == Z52_ASSET_OK) {
            (void)aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_jrn);
        }
        goto unlock;
    }

    /* Final pre-commit check */
    rc = aio_check_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, 1);
    if (rc == Z52_ASSET_OK && spec->is_slot_in_use &&
        spec->is_slot_in_use(slot_ref->slot, sdrv, spec->feat_ctx)) {
        rc = Z52_ASSET_ERR_IN_USE;
    }
    if (rc == Z52_ASSET_OK && cancel_flag && *cancel_flag) {
        rc = Z52_ASSET_ERR_CANCELLED;
    }
    if (rc != Z52_ASSET_OK) {
        if (aio_check_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, 1) == Z52_ASSET_OK) {
            (void)aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_jrn);
        }
        goto unlock;
    }

    /* ======== COMMIT POINT ======== */
    if (job_state_ptr) *job_state_ptr = Z52_ASSET_JOB_COMMITTING;

    /* Step 2: Isolate official file Sxx.<EXT> -> Sxx.DEL (never directly unlink sole copy!) */
    rc = aio_rename_same_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_off, p_del);
    if (rc != Z52_ASSET_OK) {
        if (aio_check_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, 1) == Z52_ASSET_OK) {
            (void)aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_jrn);
        }
        goto unlock;
    }

    /* Step 3: Re-verify volume, unlink Sxx.DEL first, then Sxx.JRN ONLY if DEL unlink succeeded */
    if (aio_check_vol(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, 1) == Z52_ASSET_OK) {
        if (aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_del) == Z52_ASSET_OK) {
            (void)aio_unlink_file(io, sdrv, gen, slot_ref->cid, slot_ref->has_cid, p_jrn);
        }
    }

    ctx->txn_commits++;

    if (spec->on_committed) {
        if (spec->on_committed(Z52_ASSET_OP_DELETE, slot_ref, NULL, spec->feat_ctx) != 0) {
            rc = Z52_ASSET_ERR_COMMITTED_STALE;
            goto unlock;
        }
    }

unlock:
    if (rc != Z52_ASSET_OK && rc != Z52_ASSET_ERR_COMMITTED_STALE) {
        ctx->txn_failures++;
    }
    as_release_write_lock(ctx);
    return rc;
}

int32_t z52_asset_exec_delete(
    z52_asset_svc_ctx_t    *ctx,
    const z52_asset_spec_t *spec,
    const z52_slot_ref_t   *slot_ref,
    const z52_asset_io_t   *io,
    uint8_t                *verify_buf,
    uint32_t                verify_cap) {
    return as_exec_delete_inner(ctx, spec, slot_ref, io, verify_buf, verify_cap, NULL, NULL);
}

/* ---- Single-Owner card_cfg + Rolling Witness + 128-bit SD CID Recovery ---- */

static z52_card_cfg_ctx_t *as_get_cfg_ctx(const z52_asset_io_t *io) {
    if (io && io->cfg_ctx) return io->cfg_ctx;
#if !defined(Z52_ASSET_SVC_HOST_STANDALONE) && defined(Z52_RAM_CARD_CFG_VA)
    return z52_card_cfg_global();
#else
    return NULL;
#endif
}

static const z52_card_cfg_io_t *as_get_cfg_io(const z52_asset_io_t *io) {
    return io ? io->cfg_io : NULL;
}

static int32_t z52_asset_cfg_sync_locked(z52_asset_svc_ctx_t *ctx, const z52_asset_io_t *io);

static int32_t z52_asset_cfg_ensure_loaded_locked(z52_asset_svc_ctx_t *ctx, const z52_asset_io_t *io) {
    z52_card_cfg_ctx_t *cfg = as_get_cfg_ctx(io);
    if (!cfg) return Z52_ASSET_ERR_UNSUPPORTED;
    const z52_card_cfg_io_t *cio = as_get_cfg_io(io);

    /* Fast path: already bound to live session -> zero SD I/O and never wipes dirty RAM */
    if (ctx->cfg_loaded &&
        cfg->magic == Z52_CARD_CFG_CTX_MAGIC &&
        cfg->status != Z52_CARD_CFG_ST_UNBOUND &&
        cfg->status != Z52_CARD_CFG_ST_STALE_MOUNT) {
        if (z52_card_cfg_check_session(cfg, cio) == Z52_CARD_CFG_OK) {
            return Z52_ASSET_OK;
        }
        ctx->cfg_loaded = 0u;
    }

    if (aio_is_recording(io)) {
        return Z52_ASSET_ERR_RECORDING;
    }

    int32_t lrc;
    if (io && io->patch_drive != '\0' && (io->patch_mount_gen & 1u) != 0u) {
        lrc = z52_card_cfg_load(cfg, io->patch_drive, io->patch_mount_gen, cio);
    } else {
        lrc = z52_card_cfg_load_from_loader(cfg, cio);
    }
    if (lrc != Z52_CARD_CFG_OK) {
        ctx->cfg_loaded = 0u;
        return Z52_ASSET_ERR_STALE_MOUNT;
    }
    ctx->cfg_loaded = 1u;
    return Z52_ASSET_OK;
}

int32_t z52_asset_cfg_flush_if_dirty(z52_asset_svc_ctx_t *ctx, const z52_asset_io_t *io) {
    if (!ctx || !ctx->cfg_loaded || aio_is_recording(io)) return Z52_ASSET_OK;
    if (!z52_asset_cfg_try_lock(ctx)) return Z52_ASSET_OK;
    int32_t rc = Z52_ASSET_OK;
    z52_card_cfg_ctx_t *cfg = as_get_cfg_ctx(io);
    if (ctx->cfg_loaded && cfg && cfg->magic == Z52_CARD_CFG_CTX_MAGIC && cfg->dirty) {
        /* Only auto-flush recording-deferred or fresh dirty commits in LiveView ticks;
         * hard media failures (ERR_IO / ERR_VERIFY / ERR_LOCKED on write-protected, full,
         * or read-only media) must not spin at 140 Hz. Explicit UI commits still retry. */
        if (cfg->last_error == Z52_CARD_CFG_OK ||
            cfg->last_error == Z52_CARD_CFG_ERR_RECORDING) {
            rc = z52_asset_cfg_sync_locked(ctx, io);
        }
    }
    z52_asset_cfg_unlock(ctx);
    return rc;
}

int32_t z52_asset_cfg_ensure_loaded(z52_asset_svc_ctx_t *ctx, const z52_asset_io_t *io) {
    if (!ctx) return Z52_ASSET_ERR_ARG;
    z52_asset_svc_init(ctx);
    if (!as_cfg_lock_wait(ctx)) return Z52_ASSET_ERR_BUSY;
    int32_t rc = z52_asset_cfg_ensure_loaded_locked(ctx, io);
    z52_asset_cfg_unlock(ctx);
    return rc;
}

int32_t z52_asset_cfg_commit_u8(
    z52_asset_svc_ctx_t  *ctx,
    uint16_t              key_id,
    uint8_t               val,
    const z52_asset_io_t *io) {
    if (!ctx || key_id == 0u) return Z52_ASSET_ERR_ARG;
    z52_asset_svc_init(ctx);
    if (!as_cfg_lock_wait(ctx)) return Z52_ASSET_ERR_BUSY;

    int32_t rc = z52_asset_cfg_ensure_loaded_locked(ctx, io);
    if (rc == Z52_ASSET_OK) {
        z52_card_cfg_ctx_t *cfg = as_get_cfg_ctx(io);
        if (!cfg) {
            rc = Z52_ASSET_ERR_UNSUPPORTED;
        } else if (cfg->drive == (uint8_t)'Q') {
            rc = Z52_ASSET_ERR_READONLY;
        } else {
            int32_t src = z52_card_cfg_set_u8(cfg, key_id, val);
            if (src == Z52_CARD_CFG_ERR_LOCKED) {
                rc = Z52_ASSET_ERR_READONLY;
            } else if (src != Z52_CARD_CFG_OK) {
                rc = Z52_ASSET_ERR_IO;
            } else {
                cfg->last_error = Z52_CARD_CFG_OK;
                rc = z52_asset_cfg_sync_locked(ctx, io);
            }
        }
    }
    z52_asset_cfg_unlock(ctx);
    return rc;
}

static int32_t z52_asset_cfg_sync_locked(z52_asset_svc_ctx_t *ctx, const z52_asset_io_t *io) {
    if (!ctx) return Z52_ASSET_ERR_ARG;
    z52_card_cfg_ctx_t *cfg = as_get_cfg_ctx(io);
    if (!cfg) return Z52_ASSET_ERR_UNSUPPORTED;
    const z52_card_cfg_io_t *cio = as_get_cfg_io(io);

    /* Lazy single-owner load bound strictly to patch source volume */
    if (!ctx->cfg_loaded || cfg->magic != Z52_CARD_CFG_CTX_MAGIC ||
        cfg->status == Z52_CARD_CFG_ST_UNBOUND ||
        cfg->status == Z52_CARD_CFG_ST_STALE_MOUNT) {
        int32_t lrc;
        if (io && io->patch_drive != '\0' && (io->patch_mount_gen & 1u) != 0u) {
            lrc = z52_card_cfg_load(cfg, io->patch_drive, io->patch_mount_gen, cio);
        } else {
            lrc = z52_card_cfg_load_from_loader(cfg, cio);
        }
        if (lrc == Z52_CARD_CFG_OK) {
            ctx->cfg_loaded = 1u;
        } else {
            return Z52_ASSET_ERR_STALE_MOUNT;
        }
    }

    int32_t s_rc = z52_card_cfg_check_session(cfg, cio);
    if (s_rc != Z52_CARD_CFG_OK) {
        ctx->cfg_loaded = 0u;
        return Z52_ASSET_ERR_STALE_MOUNT;
    }

    if (cfg->dirty) {
        if (aio_is_recording(io)) {
            cfg->last_error = Z52_CARD_CFG_ERR_RECORDING;
            ctx->cfg_pending_commits++;
            return Z52_ASSET_ERR_RECORDING;
        }
        int32_t crc = z52_card_cfg_commit(cfg, cio);
        if (crc == Z52_CARD_CFG_ERR_RECORDING) {
            ctx->cfg_pending_commits++;
            return Z52_ASSET_ERR_RECORDING;
        }
        if (crc == Z52_CARD_CFG_ERR_STALE_MOUNT) {
            ctx->cfg_loaded = 0u;
            return Z52_ASSET_ERR_STALE_MOUNT;
        }
        if (crc != Z52_CARD_CFG_OK) {
            return Z52_ASSET_ERR_IO;
        }
    }
    return Z52_ASSET_OK;
}

static uint32_t as_rec_crc(const z52_asset_recovery_rec_t *r) {
    return z52_crc32(r, (uint32_t)offsetof(z52_asset_recovery_rec_t, rec_crc32));
}

int32_t z52_asset_confirm_selection(
    z52_asset_svc_ctx_t      *ctx,
    const z52_asset_spec_t   *spec,
    char                      drive,
    uint32_t                  expected_gen,
    uint32_t                  slot,
    uint8_t                   prev_snor_witness,
    const z52_asset_io_t     *io,
    uint8_t                  *work_buf,
    uint32_t                  work_cap,
    uint8_t                  *out_new_witness,
    z52_asset_file_meta_t    *out_meta,
    z52_asset_recovery_rec_t *out_rec) {
    if (!ctx || !spec || !work_buf || work_cap == 0u || !out_new_witness) {
        return Z52_ASSET_ERR_ARG;
    }
    z52_asset_svc_init(ctx);
    if (slot < spec->slot_min || slot > spec->slot_max) return Z52_ASSET_ERR_UNSUPPORTED;
    char drv = z52_browse_norm_drive(drive);
    if (drv == '\0' || (expected_gen & 1u) == 0u) return Z52_ASSET_ERR_STALE_MOUNT;

    /* Refuse activating a slot while a managed write is in progress on it */
    if (z52_asset_is_slot_write_locked(ctx, spec->asset_class, slot, drv)) {
        return Z52_ASSET_ERR_BUSY;
    }

    uint8_t cid[16];
    uint8_t has_cid = (uint8_t)aio_read_cid(io, drv, cid);
    uint32_t got_len = 0u;
    z52_asset_file_meta_t meta;
    int32_t rrc = z52_asset_read_slot_file(
        spec, drv, expected_gen, slot, io, work_buf, work_cap, &got_len, &meta);
    if (rrc != Z52_ASSET_OK) return rrc;

    /* Verify CID did not change across read */
    if (aio_check_vol(io, drv, expected_gen, cid, has_cid, 0) != Z52_ASSET_OK) {
        return Z52_ASSET_ERR_STALE_MOUNT;
    }

    uint8_t new_w = z52_asset_next_witness(prev_snor_witness);
    if (spec->asset_class <= Z52_ASSET_CLASS_MAX) {
        ctx->last_witness[spec->asset_class] = new_w;
    }
    *out_new_witness = new_w;

    z52_asset_recovery_rec_t rec;
    as_zero(&rec, (uint32_t)sizeof(rec));
    rec.magic         = Z52_ASSET_REC_MAGIC;
    rec.version       = Z52_ASSET_REC_VERSION;
    rec.asset_class   = spec->asset_class;
    rec.slot          = (uint8_t)slot;
    rec.snor_witness  = new_w;
    rec.drive         = drv;
    rec.flags         = has_cid ? Z52_ASSET_REC_F_HAS_CID : 0u;
    rec.selection_ver = __atomic_fetch_add(&ctx->next_selection_ver, 1u, __ATOMIC_RELAXED);
    rec.full_crc32    = meta.full_crc32;
    rec.payload_crc32 = meta.payload_crc32;
    rec.file_size     = meta.file_size;
    rec.header_crc32  = meta.header_crc32;
    if (has_cid) as_copy(rec.cid, cid, 16u);
    rec.name_hash     = meta.name_hash;
    rec.rec_crc32     = as_rec_crc(&rec);

    if (out_meta) *out_meta = meta;
    if (out_rec) *out_rec = rec;

    /* Update single-owner card_cfg (strictly locked to patch source volume, NEVER cross-written) */
    z52_card_cfg_ctx_t *cfg = as_get_cfg_ctx(io);
    if (!cfg || spec->cfg_key_id == 0u) {
        return Z52_ASSET_SEL_PENDING_CFG;
    }
    if (!as_cfg_lock_wait(ctx)) {
        return Z52_ASSET_SEL_PENDING_CFG;
    }
    int32_t sel_rc = Z52_ASSET_SEL_PENDING_CFG;
    int32_t sync_rc = z52_asset_cfg_sync_locked(ctx, io);
    if (sync_rc == Z52_ASSET_OK || sync_rc == Z52_ASSET_ERR_RECORDING) {
        if (z52_card_cfg_set_bytes(cfg, spec->cfg_key_id, &rec, (uint32_t)sizeof(rec)) == Z52_CARD_CFG_OK) {
            int32_t commit_rc = z52_asset_cfg_sync_locked(ctx, io);
            sel_rc = (commit_rc == Z52_ASSET_OK) ? Z52_ASSET_SEL_OK : Z52_ASSET_SEL_PENDING_CFG;
        }
    }
    z52_asset_cfg_unlock(ctx);
    return sel_rc;
}

int32_t z52_asset_clear_selection(
    z52_asset_svc_ctx_t    *ctx,
    const z52_asset_spec_t *spec,
    const z52_asset_io_t   *io) {
    if (!ctx || !spec) return Z52_ASSET_ERR_ARG;
    z52_asset_svc_init(ctx);
    if (spec->asset_class <= Z52_ASSET_CLASS_MAX) {
        ctx->last_witness[spec->asset_class] = 0u;
    }
    z52_card_cfg_ctx_t *cfg = as_get_cfg_ctx(io);
    if (!cfg || spec->cfg_key_id == 0u) return Z52_ASSET_OK;
    if (!as_cfg_lock_wait(ctx)) return Z52_ASSET_SEL_PENDING_CFG;
    int32_t sel_rc = Z52_ASSET_SEL_PENDING_CFG;
    int32_t sync_rc = z52_asset_cfg_sync_locked(ctx, io);
    if (sync_rc == Z52_ASSET_OK || sync_rc == Z52_ASSET_ERR_RECORDING) {
        /* Overwrite TLV with zero-length bytes (clears old record when card_cfg commits) */
        (void)z52_card_cfg_set_bytes(cfg, spec->cfg_key_id, NULL, 0u);
        int32_t crc = z52_asset_cfg_sync_locked(ctx, io);
        sel_rc = (crc == Z52_ASSET_OK) ? Z52_ASSET_SEL_OK : Z52_ASSET_SEL_PENDING_CFG;
    }
    z52_asset_cfg_unlock(ctx);
    return sel_rc;
}

int32_t z52_asset_recover_selection(
    z52_asset_svc_ctx_t    *ctx,
    const z52_asset_spec_t *spec,
    uint32_t                snor_slot,
    uint8_t                 snor_witness,
    const z52_asset_io_t   *io,
    uint8_t                *work_buf,
    uint32_t                work_cap,
    char                   *out_drive,
    uint32_t               *out_mount_gen,
    uint8_t                 out_cid[16],
    uint8_t                *out_has_cid,
    uint32_t               *out_len,
    z52_asset_file_meta_t  *out_meta) {
    if (!ctx || !spec || !work_buf || work_cap == 0u) return Z52_ASSET_RECOVER_RESELECT;
    z52_asset_svc_init(ctx);
    if (snor_slot < spec->slot_min || snor_slot > spec->slot_max) {
        return Z52_ASSET_RECOVER_RESELECT;
    }
    if (aio_is_recording(io)) {
        return Z52_ASSET_RECOVER_PENDING;
    }

    /* Collect all currently online drives */
    char drives[4];
    uint32_t gens[4];
    uint32_t dcnt = 0u;
    uint32_t qgen = aio_mount_gen(io, 'Q');
    if ((qgen & 1u) != 0u) {
        drives[dcnt] = 'Q';
        gens[dcnt]   = qgen;
        dcnt++;
    }
    uint32_t mcnt = aio_drive_count(io);
    for (uint32_t i = 0u; i < mcnt && dcnt < 4u; i++) {
        char d = aio_drive_at(io, i);
        if (d == '\0' || d == 'Q') continue;
        uint32_t g = aio_mount_gen(io, d);
        if ((g & 1u) != 0u) {
            drives[dcnt] = d;
            gens[dcnt]   = g;
            dcnt++;
        }
    }
    if (dcnt == 0u) {
        /* No card mounted yet -> stay pending, do NOT apply or discard */
        return Z52_ASSET_RECOVER_PENDING;
    }

    /* Witness 0 means legacy SNOR or explicitly cleared -> cannot confirm cross-boot identity! */
    if (snor_witness == 0u) {
        return Z52_ASSET_RECOVER_RESELECT;
    }

    /* Load single-owner card_cfg and snapshot paired recovery record under cfg_lock
     * (released BEFORE slow SD slot-file streaming verification). */
    z52_card_cfg_ctx_t *cfg = as_get_cfg_ctx(io);
    if (!cfg || spec->cfg_key_id == 0u) {
        return Z52_ASSET_RECOVER_RESELECT;
    }
    if (!as_cfg_lock_wait(ctx)) {
        return Z52_ASSET_RECOVER_PENDING;
    }
    int32_t sync_rc = z52_asset_cfg_sync_locked(ctx, io);
    uint32_t cfg_status = cfg->status;
    z52_asset_recovery_rec_t rec;
    uint32_t rlen = 0u;
    as_zero(&rec, (uint32_t)sizeof(rec));
    int32_t get_rc = Z52_CARD_CFG_ERR_NOT_FOUND;
    if (sync_rc == Z52_ASSET_OK &&
        cfg_status != Z52_CARD_CFG_ST_ALL_CORRUPT &&
        cfg_status != Z52_CARD_CFG_ST_UNSUPPORTED &&
        cfg_status != Z52_CARD_CFG_ST_EMPTY) {
        get_rc = z52_card_cfg_get_bytes(cfg, spec->cfg_key_id, &rec, (uint32_t)sizeof(rec), &rlen);
    }
    z52_asset_cfg_unlock(ctx);

    if (sync_rc == Z52_ASSET_ERR_RECORDING) {
        return Z52_ASSET_RECOVER_PENDING;
    }
    if (sync_rc != Z52_ASSET_OK) {
        return Z52_ASSET_RECOVER_RESELECT;
    }
    if (cfg_status == Z52_CARD_CFG_ST_ALL_CORRUPT ||
        cfg_status == Z52_CARD_CFG_ST_UNSUPPORTED ||
        cfg_status == Z52_CARD_CFG_ST_EMPTY) {
        return Z52_ASSET_RECOVER_RESELECT;
    }
    if (get_rc != Z52_CARD_CFG_OK || rlen != (uint32_t)sizeof(rec)) {
        return Z52_ASSET_RECOVER_RESELECT;
    }

    /* Strict cross-card stale-CFG & integrity validation */
    if (rec.magic != Z52_ASSET_REC_MAGIC ||
        rec.version != Z52_ASSET_REC_VERSION ||
        rec.rec_crc32 != as_rec_crc(&rec) ||
        rec.asset_class != spec->asset_class ||
        (uint32_t)rec.slot != snor_slot ||
        rec.snor_witness != snor_witness ||
        rec.file_size < 64u) {
        return Z52_ASSET_RECOVER_RESELECT;
    }

    /* Phase 1: Stream-probe EVERY online drive to find a UNIQUE verified candidate (zero buffer clobber!) */
    char rel[Z52_FILE_REF_PATH_MAX];
    if (z52_asset_format_slot_rel(spec->lib_dir, snor_slot, spec->ext, rel, sizeof(rel)) != Z52_ASSET_OK) {
        return Z52_ASSET_RECOVER_RESELECT;
    }

    uint32_t match_count = 0u;
    char     win_drive   = '\0';
    uint32_t win_gen     = 0u;
    uint8_t  win_cid[16];
    uint8_t  win_has_cid = 0u;
    as_zero(win_cid, 16u);

    int rec_has_cid = (rec.flags & Z52_ASSET_REC_F_HAS_CID) ? 1 : 0;

    for (uint32_t i = 0u; i < dcnt; i++) {
        char d = drives[i];
        uint32_t g = gens[i];
        uint8_t lcid[16];
        uint8_t lhas_cid = (uint8_t)aio_read_cid(io, d, lcid);

        if (rec_has_cid) {
            /* Hardware SD CID must match 128-bit exactly (handles physical A<->B slot swap!) */
            if (!lhas_cid || !as_bytes_eq(lcid, rec.cid, 16u)) {
                continue;
            }
        }
        uint32_t fsz = 0u, fcrc = 0u, hcrc = 0u;
        if (as_stream_verify_file(io, d, g, lcid, lhas_cid, rel, NULL, 0u, &fsz, &fcrc, &hcrc) != Z52_ASSET_OK) {
            continue;
        }
        if (fsz != rec.file_size || fcrc != rec.full_crc32 || hcrc != rec.header_crc32) {
            continue;
        }
        match_count++;
        win_drive   = d;
        win_gen     = g;
        win_has_cid = lhas_cid;
        if (lhas_cid) as_copy(win_cid, lcid, 16u);
    }

    /* Ambiguous (multiple cards match identical digest without distinct CID) or missing -> RESELECT! */
    if (match_count != 1u) {
        return Z52_ASSET_RECOVER_RESELECT;
    }
    /* Without hardware CID, moving to a different drive letter cannot confirm same physical card */
    if (!rec_has_cid && win_drive != rec.drive) {
        return Z52_ASSET_RECOVER_RESELECT;
    }

    /* Phase 2: Load & fully decode the unique winner into work_buf and re-verify every identity field */
    uint32_t got_len = 0u;
    z52_asset_file_meta_t meta;
    if (z52_asset_read_slot_file(spec, win_drive, win_gen, snor_slot, io, work_buf, work_cap, &got_len, &meta) != Z52_ASSET_OK) {
        return Z52_ASSET_RECOVER_RESELECT;
    }
    if (got_len != rec.file_size ||
        meta.full_crc32 != rec.full_crc32 ||
        meta.header_crc32 != rec.header_crc32 ||
        meta.payload_crc32 != rec.payload_crc32 ||
        meta.name_hash != rec.name_hash) {
        return Z52_ASSET_RECOVER_RESELECT;
    }
    if (aio_check_vol(io, win_drive, win_gen, win_cid, win_has_cid, 0) != Z52_ASSET_OK) {
        return Z52_ASSET_RECOVER_RESELECT;
    }

    if (out_drive) *out_drive = win_drive;
    if (out_mount_gen) *out_mount_gen = win_gen;
    if (out_cid) as_copy(out_cid, win_cid, 16u);
    if (out_has_cid) *out_has_cid = win_has_cid;
    if (out_len) *out_len = got_len;
    if (out_meta) *out_meta = meta;
    return Z52_ASSET_RECOVER_OK;
}

/* ---- Async Request Slot & Page-Exit Isolation (ZERO UI pointers!) ---- */

int32_t z52_asset_job_submit(
    z52_asset_svc_ctx_t    *ctx,
    uint32_t                session_gen,
    uint32_t                page_gen,
    uint8_t                 op,
    const z52_file_ref_t   *file_ref,
    const z52_slot_ref_t   *slot_ref,
    uint32_t                option_val,
    uint32_t               *out_req_id) {
    if (!ctx || !slot_ref || !out_req_id) return Z52_ASSET_ERR_ARG;
    if (op != Z52_ASSET_OP_IMPORT && op != Z52_ASSET_OP_REPLACE && op != Z52_ASSET_OP_DELETE) {
        return Z52_ASSET_ERR_ARG;
    }
    if (op != Z52_ASSET_OP_DELETE && !file_ref) return Z52_ASSET_ERR_ARG;
    z52_asset_svc_init(ctx);

    if (ctx->job.state == Z52_ASSET_JOB_ACCEPTED ||
        ctx->job.state == Z52_ASSET_JOB_RUNNING ||
        ctx->job.state == Z52_ASSET_JOB_COMMITTING) {
        return Z52_ASSET_ERR_BUSY;
    }

    as_zero(&ctx->job, (uint32_t)sizeof(ctx->job));
    uint32_t rid = ctx->next_req_id++;
    if (rid == 0u) rid = ctx->next_req_id++;
    ctx->job.req_id      = rid;
    ctx->job.session_gen = session_gen;
    ctx->job.page_gen    = page_gen;
    ctx->job.state       = Z52_ASSET_JOB_ACCEPTED;
    ctx->job.op          = op;
    ctx->job.cancel_req  = 0u;
    ctx->job.consumed    = 0u;
    ctx->job.option_val  = option_val;
    ctx->job.result_code = Z52_ASSET_OK;
    if (file_ref) as_copy(&ctx->job.file_ref, file_ref, (uint32_t)sizeof(ctx->job.file_ref));
    as_copy(&ctx->job.slot_ref, slot_ref, (uint32_t)sizeof(ctx->job.slot_ref));

    *out_req_id = rid;
    return Z52_ASSET_OK;
}

int32_t z52_asset_job_run_step(
    z52_asset_svc_ctx_t    *ctx,
    const z52_asset_spec_t *spec,
    const z52_asset_io_t   *io,
    uint8_t                *work_buf,
    uint32_t                work_cap,
    uint8_t                *verify_buf,
    uint32_t                verify_cap,
    z52_asset_file_meta_t  *out_meta) {
    if (!ctx || !spec) return Z52_ASSET_ERR_ARG;
    z52_asset_svc_init(ctx);
    if (ctx->job.state != Z52_ASSET_JOB_ACCEPTED) return Z52_ASSET_ERR_ARG;

    ctx->job.state = Z52_ASSET_JOB_RUNNING;
    int32_t rc;
    if (ctx->job.op == Z52_ASSET_OP_DELETE) {
        rc = as_exec_delete_inner(
            ctx, spec, &ctx->job.slot_ref, io, verify_buf, verify_cap,
            &ctx->job.cancel_req, &ctx->job.state);
    } else {
        rc = as_exec_import_replace_inner(
            ctx, spec, &ctx->job.file_ref, &ctx->job.slot_ref, ctx->job.option_val, io,
            work_buf, work_cap, verify_buf, verify_cap,
            &ctx->job.cancel_req, &ctx->job.state, out_meta);
    }
    ctx->job.result_code = rc;
    ctx->job.state       = Z52_ASSET_JOB_DONE;
    return rc;
}

int z52_asset_job_request_cancel(z52_asset_svc_ctx_t *ctx, uint32_t req_id) {
    if (!ctx || ctx->magic != Z52_ASSET_SVC_MAGIC || req_id == 0u) return 0;
    if (ctx->job.req_id != req_id) return 0;
    /* Cancel is ONLY honored strictly before the commit point! */
    if (ctx->job.state == Z52_ASSET_JOB_ACCEPTED || ctx->job.state == Z52_ASSET_JOB_RUNNING) {
        ctx->job.cancel_req = 1u;
        return 1;
    }
    return 0;
}

int z52_asset_job_poll_completion(
    z52_asset_svc_ctx_t *ctx,
    uint32_t             req_id,
    uint32_t             session_gen,
    uint32_t             page_gen,
    int32_t             *out_rc) {
    if (!ctx || ctx->magic != Z52_ASSET_SVC_MAGIC || req_id == 0u) return 0;
    if (ctx->job.state != Z52_ASSET_JOB_DONE || ctx->job.consumed != 0u) return 0;
    if (ctx->job.req_id != req_id) return 0;
    if (ctx->job.session_gen != session_gen || ctx->job.page_gen != page_gen) {
        /* Caller page already exited or changed session -> drop stale delivery safely */
        return 0;
    }
    ctx->job.consumed = 1u;
    if (out_rc) *out_rc = ctx->job.result_code;
    return 1;
}
