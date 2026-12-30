#include "z52_isp_mipu_internal.h"

/*
 * Reusable EXPEED 7 LiveView & Stage-0 ISP MIPU Hardware Color Pipeline Driver (Layer 2, Pure-RO).
 * Still-capture MIPU Main path lives in runtime/drivers/z52_isp_mipu_still.c.
 *
 * ZERO writable .data/.bss/.data.rel.ro sections; all mutable state lives in
 * z52_isp_mipu_ram_t (4,096 B at Z52_RAM_ISP_MIPU_VA).
 */

const uint16_t z52_isp_mipu_cpxs_col_offs[FW_MIPU_S2_CPXS_ROWS] = {
    FW_MIPU_S2_CPXS_A_OFF,
    FW_MIPU_S2_CPXS_B_OFF,
    FW_MIPU_S2_CPXS_C_OFF,
    FW_MIPU_S2_CPXS_D_OFF,
    FW_MIPU_S2_CPXS_E_OFF,
    FW_MIPU_S2_CPXS_F_OFF,
};

const uint8_t z52_isp_mipu_cpxs_flg_idx[FW_MIPU_S2_CPXS_ROWS] = {
    FW_MIPU_FLG_CPXS_A,
    FW_MIPU_FLG_CPXS_B,
    FW_MIPU_FLG_CPXS_C,
    FW_MIPU_FLG_CPXS_D,
    FW_MIPU_FLG_CPXS_E,
    FW_MIPU_FLG_CPXS_F,
};

const uint16_t z52_isp_mipu_rgb65_col_offs[3] = {
    FW_MIPU_S2_RGB65_R_OFF,
    FW_MIPU_S2_RGB65_G_OFF,
    FW_MIPU_S2_RGB65_B_OFF,
};

const uint8_t z52_isp_mipu_rgb65_flg_idx[3] = {
    FW_MIPU_FLG_RGB65_R,
    FW_MIPU_FLG_RGB65_G,
    FW_MIPU_FLG_RGB65_B,
};

#define k_cpxs_col_offs  z52_isp_mipu_cpxs_col_offs
#define k_cpxs_flg_idx   z52_isp_mipu_cpxs_flg_idx
#define k_rgb65_col_offs z52_isp_mipu_rgb65_col_offs
#define k_rgb65_flg_idx  z52_isp_mipu_rgb65_flg_idx

void z52_isp_mipu_init_if_needed(volatile z52_isp_mipu_ram_t *st) {
    if (st->magic == Z52_ISP_MIPU_MAGIC && st->version == Z52_ISP_MIPU_VERSION) {
        return;
    }
    st->version         = Z52_ISP_MIPU_VERSION;
    st->active          = 0u;
    st->shoot_mode_mask = 0u;
    st->fitted_src_va   = 0ULL;
    st->fitted_src_gen  = 0u;
    st->grade_gen       = 1u;
    st->fit_count       = 0u;
    st->s1_apply_count  = 0u;
    st->s2_apply_count  = 0u;
    st->restore_count   = 0u;
    st->grade.flags     = 0u;
    for (uint32_t p = 0u; p < 2u; p++) {
        st->pipe[p].snap_flags  = 0u;
        st->pipe[p].applied_gen = 0u;
        st->pipe[p].was_applied = 0u;
    }
    st->still_enable         = Z52_MIPU_STILL_EN_ALL;
    st->still_fe_s1_hits     = 0u;
    st->still_fe_s2_hits     = 0u;
    st->still_be_s1_hits     = 0u;
    st->still_be_s2_hits     = 0u;
    st->still_s1_apply_count = 0u;
    st->still_s2_apply_count = 0u;
    st->still_restore_count  = 0u;
    st->still_bypass_count   = 0u;
    st->still_last_cat       = 0u;
    st->still_last_heif      = 0u;
    st->still_last_flags     = 0u;
    st->base_profile         = Z52_MIPU_BASE_STOCK;
    st->base_override_count  = 0u;
    st->native_pc_recipe_va  = 0ULL;
    st->native_pc_curve_va   = 0ULL;
    st->native_pc_gen        = 1u;
    st->native_pc_flags      = 0u;
    st->lv_s0_inject_count   = 0u;
    st->still_s0_inject_count = 0u;
    st->s2_curve_inject_count = 0u;
    st->native_pc_bypass_count = 0u;
    st->lv_meta_s0_in_use    = 0u;
    st->still_be_s0_in_use   = 0u;
    st->lv_npc_last_gen      = 0u;
    st->still_npc_last_gen   = 0u;
    st->still_pipe.snap_flags  = 0u;
    st->still_pipe.applied_gen = 0u;
    st->still_pipe.was_applied = 0u;
    st->lv_s0_ok             = 0u;
    st->still_s0_ok          = 0u;
    st->preview_grade_va     = 0ULL;
    st->preview_active       = 0u;
    st->preview_session_gen  = 0u;
    st->preview_revoked_gen  = 0u;
    st->preview_grade_gen    = 1u;
    st->preview_shoot_mask   = 0u;
    st->preview_apply_count  = 0u;
    st->preview_cancel_count = 0u;
    z52_mem_wmb();
    st->magic = Z52_ISP_MIPU_MAGIC;
}

/* ---- Control API ---- */

static void mipu_revoke_preview_internal(volatile z52_isp_mipu_ram_t *st, uint32_t session_gen) {
    uint32_t cur_sgen = __atomic_load_n(&st->preview_session_gen, __ATOMIC_ACQUIRE);
    uint32_t rev      = __atomic_load_n(&st->preview_revoked_gen, __ATOMIC_ACQUIRE);
    if (session_gen != 0u) {
        if (session_gen > rev) {
            __atomic_store_n(&st->preview_revoked_gen, session_gen, __ATOMIC_RELEASE);
        }
        if (cur_sgen != 0u && cur_sgen > session_gen) {
            /* Newer preview session already active; do not disturb it */
            return;
        }
    } else if (cur_sgen > rev) {
        __atomic_store_n(&st->preview_revoked_gen, cur_sgen, __ATOMIC_RELEASE);
    }
    uint32_t was = __atomic_exchange_n(&st->preview_active, 0u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&st->preview_grade_va, 0ULL, __ATOMIC_RELEASE);
    if (was != 0u) {
        st->preview_grade_gen++;
        st->preview_cancel_count++;
    }
    z52_mem_wmb();
}

void z52_isp_mipu_set_grade(const z52_mipu_grade_t *grade, uint32_t grade_key, uint32_t shoot_mode_mask) {
    volatile z52_isp_mipu_ram_t *st = z52_isp_mipu_ram();
    z52_isp_mipu_init_if_needed(st);

    /* Publishing or clearing a committed grade always revokes any active temporary preview */
    mipu_revoke_preview_internal(st, 0u);

    if (!grade || (grade->flags & Z52_MIPU_GRADE_VALID) == 0u || shoot_mode_mask == 0u) {
        if (st->active != 0u) {
            st->active = 0u;
            st->grade_gen++;
            z52_mem_wmb();
        }
        return;
    }

    uint64_t src_va = (uint64_t)(uintptr_t)grade;
    if (st->fitted_src_va != src_va ||
        st->fitted_src_gen != grade_key ||
        (st->grade.flags & Z52_MIPU_GRADE_VALID) == 0u) {
        volatile uint8_t *dst = (volatile uint8_t *)&st->grade;
        const uint8_t *src = (const uint8_t *)grade;
        for (uint32_t i = 0u; i < sizeof(z52_mipu_grade_t); i++) {
            dst[i] = src[i];
        }
        st->fitted_src_va  = src_va;
        st->fitted_src_gen = grade_key;
        st->grade_gen++;
    } else if (st->active == 0u || st->shoot_mode_mask != shoot_mode_mask) {
        st->grade_gen++;
    }

    st->shoot_mode_mask = shoot_mode_mask;
    z52_mem_wmb();
    st->active = 1u;
}

int z52_isp_mipu_set_preview_grade(
    const z52_mipu_grade_t *grade, uint32_t session_gen, uint32_t shoot_mode_mask) {
    volatile z52_isp_mipu_ram_t *st = z52_isp_mipu_ram();
    z52_isp_mipu_init_if_needed(st);

    if (!grade || session_gen == 0u || shoot_mode_mask == 0u ||
        (grade->flags & Z52_MIPU_GRADE_VALID) == 0u) {
        return -1;
    }
    /* Reject stale/revoked session generations (e.g. late request after BACK or Still S0/S1 abort) */
    uint32_t rev = __atomic_load_n(&st->preview_revoked_gen, __ATOMIC_ACQUIRE);
    if (session_gen <= rev) {
        return -1;
    }
    /* Reject activating LV preview while in opaque menu, playback, recording, or active still capture */
    if (z52_cam_is_menu_or_pb() || z52_cam_is_playback_active() ||
        z52_cam_is_recording() || z52_cam_is_still_be_active()) {
        return -1;
    }

    uint64_t pva = (uint64_t)(uintptr_t)grade;
    if (!mipu_ptr_valid(pva, sizeof(z52_mipu_grade_t))) {
        return -1;
    }
    __atomic_store_n(&st->preview_grade_va, pva, __ATOMIC_RELEASE);
    st->preview_shoot_mask = shoot_mode_mask;
    __atomic_store_n(&st->preview_session_gen, session_gen, __ATOMIC_RELEASE);
    st->preview_grade_gen++;
    z52_mem_wmb();
    __atomic_store_n(&st->preview_active, 1u, __ATOMIC_RELEASE);
    /* Re-check against concurrent Still S0/S1 abort that may have arrived mid-publish */
    if (__atomic_load_n(&st->preview_revoked_gen, __ATOMIC_ACQUIRE) >= session_gen ||
        z52_cam_is_still_be_active()) {
        mipu_revoke_preview_internal(st, session_gen);
        return -1;
    }
    return 0;
}

void z52_isp_mipu_cancel_preview(uint32_t session_gen) {
    volatile z52_isp_mipu_ram_t *st = z52_isp_mipu_ram();
    z52_isp_mipu_init_if_needed(st);
    mipu_revoke_preview_internal(st, session_gen);
}

void z52_isp_mipu_set_still_mask(uint32_t still_mask) {
    volatile z52_isp_mipu_ram_t *st = z52_isp_mipu_ram();
    z52_isp_mipu_init_if_needed(st);
    uint32_t m = still_mask & Z52_MIPU_STILL_EN_ALL;
    if (st->still_enable != m) {
        st->still_enable = m;
        st->grade_gen++;
        z52_mem_wmb();
    }
}

void z52_isp_mipu_set_base_profile(uint32_t base_profile) {
    volatile z52_isp_mipu_ram_t *st = z52_isp_mipu_ram();
    z52_isp_mipu_init_if_needed(st);
    uint32_t bp = (base_profile == Z52_MIPU_BASE_NEUTRAL)
        ? Z52_MIPU_BASE_NEUTRAL : Z52_MIPU_BASE_STOCK;
    if (st->base_profile != bp) {
        st->base_profile = bp;
        st->grade_gen++;
        st->native_pc_gen++;
        z52_mem_wmb();
    }
}

void z52_isp_mipu_set_native_pc(const uint8_t *recipe_344, const uint8_t *curve_578) {
    volatile z52_isp_mipu_ram_t *st = z52_isp_mipu_ram();
    z52_isp_mipu_init_if_needed(st);
    uint64_t rva = (uint64_t)(uintptr_t)recipe_344;
    uint64_t cva = (uint64_t)(uintptr_t)curve_578;
    /* Reject curve without recipe; recipe-only (curve_578 == NULL, e.g. stock Neutral) is valid */
    if (rva == 0ULL && cva != 0ULL) {
        cva = 0ULL;
        st->native_pc_bypass_count++;
    }
    if (st->native_pc_recipe_va != rva || st->native_pc_curve_va != cva) {
        st->native_pc_recipe_va = rva;
        st->native_pc_curve_va  = cva;
        st->native_pc_gen++;
        st->grade_gen++;
        if (rva == 0ULL) {
            st->lv_s0_ok    = 0u;
            st->still_s0_ok = 0u;
        }
        z52_mem_wmb();
    }
}

void z52_isp_mipu_set_native_pc_flags(uint32_t flags) {
    volatile z52_isp_mipu_ram_t *st = z52_isp_mipu_ram();
    z52_isp_mipu_init_if_needed(st);
    if (st->native_pc_flags != flags) {
        st->native_pc_flags = flags;
        st->grade_gen++;
        z52_mem_wmb();
    }
}

void z52_isp_mipu_clear(void) {
    volatile z52_isp_mipu_ram_t *st = z52_isp_mipu_ram();
    z52_isp_mipu_init_if_needed(st);
    mipu_revoke_preview_internal(st, 0u);
    if (st->active != 0u || st->native_pc_recipe_va != 0ULL || st->native_pc_curve_va != 0ULL) {
        st->active = 0u;
        st->native_pc_recipe_va = 0ULL;
        st->native_pc_curve_va  = 0ULL;
        st->lv_s0_ok            = 0u;
        st->still_s0_ok         = 0u;
        st->grade_gen++;
        st->native_pc_gen++;
        z52_mem_wmb();
    }
}

uint32_t z52_isp_mipu_apply_count(void) {
    volatile z52_isp_mipu_ram_t *st = z52_isp_mipu_ram();
    if (st->magic != Z52_ISP_MIPU_MAGIC) {
        return 0u;
    }
    return st->s2_apply_count;
}

uint32_t z52_isp_mipu_still_apply_count(void) {
    volatile z52_isp_mipu_ram_t *st = z52_isp_mipu_ram();
    if (st->magic != Z52_ISP_MIPU_MAGIC) {
        return 0u;
    }
    return st->still_s2_apply_count;
}

/* Select LiveView grade: consumes temporary preview ONLY when preview session is active,
 * unrevoked, and camera is strictly in non-menu / non-playback / non-shooting LiveView. */
static const volatile z52_mipu_grade_t *mipu_lv_select_grade(
    volatile const z52_isp_mipu_ram_t *st, uint32_t *out_eff_gen, int *out_is_preview) {
    if (out_is_preview) *out_is_preview = 0;
    if (st->magic != Z52_ISP_MIPU_MAGIC) {
        return NULL;
    }
    if (__atomic_load_n(&st->preview_active, __ATOMIC_ACQUIRE) != 0u &&
        !z52_cam_is_menu_or_pb() && !z52_cam_is_playback_active() &&
        !z52_cam_is_recording() && !z52_cam_is_still_be_active()) {
        uint32_t sgen = __atomic_load_n(&st->preview_session_gen, __ATOMIC_ACQUIRE);
        uint32_t rev  = __atomic_load_n(&st->preview_revoked_gen, __ATOMIC_ACQUIRE);
        uint64_t pva  = __atomic_load_n(&st->preview_grade_va, __ATOMIC_ACQUIRE);
        uint32_t sm   = z52_cam_shoot_mode();
        if (sgen != 0u && sgen > rev && sm < 31u &&
            ((st->preview_shoot_mask & (1u << sm)) != 0u) &&
            mipu_ptr_valid(pva, sizeof(z52_mipu_grade_t))) {
            const volatile z52_mipu_grade_t *pg = (const volatile z52_mipu_grade_t *)(uintptr_t)pva;
            if ((pg->flags & Z52_MIPU_GRADE_VALID) != 0u) {
                if (out_eff_gen) *out_eff_gen = (st->preview_grade_gen << 1) | 1u;
                if (out_is_preview) *out_is_preview = 1;
                return pg;
            }
        }
    }
    if (mipu_is_active_now(st)) {
        if (out_eff_gen) *out_eff_gen = (st->grade_gen << 1);
        return &st->grade;
    }
    return NULL;
}

/* ---- Hardware Stage 1 & Stage 2 Composition Helpers ---- */

void z52_isp_mipu_compose_m1_cmat(
    const volatile z52_mipu_grade_t *grade, uint64_t out_s1, uint32_t col_off) {
    if (!grade) return;
    volatile int16_t *m1 = (volatile int16_t *)(uintptr_t)(out_s1 + (uint64_t)col_off + FW_MIPU_S1_M1_OFF);
    int32_t s[9];
    int32_t l[9];
    for (uint32_t i = 0u; i < 9u; i++) {
        s[i] = (int32_t)m1[i];
        l[i] = (int32_t)grade->cmat[i];
    }

    /* Compose M_out = round(M_lut * M_stock / 1024), preserving exact Q10 row-sum = 1024 */
    for (uint32_t r = 0u; r < 3u; r++) {
        int32_t q[3];
        for (uint32_t c = 0u; c < 3u; c++) {
            int32_t acc = l[r * 3u + 0u] * s[0u * 3u + c] +
                          l[r * 3u + 1u] * s[1u * 3u + c] +
                          l[r * 3u + 2u] * s[2u * 3u + c];
            int32_t v = (acc >= 0) ? ((acc + 512) >> 10) : -((-acc + 512) >> 10);
            q[c] = clamp_i32(v, -4096, 4096);
        }
        int32_t diff = 1024 - (q[0] + q[1] + q[2]);
        uint32_t best = 0u;
        int32_t best_abs = (q[0] >= 0) ? q[0] : -q[0];
        for (uint32_t c = 1u; c < 3u; c++) {
            int32_t a = (q[c] >= 0) ? q[c] : -q[c];
            if (a > best_abs) {
                best_abs = a;
                best = c;
            }
        }
        q[best] = clamp_i32(q[best] + diff, -4096, 4096);
        m1[r * 3u + 0u] = (int16_t)q[0];
        m1[r * 3u + 1u] = (int16_t)q[1];
        m1[r * 3u + 2u] = (int16_t)q[2];
    }
}

/* Precomputed 32 boundary rays (cos(i*pi/16), sin(i*pi/16)) and sin(pi/16) for C0 CPXS composition */
static const float k_mipu_ray_cos[FW_MIPU_S2_CPXS_SECTORS] = {
     1.000000f,  0.980785f,  0.923880f,  0.831470f,  0.707107f,  0.555570f,  0.382683f,  0.195090f,
     0.000000f, -0.195090f, -0.382683f, -0.555570f, -0.707107f, -0.831470f, -0.923880f, -0.980785f,
    -1.000000f, -0.980785f, -0.923880f, -0.831470f, -0.707107f, -0.555570f, -0.382683f, -0.195090f,
     0.000000f,  0.195090f,  0.382683f,  0.555570f,  0.707107f,  0.831470f,  0.923880f,  0.980785f,
};

static const float k_mipu_ray_sin[FW_MIPU_S2_CPXS_SECTORS] = {
     0.000000f,  0.195090f,  0.382683f,  0.555570f,  0.707107f,  0.831470f,  0.923880f,  0.980785f,
     1.000000f,  0.980785f,  0.923880f,  0.831470f,  0.707107f,  0.555570f,  0.382683f,  0.195090f,
     0.000000f, -0.195090f, -0.382683f, -0.555570f, -0.707107f, -0.831470f, -0.923880f, -0.980785f,
    -1.000000f, -0.980785f, -0.923880f, -0.831470f, -0.707107f, -0.555570f, -0.382683f, -0.195090f,
};

#define MIPU_RAY_DET 0.19509032f

static inline float mipu_fabsf(float x) {
    return (x < 0.0f) ? -x : x;
}

static inline int32_t mipu_iround(float x) {
    return (x >= 0.0f) ? (int32_t)(x + 0.5f) : (int32_t)(x - 0.5f);
}

/* Pure-RO atan2f(y, x) returning [-pi, pi], max error < 0.0005 rad, zero libm */
static float mipu_atan2f(float y, float x) {
    const float k_pi  = 3.14159265f;
    const float k_pi2 = 1.57079633f;
    float ax = mipu_fabsf(x);
    float ay = mipu_fabsf(y);
    if (ax < 1e-9f && ay < 1e-9f) return 0.0f;
    float a = (ax > ay) ? (ay / ax) : (ax / ay);
    float s = a * a;
    float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
    if (ay > ax) r = k_pi2 - r;
    if (x < 0.0f) r = k_pi - r;
    if (y < 0.0f) r = -r;
    return r;
}

/* C0-continuous ray-reprojected CPXS composition: evaluates M_lut(M_stock(v_i)) on
 * each of the 32 boundary rays (using M_stock's actual output sector in M_lut) and
 * reprojects back onto each sector's linear basis, eliminating hue-seam discontinuities. */
void z52_isp_mipu_compose_cpxs_continuous(
    const volatile int16_t lut[FW_MIPU_S2_CPXS_ROWS][FW_MIPU_S2_CPXS_SECTORS],
    const volatile int16_t stk[FW_MIPU_S2_CPXS_ROWS][FW_MIPU_S2_CPXS_SECTORS],
    int have_stk,
    int is_mono,
    volatile int16_t *dst[FW_MIPU_S2_CPXS_ROWS]) {
    if (is_mono) {
        for (uint32_t s = 0u; s < FW_MIPU_S2_CPXS_SECTORS; s++) {
            dst[0][s] = 256; dst[1][s] = 0;
            dst[2][s] = 0;   dst[3][s] = 256;
            dst[4][s] = 0;   dst[5][s] = 0;
        }
        return;
    }
    if (!have_stk || !stk) {
        for (uint32_t s = 0u; s < FW_MIPU_S2_CPXS_SECTORS; s++) {
            dst[0][s] = (int16_t)clamp_i32((int32_t)lut[0][s], -1024, 1024);
            dst[1][s] = (int16_t)clamp_i32((int32_t)lut[1][s], -1024, 1024);
            dst[2][s] = (int16_t)clamp_i32((int32_t)lut[2][s], -1024, 1024);
            dst[3][s] = (int16_t)clamp_i32((int32_t)lut[3][s], -1024, 1024);
            dst[4][s] = (int16_t)clamp_i32((int32_t)lut[4][s], -512,  512);
            dst[5][s] = (int16_t)clamp_i32((int32_t)lut[5][s], -512,  512);
        }
        return;
    }

    float p[3][FW_MIPU_S2_CPXS_SECTORS];
    for (uint32_t i = 0u; i < FW_MIPU_S2_CPXS_SECTORS; i++) {
        uint32_t prev = (i - 1u) & 31u;
        float u = k_mipu_ray_cos[i];
        float v = k_mipu_ray_sin[i];
        float wu = 0.5f * (((float)stk[0][prev] + (float)stk[0][i]) * u +
                           ((float)stk[1][prev] + (float)stk[1][i]) * v) * (1.0f / 256.0f);
        float wv = 0.5f * (((float)stk[2][prev] + (float)stk[2][i]) * u +
                           ((float)stk[3][prev] + (float)stk[3][i]) * v) * (1.0f / 256.0f);
        float wy = 0.5f * (((float)stk[4][prev] + (float)stk[4][i]) * u +
                           ((float)stk[5][prev] + (float)stk[5][i]) * v) * (1.0f / 256.0f);
        float ang = mipu_atan2f(wv, wu);
        if (ang < 0.0f) ang += 6.2831853f;
        uint32_t s = ((uint32_t)(ang * (16.0f / 3.14159265f))) & 31u;
        p[0][i] = ((float)lut[0][s] * wu + (float)lut[1][s] * wv) * (1.0f / 256.0f);
        p[1][i] = ((float)lut[2][s] * wu + (float)lut[3][s] * wv) * (1.0f / 256.0f);
        p[2][i] = wy + ((float)lut[4][s] * wu + (float)lut[5][s] * wv) * (1.0f / 256.0f);
    }

    for (uint32_t ch = 0u; ch < 3u; ch++) {
        int32_t lim = (ch == 2u) ? 512 : 1024;
        for (uint32_t i = 0u; i < FW_MIPU_S2_CPXS_SECTORS; i++) {
            uint32_t j = (i + 1u) & 31u;
            float c0 = (p[ch][i] * k_mipu_ray_sin[j] - p[ch][j] * k_mipu_ray_sin[i]) * (1.0f / MIPU_RAY_DET);
            float c1 = (p[ch][j] * k_mipu_ray_cos[i] - p[ch][i] * k_mipu_ray_cos[j]) * (1.0f / MIPU_RAY_DET);
            dst[ch * 2u][i]      = (int16_t)clamp_i32(mipu_iround(256.0f * c0), -lim, lim);
            dst[ch * 2u + 1u][i] = (int16_t)clamp_i32(mipu_iround(256.0f * c1), -lim, lim);
        }
    }
}

static void mipu_apply_s1_pipe(uint64_t out_s1, uint32_t col_off) {
    if (!mipu_ptr_valid(out_s1, FW_MIPU_S1_MIN_BYTES)) {
        return;
    }
    volatile z52_isp_mipu_ram_t *st = z52_isp_mipu_ram();
    const volatile z52_mipu_grade_t *grade = mipu_lv_select_grade(st, NULL, NULL);
    if (!grade || !mipu_grade_allowed(st, 0)) {
        return;
    }
    z52_isp_mipu_compose_m1_cmat(grade, out_s1, col_off);
    st->s1_apply_count++;
}

static void mipu_apply_s2_pipe(
    uint32_t pipe_idx, uint64_t out_s2, uint32_t col_off, uint32_t flg_off, uint32_t min_bytes) {
    if (pipe_idx >= 2u || !mipu_ptr_valid(out_s2, min_bytes)) {
        return;
    }
    volatile z52_isp_mipu_ram_t *st = z52_isp_mipu_ram();
    z52_isp_mipu_init_if_needed(st);

    volatile z52_mipu_pipe_snap_t *pipe = &st->pipe[pipe_idx];
    uint64_t s2_col = out_s2 + (uint64_t)col_off;
    volatile uint8_t *s2_flg = (volatile uint8_t *)(uintptr_t)(out_s2 + (uint64_t)flg_off);

    int fw_wrote_rgb65 = (s2_flg[FW_MIPU_FLG_RGB65_R] != 0u ||
                          s2_flg[FW_MIPU_FLG_RGB65_G] != 0u ||
                          s2_flg[FW_MIPU_FLG_RGB65_B] != 0u) ? 1 : 0;
    int fw_wrote_cpxs  = (s2_flg[FW_MIPU_FLG_CPXS_A] != 0u ||
                          s2_flg[FW_MIPU_FLG_CPXS_D] != 0u) ? 1 : 0;

    /* 1. Snapshot Nikon's stock RGB65 & CPXS whenever stock firmware writes them */
    if (fw_wrote_rgb65) {
        for (uint32_t ch = 0u; ch < 3u; ch++) {
            volatile const uint16_t *src =
                (volatile const uint16_t *)(uintptr_t)(s2_col + (uint64_t)k_rgb65_col_offs[ch]);
            for (uint32_t k = 0u; k < FW_MIPU_S2_RGB65_POINTS; k++) {
                pipe->stock_rgb65[ch][k] = src[k];
            }
        }
        pipe->snap_flags |= Z52_MIPU_SNAP_RGB65;
    }
    if (fw_wrote_cpxs) {
        for (uint32_t r = 0u; r < FW_MIPU_S2_CPXS_ROWS; r++) {
            volatile const int16_t *src =
                (volatile const int16_t *)(uintptr_t)(s2_col + (uint64_t)k_cpxs_col_offs[r]);
            for (uint32_t s = 0u; s < FW_MIPU_S2_CPXS_SECTORS; s++) {
                pipe->stock_cpxs[r][s] = src[s];
            }
        }
        pipe->snap_flags |= Z52_MIPU_SNAP_CPXS;
    }

    uint32_t cur_gen = 0u;
    int is_preview = 0;
    const volatile z52_mipu_grade_t *grade = mipu_lv_select_grade(st, &cur_gen, &is_preview);
    int active = (grade != NULL) && mipu_grade_allowed(st, 0);

    /* 2. Inactive -> restore stock tables once if hardware previously held a custom grade */
    if (!active) {
        if (pipe->was_applied != 0u) {
            if (!fw_wrote_rgb65) {
                int have_snap = ((pipe->snap_flags & Z52_MIPU_SNAP_RGB65) != 0u);
                for (uint32_t ch = 0u; ch < 3u; ch++) {
                    volatile uint16_t *dst =
                        (volatile uint16_t *)(uintptr_t)(s2_col + (uint64_t)k_rgb65_col_offs[ch]);
                    for (uint32_t k = 0u; k < FW_MIPU_S2_RGB65_POINTS; k++) {
                        uint16_t id_v = (k == 64u) ? FW_MIPU_S2_RGB65_MAX : (uint16_t)(k << 6);
                        dst[k] = have_snap ? pipe->stock_rgb65[ch][k] : id_v;
                    }
                    s2_flg[k_rgb65_flg_idx[ch]] = 1u;
                }
            }
            if (!fw_wrote_cpxs) {
                int have_snap = ((pipe->snap_flags & Z52_MIPU_SNAP_CPXS) != 0u);
                for (uint32_t r = 0u; r < FW_MIPU_S2_CPXS_ROWS; r++) {
                    volatile int16_t *dst =
                        (volatile int16_t *)(uintptr_t)(s2_col + (uint64_t)k_cpxs_col_offs[r]);
                    int16_t id_v = (r == 0u || r == 3u) ? 256 : 0;
                    for (uint32_t s = 0u; s < FW_MIPU_S2_CPXS_SECTORS; s++) {
                        dst[s] = have_snap ? pipe->stock_cpxs[r][s] : id_v;
                    }
                    s2_flg[k_cpxs_flg_idx[r]] = 1u;
                }
            }
            pipe->was_applied = 0u;
            st->restore_count++;
        }
        return;
    }

    /* 3. Active -> upload whenever Nikon rewrote tables OR effective grade_gen changed */
    int need_upload = (fw_wrote_rgb65 || fw_wrote_cpxs ||
                       pipe->was_applied == 0u || pipe->applied_gen != cur_gen) ? 1 : 0;
    if (!need_upload) {
        return;
    }

    /* 3a. Compose RGB65: out[ch][k] = lut_rgb65[ch](stock_rgb65[ch][k]) */
    int have_rgb_snap = ((pipe->snap_flags & Z52_MIPU_SNAP_RGB65) != 0u);
    for (uint32_t ch = 0u; ch < 3u; ch++) {
        volatile uint16_t *dst =
            (volatile uint16_t *)(uintptr_t)(s2_col + (uint64_t)k_rgb65_col_offs[ch]);
        for (uint32_t k = 0u; k < FW_MIPU_S2_RGB65_POINTS; k++) {
            uint16_t base_v = have_rgb_snap
                ? pipe->stock_rgb65[ch][k]
                : ((k == 64u) ? FW_MIPU_S2_RGB65_MAX : (uint16_t)(k << 6));
            dst[k] = eval_rgb65_u12(grade->rgb65[ch], base_v);
        }
        s2_flg[k_rgb65_flg_idx[ch]] = 1u;
    }

    /* 3b. Compose 32-sector CPXS HSL via C0-continuous ray-reprojected composition
     *     (or pure identity for mono/toned-mono since M1 already collapsed input chroma). */
    int is_mono = ((grade->flags & Z52_MIPU_GRADE_MONO) != 0u);
    int have_cpxs_snap = ((pipe->snap_flags & Z52_MIPU_SNAP_CPXS) != 0u);
    volatile int16_t *cpxs_dst[FW_MIPU_S2_CPXS_ROWS] = {
        (volatile int16_t *)(uintptr_t)(s2_col + FW_MIPU_S2_CPXS_A_OFF),
        (volatile int16_t *)(uintptr_t)(s2_col + FW_MIPU_S2_CPXS_B_OFF),
        (volatile int16_t *)(uintptr_t)(s2_col + FW_MIPU_S2_CPXS_C_OFF),
        (volatile int16_t *)(uintptr_t)(s2_col + FW_MIPU_S2_CPXS_D_OFF),
        (volatile int16_t *)(uintptr_t)(s2_col + FW_MIPU_S2_CPXS_E_OFF),
        (volatile int16_t *)(uintptr_t)(s2_col + FW_MIPU_S2_CPXS_F_OFF),
    };
    z52_isp_mipu_compose_cpxs_continuous(
        grade->cpxs, pipe->stock_cpxs, have_cpxs_snap, is_mono, cpxs_dst);
    for (uint32_t r = 0u; r < FW_MIPU_S2_CPXS_ROWS; r++) {
        s2_flg[k_cpxs_flg_idx[r]] = 1u;
    }

    pipe->was_applied = 1u;
    pipe->applied_gen = cur_gen;
    st->s2_apply_count++;
    if (is_preview) {
        st->preview_apply_count++;
    }
}

/* ---- Native Picture Control Stage-0 & Stage-2 Injection ----
 * Stage 0 (0x4102B394 LV / 0x4102C37C Still FE & BE) compiles the 0x158-byte
 * Picture Control recipe into pc_s1 (884 B) and pc_s2 (134 B) BEFORE Stage 0.5,
 * Stage 1, and Stage 2. Temporarily swapping the task metadata's 0x158-byte
 * recipe during Stage 0 and curve_ptr (+0x4F0 / +0x420) during Stage 2 yields
 * 100% authentic native WL Flat processing while keeping user NP3, SNOR, and
 * NEF MakerNotes completely untouched. */

static inline int mipu_native_pc_env_ok(volatile const z52_isp_mipu_ram_t *st, int is_still) {
    if (is_still) {
        if (!mipu_is_active_now(st)) {
            return 0;
        }
        if ((st->still_enable & (Z52_MIPU_STILL_EN_FE | Z52_MIPU_STILL_EN_BE)) == 0u) {
            return 0;
        }
        if (z52_cam_is_menu_or_pb()) {
            return 0;
        }
        return 1;
    }
    return (mipu_lv_select_grade(st, NULL, NULL) != NULL) ? 1 : 0;
}

static inline void mipu_stage0_swap_in(
    uint64_t *regs, volatile z52_isp_mipu_ram_t *st, uint64_t recipe_va, int is_still, int uses_lv_meta) {
    /* G1 concurrency fix: LV slot 12 and Still FE slot 13 both touch lv_meta+0x3D0 -> share ONE lock! */
    volatile uint32_t *lock_p = uses_lv_meta ? &st->lv_meta_s0_in_use   : &st->still_be_s0_in_use;
    volatile uint32_t *ok_p   = is_still     ? &st->still_s0_ok         : &st->lv_s0_ok;
    volatile uint8_t  *save_p = uses_lv_meta ? st->lv_s0_saved_recipe   : st->still_be_s0_saved_recipe;

    if (!mipu_ptr_valid(recipe_va, FW_PC_RECIPE_SIZE)) {
        *ok_p = 0u;
        st->native_pc_bypass_count++;
        return;
    }
    if (__atomic_exchange_n(lock_p, 1u, __ATOMIC_ACQUIRE) != 0u) {
        *ok_p = 0u;
        st->native_pc_bypass_count++;
        return;
    }
    volatile uint8_t *dst = (volatile uint8_t *)(uintptr_t)recipe_va;
    const uint8_t    *src = (const uint8_t *)(uintptr_t)st->native_pc_recipe_va;
    z52_mem_copy_vol(save_p, dst, FW_PC_RECIPE_SIZE);
    z52_mem_copy_to_vol(dst, src, FW_PC_RECIPE_SIZE);
    *(volatile uint64_t *)(uintptr_t)(recipe_va + FW_PC_RECIPE_CURVE_PTR_OFF) = st->native_pc_curve_va;
    *(volatile uint32_t *)(uintptr_t)(recipe_va + FW_PC_RECIPE_CURVE_GEN_OFF) =
        (st->native_pc_curve_va != 0ULL) ? st->native_pc_gen : 0u;
    regs[4] = recipe_va;
    regs[5] = uses_lv_meta ? 1ULL : 2ULL;
    *ok_p = 1u;
    if (is_still) {
        st->still_s0_inject_count++;
    } else {
        st->lv_s0_inject_count++;
    }
}

static inline void mipu_stage0_restore(uint64_t *regs) {
    if (regs[4] == 0ULL || regs[5] == 0ULL) {
        return;
    }
    int uses_lv_meta = (regs[5] == 1ULL) ? 1 : 0;
    volatile z52_isp_mipu_ram_t *st = z52_isp_mipu_ram();
    volatile uint8_t  *save_p = uses_lv_meta ? st->lv_s0_saved_recipe : st->still_be_s0_saved_recipe;
    volatile uint32_t *lock_p = uses_lv_meta ? &st->lv_meta_s0_in_use : &st->still_be_s0_in_use;
    z52_mem_copy_vol((volatile uint8_t *)(uintptr_t)regs[4], save_p, FW_PC_RECIPE_SIZE);
    __atomic_store_n(lock_p, 0u, __ATOMIC_RELEASE);
    regs[4] = 0ULL;
    regs[5] = 0ULL;
}

void z52_isp_pc_lv_stage0_before(uint64_t *regs) {
    regs[4] = 0ULL;
    regs[5] = 0ULL;
    volatile z52_isp_mipu_ram_t *st = z52_isp_mipu_ram();
    z52_isp_mipu_init_if_needed(st);
    if (st->base_profile != Z52_MIPU_BASE_NEUTRAL) {
        st->lv_s0_ok = 0u;
        return;
    }
    if (!mipu_native_pc_env_ok(st, 0)) {
        st->lv_s0_ok = 0u;
        return;
    }
    if (!mipu_native_pc_ready(st)) {
        st->lv_s0_ok = 0u;
        st->native_pc_bypass_count++;
        return;
    }
    if (!mipu_ptr_valid(regs[0], 8ULL)) {
        st->lv_s0_ok = 0u;
        st->native_pc_bypass_count++;
        return;
    }
    uint64_t lv_obj = *(volatile const uint64_t *)(uintptr_t)regs[0];
    if (!mipu_ptr_valid(lv_obj, FW_PC_LV_OBJ_META_OFF + 8ULL)) {
        st->lv_s0_ok = 0u;
        st->native_pc_bypass_count++;
        return;
    }
    uint64_t lv_meta = *(volatile const uint64_t *)(uintptr_t)(lv_obj + FW_PC_LV_OBJ_META_OFF);
    if (!mipu_ptr_valid(lv_meta, FW_PC_LV_META_RECIPE_OFF + FW_PC_RECIPE_SIZE)) {
        st->lv_s0_ok = 0u;
        st->native_pc_bypass_count++;
        return;
    }
    mipu_stage0_swap_in(regs, st, lv_meta + FW_PC_LV_META_RECIPE_OFF, 0, 1);
}

void z52_isp_pc_lv_stage0_after(uint64_t *regs) {
    mipu_stage0_restore(regs);
}

void z52_isp_pc_still_stage0_before(uint64_t *regs) {
    regs[4] = 0ULL;
    regs[5] = 0ULL;
    volatile z52_isp_mipu_ram_t *st = z52_isp_mipu_ram();
    z52_isp_mipu_init_if_needed(st);
    /* Slot 13 Still S0 entry: unconditionally revoke temporary LV preview atomically! */
    z52_isp_mipu_abort_preview_for_still(st);
    if (st->base_profile != Z52_MIPU_BASE_NEUTRAL) {
        st->still_s0_ok = 0u;
        return;
    }
    if (!mipu_native_pc_env_ok(st, 1)) {
        st->still_s0_ok = 0u;
        return;
    }
    if (!mipu_native_pc_ready(st)) {
        st->still_s0_ok = 0u;
        st->native_pc_bypass_count++;
        return;
    }
    if (!mipu_ptr_valid(regs[0], FW_PC_STILL_FE_X0_LV_OBJ_OFF + 8ULL)) {
        st->still_s0_ok = 0u;
        st->native_pc_bypass_count++;
        return;
    }
    uint64_t still_r = *(volatile const uint64_t *)(uintptr_t)regs[0];
    uint64_t recipe_va = 0ULL;
    int uses_lv_meta = 0;
    if (still_r != 0ULL) {
        /* Still Backend: R -> M = [R + 0x710], bypass HEIF (M + 0x2FC != 0), recipe @ M + 0x300 */
        if (!mipu_ptr_valid(still_r, FW_MIPU_STILL_R_META_OFF + 8ULL)) {
            st->still_s0_ok = 0u;
            st->native_pc_bypass_count++;
            return;
        }
        uint64_t meta_m = *(volatile const uint64_t *)(uintptr_t)(still_r + FW_MIPU_STILL_R_META_OFF);
        if (!mipu_ptr_valid(meta_m, FW_PC_STILL_M_RECIPE_OFF + FW_PC_RECIPE_SIZE)) {
            st->still_s0_ok = 0u;
            st->native_pc_bypass_count++;
            return;
        }
        uint32_t heif = *(volatile const uint32_t *)(uintptr_t)(meta_m + FW_MIPU_STILL_M_HEIF_OFF);
        if (heif != 0u) {
            st->still_s0_ok = 0u;
            st->native_pc_bypass_count++;
            return;
        }
        recipe_va = meta_m + FW_PC_STILL_M_RECIPE_OFF;
        uses_lv_meta = 0;
    } else {
        /* Still Frontend: [x0]==0 -> lv_obj = [x0 + 0x38] -> lv_meta = [lv_obj + 0xA58] -> +0x3D0 */
        uint64_t lv_obj = *(volatile const uint64_t *)(uintptr_t)(regs[0] + FW_PC_STILL_FE_X0_LV_OBJ_OFF);
        if (!mipu_ptr_valid(lv_obj, FW_PC_LV_OBJ_META_OFF + 8ULL)) {
            st->still_s0_ok = 0u;
            st->native_pc_bypass_count++;
            return;
        }
        uint64_t lv_meta = *(volatile const uint64_t *)(uintptr_t)(lv_obj + FW_PC_LV_OBJ_META_OFF);
        if (!mipu_ptr_valid(lv_meta, FW_PC_LV_META_RECIPE_OFF + FW_PC_RECIPE_SIZE)) {
            st->still_s0_ok = 0u;
            st->native_pc_bypass_count++;
            return;
        }
        recipe_va = lv_meta + FW_PC_LV_META_RECIPE_OFF;
        uses_lv_meta = 1;
    }
    mipu_stage0_swap_in(regs, st, recipe_va, 1, uses_lv_meta);
}

void z52_isp_pc_still_stage0_after(uint64_t *regs) {
    mipu_stage0_restore(regs);
}

/* Stage-2 257-point custom curve pointer & cache-invalidation gate injection.
 * Uses trampoline-preserved regs[4..5] for (curve_ptr_va, orig_curve_ptr) and
 * regs[2..3] for (gate_va, orig_gate). */
int z52_isp_mipu_native_curve_s2_before(
    uint64_t *regs, int is_still, uint32_t path_bit, int force_bypass) {
    regs[2] = 0ULL;
    regs[3] = 0ULL;
    volatile z52_isp_mipu_ram_t *st = z52_isp_mipu_ram();
    volatile uint32_t *last_gen_p = is_still ? &st->still_npc_last_gen : &st->lv_npc_last_gen;
    uint32_t gate_off = is_still ? FW_MIPU_STILL_S2_IN_GATE_OFF : FW_MIPU_LV_S2_IN_GATE_OFF;

    int want_native = (!force_bypass) &&
                      (st->base_profile == Z52_MIPU_BASE_NEUTRAL) &&
                      mipu_native_pc_ready(st) &&
                      mipu_native_pc_env_ok(st, is_still) &&
                      ((!is_still) || ((st->still_enable & path_bit) != 0u)) &&
                      ((is_still ? st->still_s0_ok : st->lv_s0_ok) != 0u);

    if (!want_native) {
        /* Transitioning OFF from native PC: force Stage-2 gate=1 once so stock 0x410F584C
         * reloads the user's original 257-pt curve / tone curve into MIPU SRAM. */
        if (*last_gen_p != 0u && mipu_ptr_valid(regs[0], (uint64_t)gate_off + 1ULL)) {
            uint64_t gate_va = regs[0] + (uint64_t)gate_off;
            regs[2] = gate_va;
            regs[3] = (uint64_t)(*(volatile const uint8_t *)(uintptr_t)gate_va);
            *(volatile uint8_t *)(uintptr_t)gate_va = 1u;
            *last_gen_p = 0u;
        }
        return 0;
    }

    uint64_t curve_ptr_va = 0ULL;
    if (!is_still) {
        if (mipu_ptr_valid(regs[0], FW_MIPU_LV_S2_IN_META_PTR_OFF + 8ULL)) {
            uint64_t lv_meta = *(volatile const uint64_t *)(uintptr_t)(regs[0] + FW_MIPU_LV_S2_IN_META_PTR_OFF);
            if (mipu_ptr_valid(lv_meta, FW_PC_LV_META_CURVE_PTR_OFF + 8ULL)) {
                curve_ptr_va = lv_meta + FW_PC_LV_META_CURVE_PTR_OFF;
            }
        }
    } else {
        if (mipu_ptr_valid(regs[0], FW_PC_STILL_S2_X0_LV_OBJ_OFF + 8ULL)) {
            uint64_t still_r = *(volatile const uint64_t *)(uintptr_t)regs[0];
            if (still_r != 0ULL) {
                if (mipu_ptr_valid(still_r, FW_MIPU_STILL_R_META_OFF + 8ULL)) {
                    uint64_t meta_m = *(volatile const uint64_t *)(uintptr_t)(still_r + FW_MIPU_STILL_R_META_OFF);
                    if (mipu_ptr_valid(meta_m, FW_PC_STILL_M_CURVE_PTR_OFF + 8ULL)) {
                        curve_ptr_va = meta_m + FW_PC_STILL_M_CURVE_PTR_OFF;
                    }
                }
            } else {
                uint64_t lv_obj = *(volatile const uint64_t *)(uintptr_t)(regs[0] + FW_PC_STILL_S2_X0_LV_OBJ_OFF);
                if (mipu_ptr_valid(lv_obj, FW_PC_LV_OBJ_META_OFF + 8ULL)) {
                    uint64_t lv_meta = *(volatile const uint64_t *)(uintptr_t)(lv_obj + FW_PC_LV_OBJ_META_OFF);
                    if (mipu_ptr_valid(lv_meta, FW_PC_LV_META_CURVE_PTR_OFF + 8ULL)) {
                        curve_ptr_va = lv_meta + FW_PC_LV_META_CURVE_PTR_OFF;
                    }
                }
            }
        }
    }

    if (curve_ptr_va == 0ULL) {
        st->native_pc_bypass_count++;
        return 0;
    }

    uint64_t orig_ptr = *(volatile const uint64_t *)(uintptr_t)curve_ptr_va;
    regs[4] = curve_ptr_va;
    regs[5] = orig_ptr;
    *(volatile uint64_t *)(uintptr_t)curve_ptr_va = st->native_pc_curve_va;
    st->s2_curve_inject_count++;

    uint32_t cur_npc_gen = st->native_pc_gen;
    if (*last_gen_p != cur_npc_gen && mipu_ptr_valid(regs[0], (uint64_t)gate_off + 1ULL)) {
        uint64_t gate_va = regs[0] + (uint64_t)gate_off;
        regs[2] = gate_va;
        regs[3] = (uint64_t)(*(volatile const uint8_t *)(uintptr_t)gate_va);
        *(volatile uint8_t *)(uintptr_t)gate_va = 1u;
        *last_gen_p = cur_npc_gen;
    }
    return 1;
}

void z52_isp_mipu_native_curve_s2_after(uint64_t *regs) {
    if (regs[2] != 0ULL) {
        *(volatile uint8_t *)(uintptr_t)regs[2] = (uint8_t)regs[3];
        regs[2] = 0ULL;
    }
    if (regs[4] != 0ULL) {
        *(volatile uint64_t *)(uintptr_t)regs[4] = regs[5];
        regs[4] = 0ULL;
    }
}

/* ---- LiveView-ONLY HookSpec Callbacks ----
 * All 4 stock callees take only (x0, x1); z52patch/hooks.py preserves regs[2..7]
 * across the original call, so before() stashes output struct pointers in regs[6..7]
 * and native Stage-2 curve/gate restore info in regs[2..5] on the trampoline's stack
 * frame (100% reentrant, zero shared scratch). */

void z52_isp_mipu_s1_single_before(uint64_t *regs) {
    regs[6] = 0ULL;
    regs[7] = 0ULL;
    if (mipu_ptr_valid(regs[1], 16ULL)) {
        regs[6] = *(volatile const uint64_t *)(uintptr_t)(regs[1] + 8ULL);
    }
}

void z52_isp_mipu_s1_single_after(uint64_t *regs) {
    if (regs[6] != 0ULL) {
        mipu_apply_s1_pipe(regs[6], FW_MIPU_S1_PRIMARY_COL_OFF);
    }
}

void z52_isp_mipu_s1_dual_before(uint64_t *regs) {
    regs[6] = 0ULL;
    regs[7] = 0ULL;
    if (mipu_ptr_valid(regs[1], 24ULL)) {
        regs[6] = *(volatile const uint64_t *)(uintptr_t)(regs[1] + 8ULL);
        regs[7] = *(volatile const uint64_t *)(uintptr_t)(regs[1] + 16ULL);
    }
}

void z52_isp_mipu_s1_dual_after(uint64_t *regs) {
    if (regs[6] != 0ULL) {
        mipu_apply_s1_pipe(regs[6], FW_MIPU_S1_PRIMARY_COL_OFF);
    }
    if (regs[7] != 0ULL) {
        mipu_apply_s1_pipe(regs[7], FW_MIPU_S1_SECOND_COL_OFF);
    }
}

void z52_isp_mipu_s2_single_before(uint64_t *regs) {
    regs[4] = 0ULL;
    regs[5] = 0ULL;
    regs[6] = 0ULL;
    regs[7] = 0ULL;
    if (mipu_ptr_valid(regs[1], 8ULL)) {
        regs[6] = *(volatile const uint64_t *)(uintptr_t)regs[1];
    }
    z52_isp_mipu_native_curve_s2_before(regs, 0, 0u, 0);
}

void z52_isp_mipu_s2_single_after(uint64_t *regs) {
    z52_isp_mipu_native_curve_s2_after(regs);
    if (regs[6] != 0ULL) {
        mipu_apply_s2_pipe(
            0u, regs[6],
            FW_MIPU_S2_PRIMARY_COL_OFF, FW_MIPU_S2_PRIMARY_FLG_OFF,
            FW_MIPU_S2_PRIMARY_MIN_BYTES);
    }
}

void z52_isp_mipu_s2_dual_before(uint64_t *regs) {
    regs[4] = 0ULL;
    regs[5] = 0ULL;
    regs[6] = 0ULL;
    regs[7] = 0ULL;
    if (mipu_ptr_valid(regs[1], 16ULL)) {
        regs[6] = *(volatile const uint64_t *)(uintptr_t)regs[1];
        regs[7] = *(volatile const uint64_t *)(uintptr_t)(regs[1] + 8ULL);
    }
    z52_isp_mipu_native_curve_s2_before(regs, 0, 0u, 0);
}

void z52_isp_mipu_s2_dual_after(uint64_t *regs) {
    z52_isp_mipu_native_curve_s2_after(regs);
    if (regs[6] != 0ULL) {
        mipu_apply_s2_pipe(
            0u, regs[6],
            FW_MIPU_S2_PRIMARY_COL_OFF, FW_MIPU_S2_PRIMARY_FLG_OFF,
            FW_MIPU_S2_PRIMARY_MIN_BYTES);
    }
    if (regs[7] != 0ULL) {
        mipu_apply_s2_pipe(
            1u, regs[7],
            FW_MIPU_S2_SECOND_COL_OFF, FW_MIPU_S2_SECOND_FLG_OFF,
            FW_MIPU_S2_SECOND_MIN_BYTES);
    }
}

