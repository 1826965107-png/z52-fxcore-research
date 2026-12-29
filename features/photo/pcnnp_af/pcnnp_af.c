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

static inline uint32_t pcnnp_min_u32(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

static inline uint32_t pcnnp_add64(uint64_t a, uint64_t b, uint64_t *out) {
    if (b > UINT64_MAX - a) return 0u;
    *out = a + b;
    return 1u;
}

static uint32_t pcnnp_equal_bytes(
    const volatile uint8_t *a, const volatile uint8_t *b, uint32_t len) {
    uint32_t diff = 0u;
    for (uint32_t i = 0u; i < len; ++i) {
        diff |= (uint32_t)(a[i] ^ b[i]);
    }
    return diff == 0u ? 1u : 0u;
}

/* -------------------------------------------------------------------------
 * Feature state and persisted mode.
 * ------------------------------------------------------------------------- */

static uint32_t pcnnp_effective_xm6_mode(uint32_t mode) {
    return (mode == Z52_PCNNP_MODE_HIGH_SENS || mode == Z52_PCNNP_MODE_STRICT)
        ? mode : Z52_PCNNP_MODE_STOCK;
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
    st->version = Z52_PCNNP_VERSION;
    st->mode = Z52_PCNNP_MODE_STOCK;
    st->applied_mode = Z52_PCNNP_MODE_STOCK;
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

    /* Check both active tables (and .data.external.clone once XM6 crt0 has
     * populated it) before writing. */
    if (!a_eff || !v_eff || !a_cln || !v_cln ||
        (st->xm6_backup_ready &&
         (a_eff != st->xm6_animal_eff_va || v_eff != st->xm6_vehicle_eff_va))) {
        st->xm6_foreign = 1u;
        return 0u;
    }
    /* Invalidate A53 cache lines before reading DRAM that non-coherent XM6 may have updated. */
    xm6_sync_pair(a_eff, v_eff);
    xm6_sync_pair(a_cln, v_cln);
    const int clone_active = !xm6_is_zero(a_cln, v_cln);

    if (!st->xm6_backup_ready) {
        /* Cold boot before XM6 crt0 populates .data.external: defer without latching foreign. */
        if (xm6_is_zero(a_eff, v_eff)) return 0u;
        /* Warm wakeup / soft reload may retain our own High-Sens or Strict tables in DRAM while
         * Loader zeroes pcnnp_af state RAM: recognize any exact matching known profile pair. */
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
    /* Update .data.external.clone first so a concurrent XM6 crt0 restart
     * copies the new profile rather than reverting .data.external to prior. */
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
 * Engine B: Read-only SD / QSD2 PCNNP & Z8M1 container verification.
 * No NPU destination or DMA channel is ever touched.
 * ------------------------------------------------------------------------- */

static uint64_t pcnnp_rom_slot(uint32_t slot, uint32_t *cap) {
    if (slot >= FW_PCNNP_SLOT_COUNT) return 0ULL;
    const uintptr_t desc  = (uintptr_t)(FW_PCNNP_TABLE_VA + (uint64_t)slot * FW_PCNNP_TABLE_STRIDE);
    const uint64_t start  = z52_mmio_rd64(desc);
    const uint64_t end    = z52_mmio_rd64(desc + 8u);
    const uint32_t length = z52_mmio_rd32(desc + 16u);
    if (!fw_pcnnp_rom_matches(slot, start, end) ||
        (length != 0u && length != end - start)) return 0ULL;
    *cap = (uint32_t)(end - start);
    return start;
}

typedef struct pcnnp_source {
    char path[Z52_FILE_REF_FULL_MAX];
    uint32_t request;
    char drive;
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
        if (ca >= 'a' && ca <= 'z') ca = (char)(ca - ('a' - 'A'));
        if (cb >= 'a' && cb <= 'z') cb = (char)(cb - ('a' - 'A'));
        if (ca != cb) return 0u;
        if (ca == '\0') return 1u;
    }
    return 0u;
}

static uint32_t pcnnp_qsd2_path_eq(const volatile char *vfs_rel, const char *target_rel) {
    /* Strip optional "Q:" and leading separators on QSD2 entry to match fb_enum_qsd2(). */
    uint32_t off = 0u;
    if (vfs_rel[0] != '\0' && vfs_rel[1] == ':') off = 2u;
    while (off < Z52_QEMU_VFS_PATH_MAX && (vfs_rel[off] == '\\' || vfs_rel[off] == '/')) {
        off++;
    }
    if (off >= Z52_QEMU_VFS_PATH_MAX) return 0u;
    return pcnnp_path_eq_ci(vfs_rel + off, target_rel, Z52_QEMU_VFS_PATH_MAX - off);
}

/* Strictly confine model paths to "<drive>:\\Z52\\PCNNP\\<rel_path>" (including nested
 * subdirectories), rejecting traversal, drive prefixes, >127 B relative paths, and truncation. */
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
    if (scan_error(source->request)) return 0u;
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

/* Pin the volume and its mount generation at the user's explicit file pick. */
static int pcnnp_select_file_source(
    pcnnp_source_t *source,
    const char *rel_path,
    const char *short_rel_path,
    uint32_t request,
    char drive,
    uint32_t gen) {
    z52_mem_zero(source, sizeof(*source));
    source->request = request;
    source->drive = drive;
    source->generation = gen;
    source->fd = -1;
    if (!z52_pcnnp_build_model_path(source->path, (uint32_t)sizeof(source->path), drive, rel_path)) {
        return -1;
    }
    if (scan_error(request) || !(gen & 1u) || z52_fs_mount_gen(drive) != gen) return -1;
    if (drive == 'Q') {
        if (!pcnnp_pick_qsd2(source, source->path + 3u)) return 0;
        return (source->generation == gen && pcnnp_source_current(source)) ? 1 : -1;
    }
    int32_t rc = z52_fs_stat_size(source->path, &source->size);
    if (!pcnnp_source_current(source)) return -1;
    if (rc == Z52_FS_OK) return 1;
    /* FAT32 LFN open fallback: try ONLY confirmed 8.3 short_rel_path on the SAME locked volume. */
    if (rc == Z52_FS_ERR_STAT && short_rel_path && short_rel_path[0] != '\0' &&
        !pcnnp_path_eq_ci(short_rel_path, rel_path, Z52_PCNNP_REL_PATH_CAP)) {
        if (!z52_pcnnp_build_model_path(source->path, (uint32_t)sizeof(source->path), drive, short_rel_path)) {
            return -1;
        }
        if (scan_error(request) || z52_fs_mount_gen(drive) != gen) return -1;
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
        dst_cap == 0u || dst_cap > Z52_PCNNP_CHUNK_BYTES ||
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

/* Phase-2 NPU model loading hooks (Phase 1: strictly read-only no-ops).
 * Future NPU integration plugs quiesce + streaming DMA + cache clean here
 * without changing UI, file validation, or safety gates. */
uint32_t z52_pcnnp_npu_apply_verified(const z52_pcnnp_verified_model_t *verified) {
    (void)verified;
    return Z52_PCNNP_ERR_OK;
}

void z52_pcnnp_npu_restore_stock(void) {
    /* Phase 1 read-only: NPU DRAM is never modified. */
}

/* Resolve target ROM slot [0..9] from Z8M1 header, canonical SLOT0d.PCN name,
 * or raw PCNNP header scan across all 10 signed-off stock ROM descriptors. */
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

    /* Arbitrary filename: probe all 10 stock ROM descriptors to find the unique slot match. */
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

/* Stream-verify payload CRC (Z8M1) or stock equality + 16-byte tail-zero
 * padding (raw PCNNP), then verify EOF on the pinned source. */
static uint32_t check_model_body(
    pcnnp_source_t *src, const uint8_t *rom, const z52_pcnnp_model_t *m,
    uint32_t initial_n, int *stock) {
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    uint32_t crc = Z52_CRC32_INIT;
    uint32_t offset = 0u;
    uint32_t n = initial_n;
    const uint8_t *data = ram->header;
    *stock = !m->z8m1;
    for (;;) {
        if (m->z8m1) {
            uint32_t skip = offset ? 0u : Z52_PCNNP_Z8M1_HEADER_SIZE;
            crc = z52_crc32_update(crc, data + skip, n - skip);
        } else {
            if (*stock && !pcnnp_equal_bytes(data, rom + offset, n)) *stock = 0;
            const uint32_t used = m->end + m->payload;
            for (uint32_t i = used > offset ? used - offset : 0u; i < n; ++i) {
                if (data[i]) return Z52_PCNNP_ERR_BAD_PADDING;
            }
        }
        offset += n;
        if (offset == src->size) break;
        n = pcnnp_min_u32(src->size - offset, (uint32_t)sizeof(ram->chunk));
        const uint32_t rc = pcnnp_read_exact(src, ram->chunk, (uint32_t)sizeof(ram->chunk), n);
        if (rc) return rc;
        data = ram->chunk;
    }
    if (m->z8m1 && z52_crc32_final(crc) != m->expected_crc) return Z52_PCNNP_ERR_BAD_CRC;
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
    int found = pcnnp_select_file_source(&src, rel_path, short_rel, request, drive, gen);
    uint32_t slot = 0u;
    const int fn_slot = z52_pcnnp_parse_filename_slot(rel_path);
    if (fn_slot >= 0) slot = (uint32_t)fn_slot;

    uint32_t rc = Z52_PCNNP_ERR_IO_FAIL;
    z52_pcnnp_model_t model;
    z52_mem_zero(&model, sizeof(model));
    int stock = 0;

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
                        rc = check_model_body(&src, (const uint8_t *)(uintptr_t)rom_va, &model, n, &stock);
                    }
                }
            }
            if (pcnnp_source_close(&src)) rc = Z52_PCNNP_ERR_IO_FAIL;
        }
    }

    uint32_t stop = scan_error(request);
    if (stop) return stop;
    if (!(gen & 1u) || z52_fs_mount_gen(drive) != gen) return Z52_PCNNP_ERR_STALE_MOUNT;

    st->sd_slot = slot;
    const uint32_t bit = 1u << slot;
    if (!rc) {
        const z52_pcnnp_verified_model_t verified = {
            .drive = drive,
            .mount_gen = gen,
            .target_slot = slot,
            .is_z8m1 = model.z8m1,
            .is_stock_match = (uint32_t)(stock ? 1u : 0u),
            .header_end = model.end,
            .payload_bytes = model.payload,
            .total_bytes = model.total,
            .payload_crc32 = model.expected_crc,
            .path = src.path,
        };
        rc = z52_pcnnp_npu_apply_verified(&verified);
    }

    if (rc) {
        st->sd_reject_mask |= bit;
        st->sd_slot_err[slot] = (uint8_t)rc;
        st->last_error = rc;
    } else {
        st->sd_slot_bytes[slot] = model.total;
        st->sd_format_mask |= bit;
        if (model.z8m1) st->sd_crc_mask |= bit;
        if (stock) st->sd_stock_mask |= bit;
    }
    return scan_error(request);
}

/* Only the background task may consume a published request. */
void z52_pcnnp_scan_pending(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    uint32_t queued = Z52_PCNNP_QUEUED;
    if (!__atomic_compare_exchange_n(&st->sd_busy, &queued, Z52_PCNNP_RUNNING,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    const uint32_t request = st->sd_queued_request;
    uint32_t rc = verify_selected_file(st, request);
    if (rc) {
        clear_results(st);
        if (rc == Z52_PCNNP_ERR_RECORDING) st->sd_rec_skips++;
        st->last_error = rc;
    }
    st->sd_finished = request;
    __atomic_store_n(&st->sd_busy, 0u, __ATOMIC_RELEASE);
}

static const char *pcnnp_basename(const char *path) {
    if (!path) return "";
    const char *base = path;
    for (const char *p = path; *p != '\0'; ++p) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }
    return base;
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

    const char *dn = (ref->display_name[0] != '\0')
        ? pcnnp_basename(ref->display_name)
        : pcnnp_basename(open_rel);
    if (!dn || dn[0] == '\0') dn = pcnnp_basename(open_rel);
    z52_ui_strlcpy(disp_name, dn, disp_cap);
    return 1;
}

static void pcnnp_restore_stock_selection(
    volatile z52_pcnnp_af_state_t *st, z52_pcnnp_ram_t *ram) {
    if (__atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
        z52_pcnnp_notify_and_wait(500u);
    }
    uint32_t idle = 0u;
    if (!__atomic_compare_exchange_n(&st->sd_busy, &idle, Z52_PCNNP_PREPARING,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        /* Worker still draining slow I/O: signal cancel & restore without racing on state. */
        ram->selected_rel_path[0] = '\0';
        ram->selected_short_rel[0] = '\0';
        ram->selected_name[0] = '\0';
        __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
        z52_pcnnp_npu_restore_stock();
        return;
    }
    z52_mem_zero(ram->selected_rel_path, sizeof(ram->selected_rel_path));
    z52_mem_zero(ram->selected_short_rel, sizeof(ram->selected_short_rel));
    z52_mem_zero(ram->selected_name, sizeof(ram->selected_name));
    clear_results(st);
    st->last_error = 0u;
    st->sd_finished = 0u;
    st->sd_drive = 0u;
    st->sd_mount_gen = 0u;
    z52_pcnnp_npu_restore_stock();
    __atomic_store_n(&st->sd_busy, 0u, __ATOMIC_RELEASE);
}

static void request_file_scan_ref(
    volatile z52_pcnnp_af_state_t *st, const z52_file_ref_t *ref) {
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    if (__atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
        z52_pcnnp_notify_and_wait(500u);
    }
    uint32_t idle = 0u;
    if (!__atomic_compare_exchange_n(&st->sd_busy, &idle, Z52_PCNNP_PREPARING,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    clear_results(st);
    st->last_error = 0u;
    st->sd_slot = 0u;
    z52_mem_zero(ram->selected_rel_path, sizeof(ram->selected_rel_path));
    z52_mem_zero(ram->selected_short_rel, sizeof(ram->selected_short_rel));
    z52_mem_zero(ram->selected_name, sizeof(ram->selected_name));

    uint32_t req = __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
    st->sd_queued_request = req;

    uint32_t patch_gen = 0u;
    const char patch_drive = z52_pcnnp_patch_drive(&patch_gen);
    const char ref_drive = ref ? z52_browse_norm_drive(ref->drive) : '\0';
    st->sd_drive = (uint32_t)(uint8_t)patch_drive;
    st->sd_mount_gen = patch_gen;

    uint32_t rc = Z52_PCNNP_ERR_OK;
    if (z52_cam_is_recording()) {
        rc = Z52_PCNNP_ERR_RECORDING;
    } else if (!patch_drive || !(patch_gen & 1u) ||
               !ref || ref_drive != patch_drive ||
               ref->mount_gen != patch_gen ||
               z52_fs_mount_gen(patch_drive) != patch_gen) {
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
        if (!rc && z52_fs_mount_gen(patch_drive) != patch_gen) {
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
        return;
    }
    __atomic_store_n(&st->sd_busy, Z52_PCNNP_QUEUED, __ATOMIC_RELEASE);
    z52_pcnnp_notify_and_wait(Z52_PCNNP_SCAN_WAIT_MS);
}

/* -------------------------------------------------------------------------
 * Lifecycle, menu callbacks & ROM loader hooks.
 * ------------------------------------------------------------------------- */

void z52_pcnnp_init(void) {
    pcnnp_init_if_needed(z52_pcnnp_af_state());
}

void z52_pcnnp_tick(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    pcnnp_init_if_needed(st);
    pcnnp_sync_from_persist(st);
    uint32_t mode = pcnnp_effective_xm6_mode(pcnnp_selected_mode(st));
    if (__atomic_load_n(&st->xm6_reload_pending, __ATOMIC_ACQUIRE) ||
        (mode != st->applied_mode && !st->xm6_foreign)) {
        (void)z52_pcnnp_apply_xm6_tables(st, mode);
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

/* Ordered sensitivity bar steps (0=Strict, 1=Stock, 2=High-Sens) <-> SNOR mode. */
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
    (void)idx;
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    int zh = z52_ui_effective_lang() == FW_LANG_ZH;
    if (st->xm6_foreign) return zh ? "冲突" : "CONFLICT";
    if (st->persist_error) return zh ? "未保存" : "UNSAVED";
    return NULL;
}

/* ---- Declarative FilePicker Callback & Row 1 Value Formatter ---- */

z52_view_result_t z52_pcnnp_model_on_pick(
    uint32_t idx, const z52_file_ref_t *ref, const void *user_ctx) {
    (void)idx;
    (void)user_ctx;
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    pcnnp_init_if_needed(st);

    if (!ref) {
        pcnnp_restore_stock_selection(st, ram);
    } else {
        request_file_scan_ref(st, ref);
    }

    z52_view_result_t res = {0};
    res.op = Z52_VIEW_RES_POP;
    res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
    return res;
}

const char *z52_pcnnp_model_row_value(uint32_t lang, char *buf, uint32_t cap) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    pcnnp_init_if_needed(st);
    const int zh = (lang == FW_LANG_ZH);
    if (__atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE)) {
        return zh ? "校验中" : "Checking";
    }
    if (!st->sd_finished) {
        return zh ? "内置默认" : "Stock";
    }
    if (st->last_error == Z52_PCNNP_ERR_RECORDING) return zh ? "录制中" : "REC";
    if (st->last_error == Z52_PCNNP_ERR_CANCELLED) return zh ? "已取消" : "Cancel";
    if (st->last_error == Z52_PCNNP_ERR_STALE_MOUNT ||
        st->sd_drive == 0u || !(st->sd_mount_gen & 1u) ||
        z52_fs_mount_gen((char)st->sd_drive) != st->sd_mount_gen) {
        return zh ? "卡已变更" : "Card Changed";
    }
    if (ram->selected_name[0] == '\0') {
        return st->last_error ? (zh ? "无效路径" : "Invalid") : (zh ? "内置默认" : "Stock");
    }
    z52_ui_format_name(ram->selected_name, buf, cap, 16u, 1);
    if (st->sd_reject_mask || st->last_error) {
        z52_ui_strlcat(buf, zh ? "(失败)" : " (FAIL)", cap);
    } else if (st->sd_crc_mask) {
        z52_ui_strlcat(buf, "(CRC OK)", cap);
    } else if (st->sd_stock_mask) {
        z52_ui_strlcat(buf, zh ? "(内置)" : " (Stock)", cap);
    } else if (st->sd_format_mask) {
        z52_ui_strlcat(buf, zh ? "(通过)" : " (OK)", cap);
    }
    return buf;
}

/* ABI v3 call trampolines pass the same stack frame to both callbacks.
 * Store the address as an opaque key only. A full table drops the sample. */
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

/* Slot 79 has one physical site. Defer refresh until all nested loads have
 * returned, regardless of which CPU handles each return. */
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
