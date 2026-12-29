#include "pcnnp_cfg.h"
#include "z52_crc32.h"
#ifndef Z52_PCNNP_CFG_HOST_STANDALONE
#include "z52_cam_state.h"
#include "z52_fs.h"
#include "z52_loader.h"
#endif

static void pcfg_zero(void *dst, uint32_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (uint32_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static void pcfg_copy(void *dst, const void *src, uint32_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0u; i < n; ++i) {
        d[i] = s[i];
    }
}

static int pcfg_eq(const uint8_t *a, const uint8_t *b, uint32_t n) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

static uint16_t pcfg_rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}

static uint32_t pcfg_rd32(const uint8_t *p) {
    return (uint32_t)p[0]
        | ((uint32_t)p[1] << 8u)
        | ((uint32_t)p[2] << 16u)
        | ((uint32_t)p[3] << 24u);
}

static void pcfg_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
    p[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

static int pcfg_has_nul(const char *s, uint32_t cap) {
    for (uint32_t i = 0u; i < cap; ++i) {
        if (s[i] == '\0') return 1;
    }
    return 0;
}

static uint32_t pcfg_io_mount_gen(const z52_pcnnp_cfg_io_t *io, char drive) {
    if (io && io->mount_gen) return io->mount_gen(io->user, drive);
#ifndef Z52_PCNNP_CFG_HOST_STANDALONE
    return z52_fs_mount_gen(drive);
#else
    (void)drive;
    return 0u;
#endif
}

static int pcfg_io_is_recording(const z52_pcnnp_cfg_io_t *io) {
    if (io && io->is_recording) return io->is_recording(io->user);
#ifndef Z52_PCNNP_CFG_HOST_STANDALONE
    return z52_cam_is_recording();
#else
    return 0;
#endif
}

static int32_t pcfg_io_mkdir_p(
    const z52_pcnnp_cfg_io_t *io, char drive, uint32_t expected_gen, const char *rel_dir) {
    if (io && io->mkdir_p) return io->mkdir_p(io->user, drive, expected_gen, rel_dir);
#ifndef Z52_PCNNP_CFG_HOST_STANDALONE
    (void)expected_gen;
    return z52_fs_mkdir_p(rel_dir, drive);
#else
    (void)drive; (void)expected_gen; (void)rel_dir;
    return Z52_PCNNP_CFG_ERR_IO;
#endif
}

static int32_t pcfg_io_read_gen(
    const z52_pcnnp_cfg_io_t *io, char drive, uint32_t expected_gen,
    const char *rel_path, void *dst, uint32_t max_len, uint32_t *out_len) {
    if (io && io->read_file_gen) {
        return io->read_file_gen(io->user, drive, expected_gen, rel_path, dst, max_len, out_len);
    }
#ifndef Z52_PCNNP_CFG_HOST_STANDALONE
    return z52_fs_read_file_gen(drive, expected_gen, rel_path, dst, max_len, out_len);
#else
    (void)drive; (void)expected_gen; (void)rel_path; (void)dst; (void)max_len; (void)out_len;
    return Z52_PCNNP_CFG_ERR_IO;
#endif
}

static int32_t pcfg_io_write_gen(
    const z52_pcnnp_cfg_io_t *io, char drive, uint32_t expected_gen,
    const char *rel_path, const void *src, uint32_t len) {
    if (io && io->write_file_gen) {
        return io->write_file_gen(io->user, drive, expected_gen, rel_path, src, len);
    }
#ifndef Z52_PCNNP_CFG_HOST_STANDALONE
    return z52_fs_write_file_gen(drive, expected_gen, rel_path, src, len);
#else
    (void)drive; (void)expected_gen; (void)rel_path; (void)src; (void)len;
    return Z52_PCNNP_CFG_ERR_IO;
#endif
}

static int pcfg_is_missing_rc(const z52_pcnnp_cfg_io_t *io, int32_t rc) {
    if (!io) {
#ifndef Z52_PCNNP_CFG_HOST_STANDALONE
        return (rc == Z52_FS_ERR_OPEN || rc == Z52_FS_ERR_STAT || rc == Z52_FS_ERR_NOT_MOUNTED);
#else
        return 0;
#endif
    }
    return (rc == Z52_ASSET_ERR_NOT_FOUND);
}

static int pcfg_is_recording_rc(
    const z52_pcnnp_cfg_io_t *io, char drive, uint32_t expected_gen, int32_t rc) {
    if (io && rc == Z52_PCNNP_CFG_ERR_RECORDING) return 1;
    if (rc == (-8) && pcfg_io_is_recording(io) && pcfg_io_mount_gen(io, drive) == expected_gen) {
        return 1;
    }
    return 0;
}

static int pcfg_is_stale_rc(const z52_pcnnp_cfg_io_t *io, int32_t rc) {
    if (!io) {
#ifndef Z52_PCNNP_CFG_HOST_STANDALONE
        return (rc == Z52_FS_ERR_STALE_MOUNT);
#else
        return 0;
#endif
    }
    return (rc == Z52_PCNNP_CFG_ERR_STALE_MOUNT || rc == (-8));
}

void z52_pcnnp_cfg_init_defaults(z52_pcnnp_cfg_record_t *rec) {
    if (!rec) return;
    pcfg_zero(rec, (uint32_t)sizeof(*rec));
    rec->magic = Z52_PCNNP_CFG_MAGIC;
    rec->version = (uint16_t)Z52_PCNNP_CFG_VERSION;
    rec->sensitivity_mode = 0u; /* Stock / Mid */
    rec->auto_load = 1u;        /* Default ON */
    rec->seq = 0u;
    rec->active_mask = 0u;
}

void z52_pcnnp_cfg_session_init(z52_pcnnp_cfg_session_t *sess) {
    if (!sess) return;
    pcfg_zero(sess, (uint32_t)sizeof(*sess));
    sess->status = Z52_PCNNP_CFG_ST_UNLOADED;
    sess->active_slot = Z52_PCNNP_CFG_SLOT_NONE;
    sess->allow_overwrite = 1u;
    z52_pcnnp_cfg_init_defaults(&sess->rec);
}

uint32_t z52_pcnnp_cfg_calc_crc32(const uint8_t raw[Z52_PCNNP_CFG_BYTES]) {
    uint32_t crc = Z52_CRC32_INIT;
    /* Cover header fields [4..15] (version, mode, auto_load, seq, active_mask) */
    crc = z52_crc32_update(crc, raw + 4u, 12u);
    /* Cover reserved + slots + tail_pad [20..2047] */
    crc = z52_crc32_update(crc, raw + 20u, Z52_PCNNP_CFG_BYTES - 20u);
    return z52_crc32_final(crc);
}

int z52_pcnnp_cfg_seq_is_newer(uint32_t seq_a, uint32_t seq_b) {
    const uint32_t diff = seq_a - seq_b;
    return (diff != 0u && diff < 0x80000000u) ? 1 : 0;
}

static int pcfg_validate_slot_raw(const uint8_t *raw_slot) {
    const char drv = z52_browse_norm_drive((char)raw_slot[0]);
    if (drv == '\0') return 0;
    const uint32_t fsize = pcfg_rd32(raw_slot + 8u);
    const uint32_t hend  = pcfg_rd32(raw_slot + 12u);
    if (fsize < 64u || hend == 0u) return 0;
    const char *rel = (const char *)(raw_slot + 0x20u);
    const char *srel = (const char *)(raw_slot + 0x88u);
    if (!pcfg_has_nul(rel, Z52_PCNNP_CFG_REL_MAX) || rel[0] == '\0') return 0;
    if (!pcfg_has_nul(srel, Z52_PCNNP_CFG_SHORT_MAX)) return 0;
    char norm[Z52_PCNNP_CFG_REL_MAX];
    if (!z52_path_validate_rel(rel, norm, (uint32_t)sizeof(norm)) || norm[0] == '\0') {
        return 0;
    }
    if (srel[0] != '\0') {
        char snorm[Z52_PCNNP_CFG_SHORT_MAX];
        if (!z52_path_validate_rel(srel, snorm, (uint32_t)sizeof(snorm)) || snorm[0] == '\0') {
            return 0;
        }
    }
    return 1;
}

static int pcfg_validate_slot(const z52_pcnnp_cfg_slot_t *s) {
    return pcfg_validate_slot_raw((const uint8_t *)s);
}

int z52_pcnnp_cfg_decode_copy(
    const uint8_t *raw, uint32_t raw_len, z52_pcnnp_cfg_record_t *out_rec) {
    if (!raw || raw_len != Z52_PCNNP_CFG_BYTES) {
        return Z52_PCNNP_CFG_COPY_CORRUPT;
    }
    if (pcfg_rd32(raw + 0u) != Z52_PCNNP_CFG_MAGIC) {
        return Z52_PCNNP_CFG_COPY_CORRUPT;
    }
    /* Verify CRC32 BEFORE version so corrupted bytes never mimic UNSUPPORTED_VERSION. */
    const uint32_t stored_crc = pcfg_rd32(raw + 16u);
    if (z52_pcnnp_cfg_calc_crc32(raw) != stored_crc) {
        return Z52_PCNNP_CFG_COPY_CORRUPT;
    }
    const uint16_t ver = pcfg_rd16(raw + 4u);
    if (ver == 0u) {
        return Z52_PCNNP_CFG_COPY_CORRUPT;
    }
    if (ver != Z52_PCNNP_CFG_VERSION) {
        return Z52_PCNNP_CFG_COPY_UNSUPPORTED;
    }

    const uint8_t smode = raw[6];
    const uint8_t aload = raw[7];
    const uint32_t seq = pcfg_rd32(raw + 8u);
    const uint32_t amask = pcfg_rd32(raw + 12u);
    if (smode > 2u || aload > 1u || seq == 0u) {
        return Z52_PCNNP_CFG_COPY_CORRUPT;
    }
    if ((amask & ~((1u << Z52_PCNNP_CFG_SLOT_COUNT) - 1u)) != 0u) {
        return Z52_PCNNP_CFG_COPY_CORRUPT;
    }
    for (uint32_t s = 0u; s < Z52_PCNNP_CFG_SLOT_COUNT; ++s) {
        if ((amask & (1u << s)) != 0u) {
            if (!pcfg_validate_slot_raw(raw + 0x20u + s * (uint32_t)sizeof(z52_pcnnp_cfg_slot_t))) {
                return Z52_PCNNP_CFG_COPY_CORRUPT;
            }
        }
    }
    if (out_rec) {
        pcfg_copy(out_rec, raw, Z52_PCNNP_CFG_BYTES);
    }
    return Z52_PCNNP_CFG_COPY_VALID;
}

int32_t z52_pcnnp_cfg_encode_copy(
    const z52_pcnnp_cfg_record_t *rec, uint32_t seq, uint8_t out_raw[Z52_PCNNP_CFG_BYTES]) {
    if (!rec || !out_raw || seq == 0u) {
        return Z52_PCNNP_CFG_ERR_ARG;
    }
    if (rec->sensitivity_mode > 2u || rec->auto_load > 1u) {
        return Z52_PCNNP_CFG_ERR_ARG;
    }
    const uint32_t valid_mask = (1u << Z52_PCNNP_CFG_SLOT_COUNT) - 1u;
    if ((rec->active_mask & ~valid_mask) != 0u) {
        return Z52_PCNNP_CFG_ERR_ARG;
    }
    for (uint32_t s = 0u; s < Z52_PCNNP_CFG_SLOT_COUNT; ++s) {
        if ((rec->active_mask & (1u << s)) != 0u && !pcfg_validate_slot(&rec->slots[s])) {
            return Z52_PCNNP_CFG_ERR_ARG;
        }
    }

    pcfg_zero(out_raw, Z52_PCNNP_CFG_BYTES);
    pcfg_wr32(out_raw + 0u, Z52_PCNNP_CFG_MAGIC);
    out_raw[4] = (uint8_t)(Z52_PCNNP_CFG_VERSION & 0xFFu);
    out_raw[5] = (uint8_t)((Z52_PCNNP_CFG_VERSION >> 8u) & 0xFFu);
    out_raw[6] = rec->sensitivity_mode;
    out_raw[7] = rec->auto_load;
    pcfg_wr32(out_raw + 8u, seq);
    pcfg_wr32(out_raw + 12u, rec->active_mask);
    for (uint32_t s = 0u; s < Z52_PCNNP_CFG_SLOT_COUNT; ++s) {
        if ((rec->active_mask & (1u << s)) != 0u) {
            uint8_t *dst_slot = out_raw + 0x20u + s * (uint32_t)sizeof(z52_pcnnp_cfg_slot_t);
            pcfg_copy(dst_slot, &rec->slots[s], (uint32_t)sizeof(z52_pcnnp_cfg_slot_t));
            dst_slot[0] = (uint8_t)z52_browse_norm_drive((char)rec->slots[s].drive);
            dst_slot[2] = 0u;
            dst_slot[3] = 0u;
        }
    }
    pcfg_wr32(out_raw + 16u, z52_pcnnp_cfg_calc_crc32(out_raw));
    return Z52_PCNNP_CFG_OK;
}

int z52_pcnnp_cfg_resolve_volume(
    const z52_pcnnp_cfg_io_t *io, char *out_drive, uint32_t *out_gen) {
    if (!out_drive || !out_gen) return 0;
    *out_drive = '\0';
    *out_gen = 0u;

#ifndef Z52_PCNNP_CFG_HOST_STANDALONE
    volatile const z52_loader_ram_t *lram =
        (volatile const z52_loader_ram_t *)(uintptr_t)Z52_RAM_LOADER_VA;
    if (lram->st.magic == Z52_LOADER_MAGIC) {
        if (__atomic_load_n(&lram->st.loaded, __ATOMIC_ACQUIRE) == 0u) {
            return 0;
        }
        const char drv = z52_browse_norm_drive((char)(lram->patch_drive & 0xFFu));
        const uint32_t gen = lram->patch_mount_gen;
        if (!drv || !(gen & 1u)) return 0;
        if (pcfg_io_mount_gen(io, drv) != gen) return 0;
        *out_drive = drv;
        *out_gen = gen;
        return 1;
    }
#endif
    static const char k_drives[3] = {'Q', 'A', 'B'};
    for (uint32_t i = 0u; i < 3u; ++i) {
        const uint32_t gen = pcfg_io_mount_gen(io, k_drives[i]);
        if ((gen & 1u) != 0u) {
            *out_drive = k_drives[i];
            *out_gen = gen;
            return 1;
        }
    }
    return 0;
}

int32_t z52_pcnnp_cfg_load(
    z52_pcnnp_cfg_session_t *sess,
    char drive,
    uint32_t expected_gen,
    const z52_pcnnp_cfg_io_t *io,
    uint8_t *scratch_4k,
    uint32_t scratch_cap) {
    if (!sess || !scratch_4k || scratch_cap < Z52_PCNNP_CFG_SCRATCH_BYTES) {
        return Z52_PCNNP_CFG_ERR_ARG;
    }
    z52_pcnnp_cfg_session_init(sess);
    const char drv = z52_browse_norm_drive(drive);
    if (!drv || (expected_gen & 1u) == 0u || pcfg_io_mount_gen(io, drv) != expected_gen) {
        sess->status = Z52_PCNNP_CFG_ST_STALE_MOUNT;
        sess->last_error = Z52_PCNNP_CFG_ERR_STALE_MOUNT;
        return Z52_PCNNP_CFG_ERR_STALE_MOUNT;
    }

    sess->drive = drv;
    sess->bound_mount_gen = expected_gen;

    int copy_st[2] = { Z52_PCNNP_CFG_COPY_MISSING, Z52_PCNNP_CFG_COPY_MISSING };
    uint32_t copy_seq[2] = { 0u, 0u };
    uint8_t *bufs[2] = { scratch_4k, scratch_4k + Z52_PCNNP_CFG_BYTES };

    for (uint32_t i = 0u; i < 2u; ++i) {
        const char *cpath = (i == 0u) ? Z52_PCNNP_CFG_PATH_0 : Z52_PCNNP_CFG_PATH_1;
        uint32_t got = 0u;
        const int32_t rc = pcfg_io_read_gen(
            io, drv, expected_gen, cpath, bufs[i], Z52_PCNNP_CFG_BYTES, &got);
        if (pcfg_is_recording_rc(io, drv, expected_gen, rc)) {
            sess->last_error = Z52_PCNNP_CFG_ERR_RECORDING;
            return Z52_PCNNP_CFG_ERR_RECORDING;
        }
        if (pcfg_is_stale_rc(io, rc) || pcfg_io_mount_gen(io, drv) != expected_gen) {
            sess->status = Z52_PCNNP_CFG_ST_STALE_MOUNT;
            sess->allow_overwrite = 0u;
            sess->last_error = Z52_PCNNP_CFG_ERR_STALE_MOUNT;
            return Z52_PCNNP_CFG_ERR_STALE_MOUNT;
        }
        if (rc != 0) {
            copy_st[i] = pcfg_is_missing_rc(io, rc)
                ? Z52_PCNNP_CFG_COPY_MISSING
                : Z52_PCNNP_CFG_COPY_CORRUPT;
            continue;
        }
        copy_st[i] = z52_pcnnp_cfg_decode_copy(bufs[i], got, NULL);
        if (copy_st[i] == Z52_PCNNP_CFG_COPY_VALID) {
            copy_seq[i] = pcfg_rd32(bufs[i] + 8u);
        }
    }

    if (copy_st[0] == Z52_PCNNP_CFG_COPY_UNSUPPORTED ||
        copy_st[1] == Z52_PCNNP_CFG_COPY_UNSUPPORTED) {
        sess->status = Z52_PCNNP_CFG_ST_UNSUPPORTED;
        sess->active_slot = Z52_PCNNP_CFG_SLOT_NONE;
        sess->allow_overwrite = 0u;
        sess->last_error = Z52_PCNNP_CFG_ERR_LOCKED;
        return Z52_PCNNP_CFG_OK;
    }

    if (copy_st[0] == Z52_PCNNP_CFG_COPY_VALID && copy_st[1] == Z52_PCNNP_CFG_COPY_VALID) {
        const uint8_t pick = z52_pcnnp_cfg_seq_is_newer(copy_seq[1], copy_seq[0]) ? 1u : 0u;
        sess->status = Z52_PCNNP_CFG_ST_OK;
        sess->active_slot = pick;
        sess->active_seq = copy_seq[pick];
        sess->allow_overwrite = 1u;
        pcfg_copy(&sess->rec, bufs[pick], Z52_PCNNP_CFG_BYTES);
        sess->last_error = Z52_PCNNP_CFG_OK;
        return Z52_PCNNP_CFG_OK;
    }

    if (copy_st[0] == Z52_PCNNP_CFG_COPY_VALID || copy_st[1] == Z52_PCNNP_CFG_COPY_VALID) {
        const uint8_t pick = (copy_st[0] == Z52_PCNNP_CFG_COPY_VALID) ? 0u : 1u;
        sess->status = Z52_PCNNP_CFG_ST_SINGLE_COPY;
        sess->active_slot = pick;
        sess->active_seq = copy_seq[pick];
        sess->allow_overwrite = 1u;
        pcfg_copy(&sess->rec, bufs[pick], Z52_PCNNP_CFG_BYTES);
        sess->last_error = Z52_PCNNP_CFG_OK;
        return Z52_PCNNP_CFG_OK;
    }

    if (copy_st[0] == Z52_PCNNP_CFG_COPY_MISSING && copy_st[1] == Z52_PCNNP_CFG_COPY_MISSING) {
        sess->status = Z52_PCNNP_CFG_ST_EMPTY;
        sess->active_slot = Z52_PCNNP_CFG_SLOT_NONE;
        sess->active_seq = 0u;
        sess->allow_overwrite = 1u;
        sess->last_error = Z52_PCNNP_CFG_OK;
        return Z52_PCNNP_CFG_OK;
    }

    sess->status = Z52_PCNNP_CFG_ST_ALL_CORRUPT;
    sess->active_slot = Z52_PCNNP_CFG_SLOT_NONE;
    sess->active_seq = 0u;
    sess->allow_overwrite = 0u;
    sess->last_error = Z52_PCNNP_CFG_ERR_LOCKED;
    return Z52_PCNNP_CFG_OK;
}

int32_t z52_pcnnp_cfg_commit(
    z52_pcnnp_cfg_session_t *sess,
    const z52_pcnnp_cfg_io_t *io,
    uint8_t *scratch_4k,
    uint32_t scratch_cap) {
    if (!sess || !scratch_4k || scratch_cap < Z52_PCNNP_CFG_SCRATCH_BYTES) {
        return Z52_PCNNP_CFG_ERR_ARG;
    }
    if (!sess->allow_overwrite) {
        sess->last_error = Z52_PCNNP_CFG_ERR_LOCKED;
        return Z52_PCNNP_CFG_ERR_LOCKED;
    }
    if (pcfg_io_is_recording(io)) {
        sess->last_error = Z52_PCNNP_CFG_ERR_RECORDING;
        return Z52_PCNNP_CFG_ERR_RECORDING;
    }
    if (!sess->drive || (sess->bound_mount_gen & 1u) == 0u ||
        pcfg_io_mount_gen(io, sess->drive) != sess->bound_mount_gen) {
        sess->status = Z52_PCNNP_CFG_ST_STALE_MOUNT;
        sess->last_error = Z52_PCNNP_CFG_ERR_STALE_MOUNT;
        return Z52_PCNNP_CFG_ERR_STALE_MOUNT;
    }

    const int32_t mk_rc = pcfg_io_mkdir_p(io, sess->drive, sess->bound_mount_gen, Z52_PCNNP_CFG_DIR);
    if (mk_rc != 0) {
        if (pcfg_is_recording_rc(io, sess->drive, sess->bound_mount_gen, mk_rc)) {
            sess->last_error = Z52_PCNNP_CFG_ERR_RECORDING;
            return Z52_PCNNP_CFG_ERR_RECORDING;
        }
        if (pcfg_is_stale_rc(io, mk_rc) || pcfg_io_mount_gen(io, sess->drive) != sess->bound_mount_gen) {
            sess->status = Z52_PCNNP_CFG_ST_STALE_MOUNT;
            sess->last_error = Z52_PCNNP_CFG_ERR_STALE_MOUNT;
            return Z52_PCNNP_CFG_ERR_STALE_MOUNT;
        }
        sess->last_error = Z52_PCNNP_CFG_ERR_IO;
        return Z52_PCNNP_CFG_ERR_IO;
    }

    const uint8_t next_slot = (sess->active_slot == 0u) ? 1u : 0u;
    uint32_t next_seq = sess->active_seq + 1u;
    if (next_seq == 0u) next_seq = 1u;

    uint8_t *enc_buf = scratch_4k;
    uint8_t *rb_buf  = scratch_4k + Z52_PCNNP_CFG_BYTES;
    const int32_t erc = z52_pcnnp_cfg_encode_copy(&sess->rec, next_seq, enc_buf);
    if (erc != Z52_PCNNP_CFG_OK) {
        sess->last_error = erc;
        return erc;
    }

    const char *path = (next_slot == 0u) ? Z52_PCNNP_CFG_PATH_0 : Z52_PCNNP_CFG_PATH_1;
    const int32_t wrc = pcfg_io_write_gen(
        io, sess->drive, sess->bound_mount_gen, path, enc_buf, Z52_PCNNP_CFG_BYTES);
    if (wrc != 0) {
        if (pcfg_is_recording_rc(io, sess->drive, sess->bound_mount_gen, wrc)) {
            sess->last_error = Z52_PCNNP_CFG_ERR_RECORDING;
            return Z52_PCNNP_CFG_ERR_RECORDING;
        }
        if (pcfg_is_stale_rc(io, wrc) || pcfg_io_mount_gen(io, sess->drive) != sess->bound_mount_gen) {
            sess->status = Z52_PCNNP_CFG_ST_STALE_MOUNT;
            sess->last_error = Z52_PCNNP_CFG_ERR_STALE_MOUNT;
            return Z52_PCNNP_CFG_ERR_STALE_MOUNT;
        }
        sess->last_error = Z52_PCNNP_CFG_ERR_IO;
        return Z52_PCNNP_CFG_ERR_IO;
    }

    /* On real SD ('A'/'B') and all custom I/O backends, read back and verify exact bytes + CRC32.
     * On firmware QEMU read-only QSD ('Q' with default io == NULL), skip readback since QSD is RO. */
    const int skip_qemu_ro_rb = (io == NULL && sess->drive == 'Q');
    if (!skip_qemu_ro_rb) {
        uint32_t got = 0u;
        const int32_t rrc = pcfg_io_read_gen(
            io, sess->drive, sess->bound_mount_gen, path, rb_buf, Z52_PCNNP_CFG_BYTES, &got);
        if (pcfg_is_recording_rc(io, sess->drive, sess->bound_mount_gen, rrc)) {
            sess->last_error = Z52_PCNNP_CFG_ERR_RECORDING;
            return Z52_PCNNP_CFG_ERR_RECORDING;
        }
        if (pcfg_is_stale_rc(io, rrc) || pcfg_io_mount_gen(io, sess->drive) != sess->bound_mount_gen) {
            sess->status = Z52_PCNNP_CFG_ST_STALE_MOUNT;
            sess->last_error = Z52_PCNNP_CFG_ERR_STALE_MOUNT;
            return Z52_PCNNP_CFG_ERR_STALE_MOUNT;
        }
        if (rrc != 0 || got != Z52_PCNNP_CFG_BYTES ||
            !pcfg_eq(enc_buf, rb_buf, Z52_PCNNP_CFG_BYTES) ||
            z52_pcnnp_cfg_decode_copy(rb_buf, got, NULL) != Z52_PCNNP_CFG_COPY_VALID) {
            sess->last_error = Z52_PCNNP_CFG_ERR_VERIFY;
            return Z52_PCNNP_CFG_ERR_VERIFY;
        }
    }

    sess->active_slot = next_slot;
    sess->active_seq = next_seq;
    sess->rec.seq = next_seq;
    sess->rec.crc32 = pcfg_rd32(enc_buf + 16u);
    sess->status = Z52_PCNNP_CFG_ST_OK;
    sess->last_error = Z52_PCNNP_CFG_OK;
    return Z52_PCNNP_CFG_OK;
}
