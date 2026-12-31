"""Host, BuildPlan, and ROM-contract tests for runtime/drivers/z52_mp_disp."""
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
LV_LUT3D_C = ROOT / "runtime" / "drivers" / "z52_lv_lut3d.c"
STOCK_MAIN_BI = ROOT / "local" / "unpacked_z52" / "eg2270_0120i0.bi"


class TestMpDispDriver(unittest.TestCase):
    def test_build_plan_ram_allocation_on_demand_linking_and_resident_isolation(self) -> None:
        target = load_target("z52_c120")

        for feats in (
            ["gate", "live_photo"],
            ["gate", "h265_opengate"],
            ["gate", "nraw_opengate"],
            ["gate", "log", "log_lut"],
        ):
            for mode in ("dynamic", "static"):
                with self.subTest(features=feats, mode=mode):
                    plan = plan_build(feats, mode=mode, profile="release", target=target)
                    ram_owners = {slot.owner: slot for slot in plan.ram_layout}
                    self.assertIn("mp_disp", ram_owners)
                    self.assertEqual(ram_owners["mp_disp"].size, 128)
                    self.assertEqual(ram_owners["mp_disp"].arena, "primary")
                    self.assertLessEqual(
                        ram_owners["mp_disp"].va + ram_owners["mp_disp"].size,
                        target.budgets.feature_ram_limit_va,
                    )
                    linked = [s.path.name for s in plan.sources if s.status == "linked"]
                    self.assertEqual(linked.count("z52_mp_disp.c"), 1)

        # Combined build with all 4 consumers links z52_mp_disp.c exactly once
        plan_all = plan_build(
            ["gate", "live_photo", "h265_opengate", "nraw_opengate", "log", "log_lut"],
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
    def test_stock_rom_worker_registration_sites(self) -> None:
        fw = STOCK_MAIN_BI.read_bytes()
        for call_va, callee_va in (
            (0x4072303C, 0x40C0020C),  # MoviePlay Task 1 registration
            (0x40728410, 0x40C0020C),  # MoviePlay Task 2 registration
            (0x407E93F8, 0x40C00B28),  # Playback Decode/Resize Worker mailbox registration
        ):
            actual = struct.unpack_from("<I", fw, va_to_offset(call_va))[0]
            imm = ((callee_va - call_va) >> 2) & 0x3FFFFFF
            expected = 0x94000000 | imm
            self.assertEqual(
                actual,
                expected,
                f"Expected BL {callee_va:#x} at {call_va:#x}: got {actual:#010x}, want {expected:#010x}",
            )
        # Lock FW_NCTG_PC_NAME_OFF == 0x360 (desc[56] base +0x358 + name +0x8) against ROM
        self.assertEqual(
            struct.unpack_from("<I", fw, va_to_offset(0x406D6EA0))[0],
            0x910D6112,  # add x18, x8, #0x358
        )
        self.assertEqual(
            struct.unpack_from("<I", fw, va_to_offset(0x406D8E58))[0],
            0x910022C0,  # add x0, x22, #0x8
        )

    @unittest.skipUnless(shutil.which("clang") or shutil.which("cc"), "host C compiler required")
    def test_host_behavior_movieplay_cover_arbitration_and_nctg(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc")
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "z52_mp_disp.h"
#include "z52_lv_pipe.h"
#include "z52_pb_bridge_addrs.h"
#include "z52_mem.h"

/* Host hooks for ROM Task 1 / Task 2 / PB Decode Worker originals and NCTG mutex/loader */
static uint16_t g_t1_seen_lcd_h = 0u;
static uint16_t g_t2_seen_lcd_h = 0u;
static uint16_t g_t2_seen_lcd_y0 = 0u;
static uint16_t g_t2_seen_lcd_y1 = 0u;
static uint16_t g_pb_seen_x = 0u, g_pb_seen_y = 0u, g_pb_seen_w = 0u, g_pb_seen_h = 0u;

static int      g_nctg_lock_depth = 0;
static uint32_t g_nctg_lock_calls = 0u;
static void    *g_nctg_last_mtx   = (void *)0;
static uint32_t g_nctg_load_calls = 0u;
static uint32_t g_nctg_load_fill_fid = 0u;
static uint32_t g_nctg_load_tag101   = 0u;
static uint32_t g_nctg_load_tone     = FW_NCTG_TONE_SDR;
static uint16_t g_nctg_load_main_w   = 0u;
static uint16_t g_nctg_load_main_h   = 0u;
static uint16_t g_nctg_load_proxy    = 0u;
static uint8_t  g_pb_post_align_54   = 0u;
static uint8_t  g_pb_post_err        = 0u;
static uint32_t g_pb_post_pixfmt     = 0u;

static void wr8(uint64_t va, uint8_t v)   { *(volatile uint8_t  *)(uintptr_t)va = v; }
static void wr16(uint64_t va, uint16_t v) { *(volatile uint16_t *)(uintptr_t)va = v; }
static void wr32(uint64_t va, uint32_t v) { *(volatile uint32_t *)(uintptr_t)va = v; }
static void wr64(uint64_t va, uint64_t v) { *(volatile uint64_t *)(uintptr_t)va = v; }
static uint16_t rd16(uint64_t va) { return *(const volatile uint16_t *)(uintptr_t)va; }
static uint64_t rd64(uint64_t va) { return *(const volatile uint64_t *)(uintptr_t)va; }

void z52_mp_disp_host_task1_orig(uint32_t flags) {
    (void)flags;
    g_t1_seen_lcd_h = rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_BUF_H);
}

void z52_mp_disp_host_task2_orig(uint32_t flags) {
    (void)flags;
    g_t2_seen_lcd_h  = rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_BUF_H);
    g_t2_seen_lcd_y0 = rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y0);
    g_t2_seen_lcd_y1 = rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y1);
}

void z52_mp_disp_host_pb_dec_orig(void *msg) {
    uint64_t req = rd64((uint64_t)(uintptr_t)msg + FW_PB_DEC_MSG_REQ_OFF);
    g_pb_seen_x = rd16(req + FW_PB_DEC_REQ_DSTX_OFF);
    g_pb_seen_y = rd16(req + FW_PB_DEC_REQ_DSTY_OFF);
    g_pb_seen_w = rd16(req + FW_PB_DEC_REQ_DSTW_OFF);
    g_pb_seen_h = rd16(req + FW_PB_DEC_REQ_DSTH_OFF);
    /* Mimic stock 0x407F7F9C odd-rect alignment in place when enabled */
    if (g_pb_post_align_54 && g_pb_seen_y == 53u && g_pb_seen_h == 576u) {
        wr16(req + FW_PB_DEC_REQ_DSTY_OFF, 54u);
        wr16(req + FW_PB_DEC_REQ_DSTH_OFF, 574u);
    }
    wr8(req + FW_PB_DEC_REQ_ERR_OFF, g_pb_post_err);
    wr32(req + FW_PB_DEC_REQ_PIXFMT_OFF, g_pb_post_pixfmt);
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

int32_t z52_mp_disp_host_nctg_load(uint32_t kind, uint32_t ext, uint32_t fid, uint16_t wh[2]) {
    assert(g_nctg_lock_depth == 0);
    assert(kind == FW_NCTG_LOAD_KIND_NCTH && kind == 2u);
    assert(ext == (fid & 0xFu));
    g_nctg_load_calls++;
    if (fid == g_nctg_load_fill_fid) {
        wr32(FW_NCTG_CACHE_FID_VA, fid);
        wr32(FW_NCTG_PARSED_VA + FW_NCTG_TONE_TAG_OFF, g_nctg_load_tone);
        wr32(FW_NCTG_PARSED_VA + FW_NCTG_TAG101_WH_OFF, g_nctg_load_tag101);
        wr16(FW_NCTG_PARSED_VA + FW_NCTG_MAIN_W_OFF,    g_nctg_load_main_w);
        wr16(FW_NCTG_PARSED_VA + FW_NCTG_MAIN_H_OFF,    g_nctg_load_main_h);
        wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_FLAG_OFF, g_nctg_load_proxy);
        memset((void *)(uintptr_t)(FW_NCTG_PARSED_VA + FW_NCTG_PC_NAME_OFF), 0, 20u);
        wh[0] = 1920u; wh[1] = 1080u;
        return 1;
    }
    return 0;
}

static void init_stock_rects(uint8_t lcd_enable) {
    uint8_t *base = (uint8_t *)(uintptr_t)FW_MP_DISP_RECTS_VA;
    memset(base, 0, FW_MP_DISP_ENTRY_BYTES * 4u + 4u);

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
static uint32_t g_desq_ratio = 0u;

static uint32_t query_desq(void) { return g_desq_ratio; }

static int query_lp(uint32_t fid, uint16_t w, uint16_t h) {
    (void)fid; (void)w; (void)h;
    g_q0_calls++;
    return g_q0_ret;
}

static int query_h265(uint32_t fid, uint16_t w, uint16_t h) {
    (void)w; (void)h;
    g_q1_calls++;
    if (g_q1_ret >= 0) return g_q1_ret;
    if ((fid & 0xFu) != FW_DCF_EXT_MOV) return 0;
    z52_mp_disp_nctg_t nctg;
    if (!z52_mp_disp_read_nctg_snapshot(fid, &nctg)) return 0;
    return (nctg.tag101_wh == 0x0A000F00u && nctg.proxy_flag == 0u) ? 1 : 0;
}

static int query_nraw(uint32_t fid, uint16_t w, uint16_t h) {
    g_q2_calls++;
    if (g_q2_ret >= 0) return g_q2_ret;
    uint32_t ext = fid & 0xFu;
    if (ext == FW_DCF_EXT_NEV) {
        if ((w == 4032u && h == 2688u) || (w == 6048u && h == 4032u)) return 1;
        z52_mp_disp_nctg_t nctg;
        if (!z52_mp_disp_read_nctg_snapshot(fid, &nctg)) return 0;
        return ((nctg.main_w == 4032u && nctg.main_h == 2688u) ||
                (nctg.main_w == 6048u && nctg.main_h == 4032u)) ? 1 : 0;
    }
    if (ext == FW_DCF_EXT_MP4) {
        z52_mp_disp_nctg_t nctg;
        if (!z52_mp_disp_read_nctg_snapshot(fid, &nctg)) return 0;
        return (nctg.proxy_valid == 1u && nctg.proxy_flag == 1u &&
                nctg.main_w == 1920u && nctg.main_h == 1080u &&
                ((nctg.orig_w == 4032u && nctg.orig_h == 2688u) ||
                 (nctg.orig_w == 6048u && nctg.orig_h == 4032u))) ? 1 : 0;
    }
    return 0;
}

static void invoke_task1(uint32_t flags) {
    void (*fn)(uint32_t) = (void (*)(uint32_t))(uintptr_t)rd64(FW_MP_TASK1_CB_SLOT_VA);
    fn(flags);
}

static void invoke_task2(uint32_t flags) {
    void (*fn)(uint32_t) = (void (*)(uint32_t))(uintptr_t)rd64(FW_MP_TASK2_CB_SLOT_VA);
    fn(flags);
}

static void invoke_pb_dec(void *msg) {
    void (*fn)(void *) = (void (*)(void *))(uintptr_t)rd64(FW_PB_DEC_CB_SLOT_VA);
    fn(msg);
}

/* Helper to populate synthetic PB decode worker msg/req/img_info/NV12 inside mapped DRAM */
static const uint64_t k_msg_va   = FW_MMU_SYS_PA_BASE + 0x05000000ULL;
static const uint64_t k_req_va   = FW_MMU_SYS_PA_BASE + 0x05000100ULL;
static const uint64_t k_info_va  = FW_MMU_SYS_PA_BASE + 0x05001000ULL;
static const uint64_t k_ybuf_va  = FW_MMU_SYS_PA_BASE + 0x05100000ULL;
static const uint64_t k_v3d_va   = FW_MMU_SYS_PA_BASE + 0x05400000ULL;
static const uint64_t k_fclut_va = FW_MMU_SYS_PA_BASE + 0x05420000ULL;

static void fill_cover_nv12(uint16_t buf_w, uint16_t buf_h,
                            uint16_t dst_y, uint16_t dst_h,
                            uint8_t active_y, uint8_t active_uv) {
    uint32_t stride = ((uint32_t)buf_w + 63u) & ~63u;
    uint64_t uv_va  = k_ybuf_va + (uint64_t)stride * (uint64_t)buf_h;
    uint8_t *y  = (uint8_t *)(uintptr_t)k_ybuf_va;
    uint8_t *uv = (uint8_t *)(uintptr_t)uv_va;
    /* Fill entire frame with pure black letterbox (Y=0x00, UV=0x80) */
    memset(y,  0x00, (size_t)stride * (size_t)buf_h);
    memset(uv, 0x80, (size_t)stride * (size_t)(buf_h / 2u));
    /* Fill active destination rows with raw Log pixel pattern */
    for (uint32_t r = dst_y; r < (uint32_t)dst_y + (uint32_t)dst_h && r < (uint32_t)buf_h; r++) {
        memset(y + (size_t)r * stride, active_y, buf_w);
    }
    for (uint32_t r = (uint32_t)dst_y / 2u;
         r < ((uint32_t)dst_y + (uint32_t)dst_h) / 2u && r < (uint32_t)buf_h / 2u; r++) {
        memset(uv + (size_t)r * stride, active_uv, buf_w);
    }
}

static void setup_pb_msg(
    uint32_t msg_id, uint32_t mode, uint32_t fid, uint32_t req_ext,
    uint16_t buf_w, uint16_t buf_h,
    uint16_t dst_x, uint16_t dst_y, uint16_t dst_w, uint16_t dst_h,
    uint16_t orig_w, uint16_t orig_h, uint16_t prev_w, uint16_t prev_h) {
    memset((void *)(uintptr_t)k_msg_va,  0, 0x80u);
    memset((void *)(uintptr_t)k_req_va,  0, 0x100u);
    memset((void *)(uintptr_t)k_info_va, 0, 0x400u);

    uint32_t stride = ((uint32_t)buf_w + 63u) & ~63u;
    uint64_t uv_va  = k_ybuf_va + (uint64_t)stride * (uint64_t)buf_h;

    wr32(k_msg_va + FW_PB_DEC_MSG_ID_OFF,  msg_id);
    wr64(k_msg_va + FW_PB_DEC_MSG_REQ_OFF, k_req_va);

    wr32(k_req_va + FW_PB_DEC_REQ_FID_OFF,     fid);
    wr32(k_req_va + FW_PB_DEC_REQ_MODE_OFF,    mode);
    wr32(k_req_va + FW_PB_DEC_REQ_EXT_OFF,     req_ext);
    wr64(k_req_va + FW_PB_DEC_REQ_YBUF_OFF,    k_ybuf_va);
    wr64(k_req_va + FW_PB_DEC_REQ_UVBUF_OFF,   uv_va);
    wr16(k_req_va + FW_PB_DEC_REQ_DSTX_OFF,    dst_x);
    wr16(k_req_va + FW_PB_DEC_REQ_DSTY_OFF,    dst_y);
    wr16(k_req_va + FW_PB_DEC_REQ_BUFW_OFF,    buf_w);
    wr16(k_req_va + FW_PB_DEC_REQ_BUFH_OFF,    buf_h);
    wr16(k_req_va + FW_PB_DEC_REQ_DSTW_OFF,    dst_w);
    wr16(k_req_va + FW_PB_DEC_REQ_DSTH_OFF,    dst_h);
    wr64(k_req_va + FW_PB_DEC_REQ_IMGINFO_OFF, k_info_va);

    wr16(k_info_va + FW_PB_IMGINFO_ORIGW_OFF, orig_w);
    wr16(k_info_va + FW_PB_IMGINFO_ORIGH_OFF, orig_h);
    wr16(k_info_va + FW_PB_IMGINFO_PREVW_OFF, prev_w);
    wr16(k_info_va + FW_PB_IMGINFO_PREVH_OFF, prev_h);
}

int main(void) {
    void *base = (void *)(uintptr_t)FW_MMU_SYS_PA_BASE;
    assert(mmap(base, 0x20000000, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == base);

    /* ---- 1. Pure z52_mp_disp_patch_lcd_rect (MoviePlay) ---- */
    assert(z52_mp_disp_patch_lcd_rect((uint8_t *)0) == 0);
    init_stock_rects(1u);
    uint8_t *lcd = (uint8_t *)(uintptr_t)FW_MP_DISP_RECTS_VA;
    uint8_t *evf = lcd + FW_MP_DISP_ENTRY_BYTES;
    assert(z52_mp_disp_patch_lcd_rect(lcd) == 1);
    assert(lcd[FW_MP_DISP_OFF_ENABLE] == 1u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_BUF_H) == 680u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y0)    == 0u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y1)    == 680u);
    for (uint32_t i = 14u; i < FW_MP_DISP_ENTRY_BYTES; i++) {
        assert(lcd[i] == (uint8_t)(0xA0u + i));
    }
    assert(z52_mp_disp_patch_lcd_rect(lcd) == 0);
    assert(z52_mp_disp_patch_lcd_rect(evf) == 0);
    assert_evf_untouched();

    init_stock_rects(0u);
    assert(z52_mp_disp_patch_lcd_rect(lcd) == 1);
    assert(lcd[FW_MP_DISP_OFF_ENABLE] == 0u);

    /* Desqueeze-aware reversible MoviePlay LCD geometry. */
    init_stock_rects(1u);
    assert(z52_mp_disp_patch_lcd_rect_ex(lcd, 0u, 4u) == 1);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_BUF_H) == 384u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y0) == 148u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y1) == 532u);
    assert(z52_mp_disp_patch_lcd_rect_ex(lcd, 0u, 4u) == 0);
    assert_evf_untouched();
    assert(z52_mp_disp_patch_lcd_rect_ex(lcd, 1u, 4u) == 1);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_BUF_H) == 454u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y0) == 112u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y1) == 566u);
    assert(z52_mp_disp_patch_lcd_rect_ex(lcd, 1u, 0u) == 1);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_BUF_H) == 680u);
    assert(z52_mp_disp_patch_lcd_rect_ex(lcd, 0u, 0u) == 1);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_BUF_H) == 576u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y0) == 52u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y1) == 628u);
    assert_evf_untouched();

    /* ---- 2. Pure z52_mp_disp_patch_pb_cover_rect (Static Cover Preview) ---- */
    uint16_t dx, dy, dw, dh;
    /* Full-screen LCD y=53 -> (0,0,1024,682) */
    dx = 0u; dy = 53u; dw = 1024u; dh = 576u;
    assert(z52_mp_disp_patch_pb_cover_rect(1024u, 682u, &dx, &dy, &dw, &dh) == 1);
    assert(dx == 0u && dy == 0u && dw == 1024u && dh == 682u);
    /* Already 3:2 -> idempotent 0 */
    assert(z52_mp_disp_patch_pb_cover_rect(1024u, 682u, &dx, &dy, &dw, &dh) == 0);

    /* Full-screen LCD y=52 -> (0,0,1024,682) and post-align (0,54,1024,574) -> (0,0,1024,682) */
    dx = 0u; dy = 52u; dw = 1024u; dh = 576u;
    assert(z52_mp_disp_patch_pb_cover_rect(1024u, 682u, &dx, &dy, &dw, &dh) == 1);
    assert(dx == 0u && dy == 0u && dw == 1024u && dh == 682u);

    dx = 0u; dy = 54u; dw = 1024u; dh = 574u;
    assert(z52_mp_disp_patch_pb_cover_rect(1024u, 682u, &dx, &dy, &dw, &dh) == 1);
    assert(dx == 0u && dy == 0u && dw == 1024u && dh == 682u);

    /* Overview / Histogram sub-viewport 16:9 -> 3:2 centered & even-aligned */
    dx = 16u; dy = 44u; dw = 480u; dh = 270u;
    assert(z52_mp_disp_patch_pb_cover_rect(1024u, 682u, &dx, &dy, &dw, &dh) == 1);
    assert(dx == 16u && dy == 18u && dw == 480u && dh == 320u);
    assert(z52_mp_disp_patch_pb_cover_rect(1024u, 682u, &dx, &dy, &dw, &dh) == 0);

    dx = 0u; dy = 26u; dw = 512u; dh = 288u;
    assert(z52_mp_disp_patch_pb_cover_rect(1024u, 682u, &dx, &dy, &dw, &dh) == 1);
    assert(dx == 0u && dy == 0u && dw == 512u && dh == 340u);

    /* EVF (1280x960) & HDMI (1920x1080) passthrough */
    dx = 0u; dy = 120u; dw = 1280u; dh = 720u;
    assert(z52_mp_disp_patch_pb_cover_rect(1280u, 960u, &dx, &dy, &dw, &dh) == 0);
    assert(dy == 120u && dh == 720u);

    /* Desqueeze-aware static cover geometry. */
    dx = 0u; dy = 53u; dw = 1024u; dh = 576u;
    assert(z52_mp_disp_patch_pb_cover_rect_ex(
        1024u, 682u, &dx, &dy, &dw, &dh, 0u, 4u) == 1);
    assert(dx == 0u && dy == 148u && dw == 1024u && dh == 384u);
    dx = 0u; dy = 53u; dw = 1024u; dh = 576u;
    assert(z52_mp_disp_patch_pb_cover_rect_ex(
        1024u, 682u, &dx, &dy, &dw, &dh, 1u, 4u) == 1);
    assert(dx == 0u && dy == 114u && dw == 1024u && dh == 454u);
    dx = 0u; dy = 53u; dw = 1024u; dh = 576u;
    assert(z52_mp_disp_patch_pb_cover_rect_ex(
        1024u, 682u, &dx, &dy, &dw, &dh, 0u, 0u) == 0);
    dx = 0u; dy = 53u; dw = 1024u; dh = 576u;
    assert(z52_mp_disp_patch_pb_cover_rect_ex(
        1024u, 682u, &dx, &dy, &dw, &dh, 1u, 0u) == 1);
    assert(dx == 0u && dy == 0u && dw == 1024u && dh == 682u);

    /* ---- 3. CAS install & 3-slot rollback ---- */
    wr64(FW_MP_TASK1_CB_SLOT_VA, FW_MP_TASK1_CB_ORIG_VA);
    wr64(FW_MP_TASK2_CB_SLOT_VA, FW_MP_TASK2_CB_ORIG_VA);
    wr64(FW_PB_DEC_CB_SLOT_VA,   0x40123456ULL); /* foreign slot 3 */
    assert(z52_mp_disp_set(Z52_MP_DISP_OWNER_LIVE_PHOTO, query_lp) == 0);
    /* Task 1 & Task 2 MUST both be rolled back to ORIG */
    assert(rd64(FW_MP_TASK1_CB_SLOT_VA) == FW_MP_TASK1_CB_ORIG_VA);
    assert(rd64(FW_MP_TASK2_CB_SLOT_VA) == FW_MP_TASK2_CB_ORIG_VA);
    assert(z52_mp_disp_active_mask() == 0u);

    wr64(FW_PB_DEC_CB_SLOT_VA, FW_PB_DEC_CB_ORIG_VA);
    assert(z52_mp_disp_set(Z52_MP_DISP_OWNER_LIVE_PHOTO, query_lp) == 1);
    assert(z52_mp_disp_set(Z52_MP_DISP_OWNER_H265_OG, query_h265) == 1);
    assert(z52_mp_disp_set(Z52_MP_DISP_OWNER_NRAW_OG, query_nraw) == 1);
    assert(z52_mp_disp_active_mask() == 0x7u);
    assert(z52_mp_disp_set_desqueeze(query_desq) == 1);

    /* ---- 4. MoviePlay priority arbitration + bit 24 + Task 2 race closing ---- */
    wr32(FW_PB_CUR_FID_VA, 0x00100005u);
    wr16(FW_MP_MOVIE_INFO_VA + FW_MP_MOVIE_INFO_W_OFF, 1920u);
    wr16(FW_MP_MOVIE_INFO_VA + FW_MP_MOVIE_INFO_H_OFF, 1080u);
    init_stock_rects(1u);
    g_q0_ret = 1; g_q1_ret = 1; g_q2_ret = 1;
    g_q0_calls = g_q1_calls = g_q2_calls = 0u;
    wr32(FW_MP_TASK1_PENDING_VA, FW_MP_TASK1_BIT_OPEN);
    invoke_task1(0u);
    assert(g_q0_calls == 1u && g_q1_calls == 0u && g_q2_calls == 0u);
    assert(g_t1_seen_lcd_h == 680u);
    assert_evf_untouched();

    init_stock_rects(1u);
    wr32(FW_MP_TASK1_PENDING_VA, FW_MP_TASK1_BIT_DISP_SW);
    invoke_task1(0u);
    assert(g_t1_seen_lcd_h == 680u);

    init_stock_rects(1u);
    invoke_task2(0x1u);
    assert(g_t2_seen_lcd_h == 680u && g_t2_seen_lcd_y0 == 0u && g_t2_seen_lcd_y1 == 680u);
    assert_evf_untouched();

    /* ---- 5. MoviePlay NCTG queries (H.265 3:2 vs 16:9, N-RAW proxy 3:2 vs 16:9) ---- */
    g_q0_ret = 0; g_q1_ret = -1; g_q2_ret = -1;

    uint32_t h265_fid = 0x00200015u; /* MOV */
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

    wr32(FW_NCTG_PARSED_VA + FW_NCTG_TAG101_WH_OFF, 0x08700F00u);
    init_stock_rects(1u);
    wr32(FW_MP_TASK1_PENDING_VA, FW_MP_TASK1_BIT_OPEN);
    invoke_task1(0u);
    assert(g_t1_seen_lcd_h == 576u);

    /* ---- 6. Static Cover Preview (0x0A049AE978 -> 0x407E9468) ---- */
    /* 6a. H.265 3:2 OpenGate .MOV with warm NCTG cache & non-3840 img_info -> (0,0,1024,682) */
    wr32(FW_NCTG_CACHE_FID_VA, h265_fid);
    wr32(FW_NCTG_PARSED_VA + FW_NCTG_TAG101_WH_OFF, 0x0A000F00u);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_FLAG_OFF, 0u);
    g_nctg_load_calls = 0u;
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, h265_fid, FW_DCF_EXT_MOV,
                 1024u, 682u, 0u, 53u, 1024u, 576u, 1920u, 1080u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_x == 0u && g_pb_seen_y == 0u && g_pb_seen_w == 1024u && g_pb_seen_h == 682u);
    assert(g_nctg_load_calls == 0u);
    /* [img_info + 0x39A/0x39C] MUST remain 1920x1080 untouched */
    assert(rd16(k_info_va + FW_PB_IMGINFO_PREVW_OFF) == 1920u);
    assert(rd16(k_info_va + FW_PB_IMGINFO_PREVH_OFF) == 1080u);

    /* 6a2. H.265 3:2 .MOV with NCM1 (640x360) preview & post-align (0,54,1024,574) -> (0,0,1024,682) */
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, h265_fid, FW_DCF_EXT_MOV,
                 1024u, 682u, 0u, 54u, 1024u, 574u, 3840u, 2160u, 640u, 360u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_x == 0u && g_pb_seen_y == 0u && g_pb_seen_w == 1024u && g_pb_seen_h == 682u);
    assert(rd16(k_info_va + FW_PB_IMGINFO_PREVW_OFF) == 640u);
    assert(rd16(k_info_va + FW_PB_IMGINFO_PREVH_OFF) == 360u);

    /* 6b. H.265 3:2 .MOV on fast-browse NCTG cache miss -> loads via 0x406C6254 & patches */
    uint32_t h265_miss_fid = 0x00200025u;
    wr32(FW_NCTG_CACHE_FID_VA, 0u);
    g_nctg_load_fill_fid = h265_miss_fid;
    g_nctg_load_tag101   = 0x0A000F00u;
    g_nctg_load_proxy    = 0u;
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, h265_miss_fid, FW_DCF_EXT_MOV,
                 1024u, 682u, 0u, 52u, 1024u, 576u, 3840u, 2160u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_nctg_load_calls == 1u);
    assert(g_pb_seen_y == 0u && g_pb_seen_h == 682u);
    assert(rd16(k_info_va + FW_PB_IMGINFO_PREVW_OFF) == 1920u);
    assert(rd16(k_info_va + FW_PB_IMGINFO_PREVH_OFF) == 1080u);

    /* 6c. Stock H.265 16:9 .MOV -> untouched (0,53,1024,576) */
    wr32(FW_NCTG_CACHE_FID_VA, h265_fid);
    wr32(FW_NCTG_PARSED_VA + FW_NCTG_TAG101_WH_OFF, 0x08700F00u);
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, h265_fid, FW_DCF_EXT_MOV,
                 1024u, 682u, 0u, 53u, 1024u, 576u, 3840u, 2160u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_y == 53u && g_pb_seen_h == 576u);

    /* 6d. N-RAW 6K 3:2 .NEV via img_info DCF dims (6048x4032) -> ZERO NCTG load needed */
    uint32_t nev_fid = 0x00200036u; /* ext=6 NEV */
    wr32(FW_NCTG_CACHE_FID_VA, 0u);
    g_nctg_load_calls = 0u;
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, nev_fid, FW_DCF_EXT_NEV,
                 1024u, 682u, 0u, 53u, 1024u, 576u, 6048u, 4032u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_y == 0u && g_pb_seen_h == 682u);
    assert(g_nctg_load_calls == 0u);

    /* 6e. N-RAW 4K 3:2 .NEV when DCF dims=4032x2268 -> falls back to NCTG +0xA4/+0xA6 (4032x2688) */
    wr32(FW_NCTG_CACHE_FID_VA, nev_fid);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_MAIN_W_OFF, 4032u);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_MAIN_H_OFF, 2688u);
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, nev_fid, FW_DCF_EXT_NEV,
                 1024u, 682u, 16u, 44u, 480u, 270u, 4032u, 2268u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_x == 16u && g_pb_seen_y == 18u && g_pb_seen_w == 480u && g_pb_seen_h == 320u);

    /* 6f. Stock 16:9 N-RAW .NEV (4032x2268 in both DCF & NCTG) -> untouched */
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_MAIN_H_OFF, 2268u);
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, nev_fid, FW_DCF_EXT_NEV,
                 1024u, 682u, 0u, 53u, 1024u, 576u, 4032u, 2268u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_y == 53u && g_pb_seen_h == 576u);

    /* 6g. N-RAW 3:2 .MP4 proxy cover preview: real-HW img_info has 6048x4032 / 4032x2688
     * while NCTG main_w/h is 1920x1080 (MoviePlay also passes info=1920x1080). */
    uint32_t mp4_fid = 0x03AB36C7u;
    wr32(FW_NCTG_CACHE_FID_VA, mp4_fid);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_MAIN_W_OFF, 1920u);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_MAIN_H_OFF, 1080u);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_FLAG_OFF, 1u);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_ORIG_W_OFF, 6048u);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_ORIG_H_OFF, 4032u);
    wr8(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_VALID_OFF, 1u);
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, mp4_fid, FW_DCF_EXT_MP4,
                 1024u, 682u, 0u, 53u, 1024u, 576u, 6048u, 4032u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_y == 0u && g_pb_seen_h == 682u);

    /* 4K 3:2 .MP4 proxy cover preview with img_info 4032x2688 */
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_ORIG_W_OFF, 4032u);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_ORIG_H_OFF, 2688u);
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, mp4_fid, FW_DCF_EXT_MP4,
                 1024u, 682u, 0u, 53u, 1024u, 576u, 4032u, 2688u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_y == 0u && g_pb_seen_h == 682u);

    /* Stock 16:9 N-RAW .MP4 proxy (orig 4032x2268) -> untouched */
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_ORIG_H_OFF, 2268u);
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, mp4_fid, FW_DCF_EXT_MP4,
                 1024u, 682u, 0u, 53u, 1024u, 576u, 4032u, 2268u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_y == 53u && g_pb_seen_h == 576u);

    /* Restore 3:2 MP4 proxy NCTG for remaining 6i tests */
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_ORIG_H_OFF, 2688u);

    /* 6h. Still photo .JPG / .NEF -> zero queries, zero NCTG loads, untouched */
    uint32_t q_before = g_q0_calls + g_q1_calls + g_q2_calls;
    g_nctg_load_calls = 0u;
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, 0x00200040u, 0u,
                 1024u, 682u, 0u, 53u, 1024u, 576u, 6048u, 4032u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_y == 53u && g_pb_seen_h == 576u);
    assert(g_q0_calls + g_q1_calls + g_q2_calls == q_before && g_nctg_load_calls == 0u);

    /* 6i. Non-render msg_id (0x040E0004) & zoomed 0x040E000A (mode==2) -> untouched */
    setup_pb_msg(0x040E0004u, 0u, mp4_fid, FW_DCF_EXT_MP4,
                 1024u, 682u, 0u, 53u, 1024u, 576u, 1920u, 1080u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_y == 53u && g_pb_seen_h == 576u);

    setup_pb_msg(FW_PB_DEC_MSG_RENDER_ALT, 2u, mp4_fid, FW_DCF_EXT_MP4,
                 1024u, 682u, 0u, 53u, 1024u, 576u, 1920u, 1080u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_y == 53u && g_pb_seen_h == 576u);

    /* Non-zoom 0x040E000A (mode==0) -> patches cleanly */
    setup_pb_msg(FW_PB_DEC_MSG_RENDER_ALT, 0u, mp4_fid, FW_DCF_EXT_MP4,
                 1024u, 682u, 0u, 53u, 1024u, 576u, 1920u, 1080u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_y == 0u && g_pb_seen_h == 682u);

    /* ---- 7. Post-call Single-Image Cover Preview Custom Video 3D LUT ---- */
    z52_video_3dlut_t *v3d = (z52_video_3dlut_t *)(uintptr_t)k_v3d_va;
    memset(v3d, 0, sizeof(*v3d));
    v3d->magic = Z52_V3D_MAGIC;
    v3d->grid  = Z52_V3D_GRID;
    v3d->c_lo  = Z52_V3D_LOG_C_LO;
    v3d->c_hi  = Z52_V3D_LOG_C_HI;
    for (uint32_t i = 0u; i < 256u; i++) v3d->y1d[i] = 0x55u;
    for (uint32_t i = 0u; i < Z52_V3D_ENTRIES; i++) {
        v3d->table[i][0] = 128u; v3d->table[i][1] = 0x77u; v3d->table[i][2] = 0x88u;
    }
    wr32(FW_SHOOT_MODE_VA, 1u); /* Video mode */
    assert(z52_lv_pipe_set_video_3dlut(v3d) == 1);
    assert(z52_mp_disp_set_pb_lut_owner(1) == 1);

    uint8_t *y_plane  = (uint8_t *)(uintptr_t)k_ybuf_va;
    uint8_t *uv_plane = (uint8_t *)(uintptr_t)(k_ybuf_va + 1024ULL * 682ULL);

    /* 7a. N-Log 3:2 OpenGate .MOV -> patched to (0,0,1024,682) AND full frame graded! */
    wr32(FW_NCTG_CACHE_FID_VA, h265_fid);
    wr32(FW_NCTG_PARSED_VA + FW_NCTG_TONE_TAG_OFF, FW_NCTG_TONE_NLOG);
    wr32(FW_NCTG_PARSED_VA + FW_NCTG_TAG101_WH_OFF, 0x0A000F00u);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_FLAG_OFF, 0u);
    fill_cover_nv12(1024u, 682u, 0u, 682u, 0x20u, 0x80u);
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, h265_fid, FW_DCF_EXT_MOV,
                 1024u, 682u, 0u, 53u, 1024u, 576u, 3840u, 2160u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_y == 0u && g_pb_seen_h == 682u);
    assert(y_plane[0] == 0x55u && y_plane[681u * 1024u + 1023u] == 0x55u);
    assert(uv_plane[0] == 0x77u && uv_plane[1] == 0x88u);

    /* 7b. Stock 16:9 N-Log .MOV -> active dst (y=54..627) GRADED, black letterbox bars UNTOUCHED! */
    wr32(FW_NCTG_PARSED_VA + FW_NCTG_TAG101_WH_OFF, 0x08700F00u);
    g_pb_post_align_54 = 1u;
    fill_cover_nv12(1024u, 682u, 54u, 574u, 0x20u, 0x80u);
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, h265_fid, FW_DCF_EXT_MOV,
                 1024u, 682u, 0u, 53u, 1024u, 576u, 3840u, 2160u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    g_pb_post_align_54 = 0u;
    assert(g_pb_seen_y == 53u && g_pb_seen_h == 576u);
    assert(y_plane[0] == 0x00u && y_plane[53u * 1024u] == 0x00u);         /* top black bar untouched */
    assert(y_plane[54u * 1024u] == 0x55u && y_plane[627u * 1024u] == 0x55u); /* active 16:9 graded */
    assert(y_plane[628u * 1024u] == 0x00u && y_plane[681u * 1024u] == 0x00u); /* bottom bar untouched */
    assert(uv_plane[0] == 0x80u && uv_plane[27u * 1024u] == 0x77u && uv_plane[314u * 1024u] == 0x80u);

    /* 7c. Multi-Log S-Log3 & Log3G10 .MOV (+0xB0==1 + PC name) -> GRADED */
    wr32(FW_NCTG_PARSED_VA + FW_NCTG_TONE_TAG_OFF, FW_NCTG_TONE_SDR);
    memset((void *)(uintptr_t)(FW_NCTG_PARSED_VA + FW_NCTG_PC_NAME_OFF), 0, 20u);
    memcpy((void *)(uintptr_t)(FW_NCTG_PARSED_VA + FW_NCTG_PC_NAME_OFF), "S-LOG3", 6u);
    fill_cover_nv12(1024u, 682u, 54u, 574u, 0x20u, 0x80u);
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, h265_fid, FW_DCF_EXT_MOV,
                 1024u, 682u, 0u, 54u, 1024u, 574u, 3840u, 2160u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(y_plane[54u * 1024u] == 0x55u && y_plane[0] == 0x00u);

    memcpy((void *)(uintptr_t)(FW_NCTG_PARSED_VA + FW_NCTG_PC_NAME_OFF), "LOG3G10", 7u);
    fill_cover_nv12(1024u, 682u, 54u, 574u, 0x20u, 0x80u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(y_plane[54u * 1024u] == 0x55u);

    /* 7d. N-RAW 3:2 .MP4 proxy N-Log cover -> 3:2 patched AND graded */
    wr32(FW_NCTG_CACHE_FID_VA, mp4_fid);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_MAIN_W_OFF, 1920u);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_MAIN_H_OFF, 1080u);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_FLAG_OFF, 1u);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_ORIG_W_OFF, 6048u);
    wr16(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_ORIG_H_OFF, 4032u);
    wr8(FW_NCTG_PARSED_VA + FW_NCTG_PROXY_VALID_OFF, 1u);
    wr32(FW_NCTG_PARSED_VA + FW_NCTG_TONE_TAG_OFF, FW_NCTG_TONE_NLOG);
    fill_cover_nv12(1024u, 682u, 0u, 682u, 0x20u, 0x80u);
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, mp4_fid, FW_DCF_EXT_MP4,
                 1024u, 682u, 0u, 53u, 1024u, 576u, 6048u, 4032u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_y == 0u && g_pb_seen_h == 682u && y_plane[0] == 0x55u);

    /* 7e. Strict cover LUT bypasses: SDR .MOV, HLG .MOV, Still .JPG/.NEF, Live Photo inhibit, FC, err, 10-bit */
    wr32(FW_NCTG_CACHE_FID_VA, h265_fid);
    wr32(FW_NCTG_PARSED_VA + FW_NCTG_TONE_TAG_OFF, FW_NCTG_TONE_SDR);
    memcpy((void *)(uintptr_t)(FW_NCTG_PARSED_VA + FW_NCTG_PC_NAME_OFF), "STANDARD", 8u);
    fill_cover_nv12(1024u, 682u, 54u, 574u, 0x20u, 0x80u);
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, h265_fid, FW_DCF_EXT_MOV,
                 1024u, 682u, 0u, 54u, 1024u, 574u, 3840u, 2160u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(y_plane[54u * 1024u] == 0x20u);

    wr32(FW_NCTG_PARSED_VA + FW_NCTG_TONE_TAG_OFF, FW_NCTG_TONE_HLG);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(y_plane[54u * 1024u] == 0x20u);

    /* Still .JPG & .NEF -> bypassed */
    fill_cover_nv12(1024u, 682u, 0u, 682u, 0x20u, 0x80u);
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, 0x00200040u, 0u,
                 1024u, 682u, 0u, 0u, 1024u, 682u, 6048u, 4032u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(y_plane[0] == 0x20u);
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, 0x00200042u, 2u,
                 1024u, 682u, 0u, 0u, 1024u, 682u, 6048u, 4032u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(y_plane[0] == 0x20u);

    /* Live Photo inhibit -> bypassed even on N-Log .MOV */
    wr32(FW_NCTG_PARSED_VA + FW_NCTG_TONE_TAG_OFF, FW_NCTG_TONE_NLOG);
    z52_lv_pipe_set_pb_lut_inhibit(Z52_LV_PB_INHIBIT_LIVE_PHOTO);
    fill_cover_nv12(1024u, 682u, 54u, 574u, 0x20u, 0x80u);
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, h265_fid, FW_DCF_EXT_MOV,
                 1024u, 682u, 0u, 54u, 1024u, 574u, 3840u, 2160u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(y_plane[54u * 1024u] == 0x20u);
    z52_lv_pipe_clear_pb_lut_inhibit(Z52_LV_PB_INHIBIT_LIVE_PHOTO);

    /* False Color active -> bypassed */
    assert(z52_lv_pipe_set_fc_lut((const uint32_t *)(uintptr_t)k_fclut_va) == 1);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(y_plane[54u * 1024u] == 0x20u);
    assert(z52_lv_pipe_clear_fc_lut() == 1);

    /* Photo shoot mode -> bypassed */
    wr32(FW_SHOOT_MODE_VA, 0u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(y_plane[54u * 1024u] == 0x20u);
    wr32(FW_SHOOT_MODE_VA, 1u);

    /* Decode err != 0 & 10-bit pixfmt != 0 -> bypassed */
    g_pb_post_err = 1u;
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(y_plane[54u * 1024u] == 0x20u);
    g_pb_post_err = 0u;
    g_pb_post_pixfmt = 1u;
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(y_plane[54u * 1024u] == 0x20u);
    g_pb_post_pixfmt = 0u;

    /* ---- 8. Clear & coexistence: 3:2 owners vs pb_lut_owner + P-PB-01 guard ---- */
    /* Desqueeze MoviePlay / cover behavior with 16:9 and 3:2 clips. */
    g_q0_ret = 0; g_q1_ret = 0; g_q2_ret = 0;
    g_desq_ratio = 4u; /* 1.50x */
    wr32(FW_PB_CUR_FID_VA, 0x00100005u);
    wr16(FW_MP_MOVIE_INFO_VA + FW_MP_MOVIE_INFO_W_OFF, 1920u);
    wr16(FW_MP_MOVIE_INFO_VA + FW_MP_MOVIE_INFO_H_OFF, 1080u);
    init_stock_rects(1u);
    wr32(FW_MP_TASK1_PENDING_VA, FW_MP_TASK1_BIT_OPEN);
    invoke_task1(0u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_BUF_H) == 384u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y0) == 148u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y1) == 532u);
    init_stock_rects(1u);
    invoke_task2(0u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_BUF_H) == 384u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y0) == 148u);
    assert_evf_untouched();

    g_q0_ret = 1; g_q1_ret = 0; g_q2_ret = 0;
    init_stock_rects(1u);
    wr32(FW_MP_TASK1_PENDING_VA, FW_MP_TASK1_BIT_OPEN);
    invoke_task1(0u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_BUF_H) == 454u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y0) == 112u);
    assert(rd16(FW_MP_DISP_RECTS_VA + FW_MP_DISP_OFF_Y1) == 566u);
    assert_evf_untouched();

    /* 16:9 clip cover preview -> 1024x384 at y=148; 3:2 clip -> 1024x454 at y=114. */
    g_q0_ret = 0; g_q1_ret = 0; g_q2_ret = 0;
    g_desq_ratio = 4u;
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, 0x00100005u, FW_DCF_EXT_MOV,
                 1024u, 682u, 0u, 53u, 1024u, 576u, 1920u, 1080u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_x == 0u && g_pb_seen_y == 148u && g_pb_seen_w == 1024u && g_pb_seen_h == 384u);
    g_q0_ret = 1; g_q1_ret = 0; g_q2_ret = 0;
    setup_pb_msg(FW_PB_DEC_MSG_RENDER, 0u, 0x00100005u, FW_DCF_EXT_MOV,
                 1024u, 682u, 0u, 53u, 1024u, 576u, 1920u, 1080u, 1920u, 1080u);
    invoke_pb_dec((void *)(uintptr_t)k_msg_va);
    assert(g_pb_seen_x == 0u && g_pb_seen_y == 114u && g_pb_seen_w == 1024u && g_pb_seen_h == 454u);

    g_desq_ratio = 0u;
    z52_mp_disp_clear_desqueeze();
    assert(z52_mp_disp_active_mask() == 0x7u);

    wr8(FW_PB_MOVIEPLAY_ACTIVE_VA, 1u);
    z52_mp_disp_clear(Z52_MP_DISP_OWNER_LIVE_PHOTO);
    z52_mp_disp_clear(Z52_MP_DISP_OWNER_H265_OG);
    z52_mp_disp_clear(Z52_MP_DISP_OWNER_NRAW_OG);
    assert(z52_mp_disp_active_mask() == 0u);
    assert(rd64(FW_MP_TASK1_CB_SLOT_VA) != FW_MP_TASK1_CB_ORIG_VA);
    assert(rd64(FW_MP_TASK2_CB_SLOT_VA) != FW_MP_TASK2_CB_ORIG_VA);
    assert(rd64(FW_PB_DEC_CB_SLOT_VA)   != FW_PB_DEC_CB_ORIG_VA);

    /* MoviePlay exits: clearing 3:2 restores Task 1/2, but keeps slot 3 alive while pb_lut_owner==1! */
    wr8(FW_PB_MOVIEPLAY_ACTIVE_VA, 0u);
    z52_mp_disp_clear(Z52_MP_DISP_OWNER_NRAW_OG);
    assert(rd64(FW_MP_TASK1_CB_SLOT_VA) == FW_MP_TASK1_CB_ORIG_VA);
    assert(rd64(FW_MP_TASK2_CB_SLOT_VA) == FW_MP_TASK2_CB_ORIG_VA);
    assert(rd64(FW_PB_DEC_CB_SLOT_VA)   != FW_PB_DEC_CB_ORIG_VA);

    /* Disarming pb_lut_owner restores slot 3 cleanly */
    assert(z52_mp_disp_set_pb_lut_owner(0) == 1);
    assert(rd64(FW_PB_DEC_CB_SLOT_VA)   == FW_PB_DEC_CB_ORIG_VA);

    /* Standalone pb_lut_owner(1) installs ONLY slot 3, leaving Task 1/2 untouched */
    assert(z52_mp_disp_set_pb_lut_owner(1) == 1);
    assert(rd64(FW_MP_TASK1_CB_SLOT_VA) == FW_MP_TASK1_CB_ORIG_VA);
    assert(rd64(FW_MP_TASK2_CB_SLOT_VA) == FW_MP_TASK2_CB_ORIG_VA);
    assert(rd64(FW_PB_DEC_CB_SLOT_VA)   != FW_PB_DEC_CB_ORIG_VA);
    assert(z52_mp_disp_set_pb_lut_owner(0) == 1);
    assert(rd64(FW_PB_DEC_CB_SLOT_VA)   == FW_PB_DEC_CB_ORIG_VA);

    z52_lv_pipe_clear_video_3dlut();
    assert(g_nctg_lock_calls > 0u && g_nctg_lock_depth == 0);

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
                [hpath, MP_DISP_C, LV_LUT3D_C],
                include_dirs=[gen_dir, FW_DIR, *RUNTIME_INCLUDE_DIRS],
                ram_slots={
                    "gate": (0x0A165F0100, 0x640),
                    "mp_disp": (0x0A165F9440, 128),
                },
                extra_flags=["-DZ52_MP_DISP_HOST_HOOKS=1"],
                compiler=cc,
                exe_name="test_mp_disp_host",
            )
        self.assertIn("MP_DISP_HOST_ALL_OK", res.stdout)


if __name__ == "__main__":
    unittest.main()
