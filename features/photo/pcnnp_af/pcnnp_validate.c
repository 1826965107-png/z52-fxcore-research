#include "pcnnp_validate.h"
#include "z52_crc32.h"

/* Pure-RO, hardware-independent PCNNP v2.01 & Z8M1 v1 header and IPU stream validation. */

static inline uint64_t align16_u64(uint64_t value) {
    return (value + 15ULL) & ~15ULL;
}

typedef struct pcnnp_stock_info {
    uint32_t end;
    uint32_t payload;
    uint32_t total;
} pcnnp_stock_info_t;

static uint32_t validate_stock(
    const uint8_t *stock,
    uint32_t available,
    uint32_t capacity,
    pcnnp_stock_info_t *info) {
    if (!stock || !info || available < 0x90u || capacity < 0x90u) {
        return Z52_PCNNP_ERR_BAD_SIZE;
    }
    if (pcnnp_rd_le32(stock) != FW_PCNNP_MAGIC_LO ||
        pcnnp_rd_le32(stock + 4u) != FW_PCNNP_MAGIC_HI) {
        return Z52_PCNNP_ERR_BAD_MAGIC;
    }
    if (pcnnp_rd_le32(stock + 0x08u) != FW_PCNNP_HDR_SIZE ||
        pcnnp_rd_le32(stock + 0x10u) != FW_PCNNP_VERSION) {
        return Z52_PCNNP_ERR_BAD_VER;
    }

    const uint32_t end     = pcnnp_rd_le32(stock + 0x18u);
    const uint32_t payload = pcnnp_rd_le32(stock + 0x20u);
    const uint32_t total   = pcnnp_rd_le32(stock + 0x28u);
    const uint32_t inputs  = pcnnp_rd_le32(stock + 0x40u);
    const uint32_t outputs = pcnnp_rd_le32(stock + 0x44u);
    const uint32_t stride  = pcnnp_rd_le32(stock + 0x48u);
    const uint64_t exp_end = 0x50ULL + ((uint64_t)inputs + (uint64_t)outputs) * 0x20ULL;

    if (inputs != 1u || outputs == 0u || stride != 0x20u ||
        exp_end != (uint64_t)end ||
        end < 0x90u || end > available ||
        payload == 0u || total <= end || total > capacity ||
        align16_u64((uint64_t)end + payload) != (uint64_t)total) {
        return Z52_PCNNP_ERR_SHAPE_MISMATCH;
    }

    info->end = end;
    info->payload = payload;
    info->total = total;
    return Z52_PCNNP_ERR_OK;
}

uint32_t z52_pcnnp_validate_header(
    const uint8_t *stock_hdr,
    uint32_t stock_hdr_len,
    uint32_t slot_capacity,
    const uint8_t *cand_hdr,
    uint32_t cand_hdr_len,
    uint32_t cand_file_size) {
    if (!stock_hdr || !cand_hdr ||
        stock_hdr_len < 0x90u || cand_hdr_len < 0x90u ||
        cand_file_size < 0x90u || cand_file_size > slot_capacity) {
        return Z52_PCNNP_ERR_BAD_SIZE;
    }
    if (pcnnp_rd_le32(cand_hdr) != FW_PCNNP_MAGIC_LO ||
        pcnnp_rd_le32(cand_hdr + 4u) != FW_PCNNP_MAGIC_HI) {
        return Z52_PCNNP_ERR_BAD_MAGIC;
    }
    if (pcnnp_rd_le32(cand_hdr + 0x08u) != FW_PCNNP_HDR_SIZE ||
        pcnnp_rd_le32(cand_hdr + 0x10u) != FW_PCNNP_VERSION) {
        return Z52_PCNNP_ERR_BAD_VER;
    }
    if (pcnnp_rd_le32(cand_hdr + 0x14u) > pcnnp_rd_le32(stock_hdr + 0x14u)) {
        return Z52_PCNNP_ERR_WORK_OVERFLOW;
    }

    pcnnp_stock_info_t stock;
    uint32_t rc = validate_stock(stock_hdr, stock_hdr_len, slot_capacity, &stock);
    if (rc != Z52_PCNNP_ERR_OK) {
        return rc;
    }

    const uint32_t end     = pcnnp_rd_le32(cand_hdr + 0x18u);
    const uint32_t payload = pcnnp_rd_le32(cand_hdr + 0x20u);
    const uint32_t total   = pcnnp_rd_le32(cand_hdr + 0x28u);

    if (total != cand_file_size) {
        return Z52_PCNNP_ERR_BAD_SIZE;
    }
    if (stock.end > cand_hdr_len ||
        end != stock.end ||
        payload != stock.payload ||
        total != stock.total ||
        !pcnnp_equal_bytes(stock_hdr, cand_hdr, stock.end)) {
        return Z52_PCNNP_ERR_SHAPE_MISMATCH;
    }
    return Z52_PCNNP_ERR_OK;
}

static uint32_t validate_z8m1_header_impl(
    const uint8_t *stock_hdr,
    uint32_t stock_hdr_len,
    uint32_t slot_capacity,
    const uint8_t *cand_hdr,
    uint32_t cand_hdr_len,
    uint32_t cand_file_size,
    uint32_t *out_payload_len,
    uint32_t *out_payload_crc,
    uint32_t *out_stock_hdr_end,
    uint32_t *out_stock_tot,
    uint32_t *out_resolved_slot) {
    if (!stock_hdr || !cand_hdr ||
        stock_hdr_len < 0x90u ||
        cand_hdr_len < Z52_PCNNP_Z8M1_HEADER_SIZE ||
        cand_file_size <= Z52_PCNNP_Z8M1_HEADER_SIZE ||
        !out_payload_len || !out_payload_crc ||
        !out_stock_hdr_end || !out_stock_tot) {
        return Z52_PCNNP_ERR_BAD_SIZE;
    }
    if (pcnnp_rd_le32(cand_hdr) != Z52_PCNNP_Z8M1_MAGIC) {
        return Z52_PCNNP_ERR_BAD_MAGIC;
    }
    if (z52_crc32(cand_hdr, 0x3Cu) != pcnnp_rd_le32(cand_hdr + 0x3Cu)) {
        return Z52_PCNNP_ERR_BAD_CRC;
    }
    if (pcnnp_rd_le32(cand_hdr + 0x04u) != Z52_PCNNP_Z8M1_VERSION ||
        pcnnp_rd_le32(cand_hdr + 0x0Cu) != 0u ||
        pcnnp_rd_le32(cand_hdr + 0x18u) != 0u) {
        return Z52_PCNNP_ERR_BAD_VER;
    }
    for (uint32_t i = 0x24u; i < 0x3Cu; ++i) {
        if (cand_hdr[i] != 0u) {
            return Z52_PCNNP_ERR_BAD_VER;
        }
    }
    uint32_t resolved_slot = 0u;
    if (!z52_pcnnp_detect_z8m1_slot(cand_hdr, cand_hdr_len, &resolved_slot)) {
        return Z52_PCNNP_ERR_SHAPE_MISMATCH;
    }

    pcnnp_stock_info_t stock;
    uint32_t rc = validate_stock(stock_hdr, stock_hdr_len, slot_capacity, &stock);
    if (rc != Z52_PCNNP_ERR_OK) {
        return rc;
    }

    const uint32_t payload   = pcnnp_rd_le32(cand_hdr + 0x10u);
    const uint32_t stock_end = pcnnp_rd_le32(cand_hdr + 0x1Cu);

    if (payload != cand_file_size - Z52_PCNNP_Z8M1_HEADER_SIZE) {
        return Z52_PCNNP_ERR_BAD_SIZE;
    }
    if (stock.end > Z52_PCNNP_HEADER_BYTES ||
        stock_end != stock.end ||
        payload != stock.payload) {
        return Z52_PCNNP_ERR_SHAPE_MISMATCH;
    }

    *out_payload_len   = payload;
    *out_payload_crc   = pcnnp_rd_le32(cand_hdr + 0x14u);
    *out_stock_hdr_end = stock.end;
    *out_stock_tot     = stock.total;
    if (out_resolved_slot) *out_resolved_slot = resolved_slot;
    return Z52_PCNNP_ERR_OK;
}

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
    uint32_t *out_stock_tot) {
    return validate_z8m1_header_impl(
        stock_hdr, stock_hdr_len, slot_capacity, cand_hdr, cand_hdr_len, cand_file_size,
        out_payload_len, out_payload_crc, out_stock_hdr_end, out_stock_tot, NULL);
}

uint32_t z52_pcnnp_parse_model(
    const uint8_t *rom,
    uint32_t cap,
    uint32_t slot,
    const uint8_t *header,
    uint32_t available,
    uint32_t file_size,
    z52_pcnnp_model_t *model) {
    if (!rom || !header || !model || available < 4u) {
        return Z52_PCNNP_ERR_BAD_SIZE;
    }

    const uint32_t stock_len = pcnnp_min_u32(cap, Z52_PCNNP_HEADER_BYTES);
    model->expected_crc = 0u;

    if (pcnnp_rd_le32(header) == Z52_PCNNP_Z8M1_MAGIC) {
        model->z8m1 = 1u;
        uint32_t target_slot = 0u;
        const uint32_t rc = validate_z8m1_header_impl(
            rom, stock_len, cap, header, available, file_size,
            &model->payload, &model->expected_crc, &model->end, &model->total, &target_slot);
        if (rc != Z52_PCNNP_ERR_OK) {
            return rc;
        }
        return (target_slot == slot)
            ? Z52_PCNNP_ERR_OK : Z52_PCNNP_ERR_SHAPE_MISMATCH;
    }

    model->z8m1 = 0u;
    const uint32_t rc = z52_pcnnp_validate_header(
        rom, stock_len, cap, header, available, file_size);
    if (rc != Z52_PCNNP_ERR_OK) {
        return rc;
    }
    model->end     = pcnnp_rd_le32(rom + 0x18u);
    model->payload = pcnnp_rd_le32(rom + 0x20u);
    model->total   = pcnnp_rd_le32(rom + 0x28u);
    return Z52_PCNNP_ERR_OK;
}

int z52_pcnnp_detect_z8m1_slot(
    const uint8_t *header,
    uint32_t available,
    uint32_t *out_slot) {
    if (!header || !out_slot || available < 0x0Cu) return 0;
    if (pcnnp_rd_le32(header) != Z52_PCNNP_Z8M1_MAGIC) return 0;
    const uint32_t raw_slot = pcnnp_rd_le32(header + 0x08u);
    /* Universal model tag (+0x20, e.g. 700/740/744/750/754 -> Z5 II slot) takes
     * precedence over source-body slot index (+0x08) for cross-body Z8M1 files. */
    if (available >= 0x24u) {
        const uint32_t tag = pcnnp_rd_le32(header + 0x20u);
        if (tag != 0u) {
            const int mapped = fw_pcnnp_model_id_to_slot(tag);
            if (mapped >= 0) {
                *out_slot = (uint32_t)mapped;
                return 1;
            }
            /* Z8 Bird 744 Z8M1 containers store model revision (1..99) in +0x20
             * with slot=0, unique payload & stock_hdr_end -> Z5 II Slot 8 (744). */
            if (raw_slot == 0u && tag < 100u &&
                pcnnp_rd_le32(header + 0x10u) == FW_PCNNP_Z8_BIRD744_PAYLOAD &&
                pcnnp_rd_le32(header + 0x1Cu) == FW_PCNNP_Z8_BIRD744_HDR_END) {
                const int bird_slot = fw_pcnnp_model_id_to_slot(744u);
                if (bird_slot >= 0) {
                    *out_slot = (uint32_t)bird_slot;
                    return 1;
                }
            }
            return 0;
        }
    }
    if (raw_slot >= FW_PCNNP_SLOT_COUNT) return 0;
    *out_slot = raw_slot;
    return 1;
}

int z52_pcnnp_parse_filename_slot(const char *name) {
    if (!name) return -1;
    const char *base = pcnnp_basename(name);
    static const char k_prefix[5] = {'S', 'L', 'O', 'T', '0'};
    static const char k_sfx_pcn[5] = {'.', 'P', 'C', 'N', '\0'};
    static const char k_sfx_bin[5] = {'.', 'B', 'I', 'N', '\0'};
    for (uint32_t i = 0u; i < 5u; ++i) {
        if (pcnnp_ascii_upper(base[i]) != k_prefix[i]) return -1;
    }
    const char d = base[5];
    if (d < '0' || d > '9') return -1;
    int match_pcn = 1, match_bin = 1;
    for (uint32_t i = 0u; i < 5u; ++i) {
        char c = pcnnp_ascii_upper(base[6u + i]);
        if (c != k_sfx_pcn[i]) match_pcn = 0;
        if (c != k_sfx_bin[i]) match_bin = 0;
    }
    if (!match_pcn && !match_bin) return -1;
    return (int)(d - '0');
}

/* Complete EXPEED 7 IPU opcode grammar verified across all 10 C1.20 ROM slots. */
static int ipu_is_coeff_block_op(uint16_t op) {
    return (op & 0xF8FFu) == 0xA000u ||
           ((op & 0xF800u) == 0x8000u && (op & 0x000Fu) == 0u);
}

static int ipu_is_scalar_bias_op(uint16_t op) {
    return (op & 0xFE0Fu) == 0x7E00u;
}

static int ipu_is_transfer_op(uint16_t op) {
    return op == 0x200Cu || op == 0x2200u ||
           op == 0x3000u || op == 0x3100u || op == 0x3200u || op == 0x3300u;
}

static int ipu_is_two_word_op(uint16_t op) {
    return (op & 0xFF00u) == 0x4C00u ||
           op == 0x2808u || op == 0x2818u || op == 0x2828u ||
           op == 0x280Cu || op == 0x281Cu || op == 0x282Cu;
}

static int ipu_is_remap_op(uint16_t op) {
    return op == 0x68A0u || op == 0x69A0u || op == 0x6820u ||
           op == 0x6680u || op == 0x6600u || op == 0x6780u || op == 0x6700u;
}

static int ipu_is_one_word_op(uint16_t op) {
    return op == 0x7000u || op == 0x7001u || op == 0x7004u ||
           op == 0x7010u || op == 0x7011u || op == 0x7014u ||
           op == 0x7040u || op == 0x7041u || op == 0x7044u ||
           op == 0x4080u || op == 0x4480u || op == 0x4481u ||
           op == 0x449Au || op == 0x00FFu || op == 0x0FFFu;
}

static int ipu_fp16_is_valid(uint16_t hw) {
    const uint16_t abs_bits = hw & 0x7FFFu;
    /* Reject Inf/NaN (>= 0x7C00) and subnormals (0 < abs < 0x0400); allow +/-0.0. */
    return !(abs_bits >= 0x7C00u || (abs_bits != 0u && abs_bits < 0x0400u));
}

static int ipu_fixed_words_match(
    const uint8_t *cand, const uint8_t *rom, uint32_t widx, uint32_t count,
    uint32_t *out_fail_offset) {
    for (uint32_t k = 0u; k < count; ++k) {
        const uint32_t off = (widx + k) * 2u;
        if (pcnnp_rd_le16(cand + off) != pcnnp_rd_le16(rom + off)) {
            if (out_fail_offset) *out_fail_offset = off;
            return 0;
        }
    }
    return 1;
}

uint32_t z52_pcnnp_validate_payload_stream(
    const uint8_t *cand_payload,
    const uint8_t *rom_payload,
    uint32_t payload_bytes,
    uint32_t *out_fail_offset) {
    if (out_fail_offset) *out_fail_offset = UINT32_MAX;
    if (!cand_payload || !rom_payload || payload_bytes == 0u) {
        if (out_fail_offset) *out_fail_offset = 0u;
        return Z52_PCNNP_ERR_BAD_SIZE;
    }

    /* Fast path: byte-identical to stock ROM is always valid for all 10 slots. */
    if (pcnnp_equal_bytes(cand_payload, rom_payload, payload_bytes)) {
        return Z52_PCNNP_ERR_OK;
    }

    if ((payload_bytes & 1u) != 0u || payload_bytes < 6u) {
        if (out_fail_offset) *out_fail_offset = 0u;
        return Z52_PCNNP_ERR_SKELETON;
    }

    const uint32_t nwords = payload_bytes >> 1u;
    uint32_t i = 0u;
    uint32_t coeff_blocks = 0u;

    while (i < nwords) {
        const uint16_t op = pcnnp_rd_le16(rom_payload + i * 2u);
        uint32_t fixed_len = 0u;

        if (ipu_is_coeff_block_op(op)) {
            const uint32_t data_w = 256u + ((op & 0x0200u) ? 16u : 0u);
            if (i + 3u + data_w > nwords) {
                if (out_fail_offset) *out_fail_offset = i * 2u;
                return Z52_PCNNP_ERR_SKELETON;
            }
            if (!ipu_fixed_words_match(cand_payload, rom_payload, i, 3u, out_fail_offset)) {
                return Z52_PCNNP_ERR_SKELETON;
            }
            for (uint32_t k = 0u; k < data_w; ++k) {
                const uint32_t off = (i + 3u + k) * 2u;
                if (!ipu_fp16_is_valid(pcnnp_rd_le16(cand_payload + off))) {
                    if (out_fail_offset) *out_fail_offset = off;
                    return Z52_PCNNP_ERR_FP16_INVALID;
                }
            }
            coeff_blocks++;
            i += 3u + data_w;
            continue;
        }

        if (ipu_is_scalar_bias_op(op)) {
            if (i + 4u > nwords) {
                if (out_fail_offset) *out_fail_offset = i * 2u;
                return Z52_PCNNP_ERR_SKELETON;
            }
            if (!ipu_fixed_words_match(cand_payload, rom_payload, i, 3u, out_fail_offset)) {
                return Z52_PCNNP_ERR_SKELETON;
            }
            const uint32_t off = (i + 3u) * 2u;
            if (!ipu_fp16_is_valid(pcnnp_rd_le16(cand_payload + off))) {
                if (out_fail_offset) *out_fail_offset = off;
                return Z52_PCNNP_ERR_FP16_INVALID;
            }
            i += 4u;
            continue;
        }

        if (ipu_is_transfer_op(op)) {
            fixed_len = 6u;
        } else if (ipu_is_two_word_op(op)) {
            fixed_len = 2u;
        } else if (ipu_is_remap_op(op)) {
            fixed_len = 3u;
        } else if (ipu_is_one_word_op(op)) {
            fixed_len = 1u;
        } else if (op == 0x4400u) {
            fixed_len = 8u;
        } else if (op == 0x0000u) {
            if (i + 1u != nwords) {
                if (out_fail_offset) *out_fail_offset = i * 2u;
                return Z52_PCNNP_ERR_SKELETON;
            }
            fixed_len = 1u;
        } else {
            if (out_fail_offset) *out_fail_offset = i * 2u;
            return Z52_PCNNP_ERR_SKELETON;
        }

        if (i + fixed_len > nwords) {
            if (out_fail_offset) *out_fail_offset = i * 2u;
            return Z52_PCNNP_ERR_SKELETON;
        }
        if (!ipu_fixed_words_match(cand_payload, rom_payload, i, fixed_len, out_fail_offset)) {
            return Z52_PCNNP_ERR_SKELETON;
        }
        i += fixed_len;
    }

    if (coeff_blocks == 0u) {
        if (out_fail_offset) *out_fail_offset = 0u;
        return Z52_PCNNP_ERR_SKELETON;
    }
    return Z52_PCNNP_ERR_OK;
}
