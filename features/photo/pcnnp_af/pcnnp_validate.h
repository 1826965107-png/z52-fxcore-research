#ifndef Z52_FEAT_PCNNP_VALIDATE_H
#define Z52_FEAT_PCNNP_VALIDATE_H

#include <stddef.h>
#include <stdint.h>

#include "z52_pcnnp_addrs.h"

#define Z52_PCNNP_Z8M1_MAGIC         0x314D385Au
#define Z52_PCNNP_Z8M1_VERSION       1u
#define Z52_PCNNP_Z8M1_HEADER_SIZE   0x40u

#define Z52_PCNNP_ERR_OK             0u
#define Z52_PCNNP_ERR_BAD_SIZE       1u
#define Z52_PCNNP_ERR_BAD_MAGIC      2u
#define Z52_PCNNP_ERR_BAD_VER        3u
#define Z52_PCNNP_ERR_WORK_OVERFLOW  4u
#define Z52_PCNNP_ERR_SHAPE_MISMATCH 5u
#define Z52_PCNNP_ERR_IO_FAIL        6u
#define Z52_PCNNP_ERR_ROM_SLOT       7u
#define Z52_PCNNP_ERR_BAD_CRC        8u
#define Z52_PCNNP_ERR_CANCELLED      9u
#define Z52_PCNNP_ERR_WORKER         10u
#define Z52_PCNNP_ERR_BAD_PADDING    11u
#define Z52_PCNNP_ERR_STALE_MOUNT    12u
#define Z52_PCNNP_ERR_RECORDING      13u
#define Z52_PCNNP_ERR_SKELETON       14u
#define Z52_PCNNP_ERR_FP16_INVALID   15u
#define Z52_PCNNP_ERR_IPU_BUSY       16u
#define Z52_PCNNP_ERR_STAGING_BUSY   17u
#define Z52_PCNNP_ERR_NO_NPU_POOL    18u
#define Z52_PCNNP_ERR_READBACK_FAIL  19u
#define Z52_PCNNP_ERR_ROLLBACK_FAIL  20u
#define Z52_PCNNP_ERR_FAULT_ISOLATED 21u

#define Z52_PCNNP_HEADER_BYTES       256u
#define Z52_PCNNP_CHUNK_BYTES        1024u
#define Z52_PCNNP_STREAM_CHUNK_BYTES 16384u

/* Pure shared inline helpers (avoid duplication between pcnnp_validate.c & pcnnp_af.c). */
static inline uint32_t pcnnp_min_u32(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

static inline uint16_t pcnnp_rd_le16(const uint8_t *p) {
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8u));
}

static inline uint32_t pcnnp_rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) |
           ((uint32_t)p[3] << 24u);
}

static inline char pcnnp_ascii_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - ('a' - 'A')) : c;
}

static inline const char *pcnnp_basename(const char *path) {
    if (!path) return "";
    const char *base = path;
    for (const char *p = path; *p != '\0'; ++p) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }
    return base;
}

static inline uint32_t pcnnp_equal_bytes(
    const volatile uint8_t *a, const volatile uint8_t *b, uint32_t len) {
    uint32_t diff = 0u;
    for (uint32_t i = 0u; i < len; ++i) {
        diff |= (uint32_t)(a[i] ^ b[i]);
    }
    return diff == 0u ? 1u : 0u;
}

typedef struct z52_pcnnp_model {
    uint32_t z8m1;
    uint32_t end;
    uint32_t payload;
    uint32_t total;
    uint32_t expected_crc;
} z52_pcnnp_model_t;

uint32_t z52_pcnnp_validate_header(
    const uint8_t *stock_hdr,
    uint32_t stock_hdr_len,
    uint32_t slot_capacity,
    const uint8_t *cand_hdr,
    uint32_t cand_hdr_len,
    uint32_t cand_file_size);

uint32_t z52_pcnnp_validate_z8m1_header(
    const uint8_t *stock_hdr,
    uint32_t stock_hdr_len,
    uint32_t slot_capacity,
    const uint8_t *cand_hdr,
    uint32_t cand_hdr_len,
    uint32_t cand_file_size,
    uint32_t *out_payload_len,
    uint32_t *out_payload_crc,
    uint32_t *out_stock_hdr_end,
    uint32_t *out_stock_tot);

uint32_t z52_pcnnp_parse_model(
    const uint8_t *rom,
    uint32_t cap,
    uint32_t slot,
    const uint8_t *header,
    uint32_t available,
    uint32_t file_size,
    z52_pcnnp_model_t *model);

/* Extract Z5 II target slot index [0..9] from a Z8M1 header.
 * Prefers universal model tag (+0x20, e.g. 754 -> Slot 9) when non-zero,
 * falling back to raw header slot (+0x08) when tag == 0. */
int z52_pcnnp_detect_z8m1_slot(
    const uint8_t *header,
    uint32_t available,
    uint32_t *out_slot);

/* Parse slot index [0..9] from canonical "SLOT0d.PCN" filename or relative path
 * (extracts basename after last '\\' or '/', case-insensitive); returns 0..9 on match,
 * or -1 for arbitrary user filenames (e.g. "SUB\\FURSUIT_V33C.PCN"). */
int z52_pcnnp_parse_filename_slot(const char *name);

/* Clean-room IPU command stream structural skeleton & FP16 validator.
 * Ensures every non-weight opcode/control/transfer/geometry/separator halfword
 * matches stock ROM bit-for-bit, and every coefficient weight/bias halfword is
 * a normal finite FP16 or signed zero (rejects NaN, Inf, and subnormals). */
uint32_t z52_pcnnp_validate_payload_stream(
    const uint8_t *cand_payload,
    const uint8_t *rom_payload,
    uint32_t payload_bytes,
    uint32_t *out_fail_offset);

#endif /* Z52_FEAT_PCNNP_VALIDATE_H */
