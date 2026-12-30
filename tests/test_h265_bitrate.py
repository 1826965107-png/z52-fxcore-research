"""Contract, host C behavioral, Pure-RO, and coexistence tests for features/video/h265_bitrate."""
from __future__ import annotations

import shutil
import tempfile
import unittest
from pathlib import Path

from features import ALL_FEATURES, PRESETS
from features.video.h265_bitrate.feature import H265BitrateFeature
from tests.helpers import (
    assert_aarch64_pure_ro,
    compile_aarch64_object,
    compile_and_run_host_c,
    prepare_target_gen_dir,
)
from z52patch.builder import RUNTIME_INCLUDE_DIRS
from z52patch.hooks import generate_hooks_source
from z52patch.image import ROOT
from z52patch.plan import plan_build
from z52patch.settings_gen import generate_settings_header
from z52patch.slots import (
    LOADER_SLOT_BY_VA,
    assert_resident_symbols_clean,
    generate_loader_slots_header,
    generate_loader_tramps_source,
    slots_for_profile,
)
from z52patch.target import load_target

FW_DIR = ROOT / "firmware" / "z52_c120"
FEAT_DIR = ROOT / "features" / "video" / "h265_bitrate"


class TestH265BitrateFeature(unittest.TestCase):
    def test_metadata_settings_menu_and_slot77_hooks(self) -> None:
        feat = H265BitrateFeature()
        self.assertEqual(feat.name, "h265_bitrate")
        self.assertEqual(feat.domain, "video")
        self.assertFalse(feat.debug_only)
        self.assertEqual(feat.requires, ("gate",))
        self.assertEqual(feat.supported_targets, ("z52_c120",))
        self.assertEqual(feat.ram_bytes, 64)
        self.assertTrue(feat.uses_asset_svc)
        self.assertIn(H265BitrateFeature, ALL_FEATURES)
        self.assertIn("h265_bitrate", PRESETS["full"])
        self.assertNotIn("h265_bitrate", PRESETS["default"])

        # Zero-SNOR card-backed setting
        settings = feat.settings()
        self.assertEqual(len(settings), 1)
        s0 = settings[0]
        self.assertEqual(s0.key_id, 0x0B01)
        self.assertEqual(s0.key, "h265_bitrate.tier")
        self.assertEqual(s0.c_name, "h265_bitrate_tier")
        self.assertEqual(s0.value_type, "u8")
        self.assertEqual(s0.storage, "card")
        self.assertEqual((s0.default, s0.min_val, s0.max_val), (0, 0, 4))
        self.assertNotIn(s0.key, load_target().snor_key_layout)

        # Declarative PanelWidget stepper menu item (5-segment OpenVG bar, unified with Video quality (N-RAW))
        items = feat.menu_items()
        self.assertEqual(len(items), 1)
        m = items[0]
        self.assertEqual(m.id, "h265_bitrate")
        self.assertEqual(m.title.zh, "视频品质 (H.265)")
        self.assertEqual(m.title.en, "Video quality (H.265)")
        self.assertEqual(m.target, "video")
        self.assertEqual(m.after_stock_row, 9)
        self.assertEqual(m.category, "video")
        self.assertEqual(m.widget_kind, "panel")
        self.assertTrue(m.uses_ui_pool)
        self.assertEqual(len(m.widget.rows), 1)
        self.assertEqual(m.widget.rows[0].kind, "stepper")
        self.assertEqual(m.widget.rows[0].label.zh, "码率")
        self.assertEqual(m.widget.rows[0].label.en, "Bitrate")
        self.assertEqual(len(m.widget.rows[0].values), 5)
        self.assertEqual(m.widget.rows[0].values[0].zh, "最低 20%")
        self.assertEqual(m.widget.rows[0].values[4].zh, "正常 100%")
        self.assertEqual(m.widget.short_options[0].zh, "正常")
        self.assertEqual(m.widget.short_options[0].en, "NORM")

        # Slot 77 (hv_rate_0..3) before + after hooks at priority 40
        specs = feat.hooks()
        self.assertEqual(len(specs), 8)
        self.assertEqual(len({s.target_va for s in specs}), 4)
        release_slots = {s.id for s in slots_for_profile("release")}
        for s in specs:
            self.assertEqual(s.priority, 40)
            self.assertIn(s.stage, ("before", "after"))
            self.assertIn(s.target_va, LOADER_SLOT_BY_VA)
            slot, site = LOADER_SLOT_BY_VA[s.target_va]
            self.assertEqual(slot.id, 77)
            self.assertIn(slot.id, release_slots)
            self.assertEqual(site.orig_callee, s.orig_callee)
            self.assertEqual(site.kind, s.kind)

    def test_slot77_coexistence_with_h265_opengate_and_solo_plan(self) -> None:
        # Solo dynamic/static plan in release & debug
        for prof in ("release", "debug"):
            for mode in ("dynamic", "static"):
                with self.subTest(profile=prof, mode=mode):
                    plan = plan_build(["gate", "h265_bitrate"], mode=mode, profile=prof)
                    self.assertIn("h265_bitrate", plan.ram_slots_dict)
                    self.assertEqual(plan.ram_slots_dict["h265_bitrate"]["size"], 64)
                    self.assertIn("card_cfg", plan.ram_slots_dict)
                    self.assertIn("asset_svc", plan.ram_slots_dict)
                    self.assertEqual([m.spec.id for m in plan.menus], ["h265_bitrate"])
                    self.assertEqual([s.spec.key for s in plan.settings], ["h265_bitrate.tier"])

        # Coexistence plan with h265_opengate: priority 40 before priority 50 on all 4 hv_rate sites
        plan_both = plan_build(["gate", "h265_opengate", "h265_bitrate"], mode="dynamic", profile="release")
        hv_rate_vas = {s.target_va for s in H265BitrateFeature().hooks()}
        for va in hv_rate_vas:
            for stage in ("before", "after"):
                subs = sorted(
                    (h for h in plan_both.hook_specs if h.target_va == va and h.stage == stage),
                    key=lambda h: h.priority,
                )
                self.assertEqual(
                    [(h.fn, h.priority) for h in subs],
                    [
                        (f"z52_h265_bitrate_rate_{stage}", 40),
                        (f"z52_hv_rate_{stage}", 50),
                    ],
                )

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_host_c_scaling_tiers_guards_and_opengate_coexistence(self) -> None:
        harness_c = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "h265_bitrate.h"

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
    p[2] = (uint8_t)((v >> 16u) & 0xFFu);
    p[3] = (uint8_t)((v >> 24u) & 0xFFu);
}

static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8u) & 0xFFu);
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0]
        | ((uint32_t)p[1] << 8u)
        | ((uint32_t)p[2] << 16u)
        | ((uint32_t)p[3] << 24u);
}

static void make_row(uint8_t row[36], uint32_t codec, uint16_t depth, uint16_t w, uint32_t h, uint32_t bps) {
    memset(row, 0, 36u);
    wr32(row + 0u, codec);
    wr16(row + 4u, depth);
    wr16(row + 6u, w);
    wr32(row + 8u, h);
    wr32(row + 12u, 30000u);
    wr32(row + 16u, 1001u);
    wr32(row + 24u, 1u);
    wr32(row + 28u, bps);
    wr32(row + 32u, 1u);
}

static void init_state(z52_h265_bitrate_state_t *st, uint8_t tier) {
    memset(st, 0, sizeof(*st));
    st->magic = Z52_H265_BITRATE_MAGIC;
    st->version = Z52_H265_BITRATE_VERSION;
    st->tier = tier;
}

int main(void) {
    /* 1. Tier percentage table & stepper bidirectional mapping */
    const uint32_t exp_pct[5] = {100u, 60u, 45u, 30u, 20u};
    for (uint32_t t = 0u; t < 5u; t++) {
        assert(z52_h265_bitrate_tier_pct(t) == exp_pct[t]);
        uint32_t step = z52_h265_bitrate_step_from_tier(t);
        assert(step == (4u - t));
        assert(z52_h265_bitrate_tier_from_step(step) == t);
    }
    assert(z52_h265_bitrate_tier_pct(5u) == 100u);
    assert(z52_h265_bitrate_tier_pct(99u) == 100u);
    assert(z52_h265_bitrate_step_from_tier(99u) == 4u);
    assert(z52_h265_bitrate_tier_from_step(99u) == 0u);

    /* 2. All 5 tiers across 8-bit/10-bit 4K (16:9 & 3:2 OpenGate) and FHD */
    struct {
        uint16_t depth;
        uint16_t w;
        uint32_t h;
        uint32_t k1;
        uint32_t k2;
        uint32_t stock_bps;
    } cases[] = {
        { 8u, 3840u, 2160u, 0u, 2u, 180000000u},
        { 8u, 3840u, 2560u, 0u, 2u, 180000000u},
        {10u, 3840u, 2160u, 1u, 2u, 225000000u},
        {10u, 3840u, 2560u, 1u, 2u, 225000000u},
        {10u, 3840u, 2160u, 1u, 2u, 400000000u},
        { 8u, 1920u, 1080u, 0u, 3u,  45000000u},
        {10u, 1920u, 1080u, 1u, 3u,  56000000u},
        {10u, 1920u, 1080u, 1u, 0u,  56000000u},
    };

    for (uint32_t ci = 0u; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
        for (uint32_t tier = 0u; tier < 5u; tier++) {
            z52_h265_bitrate_state_t st;
            init_state(&st, (uint8_t)tier);
            uint8_t row[36];
            make_row(row, 1u, cases[ci].depth, cases[ci].w, cases[ci].h, cases[ci].stock_bps);
            const uint64_t fake_dst = 0x0A05001000ULL;

            z52_h265_bitrate_eval_before(
                &st, 2u, 1, 1, 8u, 11u, 1, 1u, cases[ci].k1, cases[ci].k2, fake_dst, 1);

            uint32_t out_bps = 0u;
            int applied = z52_h265_bitrate_eval_after(&st, 2u, 1, 1, row, fake_dst, &out_bps);

            assert(st.rate_match[2] == 0u);
            assert(st.saved_rate_dst[2] == 0ULL);

            if (tier == 0u) {
                /* Tier 0 = 100% stock: strict passthrough */
                assert(applied == 0);
                assert(rd32(row + 28u) == cases[ci].stock_bps);
                assert(st.rate_fixes == 0u);
            } else {
                uint32_t expected = (uint32_t)(((uint64_t)cases[ci].stock_bps * exp_pct[tier]) / 100ULL);
                assert(applied == 1);
                assert(out_bps == expected);
                assert(rd32(row + 28u) == expected);
                assert(st.rate_fixes == 1u);
                /* Wave5 target_kbps range check */
                uint32_t target_kbps = expected / 1200u;
                assert(target_kbps >= 10u && target_kbps <= 480000u);
            }
        }
    }

    /* 3. H.264 exclusion (k0 == 0 and dst codec == 0) */
    {
        z52_h265_bitrate_state_t st;
        init_state(&st, 2u);
        uint8_t row[36];
        make_row(row, 0u, 8u, 1920u, 1080u, 28000000u);
        z52_h265_bitrate_eval_before(&st, 0u, 1, 1, 8u, 11u, 1, 0u, 0u, 3u, 0x0A05001000ULL, 1);
        assert(st.rate_match[0] == 0u);
        assert(z52_h265_bitrate_eval_after(&st, 0u, 1, 1, row, 0x0A05001000ULL, NULL) == 0);
        assert(rd32(row + 28u) == 28000000u);
        /* Even if key matched, fallback row 0 (codec=0) is rejected in after */
        z52_h265_bitrate_eval_before(&st, 0u, 1, 1, 8u, 11u, 1, 1u, 0u, 2u, 0x0A05001000ULL, 1);
        assert(st.rate_match[0] == 1u);
        assert(z52_h265_bitrate_eval_after(&st, 0u, 1, 1, row, 0x0A05001000ULL, NULL) == 0);
        assert(rd32(row + 28u) == 28000000u);
        assert(st.rate_fixes == 0u);
    }

    /* 4. 8K (7680x4320, k2 == 1) exclusion */
    {
        z52_h265_bitrate_state_t st;
        init_state(&st, 1u);
        uint8_t row[36];
        make_row(row, 1u, 10u, 7680u, 4320u, 480000000u);
        z52_h265_bitrate_eval_before(&st, 1u, 1, 1, 8u, 11u, 1, 1u, 1u, 1u, 0x0A05001000ULL, 1);
        assert(st.rate_match[1] == 0u);
        assert(z52_h265_bitrate_scale_row(row, 1u, NULL) == 0);
        assert(rd32(row + 28u) == 480000000u);
    }

    /* 5. Playback exclusion (LV_MODE == 11) */
    {
        z52_h265_bitrate_state_t st;
        init_state(&st, 3u);
        uint8_t row[36];
        make_row(row, 1u, 10u, 3840u, 2160u, 225000000u);
        z52_h265_bitrate_eval_before(&st, 3u, 1, 1, 11u, 11u, 1, 1u, 1u, 2u, 0x0A05001000ULL, 1);
        assert(st.rate_match[3] == 0u);
        assert(z52_h265_bitrate_eval_after(&st, 3u, 1, 1, row, 0x0A05001000ULL, NULL) == 0);
        assert(rd32(row + 28u) == 225000000u);
        assert(st.rate_fixes == 0u);
    }

    /* 6. Disarmed or feature-disabled passthrough */
    {
        z52_h265_bitrate_state_t st;
        init_state(&st, 4u);
        uint8_t row[36];
        make_row(row, 1u, 10u, 3840u, 2160u, 225000000u);

        /* Disarmed in before */
        z52_h265_bitrate_eval_before(&st, 0u, 0, 1, 8u, 11u, 1, 1u, 1u, 2u, 0x0A05001000ULL, 1);
        assert(st.rate_match[0] == 0u);
        assert(z52_h265_bitrate_eval_after(&st, 0u, 0, 1, row, 0x0A05001000ULL, NULL) == 0);
        assert(rd32(row + 28u) == 225000000u);

        /* Feature disabled in before */
        z52_h265_bitrate_eval_before(&st, 0u, 1, 0, 8u, 11u, 1, 1u, 1u, 2u, 0x0A05001000ULL, 1);
        assert(st.rate_match[0] == 0u);

        /* Armed in before, disarmed before after -> clears slot and skips */
        z52_h265_bitrate_eval_before(&st, 0u, 1, 1, 8u, 11u, 1, 1u, 1u, 2u, 0x0A05001000ULL, 1);
        assert(st.rate_match[0] == 1u);
        assert(z52_h265_bitrate_eval_after(&st, 0u, 0, 1, row, 0x0A05001000ULL, NULL) == 0);
        assert(st.rate_match[0] == 0u);
        assert(st.saved_rate_dst[0] == 0ULL);
        assert(rd32(row + 28u) == 225000000u);
    }

    /* 7. Invalid / zero / out-of-range orig_bps and invalid depth rejection */
    {
        uint8_t row[36];
        const uint32_t bad_bps[] = {0u, 11999u, 15000u, 1000000001u, 0xFFFFFFFFu};
        for (uint32_t i = 0u; i < sizeof(bad_bps) / sizeof(bad_bps[0]); i++) {
            make_row(row, 1u, 10u, 3840u, 2160u, bad_bps[i]);
            /* Note: 15000 * 20% = 3000 < 12000 -> rejected at tier 4! */
            assert(z52_h265_bitrate_scale_row(row, 4u, NULL) == 0);
            assert(rd32(row + 28u) == bad_bps[i]);
        }
        /* Overflow guard: 999,000,000 * 60% = 599,400,000 > 576,000,000 -> rejected */
        make_row(row, 1u, 10u, 3840u, 2160u, 999000000u);
        assert(z52_h265_bitrate_scale_row(row, 1u, NULL) == 0);
        assert(rd32(row + 28u) == 999000000u);

        /* Bad bit depth (12-bit) rejected */
        make_row(row, 1u, 12u, 3840u, 2160u, 225000000u);
        assert(z52_h265_bitrate_scale_row(row, 2u, NULL) == 0);
        assert(rd32(row + 28u) == 225000000u);
    }

    /* 8. Coexistence with h265_opengate in BOTH hook orders */
    {
        z52_h265_bitrate_state_t st;
        uint8_t row_a[36], row_b[36];
        const uint64_t fake_dst = 0x0A05002000ULL;

        /* Order A (production): h265_bitrate (pri 40) -> h265_opengate (pri 50) */
        init_state(&st, 2u); /* 45% */
        make_row(row_a, 1u, 10u, 3840u, 2160u, 225000000u);
        z52_h265_bitrate_eval_before(&st, 1u, 1, 1, 8u, 11u, 1, 1u, 1u, 2u, fake_dst, 1);
        assert(z52_h265_bitrate_eval_after(&st, 1u, 1, 1, row_a, fake_dst, NULL) == 1);
        /* h265_opengate after: checks dst+8 == 2160, rewrites to 2560 */
        assert(rd32(row_a + 8u) == 2160u);
        wr32(row_a + 8u, 2560u);

        /* Order B (reversed): h265_opengate first (2160 -> 2560), then h265_bitrate */
        init_state(&st, 2u); /* 45% */
        make_row(row_b, 1u, 10u, 3840u, 2160u, 225000000u);
        z52_h265_bitrate_eval_before(&st, 1u, 1, 1, 8u, 11u, 1, 1u, 1u, 2u, fake_dst, 1);
        assert(rd32(row_b + 8u) == 2160u);
        wr32(row_b + 8u, 2560u);
        assert(z52_h265_bitrate_eval_after(&st, 1u, 1, 1, row_b, fake_dst, NULL) == 1);

        assert(memcmp(row_a, row_b, 36u) == 0);
        assert(rd32(row_a + 8u) == 2560u);
        assert(rd32(row_a + 28u) == 101250000u);
    }

    return 0;
}
'''
        with tempfile.TemporaryDirectory() as td:
            harness_path = Path(td) / "test_h265_bitrate_host.c"
            harness_path.write_text(harness_c, encoding="utf-8")
            compile_and_run_host_c(
                self,
                [FEAT_DIR / "h265_bitrate.c", harness_path],
                include_dirs=[FEAT_DIR],
                extra_flags=("-Wall", "-Wextra", "-Werror", "-DZ52_H265_BITRATE_HOST_STANDALONE=1"),
                exe_name="test_h265_bitrate_host",
            )

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_aarch64_pure_ro_and_missing_ram_slot_error(self) -> None:
        feat = H265BitrateFeature()
        plan = plan_build(["gate", "h265_bitrate"], mode="dynamic", profile="release")

        with tempfile.TemporaryDirectory() as td:
            gen_dir = Path(td)
            rel_slots = slots_for_profile("release")
            generate_settings_header(plan.settings, gen_dir / "z52_settings_gen.h")
            generate_loader_slots_header(gen_dir / "z52_loader_slots_gen.h", slots=rel_slots)
            tramps_c = generate_loader_tramps_source(gen_dir / "z52_loader_tramps_gen.c", slots=rel_slots)
            hooks_c = gen_dir / "z52_hooks.c"
            records = generate_hooks_source(feat.hooks(), hooks_c)
            self.assertEqual(len(records), 4)

            assert_aarch64_pure_ro(
                self,
                [
                    FEAT_DIR / "h265_bitrate.c",
                    tramps_c,
                    hooks_c,
                ],
                include_dirs=[
                    FW_DIR,
                    FEAT_DIR,
                    gen_dir,
                    *RUNTIME_INCLUDE_DIRS,
                ],
                extra_flags=("-std=c11", "-mno-outline-atomics"),
                ram_slots={
                    "gate": (0x0A165F0100, 0x640),
                    "h265_bitrate": (0x0A165F9200, 64),
                    "card_cfg": (0x0A165F9300, 2048),
                    "asset_svc": (0x0A165F9B00, 2048),
                },
                require_text=True,
            )

            # Negative compile check: missing Z52_RAM_H265_BITRATE_VA MUST fail with #error
            neg_dir = Path(td) / "neg"
            prepare_target_gen_dir(neg_dir)
            (neg_dir / "z52_ram_slots.h").write_text("/* intentionally empty */\n", encoding="utf-8")
            generate_settings_header(plan.settings, neg_dir / "z52_settings_gen.h")
            res = compile_aarch64_object(
                FEAT_DIR / "h265_bitrate.c",
                include_dirs=[neg_dir, FW_DIR, FEAT_DIR, *RUNTIME_INCLUDE_DIRS],
                out_obj=neg_dir / "h265_bitrate.o",
            )
            self.assertNotEqual(res.returncode, 0, "Missing Z52_RAM_H265_BITRATE_VA must trigger #error")

    def test_resident_symbol_isolation_and_no_raw_addresses(self) -> None:
        # Ensure resident Loader rejects feature symbols and feature sources contain zero raw ROM/MMIO addresses
        with self.assertRaisesRegex(ValueError, "z52_h265_bitrate_"):
            assert_resident_symbols_clean({"z52_h265_bitrate_rate_before": 0x408D4200})

        for src in (FEAT_DIR / "h265_bitrate.h", FEAT_DIR / "h265_bitrate.c"):
            txt = src.read_text(encoding="utf-8")
            self.assertNotRegex(txt, r"0x40[0-9A-Fa-f]{6}|0x0A0[0-9A-Fa-f]{7}")
            self.assertNotIn("h265_opengate.h", txt)
            self.assertNotIn("z52_card_cfg_load", txt)
            self.assertNotIn("z52_card_cfg_commit", txt)


if __name__ == "__main__":
    unittest.main()
