#include "z52_loader.h"
#include "z52_fs.h"
#include "z52_gate.h"
#include "z52_persist.h"
#include "z52_rtos.h"

/* Generated sparse logical slot table is MANDATORY for building the resident loader.
 * Never fall back to allowing all 128 IDs if the generated header is absent or malformed. */
#include "z52_loader_slots_gen.h"

#ifndef Z52_RAM_LOADER_STACK_VA
#  error "gen/z52_memory_map_gen.h must define Z52_RAM_LOADER_STACK_VA"
#endif
#ifndef Z52_RAM_LOADER_STACK_SIZE
#  error "gen/z52_memory_map_gen.h must define Z52_RAM_LOADER_STACK_SIZE"
#endif
_Static_assert(Z52_RAM_LOADER_STACK_SIZE >= 4096u,
               "Z52_RAM_LOADER_STACK_SIZE must be at least 4 KiB");

#ifndef Z52_LOADER_SLOTS_GEN_H
#  error "gen/z52_loader_slots_gen.h is required to build runtime/core/z52_loader.c"
#endif
#ifndef Z52_LOADER_VALID_SLOT_MASK_LO
#  error "gen/z52_loader_slots_gen.h must define Z52_LOADER_VALID_SLOT_MASK_LO"
#endif
#ifndef Z52_LOADER_VALID_SLOT_MASK_HI
#  error "gen/z52_loader_slots_gen.h must define Z52_LOADER_VALID_SLOT_MASK_HI"
#endif
#ifndef Z52_LOADER_BEFORE_ONLY_MASK_LO
#  error "gen/z52_loader_slots_gen.h must define Z52_LOADER_BEFORE_ONLY_MASK_LO"
#endif
#ifndef Z52_LOADER_BEFORE_ONLY_MASK_HI
#  error "gen/z52_loader_slots_gen.h must define Z52_LOADER_BEFORE_ONLY_MASK_HI"
#endif
#ifndef Z52_LOADER_ACTIVE_SLOT_COUNT
#  error "gen/z52_loader_slots_gen.h must define Z52_LOADER_ACTIVE_SLOT_COUNT"
#endif

_Static_assert(Z52_LOADER_ACTIVE_SLOT_COUNT > 0u &&
               Z52_LOADER_ACTIVE_SLOT_COUNT <= Z52_LOADER_MAX_SLOTS,
               "Z52_LOADER_ACTIVE_SLOT_COUNT out of bounds");
_Static_assert((Z52_LOADER_VALID_SLOT_MASK_LO | Z52_LOADER_VALID_SLOT_MASK_HI) != 0ULL,
               "Z52_LOADER_VALID_SLOT_MASK cannot be zero");
_Static_assert((Z52_LOADER_BEFORE_ONLY_MASK_LO & ~Z52_LOADER_VALID_SLOT_MASK_LO) == 0ULL &&
               (Z52_LOADER_BEFORE_ONLY_MASK_HI & ~Z52_LOADER_VALID_SLOT_MASK_HI) == 0ULL,
               "Z52_LOADER_BEFORE_ONLY_MASK must be a subset of Z52_LOADER_VALID_SLOT_MASK");

/* Build-time patched .rodata loader_id (strictly non-zero in built eg2270_loader.bi). */
#ifndef Z52_LOADER_ID_VALUE
#define Z52_LOADER_ID_VALUE 0u
#endif
__attribute__((used, aligned(4)))
const volatile uint32_t z52_loader_id_const = Z52_LOADER_ID_VALUE;

/* Build-time profile & capabilities in .rodata (release=0 default, debug=1). */
#ifndef Z52_LOADER_PROFILE_VALUE
#define Z52_LOADER_PROFILE_VALUE Z52_LOADER_PROFILE_RELEASE
#endif
#ifndef Z52_LOADER_CAPS_VALUE
#define Z52_LOADER_CAPS_VALUE (Z52_LOADER_CAP_SINGLE_ENTRY | Z52_LOADER_CAP_MOUNT_GEN)
#endif
__attribute__((used, aligned(4)))
const volatile uint32_t z52_loader_profile_const = Z52_LOADER_PROFILE_VALUE;
__attribute__((used, aligned(4)))
const volatile uint32_t z52_loader_caps_const = Z52_LOADER_CAPS_VALUE;

/* Probe timing (z52_gate_poll runs at ~140 Hz in LiveView on 0x41013668 only).
 * Physical SD slots probe immediately once both mount_gen[slot] is odd
 * (fw_sd_mount_set_state(..., 4)) and FW_SD_SLOT_INIT_DONE_VA[slot] != 0
 * (stock boot card-init lock released at 0x40878EA4). Tick 1 performs lazy RAM
 * init only; tick 2+ (~7 ms) loads immediately when any volume is ready. */
#define Z52_LOADER_MIN_BOOT_TICKS       2u    /* tick 1 = lazy init; tick 2+ = immediate ready-edge probe */
#define Z52_LOADER_RETRY_TICKS          14u   /* retry transient NO_FILE / READ_ERR every ~0.1 s */
#define Z52_LOADER_TIMEOUT_TICKS        4200u /* ~30 s timeout when no volume ever comes online */
#define Z52_LOADER_NO_FILE_MAX_RETRIES   10u   /* ~1 s grace after mount (new mount_gen still re-triggers immediately) */
#define Z52_LOADER_READ_ERR_MAX_RETRIES  15u   /* ~1.5 s grace for transient card-busy read errors */
#define Z52_LOADER_MAGIC_INITING         0x494E4954u /* "INIT": transient SMP init sentinel */
#define Z52_LOADER_WORKER_TICK_PACE_MS   10u   /* Steady-state tick cadence cap (~100 Hz) */
#define Z52_LOADER_WORKER_IDLE_WAIT_MS   100u  /* Idle wait timeout in wait_signal_ms */

static inline void loader_dmb_ishst(void) {
#if defined(__aarch64__)
    __asm__ volatile("dmb ishst" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

static inline z52_loader_ram_t *loader_ram(void) {
    return (z52_loader_ram_t *)(uintptr_t)Z52_RAM_LOADER_VA;
}

static inline int loader_slot_is_valid(uint32_t slot_id) {
    if (slot_id >= Z52_LOADER_MAX_SLOTS) {
        return 0;
    }
    uint64_t word = (slot_id < 64u) ? Z52_LOADER_VALID_SLOT_MASK_LO : Z52_LOADER_VALID_SLOT_MASK_HI;
    return ((word >> (slot_id & 63u)) & 1ULL) != 0ULL;
}

static inline int loader_slot_is_before_only(uint32_t slot_id) {
    if (slot_id >= Z52_LOADER_MAX_SLOTS) {
        return 0;
    }
    uint64_t word = (slot_id < 64u) ? Z52_LOADER_BEFORE_ONLY_MASK_LO : Z52_LOADER_BEFORE_ONLY_MASK_HI;
    return ((word >> (slot_id & 63u)) & 1ULL) != 0ULL;
}

/*
 * Passive SD mount-state tracking service (0 logical slots; intercepts all 6 BL sites of
 * fw_sd_mount_set_state @ 0x4088C364 in the single-threaded storage management RTOS task).
 *
 * Invariant:
 *   - Odd  mount_gen[slot] (1, 3, 5, ...) => slot is currently mounted (state == 4).
 *   - Even mount_gen[slot] (0, 2, 4, ...) => slot is unmounted / transitioning.
 *   - Never invokes any patch callback or FS I/O; 100% stock passthrough even when loaded=0.
 */
void z52_loader_sd_mount_trampoline(void *mount_obj, uint32_t new_state) {
    z52_loader_ram_t *ram = loader_ram();
    uint32_t slot = 2u;
    if (mount_obj) {
        slot = *(const volatile uint32_t *)mount_obj;
    }

    if (slot < 2u && new_state != 4u) {
        uint32_t g = __atomic_load_n(&ram->mount_gen[slot], __ATOMIC_RELAXED);
        if ((g & 1u) != 0u) {
            uint32_t next_even = g + 1u;
            if (next_even == 0u) {
                next_even = 2u;
            }
            __atomic_store_n(&ram->mount_gen[slot], next_even, __ATOMIC_RELEASE);
            uint32_t mask = __atomic_load_n(&ram->mounted_mask, __ATOMIC_RELAXED) & ~(1u << slot);
            __atomic_store_n(&ram->mounted_mask, mask, __ATOMIC_RELEASE);
            loader_dmb_ishst();
        }
    }

    fw_sd_mount_set_state(mount_obj, new_state);

    if (slot < 2u && new_state == 4u) {
        uint32_t g = __atomic_load_n(&ram->mount_gen[slot], __ATOMIC_RELAXED);
        if ((g & 1u) == 0u) {
            uint32_t next_odd = g + 1u;
            __atomic_store_n(&ram->mount_gen[slot], next_odd, __ATOMIC_RELEASE);
            uint32_t mask = __atomic_load_n(&ram->mounted_mask, __ATOMIC_RELAXED) | (1u << slot);
            __atomic_store_n(&ram->mounted_mask, mask, __ATOMIC_RELEASE);
            loader_dmb_ishst();
        }
    }
}

/* Strong override of z52_fs.c weak hook for physical slots 0 ('A') and 1 ('B'). */
uint32_t z52_loader_get_mount_gen(uint32_t slot) {
    if (slot >= 2u) {
        return 0u;
    }
    return __atomic_load_n(&loader_ram()->mount_gen[slot], __ATOMIC_ACQUIRE);
}

/* Pure-RO 8-bit IEEE 802.3 CRC32 table (1 KiB .rodata; ~8x faster than bitwise loop) */
static const uint32_t k_loader_crc32_tbl[256] = {
    0x00000000u, 0x77073096u, 0xee0e612cu, 0x990951bau, 0x076dc419u, 0x706af48fu, 0xe963a535u, 0x9e6495a3u,
    0x0edb8832u, 0x79dcb8a4u, 0xe0d5e91eu, 0x97d2d988u, 0x09b64c2bu, 0x7eb17cbdu, 0xe7b82d07u, 0x90bf1d91u,
    0x1db71064u, 0x6ab020f2u, 0xf3b97148u, 0x84be41deu, 0x1adad47du, 0x6ddde4ebu, 0xf4d4b551u, 0x83d385c7u,
    0x136c9856u, 0x646ba8c0u, 0xfd62f97au, 0x8a65c9ecu, 0x14015c4fu, 0x63066cd9u, 0xfa0f3d63u, 0x8d080df5u,
    0x3b6e20c8u, 0x4c69105eu, 0xd56041e4u, 0xa2677172u, 0x3c03e4d1u, 0x4b04d447u, 0xd20d85fdu, 0xa50ab56bu,
    0x35b5a8fau, 0x42b2986cu, 0xdbbbc9d6u, 0xacbcf940u, 0x32d86ce3u, 0x45df5c75u, 0xdcd60dcfu, 0xabd13d59u,
    0x26d930acu, 0x51de003au, 0xc8d75180u, 0xbfd06116u, 0x21b4f4b5u, 0x56b3c423u, 0xcfba9599u, 0xb8bda50fu,
    0x2802b89eu, 0x5f058808u, 0xc60cd9b2u, 0xb10be924u, 0x2f6f7c87u, 0x58684c11u, 0xc1611dabu, 0xb6662d3du,
    0x76dc4190u, 0x01db7106u, 0x98d220bcu, 0xefd5102au, 0x71b18589u, 0x06b6b51fu, 0x9fbfe4a5u, 0xe8b8d433u,
    0x7807c9a2u, 0x0f00f934u, 0x9609a88eu, 0xe10e9818u, 0x7f6a0dbbu, 0x086d3d2du, 0x91646c97u, 0xe6635c01u,
    0x6b6b51f4u, 0x1c6c6162u, 0x856530d8u, 0xf262004eu, 0x6c0695edu, 0x1b01a57bu, 0x8208f4c1u, 0xf50fc457u,
    0x65b0d9c6u, 0x12b7e950u, 0x8bbeb8eau, 0xfcb9887cu, 0x62dd1ddfu, 0x15da2d49u, 0x8cd37cf3u, 0xfbd44c65u,
    0x4db26158u, 0x3ab551ceu, 0xa3bc0074u, 0xd4bb30e2u, 0x4adfa541u, 0x3dd895d7u, 0xa4d1c46du, 0xd3d6f4fbu,
    0x4369e96au, 0x346ed9fcu, 0xad678846u, 0xda60b8d0u, 0x44042d73u, 0x33031de5u, 0xaa0a4c5fu, 0xdd0d7cc9u,
    0x5005713cu, 0x270241aau, 0xbe0b1010u, 0xc90c2086u, 0x5768b525u, 0x206f85b3u, 0xb966d409u, 0xce61e49fu,
    0x5edef90eu, 0x29d9c998u, 0xb0d09822u, 0xc7d7a8b4u, 0x59b33d17u, 0x2eb40d81u, 0xb7bd5c3bu, 0xc0ba6cadu,
    0xedb88320u, 0x9abfb3b6u, 0x03b6e20cu, 0x74b1d29au, 0xead54739u, 0x9dd277afu, 0x04db2615u, 0x73dc1683u,
    0xe3630b12u, 0x94643b84u, 0x0d6d6a3eu, 0x7a6a5aa8u, 0xe40ecf0bu, 0x9309ff9du, 0x0a00ae27u, 0x7d079eb1u,
    0xf00f9344u, 0x8708a3d2u, 0x1e01f268u, 0x6906c2feu, 0xf762575du, 0x806567cbu, 0x196c3671u, 0x6e6b06e7u,
    0xfed41b76u, 0x89d32be0u, 0x10da7a5au, 0x67dd4accu, 0xf9b9df6fu, 0x8ebeeff9u, 0x17b7be43u, 0x60b08ed5u,
    0xd6d6a3e8u, 0xa1d1937eu, 0x38d8c2c4u, 0x4fdff252u, 0xd1bb67f1u, 0xa6bc5767u, 0x3fb506ddu, 0x48b2364bu,
    0xd80d2bdau, 0xaf0a1b4cu, 0x36034af6u, 0x41047a60u, 0xdf60efc3u, 0xa867df55u, 0x316e8eefu, 0x4669be79u,
    0xcb61b38cu, 0xbc66831au, 0x256fd2a0u, 0x5268e236u, 0xcc0c7795u, 0xbb0b4703u, 0x220216b9u, 0x5505262fu,
    0xc5ba3bbeu, 0xb2bd0b28u, 0x2bb45a92u, 0x5cb36a04u, 0xc2d7ffa7u, 0xb5d0cf31u, 0x2cd99e8bu, 0x5bdeae1du,
    0x9b64c2b0u, 0xec63f226u, 0x756aa39cu, 0x026d930au, 0x9c0906a9u, 0xeb0e363fu, 0x72076785u, 0x05005713u,
    0x95bf4a82u, 0xe2b87a14u, 0x7bb12baeu, 0x0cb61b38u, 0x92d28e9bu, 0xe5d5be0du, 0x7cdcefb7u, 0x0bdbdf21u,
    0x86d3d2d4u, 0xf1d4e242u, 0x68ddb3f8u, 0x1fda836eu, 0x81be16cdu, 0xf6b9265bu, 0x6fb077e1u, 0x18b74777u,
    0x88085ae6u, 0xff0f6a70u, 0x66063bcau, 0x11010b5cu, 0x8f659effu, 0xf862ae69u, 0x616bffd3u, 0x166ccf45u,
    0xa00ae278u, 0xd70dd2eeu, 0x4e048354u, 0x3903b3c2u, 0xa7672661u, 0xd06016f7u, 0x4969474du, 0x3e6e77dbu,
    0xaed16a4au, 0xd9d65adcu, 0x40df0b66u, 0x37d83bf0u, 0xa9bcae53u, 0xdebb9ec5u, 0x47b2cf7fu, 0x30b5ffe9u,
    0xbdbdf21cu, 0xcabac28au, 0x53b39330u, 0x24b4a3a6u, 0xbad03605u, 0xcdd70693u, 0x54de5729u, 0x23d967bfu,
    0xb3667a2eu, 0xc4614ab8u, 0x5d681b02u, 0x2a6f2b94u, 0xb40bbe37u, 0xc30c8ea1u, 0x5a05df1bu, 0x2d02ef8du,
};

static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len) {
    for (uint32_t i = 0u; i < len; i++) {
        crc = (crc >> 8u) ^ k_loader_crc32_tbl[(crc ^ (uint32_t)buf[i]) & 0xFFu];
    }
    return crc;
}

/*
 * ARMv8-A SMP dual-view W^X cache coherency:
 *   Clean D-cache to PoU over [va_rw, va_rw + len), then broadcast
 *   Inner-Shareable I-cache invalidation across all 4 Cortex-A53 cores.
 */
static void z52_sync_icache_alias(uintptr_t va_rw, uint32_t len) {
#if defined(__aarch64__)
    uint64_t ctr = 0ULL;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uintptr_t dline = (uintptr_t)4u << ((ctr >> 16) & 0xFu);
    if (dline == 0u) dline = 64u;

    uintptr_t p   = va_rw & ~(dline - 1u);
    uintptr_t end = va_rw + (uintptr_t)len;
    while (p < end) {
        __asm__ volatile("dc cvau, %0" :: "r"(p) : "memory");
        p += dline;
    }
    __asm__ volatile(
        "dsb ish\n"
        "ic ialluis\n"
        "dsb ish\n"
        "isb\n"
        ::: "memory"
    );
#else
    (void)va_rw;
    (void)len;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static void loader_clear_registrations(z52_loader_ram_t *ram) {
    __atomic_store_n(&ram->st.loaded, 0u, __ATOMIC_RELEASE);
    loader_dmb_ishst();

    ram->st.source           = Z52_LOADER_SRC_NONE;
    ram->st.patch_crc32      = 0u;
    ram->st.patch_size       = 0u;
    ram->st.feature_mask     = 0u;
    ram->st.tick_count       = 0u;
    ram->st.hook_count       = 0u;
    ram->patch_mount_gen     = 0u;
    ram->patch_drive         = 0u;
    ram->api.patch_mount_gen = 0u;
    ram->api.patch_drive     = 0u;

    for (uint32_t i = 0u; i < Z52_LOADER_MAX_TICKS; i++) {
        ram->ticks[i] = NULL;
    }
    for (uint32_t s = 0u; s < Z52_LOADER_MAX_SLOTS; s++) {
        ram->hooks[s][0] = NULL;
        ram->hooks[s][1] = NULL;
    }
    loader_dmb_ishst();
}

/*
 * Initialize Loader RAM fields on first tick/call WITHOUT clobbering mount_gen[2] or
 * mounted_mask (which may already have been updated by the storage task via
 * z52_loader_sd_mount_trampoline before the first periodic tick runs).
 * SMP-safe via atomic magic sentinel CAS.
 *
 * When wait_if_initing == 0 (called from z52_loader_tick on 0x41013668), returns 0
 * immediately if another task is mid-init — preventing single-CPU strict-priority
 * preemption livelock on TOPPERS-FMP.
 */
static int loader_init_ram_if_needed(z52_loader_ram_t *ram, int wait_if_initing) {
    for (;;) {
        uint32_t cur = __atomic_load_n(&ram->st.magic, __ATOMIC_ACQUIRE);
        if (cur == Z52_LOADER_MAGIC) {
            return 1;
        }
        if (cur == Z52_LOADER_MAGIC_INITING) {
            if (!wait_if_initing) {
                return 0;
            }
            z52_rtos_sleep_ms(1u);
            continue;
        }
        if (__atomic_compare_exchange_n(&ram->st.magic, &cur, Z52_LOADER_MAGIC_INITING, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            break;
        }
    }
    uint8_t *st_raw = (uint8_t *)&ram->st;
    for (uint32_t i = (uint32_t)offsetof(z52_loader_state_t, abi_version);
         i < sizeof(z52_loader_state_t); i++) {
        st_raw[i] = 0u;
    }
    for (uint32_t i = 0u; i < Z52_LOADER_MAX_TICKS; i++) {
        ram->ticks[i] = NULL;
    }
    for (uint32_t s = 0u; s < Z52_LOADER_MAX_SLOTS; s++) {
        ram->hooks[s][0] = NULL;
        ram->hooks[s][1] = NULL;
    }
    uint8_t *api_raw = (uint8_t *)&ram->api;
    for (uint32_t i = 0u; i < sizeof(z52_loader_api_t); i++) {
        api_raw[i] = 0u;
    }
    ram->no_file_retries       = 0u;
    ram->read_err_retries      = 0u;
    ram->load_in_progress      = 0u;
    ram->last_probe_gen[0]     = 0u;
    ram->last_probe_gen[1]     = 0u;
    ram->patch_mount_gen       = 0u;
    ram->patch_drive           = 0u;
    ram->qsd_probe_gen         = 0u;
    ram->next_probe_tick       = 0u;
    ram->worker_tid            = 0;
    ram->worker_state          = Z52_LOADER_WORKER_IDLE;
    ram->worker_waiting        = 0u;
    ram->work_pending          = 0u;
    ram->worker_passes         = 0u;
    ram->worker_tick_runs      = 0u;
    ram->worker_sync_fallbacks = 0u;
    ram->worker_reserved       = 0u;

    uint32_t lid  = z52_loader_id_const;
    uint32_t prof = z52_loader_profile_const;
    uint32_t caps = z52_loader_caps_const;

    ram->st.abi_version  = Z52_LOADER_ABI_VERSION;
    ram->st.profile      = prof;
    ram->st.last_status  = Z52_LOADER_ST_IDLE;
    ram->st.loader_id    = lid;
    ram->st.active_slots = Z52_LOADER_ACTIVE_SLOT_COUNT;

    ram->api.abi_version         = Z52_LOADER_ABI_VERSION;
    ram->api.struct_size         = (uint32_t)sizeof(z52_loader_api_t);
    ram->api.loader_id           = lid;
    ram->api.hook_slot_count     = Z52_LOADER_ACTIVE_SLOT_COUNT;
    ram->api.capabilities        = caps;
    ram->api.profile             = prof;
    ram->api.patch_mount_gen     = 0u;
    ram->api.patch_drive         = 0u;
    ram->api.slot_valid_mask[0]  = Z52_LOADER_VALID_SLOT_MASK_LO;
    ram->api.slot_valid_mask[1]  = Z52_LOADER_VALID_SLOT_MASK_HI;
    ram->api.before_only_mask[0] = Z52_LOADER_BEFORE_ONLY_MASK_LO;
    ram->api.before_only_mask[1] = Z52_LOADER_BEFORE_ONLY_MASK_HI;
    ram->api.register_tick       = z52_loader_register_tick;
    ram->api.register_hook       = z52_loader_register_hook;
    ram->api.persist_get         = z52_persist_get_field;
    ram->api.persist_set         = z52_persist_set_field;
    ram->api.osd_acquire         = z52_osd_acquire;
    ram->api.osd_fill_box        = z52_osd_fill_box;
    ram->api.osd_clear_rect      = z52_osd_clear_rect;
    ram->api.osd_draw_text_2x    = z52_osd_draw_text_2x;
    ram->api.fs_read_file        = z52_fs_read_file;
    ram->api.fs_write_file       = z52_fs_write_file;
    ram->api.fs_exists           = z52_fs_exists;
    ram->api.fs_mount_gen        = z52_fs_mount_gen;
    ram->api.fs_read_file_gen    = z52_fs_read_file_gen;
    ram->api.fs_write_file_gen   = z52_fs_write_file_gen;
    ram->api.dcache_clean        = z52_fs_dcache_clean;
    ram->api.state_ram_va        = Z52_STATE_RAM_VA;

    loader_dmb_ishst();
    __atomic_store_n(&ram->st.magic, Z52_LOADER_MAGIC, __ATOMIC_RELEASE);
    return 1;
}

static char hex_nibble(uint32_t v) {
    v &= 0xFu;
    return (char)(v < 10u ? ('0' + v) : ('A' + (v - 10u)));
}

static uint32_t append_str(char *dst, uint32_t pos, uint32_t cap, const char *s) {
    while (*s != '\0' && pos + 1u < cap) {
        dst[pos++] = *s++;
    }
    return pos;
}

static uint32_t append_hex32(char *dst, uint32_t pos, uint32_t cap, uint32_t val, uint32_t digits) {
    for (uint32_t i = digits; i > 0u && pos + 1u < cap; i--) {
        dst[pos++] = hex_nibble(val >> ((i - 1u) * 4u));
    }
    return pos;
}

static void write_wl_log(char drive, uint32_t locked_gen, uint32_t status, const z52_wl_header_t *hdr) {
    if (drive != 'A' && drive != 'B') {
        return;
    }
    char line[96];
    uint32_t p = 0u;
    p = append_str(line, p, sizeof(line), "WL52 S=");
    p = append_hex32(line, p, sizeof(line), status, 2u);
    p = append_str(line, p, sizeof(line), " ABI=");
    p = append_hex32(line, p, sizeof(line), Z52_LOADER_ABI_VERSION, 4u);
    p = append_str(line, p, sizeof(line), " CODE=");
    p = append_hex32(line, p, sizeof(line), hdr ? hdr->code_size : 0u, 8u);
    p = append_str(line, p, sizeof(line), " DATA=");
    p = append_hex32(line, p, sizeof(line), hdr ? hdr->data_size : 0u, 8u);
    p = append_str(line, p, sizeof(line), " CRC=");
    p = append_hex32(line, p, sizeof(line), hdr ? hdr->crc32 : 0u, 8u);
    p = append_str(line, p, sizeof(line), "\r\n");
    line[p] = '\0';
    (void)z52_fs_write_file_gen(drive, locked_gen, "Z52\\WL.LOG", line, p);
}

int z52_loader_register_tick(z52_tick_cb_t fn) {
    z52_loader_ram_t *ram = loader_ram();
    (void)loader_init_ram_if_needed(ram, 1);
    if (!fn || ram->st.tick_count >= Z52_LOADER_MAX_TICKS) {
        return -1;
    }
    ram->ticks[ram->st.tick_count] = fn;
    loader_dmb_ishst();
    ram->st.tick_count++;
    return 0;
}

int z52_loader_register_hook(uint32_t slot_id, uint32_t stage, z52_hook_cb_t fn) {
    z52_loader_ram_t *ram = loader_ram();
    (void)loader_init_ram_if_needed(ram, 1);
    if (!fn || !loader_slot_is_valid(slot_id) || stage > Z52_HOOK_STAGE_AFTER) {
        return -1;
    }
    if (stage == Z52_HOOK_STAGE_AFTER && loader_slot_is_before_only(slot_id)) {
        return -1;
    }
    /* Loader v3 single-entry contract: duplicate registration on the same (slot, stage) is rejected. */
    if (ram->hooks[slot_id][stage] != NULL) {
        return -1;
    }
    ram->hooks[slot_id][stage] = fn;
    loader_dmb_ishst();
    ram->st.hook_count++;
    return 0;
}

void z52_loader_dispatch_hook(uint32_t slot_id, uint32_t stage, uint64_t *regs) {
    z52_loader_ram_t *ram = loader_ram();
    if (ram->st.magic != Z52_LOADER_MAGIC ||
        __atomic_load_n(&ram->st.loaded, __ATOMIC_ACQUIRE) == 0u) {
        return;
    }
    if (!loader_slot_is_valid(slot_id) || stage > Z52_HOOK_STAGE_AFTER) {
        return;
    }
    if (stage == Z52_HOOK_STAGE_AFTER && loader_slot_is_before_only(slot_id)) {
        return;
    }
    z52_hook_cb_t cb = ram->hooks[slot_id][stage];
    if (cb) {
        cb(regs);
    }
}

static uint32_t validate_header(const z52_wl_header_t *hdr, uint32_t total_file_size) {
    if (hdr->magic != Z52_WL_MAGIC) {
        return Z52_LOADER_ST_BAD_HDR;
    }
    if (hdr->abi_version != Z52_LOADER_ABI_VERSION) {
        return Z52_LOADER_ST_BAD_ABI;
    }
    uint32_t expected_id = z52_loader_id_const;
    if (hdr->loader_id == 0u || expected_id == 0u || hdr->loader_id != expected_id) {
        return Z52_LOADER_ST_BAD_ID;
    }
    if (hdr->load_va != Z52_WL_LOAD_VA || hdr->data_va != Z52_WL_DATA_VA) {
        return Z52_LOADER_ST_BAD_HDR;
    }
    if (hdr->code_size == 0u || hdr->code_size > Z52_WL_CODE_MAX || (hdr->code_size & 3u) != 0u) {
        return Z52_LOADER_ST_BAD_HDR;
    }
    /* Loader v3 strictly enforces Pure-RO WL.PATCH (data_size == 0, bss_size == 0). */
    if (hdr->data_size != 0u || hdr->bss_size != 0u) {
        return Z52_LOADER_ST_BAD_HDR;
    }
    if (hdr->entry_va < hdr->load_va ||
        hdr->entry_va >= hdr->load_va + hdr->code_size ||
        (hdr->entry_va & 3u) != 0u) {
        return Z52_LOADER_ST_BAD_HDR;
    }
    uint64_t expected_sz = (uint64_t)sizeof(z52_wl_header_t) + (uint64_t)hdr->code_size;
    if (expected_sz > (uint64_t)Z52_WL_FILE_MAX || (uint64_t)total_file_size != expected_sz) {
        return Z52_LOADER_ST_BAD_HDR;
    }
    return Z52_LOADER_ST_OK;
}

static int loader_skip_requested_on_drive(char drive) {
    if (z52_fs_exists_on_drive(drive, "Z52\\WL.SKIP")) return 1;
    if (z52_fs_exists_on_drive(drive, "Z52\\WL~1.SKI")) return 1;
    if (z52_fs_exists_on_drive(drive, "Z52\\WL.SKI")) return 1;
    return 0;
}

static const char *loader_find_patch_path_on_drive(char drive) {
    /* Try exFAT long filename first, then FAT32 8.3 short-filename fallbacks strictly on `drive`. */
    if (z52_fs_exists_on_drive(drive, "Z52\\WL.PATCH")) return "Z52\\WL.PATCH";
    if (z52_fs_exists_on_drive(drive, "Z52\\WL~1.PAT")) return "Z52\\WL~1.PAT";
    if (z52_fs_exists_on_drive(drive, "Z52\\WL.PAT")) return "Z52\\WL.PAT";
    return NULL;
}

static uint32_t loader_try_load_locked(z52_loader_ram_t *ram) {
    if (ram->st.done != 0u) {
        return ram->st.last_status;
    }

    /*
     * 1. Lock a single source drive & odd mount generation in priority order: 'Q' -> 'A' -> 'B'.
     *    Within each drive, check WL.SKIP (plus FAT32 8.3 fallbacks) BEFORE WL.PATCH (plus 8.3
     *    fallbacks) so another card's skip/short-name can never hijack or mask this volume.
     */
    const char probe_order[3] = { 'Q', 'A', 'B' };
    char locked_drive = 0;
    uint32_t locked_gen = 0u;
    const char *patch_path = NULL;
    int any_online = 0;

    for (uint32_t i = 0u; i < 3u; i++) {
        char drv = probe_order[i];
        uint32_t g = z52_fs_mount_gen(drv);
        if ((g & 1u) == 0u) {
            continue;
        }
        if (drv != 'Q' && !z52_fs_slot_init_done((drv == 'B') ? 1u : 0u)) {
            continue;
        }
        any_online = 1;
        /* Prune cards without a Z52 directory in 1 RPC instead of 6 file_exists probes. */
        if (!z52_fs_dir_exists_on_drive(drv, "Z52")) {
            continue;
        }
        if (loader_skip_requested_on_drive(drv)) {
            if (z52_fs_mount_gen(drv) != g) {
                continue;
            }
            ram->st.source      = Z52_LOADER_SRC_SKIPPED;
            ram->st.last_status = Z52_LOADER_ST_SKIPPED;
            ram->st.done        = 1u;
            return Z52_LOADER_ST_SKIPPED;
        }
        const char *cand = loader_find_patch_path_on_drive(drv);
        if (cand) {
            if (z52_fs_mount_gen(drv) != g) {
                continue;
            }
            locked_drive = drv;
            locked_gen   = g;
            patch_path   = cand;
            break;
        }
    }

    if (!patch_path) {
        if (!any_online) {
            return ram->st.last_status;
        }
        ram->st.last_status = Z52_LOADER_ST_NO_FILE;
        ram->no_file_retries++;
        if (ram->no_file_retries >= Z52_LOADER_NO_FILE_MAX_RETRIES) {
            ram->st.done = 1u;
        }
        return Z52_LOADER_ST_NO_FILE;
    }
    ram->no_file_retries = 0u;

    /*
     * 2. Read entire WL.PATCH strictly from (locked_drive, locked_gen) into the RW alias of
     *    cave_primary (0x0A16300000), verifying mount_gen did not change across the read.
     */
    uintptr_t code_rw = (uintptr_t)Z52_WL_LOAD_VA + (uintptr_t)Z52_WL_VA_TO_RW_OFFSET;
    uint32_t file_len = 0u;
    int32_t rrc = z52_fs_read_file_gen(
        locked_drive, locked_gen, patch_path, (void *)code_rw, Z52_WL_FILE_MAX, &file_len);
    if (rrc == Z52_FS_ERR_STALE_MOUNT) {
        /* Card removed/swapped mid-read: treat as transient without locking out hot-plug retry. */
        ram->st.last_status = Z52_LOADER_ST_READ_ERR;
        return Z52_LOADER_ST_READ_ERR;
    }
    if (rrc != Z52_FS_OK || file_len < sizeof(z52_wl_header_t)) {
        ram->st.load_errors++;
        if (rrc == Z52_FS_ERR_TOO_LARGE) {
            ram->st.last_status = Z52_LOADER_ST_BAD_HDR;
            ram->st.done = 1u;
            write_wl_log(locked_drive, locked_gen, ram->st.last_status, NULL);
            return ram->st.last_status;
        }
        ram->st.last_status = Z52_LOADER_ST_READ_ERR;
        ram->read_err_retries++;
        if (ram->read_err_retries >= Z52_LOADER_READ_ERR_MAX_RETRIES) {
            ram->st.done = 1u;
            write_wl_log(locked_drive, locked_gen, ram->st.last_status, NULL);
        }
        return ram->st.last_status;
    }
    ram->read_err_retries = 0u;

    /* 3. Copy & validate 64-byte WL52 header (strict ABI v3, non-zero loader_id, Pure-RO) */
    z52_wl_header_t hdr;
    const uint8_t *raw_src = (const uint8_t *)code_rw;
    uint8_t *hdr_dst = (uint8_t *)&hdr;
    for (uint32_t i = 0u; i < sizeof(z52_wl_header_t); i++) {
        hdr_dst[i] = raw_src[i];
    }

    uint32_t vst = validate_header(&hdr, file_len);
    if (vst != Z52_LOADER_ST_OK) {
        ram->st.load_errors++;
        ram->st.last_status = vst;
        ram->st.done = 1u;
        write_wl_log(locked_drive, locked_gen, vst, &hdr);
        return vst;
    }

    /* 4. Verify IEEE CRC32 over Pure-RO code payload BEFORE relocating/executing */
    uint32_t crc = ~crc32_update(0xFFFFFFFFu, raw_src + sizeof(z52_wl_header_t), hdr.code_size);
    if (crc != hdr.crc32) {
        ram->st.load_errors++;
        ram->st.last_status = Z52_LOADER_ST_BAD_CRC;
        ram->st.done = 1u;
        write_wl_log(locked_drive, locked_gen, Z52_LOADER_ST_BAD_CRC, &hdr);
        return Z52_LOADER_ST_BAD_CRC;
    }

    /* 5. Shift .text+.rodata down by 64 bytes so offset 0 lands at exact VA_RW (0x0A16300000).
     *    code_rw is 64 KiB aligned, sizeof(z52_wl_header_t) == 64 (8B aligned), and
     *    validate_header() enforces (hdr.code_size & 3u) == 0u. Use volatile word ops
     *    so freestanding clang never emits a libc memmove call. */
    volatile uint64_t *dst64 = (volatile uint64_t *)code_rw;
    const volatile uint64_t *src64 = (const volatile uint64_t *)(code_rw + sizeof(z52_wl_header_t));
    uint32_t qwords = hdr.code_size >> 3u;
    for (uint32_t i = 0u; i < qwords; i++) {
        dst64[i] = src64[i];
    }
    if ((hdr.code_size & 4u) != 0u) {
        uintptr_t tail_off = (uintptr_t)qwords << 3u;
        *(volatile uint32_t *)(code_rw + tail_off) =
            *(const volatile uint32_t *)(code_rw + sizeof(z52_wl_header_t) + tail_off);
    }

    /* 6. SMP D-cache clean + broadcast I-cache invalidate across all 4 Cortex-A53 cores */
    z52_sync_icache_alias(code_rw, hdr.code_size);

    /* 6b. Defense-in-depth: confirm 0x40200000..0x40C00000 has already been remapped from
     *     NOR Flash to DRAM (0x40D6DE48) before branching to hdr.entry_va. */
    uint32_t rw_word   = *(volatile const uint32_t *)code_rw;
    uint32_t exec_word = *(volatile const uint32_t *)(uintptr_t)hdr.load_va;
    if (exec_word != rw_word) {
        return Z52_LOADER_ST_IDLE;
    }

    /* 7. Clean registration tables, publish locked source metadata in api, run wl_patch_init()
     *    while loaded=0, and atomically roll back EVERY partial registration if init fails. */
    loader_clear_registrations(ram);
    if (ram->api.struct_size != (uint32_t)sizeof(z52_loader_api_t)) {
        ram->st.load_errors++;
        ram->st.last_status = Z52_LOADER_ST_INIT_FAIL;
        ram->st.done        = 1u;
        write_wl_log(locked_drive, locked_gen, Z52_LOADER_ST_INIT_FAIL, &hdr);
        return Z52_LOADER_ST_INIT_FAIL;
    }

    ram->patch_drive         = (uint32_t)(uint8_t)locked_drive;
    ram->patch_mount_gen     = locked_gen;
    ram->api.patch_drive     = (uint8_t)locked_drive;
    ram->api.patch_mount_gen = locked_gen;
    loader_dmb_ishst();

    z52_wl_patch_init_fn entry_fn = (z52_wl_patch_init_fn)(uintptr_t)hdr.entry_va;
    int init_rc = entry_fn(&ram->api);
    if (init_rc != 0) {
        loader_clear_registrations(ram);
        ram->st.load_errors++;
        ram->st.last_status = Z52_LOADER_ST_INIT_FAIL;
        ram->st.done        = 1u;
        write_wl_log(locked_drive, locked_gen, Z52_LOADER_ST_INIT_FAIL, &hdr);
        return Z52_LOADER_ST_INIT_FAIL;
    }

    /* 8. Publish patch metadata, barrier, and flip loaded=1 only after full init succeeds. */
    ram->st.source       = (locked_drive == 'Q') ? Z52_LOADER_SRC_QEMU_MB
                         : (locked_drive == 'A') ? Z52_LOADER_SRC_SD_A
                         : (locked_drive == 'B') ? Z52_LOADER_SRC_SD_B : Z52_LOADER_SRC_NONE;
    ram->st.patch_crc32  = hdr.crc32;
    ram->st.patch_size   = file_len;
    ram->st.feature_mask = hdr.feature_mask;

    loader_dmb_ishst();
    __atomic_store_n(&ram->st.loaded, 1u, __ATOMIC_RELEASE);
    ram->st.last_status = Z52_LOADER_ST_OK;
    ram->st.done        = 1u;

    if ((hdr.flags & Z52_WL_FLAG_AUTO_ARM) != 0u) {
        volatile z52_gate_state_t *gst = z52_gate_state();
        if (gst->magic == Z52_GATE_MAGIC) {
            gst->feature_mask = hdr.feature_mask;
            gst->state        = Z52_STATE_ARMED;
            gst->arm_source   = Z52_ARM_SRC_SD_FILE;
            gst->ever_armed   = 1u;
            loader_dmb_ishst();
        }
    }

    /* Omit synchronous SD WL.LOG write on success to avoid blocking the first tick and
     * extra flash wear; failure paths still write Z52\WL.LOG and success status is visible
     * in Firmware Version (0x2ED) and loader_state RAM. */
    return Z52_LOADER_ST_OK;
}

uint32_t z52_loader_try_load(void) {
    z52_loader_ram_t *ram = loader_ram();
    (void)loader_init_ram_if_needed(ram, 1);
    if (ram->st.done != 0u) {
        return ram->st.last_status;
    }
    if (__atomic_exchange_n(&ram->load_in_progress, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return ram->st.last_status;
    }
    uint32_t st = loader_try_load_locked(ram);
    __atomic_store_n(&ram->load_in_progress, 0u, __ATOMIC_RELEASE);
    return st;
}

/*
 * Execute one scheduling step (probe/load WL.PATCH when unloaded; dispatch
 * registered periodic ticks when loaded). Runs on the low-priority resident
 * background RTOS worker task so the LiveView frame-management hook 0x41013668
 * (holding mutex 0xA03FB9088) is never blocked by SD I/O, wl_patch_init(), or
 * feature ticks. Also used as synchronous fallback if task creation fails.
 *
 * Returns 1 if steady-state registered ticks ran, 0 otherwise.
 */
static int loader_run_step(z52_loader_ram_t *ram, uint32_t t) {
    if (t >= Z52_LOADER_MIN_BOOT_TICKS &&
        __atomic_load_n(&ram->st.loaded, __ATOMIC_ACQUIRE) == 0u) {
        uint32_t g0 = z52_fs_mount_gen('A');
        uint32_t g1 = z52_fs_mount_gen('B');
        uint32_t gq = z52_fs_mount_gen('Q');
        int a_ready = (((g0 & 1u) != 0u) && z52_fs_slot_init_done(0u));
        int b_ready = (((g1 & 1u) != 0u) && z52_fs_slot_init_done(1u));
        int q_ready = ((gq & 1u) != 0u);
        int any_ready = (a_ready || b_ready || q_ready);
        int new_mount = ((a_ready && g0 != __atomic_load_n(&ram->last_probe_gen[0], __ATOMIC_ACQUIRE)) ||
                         (b_ready && g1 != __atomic_load_n(&ram->last_probe_gen[1], __ATOMIC_ACQUIRE)) ||
                         (q_ready && gq != __atomic_load_n(&ram->qsd_probe_gen, __ATOMIC_ACQUIRE)));
        uint32_t done = __atomic_load_n(&ram->st.done, __ATOMIC_ACQUIRE);
        uint32_t next_t = __atomic_load_n(&ram->next_probe_tick, __ATOMIC_ACQUIRE);

        if (done == 0u) {
            if (any_ready && (new_mount || next_t == 0u || t >= next_t)) {
                if (new_mount) {
                    ram->no_file_retries  = 0u;
                    ram->read_err_retries = 0u;
                }
                (void)z52_loader_try_load();
                uint32_t t_after = __atomic_load_n(&ram->st.probe_ticks, __ATOMIC_ACQUIRE);
                if (t_after < t) {
                    t_after = t;
                }
                if (ram->st.last_status != Z52_LOADER_ST_IDLE) {
                    if (a_ready) __atomic_store_n(&ram->last_probe_gen[0], g0, __ATOMIC_RELEASE);
                    if (b_ready) __atomic_store_n(&ram->last_probe_gen[1], g1, __ATOMIC_RELEASE);
                    if (q_ready) __atomic_store_n(&ram->qsd_probe_gen, gq, __ATOMIC_RELEASE);
                }
                uint32_t next_sched = (ram->st.done != 0u) ? 0u : (t_after + Z52_LOADER_RETRY_TICKS);
                __atomic_store_n(&ram->next_probe_tick, next_sched, __ATOMIC_RELEASE);
            }
            if (ram->st.done == 0u &&
                ram->st.last_status == Z52_LOADER_ST_IDLE &&
                t >= Z52_LOADER_TIMEOUT_TICKS) {
                __atomic_store_n(&ram->st.last_status, Z52_LOADER_ST_NO_FILE, __ATOMIC_RELEASE);
                __atomic_store_n(&ram->next_probe_tick, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&ram->st.done, 1u, __ATOMIC_RELEASE);
            }
        } else if (new_mount &&
                   (ram->st.last_status == Z52_LOADER_ST_IDLE ||
                    ram->st.last_status == Z52_LOADER_ST_NO_FILE ||
                    ram->st.last_status == Z52_LOADER_ST_READ_ERR)) {
            /* New ready odd mount generation on A, B, or Q (dual-slot late mount or hot-swap): probe immediately! */
            ram->no_file_retries  = 0u;
            ram->read_err_retries = 0u;
            __atomic_store_n(&ram->st.done, 0u, __ATOMIC_RELEASE);
            (void)z52_loader_try_load();
            uint32_t t_after = __atomic_load_n(&ram->st.probe_ticks, __ATOMIC_ACQUIRE);
            if (t_after < t) {
                t_after = t;
            }
            if (ram->st.last_status != Z52_LOADER_ST_IDLE) {
                if (a_ready) __atomic_store_n(&ram->last_probe_gen[0], g0, __ATOMIC_RELEASE);
                if (b_ready) __atomic_store_n(&ram->last_probe_gen[1], g1, __ATOMIC_RELEASE);
                if (q_ready) __atomic_store_n(&ram->qsd_probe_gen, gq, __ATOMIC_RELEASE);
            }
            uint32_t next_sched = (ram->st.done != 0u) ? 0u : (t_after + Z52_LOADER_RETRY_TICKS);
            __atomic_store_n(&ram->next_probe_tick, next_sched, __ATOMIC_RELEASE);
        }
    }

    if (__atomic_load_n(&ram->st.loaded, __ATOMIC_ACQUIRE) != 0u) {
        uint32_t cnt = __atomic_load_n(&ram->st.tick_count, __ATOMIC_ACQUIRE);
        if (cnt > Z52_LOADER_MAX_TICKS) {
            cnt = Z52_LOADER_MAX_TICKS;
        }
        if (cnt == 0u) {
            return 0;
        }
        for (uint32_t i = 0u; i < cnt; i++) {
            z52_tick_cb_t fn = ram->ticks[i];
            if (fn) {
                fn();
            }
        }
        __atomic_add_fetch(&ram->worker_tick_runs, 1u, __ATOMIC_RELAXED);
        return 1;
    }
    return 0;
}

static int loader_should_wake_worker(z52_loader_ram_t *ram, uint32_t t) {
    if (__atomic_load_n(&ram->st.loaded, __ATOMIC_ACQUIRE) != 0u) {
        return (__atomic_load_n(&ram->st.tick_count, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
    }
    if (t < Z52_LOADER_MIN_BOOT_TICKS) {
        return 0;
    }
    uint32_t g0 = z52_fs_mount_gen('A');
    uint32_t g1 = z52_fs_mount_gen('B');
    uint32_t gq = z52_fs_mount_gen('Q');
    int a_ready = (((g0 & 1u) != 0u) && z52_fs_slot_init_done(0u));
    int b_ready = (((g1 & 1u) != 0u) && z52_fs_slot_init_done(1u));
    int q_ready = ((gq & 1u) != 0u);
    int any_ready = (a_ready || b_ready || q_ready);
    int new_mount = ((a_ready && g0 != __atomic_load_n(&ram->last_probe_gen[0], __ATOMIC_ACQUIRE)) ||
                     (b_ready && g1 != __atomic_load_n(&ram->last_probe_gen[1], __ATOMIC_ACQUIRE)) ||
                     (q_ready && gq != __atomic_load_n(&ram->qsd_probe_gen, __ATOMIC_ACQUIRE)));
    uint32_t done = __atomic_load_n(&ram->st.done, __ATOMIC_ACQUIRE);

    if (done == 0u) {
        uint32_t next_t = __atomic_load_n(&ram->next_probe_tick, __ATOMIC_ACQUIRE);
        if (any_ready && (new_mount || next_t == 0u || t >= next_t)) {
            return 1;
        }
        /* No volume ever came online (or card was pulled before probe completed) within timeout:
         * converge in place when no worker exists yet; otherwise wake the worker (or run sync
         * fallback) so loader_run_step() finalizes done=1 with single-writer ownership. */
        if (!any_ready &&
            __atomic_load_n(&ram->st.last_status, __ATOMIC_ACQUIRE) == Z52_LOADER_ST_IDLE &&
            t >= Z52_LOADER_TIMEOUT_TICKS) {
            if (__atomic_load_n(&ram->worker_state, __ATOMIC_ACQUIRE) == Z52_LOADER_WORKER_IDLE) {
                __atomic_store_n(&ram->st.last_status, Z52_LOADER_ST_NO_FILE, __ATOMIC_RELEASE);
                __atomic_store_n(&ram->next_probe_tick, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&ram->st.done, 1u, __ATOMIC_RELEASE);
                return 0;
            }
            return 1;
        }
        return 0;
    }

    uint32_t lst = __atomic_load_n(&ram->st.last_status, __ATOMIC_ACQUIRE);
    if (new_mount &&
        (lst == Z52_LOADER_ST_IDLE ||
         lst == Z52_LOADER_ST_NO_FILE ||
         lst == Z52_LOADER_ST_READ_ERR)) {
        return 1;
    }
    return 0;
}

#if FW_BE_BARE_METAL || defined(Z52_RTOS_HOST_HOOKS)
static void loader_worker_entry(uintptr_t ctx) {
    (void)ctx;
    z52_loader_ram_t *ram = loader_ram();
    for (;;) {
        if (__atomic_exchange_n(&ram->work_pending, 0u, __ATOMIC_SEQ_CST) == 0u) {
            /* Dekker sleep protocol: publish waiting=1 before re-checking work_pending. */
            __atomic_store_n(&ram->worker_waiting, 1u, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&ram->work_pending, __ATOMIC_SEQ_CST) != 0u) {
                __atomic_store_n(&ram->worker_waiting, 0u, __ATOMIC_RELAXED);
                continue;
            }
            int wrc = z52_rtos_wait_signal_ms(Z52_LOADER_WORKER_IDLE_WAIT_MS);
            __atomic_store_n(&ram->worker_waiting, 0u, __ATOMIC_RELAXED);
#ifdef Z52_RTOS_HOST_HOOKS
            if (wrc == -999) {
                break;
            }
#else
            (void)wrc;
#endif
            continue;
        }

        uint32_t t = __atomic_load_n(&ram->st.probe_ticks, __ATOMIC_ACQUIRE);
        int ran_ticks = loader_run_step(ram, t);
        __atomic_add_fetch(&ram->worker_passes, 1u, __ATOMIC_RELAXED);

        if (ran_ticks) {
            /* Cap steady-state tick dispatch to <=100 Hz; during sleep worker_waiting==0 so
             * high-rate 0x41013668 calls coalesce with zero fw_wup_tsk syscalls. */
            z52_rtos_sleep_ms(Z52_LOADER_WORKER_TICK_PACE_MS);
        }
    }
}

static uint32_t loader_ensure_worker(z52_loader_ram_t *ram, int *out_newly_spawned) {
    if (out_newly_spawned) {
        *out_newly_spawned = 0;
    }
    uint32_t st = __atomic_load_n(&ram->worker_state, __ATOMIC_ACQUIRE);
    if (st != Z52_LOADER_WORKER_IDLE) {
        return st;
    }
    uint32_t exp = Z52_LOADER_WORKER_IDLE;
    if (!__atomic_compare_exchange_n(&ram->worker_state, &exp, Z52_LOADER_WORKER_STARTING, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return exp;
    }

    z52_rtos_task_t task_tmp;
    task_tmp.id    = 0;
    task_tmp.state = Z52_RTOS_TASK_IDLE;
    const z52_rtos_task_cfg_t cfg = {
        .entry       = loader_worker_entry,
        .ctx         = 0u,
        .stack       = (void *)(uintptr_t)Z52_RAM_LOADER_STACK_VA,
        .stack_bytes = (size_t)Z52_RAM_LOADER_STACK_SIZE,
        .prio        = FW_RTOS_PRIO_BG_LOW,
        .cpu_hint    = FW_RTOS_CPU_WORKER,
        .pin_cpu     = 0,
    };
    int rc = z52_rtos_task_spawn_once(&task_tmp, &cfg);
    if (rc == 0 && task_tmp.id > 0) {
        __atomic_store_n(&ram->worker_tid, task_tmp.id, __ATOMIC_RELEASE);
        __atomic_store_n(&ram->worker_state, Z52_LOADER_WORKER_RUNNING, __ATOMIC_RELEASE);
        if (out_newly_spawned) {
            *out_newly_spawned = 1;
        }
        return Z52_LOADER_WORKER_RUNNING;
    }
    __atomic_store_n(&ram->worker_tid, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&ram->worker_state, Z52_LOADER_WORKER_FAILED, __ATOMIC_RELEASE);
    return Z52_LOADER_WORKER_FAILED;
}

static void loader_wake_if_waiting(z52_loader_ram_t *ram) {
    if (__atomic_load_n(&ram->worker_waiting, __ATOMIC_SEQ_CST) != 0u) {
        if (__atomic_exchange_n(&ram->worker_waiting, 0u, __ATOMIC_ACQ_REL) != 0u) {
            int32_t tid = __atomic_load_n(&ram->worker_tid, __ATOMIC_ACQUIRE);
            if (tid > 0) {
                (void)z52_rtos_signal(tid);
            }
        }
    }
}

static void loader_notify_worker(z52_loader_ram_t *ram) {
    /* Publish pending work with SEQ_CST before reading worker_waiting (Dekker pair). */
    __atomic_store_n(&ram->work_pending, 1u, __ATOMIC_SEQ_CST);
    loader_wake_if_waiting(ram);
}
#endif

void z52_loader_tick(void) {
    z52_loader_ram_t *ram = loader_ram();
    if (!loader_init_ram_if_needed(ram, 0)) {
        return;
    }
    uint32_t t = __atomic_add_fetch(&ram->st.probe_ticks, 1u, __ATOMIC_RELAXED);

    if (!loader_should_wake_worker(ram, t)) {
        return;
    }

#if FW_BE_BARE_METAL || defined(Z52_RTOS_HOST_HOOKS)
    uint32_t wst = __atomic_load_n(&ram->worker_state, __ATOMIC_ACQUIRE);
    if (wst == Z52_LOADER_WORKER_RUNNING) {
        loader_notify_worker(ram);
        return;
    }
    __atomic_store_n(&ram->work_pending, 1u, __ATOMIC_SEQ_CST);
    int newly_spawned = 0;
    wst = loader_ensure_worker(ram, &newly_spawned);
    if (wst == Z52_LOADER_WORKER_RUNNING) {
        if (!newly_spawned) {
            loader_notify_worker(ram);
        } else if (__atomic_load_n(&ram->work_pending, __ATOMIC_SEQ_CST) != 0u) {
            /* If another producer published pending work while STARTING and the worker
             * had already finished pass 1 and gone to sleep, wake it without re-arming. */
            loader_wake_if_waiting(ram);
        }
        return;
    }
    if (wst == Z52_LOADER_WORKER_STARTING) {
        return;
    }
    /* Task spawn failed: fall back cleanly to synchronous path so loading & ticks still work. */
    __atomic_store_n(&ram->work_pending, 0u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&ram->worker_sync_fallbacks, 1u, __ATOMIC_RELAXED);
    (void)loader_run_step(ram, t);
#else
    (void)loader_run_step(ram, t);
#endif
}
