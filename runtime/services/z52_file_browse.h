#ifndef Z52_FILE_BROWSE_H
#define Z52_FILE_BROWSE_H

#include <stddef.h>
#include <stdint.h>

/*
 * Pure-RO Read-Only Subdirectory Browser, FileRef & Path Safety Service (UI v4 Phase 3A-3).
 *
 * Layering contract (00_architecture.md & 03a3_assets.md):
 *   - ZERO writable .data/.bss/.data.rel.ro, ZERO heap, ZERO libc.
 *   - ZERO dependency on runtime/ui/, runtime/codecs/, or features/.
 *   - NEVER touches resident loader dir ctx; uses its own
 *     Z52_RAM_FILE_BROWSE_VA slot (256 B) for fw_fs_enum_dir callback state.
 *   - Linkable independently of z52_asset_svc.c so read-only consumers (e.g.
 *     FilePicker / PCNNP AF) never pull write transactions or card_cfg.
 *   - Compatible with exFAT UTF-16LE LFN, FAT32 8.3 SFN, and QEMU QSD2 nested paths.
 */

/* ---- Shared Structured Asset & Browse Result Codes (UI maps these to EN/ZH) ---- */

#define Z52_ASSET_OK                    0
#define Z52_ASSET_ERR_ARG             (-1)
#define Z52_ASSET_ERR_BUSY            (-2)   /* Another writer or scratch lock active */
#define Z52_ASSET_ERR_RECORDING       (-3)   /* Movie recording active */
#define Z52_ASSET_ERR_STALE_MOUNT     (-4)   /* Card removed, swapped, or mount_gen changed */
#define Z52_ASSET_ERR_CROSS_VOLUME    (-5)   /* Source, target, and managed drive mismatch */
#define Z52_ASSET_ERR_IN_USE          (-6)   /* Target slot is currently active/playing/imaging */
#define Z52_ASSET_ERR_SLOT_CHANGED    (-7)   /* Target slot occupancy/version changed before commit */
#define Z52_ASSET_ERR_SOURCE_CHANGED  (-8)   /* Source file changed or vanished during conversion */
#define Z52_ASSET_ERR_NO_SPACE        (-9)   /* Insufficient free space on target volume */
#define Z52_ASSET_ERR_READONLY        (-10)  /* Target file or volume is read-only */
#define Z52_ASSET_ERR_FORMAT          (-11)  /* Invalid/corrupt source or candidate format */
#define Z52_ASSET_ERR_IO              (-12)  /* Low-level open/read/write/rename/unlink failure */
#define Z52_ASSET_ERR_VERIFY          (-13)  /* Readback size/byte/header/CRC mismatch */
#define Z52_ASSET_ERR_RECOVERY_NEEDED (-14)  /* Ambiguous interrupted txn;現場 preserved */
#define Z52_ASSET_ERR_COMMITTED_STALE (-15)  /* Committed on disk, but slot cache refresh failed */
#define Z52_ASSET_ERR_CANCELLED       (-16)  /* Cancelled cleanly before commit point */
#define Z52_ASSET_ERR_PATH_TOO_LONG   (-17)  /* Relative path > 127 B or invalid traversal */
#define Z52_ASSET_ERR_NOT_FOUND       (-18)  /* File or slot absent */
#define Z52_ASSET_ERR_UNSUPPORTED     (-19)  /* Unknown format version or reserved slot */
#define Z52_ASSET_ERR_AMBIGUOUS       (-20)  /* Multiple indistinguishable candidates across drives */

/* ---- Path & Entry Limits (P-FS-01 verified: <= 127 B after "X:\") ---- */

#define Z52_FILE_REF_PATH_MAX          128u  /* 127 B relative path + NUL */
#define Z52_FILE_REF_ROOT_MAX          32u
#define Z52_FILE_REF_NAME_MAX          64u
#define Z52_FILE_REF_SHORT_MAX         16u
#define Z52_FILE_REF_CID_LEN           16u
#define Z52_FILE_REF_FULL_MAX          132u  /* "X:\" (3 B) + 127 B + NUL + pad */

#define Z52_FREF_F_DIR                 (1u << 0)
#define Z52_FREF_F_HAS_LFN             (1u << 1)
#define Z52_FREF_F_HAS_SHORT           (1u << 2)
#define Z52_FREF_F_READONLY            (1u << 3)
#define Z52_FREF_F_HAS_CID             (1u << 4)
#define Z52_FREF_F_UNOPENABLE_LFN      (1u << 5) /* LFN truncated (>=64 B) or non-ASCII; requires confirmed SFN */

#define Z52_BROWSE_F_TRUNCATED         (1u << 0) /* Directory had more entries than scan cap */
#define Z52_BROWSE_F_TIME_LIMIT        (1u << 1) /* Enumeration hit time/iteration guard */
#define Z52_BROWSE_F_HAS_PREV          (1u << 2) /* page_offset > 0 */
#define Z52_BROWSE_F_HAS_NEXT          (1u << 3) /* More entries exist after this page */

#define Z52_FILE_BROWSE_RAM_MAGIC      0x5A354642u /* "Z5FB" */

/* Compact directory entry stored in FilePicker page_arena (92 B x 56 = 5,152 B). */
typedef struct z52_dir_entry {
    char     name[Z52_FILE_REF_NAME_MAX];        /* Entry basename (LFN or 8.3) */
    char     short_name[Z52_FILE_REF_SHORT_MAX]; /* Confirmed 8.3 SFN (FAT32 open fallback) */
    uint32_t size;                               /* Byte size (0 for dirs) */
    uint32_t identity_hash;                      /* Stable identity hash for cursor restore */
    uint8_t  flags;                              /* Z52_FREF_F_* */
    uint8_t  _pad[3];
} z52_dir_entry_t;

_Static_assert(sizeof(z52_dir_entry_t) == 92u, "z52_dir_entry_t must stay compact (92 B)");

/*
 * Self-contained verified FileRef copied on user selection.
 * Downstream pages (Options / Slots / Confirm / AssetService) operate exclusively
 * on this verified FileRef and NEVER index raw directory arrays or trust display_name.
 */
typedef struct z52_file_ref {
    char     drive;                                   /* Locked drive: 'A', 'B', or 'Q' */
    uint8_t  flags;                                   /* Z52_FREF_F_* */
    uint8_t  depth;                                   /* Subdir depth under root_dir */
    uint8_t  _pad0;
    uint32_t mount_gen;                               /* Locked odd mount_gen at scan time */
    uint32_t size;                                    /* Byte size at scan time */
    uint32_t src_ver;                                 /* Source fingerprint (size + path hash + gen) */
    uint32_t identity_hash;                           /* Stable entry identity hash */
    uint8_t  cid[Z52_FILE_REF_CID_LEN];               /* 128-bit HW SD CID (zeros if !HAS_CID) */
    char     root_dir[Z52_FILE_REF_ROOT_MAX];         /* Constrained root (e.g. "IMPORT\\PHOTO") */
    char     rel_path[Z52_FILE_REF_PATH_MAX];         /* Validated path relative to root_dir */
    char     short_rel_path[Z52_FILE_REF_PATH_MAX];   /* Confirmed 8.3 path relative to root_dir */
    char     display_name[Z52_FILE_REF_NAME_MAX];     /* Display-only basename */
} z52_file_ref_t;

/* Raw directory entry yielded by host/firmware enumeration callback */
typedef struct z52_browse_raw_entry {
    const char *name;        /* UTF-8 / ASCII LFN or 8.3 name */
    const char *short_name;  /* Optional 8.3 short name (may be NULL or "") */
    uint32_t    size;
    uint8_t     is_dir;
    uint8_t     is_readonly;
    uint8_t     has_lfn;
    uint8_t     lfn_unopenable; /* 1 if raw LFN was truncated or had non-ASCII chars */
} z52_browse_raw_entry_t;

typedef int (*z52_browse_emit_fn_t)(void *emit_ctx, const z52_browse_raw_entry_t *raw);

/* Injectable read-only browse I/O vtable (NULL in firmware -> native fw_fs / QSD2 / fw_be) */
typedef struct z52_browse_io {
    uint32_t (*drive_count)(void *user);
    char     (*drive_at)(void *user, uint32_t idx);
    uint32_t (*mount_gen)(void *user, char drive);
    int      (*read_cid)(void *user, char drive, uint8_t out_cid[16]);
    int      (*is_recording)(void *user);
    int      (*dir_exists)(void *user, char drive, uint32_t expected_gen, const char *rel_dir);
    int32_t  (*enum_dir)(
        void *user, char drive, uint32_t expected_gen, const char *rel_dir,
        z52_browse_emit_fn_t emit, void *emit_ctx);
    int32_t  (*mkdir_p)(void *user, char drive, uint32_t expected_gen, const char *rel_dir);
    uint64_t (*now_us)(void *user);
    void    *user;
} z52_browse_io_t;

/* Bounded pagination request & result */
typedef struct z52_browse_req {
    char        drive;           /* Explicit drive ('A'/'B'/'Q'), or 0 on first root scan */
    uint8_t     lock_strict;     /* 1 = drive & expected_gen MUST match; never auto-pick */
    uint16_t    page_offset;     /* First sorted entry index to copy into out_items */
    uint32_t    expected_gen;    /* Expected odd mount_gen when lock_strict != 0 */
    const char *root_dir;        /* Constrained root directory (e.g. "IMPORT\\PHOTO") */
    const char *sub_dir;         /* Optional relative subdirectory under root_dir ("" = root) */
    const char *ext_filter;      /* Case-insensitive extension filter (".cube"), or NULL */
    uint32_t    max_scan_us;     /* Optional wall-clock scan budget in us (0 = default 500 ms) */
} z52_browse_req_t;

typedef struct z52_browse_result {
    char     drive;
    uint8_t  flags;              /* Z52_BROWSE_F_* */
    uint8_t  has_cid;
    uint8_t  _pad;
    uint32_t mount_gen;
    uint8_t  cid[Z52_FILE_REF_CID_LEN];
    uint32_t total_entries;      /* Total matching entries in scan window */
    uint32_t page_offset;        /* Applied page offset */
    uint32_t page_count;         /* Entries written into out_items */
} z52_browse_result_t;

/* Private service RAM (256 B at Z52_RAM_FILE_BROWSE_VA; isolated from loader dir ctx) */
typedef struct z52_file_browse_ram {
    uint32_t magic;
    uint32_t enum_lock;
    /* Per-volume directory initialization tracking */
    uint32_t dirs_init_mask[3];   /* 0='A', 1='B', 2='Q' */
    uint32_t dirs_init_gen[3];
    /* Active fw_fs_enum_dir callback context (protected by enum_lock) */
    void    *cb_emit_ctx;
    z52_browse_emit_fn_t cb_emit_fn;
    uint32_t cb_stop;
    uint32_t cb_seen;
    uint32_t cb_max_raw;
    uint64_t cb_deadline_us;
    uint8_t  cb_time_limited;
    uint8_t  _pad[3];
    uint32_t reserved[44];
} z52_file_browse_ram_t;

_Static_assert(sizeof(z52_file_browse_ram_t) <= 256u, "z52_file_browse_ram_t must fit in 256 B");

#if !defined(Z52_FILE_BROWSE_HOST_STANDALONE)
#  if defined(__has_include)
#    if __has_include("z52_ram_slots.h")
#      include "z52_ram_slots.h"
#    endif
#  endif
#  ifdef Z52_RAM_FILE_BROWSE_VA
static inline z52_file_browse_ram_t *z52_file_browse_ram(void) {
    return (z52_file_browse_ram_t *)(uintptr_t)Z52_RAM_FILE_BROWSE_VA;
}
#  endif
#endif

/* ---- Path Validation, Normalization & FileRef Builders ---- */

char     z52_browse_norm_drive(char drive);
int      z52_path_validate_segment(const char *seg);
int      z52_path_validate_rel(const char *rel, char *norm_out, uint32_t cap);
int      z52_path_join_bounded(const char *base, const char *seg, char *out, uint32_t cap);
int      z52_path_pop_segment(char *path);
uint32_t z52_dir_entry_identity_hash(int is_dir, const char *name, const char *short_name);

int32_t  z52_file_ref_build(
    char                   drive,
    uint32_t               mount_gen,
    const uint8_t          cid[16],
    int                    has_cid,
    const char            *root_dir,
    const char            *sub_dir,
    const char            *short_sub_dir,
    uint8_t                depth,
    const z52_dir_entry_t *entry,
    z52_file_ref_t        *out_ref);

int32_t  z52_file_ref_format_rel(
    const z52_file_ref_t *ref, int use_short, char *out, uint32_t cap);
int32_t  z52_file_ref_format_full(
    const z52_file_ref_t *ref, int use_short, char *out, uint32_t cap);

/* ---- Natural Sorting & Bounded Subdirectory Listing ---- */

int      z52_file_browse_natcmp(const char *a, const char *b);
void     z52_file_browse_sort(z52_dir_entry_t *entries, uint32_t count);

int32_t  z52_browse_detect_drives(
    const z52_browse_io_t *io,
    char                   out_drives[4],
    uint32_t               out_gens[4],
    uint32_t              *out_count);

int      z52_browse_read_cid(
    const z52_browse_io_t *io,
    char                   drive,
    uint8_t                out_cid[16]);

/*
 * Target-native hardware CID policy for fallback callers without injected I/O.
 * Slot A's cached CID is stable. Slot B's cached dev-indexed CID readback is
 * not stable across ordinary asset transactions on Z5 II C1.20 (observed as
 * false "card changed" on delete/select), so native B-slot identity is the
 * Loader mount generation alone. Explicit host/QSD I/O callbacks remain
 * authoritative and are never altered by this policy.
 */
static inline int z52_browse_native_cid_available(char drive) {
    return (drive == 'B' || drive == 'b') ? 0 : 1;
}

int32_t  z52_file_browse_list(
    const z52_browse_req_t *req,
    const z52_browse_io_t  *io,
    z52_dir_entry_t        *scratch_buf,
    uint32_t                scratch_cap,
    z52_dir_entry_t        *out_items,
    uint32_t                out_cap,
    z52_browse_result_t    *out_res);

/* ---- Non-UI Per-Volume Asset Directory Initialization ---- */

void     z52_asset_ensure_dirs(
    uint32_t               bit,
    const char            *import_dir,
    const char            *lib_dir,
    const z52_browse_io_t *io);

#endif /* Z52_FILE_BROWSE_H */
