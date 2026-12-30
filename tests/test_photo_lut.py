"""Host unit, AArch64 compile, and C runtime behavioral tests for features/photo/photo_lut."""
from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from features.core.gate.feature import GateFeature
from features.photo.photo_lut.feature import (
    MIPU_LV_S1_DUAL_CALL_VA,
    MIPU_LV_S1_DUAL_CALLEE_VA,
    MIPU_LV_S1_SINGLE_CALL_VA,
    MIPU_LV_S1_SINGLE_CALLEE_VA,
    MIPU_LV_S2_DUAL_CALL_VA,
    MIPU_LV_S2_DUAL_CALLEE_VA,
    MIPU_LV_S2_SINGLE_CALL_VA,
    MIPU_LV_S2_SINGLE_CALLEE_VA,
    MIPU_STILL_BE_S1_CALL_VA,
    MIPU_STILL_BE_S2_CALL_VA,
    MIPU_STILL_FE_S1_CALL_VA,
    MIPU_STILL_FE_S2_CALL_VA,
    MIPU_STILL_S1_CALLEE_VA,
    MIPU_STILL_S2_CALLEE_VA,
    PHOTO_LUT_OPTIONS,
    PHOTO_LUT_SHORT_OPTIONS,
    PhotoLutFeature,
)
from tests.helpers import assert_aarch64_pure_ro, compile_and_run_host_c
from z52patch.builder import PatchBuilder
from z52patch.image import ROOT

RUNTIME_DIR = ROOT / "runtime"
FW_DIR = ROOT / "firmware" / "z52_c120"
PHOTO_LUT_DIR = ROOT / "features" / "photo" / "photo_lut"


class TestPhotoLutFeature(unittest.TestCase):
    @unittest.skipUnless(shutil.which("clang"), "clang is required for AArch64 compile tests")
    def test_aarch64_compile_pure_ro_and_dcache_instructions(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            from z52patch.settings_gen import collect_and_validate_settings, generate_settings_header
            from z52patch.target import Z52_C120_PROFILE
            generate_settings_header(
                collect_and_validate_settings([PhotoLutFeature()], target=Z52_C120_PROFILE),
                td_path / "z52_settings_gen.h",
            )
            assert_aarch64_pure_ro(
                self,
                (
                    RUNTIME_DIR / "services" / "z52_crc32.c",
                    RUNTIME_DIR / "services" / "z52_str.c",
                    RUNTIME_DIR / "drivers" / "z52_isp_mipu.c",
                    RUNTIME_DIR / "drivers" / "z52_isp_mipu_still.c",
                    RUNTIME_DIR / "ui" / "z52_ui_kit.c",
                    RUNTIME_DIR / "codecs" / "z52_cube_fit.c",
                    RUNTIME_DIR / "codecs" / "z52_cube_fit_photo.c",
                    PHOTO_LUT_DIR / "photo_lut.c",
                ),
                include_dirs=[
                    FW_DIR,
                    RUNTIME_DIR / "core",
                    RUNTIME_DIR / "services",
                    RUNTIME_DIR / "drivers",
                    RUNTIME_DIR / "ui",
                    RUNTIME_DIR / "codecs",
                    PHOTO_LUT_DIR,
                    td_path,
                ],
                ram_slots={
                    "gate": (0x0A165F0100, 0x640),
                    "photo_lut": (0x0A16580000, 0x400),
                    "card_cfg": (0x0A165F2000, 2048),
                    "file_browse": (0x0A165F2800, 256),
                    "asset_svc": (0x0A165F2900, 2048),
                },
                require_text=True,
            )

    def test_dry_run_aarch64_build_and_17opt_menu_codegen(self) -> None:
        stock_bin = ROOT / "local" / "origin_bin" / "Z5_2_0120.bin"
        if not stock_bin.exists():
            self.skipTest("Stock firmware not present")
        builder = PatchBuilder()
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            report = builder.build_features(
                [GateFeature(), PhotoLutFeature()],
                td_path,
                "test_photo_lut",
                dry_run=True,
            )
            menu_gen_h = (td_path / "gen" / "z52_menu_gen.h").read_text(encoding="utf-8")

        self.assertTrue(report["dry_run"])
        self.assertIn("photo_lut", report["ram_slots"])
        self.assertEqual(report["ram_slots"]["photo_lut"]["size"], 1024)
        # C6 merged 3-in-1 root panel: exactly ONE photo_lut root entry (capacity 64, depth 4)
        self.assertEqual(len(report["menu_items"]), 1)
        self.assertEqual(report["menu_items"][0]["id"], "photo_lut")
        self.assertEqual(report["menu_items"][0]["kind"], "panel")
        self.assertEqual(report["menu_items"][0]["capacity"], 64)
        self.assertEqual(len(report["hook_chains"]), 15)
        self.assertEqual(
            [c["target_va"] for c in report["hook_chains"]],
            [
                0x402BF514,
                0x402D5C28,
                0x4033626C,
                0x40336404,
                0x40E5F2D4,
                MIPU_LV_S1_DUAL_CALL_VA,
                MIPU_LV_S1_SINGLE_CALL_VA,
                MIPU_LV_S2_DUAL_CALL_VA,
                MIPU_LV_S2_SINGLE_CALL_VA,
                0x40E61F98,
                MIPU_STILL_FE_S1_CALL_VA,
                MIPU_STILL_FE_S2_CALL_VA,
                0x40E75124,
                MIPU_STILL_BE_S1_CALL_VA,
                MIPU_STILL_BE_S2_CALL_VA,
            ],
        )
        # Verify merged 3-in-1 panel & staged strength callbacks emitted into z52_menu_gen.h
        for expected_sym in (
            "z52_photo_lut_menu_on_open",
            "z52_photo_lut_menu_option_label",
            "z52_photo_lut_menu_short_label",
            "z52_photo_lut_panel_current_label",
            "z52_photo_lut_strength_get",
            "z52_photo_lut_strength_commit",
            "z52_photo_lut_strength_preview",
            "z52_photo_lut_strength_cancel",
            "z52_photo_lut_strength_retry_save",
            "z52_photo_lut_strength_is_disabled",
            "z52_photo_lut_state_ver",
            "z52_menu_items_item_0[64][11]",
            "Z52_PANEL_ROW_STEPPER",
            "Z52_PANEL_ROW_SUBPAGE",
        ):
            self.assertIn(expected_sym, menu_gen_h)
        # Zero legacy entry or strength callback residuals
        for forbidden in (
            "custom: photo_lut_strength",
            "custom: photo_lut_mgr",
            "z52_photo_lut_strength_menu_get",
            "z52_photo_lut_strength_menu_pick",
            "z52_menu_items_item_1",
        ):
            self.assertNotIn(forbidden, menu_gen_h)


@unittest.skipUnless(shutil.which("clang"), "clang is required for C runtime behavioral tests")
class TestPhotoLutRuntimeBehavior(unittest.TestCase):
    """Compile and execute the real 16-slot photo_lut.c + z52_isp_mipu*.c + ViewStack/Panel/List/AssetMgr on host."""

    def test_photo_lut_c_end_to_end_behavior(self) -> None:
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
extern uint32_t g_mock_shoot_mode, g_mock_disp_va_state, g_mock_be_active_cnt, g_mock_rec_state, g_mock_save_calls;
extern uint8_t  g_mock_ui_ram[0x4000];
#define FW_PERSIST_WORD_VA  ((uint64_t)(uintptr_t)&g_mock_p1)
#define FW_PERSIST_WORD2_VA ((uint64_t)(uintptr_t)&g_mock_p2)
#define FW_PERSIST_WORD3_VA ((uint64_t)(uintptr_t)&g_mock_p3)
#define FW_PERSIST_WORD4_VA ((uint64_t)(uintptr_t)&g_mock_p4)
#define FW_SHOOT_MODE_VA    ((uint64_t)(uintptr_t)&g_mock_shoot_mode)
#define FW_DISP_VA_STATE_VA ((uint64_t)(uintptr_t)&g_mock_disp_va_state)
#define FW_MOVIE_REC_STATE_VA ((uint64_t)(uintptr_t)&g_mock_rec_state)
#define FW_STILL_BE_ACTIVE_CNT_VA ((uint64_t)(uintptr_t)&g_mock_be_active_cnt)
#define Z52_UI_SHARED_RAM_VA ((uint64_t)(uintptr_t)&g_mock_ui_ram[0])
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
extern uint8_t g_mock_photo_state[1024];
extern uint8_t g_mock_isp_mipu_state[4096];
extern uint8_t g_mock_asset_svc_ram[2048];
typedef struct { uint32_t save_count; } z52_persist_state_t;
typedef struct { uint32_t active_mask; uint32_t draw_count; uint64_t fc_alpha_ring[3]; } z52_osd_state_t;
typedef struct {
    uint64_t fc_lut_va, log_lut_va, photo_lut_va;
    uint32_t fc_frames, log_lut_frames, photo_lut_frames;
    uint32_t last_w, last_h, lut_gen, active_owner, skip_count;
    uint64_t last_y_va;
} z52_lv_pipe_ctrl_t;
typedef struct { z52_persist_state_t persist; z52_osd_state_t osd; z52_lv_pipe_ctrl_t lv; } z52_core_ram_t;
extern z52_core_ram_t g_mock_core_ram;
static inline volatile z52_core_ram_t *z52_core_ram(void) { return &g_mock_core_ram; }
#define Z52_RAM_PHOTO_LUT_VA   ((uint64_t)(uintptr_t)&g_mock_photo_state[0])
#define Z52_RAM_PHOTO_LUT_SIZE 1024u
#define Z52_RAM_ISP_MIPU_VA    ((uint64_t)(uintptr_t)&g_mock_isp_mipu_state[0])
#define Z52_RAM_ISP_MIPU_SIZE  4096u
#define Z52_RAM_ASSET_SVC_VA   ((uint64_t)(uintptr_t)&g_mock_asset_svc_ram[0])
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
#define Z52_FEAT_PHOTO_LUT (1u << 10)
extern int g_mock_armed;
static inline int  z52_is_armed(void) { return g_mock_armed; }
static inline int  z52_feature_enabled(uint32_t b) { (void)b; return g_mock_armed; }
static inline void z52_gate_arm_from_menu(void) { g_mock_armed = 1; }
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_mem.h").write_text(
                "#ifndef Z52_MEM_H\n#define Z52_MEM_H\n"
                "#include <stddef.h>\n#include <stdint.h>\n"
                "static inline void z52_mem_wmb(void) { __atomic_thread_fence(__ATOMIC_RELEASE); }\n"
                "static inline void z52_mem_copy_to_vol(volatile void *d, const void *s, size_t n) {\n"
                "    volatile uint8_t *dp = (volatile uint8_t *)d; const uint8_t *sp = (const uint8_t *)s;\n"
                "    for (size_t i = 0; i < n; i++) dp[i] = sp[i];\n"
                "}\n"
                "static inline void z52_mem_copy_vol(volatile void *d, const volatile void *s, size_t n) {\n"
                "    volatile uint8_t *dp = (volatile uint8_t *)d; const volatile uint8_t *sp = (const volatile uint8_t *)s;\n"
                "    for (size_t i = 0; i < n; i++) dp[i] = sp[i];\n"
                "}\n"
                "static inline void z52_mem_zero(void *d, size_t n) {\n"
                "    uint8_t *dp = (uint8_t *)d; for (size_t i = 0; i < n; i++) dp[i] = 0u;\n"
                "}\n"
                "#endif\n",
                encoding="utf-8",
            )
            (mock_inc / "z52_osd.h").write_text("#ifndef Z52_OSD_H\n#define Z52_OSD_H\n#define Z52_OSD_OWNER_PHOTO_LUT (1u << 2)\n#endif\n", encoding="utf-8")
            (mock_inc / "z52_disp_va.h").write_text(
                "#ifndef Z52_DISP_VA_H\n#define Z52_DISP_VA_H\n#include <stdint.h>\n#endif\n",
                encoding="utf-8",
            )
            (mock_inc / "z52_fw_addrs_gen.h").write_text(
                "#ifndef Z52_FW_ADDRS_GEN_H\n#define Z52_FW_ADDRS_GEN_H\n#endif\n",
                encoding="utf-8",
            )
            (mock_inc / "z52_hud_addrs.h").write_text(
                (FW_DIR / "z52_hud_addrs.h").read_text(encoding="utf-8"),
                encoding="utf-8",
            )
            (mock_inc / "z52_png_service.h").write_text(
                (RUNTIME_DIR / "drivers" / "z52_png_service.h").read_text(encoding="utf-8"),
                encoding="utf-8",
            )
            (mock_inc / "z52_persist.h").write_text((RUNTIME_DIR / "services" / "z52_persist.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock_inc / "z52_settings.h").write_text((RUNTIME_DIR / "services" / "z52_settings.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock_inc / "z52_cam_state.h").write_text((RUNTIME_DIR / "services" / "z52_cam_state.h").read_text(encoding="utf-8"), encoding="utf-8")
            from features.audio.shutter_sound.feature import ShutterSoundFeature
            from features.photo.photo_fx.feature import PhotoFxFeature
            from z52patch.settings_gen import collect_and_validate_settings, generate_settings_header
            from z52patch.target import Z52_C120_PROFILE
            generate_settings_header(
                collect_and_validate_settings(
                    [PhotoLutFeature(), PhotoFxFeature(), ShutterSoundFeature()],
                    target=Z52_C120_PROFILE,
                ),
                mock_inc / "z52_settings_gen.h",
            )
            (mock_inc / "z52_isp_mipu.h").write_text((RUNTIME_DIR / "drivers" / "z52_isp_mipu.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock_inc / "z52_lv_pipe.h").write_text(
                "#ifndef Z52_LV_PIPE_H\n#define Z52_LV_PIPE_H\n#include <stdint.h>\n#include \"z52_ram.h\"\n"
                "static inline uint32_t z52_lv_pipe_get_lut_gen(void) { return z52_core_ram()->lv.lut_gen; }\n"
                "static inline uint32_t z52_lv_pipe_bump_lut_gen(void) { return ++z52_core_ram()->lv.lut_gen; }\n"
                "#endif\n",
                encoding="utf-8",
            )
            (mock_inc / "z52_isp_mipu_addrs.h").write_text((FW_DIR / "z52_isp_mipu_addrs.h").read_text(encoding="utf-8"), encoding="utf-8")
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
int32_t z52_fs_list_dir(const char *d, const char *e, z52_fs_dir_item_t *o, uint32_t m, uint32_t *c, char *dr);
static inline int32_t z52_fs_mkdir_p(const char *p, char d) { (void)p; (void)d; return 0; }
static inline int z52_fs_is_mounted(void) { return 1; }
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
/* Full 256 KiB LUT pool backing (photo slots/stage/fit/preview + video + import work + scratch) */
extern uint8_t g_mock_photo_pool[64][4096];
#define Z52_LUT_POOL_VA             ((uint64_t)(uintptr_t)&g_mock_photo_pool[0][0])
#define Z52_LUT_POOL_HOST_DYNAMIC   1
#define Z52_LUT_PHOTO_POOL_VA       (Z52_LUT_POOL_VA + 0x00000ULL)
#define Z52_LUT_PHOTO_SLOTS_SIZE    0x00010000u
#define Z52_LUT_PHOTO_STAGE_VA      (Z52_LUT_PHOTO_POOL_VA + 0x10000ULL)
#define Z52_LUT_PHOTO_STAGE_SIZE    0x00001000u
#define Z52_LUT_PHOTO_FIT_WORK_VA   (Z52_LUT_PHOTO_POOL_VA + 0x11000ULL)
#define Z52_LUT_PHOTO_FIT_WORK_SIZE 0x00004000u
#define Z52_LUT_PHOTO_PREVIEW_VA    (Z52_LUT_PHOTO_POOL_VA + 0x15000ULL)
#define Z52_LUT_PHOTO_PREVIEW_SIZE  0x00000800u
#define Z52_LUT_VIDEO_POOL_VA       (Z52_LUT_POOL_VA + 0x20000ULL)
#define Z52_LUT_IMPORT_WORK_VA      (Z52_LUT_POOL_VA + 0x2E000ULL)
#define Z52_LUT_IMPORT_WORK_SIZE    0x0000E000u
#define Z52_LUT_SRC_NONE 0u
#define Z52_LUT_SRC_SD_A 2u
#define Z52_LUT_SRC_SD_B 3u
#define Z52_LUT_SRC_QEMU_VFS 4u
#define Z52_ZLUT_BASE_NEUTRAL 1u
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
            (mock_inc / "z52_cube_fit.h").write_text(
                r"""
#ifndef Z52_CUBE_FIT_H
#define Z52_CUBE_FIT_H
#include <stdint.h>
#include "z52_asset_svc.h"
#include "z52_isp_mipu.h"
#define Z52_CUBE_OK 0
#define Z52_CUBE_ERR_BUSY (-2)
#define Z52_CUBE_ERR_OPEN (-3)
#define Z52_CUBE_ERR_FORMAT (-4)
#define Z52_CUBE_ERR_CRC (-6)
#define Z52_ZPL_HDR_SIZE 64u
#define Z52_ZPL_GRADE_COUNT 4u
#define Z52_ZPL_PAYLOAD_SIZE (4u * sizeof(z52_mipu_grade_t))
#define Z52_ZPL_FILE_SIZE (Z52_ZPL_HDR_SIZE + Z52_ZPL_PAYLOAD_SIZE)
#define Z52_CUBE_RGB17_ELEMS (17u * 17u * 17u * 3u)
typedef struct z52_zpl_header {
    uint32_t magic; uint16_t version; uint8_t grade_count; uint8_t base_profile;
    uint32_t payload_crc32; uint16_t cube_size; uint16_t flags;
    char name[24]; char short_name[8]; uint32_t reserved[4];
} z52_zpl_header_t;
int32_t z52_zpl_build_candidate(const z52_file_ref_t *ref, const z52_asset_io_t *io, uint8_t *out_buf, uint32_t out_cap, uint32_t *out_len, z52_zpl_header_t *out_hdr);
int32_t z52_zpl_validate_and_decode(const uint8_t *raw, uint32_t raw_len, z52_zpl_header_t *out_hdr, z52_mipu_grade_t out_grades[4]);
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
#include "photo_lut.h"
#include "z52_asset_svc.h"
#include "z52_isp_mipu.h"
#include "z52_ui_kit.h"
#include "z52_widgets.h"
#include "z52_cube_fit.h"
#include "z52_cube_fit_internal.h"

uint32_t g_mock_p1, g_mock_p2, g_mock_p3, g_mock_p4, g_mock_p5;
uint32_t g_mock_mgen_a = 1u, g_mock_mgen_b = 1u;
uint32_t g_mock_scratch_lock = 0u;
static int g_import_saw_lock_held = 0;
static uint32_t g_mock_lang = FW_LANG_EN;
uint32_t z52_ui_effective_lang(void) { return g_mock_lang; }
uint32_t g_mock_shoot_mode = 0u, g_mock_disp_va_state = 1u, g_mock_be_active_cnt = 0u, g_mock_rec_state = 0u, g_mock_save_calls = 0u;
uint8_t  g_mock_ui_ram[0x4000];
uint8_t  g_mock_ui_pool[65536] __attribute__((aligned(64)));
uint8_t  g_mock_photo_state[1024];
uint8_t  g_mock_isp_mipu_state[4096];
uint8_t  g_mock_asset_svc_ram[2048];
uint8_t  g_mock_photo_pool[64][4096];
z52_core_ram_t g_mock_core_ram;
int g_mock_armed = 1;
static int g_slot1_present = 1;
static uint32_t g_slot1_crc_override = 0u;
static int32_t g_recover_rc = Z52_ASSET_RECOVER_RESELECT;
int  z52_persist_read_raw(uint16_t *out) { return z52_persist_word_read_raw(FW_PERSIST_WORD_VA, out); }
void z52_persist_set_field(uint32_t shift, uint32_t mask, uint32_t val) {
    z52_persist_word_set_field(FW_PERSIST_WORD_VA, shift, mask, val);
}

int32_t z52_fs_list_dir(const char *d, const char *e, z52_fs_dir_item_t *o, uint32_t m, uint32_t *c, char *dr) {
    (void)d; (void)e; (void)o; (void)m;
    if (c) *c = 0u;
    if (dr) *dr = 'A';
    return 0;
}
/* Injectable mock browse I/O for real z52_file_browse.c + file_picker.c + asset_mgr.c */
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
    e.name = "Cine2383.cube";
    e.short_name = "CINE23~1.CUB";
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
uint32_t z52_asset_compute_name_hash(const char *n, const char *sn) { (void)n; (void)sn; return 0x11223344u; }
int32_t z52_asset_clear_selection(z52_asset_svc_ctx_t *c, const z52_asset_spec_t *sp, const z52_asset_io_t *io) {
    (void)c; (void)sp; (void)io; return Z52_ASSET_OK;
}
int32_t z52_asset_read_slot_file(const z52_asset_spec_t *sp, char drv, uint32_t gen, uint32_t slot,
    const z52_asset_io_t *io, uint8_t *dst, uint32_t cap, uint32_t *out_len, z52_asset_file_meta_t *out_meta) {
    (void)sp; (void)gen; (void)io;
    if (slot == 1u && g_slot1_present && cap >= Z52_ZPL_FILE_SIZE) {
        memset(dst, 0, Z52_ZPL_FILE_SIZE);
        z52_mipu_grade_t *pg = (z52_mipu_grade_t *)(void *)(dst + Z52_ZPL_HDR_SIZE);
        for (uint32_t i = 0u; i < Z52_ZPL_GRADE_COUNT; i++) {
            pg[i].flags = Z52_MIPU_GRADE_VALID;
        }
        *out_len = Z52_ZPL_FILE_SIZE;
        memset(out_meta, 0, sizeof(*out_meta));
        out_meta->file_size = Z52_ZPL_FILE_SIZE;
        out_meta->full_crc32 = g_slot1_crc_override
            ? g_slot1_crc_override
            : ((drv == 'B') ? 0x22334455u : 0xAABBCCDDu);
        out_meta->payload_crc32 = (drv == 'B') ? 0x87654321u : 0x12345678u;
        strcpy(out_meta->name, (drv == 'B') ? "Fuji Card B" : "Kodak 2383");
        strcpy(out_meta->short_name, (drv == 'B') ? "FujiB" : "Kodak2");
        return Z52_ASSET_OK;
    }
    return Z52_ASSET_ERR_NOT_FOUND;
}
int32_t z52_asset_confirm_selection(z52_asset_svc_ctx_t *c, const z52_asset_spec_t *sp, char drv, uint32_t gen,
    uint32_t slot, uint8_t prev_w, const z52_asset_io_t *io, uint8_t *work, uint32_t cap,
    uint8_t *out_w, z52_asset_file_meta_t *out_meta, z52_asset_recovery_rec_t *out_rec) {
    (void)c; (void)prev_w; (void)io;
    uint32_t flen = 0u;
    int32_t rc = z52_asset_read_slot_file(sp, drv, gen, slot, NULL, work, cap, &flen, out_meta);
    if (rc != Z52_ASSET_OK) return rc;
    *out_w = (uint8_t)((prev_w + 1u) & 3u);
    if (*out_w == 0u) *out_w = 1u;
    memset(out_rec, 0, sizeof(*out_rec));
    if (z52_browse_read_cid(NULL, drv, out_rec->cid)) {
        out_rec->flags = Z52_ASSET_REC_F_HAS_CID;
    }
    return Z52_ASSET_SEL_OK;
}
int32_t z52_asset_recover_selection(z52_asset_svc_ctx_t *c, const z52_asset_spec_t *sp, uint32_t slot, uint8_t w,
    const z52_asset_io_t *io, uint8_t *work, uint32_t cap, char *od, uint32_t *og, uint8_t cid[16], uint8_t *hc,
    uint32_t *ol, z52_asset_file_meta_t *om) {
    (void)c; (void)w; (void)io;
    if (g_recover_rc == Z52_ASSET_RECOVER_OK && slot == 1u) {
        if (z52_asset_read_slot_file(sp, 'A', g_mock_mgen_a, 1u, NULL, work, cap, ol, om) == Z52_ASSET_OK) {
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
int32_t z52_zpl_build_candidate(const z52_file_ref_t *ref, const z52_asset_io_t *io, uint8_t *out_buf, uint32_t out_cap, uint32_t *out_len, z52_zpl_header_t *out_hdr) {
    (void)ref; (void)io; (void)out_buf; (void)out_cap; (void)out_len; (void)out_hdr;
    return Z52_CUBE_ERR_OPEN;
}
/* Decode 4 distinct strength grades so LV vs Still isolation can verify exact table values! */
int32_t z52_zpl_validate_and_decode(const uint8_t *raw, uint32_t raw_len, z52_zpl_header_t *h, z52_mipu_grade_t g[4]) {
    (void)raw; (void)raw_len;
    if (h) {
        memset(h, 0, sizeof(*h));
        strcpy(h->name, "Kodak 2383");
        strcpy(h->short_name, "Kodak2");
        h->payload_crc32 = 0x12345678u;
    }
    if (g) {
        /* Strength index 0=25%, 1=50%, 2=75%, 3=100% -> distinct RGB65 midpoint & CMAT */
        static const uint16_t k_mid[4] = { 1200u, 1600u, 2000u, 2400u };
        for (int i = 0; i < 4; i++) {
            memset(&g[i], 0, sizeof(g[i]));
            g[i].cmat[0] = (int16_t)(1024 - i * 16);
            g[i].cmat[1] = (int16_t)(i * 16);
            g[i].cmat[4] = 1024;
            g[i].cmat[8] = 1024;
            for (int ch = 0; ch < 3; ch++) {
                for (int k = 0; k < 65; k++) {
                    g[i].rgb65[ch][k] = (k == 32) ? k_mid[i] : (uint16_t)(k == 64 ? 4095u : (k << 6));
                }
            }
            for (int s = 0; s < 32; s++) {
                g[i].cpxs[0][s] = 256;
                g[i].cpxs[3][s] = 256;
            }
            g[i].flags = Z52_MIPU_GRADE_VALID;
        }
    }
    return Z52_CUBE_OK;
}

extern const z52_asset_mgr_desc_t z52_photo_lut_mgr_desc;

static int send_evt(z52_view_stack_t *vs, uint32_t fw_evt, int16_t delta) {
    const z52_view_frame_t *top = z52_view_current(vs);
    assert(top != NULL);
    z52_ui_action_t act;
    assert(z52_view_normalize_fw_event(
        fw_evt, delta, vs->domain, vs->session_gen, top->page_gen, vs->bound_mount_gen, &act));
    return z52_view_dispatch_event(vs, &act, vs->bound_mount_gen);
}

/* Optional 5-layer AssetManager descriptor (with import options page) */
static const z52_import_option_t k_test_5layer_opts[2] = {
    { "Standard", 0u, "标准" },
    { "High contrast", 1u, "高反差" },
};
static const z52_asset_mgr_desc_t k_test_5layer_mgr_desc = {
    .asset_class      = Z52_ASSET_CLASS_PHOTO_LUT,
    .import_dir       = "IMPORT\\PHOTO",
    .ext_filter       = ".cube",
    .slot_min         = 1u,
    .slot_max         = 16u,
    .on_prepare_drive = NULL,
    .get_slot_info    = NULL,
    .is_slot_in_use   = NULL,
    .import_file      = NULL,
    .delete_slot      = NULL,
    .option_title     = "Fit option",
    .option_title_zh  = "拟合选项",
    .options          = k_test_5layer_opts,
    .option_count     = 2u,
};

int main(void) {
    /* ---- 0. P0-1: Verify strict non-overlap of Photo LUT pool partitions (fit_work vs preview) ---- */
    assert(Z52_LUT_PHOTO_STAGE_VA >= Z52_LUT_PHOTO_POOL_VA + Z52_LUT_PHOTO_SLOTS_SIZE);
    assert(Z52_CUBE_FIT_WORK_VA == Z52_LUT_PHOTO_FIT_WORK_VA);
    assert(Z52_CUBE_FIT_WORK_SIZE == Z52_LUT_PHOTO_FIT_WORK_SIZE);
    assert(Z52_CUBE_FIT_WORK_VA >= Z52_LUT_PHOTO_STAGE_VA + Z52_LUT_PHOTO_STAGE_SIZE);
    assert(Z52_CUBE_FIT_WORK_VA + Z52_CUBE_FIT_WORK_SIZE <= Z52_LUT_PHOTO_PREVIEW_VA);
    assert(Z52_LUT_PHOTO_PREVIEW_VA + Z52_LUT_PHOTO_PREVIEW_SIZE <= Z52_LUT_VIDEO_POOL_VA);

    /* ---- 1. Pending vs Active recovery isolation & SNOR untouched on unconfirmed/swapped card ---- */
    /* Pre-populate Word 3 with sibling fields (mist=5, grain=6, shutter=12, stock low byte 0xA7) */
    g_mock_p3 = 0x000000A7u;
    assert(z52_setting_set_photo_fx_mist(5u) == 1);
    assert(z52_setting_set_photo_fx_grain(6u) == 1);
    assert(z52_setting_set_shutter_sound_mode(12u) == 1);
    assert(z52_setting_set_photo_lut_slot(1u) == 1);
    assert(z52_setting_set_photo_lut_strength(0u) == 1); /* 100% -> 0 */

    /* P2-2: Verify PENDING state before first tick shows consistent Resel/重选 on parent & Reselect on row 0 */
    memset(g_mock_photo_state, 0, sizeof(g_mock_photo_state));
    memset(g_mock_isp_mipu_state, 0, sizeof(g_mock_isp_mipu_state));
    g_mock_lang = FW_LANG_EN;
    assert(strcmp(z52_photo_lut_menu_short_label(0u), "Resel") == 0);
    assert(z52_photo_lut_state()->recovery_state == Z52_PHOTO_REC_PENDING);
    g_mock_lang = FW_LANG_ZH;
    assert(strcmp(z52_photo_lut_menu_short_label(0u), "重选") == 0);
    g_mock_lang = FW_LANG_EN;

    /* Simulate cold boot with unconfirmed card (RESELECT) */
    memset(g_mock_photo_state, 0, sizeof(g_mock_photo_state));
    memset(g_mock_isp_mipu_state, 0, sizeof(g_mock_isp_mipu_state));
    g_recover_rc = Z52_ASSET_RECOVER_RESELECT;
    uint32_t saved_p4 = g_mock_p4;
    z52_photo_lut_tick();

    volatile z52_photo_lut_state_t *st = z52_photo_lut_state();
    assert(st->mode == 0u);                             /* Active mode MUST remain OFF! */
    assert(st->pending_slot == 1u);                     /* Pending slot isolated! */
    assert(st->recovery_state == Z52_PHOTO_REC_RESELECT);
    assert(g_mock_p4 == saved_p4);                      /* SNOR persisted slot NOT modified! */
    assert(z52_photo_lut_strength_is_disabled() == 1u); /* Strength disabled while unverified! */
    assert(strcmp(z52_photo_lut_menu_short_label(0u), "Resel") == 0);
    g_mock_lang = FW_LANG_ZH;
    assert(strcmp(z52_photo_lut_menu_short_label(0u), "重选") == 0);
    char cbuf[64];
    assert(strcmp(z52_photo_lut_panel_current_label(FW_LANG_ZH, cbuf, sizeof(cbuf)), "请重新选择") == 0);
    g_mock_lang = FW_LANG_EN;
    assert(strcmp(z52_photo_lut_panel_current_label(FW_LANG_EN, cbuf, sizeof(cbuf)), "Reselect") == 0);
    /* Unverified slot MUST NOT show HUD [PC] LUT or activate MIPU */
    z52_png_select_req_t png_req = { 0u, 0u, Z52_PNG_VARIANT_SOLID };
    z52_png_select_res_t png_res;
    memset(&png_res, 0, sizeof(png_res));
    z52_photo_lut_select_png(&png_req, &png_res);
    assert(png_res.replace == 0u);
    assert(z52_isp_mipu_ram()->active == 0u);
    assert(z52_photo_lut_strength_commit(1u) == Z52_COMMIT_ERR_REJECTED);

    /* Simulate cold boot with VERIFIED original card recovery */
    memset(g_mock_photo_state, 0, sizeof(g_mock_photo_state));
    memset(g_mock_isp_mipu_state, 0, sizeof(g_mock_isp_mipu_state));
    g_recover_rc = Z52_ASSET_RECOVER_OK;
    z52_photo_lut_tick();
    assert(st->mode == 1u && st->pending_slot == 0u && st->recovery_state == Z52_PHOTO_REC_VERIFIED);
    assert(z52_photo_lut_strength_is_disabled() == 0u);
    assert(strcmp(z52_photo_lut_menu_short_label(1u), "S01 100%") == 0);
    assert(strcmp(z52_photo_lut_panel_current_label(FW_LANG_EN, cbuf, sizeof(cbuf)), "S01 Kodak 2383") == 0);
    memset(&png_res, 0, sizeof(png_res));
    z52_photo_lut_select_png(&png_req, &png_res);
    assert(png_res.replace == 1u);

    /* ---- 2. All 4 strength SNOR encodings (100%->0, 25%->1, 50%->2, 75%->3) + sibling preservation ---- */
    static const struct { uint32_t ui_val; uint32_t snor_enc; const char *short_lbl; } k_str_cases[4] = {
        { 0u, 1u, "S01 25%"  },
        { 1u, 2u, "S01 50%"  },
        { 2u, 3u, "S01 75%"  },
        { 3u, 0u, "S01 100%" },
    };
    for (int i = 0; i < 4; i++) {
        assert(z52_photo_lut_strength_commit(k_str_cases[i].ui_val) == Z52_COMMIT_OK);
        uint32_t raw_enc = 99u;
        assert(z52_setting_read_photo_lut_strength(&raw_enc) == Z52_SETTING_STATUS_VALID);
        assert(raw_enc == k_str_cases[i].snor_enc);
        assert(strcmp(z52_photo_lut_menu_short_label(1u), k_str_cases[i].short_lbl) == 0);
        /* Verify sibling bits in Word 3 & stock low byte 0xA7 untouched! */
        uint32_t m_v = 0u, g_v = 0u, s_v = 0u;
        assert((g_mock_p3 & 0xFFu) == 0xA7u);
        assert(z52_setting_read_photo_fx_mist(&m_v) == Z52_SETTING_STATUS_VALID && m_v == 5u);
        assert(z52_setting_read_photo_fx_grain(&g_v) == Z52_SETTING_STATUS_VALID && g_v == 6u);
        assert(z52_setting_read_shutter_sound_mode(&s_v) == Z52_SETTING_STATUS_VALID && s_v == 12u);
        /* Simulate cold boot readback */
        memset(g_mock_photo_state, 0, sizeof(g_mock_photo_state));
        assert(z52_photo_lut_strength_get() == k_str_cases[i].ui_val);
        z52_photo_lut_tick();
        assert(st->mode == 1u && st->recovery_state == Z52_PHOTO_REC_VERIFIED);
    }

    /* ---- 3. Empty slot & replaced slot explicit errors + dual-card isolation ---- */
    z52_photo_lut_menu_on_open();
    /* Empty slot 2 -> explicit Z52_COMMIT_ERR_REJECTED */
    assert(z52_photo_lut_pick_slot(2u) == Z52_COMMIT_ERR_REJECTED);
    assert(st->last_select_err == Z52_ASSET_ERR_NOT_FOUND);
    assert(st->mode == 1u);
    /* Mutate on-disk S01 CRC after scan -> replaced slot MUST be rejected! */
    g_slot1_crc_override = 0xDEADBEEFu;
    assert(z52_photo_lut_select_slot(1u) == Z52_COMMIT_ERR_REJECTED);
    assert(st->last_select_err == Z52_ASSET_ERR_SLOT_CHANGED);
    assert(st->rescan_req == 1u);
    g_slot1_crc_override = 0u;
    /* P2-2: tick() consumes st->rescan_req when not recording */
    z52_photo_lut_tick();
    assert(st->rescan_req == 0u);
    /* Re-open & select S01 cleanly */
    z52_photo_lut_menu_on_open();
    assert(z52_photo_lut_select_slot(1u) == Z52_COMMIT_OK);
    assert(st->mode == 1u && strcmp(z52_photo_lut_menu_short_label(1u), "S01 100%") == 0);
    /* Dual-card isolation & P2-1: browsing Card B in Asset Manager keeps active Card A intact,
     * AND selector honors explicit managed_drive=='B' while displaying "Card B" / "B 卡" subtitle! */
    z52_photo_lut_mgr_desc.on_prepare_drive('B', 1u);
    assert(st->active_drive == 'A' && st->managed_drive == 'B');
    assert(strcmp(z52_photo_lut_menu_short_label(1u), "S01 100%") == 0);
    assert(strcmp(z52_photo_lut_panel_current_label(FW_LANG_EN, cbuf, sizeof(cbuf)), "S01 Kodak 2383") == 0);
    assert(z52_photo_lut_menu_get() == 0u);
    assert(z52_photo_lut_mgr_desc.is_slot_in_use(1u, 'A') == 1);
    assert(z52_photo_lut_mgr_desc.is_slot_in_use(1u, 'B') == 0);
    z52_photo_lut_menu_on_open();
    assert(st->managed_drive == 'B' && st->active_drive == 'A');
    assert(strcmp(z52_photo_lut_select_subtitle(FW_LANG_EN, cbuf, sizeof(cbuf)), "Card B") == 0);
    assert(strcmp(z52_photo_lut_select_subtitle(FW_LANG_ZH, cbuf, sizeof(cbuf)), "B 卡") == 0);
    /* Switch managed_drive back to A for subsequent single-card tests */
    z52_photo_lut_mgr_desc.on_prepare_drive('A', 1u);
    assert(strcmp(z52_photo_lut_select_subtitle(FW_LANG_EN, cbuf, sizeof(cbuf)), "Card A") == 0);
    assert(strcmp(z52_photo_lut_select_subtitle(FW_LANG_ZH, cbuf, sizeof(cbuf)), "A 卡") == 0);
    /* Scratch lock held across import */
    z52_file_ref_t dummy_fref;
    z52_slot_ref_t dummy_sref;
    memset(&dummy_fref, 0, sizeof(dummy_fref));
    memset(&dummy_sref, 0, sizeof(dummy_sref));
    dummy_sref.slot = 2u; dummy_sref.drive = 'B';
    g_mock_scratch_lock = 1u;
    assert(z52_photo_lut_mgr_desc.import_file(&dummy_fref, &dummy_sref, 0u) == Z52_ASSET_ERR_BUSY);
    g_mock_scratch_lock = 0u;
    g_import_saw_lock_held = 0;
    assert(z52_photo_lut_mgr_desc.import_file(&dummy_fref, &dummy_sref, 0u) == Z52_ASSET_ERR_NOT_FOUND);
    assert(g_import_saw_lock_held == 1 && g_mock_scratch_lock == 0u);

    /* ---- 4. Panel staged-edit + Main/Sub dial 1st-click + BACK 0-write + OK single commit + 4/5-layer nav ---- */
    z52_ui_mem_t *uim = z52_ui_mem();
    assert(z52_ui_mem_init(uim, g_mock_ui_pool, 32768u, 16384u, 16384u) == Z52_UI_MEM_OK);

    static const z52_bilingual_text_t k_str_vals[4] = {
        { "25%", "25%" }, { "50%", "50%" }, { "75%", "75%" }, { "100%", "100%" },
    };
    static const z52_widget_list_t k_list_cfg = {
        .title            = { "选择照片 LUT", "Select Photo LUT" },
        .fallback_options = NULL,
        .fallback_shorts  = NULL,
        .capacity         = 17u,
        .get_value        = z52_photo_lut_menu_get,
        .on_pick          = z52_photo_lut_select_slot,
        .on_open          = z52_photo_lut_menu_on_open,
        .get_option_label = z52_photo_lut_menu_option_label,
        .get_short_label  = z52_photo_lut_menu_short_label,
        .get_subtitle     = z52_photo_lut_select_subtitle,
    };
    static const z52_page_binding_t k_list_bind = {
        .page = &k_z52_widget_list_page.base, .config = &k_list_cfg,
        .feature_id = 1u, .page_id = 101u, .commit_nav = Z52_NAV_POP, .flags = 0u,
    };
    static const z52_widget_asset_mgr_t k_mgr4_cfg = {
        .title     = { "管理照片 LUT", "Manage Photo LUT" },
        .desc      = &z52_photo_lut_mgr_desc,
        .browse_io = &k_mock_bio,
    };
    static const z52_page_binding_t k_mgr4_bind = {
        .page = &k_z52_widget_am_home_page.base, .config = &k_mgr4_cfg,
        .feature_id = 1u, .page_id = 102u, .commit_nav = Z52_NAV_STAY,
        .flags = Z52_BIND_F_CARD_BOUND | Z52_BIND_F_USES_UI_POOL,
    };
    static const z52_widget_asset_mgr_t k_mgr5_cfg = {
        .title     = { "管理照片 LUT", "Manage Photo LUT" },
        .desc      = &k_test_5layer_mgr_desc,
        .browse_io = &k_mock_bio,
    };
    static const z52_page_binding_t k_mgr5_bind = {
        .page = &k_z52_widget_am_home_page.base, .config = &k_mgr5_cfg,
        .feature_id = 1u, .page_id = 103u, .commit_nav = Z52_NAV_STAY,
        .flags = Z52_BIND_F_CARD_BOUND | Z52_BIND_F_USES_UI_POOL,
    };
    static const z52_panel_row_desc_t k_panel_rows[3] = {
        {
            .row_id = 1u, .label = { "当前 LUT", "Current LUT" }, .kind = Z52_PANEL_ROW_SUBPAGE,
            .get_value_label = z52_photo_lut_panel_current_label, .sub_binding = &k_list_bind,
        },
        {
            .row_id = 2u, .label = { "强度", "Strength" }, .value_labels = k_str_vals,
            .kind = Z52_PANEL_ROW_STEPPER, .count = 4u, .previewable = 1u,
            .get_val = z52_photo_lut_strength_get, .set_val = z52_photo_lut_strength_commit,
            .on_preview = z52_photo_lut_strength_preview, .on_cancel = z52_photo_lut_strength_cancel,
            .on_retry_save = z52_photo_lut_strength_retry_save, .get_state_ver = z52_photo_lut_state_ver,
            .is_disabled = z52_photo_lut_strength_is_disabled,
            .disabled_reason = { "请先选择有效 LUT", "Select a LUT first" },
        },
        {
            .row_id = 3u, .label = { "管理 LUT", "Manage LUT" }, .kind = Z52_PANEL_ROW_SUBPAGE,
            .sub_binding = &k_mgr4_bind,
        },
    };
    static const z52_widget_panel_t k_panel_cfg = {
        .title = { "照片 LUT", "Photo LUT" }, .rows = k_panel_rows, .row_count = 3u,
        .get_value = z52_photo_lut_menu_get, .get_short_label = z52_photo_lut_menu_short_label,
    };
    static const z52_page_binding_t k_panel_bind = {
        .page = &k_z52_widget_panel_page.base, .config = &k_panel_cfg,
        .feature_id = 1u, .page_id = 100u, .commit_nav = Z52_NAV_STAY, .flags = Z52_BIND_F_USES_UI_POOL,
    };

    z52_view_stack_t *vs = z52_ui_view_stack();
    z52_view_stack_init(vs, 0u, 'A', g_mock_mgen_a, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, uim);
    assert(z52_view_push(vs, &k_panel_bind, 0u) == Z52_VIEW_OK);
    assert(vs->depth == 1u);

    /* Focus Row 1 (Strength, currently 3 = 100%) in opaque menu (disp_state=2 -> Value only) */
    g_mock_disp_va_state = 2u;
    vs->frames[0].row = 1u;
    uint32_t saves_before = g_mock_save_calls;
    uint32_t commits_before = st->strength_commits;
    /* Main dial 1st-click left -> enters edit + steps to 2 (75%), 0 writes, preview_active stays 0 in menu! */
    assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_L, 1) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && vs->edit.staged_val == 2);
    assert((vs->edit.flags & Z52_EDIT_F_PREVIEW_UNAVAIL) != 0u);
    assert(st->preview_active == 0u && z52_isp_mipu_ram()->preview_active == 0u);
    assert(g_mock_save_calls == saves_before && st->strength == 3u);
    /* Sub dial left 3 more clicks -> clamps at 0 (25%), still 0 writes! */
    assert(send_evt(vs, Z52_FW_EVT_SUB_DIAL_L, 1) == Z52_VIEW_EVT_CONSUMED);
    assert(send_evt(vs, Z52_FW_EVT_SUB_DIAL_L, 1) == Z52_VIEW_EVT_CONSUMED);
    assert(send_evt(vs, Z52_FW_EVT_SUB_DIAL_L, 1) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.staged_val == 0 && g_mock_save_calls == saves_before);
    /* BACK cancels with ZERO writes */
    assert(send_evt(vs, Z52_FW_EVT_BACK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && st->strength == 3u && g_mock_save_calls == saves_before);

    /* Unchanged edit + OK -> ZERO writes */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && vs->edit.staged_val == 3);
    assert(send_evt(vs, Z52_FW_EVT_RIGHT, 0) == Z52_VIEW_EVT_CONSUMED); /* Clamped at max 3 */
    assert(vs->edit.staged_val == 3 && vs->edit.dirty == 0u);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && g_mock_save_calls == saves_before && st->strength_commits == commits_before);

    /* Consecutive dial clicks + OK -> SINGLE commit, parent short label updates to "S01 50%" */
    assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_L, 1) == Z52_VIEW_EVT_CONSUMED);
    assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_L, 1) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.staged_val == 1 && g_mock_save_calls == saves_before);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && st->strength == 1u);
    assert(g_mock_save_calls == saves_before + 1u && st->strength_commits == commits_before + 1u);
    assert(strcmp(z52_photo_lut_menu_short_label(1u), "S01 50%") == 0);
    /* Re-press OK immediately -> enters edit (unchanged), OK again -> ZERO extra commits! */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(g_mock_save_calls == saves_before + 1u && st->strength_commits == commits_before + 1u);

    /* Same-slot source change (Card A S01 -> Card B S01) bumps biz_ver & invalidates active draft! */
    assert(send_evt(vs, Z52_FW_EVT_SUB_DIAL_R, 1) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && vs->edit.staged_val == 2);
    uint32_t ver_before = z52_photo_lut_state_ver();
    z52_photo_lut_mgr_desc.on_prepare_drive('B', 1u);
    assert(z52_photo_lut_pick_slot(1u) == Z52_COMMIT_OK);
    assert(z52_photo_lut_state_ver() != ver_before);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_DROPPED_STALE);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && st->strength == 1u); /* Draft revoked, NOT committed! */

    /* Forced exit (half-press) while editing -> cancels draft with ZERO writes and closes stack */
    saves_before = g_mock_save_calls;
    assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_R, 1) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && vs->edit.staged_val == 2);
    assert(send_evt(vs, Z52_FW_EVT_HALF_PRESS_EXIT, 0) == Z52_VIEW_EVT_CLOSED);
    assert(vs->depth == 0u && st->strength == 1u && g_mock_save_calls == saves_before);
    assert(z52_ui_mem_page_used(uim) == 0u); /* page_arena cleanly reclaimed! */

    /* Default 4-layer navigation: Panel(1) -> Manage(2) -> FilePicker(3) -> ImportSlots(4) -> pop back */
    z52_view_stack_init(vs, 0u, 'A', g_mock_mgen_a, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, uim);
    assert(z52_view_push(vs, &k_panel_bind, 0u) == Z52_VIEW_OK);
    /* Push List subpage from Row 0, verify nested Active tag & pop back to Row 0 */
    vs->frames[0].row = 0u;
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 2u);
    z52_ui_view_snapshot_t snap;
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert(snap.format_row_value != NULL);
    assert(snap.subtitle != NULL && strcmp(snap.subtitle, "Card B") == 0);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
    assert(snap.subtitle != NULL && strcmp(snap.subtitle, "B 卡") == 0);
    assert(send_evt(vs, Z52_FW_EVT_LEFT, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 1u && vs->frames[0].row == 0u);
    /* Push 4-layer Manage flow from Row 2 */
    vs->frames[0].row = 2u;
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED); /* depth 2: Manage Home */
    assert(vs->depth == 2u);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED); /* depth 3: FilePicker */
    assert(vs->depth == 3u);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED); /* depth 4: Import Slots (no options page) */
    assert(vs->depth == 4u);
    assert(send_evt(vs, Z52_FW_EVT_BACK, 0) == Z52_VIEW_EVT_CONSUMED); /* -> depth 3 */
    assert(send_evt(vs, Z52_FW_EVT_BACK, 0) == Z52_VIEW_EVT_CONSUMED); /* -> depth 2 */
    assert(send_evt(vs, Z52_FW_EVT_BACK, 0) == Z52_VIEW_EVT_CONSUMED); /* -> depth 1 (Panel Row 2!) */
    assert(vs->depth == 1u && vs->frames[0].row == 2u);

    /* Optional 5-layer navigation (with import options): Panel(1) -> Manage(2) -> FilePicker(3) -> Options(4) -> Slots(5) */
    assert(z52_view_push(vs, &k_mgr5_bind, 0u) == Z52_VIEW_OK);       /* depth 2: Manage Home */
    assert(vs->depth == 2u);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);  /* depth 3: FilePicker */
    assert(vs->depth == 3u);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);  /* depth 4: Options */
    assert(vs->depth == 4u);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);  /* depth 5: Import Slots */
    assert(vs->depth == 5u);
    assert(send_evt(vs, Z52_FW_EVT_BACK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(send_evt(vs, Z52_FW_EVT_BACK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(send_evt(vs, Z52_FW_EVT_BACK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(send_evt(vs, Z52_FW_EVT_BACK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 1u);
    z52_view_reset(vs, Z52_VIEW_RESET_NORMAL);
    assert(vs->depth == 0u && z52_ui_mem_page_used(uim) == 0u);

    /* ---- 5. G1 Concurrency Single Lock (LV slot 12 + Still FE slot 13) & Preview/Still Physical Isolation ---- */
    assert(z52_photo_lut_strength_commit(3u) == Z52_COMMIT_OK); /* Committed = 100% (rgb65 mid = 2400) */
    volatile z52_isp_mipu_ram_t *mp = z52_isp_mipu_ram();
    assert(mp->active == 1u);
    assert(mp->grade.rgb65[0][32] == 2400u);

    /* Stage-0 single lock test: LV slot 12 & Still FE slot 13 share lv_meta_s0_in_use for lv_meta+0x3D0 */
    g_mock_disp_va_state = 1u; /* LiveView active */
    uint8_t lv_meta[0x600], lv_orig[FW_PC_RECIPE_SIZE];
    uint8_t still_m[0x600], still_m_orig[FW_PC_RECIPE_SIZE];
    memset(lv_meta, 0, sizeof(lv_meta));
    memset(lv_orig, 0x5A, sizeof(lv_orig));
    memcpy(lv_meta + FW_PC_LV_META_RECIPE_OFF, lv_orig, FW_PC_RECIPE_SIZE);
    memset(still_m, 0, sizeof(still_m));
    memset(still_m_orig, 0x3C, sizeof(still_m_orig));
    memcpy(still_m + FW_PC_STILL_M_RECIPE_OFF, still_m_orig, FW_PC_RECIPE_SIZE);

    uint8_t lv_obj[0xB00];
    memset(lv_obj, 0, sizeof(lv_obj));
    *(uint64_t *)(lv_obj + FW_PC_LV_OBJ_META_OFF) = (uint64_t)(uintptr_t)lv_meta;
    uint64_t lv_s0_in[2] = { (uint64_t)(uintptr_t)lv_obj, 0ULL };
    uint64_t lv_s0_regs[8] = { (uint64_t)(uintptr_t)lv_s0_in, 0, 0, 0, 0, 0, 0, 0 };

    uint8_t still_fe_in[0x60];
    memset(still_fe_in, 0, sizeof(still_fe_in));
    *(uint64_t *)(still_fe_in + FW_PC_STILL_FE_X0_LV_OBJ_OFF) = (uint64_t)(uintptr_t)lv_obj;
    uint64_t sfe_regs[8] = { (uint64_t)(uintptr_t)still_fe_in, 0, 0, 0, 0, 0, 0, 0 };

    uint8_t still_r[0x800];
    memset(still_r, 0, sizeof(still_r));
    *(uint64_t *)(still_r + FW_MIPU_STILL_R_META_OFF) = (uint64_t)(uintptr_t)still_m;
    uint64_t still_be_in[8] = { (uint64_t)(uintptr_t)still_r, 0 };
    uint64_t sbe_regs[8] = { (uint64_t)(uintptr_t)still_be_in, 0, 0, 0, 0, 0, 0, 0 };

    /* Enter LV S0 -> acquires lv_meta_s0_in_use */
    z52_isp_pc_lv_stage0_before(lv_s0_regs);
    assert(mp->lv_meta_s0_in_use == 1u && mp->lv_s0_ok == 1u);
    assert(memcmp(lv_meta + FW_PC_LV_META_RECIPE_OFF, "NEUTRAL", 7u) == 0);
    /* Concurrent Still FE S0 on SAME lv_meta+0x3D0 MUST be blocked by single lock! */
    uint32_t bypass_before = mp->native_pc_bypass_count;
    z52_isp_pc_still_stage0_before(sfe_regs);
    assert(mp->still_s0_ok == 0u && mp->native_pc_bypass_count == bypass_before + 1u);
    assert(sfe_regs[4] == 0ULL && sfe_regs[5] == 0ULL);
    /* Concurrent Still BE S0 on DIFFERENT meta_m+0x300 uses still_be_s0_in_use independently */
    z52_isp_pc_still_stage0_before(sbe_regs);
    assert(mp->still_be_s0_in_use == 1u && mp->still_s0_ok == 1u);
    assert(memcmp(still_m + FW_PC_STILL_M_RECIPE_OFF, "NEUTRAL", 7u) == 0);
    z52_isp_pc_still_stage0_after(sbe_regs);
    assert(mp->still_be_s0_in_use == 0u);
    assert(memcmp(still_m + FW_PC_STILL_M_RECIPE_OFF, still_m_orig, FW_PC_RECIPE_SIZE) == 0);
    /* LV S0 finishes -> restores lv_meta+0x3D0 cleanly & releases lv_meta_s0_in_use */
    z52_isp_pc_lv_stage0_after(lv_s0_regs);
    assert(mp->lv_meta_s0_in_use == 0u);
    assert(memcmp(lv_meta + FW_PC_LV_META_RECIPE_OFF, lv_orig, FW_PC_RECIPE_SIZE) == 0);
    /* Now Still FE S0 succeeds cleanly & restores lv_meta+0x3D0 */
    z52_isp_pc_still_stage0_before(sfe_regs);
    assert(mp->lv_meta_s0_in_use == 1u && mp->still_s0_ok == 1u);
    z52_isp_pc_still_stage0_after(sfe_regs);
    assert(mp->lv_meta_s0_in_use == 0u);
    assert(memcmp(lv_meta + FW_PC_LV_META_RECIPE_OFF, lv_orig, FW_PC_RECIPE_SIZE) == 0);

    /* Physical Preview vs Still isolation in LiveView */
    g_mock_disp_va_state = 1u; /* LiveView visible */
    assert(z52_photo_lut_strength_preview(0, 10u) == 0); /* Stage 25% (rgb65 mid = 1200) */
    assert(st->preview_active == 1u && mp->preview_active == 1u);
    assert(mp->preview_grade_va != (uint64_t)(uintptr_t)&mp->grade);
    assert(mp->grade.rgb65[0][32] == 2400u); /* Committed grade UNTOUCHED (100%)! */

    /* LV S2 consumes temporary preview (1200) */
    static uint8_t lv_s2_out[0x3D00], still_s2_out[0x3E00];
    memset(lv_s2_out, 0, sizeof(lv_s2_out));
    memset(still_s2_out, 0, sizeof(still_s2_out));
    uint64_t lv_s2_ptr = (uint64_t)(uintptr_t)lv_s2_out;
    uint64_t lv_s2_regs[8] = { 0, (uint64_t)(uintptr_t)&lv_s2_ptr, 0, 0, 0, 0, 0, 0 };
    z52_isp_mipu_s2_single_before(lv_s2_regs);
    z52_isp_mipu_s2_single_after(lv_s2_regs);
    uint16_t lv_mid_r = *(uint16_t *)(lv_s2_out + FW_MIPU_S2_PRIMARY_COL_OFF + FW_MIPU_S2_RGB65_R_OFF + 32u * 2u);
    assert(lv_mid_r == 1200u);
    assert(mp->preview_apply_count == 1u);

    /* Still BE S2 ALWAYS reads committed grade (2400), NEVER temporary preview (1200)! */
    uint64_t st_s2_ptr = (uint64_t)(uintptr_t)still_s2_out;
    uint64_t st_s2_regs[8] = { (uint64_t)(uintptr_t)still_be_in, (uint64_t)(uintptr_t)&st_s2_ptr, 0, 0, 0, 0, 0, 0 };
    z52_isp_mipu_still_be_s2_before(st_s2_regs);
    z52_isp_mipu_still_be_s2_after(st_s2_regs);
    uint16_t still_mid_r = *(uint16_t *)(still_s2_out + FW_MIPU_S2_STILL_COL_OFF + FW_MIPU_S2_RGB65_R_OFF + 32u * 2u);
    assert(still_mid_r == 2400u);

    /* All 3 Still S0/S1 before hooks (slots 13, 3, 7) MUST atomically zero preview_active & revoke session! */
    /* Slot 13: pc_still_stage0_before */
    assert(mp->preview_active == 1u);
    z52_isp_pc_still_stage0_before(sbe_regs);
    z52_isp_pc_still_stage0_after(sbe_regs);
    assert(mp->preview_active == 0u && mp->preview_revoked_gen == 10u);
    /* Stale late LV preview with revoked gen 10 MUST be rejected! */
    assert(z52_photo_lut_strength_preview(0, 10u) == -1);
    assert(mp->preview_active == 0u);
    /* Next LV S2 (with stock dirty flags 0) MUST re-upload via gen mismatch & revert to committed 100% (2400)! */
    memset(lv_s2_out + FW_MIPU_S2_PRIMARY_FLG_OFF, 0, 22u);
    z52_isp_mipu_s2_single_before(lv_s2_regs);
    z52_isp_mipu_s2_single_after(lv_s2_regs);
    lv_mid_r = *(uint16_t *)(lv_s2_out + FW_MIPU_S2_PRIMARY_COL_OFF + FW_MIPU_S2_RGB65_R_OFF + 32u * 2u);
    assert(lv_mid_r == 2400u);

    /* Slot 3: still_fe_s1_before */
    assert(z52_photo_lut_strength_preview(1, 11u) == 0);
    assert(mp->preview_active == 1u);
    uint64_t s1_regs[8] = { 0 };
    z52_isp_mipu_still_fe_s1_before(s1_regs);
    assert(mp->preview_active == 0u && mp->preview_revoked_gen == 11u);
    assert(z52_photo_lut_strength_preview(1, 11u) == -1);

    /* Slot 7: still_be_s1_before */
    assert(z52_photo_lut_strength_preview(2, 12u) == 0);
    assert(mp->preview_active == 1u);
    z52_isp_mipu_still_be_s1_before(s1_regs);
    assert(mp->preview_active == 0u && mp->preview_revoked_gen == 12u);
    assert(z52_photo_lut_strength_preview(2, 12u) == -1);

    /* ---- 7. P1-1: Dual-card B-card hot-eject TOCTOU before next tick() ---- */
    /* Active LUT is on Card B while Card A stays mounted; hot-eject Card B WITHOUT calling tick() */
    z52_photo_lut_mgr_desc.on_prepare_drive('B', g_mock_mgen_b);
    assert(z52_photo_lut_pick_slot(1u) == Z52_COMMIT_OK);
    assert(st->mode == 1u && st->active_drive == 'B' && st->recovery_state == Z52_PHOTO_REC_VERIFIED);
    g_mock_disp_va_state = 1u; /* non-menu LV so preview would otherwise succeed */
    assert(z52_photo_lut_strength_preview(0, 20u) == 0);
    assert(mp->preview_active == 1u && st->preview_active == 1u);
    /* Hot-eject Card B (mount_gen becomes even=2 while Card A remains mounted=1), NO tick()! */
    uint32_t saves_pre_eject = g_mock_save_calls;
    uint32_t ver_pre_eject   = z52_photo_lut_state_ver();
    g_mock_mgen_b = 2u;
    assert(z52_photo_lut_strength_commit(0u) == Z52_COMMIT_ERR_REJECTED);
    assert(g_mock_save_calls == saves_pre_eject); /* ZERO SNOR write! */
    assert(st->mode == 0u && st->recovery_state == Z52_PHOTO_REC_RESELECT && st->pending_slot == 1u);
    assert(z52_photo_lut_state_ver() != ver_pre_eject);
    assert(mp->active == 0u && mp->preview_active == 0u && st->preview_active == 0u);
    assert(z52_photo_lut_strength_is_disabled() == 1u);
    /* Re-mount Card B (mgen=3), re-activate, then hot-eject (mgen=4) and check is_disabled & preview directly */
    g_mock_mgen_b = 3u;
    z52_photo_lut_mgr_desc.on_prepare_drive('B', g_mock_mgen_b);
    assert(z52_photo_lut_pick_slot(1u) == Z52_COMMIT_OK);
    assert(z52_photo_lut_strength_is_disabled() == 0u);
    g_mock_mgen_b = 4u;
    assert(z52_photo_lut_strength_preview(2, 21u) == -1);
    assert(st->mode == 0u && st->recovery_state == Z52_PHOTO_REC_RESELECT);
    assert(z52_photo_lut_strength_is_disabled() == 1u);
    g_mock_mgen_b = 5u;

    /* OFF restores cleanly & disables Strength */
    assert(z52_photo_lut_pick_slot(0u) == Z52_COMMIT_OK);
    z52_photo_lut_tick();
    assert(mp->active == 0u && mp->preview_active == 0u);
    assert(z52_photo_lut_strength_is_disabled() == 1u);
    printf("HOST_PHOTO_LUT_C6_PHASE3B_OK\n");
    return 0;
}
""",
                encoding="utf-8",
            )
            mipu_c = td_path / "z52_isp_mipu.c"
            mipu_c.write_text((RUNTIME_DIR / "drivers" / "z52_isp_mipu.c").read_text(encoding="utf-8"), encoding="utf-8")
            mipu_still_c = td_path / "z52_isp_mipu_still.c"
            mipu_still_c.write_text((RUNTIME_DIR / "drivers" / "z52_isp_mipu_still.c").read_text(encoding="utf-8"), encoding="utf-8")
            crc_c = td_path / "z52_crc32.c"
            crc_c.write_text((RUNTIME_DIR / "services" / "z52_crc32.c").read_text(encoding="utf-8"), encoding="utf-8")
            str_c = td_path / "z52_str.c"
            str_c.write_text((RUNTIME_DIR / "services" / "z52_str.c").read_text(encoding="utf-8"), encoding="utf-8")
            uikit_c = td_path / "z52_ui_kit.c"
            uikit_c.write_text((RUNTIME_DIR / "ui" / "z52_ui_kit.c").read_text(encoding="utf-8"), encoding="utf-8")

            run_res = compile_and_run_host_c(
                self,
                [
                    mipu_c,
                    mipu_still_c,
                    crc_c,
                    str_c,
                    uikit_c,
                    RUNTIME_DIR / "services" / "z52_file_browse.c",
                    RUNTIME_DIR / "ui" / "z52_ui_memory.c",
                    RUNTIME_DIR / "ui" / "z52_view_stack.c",
                    RUNTIME_DIR / "ui" / "z52_widgets.c",
                    RUNTIME_DIR / "ui" / "widgets" / "panel.c",
                    RUNTIME_DIR / "ui" / "widgets" / "list.c",
                    RUNTIME_DIR / "ui" / "widgets" / "file_picker.c",
                    RUNTIME_DIR / "ui" / "widgets" / "asset_mgr.c",
                    RUNTIME_DIR / "ui" / "widgets" / "confirm.c",
                    PHOTO_LUT_DIR / "photo_lut.c",
                    harness_c,
                ],
                include_dirs=[
                    mock_inc,
                    RUNTIME_DIR / "core",
                    RUNTIME_DIR / "services",
                    RUNTIME_DIR / "drivers",
                    RUNTIME_DIR / "ui",
                    RUNTIME_DIR / "codecs",
                    PHOTO_LUT_DIR,
                ],
                extra_flags=("-Wall", "-Wextra", "-Werror", "-DZ52_I18N_HOST_TEST", "-DZ52_FILE_BROWSE_HOST_STANDALONE"),
                work_dir=td_path,
                include_runtime=False,
                include_fw=False,
                exe_name="harness",
            )
            self.assertIn("HOST_PHOTO_LUT_C6_PHASE3B_OK", run_res.stdout)

    def test_real_asset_svc_and_card_cfg_zero_cfg_mutation_on_rejected_slot(self) -> None:
        """P0-2 real-C regression: link REAL z52_asset_svc.c + z52_card_cfg.c + z52_cube_fit_photo.c
        and verify rejected replaced/malformed slots leave A:\\Z52\\WL.CFG byte-for-byte untouched
        so original verified S01 recovers cleanly after cold reboot."""
        if not shutil.which("clang"):
            self.skipTest("host clang not available")

        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            mock_inc = td_path / "mock_inc"
            mock_inc.mkdir()

            (mock_inc / "z52_ram_slots.h").write_text(
                r"""
#ifndef Z52_RAM_SLOTS_H
#define Z52_RAM_SLOTS_H
#include <stdint.h>
extern uint8_t g_mock_photo_state[1024];
extern uint8_t g_mock_isp_mipu_state[4096];
extern uint8_t g_mock_asset_svc_ram[2048];
extern uint8_t g_mock_card_cfg_ram[2048];
extern uint8_t g_mock_file_browse_ram[256];
#define Z52_RAM_PHOTO_LUT_VA    ((uint64_t)(uintptr_t)g_mock_photo_state)
#define Z52_RAM_PHOTO_LUT_SIZE  1024u
#define Z52_RAM_ISP_MIPU_VA     ((uint64_t)(uintptr_t)g_mock_isp_mipu_state)
#define Z52_RAM_ISP_MIPU_SIZE   4096u
#define Z52_RAM_ASSET_SVC_VA    ((uint64_t)(uintptr_t)g_mock_asset_svc_ram)
#define Z52_RAM_ASSET_SVC_SIZE  2048u
#define Z52_RAM_CARD_CFG_VA     ((uint64_t)(uintptr_t)g_mock_card_cfg_ram)
#define Z52_RAM_CARD_CFG_SIZE   2048u
#define Z52_RAM_FILE_BROWSE_VA  ((uint64_t)(uintptr_t)g_mock_file_browse_ram)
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
extern uint8_t g_mock_photo_pool[64][4096];
extern uint32_t g_mock_scratch_lock;
extern uint8_t g_mock_qsd_staging[128];
extern uint8_t g_mock_qsd_vfs[2112];
extern uint8_t g_mock_loader_buf[4096];
#define Z52_UI_SHARED_RAM_VA    ((uint64_t)(uintptr_t)g_mock_ui_ram)
#define Z52_UI_SHARED_RAM_SIZE  0x4000u
#define Z52_LUT_POOL_VA         ((uint64_t)(uintptr_t)&g_mock_photo_pool[0][0])
#define Z52_LUT_POOL_HOST_DYNAMIC 1
#define Z52_STATE_RAM_VA        ((uint64_t)(uintptr_t)&g_mock_scratch_lock - 0x98ULL)
#define Z52_QEMU_STAGING_VA     ((uint64_t)(uintptr_t)g_mock_qsd_staging)
#define Z52_QEMU_VFS_VA         ((uint64_t)(uintptr_t)g_mock_qsd_vfs)
#define Z52_RAM_LOADER_VA       ((uint64_t)(uintptr_t)g_mock_loader_buf)
#define Z52_MM_UI_POOL_PAGE_ARENA_SIZE 0x8000u
#define Z52_MM_UI_POOL_OBJ_BLOCK_SIZE  0x4000u
#define Z52_MM_UI_POOL_DRAW_BATCH_SIZE 0x4000u
#define FW_DRAM_BASE                   0x0ULL
#define FW_DRAM_LIMIT                  0xFFFFFFFFFFFFFF00ULL
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_fw_addrs_gen.h").write_text(
                "#ifndef Z52_FW_ADDRS_GEN_H\n#define Z52_FW_ADDRS_GEN_H\n#endif\n",
                encoding="utf-8",
            )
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
extern uint32_t g_mock_shoot_mode, g_mock_disp_va_state, g_mock_be_active_cnt, g_mock_rec_state;
#define FW_PERSIST_WORD_VA       ((uint64_t)(uintptr_t)&g_mock_p1)
#define FW_PERSIST_WORD2_VA      ((uint64_t)(uintptr_t)&g_mock_p2)
#define FW_PERSIST_WORD3_VA      ((uint64_t)(uintptr_t)&g_mock_p3)
#define FW_PERSIST_WORD4_VA      ((uint64_t)(uintptr_t)&g_mock_p4)
#define FW_PERSIST_WORD5_VA      ((uint64_t)(uintptr_t)&g_mock_p5)
#define FW_SHOOT_MODE_VA         ((uint64_t)(uintptr_t)&g_mock_shoot_mode)
#define FW_DISP_VA_STATE_VA      ((uint64_t)(uintptr_t)&g_mock_disp_va_state)
#define FW_STILL_BE_ACTIVE_CNT_VA ((uint64_t)(uintptr_t)&g_mock_be_active_cnt)
#define FW_MOVIE_REC_STATE_VA    ((uint64_t)(uintptr_t)&g_mock_rec_state)
#define FW_REC_ACTIVE_VA         ((uint64_t)(uintptr_t)&g_mock_rec_state)
#define FW_SD_MOUNT_A_VA         0ULL
#define FW_SD_MOUNT_B_VA         0ULL
#define FW_FS_O_RDONLY           0x000u
#define FW_FS_O_WRONLY           0x001u
#define FW_FS_O_CREAT            0x100u
#define FW_FS_O_CREAT_WRONLY     0x101u
#define FW_FS_O_TRUNC            0x200u
#define FW_FS_O_REPLACE          0x301u
#define FW_FS_ATTR_NONE          0x00u
#define FW_FS_ATTR_READONLY      0x01u
#define FW_FS_ATTR_SUBDIR        0x10u
#define FW_FS_ATTR_ARCHIVE       0x20u
#define FW_FS_DIR_ATTR_ALL       0x37u
#define FW_FS_STAT_BUF_SIZE      0x240u
#define FW_FS_ENTRY_LFN_OFF      0x0Eu
#define FW_FS_ENTRY_ATTR_OFF     0x20Eu
#define FW_FS_STAT_SIZE_LO_OFF   0x218u
#define FW_FS_STAT_SIZE_HI_OFF   0x21Cu
#define FW_FS_REL_PATH_MAX       127u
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
static inline void z52_mem_copy_to_vol(volatile void *d, const void *s, size_t n) {
    volatile uint8_t *dp = (volatile uint8_t *)d;
    const uint8_t *sp = (const uint8_t *)s;
    for (size_t i = 0; i < n; i++) dp[i] = sp[i];
}
static inline void z52_mem_copy_vol(volatile void *d, const volatile void *s, size_t n) {
    volatile uint8_t *dp = (volatile uint8_t *)d;
    const volatile uint8_t *sp = (const volatile uint8_t *)s;
    for (size_t i = 0; i < n; i++) dp[i] = sp[i];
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
#define Z52_FEAT_PHOTO_LUT (1u << 6)
static inline int z52_feature_enabled(uint32_t bit) { (void)bit; return 1; }
static inline void z52_gate_arm_from_menu(void) {}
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
static inline uint32_t z52_lv_pipe_get_lut_gen(void) { return z52_core_ram()->lv.lut_gen; }
static inline uint32_t z52_lv_pipe_bump_lut_gen(void) { return ++z52_core_ram()->lv.lut_gen; }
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
            from features.audio.shutter_sound.feature import ShutterSoundFeature
            from features.photo.photo_fx.feature import PhotoFxFeature
            from z52patch.settings_gen import collect_and_validate_settings, generate_settings_header
            from z52patch.target import Z52_C120_PROFILE
            generate_settings_header(
                collect_and_validate_settings(
                    [PhotoLutFeature(), PhotoFxFeature(), ShutterSoundFeature()],
                    target=Z52_C120_PROFILE,
                ),
                mock_inc / "z52_settings_gen.h",
            )
            (mock_inc / "z52_settings.h").write_text((RUNTIME_DIR / "services" / "z52_settings.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock_inc / "z52_isp_mipu_addrs.h").write_text(
                (FW_DIR / "z52_isp_mipu_addrs.h").read_text(encoding="utf-8"),
                encoding="utf-8",
            )
            (mock_inc / "z52_hud_addrs.h").write_text(
                (FW_DIR / "z52_hud_addrs.h").read_text(encoding="utf-8"),
                encoding="utf-8",
            )
            (mock_inc / "z52_png_service.h").write_text(
                (RUNTIME_DIR / "drivers" / "z52_png_service.h").read_text(encoding="utf-8"),
                encoding="utf-8",
            )
            (mock_inc / "z52_lut_io.h").write_text(
                (RUNTIME_DIR / "services" / "z52_lut_io.h").read_text(encoding="utf-8"),
                encoding="utf-8",
            )

            harness_c = td_path / "harness_real_cfg.c"
            harness_c.write_text(
                r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "photo_lut.h"
#include "z52_asset_svc.h"
#include "z52_card_cfg.h"
#include "z52_crc32.h"
#include "z52_cube_fit.h"
#include "z52_fs.h"
#include "z52_isp_mipu.h"
#include "z52_loader.h"
#include "z52_str.h"
#include "z52_ui_kit.h"

uint32_t g_mock_p1 = 0u, g_mock_p2 = 0u, g_mock_p3 = 0u, g_mock_p4 = 0u, g_mock_p5 = 0u;
uint32_t g_mock_mgen_a = 3u, g_mock_mgen_b = 5u;
uint32_t g_mock_shoot_mode = 0u, g_mock_disp_va_state = 1u, g_mock_be_active_cnt = 0u, g_mock_rec_state = 0u;
uint32_t g_mock_scratch_lock = 0u;
uint8_t  g_mock_ui_ram[0x4000];
uint8_t  g_mock_photo_state[1024];
uint8_t  g_mock_isp_mipu_state[4096];
uint8_t  g_mock_asset_svc_ram[2048];
uint8_t  g_mock_card_cfg_ram[2048];
uint8_t  g_mock_file_browse_ram[256];
uint8_t  g_mock_photo_pool[64][4096];
uint8_t  g_mock_qsd_staging[128];
uint8_t  g_mock_qsd_vfs[2112];
uint8_t  g_mock_loader_buf[4096];
z52_core_ram_t g_mock_core_ram;
uint32_t z52_ui_effective_lang(void) { return FW_LANG_EN; }
int  z52_persist_read_raw(uint16_t *out) { return z52_persist_word_read_raw(FW_PERSIST_WORD_VA, out); }
void z52_persist_set_field(uint32_t shift, uint32_t mask, uint32_t val) {
    z52_persist_word_set_field(FW_PERSIST_WORD_VA, shift, mask, val);
}

/* ---- Minimal in-memory FAT store backing fw_fs_* for REAL z52_asset_svc.c & z52_card_cfg.c ---- */
typedef struct {
    int used;
    char path[128];
    uint8_t data[4096];
    uint32_t len;
} mem_file_t;

static mem_file_t g_files[24];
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
    for (int i = 0; i < 24; i++) {
        if (g_files[i].used && ci_eq(g_files[i].path, path)) return i;
    }
    return -1;
}

static int put_file(const char *path, const void *data, uint32_t len) {
    int idx = find_file(path);
    if (idx < 0) {
        for (int i = 0; i < 24; i++) {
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

/* Implement z52_fs.h runtime functions over our in-memory FAT store */
void z52_fs_dcache_clean(const void *buf, uint32_t len) { (void)buf; (void)len; }
void z52_fs_dcache_inv(void *buf, uint32_t len) { (void)buf; (void)len; }
int  z52_fs_is_mounted(void) { return 1; }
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

/* Build a real 3,264 B .ZPL binary with valid CRC32 */
static void make_zpl(uint8_t out[Z52_ZPL_FILE_SIZE], const char *name, const char *short_name, uint16_t mid_base, uint32_t grade_flags) {
    memset(out, 0, Z52_ZPL_FILE_SIZE);
    z52_mipu_grade_t *g = (z52_mipu_grade_t *)(void *)(out + Z52_ZPL_HDR_SIZE);
    for (uint32_t s = 0u; s < 4u; s++) {
        g[s].cmat[0] = 1024; g[s].cmat[4] = 1024; g[s].cmat[8] = 1024;
        for (int ch = 0; ch < 3; ch++) {
            for (int k = 0; k < 65; k++) {
                g[s].rgb65[ch][k] = (k == 32) ? (uint16_t)(mid_base + s * 100u) : (uint16_t)(k == 64 ? 4095u : (k << 6));
            }
        }
        for (int b = 0; b < 32; b++) { g[s].cpxs[0][b] = 256; g[s].cpxs[3][b] = 256; }
        g[s].flags = grade_flags;
    }
    z52_zpl_header_t *h = (z52_zpl_header_t *)(void *)out;
    h->magic = Z52_ZPL_MAGIC;
    h->version = Z52_ZPL_VERSION;
    h->grade_count = Z52_ZPL_GRADE_COUNT;
    h->base_profile = Z52_MIPU_BASE_NEUTRAL;
    h->payload_crc32 = z52_crc32(out + Z52_ZPL_HDR_SIZE, Z52_ZPL_PAYLOAD_SIZE);
    h->cube_size = 17u;
    strncpy(h->name, name, sizeof(h->name) - 1u);
    strncpy(h->short_name, short_name, sizeof(h->short_name) - 1u);
}

int main(void) {
    z52_loader_ram_t *lram = (z52_loader_ram_t *)(void *)g_mock_loader_buf;
    lram->st.magic = Z52_LOADER_MAGIC;
    lram->st.loaded = 1u;
    lram->patch_drive = 'A';
    lram->patch_mount_gen = g_mock_mgen_a;
    uint8_t zpl1[Z52_ZPL_FILE_SIZE], zpl2[Z52_ZPL_FILE_SIZE], zpl2_rep[Z52_ZPL_FILE_SIZE], zpl2_bad[Z52_ZPL_FILE_SIZE];
    make_zpl(zpl1,     "Kodak A",  "KodakA", 1200u, Z52_MIPU_GRADE_VALID);
    make_zpl(zpl2,     "Fuji A",   "FujiA",  1500u, Z52_MIPU_GRADE_VALID);
    make_zpl(zpl2_rep, "Evil Rep", "Evil",   1900u, Z52_MIPU_GRADE_VALID);
    make_zpl(zpl2_bad, "Bad Grd",  "Bad",    1700u, 0u); /* valid ZPL CRC32, invalid grade flags! */

    put_file("A:\\Z52\\LIB\\PHOTO\\S01.ZPL", zpl1, sizeof(zpl1));
    put_file("A:\\Z52\\LIB\\PHOTO\\S02.ZPL", zpl2, sizeof(zpl2));

    /* 1. Scan & select valid S01 -> real Z52/CFG0.BIN (or CFG1.BIN) is written */
    z52_photo_lut_menu_on_open();
    assert(z52_photo_lut_pick_slot(1u) == Z52_COMMIT_OK);
    volatile z52_photo_lut_state_t *st = z52_photo_lut_state();
    assert(st->mode == 1u && st->recovery_state == Z52_PHOTO_REC_VERIFIED);

    int c0 = find_file("A:\\Z52\\CFG0.BIN");
    int c1 = find_file("A:\\Z52\\CFG1.BIN");
    assert((c0 >= 0 && g_files[c0].len > 0u) || (c1 >= 0 && g_files[c1].len > 0u));
    uint8_t cfg0_snap[4096], cfg1_snap[4096];
    uint32_t cfg0_len = (c0 >= 0) ? g_files[c0].len : 0u;
    uint32_t cfg1_len = (c1 >= 0) ? g_files[c1].len : 0u;
    if (c0 >= 0) memcpy(cfg0_snap, g_files[c0].data, cfg0_len);
    if (c1 >= 0) memcpy(cfg1_snap, g_files[c1].data, cfg1_len);
    uint8_t witness_snap = st->snor_witness;
    assert(witness_snap >= 1u && witness_snap <= 3u);

    /* 2a. Externally replace S02.ZPL after scan -> pick_slot(2) MUST reject with ZERO CFG0/CFG1 mutation! */
    put_file("A:\\Z52\\LIB\\PHOTO\\S02.ZPL", zpl2_rep, sizeof(zpl2_rep));
    assert(z52_photo_lut_pick_slot(2u) == Z52_COMMIT_ERR_REJECTED);
    assert(st->last_select_err == Z52_ASSET_ERR_SLOT_CHANGED);
    assert(st->mode == 1u && st->snor_witness == witness_snap);
    assert(find_file("A:\\Z52\\CFG0.BIN") == c0);
    assert(find_file("A:\\Z52\\CFG1.BIN") == c1);
    if (c0 >= 0) assert(g_files[c0].len == cfg0_len && memcmp(g_files[c0].data, cfg0_snap, cfg0_len) == 0);
    if (c1 >= 0) assert(g_files[c1].len == cfg1_len && memcmp(g_files[c1].data, cfg1_snap, cfg1_len) == 0);

    /* 2b. Replace S02.ZPL with malformed grade flags & sync cached CRC/size so it passes CRC check
     *     and hits grade/format validation -> MUST reject with ZERO CFG0/CFG1 mutation! */
    put_file("A:\\Z52\\LIB\\PHOTO\\S02.ZPL", zpl2_bad, sizeof(zpl2_bad));
    st->slot_full_crc[1] = z52_crc32(zpl2_bad, sizeof(zpl2_bad));
    st->slot_file_size[1] = sizeof(zpl2_bad);
    assert(z52_photo_lut_pick_slot(2u) == Z52_COMMIT_ERR_REJECTED);
    assert(st->last_select_err == Z52_ASSET_ERR_FORMAT);
    assert(st->mode == 1u && st->snor_witness == witness_snap);
    assert(find_file("A:\\Z52\\CFG0.BIN") == c0);
    assert(find_file("A:\\Z52\\CFG1.BIN") == c1);
    if (c0 >= 0) assert(g_files[c0].len == cfg0_len && memcmp(g_files[c0].data, cfg0_snap, cfg0_len) == 0);
    if (c1 >= 0) assert(g_files[c1].len == cfg1_len && memcmp(g_files[c1].data, cfg1_snap, cfg1_len) == 0);

    /* 2c. Cold reboot: zero ALL RAM (photo_lut, asset_svc, card_cfg, mipu, pool), keep SNOR + WL.CFG!
     *     Original verified S01 ("Kodak A") MUST recover cleanly! */
    memset(g_mock_photo_state, 0, sizeof(g_mock_photo_state));
    memset(g_mock_isp_mipu_state, 0, sizeof(g_mock_isp_mipu_state));
    memset(g_mock_asset_svc_ram, 0, sizeof(g_mock_asset_svc_ram));
    memset(g_mock_card_cfg_ram, 0, sizeof(g_mock_card_cfg_ram));
    memset(g_mock_photo_pool, 0, sizeof(g_mock_photo_pool));
    z52_photo_lut_tick();
    assert(st->mode == 1u && st->recovery_state == Z52_PHOTO_REC_VERIFIED);
    assert(strcmp((const char *)st->active_name, "Kodak A") == 0);
    assert(z52_isp_mipu_ram()->active == 1u);
    assert(z52_isp_mipu_ram()->grade.rgb65[0][32] == 1500u); /* 100% strength = 1200 + 3*100 */

    printf("HOST_PHOTO_LUT_REAL_ASSET_CFG_OK\n");
    return 0;
}
""",
                encoding="utf-8",
            )

            # Copy services C files into td_path so #include "z52_fs.h" / "z52_loader.h" resolve via mock_inc
            card_cfg_c = td_path / "z52_card_cfg.c"
            card_cfg_c.write_text((RUNTIME_DIR / "services" / "z52_card_cfg.c").read_text(encoding="utf-8"), encoding="utf-8")
            file_browse_c = td_path / "z52_file_browse.c"
            file_browse_c.write_text((RUNTIME_DIR / "services" / "z52_file_browse.c").read_text(encoding="utf-8"), encoding="utf-8")
            asset_svc_c = td_path / "z52_asset_svc.c"
            asset_svc_c.write_text((RUNTIME_DIR / "services" / "z52_asset_svc.c").read_text(encoding="utf-8"), encoding="utf-8")
            run_res = compile_and_run_host_c(
                self,
                [
                    RUNTIME_DIR / "drivers" / "z52_isp_mipu.c",
                    RUNTIME_DIR / "drivers" / "z52_isp_mipu_still.c",
                    RUNTIME_DIR / "services" / "z52_crc32.c",
                    RUNTIME_DIR / "services" / "z52_str.c",
                    card_cfg_c,
                    file_browse_c,
                    asset_svc_c,
                    RUNTIME_DIR / "codecs" / "z52_cube_fit.c",
                    RUNTIME_DIR / "codecs" / "z52_cube_fit_photo.c",
                    RUNTIME_DIR / "ui" / "z52_ui_kit.c",
                    PHOTO_LUT_DIR / "photo_lut.c",
                    harness_c,
                ],
                include_dirs=[
                    mock_inc,
                    RUNTIME_DIR / "core",
                    RUNTIME_DIR / "services",
                    RUNTIME_DIR / "drivers",
                    RUNTIME_DIR / "ui",
                    RUNTIME_DIR / "codecs",
                    PHOTO_LUT_DIR,
                ],
                extra_flags=("-Wall", "-Wextra", "-Werror", "-DZ52_I18N_HOST_TEST"),
                work_dir=td_path,
                include_runtime=False,
                include_fw=False,
                exe_name="harness_real_cfg",
            )
            self.assertIn("HOST_PHOTO_LUT_REAL_ASSET_CFG_OK", run_res.stdout)

    def test_cpxs_continuous_ray_reprojected_composition(self) -> None:
        """Verify z52_isp_mipu_compose_cpxs_continuous eliminates hue-seam jumps across
        rotating non-identity stock_cpxs, writes identity for mono, and clamps direct lut."""
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            mock_inc = td_path / "mock_inc"
            mock_inc.mkdir()
            (mock_inc / "fw_api.h").write_text(
                "#ifndef FW_API_H\n#define FW_API_H\n#include <stdint.h>\n#include <stddef.h>\n"
                "extern uint32_t g_sm, g_ds, g_rec, g_be;\n"
                "#define FW_SHOOT_MODE_VA ((uint64_t)(uintptr_t)&g_sm)\n"
                "#define FW_DISP_VA_STATE_VA ((uint64_t)(uintptr_t)&g_ds)\n"
                "#define FW_MOVIE_REC_STATE_VA ((uint64_t)(uintptr_t)&g_rec)\n"
                "#define FW_STILL_BE_ACTIVE_CNT_VA ((uint64_t)(uintptr_t)&g_be)\n"
                "#endif\n",
                encoding="utf-8",
            )
            (mock_inc / "z52_ram.h").write_text(
                "#ifndef Z52_RAM_H\n#define Z52_RAM_H\n#include <stdint.h>\n"
                "extern uint8_t g_mipu_ram[4096];\n"
                "#define Z52_RAM_ISP_MIPU_VA ((uint64_t)(uintptr_t)g_mipu_ram)\n"
                "#define Z52_RAM_ISP_MIPU_SIZE 4096u\n"
                "#endif\n",
                encoding="utf-8",
            )
            (mock_inc / "z52_mem.h").write_text(
                "#ifndef Z52_MEM_H\n#define Z52_MEM_H\n#include <stddef.h>\n#include <stdint.h>\n"
                "static inline void z52_mem_wmb(void) {}\n"
                "static inline void z52_mem_copy_to_vol(volatile void *d, const void *s, size_t n) {\n"
                "    volatile uint8_t *dp = (volatile uint8_t *)d; const uint8_t *sp = (const uint8_t *)s;\n"
                "    for (size_t i = 0; i < n; i++) dp[i] = sp[i];\n"
                "}\n"
                "static inline void z52_mem_copy_vol(volatile void *d, const volatile void *s, size_t n) {\n"
                "    volatile uint8_t *dp = (volatile uint8_t *)d; const volatile uint8_t *sp = (const volatile uint8_t *)s;\n"
                "    for (size_t i = 0; i < n; i++) dp[i] = sp[i];\n"
                "}\n"
                "#endif\n",
                encoding="utf-8",
            )
            (mock_inc / "z52_isp_mipu_addrs.h").write_text(
                (FW_DIR / "z52_isp_mipu_addrs.h").read_text(encoding="utf-8"),
                encoding="utf-8",
            )
            test_c = td_path / "test_cpxs.c"
            test_c.write_text(
                r"""
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "z52_isp_mipu_internal.h"

uint32_t g_sm = 0u, g_ds = 1u, g_rec = 0u, g_be = 0u;
uint8_t  g_mipu_ram[4096];

int main(void) {
    const double pi = 3.14159265358979323846;
    /* Build C0-continuous LUT CPXS (strong sector-dependent gain + luma shift) */
    volatile int16_t lut[6][32];
    double lu_node[32], lv_node[32], ly_node[32];
    for (int i = 0; i < 32; i++) {
        double th = i * pi / 16.0;
        double gain = 1.0 + 0.35 * sin(2.0 * th);
        double rot  = 0.18 * cos(th);
        lu_node[i] = gain * cos(th + rot);
        lv_node[i] = gain * sin(th + rot);
        ly_node[i] = 0.25 * cos(3.0 * th);
    }
    double det = sin(pi / 16.0);
    for (int i = 0; i < 32; i++) {
        int j = (i + 1) & 31;
        double ci = cos(i * pi / 16.0), si = sin(i * pi / 16.0);
        double cj = cos(j * pi / 16.0), sj = sin(j * pi / 16.0);
        lut[0][i] = (int16_t)llround(256.0 * (lu_node[i] * sj - lu_node[j] * si) / det);
        lut[1][i] = (int16_t)llround(256.0 * (lu_node[j] * ci - lu_node[i] * cj) / det);
        lut[2][i] = (int16_t)llround(256.0 * (lv_node[i] * sj - lv_node[j] * si) / det);
        lut[3][i] = (int16_t)llround(256.0 * (lv_node[j] * ci - lv_node[i] * cj) / det);
        lut[4][i] = (int16_t)llround(256.0 * (ly_node[i] * sj - ly_node[j] * si) / det);
        lut[5][i] = (int16_t)llround(256.0 * (ly_node[j] * ci - ly_node[i] * cj) / det);
    }

    /* Non-identity rotating stock_cpxs (18 deg hue rotation + 1.1x chroma + luma tilt) */
    volatile int16_t stk[6][32];
    double s_rot = 18.0 * pi / 180.0;
    for (int i = 0; i < 32; i++) {
        stk[0][i] = (int16_t)llround(256.0 * 1.10 * cos(s_rot));
        stk[1][i] = (int16_t)llround(-256.0 * 1.10 * sin(s_rot));
        stk[2][i] = (int16_t)llround(256.0 * 1.10 * sin(s_rot));
        stk[3][i] = (int16_t)llround(256.0 * 1.10 * cos(s_rot));
        stk[4][i] = 16;
        stk[5][i] = -12;
    }

    volatile int16_t out[6][32];
    volatile int16_t *dst[6] = { out[0], out[1], out[2], out[3], out[4], out[5] };

    /* 1. Continuous composition with non-identity rotating stock_cpxs */
    z52_isp_mipu_compose_cpxs_continuous(lut, stk, 1, 0, dst);
    for (int i = 0; i < 32; i++) {
        int prev = (i - 1) & 31;
        double u = cos(i * pi / 16.0), v = sin(i * pi / 16.0);
        for (int ch = 0; ch < 3; ch++) {
            double left  = ((double)out[ch * 2][prev] * u + (double)out[ch * 2 + 1][prev] * v) / 256.0;
            double right = ((double)out[ch * 2][i]    * u + (double)out[ch * 2 + 1][i]    * v) / 256.0;
            /* C0 continuity across every sector boundary ray (only Q8 rounding error <= 1.5/256!) */
            assert(fabs(left - right) < 0.015);
        }
        for (int r = 0; r < 4; r++) assert(out[r][i] >= -1024 && out[r][i] <= 1024);
        for (int r = 4; r < 6; r++) assert(out[r][i] >= -512  && out[r][i] <= 512);
    }

    /* 2. Mono mode -> exact identity (256, 0, 0, 256, 0, 0) */
    z52_isp_mipu_compose_cpxs_continuous(lut, stk, 1, 1, dst);
    for (int i = 0; i < 32; i++) {
        assert(out[0][i] == 256 && out[1][i] == 0);
        assert(out[2][i] == 0   && out[3][i] == 256);
        assert(out[4][i] == 0   && out[5][i] == 0);
    }

    /* 3. !have_stk -> direct clamped LUT copy */
    lut[0][0] = 1500; lut[4][0] = -800;
    z52_isp_mipu_compose_cpxs_continuous(lut, stk, 0, 0, dst);
    assert(out[0][0] == 1024 && out[4][0] == -512);
    assert(out[0][5] == lut[0][5] && out[5][5] == lut[5][5]);

    printf("CPXS_CONTINUOUS_COMPOSE_OK\n");
    return 0;
}
""",
                encoding="utf-8",
            )
            run = compile_and_run_host_c(
                self,
                [RUNTIME_DIR / "drivers" / "z52_isp_mipu.c", test_c],
                include_dirs=[mock_inc, RUNTIME_DIR / "services", RUNTIME_DIR / "drivers"],
                extra_flags=("-Wall", "-Wextra", "-Werror", "-lm"),
                work_dir=td_path,
                include_runtime=False,
                include_fw=False,
                exe_name="test_cpxs",
            )
            self.assertIn("CPXS_CONTINUOUS_COMPOSE_OK", run.stdout)


if __name__ == "__main__":
    unittest.main()
