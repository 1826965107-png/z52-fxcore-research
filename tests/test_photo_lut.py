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
        self.assertEqual(len(report["menu_items"]), 3)
        self.assertEqual(report["menu_items"][0]["capacity"], 17)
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
        # Verify dynamic panel callbacks emitted into z52_menu_gen.h
        self.assertIn("z52_photo_lut_menu_on_open", menu_gen_h)
        self.assertIn("z52_photo_lut_menu_option_label", menu_gen_h)
        self.assertIn("z52_photo_lut_menu_short_label", menu_gen_h)
        self.assertIn("z52_menu_items_item_0[17][11]", menu_gen_h)
        self.assertIn("z52_menu_items_item_1[1][11]", menu_gen_h)
        self.assertIn("Z52_PANEL_ROW_STEPPER", menu_gen_h)



@unittest.skipUnless(shutil.which("clang"), "clang is required for C runtime behavioral tests")
class TestPhotoLutRuntimeBehavior(unittest.TestCase):
    """Compile and execute the real 16-slot photo_lut.c + z52_isp_mipu.c + z52_ui_kit.c on host."""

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
extern uint32_t g_mock_shoot_mode, g_mock_disp_va_state, g_mock_be_active_cnt, g_mock_save_calls;
extern uint8_t  g_mock_ui_ram[0x4000];
#define FW_PERSIST_WORD_VA  ((uint64_t)(uintptr_t)&g_mock_p1)
#define FW_PERSIST_WORD2_VA ((uint64_t)(uintptr_t)&g_mock_p2)
#define FW_PERSIST_WORD3_VA ((uint64_t)(uintptr_t)&g_mock_p3)
#define FW_PERSIST_WORD4_VA ((uint64_t)(uintptr_t)&g_mock_p4)
#define FW_SHOOT_MODE_VA    ((uint64_t)(uintptr_t)&g_mock_shoot_mode)
#define FW_DISP_VA_STATE_VA ((uint64_t)(uintptr_t)&g_mock_disp_va_state)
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
            from z52patch.settings_gen import collect_and_validate_settings, generate_settings_header
            from z52patch.target import Z52_C120_PROFILE
            generate_settings_header(
                collect_and_validate_settings([PhotoLutFeature()], target=Z52_C120_PROFILE),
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
int32_t z52_fs_list_dir(const char *d, const char *e, z52_fs_dir_item_t *o, uint32_t m, uint32_t *c, char *dr);
static inline int32_t z52_fs_mkdir_p(const char *p, char d) { (void)p; (void)d; return 0; }
static inline int z52_fs_is_mounted(void) { return 1; }
static inline int z52_fs_is_recording_active(void) { return 0; }
static inline uint32_t z52_fs_mount_gen(char d) { return (d == 'A' || d == 'a') ? 1u : 0u; }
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
extern uint8_t g_mock_photo_pool[17][4096];
#define Z52_LUT_PHOTO_POOL_VA ((uint64_t)(uintptr_t)&g_mock_photo_pool[0][0])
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
#include "z52_cube_fit.h"

uint32_t g_mock_p1, g_mock_p2, g_mock_p3, g_mock_p4, g_mock_p5;
uint32_t g_mock_scratch_lock = 0u;
static int g_import_saw_lock_held = 0;
uint32_t z52_ui_effective_lang(void) { return 1u; }
uint32_t g_mock_shoot_mode = 0u, g_mock_disp_va_state = 1u, g_mock_be_active_cnt = 0u, g_mock_save_calls = 0u;
uint8_t  g_mock_ui_ram[0x4000];
uint8_t  g_mock_photo_state[1024];
uint8_t  g_mock_isp_mipu_state[4096];
uint8_t  g_mock_asset_svc_ram[2048];
uint8_t  g_mock_photo_pool[17][4096];
z52_core_ram_t g_mock_core_ram;
int g_mock_armed = 1;
static int g_slot1_present = 1;
static uint16_t g_mock_w1 = 0u;
int  z52_persist_read_raw(uint16_t *out) { *out = g_mock_w1; return 1; }
void z52_persist_set_field(uint32_t shift, uint32_t mask, uint32_t val) {
    g_mock_w1 = (uint16_t)((g_mock_w1 & ~(mask << shift)) | ((val & mask) << shift));
}

int32_t z52_fs_list_dir(const char *d, const char *e, z52_fs_dir_item_t *o, uint32_t m, uint32_t *c, char *dr) {
    (void)d; (void)e; (void)o; (void)m;
    if (c) *c = 0u;
    if (dr) *dr = 'A';
    return 0;
}
char z52_browse_norm_drive(char d) {
    if (d == 'A' || d == 'a') return 'A';
    if (d == 'B' || d == 'b') return 'B';
    return '\0';
}
int32_t z52_browse_detect_drives(const z52_browse_io_t *io, char drives[4], uint32_t gens[4], uint32_t *cnt) {
    (void)io; drives[0] = 'A'; gens[0] = 1u; drives[1] = 'B'; gens[1] = 1u; *cnt = 2u; return Z52_ASSET_OK;
}
int z52_browse_read_cid(const z52_browse_io_t *io, char d, uint8_t cid[16]) {
    (void)io; (void)d; memset(cid, 0xA5, 16u); return 1;
}
void z52_asset_ensure_dirs(uint32_t bit, const char *a, const char *b, const z52_browse_io_t *io) {
    (void)bit; (void)a; (void)b; (void)io;
}
int z52_asset_is_slot_write_locked(const z52_asset_svc_ctx_t *c, uint8_t cls, uint32_t s, char d) {
    (void)c; (void)cls; (void)s; (void)d; return 0;
}
uint32_t z52_asset_compute_name_hash(const char *n, const char *sn) { (void)n; (void)sn; return 0x11223344u; }
int32_t z52_asset_cfg_sync(z52_asset_svc_ctx_t *c, const z52_asset_io_t *io) { (void)c; (void)io; return Z52_ASSET_OK; }
int32_t z52_asset_clear_selection(z52_asset_svc_ctx_t *c, const z52_asset_spec_t *sp, const z52_asset_io_t *io) {
    (void)c; (void)sp; (void)io; return Z52_ASSET_OK;
}
int32_t z52_asset_read_slot_file(const z52_asset_spec_t *sp, char drv, uint32_t gen, uint32_t slot,
    const z52_asset_io_t *io, uint8_t *dst, uint32_t cap, uint32_t *out_len, z52_asset_file_meta_t *out_meta) {
    (void)sp; (void)drv; (void)gen; (void)io;
    if (slot == 1u && g_slot1_present && cap >= 64u) {
        memset(dst, 0, 64u);
        *out_len = 64u;
        memset(out_meta, 0, sizeof(*out_meta));
        out_meta->file_size = 64u;
        out_meta->full_crc32 = (drv == 'B') ? 0x22334455u : 0xAABBCCDDu;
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
    *out_w = 1u;
    memset(out_rec, 0, sizeof(*out_rec));
    out_rec->flags = Z52_ASSET_REC_F_HAS_CID;
    memset(out_rec->cid, 0xA5, 16u);
    return Z52_ASSET_SEL_OK;
}
int32_t z52_asset_recover_selection(z52_asset_svc_ctx_t *c, const z52_asset_spec_t *sp, uint32_t slot, uint8_t w,
    const z52_asset_io_t *io, uint8_t *work, uint32_t cap, char *od, uint32_t *og, uint8_t cid[16], uint8_t *hc,
    uint32_t *ol, z52_asset_file_meta_t *om) {
    (void)c; (void)sp; (void)slot; (void)w; (void)io; (void)work; (void)cap; (void)od; (void)og; (void)cid; (void)hc; (void)ol; (void)om;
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
int32_t z52_zpl_validate_and_decode(const uint8_t *raw, uint32_t raw_len, z52_zpl_header_t *h, z52_mipu_grade_t g[4]) {
    (void)raw; (void)raw_len;
    if (h) {
        memset(h, 0, sizeof(*h));
        strcpy(h->name, "Kodak 2383");
        strcpy(h->short_name, "Kodak2");
        h->payload_crc32 = 0x12345678u;
    }
    if (g) {
        for (int i = 0; i < 4; i++) {
            memset(&g[i], 0, sizeof(g[i]));
            g[i].cmat[0] = 1024; g[i].cmat[4] = 1024; g[i].cmat[8] = 1024;
            g[i].flags = Z52_MIPU_GRADE_VALID;
        }
    }
    return Z52_CUBE_OK;
}

int main(void) {
    z52_photo_lut_menu_on_open();
    /* Empty slot 2 ignored; imported slot 1 activates Neutral Stage-0 + 2A */
    z52_photo_lut_select_slot(2u);
    assert(z52_photo_lut_state()->mode == 0u);
    z52_photo_lut_select_slot(1u);
    assert(z52_photo_lut_state()->mode == 1u);
    assert(strcmp(z52_photo_lut_menu_short_label(1u), "Kodak2") == 0);
    assert(z52_photo_lut_menu_get() == 1u);

    /* Dual-card isolation: browsing Card B in Asset Manager MUST NOT clobber active Card A label or checkmark! */
    extern const z52_asset_mgr_desc_t z52_photo_lut_mgr_desc;
    z52_photo_lut_mgr_desc.on_prepare_drive('B', 1u);
    assert(strcmp(z52_photo_lut_menu_short_label(1u), "Kodak2") == 0); /* Still Card A active label! */
    assert(z52_photo_lut_menu_get() == 0u); /* Managed drive is B, active is A -> no false checkmark on B S01! */
    assert(z52_photo_lut_mgr_desc.is_slot_in_use(1u, 'A') == 1);
    assert(z52_photo_lut_mgr_desc.is_slot_in_use(1u, 'B') == 0);

    /* Import MUST hold lut_scratch_lock across entire z52_asset_exec_import_replace() and return BUSY when locked */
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

    volatile z52_isp_mipu_ram_t *mp = z52_isp_mipu_ram();
    assert(mp->active == 1u);
    assert(mp->base_profile == Z52_MIPU_BASE_NEUTRAL);
    assert(mp->native_pc_recipe_va != 0ULL && mp->native_pc_curve_va == 0ULL);

    /* Stage-0 LV swap-in & restore + Stage-2 curve isolation */
    uint8_t lv_meta[0x600];
    uint8_t lv_orig[FW_PC_RECIPE_SIZE];
    memset(lv_meta, 0, sizeof(lv_meta));
    memset(lv_orig, 0x5A, sizeof(lv_orig));
    memcpy(lv_meta + FW_PC_LV_META_RECIPE_OFF, lv_orig, FW_PC_RECIPE_SIZE);
    uint64_t user_curve = 0x0A05555000ULL;
    *(uint64_t *)(lv_meta + FW_PC_LV_META_CURVE_PTR_OFF) = user_curve;
    memcpy(lv_orig, lv_meta + FW_PC_LV_META_RECIPE_OFF, FW_PC_RECIPE_SIZE);
    uint8_t lv_obj[0x100];
    memset(lv_obj, 0, sizeof(lv_obj));
    *(uint64_t *)(lv_obj + FW_PC_LV_OBJ_META_OFF) = (uint64_t)(uintptr_t)lv_meta;
    uint64_t s0_in[2] = { (uint64_t)(uintptr_t)lv_obj, 0ULL };
    uint64_t s0_regs[8] = { (uint64_t)(uintptr_t)s0_in, 0, 0, 0, 0, 0, 0, 0 };
    z52_isp_pc_lv_stage0_before(s0_regs);
    assert(memcmp(lv_meta + FW_PC_LV_META_RECIPE_OFF, "NEUTRAL", 7u) == 0);
    z52_isp_pc_lv_stage0_after(s0_regs);
    assert(memcmp(lv_meta + FW_PC_LV_META_RECIPE_OFF, lv_orig, FW_PC_RECIPE_SIZE) == 0);
    assert(mp->lv_s0_ok == 1u);

    /* OFF restores cleanly */
    z52_photo_lut_select_slot(0u);
    z52_photo_lut_tick();
    assert(mp->active == 0u);
    printf("HOST_PHOTO_LUT_16SLOT_OK\n");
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
                [mipu_c, mipu_still_c, crc_c, str_c, uikit_c, PHOTO_LUT_DIR / "photo_lut.c", harness_c],
                include_dirs=[
                    mock_inc,
                    RUNTIME_DIR / "core",
                    RUNTIME_DIR / "services",
                    RUNTIME_DIR / "drivers",
                    RUNTIME_DIR / "ui",
                    PHOTO_LUT_DIR,
                ],
                extra_flags=("-Wall", "-Wextra", "-Werror", "-DZ52_I18N_HOST_TEST"),
                work_dir=td_path,
                include_runtime=False,
                include_fw=False,
                exe_name="harness",
            )
            self.assertIn("HOST_PHOTO_LUT_16SLOT_OK", run_res.stdout)


if __name__ == "__main__":
    unittest.main()
