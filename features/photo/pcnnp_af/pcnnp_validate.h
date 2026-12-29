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

#define Z52_PCNNP_HEADER_BYTES       256u
#define Z52_PCNNP_CHUNK_BYTES        1024u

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

/* Extract slot index [0..9] from a Z8M1 header; returns 1 if valid Z8M1 slot, 0 otherwise. */
int z52_pcnnp_detect_z8m1_slot(
    const uint8_t *header,
    uint32_t available,
    uint32_t *out_slot);

/* Parse slot index [0..9] from canonical "SLOT0d.PCN" filename or relative path
 * (extracts basename after last '\\' or '/', case-insensitive); returns 0..9 on match,
 * or -1 for arbitrary user filenames (e.g. "SUB\\FURSUIT_V33C.PCN"). */
int z52_pcnnp_parse_filename_slot(const char *name);

#endif /* Z52_FEAT_PCNNP_VALIDATE_H */
