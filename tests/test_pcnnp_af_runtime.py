"""Host C runtime integration tests for PCNNP AF (FilePicker, NPU gate, zero-SNOR dual-copy SD cfg & boot auto-load)."""

from __future__ import annotations

import shutil
import tempfile
import unittest
from pathlib import Path

from tests.helpers import compile_and_run_host_c
from z52patch.builder import RUNTIME_INCLUDE_DIRS
from z52patch.image import ROOT

FEAT_DIR = ROOT / "features" / "photo" / "pcnnp_af"


class TestPcnnpAfRuntimeIntegration(unittest.TestCase):
    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_host_c_file_picker_integration_path_safety_and_recovery(self) -> None:
        """End-to-end host C test of pcnnp_af.c + FilePickerWidget + z52_file_browse.c:
        fixed 'Stock (ROM)' restore, subdir FileRef + SFN fallback + QSD2 matching,
        cross-volume / stale mount / traversal rejection, recording gate, cancel, & warm wakeup.
        """
        mock_fw_h = r"""
#ifndef FW_API_H
#define FW_API_H
#include <stdint.h>
#include <stddef.h>
extern uint8_t  g_ui_ram_buf[0x4000];
extern uint8_t  g_pcnnp_ram_buf[10496];
extern uint8_t  g_staging_arb_buf[64];
extern uint8_t  g_sd_staging_buf[0x4000];
extern uint8_t  g_qsd2_buf[2112];
extern uint32_t g_rec_active_word;
#define Z52_UI_SHARED_RAM_VA    ((uint64_t)(uintptr_t)g_ui_ram_buf)
#define Z52_UI_SHARED_RAM_SIZE  0x4000u
#define Z52_QEMU_STAGING_VA     ((uint64_t)(uintptr_t)g_qsd2_buf)
#define Z52_QEMU_VFS_VA         ((uint64_t)(uintptr_t)g_qsd2_buf)
#define FW_REC_ACTIVE_VA        ((uint64_t)(uintptr_t)&g_rec_active_word)
#define FW_MOVIE_REC_STATE_VA   ((uint64_t)(uintptr_t)&g_rec_active_word)
int32_t fw_fs_open(const char *path, uint32_t flags, uint32_t attr);
int32_t fw_fs_close(int32_t fd);
int32_t fw_fs_read(int32_t fd, void *buf, uint32_t len, uint32_t *got);
#endif
"""
        mock_mem_h = r"""
#ifndef Z52_MEM_H
#define Z52_MEM_H
#include <stddef.h>
#include <stdint.h>
static inline void z52_mem_wmb(void) { __atomic_thread_fence(__ATOMIC_RELEASE); }
static inline void z52_mem_mb(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void z52_mem_dsb_sy(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void z52_mem_dcache_clean_inv(const void *p, size_t n) { (void)p; (void)n; }
static inline uint64_t z52_mem_now_us(void) {
    static uint64_t t = 1000ULL;
    t += 50ULL;
    return t;
}
static inline void z52_mem_copy64(void *d, const void *s, size_t n) {
    uint8_t *dp = (uint8_t *)d;
    const uint8_t *sp = (const uint8_t *)s;
    for (size_t i = 0; i < n; i++) dp[i] = sp[i];
}
static inline void z52_mem_zero(void *d, size_t n) {
    uint8_t *p = (uint8_t *)d;
    for (size_t i = 0; i < n; i++) p[i] = 0u;
}
static inline void z52_mem_zero_vol(volatile void *d, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)d;
    for (size_t i = 0; i < n; i++) p[i] = 0u;
}
static inline void z52_mem_copy_to_vol(volatile void *d, const void *s, size_t n) {
    volatile uint8_t *dp = (volatile uint8_t *)d;
    const uint8_t *sp = (const uint8_t *)s;
    for (size_t i = 0; i < n; i++) dp[i] = sp[i];
}
static inline void z52_mem_copy_from_vol(void *d, const volatile void *s, size_t n) {
    uint8_t *dp = (uint8_t *)d;
    const volatile uint8_t *sp = (const volatile uint8_t *)s;
    for (size_t i = 0; i < n; i++) dp[i] = sp[i];
}
static inline uint64_t z52_mem_to_pa(uintptr_t va, size_t len) { (void)len; return (uint64_t)va; }
static inline uint16_t z52_mmio_rd16(uintptr_t a) { return *(const volatile uint16_t *)a; }
static inline uint32_t z52_mmio_rd32(uintptr_t a) { return *(const volatile uint32_t *)a; }
static inline uint64_t z52_mmio_rd64(uintptr_t a) { return *(const volatile uint64_t *)a; }
static inline void z52_mmio_wr16(uintptr_t a, uint16_t v) { *(volatile uint16_t *)a = v; }
static inline void z52_mmio_wr32(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
#endif
"""
        mock_addrs_h = r"""
#ifndef Z52_PCNNP_ADDRS_H
#define Z52_PCNNP_ADDRS_H
#include <stdint.h>
extern uint8_t  g_xm6_mmu_buf[0x200];
extern uint8_t  g_xm6_dram_buf[0x100000];
extern uint8_t  g_pcnnp_table_buf[10 * 24];
extern uint8_t  g_stock_rom_slot9[0x400];
extern uint8_t  g_nc_slot9[0x400];
extern uint8_t  g_mock_svc_nodes[16 * 0x48];
extern uint8_t  g_mock_drv_nodes[128 * 0x38];
extern uint32_t g_loader_step_word;

#define FW_PCNNP_MAGIC_LO            0x4E4E4350u
#define FW_PCNNP_MAGIC_HI            0x00000050u
#define FW_PCNNP_HDR_SIZE            0x48u
#define FW_PCNNP_VERSION             0x0201u
#define FW_PCNNP_Z8_BIRD744_PAYLOAD  0x178E2Eu
#define FW_PCNNP_Z8_BIRD744_HDR_END  0xB0u
#define FW_PCNNP_SLOT_COUNT          10u
#define FW_PCNNP_TABLE_STRIDE        24u
#define FW_PCNNP_TABLE_VA            ((uint64_t)(uintptr_t)g_pcnnp_table_buf)
#define FW_PCNNP_LOADER_STEP_VA      ((uint64_t)(uintptr_t)&g_loader_step_word)
#define FW_PCNNP_LOADER_STEP_DONE    15u
#define FW_PCNNP_NPU_NC_WIN_LO       ((uint64_t)(uintptr_t)g_nc_slot9)
#define FW_PCNNP_NPU_NC_WIN_HI       ((uint64_t)(uintptr_t)(g_nc_slot9 + sizeof(g_nc_slot9)))
#define FW_IPU_SVC_NODE_BASE_VA      ((uint64_t)(uintptr_t)g_mock_svc_nodes)
#define FW_IPU_SVC_NODE_STRIDE       0x48u
#define FW_IPU_SVC_NODE_COUNT        16u
#define FW_IPU_DRV_NODE_BASE_VA      ((uint64_t)(uintptr_t)g_mock_drv_nodes)
#define FW_IPU_DRV_NODE_STRIDE       0x38u
#define FW_IPU_DRV_NODE_COUNT        128u
#define FW_IPU_DRV_NODE_ASSOC_OFF    48u
#define FW_XM6_ELF_AI_ROM_VA         0x417998E0ULL

#define FW_XM6_MMU_TBL_VA            ((uint64_t)(uintptr_t)g_xm6_mmu_buf)
#define FW_XM6_MMU_SLOT_EXT          0u
#define FW_XM6_MMU_ENTRY_STRIDE      0x20u
#define FW_XM6_DRAM_WIN_LO           ((uint64_t)(uintptr_t)g_xm6_dram_buf)
#define FW_XM6_DRAM_WIN_HI           ((uint64_t)(uintptr_t)(g_xm6_dram_buf + sizeof(g_xm6_dram_buf)))
#define FW_XM6_ANIMAL_EFF_TH_VA      0x421F17A8u
#define FW_XM6_ANIMAL_REF_TH_VA      0x421F17BCu
#define FW_XM6_ANIMAL_THRESH_VA      0x421F17D0u
#define FW_XM6_ANIMAL_EFF_TH_CNT     10u
#define FW_XM6_ANIMAL_THRESH_CNT     3u
#define FW_XM6_ANIMAL_TBL_BYTES      52u
#define FW_XM6_VEHICLE_EFF_TH_VA     0x421FD388u
#define FW_XM6_VEHICLE_REF_TH_VA     0x421FD398u
#define FW_XM6_VEHICLE_THRESH_VA     0x421FD3A8u
#define FW_XM6_VEHICLE_EFF_TH_CNT    8u
#define FW_XM6_VEHICLE_THRESH_CNT    3u
#define FW_XM6_VEHICLE_TBL_BYTES     44u
#define FW_XM6_CLONE_DELTA           0x53A80u

static inline int fw_pcnnp_rom_matches(uint32_t slot, uint64_t start, uint64_t end) {
    if (slot != 9u) return 0;
    return (start == (uint64_t)(uintptr_t)g_stock_rom_slot9 &&
            end == (uint64_t)(uintptr_t)(g_stock_rom_slot9 + sizeof(g_stock_rom_slot9))) ? 1 : 0;
}
static inline uint32_t fw_pcnnp_slot_model_id(uint32_t slot) {
    static const uint16_t ids[10] = {700u, 710u, 720u, 740u, 750u, 760u, 1100u, 1104u, 744u, 754u};
    return slot < 10u ? (uint32_t)ids[slot] : 0u;
}
static inline int fw_pcnnp_model_id_to_slot(uint32_t id) {
    if (id == 0u) return -1;
    for (uint32_t s = 0u; s < 10u; ++s) {
        if (fw_pcnnp_slot_model_id(s) == id) return (int)s;
    }
    return -1;
}
#endif
"""
        mock_gate_h = r"""
#ifndef Z52_GATE_H
#define Z52_GATE_H
#include <stdint.h>
#define Z52_FEAT_PCNNP_AF 1u
extern int g_gate_armed;
static inline void z52_gate_arm_from_menu(void) { g_gate_armed = 1; }
static inline int  z52_feature_enabled(uint32_t f) { (void)f; return 1; }
#endif
"""
        mock_rtos_h = r"""
#ifndef Z52_RTOS_H
#define Z52_RTOS_H
#include <stdint.h>
typedef struct z52_rtos_task {
    int32_t  id;
    uint32_t state;
} z52_rtos_task_t;
static inline void z52_rtos_sleep_ms(uint32_t ms) { (void)ms; }
static inline int32_t z52_rtos_task_id(const volatile z52_rtos_task_t *t) { return t ? t->id : 0; }
static inline int z52_rtos_signal(int32_t tid) { (void)tid; return 0; }
#endif
"""
        mock_ram_slots_h = r"""
#ifndef Z52_RAM_SLOTS_H
#define Z52_RAM_SLOTS_H
#include <stdint.h>
extern uint8_t g_pcnnp_ram_buf[10496];
extern uint8_t g_staging_arb_buf[64];
#define Z52_RAM_PCNNP_AF_VA      ((uint64_t)(uintptr_t)g_pcnnp_ram_buf)
#define Z52_RAM_PCNNP_AF_SIZE    10496u
#define Z52_RAM_STAGING_ARB_VA   ((uint64_t)(uintptr_t)g_staging_arb_buf)
#define Z52_RAM_STAGING_ARB_SIZE 64u
#define Z52_STAGE_OWNER_PCNNP    1u
#define Z52_STAGE_OWNER_PTP_FS   2u
#endif
"""
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

uint8_t  g_ui_ram_buf[0x4000] __attribute__((aligned(16)));
uint8_t  g_pcnnp_ram_buf[10496] __attribute__((aligned(64)));
uint8_t  g_staging_arb_buf[64] __attribute__((aligned(64)));
uint8_t  g_sd_staging_buf[0x4000] __attribute__((aligned(64)));
uint8_t  g_qsd2_buf[2112] __attribute__((aligned(64)));
uint8_t  g_xm6_mmu_buf[0x200] __attribute__((aligned(64)));
uint8_t  g_xm6_dram_buf[0x100000] __attribute__((aligned(64)));
uint8_t  g_pcnnp_table_buf[10 * 24] __attribute__((aligned(64)));
uint8_t  g_stock_rom_slot9[0x400] __attribute__((aligned(64)));
uint8_t  g_nc_slot9[0x400] __attribute__((aligned(64)));
uint8_t  g_mock_svc_nodes[16 * 0x48] __attribute__((aligned(64)));
uint8_t  g_mock_drv_nodes[128 * 0x38] __attribute__((aligned(64)));
uint32_t g_loader_step_word = 15u;
uint32_t g_rec_active_word = 0u;
int      g_gate_armed = 0;

/* Host-sim NPU & IPU queue control knobs */
static uint32_t g_host_queues_diag = 0u;
static uint32_t g_host_drv_free = 127u;
static int      g_host_npu_ready = 1;
static int      g_host_corrupt_write = 0;
static int      g_host_corrupt_tail = 0;
static int      g_host_corrupt_rollback = 0;
static int      g_host_cancel_mid_write = 0;
static int      g_host_svc_wakeup_mid_write = 0;
static volatile uint32_t *g_host_sd_req_ptr = NULL;
static void (*g_host_svc_bump_fn)(void) = NULL;

uint32_t z52_pcnnp_host_queues_diag(uint32_t *drv_free_out) {
    if (drv_free_out) *drv_free_out = g_host_drv_free;
    return g_host_queues_diag;
}

uint64_t z52_pcnnp_host_npu_slot_dst(uint32_t slot, uint32_t *out_cap, uint64_t *out_rom_va) {
    if (!g_host_npu_ready || slot != 9u) return 0ULL;
    if (out_cap) *out_cap = (uint32_t)sizeof(g_nc_slot9);
    if (out_rom_va) *out_rom_va = (uint64_t)(uintptr_t)g_stock_rom_slot9;
    return (uint64_t)(uintptr_t)g_nc_slot9;
}

void z52_pcnnp_host_after_nc_write(uint32_t slot, uint8_t *nc_body, uint32_t len, int is_rollback) {
    (void)slot;
    if (!is_rollback && g_host_corrupt_write && len > 20u) {
        nc_body[20] ^= 0xFFu;
    }
    if (!is_rollback && g_host_corrupt_tail && len > 0u) {
        nc_body[len - 1u] ^= 0x55u;
    }
    if (!is_rollback && g_host_cancel_mid_write && g_host_sd_req_ptr) {
        g_host_cancel_mid_write = 0;
        (*g_host_sd_req_ptr)++;
    }
    if (!is_rollback && g_host_svc_wakeup_mid_write && g_host_svc_bump_fn) {
        g_host_svc_wakeup_mid_write = 0;
        g_host_svc_bump_fn();
    }
    if (is_rollback && g_host_corrupt_rollback && len > 24u) {
        nc_body[24] ^= 0xFFu;
    }
}

static uint8_t g_pool_raw[65536] __attribute__((aligned(64)));
static uint32_t g_lang = 1u;
uint32_t z52_ui_effective_lang(void) { return g_lang; }
int      z52_fs_is_mounted(void) { return 1; }

#include "pcnnp_af.h"
#include "z52_widgets.h"

/* ---- Mock mount gens, virtual SD files & worker hooks ---- */
static uint32_t g_gen_a       = 1u;
static uint32_t g_gen_b       = 1u;
static uint32_t g_gen_q       = 0u;
static uint32_t g_worker_spawn_calls = 0u;
static uint32_t g_worker_notify_calls = 0u;
static int      g_worker_auto_run = 1;
static uint32_t g_enum_calls = 0u;

static int      g_slot_b_init_done = 1;

uint32_t z52_fs_mount_gen(char drive) {
    if (drive == 'A' || drive == 'a') return g_gen_a;
    if (drive == 'B' || drive == 'b') return g_gen_b;
    if (drive == 'Q' || drive == 'q') return g_gen_q;
    return 0u;
}

int z52_fs_slot_init_done(uint32_t slot) {
    return (slot == 1u) ? g_slot_b_init_done : 1;
}

/* ---- Virtual SD dual-copy config storage (PCNNP0.BIN & PCNNP1.BIN) + programmable CID ---- */
static uint8_t  g_cfg_copy[2][Z52_PCNNP_CFG_BYTES];
static uint32_t g_cfg_len[2] = { 0u, 0u };
static uint8_t  g_cfg_present[2] = { 0u, 0u };
static int      g_cfg_corrupt_readback = 0;
static int      g_cfg_write_mid_rec = 0;
static uint32_t g_cfg_read_calls = 0u;
static uint32_t g_cfg_write_calls = 0u;
static void (*g_cfg_on_write_cb)(void) = NULL;
static uint8_t  g_cid_a_byte = 0xAAu;
static uint8_t  g_cid_b_byte = 0xBBu;

static void reset_cfg_disk(void) {
    memset(g_cfg_copy, 0, sizeof(g_cfg_copy));
    g_cfg_len[0] = g_cfg_len[1] = 0u;
    g_cfg_present[0] = g_cfg_present[1] = 0u;
    g_cfg_corrupt_readback = 0;
    g_cfg_write_mid_rec = 0;
    g_cfg_read_calls = 0u;
    g_cfg_write_calls = 0u;
    g_cfg_on_write_cb = NULL;
}

static int cfg_path_slot(const char *rel) {
    if (strcmp(rel, Z52_PCNNP_CFG_PATH_0) == 0) return 0;
    if (strcmp(rel, Z52_PCNNP_CFG_PATH_1) == 0) return 1;
    return -1;
}

static uint32_t host_cfg_mgen(void *u, char d) { (void)u; return z52_fs_mount_gen(d); }
static int host_cfg_rec(void *u) { (void)u; return (g_rec_active_word >= 2u) ? 1 : 0; }
static int32_t host_cfg_mkdir(void *u, char d, uint32_t g, const char *rel) {
    (void)u; (void)rel;
    return ((g & 1u) && z52_fs_mount_gen(d) == g) ? 0 : Z52_PCNNP_CFG_ERR_STALE_MOUNT;
}
static int32_t host_cfg_read(
    void *u, char d, uint32_t g, const char *rel, void *dst, uint32_t max_len, uint32_t *out_len) {
    (void)u;
    g_cfg_read_calls++;
    if (!(g & 1u) || z52_fs_mount_gen(d) != g) return Z52_PCNNP_CFG_ERR_STALE_MOUNT;
    int s = cfg_path_slot(rel);
    if (s < 0 || !g_cfg_present[s]) return Z52_ASSET_ERR_NOT_FOUND;
    uint32_t n = (g_cfg_len[s] < max_len) ? g_cfg_len[s] : max_len;
    memcpy(dst, g_cfg_copy[s], n);
    if (g_cfg_corrupt_readback && n > 10u) {
        ((uint8_t *)dst)[10] ^= 0x5Au;
    }
    *out_len = n;
    return 0;
}
static int32_t host_cfg_write(
    void *u, char d, uint32_t g, const char *rel, const void *src, uint32_t len) {
    (void)u;
    if (g_cfg_write_mid_rec) {
        g_cfg_write_mid_rec = 0;
        g_rec_active_word = 2u;
        return -8; /* Simulates z52_fs_write_file_gen returning STALE_MOUNT when recording starts mid-commit */
    }
    if (!(g & 1u) || z52_fs_mount_gen(d) != g) return Z52_PCNNP_CFG_ERR_STALE_MOUNT;
    int s = cfg_path_slot(rel);
    if (s < 0 || len > Z52_PCNNP_CFG_BYTES) return Z52_PCNNP_CFG_ERR_IO;
    memcpy(g_cfg_copy[s], src, len);
    g_cfg_len[s] = len;
    g_cfg_present[s] = 1u;
    g_cfg_write_calls++;
    if (g_cfg_on_write_cb) {
        void (*cb)(void) = g_cfg_on_write_cb;
        g_cfg_on_write_cb = NULL;
        cb();
    }
    return 0;
}

static void on_write_concurrent_auto_off(void) {
    int prev_auto = g_worker_auto_run;
    g_worker_auto_run = 0;
    (void)z52_pcnnp_auto_load_set(0u);
    g_worker_auto_run = prev_auto;
}
static const z52_pcnnp_cfg_io_t k_host_cfg_io = {
    .mount_gen      = host_cfg_mgen,
    .is_recording   = host_cfg_rec,
    .mkdir_p        = host_cfg_mkdir,
    .read_file_gen  = host_cfg_read,
    .write_file_gen = host_cfg_write,
    .user           = NULL,
};

const z52_pcnnp_cfg_io_t *z52_pcnnp_host_cfg_io(void) { return &k_host_cfg_io; }
int z52_pcnnp_host_read_cid(char drive, uint8_t out_cid[16]) {
    if (drive == 'A') { memset(out_cid, g_cid_a_byte, 16u); return 1; }
    if (drive == 'B') { memset(out_cid, g_cid_b_byte, 16u); return 1; }
    return 0;
}

int z52_pcnnp_ensure_worker(void) {
    g_worker_spawn_calls++;
    return 0;
}

void z52_pcnnp_notify_and_wait(uint32_t timeout_ms) {
    (void)timeout_ms;
    g_worker_notify_calls++;
    if (g_worker_auto_run) {
        z52_pcnnp_scan_pending();
    }
}

void z52_pcnnp_notify_cfg_wait(uint32_t prev_flush_gen, uint32_t timeout_ms) {
    (void)prev_flush_gen;
    (void)timeout_ms;
    g_worker_notify_calls++;
    if (g_worker_auto_run) {
        z52_pcnnp_scan_pending();
    }
}

/* ---- Mock valid stock PCNNP (slot 9) & Z8M1 v1 (slot=4, tag=754 -> slot 9) ---- */
/* Valid IPU command stream: 5 hdr words + 3 coeff hdr + 256 weights + 16 biases + 1 end = 281 hw = 562 B */
#define MOCK_SLOT_CAP  0x400u
#define MOCK_HDR_END   0xB0u
#define MOCK_PAYLOAD   (281u * 2u)
#define MOCK_TOTAL     ((MOCK_HDR_END + MOCK_PAYLOAD + 15u) & ~15u)
#define MOCK_Z8M1_SIZE (Z52_PCNNP_Z8M1_HEADER_SIZE + MOCK_PAYLOAD)

static uint8_t g_z8m1_file[MOCK_Z8M1_SIZE] __attribute__((aligned(64)));
static uint8_t g_bad_fp16_z8m1[MOCK_Z8M1_SIZE] __attribute__((aligned(64)));
static uint8_t g_stock_file[MOCK_TOTAL] __attribute__((aligned(64)));

typedef struct mock_vfile {
    const char    *full_path;
    const uint8_t *data;
    uint32_t       size;
} mock_vfile_t;

static mock_vfile_t g_vfiles[6];
static uint32_t     g_vfile_count = 0u;
static int          g_open_idx = -1;
static uint32_t     g_open_off = 0u;
static char         g_last_opened_path[132];

static int path_ieq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = (*a >= 'a' && *a <= 'z') ? (char)(*a - 32) : *a;
        char cb = (*b >= 'a' && *b <= 'z') ? (char)(*b - 32) : *b;
        if (ca != cb) return 0;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0');
}

int32_t z52_fs_stat_size(const char *path, uint32_t *out_size) {
    for (uint32_t i = 0u; i < g_vfile_count; i++) {
        if (path_ieq(g_vfiles[i].full_path, path)) {
            *out_size = g_vfiles[i].size;
            return Z52_FS_OK;
        }
    }
    return Z52_FS_ERR_STAT;
}

int32_t fw_fs_open(const char *path, uint32_t flags, uint32_t attr) {
    (void)flags; (void)attr;
    for (uint32_t i = 0u; i < g_vfile_count; i++) {
        if (path_ieq(g_vfiles[i].full_path, path)) {
            g_open_idx = (int)i;
            g_open_off = 0u;
            z52_strlcpy(g_last_opened_path, path, sizeof(g_last_opened_path));
            return 1;
        }
    }
    return -1;
}

int32_t fw_fs_close(int32_t fd) {
    (void)fd;
    g_open_idx = -1;
    return 0;
}

int32_t fw_fs_read(int32_t fd, void *buf, uint32_t len, uint32_t *got) {
    (void)fd;
    if (g_open_idx < 0 || (uint32_t)g_open_idx >= g_vfile_count) return -1;
    const mock_vfile_t *vf = &g_vfiles[g_open_idx];
    uint32_t rem = (g_open_off < vf->size) ? (vf->size - g_open_off) : 0u;
    uint32_t n = (len < rem) ? len : rem;
    if (n > 0u) memcpy(buf, vf->data + g_open_off, n);
    g_open_off += n;
    *got = n;
    return 0;
}

static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2u); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4u); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8u); }

static void build_ipu_stream(uint8_t *dst, uint16_t weight_val) {
    put16(dst + 0u, 0x4080u);
    put16(dst + 2u, 0x7000u);
    put16(dst + 4u, 0x4480u);
    put16(dst + 6u, 0x4C20u);
    put16(dst + 8u, 0x0020u);
    put16(dst + 10u, 0xA200u); /* coeff block with 256 weights + 16 biases */
    put16(dst + 12u, 0x0000u);
    put16(dst + 14u, 0x0000u);
    for (uint32_t k = 0u; k < 272u; ++k) {
        put16(dst + 16u + 2u * k, weight_val);
    }
    put16(dst + 16u + 2u * 272u, 0x0000u); /* end terminator */
}

static void init_stock_rom_and_models(void) {
    memset(g_stock_rom_slot9, 0, sizeof(g_stock_rom_slot9));
    memcpy(g_stock_rom_slot9, "PCNNP\0\0\0", 8u);
    put32(g_stock_rom_slot9 + 0x08u, FW_PCNNP_HDR_SIZE);
    put32(g_stock_rom_slot9 + 0x0Cu, 1u);
    put32(g_stock_rom_slot9 + 0x10u, FW_PCNNP_VERSION);
    put32(g_stock_rom_slot9 + 0x14u, 0x10000u);
    put32(g_stock_rom_slot9 + 0x18u, MOCK_HDR_END);
    put32(g_stock_rom_slot9 + 0x20u, MOCK_PAYLOAD);
    put32(g_stock_rom_slot9 + 0x28u, MOCK_TOTAL);
    put32(g_stock_rom_slot9 + 0x40u, 1u);
    put32(g_stock_rom_slot9 + 0x44u, 2u);
    put32(g_stock_rom_slot9 + 0x48u, 0x20u);
    build_ipu_stream(g_stock_rom_slot9 + MOCK_HDR_END, 0x3C00u); /* stock +1.0 */
    memcpy(g_stock_file, g_stock_rom_slot9, sizeof(g_stock_file));
    /* Initialize live NPU NC DRAM slot 9 with stock ROM image */
    memcpy(g_nc_slot9, g_stock_rom_slot9, sizeof(g_nc_slot9));

    memset(g_pcnnp_table_buf, 0, sizeof(g_pcnnp_table_buf));
    uint8_t *d9 = g_pcnnp_table_buf + 9u * 24u;
    put64(d9 + 0u, (uint64_t)(uintptr_t)g_stock_rom_slot9);
    put64(d9 + 8u, (uint64_t)(uintptr_t)(g_stock_rom_slot9 + sizeof(g_stock_rom_slot9)));
    put32(d9 + 16u, (uint32_t)sizeof(g_stock_rom_slot9));

    /* Build cross-body FurryKON-style Z8M1 v1 container: raw slot=4, tag=754 -> Z5 II slot 9! */
    memset(g_z8m1_file, 0, sizeof(g_z8m1_file));
    build_ipu_stream(g_z8m1_file + Z52_PCNNP_Z8M1_HEADER_SIZE, 0x4000u); /* custom +2.0 */
    uint32_t pcrc = z52_crc32(g_z8m1_file + Z52_PCNNP_Z8M1_HEADER_SIZE, MOCK_PAYLOAD);
    memcpy(g_z8m1_file, "Z8M1", 4u);
    put32(g_z8m1_file + 0x04u, Z52_PCNNP_Z8M1_VERSION);
    put32(g_z8m1_file + 0x08u, 4u);
    put32(g_z8m1_file + 0x10u, MOCK_PAYLOAD);
    put32(g_z8m1_file + 0x14u, pcrc);
    put32(g_z8m1_file + 0x1Cu, MOCK_HDR_END);
    put32(g_z8m1_file + 0x20u, 754u);
    put32(g_z8m1_file + 0x3Cu, z52_crc32(g_z8m1_file, 0x3Cu));

    /* Build bad-FP16 Z8M1 container (NaN weight inside valid CRC) */
    memcpy(g_bad_fp16_z8m1, g_z8m1_file, sizeof(g_bad_fp16_z8m1));
    put16(g_bad_fp16_z8m1 + Z52_PCNNP_Z8M1_HEADER_SIZE + 20u, 0x7E00u); /* NaN */
    uint32_t bad_crc = z52_crc32(g_bad_fp16_z8m1 + Z52_PCNNP_Z8M1_HEADER_SIZE, MOCK_PAYLOAD);
    put32(g_bad_fp16_z8m1 + 0x14u, bad_crc);
    put32(g_bad_fp16_z8m1 + 0x3Cu, z52_crc32(g_bad_fp16_z8m1, 0x3Cu));

    g_vfiles[0] = (mock_vfile_t){ "A:\\IMPORT\\PCNNP\\V33\\FURSUIT_V33C.PCN", g_z8m1_file, MOCK_Z8M1_SIZE };
    g_vfiles[1] = (mock_vfile_t){ "A:\\IMPORT\\PCNNP\\V33\\SLOT09.PCN", g_stock_file, MOCK_TOTAL };
    g_vfiles[2] = (mock_vfile_t){ "A:\\IMPORT\\PCNNP\\FAT32\\SHORT~1.PCN", g_z8m1_file, MOCK_Z8M1_SIZE };
    g_vfiles[3] = (mock_vfile_t){ "B:\\IMPORT\\PCNNP\\CARD_B.PCN", g_z8m1_file, MOCK_Z8M1_SIZE };
    g_vfiles[4] = (mock_vfile_t){ "A:\\IMPORT\\PCNNP\\V33\\BAD_FP16.PCN", g_bad_fp16_z8m1, MOCK_Z8M1_SIZE };
    g_vfiles[5] = (mock_vfile_t){ "A:\\IMPORT\\PCNNP\\V33\\BAD_FP16.BIN", g_bad_fp16_z8m1, MOCK_Z8M1_SIZE };
    g_vfile_count = 6u;
}

/* ---- Virtual browse_io for FilePickerWidget tests ---- */
static uint32_t bio_dcnt(void *u) { (void)u; return 2u; }
static char     bio_dat(void *u, uint32_t i) { (void)u; return (i == 0u) ? 'A' : 'B'; }
static uint32_t bio_mgen(void *u, char d) { (void)u; return z52_fs_mount_gen(d); }
static int      bio_cid(void *u, char d, uint8_t cid[16]) {
    (void)u;
    if (d == 'A') { memset(cid, 0xAA, 16u); return 1; }
    if (d == 'B') { memset(cid, 0xBB, 16u); return 1; }
    return 0;
}
static int bio_rec(void *u) { (void)u; return (g_rec_active_word >= 2u) ? 1 : 0; }
static int bio_dexists(void *u, char d, uint32_t g, const char *rel) {
    (void)u; (void)g;
    if (d == 'A') {
        return (strcmp(rel, "IMPORT\\PCNNP") == 0 ||
                strcmp(rel, "IMPORT\\PCNNP\\V33") == 0 ||
                strcmp(rel, "IMPORT\\PCNNP\\FAT32") == 0);
    }
    if (d == 'B') return strcmp(rel, "IMPORT\\PCNNP") == 0;
    return 0;
}
static int32_t bio_enum(
    void *u, char d, uint32_t g, const char *rel, z52_browse_emit_fn_t emit, void *ectx) {
    (void)u; (void)g;
    g_enum_calls++;
    if (d == 'A' && strcmp(rel, "IMPORT\\PCNNP") == 0) {
        z52_browse_raw_entry_t d1 = { "V33", "V33", 0u, 1u, 0u, 1u, 0u };
        z52_browse_raw_entry_t d2 = { "FAT32", "FAT32", 0u, 1u, 0u, 1u, 0u };
        z52_browse_raw_entry_t f1 = { "readme.txt", "README.TXT", 10u, 0u, 0u, 1u, 0u };
        emit(ectx, &d1); emit(ectx, &d2); emit(ectx, &f1);
        return Z52_ASSET_OK;
    }
    if (d == 'A' && strcmp(rel, "IMPORT\\PCNNP\\V33") == 0) {
        z52_browse_raw_entry_t f1 = { "FURSUIT_V33C.PCN", "FURSUIT.PCN", MOCK_Z8M1_SIZE, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t f2 = { "SLOT09.PCN", "SLOT09.PCN", MOCK_TOTAL, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t f3 = { "BAD_FP16.BIN", "BADFP16.BIN", MOCK_Z8M1_SIZE, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t f4 = { "notes.txt", "NOTES.TXT", 16u, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t f5 = { "._apple.bin", "._APPLE.BIN", 16u, 0u, 0u, 1u, 0u };
        emit(ectx, &f1); emit(ectx, &f2); emit(ectx, &f3); emit(ectx, &f4); emit(ectx, &f5);
        return Z52_ASSET_OK;
    }
    if (d == 'A' && strcmp(rel, "IMPORT\\PCNNP\\FAT32") == 0) {
        z52_browse_raw_entry_t f1 = { "VeryLongModelName.pcn", "SHORT~1.PCN", MOCK_Z8M1_SIZE, 0u, 0u, 1u, 0u };
        emit(ectx, &f1);
        return Z52_ASSET_OK;
    }
    if (d == 'B' && strcmp(rel, "IMPORT\\PCNNP") == 0) {
        z52_browse_raw_entry_t f1 = { "CARD_B.PCN", "CARD_B.PCN", MOCK_Z8M1_SIZE, 0u, 0u, 1u, 0u };
        emit(ectx, &f1);
        return Z52_ASSET_OK;
    }
    return Z52_ASSET_ERR_NOT_FOUND;
}
static const z52_browse_io_t k_bio = {
    .drive_count  = bio_dcnt,
    .drive_at     = bio_dat,
    .mount_gen    = bio_mgen,
    .read_cid     = bio_cid,
    .is_recording = bio_rec,
    .dir_exists   = bio_dexists,
    .enum_dir     = bio_enum,
};

static int send_evt(z52_view_stack_t *vs, uint32_t fw_evt, uint32_t live_gen) {
    const z52_view_frame_t *top = z52_view_current(vs);
    assert(top != NULL);
    z52_ui_action_t act;
    assert(z52_view_normalize_fw_event(fw_evt, 0, vs->domain, vs->session_gen, top->page_gen, vs->bound_mount_gen, &act));
    return z52_view_dispatch_event(vs, &act, live_gen);
}

static void init_xm6_dram_with_profile(int high_sens) {
    memset(g_xm6_mmu_buf, 0, sizeof(g_xm6_mmu_buf));
    memset(g_xm6_dram_buf, 0, sizeof(g_xm6_dram_buf));
    /* Map XM6 VA base 0x421F0000 (size 1 MB) -> g_xm6_dram_buf */
    put32(g_xm6_mmu_buf + 4u, 0x421F0000u);
    put64(g_xm6_mmu_buf + 8u, (uint64_t)(uintptr_t)g_xm6_dram_buf);
    uint16_t sz_mb = 1u;
    memcpy(g_xm6_mmu_buf + 0x10u, &sz_mb, 2u);

    const int16_t animal_hi[10]  = {820, 820, 680, 680, 680, 680, 820, 820, 680, 680};
    const int16_t animal_st[10]  = {941, 941, 801, 801, 801, 801, 941, 941, 801, 801};
    const uint32_t th_hi[3]      = {0x3E4CCCCDu, 0x3EB33333u, 0x3F266666u};
    const uint32_t th_st[3]      = {0x3E99999Au, 0x3F000000u, 0x3F4CCCCDu};
    const uint16_t veh = high_sens ? 850u : 981u;
    const uint16_t ref = high_sens ? 220u : 300u;
    const int16_t *ani = high_sens ? animal_hi : animal_st;
    const uint32_t *th = high_sens ? th_hi : th_st;

    uint64_t a_off = FW_XM6_ANIMAL_EFF_TH_VA - 0x421F0000u;
    uint64_t v_off = FW_XM6_VEHICLE_EFF_TH_VA - 0x421F0000u;
    for (uint32_t c = 0u; c < 2u; c++) {
        uint64_t delta = c ? FW_XM6_CLONE_DELTA : 0u;
        for (uint32_t i = 0u; i < 10u; i++) {
            uint16_t av = (uint16_t)ani[i];
            memcpy(g_xm6_dram_buf + a_off + delta + 2u * i, &av, 2u);
            memcpy(g_xm6_dram_buf + a_off + delta + 20u + 2u * i, &ref, 2u);
        }
        for (uint32_t i = 0u; i < 8u; i++) {
            memcpy(g_xm6_dram_buf + v_off + delta + 2u * i, &veh, 2u);
            memcpy(g_xm6_dram_buf + v_off + delta + 16u + 2u * i, &ref, 2u);
        }
        for (uint32_t i = 0u; i < 3u; i++) {
            put32(g_xm6_dram_buf + a_off + delta + 40u + 4u * i, th[i]);
            put32(g_xm6_dram_buf + v_off + delta + 32u + 4u * i, th[i]);
        }
    }
}

static void host_bump_service_calls(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ipu_service_enter(st);
    z52_pcnnp_ipu_service_exit(st);
}

int main(void) {
    init_stock_rom_and_models();
    char pbuf[132];
    char vbuf[64];

    /* 1. Strict root-confined path builder (root, subdir, traversal, truncation, >127 B) */
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "SLOT09.PCN") == 1u);
    assert(strcmp(pbuf, "A:\\IMPORT\\PCNNP\\SLOT09.PCN") == 0);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'a', "v33/cats/model.pcn") == 1u);
    assert(strcmp(pbuf, "A:\\IMPORT\\PCNNP\\v33\\cats\\model.pcn") == 0);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'C', "SLOT09.PCN") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "..\\WL.PATCH") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "V33\\..\\WL.PATCH") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', ".\\SLOT09.PCN") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "\\IMPORT\\PCNNP\\SLOT09.PCN") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "A:\\IMPORT\\PCNNP\\SLOT09.PCN") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "V33\\") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "V33\\\\SLOT09.PCN") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, 20u, 'A', "V33\\FURSUIT_V33C.PCN") == 0u); /* No truncation */
    char too_long[125];
    memset(too_long, 'X', 120u); too_long[120] = '\0';
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', too_long) == 0u); /* > 127 B rel */

    /* 2. FilePickerWidget browsing IMPORT\PCNNP on live online drives */
    z52_ui_mem_t *mem = z52_ui_mem();
    assert(z52_ui_mem_init(mem, g_pool_raw, 32768u, 16384u, 16384u) == Z52_UI_MEM_OK);
    z52_view_stack_t *vs = z52_ui_view_stack();

    static const z52_widget_info_viewer_t k_pcnnp_err_cfg = {
        .title        = {"模型加载失败", "Model Load Failed"},
        .body_zh      = NULL,
        .body_en      = NULL,
        .get_text     = z52_pcnnp_error_detail,
        .max_line_px  = 980u,
        .max_line_u16 = 38u,
    };
    static const z52_page_binding_t k_pcnnp_err_bind = {
        &k_z52_widget_info_viewer_page.base, &k_pcnnp_err_cfg, 1u, 102u, Z52_NAV_STAY,
        Z52_BIND_F_USES_UI_POOL, 0u
    };
    static const z52_widget_file_picker_t k_pcnnp_fp = {
        .title            = {"加载SD模型", "Load SD Model"},
        .dir              = "IMPORT\\PCNNP",
        .ext_filter       = ".pcn;.bin",
        .fixed_first_item = {"内置默认", "Stock (ROM)"},
        .on_file_picked   = z52_pcnnp_model_on_pick,
        .next_binding     = &k_pcnnp_err_bind,
        .browse_io        = &k_bio,
    };
    static const z52_page_binding_t k_pcnnp_fp_bind = {
        &k_z52_widget_file_picker_page.base, &k_pcnnp_fp, 1u, 101u, Z52_NAV_POP,
        Z52_BIND_F_CARD_BOUND | Z52_BIND_F_USES_UI_POOL, 0u
    };

    /* 2a. Navigate root -> V33/ -> pick FURSUIT_V33C.PCN (Z8M1 CRC OK) */
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    assert(vs->bound_drive == 'A' && vs->bound_mount_gen == 1u);
    z52_ui_view_snapshot_t snap;
    char rbuf[96];
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    /* Row 0 = Stock (ROM), Row 1 = FAT32/, Row 2 = V33/ */
    assert(snap.row_count == 3u);
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 0u, FW_LANG_EN, rbuf, sizeof(rbuf), snap.row_cfg), "Stock (ROM)") == 0);
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 2u, FW_LANG_EN, rbuf, sizeof(rbuf), snap.row_cfg), "V33/") == 0);

    vs->frames[0].row = 2u; /* Enter V33/ */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 1u);
    /* Multi-extension ".pcn;.bin": Row 0="..", Row 1=BAD_FP16.BIN, Row 2=FURSUIT_V33C.PCN, Row 3=SLOT09.PCN (.txt & ._apple.bin filtered out!) */
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert(snap.row_count == 4u);
    vs->frames[0].row = 2u; /* FURSUIT_V33C.PCN */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CLOSED);
    assert(vs->depth == 0u && z52_ui_mem_page_used(mem) == 0u);

    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    assert(st->last_error == Z52_PCNNP_ERR_OK);
    assert(st->sd_slot == 9u);
    assert(st->sd_format_mask == (1u << 9u));
    assert(st->sd_crc_mask == (1u << 9u));
    assert(st->ipu.live_mask == (1u << 9u));
    assert(st->ipu.commit_count == 1u);
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_z8m1_file + Z52_PCNNP_Z8M1_HEADER_SIZE, MOCK_PAYLOAD) == 0);
    assert(z52_staging_owner_load() == Z52_STAGE_OWNER_NONE);
    assert(strcmp(g_last_opened_path, "A:\\IMPORT\\PCNNP\\V33\\FURSUIT_V33C.PCN") == 0);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "") == 0);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_ZH, vbuf, sizeof(vbuf)), "") == 0);

    /* 2b. Overwrite confirmation when target slot is ALREADY live:
     * (1) Picking BAD_FP16.BIN while Slot 9 is live -> confirm -> YES pushes pcnnp_af_err InfoViewer via Z52_NAV_PUSH (0 recursive_blocks)!
     * (2) Picking SLOT09.PCN -> cancel (BACK) leaves Slot 9 live; confirm (OK) replaces Slot 9 with stock ROM! */
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_ZH);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    vs->frames[0].row = 2u; /* V33/ */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    vs->frames[0].row = 1u; /* BAD_FP16.BIN (valid Z8M1 header targeting live Slot 9 -> triggers confirm!) */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_CONFIRM);
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->recursive_blocks == 0u && vs->depth == 2u);
    assert((const z52_page_binding_t *)(uintptr_t)vs->frames[1].binding_va == &k_pcnnp_err_bind);
    assert(st->last_error == Z52_PCNNP_ERR_FP16_INVALID && st->ipu.live_mask == (1u << 9u));
    /* BACK pops InfoViewer cleanly back to FilePickerWidget at depth 1 */
    assert(send_evt(vs, Z52_FW_EVT_BACK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 1u && (const z52_page_binding_t *)(uintptr_t)vs->frames[0].binding_va == &k_pcnnp_fp_bind);
    /* P1 #4 regression: overwrite probe STILL works even when selected_rel_path[0] == '\0'! */
    z52_pcnnp_ram()->selected_rel_path[0] = '\0';
    vs->frames[0].row = 3u; /* SLOT09.PCN (targets live Slot 9 -> triggers overwrite confirm!) */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_CONFIRM);
    assert(st->ipu.live_mask == (1u << 9u)); /* Still live before user confirms */
    /* Cancel confirm with BACK -> stays on FilePicker, zero overwrite */
    assert(send_evt(vs, Z52_FW_EVT_BACK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && st->ipu.live_mask == (1u << 9u));
    /* Pick again and confirm with OK -> executes overwrite & closes */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_CONFIRM);
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CLOSED);
    assert(st->last_error == Z52_PCNNP_ERR_OK);
    assert(st->sd_stock_mask == (1u << 9u));
    assert(st->ipu.live_mask == 0u);
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_stock_rom_slot9 + MOCK_HDR_END, MOCK_PAYLOAD) == 0);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_ZH, vbuf, sizeof(vbuf)), "S09(同内置)") == 0);

    /* 2c. FAT32 8.3 SFN fallback when LFN stat fails on same locked volume */
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    vs->frames[0].row = 1u; /* FAT32/ */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    vs->frames[0].row = 1u; /* VeryLongModelName.pcn -> SFN SHORT~1.PCN */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CLOSED);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->sd_crc_mask == (1u << 9u));
    assert(st->ipu.live_mask == (1u << 9u));
    assert(strcmp(g_last_opened_path, "A:\\IMPORT\\PCNNP\\FAT32\\SHORT~1.PCN") == 0);

    /* 2d. Fixed first item 'Stock (ROM)' (ref == NULL) triggers gated ROM rollback cleanly */
    uint32_t rb_before = st->ipu.rollback_count;
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_ZH);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    vs->frames[0].row = 0u; /* Stock (ROM) */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CLOSED);
    assert(st->sd_finished == 0u && st->sd_format_mask == 0u && st->last_error == 0u);
    assert(st->ipu.live_mask == 0u && st->ipu.rollback_count == rb_before + 1u);
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_stock_rom_slot9 + MOCK_HDR_END, MOCK_PAYLOAD) == 0);
    assert(z52_pcnnp_ram()->selected_rel_path[0] == '\0');
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "") == 0);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_ZH, vbuf, sizeof(vbuf)), "") == 0);

    /* 3. Recording gate: FilePicker does 0 SD enum & on_pick rejects without spawning worker */
    g_rec_active_word = 2u;
    uint32_t enum_before = g_enum_calls;
    uint32_t spawns_before = g_worker_spawn_calls;
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    assert(g_enum_calls == enum_before);
    assert(z52_view_current(vs)->item_count == 1u); /* Only fixed Stock (ROM) row */
    assert(z52_view_pop(vs) == Z52_VIEW_OK);

    z52_file_ref_t valid_ref;
    memset(&valid_ref, 0, sizeof(valid_ref));
    valid_ref.drive = 'A';
    valid_ref.mount_gen = 1u;
    strcpy(valid_ref.root_dir, "IMPORT\\PCNNP");
    strcpy(valid_ref.rel_path, "V33\\FURSUIT_V33C.PCN");
    strcpy(valid_ref.display_name, "FURSUIT_V33C.PCN");
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_RECORDING && st->sd_rec_skips == 1u);
    assert(g_worker_spawn_calls == spawns_before);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "REC") == 0);
    g_rec_active_word = 0u;

    /* 4. Unmounted cards, Card B fallback, stale mount_gen, wrong root, dir, and traversal rejections */
    spawns_before = g_worker_spawn_calls;

    /* 4a. All cards unmounted -> FilePicker shows only Stock (ROM) without enumerating */
    g_gen_a = 2u; g_gen_b = 2u;
    enum_before = g_enum_calls;
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    assert(g_enum_calls == enum_before);
    assert(z52_view_current(vs)->item_count == 1u);
    assert(z52_view_pop(vs) == Z52_VIEW_OK);

    /* 4b. Card A ejected & Card B online -> explicit pick from Card B works without reboot! */
    g_gen_b = 3u;
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    assert(vs->bound_drive == 'B' && vs->bound_mount_gen == 3u);
    vs->frames[0].row = 1u; /* CARD_B.PCN */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_b) == Z52_VIEW_EVT_CLOSED);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->sd_drive == 'B' && st->sd_mount_gen == 3u);
    assert(st->ipu.live_mask == (1u << 9u));
    assert(strcmp(g_last_opened_path, "B:\\IMPORT\\PCNNP\\CARD_B.PCN") == 0);
    /* Restore ROM & put Card A back online at gen=1 for remaining checks */
    (void)z52_pcnnp_model_on_pick(0u, NULL, NULL);
    assert(st->ipu.live_mask == 0u);
    g_gen_a = 1u; g_gen_b = 1u;
    spawns_before = g_worker_spawn_calls;

    /* 4c. Stale mount_gen FileRef rejected */
    z52_file_ref_t bad_ref = valid_ref;
    bad_ref.mount_gen = 3u;
    (void)z52_pcnnp_model_on_pick(1u, &bad_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_STALE_MOUNT && g_worker_spawn_calls == spawns_before);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Card Changed") == 0);

    /* 4d. Traversal & wrong root_dir & directory flag rejected without touching FS */
    bad_ref = valid_ref;
    strcpy(bad_ref.rel_path, "..\\WL.PATCH");
    (void)z52_pcnnp_model_on_pick(1u, &bad_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_IO_FAIL && g_worker_spawn_calls == spawns_before);
    assert(z52_pcnnp_ram()->selected_rel_path[0] == '\0');
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Invalid") == 0);

    bad_ref = valid_ref;
    strcpy(bad_ref.root_dir, "IMPORT\\PHOTO");
    (void)z52_pcnnp_model_on_pick(1u, &bad_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_IO_FAIL && g_worker_spawn_calls == spawns_before);

    bad_ref = valid_ref;
    bad_ref.flags = Z52_FREF_F_DIR;
    (void)z52_pcnnp_model_on_pick(1u, &bad_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_IO_FAIL && g_worker_spawn_calls == spawns_before);

    /* 5. QSD2 subdirectory matching & 48 B boundary + generation invalidation */
    volatile z52_qemu_vfs_t *vfs = z52_qemu_vfs();
    memset((void *)vfs, 0, sizeof(*vfs));
    vfs->magic = Z52_QEMU_VFS_MAGIC;
    vfs->generation = 5u;
    vfs->count = 2u;
    vfs->entries[0].payload_va = (uint64_t)(uintptr_t)g_z8m1_file;
    vfs->entries[0].payload_size = MOCK_Z8M1_SIZE;
    vfs->entries[0].flags = Z52_QEMU_VFS_FLAG_VALID;
    strcpy((char *)vfs->entries[0].rel_path, "IMPORT/PCNNP/SUB/FUR.PCN");
    vfs->entries[1].payload_va = (uint64_t)(uintptr_t)g_stock_file;
    vfs->entries[1].payload_size = MOCK_TOTAL;
    vfs->entries[1].flags = Z52_QEMU_VFS_FLAG_VALID;
    strcpy((char *)vfs->entries[1].rel_path, "Q:\\IMPORT\\PCNNP\\SUB\\SLOT09.PCN");

    g_gen_q = (vfs->generation << 1) | 1u;
    z52_file_ref_t q_ref;
    memset(&q_ref, 0, sizeof(q_ref));
    q_ref.drive = 'Q';
    q_ref.mount_gen = g_gen_q;
    strcpy(q_ref.root_dir, "IMPORT\\PCNNP");
    strcpy(q_ref.rel_path, "SUB\\FUR.PCN");
    strcpy(q_ref.display_name, "FUR.PCN");
    (void)z52_pcnnp_model_on_pick(1u, &q_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->sd_crc_mask == (1u << 9u));

    /* QSD2 path >= 48 B fails cleanly without prefix match or OOB */
    strcpy(q_ref.rel_path, "SUB\\VERY_LONG_SUBDIR_NAME_THAT_EXCEEDS_QSD2_48B_LIMIT.PCN");
    (void)z52_pcnnp_model_on_pick(1u, &q_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_IO_FAIL && st->sd_format_mask == 0u);

    /* QSD2 generation bump immediately invalidates previously verified state */
    strcpy(q_ref.rel_path, "SUB\\SLOT09.PCN");
    strcpy(q_ref.display_name, "SLOT09.PCN");
    (void)z52_pcnnp_model_on_pick(1u, &q_ref, Z52_FP_PICK_CONFIRMED);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->sd_stock_mask == (1u << 9u));
    g_gen_q += 2u;
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Card Changed") == 0);
    g_gen_q = 0u;

    /* 6. Async request cancellation while worker is queued/running */
    g_gen_a = 1u;
    g_worker_auto_run = 0;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->sd_busy == Z52_PCNNP_QUEUED);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Loading") == 0);
    /* Cancel via Stock (ROM) while worker hasn't run yet -> bumps sd_request, clears path */
    __atomic_store_n(&st->sd_busy, Z52_PCNNP_RUNNING, __ATOMIC_RELEASE);
    (void)z52_pcnnp_model_on_pick(0u, NULL, NULL);
    assert(z52_pcnnp_ram()->selected_rel_path[0] == '\0');
    /* Re-queue and bump sd_request before worker consumes -> Z52_PCNNP_ERR_CANCELLED */
    __atomic_store_n(&st->sd_busy, 0u, __ATOMIC_RELEASE);
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->sd_busy == Z52_PCNNP_QUEUED);
    __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
    z52_pcnnp_scan_pending();
    assert(st->sd_busy == 0u && st->last_error == Z52_PCNNP_ERR_CANCELLED);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Cancel") == 0);
    g_worker_auto_run = 1;

    /* 7. Warm wakeup recovery: patch RAM zeroed while XM6 DRAM retains HIGH_SENS + SD dual-copy has HIGH_SENS */
    g_gen_a = 5u;
    reset_cfg_disk();
    {
        z52_pcnnp_cfg_record_t seed;
        z52_pcnnp_cfg_init_defaults(&seed);
        seed.sensitivity_mode = Z52_PCNNP_MODE_HIGH_SENS;
        seed.auto_load = 1u;
        seed.active_mask = 0u;
        assert(z52_pcnnp_cfg_encode_copy(&seed, 1u, g_cfg_copy[0]) == Z52_PCNNP_CFG_OK);
        g_cfg_len[0] = Z52_PCNNP_CFG_BYTES;
        g_cfg_present[0] = 1u;
    }
    init_xm6_dram_with_profile(1);
    memset(g_pcnnp_ram_buf, 0, sizeof(g_pcnnp_ram_buf));
    z52_pcnnp_init();
    st->ipu.submits = 1u;
    st->ipu.completes = 1u; /* IPU settled */
    z52_pcnnp_tick();
    z52_pcnnp_scan_pending();
    assert(st->magic == Z52_PCNNP_MAGIC && st->version == Z52_PCNNP_VERSION);
    assert(st->mode == Z52_PCNNP_MODE_HIGH_SENS && st->applied_mode == Z52_PCNNP_MODE_HIGH_SENS);
    assert(st->xm6_foreign == 0u && st->xm6_backup_ready == 1u);
    assert(st->sd_finished == 0u && z52_pcnnp_ram()->selected_rel_path[0] == '\0');
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "") == 0);
    assert(strcmp(z52_pcnnp_slots_summary(FW_LANG_EN, vbuf, sizeof(vbuf)), "All ROM") == 0);
    assert(z52_pcnnp_has_live() == 0u);
    assert(z52_pcnnp_slot_is_stock_9() == 1u);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_EN, vbuf, sizeof(vbuf)), "ROM") == 0);

    /* Post-wakeup pick on new mount_gen succeeds cleanly */
    valid_ref.mount_gen = 5u;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->sd_crc_mask == (1u << 9u));
    assert(st->ipu.live_mask == (1u << 9u));
    assert(z52_pcnnp_has_live() == 1u && z52_pcnnp_slot_is_stock_9() == 0u);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_EN, vbuf, sizeof(vbuf)), "FURSUIT_V33C") == 0);
    assert(strcmp(z52_pcnnp_slots_summary(FW_LANG_EN, vbuf, sizeof(vbuf)), "1/10 Custom") == 0);
    assert(strcmp(z52_pcnnp_restore_all_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "1 slot") == 0);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "") == 0);
    assert(strcmp(z52_pcnnp_short_label(Z52_PCNNP_MODE_HIGH_SENS), "HI/1S") == 0);
    uint32_t commits_after_load = st->ipu.commit_count;

    /* 8. Overwrite confirm triggered when picking live slot; confirmed pick hits fast No-op */
    z52_view_result_t ow = z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(ow.op == Z52_VIEW_RES_BEGIN_CONFIRM && ow.param == 9u);
    assert(strcmp(z52_ui_confirm_get_prompt(), "Overwrite S09 model?") == 0);
    z52_view_result_t ow_ok = z52_pcnnp_model_on_pick(1u, &valid_ref, Z52_FP_PICK_CONFIRMED);
    assert(ow_ok.op == Z52_VIEW_RES_POP);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->ipu.commit_count == commits_after_load);

    /* 9. Conservative hot-eject auto-rollback + reinsert (NO auto-reload) + explicit re-pick WITHOUT reboot */
    g_gen_a = 6u; /* Ejected */
    z52_pcnnp_tick();
    assert(st->ipu.rollback_pending == 1u && st->ipu.rollback_reason == Z52_PCNNP_ERR_STALE_MOUNT);
    z52_pcnnp_scan_pending();
    assert(st->ipu.rollback_pending == 0u && st->ipu.live_mask == 0u);
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_stock_rom_slot9 + MOCK_HDR_END, MOCK_PAYLOAD) == 0);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Card Changed") == 0);

    /* Reinsert Card A at mount_gen=7: MUST NOT auto-reload, but explicit FilePicker re-pick succeeds! */
    g_gen_a = 7u;
    z52_pcnnp_tick();
    assert(st->ipu.live_mask == 0u);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Card Changed") == 0);
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    assert(vs->bound_drive == 'A' && vs->bound_mount_gen == 7u);
    vs->frames[0].row = 2u; /* V33/ */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    vs->frames[0].row = 2u; /* FURSUIT_V33C.PCN */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CLOSED);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->ipu.live_mask == (1u << 9u));
    assert(st->sd_drive == 'A' && st->sd_mount_gen == 7u);
    /* Card A was swapped (gen 5 -> 7): dual-copy cfg stays locked to boot gen=5 and refuses write! */
    assert(st->persist_error == 1u);
    (void)z52_pcnnp_model_on_pick(0u, NULL, NULL);
    assert(st->ipu.live_mask == 0u);

    /* 10. Shared staging pool contention with PTP FS returns STAGING_BUSY */
    valid_ref.mount_gen = 7u;
    assert(z52_staging_try_acquire(Z52_STAGE_OWNER_PTP_FS) == 1);
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_STAGING_BUSY && st->ipu.live_mask == 0u);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Stage Busy") == 0);
    z52_staging_release(Z52_STAGE_OWNER_PTP_FS);

    /* 11. Bad FP16 candidate (valid CRC, contains NaN) pushes error detail popup before closing IPU gate */
    z52_file_ref_t fp16_ref = valid_ref;
    strcpy(fp16_ref.rel_path, "V33\\BAD_FP16.PCN");
    strcpy(fp16_ref.display_name, "BAD_FP16.PCN");
    z52_view_result_t err_res = z52_pcnnp_model_on_pick(1u, &fp16_ref, NULL);
    assert(err_res.op == Z52_VIEW_RES_PUSH);
    assert(st->last_error == Z52_PCNNP_ERR_FP16_INVALID && st->ipu.live_mask == 0u);
    assert(st->ipu.last_fail_offset == 20u);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "S09 (FP16)") == 0);
    char ebuf[256];
    const char *ed = z52_pcnnp_error_detail(FW_LANG_EN, ebuf, sizeof(ebuf));
    assert(strstr(ed, "BAD_FP16.PCN") != NULL && strstr(ed, "Invalid FP16") != NULL);

    /* 12. IPU admission hooks (Slots 80..85): ready_acq/probe, take, post, submit, complete */
    uint64_t r[8] = {0};
    r[0] = 1ULL; z52_pcnnp_ipu_ready_acq_after(r);
    assert(r[0] == 1ULL && st->ipu.gate_word == 1u);
    r[0] = 1ULL; z52_pcnnp_ipu_ready_probe_after(r);
    assert(r[0] == 1ULL && st->ipu.gate_word == 1u); /* Probe never reserves */
    r[0] = 0ULL; z52_pcnnp_ipu_take_after(r);
    assert(st->ipu.gate_word == 0u); /* NULL take releases reservation */
    r[0] = 1ULL; z52_pcnnp_ipu_ready_acq_after(r);
    assert(st->ipu.gate_word == 1u);
    z52_pcnnp_ipu_post_after(r);
    assert(st->ipu.gate_word == 0u);
    /* Submit & complete tracking on service node #3 and driver node #5 */
    uint32_t sub_before = st->ipu.submits;
    uint32_t cmp_before = st->ipu.completes;
    uint64_t svc3 = (uint64_t)(uintptr_t)(g_mock_svc_nodes + 3u * 0x48u);
    uint64_t drv5 = (uint64_t)(uintptr_t)(g_mock_drv_nodes + 5u * 0x38u);
    put64(g_mock_drv_nodes + 5u * 0x38u + 48u, svc3);
    r[0] = 0ULL; r[3] = svc3; z52_pcnnp_ipu_submit_after(r);
    assert(st->ipu.pending_mask == (1u << 3u) && st->ipu.submits == sub_before + 1u && st->ipu.inflight_peak == 1u);
    r[0] = drv5; z52_pcnnp_ipu_complete_before(r);
    z52_pcnnp_ipu_complete_after(r);
    assert(st->ipu.pending_mask == 0u && st->ipu.completes == cmp_before + 1u);
    assert(st->ipu.observer_gap == 0u);

    /* 13. Busy IPU queue returns IPU_BUSY cleanly and reopens admission */
    g_host_queues_diag = (1u << 4);
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_IPU_BUSY);
    assert((st->ipu.gate_word & Z52_IPU_GATE_CLOSED) == 0u);
    assert(st->ipu.quiet_diag != 0u);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "IPU Busy") == 0);
    g_host_queues_diag = 0u;

    /* 14. Readback fault injection -> automatic closed-gate ROM rollback + gate reopened */
    g_host_corrupt_write = 1;
    uint32_t rb_cnt = st->ipu.rollback_count;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    g_host_corrupt_write = 0;
    assert(st->last_error == Z52_PCNNP_ERR_READBACK_FAIL);
    assert(st->ipu.rollback_count == rb_cnt + 1u);
    assert(st->ipu.live_mask == 0u && st->ipu.fault_isolated == 0u);
    assert((st->ipu.gate_word & Z52_IPU_GATE_CLOSED) == 0u);
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_stock_rom_slot9 + MOCK_HDR_END, MOCK_PAYLOAD) == 0);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Rolled Back") == 0);

    /* 14b. Unaligned tail-byte corruption (last byte of payload) caught with exact last_fail_offset */
    g_host_corrupt_tail = 1;
    rb_cnt = st->ipu.rollback_count;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    g_host_corrupt_tail = 0;
    assert(st->last_error == Z52_PCNNP_ERR_READBACK_FAIL);
    assert(st->ipu.last_fail_offset == MOCK_PAYLOAD - 1u);
    assert(st->ipu.rollback_count == rb_cnt + 1u && st->ipu.live_mask == 0u);
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_stock_rom_slot9 + MOCK_HDR_END, MOCK_PAYLOAD) == 0);

    /* 14c. P0-2: z52_pcnnp_ipu_retire_if_gapped() while CLOSED MUST NOT reopen gate */
    st->ipu.observer_gap = 1u;
    st->ipu.gate_word = Z52_IPU_GATE_CLOSED;
    z52_pcnnp_ipu_retire_if_gapped(st);
    assert(st->ipu.gate_word == Z52_IPU_GATE_CLOSED);
    /* Once OPEN, retire_if_gapped cleanly transitions to RETIRED */
    st->ipu.gate_word = 0u;
    z52_pcnnp_ipu_retire_if_gapped(st);
    assert(st->ipu.gate_word == Z52_IPU_GATE_RETIRED);
    st->ipu.observer_gap = 0u;
    st->ipu.gate_word = 0u;

    /* 14d. P0-3: Pre-drain dma_hits bump before commit MUST NOT trigger false FAULT_ISOLATED */
    uint64_t dma_r[4] = { 0ULL, (uint64_t)(uintptr_t)g_nc_slot9, 0ULL, 64ULL };
    z52_pcnnp_dma_obs_before(dma_r);
    assert(st->ipu.dma_hits == 1u && st->ipu.observer_gap == 0u);
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->ipu.live_mask == (1u << 9u));
    z52_pcnnp_tick();
    assert(st->ipu.fault_isolated == 0u && st->ipu.live_mask == (1u << 9u));

    /* 14e. P2-1 + Plan B: Multi-slot UI check & single-slot rollback leaves other live slots intact */
    st->sd_slot = 0u;
    st->sd_stock_mask = 1u;
    strcpy(z52_pcnnp_ram()->selected_name, "SLOT00.PCN");
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "S00 (Stock)") == 0);
    assert(z52_pcnnp_slot_is_stock_9() == 0u);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_EN, vbuf, sizeof(vbuf)), "FURSUIT_V33C") == 0);
    /* Simulate a second live slot on Card B (Slot 2) coexisting with Slot 9 on Card A */
    st->persist_error = 0u; /* Clear stale-mount warning from Section 9 swap test */
    g_gen_b = 3u;
    strcpy(z52_pcnnp_ram()->slot_name[2], "CUSTOM_S02");
    z52_pcnnp_ram()->slot_vol[2] = z52_pcnnp_pack_vol('B', 3u);
    st->ipu.live_mask |= (1u << 2u);
    assert(strcmp(z52_pcnnp_slots_summary(FW_LANG_EN, vbuf, sizeof(vbuf)), "2/10 Custom") == 0);
    assert(strcmp(z52_pcnnp_short_label(Z52_PCNNP_MODE_STOCK), "STD/2S") == 0);
    /* Per-slot hot-eject test: ejecting Card A rolls back ONLY Slot 9 in NPU, preserving Card B Slot 2 */
    uint32_t saved_gen_a = g_gen_a;
    g_gen_a = saved_gen_a + 1u;
    z52_pcnnp_tick();
    assert((z52_pcnnp_ram()->rollback_slot_mask & (1u << 9u)) != 0u);
    assert((z52_pcnnp_ram()->rollback_slot_mask & (1u << 2u)) == 0u);
    z52_pcnnp_scan_pending();
    assert(st->ipu.live_mask == (1u << 2u));
    assert(z52_pcnnp_slot_is_stock_9() == 1u && z52_pcnnp_slot_is_stock_2() == 0u);
    assert(strcmp(z52_pcnnp_slot_value_2(FW_LANG_EN, vbuf, sizeof(vbuf)), "CUSTOM_S02") == 0);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_EN, vbuf, sizeof(vbuf)), "ROM") == 0);
    g_gen_a = saved_gen_a;
    /* Re-load Slot 9 on Card A, then verify manual single-slot restore of Slot 9 preserves Slot 2 */
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->ipu.live_mask == ((1u << 9u) | (1u << 2u)));
    st->sd_slot = 9u;
    assert(z52_pcnnp_slot_restore_9() == Z52_COMMIT_OK);
    assert(st->ipu.live_mask == (1u << 2u));
    assert(z52_pcnnp_slot_is_stock_9() == 1u && z52_pcnnp_slot_is_stock_2() == 0u);
    assert(strcmp(z52_pcnnp_slot_value_2(FW_LANG_EN, vbuf, sizeof(vbuf)), "CUSTOM_S02") == 0);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_EN, vbuf, sizeof(vbuf)), "ROM") == 0);
    /* Clean up synthetic Slot 2 bit before next scenarios */
    st->ipu.live_mask = 0u;
    z52_pcnnp_ram()->slot_name[2][0] = '\0';
    z52_pcnnp_ram()->slot_vol[2] = 0ULL;
    g_gen_b = 1u;

    /* 14f. P1-2: Cancellation mid-write rolls back cleanly (never leaves cancelled weights live) */
    g_host_sd_req_ptr = &st->sd_request;
    g_host_cancel_mid_write = 1;
    rb_cnt = st->ipu.rollback_count;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_CANCELLED);
    assert(st->ipu.live_mask == 0u && st->ipu.rollback_count == rb_cnt + 1u);
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_stock_rom_slot9 + MOCK_HDR_END, MOCK_PAYLOAD) == 0);

    /* 14g. P1-6: Unsolicited ipu_service invocation mid-write (service_calls bump) rolls back */
    g_host_svc_bump_fn = host_bump_service_calls;
    g_host_svc_wakeup_mid_write = 1;
    rb_cnt = st->ipu.rollback_count;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_READBACK_FAIL);
    assert(st->ipu.live_mask == 0u && st->ipu.rollback_count == rb_cnt + 1u);
    assert(st->ipu.service_calls >= 1u);
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_stock_rom_slot9 + MOCK_HDR_END, MOCK_PAYLOAD) == 0);

    /* 14h. P1-3: Stale rollback_pending cleared on new valid pick (scan_pending does not wipe it) */
    st->ipu.rollback_pending = 1u;
    st->ipu.rollback_reason = Z52_PCNNP_ERR_STALE_MOUNT;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->ipu.live_mask == (1u << 9u));
    assert(st->ipu.rollback_pending == 0u);
    z52_pcnnp_scan_pending(); /* Must be a no-op, NOT wipe newly loaded Slot 9! */
    assert(st->ipu.live_mask == (1u << 9u) && st->last_error == Z52_PCNNP_ERR_OK);
    (void)z52_pcnnp_model_on_pick(0u, NULL, NULL);
    assert(st->ipu.live_mask == 0u);

    /* 15. Rollback fault injection -> FAULT_ISOLATED (gate stays CLOSED, future picks blocked) */
    g_host_corrupt_write = 1;
    g_host_corrupt_rollback = 1;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    g_host_corrupt_write = 0;
    g_host_corrupt_rollback = 0;
    assert(st->last_error == Z52_PCNNP_ERR_ROLLBACK_FAIL);
    assert(st->ipu.fault_isolated == 1u);
    assert((st->ipu.gate_word & Z52_IPU_GATE_CLOSED) != 0u);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "FAULT") == 0);
    assert(strcmp(z52_pcnnp_short_label(0u), "FAULT") == 0);
    /* Subsequent pick refused immediately with FAULT_ISOLATED */
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_FAULT_ISOLATED);

    /* 16. Zero-SNOR Dual-Copy SD Persistence + Auto-Load on Boot E2E */
    /* 16a. Dual-copy alternating commit, readback verify, single-copy recovery, corrupt/unsupported lockout */
    g_gen_a = 11u; g_gen_b = 1u; g_cid_a_byte = 0xAAu;
    reset_cfg_disk();
    uint8_t scratch4k[Z52_PCNNP_CFG_SCRATCH_BYTES];
    z52_pcnnp_cfg_session_t cs;
    assert(z52_pcnnp_cfg_load(&cs, 'A', 11u, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_OK);
    assert(cs.status == Z52_PCNNP_CFG_ST_EMPTY && cs.rec.auto_load == 1u && cs.rec.sensitivity_mode == 0u && cs.allow_overwrite == 1u);
    cs.rec.sensitivity_mode = Z52_PCNNP_MODE_HIGH_SENS;
    assert(z52_pcnnp_cfg_commit(&cs, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_OK);
    assert(cs.active_slot == 0u && cs.active_seq == 1u && g_cfg_present[0] == 1u && g_cfg_present[1] == 0u);
    cs.rec.auto_load = 0u;
    assert(z52_pcnnp_cfg_commit(&cs, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_OK);
    assert(cs.active_slot == 1u && cs.active_seq == 2u && g_cfg_present[1] == 1u);
    /* Corrupt readback rejected without advancing active_slot/seq */
    g_cfg_corrupt_readback = 1;
    assert(z52_pcnnp_cfg_commit(&cs, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_ERR_VERIFY);
    g_cfg_corrupt_readback = 0;
    assert(cs.active_slot == 1u && cs.active_seq == 2u);
    /* Recording active rejected */
    g_rec_active_word = 2u;
    assert(z52_pcnnp_cfg_commit(&cs, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_ERR_RECORDING);
    g_rec_active_word = 0u;
    /* Corrupt copy 0 -> single-copy recovery from copy 1 (seq=2) */
    g_cfg_copy[0][0] ^= 0xFFu;
    assert(z52_pcnnp_cfg_load(&cs, 'A', 11u, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_OK);
    assert(cs.status == Z52_PCNNP_CFG_ST_SINGLE_COPY && cs.active_slot == 1u && cs.active_seq == 2u && cs.rec.auto_load == 0u);
    /* Corrupt both copies -> ST_ALL_CORRUPT, allow_overwrite == 0, commit locked out */
    g_cfg_copy[1][20] ^= 0xFFu;
    assert(z52_pcnnp_cfg_load(&cs, 'A', 11u, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_OK);
    assert(cs.status == Z52_PCNNP_CFG_ST_ALL_CORRUPT && cs.allow_overwrite == 0u);
    assert(z52_pcnnp_cfg_commit(&cs, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_ERR_LOCKED);
    /* Unknown future version (v99 with valid CRC32) -> ST_UNSUPPORTED, allow_overwrite == 0 */
    reset_cfg_disk();
    z52_pcnnp_cfg_record_t fut;
    z52_pcnnp_cfg_init_defaults(&fut);
    assert(z52_pcnnp_cfg_encode_copy(&fut, 1u, g_cfg_copy[0]) == Z52_PCNNP_CFG_OK);
    put16(g_cfg_copy[0] + 4u, 99u);
    put32(g_cfg_copy[0] + 16u, z52_pcnnp_cfg_calc_crc32(g_cfg_copy[0]));
    g_cfg_len[0] = Z52_PCNNP_CFG_BYTES;
    g_cfg_present[0] = 1u;
    assert(z52_pcnnp_cfg_load(&cs, 'A', 11u, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_OK);
    assert(cs.status == Z52_PCNNP_CFG_ST_UNSUPPORTED && cs.allow_overwrite == 0u);
    assert(z52_pcnnp_cfg_commit(&cs, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_ERR_LOCKED);

    /* 16b. End-to-end persistence: set HIGH_SENS + load Slot 9 -> simulate full cold boot -> BOTH auto-restore! */
    reset_cfg_disk();
    init_xm6_dram_with_profile(0);
    memcpy(g_nc_slot9, g_stock_rom_slot9, sizeof(g_nc_slot9));
    memset(g_pcnnp_ram_buf, 0, sizeof(g_pcnnp_ram_buf));
    z52_pcnnp_init();
    assert(z52_pcnnp_auto_load_get() == 1u);
    assert(z52_pcnnp_sens_set(2u) == 0); /* HIGH_SENS -> flushed to PCNNP0.BIN */
    assert(st->mode == Z52_PCNNP_MODE_HIGH_SENS && st->persist_error == 0u);
    valid_ref.mount_gen = 11u;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->ipu.live_mask == (1u << 9u) && st->persist_error == 0u);
    assert(z52_pcnnp_ram()->saved_mask == (1u << 9u));
    assert(g_cfg_present[0] == 1u && g_cfg_present[1] == 1u); /* seq=1 sens -> copy0, seq=2 slot9 -> copy1 */

    /* Simulate full cold reboot: zero patch RAM & restore stock ROM into NPU DRAM */
    init_xm6_dram_with_profile(0);
    memcpy(g_nc_slot9, g_stock_rom_slot9, sizeof(g_nc_slot9));
    memset(g_pcnnp_ram_buf, 0, sizeof(g_pcnnp_ram_buf));
    z52_pcnnp_init();
    st->ipu.submits = 1u;
    st->ipu.completes = 1u;
    z52_pcnnp_tick();
    assert(z52_pcnnp_ram()->boot_restore_state == Z52_PCNNP_RESTORE_PENDING);
    z52_pcnnp_scan_pending();
    assert(z52_pcnnp_ram()->boot_restore_state == Z52_PCNNP_RESTORE_DONE);
    assert(st->mode == Z52_PCNNP_MODE_HIGH_SENS && st->applied_mode == Z52_PCNNP_MODE_HIGH_SENS);
    assert(st->ipu.live_mask == (1u << 9u));
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_z8m1_file + Z52_PCNNP_Z8M1_HEADER_SIZE, MOCK_PAYLOAD) == 0);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_EN, vbuf, sizeof(vbuf)), "FURSUIT_V33C") == 0);
    assert(strcmp(z52_pcnnp_short_label(st->mode), "HI/1S") == 0);
    g_lang = FW_LANG_ZH;
    assert(strcmp(z52_pcnnp_short_label(Z52_PCNNP_MODE_HIGH_SENS), "高敏/1槽") == 0);
    assert(strcmp(z52_pcnnp_short_label(Z52_PCNNP_MODE_STOCK), "标准/1槽") == 0);
    assert(strcmp(z52_pcnnp_short_label(Z52_PCNNP_MODE_STRICT), "低敏/1槽") == 0);
    g_lang = FW_LANG_EN;

    /* 16c. Toggle "Custom Models" OFF -> IMMEDIATELY rolls back NPU to stock ROM while preserving
     *      saved_mask, stays ROM across cold reboot (sensitivity still restores), toggling ON
     *      IMMEDIATELY re-applies remembered Slot 9, and manually picking a model while OFF
     *      automatically re-enables the master switch! */
    assert(z52_pcnnp_auto_load_set(0u) == Z52_COMMIT_OK);
    assert(z52_pcnnp_auto_load_get() == 0u && st->persist_error == 0u);
    assert(st->ipu.live_mask == 0u && z52_pcnnp_ram()->saved_mask == (1u << 9u));
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_stock_rom_slot9 + MOCK_HDR_END, MOCK_PAYLOAD) == 0);
    assert(strcmp(z52_pcnnp_slots_summary(FW_LANG_EN, vbuf, sizeof(vbuf)), "1 Saved") == 0);
    init_xm6_dram_with_profile(0);
    memcpy(g_nc_slot9, g_stock_rom_slot9, sizeof(g_nc_slot9));
    memset(g_pcnnp_ram_buf, 0, sizeof(g_pcnnp_ram_buf));
    z52_pcnnp_init();
    st->ipu.submits = 1u;
    st->ipu.completes = 1u;
    z52_pcnnp_tick();
    z52_pcnnp_scan_pending();
    assert(st->mode == Z52_PCNNP_MODE_HIGH_SENS && st->applied_mode == Z52_PCNNP_MODE_HIGH_SENS);
    assert(z52_pcnnp_auto_load_get() == 0u);
    assert(st->ipu.live_mask == 0u && st->ipu.commit_count == 0u);
    assert(z52_pcnnp_has_live() == 1u); /* Saved slot still visible for Restore All */
    assert(z52_pcnnp_slot_is_stock_9() == 0u);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_EN, vbuf, sizeof(vbuf)), "Saved") == 0);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_ZH, vbuf, sizeof(vbuf)), "已记忆") == 0);
    /* Re-enable Custom Models ON -> IMMEDIATELY applies remembered Slot 9 without reboot! */
    assert(z52_pcnnp_auto_load_set(1u) == Z52_COMMIT_OK);
    assert(st->persist_error == 0u && st->ipu.live_mask == (1u << 9u));
    assert(z52_pcnnp_ram()->boot_restore_state == Z52_PCNNP_RESTORE_DONE);
    /* Toggle OFF then manually pick a model -> auto-enables Custom Models switch ON + persists! */
    assert(z52_pcnnp_auto_load_set(0u) == Z52_COMMIT_OK);
    assert(st->ipu.live_mask == 0u && z52_pcnnp_auto_load_get() == 0u);
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->ipu.live_mask == (1u << 9u) && z52_pcnnp_auto_load_get() == 1u && st->persist_error == 0u);
    assert(z52_pcnnp_cfg_load(&cs, 'A', 11u, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_OK);
    assert(cs.rec.auto_load == 1u && cs.rec.active_mask == (1u << 9u));
    /* Subsequent cold reboot still auto-restores Slot 9! */
    memcpy(g_nc_slot9, g_stock_rom_slot9, sizeof(g_nc_slot9));
    memset(g_pcnnp_ram_buf, 0, sizeof(g_pcnnp_ram_buf));
    z52_pcnnp_init();
    st->ipu.submits = 1u;
    st->ipu.completes = 1u;
    z52_pcnnp_tick();
    z52_pcnnp_scan_pending();
    assert(st->ipu.live_mask == (1u << 9u));

    /* 16d. Reboot with different 128-bit SD CID -> rejected cleanly (CID_MISMATCH) */
    g_cid_a_byte = 0xCCu;
    memcpy(g_nc_slot9, g_stock_rom_slot9, sizeof(g_nc_slot9));
    memset(g_pcnnp_ram_buf, 0, sizeof(g_pcnnp_ram_buf));
    z52_pcnnp_init();
    st->ipu.submits = 1u;
    st->ipu.completes = 1u;
    z52_pcnnp_tick();
    z52_pcnnp_scan_pending();
    assert(st->ipu.live_mask == 0u);
    assert(z52_pcnnp_ram()->restore_slot_err[9] == Z52_PCNNP_RERR_CID_MISMATCH);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_ZH, vbuf, sizeof(vbuf)), "卡不符") == 0);
    g_cid_a_byte = 0xAAu;

    /* 16e. Reboot with modified file content (valid Z8M1 CRC but different payload CRC32) -> MODIFIED */
    uint8_t orig_w0 = g_z8m1_file[Z52_PCNNP_Z8M1_HEADER_SIZE + 16u];
    uint8_t orig_w1 = g_z8m1_file[Z52_PCNNP_Z8M1_HEADER_SIZE + 17u];
    put16(g_z8m1_file + Z52_PCNNP_Z8M1_HEADER_SIZE + 16u, 0x4200u); /* +3.0 instead of +2.0 */
    put32(g_z8m1_file + 0x14u, z52_crc32(g_z8m1_file + Z52_PCNNP_Z8M1_HEADER_SIZE, MOCK_PAYLOAD));
    put32(g_z8m1_file + 0x3Cu, z52_crc32(g_z8m1_file, 0x3Cu));
    memcpy(g_nc_slot9, g_stock_rom_slot9, sizeof(g_nc_slot9));
    memset(g_pcnnp_ram_buf, 0, sizeof(g_pcnnp_ram_buf));
    z52_pcnnp_init();
    st->ipu.submits = 1u;
    st->ipu.completes = 1u;
    z52_pcnnp_tick();
    z52_pcnnp_scan_pending();
    assert(st->ipu.live_mask == 0u);
    assert(z52_pcnnp_ram()->restore_slot_err[9] == Z52_PCNNP_RERR_MODIFIED);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_ZH, vbuf, sizeof(vbuf)), "已修改") == 0);
    /* Restore original file bytes */
    g_z8m1_file[Z52_PCNNP_Z8M1_HEADER_SIZE + 16u] = orig_w0;
    g_z8m1_file[Z52_PCNNP_Z8M1_HEADER_SIZE + 17u] = orig_w1;
    put32(g_z8m1_file + 0x14u, z52_crc32(g_z8m1_file + Z52_PCNNP_Z8M1_HEADER_SIZE, MOCK_PAYLOAD));
    put32(g_z8m1_file + 0x3Cu, z52_crc32(g_z8m1_file, 0x3Cu));

    /* 16f. Missing file on reboot -> NOT_FOUND; explicit slot restore clears persistence */
    const char *saved_path0 = g_vfiles[0].full_path;
    g_vfiles[0].full_path = "A:\\IMPORT\\PCNNP\\V33\\REMOVED.PCN";
    memcpy(g_nc_slot9, g_stock_rom_slot9, sizeof(g_nc_slot9));
    memset(g_pcnnp_ram_buf, 0, sizeof(g_pcnnp_ram_buf));
    z52_pcnnp_init();
    st->ipu.submits = 1u;
    st->ipu.completes = 1u;
    z52_pcnnp_tick();
    z52_pcnnp_scan_pending();
    assert(st->ipu.live_mask == 0u);
    assert(z52_pcnnp_ram()->restore_slot_err[9] == Z52_PCNNP_RERR_NOT_FOUND);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_ZH, vbuf, sizeof(vbuf)), "未找到") == 0);
    g_vfiles[0].full_path = saved_path0;

    /* Explicit restore of saved-but-not-live slot clears disk active_mask -> next reboot stays All ROM */
    assert(z52_pcnnp_slot_restore_9() == Z52_COMMIT_OK);
    assert(z52_pcnnp_ram()->saved_mask == 0u && z52_pcnnp_has_live() == 0u);
    memset(g_pcnnp_ram_buf, 0, sizeof(g_pcnnp_ram_buf));
    z52_pcnnp_init();
    st->ipu.submits = 1u;
    st->ipu.completes = 1u;
    z52_pcnnp_tick();
    z52_pcnnp_scan_pending();
    assert(st->ipu.live_mask == 0u && z52_pcnnp_ram()->saved_mask == 0u);
    assert(strcmp(z52_pcnnp_slots_summary(FW_LANG_EN, vbuf, sizeof(vbuf)), "All ROM") == 0);

    /* 17. Adversarial Audit Regression Suite (P0 #1-#3, P1 #4-#8, P2 #9-#13 & Codec Edges) */
    /* 17a. Recording contention: 0 SD reads & 0 SD writes across ticks/scans, retries not burned,
     *      mid-commit -8 classified as ERR_RECORDING, and auto-flush succeeds once recording ends. */
    reset_cfg_disk();
    init_xm6_dram_with_profile(0);
    memcpy(g_nc_slot9, g_stock_rom_slot9, sizeof(g_nc_slot9));
    memset(g_pcnnp_ram_buf, 0, sizeof(g_pcnnp_ram_buf));
    z52_pcnnp_init();
    st->ipu.submits = 1u;
    st->ipu.completes = 1u;
    g_rec_active_word = 2u;
    z52_pcnnp_ram()->boot_restore_state = Z52_PCNNP_RESTORE_PENDING;
    uint32_t rd_before = g_cfg_read_calls;
    uint32_t wr_before = g_cfg_write_calls;
    assert(z52_pcnnp_sens_set(2u) == 0);
    assert(z52_pcnnp_auto_load_set(0u) == Z52_COMMIT_OK);
    assert(st->persist_error == 1u && z52_pcnnp_ram()->cfg_dirty == 1u);
    for (int i = 0; i < 10; ++i) {
        z52_pcnnp_tick();
        z52_pcnnp_scan_pending();
    }
    assert(g_cfg_read_calls == rd_before && g_cfg_write_calls == wr_before);
    assert(z52_pcnnp_ram()->boot_restore_tries == 0u);
    /* Mid-commit -8 while recording -> ERR_RECORDING (NOT STALE_MOUNT) */
    g_rec_active_word = 0u;
    assert(z52_pcnnp_cfg_load(&cs, 'A', 11u, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_OK);
    cs.rec.sensitivity_mode = Z52_PCNNP_MODE_STRICT;
    g_cfg_write_mid_rec = 1;
    assert(z52_pcnnp_cfg_commit(&cs, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_ERR_RECORDING);
    assert(cs.status != Z52_PCNNP_CFG_ST_STALE_MOUNT && cs.allow_overwrite == 1u);
    /* Stop recording -> deferred flush runs cleanly and clears persist_error */
    g_rec_active_word = 0u;
    z52_pcnnp_scan_pending();
    assert(st->persist_error == 0u && z52_pcnnp_ram()->cfg_dirty == 0u);
    assert(g_cfg_write_calls == wr_before + 1u);

    /* 17b. Staging contention during flush preserves pending_clear_mask + backoff, and unmounted volume clears cfg_dirty */
    z52_pcnnp_ram()->pending_clear_mask = (1u << 9u);
    z52_pcnnp_ram()->cfg_dirty = 1u;
    assert(z52_staging_try_acquire(Z52_STAGE_OWNER_PTP_FS) == 1);
    z52_pcnnp_scan_pending();
    assert(z52_pcnnp_ram()->cfg_dirty == 1u && z52_pcnnp_ram()->cfg_retry_backoff == 35u);
    assert((z52_pcnnp_ram()->pending_clear_mask & (1u << 9u)) != 0u);
    z52_staging_release(Z52_STAGE_OWNER_PTP_FS);
    z52_pcnnp_scan_pending();
    assert(z52_pcnnp_ram()->cfg_dirty == 0u && z52_pcnnp_ram()->pending_clear_mask == 0u);
    /* Unmounted volume clears cfg_dirty (no infinite tick wake loop) */
    g_gen_a = 0u; g_gen_b = 0u; g_gen_q = 0u;
    memset(g_pcnnp_ram_buf, 0, sizeof(g_pcnnp_ram_buf));
    z52_pcnnp_init();
    assert(z52_pcnnp_sens_set(2u) == 0);
    assert(st->persist_error == 1u && z52_pcnnp_ram()->cfg_dirty == 0u);
    g_gen_a = 11u; g_gen_b = 1u;

    /* 17c. Mid-commit concurrent user edit re-arms cfg_dirty (NOT dropped) + CAS-failure restore clears saved_mask */
    reset_cfg_disk();
    memset(g_pcnnp_ram_buf, 0, sizeof(g_pcnnp_ram_buf));
    z52_pcnnp_init();
    st->ipu.submits = 1u;
    st->ipu.completes = 1u;
    g_cfg_on_write_cb = on_write_concurrent_auto_off;
    assert(z52_pcnnp_sens_set(2u) == 0);
    /* First write persisted sens=HIGH_SENS while auto_load=0 arrived mid-commit -> cfg_dirty re-armed! */
    assert(z52_pcnnp_ram()->cfg_dirty == 1u && z52_pcnnp_auto_load_get() == 0u);
    z52_pcnnp_scan_pending();
    assert(z52_pcnnp_ram()->cfg_dirty == 0u);
    assert(z52_pcnnp_cfg_load(&cs, 'A', 11u, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_OK);
    assert(cs.rec.sensitivity_mode == Z52_PCNNP_MODE_HIGH_SENS && cs.rec.auto_load == 0u);
    /* Load slot 9, then simulate sd_busy == RUNNING when restore_slots_request is called (CAS-failure path) */
    assert(z52_pcnnp_auto_load_set(1u) == Z52_COMMIT_OK);
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->ipu.live_mask == (1u << 9u) && z52_pcnnp_ram()->saved_mask == (1u << 9u));
    g_worker_auto_run = 0;
    st->sd_busy = Z52_PCNNP_RUNNING;
    assert(z52_pcnnp_restore_slots_request(st, z52_pcnnp_ram(), 1u << 9u) == Z52_COMMIT_OK);
    assert(z52_pcnnp_ram()->saved_mask == 0u && (z52_pcnnp_ram()->pending_clear_mask & (1u << 9u)) != 0u);
    assert(z52_pcnnp_ram()->cfg_dirty == 1u);
    st->sd_busy = 0u;
    g_worker_auto_run = 1;
    z52_pcnnp_scan_pending(); /* Runs rollback + flushes pending_clear_mask */
    assert(st->ipu.live_mask == 0u && z52_pcnnp_ram()->cfg_dirty == 0u);
    assert(z52_pcnnp_cfg_load(&cs, 'A', 11u, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_OK);
    assert(cs.rec.active_mask == 0u);

    /* 17d. Boot restore on ST_EMPTY / ST_ALL_CORRUPT / ST_UNSUPPORTED -> 0 writes, immediate DONE, cfg_dirty==0 */
    for (int mode_case = 0; mode_case < 3; ++mode_case) {
        reset_cfg_disk();
        if (mode_case == 1) {
            memset(g_cfg_copy[0], 0xEE, Z52_PCNNP_CFG_BYTES);
            g_cfg_len[0] = Z52_PCNNP_CFG_BYTES; g_cfg_present[0] = 1u;
        } else if (mode_case == 2) {
            z52_pcnnp_cfg_init_defaults(&fut);
            assert(z52_pcnnp_cfg_encode_copy(&fut, 1u, g_cfg_copy[0]) == Z52_PCNNP_CFG_OK);
            put16(g_cfg_copy[0] + 4u, 77u);
            put32(g_cfg_copy[0] + 16u, z52_pcnnp_cfg_calc_crc32(g_cfg_copy[0]));
            g_cfg_len[0] = Z52_PCNNP_CFG_BYTES; g_cfg_present[0] = 1u;
        }
        memset(g_pcnnp_ram_buf, 0, sizeof(g_pcnnp_ram_buf));
        z52_pcnnp_init();
        st->ipu.submits = 1u; st->ipu.completes = 1u;
        z52_pcnnp_tick();
        z52_pcnnp_scan_pending();
        assert(g_cfg_write_calls == 0u);
        assert(z52_pcnnp_ram()->boot_restore_state == Z52_PCNNP_RESTORE_DONE);
        assert(z52_pcnnp_ram()->cfg_dirty == 0u);
    }

    /* 17e. Codec edge cases: seq wraparound 0xFFFFFFFF->1, seq==0 rejected, CRC-before-version, bad fields/paths/truncation */
    assert(z52_pcnnp_cfg_seq_is_newer(1u, 0xFFFFFFFFu) == 1);
    assert(z52_pcnnp_cfg_seq_is_newer(0xFFFFFFFFu, 1u) == 0);
    z52_pcnnp_cfg_init_defaults(&fut);
    uint8_t raw_copy[Z52_PCNNP_CFG_BYTES];
    assert(z52_pcnnp_cfg_encode_copy(&fut, 0u, raw_copy) == Z52_PCNNP_CFG_ERR_ARG);
    assert(z52_pcnnp_cfg_encode_copy(&fut, 0xFFFFFFFFu, raw_copy) == Z52_PCNNP_CFG_OK);
    assert(z52_pcnnp_cfg_decode_copy(raw_copy, Z52_PCNNP_CFG_BYTES - 1u, NULL) == Z52_PCNNP_CFG_COPY_CORRUPT);
    /* Corrupt version byte WITHOUT updating CRC -> MUST be COPY_CORRUPT (CRC checked before version) */
    raw_copy[4] = 99u;
    assert(z52_pcnnp_cfg_decode_copy(raw_copy, Z52_PCNNP_CFG_BYTES, NULL) == Z52_PCNNP_CFG_COPY_CORRUPT);
    /* Re-encode seq=0 with valid CRC -> COPY_CORRUPT */
    assert(z52_pcnnp_cfg_encode_copy(&fut, 1u, raw_copy) == Z52_PCNNP_CFG_OK);
    put32(raw_copy + 8u, 0u);
    put32(raw_copy + 16u, z52_pcnnp_cfg_calc_crc32(raw_copy));
    assert(z52_pcnnp_cfg_decode_copy(raw_copy, Z52_PCNNP_CFG_BYTES, NULL) == Z52_PCNNP_CFG_COPY_CORRUPT);
    /* Out-of-range sensitivity_mode, auto_load, active_mask, and traversal rel_path */
    fut.sensitivity_mode = 3u;
    assert(z52_pcnnp_cfg_encode_copy(&fut, 1u, raw_copy) == Z52_PCNNP_CFG_ERR_ARG);
    fut.sensitivity_mode = 0u; fut.auto_load = 2u;
    assert(z52_pcnnp_cfg_encode_copy(&fut, 1u, raw_copy) == Z52_PCNNP_CFG_ERR_ARG);
    fut.auto_load = 1u; fut.active_mask = (1u << 10u);
    assert(z52_pcnnp_cfg_encode_copy(&fut, 1u, raw_copy) == Z52_PCNNP_CFG_ERR_ARG);
    fut.active_mask = (1u << 9u);
    fut.slots[9].drive = 'A';
    fut.slots[9].expected_file_size = 512u;
    fut.slots[9].expected_header_end = 0xB0u;
    strcpy(fut.slots[9].rel_path, "..\\EVIL.PCN");
    assert(z52_pcnnp_cfg_encode_copy(&fut, 1u, raw_copy) == Z52_PCNNP_CFG_ERR_ARG);
    /* Sequence wraparound 0xFFFFFFFF -> 1 on commit */
    reset_cfg_disk();
    z52_pcnnp_cfg_init_defaults(&fut);
    assert(z52_pcnnp_cfg_encode_copy(&fut, 0xFFFFFFFFu, g_cfg_copy[0]) == Z52_PCNNP_CFG_OK);
    g_cfg_len[0] = Z52_PCNNP_CFG_BYTES; g_cfg_present[0] = 1u;
    assert(z52_pcnnp_cfg_load(&cs, 'A', 11u, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_OK);
    assert(cs.active_seq == 0xFFFFFFFFu);
    assert(z52_pcnnp_cfg_commit(&cs, &k_host_cfg_io, scratch4k, sizeof(scratch4k)) == Z52_PCNNP_CFG_OK);
    assert(cs.active_seq == 1u && cs.active_slot == 1u);

    /* 17f. Boot restore Card B early-boot retry + RERR_NO_CARD + transient IPU_BUSY recovery + slots_summary Saved */
    reset_cfg_disk();
    z52_pcnnp_cfg_init_defaults(&fut);
    fut.active_mask = (1u << 9u);
    fut.slots[9].drive = 'B';
    fut.slots[9].flags = Z52_PCNNP_CFG_SLOT_F_Z8M1;
    fut.slots[9].expected_payload_crc32 = z52_crc32(g_z8m1_file + Z52_PCNNP_Z8M1_HEADER_SIZE, MOCK_PAYLOAD);
    fut.slots[9].expected_file_size = MOCK_Z8M1_SIZE;
    fut.slots[9].expected_header_end = MOCK_HDR_END;
    strcpy(fut.slots[9].rel_path, "V33\\FURSUIT_V33C.PCN");
    assert(z52_pcnnp_cfg_encode_copy(&fut, 1u, g_cfg_copy[0]) == Z52_PCNNP_CFG_OK);
    g_cfg_len[0] = Z52_PCNNP_CFG_BYTES; g_cfg_present[0] = 1u;
    /* Card B still initializing -> transient retry (NOT RERR_NO_CARD yet) */
    g_gen_b = 0u; g_slot_b_init_done = 0;
    memcpy(g_nc_slot9, g_stock_rom_slot9, sizeof(g_nc_slot9));
    memset(g_pcnnp_ram_buf, 0, sizeof(g_pcnnp_ram_buf));
    z52_pcnnp_init();
    st->ipu.submits = 1u; st->ipu.completes = 1u;
    z52_pcnnp_tick();
    z52_pcnnp_scan_pending();
    assert(z52_pcnnp_ram()->boot_restore_state == Z52_PCNNP_RESTORE_PENDING);
    assert(z52_pcnnp_ram()->restore_slot_err[9] == Z52_PCNNP_RERR_NONE);
    assert(strcmp(z52_pcnnp_slots_summary(FW_LANG_EN, vbuf, sizeof(vbuf)), "1 Saved") == 0);
    assert(strcmp(z52_pcnnp_slots_summary(FW_LANG_ZH, vbuf, sizeof(vbuf)), "已记忆1") == 0);
    /* Card B finishes init with no card inserted -> RERR_NO_CARD + RESTORE_DONE */
    g_slot_b_init_done = 1;
    z52_pcnnp_scan_pending();
    assert(z52_pcnnp_ram()->boot_restore_state == Z52_PCNNP_RESTORE_DONE);
    assert(z52_pcnnp_ram()->restore_slot_err[9] == Z52_PCNNP_RERR_NO_CARD);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_ZH, vbuf, sizeof(vbuf)), "无卡") == 0);
    /* Transient IPU_BUSY on Card A -> retries and succeeds once IPU frees up */
    fut.slots[9].drive = 'A';
    assert(z52_pcnnp_cfg_encode_copy(&fut, 2u, g_cfg_copy[1]) == Z52_PCNNP_CFG_OK);
    g_cfg_len[1] = Z52_PCNNP_CFG_BYTES; g_cfg_present[1] = 1u;
    g_host_queues_diag = 1u; /* IPU busy */
    memcpy(g_nc_slot9, g_stock_rom_slot9, sizeof(g_nc_slot9));
    memset(g_pcnnp_ram_buf, 0, sizeof(g_pcnnp_ram_buf));
    z52_pcnnp_init();
    st->ipu.submits = 1u; st->ipu.completes = 1u;
    z52_pcnnp_tick();
    z52_pcnnp_scan_pending();
    assert(st->ipu.live_mask == 0u && z52_pcnnp_ram()->boot_restore_state == Z52_PCNNP_RESTORE_PENDING);
    g_host_queues_diag = 0u; /* IPU idle */
    z52_pcnnp_scan_pending();
    assert(st->ipu.live_mask == (1u << 9u) && z52_pcnnp_ram()->boot_restore_state == Z52_PCNNP_RESTORE_DONE);
    g_gen_b = 1u;

    printf("PCNNP_FILE_PICKER_INTEGRATION_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            (td_p / "fw_api.h").write_text(mock_fw_h, encoding="utf-8")
            (td_p / "z52_mem.h").write_text(mock_mem_h, encoding="utf-8")
            (td_p / "z52_pcnnp_addrs.h").write_text(mock_addrs_h, encoding="utf-8")
            (td_p / "z52_gate.h").write_text(mock_gate_h, encoding="utf-8")
            (td_p / "z52_rtos.h").write_text(mock_rtos_h, encoding="utf-8")
            (td_p / "z52_memory_map_gen.h").write_text(
                "#pragma once\n"
                "#include <stdint.h>\n"
                "extern uint8_t g_sd_staging_buf[0x4000];\n"
                "#define Z52_SD_STAGING_VA   ((uint64_t)(uintptr_t)g_sd_staging_buf)\n"
                "#define Z52_SD_STAGING_SIZE 0x4000u\n",
                encoding="utf-8",
            )
            src = td_p / "test_pcnnp_fp.c"
            src.write_text(harness, encoding="utf-8")
            res = compile_and_run_host_c(
                self,
                [
                    ROOT / "runtime" / "services" / "z52_crc32.c",
                    ROOT / "runtime" / "services" / "z52_str.c",
                    ROOT / "runtime" / "services" / "z52_file_browse.c",
                    ROOT / "runtime" / "ui" / "z52_ui_memory.c",
                    ROOT / "runtime" / "ui" / "z52_view_stack.c",
                    ROOT / "runtime" / "ui" / "z52_widgets.c",
                    ROOT / "runtime" / "ui" / "widgets" / "confirm.c",
                    ROOT / "runtime" / "ui" / "widgets" / "file_picker.c",
                    ROOT / "runtime" / "ui" / "widgets" / "info_viewer.c",
                    ROOT / "runtime" / "ui" / "z52_ui_kit.c",
                    FEAT_DIR / "pcnnp_cfg.c",
                    FEAT_DIR / "pcnnp_validate.c",
                    FEAT_DIR / "pcnnp_ipu_gate.c",
                    FEAT_DIR / "pcnnp_xm6.c",
                    FEAT_DIR / "pcnnp_npu.c",
                    FEAT_DIR / "pcnnp_menu.c",
                    FEAT_DIR / "pcnnp_af.c",
                    src,
                ],
                include_dirs=[td_p, FEAT_DIR, *RUNTIME_INCLUDE_DIRS],
                extra_flags=(
                    "-DZ52_I18N_HOST_TEST",
                    "-DZ52_FILE_BROWSE_HOST_STANDALONE",
                    "-DZ52_PCNNP_CFG_HOST_STANDALONE",
                    "-DZ52_PCNNP_HOST_SIM",
                ),
                work_dir=td_p,
                ram_slots=mock_ram_slots_h,
                include_runtime=False,
                include_fw=False,
                exe_name="test_pcnnp_fp_integration",
            )
            self.assertIn("PCNNP_FILE_PICKER_INTEGRATION_OK", res.stdout)


if __name__ == "__main__":
    unittest.main()
