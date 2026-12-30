#include "photo_fx.h"
#include "z52_mem.h"

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

/* Pure-RO AArch64 NEON + L1D-Hot Streaming Mist & Film Grain DSP Kernel
 * (ZERO writable .data/.bss; split from features/photo/photo_fx/photo_fx.c). */

#if defined(__clang__)
#define FX_NO_VEC _Pragma("clang loop vectorize(disable) unroll(disable)")
#else
#define FX_NO_VEC
#endif

#define FX_JPEG_MAX_W         8192u
#define FX_CELL_SHIFT_MIN     2u       /* 4x4 cells (1024x682 LCD LV) */
#define FX_CELL_SHIFT_MAX     5u       /* 32x32 cells (6048x4032 24MP JPEG) */
#define FX_MAX_GRID_W         Z52_PHOTO_FX_MAX_GRID_W /* 256 */
#define FX_VBLUR_RING         Z52_PHOTO_FX_VBLUR_RING /* 9 */
#define FX_BLACK_MIST_THRESH  176u     /* Highlight extraction threshold for Black Mist */

static inline uint8_t fx_clamp_u8(int32_t v) {
    if (v < 0) {
        return 0u;
    }
    if (v > 255) {
        return 255u;
    }
    return (uint8_t)v;
}

static inline const uint16_t *fx_ring_row(
    const uint16_t hrow[FX_VBLUR_RING][FX_MAX_GRID_W],
    int32_t idx, uint32_t gh) {
    if (idx < 0) {
        idx = 0;
    } else if ((uint32_t)idx >= gh) {
        idx = (int32_t)(gh - 1u);
    }
    return hrow[(uint32_t)idx % FX_VBLUR_RING];
}

/* Vertical binomial blur matching v_passes in {1, 2, 3, 4} over 9-row ring (edge-replicated):
 *   v=1: [1, 2, 1] / 4
 *   v=2: [1, 4, 6, 4, 1] / 16
 *   v=3: [1, 6, 15, 20, 15, 6, 1] / 64
 *   v=4: [1, 8, 28, 56, 70, 56, 28, 8, 1] / 256 */
static void fx_vblur_ring_row(
    const uint16_t hrow[FX_VBLUR_RING][FX_MAX_GRID_W],
    int32_t center_by, uint32_t gh, uint32_t gw, uint32_t v_passes,
    uint16_t *dst) {
    const uint16_t *r0 = fx_ring_row(hrow, center_by, gh);
    const uint16_t *rm1 = fx_ring_row(hrow, center_by - 1, gh);
    const uint16_t *rp1 = fx_ring_row(hrow, center_by + 1, gh);
    uint32_t bx = 0u;

    if (v_passes <= 1u) {
#if defined(__aarch64__) && defined(__ARM_NEON)
        for (; bx + 8u <= gw; bx += 8u) {
            uint16x8_t p = vld1q_u16(rm1 + bx);
            uint16x8_t c = vld1q_u16(r0  + bx);
            uint16x8_t n = vld1q_u16(rp1 + bx);
            vst1q_u16(dst + bx, vrhaddq_u16(vhaddq_u16(p, n), c));
        }
#endif
        for (; bx < gw; bx++) {
            uint32_t v = (uint32_t)rm1[bx] + ((uint32_t)r0[bx] << 1) + (uint32_t)rp1[bx] + 2u;
            dst[bx] = (uint16_t)(v >> 2);
        }
        return;
    }

    const uint16_t *rm2 = fx_ring_row(hrow, center_by - 2, gh);
    const uint16_t *rp2 = fx_ring_row(hrow, center_by + 2, gh);
    if (v_passes == 2u) {
#if defined(__aarch64__) && defined(__ARM_NEON)
        for (; bx + 8u <= gw; bx += 8u) {
            uint16x8_t v0 = vld1q_u16(r0  + bx);
            uint16x8_t a1 = vld1q_u16(rm1 + bx), b1 = vld1q_u16(rp1 + bx);
            uint16x8_t a2 = vld1q_u16(rm2 + bx), b2 = vld1q_u16(rp2 + bx);
            uint32x4_t lo = vaddl_u16(vget_low_u16(a2), vget_low_u16(b2));
            uint32x4_t hi = vaddl_high_u16(a2, b2);
            lo = vmlaq_n_u32(lo, vaddl_u16(vget_low_u16(a1), vget_low_u16(b1)), 4u);
            hi = vmlaq_n_u32(hi, vaddl_high_u16(a1, b1), 4u);
            lo = vmlal_n_u16(lo, vget_low_u16(v0), 6u);
            hi = vmlal_high_n_u16(hi, v0, 6u);
            vst1q_u16(dst + bx, vrshrn_high_n_u32(vrshrn_n_u32(lo, 4), hi, 4));
        }
#endif
        for (; bx < gw; bx++) {
            uint32_t v = ((uint32_t)rm2[bx] + (uint32_t)rp2[bx])
                       + (((uint32_t)rm1[bx] + (uint32_t)rp1[bx]) << 2)
                       + (uint32_t)r0[bx] * 6u + 8u;
            dst[bx] = (uint16_t)(v >> 4);
        }
        return;
    }

    const uint16_t *rm3 = fx_ring_row(hrow, center_by - 3, gh);
    const uint16_t *rp3 = fx_ring_row(hrow, center_by + 3, gh);
    if (v_passes == 3u) {
#if defined(__aarch64__) && defined(__ARM_NEON)
        for (; bx + 8u <= gw; bx += 8u) {
            uint16x8_t v0 = vld1q_u16(r0  + bx);
            uint16x8_t a1 = vld1q_u16(rm1 + bx), b1 = vld1q_u16(rp1 + bx);
            uint16x8_t a2 = vld1q_u16(rm2 + bx), b2 = vld1q_u16(rp2 + bx);
            uint16x8_t a3 = vld1q_u16(rm3 + bx), b3 = vld1q_u16(rp3 + bx);
            uint32x4_t lo = vaddl_u16(vget_low_u16(a3), vget_low_u16(b3));
            uint32x4_t hi = vaddl_high_u16(a3, b3);
            lo = vmlaq_n_u32(lo, vaddl_u16(vget_low_u16(a2), vget_low_u16(b2)), 6u);
            hi = vmlaq_n_u32(hi, vaddl_high_u16(a2, b2), 6u);
            lo = vmlaq_n_u32(lo, vaddl_u16(vget_low_u16(a1), vget_low_u16(b1)), 15u);
            hi = vmlaq_n_u32(hi, vaddl_high_u16(a1, b1), 15u);
            lo = vmlal_n_u16(lo, vget_low_u16(v0), 20u);
            hi = vmlal_high_n_u16(hi, v0, 20u);
            vst1q_u16(dst + bx, vrshrn_high_n_u32(vrshrn_n_u32(lo, 6), hi, 6));
        }
#endif
        for (; bx < gw; bx++) {
            uint32_t v = ((uint32_t)rm3[bx] + (uint32_t)rp3[bx])
                       + ((uint32_t)rm2[bx] + (uint32_t)rp2[bx]) * 6u
                       + ((uint32_t)rm1[bx] + (uint32_t)rp1[bx]) * 15u
                       + (uint32_t)r0[bx] * 20u + 32u;
            dst[bx] = (uint16_t)(v >> 6);
        }
        return;
    }

    const uint16_t *rm4 = fx_ring_row(hrow, center_by - 4, gh);
    const uint16_t *rp4 = fx_ring_row(hrow, center_by + 4, gh);
#if defined(__aarch64__) && defined(__ARM_NEON)
    for (; bx + 8u <= gw; bx += 8u) {
        uint16x8_t v0 = vld1q_u16(r0  + bx);
        uint16x8_t a1 = vld1q_u16(rm1 + bx), b1 = vld1q_u16(rp1 + bx);
        uint16x8_t a2 = vld1q_u16(rm2 + bx), b2 = vld1q_u16(rp2 + bx);
        uint16x8_t a3 = vld1q_u16(rm3 + bx), b3 = vld1q_u16(rp3 + bx);
        uint16x8_t a4 = vld1q_u16(rm4 + bx), b4 = vld1q_u16(rp4 + bx);
        uint32x4_t lo = vaddl_u16(vget_low_u16(a4), vget_low_u16(b4));
        uint32x4_t hi = vaddl_high_u16(a4, b4);
        lo = vmlaq_n_u32(lo, vaddl_u16(vget_low_u16(a3), vget_low_u16(b3)), 8u);
        hi = vmlaq_n_u32(hi, vaddl_high_u16(a3, b3), 8u);
        lo = vmlaq_n_u32(lo, vaddl_u16(vget_low_u16(a2), vget_low_u16(b2)), 28u);
        hi = vmlaq_n_u32(hi, vaddl_high_u16(a2, b2), 28u);
        lo = vmlaq_n_u32(lo, vaddl_u16(vget_low_u16(a1), vget_low_u16(b1)), 56u);
        hi = vmlaq_n_u32(hi, vaddl_high_u16(a1, b1), 56u);
        lo = vmlal_n_u16(lo, vget_low_u16(v0), 70u);
        hi = vmlal_high_n_u16(hi, v0, 70u);
        vst1q_u16(dst + bx, vrshrn_high_n_u32(vrshrn_n_u32(lo, 8), hi, 8));
    }
#endif
    for (; bx < gw; bx++) {
        uint32_t v = ((uint32_t)rm4[bx] + (uint32_t)rp4[bx])
                   + (((uint32_t)rm3[bx] + (uint32_t)rp3[bx]) << 3)
                   + ((uint32_t)rm2[bx] + (uint32_t)rp2[bx]) * 28u
                   + ((uint32_t)rm1[bx] + (uint32_t)rp1[bx]) * 56u
                   + (uint32_t)r0[bx] * 70u + 128u;
        dst[bx] = (uint16_t)(v >> 8);
    }
}

/* ---- Unified AArch64 NEON + L1D-Hot Streaming Mist & Film Grain Engine ----
 *
 * Shared by LiveView (slots 53/17) and Still JPEG (slots 0/1). */


/* Zero-mean 512+16 byte signed film grain noise tile in .rodata (16B wrap tail). */
static const int8_t k_fx_grain_tile[528] = {
     -80,   96,  103,  -55,  -66,  -34,   23,    7,  -63,  119,   -6, -114,  124, -107,  103, -125,
      88,  -13,  -92,   97,  103,  112,  111,  -12,  -51,  125,  -93,  -41,  -45,   50,   89,   92,
       5,  -63,   42,   68,  -95,  -55,   52,  102,   17,   88,    5, -115, -115,  125, -101,  -64,
      -4,  -80,  -93,  124,  -59, -126,  -73,  -32,  114,  -76,  -78,   82,  -86, -126,  -45,  -65,
    -112,  -62,   98,   71,  -72,   80,  125, -113,   27,   75,   63,   90,  -12, -101, -119,   62,
     -22,   74,  -67,   37,   94,   98,  -92,   91,  -55,  -55,  -80,  123,  107,    3,  -81,  -83,
    -120, -105,  -55, -108,   36, -112,    7, -116,  -33,  110,   16,   -1,  -77,  -49,   19,  -88,
       5,   47,    1,   32,   -4,   18,   87,  114,  117,   36,  -68,  -56,  -24,  -69,  -28,   57,
    -123,  117, -118,   99,  -91,   14,    2,  111,  121,  -35,  -88,  -50,    8,   -5,    8, -126,
      39,  123,   59,  116,  112,   -2,   36,  -99,   38,   87,  127,  -83, -104,   76, -125,  -17,
    -115,   57,  -76,   24,   76,  -15,   56,   -7,   22,   57, -117,  114,  -12,  114,  -72,    4,
    -125,  -20,   61,  102,  -67,  -63,  -18,   12,   31,    6,   42,  -17,  103,  106,  -30,   66,
     121,  -74,   60,  105,  115,  -41, -124,   83,  -58,   79,    0,   -9,   19,  104,    8,  -86,
     -89,  -64,  -47,   -8,  -84,  -75,    0,   89,  -15,  111, -112,  -94,   50,  -81,  -43,  -69,
     125,  -58,   33, -124,    7,  108,  -20,  -38,   92,   45, -100,  -79,   86,    1,    9,   58,
      98,  114,  -67,  -47,   28,   75,    1,  -69,  -31,  -19,   90,   -6,   18,  -24,  -85,  -89,
      22,    4,  -69,   37,  -54,  -23,  107,   12,   -2,  113,  -87,   65,   80,   84,  -42,   99,
     -65,  -17,  -24,  -36,   45,   70,   68,    9,  -53,   50,  -32,    1, -118,  -43,  107, -123,
      47,   12,  -50,  -24,  101,  -18,  125,  112,  -87,  -23,   92,   24, -101,    1,  -97,   36,
     -84,  -73,   85,   62,   66,   57,   53,   47,   22,   30,   79, -121,  -20,   51,  -91,  -22,
     125,   -3,  -72, -118,   71,  121,   65,  -60,  -45,  -40,  112,   26,   15,  -40,   -1,  -41,
      49,  -79,    3,   59, -124,   26,  -20, -125,  -55,   33, -120,   13,  -37,   58,   32,  -68,
    -124,   40, -119,  -24,   64,  -33, -127, -117,  -91,   50,  -22,   57, -111,  -71,  -87,  115,
      23, -115,   96,  -38,  -58,   20, -102,  -62,   19,  121,   64,   26,   80,   10,  104,   78,
     -28,   79,  125,  -24, -107,  -98,  -11,  -38, -105,  -32,  -87,   42,  124,  118,   -9,   39,
      16,  -17, -112,  -80,   46,  -45, -124,   64,  -31,    1,  -87,  123,   30,  -81,  -20,  -84,
       0,  109,   41,  -49, -122,   82,   54,  -99,   74,  112,  -18,  -60,   51, -101,  -64,  -78,
     -29,  110,   14,  -94,  -14,  120,  -24,   64,  -70,   28,   54,   59,   80,  -94,  100,   97,
      31, -121,   39,    8,   82,  -73,   76,    1,  -57,  111,   14,  -91,   24,   66,  -90,   -9,
     -94, -100,   96,   65,  -67,  117,   61,  -89,  -87,  106,  110,   86,  -41,  -78,  -20,   -2,
      58,   10,  -50,   75,  -93,   28, -121,   -1,    0,  -24,  -21,  -87,   38,  -36,   27,   91,
      67,  -35,   96,  107,   54,  -98,   59,    9,  -74,  -77,   -6,  107,  -10,   18,   57,    8,
     -80,   96,  103,  -55,  -66,  -34,   23,    7,  -63,  119,   -6, -114,  124, -107,  103, -125,
};

static inline uint32_t fx_row_hash_off(uint32_t y, uint32_t seed) {
    uint32_t h = (y * 0x165667B1u) ^ seed;
    h ^= h >> 15;
    h *= 0x85EBCA6Bu;
    return (h >> 16) & 511u;
}

/* Row-level 64B cache maintenance aliases backed by Layer-2 z52_mem.h primitives. */
#define fx_dcache_inv_nodsb       z52_mem_dcache_inv_nodsb
#define fx_dcache_clean_inv_nodsb z52_mem_dcache_clean_inv_nodsb
#define fx_dsb_sy                 z52_mem_dsb_sy

static inline void fx_inv_band(
    const uint8_t *y_buf, uint32_t w, uint32_t h, uint32_t stride,
    uint32_t by, uint32_t cell_shift) {
    uint32_t cell_size = 1u << cell_shift;
    uint32_t y0 = by << cell_shift;
    uint32_t y1 = y0 + cell_size;
    if (y1 > h) {
        y1 = h;
    }
    for (uint32_t yy = y0; yy < y1; yy++) {
        fx_dcache_inv_nodsb(y_buf + (uint64_t)yy * (uint64_t)stride, w);
    }
    fx_dsb_sy();
}

/* For cell_shift=5 (24 MP JPEG, 32 rows/band ~190 KiB >> 32 KiB L1D), invalidate ONLY the 8
 * rows sampled by fx_build_band_row_fast; non-sampled rows are invalidated in 4-row L1D-hot
 * strips right before pixel writeback. */
static inline void fx_inv_band_sampled(
    const uint8_t *y_buf, uint32_t w, uint32_t h, uint32_t stride,
    uint32_t by, uint32_t cell_shift) {
    uint32_t cell_size = 1u << cell_shift;
    uint32_t y0 = by << cell_shift;
    uint32_t y1 = y0 + cell_size;
    if (y1 > h) {
        y1 = h;
    }
    for (uint32_t yy = y0; yy < y1; yy += 4u) {
        fx_dcache_inv_nodsb(y_buf + (uint64_t)yy * (uint64_t)stride, w);
    }
    fx_dsb_sy();
}

#if defined(__aarch64__) && defined(__ARM_NEON)
static inline uint8x16_t fx_black_mist_xform_u8(uint8x16_t v, uint8x16_t v_thr) {
    uint8x16_t d = vqsubq_u8(v, v_thr);
    return vqaddq_u8(vqaddq_u8(d, d), d);
}

static inline __attribute__((always_inline)) void fx_band_rowmajor_s4(
    const uint8_t *__restrict y_buf, uint32_t y0, uint32_t y1, uint32_t stride,
    uint32_t full_bx, const int is_black_mist, uint16_t *__restrict out_row) {
    const uint8x16_t v_thr = vdupq_n_u8(FX_BLACK_MIST_THRESH);
    const uint16x8_t v_zero = vdupq_n_u16(0u);
    uint32_t zi = 0u;
    for (; zi + 8u <= full_bx; zi += 8u) {
        vst1q_u16(out_row + zi, v_zero);
    }
    FX_NO_VEC
    for (; zi < full_bx; zi++) {
        out_row[zi] = 0u;
    }

    for (uint32_t yy = y0; yy < y1; yy += 4u) {
        const uint8_t *row = y_buf + (uint64_t)yy * (uint64_t)stride;
        uint32_t bx = 0u;
        for (; bx + 4u <= full_bx; bx += 4u) {
            uint32_t x0 = bx << 4;
            uint8x16_t v0 = vld1q_u8(row + x0 +  0u);
            uint8x16_t v1 = vld1q_u8(row + x0 + 16u);
            uint8x16_t v2 = vld1q_u8(row + x0 + 32u);
            uint8x16_t v3 = vld1q_u8(row + x0 + 48u);
            if (is_black_mist) {
                v0 = fx_black_mist_xform_u8(v0, v_thr);
                v1 = fx_black_mist_xform_u8(v1, v_thr);
                v2 = fx_black_mist_xform_u8(v2, v_thr);
                v3 = fx_black_mist_xform_u8(v3, v_thr);
            }
            uint16x8_t p01 = vpaddq_u16(vpaddlq_u8(v0), vpaddlq_u8(v1));
            uint16x8_t p23 = vpaddq_u16(vpaddlq_u8(v2), vpaddlq_u8(v3));
            uint16x8_t q   = vpaddq_u16(p01, p23);
            uint16x4_t rs  = vpadd_u16(vget_low_u16(q), vget_high_u16(q));
            vst1_u16(out_row + bx, vadd_u16(vld1_u16(out_row + bx), rs));
        }
        FX_NO_VEC
        for (; bx < full_bx; bx++) {
            uint8x16_t v0 = vld1q_u8(row + (bx << 4));
            if (is_black_mist) {
                v0 = fx_black_mist_xform_u8(v0, v_thr);
            }
            out_row[bx] = (uint16_t)(out_row[bx] + vaddlvq_u8(v0));
        }
    }

    uint32_t i = 0u;
    for (; i + 8u <= full_bx; i += 8u) {
        vst1q_u16(out_row + i, vshlq_n_u16(vld1q_u16(out_row + i), 2));
    }
    FX_NO_VEC
    for (; i < full_bx; i++) {
        out_row[i] = (uint16_t)((uint32_t)out_row[i] << 2);
    }
}

static inline __attribute__((always_inline)) void fx_band_rowmajor_s5(
    const uint8_t *__restrict y_buf, uint32_t y0, uint32_t y1, uint32_t stride,
    uint32_t full_bx, const int is_black_mist, uint16_t *__restrict out_row) {
    const uint8x16_t v_thr = vdupq_n_u8(FX_BLACK_MIST_THRESH);
    const uint16x8_t v_zero = vdupq_n_u16(0u);
    uint32_t zi = 0u;
    for (; zi + 8u <= full_bx; zi += 8u) {
        vst1q_u16(out_row + zi, v_zero);
    }
    FX_NO_VEC
    for (; zi < full_bx; zi++) {
        out_row[zi] = 0u;
    }

    for (uint32_t yy = y0; yy < y1; yy += 4u) {
        const uint8_t *row = y_buf + (uint64_t)yy * (uint64_t)stride;
        uint32_t bx = 0u;
        for (; bx + 4u <= full_bx; bx += 4u) {
            uint32_t x0 = bx << 5;
            uint8x16_t a0 = vld1q_u8(row + x0 +   0u);
            uint8x16_t a1 = vld1q_u8(row + x0 +  16u);
            uint8x16_t b0 = vld1q_u8(row + x0 +  32u);
            uint8x16_t b1 = vld1q_u8(row + x0 +  48u);
            uint8x16_t c0 = vld1q_u8(row + x0 +  64u);
            uint8x16_t c1 = vld1q_u8(row + x0 +  80u);
            uint8x16_t d0 = vld1q_u8(row + x0 +  96u);
            uint8x16_t d1 = vld1q_u8(row + x0 + 112u);
            if (is_black_mist) {
                a0 = fx_black_mist_xform_u8(a0, v_thr);
                a1 = fx_black_mist_xform_u8(a1, v_thr);
                b0 = fx_black_mist_xform_u8(b0, v_thr);
                b1 = fx_black_mist_xform_u8(b1, v_thr);
                c0 = fx_black_mist_xform_u8(c0, v_thr);
                c1 = fx_black_mist_xform_u8(c1, v_thr);
                d0 = fx_black_mist_xform_u8(d0, v_thr);
                d1 = fx_black_mist_xform_u8(d1, v_thr);
            }
            uint16x8_t sa = vpadalq_u8(vpaddlq_u8(a0), a1);
            uint16x8_t sb = vpadalq_u8(vpaddlq_u8(b0), b1);
            uint16x8_t sc = vpadalq_u8(vpaddlq_u8(c0), c1);
            uint16x8_t sd = vpadalq_u8(vpaddlq_u8(d0), d1);
            uint16x8_t pab = vpaddq_u16(sa, sb);
            uint16x8_t pcd = vpaddq_u16(sc, sd);
            uint16x8_t q   = vpaddq_u16(pab, pcd);
            uint16x4_t rs  = vpadd_u16(vget_low_u16(q), vget_high_u16(q));
            vst1_u16(out_row + bx, vadd_u16(vld1_u16(out_row + bx), rs));
        }
        FX_NO_VEC
        for (; bx < full_bx; bx++) {
            uint32_t x0 = bx << 5;
            uint8x16_t v0 = vld1q_u8(row + x0);
            uint8x16_t v1 = vld1q_u8(row + x0 + 16u);
            if (is_black_mist) {
                v0 = fx_black_mist_xform_u8(v0, v_thr);
                v1 = fx_black_mist_xform_u8(v1, v_thr);
            }
            out_row[bx] = (uint16_t)(out_row[bx] + vaddlvq_u8(v0) + vaddlvq_u8(v1));
        }
    }
}
#endif

/* Fast band downsampler for:
 *   - cell_shift=2 (4x4 LCD LV:  2 rows x  4 cols =   8 px/cell -> sum<<5)
 *   - cell_shift=3 (8x8 LV:      4 rows x  8 cols =  32 px/cell -> sum<<3)
 *   - cell_shift=4 (16x16 DX/S:  4 rows x 16 cols =  64 px/cell -> sum<<2)
 *   - cell_shift=5 (32x32 JPG:   8 rows x 32 cols = 256 px/cell -> sum<<0)
 * Zero division in NEON, followed by h_passes NEON horizontal [1,2,1]/4 blur. */
static void fx_build_band_row_fast(
    const uint8_t *y_buf, uint32_t w, uint32_t h, uint32_t stride,
    uint32_t by, uint32_t gw, uint32_t cell_shift, uint32_t h_passes,
    int is_black_mist, uint16_t *out_row) {
    uint32_t cell_size = 1u << cell_shift;
    uint32_t y0 = by << cell_shift;
    uint32_t y1 = y0 + cell_size;
    if (y1 > h) {
        y1 = h;
    }
    uint32_t bx = 0u;

#if defined(__aarch64__) && defined(__ARM_NEON)
    if (y1 - y0 == cell_size && cell_shift == 2u) {
        const uint8_t *r0 = y_buf + (uint64_t)(y0 + 0u) * (uint64_t)stride;
        const uint8_t *r2 = y_buf + (uint64_t)(y0 + 2u) * (uint64_t)stride;
        const uint8x16_t v_thr = vdupq_n_u8(FX_BLACK_MIST_THRESH);

        if (is_black_mist) {
            for (; (bx + 4u) <= gw && ((bx + 4u) << 2) <= w; bx += 4u) {
                uint32_t x0 = bx << 2;
                uint8x16_t v0 = fx_black_mist_xform_u8(vld1q_u8(r0 + x0), v_thr);
                uint8x16_t v2 = fx_black_mist_xform_u8(vld1q_u8(r2 + x0), v_thr);
                uint16x8_t s = vpadalq_u8(vpaddlq_u8(v0), v2);
                uint16x4_t sums = vpadd_u16(vget_low_u16(s), vget_high_u16(s));
                vst1_u16(out_row + bx, vshl_n_u16(sums, 5));
            }
        } else {
            for (; (bx + 4u) <= gw && ((bx + 4u) << 2) <= w; bx += 4u) {
                uint32_t x0 = bx << 2;
                uint8x16_t v0 = vld1q_u8(r0 + x0);
                uint8x16_t v2 = vld1q_u8(r2 + x0);
                uint16x8_t s = vpadalq_u8(vpaddlq_u8(v0), v2);
                uint16x4_t sums = vpadd_u16(vget_low_u16(s), vget_high_u16(s));
                vst1_u16(out_row + bx, vshl_n_u16(sums, 5));
            }
        }
    } else if (y1 - y0 == cell_size && cell_shift == 3u) {
        const uint8_t *r0 = y_buf + (uint64_t)(y0 + 0u) * (uint64_t)stride;
        const uint8_t *r2 = y_buf + (uint64_t)(y0 + 2u) * (uint64_t)stride;
        const uint8_t *r4 = y_buf + (uint64_t)(y0 + 4u) * (uint64_t)stride;
        const uint8_t *r6 = y_buf + (uint64_t)(y0 + 6u) * (uint64_t)stride;
        const uint8x16_t v_thr = vdupq_n_u8(FX_BLACK_MIST_THRESH);

        if (is_black_mist) {
            for (; (bx + 2u) <= gw && ((bx + 2u) << 3) <= w; bx += 2u) {
                uint32_t x0 = bx << 3;
                uint8x16_t v0 = fx_black_mist_xform_u8(vld1q_u8(r0 + x0), v_thr);
                uint8x16_t v2 = fx_black_mist_xform_u8(vld1q_u8(r2 + x0), v_thr);
                uint8x16_t v4 = fx_black_mist_xform_u8(vld1q_u8(r4 + x0), v_thr);
                uint8x16_t v6 = fx_black_mist_xform_u8(vld1q_u8(r6 + x0), v_thr);
                uint16x8_t s = vpadalq_u8(vpaddlq_u8(v0), v2);
                s = vpadalq_u8(s, v4);
                s = vpadalq_u8(s, v6);
                uint16x4_t sums = vpadd_u16(vget_low_u16(s), vget_high_u16(s));
                sums = vshl_n_u16(vpadd_u16(sums, sums), 3);
                out_row[bx] = vget_lane_u16(sums, 0);
                out_row[bx + 1u] = vget_lane_u16(sums, 1);
            }
        } else {
            for (; (bx + 2u) <= gw && ((bx + 2u) << 3) <= w; bx += 2u) {
                uint32_t x0 = bx << 3;
                uint8x16_t v0 = vld1q_u8(r0 + x0);
                uint8x16_t v2 = vld1q_u8(r2 + x0);
                uint8x16_t v4 = vld1q_u8(r4 + x0);
                uint8x16_t v6 = vld1q_u8(r6 + x0);
                uint16x8_t s = vpadalq_u8(vpaddlq_u8(v0), v2);
                s = vpadalq_u8(s, v4);
                s = vpadalq_u8(s, v6);
                uint16x4_t sums = vpadd_u16(vget_low_u16(s), vget_high_u16(s));
                sums = vshl_n_u16(vpadd_u16(sums, sums), 3);
                out_row[bx] = vget_lane_u16(sums, 0);
                out_row[bx + 1u] = vget_lane_u16(sums, 1);
            }
        }
    } else if (y1 - y0 == cell_size && cell_shift == 4u) {
        uint32_t full_bx = w >> 4;
        if (full_bx > gw) full_bx = gw;
        if (full_bx > 0u) {
            if (is_black_mist) {
                fx_band_rowmajor_s4(y_buf, y0, y1, stride, full_bx, 1, out_row);
            } else {
                fx_band_rowmajor_s4(y_buf, y0, y1, stride, full_bx, 0, out_row);
            }
            bx = full_bx;
        }
    } else if (y1 - y0 == cell_size && cell_shift == 5u) {
        uint32_t full_bx = w >> 5;
        if (full_bx > gw) full_bx = gw;
        if (full_bx > 0u) {
            if (is_black_mist) {
                fx_band_rowmajor_s5(y_buf, y0, y1, stride, full_bx, 1, out_row);
            } else {
                fx_band_rowmajor_s5(y_buf, y0, y1, stride, full_bx, 0, out_row);
            }
            bx = full_bx;
        }
    }
#endif

    FX_NO_VEC
    for (; bx < gw; bx++) {
        uint32_t x0 = bx << cell_shift;
        uint32_t x1 = x0 + cell_size;
        if (x1 > w) {
            x1 = w;
        }
        uint32_t sum = 0u;
        uint32_t cnt = 0u;
        uint32_t y_step = (cell_shift <= 3u) ? 2u : 4u;
        for (uint32_t yy = y0; yy < y1; yy += y_step) {
            const uint8_t *row = y_buf + (uint64_t)yy * (uint64_t)stride;
            for (uint32_t xx = x0; xx < x1; xx++) {
                uint32_t p = (uint32_t)row[xx];
                if (is_black_mist) {
                    if (p > FX_BLACK_MIST_THRESH) {
                        uint32_t hi = (p - FX_BLACK_MIST_THRESH) * 3u;
                        sum += (hi > 255u) ? 255u : hi;
                    }
                } else {
                    sum += p;
                }
                cnt++;
            }
        }
        if (cnt == 0u) {
            cnt = 1u;
        }
        uint32_t avg_q8 = (sum << 8) / cnt;
        out_row[bx] = (uint16_t)((avg_q8 > 65280u) ? 65280u : avg_q8);
    }

    if (gw > 1u) {
        for (uint32_t pass = 0u; pass < h_passes; pass++) {
            uint32_t prev = (uint32_t)out_row[0];
            uint32_t i = 0u;
#if defined(__aarch64__) && defined(__ARM_NEON)
            /* Preserve the unfiltered left neighbor across in-place stores.
             * Round only the second half-add to match (l+2*c+r+2)>>2 for all cell_shifts. */
            uint16x8_t left = vdupq_n_u16((uint16_t)prev);
            for (; i + 8u < gw; i += 8u) {
                uint16x8_t cur = vld1q_u16(out_row + i);
                uint16x8_t right = vld1q_u16(out_row + i + 1u);
                uint16x8_t sides = vhaddq_u16(vextq_u16(left, cur, 7), right);
                vst1q_u16(out_row + i, vrhaddq_u16(sides, cur));
                left = cur;
            }
            prev = vgetq_lane_u16(left, 7);
#endif
            for (; i < gw; i++) {
                uint32_t cur = (uint32_t)out_row[i];
                uint32_t nxt = (i + 1u < gw) ? (uint32_t)out_row[i + 1u] : cur;
                out_row[i] = (uint16_t)((prev + (cur << 1) + nxt + 2u) >> 2);
                prev = cur;
            }
        }
    }
}

#if defined(__aarch64__) && defined(__ARM_NEON)
/* Exact bit-identical 16-pixel grain kernel using uzp2 + sshr #1 + usqadd:
 * prod = n * sc fits int16 ([-19072, 18923]), so ((prod >> 8) >> 1) == (prod >> 9)
 * identically for every two's-complement int16 value, and vsqaddq_u8 saturates u8+s8. */
static inline __attribute__((always_inline)) uint8x16_t fx_grain16_clump_neon(
    uint8x16_t p, uint32_t x, uint32_t fine_off, int8x16_t clump,
    const int is_hp5, uint8x8_t v_amp) {
    uint8x16_t inv_p = vmvnq_u8(p);
    uint16x8_t e_lo = vmull_u8(vget_low_u8(p), vget_low_u8(inv_p));
    uint16x8_t e_hi = vmull_high_u8(p, inv_p);
    uint8x16_t env = vuzp2q_u8(vreinterpretq_u8_u16(e_lo), vreinterpretq_u8_u16(e_hi));

    int8x16_t fine = vld1q_s8(k_fx_grain_tile + ((x + fine_off) & 511u));
    int8x16_t n = is_hp5
        ? vrhaddq_s8(clump, vrhaddq_s8(clump, fine))
        : vrhaddq_s8(fine, clump);

    int16x8_t sc_lo = vreinterpretq_s16_u16(vshrq_n_u16(vmull_u8(vget_low_u8(env), v_amp), 4));
    int16x8_t sc_hi = vreinterpretq_s16_u16(vshrq_n_u16(vmull_u8(vget_high_u8(env), v_amp), 4));
    int16x8_t pr_lo = vmulq_s16(vmovl_s8(vget_low_s8(n)), sc_lo);
    int16x8_t pr_hi = vmulq_s16(vmovl_high_s8(n), sc_hi);
    int8x16_t d = vshrq_n_s8(
        vuzp2q_s8(vreinterpretq_s8_s16(pr_lo), vreinterpretq_s8_s16(pr_hi)), 1);
    return vsqaddq_u8(p, d);
}

static inline __attribute__((always_inline)) uint8x8_t fx_grain8_clump_neon(
    uint8x8_t p, uint32_t x, uint32_t fine_off, int8x8_t clump,
    const int is_hp5, uint8x8_t v_amp) {
    uint8x8_t env = vshrn_n_u16(vmull_u8(p, vmvn_u8(p)), 8);
    int8x8_t fine = vld1_s8(k_fx_grain_tile + ((x + fine_off) & 511u));
    int8x8_t n = is_hp5
        ? vrhadd_s8(clump, vrhadd_s8(clump, fine))
        : vrhadd_s8(fine, clump);
    int16x8_t sc = vreinterpretq_s16_u16(vshrq_n_u16(vmull_u8(env, v_amp), 4));
    int16x8_t pr = vmulq_s16(vmovl_s8(n), sc);
    int8x8_t d = vshr_n_s8(vshrn_n_s16(pr, 8), 1);
    return vsqadd_u8(p, d);
}

static inline __attribute__((always_inline)) void fx_grain_pair_neon_impl(
    uint8_t *r0, uint8_t *r1, uint32_t w,
    uint32_t fine0, uint32_t fine1, uint32_t clump_off,
    const int is_hp5, int32_t grain_amp, uint8x8_t v_amp) {
    uint32_t x = 0u;
    for (; x + 16u <= w; x += 16u) {
        int8x8_t c8 = vld1_s8(k_fx_grain_tile + (((x >> 1) + clump_off) & 511u));
        int8x16_t c16 = vcombine_s8(c8, c8);
        int8x16_t clump = vzip1q_s8(c16, c16);
        uint8x16_t p0 = vld1q_u8(r0 + x);
        uint8x16_t p1 = vld1q_u8(r1 + x);
        vst1q_u8(r0 + x, fx_grain16_clump_neon(p0, x, fine0, clump, is_hp5, v_amp));
        vst1q_u8(r1 + x, fx_grain16_clump_neon(p1, x, fine1, clump, is_hp5, v_amp));
    }
    if (x + 8u <= w) {
        int8x8_t c8 = vld1_s8(k_fx_grain_tile + (((x >> 1) + clump_off) & 511u));
        int8x8_t clump = vzip1_s8(c8, c8);
        vst1_u8(r0 + x, fx_grain8_clump_neon(vld1_u8(r0 + x), x, fine0, clump, is_hp5, v_amp));
        vst1_u8(r1 + x, fx_grain8_clump_neon(vld1_u8(r1 + x), x, fine1, clump, is_hp5, v_amp));
        x += 8u;
    }
    FX_NO_VEC
    for (; x < w; x++) {
        int32_t clump = (int32_t)k_fx_grain_tile[((x >> 1) + clump_off) & 511u];
        {
            int32_t p = (int32_t)r0[x];
            int32_t env = (p * (255 - p)) >> 8;
            int32_t fine = (int32_t)k_fx_grain_tile[(x + fine0) & 511u];
            int32_t n = is_hp5 ? ((clump * 3 + fine + 2) >> 2) : ((clump + fine + 1) >> 1);
            int32_t sc = (env * grain_amp) >> 4;
            r0[x] = fx_clamp_u8(p + ((n * sc) >> 9));
        }
        {
            int32_t p = (int32_t)r1[x];
            int32_t env = (p * (255 - p)) >> 8;
            int32_t fine = (int32_t)k_fx_grain_tile[(x + fine1) & 511u];
            int32_t n = is_hp5 ? ((clump * 3 + fine + 2) >> 2) : ((clump + fine + 1) >> 1);
            int32_t sc = (env * grain_amp) >> 4;
            r1[x] = fx_clamp_u8(p + ((n * sc) >> 9));
        }
    }
}

static inline __attribute__((always_inline)) void fx_grain_single_neon_impl(
    uint8_t *row, uint32_t w, uint32_t fine_off, uint32_t clump_off,
    const int is_hp5, int32_t grain_amp, uint8x8_t v_amp) {
    uint32_t x = 0u;
    for (; x + 16u <= w; x += 16u) {
        int8x8_t c8 = vld1_s8(k_fx_grain_tile + (((x >> 1) + clump_off) & 511u));
        int8x16_t c16 = vcombine_s8(c8, c8);
        int8x16_t clump = vzip1q_s8(c16, c16);
        uint8x16_t p = vld1q_u8(row + x);
        vst1q_u8(row + x, fx_grain16_clump_neon(p, x, fine_off, clump, is_hp5, v_amp));
    }
    if (x + 8u <= w) {
        int8x8_t c8 = vld1_s8(k_fx_grain_tile + (((x >> 1) + clump_off) & 511u));
        int8x8_t clump = vzip1_s8(c8, c8);
        vst1_u8(row + x, fx_grain8_clump_neon(vld1_u8(row + x), x, fine_off, clump, is_hp5, v_amp));
        x += 8u;
    }
    FX_NO_VEC
    for (; x < w; x++) {
        int32_t p = (int32_t)row[x];
        int32_t env = (p * (255 - p)) >> 8;
        int32_t fine = (int32_t)k_fx_grain_tile[(x + fine_off) & 511u];
        int32_t clump = (int32_t)k_fx_grain_tile[((x >> 1) + clump_off) & 511u];
        int32_t n = is_hp5 ? ((clump * 3 + fine + 2) >> 2) : ((clump + fine + 1) >> 1);
        int32_t sc = (env * grain_amp) >> 4;
        row[x] = fx_clamp_u8(p + ((n * sc) >> 9));
    }
}
#endif

static __attribute__((noinline)) void fx_grain_pair_rows(
    uint8_t *r0, uint8_t *r1, uint32_t w, uint32_t y,
    int is_hp5, int32_t grain_amp, uint32_t seed) {
    uint32_t clump_off = fx_row_hash_off(y >> 1, seed ^ 0xA5A55A5Au);
    uint32_t fine0 = fx_row_hash_off(y, seed);
#if defined(__aarch64__) && defined(__ARM_NEON)
    const uint8x8_t v_amp = vdup_n_u8((uint8_t)grain_amp);
    if (r1 != NULL) {
        uint32_t fine1 = fx_row_hash_off(y + 1u, seed);
        if (is_hp5) {
            fx_grain_pair_neon_impl(r0, r1, w, fine0, fine1, clump_off, 1, grain_amp, v_amp);
        } else {
            fx_grain_pair_neon_impl(r0, r1, w, fine0, fine1, clump_off, 0, grain_amp, v_amp);
        }
    } else {
        if (is_hp5) {
            fx_grain_single_neon_impl(r0, w, fine0, clump_off, 1, grain_amp, v_amp);
        } else {
            fx_grain_single_neon_impl(r0, w, fine0, clump_off, 0, grain_amp, v_amp);
        }
    }
#else
    if (r1 != NULL) {
        uint32_t fine1 = fx_row_hash_off(y + 1u, seed);
        for (uint32_t x = 0u; x < w; x++) {
            int32_t clump = (int32_t)k_fx_grain_tile[((x >> 1) + clump_off) & 511u];
            {
                int32_t p = (int32_t)r0[x];
                int32_t env = (p * (255 - p)) >> 8;
                int32_t fine = (int32_t)k_fx_grain_tile[(x + fine0) & 511u];
                int32_t n = is_hp5 ? ((clump * 3 + fine + 2) >> 2) : ((clump + fine + 1) >> 1);
                int32_t sc = (env * grain_amp) >> 4;
                r0[x] = fx_clamp_u8(p + ((n * sc) >> 9));
            }
            {
                int32_t p = (int32_t)r1[x];
                int32_t env = (p * (255 - p)) >> 8;
                int32_t fine = (int32_t)k_fx_grain_tile[(x + fine1) & 511u];
                int32_t n = is_hp5 ? ((clump * 3 + fine + 2) >> 2) : ((clump + fine + 1) >> 1);
                int32_t sc = (env * grain_amp) >> 4;
                r1[x] = fx_clamp_u8(p + ((n * sc) >> 9));
            }
        }
    } else {
        for (uint32_t x = 0u; x < w; x++) {
            int32_t p = (int32_t)r0[x];
            int32_t env = (p * (255 - p)) >> 8;
            int32_t fine = (int32_t)k_fx_grain_tile[(x + fine0) & 511u];
            int32_t clump = (int32_t)k_fx_grain_tile[((x >> 1) + clump_off) & 511u];
            int32_t n = is_hp5 ? ((clump * 3 + fine + 2) >> 2) : ((clump + fine + 1) >> 1);
            int32_t sc = (env * grain_amp) >> 4;
            r0[x] = fx_clamp_u8(p + ((n * sc) >> 9));
        }
    }
#endif
}

/* Fast L1D-hot streaming Grain-only pass (NEON 16 px/iter, paired clump sharing, 4/8-row strips;
 * shared by LiveView & 24 MP JPEG). */
static __attribute__((noinline)) void fx_apply_grain_only_fast(
    uint8_t *y_buf, uint32_t w, uint32_t h, uint32_t stride,
    int is_hp5, int32_t grain_amp, uint32_t seed) {
    uint32_t strip_rows = (w <= 2048u) ? 8u : 4u;
    for (uint32_t y0 = 0u; y0 < h; y0 += strip_rows) {
        uint32_t y1 = y0 + strip_rows;
        if (y1 > h) {
            y1 = h;
        }
        for (uint32_t yy = y0; yy < y1; yy++) {
            fx_dcache_inv_nodsb(y_buf + (uint64_t)yy * (uint64_t)stride, w);
        }
        fx_dsb_sy();

        for (uint32_t y = y0; y < y1; y += 2u) {
            uint8_t *r0 = y_buf + (uint64_t)y * (uint64_t)stride;
            uint8_t *r1 = (y + 1u < y1) ? (r0 + stride) : NULL;
            fx_grain_pair_rows(r0, r1, w, y, is_hp5, grain_amp, seed);
        }

        for (uint32_t yy = y0; yy < y1; yy++) {
            fx_dcache_clean_inv_nodsb(y_buf + (uint64_t)yy * (uint64_t)stride, w);
        }
    }
    fx_dsb_sy();
}

#if defined(__aarch64__) && defined(__ARM_NEON)
/* Pure 8-bit NEON Mist blend for 16 pixels (bit-identical to scalar math).
 * mist_kind: 0 = White Mist (general alpha), 1 = White Mist 50% (alpha==128), 2 = Black Mist. */
static inline __attribute__((always_inline)) uint8x16_t fx_mist16_blend_neon(
    uint8x16_t p, uint8x16_t bloom, const int mist_kind, uint8x8_t alpha, uint8x8_t keep) {
    if (mist_kind == 2) {
        uint8x16_t inv = vmvnq_u8(p);
        uint16x8_t lo = vmull_u8(vget_low_u8(inv), vget_low_u8(bloom));
        uint16x8_t hi = vmull_high_u8(inv, bloom);
        uint8x16_t t = vuzp2q_u8(vreinterpretq_u8_u16(lo), vreinterpretq_u8_u16(hi));
        lo = vmull_u8(vget_low_u8(t), alpha);
        hi = vmull_u8(vget_high_u8(t), alpha);
        return vaddq_u8(p, vuzp2q_u8(vreinterpretq_u8_u16(lo), vreinterpretq_u8_u16(hi)));
    }
    if (mist_kind == 1) {
        return vhaddq_u8(p, bloom);
    }
    /* p + floor((bloom-p)*alpha/256), with no intermediate rounding. */
    uint16x8_t lo = vmlal_u8(vmull_u8(vget_low_u8(p), keep), vget_low_u8(bloom), alpha);
    uint16x8_t hi = vmlal_u8(vmull_u8(vget_high_u8(p), keep), vget_high_u8(bloom), alpha);
    return vuzp2q_u8(vreinterpretq_u8_u16(lo), vreinterpretq_u8_u16(hi));
}

static inline __attribute__((always_inline)) uint32_t fx_mist_row_s2_impl(
    uint8_t *row, uint32_t w, const uint8_t *row_bloom,
    const int mist_kind, uint8x8_t v_alpha, uint8x8_t v_keep) {
    static const uint8_t k_wx4[8]   = { 0u, 1u, 2u, 3u, 0u, 1u, 2u, 3u };
    static const uint8_t k_iwx4[8]  = { 4u, 3u, 2u, 1u, 4u, 3u, 2u, 1u };
    static const uint8_t k_idxl[16] = { 0u, 0u, 0u, 0u, 1u, 1u, 1u, 1u, 2u, 2u, 2u, 2u, 3u, 3u, 3u, 3u };
    static const uint8_t k_idxr[16] = { 1u, 1u, 1u, 1u, 2u, 2u, 2u, 2u, 3u, 3u, 3u, 3u, 4u, 4u, 4u, 4u };
    const uint8x8_t  wx4   = vld1_u8(k_wx4);
    const uint8x8_t  iwx4  = vld1_u8(k_iwx4);
    const uint8x16_t idxl  = vld1q_u8(k_idxl);
    const uint8x16_t idxr  = vld1q_u8(k_idxr);
    const uint8x8_t  vzero = vdup_n_u8(0u);
    uint32_t x = 0u;
    for (; x + 16u <= w; x += 16u) {
        const uint8_t *a = row_bloom + (x >> 2);
        uint8x16_t raw = vcombine_u8(vld1_u8(a), vzero);
        uint8x16_t bl  = vqtbl1q_u8(raw, idxl);
        uint8x16_t br  = vqtbl1q_u8(raw, idxr);
        uint16x8_t lo  = vmlal_u8(vmull_u8(vget_low_u8(bl), iwx4), vget_low_u8(br), wx4);
        uint16x8_t hi  = vmlal_u8(vmull_u8(vget_high_u8(bl), iwx4), vget_high_u8(br), wx4);
        uint8x16_t bloom = vrshrn_high_n_u16(vrshrn_n_u16(lo, 2), hi, 2);
        vst1q_u8(row + x, fx_mist16_blend_neon(vld1q_u8(row + x), bloom, mist_kind, v_alpha, v_keep));
    }
    return x;
}

static inline __attribute__((always_inline)) uint32_t fx_mist_row_s3_impl(
    uint8_t *row, uint32_t w, const uint8_t *row_bloom,
    const int mist_kind, uint8x8_t v_alpha, uint8x8_t v_keep) {
    static const uint8_t k_wx8[8]  = { 0u,  1u,  2u,  3u,  4u,  5u,  6u,  7u};
    static const uint8_t k_iwx8[8] = { 8u,  7u,  6u,  5u,  4u,  3u,  2u,  1u};
    const uint8x8_t wx = vld1_u8(k_wx8);
    const uint8x8_t iwx = vld1_u8(k_iwx8);
    uint32_t x = 0u;
    for (; x + 16u <= w; x += 16u) {
        const uint8_t *a = row_bloom + (x >> 3);
        uint8x8_t l = vdup_n_u8(a[0]);
        uint8x8_t m = vdup_n_u8(a[1]);
        uint8x8_t r = vdup_n_u8(a[2]);
        uint16x8_t lo = vmlal_u8(vmull_u8(l, iwx), m, wx);
        uint16x8_t hi = vmlal_u8(vmull_u8(m, iwx), r, wx);
        uint8x16_t bloom = vrshrn_high_n_u16(vrshrn_n_u16(lo, 3), hi, 3);
        vst1q_u8(row + x, fx_mist16_blend_neon(vld1q_u8(row + x), bloom, mist_kind, v_alpha, v_keep));
    }
    return x;
}

static inline __attribute__((always_inline)) uint32_t fx_mist_row_s4_impl(
    uint8_t *row, uint32_t w, const uint8_t *row_bloom,
    const int mist_kind, uint8x8_t v_alpha, uint8x8_t v_keep) {
    static const uint8_t k_wx_lo[8]  = { 0u,  1u,  2u,  3u,  4u,  5u,  6u,  7u};
    static const uint8_t k_iwx_lo[8] = {16u, 15u, 14u, 13u, 12u, 11u, 10u,  9u};
    static const uint8_t k_wx_hi[8]  = { 8u,  9u, 10u, 11u, 12u, 13u, 14u, 15u};
    static const uint8_t k_iwx_hi[8] = { 8u,  7u,  6u,  5u,  4u,  3u,  2u,  1u};
    const uint8x8_t wx_lo  = vld1_u8(k_wx_lo);
    const uint8x8_t iwx_lo = vld1_u8(k_iwx_lo);
    const uint8x8_t wx_hi  = vld1_u8(k_wx_hi);
    const uint8x8_t iwx_hi = vld1_u8(k_iwx_hi);
    uint32_t x = 0u;
    for (uint32_t bx = 0u; x + 16u <= w; x += 16u, bx++) {
        uint8x8_t b0 = vdup_n_u8(row_bloom[bx]);
        uint8x8_t b1 = vdup_n_u8(row_bloom[bx + 1u]);
        uint16x8_t lo = vmlal_u8(vmull_u8(b0, iwx_lo), b1, wx_lo);
        uint16x8_t hi = vmlal_u8(vmull_u8(b0, iwx_hi), b1, wx_hi);
        uint8x16_t bloom = vrshrn_high_n_u16(vrshrn_n_u16(lo, 4), hi, 4);
        vst1q_u8(row + x, fx_mist16_blend_neon(vld1q_u8(row + x), bloom, mist_kind, v_alpha, v_keep));
    }
    return x;
}

static inline __attribute__((always_inline)) uint32_t fx_mist_row_s5_impl(
    uint8_t *row, uint32_t w, const uint8_t *row_bloom,
    const int mist_kind, uint8x8_t v_alpha, uint8x8_t v_keep) {
    static const uint8_t k_wx0[8]  = { 0u,  1u,  2u,  3u,  4u,  5u,  6u,  7u};
    static const uint8_t k_iwx0[8] = {32u, 31u, 30u, 29u, 28u, 27u, 26u, 25u};
    static const uint8_t k_wx1[8]  = { 8u,  9u, 10u, 11u, 12u, 13u, 14u, 15u};
    static const uint8_t k_iwx1[8] = {24u, 23u, 22u, 21u, 20u, 19u, 18u, 17u};
    static const uint8_t k_wx2[8]  = {16u, 17u, 18u, 19u, 20u, 21u, 22u, 23u};
    static const uint8_t k_iwx2[8] = {16u, 15u, 14u, 13u, 12u, 11u, 10u,  9u};
    static const uint8_t k_wx3[8]  = {24u, 25u, 26u, 27u, 28u, 29u, 30u, 31u};
    static const uint8_t k_iwx3[8] = { 8u,  7u,  6u,  5u,  4u,  3u,  2u,  1u};
    const uint8x8_t wx0 = vld1_u8(k_wx0), iwx0 = vld1_u8(k_iwx0);
    const uint8x8_t wx1 = vld1_u8(k_wx1), iwx1 = vld1_u8(k_iwx1);
    const uint8x8_t wx2 = vld1_u8(k_wx2), iwx2 = vld1_u8(k_iwx2);
    const uint8x8_t wx3 = vld1_u8(k_wx3), iwx3 = vld1_u8(k_iwx3);
    uint32_t x = 0u;
    for (uint32_t bx = 0u; x + 32u <= w; x += 32u, bx++) {
        uint8x8_t b0 = vdup_n_u8(row_bloom[bx]);
        uint8x8_t b1 = vdup_n_u8(row_bloom[bx + 1u]);
        uint16x8_t l0 = vmlal_u8(vmull_u8(b0, iwx0), b1, wx0);
        uint16x8_t h0 = vmlal_u8(vmull_u8(b0, iwx1), b1, wx1);
        uint8x16_t bl0 = vrshrn_high_n_u16(vrshrn_n_u16(l0, 5), h0, 5);
        vst1q_u8(row + x, fx_mist16_blend_neon(vld1q_u8(row + x), bl0, mist_kind, v_alpha, v_keep));

        uint16x8_t l1 = vmlal_u8(vmull_u8(b0, iwx2), b1, wx2);
        uint16x8_t h1 = vmlal_u8(vmull_u8(b0, iwx3), b1, wx3);
        uint8x16_t bl1 = vrshrn_high_n_u16(vrshrn_n_u16(l1, 5), h1, 5);
        vst1q_u8(row + x + 16u, fx_mist16_blend_neon(vld1q_u8(row + x + 16u), bl1, mist_kind, v_alpha, v_keep));
    }
    return x;
}

static __attribute__((noinline)) uint32_t fx_mist_row_neon(
    uint8_t *row, uint32_t w, const uint8_t *row_bloom,
    uint32_t cell_shift, uint32_t mist_kind, uint8x8_t v_alpha, uint8x8_t v_keep) {
    if (cell_shift == 2u) {
        if (mist_kind == 2u) return fx_mist_row_s2_impl(row, w, row_bloom, 2, v_alpha, v_keep);
        if (mist_kind == 1u) return fx_mist_row_s2_impl(row, w, row_bloom, 1, v_alpha, v_keep);
        return fx_mist_row_s2_impl(row, w, row_bloom, 0, v_alpha, v_keep);
    }
    if (cell_shift == 3u) {
        if (mist_kind == 2u) return fx_mist_row_s3_impl(row, w, row_bloom, 2, v_alpha, v_keep);
        if (mist_kind == 1u) return fx_mist_row_s3_impl(row, w, row_bloom, 1, v_alpha, v_keep);
        return fx_mist_row_s3_impl(row, w, row_bloom, 0, v_alpha, v_keep);
    }
    if (cell_shift == 4u) {
        if (mist_kind == 2u) return fx_mist_row_s4_impl(row, w, row_bloom, 2, v_alpha, v_keep);
        if (mist_kind == 1u) return fx_mist_row_s4_impl(row, w, row_bloom, 1, v_alpha, v_keep);
        return fx_mist_row_s4_impl(row, w, row_bloom, 0, v_alpha, v_keep);
    }
    if (cell_shift == 5u) {
        if (mist_kind == 2u) return fx_mist_row_s5_impl(row, w, row_bloom, 2, v_alpha, v_keep);
        if (mist_kind == 1u) return fx_mist_row_s5_impl(row, w, row_bloom, 1, v_alpha, v_keep);
        return fx_mist_row_s5_impl(row, w, row_bloom, 0, v_alpha, v_keep);
    }
    return 0u;
}
#endif

static inline void fx_interp_row_bloom(
    const uint16_t *vr0, const uint16_t *vr1, uint32_t gw,
    uint32_t wy, uint32_t iwy, uint32_t cell_shift, uint32_t v_shift, uint32_t v_round,
    uint8_t *row_bloom) {
    uint32_t col = 0u;
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (cell_shift == 2u) {
        for (; col + 8u <= gw; col += 8u) {
            uint16x8_t a = vld1q_u16(vr0 + col), b = vld1q_u16(vr1 + col);
            uint32x4_t lo = vmull_n_u16(vget_low_u16(a), (uint16_t)iwy);
            uint32x4_t hi = vmull_high_n_u16(a, (uint16_t)iwy);
            lo = vmlal_n_u16(lo, vget_low_u16(b), (uint16_t)wy);
            hi = vmlal_high_n_u16(hi, b, (uint16_t)wy);
            uint16x8_t v = vrshrn_high_n_u32(vrshrn_n_u32(lo, 10), hi, 10);
            vst1_u8(row_bloom + col, vqmovn_u16(v));
        }
    } else if (cell_shift == 3u) {
        for (; col + 8u <= gw; col += 8u) {
            uint16x8_t a = vld1q_u16(vr0 + col), b = vld1q_u16(vr1 + col);
            uint32x4_t lo = vmull_n_u16(vget_low_u16(a), (uint16_t)iwy);
            uint32x4_t hi = vmull_high_n_u16(a, (uint16_t)iwy);
            lo = vmlal_n_u16(lo, vget_low_u16(b), (uint16_t)wy);
            hi = vmlal_high_n_u16(hi, b, (uint16_t)wy);
            uint16x8_t v = vrshrn_high_n_u32(vrshrn_n_u32(lo, 11), hi, 11);
            vst1_u8(row_bloom + col, vqmovn_u16(v));
        }
    } else if (cell_shift == 4u) {
        for (; col + 8u <= gw; col += 8u) {
            uint16x8_t a = vld1q_u16(vr0 + col), b = vld1q_u16(vr1 + col);
            uint32x4_t lo = vmull_n_u16(vget_low_u16(a), (uint16_t)iwy);
            uint32x4_t hi = vmull_high_n_u16(a, (uint16_t)iwy);
            lo = vmlal_n_u16(lo, vget_low_u16(b), (uint16_t)wy);
            hi = vmlal_high_n_u16(hi, b, (uint16_t)wy);
            uint16x8_t v = vrshrn_high_n_u32(vrshrn_n_u32(lo, 12), hi, 12);
            vst1_u8(row_bloom + col, vqmovn_u16(v));
        }
    } else if (cell_shift == 5u) {
        for (; col + 8u <= gw; col += 8u) {
            uint16x8_t a = vld1q_u16(vr0 + col), b = vld1q_u16(vr1 + col);
            uint32x4_t lo = vmull_n_u16(vget_low_u16(a), (uint16_t)iwy);
            uint32x4_t hi = vmull_high_n_u16(a, (uint16_t)iwy);
            lo = vmlal_n_u16(lo, vget_low_u16(b), (uint16_t)wy);
            hi = vmlal_high_n_u16(hi, b, (uint16_t)wy);
            uint16x8_t v = vrshrn_high_n_u32(vrshrn_n_u32(lo, 13), hi, 13);
            vst1_u8(row_bloom + col, vqmovn_u16(v));
        }
    }
#else
    (void)cell_shift;
#endif
    for (uint32_t bx = col; bx < gw; bx++) {
        uint32_t v = ((uint32_t)vr0[bx] * iwy + (uint32_t)vr1[bx] * wy + v_round) >> v_shift;
        row_bloom[bx] = (uint8_t)((v > 255u) ? 255u : v);
    }
    row_bloom[gw] = row_bloom[gw - 1u];
}

static __attribute__((noinline)) void fx_mist_only_row(
    uint8_t *row, uint32_t w, uint32_t y, uint32_t y0,
    const uint16_t *vr0, const uint16_t *vr1, uint32_t gw,
    uint32_t cell_shift, uint32_t cell_size, uint32_t cell_mask,
    uint32_t v_shift, uint32_t v_round,
    int is_black_mist, int32_t mist_alpha, uint32_t mist_kind,
    uint8_t *row_bloom) {
    uint32_t wy  = y - y0;
    uint32_t iwy = cell_size - wy;

    fx_interp_row_bloom(vr0, vr1, gw, wy, iwy, cell_shift, v_shift, v_round, row_bloom);

    uint32_t x = 0u;
#if defined(__aarch64__) && defined(__ARM_NEON)
    const uint8x8_t v_alpha = vdup_n_u8((uint8_t)mist_alpha);
    const uint8x8_t v_keep  = vsub_u8(vdup_n_u8(0u), v_alpha);
    x = fx_mist_row_neon(row, w, row_bloom, cell_shift, mist_kind, v_alpha, v_keep);
#else
    (void)mist_kind;
#endif
    FX_NO_VEC
    for (; x < w; x++) {
        uint32_t bx0 = x >> cell_shift;
        uint32_t wx  = x & cell_mask;
        uint32_t iwx = cell_size - wx;
        int32_t bloom = (int32_t)(((uint32_t)row_bloom[bx0] * iwx +
                                   (uint32_t)row_bloom[bx0 + 1u] * wx + (cell_size >> 1)) >> cell_shift);
        int32_t p = (int32_t)row[x];
        int32_t out_y;
        if (is_black_mist) {
            int32_t add = ((((255 - p) * bloom) >> 8) * mist_alpha) >> 8;
            out_y = p + add;
        } else {
            out_y = p + ((mist_alpha * (bloom - p)) >> 8);
        }
        row[x] = fx_clamp_u8(out_y);
    }
}

/* Plan B isotropic parameter selector (target sigma_H = sigma_V ~= 0.592% W across
 * LCD 1024, EVF 1280, LV 1440/1620/1920/2048, and JPEG S/DX/M/L 3024..6048).
 * Pure integer inverse of sigma = C * sqrt(0.25 + 0.5 * p):
 *   k = 32 * sqrt(1.25) / 6048 ~= 0.00591551 => k * 2^18 ~= 1551.
 *   round(2 * (r^2 - 0.25)) == floor(2 * r^2). */
void z52_photo_fx_select_mist_params(
    uint32_t w, uint32_t *out_shift, uint32_t *out_h_passes, uint32_t *out_v_passes) {
    uint32_t cs;
    if (w > 4096u) {
        cs = 5u;
    } else if (w > 2048u) {
        cs = 4u;
    } else if (w > 1024u) {
        cs = 3u;
    } else {
        cs = 2u;
    }

    uint64_t r_q8 = ((uint64_t)w * 1551ULL + (1ULL << (cs + 9u))) >> (cs + 10u);
    uint32_t p    = (uint32_t)((r_q8 * r_q8) >> 15u);
    if (p < 1u) {
        p = 1u;
    } else if (p > 4u) {
        p = 4u;
    }

    if (out_shift)    *out_shift    = cs;
    if (out_h_passes) *out_h_passes = p;
    if (out_v_passes) *out_v_passes = p;
}

/* Band-streaming Mist and optional Grain using caller-provided scratch (0 large stack buffers;
 * safe inside 4 KiB TFTDIR stack). Supports isotropic Plan B (cell_shift 2..5, h/v_passes 1..4). */
static __attribute__((noinline)) void fx_apply_mist_fast(
    uint8_t *y_buf, uint32_t w, uint32_t h, uint32_t stride,
    uint32_t cell_shift, uint32_t h_passes, uint32_t v_passes,
    int is_black_mist, int32_t mist_alpha,
    int use_grain, int is_hp5, int32_t grain_amp, uint32_t seed,
    z52_photo_fx_mist_scratch_t *scratch) {
    if (!scratch || cell_shift < FX_CELL_SHIFT_MIN || cell_shift > FX_CELL_SHIFT_MAX) {
        return;
    }
    if (h_passes < 1u) h_passes = 1u;
    if (h_passes > 6u) h_passes = 6u;
    if (v_passes < 1u) v_passes = 1u;
    if (v_passes > 4u) v_passes = 4u;

    uint32_t cell_size = 1u << cell_shift;
    uint32_t cell_mask = cell_size - 1u;
    uint32_t v_shift   = cell_shift + 8u;
    uint32_t v_round   = 1u << (v_shift - 1u);
    uint32_t gw = (w + cell_size - 1u) >> cell_shift;
    uint32_t gh = (h + cell_size - 1u) >> cell_shift;
    if (gw == 0u || gw > FX_MAX_GRID_W || gh == 0u) {
        return;
    }

    uint32_t mist_kind = is_black_mist ? 2u : ((mist_alpha == 128) ? 1u : 0u);
    int defer_inv      = (cell_shift >= 4u && w >= 2048u) ? 1 : 0;

    uint16_t (*hrow)[FX_MAX_GRID_W] = scratch->hrow;
    uint16_t (*vrow)[FX_MAX_GRID_W] = scratch->vrow;
    uint8_t  *row_bloom             = scratch->row_bloom;

    /* Pre-fill hrow[0 .. min(gh-1, v_passes)] for initial center_by = 0 */
    uint32_t prefill = v_passes + 1u;
    if (prefill > gh) {
        prefill = gh;
    }
    for (uint32_t b = 0u; b < prefill; b++) {
        if (defer_inv) {
            fx_inv_band_sampled(y_buf, w, h, stride, b, cell_shift);
        } else {
            fx_inv_band(y_buf, w, h, stride, b, cell_shift);
        }
        fx_build_band_row_fast(
            y_buf, w, h, stride, b, gw, cell_shift, h_passes, is_black_mist,
            hrow[b % FX_VBLUR_RING]);
    }
    fx_vblur_ring_row(hrow, 0, gh, gw, v_passes, vrow[0]);

    for (uint32_t by = 0u; by < gh; by++) {
        uint32_t next_load = by + 1u + v_passes;
        if (next_load < gh) {
            if (defer_inv) {
                fx_inv_band_sampled(y_buf, w, h, stride, next_load, cell_shift);
            } else {
                fx_inv_band(y_buf, w, h, stride, next_load, cell_shift);
            }
            fx_build_band_row_fast(
                y_buf, w, h, stride, next_load, gw, cell_shift, h_passes, is_black_mist,
                hrow[next_load % FX_VBLUR_RING]);
        }

        if (by + 1u < gh) {
            fx_vblur_ring_row(hrow, (int32_t)(by + 1u), gh, gw, v_passes, vrow[(by + 1u) & 1u]);
        } else {
            for (uint32_t bx = 0u; bx < gw; bx++) {
                vrow[(by + 1u) & 1u][bx] = vrow[by & 1u][bx];
            }
        }

        const uint16_t *vr0 = vrow[by & 1u];
        const uint16_t *vr1 = vrow[(by + 1u) & 1u];

        uint32_t y0 = by << cell_shift;
        uint32_t y1 = y0 + cell_size;
        if (y1 > h) {
            y1 = h;
        }

        if (defer_inv) {
            /* 4-row L1D-hot strips for cell_shift>=4 (w>=2048): row sy was invalidated during
             * band downsampling; invalidate non-sampled rows sy+1..sy+3 right before writeback. */
            for (uint32_t sy = y0; sy < y1; sy += 4u) {
                uint32_t sy_end = sy + 4u;
                if (sy_end > y1) {
                    sy_end = y1;
                }
                for (uint32_t yy = sy + 1u; yy < sy_end; yy++) {
                    fx_dcache_inv_nodsb(y_buf + (uint64_t)yy * (uint64_t)stride, w);
                }
                fx_dsb_sy();
                for (uint32_t y = sy; y < sy_end; y += 2u) {
                    uint8_t *r0 = y_buf + (uint64_t)y * (uint64_t)stride;
                    uint8_t *r1 = (y + 1u < sy_end) ? (r0 + stride) : NULL;
                    fx_mist_only_row(
                        r0, w, y, y0, vr0, vr1, gw,
                        cell_shift, cell_size, cell_mask, v_shift, v_round,
                        is_black_mist, mist_alpha, mist_kind, row_bloom);
                    if (r1 != NULL) {
                        fx_mist_only_row(
                            r1, w, y + 1u, y0, vr0, vr1, gw,
                            cell_shift, cell_size, cell_mask, v_shift, v_round,
                            is_black_mist, mist_alpha, mist_kind, row_bloom);
                    }
                    if (use_grain) {
                        fx_grain_pair_rows(r0, r1, w, y, is_hp5, grain_amp, seed);
                    }
                }
                for (uint32_t y = sy; y < sy_end; y++) {
                    fx_dcache_clean_inv_nodsb(y_buf + (uint64_t)y * (uint64_t)stride, w);
                }
            }
        } else {
            for (uint32_t y = y0; y < y1; y += 2u) {
                uint8_t *r0 = y_buf + (uint64_t)y * (uint64_t)stride;
                uint8_t *r1 = (y + 1u < y1) ? (r0 + stride) : NULL;
                fx_mist_only_row(
                    r0, w, y, y0, vr0, vr1, gw,
                    cell_shift, cell_size, cell_mask, v_shift, v_round,
                    is_black_mist, mist_alpha, mist_kind, row_bloom);
                if (r1 != NULL) {
                    fx_mist_only_row(
                        r1, w, y + 1u, y0, vr0, vr1, gw,
                        cell_shift, cell_size, cell_mask, v_shift, v_round,
                        is_black_mist, mist_alpha, mist_kind, row_bloom);
                }
                if (use_grain) {
                    fx_grain_pair_rows(r0, r1, w, y, is_hp5, grain_amp, seed);
                }
                fx_dcache_clean_inv_nodsb(r0, w);
                if (r1 != NULL) {
                    fx_dcache_clean_inv_nodsb(r1, w);
                }
            }
        }
    }
    fx_dsb_sy();
}

/* Isolated noinline stack-scratch fallback ONLY for standalone callers passing scratch==NULL
 * (never reached on bare-metal LiveView or Still JPEG paths, which always pass patch_ext scratch). */
static __attribute__((noinline)) void fx_apply_mist_with_stack_scratch(
    uint8_t *y_buf, uint32_t w, uint32_t h, uint32_t stride,
    uint32_t cell_shift, uint32_t h_passes, uint32_t v_passes,
    int is_black_mist, int32_t mist_alpha,
    int use_grain, int is_hp5, int32_t grain_amp, uint32_t seed) {
    z52_photo_fx_mist_scratch_t local_scratch;
    fx_apply_mist_fast(
        y_buf, w, h, stride, cell_shift, h_passes, v_passes,
        is_black_mist, mist_alpha, use_grain, is_hp5, grain_amp, seed,
        &local_scratch);
}

void z52_photo_fx_apply_y_plane_ex(
    uint8_t *y_buf, uint32_t w, uint32_t h, uint32_t stride,
    uint32_t mist_mode, uint32_t grain_mode, uint32_t seed,
    uint32_t cell_shift, uint32_t h_passes, uint32_t v_passes,
    z52_photo_fx_mist_scratch_t *scratch) {
    if (!y_buf || w == 0u || h == 0u || stride < w) {
        return;
    }
    int use_mist = (mist_mode != Z52_PHOTO_FX_MIST_OFF && mist_mode <= Z52_PHOTO_FX_MIST_MAX) ? 1 : 0;
    int is_black_mist = (mist_mode >= Z52_PHOTO_FX_MIST_BLACK_20) ? 1 : 0;
    int32_t mist_alpha = 0;
    switch (mist_mode) {
        case Z52_PHOTO_FX_MIST_WHITE_20: mist_alpha = 51;  break;
        case Z52_PHOTO_FX_MIST_WHITE_35: mist_alpha = 90;  break;
        case Z52_PHOTO_FX_MIST_WHITE_50: mist_alpha = 128; break;
        case Z52_PHOTO_FX_MIST_BLACK_20: mist_alpha = 90;  break;
        case Z52_PHOTO_FX_MIST_BLACK_35: mist_alpha = 155; break;
        case Z52_PHOTO_FX_MIST_BLACK_50: mist_alpha = 220; break;
        default: mist_alpha = 0; break;
    }

    int use_grain = (grain_mode != Z52_PHOTO_FX_GRAIN_OFF && grain_mode <= Z52_PHOTO_FX_GRAIN_MAX) ? 1 : 0;
    int is_hp5 = (grain_mode >= Z52_PHOTO_FX_GRAIN_HP5_LO) ? 1 : 0;
    int32_t grain_amp = 0;
    switch (grain_mode) {
        case Z52_PHOTO_FX_GRAIN_FUJI_LO: grain_amp = 10; break;
        case Z52_PHOTO_FX_GRAIN_FUJI_MD: grain_amp = 18; break;
        case Z52_PHOTO_FX_GRAIN_FUJI_HI: grain_amp = 28; break;
        case Z52_PHOTO_FX_GRAIN_HP5_LO:  grain_amp = 14; break;
        case Z52_PHOTO_FX_GRAIN_HP5_MD:  grain_amp = 24; break;
        case Z52_PHOTO_FX_GRAIN_HP5_HI:  grain_amp = 38; break;
        default: grain_amp = 0; break;
    }

    if (!use_mist && !use_grain) {
        return;
    }
    if (!use_mist) {
        fx_apply_grain_only_fast(y_buf, w, h, stride, is_hp5, grain_amp, seed);
        return;
    }

    if (cell_shift == 0u) {
        z52_photo_fx_select_mist_params(w, &cell_shift, &h_passes, &v_passes);
    } else {
        if (h_passes == 0u) h_passes = 2u;
        if (v_passes == 0u) v_passes = 1u;
    }

    if (scratch != NULL) {
        fx_apply_mist_fast(
            y_buf, w, h, stride, cell_shift, h_passes, v_passes,
            is_black_mist, mist_alpha, use_grain, is_hp5, grain_amp, seed, scratch);
    } else {
        fx_apply_mist_with_stack_scratch(
            y_buf, w, h, stride, cell_shift, h_passes, v_passes,
            is_black_mist, mist_alpha, use_grain, is_hp5, grain_amp, seed);
    }
}

void z52_photo_fx_apply_y_plane(
    uint8_t *y_buf, uint32_t w, uint32_t h, uint32_t stride,
    uint32_t mist_mode, uint32_t grain_mode, uint32_t seed) {
    z52_photo_fx_apply_y_plane_ex(
        y_buf, w, h, stride, mist_mode, grain_mode, seed,
        0u, 0u, 0u, NULL);
}
