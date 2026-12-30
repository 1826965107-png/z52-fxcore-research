#include "z52_cube_fit_internal.h"

/* ============================================================================
 * Video LUT: 17^3 YUV->YUV Tetrahedral 3D LUT Baker & .ZVL Library I/O
 *   - Direct PCHIP neutral y1d in Q4 (integer in y1d[0..255], frac in table[0..255][3])
 *   - Piecewise Log chroma window [32..224]: outer [32..80],[176..224] step 24,
 *     inner [80..176] step 8 (preserves full inner Log resolution without outer clipping)
 *   - Exact tetrahedral evaluation from Q15 17^3 uint16_t RGB cube
 * ============================================================================ */

/* Piecewise Log chroma knots: ui=0..1 step 24, ui=2..14 step 8 (ui=8 -> 128), ui=15..16 step 24 */
static const uint8_t k_pw_chroma_knots[Z52_V3D_GRID] = {
    32u,  56u,
    80u,  88u,  96u, 104u, 112u, 120u, 128u, 136u, 144u, 152u, 160u, 168u, 176u,
    200u, 224u,
};

void z52_zvl_slot_path(uint32_t slot, char *out, uint32_t cap) {
    char num[8];
    z52_strlcpy(out, "Z52\\LIB\\VIDEO\\S", cap);
    z52_fmt_u32(num, sizeof(num), slot, 2u);
    z52_strlcat(out, num, cap);
    z52_strlcat(out, ".ZVL", cap);
}

static inline uint8_t v3d_clamp_u8(int32_t v) {
    if (v < 0) return 0u;
    if (v > 255) return 255u;
    return (uint8_t)v;
}

static inline void v3d_rgb_to_yuv_f(
    float r, float g, float b, float *yf, float *cbf, float *crf) {
    *yf  = (0.299f * r + 0.587f * g + 0.114f * b) * 255.0f;
    *cbf = (-0.168736f * r - 0.331264f * g + 0.5f * b) * 255.0f + 128.0f;
    *crf = (0.5f * r - 0.418688f * g - 0.081312f * b) * 255.0f + 128.0f;
}

void z52_cube_bake_video_3dlut(
    const uint16_t    *rgb17_u16,
    const float        neut_raw[65][3],
    uint32_t           neut_n,
    uint32_t           slot,
    z52_video_3dlut_t *out_v3d) {
    if (!rgb17_u16 || !out_v3d) return;

    uint8_t *raw = (uint8_t *)out_v3d;
    for (uint32_t i = 0u; i < sizeof(z52_video_3dlut_t); i++) raw[i] = 0u;

    /* 1. Full-resolution neutral-axis 1D luma table in Q4 (0..4080):
     *    integer part in y1d[0..255], Q4 fractional nibble in table[0..255][3]. */
    for (uint32_t y = 0u; y < 256u; y++) {
        float yf = (float)y * (1.0f / 255.0f);
        float or_, og_, ob_, oy, ocb, ocr;
        if (neut_raw && neut_n >= 2u) {
            z52_cf_pchip_neutral(neut_raw, neut_n, yf, &or_, &og_, &ob_);
        } else {
            z52_cf_eval_rgb17_u16(rgb17_u16, yf, yf, yf, &or_, &og_, &ob_);
        }
        v3d_rgb_to_yuv_f(or_, og_, ob_, &oy, &ocb, &ocr);
        if (oy < 0.0f) oy = 0.0f;
        if (oy > 255.0f) oy = 255.0f;
        int32_t q4 = cf_iround(oy * 16.0f);
        if (q4 < 0) q4 = 0;
        if (q4 > 255 * 16) q4 = 255 * 16;
        out_v3d->y1d[y]      = (uint8_t)(q4 >> 4);
        out_v3d->table[y][3] = (uint8_t)(q4 & 15);
    }

    /* 2. 17^3 YUV->(dY, Cb', Cr') table in BT.601 Full range with piecewise Log chroma knots.
     *    dy is measured against float neutral luma at the exact node yf = yi/16 so neutral
     *    nodes (yi, 8, 8) always carry dy == 0 and preserve the Q4 PCHIP neutral ramp cleanly. */
    uint32_t idx = 0u;
    for (uint32_t yi = 0u; yi < Z52_V3D_GRID; yi++) {
        float yf = (float)yi * (1.0f / 16.0f);
        float nr, ng, nb, y_base_f, ncb, ncr;
        z52_cf_eval_rgb17_u16(rgb17_u16, yf, yf, yf, &nr, &ng, &nb);
        v3d_rgb_to_yuv_f(nr, ng, nb, &y_base_f, &ncb, &ncr);
        for (uint32_t ui = 0u; ui < Z52_V3D_GRID; ui++) {
            float cbf = ((float)k_pw_chroma_knots[ui] - 128.0f) * (1.0f / 255.0f);
            for (uint32_t vi = 0u; vi < Z52_V3D_GRID; vi++) {
                float crf = ((float)k_pw_chroma_knots[vi] - 128.0f) * (1.0f / 255.0f);
                float r_in = cf_clamp01(yf + 1.402f * crf);
                float g_in = cf_clamp01(yf - 0.344136f * cbf - 0.714136f * crf);
                float b_in = cf_clamp01(yf + 1.772f * cbf);
                float or_, og_, ob_, oy, ocb, ocr;
                z52_cf_eval_rgb17_u16(rgb17_u16, r_in, g_in, b_in, &or_, &og_, &ob_);
                v3d_rgb_to_yuv_f(or_, og_, ob_, &oy, &ocb, &ocr);
                int32_t dy = cf_iround(oy - y_base_f);
                if (dy < -127) dy = -127;
                if (dy > 127)  dy = 127;
                out_v3d->table[idx][0] = (uint8_t)(dy + 128);
                out_v3d->table[idx][1] = v3d_clamp_u8(cf_iround(ocb));
                out_v3d->table[idx][2] = v3d_clamp_u8(cf_iround(ocr));
                if (idx >= 256u) {
                    out_v3d->table[idx][3] = 0u;
                }
                idx++;
            }
        }
    }

    out_v3d->magic = Z52_V3D_MAGIC;
    out_v3d->grid  = (uint16_t)Z52_V3D_GRID;
    out_v3d->c_lo  = (uint8_t)Z52_V3D_PW_C_LO;
    out_v3d->c_hi  = (uint8_t)Z52_V3D_PW_C_HI;
    out_v3d->slot  = slot;
    out_v3d->crc32 = z52_crc32(out_v3d->y1d, sizeof(out_v3d->y1d) + sizeof(out_v3d->table));
}

int32_t z52_zvl_build_candidate(
    const z52_file_ref_t *ref,
    uint32_t              slot,
    const z52_asset_io_t *io,
    uint8_t              *out_buf,
    uint32_t              out_cap,
    uint32_t             *out_len,
    z52_zvl_header_t     *out_hdr) {
    /* Caller owns z52_lut_scratch_try_lock() for the full import+write+verify transaction. */
    if (!ref || !out_buf || out_cap < (uint32_t)Z52_ZVL_FILE_SIZE || slot < 2u || slot > 16u) {
        return Z52_ASSET_ERR_ARG;
    }

    z52_cube_parsed_t *parsed = (z52_cube_parsed_t *)(uintptr_t)Z52_LUT_IMPORT_WORK_VA;
    char title[64];
    uint16_t cube_sz = 0u;
    int32_t rc = z52_cf_stream_parse_cube_ref(ref, io, parsed, title, sizeof(title), &cube_sz);
    if (rc != Z52_ASSET_OK) {
        return rc;
    }

    for (uint32_t i = 0u; i < Z52_ZVL_HDR_SIZE; i++) out_buf[i] = 0u;
    z52_zvl_header_t  *hdr = (z52_zvl_header_t *)out_buf;
    z52_video_3dlut_t *v3d = (z52_video_3dlut_t *)(out_buf + Z52_ZVL_HDR_SIZE);

    z52_cube_bake_video_3dlut(parsed->rgb17, parsed->neut_raw, parsed->neut_n, slot, v3d);

    hdr->magic     = Z52_ZVL_MAGIC;
    hdr->version   = Z52_ZVL_VERSION;
    hdr->cube_size = cube_sz;
    hdr->va_crc32  = v3d->crc32;
    hdr->flags     = 0u;
    z52_cf_choose_name(title, ref->display_name, hdr->name, sizeof(hdr->name), hdr->short_name, sizeof(hdr->short_name));

    if (out_hdr) z52_cf_copy_bytes(out_hdr, hdr, sizeof(*hdr));
    if (out_len) *out_len = (uint32_t)Z52_ZVL_FILE_SIZE;
    return Z52_ASSET_OK;
}

int32_t z52_zvl_validate_and_decode(
    const uint8_t     *raw,
    uint32_t           raw_len,
    uint32_t           expected_slot,
    z52_zvl_header_t  *out_hdr,
    z52_video_3dlut_t *out_v3d) {
    if (!raw || raw_len != (uint32_t)Z52_ZVL_FILE_SIZE) return Z52_ASSET_ERR_FORMAT;
    const z52_zvl_header_t  *h   = (const z52_zvl_header_t *)raw;
    const z52_video_3dlut_t *v3d = (const z52_video_3dlut_t *)(raw + Z52_ZVL_HDR_SIZE);
    if (h->magic != Z52_ZVL_MAGIC || h->version != Z52_ZVL_VERSION ||
        v3d->magic != Z52_V3D_MAGIC || v3d->grid != Z52_V3D_GRID || v3d->c_hi <= v3d->c_lo) {
        return Z52_ASSET_ERR_FORMAT;
    }
    uint32_t calc = z52_crc32(v3d->y1d, sizeof(v3d->y1d) + sizeof(v3d->table));
    if (calc != v3d->crc32 || calc != h->va_crc32) {
        return Z52_ASSET_ERR_VERIFY;
    }
    if (out_hdr) {
        z52_cf_copy_bytes(out_hdr, h, sizeof(*h));
        out_hdr->name[Z52_CUBE_NAME_MAX - 1u] = '\0';
        out_hdr->short_name[Z52_CUBE_SHORT_MAX - 1u] = '\0';
    }
    if (out_v3d) {
        z52_cf_copy_bytes(out_v3d, v3d, sizeof(*v3d));
        if (expected_slot >= 2u && expected_slot <= 16u) {
            out_v3d->slot = expected_slot;
        }
    }
    return Z52_ASSET_OK;
}
