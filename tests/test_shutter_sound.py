"""Unit, AArch64 build, and C runtime behavioral tests for Custom Shutter Sound (C7 UI v4 migration)."""
from __future__ import annotations

import math
import re
import shutil
import struct
import tempfile
import unittest
import wave
import zlib
from pathlib import Path

from features.audio.shutter_sound.feature import ShutterSoundFeature
from firmware.z52_c120.symbols import FW_FUNCS
from tests.helpers import (
    assert_aarch64_pure_ro,
    compile_and_run_host_c,
    prepare_target_gen_dir,
    write_mock_ram_slots,
)
from tools import prepare_wav
from z52patch.linker import compile_and_link
from z52patch.menu_gen import allocate_menu_items
from z52patch.plan import plan_build
from z52patch.target import Z52_C120_PROFILE

ROOT = Path(__file__).resolve().parents[1]
RUNTIME_DIR = ROOT / "runtime"
FW_DIR = ROOT / "firmware" / "z52_c120"
SHUTTER_DIR = ROOT / "features" / "audio" / "shutter_sound"


def _write_test_wav(
    path: Path,
    *,
    channels: int,
    sampwidth: int,
    framerate: int,
    n_frames: int,
    freq_hz: float = 1000.0,
) -> None:
    buf = bytearray()
    for i in range(n_frames):
        s = math.sin(2.0 * math.pi * freq_hz * (i / framerate))
        for ch in range(channels):
            val = s * (0.8 if ch == 0 else 0.5)
            if sampwidth == 1:
                buf.append(max(0, min(255, int(round(val * 127.0 + 128.0)))))
            elif sampwidth == 2:
                buf.extend(struct.pack("<h", max(-32768, min(32767, int(round(val * 32767.0))))))
            else:
                raise ValueError(f"Unsupported test sampwidth: {sampwidth}")
    with wave.open(str(path), "wb") as wf:
        wf.setnchannels(channels)
        wf.setsampwidth(sampwidth)
        wf.setframerate(framerate)
        wf.writeframes(bytes(buf))


class TestPrepareWav(unittest.TestCase):
    def test_mono_8bit_22050hz_conversion(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            wav_path = Path(td) / "mono8.wav"
            _write_test_wav(wav_path, channels=1, sampwidth=1, framerate=22050, n_frames=500, freq_hz=880.0)
            pcm, meta = prepare_wav.convert_wav_to_pcm(wav_path)
            self.assertEqual(len(pcm), prepare_wav.SLOT8_MAX_BYTES)
            self.assertLessEqual(len(pcm), 7712)
            self.assertEqual(meta["out_rate"], 48000)
            self.assertEqual(meta["out_frames"], 1928)
            self.assertEqual(meta["crc32"], zlib.crc32(pcm) & 0xFFFFFFFF)
            non_zero = 0
            for i in range(0, len(pcm), 4):
                l, r = struct.unpack_from("<hh", pcm, i)
                self.assertEqual(l, r)
                if l != 0:
                    non_zero += 1
            self.assertGreater(non_zero, 100)

    def test_stereo_16bit_44100hz_truncation_and_fade(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            wav_path = Path(td) / "long_stereo16.wav"
            _write_test_wav(wav_path, channels=2, sampwidth=2, framerate=44100, n_frames=4410, freq_hz=600.0)
            pcm, meta = prepare_wav.convert_wav_to_pcm(wav_path)
            self.assertEqual(len(pcm), 7712)
            self.assertEqual(meta["out_bytes"], 7712)
            last_l, last_r = struct.unpack_from("<hh", pcm, len(pcm) - 4)
            self.assertLessEqual(abs(last_l), 2)
            self.assertLessEqual(abs(last_r), 2)
            l0, r0 = struct.unpack_from("<hh", pcm, 40)
            self.assertNotEqual(l0, r0)

    def test_short_wav_no_pad_and_cli_outputs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            wav_path = td_path / "short.wav"
            out_bin = td_path / "out.pcm"
            out_hdr = td_path / "out.h"
            _write_test_wav(wav_path, channels=1, sampwidth=2, framerate=48000, n_frames=400, freq_hz=1200.0)

            rc = prepare_wav.main([
                str(wav_path),
                "--out-bin", str(out_bin),
                "--out-header", str(out_hdr),
                "--symbol", "k_test_pcm",
                "--no-pad",
            ])
            self.assertEqual(rc, 0)
            raw = out_bin.read_bytes()
            self.assertEqual(len(raw), 400 * 4)
            self.assertLessEqual(len(raw), 7712)
            hdr_text = out_hdr.read_text(encoding="utf-8")
            self.assertIn("k_test_pcm[1600]", hdr_text)
            self.assertIn(f"0x{zlib.crc32(raw) & 0xFFFFFFFF:08X}u", hdr_text)

    def test_builtin_presets_distinct_and_within_bounds(self) -> None:
        leica = prepare_wav.synthesize_leica_m()
        dslr = prepare_wav.synthesize_mech_dslr()
        film = prepare_wav.synthesize_film_click()

        for name, buf in (("leica", leica), ("dslr", dslr), ("film", film)):
            self.assertEqual(len(buf), 7712, f"{name} must be exact 7,712 B")
            self.assertLessEqual(len(buf), 7712)
            self.assertTrue(any(b != 0 for b in buf), f"{name} must be non-silent")

        crcs = {zlib.crc32(b) & 0xFFFFFFFF for b in (leica, dslr, film)}
        self.assertEqual(len(crcs), 3, "All 3 built-in presets must have distinct waveforms")

        hdr_path = SHUTTER_DIR / "shutter_pcm.h"
        self.assertTrue(hdr_path.is_file(), "features/audio/shutter_sound/shutter_pcm.h missing")
        hdr_text = hdr_path.read_text(encoding="utf-8")
        self.assertIn("#define Z52_SHUTTER_PCM_BYTES   7712u", hdr_text)
        self.assertIn(f"0x{zlib.crc32(leica) & 0xFFFFFFFF:08X}u", hdr_text)
        self.assertIn(f"0x{zlib.crc32(dslr) & 0xFFFFFFFF:08X}u", hdr_text)
        self.assertIn(f"0x{zlib.crc32(film) & 0xFFFFFFFF:08X}u", hdr_text)
        dims = [int(m) for m in re.findall(r"k_z52_shutter_pcm_\w+\[(\d+)\]", hdr_text)]
        self.assertEqual(dims, [7712, 7712, 7712])


class TestShutterSoundFeature(unittest.TestCase):
    def test_feature_metadata_unified_panel_and_zero_legacy_residuals(self) -> None:
        feat = ShutterSoundFeature()
        self.assertEqual(feat.name, "shutter_sound")
        self.assertEqual(feat.domain, "audio")
        self.assertEqual(feat.requires, ("gate",))
        self.assertEqual(feat.tick_fn, "z52_shutter_sound_tick")
        self.assertEqual(feat.ram_bytes, 98304)
        self.assertEqual(feat.MENU_ITEM_ID, 12183)
        self.assertEqual(feat.MENU_LABEL_EN, "Shutter sound")
        self.assertEqual(feat.MENU_LABEL_ZH, "自定义快门音")
        # Obsolete manager constants physically deleted
        self.assertFalse(hasattr(feat, "MGR_OPTIONS"))
        self.assertFalse(hasattr(feat, "MGR_SHORT_OPTIONS"))

        # Single unified root PanelWidget entry (2 -> 1); shutter_sound_mgr root physically deleted
        items = feat.menu_items()
        self.assertEqual([s.id for s in items], ["shutter_sound"])
        spec = items[0]
        self.assertEqual(spec.title.en, "Shutter sound")
        self.assertEqual(spec.title.zh, "自定义快门音")
        self.assertEqual(spec.widget_kind, "panel")
        self.assertEqual(spec.target, "camera_sounds")
        self.assertEqual(spec.after_stock_row, 2)
        self.assertTrue(spec.uses_ui_pool)
        self.assertEqual(spec.widget.get_fn, "z52_shutter_sound_menu_get")
        self.assertEqual(spec.widget.get_short_label_fn, "z52_shutter_sound_menu_short_label")

        rows = spec.widget.rows
        self.assertEqual([r.id for r in rows], ["current_sound", "manage"])
        self.assertEqual(rows[0].label.zh, "当前音效")
        self.assertEqual(rows[0].label.en, "Current Sound")
        self.assertEqual(rows[0].kind, "subpage")
        self.assertEqual(rows[0].sub_page, "shutter_sound_select")
        self.assertEqual(rows[0].value_label_fn, "z52_shutter_sound_panel_current_label")
        self.assertEqual(rows[1].label.zh, "管理音效")
        self.assertEqual(rows[1].label.en, "Manage Sound")
        self.assertEqual(rows[1].kind, "subpage")
        self.assertEqual(rows[1].sub_page, "shutter_sound_manage")

        subpages = {sp.id: sp for sp in spec.subpages}
        self.assertEqual(set(subpages.keys()), {"shutter_sound_select", "shutter_sound_manage"})

        sel_w = subpages["shutter_sound_select"].widget
        self.assertEqual(len(sel_w.options), 17)
        self.assertEqual(tuple(o.en for o in sel_w.options[:4]), ("OFF", "Leica M", "Mech DSLR", "Film Click"))
        self.assertEqual(tuple(o.zh for o in sel_w.options[:4]), ("关闭", "Leica M", "机械单反", "Film Click"))
        self.assertEqual(sel_w.options[4].en, "S04")
        self.assertEqual(sel_w.options[-1].en, "S16")
        self.assertEqual(sel_w.get_fn, "z52_shutter_sound_menu_get")
        self.assertEqual(sel_w.pick_fn, "z52_shutter_sound_select_slot")
        self.assertEqual(sel_w.on_open_fn, "z52_shutter_sound_menu_open")
        self.assertEqual(sel_w.get_subtitle_fn, "z52_shutter_sound_select_subtitle")

        mgr_sp = subpages["shutter_sound_manage"]
        self.assertEqual(mgr_sp.widget.desc_sym, "z52_shutter_mgr_desc")
        self.assertTrue(mgr_sp.uses_ui_pool)

        alloc = allocate_menu_items(items, stock_count=46)
        self.assertEqual(len(alloc), 1)
        self.assertEqual(alloc[0]["id"], "shutter_sound")
        self.assertEqual(alloc[0]["kind"], "panel")
        self.assertEqual(alloc[0]["capacity"], 64)

        # Zero legacy symbol/ID residuals in shutter_sound feature files
        for p in (SHUTTER_DIR / "feature.py", SHUTTER_DIR / "shutter_sound.h", SHUTTER_DIR / "shutter_sound.c"):
            txt = p.read_text(encoding="utf-8")
            for forbidden in (
                "shutter_sound_mgr",
                "z52_shutter_sound_menu_pick",
                "MGR_OPTIONS",
                "MGR_SHORT_OPTIONS",
                "zsm_hdr_staging",
            ):
                self.assertNotIn(forbidden, txt, f"Legacy residual '{forbidden}' found in {p.name}")

    def test_solo_plan_isolation_both_profiles(self) -> None:
        for prof in ("release", "debug"):
            plan = plan_build(["gate", "shutter_sound"], mode="dynamic", profile=prof, target=Z52_C120_PROFILE)
            self.assertEqual([m.spec.id for m in plan.menus], ["shutter_sound"])
            self.assertEqual(plan.menus[0].max_depth, 4)
            self.assertEqual(
                plan.menus[0].deepest_path,
                ("shutter_sound", "shutter_sound_manage", "file_picker", "slots"),
            )
            self.assertIn("shutter_sound", plan.ram_slots_dict)
            self.assertEqual(plan.ram_slots_dict["shutter_sound"]["size"], 98304)
            self.assertNotIn("shutter_work", plan.ram_slots_dict)
            self.assertIn("staging_arb", plan.ram_slots_dict)
            self.assertEqual(plan.ram_slots_dict["staging_arb"]["size"], 64)
            self.assertEqual(plan.staging_owners, ((1, "SHUTTER"),))
            linked = {s.path.name for s in plan.sources if s.status == "linked"}
            self.assertIn("shutter_sound.c", linked)
            self.assertIn("z52_wav_io.c", linked)
            self.assertIn("z52_asset_svc.c", linked)
            self.assertIn("z52_card_cfg.c", linked)
            self.assertIn("z52_file_browse.c", linked)
            for banned in (
                "photo_lut.c",
                "z52_log_lut.c",
                "z52_cube_fit.c",
                "z52_cube_fit_photo.c",
                "z52_cube_fit_video.c",
                "z52_isp_mipu.c",
                "z52_ptp_debug.c",
                "z52_observer.c",
            ):
                self.assertNotIn(banned, linked, f"Solo shutter_sound ({prof}) must not link {banned}")

    @unittest.skipUnless(shutil.which("clang"), "clang is required for AArch64 compile tests")
    def test_aarch64_pure_ro_compile_and_link(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            gen_dir = prepare_target_gen_dir(Path(td))
            from z52patch.settings_gen import collect_and_validate_settings, generate_settings_header

            generate_settings_header(
                collect_and_validate_settings([ShutterSoundFeature()], target=Z52_C120_PROFILE),
                gen_dir / "z52_settings_gen.h",
            )
            ram_slots = {
                "shutter_sound": (0x0A16580000, 0x18000),
                "staging_arb": (0x0A165F3100, 64),
                "card_cfg": (0x0A165F2000, 2048),
                "file_browse": (0x0A165F2800, 256),
                "asset_svc": (0x0A165F2900, 2048),
            }
            write_mock_ram_slots(gen_dir, ram_slots, staging_owners=((1, "SHUTTER"),))
            include_dirs = [
                FW_DIR,
                RUNTIME_DIR / "core",
                RUNTIME_DIR / "services",
                RUNTIME_DIR / "drivers",
                RUNTIME_DIR / "ui",
                RUNTIME_DIR / "codecs",
                SHUTTER_DIR,
                gen_dir,
            ]
            assert_aarch64_pure_ro(
                self,
                (
                    RUNTIME_DIR / "services" / "z52_crc32.c",
                    RUNTIME_DIR / "services" / "z52_str.c",
                    RUNTIME_DIR / "services" / "z52_card_cfg.c",
                    RUNTIME_DIR / "services" / "z52_file_browse.c",
                    RUNTIME_DIR / "services" / "z52_asset_svc.c",
                    RUNTIME_DIR / "ui" / "z52_ui_kit.c",
                    RUNTIME_DIR / "codecs" / "z52_wav_io.c",
                    SHUTTER_DIR / "shutter_sound.c",
                ),
                include_dirs=include_dirs,
                ram_slots=ram_slots,
                require_text=True,
            )

            stub_c = gen_dir / "dispatch_stub.c"
            stub_c.write_text("void z52_modules_tick(void) {}\n", encoding="utf-8")
            blob, syms, _relocs = compile_and_link(
                [
                    RUNTIME_DIR / "core" / "z52_gate.c",
                    RUNTIME_DIR / "services" / "z52_persist.c",
                    RUNTIME_DIR / "services" / "z52_fs.c",
                    RUNTIME_DIR / "services" / "z52_crc32.c",
                    RUNTIME_DIR / "services" / "z52_str.c",
                    RUNTIME_DIR / "services" / "z52_card_cfg.c",
                    RUNTIME_DIR / "services" / "z52_file_browse.c",
                    RUNTIME_DIR / "services" / "z52_asset_svc.c",
                    RUNTIME_DIR / "ui" / "z52_ui_kit.c",
                    RUNTIME_DIR / "codecs" / "z52_wav_io.c",
                    SHUTTER_DIR / "shutter_sound.c",
                    stub_c,
                ],
                cave_va=0x408D4000,
                limit_va=0x40900000,
                external_symbols=FW_FUNCS,
                include_dirs=include_dirs,
            )
            self.assertGreater(len(blob), 3 * 7712)
            for sym in (
                "z52_shutter_sound_tick",
                "z52_shutter_sound_menu_get",
                "z52_shutter_sound_menu_open",
                "z52_shutter_sound_pick_slot",
                "z52_shutter_sound_select_slot",
                "z52_shutter_sound_select_subtitle",
                "z52_shutter_sound_panel_current_label",
                "z52_shutter_sound_menu_short_label",
                "z52_shutter_mgr_desc",
            ):
                self.assertIn(sym, syms)
            self.assertNotIn("z52_shutter_sound_menu_pick", syms)

    def test_host_runtime_behavior_controls_slots_and_silent_mode(self) -> None:
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "fw_api.h"
#undef FW_MOVIE_REC_STATE_VA
#include "z52_fs.h"
#include "z52_wav_io.h"
#undef Z52_UI_SHARED_RAM_VA
#undef FW_PERSIST_WORD2_VA
#undef FW_PERSIST_WORD3_VA
#undef Z52_STATE_RAM_VA

static uint8_t  g_core_ram[0x100] __attribute__((aligned(64)));
static uint32_t g_persist_word2 = 0u;
static uint32_t g_persist_word3 = 0u;
#define Z52_STATE_RAM_VA           ((uintptr_t)g_core_ram)
#define FW_PERSIST_WORD2_VA        ((uintptr_t)&g_persist_word2)
#define FW_PERSIST_WORD3_VA        ((uintptr_t)&g_persist_word3)

static uint8_t  g_state_ram[0x18000] __attribute__((aligned(64)));
static uint8_t  g_staging_pool[0x20000] __attribute__((aligned(64)));
static uint8_t  g_staging_arb_ram[64] __attribute__((aligned(64)));
static uint8_t  g_asset_svc_ram[2048] __attribute__((aligned(64)));
static uint8_t  g_ui_ram[0x4000] __attribute__((aligned(64)));
static uint64_t g_slots_mem[16] __attribute__((aligned(64)));
static uint32_t g_shutter_en   = 0u;
static uint32_t g_shutter_type = 2u;
static uint32_t g_shutter_vol  = 0u;
static uint32_t g_silent_mode  = 0u;
static uint32_t g_audio_state  = 1u;
static int      g_armed        = 0;
static uint16_t g_persist_raw  = 0u;

#define Z52_RAM_SHUTTER_SOUND_VA   ((uintptr_t)g_state_ram)
#define Z52_RAM_SHUTTER_SOUND_SIZE 0x18000u
#undef Z52_SD_STAGING_VA
#undef Z52_SD_STAGING_SIZE
#define Z52_SD_STAGING_VA          ((uintptr_t)g_staging_pool)
#define Z52_SD_STAGING_SIZE        0x20000u
#define Z52_RAM_STAGING_ARB_VA     ((uintptr_t)g_staging_arb_ram)
#define Z52_RAM_STAGING_ARB_SIZE   64u
#define Z52_STAGE_OWNER_SHUTTER    1u
#define Z52_RAM_ASSET_SVC_VA       ((uintptr_t)g_asset_svc_ram)
#define Z52_RAM_ASSET_SVC_SIZE     2048u
#define Z52_UI_SHARED_RAM_VA       ((uintptr_t)g_ui_ram)
#define Z52_SHUTTER_SLOTS_VA       ((uintptr_t)g_slots_mem)
#define Z52_SHUTTER_SND_EN_VA      ((uintptr_t)&g_shutter_en)
#define Z52_SHUTTER_SND_TYPE_VA    ((uintptr_t)&g_shutter_type)
#define Z52_SHUTTER_VOL_VA         ((uintptr_t)&g_shutter_vol)
#undef FW_SILENT_MODE_VA
#define FW_SILENT_MODE_VA          ((uintptr_t)&g_silent_mode)
#undef FW_AUDIO_SERVICE_STATE_VA
#define FW_AUDIO_SERVICE_STATE_VA  ((uintptr_t)&g_audio_state)

void z52_gate_arm_from_menu(void) { g_armed = 1; }
int  z52_feature_enabled(uint32_t bit) { (void)bit; return g_armed; }
int  z52_persist_read_raw(uint16_t *out) { *out = g_persist_raw; return 1; }
void z52_persist_set_field(uint32_t shift, uint32_t mask, uint32_t val) {
    g_persist_raw = (uint16_t)((g_persist_raw & ~(mask << shift)) | ((val & mask) << shift));
}
void fw_save_settings(void) {}
uint32_t z52_ui_effective_lang(void) { return 1u; }
int  z52_fs_is_mounted(void) { return 0; }
uint32_t z52_fs_mount_gen(char d) { (void)d; return 0u; }
int32_t z52_fs_mkdir_p(const char *p, char d) { (void)p; (void)d; return 0; }
int32_t z52_fs_list_dir(const char *d, const char *e, z52_fs_dir_item_t *o, uint32_t m, uint32_t *c, char *dr) {
    (void)d; (void)e; (void)o; (void)m; if (c) *c = 0u; if (dr) *dr = 0; return 0;
}
#include "z52_crc32.c"
#include "z52_str.c"
#include "z52_ui_kit.c"
static inline z52_asset_svc_ctx_t *z52_asset_svc_global(void) { return (z52_asset_svc_ctx_t *)g_asset_svc_ram; }
char z52_browse_norm_drive(char d) { return (d == 'A' || d == 'B' || d == 'Q') ? d : '\0'; }
int32_t z52_browse_detect_drives(const z52_browse_io_t *io, char d[4], uint32_t g[4], uint32_t *c) {
    (void)io; (void)d; (void)g; *c = 0u; return 0;
}
int z52_browse_read_cid(const z52_browse_io_t *io, char d, uint8_t cid[16]) { (void)io; (void)d; memset(cid, 0, 16u); return 0; }
void z52_asset_ensure_dirs(uint32_t b, const char *p1, const char *p2, const z52_browse_io_t *io) { (void)b; (void)p1; (void)p2; (void)io; }
int z52_asset_is_slot_write_locked(const z52_asset_svc_ctx_t *c, uint8_t cl, uint32_t s, char d) { (void)c; (void)cl; (void)s; (void)d; return 0; }
uint32_t z52_asset_compute_name_hash(const char *n, const char *sn) { (void)n; (void)sn; return 1u; }
int32_t z52_asset_cfg_flush_if_dirty(z52_asset_svc_ctx_t *c, const z52_asset_io_t *io) { (void)c; (void)io; return 0; }
int32_t z52_asset_clear_selection(z52_asset_svc_ctx_t *c, const z52_asset_spec_t *sp, const z52_asset_io_t *io) { (void)c; (void)sp; (void)io; return 0; }
int32_t z52_asset_read_slot_file(const z52_asset_spec_t *sp, char d, uint32_t g, uint32_t s, const z52_asset_io_t *io, uint8_t *dst, uint32_t cap, uint32_t *ol, z52_asset_file_meta_t *om) {
    (void)sp; (void)d; (void)g; (void)s; (void)io; (void)dst; (void)cap; (void)ol; (void)om; return Z52_ASSET_ERR_NOT_FOUND;
}
int32_t z52_asset_confirm_selection(z52_asset_svc_ctx_t *c, const z52_asset_spec_t *sp, char d, uint32_t g, uint32_t s, uint8_t pw, const z52_asset_io_t *io, uint8_t *w, uint32_t cap, uint8_t *ow, z52_asset_file_meta_t *om, z52_asset_recovery_rec_t *ore) {
    (void)c; (void)sp; (void)d; (void)g; (void)s; (void)pw; (void)io; (void)w; (void)cap; (void)ow; (void)om; (void)ore; return Z52_ASSET_ERR_NOT_FOUND;
}
int32_t z52_asset_recover_selection(z52_asset_svc_ctx_t *c, const z52_asset_spec_t *sp, uint32_t s, uint8_t w, const z52_asset_io_t *io, uint8_t *wb, uint32_t cap, char *od, uint32_t *og, uint8_t cid[16], uint8_t *hc, uint32_t *ol, z52_asset_file_meta_t *om) {
    (void)c; (void)sp; (void)s; (void)w; (void)io; (void)wb; (void)cap; (void)od; (void)og; (void)cid; (void)hc; (void)ol; (void)om; return Z52_ASSET_RECOVER_RESELECT;
}
int32_t z52_asset_exec_import_replace(z52_asset_svc_ctx_t *c, const z52_asset_spec_t *sp, const z52_file_ref_t *fr, const z52_slot_ref_t *sr, uint32_t opt, const z52_asset_io_t *io, uint8_t *wb, uint32_t wc, uint8_t *vb, uint32_t vc, z52_asset_file_meta_t *om) {
    (void)c; (void)sp; (void)fr; (void)sr; (void)opt; (void)io; (void)wb; (void)wc; (void)vb; (void)vc; (void)om; return Z52_ASSET_ERR_NOT_FOUND;
}
int32_t z52_asset_exec_delete(z52_asset_svc_ctx_t *c, const z52_asset_spec_t *sp, const z52_slot_ref_t *sr, const z52_asset_io_t *io, uint8_t *vb, uint32_t vc) {
    (void)c; (void)sp; (void)sr; (void)io; (void)vb; (void)vc; return Z52_ASSET_ERR_NOT_FOUND;
}
int32_t z52_wav_build_candidate(const z52_file_ref_t *r, const z52_asset_io_t *io, uint8_t *o, uint32_t c, uint32_t *ol, z52_zsm_header_t *h) {
    (void)r; (void)io; (void)o; (void)c; (void)ol; (void)h; return Z52_WAV_ERR_OPEN;
}
int32_t z52_zsm_validate_and_decode(const uint8_t *r, uint32_t l, z52_zsm_header_t *h, uint32_t *pb) {
    (void)r; (void)l; (void)h; (void)pb; return Z52_WAV_ERR_FORMAT;
}

#include "shutter_sound.c"

int main(void) {
    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    volatile z52_shutter_slot_desc_t *hw  = (volatile z52_shutter_slot_desc_t *)g_slots_mem;

    /* 1. Initial tick in Stock mode: slots remain empty, stock controls untouched */
    z52_shutter_sound_tick();
    assert(ram->state.applied_mode == Z52_SHUTTER_MODE_STOCK);
    assert(g_shutter_en == 0u);
    assert(g_shutter_type == 2u);
    assert(g_shutter_vol == 0u);
    assert(hw[7].ptr == 0ULL && hw[7].byte_len == 0u);

    /* 2. Pick Leica M via select_slot with empty stock slots & beep OFF (vol==0) */
    z52_shutter_sound_menu_open();
    assert(z52_shutter_sound_select_slot(Z52_SHUTTER_MODE_LEICA) == Z52_COMMIT_OK);
    assert(g_armed == 1);
    assert(ram->state.applied_mode == Z52_SHUTTER_MODE_LEICA);
    assert(ram->state.slots_redirected == 0xFFu);
    assert(ram->state.active_pcm_crc32 == Z52_SHUTTER_CRC_LEICA);
    assert(g_shutter_en == 1u);
    assert(g_shutter_type == 0u);
    assert(g_shutter_vol == Z52_SHUTTER_DEFAULT_VOL);
    uint64_t expected_buf = (uint64_t)(uintptr_t)&ram->custom_pcm[0];
    for (int i = 0; i < 8; i++) {
        assert(hw[i].ptr == expected_buf);
        assert(hw[i].byte_len == Z52_SHUTTER_PCM_BYTES);
    }

    /* 2b. Built-in presets 1..3 restore directly on cold boot with zero card dependency */
    for (uint32_t preset = Z52_SHUTTER_MODE_LEICA; preset <= Z52_SHUTTER_MODE_FILM; preset++) {
        assert(z52_shutter_sound_pick_slot(preset) == Z52_COMMIT_OK);
        memset(g_state_ram, 0, sizeof(g_state_ram));
        memset(g_slots_mem, 0, sizeof(g_slots_mem));
        g_shutter_en = 0u;
        g_shutter_type = 2u;
        g_shutter_vol = 0u;
        g_armed = 0;
        z52_shutter_sound_tick();
        assert(g_armed == 1);
        assert(ram->state.mode == preset);
        assert(ram->state.applied_mode == preset);
        assert(ram->pending_slot == Z52_SHUTTER_MODE_STOCK);
        assert(ram->recovery_state == Z52_SHUTTER_REC_IDLE);
    }
    assert(z52_shutter_sound_pick_slot(Z52_SHUTTER_MODE_LEICA) == Z52_COMMIT_OK);

    /* 3. Silent mode ON must suppress shutter_en (0x220A) after periodic verify */
    g_silent_mode = 1u;
    for (uint32_t t = 0u; t < Z52_SHUTTER_VERIFY_DIV; t++) {
        z52_shutter_sound_tick();
    }
    assert(g_shutter_en == 0u);

    /* 4. Silent mode OFF restores shutter_en=1; late Audio Manager overwrite self-heals & backs up */
    g_silent_mode = 0u;
    hw[7].ptr = 0x0A05555000ULL;
    hw[7].byte_len = 4096u;
    for (uint32_t t = 0u; t < Z52_SHUTTER_VERIFY_DIV; t++) {
        z52_shutter_sound_tick();
    }
    assert(g_shutter_en == 1u);
    assert((ram->state.slots_backed_up & (1u << 7)) != 0u);
    assert(hw[7].ptr == expected_buf && hw[7].byte_len == Z52_SHUTTER_PCM_BYTES);

    /* 4b. AUDIOAPL busy suppresses shutter_en without clobbering muted shutter_vol */
    g_audio_state = 5u;
    g_shutter_vol = 0u;
    z52_shutter_sound_tick();
    assert(g_shutter_en == 0u);
    assert(g_shutter_vol == 0u);
    for (uint32_t t = 0u; t < Z52_SHUTTER_VERIFY_DIV; t++) {
        z52_shutter_sound_tick();
    }
    assert(g_shutter_en == 0u);
    assert(g_shutter_vol == 0u);
    g_audio_state = 1u;
    z52_shutter_sound_tick();
    assert(g_shutter_en == 1u);
    assert(g_shutter_vol == Z52_SHUTTER_DEFAULT_VOL);

    /* 5. Pick Stock restores backed-up slot 7, clears empty slots 0..6, and restores controls */
    assert(z52_shutter_sound_select_slot(Z52_SHUTTER_MODE_STOCK) == Z52_COMMIT_OK);
    assert(ram->state.applied_mode == Z52_SHUTTER_MODE_STOCK);
    assert(ram->state.slots_redirected == 0u);
    assert(ram->state.active_pcm_crc32 == 0u);
    assert(hw[7].ptr == 0x0A05555000ULL && hw[7].byte_len == 4096u);
    assert(hw[0].ptr == 0ULL && hw[0].byte_len == 0u);
    assert(g_shutter_en == 0u);
    assert(g_shutter_type == 2u);
    assert(g_shutter_vol == 0u);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            from z52patch.settings_gen import collect_and_validate_settings, generate_settings_header

            generate_settings_header(
                collect_and_validate_settings([ShutterSoundFeature()], target=Z52_C120_PROFILE),
                td_path / "z52_settings_gen.h",
            )
            compile_and_run_host_c(
                self,
                harness,
                include_dirs=[td_path, SHUTTER_DIR],
                extra_flags=("-Wall", "-Wextra", "-DZ52_I18N_HOST_TEST"),
                work_dir=td_path,
                ram_slots="/* provided inline by harness */\n",
                exe_name="host_test",
            )

    @unittest.skipUnless(shutil.which("clang"), "clang is required for C runtime behavioral tests")
    def test_host_real_asset_svc_and_card_cfg_hardening(self) -> None:
        """Link REAL z52_asset_svc.c + z52_card_cfg.c + z52_file_browse.c + z52_wav_io.c + shutter_sound.c.

        Verifies all C7 hardening invariants:
          1. Pre-validation before z52_asset_confirm_selection(): replaced/corrupt S04/S05 returns
             Z52_COMMIT_ERR_REJECTED with ZERO CFG0.BIN/CFG1.BIN and ZERO active custom_pcm pollution.
          2. Pending vs active mode physical separation: unverified/swapped user slots stay STOCK
             with unified Resel/重选 (parent) & Reselect/请重新选择 (panel row 0); cold boot recovers valid slot.
          3. Shared staging pool (z52_staging_pool.h, Z52_STAGE_OWNER_SHUTTER): importing WAV into
             another slot while S04 is playing NEVER alters custom_pcm, active_pcm_crc32, or hw_slots,
             while in-use active slot is protected and staging_arb enforces mutual exclusion.
          4. Browse volume priority honors managed_drive without mutating active_drive and exposes
             subtitle ("Card A"/"A 卡", "Card B"/"B 卡").
          5. Delayed load verifies full identity (drive, mount_gen, 128-bit CID, full_crc, file_size, ZSM).
          6. Live hot-eject / physical CID swap immediately transitions to RESELECT and restores stock slots.
        """
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            mock_inc = td_path / "mock_inc"
            mock_inc.mkdir()

            (mock_inc / "z52_memory_map_gen.h").write_text(
                r"""
#ifndef Z52_MEMORY_MAP_GEN_H
#define Z52_MEMORY_MAP_GEN_H
#include <stdint.h>
extern uint8_t  g_mock_ui_ram[0x4000];
extern uint8_t  g_mock_staging_pool[0x20000];
extern uint8_t  g_mock_qsd_staging[128];
extern uint8_t  g_mock_qsd_vfs[2112];
extern uint8_t  g_mock_loader_buf[4096];
#define Z52_UI_SHARED_RAM_VA    ((uint64_t)(uintptr_t)&g_mock_ui_ram[0])
#define Z52_UI_SHARED_RAM_SIZE  0x4000u
#define Z52_SD_STAGING_VA       ((uint64_t)(uintptr_t)&g_mock_staging_pool[0])
#define Z52_SD_STAGING_SIZE     0x20000u
#define Z52_QEMU_STAGING_VA     ((uint64_t)(uintptr_t)&g_mock_qsd_staging[0])
#define Z52_QEMU_VFS_VA         ((uint64_t)(uintptr_t)&g_mock_qsd_vfs[0])
#define Z52_RAM_LOADER_VA       ((uint64_t)(uintptr_t)&g_mock_loader_buf[0])
#define FW_DRAM_BASE            0x0ULL
#define FW_DRAM_LIMIT           0xFFFFFFFFFFFFFF00ULL
#endif
""",
                encoding="utf-8",
            )
            (mock_inc / "z52_ram_slots.h").write_text(
                r"""
#ifndef Z52_RAM_SLOTS_H
#define Z52_RAM_SLOTS_H
#include <stdint.h>
extern uint8_t g_mock_shutter_ram[0x18000];
extern uint8_t g_mock_staging_arb_ram[64];
extern uint8_t g_mock_asset_svc_ram[2048];
extern uint8_t g_mock_card_cfg_ram[2048];
extern uint8_t g_mock_file_browse_ram[256];
#define Z52_RAM_SHUTTER_SOUND_VA   ((uint64_t)(uintptr_t)&g_mock_shutter_ram[0])
#define Z52_RAM_SHUTTER_SOUND_SIZE 0x18000u
#define Z52_RAM_STAGING_ARB_VA     ((uint64_t)(uintptr_t)&g_mock_staging_arb_ram[0])
#define Z52_RAM_STAGING_ARB_SIZE   64u
#define Z52_STAGE_OWNER_SHUTTER    1u
#define Z52_STAGE_OWNER_PCNNP      2u
#define Z52_RAM_ASSET_SVC_VA       ((uint64_t)(uintptr_t)&g_mock_asset_svc_ram[0])
#define Z52_RAM_ASSET_SVC_SIZE     2048u
#define Z52_RAM_CARD_CFG_VA        ((uint64_t)(uintptr_t)&g_mock_card_cfg_ram[0])
#define Z52_RAM_CARD_CFG_SIZE      2048u
#define Z52_RAM_FILE_BROWSE_VA     ((uint64_t)(uintptr_t)&g_mock_file_browse_ram[0])
#define Z52_RAM_FILE_BROWSE_SIZE   256u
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
extern uint32_t g_mock_rec_state, g_mock_silent_mode, g_mock_audio_state;
extern uint32_t g_mock_shutter_en, g_mock_shutter_type, g_mock_shutter_vol;
extern uint64_t g_mock_hw_slots[16];
#define FW_PERSIST_WORD_VA        ((uint64_t)(uintptr_t)&g_mock_p1)
#define FW_PERSIST_WORD2_VA       ((uint64_t)(uintptr_t)&g_mock_p2)
#define FW_PERSIST_WORD3_VA       ((uint64_t)(uintptr_t)&g_mock_p3)
#define FW_PERSIST_WORD4_VA       ((uint64_t)(uintptr_t)&g_mock_p4)
#define FW_PERSIST_WORD5_VA       ((uint64_t)(uintptr_t)&g_mock_p5)
#define FW_MOVIE_REC_STATE_VA     ((uint64_t)(uintptr_t)&g_mock_rec_state)
#define FW_REC_ACTIVE_VA          ((uint64_t)(uintptr_t)&g_mock_rec_state)
#define FW_SILENT_MODE_VA         ((uint64_t)(uintptr_t)&g_mock_silent_mode)
#define FW_AUDIO_SERVICE_STATE_VA ((uint64_t)(uintptr_t)&g_mock_audio_state)
#define FW_SHUTTER_SLOTS_VA       ((uint64_t)(uintptr_t)&g_mock_hw_slots[0])
#define FW_SHUTTER_SLOT_COUNT     8u
#define FW_SHUTTER_SND_EN_VA      ((uint64_t)(uintptr_t)&g_mock_shutter_en)
#define FW_SHUTTER_SND_TYPE_VA    ((uint64_t)(uintptr_t)&g_mock_shutter_type)
#define FW_SHUTTER_VOL_VA         ((uint64_t)(uintptr_t)&g_mock_shutter_vol)
#define FW_SD_MOUNT_A_VA          0ULL
#define FW_SD_MOUNT_B_VA          0ULL
#define FW_FS_O_RDONLY            0x000u
#define FW_FS_O_WRONLY            0x001u
#define FW_FS_O_CREAT             0x100u
#define FW_FS_O_CREAT_WRONLY      0x101u
#define FW_FS_O_TRUNC             0x200u
#define FW_FS_O_REPLACE           0x301u
#define FW_FS_ATTR_NONE           0x00u
#define FW_FS_ATTR_READONLY       0x01u
#define FW_FS_ATTR_SUBDIR         0x10u
#define FW_FS_ATTR_ARCHIVE        0x20u
#define FW_FS_DIR_ATTR_ALL        0x37u
#define FW_FS_STAT_BUF_SIZE       0x240u
#define FW_FS_ENTRY_LFN_OFF       0x0Eu
#define FW_FS_ENTRY_ATTR_OFF      0x20Eu
#define FW_FS_STAT_SIZE_LO_OFF    0x218u
#define FW_FS_STAT_SIZE_HI_OFF    0x21Cu
#define FW_FS_REL_PATH_MAX        127u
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
extern uint8_t g_mock_cid_a[16];
extern uint8_t g_mock_cid_b[16];
static inline uint32_t fw_be_manageable_drive_count(void) { return 2u; }
static inline char     fw_be_manageable_drive_at(uint32_t i) { return (i == 0u) ? 'A' : 'B'; }
static inline int      fw_be_sd_read_cid(char drive, uint8_t out_cid[16]) {
    const uint8_t *src = (drive == 'B' || drive == 'b') ? g_mock_cid_b : g_mock_cid_a;
    for (int i = 0; i < 16; i++) out_cid[i] = src[i];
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
static inline void z52_mem_dcache_clean(const void *p, uint32_t n) { (void)p; (void)n; }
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
#define Z52_FEAT_SHUTTER_SOUND (1u << 9)
extern int g_mock_armed;
static inline int  z52_feature_enabled(uint32_t bit) { (void)bit; return g_mock_armed; }
static inline void z52_gate_arm_from_menu(void) { g_mock_armed = 1; }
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

            from z52patch.settings_gen import collect_and_validate_settings, generate_settings_header

            generate_settings_header(
                collect_and_validate_settings([ShutterSoundFeature()], target=Z52_C120_PROFILE),
                mock_inc / "z52_settings_gen.h",
            )
            (mock_inc / "z52_settings.h").write_text(
                (RUNTIME_DIR / "services" / "z52_settings.h").read_text(encoding="utf-8"),
                encoding="utf-8",
            )
            (mock_inc / "z52_lut_io.h").write_text(
                (RUNTIME_DIR / "services" / "z52_lut_io.h").read_text(encoding="utf-8"),
                encoding="utf-8",
            )

            harness_c = td_path / "harness_real_shutter_cfg.c"
            harness_c.write_text(
                r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "shutter_sound.h"
#include "z52_asset_svc.h"
#include "z52_card_cfg.h"
#include "z52_crc32.h"
#include "z52_fs.h"
#include "z52_loader.h"
#include "z52_ram.h"
#include "z52_settings.h"
#include "z52_str.h"
#include "z52_ui_kit.h"
#include "z52_wav_io.h"

uint32_t g_mock_p1 = 0u, g_mock_p2 = 0u, g_mock_p3 = 0u, g_mock_p4 = 0u, g_mock_p5 = 0u;
uint32_t g_mock_mgen_a = 3u, g_mock_mgen_b = 5u;
uint32_t g_mock_rec_state = 0u, g_mock_silent_mode = 0u, g_mock_audio_state = 1u;
uint32_t g_mock_shutter_en = 0u, g_mock_shutter_type = 2u, g_mock_shutter_vol = 0u;
uint64_t g_mock_hw_slots[16];
uint8_t  g_mock_cid_a[16] = { 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8,
                              0xA9, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF, 0xB0 };
uint8_t  g_mock_cid_b[16] = { 0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8,
                              0xB9, 0xBA, 0xBB, 0xBC, 0xBD, 0xBE, 0xBF, 0xC0 };
uint8_t  g_mock_ui_ram[0x4000];
uint8_t  g_mock_staging_pool[0x20000] __attribute__((aligned(64)));
uint8_t  g_mock_staging_arb_ram[64] __attribute__((aligned(64)));
uint8_t  g_mock_shutter_ram[0x18000] __attribute__((aligned(64)));
uint8_t  g_mock_asset_svc_ram[2048];
uint8_t  g_mock_card_cfg_ram[2048];
uint8_t  g_mock_file_browse_ram[256];
uint8_t  g_mock_qsd_staging[128];
uint8_t  g_mock_qsd_vfs[2112];
uint8_t  g_mock_loader_buf[4096];
z52_core_ram_t g_mock_core_ram;
int g_mock_armed = 1;
static uint32_t g_mock_lang = FW_LANG_EN;

uint32_t z52_ui_effective_lang(void) { return g_mock_lang; }
int  z52_persist_read_raw(uint16_t *out) { return z52_persist_word_read_raw(FW_PERSIST_WORD_VA, out); }
void z52_persist_set_field(uint32_t shift, uint32_t mask, uint32_t val) {
    z52_persist_word_set_field(FW_PERSIST_WORD_VA, shift, mask, val);
}

/* ---- In-memory FAT store backing fw_fs_* for REAL z52_asset_svc.c & z52_card_cfg.c ---- */
#define MAX_MEM_FILES 32
#define MAX_MEM_FILE_BYTES 24576u

typedef struct {
    int      used;
    char     path[128];
    uint8_t  data[MAX_MEM_FILE_BYTES];
    uint32_t len;
} mem_file_t;

static mem_file_t g_files[MAX_MEM_FILES];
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
    for (int i = 0; i < MAX_MEM_FILES; i++) {
        if (g_files[i].used && ci_eq(g_files[i].path, path)) return i;
    }
    return -1;
}

static int put_file(const char *path, const void *data, uint32_t len) {
    int idx = find_file(path);
    if (idx < 0) {
        for (int i = 0; i < MAX_MEM_FILES; i++) {
            if (!g_files[i].used) { idx = i; break; }
        }
    }
    assert(idx >= 0 && len <= MAX_MEM_FILE_BYTES);
    g_files[idx].used = 1;
    strncpy(g_files[idx].path, path, sizeof(g_files[idx].path) - 1u);
    g_files[idx].path[sizeof(g_files[idx].path) - 1u] = '\0';
    if (len > 0u) memcpy(g_files[idx].data, data, len);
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
    if (g_fds[fd].pos + len > MAX_MEM_FILE_BYTES) return -1;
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
int  z52_fs_is_mounted(void) { return ((g_mock_mgen_a & 1u) || (g_mock_mgen_b & 1u)) ? 1 : 0; }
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

extern const z52_asset_mgr_desc_t z52_shutter_mgr_desc;

/* Build a valid .ZSM binary with distinct deterministic PCM pattern */
static uint32_t make_zsm(
    uint8_t *out, uint32_t pcm_bytes, const char *name, const char *short_name, uint8_t seed, int corrupt_crc) {
    uint32_t total = Z52_ZSM_HDR_SIZE + pcm_bytes;
    memset(out, 0, total);
    uint8_t *pcm = out + Z52_ZSM_HDR_SIZE;
    for (uint32_t i = 0u; i < pcm_bytes; i++) {
        pcm[i] = (uint8_t)((seed * 37u + i * 13u) & 0xFFu);
    }
    z52_zsm_header_t *h = (z52_zsm_header_t *)(void *)out;
    h->magic = Z52_ZSM_MAGIC;
    h->version = Z52_ZSM_VERSION;
    h->pcm_bytes = pcm_bytes;
    h->pcm_crc32 = z52_crc32(pcm, pcm_bytes) ^ (corrupt_crc ? 0x12345678u : 0u);
    h->src_rate = 48000u;
    h->src_channels = 2u;
    h->src_bits = 16u;
    strncpy(h->name, name, sizeof(h->name) - 1u);
    strncpy(h->short_name, short_name, sizeof(h->short_name) - 1u);
    return total;
}

/* Build a minimal valid 48 kHz 16-bit mono PCM RIFF/WAVE file */
static uint32_t make_wav(uint8_t *out, uint32_t n_frames) {
    uint32_t data_bytes = n_frames * 2u;
    uint32_t riff_size = 36u + data_bytes;
    memset(out, 0, 44u + data_bytes);
    memcpy(out + 0, "RIFF", 4u);
    memcpy(out + 4, &riff_size, 4u);
    memcpy(out + 8, "WAVE", 4u);
    memcpy(out + 12, "fmt ", 4u);
    uint32_t fmt_sz = 16u; memcpy(out + 16, &fmt_sz, 4u);
    uint16_t audio_fmt = 1u, ch = 1u, blk = 2u, bits = 16u;
    uint32_t rate = 48000u, brate = 96000u;
    memcpy(out + 20, &audio_fmt, 2u);
    memcpy(out + 22, &ch, 2u);
    memcpy(out + 24, &rate, 4u);
    memcpy(out + 28, &brate, 4u);
    memcpy(out + 32, &blk, 2u);
    memcpy(out + 34, &bits, 2u);
    memcpy(out + 36, "data", 4u);
    memcpy(out + 40, &data_bytes, 4u);
    for (uint32_t i = 0u; i < n_frames; i++) {
        int16_t s = (int16_t)((i & 8u) ? 12000 : -12000);
        memcpy(out + 44u + i * 2u, &s, 2u);
    }
    return 44u + data_bytes;
}

int main(void) {
    z52_loader_ram_t *lram = (z52_loader_ram_t *)(void *)g_mock_loader_buf;
    lram->st.magic = Z52_LOADER_MAGIC;
    lram->st.loaded = 1u;
    lram->patch_drive = 'A';
    lram->patch_mount_gen = g_mock_mgen_a;

    static uint8_t zsm_a4[8192], zsm_a5[8192], zsm_a5_rep[8192], zsm_a5_bad[8192], zsm_b4[8192];
    static uint8_t wav_imp[4096];
    uint32_t len_a4     = make_zsm(zsm_a4,     7712u, "M6 Click",  "M6Clk", 0x11u, 0);
    uint32_t len_a5     = make_zsm(zsm_a5,     7712u, "F3 Snap",   "F3Snp", 0x22u, 0);
    uint32_t len_a5_rep = make_zsm(zsm_a5_rep, 7712u, "Evil Rep",  "EvilR", 0x77u, 0);
    uint32_t len_a5_bad = make_zsm(zsm_a5_bad, 7712u, "Bad CRC",   "BadC",  0x99u, 1);
    uint32_t len_b4     = make_zsm(zsm_b4,     4000u, "CardB Snd", "CardB", 0x55u, 0);
    uint32_t len_wav    = make_wav(wav_imp, 600u);

    put_file("A:\\Z52\\LIB\\SOUND\\S04.ZSM", zsm_a4, len_a4);
    put_file("A:\\Z52\\LIB\\SOUND\\S05.ZSM", zsm_a5, len_a5);
    put_file("B:\\Z52\\LIB\\SOUND\\S04.ZSM", zsm_b4, len_b4);
    put_file("A:\\IMPORT\\SOUND\\import6.wav", wav_imp, len_wav);

    volatile z52_shutter_sound_ram_t *ram = z52_shutter_sound_ram();
    volatile z52_shutter_slot_desc_t *hw  = (volatile z52_shutter_slot_desc_t *)g_mock_hw_slots;
    char lbuf[64];

    /* ---- 1. Pending vs Active separation BEFORE first tick & on unconfirmed card ---- */
    assert(z52_setting_set_shutter_sound_mode(4u) == 1);
    assert(z52_setting_set_shutter_sound_witness(2u) == 1);
    uint32_t p3_snap = g_mock_p3;
    memset(g_mock_shutter_ram, 0, sizeof(g_mock_shutter_ram));
    g_mock_lang = FW_LANG_EN;
    assert(strcmp(z52_shutter_sound_menu_short_label(0u), "Resel") == 0);
    assert(ram->recovery_state == Z52_SHUTTER_REC_PENDING);
    assert(ram->state.mode == Z52_SHUTTER_MODE_STOCK);
    assert(ram->pending_slot == 4u);
    assert(strcmp(z52_shutter_sound_panel_current_label(FW_LANG_EN, lbuf, sizeof(lbuf)), "Reselect") == 0);
    assert(strcmp(z52_shutter_sound_panel_current_label(FW_LANG_ZH, lbuf, sizeof(lbuf)), "请重新选择") == 0);
    g_mock_lang = FW_LANG_ZH;
    assert(strcmp(z52_shutter_sound_menu_short_label(0u), "重选") == 0);
    g_mock_lang = FW_LANG_EN;

    /* Tick without valid WL.CFG -> transitions PENDING -> RESELECT, never applies S04, SNOR untouched */
    z52_shutter_sound_tick();
    assert(ram->recovery_state == Z52_SHUTTER_REC_RESELECT);
    assert(ram->state.mode == Z52_SHUTTER_MODE_STOCK);
    assert(ram->state.applied_mode == Z52_SHUTTER_MODE_STOCK);
    assert(ram->pending_slot == 4u);
    assert(g_mock_p3 == p3_snap);
    assert(ram->state.slots_redirected == 0u);
    assert(strcmp(z52_shutter_sound_menu_short_label(0u), "Resel") == 0);
    assert(strcmp(z52_shutter_sound_panel_current_label(FW_LANG_EN, lbuf, sizeof(lbuf)), "Reselect") == 0);

    /* ---- 2. Open selector on Card A & select valid S04 -> real CFG0/CFG1 written ---- */
    z52_shutter_sound_menu_open();
    assert(strcmp(z52_shutter_sound_select_subtitle(FW_LANG_EN, lbuf, sizeof(lbuf)), "Card A") == 0);
    assert(strcmp(z52_shutter_sound_select_subtitle(FW_LANG_ZH, lbuf, sizeof(lbuf)), "A 卡") == 0);
    /* Row 0=OFF, 1=Leica, 2=DSLR, 3=Film, 4=S04, 5=S05 */
    assert(z52_shutter_sound_select_slot(4u) == Z52_COMMIT_OK);
    assert(ram->state.mode == 4u && ram->state.applied_mode == 4u);
    assert(ram->pending_slot == 0u && ram->recovery_state == Z52_SHUTTER_REC_VERIFIED);
    assert(ram->active_drive == 'A' && ram->active_pcm_bytes == 7712u);
    assert(strcmp(z52_shutter_sound_menu_short_label(4u), "M6Clk") == 0);
    assert(strcmp(z52_shutter_sound_panel_current_label(FW_LANG_EN, lbuf, sizeof(lbuf)), "S04 M6 Click") == 0);

    uint32_t expected_a4_pcm_crc = z52_crc32(zsm_a4 + Z52_ZSM_HDR_SIZE, 7712u);
    assert(ram->state.active_pcm_crc32 == expected_a4_pcm_crc);

    /* Snapshot CFG0.BIN / CFG1.BIN & active custom_pcm */
    int c0 = find_file("A:\\Z52\\CFG0.BIN");
    int c1 = find_file("A:\\Z52\\CFG1.BIN");
    assert((c0 >= 0 && g_files[c0].len > 0u) || (c1 >= 0 && g_files[c1].len > 0u));
    static uint8_t cfg0_snap[MAX_MEM_FILE_BYTES], cfg1_snap[MAX_MEM_FILE_BYTES];
    static uint8_t pcm_snap[7712];
    uint32_t cfg0_len = (c0 >= 0) ? g_files[c0].len : 0u;
    uint32_t cfg1_len = (c1 >= 0) ? g_files[c1].len : 0u;
    if (c0 >= 0) memcpy(cfg0_snap, g_files[c0].data, cfg0_len);
    if (c1 >= 0) memcpy(cfg1_snap, g_files[c1].data, cfg1_len);
    for (uint32_t i = 0u; i < 7712u; i++) pcm_snap[i] = ram->custom_pcm[i];
    uint8_t witness_snap = ram->snor_witness;
    assert(witness_snap >= 1u && witness_snap <= 3u);

    /* ---- 3. Empty slot (S06) -> Z52_COMMIT_ERR_REJECTED & zero CFG / custom_pcm pollution ---- */
    assert(z52_shutter_sound_pick_slot(6u) == Z52_COMMIT_ERR_REJECTED);
    assert(ram->last_select_err == Z52_ASSET_ERR_NOT_FOUND);
    assert(ram->state.mode == 4u && ram->state.applied_mode == 4u);

    /* ---- 4a. Externally replaced S05 -> Z52_COMMIT_ERR_REJECTED & ZERO CFG/custom_pcm pollution ---- */
    put_file("A:\\Z52\\LIB\\SOUND\\S05.ZSM", zsm_a5_rep, len_a5_rep);
    assert(z52_shutter_sound_pick_slot(5u) == Z52_COMMIT_ERR_REJECTED);
    assert(ram->last_select_err == Z52_ASSET_ERR_SLOT_CHANGED);
    assert(ram->rescan_req == 1u);
    assert(ram->state.mode == 4u && ram->state.applied_mode == 4u && ram->snor_witness == witness_snap);
    assert(find_file("A:\\Z52\\CFG0.BIN") == c0 && find_file("A:\\Z52\\CFG1.BIN") == c1);
    if (c0 >= 0) assert(g_files[c0].len == cfg0_len && memcmp(g_files[c0].data, cfg0_snap, cfg0_len) == 0);
    if (c1 >= 0) assert(g_files[c1].len == cfg1_len && memcmp(g_files[c1].data, cfg1_snap, cfg1_len) == 0);
    for (uint32_t i = 0u; i < 7712u; i++) assert(ram->custom_pcm[i] == pcm_snap[i]);

    /* ---- 4b. Corrupt/bad-format S05 -> Z52_COMMIT_ERR_REJECTED & ZERO CFG/custom_pcm pollution ---- */
    put_file("A:\\Z52\\LIB\\SOUND\\S05.ZSM", zsm_a5_bad, len_a5_bad);
    ram->wav_slots[5u - Z52_SHUTTER_WAV_MIN].full_crc32 = z52_crc32(zsm_a5_bad, len_a5_bad);
    ram->wav_slots[5u - Z52_SHUTTER_WAV_MIN].file_size  = len_a5_bad;
    assert(z52_shutter_sound_pick_slot(5u) == Z52_COMMIT_ERR_REJECTED);
    assert(ram->last_select_err == Z52_ASSET_ERR_VERIFY || ram->last_select_err == Z52_ASSET_ERR_FORMAT);
    assert(ram->state.mode == 4u && ram->state.applied_mode == 4u && ram->snor_witness == witness_snap);
    assert(find_file("A:\\Z52\\CFG0.BIN") == c0 && find_file("A:\\Z52\\CFG1.BIN") == c1);
    if (c0 >= 0) assert(g_files[c0].len == cfg0_len && memcmp(g_files[c0].data, cfg0_snap, cfg0_len) == 0);
    if (c1 >= 0) assert(g_files[c1].len == cfg1_len && memcmp(g_files[c1].data, cfg1_snap, cfg1_len) == 0);
    for (uint32_t i = 0u; i < 7712u; i++) assert(ram->custom_pcm[i] == pcm_snap[i]);

    /* tick() consumes rescan_req cleanly when idle */
    z52_shutter_sound_tick();
    assert(ram->rescan_req == 0u);

    /* ---- 5. Playing S04 while importing WAV into S06 via shared staging pool (mutual exclusion) ---- */
    assert(z52_shutter_mgr_desc.is_slot_in_use(4u, 'A') == 1);
    assert(z52_shutter_mgr_desc.is_slot_in_use(6u, 'A') == 0);
    assert(z52_shutter_mgr_desc.is_slot_in_use(4u, 'B') == 0);

    z52_file_ref_t fref;
    z52_slot_ref_t sref_inuse, sref_s06;
    memset(&fref, 0, sizeof(fref));
    memset(&sref_inuse, 0, sizeof(sref_inuse));
    memset(&sref_s06, 0, sizeof(sref_s06));

    fref.drive = 'A';
    fref.flags = Z52_FREF_F_HAS_CID | Z52_FREF_F_HAS_LFN;
    fref.mount_gen = g_mock_mgen_a;
    fref.size = len_wav;
    memcpy(fref.cid, g_mock_cid_a, 16u);
    strcpy(fref.root_dir, "IMPORT\\SOUND");
    strcpy(fref.rel_path, "import6.wav");
    strcpy(fref.display_name, "import6.wav");

    /* Attempt to overwrite active S04 on Card A -> MUST fail IN_USE */
    sref_inuse.asset_class = Z52_ASSET_CLASS_SHUTTER_SND;
    sref_inuse.slot = 4u;
    sref_inuse.drive = 'A';
    sref_inuse.occupied = 1u;
    sref_inuse.mount_gen = g_mock_mgen_a;
    sref_inuse.full_crc32 = z52_crc32(zsm_a4, len_a4);
    sref_inuse.file_size = len_a4;
    sref_inuse.has_cid = 1u;
    memcpy(sref_inuse.cid, g_mock_cid_a, 16u);
    assert(z52_shutter_mgr_desc.import_file(&fref, &sref_inuse, 0u) == Z52_ASSET_ERR_IN_USE);
    assert(z52_shutter_mgr_desc.delete_slot(&sref_inuse) == Z52_ASSET_ERR_IN_USE);

    /* Verify mutual exclusion with other staging pool owners (e.g. PCNNP / PTP_FS) */
    assert(z52_staging_owner_load() == Z52_STAGE_OWNER_NONE);
    assert(z52_staging_try_acquire(Z52_STAGE_OWNER_PCNNP) == 1);
    sref_s06.asset_class = Z52_ASSET_CLASS_SHUTTER_SND;
    sref_s06.slot = 6u;
    sref_s06.drive = 'A';
    sref_s06.occupied = 0u;
    sref_s06.mount_gen = g_mock_mgen_a;
    sref_s06.has_cid = 1u;
    memcpy(sref_s06.cid, g_mock_cid_a, 16u);
    assert(z52_shutter_mgr_desc.import_file(&fref, &sref_s06, 0u) == Z52_ASSET_ERR_BUSY);
    assert(z52_staging_owner_load() == Z52_STAGE_OWNER_PCNNP);
    z52_staging_release(Z52_STAGE_OWNER_PCNNP);
    assert(z52_staging_owner_load() == Z52_STAGE_OWNER_NONE);

    /* Import into S06 on Card A -> succeeds via Z52_STAGE_OWNER_SHUTTER, NEVER interrupts S04 playback! */
    assert(z52_shutter_mgr_desc.import_file(&fref, &sref_s06, 0u) == Z52_ASSET_OK);
    assert(z52_staging_owner_load() == Z52_STAGE_OWNER_NONE);
    assert(find_file("A:\\Z52\\LIB\\SOUND\\S06.ZSM") >= 0);
    assert(ram->state.mode == 4u && ram->state.applied_mode == 4u);
    assert(ram->wav_loaded_slot == 4u && ram->active_pcm_bytes == 7712u);
    assert(ram->state.active_pcm_crc32 == expected_a4_pcm_crc);
    for (uint32_t i = 0u; i < 7712u; i++) assert(ram->custom_pcm[i] == pcm_snap[i]);
    uint64_t expected_pcm_va = (uint64_t)(uintptr_t)&ram->custom_pcm[0];
    for (int i = 0; i < 8; i++) {
        assert(hw[i].ptr == expected_pcm_va && hw[i].byte_len == 7712u);
    }

    /* ---- 6. Browse volume priority: managed_drive='B' honored without mutating active_drive='A' ---- */
    z52_shutter_mgr_desc.on_prepare_drive('B', g_mock_mgen_b);
    assert(ram->managed_drive == 'B' && ram->active_drive == 'A');
    assert(z52_shutter_sound_menu_get() == 0u);
    assert(strcmp(z52_shutter_sound_menu_short_label(4u), "M6Clk") == 0);
    assert(strcmp(z52_shutter_sound_panel_current_label(FW_LANG_EN, lbuf, sizeof(lbuf)), "S04 M6 Click") == 0);
    z52_shutter_sound_menu_open();
    assert(ram->managed_drive == 'B' && ram->active_drive == 'A');
    assert(strcmp(z52_shutter_sound_select_subtitle(FW_LANG_EN, lbuf, sizeof(lbuf)), "Card B") == 0);
    assert(strcmp(z52_shutter_sound_select_subtitle(FW_LANG_ZH, lbuf, sizeof(lbuf)), "B 卡") == 0);
    z52_shutter_mgr_desc.on_prepare_drive('A', g_mock_mgen_a);
    assert(strcmp(z52_shutter_sound_select_subtitle(FW_LANG_EN, lbuf, sizeof(lbuf)), "Card A") == 0);

    /* ---- 7. Cold reboot: zero ALL RAM (keep SNOR + WL.CFG + S04.ZSM) -> S04 recovers cleanly! ---- */
    memset(g_mock_shutter_ram, 0, sizeof(g_mock_shutter_ram));
    memset(g_mock_staging_pool, 0, sizeof(g_mock_staging_pool));
    memset(g_mock_staging_arb_ram, 0, sizeof(g_mock_staging_arb_ram));
    memset(g_mock_asset_svc_ram, 0, sizeof(g_mock_asset_svc_ram));
    memset(g_mock_card_cfg_ram, 0, sizeof(g_mock_card_cfg_ram));
    memset(g_mock_file_browse_ram, 0, sizeof(g_mock_file_browse_ram));
    memset(g_mock_hw_slots, 0, sizeof(g_mock_hw_slots));
    z52_shutter_sound_tick();
    assert(ram->state.mode == 4u && ram->state.applied_mode == 4u);
    assert(ram->pending_slot == 0u && ram->recovery_state == Z52_SHUTTER_REC_VERIFIED);
    assert(ram->active_drive == 'A' && ram->active_pcm_bytes == 7712u);
    assert(ram->state.active_pcm_crc32 == expected_a4_pcm_crc);
    assert(strcmp((const char *)ram->active_name, "M6 Click") == 0);
    assert(strcmp(z52_shutter_sound_panel_current_label(FW_LANG_EN, lbuf, sizeof(lbuf)), "S04 M6 Click") == 0);

    /* ---- 8. Delayed load identity check: valid reload succeeds, tampered file fails to RESELECT ---- */
    ram->wav_loaded_slot = 0u;
    for (uint32_t t = 0u; t < Z52_SHUTTER_VERIFY_DIV; t++) z52_shutter_sound_tick();
    assert(ram->wav_loaded_slot == 4u && ram->recovery_state == Z52_SHUTTER_REC_VERIFIED);

    /* Tamper S04 on disk with another valid .ZSM and force delayed reload -> MUST refuse & RESELECT! */
    put_file("A:\\Z52\\LIB\\SOUND\\S04.ZSM", zsm_a5_rep, len_a5_rep);
    ram->wav_loaded_slot = 0u;
    for (uint32_t t = 0u; t < Z52_SHUTTER_VERIFY_DIV; t++) z52_shutter_sound_tick();
    assert(ram->recovery_state == Z52_SHUTTER_REC_RESELECT);
    assert(ram->state.mode == Z52_SHUTTER_MODE_STOCK && ram->state.applied_mode == Z52_SHUTTER_MODE_STOCK);
    assert(ram->state.slots_redirected == 0u);
    /* Restore original S04.ZSM */
    put_file("A:\\Z52\\LIB\\SOUND\\S04.ZSM", zsm_a4, len_a4);

    /* ---- 9. Dual-card live hot-eject & physical CID swap TOCTOU -> immediate RESELECT ---- */
    z52_shutter_sound_menu_open();
    assert(z52_shutter_sound_pick_slot(4u) == Z52_COMMIT_OK);
    assert(ram->state.mode == 4u && ram->state.applied_mode == 4u && ram->recovery_state == Z52_SHUTTER_REC_VERIFIED);

    /* 9a. Hot-eject Card A (mount_gen becomes even) -> label read immediately invalidates BEFORE tick() */
    g_mock_mgen_a = 4u;
    g_mock_lang = FW_LANG_EN;
    assert(strcmp(z52_shutter_sound_menu_short_label(4u), "Resel") == 0);
    assert(ram->recovery_state == Z52_SHUTTER_REC_RESELECT);
    assert(ram->state.mode == Z52_SHUTTER_MODE_STOCK && ram->state.applied_mode == Z52_SHUTTER_MODE_STOCK);
    assert(ram->pending_slot == 4u && ram->state.slots_redirected == 0u);

    /* 9b. Remount Card A, re-select S04, then swap 128-bit physical CID -> immediate RESELECT */
    g_mock_mgen_a = 5u;
    lram->patch_mount_gen = g_mock_mgen_a;
    z52_shutter_sound_menu_open();
    assert(z52_shutter_sound_pick_slot(4u) == Z52_COMMIT_OK);
    assert(ram->state.mode == 4u && ram->recovery_state == Z52_SHUTTER_REC_VERIFIED);
    g_mock_cid_a[0] ^= 0xFFu;
    assert(strcmp(z52_shutter_sound_panel_current_label(FW_LANG_ZH, lbuf, sizeof(lbuf)), "请重新选择") == 0);
    assert(ram->recovery_state == Z52_SHUTTER_REC_RESELECT);
    assert(ram->state.mode == Z52_SHUTTER_MODE_STOCK && ram->state.applied_mode == Z52_SHUTTER_MODE_STOCK);
    assert(ram->state.slots_redirected == 0u);

    printf("HOST_SHUTTER_SOUND_REAL_ASSET_CFG_OK\n");
    return 0;
}
""",
                encoding="utf-8",
            )

            card_cfg_c = td_path / "z52_card_cfg.c"
            card_cfg_c.write_text((RUNTIME_DIR / "services" / "z52_card_cfg.c").read_text(encoding="utf-8"), encoding="utf-8")
            file_browse_c = td_path / "z52_file_browse.c"
            file_browse_c.write_text((RUNTIME_DIR / "services" / "z52_file_browse.c").read_text(encoding="utf-8"), encoding="utf-8")
            asset_svc_c = td_path / "z52_asset_svc.c"
            asset_svc_c.write_text((RUNTIME_DIR / "services" / "z52_asset_svc.c").read_text(encoding="utf-8"), encoding="utf-8")
            wav_io_c = td_path / "z52_wav_io.c"
            wav_io_c.write_text((RUNTIME_DIR / "codecs" / "z52_wav_io.c").read_text(encoding="utf-8"), encoding="utf-8")

            run_res = compile_and_run_host_c(
                self,
                [
                    RUNTIME_DIR / "services" / "z52_crc32.c",
                    RUNTIME_DIR / "services" / "z52_str.c",
                    card_cfg_c,
                    file_browse_c,
                    asset_svc_c,
                    wav_io_c,
                    RUNTIME_DIR / "ui" / "z52_ui_kit.c",
                    SHUTTER_DIR / "shutter_sound.c",
                    harness_c,
                ],
                include_dirs=[
                    mock_inc,
                    RUNTIME_DIR / "core",
                    RUNTIME_DIR / "services",
                    RUNTIME_DIR / "drivers",
                    RUNTIME_DIR / "ui",
                    RUNTIME_DIR / "codecs",
                    SHUTTER_DIR,
                ],
                extra_flags=("-Wall", "-Wextra", "-Werror", "-DZ52_I18N_HOST_TEST"),
                work_dir=td_path,
                include_runtime=False,
                include_fw=False,
                exe_name="harness_real_shutter_cfg",
            )
            self.assertIn("HOST_SHUTTER_SOUND_REAL_ASSET_CFG_OK", run_res.stdout)


if __name__ == "__main__":
    unittest.main()
