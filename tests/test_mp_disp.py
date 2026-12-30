"""Host, BuildPlan, ROM-contract, and Pure-RO tests for runtime/drivers/z52_mp_disp."""
from __future__ import annotations

import shutil
import struct
import tempfile
import unittest
from pathlib import Path

from tests.helpers import compile_and_run_host_c, prepare_target_gen_dir
from z52patch.builder import RUNTIME_INCLUDE_DIRS
from z52patch.image import ROOT, va_to_offset
from z52patch.plan import plan_build
from z52patch.slots import assert_resident_symbols_clean
from z52patch.target import load_target

FW_DIR = ROOT / "firmware" / "z52_c120"
MP_DISP_C = ROOT / "runtime" / "drivers" / "z52_mp_disp.c"
STOCK_MAIN_BI = ROOT / "local" / "unpacked_z52" / "eg2270_0120i0.bi"


class TestMpDispDriver(unittest.TestCase):
    def test_build_plan_ram_allocation_on_demand_linking_and_resident_isolation(self) -> None:
        target = load_target("z52_c120")

        for feat_name in ("live_photo", "h265_opengate", "nraw_opengate"):
            for mode in ("dynamic", "static"):
                with self.subTest(feature=feat_name, mode=mode):
                    plan = plan_build(["gate", feat_name], mode=mode, profile="release", target=target)
                    ram_owners = {slot.owner: slot for slot in plan.ram_layout}
                    self.assertIn("mp_disp", ram_owners)
                    self.assertEqual(ram_owners["mp_disp"].size, 64)
                    self.assertEqual(ram_owners["mp_disp"].arena, "primary")
                    self.assertLessEqual(
                        ram_owners["mp_disp"].va + ram_owners["mp_disp"].size,
                        target.budgets.feature_ram_limit_va,
                    )
                    linked = [s.path.name for s in plan.sources if s.status == "linked"]
                    self.assertEqual(linked.count("z52_mp_disp.c"), 1)

        # Combined build with all 3 consumers links z52_mp_disp.c exactly once
        plan_all = plan_build(
            ["gate", "live_photo", "h265_opengate", "nraw_opengate"],
            mode="dynamic",
            profile="debug",
            target=target,
        )
        linked_all = [s.path.name for s in plan_all.sources if s.status == "linked"]
        self.assertEqual(linked_all.count("z52_mp_disp.c"), 1)
        self.assertIn("mp_disp", {slot.owner for slot in plan_all.ram_layout})

        # Unrelated feature build must not allocate mp_disp RAM or link z52_mp_disp.c
        plan_none = plan_build(["gate", "log"], mode="dynamic", profile="release", target=target)
        self.assertNotIn("mp_disp", {slot.owner for slot in plan_none.ram_layout})
        self.assertNotIn(
            "z52_mp_disp.c",
            {s.path.name for s in plan_none.sources if s.status == "linked"},
        )

        # Resident Loader symbol hygiene rejects any z52_mp_disp_ leakage
        with self.assertRaisesRegex(ValueError, "z52_mp_disp_"):
            assert_resident_symbols_clean({"z52_mp_disp_set": 0x408D4100})

    @unittest.skipUnless(STOCK_MAIN_BI.exists(), "unpacked stock eg2270_0120i0.bi not present")
    def test_stock_rom_task1_task2_registration_sites(self) -> None:
        fw = STOCK_MAIN_BI.read_bytes()
        worker_init = 0x40C0020C
        for call_va in (0x4072303C, 0x40728410):
            actual = struct.unpack_from("<I", fw, va_to_offset(call_va))[0]
            imm = ((worker_init - call_va) >> 2) & 0x3FFFFFF
            expected = 0x94000000 | imm
            self.assertEqual(
                actual,
                expected,
                f"Expected BL {worker_init:#x} at {call_va:#x}: got {actual:#010x}, want {expected:#010x}",
            )

    @unittest.skipUnless(shutil.which("clang") or shutil.which("cc"), "host C compiler required")
    def test_host_behavior_patch_arbitration_race_and_nctg(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc")
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "z52_mp_disp.h"
#include "z52_pb_bridge_addrs.h"
#include "z52_mem.h"

/* Host hooks for ROM Task 1 / Task 2 originals and NCTG mutex */
static uint32_t g_t1_orig_calls = 0u;
static uint32_t g_t1_last_flags = 0u;
static uint16_t g_t1_seen_lcd_h = 0u;

static uint32_t g_t2_orig_calls = 0u;
static uint32_t g_t2_last_flags = 0u;
static uint16_t g_t2_seen_lcd_h = 0u;
static uint16_t g_t2_seen_lcd_y0 = 0u;
static uint16_t g_t2_seen_lcd_y1 = 0u;

static int g_nctg_lock_depth = 0;
static uint32_t g_nctg_lock_calls = 0u;
static void *g_nctg_last_mtx = (void *)0;

static void wr8(uint64_t va, uint8_t v)   { *(volatile uint8_t  *)(uintptr_t)va = v; }
static void wr16(uint64_t va, uint16_t v) { *(volatile uint16_t *)(uintptr_t)va = v; }
static void wr32(uint64_t va, uint32_t v) { *(volatile uint32_t *)(uintptr_t)va = v; }
static void wr64(uint64_t va, uint64_t v) { *(volatile uint64_t *)(uintptr_t)va = v; }
static uint16_t rd16(uint64_t va) { return *(const volatile uint16_t *)(uintptr_t)va; }
static uint64_t rd64(uint64_t va) { return *(const volatile uint64_t *)(uintptr_t)va; }

void z52_mp_disp_host_task1_orig(uint32_t flags) {
    g_t1_orig_calls++;
    g_t1_last_flags = flags;
    g_t1_seen_lcd_h = rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_BUF_H);
}

void z52_mp_disp_host_task2_orig(uint32_t flags) {
    g_t2_orig_calls++;
    g_t2_last_flags = flags;
    g_t2_seen_lcd_h  = rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_BUF_H);
    g_t2_seen_lcd_y0 = rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y0);
    g_t2_seen_lcd_y1 = rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y1);
}

void z52_mp_disp_host_nctg_lock(void *mtx) {
    assert(g_nctg_lock_depth == 0);
    g_nctg_lock_depth++;
    g_nctg_lock_calls++;
    g_nctg_last_mtx = mtx;
}

void z52_mp_disp_host_nctg_unlock(void *mtx) {
    assert(g_nctg_lock_depth == 1);
    assert(mtx == g_nctg_last_mtx);
    g_nctg_lock_depth--;
}

static void init_stock_rects(uint8_t lcd_enable) {
    uint8_t *base = (uint8_t *)(uintptr_t)FW_MP_DISP_RECTS_VA;
    memset(base, 0, FW_MP_DISP_ENTRY_BYTES * 4u + 4u);

    /* Entry 0: stock LCD 16:9 (1024x576 centered at y=52..628), plus sentinel tail */
    base[FW_MP_DISP_OFF_ENABLE] = lcd_enable;
    wr16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_STRIDE, 1024u);
    wr16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_BUF_H,  576u);
    wr16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_X0,     0u);
    wr16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y0,     52u);
    wr16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_X1,     1024u);
    wr16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y1,     628u);
    for (uint32_t i = 14u; i < FW_MP_DISP_ENTRY_BYTES; i++) {
        base[i] = (uint8_t)(0xA0u + i);
    }

    /* Entry 1: stock EVF 16:9 (1280x720) — MUST NEVER BE MODIFIED */
    uint64_t evf = FW_MP_DISP_RECTS_VA + FW_MP_DISP_ENTRY_BYTES;
    wr8(evf + FW_MP_DISP_OFF_ENABLE, 1u);
    wr16(evf + FW_MP_DISP_OFF_STRIDE, 1280u);
    wr16(evf + FW_MP_DISP_OFF_BUF_H,  720u);
    wr16(evf + FW_MP_DISP_OFF_X0,     0u);
    wr16(evf + FW_MP_DISP_OFF_Y0,     120u);
    wr16(evf + FW_MP_DISP_OFF_X1,     1280u);
    wr16(evf + FW_MP_DISP_OFF_Y1,     840u);
}

static void assert_evf_untouched(void) {
    uint64_t evf = FW_MP_DISP_RECTS_VA + FW_MP_DISP_ENTRY_BYTES;
    assert(*(const volatile uint8_t *)(uintptr_t)(evf + FW_MP_DISP_OFF_ENABLE) == 1u);
    assert(rd16(evf + FW_MP_DISP_OFF_STRIDE) == 1280u);
    assert(rd16(evf + FW_MP_DISP_OFF_BUF_H)  == 720u);
    assert(rd16(evf + FW_MP_DISP_OFF_X0)     == 0u);
    assert(rd16(evf + FW_MP_DISP_OFF_Y0)     == 120u);
    assert(rd16(evf + FW_MP_DISP_OFF_X1)     == 1280u);
    assert(rd16(evf + FW_MP_DISP_OFF_Y1)     == 840u);
}

static uint32_t g_q0_calls = 0u, g_q1_calls = 0u, g_q2_calls = 0u;
static int g_q0_ret = 0, g_q1_ret = 0, g_q2_ret = 0;

static int query_lp(uint32_t fid, uint16_t w, uint16_t h) {
    (void)fid; (void)w; (void)h;
    g_q0_calls++;
    return g_q0_ret;
}

static int query_h265(uint32_t fid, uint16_t w, uint16_t h) {
    g_q1_calls++;
    if (g_q1_ret >= 0) return g_q1_ret;
    /* Real H.265 predicate via NCTG snapshot */
    if ((fid & 0xFu) != FW_DCF_EXT_MOV || w != 3840u || h != 2160u) return 0;
    uint32_t tag101 = 0u;
    uint16_t proxy = 1u;
    if (!z52_mp_disp_read_nctg_snapshot(fid, &tag101, &proxy, 0, 0, 0)) return 0;
    return (tag101 == 0x0A000F00u && proxy == 0u) ? 1 : 0;
}

static int query_nraw(uint32_t fid, uint16_t w, uint16_t h) {
    g_q2_calls++;
    if (g_q2_ret >= 0) return g_q2_ret;
    /* Real N-RAW proxy predicate via NCTG snapshot */
    if ((fid & 0xFu) != FW_DCF_EXT_MP4 || w != 1920u || h != 1080u) return 0;
    uint16_t proxy = 0u, ow = 0u, oh = 0u;
    uint8_t valid = 0u;
    if (!z52_mp_disp_read_nctg_snapshot(fid, 0, &proxy, &ow, &oh, &valid)) return 0;
    return (valid == 1u && proxy == 1u &&
            ((ow == 4032u && oh == 2688u) || (ow == 6048u && oh == 4032u))) ? 1 : 0;
}

static void invoke_task1(uint32_t flags) {
    void (*fn)(uint32_t) = (void (*)(uint32_t))(uintptr_t)rd64(FW_MP_TASK1_CB_SLOT_VA);
    fn(flags);
}

static void invoke_task2(uint32_t flags) {
    void (*fn)(uint32_t) = (void (*)(uint32_t))(uintptr_t)rd64(FW_MP_TASK2_CB_SLOT_VA);
    fn(flags);
}

int main(void) {
    void *base = (void *)(uintptr_t)FW_MMU_SYS_PA_BASE;
    assert(mmap(base, 0x20000000, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == base);

    /* ---- 1. Pure z52_mp_disp_patch_lcd_rect tests ---- */
    assert(z52_mp_disp_patch_lcd_rect((uint8_t *)0) == 0);

    init_stock_rects(1u);
    uint8_t *lcd = (uint8_t *)(uintptr_t)FW_MP_DISP_RECTS_VA;
    uint8_t *evf = lcd + FW_MP_DISP_ENTRY_BYTES;
    assert(z52_mp_disp_patch_lcd_rect(lcd) == 1);
    assert(lcd[FW_MP_DISP_OFF_ENABLE] == 1u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_STRIDE) == 1024u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_BUF_H)  == 680u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_X0)     == 0u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y0)     == 0u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_X1)     == 1024u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y1)     == 680u);
    for (uint32_t i = 14u; i < FW_MP_DISP_ENTRY_BYTES; i++) {
        assert(lcd[i] == (uint8_t)(0xA0u + i));
    }
    /* Idempotent second call returns 0 */
    assert(z52_mp_disp_patch_lcd_rect(lcd) == 0);
    /* EVF geometry rejected and untouched */
    assert(z52_mp_disp_patch_lcd_rect(evf) == 0);
    assert_evf_untouched();

    /* Works when LCD enable==0 (e.g. during EVF->LCD switch) */
    init_stock_rects(0u);
    assert(z52_mp_disp_patch_lcd_rect(lcd) == 1);
    assert(lcd[FW_MP_DISP_OFF_ENABLE] == 0u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_BUF_H) == 680u);

    /* Rejects near-miss non-stock y0=50 */
    init_stock_rects(1u);
    wr16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y0, 50u);
    assert(z52_mp_disp_patch_lcd_rect(lcd) == 0);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_BUF_H) == 576u);

    /* ---- 2. CAS install, foreign slot rollback, and invalid arg checks ---- */
    assert(z52_mp_disp_set(Z52_MP_DISP_OWNER_MAX, query_lp) == 0);
    assert(z52_mp_disp_set(Z52_MP_DISP_OWNER_LIVE_PHOTO, 0) == 0);

    /* Task 1 valid, Task 2 foreign -> MUST fail and roll back Task 1 to ORIG */
    wr64(FW_MP_TASK1_CB_SLOT_VA, FW_MP_TASK1_CB_ORIG_VA);
    wr64(FW_MP_TASK2_CB_SLOT_VA, 0x40123456ULL);
    assert(z52_mp_disp_set(Z52_MP_DISP_OWNER_LIVE_PHOTO, query_lp) == 0);
    assert(rd64(FW_MP_TASK1_CB_SLOT_VA) == FW_MP_TASK1_CB_ORIG_VA);
    assert(rd64(FW_MP_TASK2_CB_SLOT_VA) == 0x40123456ULL);
    assert(z52_mp_disp_active_mask() == 0u);

    /* Both slots stock -> install succeeds for all 3 owners */
    wr64(FW_MP_TASK2_CB_SLOT_VA, FW_MP_TASK2_CB_ORIG_VA);
    assert(z52_mp_disp_set(Z52_MP_DISP_OWNER_LIVE_PHOTO, query_lp) == 1);
    assert(z52_mp_disp_set(Z52_MP_DISP_OWNER_H265_OG, query_h265) == 1);
    assert(z52_mp_disp_set(Z52_MP_DISP_OWNER_NRAW_OG, query_nraw) == 1);
    assert(z52_mp_disp_active_mask() == 0x7u);
    assert(rd64(FW_MP_TASK1_CB_SLOT_VA) != FW_MP_TASK1_CB_ORIG_VA);
    assert(rd64(FW_MP_TASK2_CB_SLOT_VA) != FW_MP_TASK2_CB_ORIG_VA);

    /* ---- 3. Multi-owner priority arbitration (LP > H265 > NRAW) ---- */
    wr32(FW_PB_CUR_FID_VA, 0x00100005u);
    wr16(FW_MP_MOVIE_INFO_VA + FW_MP_MOVIE_INFO_W_OFF, 1920u);
    wr16(FW_MP_MOVIE_INFO_VA + FW_MP_MOVIE_INFO_H_OFF, 1080u);
    init_stock_rects(1u);
    g_q0_ret = 1; g_q1_ret = 1; g_q2_ret = 1;
    g_q0_calls = g_q1_calls = g_q2_calls = 0u;
    /* Trigger via pending mask (flags=0, matching real C1.20 Task 1) */
    wr32(FW_MP_TASK1_PENDING_VA, FW_MP_TASK1_BIT_OPEN);
    invoke_task1(0u);
    assert(g_q0_calls == 1u && g_q1_calls == 0u && g_q2_calls == 0u);
    assert(g_t1_orig_calls == 1u && g_t1_seen_lcd_h == 680u);
    assert_evf_untouched();

    /* ---- 4. Display switch (bit 24) + Task 2 race-closing fallback ---- */
    init_stock_rects(1u); /* Stock display switch rewrote 576 */
    wr32(FW_MP_TASK1_PENDING_VA, FW_MP_TASK1_BIT_DISP_SW);
    invoke_task1(0u);
    /* Bit 24 re-patches from latch WITHOUT re-querying owners */
    assert(g_q0_calls == 1u && g_q1_calls == 0u && g_q2_calls == 0u);
    assert(g_t1_seen_lcd_h == 680u);

    /* Simulate 0x40726874..0x407268E4 race: stock overwrites rect to 576 AFTER Task 1,
     * then Task 2 runs -> Task 2 wrapper must re-patch to 680 BEFORE orig runs! */
    init_stock_rects(1u);
    invoke_task2(0x1u);
    assert(g_t2_orig_calls == 1u && g_t2_last_flags == 0x1u);
    assert(g_t2_seen_lcd_h == 680u && g_t2_seen_lcd_y0 == 0u && g_t2_seen_lcd_y1 == 680u);
    assert_evf_untouched();

    /* ---- 5. Stock 16:9 clip passthrough (all owners return 0) ---- */
    wr32(FW_PB_CUR_FID_VA, 0x00100025u);
    init_stock_rects(1u);
    g_q0_ret = 0; g_q1_ret = 0; g_q2_ret = 0;
    wr32(FW_MP_TASK1_PENDING_VA, FW_MP_TASK1_BIT_OPEN);
    invoke_task1(0u);
    assert(g_q0_calls == 2u && g_q1_calls == 1u && g_q2_calls == 1u);
    assert(g_t1_seen_lcd_h == 576u);
    invoke_task2(0x2u);
    assert(g_t2_seen_lcd_h == 576u && g_t2_seen_lcd_y0 == 52u && g_t2_seen_lcd_y1 == 628u);

    /* ---- 6. NCTG snapshot reader: H.265 3:2 vs 16:9, N-RAW 4K/6K 3:2 vs 16:9 ---- */
    g_q0_ret = 0; g_q1_ret = -1; g_q2_ret = -1;

    /* 6a. H.265 3:2 OpenGate MOV (3840x2160 MovieInfo, tag101=0x0A000F00, proxy=0) */
    uint32_t h265_fid = 0x00200015u; /* ext=5 MOV */
    wr32(FW_PB_CUR_FID_VA, h265_fid);
    wr16(FW_MP_MOVIE_INFO_VA + FW_MP_MOVIE_INFO_W_OFF, 3840u);
    wr16(FW_MP_MOVIE_INFO_VA + FW_MP_MOVIE_INFO_H_OFF, 2160u);
    wr32(FW_NCTG_CACHE_FID_VA, h265_fid);
    wr32(FW_NCTG_PARSED_VA + FW_NCTG_TAG101_WH_OFF, 0x0A000F00u);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_FLAG_OFF, 0u);
    init_stock_rects(1u);
    wr32(FW_MP_TASK1_PENDING_VA, FW_MP_TASK1_BIT_OPEN);
    invoke_task1(0u);
    assert(g_t1_seen_lcd_h == 680u);
    assert(g_nctg_lock_depth == 0 && g_nctg_lock_calls >= 1u);

    /* 6b. Stock H.265 16:9 UHD MOV (tag101=0x08700F00) -> untouched 576 */
    wr32(FW_NCTG_PARSED_VA + FW_NCTG_TAG101_WH_OFF, 0x08700F00u);
    init_stock_rects(1u);
    wr32(FW_MP_TASK1_PENDING_VA, FW_MP_TASK1_BIT_OPEN);
    invoke_task1(0u);
    assert(g_t1_seen_lcd_h == 576u);

    /* 6c. N-RAW 6K 3:2 OpenGate proxy MP4 (1920x1080, proxy=1, valid=1, 6048x4032) */
    uint32_t nraw_fid = 0x00200037u; /* ext=7 MP4 */
    wr32(FW_PB_CUR_FID_VA, nraw_fid);
    wr16(FW_MP_MOVIE_INFO_VA + FW_MP_MOVIE_INFO_W_OFF, 1920u);
    wr16(FW_MP_MOVIE_INFO_VA + FW_MP_MOVIE_INFO_H_OFF, 1080u);
    wr32(FW_NCTG_CACHE_FID_VA, nraw_fid);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_FLAG_OFF, 1u);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_ORIG_W_OFF, 6048u);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_ORIG_H_OFF, 4032u);
    wr8(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_VALID_OFF, 1u);
    init_stock_rects(1u);
    wr32(FW_MP_TASK1_PENDING_VA, FW_MP_TASK1_BIT_OPEN);
    invoke_task1(0u);
    assert(g_t1_seen_lcd_h == 680u);

    /* 6d. N-RAW 4K 3:2 OpenGate proxy MP4 (4032x2688) -> patched 680 */
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_ORIG_W_OFF, 4032u);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_ORIG_H_OFF, 2688u);
    init_stock_rects(1u);
    wr32(FW_MP_TASK1_PENDING_VA, FW_MP_TASK1_BIT_OPEN);
    invoke_task1(0u);
    assert(g_t1_seen_lcd_h == 680u);

    /* 6e. N-RAW 4K 16:9 proxy MP4 (4032x2268) -> untouched 576 */
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_ORIG_H_OFF, 2268u);
    init_stock_rects(1u);
    wr32(FW_MP_TASK1_PENDING_VA, FW_MP_TASK1_BIT_OPEN);
    invoke_task1(0u);
    assert(g_t1_seen_lcd_h == 576u);

    /* 6f. NCTG cache FID mismatch -> snapshot returns 0 */
    wr32(FW_NCTG_CACHE_FID_VA, nraw_fid ^ 0x100u);
    uint16_t pf = 0u;
    assert(z52_mp_disp_read_nctg_snapshot(nraw_fid, 0, &pf, 0, 0, 0) == 0);
    assert(g_nctg_lock_depth == 0);

    /* ---- 7. Clear & P-PB-01 MoviePlay active guard ---- */
    wr8(FW_PB_MOVIEPLAY_ACTIVE_VA, 1u);
    z52_mp_disp_clear(Z52_MP_DISP_OWNER_LIVE_PHOTO);
    assert(z52_mp_disp_active_mask() == 0x6u);
    z52_mp_disp_clear(Z52_MP_DISP_OWNER_H265_OG);
    assert(z52_mp_disp_active_mask() == 0x4u);
    /* Clearing last owner while MoviePlay active MUST NOT restore Task 1/2 slots yet */
    z52_mp_disp_clear(Z52_MP_DISP_OWNER_NRAW_OG);
    assert(z52_mp_disp_active_mask() == 0x0u);
    assert(rd64(FW_MP_TASK1_CB_SLOT_VA) != FW_MP_TASK1_CB_ORIG_VA);
    assert(rd64(FW_MP_TASK2_CB_SLOT_VA) != FW_MP_TASK2_CB_ORIG_VA);

    /* Once MoviePlay exits (mp_act==0), clear restores both slots to ORIG */
    wr8(FW_PB_MOVIEPLAY_ACTIVE_VA, 0u);
    z52_mp_disp_clear(Z52_MP_DISP_OWNER_NRAW_OG);
    assert(rd64(FW_MP_TASK1_CB_SLOT_VA) == FW_MP_TASK1_CB_ORIG_VA);
    assert(rd64(FW_MP_TASK2_CB_SLOT_VA) == FW_MP_TASK2_CB_ORIG_VA);

    printf("MP_DISP_HOST_ALL_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            gen_dir = prepare_target_gen_dir(Path(td) / "gen")
            hpath = Path(td) / "harness_mp_disp.c"
            hpath.write_text(harness, encoding="utf-8")
            res = compile_and_run_host_c(
                self,
                [hpath, MP_DISP_C],
                include_dirs=[gen_dir, FW_DIR, *RUNTIME_INCLUDE_DIRS],
                ram_slots={"mp_disp": (0x0A165F9440, 64)},
                extra_flags=["-DZ52_MP_DISP_HOST_HOOKS=1"],
                compiler=cc,
                exe_name="test_mp_disp_host",
            )
        self.assertIn("MP_DISP_HOST_ALL_OK", res.stdout)


if __name__ == "__main__":
    unittest.main()
