#include "z52_cube_fit_internal.h"

/* ============================================================================
 * 1. Shared Pure-RO Tables, 3x3 Solver, Tetrahedral 17^3 & PCHIP Evaluators
 * ============================================================================ */

/* Stock 33-node sRGB EOTF table (0..8192) from EXPEED 7 DISP Curve A */
const uint16_t z52_cf_srgb_eotf33[33] = {
    0, 20, 42, 74, 118, 172, 240, 322, 416, 526, 652, 792, 950, 1124, 1316, 1526,
    1754, 2000, 2266, 2550, 2854, 3180, 3526, 3892, 4280, 4690, 5122, 5576, 6052, 6552, 7076, 7622, 8192,
};


void z52_cf_copy_bytes(void *dst, const void *src, uint32_t len) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0u; i < len; i++) d[i] = s[i];
}

int z52_cf_solve3x3(const float A[3][3], const float b[3], float out[3]) {
    float M[3][4];
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) M[i][j] = A[i][j];
        M[i][3] = b[i];
    }
    for (int i = 0; i < 3; i++) {
        int piv = i;
        float best = cf_fabs(M[i][i]);
        for (int r = i + 1; r < 3; r++) {
            float v = cf_fabs(M[r][i]);
            if (v > best) { best = v; piv = r; }
        }
        if (best < 1e-10f) return 0;
        if (piv != i) {
            for (int j = i; j < 4; j++) {
                float t = M[i][j]; M[i][j] = M[piv][j]; M[piv][j] = t;
            }
        }
        float inv = 1.0f / M[i][i];
        for (int j = i; j < 4; j++) M[i][j] *= inv;
        for (int k = 0; k < 3; k++) {
            if (k == i) continue;
            float f = M[k][i];
            for (int j = i; j < 4; j++) M[k][j] -= f * M[i][j];
        }
    }
    out[0] = M[0][3]; out[1] = M[1][3]; out[2] = M[2][3];
    return 1;
}

/* Exact tetrahedral evaluation on 17x17x17 Q15 uint16_t RGB table (0..32768).
 * Guarantees zero off-diagonal bleed on the neutral axis (r == g == b). */
void z52_cf_eval_rgb17_u16(
    const uint16_t *rgb17, float r, float g, float b,
    float *or_, float *og, float *ob) {
    float fr = cf_clamp01(r) * 16.0f;
    float fg = cf_clamp01(g) * 16.0f;
    float fb = cf_clamp01(b) * 16.0f;
    uint32_t r0 = (uint32_t)fr; if (r0 > 15u) r0 = 15u;
    uint32_t g0 = (uint32_t)fg; if (g0 > 15u) g0 = 15u;
    uint32_t b0 = (uint32_t)fb; if (b0 > 15u) b0 = 15u;
    float dr = fr - (float)r0;
    float dg = fg - (float)g0;
    float db = fb - (float)b0;

    const uint32_t SR = 289u * 3u;
    const uint32_t SG = 17u * 3u;
    const uint32_t SB = 3u;
    const uint16_t *p0 = rgb17 + (((r0 * 17u + g0) * 17u + b0) * 3u);
    const uint16_t *p1 = p0 + SR + SG + SB;
    const uint16_t *pa, *pb;
    float w0, wa, wb, w1;

    if (dr >= dg) {
        if (dg >= db) {
            pa = p0 + SR; pb = p0 + SR + SG;
            w0 = 1.0f - dr; wa = dr - dg; wb = dg - db; w1 = db;
        } else if (dr >= db) {
            pa = p0 + SR; pb = p0 + SR + SB;
            w0 = 1.0f - dr; wa = dr - db; wb = db - dg; w1 = dg;
        } else {
            pa = p0 + SB; pb = p0 + SR + SB;
            w0 = 1.0f - db; wa = db - dr; wb = dr - dg; w1 = dg;
        }
    } else {
        if (db >= dg) {
            pa = p0 + SB; pb = p0 + SG + SB;
            w0 = 1.0f - db; wa = db - dg; wb = dg - dr; w1 = dr;
        } else if (db >= dr) {
            pa = p0 + SG; pb = p0 + SG + SB;
            w0 = 1.0f - dg; wa = dg - db; wb = db - dr; w1 = dr;
        } else {
            pa = p0 + SG; pb = p0 + SR + SG;
            w0 = 1.0f - dg; wa = dg - dr; wb = dr - db; w1 = db;
        }
    }

    const float s = 1.0f / 32768.0f;
    *or_ = (w0 * (float)p0[0] + wa * (float)pa[0] + wb * (float)pb[0] + w1 * (float)p1[0]) * s;
    *og  = (w0 * (float)p0[1] + wa * (float)pa[1] + wb * (float)pb[1] + w1 * (float)p1[1]) * s;
    *ob  = (w0 * (float)p0[2] + wa * (float)pa[2] + wb * (float)pb[2] + w1 * (float)p1[2]) * s;
}

/* Monotone cubic Hermite (Fritsch-Carlson PCHIP) evaluation on uniform n-node neutral axis. */
void z52_cf_pchip_neutral(
    const float neut_raw[65][3], uint32_t neut_n, float t,
    float *or_, float *og, float *ob) {
    t = cf_clamp01(t);
    if (!neut_raw || neut_n < 2u) {
        *or_ = t; *og = t; *ob = t;
        return;
    }
    uint32_t n = (neut_n > 65u) ? 65u : neut_n;
    float pos = t * (float)(n - 1u);
    uint32_t i = (uint32_t)pos;
    if (i >= n - 1u) {
        *or_ = cf_clamp01(neut_raw[n - 1u][0]);
        *og  = cf_clamp01(neut_raw[n - 1u][1]);
        *ob  = cf_clamp01(neut_raw[n - 1u][2]);
        return;
    }
    float u = pos - (float)i;
    float u2 = u * u, u3 = u2 * u;
    float h00 = 2.0f * u3 - 3.0f * u2 + 1.0f;
    float h10 = u3 - 2.0f * u2 + u;
    float h01 = -2.0f * u3 + 3.0f * u2;
    float h11 = u3 - u2;
    float out[3];
    for (int ch = 0; ch < 3; ch++) {
        float y0 = neut_raw[i][ch];
        float y1 = neut_raw[i + 1u][ch];
        float d1 = y1 - y0;
        float m0 = d1;
        if (i > 0u) {
            float d0 = y0 - neut_raw[i - 1u][ch];
            if (d0 * d1 <= 0.0f) m0 = 0.0f;
            else m0 = 2.0f * d0 * d1 / (d0 + d1);
        }
        float m1 = d1;
        if (i + 2u < n) {
            float d2 = neut_raw[i + 2u][ch] - y1;
            if (d1 * d2 <= 0.0f) m1 = 0.0f;
            else m1 = 2.0f * d1 * d2 / (d1 + d2);
        }
        out[ch] = cf_clamp01(h00 * y0 + h10 * m0 + h01 * y1 + h11 * m1);
    }
    *or_ = out[0]; *og = out[1]; *ob = out[2];
}


/* ============================================================================
 * 2. Streaming Adobe .cube Parser (1 KB chunks -> Q15 17^3 RGB + Float Neutral)
 * ============================================================================ */

static int cf_parse_f32(const char *s, const char **end_out, float *val_out) {
    while (*s == ' ' || *s == '\t') s++;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') { s++; }
    if ((*s < '0' || *s > '9') && *s != '.') return 0;

    uint32_t ipart = 0u;
    while (*s >= '0' && *s <= '9') {
        if (ipart < 10000000u) ipart = ipart * 10u + (uint32_t)(*s - '0');
        s++;
    }
    float val = (float)ipart;
    if (*s == '.') {
        s++;
        float scale = 0.1f;
        while (*s >= '0' && *s <= '9') {
            val += (float)(*s - '0') * scale;
            scale *= 0.1f;
            s++;
        }
    }
    if (*s == 'e' || *s == 'E') {
        s++;
        int eneg = 0;
        if (*s == '-') { eneg = 1; s++; }
        else if (*s == '+') { s++; }
        int expv = 0;
        while (*s >= '0' && *s <= '9') {
            if (expv < 30) expv = expv * 10 + (*s - '0');
            s++;
        }
        float mul = 1.0f;
        for (int k = 0; k < expv; k++) mul *= 10.0f;
        val = eneg ? (val / mul) : (val * mul);
    }
    *val_out = neg ? -val : val;
    if (end_out) *end_out = s;
    return 1;
}

static int cf_starts_with_nocase(const char *s, const char *pfx) {
    while (*pfx) {
        char a = *s++;
        char b = *pfx++;
        if (a >= 'a' && a <= 'z') a = (char)(a - ('a' - 'A'));
        if (b >= 'a' && b <= 'z') b = (char)(b - ('a' - 'A'));
        if (a != b) return 0;
    }
    return 1;
}

typedef struct cf_axis_contrib {
    uint8_t k0, k1; /* target 0..16, or 0xFF if unused */
    float   w0, w1;
} cf_axis_contrib_t;

typedef struct cf_cube_parser {
    uint32_t           size;
    uint32_t           total;
    uint32_t           seen;
    cf_axis_contrib_t  map[66];
    z52_cube_parsed_t *parsed;
    int32_t            slice_kb[2];
    float              dom_min[3];
    float              dom_max[3];
    char              *out_title;
    uint32_t           title_cap;
    char               line[128];
    uint32_t           line_len;
} cf_cube_parser_t;

static void cf_flush_slice(cf_cube_parser_t *p, int slot) {
    int32_t kb = p->slice_kb[slot];
    if (kb < 0 || kb >= 17) return;
    const float *sb = p->parsed->slice_buf + (uint32_t)slot * (17u * 17u * 3u);
    uint16_t *dst_rgb17 = p->parsed->rgb17;
    for (uint32_t kr = 0u; kr < 17u; kr++) {
        for (uint32_t kg = 0u; kg < 17u; kg++) {
            const float *src = sb + (kr * 17u + kg) * 3u;
            uint16_t *dst = dst_rgb17 + (((kr * 17u + kg) * 17u + (uint32_t)kb) * 3u);
            for (int c = 0; c < 3; c++) {
                int32_t v = cf_iround(cf_clamp01(src[c]) * 32768.0f);
                if (v < 0) v = 0;
                if (v > 32768) v = 32768;
                dst[c] = (uint16_t)v;
            }
        }
    }
    p->slice_kb[slot] = -1;
}

static float *cf_get_slice(cf_cube_parser_t *p, uint32_t kb) {
    for (int s = 0; s < 2; s++) {
        if (p->slice_kb[s] == (int32_t)kb) {
            return p->parsed->slice_buf + (uint32_t)s * (17u * 17u * 3u);
        }
    }
    int victim = (p->slice_kb[0] < 0) ? 0
               : ((p->slice_kb[1] < 0) ? 1
               : ((p->slice_kb[0] < p->slice_kb[1]) ? 0 : 1));
    cf_flush_slice(p, victim);
    float *sb = p->parsed->slice_buf + (uint32_t)victim * (17u * 17u * 3u);
    for (uint32_t i = 0u; i < 17u * 17u * 3u; i++) sb[i] = 0.0f;
    p->slice_kb[victim] = (int32_t)kb;
    return sb;
}

static void cf_parser_setup_map(cf_cube_parser_t *p, uint32_t n) {
    p->size = n;
    p->total = n * n * n;
    p->parsed->neut_n = n;
    for (uint32_t i = 0u; i < 66u; i++) {
        p->map[i].k0 = 0xFFu; p->map[i].k1 = 0xFFu;
        p->map[i].w0 = 0.0f;  p->map[i].w1 = 0.0f;
    }
    if (n < 17u) {
        for (uint32_t i = 0u; i < n; i++) {
            p->map[i].k0 = (uint8_t)i;
            p->map[i].w0 = 1.0f;
        }
        return;
    }
    for (uint32_t k = 0u; k < 17u; k++) {
        float x = (float)k * (float)(n - 1u) * (1.0f / 16.0f);
        uint32_t lo = (uint32_t)x;
        if (lo >= n - 1u) lo = n - 1u;
        float frac = x - (float)lo;
        uint32_t hi = (lo + 1u < n && frac > 1e-6f) ? (lo + 1u) : lo;
        float w_lo = (hi == lo) ? 1.0f : (1.0f - frac);
        float w_hi = (hi == lo) ? 0.0f : frac;
        if (w_lo > 1e-6f) {
            if (p->map[lo].k0 == 0xFFu) { p->map[lo].k0 = (uint8_t)k; p->map[lo].w0 = w_lo; }
            else                        { p->map[lo].k1 = (uint8_t)k; p->map[lo].w1 = w_lo; }
        }
        if (hi != lo && w_hi > 1e-6f) {
            if (p->map[hi].k0 == 0xFFu) { p->map[hi].k0 = (uint8_t)k; p->map[hi].w0 = w_hi; }
            else                        { p->map[hi].k1 = (uint8_t)k; p->map[hi].w1 = w_hi; }
        }
    }
}

static void cf_parser_process_line(cf_cube_parser_t *p) {
    p->line[p->line_len] = '\0';
    const char *s = p->line;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '\0' || *s == '#') return;

    if (cf_starts_with_nocase(s, "TITLE")) {
        s += 5;
        while (*s == ' ' || *s == '\t') s++;
        if (p->out_title && p->title_cap > 0u && *s != '\0') {
            z52_strlcpy(p->out_title, s, p->title_cap);
        }
        return;
    }
    if (cf_starts_with_nocase(s, "LUT_3D_SIZE")) {
        s += 11;
        while (*s == ' ' || *s == '\t') s++;
        uint32_t n = 0u;
        while (*s >= '0' && *s <= '9') { n = n * 10u + (uint32_t)(*s - '0'); s++; }
        if (n >= 2u && n <= 65u) {
            cf_parser_setup_map(p, n);
        }
        return;
    }
    if (cf_starts_with_nocase(s, "DOMAIN_MIN")) {
        const char *q = s + 10;
        float d[3];
        if (cf_parse_f32(q, &q, &d[0]) && cf_parse_f32(q, &q, &d[1]) && cf_parse_f32(q, &q, &d[2])) {
            p->dom_min[0] = d[0]; p->dom_min[1] = d[1]; p->dom_min[2] = d[2];
        }
        return;
    }
    if (cf_starts_with_nocase(s, "DOMAIN_MAX")) {
        const char *q = s + 10;
        float d[3];
        if (cf_parse_f32(q, &q, &d[0]) && cf_parse_f32(q, &q, &d[1]) && cf_parse_f32(q, &q, &d[2])) {
            p->dom_max[0] = d[0]; p->dom_max[1] = d[1]; p->dom_max[2] = d[2];
        }
        return;
    }
    if (p->size == 0u || p->seen >= p->total) return;

    /* Data triple: R G B (R fastest in Adobe .cube spec) */
    if ((*s >= '0' && *s <= '9') || *s == '-' || *s == '+' || *s == '.') {
        uint32_t n = p->size;
        uint32_t idx = p->seen++;
        uint32_t ir = idx % n;
        uint32_t tmp = idx / n;
        uint32_t ig = tmp % n;
        uint32_t ib = tmp / n;
        int is_neut = (ir == ig && ig == ib);
        const cf_axis_contrib_t *mr = &p->map[ir];
        const cf_axis_contrib_t *mg = &p->map[ig];
        const cf_axis_contrib_t *mb = &p->map[ib];
        int need_grid = (mr->k0 != 0xFFu && mg->k0 != 0xFFu && mb->k0 != 0xFFu);
        if (!is_neut && !need_grid) return;

        float r = 0.0f, g = 0.0f, b = 0.0f;
        const char *q = s;
        if (!cf_parse_f32(q, &q, &r) || !cf_parse_f32(q, &q, &g) || !cf_parse_f32(q, &q, &b)) {
            return;
        }
        r = cf_clamp01(r); g = cf_clamp01(g); b = cf_clamp01(b);
        if (is_neut && ir < 65u) {
            p->parsed->neut_raw[ir][0] = r;
            p->parsed->neut_raw[ir][1] = g;
            p->parsed->neut_raw[ir][2] = b;
        }
        if (!need_grid) return;

        if (n < 17u) {
            uint16_t *dst = p->parsed->rgb17 + (((ir * 17u + ig) * 17u + ib) * 3u);
            dst[0] = (uint16_t)cf_iround(r * 32768.0f);
            dst[1] = (uint16_t)cf_iround(g * 32768.0f);
            dst[2] = (uint16_t)cf_iround(b * 32768.0f);
            return;
        }

        uint8_t kbs[2] = { mb->k0, mb->k1 }; float wbs[2] = { mb->w0, mb->w1 };
        uint8_t kgs[2] = { mg->k0, mg->k1 }; float wgs[2] = { mg->w0, mg->w1 };
        uint8_t krs[2] = { mr->k0, mr->k1 }; float wrs[2] = { mr->w0, mr->w1 };
        for (int bi = 0; bi < 2; bi++) {
            if (kbs[bi] == 0xFFu) continue;
            float *sb = cf_get_slice(p, kbs[bi]);
            float wb = wbs[bi];
            for (int ri = 0; ri < 2; ri++) {
                if (krs[ri] == 0xFFu) continue;
                float wbr = wb * wrs[ri];
                float *row = sb + (uint32_t)krs[ri] * (17u * 3u);
                for (int gi = 0; gi < 2; gi++) {
                    if (kgs[gi] == 0xFFu) continue;
                    float w = wbr * wgs[gi];
                    float *cell = row + (uint32_t)kgs[gi] * 3u;
                    cell[0] += w * r;
                    cell[1] += w * g;
                    cell[2] += w * b;
                }
            }
        }
    }
}

static void cf_parser_feed(cf_cube_parser_t *p, const uint8_t *buf, uint32_t len) {
    for (uint32_t i = 0u; i < len; i++) {
        char c = (char)buf[i];
        if (c == '\n' || c == '\r') {
            if (p->line_len > 0u) {
                cf_parser_process_line(p);
                p->line_len = 0u;
            }
        } else if (p->line_len + 1u < sizeof(p->line)) {
            p->line[p->line_len++] = c;
        }
    }
}

/* Separable 1D axis input-domain remap for non-default DOMAIN_MIN / DOMAIN_MAX. */
static void cf_remap_axis_1d(uint16_t *rgb17, uint32_t axis, float dmin, float dmax) {
    float span = dmax - dmin;
    if (span <= 1e-6f) return;
    float inv_span = 1.0f / span;
    float line[17][3];
    for (uint32_t a = 0u; a < 17u; a++) {
        for (uint32_t b = 0u; b < 17u; b++) {
            for (uint32_t k = 0u; k < 17u; k++) {
                uint32_t ir = (axis == 0u) ? k : a;
                uint32_t ig = (axis == 1u) ? k : ((axis == 0u) ? a : b);
                uint32_t ib = (axis == 2u) ? k : b;
                const uint16_t *src = rgb17 + (((ir * 17u + ig) * 17u + ib) * 3u);
                line[k][0] = (float)src[0];
                line[k][1] = (float)src[1];
                line[k][2] = (float)src[2];
            }
            for (uint32_t k = 0u; k < 17u; k++) {
                float t = (float)k * (1.0f / 16.0f);
                float u = cf_clamp01((t - dmin) * inv_span) * 16.0f;
                uint32_t lo = (uint32_t)u;
                if (lo >= 16u) lo = 15u;
                float frac = u - (float)lo;
                uint32_t ir = (axis == 0u) ? k : a;
                uint32_t ig = (axis == 1u) ? k : ((axis == 0u) ? a : b);
                uint32_t ib = (axis == 2u) ? k : b;
                uint16_t *dst = rgb17 + (((ir * 17u + ig) * 17u + ib) * 3u);
                for (int c = 0; c < 3; c++) {
                    int32_t q = cf_iround(line[lo][c] + (line[lo + 1u][c] - line[lo][c]) * frac);
                    if (q < 0) q = 0;
                    if (q > 32768) q = 32768;
                    dst[c] = (uint16_t)q;
                }
            }
        }
    }
}

static void cf_remap_domain_if_needed(cf_cube_parser_t *p) {
    int any_remap = 0;
    for (uint32_t c = 0u; c < 3u; c++) {
        if (p->dom_max[c] <= p->dom_min[c] + 1e-6f) continue;
        if (cf_fabs(p->dom_min[c]) > 1e-5f || cf_fabs(p->dom_max[c] - 1.0f) > 1e-5f) {
            cf_remap_axis_1d(p->parsed->rgb17, c, p->dom_min[c], p->dom_max[c]);
            any_remap = 1;
        }
    }
    if (!any_remap) return;

    int uniform = (cf_fabs(p->dom_min[0] - p->dom_min[1]) < 1e-5f &&
                   cf_fabs(p->dom_min[0] - p->dom_min[2]) < 1e-5f &&
                   cf_fabs(p->dom_max[0] - p->dom_max[1]) < 1e-5f &&
                   cf_fabs(p->dom_max[0] - p->dom_max[2]) < 1e-5f &&
                   p->dom_max[0] > p->dom_min[0] + 1e-6f);
    if (uniform && p->parsed->neut_n >= 2u && p->parsed->neut_n <= 65u) {
        /* Reuse already-flushed slice_buf (6,936 B) to remap neut_raw with zero extra stack */
        float *tmp = p->parsed->slice_buf;
        uint32_t nn = p->parsed->neut_n;
        float inv_span = 1.0f / (p->dom_max[0] - p->dom_min[0]);
        for (uint32_t i = 0u; i < nn; i++) {
            float t = (float)i / (float)(nn - 1u);
            float u = cf_clamp01((t - p->dom_min[0]) * inv_span);
            z52_cf_pchip_neutral(p->parsed->neut_raw, nn, u,
                                 &tmp[i * 3u + 0u], &tmp[i * 3u + 1u], &tmp[i * 3u + 2u]);
        }
        for (uint32_t i = 0u; i < nn; i++) {
            p->parsed->neut_raw[i][0] = tmp[i * 3u + 0u];
            p->parsed->neut_raw[i][1] = tmp[i * 3u + 1u];
            p->parsed->neut_raw[i][2] = tmp[i * 3u + 2u];
        }
    } else {
        /* Asymmetric per-channel domain: sample neutral axis from remapped 17^3 diagonal */
        for (uint32_t k = 0u; k < 17u; k++) {
            const uint16_t *src = p->parsed->rgb17 + (((k * 17u + k) * 17u + k) * 3u);
            p->parsed->neut_raw[k][0] = (float)src[0] * (1.0f / 32768.0f);
            p->parsed->neut_raw[k][1] = (float)src[1] * (1.0f / 32768.0f);
            p->parsed->neut_raw[k][2] = (float)src[2] * (1.0f / 32768.0f);
        }
        p->parsed->neut_n = 17u;
    }
}

/* Small grids occupy the low corner of the 17^3 table; expand backwards via tetrahedral
 * evaluation so every read touches only still-intact source nodes. */
static int32_t cf_parser_finish(cf_cube_parser_t *p, uint16_t *out_size) {
    if (p->line_len) cf_parser_process_line(p);
    if (p->size < 2u || p->seen != p->total) return Z52_CUBE_ERR_FORMAT;
    if (p->size < 17u) {
        float scale = (float)(p->size - 1u) / 256.0f;
        uint16_t *rgb17 = p->parsed->rgb17;
        for (uint32_t i = 17u * 17u * 17u; i-- > 0u;) {
            float rgb[3];
            z52_cf_eval_rgb17_u16(
                rgb17,
                (float)(i / 289u) * scale,
                (float)((i / 17u) % 17u) * scale,
                (float)(i % 17u) * scale,
                &rgb[0], &rgb[1], &rgb[2]);
            for (uint32_t c = 0u; c < 3u; c++) {
                int32_t v = cf_iround(cf_clamp01(rgb[c]) * 32768.0f);
                rgb17[3u * i + c] = (uint16_t)((v < 0) ? 0 : ((v > 32768) ? 32768 : v));
            }
        }
    } else {
        cf_flush_slice(p, 0);
        cf_flush_slice(p, 1);
    }
    cf_remap_domain_if_needed(p);
    if (out_size) *out_size = (uint16_t)p->size;
    return Z52_CUBE_OK;
}

/* Stream .cube strictly from locked FileRef via z52_asset_svc (zero cross-drive fallback). */
int32_t z52_cf_stream_parse_cube_ref(
    const z52_file_ref_t *ref,
    const z52_asset_io_t *io,
    z52_cube_parsed_t    *parsed,
    char                 *out_title,
    uint32_t              title_cap,
    uint16_t             *out_size) {
    if (!ref || !parsed) return Z52_ASSET_ERR_ARG;
    if (out_title && title_cap > 0u) out_title[0] = '\0';

    /* Identity Q15 fallback init */
    for (uint32_t r = 0u; r < 17u; r++) {
        for (uint32_t g = 0u; g < 17u; g++) {
            for (uint32_t b = 0u; b < 17u; b++) {
                uint16_t *d = parsed->rgb17 + (((r * 17u + g) * 17u + b) * 3u);
                d[0] = (uint16_t)(r << 11);
                d[1] = (uint16_t)(g << 11);
                d[2] = (uint16_t)(b << 11);
            }
        }
    }
    parsed->neut_n = 0u;

    cf_cube_parser_t p;
    for (uint32_t i = 0u; i < sizeof(p); i++) ((uint8_t *)&p)[i] = 0u;
    p.parsed      = parsed;
    p.slice_kb[0] = -1;
    p.slice_kb[1] = -1;
    p.dom_max[0]  = 1.0f;
    p.dom_max[1]  = 1.0f;
    p.dom_max[2]  = 1.0f;
    p.out_title   = out_title;
    p.title_cap   = title_cap;

    z52_asset_stream_t stream;
    int32_t orc = z52_asset_stream_open_ref(ref, io, &stream);
    if (orc != Z52_ASSET_OK) return orc;

    __attribute__((aligned(64))) uint8_t chunk[1024];
    int32_t read_err = Z52_ASSET_OK;
    for (;;) {
        uint32_t got = 0u;
        int32_t rrc = z52_asset_stream_read(&stream, chunk, (uint32_t)sizeof(chunk), &got);
        if (rrc != Z52_ASSET_OK) {
            read_err = rrc;
            break;
        }
        if (got == 0u) break;
        cf_parser_feed(&p, chunk, got);
        if (p.size >= 2u && p.seen >= p.total) break;
    }
    z52_asset_stream_close(&stream);
    if (read_err != Z52_ASSET_OK) return read_err;
    return (cf_parser_finish(&p, out_size) == Z52_CUBE_OK) ? Z52_ASSET_OK : Z52_ASSET_ERR_FORMAT;
}


void z52_cf_choose_name(const char *cube_title, const char *filename, char *name_out, uint32_t name_cap, char *short_out, uint32_t short_cap) {
    /* Priority: filename without extension (DaVinci Resolve etc. write a generic
     * TITLE "Generated by Resolve" for every LUT), then .cube TITLE as fallback. */
    char formatted[32];
    formatted[0] = '\0';
    if (filename && filename[0] != '\0') {
        z52_format_display_name(filename, formatted, sizeof(formatted), Z52_STR_DISPLAY_NAME_MAX, 1);
    }
    if (formatted[0] == '\0' && cube_title && cube_title[0] != '\0') {
        z52_format_display_name(cube_title, formatted, sizeof(formatted), Z52_STR_DISPLAY_NAME_MAX, 0);
    }
    if (formatted[0] == '\0') {
        z52_strlcpy(formatted, "LUT", sizeof(formatted));
    }
    z52_strlcpy(name_out, formatted, name_cap);
    z52_make_short_name(formatted, short_out, short_cap);
    if (short_out[0] == '\0') z52_strlcpy(short_out, "LUT", short_cap);
}
