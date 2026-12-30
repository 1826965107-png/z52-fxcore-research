#ifndef Z52_ASSET_SVC_H
#define Z52_ASSET_SVC_H

#include <stddef.h>
#include <stdint.h>
#include "z52_file_browse.h"
#include "z52_card_cfg.h"

/*
 * Pure-RO Managed Asset Service (UI v4 Phase 3A-3).
 *
 * Responsibilities (00_architecture.md & 03a3_assets.md):
 *   - SlotRef validation, in-use protection, and exclusive per-slot write lock.
 *   - P-FS-01 compliant two-phase managed file replace & delete (Sxx.TMP + Sxx.JRN + Sxx.BAK/DEL)
 *     with full readback verification and deterministic interrupted-transaction recovery.
 *   - Single-owner on-card configuration (z52_card_cfg_t) coordinator paired with SNOR rolling
 *     witness bits and 128-bit hardware SD CID to prevent cross-card / stale-CFG misapplication.
 *   - Async job slot with (req_id, session_gen, page_gen) token isolation and ZERO UI pointers.
 *   - ZERO dependency on runtime/ui/, runtime/codecs/, or features/; ZERO writable .data/.bss.
 */

#define Z52_ASSET_SVC_MAGIC         0x5A354153u /* "Z5AS" */
#define Z52_ASSET_SVC_MAGIC_INITING 0x494E4954u /* "INIT": transient SMP init sentinel */
#define Z52_ASSET_REC_MAGIC         0x5A354152u /* "Z5AR" */
#define Z52_ASSET_REC_VERSION       1u
#define Z52_ASSET_JRN_MAGIC         0x5A354A4Eu /* "Z5JN" */
#define Z52_ASSET_JRN_VERSION       1u

/* Asset classes */
#define Z52_ASSET_CLASS_NONE        0u
#define Z52_ASSET_CLASS_PHOTO_LUT   1u
#define Z52_ASSET_CLASS_VIDEO_LUT   2u
#define Z52_ASSET_CLASS_SHUTTER_SND 3u
#define Z52_ASSET_CLASS_MAX         3u

/* Recovery record flags */
#define Z52_ASSET_REC_F_HAS_CID     (1u << 0)

/* Recovery outcomes */
#define Z52_ASSET_RECOVER_OK        0
#define Z52_ASSET_RECOVER_PENDING   1  /* Card not yet mounted or recording active; wait */
#define Z52_ASSET_RECOVER_RESELECT  2  /* Unconfirmed / stale / swapped / ambiguous; prompt reselect */

/* Selection confirm outcomes */
#define Z52_ASSET_SEL_OK            0  /* Applied + SNOR + card_cfg confirmed saved */
#define Z52_ASSET_SEL_PENDING_CFG   1  /* Applied + SNOR saved; card_cfg deferred (recording/no patch vol) */

/* Journal operation types & phases */
#define Z52_ASSET_OP_NONE           0u
#define Z52_ASSET_OP_IMPORT         1u
#define Z52_ASSET_OP_REPLACE        2u
#define Z52_ASSET_OP_DELETE         3u

#define Z52_ASSET_JRN_PREPARED      1u
#define Z52_ASSET_JRN_COMMITTING    2u

/* Async job states */
#define Z52_ASSET_JOB_IDLE          0u
#define Z52_ASSET_JOB_ACCEPTED      1u
#define Z52_ASSET_JOB_RUNNING       2u
#define Z52_ASSET_JOB_COMMITTING    3u
#define Z52_ASSET_JOB_DONE          4u

/* Locked mount-scoped target slot snapshot */
typedef struct z52_slot_ref {
    uint8_t  asset_class;        /* Z52_ASSET_CLASS_* */
    uint8_t  slot;               /* Physical slot (Photo 1..16, Video 2..16, Sound 4..16) */
    char     drive;              /* Locked target drive ('A'/'B'/'Q') */
    uint8_t  occupied;           /* Expected occupancy (0=empty, 1=occupied) */
    uint32_t mount_gen;          /* Locked odd mount_gen on target drive */
    uint32_t full_crc32;         /* Full header+payload CRC32 of expected slot file (0 if empty) */
    uint32_t file_size;          /* Expected byte length (0 if empty) */
    uint32_t state_ver;          /* Feature slot cache version when captured */
    uint8_t  cid[16];            /* 128-bit HW SD CID if has_cid != 0 */
    uint8_t  has_cid;
    uint8_t  _pad[3];
} z52_slot_ref_t;

/* Cross-boot persistent recovery identity (exact 64 B -> stored in card_cfg TLV) */
typedef struct z52_asset_recovery_rec {
    uint32_t magic;              /* +0x00: Z52_ASSET_REC_MAGIC */
    uint8_t  version;            /* +0x04: Z52_ASSET_REC_VERSION */
    uint8_t  asset_class;        /* +0x05: Z52_ASSET_CLASS_* */
    uint8_t  slot;               /* +0x06: user slot number */
    uint8_t  snor_witness;       /* +0x07: 1..3 matching SNOR rolling witness */
    char     drive;              /* +0x08: original drive ('A'/'B'/'Q') */
    uint8_t  flags;              /* +0x09: Z52_ASSET_REC_F_* */
    uint16_t reserved0;          /* +0x0A: 0 */
    uint32_t selection_ver;      /* +0x0C: monotonic selection version */
    uint32_t full_crc32;         /* +0x10: IEEE CRC32 over ENTIRE file (header + payload) */
    uint32_t payload_crc32;      /* +0x14: format payload CRC32 */
    uint32_t file_size;          /* +0x18: exact file size in bytes */
    uint32_t header_crc32;       /* +0x1C: IEEE CRC32 over first 64 B header */
    uint8_t  cid[16];            /* +0x20: 128-bit HW SD CID (zeros if !HAS_CID) */
    uint32_t name_hash;          /* +0x30: CRC32 of display_name + short_name */
    uint32_t rec_crc32;          /* +0x34: IEEE CRC32 over bytes [0x00..0x33] */
    uint32_t reserved1[2];       /* +0x38..+0x3F: 0 */
} z52_asset_recovery_rec_t;

_Static_assert(sizeof(z52_asset_recovery_rec_t) == 64u, "z52_asset_recovery_rec_t must be 64 B");

/* Two-phase transaction journal proof (exact 64 B -> Sxx.JRN in same managed directory) */
typedef struct z52_asset_txn_jrn {
    uint32_t magic;              /* +0x00: Z52_ASSET_JRN_MAGIC */
    uint8_t  version;            /* +0x04: Z52_ASSET_JRN_VERSION */
    uint8_t  op;                 /* +0x05: Z52_ASSET_OP_* */
    uint8_t  phase;              /* +0x06: Z52_ASSET_JRN_* */
    uint8_t  asset_class;        /* +0x07: Z52_ASSET_CLASS_* */
    uint8_t  slot;               /* +0x08: target slot */
    char     drive;              /* +0x09: locked drive */
    uint8_t  has_cid;            /* +0x0A */
    uint8_t  old_valid;          /* +0x0B: 1 if Sxx.<EXT> existed before txn */
    uint32_t old_size;           /* +0x0C */
    uint32_t old_full_crc32;     /* +0x10 */
    uint32_t new_size;           /* +0x14 */
    uint32_t new_full_crc32;     /* +0x18 */
    uint32_t reserved0;          /* +0x1C */
    uint8_t  cid[16];            /* +0x20: 128-bit HW SD CID */
    uint32_t jrn_crc32;          /* +0x30: IEEE CRC32 over bytes [0x00..0x2F] */
    uint32_t reserved1[3];       /* +0x34..+0x3F: 0 */
} z52_asset_txn_jrn_t;

_Static_assert(sizeof(z52_asset_txn_jrn_t) == 64u, "z52_asset_txn_jrn_t must be 64 B");

/* Verified file metadata extracted during scan/load/recovery */
typedef struct z52_asset_file_meta {
    uint32_t file_size;
    uint32_t full_crc32;
    uint32_t header_crc32;
    uint32_t payload_crc32;
    uint32_t name_hash;
    char     name[24];
    char     short_name[8];
} z52_asset_file_meta_t;

/* Injectable low-level filesystem + card_cfg I/O vtable (NULL in firmware -> native fw_fs/fw_be) */
typedef struct z52_asset_io {
    uint32_t (*drive_count)(void *user);
    char     (*drive_at)(void *user, uint32_t idx);
    uint32_t (*mount_gen)(void *user, char drive);
    int      (*read_cid)(void *user, char drive, uint8_t out_cid[16]);
    int      (*is_recording)(void *user);
    int      (*get_free_bytes)(void *user, char drive, uint64_t *out_free);
    int      (*stat_file)(
        void *user, char drive, uint32_t expected_gen, const char *rel_path,
        uint32_t *out_size, uint8_t *out_readonly);
    int32_t  (*mkdir_p)(void *user, char drive, uint32_t expected_gen, const char *rel_dir);
    /* Streaming read handle for codecs (never returns unverified cross-drive handle) */
    int32_t  (*open_read)(void *user, char drive, uint32_t expected_gen, const char *rel_path);
    int32_t  (*read_chunk)(void *user, int32_t fd, void *dst, uint32_t want, uint32_t *out_got);
    void     (*close_fd)(void *user, int32_t fd);
    /* Whole-file locked-volume primitives */
    int32_t  (*read_all)(
        void *user, char drive, uint32_t expected_gen, const char *rel_path,
        void *dst, uint32_t cap, uint32_t *out_len);
    int32_t  (*write_new)(
        void *user, char drive, uint32_t expected_gen, const char *rel_path,
        const void *src, uint32_t len);
    int32_t  (*rename_same_vol)(
        void *user, char drive, uint32_t expected_gen,
        const char *old_rel, const char *new_rel);
    int32_t  (*unlink_file)(
        void *user, char drive, uint32_t expected_gen, const char *rel_path);
    /* Optional card_cfg I/O & explicit card_cfg context override for host tests */
    const z52_card_cfg_io_t *cfg_io;
    z52_card_cfg_ctx_t      *cfg_ctx;
    char                     patch_drive;
    uint8_t                  _pad[3];
    uint32_t                 patch_mount_gen;
    void                    *user;
} z52_asset_io_t;

/* Pure-RO format & business operation contract passed by feature (service never includes codecs!) */
typedef struct z52_asset_spec {
    uint8_t     asset_class;       /* Z52_ASSET_CLASS_* */
    uint8_t     slot_min;          /* First user-writable slot (1 / 2 / 4) */
    uint8_t     slot_max;          /* Last user-writable slot (16) */
    uint8_t     _pad;
    uint16_t    cfg_key_id;        /* card_cfg TLV key_id for recovery record */
    uint16_t    _pad2;
    const char *import_dir;        /* e.g. "IMPORT\\PHOTO" */
    const char *lib_dir;           /* e.g. "Z52\\LIB\\PHOTO" */
    const char *ext;               /* Managed 3-char ext: "ZPL", "ZVL", "ZSM" */
    /* Query whether (slot, drive) is currently in use / active / playing / imaging */
    int       (*is_slot_in_use)(uint32_t slot, char drive, void *feat_ctx);
    /* Pure candidate builder: reads ref via io, writes serialized file to work_buf (NEVER writes SD!) */
    int32_t   (*build_candidate)(
        const z52_file_ref_t *ref,
        uint32_t              slot,
        uint32_t              option_val,
        const z52_asset_io_t *io,
        uint8_t              *work_buf,
        uint32_t              work_cap,
        uint32_t             *out_len,
        z52_asset_file_meta_t *out_meta,
        void                 *feat_ctx);
    /* Pure buffer validator: checks header + exact size + payload CRC32, extracts metadata */
    int32_t   (*validate_buffer)(
        const uint8_t         *buf,
        uint32_t               len,
        uint32_t               expected_slot,
        z52_asset_file_meta_t *out_meta,
        void                  *feat_ctx);
    /* Optional post-commit slot cache refresh (0 = OK, < 0 => Z52_ASSET_ERR_COMMITTED_STALE) */
    int32_t   (*on_committed)(
        uint32_t                     op,
        const z52_slot_ref_t        *slot_ref,
        const z52_asset_file_meta_t *new_meta,
        void                        *feat_ctx);
    void       *feat_ctx;
} z52_asset_spec_t;

/* Fixed async job slot (ZERO UI pointers; safe across page exit & ui_pool rewind) */
typedef struct z52_asset_job {
    uint32_t       req_id;
    uint32_t       session_gen;
    uint32_t       page_gen;
    uint8_t        state;            /* Z52_ASSET_JOB_* */
    uint8_t        op;               /* Z52_ASSET_OP_* */
    uint8_t        cancel_req;       /* 1 = cancel requested before commit point */
    uint8_t        consumed;         /* 1 = completion result already consumed */
    uint32_t       option_val;
    int32_t        result_code;
    uint32_t       new_state_ver;
    z52_file_ref_t file_ref;         /* Independent copy */
    z52_slot_ref_t slot_ref;         /* Independent copy */
} z52_asset_job_t;

/* Service state RAM (<= 2,048 B at Z52_RAM_ASSET_SVC_VA; zeroed on cold boot & warm resume) */
typedef struct z52_asset_svc_ctx {
    uint32_t        magic;
    uint32_t        next_req_id;
    uint32_t        next_selection_ver;
    uint32_t        write_lock;          /* Atomic 0/1 protecting active write transaction */
    uint8_t         locked_class;        /* Asset class under active write lock */
    uint8_t         locked_slot;         /* Slot under active write lock */
    char            locked_drive;        /* Drive under active write lock */
    uint8_t         cfg_loaded;          /* 1 once single-owner card_cfg load attempted */
    uint32_t        cfg_pending_commits; /* Deferred commits waiting for recording stop */
    uint32_t        txn_commits;
    uint32_t        txn_failures;
    uint32_t        recoveries_done;
    uint32_t        recoveries_ambiguous;
    uint8_t         last_witness[Z52_ASSET_CLASS_MAX + 1u];
    uint32_t        cfg_lock;            /* Atomic 0/1 leaf lock protecting shared z52_card_cfg_ctx_t */
    uint32_t        reserved0[3];
    z52_asset_job_t job;
} z52_asset_svc_ctx_t;

_Static_assert(sizeof(z52_asset_svc_ctx_t) <= 2048u, "z52_asset_svc_ctx_t must fit in 2048 B");

#if !defined(Z52_ASSET_SVC_HOST_STANDALONE)
#  if defined(__has_include)
#    if __has_include("z52_ram_slots.h")
#      include "z52_ram_slots.h"
#    endif
#  endif
#  ifdef Z52_RAM_ASSET_SVC_VA
static inline z52_asset_svc_ctx_t *z52_asset_svc_global(void) {
    return (z52_asset_svc_ctx_t *)(uintptr_t)Z52_RAM_ASSET_SVC_VA;
}
#  endif
#endif

/* Locked streaming source handle used by codecs (supports SD A/B, QSD2 Q, and host io) */
typedef struct z52_asset_stream {
    char            drive;
    uint8_t         is_qsd2;
    uint8_t         has_cid;
    uint8_t         opened;
    uint32_t        mount_gen;
    uint8_t         cid[16];
    int32_t         fd;
    const uint8_t  *q_ptr;
    uint32_t        q_size;
    uint32_t        q_pos;
    const z52_asset_io_t *io;
} z52_asset_stream_t;

/* ---- Core Initialization & Write-Lock Queries ---- */

void    z52_asset_svc_init(z52_asset_svc_ctx_t *ctx);
int     z52_asset_is_slot_write_locked(
    const z52_asset_svc_ctx_t *ctx, uint8_t asset_class, uint32_t slot, char drive);

/* Leaf lock protecting shared z52_card_cfg_ctx_t across loader worker and MenuApp tasks. */
static inline int z52_asset_cfg_try_lock(z52_asset_svc_ctx_t *ctx) {
    if (!ctx) return 0;
    uint32_t exp = 0u;
    return __atomic_compare_exchange_n(
               &ctx->cfg_lock, &exp, 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)
               ? 1
               : 0;
}

static inline void z52_asset_cfg_unlock(z52_asset_svc_ctx_t *ctx) {
    if (!ctx) return;
    __atomic_store_n(&ctx->cfg_lock, 0u, __ATOMIC_RELEASE);
}

/* ---- Locked-Volume FileRef Streaming (for pure codecs — zero A/B search!) ---- */

int32_t z52_asset_stream_open_ref(
    const z52_file_ref_t *ref,
    const z52_asset_io_t *io,
    z52_asset_stream_t   *out_stream);
int32_t z52_asset_stream_read(
    z52_asset_stream_t *stream,
    void               *dst,
    uint32_t            want,
    uint32_t           *out_got);
void    z52_asset_stream_close(z52_asset_stream_t *stream);
int32_t z52_asset_verify_file_ref(const z52_file_ref_t *ref, const z52_asset_io_t *io);

/* ---- Managed Slot Path & Locked-Volume Verified Slot Read ---- */

int32_t z52_asset_format_slot_rel(
    const char *lib_dir, uint32_t slot, const char *ext, char *out, uint32_t cap);

int32_t z52_asset_read_slot_file(
    const z52_asset_spec_t *spec,
    char                    drive,
    uint32_t                expected_gen,
    uint32_t                slot,
    const z52_asset_io_t   *io,
    uint8_t                *dst_buf,
    uint32_t                dst_cap,
    uint32_t               *out_len,
    z52_asset_file_meta_t  *out_meta);

uint32_t z52_asset_compute_name_hash(const char *name, const char *short_name);

/* ---- Two-Phase P-FS-01 Managed Replace, Delete & Interrupted Recovery ---- */

int32_t z52_asset_recover_slot(
    z52_asset_svc_ctx_t    *ctx,
    const z52_asset_spec_t *spec,
    char                    drive,
    uint32_t                expected_gen,
    uint32_t                slot,
    const z52_asset_io_t   *io,
    uint8_t                *verify_buf,
    uint32_t                verify_cap);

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
    z52_asset_file_meta_t  *out_meta);

int32_t z52_asset_exec_delete(
    z52_asset_svc_ctx_t    *ctx,
    const z52_asset_spec_t *spec,
    const z52_slot_ref_t   *slot_ref,
    const z52_asset_io_t   *io,
    uint8_t                *verify_buf,
    uint32_t                verify_cap);

/* ---- Single-Owner card_cfg + Rolling Witness + 128-bit SD CID Recovery ---- */

uint8_t z52_asset_next_witness(uint8_t prev_witness);
int32_t z52_asset_cfg_flush_if_dirty(z52_asset_svc_ctx_t *ctx, const z52_asset_io_t *io);
int32_t z52_asset_cfg_ensure_loaded(z52_asset_svc_ctx_t *ctx, const z52_asset_io_t *io);
int32_t z52_asset_cfg_commit_u8(
    z52_asset_svc_ctx_t  *ctx,
    uint16_t              key_id,
    uint8_t               val,
    const z52_asset_io_t *io);

int32_t z52_asset_confirm_selection(
    z52_asset_svc_ctx_t    *ctx,
    const z52_asset_spec_t *spec,
    char                    drive,
    uint32_t                expected_gen,
    uint32_t                slot,
    uint8_t                 prev_snor_witness,
    const z52_asset_io_t   *io,
    uint8_t                *work_buf,
    uint32_t                work_cap,
    uint8_t                *out_new_witness,
    z52_asset_file_meta_t  *out_meta,
    z52_asset_recovery_rec_t *out_rec);

int32_t z52_asset_clear_selection(
    z52_asset_svc_ctx_t    *ctx,
    const z52_asset_spec_t *spec,
    const z52_asset_io_t   *io);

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
    z52_asset_file_meta_t  *out_meta);

/* ---- Async Request Slot & Page-Exit Isolation (zero UI pointers!) ---- */

int32_t z52_asset_job_submit(
    z52_asset_svc_ctx_t    *ctx,
    uint32_t                session_gen,
    uint32_t                page_gen,
    uint8_t                 op,
    const z52_file_ref_t   *file_ref,
    const z52_slot_ref_t   *slot_ref,
    uint32_t                option_val,
    uint32_t               *out_req_id);

int32_t z52_asset_job_run_step(
    z52_asset_svc_ctx_t    *ctx,
    const z52_asset_spec_t *spec,
    const z52_asset_io_t   *io,
    uint8_t                *work_buf,
    uint32_t                work_cap,
    uint8_t                *verify_buf,
    uint32_t                verify_cap,
    z52_asset_file_meta_t  *out_meta);

int     z52_asset_job_request_cancel(z52_asset_svc_ctx_t *ctx, uint32_t req_id);

int     z52_asset_job_poll_completion(
    z52_asset_svc_ctx_t *ctx,
    uint32_t             req_id,
    uint32_t             session_gen,
    uint32_t             page_gen,
    int32_t             *out_rc);

#endif /* Z52_ASSET_SVC_H */
