#include "pcnnp_af.h"

/*
 * Engine A: CEVA-XM6 AI post-processing threshold tables (.data.external and
 * .data.external.clone sync, warm-wakeup self-claim & Slot 79 ELF reload hooks).
 */

#define F32_0_20 0x3E4CCCCDu
#define F32_0_30 0x3E99999Au
#define F32_0_35 0x3EB33333u
#define F32_0_38 0x3EC28F5Cu
#define F32_0_50 0x3F000000u
#define F32_0_58 0x3F147AE1u
#define F32_0_65 0x3F266666u
#define F32_0_80 0x3F4CCCCDu
#define F32_0_85 0x3F59999Au

_Static_assert(
    FW_XM6_ANIMAL_THRESH_VA - FW_XM6_ANIMAL_EFF_TH_VA +
        FW_XM6_ANIMAL_THRESH_CNT * 4u == FW_XM6_ANIMAL_TBL_BYTES,
    "Animal table span mismatch");
_Static_assert(
    FW_XM6_VEHICLE_THRESH_VA - FW_XM6_VEHICLE_EFF_TH_VA +
        FW_XM6_VEHICLE_THRESH_CNT * 4u == FW_XM6_VEHICLE_TBL_BYTES,
    "Vehicle table span mismatch");
_Static_assert(
    FW_XM6_ANIMAL_REF_TH_VA - FW_XM6_ANIMAL_EFF_TH_VA ==
        FW_XM6_ANIMAL_EFF_TH_CNT * 2u,
    "Animal reference table offset mismatch");
_Static_assert(
    FW_XM6_VEHICLE_REF_TH_VA - FW_XM6_VEHICLE_EFF_TH_VA ==
        FW_XM6_VEHICLE_EFF_TH_CNT * 2u,
    "Vehicle reference table offset mismatch");

static const int16_t k_animal_eff_stock[FW_XM6_ANIMAL_EFF_TH_CNT] = {
    941, 941, 801, 801, 801, 801, 941, 941, 801, 801
};
static const int16_t k_animal_eff_high[FW_XM6_ANIMAL_EFF_TH_CNT] = {
    820, 820, 680, 680, 680, 680, 820, 820, 680, 680
};
static const int16_t k_animal_eff_strict[FW_XM6_ANIMAL_EFF_TH_CNT] = {
    965, 965, 860, 860, 860, 860, 965, 965, 860, 860
};

static const uint32_t k_stock_th[3]  = { F32_0_30, F32_0_50, F32_0_80 };
static const uint32_t k_high_th[3]   = { F32_0_20, F32_0_35, F32_0_65 };
static const uint32_t k_strict_th[3] = { F32_0_38, F32_0_58, F32_0_85 };

typedef struct xm6_profile {
    const int16_t *animal;
    const uint32_t *thresholds;
    uint16_t vehicle;
    uint16_t reference;
} xm6_profile_t;

static const xm6_profile_t k_profiles[] = {
    { k_animal_eff_stock,  k_stock_th,  981u, 300u },
    { k_animal_eff_high,   k_high_th,   850u, 220u },
    { k_animal_eff_strict, k_strict_th, 995u, 360u },
};

static uint64_t xm6_va_to_dram(uint32_t xm6_va, uint32_t span_bytes) {
    const uintptr_t entry = (uintptr_t)(
        FW_XM6_MMU_TBL_VA + (uint64_t)FW_XM6_MMU_SLOT_EXT * FW_XM6_MMU_ENTRY_STRIDE);
    const uint32_t base_xm6 = z52_mmio_rd32(entry + 4u);
    const uint64_t dram_base = z52_mmio_rd64(entry + 8u);
    const uint16_t size_mb = z52_mmio_rd16(entry + 0x10u);

    if (size_mb == 0u || span_bytes == 0u || xm6_va < base_xm6) return 0ULL;

    const uint64_t size_bytes = ((uint64_t)size_mb) << 20ULL;
    const uint64_t delta = (uint64_t)xm6_va - base_xm6;
    uint64_t delta_end, dram_va, dram_end;

    if (delta >= size_bytes ||
        !z52_pcnnp_add64(delta, span_bytes, &delta_end) || delta_end > size_bytes ||
        !z52_pcnnp_add64(dram_base, delta, &dram_va) ||
        !z52_pcnnp_add64(dram_va, span_bytes, &dram_end) ||
        dram_va < FW_XM6_DRAM_WIN_LO || dram_end > FW_XM6_DRAM_WIN_HI ||
        dram_end < dram_va || (dram_va & 3ULL) != 0ULL ||
        dram_end > UINT64_MAX - 63ULL) {
        return 0ULL;
    }
    return dram_va;
}

static int xm6_matches(uint64_t a, uint64_t v, const xm6_profile_t *prior) {
    for (uint32_t i = 0u; i < FW_XM6_ANIMAL_EFF_TH_CNT; ++i) {
        if (z52_mmio_rd16((uintptr_t)(a + 2u * i)) != (uint16_t)prior->animal[i] ||
            z52_mmio_rd16((uintptr_t)(a + 2u * (FW_XM6_ANIMAL_EFF_TH_CNT + i))) != prior->reference)
            return 0;
    }
    for (uint32_t i = 0u; i < FW_XM6_VEHICLE_EFF_TH_CNT; ++i) {
        if (z52_mmio_rd16((uintptr_t)(v + 2u * i)) != prior->vehicle ||
            z52_mmio_rd16((uintptr_t)(v + 2u * (FW_XM6_VEHICLE_EFF_TH_CNT + i))) != prior->reference)
            return 0;
    }
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (z52_mmio_rd32((uintptr_t)(a + (FW_XM6_ANIMAL_THRESH_VA - FW_XM6_ANIMAL_EFF_TH_VA) + 4u * i))
                != prior->thresholds[i] ||
            z52_mmio_rd32((uintptr_t)(v + (FW_XM6_VEHICLE_THRESH_VA - FW_XM6_VEHICLE_EFF_TH_VA) + 4u * i))
                != prior->thresholds[i])
            return 0;
    }
    return 1;
}

static int xm6_is_zero(uint64_t a, uint64_t v) {
    uint32_t acc = 0u;
    for (uint32_t i = 0u; i < FW_XM6_ANIMAL_TBL_BYTES; i += 4u) {
        acc |= z52_mmio_rd32((uintptr_t)(a + i));
    }
    for (uint32_t i = 0u; i < FW_XM6_VEHICLE_TBL_BYTES; i += 4u) {
        acc |= z52_mmio_rd32((uintptr_t)(v + i));
    }
    return acc == 0u;
}

static void xm6_sync_pair(uint64_t a, uint64_t v) {
    z52_mem_wmb();
    z52_mem_dcache_clean_inv((const void *)(uintptr_t)a, FW_XM6_ANIMAL_TBL_BYTES);
    z52_mem_dcache_clean_inv((const void *)(uintptr_t)v, FW_XM6_VEHICLE_TBL_BYTES);
}

static void xm6_write_pair(uint64_t a_eff, uint64_t v_eff, const xm6_profile_t *next) {
    const uint64_t a_ref = a_eff + (FW_XM6_ANIMAL_REF_TH_VA - FW_XM6_ANIMAL_EFF_TH_VA);
    const uint64_t a_th  = a_eff + (FW_XM6_ANIMAL_THRESH_VA - FW_XM6_ANIMAL_EFF_TH_VA);
    const uint64_t v_ref = v_eff + (FW_XM6_VEHICLE_REF_TH_VA - FW_XM6_VEHICLE_EFF_TH_VA);
    const uint64_t v_th  = v_eff + (FW_XM6_VEHICLE_THRESH_VA - FW_XM6_VEHICLE_EFF_TH_VA);

    for (uint32_t i = 0u; i < FW_XM6_ANIMAL_EFF_TH_CNT; ++i) {
        z52_mmio_wr16((uintptr_t)(a_eff + 2u * i), (uint16_t)next->animal[i]);
        z52_mmio_wr16((uintptr_t)(a_ref + 2u * i), next->reference);
    }
    for (uint32_t i = 0u; i < FW_XM6_VEHICLE_EFF_TH_CNT; ++i) {
        z52_mmio_wr16((uintptr_t)(v_eff + 2u * i), next->vehicle);
        z52_mmio_wr16((uintptr_t)(v_ref + 2u * i), next->reference);
    }
    for (uint32_t i = 0u; i < 3u; ++i) {
        z52_mmio_wr32((uintptr_t)(a_th + 4u * i), next->thresholds[i]);
        z52_mmio_wr32((uintptr_t)(v_th + 4u * i), next->thresholds[i]);
    }

    xm6_sync_pair(a_eff, v_eff);
}

static int xm6_find_known_profile(
    uint64_t a_eff, uint64_t v_eff, uint64_t a_cln, uint64_t v_cln, int clone_active) {
    for (uint32_t p = 0u; p <= Z52_PCNNP_MODE_STRICT; ++p) {
        if (xm6_matches(a_eff, v_eff, &k_profiles[p]) &&
            (!clone_active || xm6_matches(a_cln, v_cln, &k_profiles[p]))) {
            return (int)p;
        }
    }
    return -1;
}

static uint32_t pcnnp_apply_xm6_locked(volatile z52_pcnnp_af_state_t *st, uint32_t mode) {
    if (__atomic_load_n(&st->xm6_inflight, __ATOMIC_ACQUIRE)) return 0u;
    if (__atomic_exchange_n(&st->xm6_reload_pending, 0u, __ATOMIC_ACQ_REL)) {
        if (__atomic_load_n(&st->xm6_inflight, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&st->xm6_reload_pending, 1u, __ATOMIC_RELEASE);
            return 0u;
        }
        st->xm6_elf_loaded = 1u;
        st->xm6_backup_ready = 0u;
        st->xm6_foreign = 0u;
        st->xm6_animal_eff_va = 0u;
        st->xm6_vehicle_eff_va = 0u;
        st->applied_mode = Z52_PCNNP_MODE_STOCK;
    }

    const uint32_t effective = z52_pcnnp_effective_xm6_mode(mode);
    const uint32_t prior = st->applied_mode;
    if (st->xm6_foreign || prior > Z52_PCNNP_MODE_STRICT) return 0u;
    if (st->xm6_backup_ready && prior == effective) return 1u;

    const uint64_t a_eff = xm6_va_to_dram(FW_XM6_ANIMAL_EFF_TH_VA, FW_XM6_ANIMAL_TBL_BYTES);
    const uint64_t v_eff = xm6_va_to_dram(FW_XM6_VEHICLE_EFF_TH_VA, FW_XM6_VEHICLE_TBL_BYTES);
    const uint64_t a_cln = xm6_va_to_dram(FW_XM6_ANIMAL_EFF_TH_VA + FW_XM6_CLONE_DELTA, FW_XM6_ANIMAL_TBL_BYTES);
    const uint64_t v_cln = xm6_va_to_dram(FW_XM6_VEHICLE_EFF_TH_VA + FW_XM6_CLONE_DELTA, FW_XM6_VEHICLE_TBL_BYTES);
    if ((!a_eff || !v_eff || !a_cln || !v_cln) && !st->xm6_backup_ready) return 0u;

    if (!a_eff || !v_eff || !a_cln || !v_cln ||
        (st->xm6_backup_ready &&
         (a_eff != st->xm6_animal_eff_va || v_eff != st->xm6_vehicle_eff_va))) {
        st->xm6_foreign = 1u;
        return 0u;
    }
    xm6_sync_pair(a_eff, v_eff);
    xm6_sync_pair(a_cln, v_cln);
    const int clone_active = !xm6_is_zero(a_cln, v_cln);

    if (!st->xm6_backup_ready) {
        if (xm6_is_zero(a_eff, v_eff)) return 0u;
        const int found = xm6_find_known_profile(a_eff, v_eff, a_cln, v_cln, clone_active);
        if (found < 0) {
            st->xm6_foreign = 1u;
            return 0u;
        }
        st->xm6_animal_eff_va = a_eff;
        st->xm6_vehicle_eff_va = v_eff;
        st->xm6_elf_loaded = 1u;
        st->xm6_backup_ready = 1u;
        st->applied_mode = (uint32_t)found;
        if ((uint32_t)found == effective) return 1u;
    } else {
        if (!xm6_matches(a_eff, v_eff, &k_profiles[prior]) ||
            (clone_active && !xm6_matches(a_cln, v_cln, &k_profiles[prior]))) {
            st->xm6_foreign = 1u;
            return 0u;
        }
    }
    if (__atomic_load_n(&st->xm6_inflight, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&st->xm6_reload_pending, __ATOMIC_ACQUIRE)) return 0u;

    const xm6_profile_t *next = &k_profiles[effective];
    if (clone_active) {
        xm6_write_pair(a_cln, v_cln, next);
    }
    xm6_write_pair(a_eff, v_eff, next);

    st->xm6_animal_eff_va = a_eff;
    st->xm6_vehicle_eff_va = v_eff;
    st->xm6_elf_loaded = 1u;
    st->xm6_backup_ready = 1u;
    st->applied_mode = effective;
    st->xm6_patch_count++;
    return 1u;
}

uint32_t z52_pcnnp_apply_xm6_tables(volatile z52_pcnnp_af_state_t *st, uint32_t mode) {
    if (!st || mode > Z52_PCNNP_MODE_SD_STOCK) return 0u;
    if (__atomic_exchange_n(&st->xm6_busy, 1u, __ATOMIC_ACQUIRE) != 0u) return 0u;
    const uint32_t result = pcnnp_apply_xm6_locked(st, mode);
    __atomic_store_n(&st->xm6_busy, 0u, __ATOMIC_RELEASE);
    return result;
}

void z52_pcnnp_xm6_elf_before(uint64_t *regs) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_init_if_needed(st);
    __atomic_add_fetch(&st->xm6_inflight, 1u, __ATOMIC_ACQ_REL);
    if (regs && regs[0] == FW_XM6_ELF_AI_ROM_VA)
        __atomic_store_n(&st->xm6_reload_pending, 1u, __ATOMIC_RELEASE);
}

void z52_pcnnp_xm6_elf_after(uint64_t *regs) {
    (void)regs;
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    if (st->magic != Z52_PCNNP_MAGIC || st->version != Z52_PCNNP_VERSION) return;
    uint32_t n = __atomic_load_n(&st->xm6_inflight, __ATOMIC_ACQUIRE);
    do {
        if (!n) return;
    } while (!__atomic_compare_exchange_n(&st->xm6_inflight, &n, n - 1u,
                                          0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    if (n == 1u && __atomic_load_n(&st->xm6_reload_pending, __ATOMIC_ACQUIRE))
        (void)z52_pcnnp_apply_xm6_tables(st, z52_pcnnp_selected_mode(st));
}
