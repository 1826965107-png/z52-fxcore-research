#include "pcnnp_validate.h"
#include "z52_crc32.h"

/* Pure-RO, hardware-independent PCNNP v2.01 & Z8M1 v1 header validation. */

static inline uint32_t rd_le32_b(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) |
           ((uint32_t)p[3] << 24u);
}

static inline uint64_t align16_u64(uint64_t value) {
    return (value + 15ULL) & ~15ULL;
}

static inline uint32_t min_u32(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

static uint32_t bytes_equal(const uint8_t *a, const uint8_t *b, uint32_t len) {
    uint32_t diff = 0u;
    for (uint32_t i = 0u; i < len; ++i) {
        diff |= (uint32_t)(a[i] ^ b[i]);
    }
    return diff == 0u ? 1u : 0u;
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
    if (rd_le32_b(stock) != FW_PCNNP_MAGIC_LO ||
        rd_le32_b(stock + 4u) != FW_PCNNP_MAGIC_HI) {
        return Z52_PCNNP_ERR_BAD_MAGIC;
    }
    if (rd_le32_b(stock + 0x08u) != FW_PCNNP_HDR_SIZE ||
        rd_le32_b(stock + 0x10u) != FW_PCNNP_VERSION) {
        return Z52_PCNNP_ERR_BAD_VER;
    }

    const uint32_t end     = rd_le32_b(stock + 0x18u);
    const uint32_t payload = rd_le32_b(stock + 0x20u);
    const uint32_t total   = rd_le32_b(stock + 0x28u);
    const uint32_t inputs  = rd_le32_b(stock + 0x40u);
    const uint32_t outputs = rd_le32_b(stock + 0x44u);
    const uint32_t stride  = rd_le32_b(stock + 0x48u);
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
    if (rd_le32_b(cand_hdr) != FW_PCNNP_MAGIC_LO ||
        rd_le32_b(cand_hdr + 4u) != FW_PCNNP_MAGIC_HI) {
        return Z52_PCNNP_ERR_BAD_MAGIC;
    }
    if (rd_le32_b(cand_hdr + 0x08u) != FW_PCNNP_HDR_SIZE ||
        rd_le32_b(cand_hdr + 0x10u) != FW_PCNNP_VERSION) {
        return Z52_PCNNP_ERR_BAD_VER;
    }
    if (rd_le32_b(cand_hdr + 0x14u) > rd_le32_b(stock_hdr + 0x14u)) {
        return Z52_PCNNP_ERR_WORK_OVERFLOW;
    }

    pcnnp_stock_info_t stock;
    uint32_t rc = validate_stock(stock_hdr, stock_hdr_len, slot_capacity, &stock);
    if (rc != Z52_PCNNP_ERR_OK) {
        return rc;
    }

    const uint32_t end     = rd_le32_b(cand_hdr + 0x18u);
    const uint32_t payload = rd_le32_b(cand_hdr + 0x20u);
    const uint32_t total   = rd_le32_b(cand_hdr + 0x28u);

    if (total != cand_file_size) {
        return Z52_PCNNP_ERR_BAD_SIZE;
    }
    if (stock.end > cand_hdr_len ||
        end != stock.end ||
        payload != stock.payload ||
        total != stock.total ||
        align16_u64((uint64_t)end + payload) != (uint64_t)cand_file_size ||
        !bytes_equal(stock_hdr, cand_hdr, stock.end)) {
        return Z52_PCNNP_ERR_SHAPE_MISMATCH;
    }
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
    if (!stock_hdr || !cand_hdr ||
        stock_hdr_len < 0x90u ||
        cand_hdr_len < Z52_PCNNP_Z8M1_HEADER_SIZE ||
        cand_file_size <= Z52_PCNNP_Z8M1_HEADER_SIZE ||
        !out_payload_len || !out_payload_crc ||
        !out_stock_hdr_end || !out_stock_tot) {
        return Z52_PCNNP_ERR_BAD_SIZE;
    }
    if (rd_le32_b(cand_hdr) != Z52_PCNNP_Z8M1_MAGIC) {
        return Z52_PCNNP_ERR_BAD_MAGIC;
    }
    if (z52_crc32(cand_hdr, 0x3Cu) != rd_le32_b(cand_hdr + 0x3Cu)) {
        return Z52_PCNNP_ERR_BAD_CRC;
    }
    if (rd_le32_b(cand_hdr + 0x04u) != Z52_PCNNP_Z8M1_VERSION ||
        rd_le32_b(cand_hdr + 0x0Cu) != 0u ||
        rd_le32_b(cand_hdr + 0x18u) != 0u) {
        return Z52_PCNNP_ERR_BAD_VER;
    }
    for (uint32_t i = 0x24u; i < 0x3Cu; ++i) {
        if (cand_hdr[i] != 0u) {
            return Z52_PCNNP_ERR_BAD_VER;
        }
    }
    if (rd_le32_b(cand_hdr + 0x08u) >= FW_PCNNP_SLOT_COUNT) {
        return Z52_PCNNP_ERR_SHAPE_MISMATCH;
    }

    pcnnp_stock_info_t stock;
    uint32_t rc = validate_stock(stock_hdr, stock_hdr_len, slot_capacity, &stock);
    if (rc != Z52_PCNNP_ERR_OK) {
        return rc;
    }

    const uint32_t payload   = rd_le32_b(cand_hdr + 0x10u);
    const uint32_t stock_end = rd_le32_b(cand_hdr + 0x1Cu);

    if (payload != cand_file_size - Z52_PCNNP_Z8M1_HEADER_SIZE) {
        return Z52_PCNNP_ERR_BAD_SIZE;
    }
    if (stock.end > Z52_PCNNP_HEADER_BYTES ||
        stock_end != stock.end ||
        payload != stock.payload ||
        align16_u64((uint64_t)stock_end + payload) != stock.total) {
        return Z52_PCNNP_ERR_SHAPE_MISMATCH;
    }

    *out_payload_len   = payload;
    *out_payload_crc   = rd_le32_b(cand_hdr + 0x14u);
    *out_stock_hdr_end = stock.end;
    *out_stock_tot     = stock.total;
    return Z52_PCNNP_ERR_OK;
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

    const uint32_t stock_len = min_u32(cap, Z52_PCNNP_HEADER_BYTES);
    model->expected_crc = 0u;

    if (rd_le32_b(header) == Z52_PCNNP_Z8M1_MAGIC) {
        model->z8m1 = 1u;
        const uint32_t rc = z52_pcnnp_validate_z8m1_header(
            rom, stock_len, cap, header, available, file_size,
            &model->payload, &model->expected_crc, &model->end, &model->total);
        if (rc != Z52_PCNNP_ERR_OK) {
            return rc;
        }
        return (rd_le32_b(header + 0x08u) == slot)
            ? Z52_PCNNP_ERR_OK : Z52_PCNNP_ERR_SHAPE_MISMATCH;
    }

    model->z8m1 = 0u;
    const uint32_t rc = z52_pcnnp_validate_header(
        rom, stock_len, cap, header, available, file_size);
    if (rc != Z52_PCNNP_ERR_OK) {
        return rc;
    }
    model->end     = rd_le32_b(rom + 0x18u);
    model->payload = rd_le32_b(rom + 0x20u);
    model->total   = rd_le32_b(rom + 0x28u);
    return Z52_PCNNP_ERR_OK;
}

int z52_pcnnp_detect_z8m1_slot(
    const uint8_t *header,
    uint32_t available,
    uint32_t *out_slot) {
    if (!header || !out_slot || available < 0x0Cu) return 0;
    if (rd_le32_b(header) != Z52_PCNNP_Z8M1_MAGIC) return 0;
    const uint32_t slot = rd_le32_b(header + 0x08u);
    if (slot >= FW_PCNNP_SLOT_COUNT) return 0;
    *out_slot = slot;
    return 1;
}

static char ascii_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - ('a' - 'A')) : c;
}

int z52_pcnnp_parse_filename_slot(const char *name) {
    if (!name) return -1;
    const char *base = name;
    for (const char *p = name; *p != '\0'; ++p) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }
    static const char k_prefix[5] = {'S', 'L', 'O', 'T', '0'};
    static const char k_suffix[5] = {'.', 'P', 'C', 'N', '\0'};
    for (uint32_t i = 0u; i < 5u; ++i) {
        if (ascii_upper(base[i]) != k_prefix[i]) return -1;
    }
    const char d = base[5];
    if (d < '0' || d > '9') return -1;
    for (uint32_t i = 0u; i < 5u; ++i) {
        if (ascii_upper(base[6u + i]) != k_suffix[i]) return -1;
    }
    return (int)(d - '0');
}
