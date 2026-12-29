#ifndef Z52_PCNNP_CFG_H
#define Z52_PCNNP_CFG_H

#include <stddef.h>
#include <stdint.h>
#include "z52_file_browse.h"

/*
 * Dual-Copy On-Card Configuration for PCNNP AF (Z52\LIB\PCNNP0.BIN & PCNNP1.BIN).
 *
 * Pure-RO (zero writable .data/.bss, zero heap, zero libc, zero UI dependency).
 * Zero SNOR bit consumption: stores sensitivity_mode, auto_load, and all 10
 * custom NPU slot descriptors (path, SFN, drive, 128-bit HW SD CID, expected
 * payload CRC32 & size) strictly on the locked patch source volume.
 *
 * Safety invariants:
 *   - Never creates files until user modifies a setting or loads a model.
 *   - Never writes while recording or after card eject / mount_gen change.
 *   - Alternating dual-copy write + full 2048 B readback & byte/CRC verify.
 *   - Never auto-overwrites corrupt or unknown-version files (locks writes out).
 */

#define Z52_PCNNP_CFG_MAGIC           0x4E50355Au  /* "Z5PN" LE */
#define Z52_PCNNP_CFG_VERSION         1u
#define Z52_PCNNP_CFG_BYTES           2048u
#define Z52_PCNNP_CFG_SCRATCH_BYTES   (Z52_PCNNP_CFG_BYTES * 2u)
#define Z52_PCNNP_CFG_SLOT_COUNT      10u
#define Z52_PCNNP_CFG_REL_MAX         104u
#define Z52_PCNNP_CFG_SHORT_MAX       64u
#define Z52_PCNNP_CFG_SLOT_NONE       0xFFu

#define Z52_PCNNP_CFG_DIR             "Z52\\LIB"
#define Z52_PCNNP_CFG_PATH_0          "Z52\\LIB\\PCNNP0.BIN"
#define Z52_PCNNP_CFG_PATH_1          "Z52\\LIB\\PCNNP1.BIN"

/* Per-slot flags */
#define Z52_PCNNP_CFG_SLOT_F_HAS_CID  (1u << 0)
#define Z52_PCNNP_CFG_SLOT_F_Z8M1     (1u << 1)

/* Copy classification (CRC checked BEFORE version) */
#define Z52_PCNNP_CFG_COPY_MISSING     0
#define Z52_PCNNP_CFG_COPY_VALID       1
#define Z52_PCNNP_CFG_COPY_UNSUPPORTED 2
#define Z52_PCNNP_CFG_COPY_CORRUPT     3

/* Repository status */
#define Z52_PCNNP_CFG_ST_UNLOADED      0u
#define Z52_PCNNP_CFG_ST_EMPTY         1u
#define Z52_PCNNP_CFG_ST_OK            2u
#define Z52_PCNNP_CFG_ST_SINGLE_COPY   3u
#define Z52_PCNNP_CFG_ST_ALL_CORRUPT   4u
#define Z52_PCNNP_CFG_ST_UNSUPPORTED   5u
#define Z52_PCNNP_CFG_ST_STALE_MOUNT   6u

/* Return codes */
#define Z52_PCNNP_CFG_OK               0
#define Z52_PCNNP_CFG_ERR_ARG          (-1)
#define Z52_PCNNP_CFG_ERR_STALE_MOUNT  (-2)
#define Z52_PCNNP_CFG_ERR_RECORDING    (-3)
#define Z52_PCNNP_CFG_ERR_LOCKED       (-4)
#define Z52_PCNNP_CFG_ERR_IO           (-5)
#define Z52_PCNNP_CFG_ERR_VERIFY       (-6)

typedef struct z52_pcnnp_cfg_slot {
    uint8_t  drive;                                /* +0x00: 'A', 'B', or 'Q' */
    uint8_t  flags;                                /* +0x01: Z52_PCNNP_CFG_SLOT_F_* */
    uint8_t  _pad[2];                              /* +0x02: 0 */
    uint32_t expected_payload_crc32;               /* +0x04 */
    uint32_t expected_file_size;                   /* +0x08 */
    uint32_t expected_header_end;                  /* +0x0C */
    uint8_t  cid[Z52_FILE_REF_CID_LEN];            /* +0x10..0x1F: 128-bit HW SD CID */
    char     rel_path[Z52_PCNNP_CFG_REL_MAX];      /* +0x20..0x87: 104 B */
    char     short_rel[Z52_PCNNP_CFG_SHORT_MAX];   /* +0x88..0xC7: 64 B */
} z52_pcnnp_cfg_slot_t;

_Static_assert(sizeof(z52_pcnnp_cfg_slot_t) == 200u, "z52_pcnnp_cfg_slot_t must be 200 B");

typedef struct z52_pcnnp_cfg_record {
    uint32_t magic;                                /* +0x00: Z52_PCNNP_CFG_MAGIC ("Z5PN") */
    uint16_t version;                              /* +0x04: Z52_PCNNP_CFG_VERSION (1) */
    uint8_t  sensitivity_mode;                     /* +0x06: 0=STOCK, 1=HIGH_SENS, 2=STRICT */
    uint8_t  auto_load;                            /* +0x07: 0=OFF, 1=ON (default 1) */
    uint32_t seq;                                  /* +0x08: monotonic sequence >= 1 */
    uint32_t active_mask;                          /* +0x0C: 10-bit mask (0..0x3FF) */
    uint32_t crc32;                                /* +0x10: CRC32 over [4..15] || [20..2047] */
    uint32_t reserved[3];                          /* +0x14..0x1F: 0 */
    z52_pcnnp_cfg_slot_t slots[Z52_PCNNP_CFG_SLOT_COUNT]; /* +0x20..0x7EF (2000 B) */
    uint8_t  tail_pad[16];                         /* +0x7F0..0x7FF: 0 */
} z52_pcnnp_cfg_record_t;

_Static_assert(offsetof(z52_pcnnp_cfg_record_t, crc32) == 0x10u, "crc32 offset mismatch");
_Static_assert(offsetof(z52_pcnnp_cfg_record_t, slots) == 0x20u, "slots offset mismatch");
_Static_assert(sizeof(z52_pcnnp_cfg_record_t) == Z52_PCNNP_CFG_BYTES,
               "z52_pcnnp_cfg_record_t must be exact 2048 B");

typedef struct z52_pcnnp_cfg_io {
    uint32_t (*mount_gen)(void *user, char drive);
    int      (*is_recording)(void *user);
    int32_t  (*mkdir_p)(void *user, char drive, uint32_t expected_gen, const char *rel_dir);
    int32_t  (*read_file_gen)(
        void *user, char drive, uint32_t expected_gen, const char *rel_path,
        void *dst, uint32_t max_len, uint32_t *out_len);
    int32_t  (*write_file_gen)(
        void *user, char drive, uint32_t expected_gen, const char *rel_path,
        const void *src, uint32_t len);
    void *user;
} z52_pcnnp_cfg_io_t;

typedef struct z52_pcnnp_cfg_session {
    uint8_t  status;           /* Z52_PCNNP_CFG_ST_* */
    uint8_t  active_slot;      /* 0, 1, or Z52_PCNNP_CFG_SLOT_NONE */
    uint8_t  allow_overwrite;  /* 1 if commits allowed, 0 if corrupt/unsupported */
    char     drive;            /* Locked volume drive ('A'/'B'/'Q'/0) */
    uint32_t bound_mount_gen;  /* Locked odd mount_gen */
    uint32_t active_seq;       /* Sequence number of active copy (0 if empty) */
    int32_t  last_error;       /* Last Z52_PCNNP_CFG_ERR_* */
    z52_pcnnp_cfg_record_t rec;
} z52_pcnnp_cfg_session_t;

void     z52_pcnnp_cfg_init_defaults(z52_pcnnp_cfg_record_t *rec);
void     z52_pcnnp_cfg_session_init(z52_pcnnp_cfg_session_t *sess);
uint32_t z52_pcnnp_cfg_calc_crc32(const uint8_t raw[Z52_PCNNP_CFG_BYTES]);
int      z52_pcnnp_cfg_seq_is_newer(uint32_t seq_a, uint32_t seq_b);

int      z52_pcnnp_cfg_decode_copy(
    const uint8_t *raw, uint32_t raw_len, z52_pcnnp_cfg_record_t *out_rec);
int32_t  z52_pcnnp_cfg_encode_copy(
    const z52_pcnnp_cfg_record_t *rec, uint32_t seq, uint8_t out_raw[Z52_PCNNP_CFG_BYTES]);

int      z52_pcnnp_cfg_resolve_volume(
    const z52_pcnnp_cfg_io_t *io, char *out_drive, uint32_t *out_gen);

int32_t  z52_pcnnp_cfg_load(
    z52_pcnnp_cfg_session_t *sess,
    char drive,
    uint32_t expected_gen,
    const z52_pcnnp_cfg_io_t *io,
    uint8_t *scratch_4k,
    uint32_t scratch_cap);

int32_t  z52_pcnnp_cfg_commit(
    z52_pcnnp_cfg_session_t *sess,
    const z52_pcnnp_cfg_io_t *io,
    uint8_t *scratch_4k,
    uint32_t scratch_cap);

#endif /* Z52_PCNNP_CFG_H */
