#include "pcnnp_af.h"
#include "z52_i18n.h"
#include "z52_ui_kit.h"

#define F32_0_20 0x3E4CCCCDu
#define F32_0_30 0x3E99999Au
#define F32_0_35 0x3EB33333u
#define F32_0_38 0x3EC28F5Cu
#define F32_0_50 0x3F000000u
#define F32_0_58 0x3F147AE1u
#define F32_0_65 0x3F266666u
#define F32_0_80 0x3F4CCCCDu
#define F32_0_85 0x3F59999Au

#define PCNNP_CACHE_LINE   64u
#define PCNNP_SOURCE_SD    0u
#define PCNNP_SOURCE_QSD2  1u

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

static inline uint32_t pcnnp_add64(uint64_t a, uint64_t b, uint64_t *out) {
    if (b > UINT64_MAX - a) return 0u;
    *out = a + b;
    return 1u;
}

typedef uint64_t __attribute__((may_alias)) pcnnp_bulk64_t;

static uint32_t pcnnp_nc_equal(
    const volatile uint8_t *nc, const uint8_t *ref, uint32_t len) {
    uint32_t i = 0u;
    if ((((uintptr_t)nc | (uintptr_t)ref) & 7u) == 0u) {
        for (; i + 8u <= len; i += 8u) {
            if (*(const volatile pcnnp_bulk64_t *)(nc + i) !=
                *(const pcnnp_bulk64_t *)(ref + i)) {
                return 0u;
            }
        }
    }
    for (; i < len; ++i) {
        if (nc[i] != ref[i]) return 0u;
    }
    return 1u;
}

/* -------------------------------------------------------------------------
 * Feature state and persisted mode.
 * ------------------------------------------------------------------------- */

static uint32_t pcnnp_effective_xm6_mode(uint32_t mode) {
    return (mode == Z52_PCNNP_MODE_HIGH_SENS || mode == Z52_PCNNP_MODE_STRICT)
        ? mode : Z52_PCNNP_MODE_STOCK;
}

static void pcnnp_clear_slot_meta(z52_pcnnp_ram_t *ram, uint32_t slot) {
    if (!ram || slot >= FW_PCNNP_SLOT_COUNT) return;
    __atomic_store_n(&ram->slot_vol[slot], 0ULL, __ATOMIC_RELEASE);
    z52_mem_zero(ram->slot_name[slot], sizeof(ram->slot_name[slot]));
}

static void pcnnp_publish_slot_meta(
    z52_pcnnp_ram_t *ram, uint32_t slot, char drive, uint32_t mount_gen, const char *disp_name) {
    if (!ram || slot >= FW_PCNNP_SLOT_COUNT) return;
    if (disp_name && disp_name[0] != '\0') {
        z52_ui_format_name(disp_name, ram->slot_name[slot], Z52_PCNNP_SLOT_NAME_CAP, 20u, 1);
    }
    __atomic_store_n(&ram->slot_vol[slot], z52_pcnnp_pack_vol(drive, mount_gen), __ATOMIC_RELEASE);
}

static uint32_t pcnnp_popcount_slots(uint32_t mask) {
    uint32_t n = 0u;
    mask &= Z52_PCNNP_ALL_SLOTS_MASK;
    for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
        if ((mask & (1u << s)) != 0u) n++;
    }
    return n;
}

static void pcnnp_fmt_slot_prefix(char *buf, uint32_t cap, uint32_t slot) {
    if (!buf || cap < 4u) return;
    buf[0] = 'S';
    buf[1] = (char)('0' + (slot / 10u));
    buf[2] = (char)('0' + (slot % 10u));
    buf[3] = '\0';
}

static void pcnnp_init_if_needed(volatile z52_pcnnp_af_state_t *st) {
    if (__atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) == Z52_PCNNP_MAGIC &&
        st->version == Z52_PCNNP_VERSION) {
        return;
    }
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_mem_zero_vol(st, sizeof(*st));
    z52_mem_zero(ram->selected_rel_path, sizeof(ram->selected_rel_path));
    z52_mem_zero(ram->selected_short_rel, sizeof(ram->selected_short_rel));
    z52_mem_zero(ram->selected_name, sizeof(ram->selected_name));
    z52_mem_zero(ram->slot_vol, sizeof(ram->slot_vol));
    z52_mem_zero(ram->slot_name, sizeof(ram->slot_name));
    ram->rollback_slot_mask = 0u;
    z52_mem_zero(ram->short_label_buf, sizeof(ram->short_label_buf));
    st->version = Z52_PCNNP_VERSION;
    st->mode = Z52_PCNNP_MODE_STOCK;
    st->applied_mode = Z52_PCNNP_MODE_STOCK;
    st->ipu.last_fail_offset = UINT32_MAX;
    __atomic_store_n(&st->magic, Z52_PCNNP_MAGIC, __ATOMIC_RELEASE);
}

static void pcnnp_sync_from_persist(volatile z52_pcnnp_af_state_t *st) {
    if (__atomic_load_n(&st->persist_loaded, __ATOMIC_ACQUIRE) != 0u) return;
    uint32_t mode = Z52_PCNNP_MODE_STOCK;
    if (z52_setting_read_pcnnp_af_mode(&mode) == Z52_SETTING_STATUS_VALID) {
        if (mode > Z52_PCNNP_MODE_SD_STOCK) mode = Z52_PCNNP_MODE_STOCK;
        st->mode = mode;
        __atomic_store_n(&st->persist_loaded, 1u, __ATOMIC_RELEASE);
        if (mode != Z52_PCNNP_MODE_STOCK) z52_gate_arm_from_menu();
    }
}

static uint32_t pcnnp_selected_mode(volatile z52_pcnnp_af_state_t *st) {
    const uint32_t mode = st->mode;
    return (z52_feature_enabled(Z52_FEAT_PCNNP_AF) && mode <= Z52_PCNNP_MODE_SD_STOCK)
        ? mode : Z52_PCNNP_MODE_STOCK;
}

/* -------------------------------------------------------------------------
 * Engine A: CEVA-XM6 post-processing thresholds.
 * ------------------------------------------------------------------------- */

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
        !pcnnp_add64(delta, span_bytes, &delta_end) || delta_end > size_bytes ||
        !pcnnp_add64(dram_base, delta, &dram_va) ||
        !pcnnp_add64(dram_va, span_bytes, &dram_end) ||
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

    const uint32_t effective = pcnnp_effective_xm6_mode(mode);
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

/* -------------------------------------------------------------------------
 * Engine B: Pinned SD / QSD2 reader & ROM / NC NPU slot resolution.
 * ------------------------------------------------------------------------- */

static uint64_t pcnnp_rom_slot(uint32_t slot, uint32_t *cap) {
    if (slot >= FW_PCNNP_SLOT_COUNT) return 0ULL;
    const uintptr_t desc  = (uintptr_t)(FW_PCNNP_TABLE_VA + (uint64_t)slot * FW_PCNNP_TABLE_STRIDE);
    const uint64_t start  = z52_mmio_rd64(desc);
    const uint64_t end    = z52_mmio_rd64(desc + 8u);
    const uint32_t length = z52_mmio_rd32(desc + 16u);
    if (!fw_pcnnp_rom_matches(slot, start, end) ||
        (length != 0u && length != end - start)) return 0ULL;
    if (cap) *cap = (uint32_t)(end - start);
    return start;
}

/* Resolve the verified Normal-NC NPU DRAM base for a given ROM slot [0..9].
 * Strictly enforces the L2[0..11] Normal-NC window (never touches the WB alias). */
static uint64_t pcnnp_npu_slot_dst(uint32_t slot, uint32_t *out_cap, uint64_t *out_rom_va) {
    if (out_cap) *out_cap = 0u;
    if (out_rom_va) *out_rom_va = 0ULL;
#ifdef Z52_PCNNP_HOST_SIM
    return z52_pcnnp_host_npu_slot_dst(slot, out_cap, out_rom_va);
#else
    if (slot >= FW_PCNNP_SLOT_COUNT || !z52_pcnnp_ipu_boot_ready()) return 0ULL;

    const uint64_t npu_base = z52_mmio_rd64((uintptr_t)FW_PCNNP_NPU_BASE_PTR_VA);
    const uint64_t cfg_ptr  = z52_mmio_rd64((uintptr_t)FW_PCNNP_NPU_CFG_PTR_VA);
    if (npu_base == 0ULL || cfg_ptr == 0ULL || (cfg_ptr & 3ULL) != 0ULL ||
        cfg_ptr > UINT64_MAX - 0x90ULL ||
        z52_mem_to_pa((uintptr_t)cfg_ptr, 0x90u) == 0ULL) {
        return 0ULL;
    }

    const uint32_t sub_off = z52_mmio_rd32((uintptr_t)(cfg_ptr + FW_PCNNP_NPU_CFG_SUBOFF_OFF));
    uint64_t acc = 0ULL;
    uint64_t rom_va = 0ULL;
    uint32_t cap = 0u;
    for (uint32_t i = 0u; i <= slot; ++i) {
        uint32_t span = 0u;
        const uint64_t s = pcnnp_rom_slot(i, &span);
        if (!s || span < 0x90u) return 0ULL;
        if (i < slot) {
            if (!pcnnp_add64(acc, span, &acc)) return 0ULL;
        } else {
            rom_va = s;
            cap = span;
        }
    }

    uint64_t dst_va = 0ULL;
    uint64_t dst_end = 0ULL;
    if (!pcnnp_add64(npu_base, sub_off, &dst_va) ||
        !pcnnp_add64(dst_va, acc, &dst_va) ||
        !pcnnp_add64(dst_va, cap, &dst_end) ||
        (dst_va & 7ULL) != 0ULL ||
        dst_va < FW_PCNNP_NPU_NC_WIN_LO ||
        dst_end > FW_PCNNP_NPU_NC_WIN_HI ||
        dst_end <= dst_va) {
        return 0ULL;
    }
    if (out_cap) *out_cap = cap;
    if (out_rom_va) *out_rom_va = rom_va;
    return dst_va;
#endif
}

typedef struct pcnnp_source {
    char path[Z52_FILE_REF_FULL_MAX];
    uint32_t request;
    char drive;
    uint8_t is_probe;
    uint32_t kind;
    uint32_t generation;
    uint32_t size;
    uint64_t payload_va;
    uint32_t q_index;
    uint32_t q_generation;
    uint32_t offset;
    int32_t fd;
} pcnnp_source_t;

static uint32_t pcnnp_path_eq_ci(const volatile char *a, const char *b, uint32_t limit) {
    for (uint32_t i = 0u; i < limit; ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca == '/') ca = '\\';
        if (cb == '/') cb = '\\';
        ca = pcnnp_ascii_upper(ca);
        cb = pcnnp_ascii_upper(cb);
        if (ca != cb) return 0u;
        if (ca == '\0') return 1u;
    }
    return 0u;
}

static uint32_t pcnnp_qsd2_path_eq(const volatile char *vfs_rel, const char *target_rel) {
    uint32_t off = 0u;
    if (vfs_rel[0] != '\0' && vfs_rel[1] == ':') off = 2u;
    while (off < Z52_QEMU_VFS_PATH_MAX && (vfs_rel[off] == '\\' || vfs_rel[off] == '/')) {
        off++;
    }
    if (off >= Z52_QEMU_VFS_PATH_MAX) return 0u;
    return pcnnp_path_eq_ci(vfs_rel + off, target_rel, Z52_QEMU_VFS_PATH_MAX - off);
}

uint32_t z52_pcnnp_build_model_path(
    char *out, uint32_t cap, char drive, const char *rel_path) {
    if (!out || !rel_path || rel_path[0] == '\0' || cap < 15u) return 0u;
    const char drv = z52_browse_norm_drive(drive);
    if (drv == '\0') return 0u;

    char norm_rel[Z52_FILE_REF_PATH_MAX];
    if (!z52_path_validate_rel(rel_path, norm_rel, (uint32_t)sizeof(norm_rel)) ||
        norm_rel[0] == '\0') {
        return 0u;
    }
    char full_rel[Z52_FILE_REF_PATH_MAX];
    if (!z52_path_join_bounded(Z52_PCNNP_ROOT_DIR, norm_rel, full_rel, (uint32_t)sizeof(full_rel))) {
        return 0u;
    }
    uint32_t rlen = 0u;
    while (full_rel[rlen] != '\0') rlen++;
    if (rlen + 4u > cap) return 0u;
    out[0] = drv;
    out[1] = ':';
    out[2] = '\\';
    for (uint32_t i = 0u; i <= rlen; ++i) {
        out[3u + i] = full_rel[i];
    }
    return 1u;
}

static uint32_t scan_error(uint32_t request) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    if (z52_cam_is_recording()) return Z52_PCNNP_ERR_RECORDING;
    if (__atomic_load_n(&st->sd_request, __ATOMIC_ACQUIRE) != request ||
        z52_pcnnp_ram()->selected_rel_path[0] == '\0')
        return Z52_PCNNP_ERR_CANCELLED;
    return Z52_PCNNP_ERR_OK;
}

static uint32_t pcnnp_source_current(const pcnnp_source_t *source) {
    if (source->is_probe) {
        if (z52_cam_is_recording()) return 0u;
    } else if (scan_error(source->request)) {
        return 0u;
    }
    if ((source->generation & 1u) == 0u ||
        z52_fs_mount_gen(source->drive) != source->generation) return 0u;
    if (source->kind == PCNNP_SOURCE_SD) return 1u;

    if (source->payload_va == 0ULL || source->payload_va > UINT64_MAX - source->size ||
        !z52_mem_to_pa((uintptr_t)source->payload_va, source->size)) return 0u;

    volatile z52_qemu_vfs_t *vfs = z52_qemu_vfs();
    if (!vfs || vfs->magic != Z52_QEMU_VFS_MAGIC ||
        vfs->generation != source->q_generation ||
        source->q_index >= Z52_QEMU_VFS_MAX_FILES || source->q_index >= vfs->count) return 0u;

    volatile const z52_qemu_vfs_entry_t *e = &vfs->entries[source->q_index];
    return ((e->flags & Z52_QEMU_VFS_FLAG_VALID) != 0u &&
            (e->flags & Z52_QEMU_VFS_FLAG_DISABLED) == 0u &&
            e->payload_va == source->payload_va &&
            e->payload_size == source->size &&
            pcnnp_qsd2_path_eq(e->rel_path, source->path + 3u) != 0u) ? 1u : 0u;
}

static uint32_t pcnnp_pick_qsd2(pcnnp_source_t *source, const char *rel) {
    const uint32_t generation = z52_fs_mount_gen('Q');
    if ((generation & 1u) == 0u) return 0u;
    volatile z52_qemu_vfs_t *vfs = z52_qemu_vfs();
    if (!vfs || vfs->magic != Z52_QEMU_VFS_MAGIC) return 0u;

    const uint32_t q_gen = vfs->generation;
    const uint32_t count = pcnnp_min_u32(vfs->count, Z52_QEMU_VFS_MAX_FILES);
    for (uint32_t i = 0u; i < count; ++i) {
        volatile const z52_qemu_vfs_entry_t *e = &vfs->entries[i];
        if ((e->flags & Z52_QEMU_VFS_FLAG_VALID) == 0u ||
            (e->flags & Z52_QEMU_VFS_FLAG_DISABLED) != 0u ||
            !pcnnp_qsd2_path_eq(e->rel_path, rel)) continue;
        source->kind = PCNNP_SOURCE_QSD2;
        source->drive = 'Q';
        source->generation = generation;
        source->q_generation = q_gen;
        source->q_index = i;
        source->payload_va = e->payload_va;
        source->size = e->payload_size;
        return 1u;
    }
    return 0u;
}

static int pcnnp_select_file_source(
    pcnnp_source_t *source,
    const char *rel_path,
    const char *short_rel_path,
    uint32_t request,
    char drive,
    uint32_t gen,
    uint8_t is_probe) {
    z52_mem_zero(source, sizeof(*source));
    source->request = request;
    source->drive = drive;
    source->is_probe = is_probe;
    source->generation = gen;
    source->fd = -1;
    if (!z52_pcnnp_build_model_path(source->path, (uint32_t)sizeof(source->path), drive, rel_path)) {
        return -1;
    }
    if ((is_probe ? z52_cam_is_recording() : (scan_error(request) != 0u)) ||
        !(gen & 1u) || z52_fs_mount_gen(drive) != gen) return -1;
    if (drive == 'Q') {
        if (!pcnnp_pick_qsd2(source, source->path + 3u)) return 0;
        return (source->generation == gen && pcnnp_source_current(source)) ? 1 : -1;
    }
    int32_t rc = z52_fs_stat_size(source->path, &source->size);
    if (!pcnnp_source_current(source)) return -1;
    if (rc == Z52_FS_OK) return 1;
    if (rc == Z52_FS_ERR_STAT && short_rel_path && short_rel_path[0] != '\0' &&
        !pcnnp_path_eq_ci(short_rel_path, rel_path, Z52_PCNNP_REL_PATH_CAP)) {
        if (!z52_pcnnp_build_model_path(source->path, (uint32_t)sizeof(source->path), drive, short_rel_path)) {
            return -1;
        }
        if ((is_probe ? z52_cam_is_recording() : (scan_error(request) != 0u)) ||
            z52_fs_mount_gen(drive) != gen) return -1;
        rc = z52_fs_stat_size(source->path, &source->size);
        if (!pcnnp_source_current(source)) return -1;
        if (rc == Z52_FS_OK) return 1;
    }
    return (rc == Z52_FS_ERR_STAT) ? 0 : -1;
}

static uint32_t pcnnp_source_open(pcnnp_source_t *source) {
    source->fd = -1;
    source->offset = 0u;
    if (!pcnnp_source_current(source)) return Z52_PCNNP_ERR_IO_FAIL;
    if (source->kind != PCNNP_SOURCE_SD) return Z52_PCNNP_ERR_OK;

    source->fd = fw_fs_open(source->path, Z52_FS_OPEN_READ, Z52_FS_ATTR_NONE);
    if (source->fd < 0) return Z52_PCNNP_ERR_IO_FAIL;
    if (!pcnnp_source_current(source)) {
        (void)fw_fs_close(source->fd);
        source->fd = -1;
        return Z52_PCNNP_ERR_IO_FAIL;
    }
    return Z52_PCNNP_ERR_OK;
}

static uint32_t pcnnp_source_close(pcnnp_source_t *source) {
    uint32_t valid = pcnnp_source_current(source);
    if (source->fd >= 0) {
        if (fw_fs_close(source->fd) != 0) valid = 0u;
        source->fd = -1;
    }
    if (!pcnnp_source_current(source)) valid = 0u;
    return valid ? Z52_PCNNP_ERR_OK : Z52_PCNNP_ERR_IO_FAIL;
}

static uint32_t pcnnp_read_exact(
    pcnnp_source_t *source, uint8_t *dst, uint32_t dst_cap, uint32_t len) {
    if (!source || !dst || len == 0u ||
        dst_cap == 0u || dst_cap > Z52_PCNNP_STREAM_CHUNK_BYTES ||
        (((uintptr_t)dst & 63u) != 0u) || ((dst_cap & 63u) != 0u) ||
        len > dst_cap || source->offset > source->size ||
        len > source->size - source->offset || !pcnnp_source_current(source)) {
        return Z52_PCNNP_ERR_IO_FAIL;
    }

    if (source->kind == PCNNP_SOURCE_SD) {
        const uint32_t cache_len = (len + 63u) & ~63u;
        uint32_t got = 0u;
        if (source->fd < 0) return Z52_PCNNP_ERR_IO_FAIL;

        z52_mem_dcache_clean_inv(dst, cache_len);
        z52_mem_dsb_sy();
        const int32_t rc = fw_fs_read(source->fd, dst, len, &got);
        z52_mem_dsb_sy();
        z52_mem_dcache_clean_inv(dst, cache_len);
        z52_mem_dsb_sy();

        if (rc != 0 || got != len) return Z52_PCNNP_ERR_IO_FAIL;
    } else {
        const volatile uint8_t *src =
            (const volatile uint8_t *)(uintptr_t)(source->payload_va + source->offset);
        z52_mem_copy_from_vol(dst, src, len);
    }

    if (!pcnnp_source_current(source)) return Z52_PCNNP_ERR_IO_FAIL;
    source->offset += len;
    return Z52_PCNNP_ERR_OK;
}

static uint32_t pcnnp_check_eof(pcnnp_source_t *source, uint8_t *bounce) {
    if (source->offset != source->size || !pcnnp_source_current(source)) {
        return Z52_PCNNP_ERR_IO_FAIL;
    }
    if (source->kind == PCNNP_SOURCE_SD) {
        uint32_t got = 0u;
        if (source->fd < 0 || !bounce || ((uintptr_t)bounce & 63u) != 0u) {
            return Z52_PCNNP_ERR_IO_FAIL;
        }
        z52_mem_dcache_clean_inv(bounce, PCNNP_CACHE_LINE);
        z52_mem_dsb_sy();
        const int32_t rc = fw_fs_read(source->fd, bounce, 1u, &got);
        z52_mem_dsb_sy();
        z52_mem_dcache_clean_inv(bounce, PCNNP_CACHE_LINE);
        z52_mem_dsb_sy();

        uint32_t size = 0u;
        if (rc != 0 || got != 0u || !pcnnp_source_current(source) ||
            z52_fs_stat_size(source->path, &size) != Z52_FS_OK || size != source->size) {
            return Z52_PCNNP_ERR_IO_FAIL;
        }
    }
    return pcnnp_source_current(source) ? Z52_PCNNP_ERR_OK : Z52_PCNNP_ERR_IO_FAIL;
}

/* -------------------------------------------------------------------------
 * Phase-2 NPU NC DRAM write, 64-bit readback verification & ROM rollback.
 * ------------------------------------------------------------------------- */

static int pcnnp_nc_header_matches_rom(uint64_t nc_base, uint64_t rom_va, uint32_t hdr_end) {
    if (!nc_base || !rom_va || hdr_end < 0x90u || hdr_end > Z52_PCNNP_HEADER_BYTES) return 0;
    return pcnnp_nc_equal(
        (const volatile uint8_t *)(uintptr_t)nc_base,
        (const uint8_t *)(uintptr_t)rom_va,
        hdr_end) != 0u;
}

/* Write payload to Normal-NC DRAM using 64-bit volatile stores + DSB SY, then
 * verify every byte and CRC-32 directly from 64-bit NC DRAM readback. */
static int pcnnp_nc_transfer_and_verify(
    volatile z52_pcnnp_af_state_t *st,
    uint32_t slot,
    uint64_t nc_base,
    uint64_t rom_va,
    uint32_t hdr_end,
    const uint8_t *source,
    uint32_t payload_bytes,
    uint32_t expected_crc,
    int is_rollback,
    uint32_t *out_readback_crc) {
    volatile uint8_t *dst = (volatile uint8_t *)(uintptr_t)(nc_base + hdr_end);
    const uint64_t t0 = z52_mem_now_us();

    uint32_t i = 0u;
    if ((((uintptr_t)dst | (uintptr_t)source) & 7u) == 0u) {
        for (; i + 8u <= payload_bytes; i += 8u) {
            *(volatile pcnnp_bulk64_t *)(dst + i) = *(const pcnnp_bulk64_t *)(source + i);
        }
    }
    for (; i < payload_bytes; ++i) {
        dst[i] = source[i];
    }
    z52_mem_dsb_sy();

    const uint64_t t1 = z52_mem_now_us();
    const uint64_t dt = (t1 >= t0) ? (t1 - t0) : 0ULL;
    st->ipu.last_copy_us = (dt > UINT32_MAX) ? UINT32_MAX : (uint32_t)dt;

#ifdef Z52_PCNNP_HOST_SIM
    z52_pcnnp_host_after_nc_write(slot, (uint8_t *)(uintptr_t)dst, payload_bytes, is_rollback);
#else
    (void)slot;
    (void)is_rollback;
#endif

    /* Full 64-bit NC readback comparison + CRC32 over the exact bytes read back. */
    uint32_t crc = Z52_CRC32_INIT;
    uint32_t fail_off = UINT32_MAX;
    uint8_t word_bytes[8];

    i = 0u;
    if ((((uintptr_t)dst | (uintptr_t)source) & 7u) == 0u) {
        for (; i + 8u <= payload_bytes; i += 8u) {
            const uint64_t got = *(const volatile pcnnp_bulk64_t *)(dst + i);
            const uint64_t exp = *(const pcnnp_bulk64_t *)(source + i);
            if (got != exp && fail_off == UINT32_MAX) {
                uint64_t diff = got ^ exp;
                uint32_t b = 0u;
                while ((diff & 0xFFULL) == 0ULL) {
                    diff >>= 8u;
                    b++;
                }
                fail_off = i + b;
            }
            for (uint32_t b = 0u; b < 8u; ++b) {
                word_bytes[b] = (uint8_t)(got >> (b * 8u));
            }
            crc = z52_crc32_update(crc, word_bytes, 8u);
        }
    }
    for (; i < payload_bytes; ++i) {
        const uint8_t got = dst[i];
        if (got != source[i] && fail_off == UINT32_MAX) fail_off = i;
        crc = z52_crc32_update(crc, &got, 1u);
    }

    z52_mem_mb();
    const uint32_t final_crc = z52_crc32_final(crc);
    if (out_readback_crc) *out_readback_crc = final_crc;
    if (fail_off != UINT32_MAX) st->ipu.last_fail_offset = fail_off;

    return fail_off == UINT32_MAX &&
           final_crc == expected_crc &&
           pcnnp_nc_header_matches_rom(nc_base, rom_va, hdr_end);
}

/* Closed-gate rollback helper for a single slot when gate is already CLOSED. */
static uint32_t pcnnp_rollback_slot_closed(
    volatile z52_pcnnp_af_state_t *st,
    uint32_t slot,
    uint64_t nc_base,
    uint64_t rom_va,
    uint32_t hdr_end,
    uint32_t payload_bytes,
    uint32_t rom_crc,
    uint64_t gate_t0) {
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;
    ipu->gate_state = Z52_IPU_STATE_RESTORING;
    const uint8_t *rom_body = (const uint8_t *)(uintptr_t)(rom_va + hdr_end);
    /* Snapshot fresh seq/service_calls at rollback start so a prior unsolicited
     * wakeup that triggered this rollback does not falsely fail the rollback check,
     * while any new activity during rollback itself still triggers FAULT_ISOLATED. */
    const uint32_t rb_seq = __atomic_load_n(&ipu->seq, __ATOMIC_ACQUIRE);
    const uint32_t rb_svc = __atomic_load_n(&ipu->service_calls, __ATOMIC_ACQUIRE);
    uint32_t rb_crc = 0u;

    if (!z52_pcnnp_ipu_quiet(st, rb_seq, rb_svc) ||
        !pcnnp_nc_transfer_and_verify(
            st, slot, nc_base, rom_va, hdr_end,
            rom_body, payload_bytes, rom_crc, 1, &rb_crc) ||
        !z52_pcnnp_ipu_quiet(st, rb_seq, rb_svc)) {
        /* Keep admission CLOSED and isolate this boot: NPU weights are untrusted. */
        z52_pcnnp_ipu_isolate(st, Z52_PCNNP_ERR_ROLLBACK_FAIL);
        return Z52_PCNNP_ERR_ROLLBACK_FAIL;
    }

    ipu->rollback_count++;
    ipu->live_gen++;
    ipu->live_mask &= ~(1u << slot);
    ipu->live_crc32[slot] = rb_crc;
    ipu->rom_crc32[slot] = rom_crc;
    z52_pcnnp_ipu_reopen(st, gate_t0);
    return Z52_PCNNP_ERR_OK;
}

/* Phase-2 NPU model loading: validate pre-staged payload skeleton/FP16 open-gate,
 * then execute closed-gate 64-bit NC write + full readback + automatic ROM rollback. */
uint32_t z52_pcnnp_npu_apply_verified(const z52_pcnnp_verified_model_t *verified) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;
    if (!verified || !verified->staged_payload ||
        verified->target_slot >= FW_PCNNP_SLOT_COUNT ||
        verified->payload_bytes == 0u) {
        return Z52_PCNNP_ERR_BAD_SIZE;
    }

    z52_pcnnp_ipu_retire_if_gapped(st);
    if (__atomic_load_n(&ipu->fault_isolated, __ATOMIC_ACQUIRE) != 0u) {
        return Z52_PCNNP_ERR_FAULT_ISOLATED;
    }
    if (z52_cam_is_recording()) return Z52_PCNNP_ERR_RECORDING;
    (void)z52_pcnnp_ipu_try_hook_service(st);
    if (!z52_pcnnp_ipu_boot_ready() || ipu->service_hooked == 0u) {
        return Z52_PCNNP_ERR_NO_NPU_POOL;
    }
    if (!z52_pcnnp_ipu_healthy(st)) {
        return Z52_PCNNP_ERR_IPU_BUSY;
    }

    const uint32_t slot = verified->target_slot;
    uint32_t cap = 0u;
    uint64_t rom_va = 0ULL;
    const uint64_t nc_base = pcnnp_npu_slot_dst(slot, &cap, &rom_va);
    if (!nc_base || !rom_va ||
        verified->header_end > cap ||
        verified->payload_bytes > cap - verified->header_end ||
        verified->payload_bytes > z52_staging_pool_size() ||
        !pcnnp_nc_header_matches_rom(nc_base, rom_va, verified->header_end)) {
        return Z52_PCNNP_ERR_NO_NPU_POOL;
    }

    const uint8_t *staging = verified->staged_payload;
    const uint8_t *rom_body = (const uint8_t *)(uintptr_t)(rom_va + verified->header_end);
    uint32_t fail_off = UINT32_MAX;
    uint32_t rc = z52_pcnnp_validate_payload_stream(
        staging, rom_body, verified->payload_bytes, &fail_off);
    if (rc) {
        ipu->last_fail_offset = fail_off;
        return rc;
    }

    const uint32_t rom_crc = z52_crc32(rom_body, verified->payload_bytes);
    const int is_stock = pcnnp_equal_bytes(staging, rom_body, verified->payload_bytes) != 0u;
    const volatile uint8_t *nc_body =
        (const volatile uint8_t *)(uintptr_t)(nc_base + verified->header_end);

    /* Fast open-gate No-op: skip closing IPU gate if NC DRAM already matches staged bytes. */
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    if (pcnnp_nc_equal(nc_body, staging, verified->payload_bytes) &&
        z52_pcnnp_ipu_healthy(st)) {
        ipu->rom_crc32[slot] = rom_crc;
        ipu->live_crc32[slot] = verified->payload_crc32;
        if (is_stock) {
            __atomic_fetch_and(&ipu->live_mask, ~(1u << slot), __ATOMIC_RELEASE);
            pcnnp_clear_slot_meta(ram, slot);
        } else {
            if (__atomic_load_n(&ipu->live_mask, __ATOMIC_ACQUIRE) == 0u) {
                ipu->baseline_dma = __atomic_load_n(&ipu->dma_hits, __ATOMIC_ACQUIRE);
                ipu->baseline_reset = __atomic_load_n(&ipu->resets, __ATOMIC_ACQUIRE);
            }
            /* Publish slot_name + atomic slot_vol BEFORE live_mask bit (SMP P0 #2). */
            pcnnp_publish_slot_meta(ram, slot, verified->drive, verified->mount_gen, verified->disp_name);
            __atomic_fetch_or(&ipu->live_mask, 1u << slot, __ATOMIC_RELEASE);
        }
        return Z52_PCNNP_ERR_OK;
    }

    /* Final open-gate safety checks before closing admission. */
    rc = scan_error(verified->request);
    if (rc) return rc;
    if (!(verified->mount_gen & 1u) ||
        z52_fs_mount_gen(verified->drive) != verified->mount_gen) {
        return Z52_PCNNP_ERR_STALE_MOUNT;
    }

    uint64_t gate_t0 = 0ULL;
    rc = z52_pcnnp_ipu_drain(st, 0, verified->drive, verified->mount_gen, &gate_t0);
    if (rc) return rc;

    /* ---- Closed-gate atomic NPU write + full NC readback verify ---- */
    const uint32_t seq = __atomic_load_n(&ipu->seq, __ATOMIC_ACQUIRE);
    const uint32_t svc_calls = __atomic_load_n(&ipu->service_calls, __ATOMIC_ACQUIRE);
    /* Latch DMA/reset baselines AFTER drain succeeds while gate is closed (prevents P0-3). */
    const uint32_t closed_dma = __atomic_load_n(&ipu->dma_hits, __ATOMIC_ACQUIRE);
    const uint32_t closed_reset = __atomic_load_n(&ipu->resets, __ATOMIC_ACQUIRE);
    const uint32_t exp_dma = (ipu->live_mask == 0u) ? closed_dma : ipu->baseline_dma;
    const uint32_t exp_reset = (ipu->live_mask == 0u) ? closed_reset : ipu->baseline_reset;

    uint32_t tx_err = scan_error(verified->request);
    if (tx_err == Z52_PCNNP_ERR_OK) {
        if (!pcnnp_nc_header_matches_rom(nc_base, rom_va, verified->header_end)) {
            tx_err = Z52_PCNNP_ERR_NO_NPU_POOL;
        } else if (!z52_pcnnp_ipu_quiet(st, seq, svc_calls) ||
                   closed_dma != exp_dma || closed_reset != exp_reset) {
            tx_err = Z52_PCNNP_ERR_IPU_BUSY;
        }
    }

    if (tx_err != Z52_PCNNP_ERR_OK) {
        z52_pcnnp_ipu_reopen(st, gate_t0);
        return tx_err;
    }

    ipu->gate_state = Z52_IPU_STATE_WRITING;
    ipu->last_fail_offset = UINT32_MAX;
    uint32_t rb_crc = 0u;
    const int write_ok = pcnnp_nc_transfer_and_verify(
        st, slot, nc_base, rom_va, verified->header_end,
        staging, verified->payload_bytes, verified->payload_crc32, 0, &rb_crc);

    const uint32_t post_stop = scan_error(verified->request);
    if (!write_ok || !z52_pcnnp_ipu_quiet(st, seq, svc_calls) ||
        __atomic_load_n(&ipu->dma_hits, __ATOMIC_ACQUIRE) != exp_dma ||
        __atomic_load_n(&ipu->resets, __ATOMIC_ACQUIRE) != exp_reset) {
        tx_err = Z52_PCNNP_ERR_READBACK_FAIL;
    } else if (post_stop != Z52_PCNNP_ERR_OK) {
        tx_err = post_stop;
    } else if (!(verified->mount_gen & 1u) ||
               z52_fs_mount_gen(verified->drive) != verified->mount_gen) {
        tx_err = Z52_PCNNP_ERR_STALE_MOUNT;
    }

    if (tx_err != Z52_PCNNP_ERR_OK) {
        const uint32_t rb_rc = pcnnp_rollback_slot_closed(
            st, slot, nc_base, rom_va, verified->header_end,
            verified->payload_bytes, rom_crc, gate_t0);
        return (rb_rc != Z52_PCNNP_ERR_OK) ? rb_rc : tx_err;
    }

    if (__atomic_load_n(&ipu->live_mask, __ATOMIC_ACQUIRE) == 0u && !is_stock) {
        ipu->baseline_dma = exp_dma;
        ipu->baseline_reset = exp_reset;
    }
    ipu->commit_count++;
    ipu->live_gen++;
    ipu->rom_crc32[slot] = rom_crc;
    ipu->live_crc32[slot] = rb_crc;
    if (is_stock) {
        __atomic_fetch_and(&ipu->live_mask, ~(1u << slot), __ATOMIC_RELEASE);
        pcnnp_clear_slot_meta(ram, slot);
    } else {
        /* Publish slot_name + atomic slot_vol BEFORE live_mask bit (SMP P0 #2). */
        pcnnp_publish_slot_meta(ram, slot, verified->drive, verified->mount_gen, verified->disp_name);
        __atomic_fetch_and(&ram->rollback_slot_mask, ~(1u << slot), __ATOMIC_ACQ_REL);
        __atomic_fetch_or(&ipu->live_mask, 1u << slot, __ATOMIC_RELEASE);
    }
    z52_pcnnp_ipu_reopen(st, gate_t0);
    return Z52_PCNNP_ERR_OK;
}

/* Conservative ROM rollback for selected NPU slots (bitmask over 0..9; zero SD I/O required). */
uint32_t z52_pcnnp_npu_restore_slots(uint32_t slot_mask) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_ipu_retire_if_gapped(st);

    const uint32_t target_mask = slot_mask & Z52_PCNNP_ALL_SLOTS_MASK;
    if ((ipu->live_mask & target_mask) == 0u) {
        for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
            if ((target_mask & (1u << s)) != 0u) pcnnp_clear_slot_meta(ram, s);
        }
        if (ipu->live_mask == 0u) ipu->rollback_pending = 0u;
        return Z52_PCNNP_ERR_OK;
    }
    if (__atomic_load_n(&ipu->fault_isolated, __ATOMIC_ACQUIRE) != 0u) {
        return Z52_PCNNP_ERR_FAULT_ISOLATED;
    }
    if (z52_cam_is_recording()) {
        ipu->rollback_pending = 1u;
        return Z52_PCNNP_ERR_RECORDING;
    }
    if (!z52_pcnnp_ipu_healthy(st)) {
        z52_pcnnp_ipu_isolate(st, Z52_PCNNP_ERR_FAULT_ISOLATED);
        return Z52_PCNNP_ERR_FAULT_ISOLATED;
    }

    for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
        if ((ipu->live_mask & target_mask & (1u << s)) == 0u) continue;

        uint32_t cap = 0u;
        uint64_t rom_va = 0ULL;
        const uint64_t nc_base = pcnnp_npu_slot_dst(s, &cap, &rom_va);
        if (!nc_base || !rom_va) {
            z52_pcnnp_ipu_isolate(st, Z52_PCNNP_ERR_NO_NPU_POOL);
            return Z52_PCNNP_ERR_NO_NPU_POOL;
        }

        const uint8_t *rom_hdr = (const uint8_t *)(uintptr_t)rom_va;
        const uint32_t hdr_end = pcnnp_rd_le32(rom_hdr + 0x18u);
        const uint32_t payload = pcnnp_rd_le32(rom_hdr + 0x20u);
        if (hdr_end < 0x90u || hdr_end > Z52_PCNNP_HEADER_BYTES ||
            payload == 0u || hdr_end > cap || payload > cap - hdr_end) {
            z52_pcnnp_ipu_isolate(st, Z52_PCNNP_ERR_ROM_SLOT);
            return Z52_PCNNP_ERR_ROM_SLOT;
        }

        const uint8_t *rom_body = rom_hdr + hdr_end;
        const volatile uint8_t *nc_body =
            (const volatile uint8_t *)(uintptr_t)(nc_base + hdr_end);
        const uint32_t rom_crc = z52_crc32(rom_body, payload);

        /* No-op fast path if NC DRAM already matches ROM byte-for-byte. */
        if (pcnnp_nc_header_matches_rom(nc_base, rom_va, hdr_end) &&
            pcnnp_nc_equal(nc_body, rom_body, payload) &&
            z52_pcnnp_ipu_healthy(st)) {
            ipu->live_mask &= ~(1u << s);
            ipu->live_crc32[s] = rom_crc;
            ipu->rom_crc32[s] = rom_crc;
            pcnnp_clear_slot_meta(ram, s);
            continue;
        }

        uint64_t gate_t0 = 0ULL;
        const uint32_t drc = z52_pcnnp_ipu_drain(st, 1, 0, 0u, &gate_t0);
        if (drc != Z52_PCNNP_ERR_OK) {
            ipu->rollback_pending = 1u;
            return drc;
        }

        const uint32_t rb_rc = pcnnp_rollback_slot_closed(
            st, s, nc_base, rom_va, hdr_end, payload, rom_crc, gate_t0);
        if (rb_rc != Z52_PCNNP_ERR_OK) {
            return rb_rc;
        }
        pcnnp_clear_slot_meta(ram, s);
    }

    if (ipu->live_mask == 0u) ipu->rollback_pending = 0u;
    return Z52_PCNNP_ERR_OK;
}

uint32_t z52_pcnnp_npu_restore_stock(void) {
    return z52_pcnnp_npu_restore_slots(Z52_PCNNP_ALL_SLOTS_MASK);
}

/* -------------------------------------------------------------------------
 * Slot resolution, body verification & scan worker dispatch.
 * ------------------------------------------------------------------------- */

static uint32_t resolve_model_slot(
    const char *name, const uint8_t *header, uint32_t hdr_len, uint32_t file_size,
    uint32_t *out_slot, uint64_t *out_rom_va, z52_pcnnp_model_t *model) {
    uint32_t slot = 0u;
    uint32_t cap = 0u;
    if (z52_pcnnp_detect_z8m1_slot(header, hdr_len, &slot)) {
        const uint64_t addr = pcnnp_rom_slot(slot, &cap);
        *out_slot = slot;
        if (!addr) return Z52_PCNNP_ERR_ROM_SLOT;
        *out_rom_va = addr;
        return z52_pcnnp_parse_model((const uint8_t *)(uintptr_t)addr, cap, slot, header, hdr_len, file_size, model);
    }

    const int fn_slot = z52_pcnnp_parse_filename_slot(name);
    if (fn_slot >= 0) {
        slot = (uint32_t)fn_slot;
        *out_slot = slot;
        const uint64_t addr = pcnnp_rom_slot(slot, &cap);
        if (!addr) return Z52_PCNNP_ERR_ROM_SLOT;
        *out_rom_va = addr;
        return z52_pcnnp_parse_model((const uint8_t *)(uintptr_t)addr, cap, slot, header, hdr_len, file_size, model);
    }

    uint32_t first_rc = Z52_PCNNP_ERR_SHAPE_MISMATCH;
    *out_slot = 0u;
    for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
        const uint64_t addr = pcnnp_rom_slot(s, &cap);
        if (!addr) continue;
        const uint32_t rc = z52_pcnnp_parse_model(
            (const uint8_t *)(uintptr_t)addr, cap, s, header, hdr_len, file_size, model);
        if (rc == Z52_PCNNP_ERR_OK) {
            *out_slot = s;
            *out_rom_va = addr;
            return Z52_PCNNP_ERR_OK;
        }
        if (s == 0u) first_rc = rc;
        if (rc == Z52_PCNNP_ERR_BAD_MAGIC || rc == Z52_PCNNP_ERR_BAD_VER || rc == Z52_PCNNP_ERR_BAD_CRC) {
            return rc;
        }
    }
    return first_rc;
}

/* Single-pass body stream: copy already-read header tail, align to 64 B, stream
 * 16 KiB chunks directly into staging pool, verify CRC32 / zero padding / EOF. */
static uint32_t stage_and_verify_body(
    pcnnp_source_t *src, const z52_pcnnp_model_t *m, uint32_t initial_n,
    uint8_t *staging, uint32_t staging_cap,
    uint32_t *out_staged_len, uint32_t *out_crc) {
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    const uint32_t hdr_skip = m->z8m1 ? Z52_PCNNP_Z8M1_HEADER_SIZE : m->end;
    const uint32_t tail_pad = m->z8m1 ? 0u : (m->total - (m->end + m->payload));
    if (hdr_skip > initial_n || m->payload == 0u ||
        m->payload > staging_cap ||
        ((m->payload + 63u) & ~63u) > staging_cap ||
        src->size != hdr_skip + m->payload + tail_pad) {
        return Z52_PCNNP_ERR_BAD_SIZE;
    }

    uint32_t crc = Z52_CRC32_INIT;
    uint32_t pos = 0u;
    uint32_t tail_seen = 0u;

    /* 1. Consume bytes already buffered in ram->header beyond hdr_skip. */
    const uint32_t avail_after_hdr = initial_n - hdr_skip;
    const uint32_t copy_pay = pcnnp_min_u32(avail_after_hdr, m->payload);
    if (copy_pay > 0u) {
        z52_mem_copy64(staging, ram->header + hdr_skip, copy_pay);
        crc = z52_crc32_update(crc, staging, copy_pay);
        pos = copy_pay;
    }
    if (avail_after_hdr > copy_pay) {
        const uint32_t extra = avail_after_hdr - copy_pay;
        if (extra > tail_pad) return Z52_PCNNP_ERR_BAD_SIZE;
        for (uint32_t i = 0u; i < extra; ++i) {
            if (ram->header[hdr_skip + copy_pay + i] != 0u) {
                return Z52_PCNNP_ERR_BAD_PADDING;
            }
        }
        tail_seen = extra;
    }

    /* 2. Bring staging offset to 64 B alignment via aligned bounce buffer. */
    if (pos < m->payload && (pos & 63u) != 0u) {
        const uint32_t align_need = pcnnp_min_u32(m->payload - pos, 64u - (pos & 63u));
        const uint32_t rc = pcnnp_read_exact(
            src, ram->chunk, (uint32_t)sizeof(ram->chunk), align_need);
        if (rc) {
            *out_staged_len = pos;
            return rc;
        }
        z52_mem_copy64(staging + pos, ram->chunk, align_need);
        crc = z52_crc32_update(crc, staging + pos, align_need);
        pos += align_need;
    }

    /* 3. Stream remaining payload directly into 64 B-aligned staging in 16 KiB chunks. */
    while (pos < m->payload) {
        const uint32_t take = pcnnp_min_u32(m->payload - pos, Z52_PCNNP_STREAM_CHUNK_BYTES);
        const uint32_t cap_here = pcnnp_min_u32(staging_cap - pos, Z52_PCNNP_STREAM_CHUNK_BYTES) & ~63u;
        const uint32_t rc = pcnnp_read_exact(src, staging + pos, cap_here, take);
        if (rc) {
            *out_staged_len = pos;
            return rc;
        }
        crc = z52_crc32_update(crc, staging + pos, take);
        pos += take;
        if (pos < m->payload) z52_rtos_sleep_ms(1u);
    }
    *out_staged_len = pos;

    /* 4. Verify any remaining raw PCNNP 16-byte alignment padding is zero. */
    if (tail_pad > tail_seen) {
        const uint32_t rem_pad = tail_pad - tail_seen;
        const uint32_t rc = pcnnp_read_exact(
            src, ram->chunk, (uint32_t)sizeof(ram->chunk), rem_pad);
        if (rc) return rc;
        for (uint32_t i = 0u; i < rem_pad; ++i) {
            if (ram->chunk[i] != 0u) return Z52_PCNNP_ERR_BAD_PADDING;
        }
    }

    const uint32_t final_crc = z52_crc32_final(crc);
    if (m->z8m1 && final_crc != m->expected_crc) return Z52_PCNNP_ERR_BAD_CRC;
    *out_crc = final_crc;
    return pcnnp_check_eof(src, ram->chunk);
}

static void clear_results(volatile z52_pcnnp_af_state_t *st) {
    st->sd_format_mask = st->sd_crc_mask = st->sd_reject_mask = st->sd_stock_mask = 0u;
    for (uint32_t i = 0u; i < FW_PCNNP_SLOT_COUNT; ++i) {
        st->sd_slot_bytes[i] = 0u;
        st->sd_slot_err[i] = 0u;
    }
}

static uint32_t verify_selected_file(volatile z52_pcnnp_af_state_t *st, uint32_t request) {
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    const char drive = (char)st->sd_drive;
    const uint32_t gen = st->sd_mount_gen;
    char rel_path[Z52_PCNNP_REL_PATH_CAP];
    char short_rel[Z52_PCNNP_REL_PATH_CAP];
    z52_ui_strlcpy(rel_path, ram->selected_rel_path, (uint32_t)sizeof(rel_path));
    z52_ui_strlcpy(short_rel, ram->selected_short_rel, (uint32_t)sizeof(short_rel));

    pcnnp_source_t src;
    int found = pcnnp_select_file_source(&src, rel_path, short_rel, request, drive, gen, 0u);
    uint32_t slot = 0u;
    const int fn_slot = z52_pcnnp_parse_filename_slot(rel_path);
    if (fn_slot >= 0) slot = (uint32_t)fn_slot;

    uint32_t rc = Z52_PCNNP_ERR_IO_FAIL;
    z52_pcnnp_model_t model;
    z52_mem_zero(&model, sizeof(model));
    uint32_t staged_len = 0u;
    uint32_t staged_crc = 0u;
    int staging_held = 0;
    uint8_t *staging = z52_staging_pool_ptr();
    const uint32_t staging_cap = z52_staging_pool_size();

    if (found > 0) {
        rc = pcnnp_source_open(&src);
        if (!rc) {
            if (src.size < Z52_PCNNP_Z8M1_HEADER_SIZE) {
                rc = Z52_PCNNP_ERR_BAD_SIZE;
            } else {
                const uint32_t n = pcnnp_min_u32(src.size, (uint32_t)sizeof(ram->header));
                rc = pcnnp_read_exact(&src, ram->header, (uint32_t)sizeof(ram->header), n);
                if (!rc) {
                    uint64_t rom_va = 0ULL;
                    rc = resolve_model_slot(rel_path, ram->header, n, src.size, &slot, &rom_va, &model);
                    if (!rc) {
                        if (model.payload > staging_cap || ((model.payload + 63u) & ~63u) > staging_cap) {
                            rc = Z52_PCNNP_ERR_BAD_SIZE;
                        } else if (!z52_staging_try_acquire(Z52_STAGE_OWNER_PCNNP)) {
                            rc = Z52_PCNNP_ERR_STAGING_BUSY;
                        } else {
                            staging_held = 1;
                            rc = stage_and_verify_body(
                                &src, &model, n, staging, staging_cap, &staged_len, &staged_crc);
                        }
                    }
                }
            }
            if (pcnnp_source_close(&src) && !rc) rc = Z52_PCNNP_ERR_IO_FAIL;
        }
    }

    uint32_t stop = scan_error(request);
    if (!stop && (!(gen & 1u) || z52_fs_mount_gen(drive) != gen)) {
        stop = Z52_PCNNP_ERR_STALE_MOUNT;
    }
    if (stop) {
        if (staging_held) {
            if (staged_len > 0u) z52_mem_zero(staging, staged_len);
            z52_staging_release(Z52_STAGE_OWNER_PCNNP);
        }
        return stop;
    }

    st->sd_slot = slot;
    const uint32_t bit = 1u << slot;
    if (!rc && staging_held) {
        const z52_pcnnp_verified_model_t verified = {
            .drive = drive,
            .mount_gen = gen,
            .target_slot = slot,
            .is_z8m1 = model.z8m1,
            .header_end = model.end,
            .payload_bytes = model.payload,
            .payload_crc32 = staged_crc,
            .request = request,
            .staged_payload = staging,
            .disp_name = ram->selected_name,
        };
        rc = z52_pcnnp_npu_apply_verified(&verified);
    }

    if (staging_held) {
        if (staged_len > 0u) z52_mem_zero(staging, staged_len);
        z52_staging_release(Z52_STAGE_OWNER_PCNNP);
    }

    if (rc) {
        st->sd_reject_mask |= bit;
        st->sd_slot_err[slot] = (uint8_t)rc;
        st->last_error = rc;
    } else {
        st->sd_slot_bytes[slot] = model.total;
        st->sd_format_mask |= bit;
        if (model.z8m1) st->sd_crc_mask |= bit;
        if ((__atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE) & bit) == 0u) {
            st->sd_stock_mask |= bit;
        }
    }
    return scan_error(request);
}

static void pcnnp_clear_rollback_pending_if_empty(
    volatile z52_pcnnp_af_state_t *st, z52_pcnnp_ram_t *ram) {
    /* Store-load barrier sequence prevents lost wakeup vs concurrent fetch_or(mask) + store(pending=1). */
    __atomic_store_n(&st->ipu.rollback_pending, 0u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&ram->rollback_slot_mask, __ATOMIC_SEQ_CST) != 0u) {
        __atomic_store_n(&st->ipu.rollback_pending, 1u, __ATOMIC_RELEASE);
    }
}

/* Only the background task may consume a published request or run ROM rollback. */
void z52_pcnnp_scan_pending(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();

    uint32_t queued = Z52_PCNNP_QUEUED;
    if (__atomic_compare_exchange_n(&st->sd_busy, &queued, Z52_PCNNP_RUNNING,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        const uint32_t request = st->sd_queued_request;
        if (ram->selected_rel_path[0] == '\0' &&
            (__atomic_load_n(&ram->rollback_slot_mask, __ATOMIC_ACQUIRE) != 0u ||
             __atomic_load_n(&st->ipu.rollback_pending, __ATOMIC_ACQUIRE) != 0u)) {
            uint32_t mask = __atomic_exchange_n(&ram->rollback_slot_mask, 0u, __ATOMIC_ACQ_REL);
            if (mask == 0u) mask = Z52_PCNNP_ALL_SLOTS_MASK;
            const uint32_t rc = z52_pcnnp_npu_restore_slots(mask);
            if (rc == Z52_PCNNP_ERR_OK) {
                pcnnp_clear_rollback_pending_if_empty(st, ram);
                st->last_error = st->ipu.rollback_reason;
                st->ipu.rollback_reason = Z52_PCNNP_ERR_OK;
                if (st->sd_slot < FW_PCNNP_SLOT_COUNT && (mask & (1u << st->sd_slot)) != 0u) {
                    z52_mem_zero(ram->selected_name, sizeof(ram->selected_name));
                    st->sd_finished = 0u;
                }
            } else {
                __atomic_fetch_or(&ram->rollback_slot_mask, mask, __ATOMIC_RELEASE);
                __atomic_store_n(&st->ipu.rollback_pending, 1u, __ATOMIC_RELEASE);
                st->last_error = rc;
            }
        } else {
            uint32_t rc = verify_selected_file(st, request);
            if (rc) {
                clear_results(st);
                if (rc == Z52_PCNNP_ERR_RECORDING) st->sd_rec_skips++;
                st->last_error = rc;
            }
            st->sd_finished = request;
        }
        __atomic_store_n(&st->sd_busy, 0u, __ATOMIC_RELEASE);
        return;
    }

    /* Background conservative rollback retry (driven by rollback_slot_mask OR rollback_pending). */
    if ((__atomic_load_n(&ram->rollback_slot_mask, __ATOMIC_ACQUIRE) != 0u ||
         __atomic_load_n(&st->ipu.rollback_pending, __ATOMIC_ACQUIRE) != 0u) &&
        __atomic_load_n(&st->ipu.fault_isolated, __ATOMIC_ACQUIRE) == 0u) {
        uint32_t idle = 0u;
        if (__atomic_compare_exchange_n(&st->sd_busy, &idle, Z52_PCNNP_RUNNING,
                                         0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            const uint32_t reason = st->ipu.rollback_reason;
            uint32_t mask = __atomic_exchange_n(&ram->rollback_slot_mask, 0u, __ATOMIC_ACQ_REL);
            if (mask == 0u) mask = Z52_PCNNP_ALL_SLOTS_MASK;
            const uint32_t rc = z52_pcnnp_npu_restore_slots(mask);
            if (rc == Z52_PCNNP_ERR_OK) {
                pcnnp_clear_rollback_pending_if_empty(st, ram);
                if (st->sd_slot < FW_PCNNP_SLOT_COUNT && (mask & (1u << st->sd_slot)) != 0u) {
                    z52_mem_zero(ram->selected_rel_path, sizeof(ram->selected_rel_path));
                    z52_mem_zero(ram->selected_short_rel, sizeof(ram->selected_short_rel));
                    z52_mem_zero(ram->selected_name, sizeof(ram->selected_name));
                    clear_results(st);
                    st->sd_finished = (reason != Z52_PCNNP_ERR_OK) ? st->sd_request : 0u;
                }
                st->last_error = reason;
                st->ipu.rollback_reason = Z52_PCNNP_ERR_OK;
            } else {
                __atomic_fetch_or(&ram->rollback_slot_mask, mask, __ATOMIC_RELEASE);
                __atomic_store_n(&st->ipu.rollback_pending, 1u, __ATOMIC_RELEASE);
                if (rc != Z52_PCNNP_ERR_IPU_BUSY && rc != Z52_PCNNP_ERR_RECORDING) {
                    st->last_error = rc;
                }
            }
            __atomic_store_n(&st->sd_busy, 0u, __ATOMIC_RELEASE);
        }
    }
}

static int pcnnp_extract_open_paths(
    const z52_file_ref_t *ref,
    char *open_rel, uint32_t open_cap,
    char *short_rel, uint32_t short_cap,
    char *disp_name, uint32_t disp_cap) {
    if (!ref || (ref->flags & Z52_FREF_F_DIR) != 0u) return 0;

    char norm_root[Z52_FILE_REF_ROOT_MAX];
    if (!z52_path_validate_rel(ref->root_dir, norm_root, (uint32_t)sizeof(norm_root)) ||
        !pcnnp_path_eq_ci(norm_root, Z52_PCNNP_ROOT_DIR, (uint32_t)sizeof(norm_root))) {
        return 0;
    }

    const char *primary = ref->rel_path;
    const char *fallback = ((ref->flags & Z52_FREF_F_HAS_SHORT) != 0u) ? ref->short_rel_path : "";
    if ((ref->flags & Z52_FREF_F_UNOPENABLE_LFN) != 0u) {
        if ((ref->flags & Z52_FREF_F_HAS_SHORT) == 0u || ref->short_rel_path[0] == '\0') {
            return 0;
        }
        primary = ref->short_rel_path;
        fallback = "";
    }

    if (!primary || primary[0] == '\0') return 0;
    if (!z52_path_validate_rel(primary, open_rel, open_cap) || open_rel[0] == '\0') {
        return 0;
    }
    char full_probe[Z52_FILE_REF_FULL_MAX];
    if (!z52_pcnnp_build_model_path(full_probe, (uint32_t)sizeof(full_probe), ref->drive, open_rel)) {
        return 0;
    }

    short_rel[0] = '\0';
    if (fallback && fallback[0] != '\0') {
        if (z52_path_validate_rel(fallback, short_rel, short_cap) && short_rel[0] != '\0') {
            if (!z52_pcnnp_build_model_path(full_probe, (uint32_t)sizeof(full_probe), ref->drive, short_rel)) {
                short_rel[0] = '\0';
            }
        } else {
            short_rel[0] = '\0';
        }
    }

    if (disp_name && disp_cap > 0u) {
        const char *dn = (ref->display_name[0] != '\0')
            ? pcnnp_basename(ref->display_name)
            : pcnnp_basename(open_rel);
        if (!dn || dn[0] == '\0') dn = pcnnp_basename(open_rel);
        z52_ui_strlcpy(disp_name, dn, disp_cap);
    }
    return 1;
}

static int pcnnp_restore_slots_request(
    volatile z52_pcnnp_af_state_t *st, z52_pcnnp_ram_t *ram, uint32_t slot_mask) {
    slot_mask &= Z52_PCNNP_ALL_SLOTS_MASK;
    if (slot_mask == 0u) return Z52_COMMIT_OK;
    if (__atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
        z52_pcnnp_notify_and_wait(500u);
    }
    uint32_t idle = 0u;
    if (!__atomic_compare_exchange_n(&st->sd_busy, &idle, Z52_PCNNP_PREPARING,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (slot_mask == Z52_PCNNP_ALL_SLOTS_MASK) {
            ram->selected_rel_path[0] = '\0';
            ram->selected_short_rel[0] = '\0';
            ram->selected_name[0] = '\0';
        }
        __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
        /* Unconditionally schedule rollback so any in-flight commit is reconciled (P1-2). */
        __atomic_fetch_or(&ram->rollback_slot_mask, slot_mask, __ATOMIC_RELEASE);
        st->ipu.rollback_reason = Z52_PCNNP_ERR_OK;
        __atomic_store_n(&st->ipu.rollback_pending, 1u, __ATOMIC_RELEASE);
        return Z52_COMMIT_OK;
    }
    const uint32_t live = __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE);
    const int had_live = (live & slot_mask) != 0u;
    /* Publish rollback_slot_mask + rollback_pending BEFORE clearing sd_drive/sd_mount_gen so
     * z52_pcnnp_tick() cannot race and misclassify a manual restore as STALE_MOUNT (P1-4). */
    if (had_live) {
        __atomic_fetch_or(&ram->rollback_slot_mask, slot_mask, __ATOMIC_RELEASE);
        st->ipu.rollback_reason = Z52_PCNNP_ERR_OK;
        __atomic_store_n(&st->ipu.rollback_pending, 1u, __ATOMIC_RELEASE);
    }
    z52_mem_zero(ram->selected_rel_path, sizeof(ram->selected_rel_path));
    z52_mem_zero(ram->selected_short_rel, sizeof(ram->selected_short_rel));
    if (slot_mask == Z52_PCNNP_ALL_SLOTS_MASK ||
        (st->sd_slot < FW_PCNNP_SLOT_COUNT && (slot_mask & (1u << st->sd_slot)) != 0u)) {
        z52_mem_zero(ram->selected_name, sizeof(ram->selected_name));
        clear_results(st);
        st->sd_finished = 0u;
    }
    if ((live & ~slot_mask) == 0u) {
        st->sd_drive = 0u;
        st->sd_mount_gen = 0u;
    }
    st->last_error = 0u;

    if (had_live) {
        uint32_t req = __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
        st->sd_queued_request = req;
        if (z52_pcnnp_ensure_worker() != 0) {
            st->last_error = Z52_PCNNP_ERR_WORKER;
            __atomic_store_n(&st->sd_busy, 0u, __ATOMIC_RELEASE);
            return Z52_COMMIT_ERR_REJECTED;
        }
        __atomic_store_n(&st->sd_busy, Z52_PCNNP_QUEUED, __ATOMIC_RELEASE);
        z52_pcnnp_notify_and_wait(Z52_PCNNP_SCAN_WAIT_MS);
        return (st->last_error == 0u) ? Z52_COMMIT_OK : Z52_COMMIT_ERR_REJECTED;
    }

    for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
        if ((slot_mask & (1u << s)) != 0u) pcnnp_clear_slot_meta(ram, s);
    }
    __atomic_store_n(&st->sd_busy, 0u, __ATOMIC_RELEASE);
    return Z52_COMMIT_OK;
}

static uint32_t request_file_scan_ref(
    volatile z52_pcnnp_af_state_t *st, const z52_file_ref_t *ref) {
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    if (__atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
        z52_pcnnp_notify_and_wait(500u);
    }
    uint32_t idle = 0u;
    if (!__atomic_compare_exchange_n(&st->sd_busy, &idle, Z52_PCNNP_PREPARING,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        st->last_error = Z52_PCNNP_ERR_IPU_BUSY;
        return Z52_PCNNP_ERR_IPU_BUSY;
    }
    /* Prune rollback_slot_mask against actually live slots (no worker is running here)
     * so stale cancel-while-busy bits never wipe a new pick while preserving ejected live slots. */
    const uint32_t live_now = __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE);
    __atomic_fetch_and(&ram->rollback_slot_mask, live_now, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&ram->rollback_slot_mask, __ATOMIC_ACQUIRE) == 0u) {
        pcnnp_clear_rollback_pending_if_empty(st, ram);
        st->ipu.rollback_reason = Z52_PCNNP_ERR_OK;
    }
    clear_results(st);
    st->last_error = 0u;
    st->sd_slot = 0u;
    z52_mem_zero(ram->selected_rel_path, sizeof(ram->selected_rel_path));
    z52_mem_zero(ram->selected_short_rel, sizeof(ram->selected_short_rel));
    z52_mem_zero(ram->selected_name, sizeof(ram->selected_name));

    uint32_t req = __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
    st->sd_queued_request = req;

    const char ref_drive = ref ? z52_browse_norm_drive(ref->drive) : '\0';
    const uint32_t ref_gen = ref ? ref->mount_gen : 0u;
    st->sd_drive = (uint32_t)(uint8_t)ref_drive;
    st->sd_mount_gen = ref_gen;

    uint32_t rc = Z52_PCNNP_ERR_OK;
    if (__atomic_load_n(&st->ipu.fault_isolated, __ATOMIC_ACQUIRE) != 0u) {
        rc = Z52_PCNNP_ERR_FAULT_ISOLATED;
    } else if (z52_cam_is_recording()) {
        rc = Z52_PCNNP_ERR_RECORDING;
    } else if (!ref || !ref_drive || !(ref_gen & 1u) ||
               z52_fs_mount_gen(ref_drive) != ref_gen) {
        rc = Z52_PCNNP_ERR_STALE_MOUNT;
    } else if (!pcnnp_extract_open_paths(
                   ref,
                   ram->selected_rel_path, (uint32_t)sizeof(ram->selected_rel_path),
                   ram->selected_short_rel, (uint32_t)sizeof(ram->selected_short_rel),
                   ram->selected_name, (uint32_t)sizeof(ram->selected_name))) {
        z52_mem_zero(ram->selected_rel_path, sizeof(ram->selected_rel_path));
        z52_mem_zero(ram->selected_short_rel, sizeof(ram->selected_short_rel));
        z52_mem_zero(ram->selected_name, sizeof(ram->selected_name));
        rc = Z52_PCNNP_ERR_IO_FAIL;
    } else {
        rc = scan_error(req);
        if (!rc && z52_fs_mount_gen(ref_drive) != ref_gen) {
            rc = Z52_PCNNP_ERR_STALE_MOUNT;
        }
        if (!rc && z52_pcnnp_ensure_worker() != 0) {
            rc = Z52_PCNNP_ERR_WORKER;
        }
    }

    if (rc) {
        if (rc == Z52_PCNNP_ERR_RECORDING) st->sd_rec_skips++;
        st->last_error = rc;
        st->sd_finished = req;
        __atomic_store_n(&st->sd_busy, 0u, __ATOMIC_RELEASE);
        return rc;
    }
    __atomic_store_n(&st->sd_busy, Z52_PCNNP_QUEUED, __ATOMIC_RELEASE);
    z52_pcnnp_notify_and_wait(Z52_PCNNP_SCAN_WAIT_MS);
    return __atomic_load_n(&st->last_error, __ATOMIC_ACQUIRE);
}

/* -------------------------------------------------------------------------
 * Lifecycle, menu callbacks & ROM loader hooks.
 * ------------------------------------------------------------------------- */

void z52_pcnnp_init(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    pcnnp_init_if_needed(st);
    (void)z52_pcnnp_ipu_try_hook_service(st);
}

void z52_pcnnp_tick(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    pcnnp_init_if_needed(st);
    pcnnp_sync_from_persist(st);
    (void)z52_pcnnp_ipu_try_hook_service(st);
    z52_pcnnp_ipu_retire_if_gapped(st);

    uint32_t mode = pcnnp_effective_xm6_mode(pcnnp_selected_mode(st));
    if (__atomic_load_n(&st->xm6_reload_pending, __ATOMIC_ACQUIRE) ||
        (mode != st->applied_mode && !st->xm6_foreign)) {
        (void)z52_pcnnp_apply_xm6_tables(st, mode);
    }

    /* Conservative runtime guard while any custom NPU model is live (per-slot card tracking). */
    const uint32_t live = __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE);
    if (live != 0u && __atomic_load_n(&st->ipu.fault_isolated, __ATOMIC_ACQUIRE) == 0u) {
        if (!z52_pcnnp_ipu_healthy(st)) {
            z52_pcnnp_ipu_isolate(st, Z52_PCNNP_ERR_FAULT_ISOLATED);
        } else {
            z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
            uint32_t stale_mask = 0u;
            for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
                if ((live & (1u << s)) == 0u) continue;
                const uint64_t vol = __atomic_load_n(&ram->slot_vol[s], __ATOMIC_ACQUIRE);
                const char drv = (char)((vol >> 32u) & 0xFFu);
                const uint32_t gen = (uint32_t)(vol & 0xFFFFFFFFu);
                if (drv == 0 || !(gen & 1u) || z52_fs_mount_gen(drv) != gen) {
                    stale_mask |= (1u << s);
                }
            }
            if (stale_mask != 0u) {
                const uint32_t prev = __atomic_fetch_or(
                    &ram->rollback_slot_mask, stale_mask, __ATOMIC_ACQ_REL);
                if ((prev & stale_mask) != stale_mask ||
                    __atomic_load_n(&st->ipu.rollback_pending, __ATOMIC_ACQUIRE) == 0u) {
                    st->ipu.rollback_reason = Z52_PCNNP_ERR_STALE_MOUNT;
                    __atomic_store_n(&st->ipu.rollback_pending, 1u, __ATOMIC_RELEASE);
                    st->last_error = Z52_PCNNP_ERR_STALE_MOUNT;
                    const int32_t tid = z52_rtos_task_id(&ram->state.worker);
                    if (tid > 0) (void)z52_rtos_signal(tid);
                }
            }
        }
    }
}

uint32_t z52_pcnnp_menu_get(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    pcnnp_init_if_needed(st);
    pcnnp_sync_from_persist(st);
    return st->mode <= Z52_PCNNP_MODE_SD_STOCK ? st->mode : 0u;
}

static void pcnnp_menu_pick(uint32_t idx) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    pcnnp_init_if_needed(st);
    const uint32_t next = idx <= Z52_PCNNP_MODE_STRICT ? idx : Z52_PCNNP_MODE_STOCK;
    st->mode = next;
    __atomic_store_n(&st->persist_loaded, 1u, __ATOMIC_RELEASE);
    if (next) z52_gate_arm_from_menu();
    st->persist_error = z52_setting_set_pcnnp_af_mode(next) <= 0;
    if (!st->xm6_backup_ready && !st->xm6_foreign) {
        (void)z52_pcnnp_apply_xm6_tables(st, pcnnp_effective_xm6_mode(next));
    }
    z52_pcnnp_tick();
}

static const uint8_t k_pcnnp_step_to_mode[3] = {
    Z52_PCNNP_MODE_STRICT,
    Z52_PCNNP_MODE_STOCK,
    Z52_PCNNP_MODE_HIGH_SENS,
};

uint32_t z52_pcnnp_sens_get(void) {
    const uint32_t mode = z52_pcnnp_menu_get();
    if (mode == Z52_PCNNP_MODE_STRICT) return 0u;
    if (mode == Z52_PCNNP_MODE_HIGH_SENS) return 2u;
    return 1u;
}

int z52_pcnnp_sens_set(uint32_t step) {
    if (step >= 3u) step = 1u;
    pcnnp_menu_pick((uint32_t)k_pcnnp_step_to_mode[step]);
    return 0;
}

const char *z52_pcnnp_short_label(uint32_t idx) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    int zh = z52_ui_effective_lang() == FW_LANG_ZH;
    if (st->ipu.fault_isolated) return zh ? "错误" : "FAULT";
    if (st->xm6_foreign) return zh ? "冲突" : "CONFLICT";
    if (st->persist_error) return zh ? "未保存" : "UNSAVED";
    const uint32_t live_cnt = pcnnp_popcount_slots(
        __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE));
    if (live_cnt > 0u) {
        const char *base;
        if (idx == Z52_PCNNP_MODE_HIGH_SENS) {
            base = zh ? "高敏" : "HI";
        } else if (idx == Z52_PCNNP_MODE_STRICT) {
            base = zh ? "防误" : "STRC";
        } else {
            base = zh ? "标准" : "STD";
        }
        z52_ui_strlcpy(ram->short_label_buf, base, (uint32_t)sizeof(ram->short_label_buf));
        z52_ui_strlcat(ram->short_label_buf, "+", (uint32_t)sizeof(ram->short_label_buf));
        char num[4];
        if (live_cnt >= 10u) {
            num[0] = '1'; num[1] = '0'; num[2] = '\0';
        } else {
            num[0] = (char)('0' + live_cnt); num[1] = '\0';
        }
        z52_ui_strlcat(ram->short_label_buf, num, (uint32_t)sizeof(ram->short_label_buf));
        return ram->short_label_buf;
    }
    return NULL;
}

/* ---- Declarative FilePicker Callback & Plan-B Per-Slot UI Callbacks ---- */

/* Lightweight read-only 256 B header probe on MenuApp to detect whether the
 * picked model targets a slot that already holds a live custom model. */
static int pcnnp_probe_live_overwrite_slot(
    volatile z52_pcnnp_af_state_t *st, const z52_file_ref_t *ref, uint32_t *out_slot) {
    if (!st || !ref || !out_slot) return 0;
    const uint32_t live = __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE);
    if (live == 0u ||
        __atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&st->ipu.fault_isolated, __ATOMIC_ACQUIRE) != 0u ||
        z52_cam_is_recording()) {
        return 0;
    }
    const char drv = z52_browse_norm_drive(ref->drive);
    const uint32_t gen = ref->mount_gen;
    if (!drv || !(gen & 1u) || z52_fs_mount_gen(drv) != gen) return 0;

    char open_rel[Z52_PCNNP_REL_PATH_CAP];
    char short_rel[Z52_PCNNP_REL_PATH_CAP];
    if (!pcnnp_extract_open_paths(
            ref, open_rel, (uint32_t)sizeof(open_rel),
            short_rel, (uint32_t)sizeof(short_rel), NULL, 0u)) {
        return 0;
    }

    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    pcnnp_source_t src;
    if (pcnnp_select_file_source(&src, open_rel, short_rel, 0u, drv, gen, 1u) <= 0) return 0;
    if (pcnnp_source_open(&src) != Z52_PCNNP_ERR_OK) return 0;

    int hit = 0;
    if (src.size >= Z52_PCNNP_Z8M1_HEADER_SIZE) {
        const uint32_t n = pcnnp_min_u32(src.size, (uint32_t)sizeof(ram->probe_hdr));
        if (pcnnp_read_exact(&src, ram->probe_hdr, (uint32_t)sizeof(ram->probe_hdr), n) == Z52_PCNNP_ERR_OK) {
            uint32_t slot = 0u;
            uint64_t rom_va = 0ULL;
            z52_pcnnp_model_t model;
            z52_mem_zero(&model, sizeof(model));
            if (resolve_model_slot(open_rel, ram->probe_hdr, n, src.size, &slot, &rom_va, &model) == Z52_PCNNP_ERR_OK &&
                slot < FW_PCNNP_SLOT_COUNT &&
                (live & (1u << slot)) != 0u) {
                *out_slot = slot;
                hit = 1;
            }
        }
    }
    (void)pcnnp_source_close(&src);
    return hit;
}

z52_view_result_t z52_pcnnp_model_on_pick(
    uint32_t idx, const z52_file_ref_t *ref, const void *user_ctx) {
    (void)idx;
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    pcnnp_init_if_needed(st);

    z52_view_result_t res = {0};
    if (!ref) {
        (void)pcnnp_restore_slots_request(st, ram, Z52_PCNNP_ALL_SLOTS_MASK);
        res.op = Z52_VIEW_RES_POP;
        res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
        return res;
    }

    uint32_t target_slot = 0u;
    if (user_ctx != Z52_FP_PICK_CONFIRMED &&
        pcnnp_probe_live_overwrite_slot(st, ref, &target_slot)) {
        char prompt[48];
        char sfx[4];
        pcnnp_fmt_slot_prefix(sfx, (uint32_t)sizeof(sfx), target_slot);
        if (z52_ui_effective_lang() == FW_LANG_ZH) {
            z52_ui_strlcpy(prompt, "覆盖", (uint32_t)sizeof(prompt));
            z52_ui_strlcat(prompt, sfx, (uint32_t)sizeof(prompt));
            z52_ui_strlcat(prompt, "已有模型?", (uint32_t)sizeof(prompt));
        } else {
            z52_ui_strlcpy(prompt, "Overwrite ", (uint32_t)sizeof(prompt));
            z52_ui_strlcat(prompt, sfx, (uint32_t)sizeof(prompt));
            z52_ui_strlcat(prompt, " model?", (uint32_t)sizeof(prompt));
        }
        z52_ui_confirm_set_prompt(prompt);
        res.op = Z52_VIEW_RES_BEGIN_CONFIRM;
        res.post_nav = Z52_NAV_POP;
        res.param = target_slot;
        res.value = 1;
        res.dirty_mask = Z52_VIEW_DIRTY_ROW | Z52_VIEW_DIRTY_STATUS;
        return res;
    }

    const uint32_t pick_rc = request_file_scan_ref(st, ref);
    if (pick_rc != Z52_PCNNP_ERR_OK && pick_rc != Z52_PCNNP_ERR_CANCELLED) {
        res.op = Z52_VIEW_RES_PUSH;
        res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
        return res;
    }
    res.op = Z52_VIEW_RES_POP;
    res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
    return res;
}

const char *z52_pcnnp_error_detail(uint32_t lang, char *buf, uint32_t cap) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    pcnnp_init_if_needed(st);
    if (!buf || cap == 0u) return "";
    const int zh = (lang == FW_LANG_ZH);
    const uint32_t err = __atomic_load_n(&st->last_error, __ATOMIC_ACQUIRE);

    buf[0] = '\0';
    if (ram->selected_name[0] != '\0') {
        z52_ui_strlcpy(buf, zh ? "文件:" : "File: ", cap);
        z52_ui_strlcat(buf, ram->selected_name, cap);
        z52_ui_strlcat(buf, "\n", cap);
    }

    const char *reason;
    switch (err) {
        case Z52_PCNNP_ERR_BAD_MAGIC:
            reason = zh ? "非PCNNP/Z8M1模型文件" : "Not a PCNNP/Z8M1 model file";
            break;
        case Z52_PCNNP_ERR_BAD_VER:
            reason = zh ? "模型头版本或保留字不符" : "Unsupported header version";
            break;
        case Z52_PCNNP_ERR_BAD_SIZE:
            reason = zh ? "文件大小与目标槽不符" : "File size mismatches slot";
            break;
        case Z52_PCNNP_ERR_BAD_CRC:
            reason = zh ? "CRC32校验失败(文件损坏)" : "CRC32 mismatch (corrupted)";
            break;
        case Z52_PCNNP_ERR_SHAPE_MISMATCH:
            reason = zh ? "无匹配的本机IPU槽位" : "No matching Z5 II IPU slot";
            break;
        case Z52_PCNNP_ERR_SKELETON:
            reason = zh ? "IPU指令结构不匹配" : "IPU instruction structure mismatch";
            break;
        case Z52_PCNNP_ERR_FP16_INVALID:
            reason = zh ? "FP16权重含非法数值" : "Invalid FP16 weight (NaN/Inf/subnormal)";
            break;
        case Z52_PCNNP_ERR_BAD_PADDING:
            reason = zh ? "文件校验数据错误" : "Non-zero file tail padding";
            break;
        case Z52_PCNNP_ERR_RECORDING:
            reason = zh ? "录像中无法切换模型" : "Cannot switch while recording";
            break;
        case Z52_PCNNP_ERR_IPU_BUSY:
            reason = zh ? "IPU正被占用,请重试" : "IPU busy, please retry";
            break;
        case Z52_PCNNP_ERR_STAGING_BUSY:
            reason = zh ? "暂存区被占用,请重试" : "Staging pool busy, retry";
            break;
        case Z52_PCNNP_ERR_NO_NPU_POOL:
            reason = zh ? "NPU内存池未准备好" : "NPU DRAM pool not ready";
            break;
        case Z52_PCNNP_ERR_READBACK_FAIL:
            reason = zh ? "写入回读校验失败,已自动还原" : "Write readback failed; restored ROM";
            break;
        case Z52_PCNNP_ERR_ROLLBACK_FAIL:
        case Z52_PCNNP_ERR_FAULT_ISOLATED:
            reason = zh ? "已触发保护隔离,请重启相机" : "Fault isolated; reboot camera";
            break;
        case Z52_PCNNP_ERR_STALE_MOUNT:
            reason = zh ? "存储卡已变更,请重新进入" : "Card changed; reopen menu";
            break;
        case Z52_PCNNP_ERR_IO_FAIL:
            reason = zh ? "读取SD卡文件失败" : "SD file read failed";
            break;
        default:
            reason = zh ? "模型校验未通过" : "Model validation failed";
            break;
    }
    z52_ui_strlcat(buf, reason, cap);
    z52_ui_strlcat(buf, zh ? "\n按←返回重选" : "\nPress L to go back", cap);
    return buf;
}

const char *z52_pcnnp_model_row_value(uint32_t lang, char *buf, uint32_t cap) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    pcnnp_init_if_needed(st);
    const int zh = (lang == FW_LANG_ZH);
    if (__atomic_load_n(&st->ipu.fault_isolated, __ATOMIC_ACQUIRE)) {
        return zh ? "错误隔离" : "FAULT";
    }
    if (__atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE)) {
        return zh ? "加载中" : "Loading";
    }
    if (__atomic_load_n(&st->ipu.rollback_pending, __ATOMIC_ACQUIRE)) {
        return zh ? "还原中" : "Restoring";
    }
    if (!st->sd_finished) {
        return "";
    }
    if (st->last_error == Z52_PCNNP_ERR_RECORDING) return zh ? "录制中" : "REC";
    if (st->last_error == Z52_PCNNP_ERR_CANCELLED) return zh ? "已取消" : "Cancel";
    if (st->last_error == Z52_PCNNP_ERR_IPU_BUSY) return zh ? "IPU占用" : "IPU Busy";
    if (st->last_error == Z52_PCNNP_ERR_STAGING_BUSY) return zh ? "PTP占用" : "Stage Busy";
    if (st->last_error == Z52_PCNNP_ERR_NO_NPU_POOL) return zh ? "NPU未准备" : "No NPU";
    if (st->last_error == Z52_PCNNP_ERR_READBACK_FAIL) return zh ? "校验回滚" : "Rolled Back";
    if (st->last_error == Z52_PCNNP_ERR_STALE_MOUNT ||
        (st->sd_drive != 0u &&
         (!(st->sd_mount_gen & 1u) ||
          z52_fs_mount_gen((char)st->sd_drive) != st->sd_mount_gen))) {
        return zh ? "卡已变更" : "Card Changed";
    }
    if (ram->selected_name[0] == '\0') {
        return st->last_error ? (zh ? "无效路径" : "Invalid") : "";
    }
    const uint32_t slot = (st->sd_slot < FW_PCNNP_SLOT_COUNT) ? st->sd_slot : 0u;
    const uint32_t slot_bit = 1u << slot;
    if (st->last_error == Z52_PCNNP_ERR_BAD_MAGIC || st->last_error == Z52_PCNNP_ERR_BAD_VER ||
        st->last_error == Z52_PCNNP_ERR_BAD_SIZE || st->last_error == Z52_PCNNP_ERR_IO_FAIL) {
        return zh ? "文件格式错" : "Bad File";
    }
    if (st->last_error == Z52_PCNNP_ERR_SHAPE_MISMATCH) {
        return zh ? "无匹配槽" : "No Slot";
    }
    pcnnp_fmt_slot_prefix(buf, cap, slot);
    if (st->last_error == Z52_PCNNP_ERR_SKELETON) {
        z52_ui_strlcat(buf, zh ? "(结构错)" : " (Skel)", cap);
    } else if (st->last_error == Z52_PCNNP_ERR_FP16_INVALID) {
        z52_ui_strlcat(buf, zh ? "(FP16错)" : " (FP16)", cap);
    } else if (st->sd_reject_mask || st->last_error) {
        z52_ui_strlcat(buf, zh ? "(失败)" : " (FAIL)", cap);
    } else if ((__atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE) & slot_bit) != 0u) {
        /* Clean right column on normal live load; detailed per-slot names live under Model Slots. */
        return "";
    } else if (st->sd_stock_mask) {
        z52_ui_strlcat(buf, zh ? "(同内置)" : " (Stock)", cap);
    } else {
        return "";
    }
    return buf;
}

const char *z52_pcnnp_slots_summary(uint32_t lang, char *buf, uint32_t cap) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    pcnnp_init_if_needed(st);
    const int zh = (lang == FW_LANG_ZH);
    const uint32_t live_cnt = pcnnp_popcount_slots(
        __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE));
    if (live_cnt == 0u) {
        return zh ? "全部内置" : "All ROM";
    }
    if (!buf || cap < 8u) return "";
    if (live_cnt >= 10u) {
        z52_ui_strlcpy(buf, "10/10", cap);
    } else {
        buf[0] = (char)('0' + live_cnt);
        buf[1] = '/';
        buf[2] = '1';
        buf[3] = '0';
        buf[4] = '\0';
    }
    z52_ui_strlcat(buf, zh ? "自定义" : " Custom", cap);
    return buf;
}

uint8_t z52_pcnnp_has_live(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    pcnnp_init_if_needed(st);
    return (__atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE) != 0u) ? 1u : 0u;
}

uint8_t z52_pcnnp_is_busy(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    pcnnp_init_if_needed(st);
    return (__atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&st->ipu.rollback_pending, __ATOMIC_ACQUIRE) != 0u) ? 1u : 0u;
}

const char *z52_pcnnp_restore_all_value(uint32_t lang, char *buf, uint32_t cap) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    pcnnp_init_if_needed(st);
    const int zh = (lang == FW_LANG_ZH);
    const uint32_t live_cnt = pcnnp_popcount_slots(
        __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE));
    if (live_cnt == 0u || !buf || cap < 8u) return "";
    if (live_cnt >= 10u) {
        z52_ui_strlcpy(buf, "10", cap);
    } else {
        buf[0] = (char)('0' + live_cnt);
        buf[1] = '\0';
    }
    z52_ui_strlcat(buf, zh ? "槽" : (live_cnt == 1u ? " slot" : " slots"), cap);
    return buf;
}

int z52_pcnnp_restore_all_action(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    pcnnp_init_if_needed(st);
    return pcnnp_restore_slots_request(st, ram, Z52_PCNNP_ALL_SLOTS_MASK);
}

static uint8_t pcnnp_slot_is_live(uint32_t slot) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    pcnnp_init_if_needed(st);
    return ((__atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE) & (1u << slot)) != 0u) ? 1u : 0u;
}

static const char *pcnnp_slot_value(uint32_t slot, uint32_t lang, char *buf, uint32_t cap) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    pcnnp_init_if_needed(st);
    const int zh = (lang == FW_LANG_ZH);
    if ((__atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE) & (1u << slot)) != 0u) {
        if (ram->slot_name[slot][0] != '\0') {
            z52_ui_strlcpy(buf, ram->slot_name[slot], cap);
            return buf;
        }
        return zh ? "已生效" : "LIVE";
    }
    return zh ? "内置" : "ROM";
}

static int pcnnp_slot_restore(uint32_t slot) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    pcnnp_init_if_needed(st);
    return pcnnp_restore_slots_request(st, ram, 1u << slot);
}

#define PCNNP_DEFINE_SLOT_UI(s) \
    uint8_t z52_pcnnp_slot_is_stock_##s(void) { return (uint8_t)(!pcnnp_slot_is_live(s##u)); } \
    const char *z52_pcnnp_slot_value_##s(uint32_t lang, char *buf, uint32_t cap) { \
        return pcnnp_slot_value(s##u, lang, buf, cap); \
    } \
    int z52_pcnnp_slot_restore_##s(void) { return pcnnp_slot_restore(s##u); }

PCNNP_DEFINE_SLOT_UI(0)
PCNNP_DEFINE_SLOT_UI(1)
PCNNP_DEFINE_SLOT_UI(2)
PCNNP_DEFINE_SLOT_UI(3)
PCNNP_DEFINE_SLOT_UI(4)
PCNNP_DEFINE_SLOT_UI(5)
PCNNP_DEFINE_SLOT_UI(6)
PCNNP_DEFINE_SLOT_UI(7)
PCNNP_DEFINE_SLOT_UI(8)
PCNNP_DEFINE_SLOT_UI(9)

void z52_pcnnp_load_before(uint64_t *regs) {
    if (!regs) return;
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    pcnnp_init_if_needed(st);
    for (uint32_t i = 0u; i < Z52_PCNNP_CALLS; ++i) {
        uint64_t free_key = 0ULL;
        if (__atomic_compare_exchange_n(&st->load_frame[i], &free_key, (uintptr_t)regs,
                                         0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            st->load_step_before[i] = z52_mmio_rd32((uintptr_t)FW_PCNNP_LOADER_STEP_VA);
            return;
        }
    }
}

void z52_pcnnp_load_after(uint64_t *regs) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    if (st->magic != Z52_PCNNP_MAGIC || st->version != Z52_PCNNP_VERSION) return;
    uint32_t before = FW_PCNNP_LOADER_STEP_DONE;
    for (uint32_t i = 0u; regs && i < Z52_PCNNP_CALLS; ++i) {
        if (__atomic_load_n(&st->load_frame[i], __ATOMIC_ACQUIRE) == (uintptr_t)regs) {
            before = st->load_step_before[i];
            __atomic_store_n(&st->load_frame[i], 0ULL, __ATOMIC_RELEASE);
            break;
        }
    }
    __atomic_add_fetch(&st->pcnnp_load_calls, 1u, __ATOMIC_RELAXED);
    if (before < FW_PCNNP_LOADER_STEP_DONE &&
        z52_mmio_rd32((uintptr_t)FW_PCNNP_LOADER_STEP_VA) == FW_PCNNP_LOADER_STEP_DONE)
        __atomic_add_fetch(&st->pcnnp_load_completed, 1u, __ATOMIC_RELAXED);
    else
        __atomic_add_fetch(&st->load_step_skips, 1u, __ATOMIC_RELAXED);
}

void z52_pcnnp_xm6_elf_before(uint64_t *regs) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    pcnnp_init_if_needed(st);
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
        (void)z52_pcnnp_apply_xm6_tables(st, pcnnp_selected_mode(st));
}
