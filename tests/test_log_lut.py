"""Host unit, AArch64 Pure-RO compile, and C runtime behavioral tests for features/video/log_lut (C7 Phase 3C)."""
from __future__ import annotations

import shutil
import tempfile
import unittest
from pathlib import Path

import features.video.log_lut.feature as log_lut_feature_mod
import tools.z52_ctl as z52_ctl
from features.core.gate.feature import GateFeature
from features.video.log.feature import LogFeature
from features.video.log_lut.feature import (
    LOG_LUT_OPTIONS,
    LOG_LUT_SHORT_OPTIONS,
    LOG_LUT_TITLE_EN,
    VideoLogLutFeature,
)
from tests.helpers import assert_aarch64_pure_ro, compile_and_run_host_c
from z52patch.builder import PatchBuilder
from z52patch.image import ROOT
from z52patch.plan import plan_build
from z52patch.settings_gen import collect_and_validate_settings, generate_settings_header
from z52patch.target import Z52_C120_PROFILE

RUNTIME_DIR = ROOT / "runtime"
FW_DIR = ROOT / "firmware" / "z52_c120"
LOG_LUT_DIR = ROOT / "features" / "video" / "log_lut"


class TestLogLutFeature(unittest.TestCase):
    def test_legacy_mgr_constants_and_root_entry_removed(self) -> None:
        self.assertEqual(LOG_LUT_TITLE_EN, "Video Log LUT")
        self.assertEqual(len(LOG_LUT_OPTIONS), 17)
        self.assertEqual(len(LOG_LUT_SHORT_OPTIONS), 17)
        self.assertFalse(hasattr(log_lut_feature_mod, "LOG_LUT_MGR_OPTIONS"))
        self.assertFalse(hasattr(log_lut_feature_mod, "LOG_LUT_MGR_SHORTS"))

        items = VideoLogLutFeature().menu_items()
        self.assertEqual(len(items), 1)
        root = items[0]
        self.assertEqual(root.id, "log_lut")
        self.assertTrue(root.uses_ui_pool)
        self.assertEqual([r.id for r in root.widget.rows], ["current_lut", "manage"])
        self.assertEqual([sp.id for sp in root.subpages], ["log_lut_select", "log_lut_manage"])
        self.assertEqual(root.subpages[0].widget.pick_fn, "z52_log_lut_select_slot")
        self.assertEqual(root.subpages[0].widget.get_subtitle_fn, "z52_log_lut_select_subtitle")
        self.assertTrue(root.subpages[1].uses_ui_pool)

    def test_ctl_struct_layout_preserved(self) -> None:
        layout = z52_ctl._parse_c_struct_layout(
            [z52_ctl.LUT_IO_HEADER, z52_ctl.LOG_LUT_HEADER],
            "z52_log_lut_state_t",
            z52_ctl.LOG_LUT_V2_DEFAULTS,
        )
        for field in (
            "persist_loaded",
            "persist_saves",
            "loaded_mask",
            "imported_mask",
            "scan_done",
            "rescan_req",
            "last_vfs_gen",
            "load_errors",
            "slot_crc",
            "slot_src",
            "slot_names",
            "slot_shorts",
        ):
            self.assertIn(field, layout)
        self.assertEqual(layout["persist_loaded"][0], 0x38)
        self.assertEqual(layout["rescan_req"][0], 0x4C)
        self.assertEqual(layout["slot_crc"][0], 0x80)
        self.assertEqual(layout["slot_names"][0], 0xD0)
        self.assertEqual(layout["slot_shorts"][0], 0x250)

    @unittest.skipUnless(shutil.which("clang"), "clang is required for AArch64 compile tests")
    def test_aarch64_compile_pure_ro(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            generate_settings_header(
                collect_and_validate_settings([LogFeature(), VideoLogLutFeature()], target=Z52_C120_PROFILE),
                td_path / "z52_settings_gen.h",
            )
            assert_aarch64_pure_ro(
                self,
                (
                    RUNTIME_DIR / "services" / "z52_crc32.c",
                    RUNTIME_DIR / "services" / "z52_str.c",
                    RUNTIME_DIR / "drivers" / "z52_disp_va.c",
                    RUNTIME_DIR / "ui" / "z52_ui_kit.c",
                    RUNTIME_DIR / "codecs" / "z52_cube_fit.c",
                    RUNTIME_DIR / "codecs" / "z52_cube_fit_video.c",
                    LOG_LUT_DIR / "z52_log_lut.c",
                ),
                include_dirs=[
                    FW_DIR,
                    RUNTIME_DIR / "core",
                    RUNTIME_DIR / "services",
                    RUNTIME_DIR / "drivers",
                    RUNTIME_DIR / "ui",
                    RUNTIME_DIR / "codecs",
                    LOG_LUT_DIR,
                    td_path,
                ],
                ram_slots={
                    "gate": (0x0A165F0100, 0x640),
                    "log": (0x0A165F0740, 0xE00),
                    "log_lut": (0x0A165F1540, 1024),
                    "card_cfg": (0x0A165F2000, 2048),
                    "file_browse": (0x0A165F2800, 256),
                    "asset_svc": (0x0A165F2900, 2048),
                },
                require_text=True,
            )

    def test_single_feature_dry_run_both_profiles_and_zero_residuals(self) -> None:
        stock_bin = ROOT / "local" / "origin_bin" / "Z5_2_0120.bin"
        if not stock_bin.exists():
            self.skipTest("Stock firmware not present")

        for profile in ("release", "debug"):
            plan = plan_build(["gate", "log", "log_lut"], mode="static", profile=profile, target=Z52_C120_PROFILE)
            src_names = [Path(s.path).name for s in plan.sources]
            for forbidden_src in (
                "photo_lut.c",
                "shutter_sound.c",
                "z52_isp_mipu.c",
                "z52_cube_fit_photo.c",
                "z52_wav_io.c",
            ):
                self.assertNotIn(forbidden_src, src_names, f"{profile} unexpectedly pulled {forbidden_src}")
            self.assertEqual(plan.max_menu_depth, 4)

            builder = PatchBuilder()
            with tempfile.TemporaryDirectory() as td:
                td_path = Path(td)
                report = builder.build_features(
                    [GateFeature(), LogFeature(), VideoLogLutFeature()],
                    td_path,
                    f"test_log_lut_{profile}",
                    profile=profile,
                    dry_run=True,
                )
                menu_gen_h = (td_path / "gen" / "z52_menu_gen.h").read_text(encoding="utf-8")

            self.assertTrue(report["dry_run"])
            self.assertIn("log_lut", report["ram_slots"])
            self.assertEqual(report["ram_slots"]["log_lut"]["size"], 1024)
            # Standalone log + merged 2-in-1 log_lut panel -> exactly 2 root video menu entries
            self.assertEqual([m["id"] for m in report["menu_items"]], ["log", "log_lut"])
            self.assertEqual(report["menu_items"][1]["kind"], "panel")
            self.assertEqual(report["menu_items"][1]["capacity"], 64)
            self.assertTrue(report["menu_items"][1]["uses_ui_pool"])

            for expected_sym in (
                "z52_log_lut_menu_get",
                "z52_log_lut_menu_open",
                "z52_log_lut_select_slot",
                "z52_log_lut_menu_option_label",
                "z52_log_lut_menu_short_label",
                "z52_log_lut_select_subtitle",
                "z52_log_lut_panel_current_label",
                "z52_log_lut_mgr_desc",
                "Z52_PANEL_ROW_SUBPAGE",
            ):
                self.assertIn(expected_sym, menu_gen_h)
            for forbidden in (
                "custom: log_lut_mgr",
                "z52_log_lut_menu_pick",
                "z52_menu_items_item_2",
                "photo_lut",
                "shutter_sound",
            ):
                self.assertNotIn(forbidden, menu_gen_h)


@unittest.skipUnless(shutil.which("clang"), "clang is required for C runtime behavioral tests")
class TestLogLutRuntimeBehavior(unittest.TestCase):
    """Compile and run real z52_log_lut.c + ViewStack/Panel/List/AssetMgr and real z52_asset_svc + z52_card_cfg."""

    def test_log_lut_panel_nav_recovery_builtin_fc_and_b_card_hot_eject(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            mock_inc = td_path / "mock_inc"
            mock_inc.mkdir()

            (mock_inc / "fw_api.h").write_text(
                r"""
#ifndef Z52_FW_API_H
#define Z52_FW_API_H
#include <stdint.h>
#include <stddef.h>
extern uint32_t g_mock_p1, g_mock_p2, g_mock_p3, g_mock_p4, g_mock_p5;
extern uint32_t g_mock_shoot_mode, g_mock_disp_va_state, g_mock_hdr_disp, g_mock_rec_state, g_mock_save_calls;
extern uint8_t  g_mock_ui_ram[0x4000];
#define FW_PERSIST_WORD_VA     ((uint64_t)(uintptr_t)&g_mock_p1)
#define FW_PERSIST_WORD2_VA    ((uint64_t)(uintptr_t)&g_mock_p2)
#define FW_PERSIST_WORD3_VA    ((uint64_t)(uintptr_t)&g_mock_p3)
#define FW_PERSIST_WORD4_VA    ((uint64_t)(uintptr_t)&g_mock_p4)
#define FW_PERSIST_WORD5_VA    ((uint64_t)(uintptr_t)&g_mock_p5)
#define FW_SHOOT_MODE_VA       ((uint64_t)(uintptr_t)&g_mock_shoot_mode)
#define FW_DISP_VA_STATE_VA    ((uint64_t)(uintptr_t)&g_mock_disp_va_state)
#define FW_HDR_DISP_VA         ((uint64_t)(uintptr_t)&g_mock_hdr_disp)
#define FW_MOVIE_REC_STATE_VA  ((uint64_t)(uintptr_t)&g_mock_rec_state)
#define Z52_UI_SHARED_RAM_VA   ((uint64_t)(uintptr_t)&g_mock_ui_ram[0])
#define Z52_UI_SHARED_RAM_SIZE 0x4000u
static inline void fw_save_settings(void) { g_mock_save_calls++; }
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_ram.h").write_text(
                r"""
#ifndef Z52_RAM_H
#define Z52_RAM_H
#include <stdint.h>
#include "fw_api.h"
extern uint8_t g_mock_log_lut_state[1024];
extern uint8_t g_mock_disp_va_state_ram[4096];
extern uint8_t g_mock_asset_svc_ram[2048];
typedef struct { uint32_t save_count; } z52_persist_state_t;
typedef struct { uint32_t active_mask; uint32_t draw_count; } z52_osd_state_t;
typedef struct {
    uint64_t fc_lut_va, log_lut_va, photo_lut_va;
    uint32_t fc_frames, log_lut_frames, photo_lut_frames;
    uint32_t last_w, last_h, lut_gen, active_owner, skip_count;
} z52_lv_pipe_ctrl_t;
typedef struct { z52_persist_state_t persist; z52_osd_state_t osd; z52_lv_pipe_ctrl_t lv; } z52_core_ram_t;
extern z52_core_ram_t g_mock_core_ram;
static inline volatile z52_core_ram_t *z52_core_ram(void) { return &g_mock_core_ram; }
#define Z52_RAM_LOG_LUT_VA    ((uint64_t)(uintptr_t)&g_mock_log_lut_state[0])
#define Z52_RAM_LOG_LUT_SIZE  1024u
#define Z52_RAM_DISP_VA_VA    ((uint64_t)(uintptr_t)&g_mock_disp_va_state_ram[0])
#define Z52_RAM_DISP_VA_SIZE  4096u
#define Z52_RAM_ASSET_SVC_VA  ((uint64_t)(uintptr_t)&g_mock_asset_svc_ram[0])
#define Z52_RAM_ASSET_SVC_SIZE 2048u
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_gate.h").write_text(
                r"""
#ifndef Z52_GATE_H
#define Z52_GATE_H
#include <stdint.h>
#include "z52_ram.h"
#define Z52_FEAT_ALL 0xFFFFFFFFu
#define Z52_FEAT_LOG_LUT (1u << 2)
extern int g_mock_armed;
static inline int  z52_is_armed(void) { return g_mock_armed; }
static inline int  z52_feature_enabled(uint32_t b) { (void)b; return g_mock_armed; }
static inline void z52_gate_arm_from_menu(void) { g_mock_armed = 1; }
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_mem.h").write_text(
                r"""
#ifndef Z52_MEM_H
#define Z52_MEM_H
#include <stddef.h>
#include <stdint.h>
static inline void z52_mem_wmb(void) { __atomic_thread_fence(__ATOMIC_RELEASE); }
static inline void z52_mem_zero(void *d, size_t n) {
    uint8_t *dp = (uint8_t *)d;
    for (size_t i = 0; i < n; i++) dp[i] = 0u;
}
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_osd.h").write_text(
                "#ifndef Z52_OSD_H\n#define Z52_OSD_H\n"
                "#define Z52_OSD_OWNER_FC      (1u << 0)\n"
                "#define Z52_OSD_OWNER_LOG_LUT (1u << 1)\n"
                "#endif\n",
                encoding="utf-8",
            )
            (mock_inc / "z52_disp_va_addrs.h").write_text("#ifndef Z52_DISP_VA_ADDRS_H\n#define Z52_DISP_VA_ADDRS_H\n#endif\n", encoding="utf-8")
            (mock_inc / "z52_fw_addrs_gen.h").write_text("#ifndef Z52_FW_ADDRS_GEN_H\n#define Z52_FW_ADDRS_GEN_H\n#endif\n", encoding="utf-8")
            (mock_inc / "z52_hud_addrs.h").write_text((FW_DIR / "z52_hud_addrs.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock_inc / "z52_png_service.h").write_text((RUNTIME_DIR / "drivers" / "z52_png_service.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock_inc / "z52_persist.h").write_text((RUNTIME_DIR / "services" / "z52_persist.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock_inc / "z52_settings.h").write_text((RUNTIME_DIR / "services" / "z52_settings.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock_inc / "z52_cam_state.h").write_text(
                r"""
#ifndef Z52_CAM_STATE_H
#define Z52_CAM_STATE_H
#include <stdint.h>
extern uint32_t g_mock_shoot_mode, g_mock_disp_va_state, g_mock_hdr_disp;
static inline int z52_cam_is_video_mode(void) { return g_mock_shoot_mode == 1u; }
static inline uint32_t z52_cam_disp_state(void) { return g_mock_disp_va_state; }
static inline int z52_cam_is_hdr_disp(void) { return g_mock_hdr_disp != 0u; }
#endif
""",
                encoding="utf-8",
            )
            generate_settings_header(
                collect_and_validate_settings([LogFeature(), VideoLogLutFeature()], target=Z52_C120_PROFILE),
                mock_inc / "z52_settings_gen.h",
            )
            (mock_inc / "z52_str.h").write_text((RUNTIME_DIR / "services" / "z52_str.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock_inc / "z52_view_stack.h").write_text((RUNTIME_DIR / "ui" / "z52_view_stack.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock_inc / "z52_ui_kit.h").write_text((RUNTIME_DIR / "ui" / "z52_ui_kit.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock_inc / "z52_fs.h").write_text(
                r"""
#ifndef Z52_FS_H
#define Z52_FS_H
#include <stdint.h>
#define Z52_FS_OK 0
#define Z52_FS_DIR_NAME_MAX 64u
#define Z52_FS_DIR_SHORT_MAX 16u
typedef struct z52_fs_dir_item { char name[64]; char short_name[16]; uint32_t size; uint32_t flags; } z52_fs_dir_item_t;
extern uint32_t g_mock_mgen_a, g_mock_mgen_b;
static inline int32_t z52_fs_mkdir_p(const char *p, char d) { (void)p; (void)d; return 0; }
static inline int z52_fs_is_mounted(void) { return ((g_mock_mgen_a & 1u) != 0u || (g_mock_mgen_b & 1u) != 0u) ? 1 : 0; }
static inline int z52_fs_is_recording_active(void) { return 0; }
static inline uint32_t z52_fs_mount_gen(char d) {
    if (d == 'A' || d == 'a') return g_mock_mgen_a;
    if (d == 'B' || d == 'b') return g_mock_mgen_b;
    return 0u;
}
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_lut_io.h").write_text(
                r"""
#ifndef Z52_LUT_IO_H
#define Z52_LUT_IO_H
#include <stdint.h>
#include "fw_api.h"
extern uint8_t g_mock_v3d_buf[0x6000];
extern uint8_t g_mock_v3d_stage[0x6000];
extern uint8_t g_mock_scratch[0x4000];
#define Z52_LUT_VIDEO_3D_VA         ((uint64_t)(uintptr_t)&g_mock_v3d_buf[0])
#define Z52_LUT_VIDEO_3D_SIZE       0x00006000u
#define Z52_LUT_VIDEO_3D_STAGE_VA   ((uint64_t)(uintptr_t)&g_mock_v3d_stage[0])
#define Z52_LUT_VIDEO_3D_STAGE_SIZE 0x00006000u
#define Z52_LUT_SCRATCH_VA          ((uint64_t)(uintptr_t)&g_mock_scratch[0])
#define Z52_LUT_SCRATCH_SIZE        0x00003FFCu
#define Z52_ZLUT_TABLE_BYTES        14739u
#define Z52_LUT_SRC_NONE            0u
#define Z52_LUT_SRC_BUILTIN         1u
#define Z52_LUT_SRC_SD_A            2u
#define Z52_LUT_SRC_SD_B            3u
#define Z52_LUT_SRC_QEMU_VFS        4u
#define Z52_V3D_MAGIC               0x31443356u
#define Z52_V3D_GRID                17u
#define Z52_V3D_ENTRIES             (17u * 17u * 17u)
#define Z52_V3D_LOG_C_LO            64u
#define Z52_V3D_LOG_C_HI            192u
typedef struct z52_video_3dlut {
    uint32_t magic;
    uint32_t crc32;
    uint16_t grid;
    uint8_t  c_lo;
    uint8_t  c_hi;
    uint32_t slot;
    uint32_t reserved[12];
    uint8_t  y1d[256];
    uint8_t  table[Z52_V3D_ENTRIES][4];
} z52_video_3dlut_t;
extern uint32_t g_mock_scratch_lock;
static inline uint32_t z52_lut_vfs_generation(void) { return 0u; }
static inline int z52_lut_scratch_try_lock(void) {
    if (g_mock_scratch_lock) return 0;
    g_mock_scratch_lock = 1u;
    return 1;
}
static inline void z52_lut_scratch_unlock(void) { g_mock_scratch_lock = 0u; }
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_lv_pipe.h").write_text(
                r"""
#ifndef Z52_LV_PIPE_H
#define Z52_LV_PIPE_H
#include <stdint.h>
#include "z52_ram.h"
#include "z52_lut_io.h"
typedef struct { uint32_t log_lut_frames; } z52_lv_pipe_stats_t;
extern int g_mock_fc_active;
extern const z52_video_3dlut_t *g_mock_lv_v3d;
static inline void z52_lv_pipe_get_stats(z52_lv_pipe_stats_t *st) { st->log_lut_frames = 7u; }
static inline uint32_t z52_lv_pipe_bump_lut_gen(void) { return ++z52_core_ram()->lv.lut_gen; }
static inline int z52_lv_pipe_fc_active(void) { return g_mock_fc_active; }
static inline int z52_lv_pipe_set_video_3dlut(const z52_video_3dlut_t *lut) { g_mock_lv_v3d = lut; return 1; }
static inline void z52_lv_pipe_clear_video_3dlut(void) { g_mock_lv_v3d = NULL; }
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_mp_disp.h").write_text(
                r"""
#ifndef Z52_MP_DISP_H
#define Z52_MP_DISP_H
static inline int z52_mp_disp_set_pb_lut_owner(int enable) { (void)enable; return 1; }
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_disp_va.h").write_text(
                r"""
#ifndef Z52_DISP_VA_H
#define Z52_DISP_VA_H
#include <stdint.h>
#define Z52_DISP_VA_M0_OWNER_VIDEO_SDR 1u
#define Z52_LUT_HUD_STOCK              0u
#define Z52_LUT_HUD_SHOW_LUT           1u
#define Z52_LUT_HUD_SHOW_FC            2u
extern uint32_t g_mock_baseline_tag;
extern uint32_t g_mock_is_log_tone;
extern uint32_t g_mock_m1_passthrough;
extern uint32_t g_mock_m0_from_m1;
extern uint32_t g_mock_hud_state;
extern uint32_t g_mock_hud_forced;
extern uint32_t g_mock_hud_dirty;
static inline uint32_t z52_disp_va_get_baseline_tag(void) { return g_mock_baseline_tag; }
static inline uint32_t z52_disp_va_is_video_log_tone(void) { return g_mock_is_log_tone; }
static inline void z52_disp_va_set_m1_passthrough(void) { g_mock_m1_passthrough = 1u; }
static inline void z52_disp_va_clear_m1_custom(void) { g_mock_m1_passthrough = 0u; }
static inline void z52_disp_va_set_m0_from_m1_baseline(uint32_t o) { (void)o; g_mock_m0_from_m1 = 1u; }
static inline void z52_disp_va_clear_m0_custom(uint32_t o) { (void)o; g_mock_m0_from_m1 = 0u; }
static inline void z52_disp_va_set_lut_hud_state(uint32_t s) { g_mock_hud_state = s; }
static inline uint32_t z52_disp_va_get_lut_hud_state(void) { return g_mock_hud_state; }
static inline void z52_disp_va_set_lut_hud_forced(uint32_t f) { g_mock_hud_forced = f; }
static inline uint32_t z52_disp_va_get_lut_hud_forced(void) { return g_mock_hud_forced; }
static inline uint32_t z52_disp_va_consume_lut_hud_dirty(void) { uint32_t d = g_mock_hud_dirty; g_mock_hud_dirty = 0u; return d; }
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_cube_fit.h").write_text(
                r"""
#ifndef Z52_CUBE_FIT_H
#define Z52_CUBE_FIT_H
#include <stdint.h>
#include "z52_asset_svc.h"
#include "z52_lut_io.h"
#define Z52_ZVL_MAGIC       0x314C565Au
#define Z52_ZVL_VERSION     3u
#define Z52_ZVL_HDR_SIZE    64u
#define Z52_ZVL_FILE_SIZE   (Z52_ZVL_HDR_SIZE + sizeof(z52_video_3dlut_t))
#define Z52_CUBE_NAME_MAX   24u
#define Z52_CUBE_SHORT_MAX  8u
#define Z52_CUBE_OK         0
#define Z52_CUBE_ERR_OPEN  (-3)
#define Z52_CUBE_ERR_FORMAT (-4)
typedef struct z52_zvl_header {
    uint32_t magic;
    uint16_t version;
    uint16_t cube_size;
    uint32_t va_crc32;
    uint32_t flags;
    char     name[Z52_CUBE_NAME_MAX];
    char     short_name[Z52_CUBE_SHORT_MAX];
    uint32_t reserved[4];
} z52_zvl_header_t;
int32_t z52_zvl_build_candidate(const z52_file_ref_t *ref, uint32_t slot, const z52_asset_io_t *io,
                                uint8_t *out_buf, uint32_t out_cap, uint32_t *out_len, z52_zvl_header_t *out_hdr);
int32_t z52_zvl_validate_and_decode(const uint8_t *raw, uint32_t raw_len, uint32_t expected_slot,
                                    z52_zvl_header_t *out_hdr, z52_video_3dlut_t *out_v3d);
#endif
""",
                encoding="utf-8",
            )

            harness_c = td_path / "harness.c"
            harness_c.write_text(
                r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "z52_log_lut.h"
#include "z52_asset_svc.h"
#include "z52_crc32.h"
#include "z52_cube_fit.h"
#include "z52_disp_va.h"
#include "z52_lv_pipe.h"
#include "z52_settings.h"
#include "z52_ui_kit.h"
#include "z52_widgets.h"

uint32_t g_mock_p1 = 0u, g_mock_p2 = 0u, g_mock_p3 = 0u, g_mock_p4 = 0u, g_mock_p5 = 0u;
uint32_t g_mock_mgen_a = 1u, g_mock_mgen_b = 1u;
uint32_t g_mock_scratch_lock = 0u;
uint32_t g_mock_shoot_mode = 1u, g_mock_disp_va_state = 1u, g_mock_hdr_disp = 0u, g_mock_rec_state = 0u, g_mock_save_calls = 0u;
uint32_t g_mock_baseline_tag = 0u, g_mock_is_log_tone = 1u, g_mock_m1_passthrough = 0u, g_mock_m0_from_m1 = 0u;
uint32_t g_mock_hud_state = 0u, g_mock_hud_forced = 0u, g_mock_hud_dirty = 0u;
int      g_mock_armed = 1, g_mock_fc_active = 0;
const z52_video_3dlut_t *g_mock_lv_v3d = NULL;
static uint32_t g_mock_lang = FW_LANG_EN;
uint32_t z52_ui_effective_lang(void) { return g_mock_lang; }

uint8_t g_mock_ui_ram[0x4000];
uint8_t g_mock_ui_pool[65536] __attribute__((aligned(64)));
uint8_t g_mock_log_lut_state[1024];
uint8_t g_mock_disp_va_state_ram[4096];
uint8_t g_mock_asset_svc_ram[2048];
uint8_t g_mock_v3d_buf[0x6000];
uint8_t g_mock_v3d_stage[0x6000];
uint8_t g_mock_scratch[0x4000];
z52_core_ram_t g_mock_core_ram;

static int      g_slot2_present = 1;
static uint32_t g_slot2_crc_override = 0u;
static int32_t  g_recover_rc = Z52_ASSET_RECOVER_RESELECT;
static int      g_import_saw_lock_held = 0;

int  z52_persist_read_raw(uint16_t *out) { return z52_persist_word_read_raw(FW_PERSIST_WORD_VA, out); }
void z52_persist_set_field(uint32_t shift, uint32_t mask, uint32_t val) {
    z52_persist_word_set_field(FW_PERSIST_WORD_VA, shift, mask, val);
}

static uint32_t mock_bio_drive_count(void *u) { (void)u; return 2u; }
static char     mock_bio_drive_at(void *u, uint32_t idx) { (void)u; return (idx == 0u) ? 'A' : 'B'; }
static uint32_t mock_bio_mount_gen(void *u, char d) { (void)u; return z52_fs_mount_gen(d); }
static int      mock_bio_read_cid(void *u, char d, uint8_t cid[16]) {
    (void)u; memset(cid, (d == 'B') ? 0x5B : 0xA5, 16u); return 1;
}
static int      mock_bio_is_rec(void *u) { (void)u; return 0; }
static int      mock_bio_dir_exists(void *u, char d, uint32_t g, const char *rel) {
    (void)u; (void)d; (void)g; (void)rel; return 1;
}
static int32_t  mock_bio_enum_dir(void *u, char d, uint32_t g, const char *rel,
                                  z52_browse_emit_fn_t emit, void *emit_ctx) {
    (void)u; (void)d; (void)g; (void)rel;
    z52_browse_raw_entry_t e;
    memset(&e, 0, sizeof(e));
    e.name = "FilmLog.cube";
    e.short_name = "FILMLOG.CUB";
    e.size = 512u;
    e.is_dir = 0u;
    e.has_lfn = 1u;
    (void)emit(emit_ctx, &e);
    return Z52_ASSET_OK;
}
static const z52_browse_io_t k_mock_bio = {
    .drive_count  = mock_bio_drive_count,
    .drive_at     = mock_bio_drive_at,
    .mount_gen    = mock_bio_mount_gen,
    .read_cid     = mock_bio_read_cid,
    .is_recording = mock_bio_is_rec,
    .dir_exists   = mock_bio_dir_exists,
    .enum_dir     = mock_bio_enum_dir,
    .mkdir_p      = NULL,
    .now_us       = NULL,
    .user         = NULL,
};

int32_t z52_asset_cfg_flush_if_dirty(z52_asset_svc_ctx_t *c, const z52_asset_io_t *io) { (void)c; (void)io; return Z52_ASSET_OK; }
int z52_asset_is_slot_write_locked(const z52_asset_svc_ctx_t *c, uint8_t cls, uint32_t s, char d) {
    (void)c; (void)cls; (void)s; (void)d; return 0;
}
uint32_t z52_asset_compute_name_hash(const char *n, const char *sn) { (void)n; (void)sn; return 0x22334455u; }
int32_t z52_asset_clear_selection(z52_asset_svc_ctx_t *c, const z52_asset_spec_t *sp, const z52_asset_io_t *io) {
    (void)c; (void)sp; (void)io; return Z52_ASSET_OK;
}

static void fill_fake_zvl(uint8_t *dst, char drv, uint32_t slot) {
    memset(dst, 0, Z52_ZVL_FILE_SIZE);
    z52_zvl_header_t *h = (z52_zvl_header_t *)(void *)dst;
    z52_video_3dlut_t *v = (z52_video_3dlut_t *)(void *)(dst + Z52_ZVL_HDR_SIZE);
    v->magic = Z52_V3D_MAGIC;
    v->grid  = Z52_V3D_GRID;
    v->c_lo  = Z52_V3D_LOG_C_LO;
    v->c_hi  = Z52_V3D_LOG_C_HI;
    v->slot  = slot;
    for (uint32_t i = 0u; i < 256u; i++) v->y1d[i] = (uint8_t)((i + (drv == 'B' ? 10u : 0u)) & 0xFFu);
    v->crc32 = z52_crc32(v->y1d, sizeof(v->y1d) + sizeof(v->table));
    h->magic = Z52_ZVL_MAGIC;
    h->version = Z52_ZVL_VERSION;
    h->cube_size = 17u;
    h->va_crc32 = v->crc32;
    strcpy(h->name, (drv == 'B') ? "CardB Cine" : "ARRI LogC");
    strcpy(h->short_name, (drv == 'B') ? "CineB" : "ARRI");
}

int32_t z52_asset_read_slot_file(const z52_asset_spec_t *sp, char drv, uint32_t gen, uint32_t slot,
    const z52_asset_io_t *io, uint8_t *dst, uint32_t cap, uint32_t *out_len, z52_asset_file_meta_t *out_meta) {
    (void)sp; (void)gen; (void)io;
    if (slot == 2u && g_slot2_present && cap >= Z52_ZVL_FILE_SIZE) {
        fill_fake_zvl(dst, drv, slot);
        z52_zvl_header_t *h = (z52_zvl_header_t *)(void *)dst;
        *out_len = (uint32_t)Z52_ZVL_FILE_SIZE;
        memset(out_meta, 0, sizeof(*out_meta));
        out_meta->file_size = (uint32_t)Z52_ZVL_FILE_SIZE;
        out_meta->full_crc32 = g_slot2_crc_override ? g_slot2_crc_override : z52_crc32(dst, (uint32_t)Z52_ZVL_FILE_SIZE);
        out_meta->payload_crc32 = h->va_crc32;
        strcpy(out_meta->name, h->name);
        strcpy(out_meta->short_name, h->short_name);
        return Z52_ASSET_OK;
    }
    return Z52_ASSET_ERR_NOT_FOUND;
}
int32_t z52_asset_confirm_selection(z52_asset_svc_ctx_t *c, const z52_asset_spec_t *sp, char drv, uint32_t gen,
    uint32_t slot, uint8_t prev_w, const z52_asset_io_t *io, uint8_t *work, uint32_t cap,
    uint8_t *out_w, z52_asset_file_meta_t *out_meta, z52_asset_recovery_rec_t *out_rec) {
    (void)c; (void)io;
    uint32_t flen = 0u;
    int32_t rc = z52_asset_read_slot_file(sp, drv, gen, slot, NULL, work, cap, &flen, out_meta);
    if (rc != Z52_ASSET_OK) return rc;
    *out_w = (uint8_t)((prev_w + 1u) & 3u);
    if (*out_w == 0u) *out_w = 1u;
    memset(out_rec, 0, sizeof(*out_rec));
    if (z52_browse_read_cid(NULL, drv, out_rec->cid)) out_rec->flags = Z52_ASSET_REC_F_HAS_CID;
    return Z52_ASSET_SEL_OK;
}
int32_t z52_asset_recover_selection(z52_asset_svc_ctx_t *c, const z52_asset_spec_t *sp, uint32_t slot, uint8_t w,
    const z52_asset_io_t *io, uint8_t *work, uint32_t cap, char *od, uint32_t *og, uint8_t cid[16], uint8_t *hc,
    uint32_t *ol, z52_asset_file_meta_t *om) {
    (void)c; (void)w; (void)io;
    if (g_recover_rc == Z52_ASSET_RECOVER_OK && slot == 2u) {
        if (z52_asset_read_slot_file(sp, 'A', g_mock_mgen_a, 2u, NULL, work, cap, ol, om) == Z52_ASSET_OK) {
            *od = 'A';
            *og = g_mock_mgen_a;
            memset(cid, 0, 16u);
            *hc = (uint8_t)z52_browse_read_cid(NULL, 'A', cid);
            return Z52_ASSET_RECOVER_OK;
        }
    }
    return Z52_ASSET_RECOVER_RESELECT;
}
int32_t z52_asset_exec_import_replace(z52_asset_svc_ctx_t *c, const z52_asset_spec_t *sp, const z52_file_ref_t *fr,
    const z52_slot_ref_t *sr, uint32_t opt, const z52_asset_io_t *io, uint8_t *wb, uint32_t wc, uint8_t *vb, uint32_t vc, z52_asset_file_meta_t *om) {
    (void)c; (void)sp; (void)fr; (void)sr; (void)opt; (void)io; (void)wb; (void)wc; (void)vb; (void)vc; (void)om;
    g_import_saw_lock_held = (g_mock_scratch_lock == 1u) ? 1 : 0;
    return Z52_ASSET_ERR_NOT_FOUND;
}
int32_t z52_asset_exec_delete(z52_asset_svc_ctx_t *c, const z52_asset_spec_t *sp, const z52_slot_ref_t *sr,
    const z52_asset_io_t *io, uint8_t *vb, uint32_t vc) {
    (void)c; (void)sp; (void)sr; (void)io; (void)vb; (void)vc;
    return Z52_ASSET_ERR_IN_USE;
}
int32_t z52_zvl_build_candidate(const z52_file_ref_t *ref, uint32_t slot, const z52_asset_io_t *io,
                                uint8_t *out_buf, uint32_t out_cap, uint32_t *out_len, z52_zvl_header_t *out_hdr) {
    (void)ref; (void)slot; (void)io; (void)out_buf; (void)out_cap; (void)out_len; (void)out_hdr;
    return Z52_CUBE_ERR_OPEN;
}
int32_t z52_zvl_validate_and_decode(const uint8_t *raw, uint32_t raw_len, uint32_t expected_slot,
                                    z52_zvl_header_t *out_hdr, z52_video_3dlut_t *out_v3d) {
    if (!raw || raw_len != (uint32_t)Z52_ZVL_FILE_SIZE) return Z52_ASSET_ERR_FORMAT;
    const z52_zvl_header_t *h = (const z52_zvl_header_t *)raw;
    const z52_video_3dlut_t *v = (const z52_video_3dlut_t *)(raw + Z52_ZVL_HDR_SIZE);
    if (h->magic != Z52_ZVL_MAGIC || h->version != Z52_ZVL_VERSION ||
        v->magic != Z52_V3D_MAGIC || v->grid != Z52_V3D_GRID || v->c_hi <= v->c_lo) {
        return Z52_ASSET_ERR_FORMAT;
    }
    uint32_t calc = z52_crc32(v->y1d, sizeof(v->y1d) + sizeof(v->table));
    if (calc != v->crc32 || calc != h->va_crc32) return Z52_ASSET_ERR_VERIFY;
    if (out_hdr) *out_hdr = *h;
    if (out_v3d) {
        *out_v3d = *v;
        if (expected_slot >= 2u && expected_slot <= 16u) out_v3d->slot = expected_slot;
    }
    return Z52_CUBE_OK;
}

extern const z52_asset_mgr_desc_t z52_log_lut_mgr_desc;

static int send_evt(z52_view_stack_t *vs, uint32_t fw_evt, int16_t delta) {
    const z52_view_frame_t *top = z52_view_current(vs);
    assert(top != NULL);
    z52_ui_action_t act;
    assert(z52_view_normalize_fw_event(
        fw_evt, delta, vs->domain, vs->session_gen, top->page_gen, vs->bound_mount_gen, &act));
    return z52_view_dispatch_event(vs, &act, vs->bound_mount_gen);
}

int main(void) {
    char cbuf[64];

    /* ---- 1. Pending vs Active physical separation & consistent Resel/重选 ---- */
    assert(z52_setting_set_log_lut_slot(2u) == 1);
    assert(z52_setting_set_log_lut_witness(1u) == 1);

    /* Before first tick(): REC_PENDING -> mode MUST be 0, parent & Row 0 consistently show reselect */
    memset(g_mock_log_lut_state, 0, sizeof(g_mock_log_lut_state));
    g_mock_lang = FW_LANG_EN;
    assert(strcmp(z52_log_lut_menu_short_label(0u), "Resel") == 0);
    volatile z52_log_lut_state_t *st = z52_log_lut_state();
    assert(st->mode == 0u && st->pending_slot == 2u && st->recovery_state == Z52_LOG_REC_PENDING);
    assert(strcmp(z52_log_lut_panel_current_label(FW_LANG_EN, cbuf, sizeof(cbuf)), "Reselect") == 0);
    g_mock_lang = FW_LANG_ZH;
    assert(strcmp(z52_log_lut_menu_short_label(0u), "重选") == 0);
    assert(strcmp(z52_log_lut_panel_current_label(FW_LANG_ZH, cbuf, sizeof(cbuf)), "请重新选择") == 0);
    g_mock_lang = FW_LANG_EN;

    /* Cold boot with swapped/unconfirmed card -> RESELECT; SNOR untouched, DISP VA / LV / HUD OFF! */
    memset(g_mock_log_lut_state, 0, sizeof(g_mock_log_lut_state));
    g_recover_rc = Z52_ASSET_RECOVER_RESELECT;
    uint32_t saved_p4 = g_mock_p4;
    z52_log_lut_tick();
    assert(st->mode == 0u && st->pending_slot == 2u && st->recovery_state == Z52_LOG_REC_RESELECT);
    assert(g_mock_p4 == saved_p4);
    assert(g_mock_m1_passthrough == 0u && g_mock_m0_from_m1 == 0u && g_mock_lv_v3d == NULL);
    assert(g_mock_hud_state == Z52_LUT_HUD_STOCK);
    assert(strcmp(z52_log_lut_menu_short_label(0u), "Resel") == 0);
    assert(strcmp(z52_log_lut_panel_current_label(FW_LANG_EN, cbuf, sizeof(cbuf)), "Reselect") == 0);

    /* Cold boot with VERIFIED original card -> recovers S02, arms LV 3D LUT + DISP VA passthrough + HUD */
    memset(g_mock_log_lut_state, 0, sizeof(g_mock_log_lut_state));
    g_recover_rc = Z52_ASSET_RECOVER_OK;
    z52_log_lut_tick();
    assert(st->mode == 2u && st->pending_slot == 0u && st->recovery_state == Z52_LOG_REC_VERIFIED);
    assert(g_mock_m1_passthrough == 1u && g_mock_lv_v3d != NULL && g_mock_hud_state == Z52_LUT_HUD_SHOW_LUT);
    assert(strcmp(z52_log_lut_menu_short_label(2u), "ARRI") == 0);
    assert(strcmp(z52_log_lut_panel_current_label(FW_LANG_EN, cbuf, sizeof(cbuf)), "S02 ARRI LogC") == 0);

    /* ---- 2. False Color priority yield & HUD PNG override ---- */
    z52_png_select_req_t req = { 0u, 0u, Z52_PNG_VARIANT_SOLID };
    z52_png_select_res_t res;
    memset(&res, 0, sizeof(res));
    z52_log_lut_select_png(&req, &res);
    assert(res.replace == 1u && res.bypass_cache == 0u);
    const uint8_t *lut_png = res.png_data;

    /* Stock HUD state must NOT replace or force bypass_cache (z52_png_service owns cache coherence) */
    uint32_t saved_hud = g_mock_hud_state;
    g_mock_hud_state = Z52_LUT_HUD_STOCK;
    memset(&res, 0, sizeof(res));
    z52_log_lut_select_png(&req, &res);
    assert(res.replace == 0u && res.bypass_cache == 0u);
    g_mock_hud_state = saved_hud;

    g_mock_fc_active = 1;
    z52_log_lut_tick();
    assert(g_mock_m1_passthrough == 0u && g_mock_lv_v3d == NULL && g_mock_hud_state == Z52_LUT_HUD_SHOW_FC);
    memset(&res, 0, sizeof(res));
    z52_log_lut_select_png(&req, &res);
    assert(res.replace == 1u && res.png_data != lut_png);

    g_mock_fc_active = 0;
    z52_log_lut_tick();
    assert(g_mock_m1_passthrough == 1u && g_mock_lv_v3d != NULL && g_mock_hud_state == Z52_LUT_HUD_SHOW_LUT);

    /* ---- 3. Built-in S01 Rec.709 curve adaptation & zero card dependency ---- */
    assert(z52_log_lut_pick_slot(1u) == Z52_COMMIT_OK);
    assert(st->mode == 1u && st->recovery_state == Z52_LOG_REC_IDLE && g_mock_m0_from_m1 == 1u);
    assert(strcmp(z52_log_lut_menu_short_label(1u), "709") == 0);
    assert(strcmp(z52_log_lut_panel_current_label(FW_LANG_EN, cbuf, sizeof(cbuf)), "01: Rec.709") == 0);
    uint32_t crc_nlog = st->slot_crc[0];
    uint32_t uploads_before = st->hw_va_uploads;
    g_mock_baseline_tag = 1u; /* S-Log3 */
    z52_log_lut_tick();
    assert(st->slot_crc[0] != crc_nlog && st->hw_va_uploads > uploads_before);
    /* Eject BOTH cards + cold reboot -> S01 Rec.709 restores directly without any card! */
    g_mock_mgen_a = 2u;
    g_mock_mgen_b = 2u;
    memset(g_mock_log_lut_state, 0, sizeof(g_mock_log_lut_state));
    z52_log_lut_tick();
    assert(st->mode == 1u && st->recovery_state == Z52_LOG_REC_IDLE && g_mock_m0_from_m1 == 1u);
    assert(strcmp(z52_log_lut_menu_short_label(1u), "709") == 0);
    assert(strcmp(z52_log_lut_panel_current_label(FW_LANG_EN, cbuf, sizeof(cbuf)), "01: Rec.709") == 0);
    g_mock_mgen_a = 3u;
    g_mock_mgen_b = 3u;

    /* ---- 4. Browse volume priority & dual-card isolation + unified 2-row panel 4-layer nav ---- */
    z52_log_lut_mgr_desc.on_prepare_drive('A', g_mock_mgen_a);
    assert(z52_log_lut_pick_slot(2u) == Z52_COMMIT_OK);
    assert(st->active_drive == 'A' && st->mode == 2u);
    /* Empty slot 5 -> explicit Z52_COMMIT_ERR_REJECTED */
    assert(z52_log_lut_pick_slot(5u) == Z52_COMMIT_ERR_REJECTED);
    assert(st->last_select_err == Z52_ASSET_ERR_NOT_FOUND && st->mode == 2u);
    /* Replaced slot 2 -> explicit Z52_COMMIT_ERR_REJECTED + rescan_req */
    g_slot2_crc_override = 0xDEADBEEFu;
    assert(z52_log_lut_pick_slot(2u) == Z52_COMMIT_ERR_REJECTED);
    assert(st->last_select_err == Z52_ASSET_ERR_SLOT_CHANGED && st->rescan_req == 1u);
    g_slot2_crc_override = 0u;
    z52_log_lut_tick();
    assert(st->rescan_req == 0u);

    /* User switches to Card B in Manage -> active_drive stays A, selector honors managed_drive='B'! */
    z52_log_lut_mgr_desc.on_prepare_drive('B', g_mock_mgen_b);
    assert(st->active_drive == 'A' && st->managed_drive == 'B');
    assert(z52_log_lut_menu_get() == 0u);
    assert(z52_log_lut_mgr_desc.is_slot_in_use(2u, 'A') == 1);
    assert(z52_log_lut_mgr_desc.is_slot_in_use(2u, 'B') == 0);
    z52_log_lut_menu_open();
    assert(st->managed_drive == 'B' && st->active_drive == 'A');
    assert(strcmp(z52_log_lut_select_subtitle(FW_LANG_EN, cbuf, sizeof(cbuf)), "Card B") == 0);
    assert(strcmp(z52_log_lut_select_subtitle(FW_LANG_ZH, cbuf, sizeof(cbuf)), "B 卡") == 0);
    assert(strcmp(z52_log_lut_panel_current_label(FW_LANG_EN, cbuf, sizeof(cbuf)), "S02 ARRI LogC") == 0);
    assert(strcmp(z52_log_lut_menu_short_label(2u), "ARRI") == 0);

    /* Scratch lock held across import */
    z52_file_ref_t dummy_fref;
    z52_slot_ref_t dummy_sref;
    memset(&dummy_fref, 0, sizeof(dummy_fref));
    memset(&dummy_sref, 0, sizeof(dummy_sref));
    dummy_sref.slot = 3u; dummy_sref.drive = 'B';
    g_mock_scratch_lock = 1u;
    assert(z52_log_lut_mgr_desc.import_file(&dummy_fref, &dummy_sref, 0u) == Z52_ASSET_ERR_BUSY);
    g_mock_scratch_lock = 0u;
    g_import_saw_lock_held = 0;
    assert(z52_log_lut_mgr_desc.import_file(&dummy_fref, &dummy_sref, 0u) == Z52_ASSET_ERR_NOT_FOUND);
    assert(g_import_saw_lock_held == 1 && g_mock_scratch_lock == 0u);

    /* ViewStack 2-row Panel -> Select List (with Card B subtitle) & Manage 4-layer round-trip */
    z52_ui_mem_t *uim = z52_ui_mem();
    assert(z52_ui_mem_init(uim, g_mock_ui_pool, 32768u, 16384u, 16384u) == Z52_UI_MEM_OK);
    static const z52_widget_list_t k_list_cfg = {
        .title            = { "选择视频 LUT", "Select Video LUT" },
        .capacity         = 17u,
        .get_value        = z52_log_lut_menu_get,
        .on_pick          = z52_log_lut_select_slot,
        .on_open          = z52_log_lut_menu_open,
        .get_option_label = z52_log_lut_menu_option_label,
        .get_short_label  = z52_log_lut_menu_short_label,
        .get_subtitle     = z52_log_lut_select_subtitle,
    };
    static const z52_page_binding_t k_list_bind = {
        .page = &k_z52_widget_list_page.base, .config = &k_list_cfg,
        .feature_id = 2u, .page_id = 201u, .commit_nav = Z52_NAV_POP, .flags = 0u,
    };
    static const z52_widget_asset_mgr_t k_mgr_cfg = {
        .title     = { "管理视频 LUT", "Manage Video LUT" },
        .desc      = &z52_log_lut_mgr_desc,
        .browse_io = &k_mock_bio,
    };
    static const z52_page_binding_t k_mgr_bind = {
        .page = &k_z52_widget_am_home_page.base, .config = &k_mgr_cfg,
        .feature_id = 2u, .page_id = 202u, .commit_nav = Z52_NAV_STAY,
        .flags = Z52_BIND_F_CARD_BOUND | Z52_BIND_F_USES_UI_POOL,
    };
    static const z52_panel_row_desc_t k_panel_rows[2] = {
        {
            .row_id = 1u, .label = { "当前 LUT", "Current LUT" }, .kind = Z52_PANEL_ROW_SUBPAGE,
            .get_value_label = z52_log_lut_panel_current_label, .sub_binding = &k_list_bind,
        },
        {
            .row_id = 2u, .label = { "管理 LUT", "Manage LUT" }, .kind = Z52_PANEL_ROW_SUBPAGE,
            .sub_binding = &k_mgr_bind,
        },
    };
    static const z52_widget_panel_t k_panel_cfg = {
        .title = { "视频 Log LUT", "Video Log LUT" }, .rows = k_panel_rows, .row_count = 2u,
        .get_value = z52_log_lut_menu_get, .get_short_label = z52_log_lut_menu_short_label,
    };
    static const z52_page_binding_t k_panel_bind = {
        .page = &k_z52_widget_panel_page.base, .config = &k_panel_cfg,
        .feature_id = 2u, .page_id = 200u, .commit_nav = Z52_NAV_STAY, .flags = Z52_BIND_F_USES_UI_POOL,
    };

    z52_view_stack_t *vs = z52_ui_view_stack();
    z52_view_stack_init(vs, 1u, 'A', g_mock_mgen_a, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, uim);
    assert(z52_view_push(vs, &k_panel_bind, 0u) == Z52_VIEW_OK);
    assert(vs->depth == 1u);
    /* Row 0 -> Select List (Card B subtitle) -> pick Card B S02 (row 2: 0=OFF, 1=Rec.709, 2=S02) */
    vs->frames[0].row = 0u;
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 2u);
    z52_ui_view_snapshot_t snap;
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert(snap.subtitle != NULL && strcmp(snap.subtitle, "Card B") == 0);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
    assert(snap.subtitle != NULL && strcmp(snap.subtitle, "B 卡") == 0);
    vs->frames[1].row = 2u; /* S02 on Card B */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 1u && st->active_drive == 'B' && st->mode == 2u);
    assert(strcmp(z52_log_lut_panel_current_label(FW_LANG_EN, cbuf, sizeof(cbuf)), "S02 CardB Cine") == 0);
    /* Row 1 -> 4-layer Manage flow -> back to Panel Row 1 */
    vs->frames[0].row = 1u;
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED); /* depth 2: Manage Home */
    assert(vs->depth == 2u);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED); /* depth 3: FilePicker */
    assert(vs->depth == 3u);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED); /* depth 4: Import Slots */
    assert(vs->depth == 4u);
    assert(send_evt(vs, Z52_FW_EVT_BACK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(send_evt(vs, Z52_FW_EVT_BACK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(send_evt(vs, Z52_FW_EVT_BACK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 1u && vs->frames[0].row == 1u);
    z52_view_reset(vs, Z52_VIEW_RESET_NORMAL);
    assert(vs->depth == 0u && z52_ui_mem_page_used(uim) == 0u);

    /* ---- 5. Dual-card Card-B hot-eject TOCTOU real-time invalidation (NO tick() called!) ---- */
    assert(st->active_drive == 'B' && st->mode == 2u && st->recovery_state == Z52_LOG_REC_VERIFIED);
    assert(g_mock_m1_passthrough == 1u && g_mock_lv_v3d != NULL && g_mock_hud_state == Z52_LUT_HUD_SHOW_LUT);
    g_mock_mgen_b = 4u; /* Hot-eject Card B while Card A stays mounted (mgen=3) */
    assert(strcmp(z52_log_lut_menu_short_label(2u), "Resel") == 0);
    assert(st->mode == 0u && st->pending_slot == 2u && st->recovery_state == Z52_LOG_REC_RESELECT);
    assert(st->active_drive == 0u && g_mock_m1_passthrough == 0u && g_mock_lv_v3d == NULL);
    assert(g_mock_hud_state == Z52_LUT_HUD_STOCK);
    assert(strcmp(z52_log_lut_panel_current_label(FW_LANG_EN, cbuf, sizeof(cbuf)), "Reselect") == 0);
    g_mock_lang = FW_LANG_ZH;
    assert(strcmp(z52_log_lut_menu_short_label(0u), "重选") == 0);
    assert(strcmp(z52_log_lut_panel_current_label(FW_LANG_ZH, cbuf, sizeof(cbuf)), "请重新选择") == 0);

    printf("HOST_LOG_LUT_C7_PHASE3C_OK\n");
    return 0;
}
""",
                encoding="utf-8",
            )

            run_res = compile_and_run_host_c(
                self,
                [
                    RUNTIME_DIR / "services" / "z52_crc32.c",
                    RUNTIME_DIR / "services" / "z52_str.c",
                    RUNTIME_DIR / "services" / "z52_file_browse.c",
                    RUNTIME_DIR / "ui" / "z52_ui_kit.c",
                    RUNTIME_DIR / "ui" / "z52_ui_memory.c",
                    RUNTIME_DIR / "ui" / "z52_view_stack.c",
                    RUNTIME_DIR / "ui" / "z52_widgets.c",
                    RUNTIME_DIR / "ui" / "widgets" / "panel.c",
                    RUNTIME_DIR / "ui" / "widgets" / "list.c",
                    RUNTIME_DIR / "ui" / "widgets" / "file_picker.c",
                    RUNTIME_DIR / "ui" / "widgets" / "asset_mgr.c",
                    RUNTIME_DIR / "ui" / "widgets" / "confirm.c",
                    LOG_LUT_DIR / "z52_log_lut.c",
                    harness_c,
                ],
                include_dirs=[
                    mock_inc,
                    RUNTIME_DIR / "core",
                    RUNTIME_DIR / "services",
                    RUNTIME_DIR / "drivers",
                    RUNTIME_DIR / "ui",
                    RUNTIME_DIR / "codecs",
                    LOG_LUT_DIR,
                ],
                extra_flags=("-Wall", "-Wextra", "-Werror", "-DZ52_I18N_HOST_TEST", "-DZ52_FILE_BROWSE_HOST_STANDALONE"),
                work_dir=td_path,
                include_runtime=False,
                include_fw=False,
                exe_name="harness_log_lut",
            )
            self.assertIn("HOST_LOG_LUT_C7_PHASE3C_OK", run_res.stdout)

    def test_real_asset_svc_and_card_cfg_zero_cfg_mutation_on_rejected_slot(self) -> None:
        """Link REAL z52_asset_svc.c + z52_card_cfg.c + z52_cube_fit_video.c + z52_log_lut.c.
        Verify rejected replaced/malformed .ZVL slots return Z52_COMMIT_ERR_REJECTED with ZERO
        CFG0.BIN/CFG1.BIN mutation, original valid slot recovers cleanly after cold reboot,
        dual-card B-card hot-eject immediately transitions to RESELECT, and S01 builtin survives."""
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            mock_inc = td_path / "mock_inc"
            mock_inc.mkdir()

            (mock_inc / "z52_ram_slots.h").write_text(
                r"""
#ifndef Z52_RAM_SLOTS_H
#define Z52_RAM_SLOTS_H
#include <stdint.h>
extern uint8_t g_mock_log_lut_state[1024];
extern uint8_t g_mock_isp_mipu_dummy[4096];
extern uint8_t g_mock_asset_svc_ram[2048];
extern uint8_t g_mock_card_cfg_ram[2048];
extern uint8_t g_mock_file_browse_ram[256];
#define Z52_RAM_LOG_LUT_VA       ((uint64_t)(uintptr_t)g_mock_log_lut_state)
#define Z52_RAM_LOG_LUT_SIZE     1024u
#define Z52_RAM_ISP_MIPU_VA      ((uint64_t)(uintptr_t)g_mock_isp_mipu_dummy)
#define Z52_RAM_ISP_MIPU_SIZE    4096u
#define Z52_RAM_ASSET_SVC_VA     ((uint64_t)(uintptr_t)g_mock_asset_svc_ram)
#define Z52_RAM_ASSET_SVC_SIZE   2048u
#define Z52_RAM_CARD_CFG_VA      ((uint64_t)(uintptr_t)g_mock_card_cfg_ram)
#define Z52_RAM_CARD_CFG_SIZE    2048u
#define Z52_RAM_FILE_BROWSE_VA   ((uint64_t)(uintptr_t)g_mock_file_browse_ram)
#define Z52_RAM_FILE_BROWSE_SIZE 256u
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_memory_map_gen.h").write_text(
                r"""
#ifndef Z52_MEMORY_MAP_GEN_H
#define Z52_MEMORY_MAP_GEN_H
#include <stdint.h>
extern uint8_t g_mock_ui_ram[0x4000];
extern uint8_t g_mock_lut_pool[0x40000];
extern uint32_t g_mock_scratch_lock;
extern uint8_t g_mock_qsd_staging[128];
extern uint8_t g_mock_qsd_vfs[2112];
extern uint8_t g_mock_loader_buf[4096];
#define Z52_UI_SHARED_RAM_VA      ((uint64_t)(uintptr_t)g_mock_ui_ram)
#define Z52_UI_SHARED_RAM_SIZE    0x4000u
#define Z52_LUT_POOL_VA           ((uint64_t)(uintptr_t)g_mock_lut_pool)
#define Z52_LUT_POOL_HOST_DYNAMIC 1
#define Z52_STATE_RAM_VA          ((uint64_t)(uintptr_t)&g_mock_scratch_lock - 0x98ULL)
#define Z52_QEMU_STAGING_VA       ((uint64_t)(uintptr_t)g_mock_qsd_staging)
#define Z52_QEMU_VFS_VA           ((uint64_t)(uintptr_t)g_mock_qsd_vfs)
#define Z52_RAM_LOADER_VA         ((uint64_t)(uintptr_t)g_mock_loader_buf)
#define Z52_MM_UI_POOL_PAGE_ARENA_SIZE 0x8000u
#define Z52_MM_UI_POOL_OBJ_BLOCK_SIZE  0x4000u
#define Z52_MM_UI_POOL_DRAW_BATCH_SIZE 0x4000u
#define FW_DRAM_BASE                   0x0ULL
#define FW_DRAM_LIMIT                  0xFFFFFFFFFFFFFF00ULL
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_fw_addrs_gen.h").write_text("#ifndef Z52_FW_ADDRS_GEN_H\n#define Z52_FW_ADDRS_GEN_H\n#endif\n", encoding="utf-8")
            (mock_inc / "z52_disp_va_addrs.h").write_text("#ifndef Z52_DISP_VA_ADDRS_H\n#define Z52_DISP_VA_ADDRS_H\n#endif\n", encoding="utf-8")
            (mock_inc / "z52_isp_mipu_addrs.h").write_text((FW_DIR / "z52_isp_mipu_addrs.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock_inc / "z52_hud_addrs.h").write_text((FW_DIR / "z52_hud_addrs.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock_inc / "z52_png_service.h").write_text((RUNTIME_DIR / "drivers" / "z52_png_service.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock_inc / "fw_api.h").write_text(
                r"""
#ifndef FW_API_H
#define FW_API_H
#include <stdint.h>
#include <stddef.h>
#include "z52_memory_map_gen.h"
#include "z52_ram_slots.h"
#define FW_LANG_EN 1u
#define FW_LANG_ZH 8u
extern uint32_t g_mock_p1, g_mock_p2, g_mock_p3, g_mock_p4, g_mock_p5;
extern uint32_t g_mock_shoot_mode, g_mock_disp_va_state, g_mock_hdr_disp, g_mock_rec_state;
#define FW_PERSIST_WORD_VA     ((uint64_t)(uintptr_t)&g_mock_p1)
#define FW_PERSIST_WORD2_VA    ((uint64_t)(uintptr_t)&g_mock_p2)
#define FW_PERSIST_WORD3_VA    ((uint64_t)(uintptr_t)&g_mock_p3)
#define FW_PERSIST_WORD4_VA    ((uint64_t)(uintptr_t)&g_mock_p4)
#define FW_PERSIST_WORD5_VA    ((uint64_t)(uintptr_t)&g_mock_p5)
#define FW_SHOOT_MODE_VA       ((uint64_t)(uintptr_t)&g_mock_shoot_mode)
#define FW_DISP_VA_STATE_VA    ((uint64_t)(uintptr_t)&g_mock_disp_va_state)
#define FW_HDR_DISP_VA         ((uint64_t)(uintptr_t)&g_mock_hdr_disp)
#define FW_MOVIE_REC_STATE_VA  ((uint64_t)(uintptr_t)&g_mock_rec_state)
#define FW_REC_ACTIVE_VA       ((uint64_t)(uintptr_t)&g_mock_rec_state)
#define FW_SD_MOUNT_A_VA       0ULL
#define FW_SD_MOUNT_B_VA       0ULL
#define FW_FS_O_RDONLY         0x000u
#define FW_FS_O_WRONLY         0x001u
#define FW_FS_O_CREAT          0x100u
#define FW_FS_O_CREAT_WRONLY   0x101u
#define FW_FS_O_TRUNC          0x200u
#define FW_FS_O_REPLACE        0x301u
#define FW_FS_ATTR_NONE        0x00u
#define FW_FS_ATTR_READONLY    0x01u
#define FW_FS_ATTR_SUBDIR      0x10u
#define FW_FS_ATTR_ARCHIVE     0x20u
#define FW_FS_DIR_ATTR_ALL     0x37u
#define FW_FS_STAT_BUF_SIZE    0x240u
#define FW_FS_ENTRY_LFN_OFF    0x0Eu
#define FW_FS_ENTRY_ATTR_OFF   0x20Eu
#define FW_FS_STAT_SIZE_LO_OFF 0x218u
#define FW_FS_STAT_SIZE_HI_OFF 0x21Cu
#define FW_FS_REL_PATH_MAX     127u
int32_t  fw_fs_open(const char *path, uint32_t flags, uint32_t mode);
int32_t  fw_fs_read(int32_t fd, void *buf, uint32_t len, uint32_t *out_got);
int32_t  fw_fs_write(int32_t fd, const void *buf, uint32_t len, uint32_t *out_written);
int32_t  fw_fs_close(int32_t fd);
int32_t  fw_fs_stat(const char *path, void *st_out);
int32_t  fw_fs_rename(const char *old_p, const char *new_p);
int32_t  fw_fs_unlink(const char *path);
int32_t  fw_fs_mkdir(const char *path, uint32_t mode);
int32_t  fw_fs_dir_exists(const char *path);
int32_t  fw_fs_get_free_space(const char *root, uint64_t *out_free);
int32_t  fw_fs_enum_dir(const char *dir, uint32_t attr, int32_t (*cb)(const void *));
static inline void fw_save_settings(void) {}
static inline void fw_settings_save(void) {}
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "fw_platform_backend.h").write_text(
                r"""
#ifndef FW_PLATFORM_BACKEND_H
#define FW_PLATFORM_BACKEND_H
#include <stdint.h>
static inline uint32_t fw_be_manageable_drive_count(void) { return 2u; }
static inline char     fw_be_manageable_drive_at(uint32_t i) { return (i == 0u) ? 'A' : 'B'; }
static inline int      fw_be_sd_read_cid(char drive, uint8_t out_cid[16]) {
    uint8_t tag = (drive == 'B' || drive == 'b') ? 0x5Bu : 0xA5u;
    for (int i = 0; i < 16; i++) out_cid[i] = (uint8_t)(tag ^ (uint8_t)i);
    return 1;
}
static inline int      fw_be_fs_get_free_bytes(char drive, uint64_t *out_free) {
    (void)drive;
    if (out_free) *out_free = 1024ULL * 1024ULL * 64ULL;
    return 1;
}
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_mem.h").write_text(
                r"""
#ifndef Z52_MEM_H
#define Z52_MEM_H
#include <stddef.h>
#include <stdint.h>
static inline void z52_mem_wmb(void) { __atomic_thread_fence(__ATOMIC_RELEASE); }
static inline void z52_mem_mb(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline uint64_t z52_mem_now_us(void) { return 1000ULL; }
static inline void z52_mem_zero(void *d, size_t n) {
    uint8_t *p = (uint8_t *)d;
    for (size_t i = 0; i < n; i++) p[i] = 0u;
}
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_ram.h").write_text(
                r"""
#ifndef Z52_RAM_H
#define Z52_RAM_H
#include <stdint.h>
#include "z52_memory_map_gen.h"
#include "z52_ram_slots.h"
typedef struct { uint32_t valid; uint32_t last_payload; uint32_t save_count; } z52_persist_state_t;
typedef struct { uint32_t active_mask; } z52_osd_state_t;
typedef struct { uint32_t lut_gen; } z52_lv_pipe_ctrl_t;
typedef struct { z52_persist_state_t persist; z52_osd_state_t osd; z52_lv_pipe_ctrl_t lv; } z52_core_ram_t;
extern z52_core_ram_t g_mock_core_ram;
static inline volatile z52_core_ram_t *z52_core_ram(void) { return &g_mock_core_ram; }
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_gate.h").write_text(
                r"""
#ifndef Z52_GATE_H
#define Z52_GATE_H
#include <stdint.h>
#define Z52_FEAT_LOG_LUT (1u << 2)
static inline int z52_feature_enabled(uint32_t bit) { (void)bit; return 1; }
static inline void z52_gate_arm_from_menu(void) {}
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_osd.h").write_text(
                "#ifndef Z52_OSD_H\n#define Z52_OSD_H\n"
                "#define Z52_OSD_OWNER_FC      (1u << 0)\n"
                "#define Z52_OSD_OWNER_LOG_LUT (1u << 1)\n"
                "#endif\n",
                encoding="utf-8",
            )
            (mock_inc / "z52_cam_state.h").write_text(
                r"""
#ifndef Z52_CAM_STATE_H
#define Z52_CAM_STATE_H
#include <stdint.h>
extern uint32_t g_mock_shoot_mode, g_mock_disp_va_state, g_mock_hdr_disp;
static inline int z52_cam_is_video_mode(void) { return g_mock_shoot_mode == 1u; }
static inline uint32_t z52_cam_disp_state(void) { return g_mock_disp_va_state; }
static inline int z52_cam_is_hdr_disp(void) { return g_mock_hdr_disp != 0u; }
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_disp_va.h").write_text(
                r"""
#ifndef Z52_DISP_VA_H
#define Z52_DISP_VA_H
#include <stdint.h>
#define Z52_DISP_VA_M0_OWNER_VIDEO_SDR 1u
#define Z52_LUT_HUD_STOCK              0u
#define Z52_LUT_HUD_SHOW_LUT           1u
#define Z52_LUT_HUD_SHOW_FC            2u
extern uint32_t g_mock_m1_passthrough, g_mock_m0_from_m1, g_mock_hud_state;
static inline uint32_t z52_disp_va_get_baseline_tag(void) { return 0u; }
static inline uint32_t z52_disp_va_is_video_log_tone(void) { return 1u; }
static inline void z52_disp_va_set_m1_passthrough(void) { g_mock_m1_passthrough = 1u; }
static inline void z52_disp_va_clear_m1_custom(void) { g_mock_m1_passthrough = 0u; }
static inline void z52_disp_va_set_m0_from_m1_baseline(uint32_t o) { (void)o; g_mock_m0_from_m1 = 1u; }
static inline void z52_disp_va_clear_m0_custom(uint32_t o) { (void)o; g_mock_m0_from_m1 = 0u; }
static inline void z52_disp_va_set_lut_hud_state(uint32_t s) { g_mock_hud_state = s; }
static inline uint32_t z52_disp_va_get_lut_hud_state(void) { return g_mock_hud_state; }
static inline void z52_disp_va_set_lut_hud_forced(uint32_t f) { (void)f; }
static inline uint32_t z52_disp_va_get_lut_hud_forced(void) { return 0u; }
static inline uint32_t z52_disp_va_consume_lut_hud_dirty(void) { return 0u; }
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_lut_io.h").write_text((RUNTIME_DIR / "services" / "z52_lut_io.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock_inc / "z52_lv_pipe.h").write_text(
                r"""
#ifndef Z52_LV_PIPE_H
#define Z52_LV_PIPE_H
#include <stdint.h>
#include "z52_ram.h"
#include "z52_lut_io.h"
typedef struct { uint32_t log_lut_frames; } z52_lv_pipe_stats_t;
extern const z52_video_3dlut_t *g_mock_lv_v3d;
static inline void z52_lv_pipe_get_stats(z52_lv_pipe_stats_t *st) { st->log_lut_frames = 0u; }
static inline uint32_t z52_lv_pipe_bump_lut_gen(void) { return ++z52_core_ram()->lv.lut_gen; }
static inline int z52_lv_pipe_fc_active(void) { return 0; }
static inline int z52_lv_pipe_set_video_3dlut(const z52_video_3dlut_t *lut) { g_mock_lv_v3d = lut; return 1; }
static inline void z52_lv_pipe_clear_video_3dlut(void) { g_mock_lv_v3d = NULL; }
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_mp_disp.h").write_text(
                r"""
#ifndef Z52_MP_DISP_H
#define Z52_MP_DISP_H
static inline int z52_mp_disp_set_pb_lut_owner(int enable) { (void)enable; return 1; }
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_loader.h").write_text(
                r"""
#ifndef Z52_LOADER_H
#define Z52_LOADER_H
#include <stdint.h>
#define Z52_LOADER_MAGIC 0x4C443532u
typedef struct { uint32_t magic; uint32_t loaded; } z52_loader_st_t;
typedef struct {
    z52_loader_st_t st;
    uint32_t patch_drive;
    uint32_t patch_mount_gen;
} z52_loader_ram_t;
extern uint8_t g_mock_loader_buf[4096];
static inline volatile z52_loader_ram_t *z52_loader_ram(void) {
    return (volatile z52_loader_ram_t *)(void *)g_mock_loader_buf;
}
#endif
""",
                encoding="utf-8",
            )
            generate_settings_header(
                collect_and_validate_settings([LogFeature(), VideoLogLutFeature()], target=Z52_C120_PROFILE),
                mock_inc / "z52_settings_gen.h",
            )
            (mock_inc / "z52_settings.h").write_text((RUNTIME_DIR / "services" / "z52_settings.h").read_text(encoding="utf-8"), encoding="utf-8")

            harness_c = td_path / "harness_real_cfg.c"
            harness_c.write_text(
                r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "z52_log_lut.h"
#include "z52_asset_svc.h"
#include "z52_card_cfg.h"
#include "z52_crc32.h"
#include "z52_cube_fit.h"
#include "z52_disp_va.h"
#include "z52_fs.h"
#include "z52_loader.h"
#include "z52_lv_pipe.h"
#include "z52_persist.h"
#include "z52_settings.h"
#include "z52_str.h"
#include "z52_ui_kit.h"

uint32_t g_mock_p1 = 0u, g_mock_p2 = 0u, g_mock_p3 = 0u, g_mock_p4 = 0u, g_mock_p5 = 0u;
uint32_t g_mock_mgen_a = 3u, g_mock_mgen_b = 5u;
uint32_t g_mock_shoot_mode = 1u, g_mock_disp_va_state = 1u, g_mock_hdr_disp = 0u, g_mock_rec_state = 0u;
uint32_t g_mock_m1_passthrough = 0u, g_mock_m0_from_m1 = 0u, g_mock_hud_state = 0u;
const z52_video_3dlut_t *g_mock_lv_v3d = NULL;
uint32_t g_mock_scratch_lock = 0u;
uint8_t  g_mock_ui_ram[0x4000];
uint8_t  g_mock_log_lut_state[1024];
uint8_t  g_mock_isp_mipu_dummy[4096];
uint8_t  g_mock_asset_svc_ram[2048];
uint8_t  g_mock_card_cfg_ram[2048];
uint8_t  g_mock_file_browse_ram[256];
uint8_t  g_mock_lut_pool[0x40000];
uint8_t  g_mock_qsd_staging[128];
uint8_t  g_mock_qsd_vfs[2112];
uint8_t  g_mock_loader_buf[4096];
z52_core_ram_t g_mock_core_ram;

uint32_t z52_ui_effective_lang(void) { return FW_LANG_EN; }
int  z52_persist_read_raw(uint16_t *out) { return z52_persist_word_read_raw(FW_PERSIST_WORD_VA, out); }
void z52_persist_set_field(uint32_t shift, uint32_t mask, uint32_t val) {
    z52_persist_word_set_field(FW_PERSIST_WORD_VA, shift, mask, val);
}

/* ---- In-memory FAT store (24 KiB per file to hold 20,036 B .ZVL v3 binaries) ---- */
typedef struct {
    int      used;
    char     path[128];
    uint8_t  data[24576];
    uint32_t len;
} mem_file_t;

static mem_file_t g_files[16];
typedef struct { int used; int idx; uint32_t pos; uint32_t flags; } mem_fd_t;
static mem_fd_t g_fds[16];

static int ci_eq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = (*a >= 'a' && *a <= 'z') ? (char)(*a - 32) : *a;
        char cb = (*b >= 'a' && *b <= 'z') ? (char)(*b - 32) : *b;
        if (ca == '/') ca = '\\';
        if (cb == '/') cb = '\\';
        if (ca != cb) return 0;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0');
}

static int find_file(const char *path) {
    for (int i = 0; i < 16; i++) {
        if (g_files[i].used && ci_eq(g_files[i].path, path)) return i;
    }
    return -1;
}

static int put_file(const char *path, const void *data, uint32_t len) {
    int idx = find_file(path);
    if (idx < 0) {
        for (int i = 0; i < 16; i++) {
            if (!g_files[i].used) { idx = i; break; }
        }
    }
    assert(idx >= 0 && len <= sizeof(g_files[0].data));
    g_files[idx].used = 1;
    strncpy(g_files[idx].path, path, sizeof(g_files[idx].path) - 1u);
    g_files[idx].path[sizeof(g_files[idx].path) - 1u] = '\0';
    memcpy(g_files[idx].data, data, len);
    g_files[idx].len = len;
    return idx;
}

int32_t fw_fs_open(const char *path, uint32_t flags, uint32_t mode) {
    (void)mode;
    int fi = find_file(path);
    if (fi < 0) {
        if ((flags & FW_FS_O_CREAT) == 0u) return -1;
        fi = put_file(path, "", 0u);
    } else if ((flags & FW_FS_O_TRUNC) != 0u) {
        g_files[fi].len = 0u;
    }
    for (int i = 1; i < 16; i++) {
        if (!g_fds[i].used) {
            g_fds[i].used = 1;
            g_fds[i].idx = fi;
            g_fds[i].pos = 0u;
            g_fds[i].flags = flags;
            return i;
        }
    }
    return -1;
}
int32_t fw_fs_read(int32_t fd, void *buf, uint32_t len, uint32_t *out_got) {
    if (fd <= 0 || fd >= 16 || !g_fds[fd].used) return -1;
    mem_file_t *f = &g_files[g_fds[fd].idx];
    uint32_t rem = (g_fds[fd].pos < f->len) ? (f->len - g_fds[fd].pos) : 0u;
    uint32_t n = (len < rem) ? len : rem;
    if (n) memcpy(buf, f->data + g_fds[fd].pos, n);
    g_fds[fd].pos += n;
    if (out_got) *out_got = n;
    return 0;
}
int32_t fw_fs_write(int32_t fd, const void *buf, uint32_t len, uint32_t *out_written) {
    if (fd <= 0 || fd >= 16 || !g_fds[fd].used) return -1;
    mem_file_t *f = &g_files[g_fds[fd].idx];
    if (g_fds[fd].pos + len > sizeof(f->data)) return -1;
    memcpy(f->data + g_fds[fd].pos, buf, len);
    g_fds[fd].pos += len;
    if (g_fds[fd].pos > f->len) f->len = g_fds[fd].pos;
    if (out_written) *out_written = len;
    return 0;
}
int32_t fw_fs_close(int32_t fd) {
    if (fd <= 0 || fd >= 16 || !g_fds[fd].used) return -1;
    g_fds[fd].used = 0;
    return 0;
}
int32_t fw_fs_stat(const char *path, void *st_out) {
    int fi = find_file(path);
    if (fi < 0) return -1;
    if (st_out) {
        uint8_t *b = (uint8_t *)st_out;
        memset(b, 0, FW_FS_STAT_BUF_SIZE);
        uint32_t sz = g_files[fi].len;
        memcpy(b + FW_FS_STAT_SIZE_LO_OFF, &sz, 4u);
    }
    return 0;
}
int32_t fw_fs_rename(const char *old_p, const char *new_p) {
    int fi = find_file(old_p);
    if (fi < 0) return -1;
    int dst = find_file(new_p);
    if (dst >= 0 && dst != fi) g_files[dst].used = 0;
    strncpy(g_files[fi].path, new_p, sizeof(g_files[fi].path) - 1u);
    return 0;
}
int32_t fw_fs_unlink(const char *path) {
    int fi = find_file(path);
    if (fi < 0) return -1;
    g_files[fi].used = 0;
    return 0;
}
int32_t fw_fs_mkdir(const char *path, uint32_t mode) { (void)path; (void)mode; return 0; }
int32_t fw_fs_dir_exists(const char *path) { (void)path; return 0; }
int32_t fw_fs_get_free_space(const char *root, uint64_t *out_free) {
    (void)root;
    if (out_free) *out_free = 1024ULL * 1024ULL * 64ULL;
    return 0;
}
int32_t fw_fs_enum_dir(const char *dir, uint32_t attr, int32_t (*cb)(const void *)) {
    (void)dir; (void)attr; (void)cb; return 0;
}

void z52_fs_dcache_clean(const void *buf, uint32_t len) { (void)buf; (void)len; }
void z52_fs_dcache_inv(void *buf, uint32_t len) { (void)buf; (void)len; }
int  z52_fs_is_mounted(void) { return ((g_mock_mgen_a & 1u) != 0u || (g_mock_mgen_b & 1u) != 0u) ? 1 : 0; }
uint32_t z52_fs_mount_gen(char drive) {
    if (drive == 'A' || drive == 'a') return g_mock_mgen_a;
    if (drive == 'B' || drive == 'b') return g_mock_mgen_b;
    return 0u;
}
int32_t z52_fs_mkdir(const char *rel_dir, char drive) { (void)rel_dir; (void)drive; return Z52_FS_OK; }
int32_t z52_fs_mkdir_p(const char *rel_dir, char drive) { (void)rel_dir; (void)drive; return Z52_FS_OK; }
int32_t z52_fs_read_file_gen(char drive, uint32_t expected_gen, const char *rel_path,
                             void *dst, uint32_t max_len, uint32_t *out_len) {
    if (z52_fs_mount_gen(drive) != expected_gen || (expected_gen & 1u) == 0u) return Z52_FS_ERR_STALE_MOUNT;
    char p[128]; p[0] = drive; p[1] = ':'; p[2] = '\\'; p[3] = '\0';
    z52_strlcat(p, rel_path, sizeof(p));
    int32_t fd = fw_fs_open(p, FW_FS_O_RDONLY, 0u);
    if (fd < 0) return Z52_FS_ERR_OPEN;
    uint32_t got = 0u;
    int32_t rc = fw_fs_read(fd, dst, max_len, &got);
    (void)fw_fs_close(fd);
    if (rc != 0) return Z52_FS_ERR_READ;
    if (out_len) *out_len = got;
    return Z52_FS_OK;
}
int32_t z52_fs_write_file_gen(char drive, uint32_t expected_gen, const char *rel_path,
                              const void *src, uint32_t len) {
    if (z52_fs_mount_gen(drive) != expected_gen || (expected_gen & 1u) == 0u) return Z52_FS_ERR_STALE_MOUNT;
    char p[128]; p[0] = drive; p[1] = ':'; p[2] = '\\'; p[3] = '\0';
    z52_strlcat(p, rel_path, sizeof(p));
    int32_t fd = fw_fs_open(p, FW_FS_O_REPLACE, FW_FS_ATTR_ARCHIVE);
    if (fd < 0) return Z52_FS_ERR_OPEN;
    uint32_t wr = 0u;
    int32_t rc = fw_fs_write(fd, src, len, &wr);
    (void)fw_fs_close(fd);
    return (rc == 0 && wr == len) ? Z52_FS_OK : Z52_FS_ERR_WRITE;
}

/* Build a real 20,036 B .ZVL v3 binary */
static void make_zvl(
    uint8_t out[Z52_ZVL_FILE_SIZE], uint32_t slot,
    const char *name, const char *short_name, uint8_t y_bias, int corrupt_crc, int bad_range) {
    memset(out, 0, Z52_ZVL_FILE_SIZE);
    z52_zvl_header_t *h = (z52_zvl_header_t *)(void *)out;
    z52_video_3dlut_t *v = (z52_video_3dlut_t *)(void *)(out + Z52_ZVL_HDR_SIZE);
    v->magic = Z52_V3D_MAGIC;
    v->grid  = Z52_V3D_GRID;
    v->c_lo  = bad_range ? 200u : Z52_V3D_LOG_C_LO;
    v->c_hi  = bad_range ? 100u : Z52_V3D_LOG_C_HI;
    v->slot  = slot;
    for (uint32_t i = 0u; i < 256u; i++) v->y1d[i] = (uint8_t)((i + y_bias) & 0xFFu);
    for (uint32_t i = 0u; i < Z52_V3D_ENTRIES; i++) {
        v->table[i][0] = 128u;
        v->table[i][1] = 128u;
        v->table[i][2] = 128u;
        v->table[i][3] = 0u;
    }
    v->crc32 = z52_crc32(v->y1d, sizeof(v->y1d) + sizeof(v->table));
    if (corrupt_crc) v->crc32 ^= 0x1u;
    h->magic = Z52_ZVL_MAGIC;
    h->version = Z52_ZVL_VERSION;
    h->cube_size = 17u;
    h->va_crc32 = v->crc32;
    strncpy(h->name, name, sizeof(h->name) - 1u);
    strncpy(h->short_name, short_name, sizeof(h->short_name) - 1u);
}

extern const z52_asset_mgr_desc_t z52_log_lut_mgr_desc;

int main(void) {
    z52_loader_ram_t *lram = (z52_loader_ram_t *)(void *)g_mock_loader_buf;
    lram->st.magic = Z52_LOADER_MAGIC;
    lram->st.loaded = 1u;
    lram->patch_drive = 'A';
    lram->patch_mount_gen = g_mock_mgen_a;

    static uint8_t zvl2_a[Z52_ZVL_FILE_SIZE], zvl3_a[Z52_ZVL_FILE_SIZE];
    static uint8_t zvl3_rep[Z52_ZVL_FILE_SIZE], zvl3_bad_fmt[Z52_ZVL_FILE_SIZE], zvl3_bad_crc[Z52_ZVL_FILE_SIZE];
    static uint8_t zvl2_b[Z52_ZVL_FILE_SIZE];

    make_zvl(zvl2_a,       2u, "Kodak 2383", "Kodak",  11u, 0, 0);
    make_zvl(zvl3_a,       3u, "Fuji Eterna", "Fuji",  22u, 0, 0);
    make_zvl(zvl3_rep,     3u, "Evil Rep",   "Evil",   33u, 0, 0);
    make_zvl(zvl3_bad_fmt, 3u, "Bad Range",  "BadR",   44u, 0, 1);
    make_zvl(zvl3_bad_crc, 3u, "Bad CRC",    "BadC",   55u, 1, 0);
    make_zvl(zvl2_b,       2u, "CardB LUT",  "CardB",  66u, 0, 0);

    put_file("A:\\Z52\\LIB\\VIDEO\\S02.ZVL", zvl2_a, sizeof(zvl2_a));
    put_file("A:\\Z52\\LIB\\VIDEO\\S03.ZVL", zvl3_a, sizeof(zvl3_a));
    put_file("B:\\Z52\\LIB\\VIDEO\\S02.ZVL", zvl2_b, sizeof(zvl2_b));

    /* 1. Scan & select valid S02 on Card A -> writes real CFG0.BIN / CFG1.BIN */
    z52_log_lut_menu_open();
    assert(z52_log_lut_pick_slot(2u) == Z52_COMMIT_OK);
    volatile z52_log_lut_state_t *st = z52_log_lut_state();
    assert(st->mode == 2u && st->recovery_state == Z52_LOG_REC_VERIFIED && st->active_drive == 'A');
    const z52_video_3dlut_t *v3d_live = (const z52_video_3dlut_t *)(uintptr_t)Z52_LUT_VIDEO_3D_VA;
    assert(v3d_live->y1d[0] == 11u);
    uint32_t live_crc = v3d_live->crc32;

    int c0 = find_file("A:\\Z52\\CFG0.BIN");
    int c1 = find_file("A:\\Z52\\CFG1.BIN");
    assert((c0 >= 0 && g_files[c0].len > 0u) || (c1 >= 0 && g_files[c1].len > 0u));
    static uint8_t cfg0_snap[24576], cfg1_snap[24576];
    uint32_t cfg0_len = (c0 >= 0) ? g_files[c0].len : 0u;
    uint32_t cfg1_len = (c1 >= 0) ? g_files[c1].len : 0u;
    if (c0 >= 0) memcpy(cfg0_snap, g_files[c0].data, cfg0_len);
    if (c1 >= 0) memcpy(cfg1_snap, g_files[c1].data, cfg1_len);
    uint8_t witness_snap = st->snor_witness;
    assert(witness_snap >= 1u && witness_snap <= 3u);

    /* 2a. Empty slot S06 -> Z52_COMMIT_ERR_REJECTED, ZERO CFG0/CFG1 mutation, live S02 intact */
    assert(z52_log_lut_pick_slot(6u) == Z52_COMMIT_ERR_REJECTED);
    assert(st->last_select_err == Z52_ASSET_ERR_NOT_FOUND && st->mode == 2u && st->snor_witness == witness_snap);
    assert(find_file("A:\\Z52\\CFG0.BIN") == c0 && find_file("A:\\Z52\\CFG1.BIN") == c1);
    if (c0 >= 0) assert(g_files[c0].len == cfg0_len && memcmp(g_files[c0].data, cfg0_snap, cfg0_len) == 0);
    if (c1 >= 0) assert(g_files[c1].len == cfg1_len && memcmp(g_files[c1].data, cfg1_snap, cfg1_len) == 0);

    /* 2b. Externally replace S03.ZVL after scan -> Z52_COMMIT_ERR_REJECTED, ZERO CFG0/CFG1 mutation! */
    put_file("A:\\Z52\\LIB\\VIDEO\\S03.ZVL", zvl3_rep, sizeof(zvl3_rep));
    assert(z52_log_lut_pick_slot(3u) == Z52_COMMIT_ERR_REJECTED);
    assert(st->last_select_err == Z52_ASSET_ERR_SLOT_CHANGED && st->rescan_req == 1u);
    assert(st->mode == 2u && st->snor_witness == witness_snap && v3d_live->crc32 == live_crc);
    assert(find_file("A:\\Z52\\CFG0.BIN") == c0 && find_file("A:\\Z52\\CFG1.BIN") == c1);
    if (c0 >= 0) assert(g_files[c0].len == cfg0_len && memcmp(g_files[c0].data, cfg0_snap, cfg0_len) == 0);
    if (c1 >= 0) assert(g_files[c1].len == cfg1_len && memcmp(g_files[c1].data, cfg1_snap, cfg1_len) == 0);

    /* 2c. Replace S03.ZVL with malformed format (c_hi <= c_lo) + sync cached CRC/size -> ZERO CFG0/CFG1 mutation! */
    put_file("A:\\Z52\\LIB\\VIDEO\\S03.ZVL", zvl3_bad_fmt, sizeof(zvl3_bad_fmt));
    st->slot_full_crc[2]  = z52_crc32(zvl3_bad_fmt, sizeof(zvl3_bad_fmt));
    st->slot_file_size[2] = sizeof(zvl3_bad_fmt);
    assert(z52_log_lut_pick_slot(3u) == Z52_COMMIT_ERR_REJECTED);
    assert(st->last_select_err == Z52_ASSET_ERR_FORMAT);
    assert(st->mode == 2u && st->snor_witness == witness_snap && v3d_live->crc32 == live_crc);
    if (c0 >= 0) assert(g_files[c0].len == cfg0_len && memcmp(g_files[c0].data, cfg0_snap, cfg0_len) == 0);
    if (c1 >= 0) assert(g_files[c1].len == cfg1_len && memcmp(g_files[c1].data, cfg1_snap, cfg1_len) == 0);

    /* 2d. Replace S03.ZVL with corrupted payload CRC32 + sync cached CRC/size -> ZERO CFG0/CFG1 mutation! */
    put_file("A:\\Z52\\LIB\\VIDEO\\S03.ZVL", zvl3_bad_crc, sizeof(zvl3_bad_crc));
    st->slot_full_crc[2]  = z52_crc32(zvl3_bad_crc, sizeof(zvl3_bad_crc));
    st->slot_file_size[2] = sizeof(zvl3_bad_crc);
    assert(z52_log_lut_pick_slot(3u) == Z52_COMMIT_ERR_REJECTED);
    assert(st->last_select_err == Z52_ASSET_ERR_VERIFY);
    assert(st->mode == 2u && st->snor_witness == witness_snap && v3d_live->crc32 == live_crc);
    if (c0 >= 0) assert(g_files[c0].len == cfg0_len && memcmp(g_files[c0].data, cfg0_snap, cfg0_len) == 0);
    if (c1 >= 0) assert(g_files[c1].len == cfg1_len && memcmp(g_files[c1].data, cfg1_snap, cfg1_len) == 0);

    /* 3. Cold reboot: zero ALL RAM, keep SNOR + CFG0/CFG1 -> original verified S02 ("Kodak 2383") recovers! */
    memset(g_mock_log_lut_state, 0, sizeof(g_mock_log_lut_state));
    memset(g_mock_asset_svc_ram, 0, sizeof(g_mock_asset_svc_ram));
    memset(g_mock_card_cfg_ram, 0, sizeof(g_mock_card_cfg_ram));
    memset(g_mock_file_browse_ram, 0, sizeof(g_mock_file_browse_ram));
    memset(g_mock_lut_pool, 0, sizeof(g_mock_lut_pool));
    g_mock_lv_v3d = NULL;
    z52_log_lut_tick();
    assert(st->mode == 2u && st->recovery_state == Z52_LOG_REC_VERIFIED && st->active_drive == 'A');
    assert(strcmp((const char *)st->active_name, "Kodak 2383") == 0);
    assert(v3d_live->y1d[0] == 11u && v3d_live->crc32 == live_crc && g_mock_lv_v3d == v3d_live);

    /* 4. Dual-card: select Card B S02, then hot-eject Card B -> immediate RESELECT (Card A NOT substituted!) */
    z52_log_lut_mgr_desc.on_prepare_drive('B', g_mock_mgen_b);
    assert(z52_log_lut_pick_slot(2u) == Z52_COMMIT_OK);
    assert(st->mode == 2u && st->active_drive == 'B' && v3d_live->y1d[0] == 66u);
    g_mock_mgen_b = 6u; /* Hot-eject Card B while Card A stays mounted */
    assert(strcmp(z52_log_lut_menu_short_label(2u), "Resel") == 0);
    assert(st->mode == 0u && st->pending_slot == 2u && st->recovery_state == Z52_LOG_REC_RESELECT);
    assert(g_mock_m1_passthrough == 0u && g_mock_lv_v3d == NULL && g_mock_hud_state == Z52_LUT_HUD_STOCK);
    /* Cold reboot with ONLY Card A present (containing a different S02) -> MUST NOT apply Card A S02! */
    memset(g_mock_log_lut_state, 0, sizeof(g_mock_log_lut_state));
    memset(g_mock_asset_svc_ram, 0, sizeof(g_mock_asset_svc_ram));
    memset(g_mock_card_cfg_ram, 0, sizeof(g_mock_card_cfg_ram));
    memset(g_mock_lut_pool, 0, sizeof(g_mock_lut_pool));
    z52_log_lut_tick();
    assert(st->mode == 0u && st->pending_slot == 2u && st->recovery_state == Z52_LOG_REC_RESELECT);
    assert(g_mock_lv_v3d == NULL && g_mock_m1_passthrough == 0u);

    /* 5. Built-in S01 Rec.709 unaffected by card eject/swap and survives cold reboot without cards */
    assert(z52_log_lut_pick_slot(1u) == Z52_COMMIT_OK);
    assert(st->mode == 1u && st->recovery_state == Z52_LOG_REC_IDLE && g_mock_m0_from_m1 == 1u);
    g_mock_mgen_a = 4u;
    g_mock_mgen_b = 6u;
    z52_log_lut_tick();
    assert(st->mode == 1u && st->recovery_state == Z52_LOG_REC_IDLE && g_mock_m0_from_m1 == 1u);
    memset(g_mock_log_lut_state, 0, sizeof(g_mock_log_lut_state));
    z52_log_lut_tick();
    assert(st->mode == 1u && st->recovery_state == Z52_LOG_REC_IDLE && g_mock_m0_from_m1 == 1u);

    printf("HOST_LOG_LUT_REAL_ASSET_CFG_OK\n");
    return 0;
}
""",
                encoding="utf-8",
            )

            # Copy service C sources into td_path so #include "z52_fs.h" / "z52_loader.h" resolve via mock_inc
            card_cfg_c = td_path / "z52_card_cfg.c"
            card_cfg_c.write_text((RUNTIME_DIR / "services" / "z52_card_cfg.c").read_text(encoding="utf-8"), encoding="utf-8")
            file_browse_c = td_path / "z52_file_browse.c"
            file_browse_c.write_text((RUNTIME_DIR / "services" / "z52_file_browse.c").read_text(encoding="utf-8"), encoding="utf-8")
            asset_svc_c = td_path / "z52_asset_svc.c"
            asset_svc_c.write_text((RUNTIME_DIR / "services" / "z52_asset_svc.c").read_text(encoding="utf-8"), encoding="utf-8")

            run_res = compile_and_run_host_c(
                self,
                [
                    RUNTIME_DIR / "services" / "z52_crc32.c",
                    RUNTIME_DIR / "services" / "z52_str.c",
                    card_cfg_c,
                    file_browse_c,
                    asset_svc_c,
                    RUNTIME_DIR / "codecs" / "z52_cube_fit.c",
                    RUNTIME_DIR / "codecs" / "z52_cube_fit_video.c",
                    RUNTIME_DIR / "ui" / "z52_ui_kit.c",
                    LOG_LUT_DIR / "z52_log_lut.c",
                    harness_c,
                ],
                include_dirs=[
                    mock_inc,
                    RUNTIME_DIR / "core",
                    RUNTIME_DIR / "services",
                    RUNTIME_DIR / "drivers",
                    RUNTIME_DIR / "ui",
                    RUNTIME_DIR / "codecs",
                    LOG_LUT_DIR,
                ],
                extra_flags=("-Wall", "-Wextra", "-Werror", "-DZ52_I18N_HOST_TEST"),
                work_dir=td_path,
                include_runtime=False,
                include_fw=False,
                exe_name="harness_log_lut_real_cfg",
            )
            self.assertIn("HOST_LOG_LUT_REAL_ASSET_CFG_OK", run_res.stdout)


if __name__ == "__main__":
    unittest.main()
