"""Batch 5 tests: BuildPlan, TargetProfile, profile/debug gating, resource ownership, and mock target."""
from __future__ import annotations

import ast
import dataclasses
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from features import PRESETS, resolve_features
from features.photo.photo_lut.feature import PhotoLutFeature
from firmware.z52_c120.menu_catalog import MENU_TARGET_META
from firmware.z52_c120.png_catalog import PNG_ICON_GROUPS
from firmware.z52_c120.symbols import FW_FUNCS, FW_HOOKS
from z52patch import (
    Z52_C120_PROFILE,
    BuildContext,
    BuildPlan,
    CaveAllocator,
    Feature,
    HookSpec,
    Image,
    PageSpec,
    PatchBuilder,
    RamAllocator,
    make_mock_target_profile,
    plan_build,
)
from z52patch.menu_gen import TextSlotAllocator, generate_menu_tables_header
from z52patch.ui_schema import (
    AssetManagerWidget,
    ChoiceWidget,
    FilePickerWidget,
    InfoViewerWidget,
    ListWidget,
    PanelRowSpec,
    PanelWidget,
    SubPageSpec,
    Text,
    ToggleWidget,
)
from z52patch.png_gen import PngOverride, generate_png_overrides_header
from z52patch.manifest import (
    ValidatedLoaderManifest,
    verify_loader_manifest,
    verify_wl_patch_against_manifest,
)
from z52patch.slots import (
    LOADER_ABI_VERSION,
    LOADER_CAP_DEBUG_PROFILE,
    LOADER_HOOK_SLOTS,
    RESIDENT_LOADER_SOURCES,
    loader_capabilities_for_profile,
)

ROOT = Path(__file__).resolve().parents[1]
STOCK_MAIN_BI = ROOT / "local" / "unpacked_z52" / "eg2270_0120i0.bi"
LOADER_MANIFEST = ROOT / "build" / "loader" / "loader_manifest.json"


class _MockStaticGate(Feature):
    name = "mock_static_gate"
    domain = "core"
    description = "Minimal mock resident_core gate enabling static patch_ext zeroing in mock-target tests"
    resident_core = True
    c_sources = ()


class _PortablePilotFeature(Feature):
    """Target-portable feature using only TargetProfile PNG, menu, and RAM paths."""

    name = "pilot_portable"
    domain = "display"
    description = "Portable pilot feature for mock TargetProfile verification"
    required_capabilities = ("png_service", "native_menu")
    optional_capabilities = (
        ("hdr_preview", "HDR preview disabled on target lacking DISP HDR capability"),
    )
    c_sources = (ROOT / "runtime" / "drivers" / "z52_lv_pipe.c",)
    tick_fn = "pilot_tick"
    ram_bytes = 512
    ram_align = 64

    def menu_items(self) -> list[PageSpec]:
        return [
            PageSpec(
                id="pilot_mode",
                title=Text("试点模式", "Pilot mode"),
                widget=ToggleWidget(
                    options=(Text("关", "OFF"), Text("开", "ON")),
                    short_options=(Text("关", "OFF"), Text("开", "ON")),
                    get_fn="pilot_menu_get",
                    pick_fn="pilot_menu_pick",
                ),
                after_stock_row=2,
                category="display",
                target="video",
            )
        ]

    def png_overrides(self) -> tuple[PngOverride, ...]:
        return (PngOverride(icon_group="pilot_badge", select_fn="pilot_select_png"),)


class _DebugRequiredCapFeature(Feature):
    name = "dbg_req_cap"
    domain = "core"
    description = "Debug-only feature requiring loader_debug_profile capability"
    debug_only = True
    required_capabilities = ("loader_debug_profile",)
    c_sources = (ROOT / "runtime" / "drivers" / "z52_lv_pipe.c",)
    tick_fn = "dbg_req_tick"
    ram_bytes = 128


class _DebugOptionalCapFeature(Feature):
    name = "dbg_opt_cap"
    domain = "core"
    description = "Debug-only feature degrading gracefully on release loader"
    debug_only = True
    optional_capabilities = (
        ("loader_debug_profile", "Debug loader telemetry unavailable on release Loader; basic mode active"),
    )
    c_sources = (ROOT / "runtime" / "drivers" / "z52_lv_pipe.c",)
    tick_fn = "dbg_opt_tick"
    ram_bytes = 128


class _HeavyRamFeature(Feature):
    name = "heavy_ram"
    domain = "display"
    description = "Feature requesting large RAM slice for budget exhaustion test"
    c_sources = (ROOT / "runtime" / "drivers" / "z52_lv_pipe.c",)
    ram_bytes = 4096
    ram_align = 64


class _ManyMenuFeature(Feature):
    name = "many_menus"
    domain = "display"
    description = "Feature requesting multiple menu items for text slot budget test"
    required_capabilities = ("native_menu",)
    c_sources = (ROOT / "runtime" / "drivers" / "z52_lv_pipe.c",)

    def menu_items(self) -> list[PageSpec]:
        return [
            PageSpec(
                id=f"many_item_{i}",
                title=Text(f"项目 {i}", f"Item {i}"),
                widget=ToggleWidget(
                    options=(Text("关", "OFF"), Text("开", "ON")),
                    short_options=(Text("关", "OFF"), Text("开", "ON")),
                    get_fn=f"many_get_{i}",
                    pick_fn=f"many_pick_{i}",
                ),
                after_stock_row=2,
                category="display",
                target="video",
            )
            for i in range(4)
        ]


def _make_fake_validated_manifest(profile: str) -> ValidatedLoaderManifest:
    caps = loader_capabilities_for_profile(profile)
    return ValidatedLoaderManifest(
        manifest_path=Path("/tmp/fake_loader_manifest.json"),
        schema_version=3,
        target="z52_c120",
        profile=profile,
        capabilities=caps,
        abi_version=LOADER_ABI_VERSION,
        api_size=192,
        loader_id=0x12345678,
        loader_hash="0" * 64,
        pre_backfill_sha256="0" * 64,
        pre_backfill_crc32=0x12345678,
        post_backfill_main_sha256=None,
        slot_count=len(LOADER_HOOK_SLOTS),
        slot_valid_mask=0,
        before_only_mask=0,
        load_va=0x40900000,
        code_max=0x280000,
        data_va=0x0A16580000,
        data_max=0x60000,
        state_ram_va=0x0A165F0000,
        loader_ram_va=0x0A165FF000,
        hook_slots=tuple(s.name for s in LOADER_HOOK_SLOTS),
        slots=LOADER_HOOK_SLOTS,
        symbols={},
        baseline_source="manifest_only",
        verified_loader_main=False,
    )


class TestBuildPlanDeterminismAndParity(unittest.TestCase):
    """§4.2: Shuffled/duplicated determinism, static-vs-dynamic parity, and generator non-reallocation."""

    @classmethod
    def setUpClass(cls) -> None:
        if STOCK_MAIN_BI.is_file():
            raw = STOCK_MAIN_BI.read_bytes()
            cls.stock_img = Image(raw[:-2] if len(raw) == Z52_C120_PROFILE.main_bytes + 2 else raw)
        else:
            cls.stock_img = None
        cls.validated_loader = (
            verify_loader_manifest(LOADER_MANIFEST, expected_profile="release")
            if LOADER_MANIFEST.is_file()
            else _make_fake_validated_manifest("release")
        )

    def test_plan_is_immutable(self) -> None:
        plan = plan_build(["gate", "log", "photo_lut"], mode="static", img=self.stock_img)
        with self.assertRaises(dataclasses.FrozenInstanceError):
            plan.profile = "debug"  # type: ignore[misc]
        # Static build with VG menu (requires ui_pool in patch_ext) without resident 'gate' MUST fail loudly
        with self.assertRaisesRegex(ValueError, r"ui_pool.*patch_ext.*gate"):
            plan_build([_ManyMenuFeature()], mode="static", target=Z52_C120_PROFILE)

    def test_shuffled_and_duplicated_inputs_produce_identical_plans(self) -> None:
        canonical = list(PRESETS["full"])
        shuffled_dup = [
            "raw_precapture",
            "photo_lut",
            "log",
            "ui_zh",
            "photo_lut",
            "nraw_opengate",
            "false_color",
            "log_lut",
            "log",
            "shutter_sound",
            "photo_fx",
            "live_photo",
            "gate",
            "h265_bitrate",
            "h265_opengate",
            "pcnnp_af",
            "safe_wipe",
            "raw_precapture",
        ]
        for mode in ("static", "dynamic"):
            lm = self.validated_loader if mode == "dynamic" else None
            p1 = plan_build(canonical, mode=mode, img=self.stock_img, loader_manifest=lm)
            p2 = plan_build(shuffled_dup, mode=mode, img=self.stock_img, loader_manifest=lm)
            self.assertEqual(p1.features, p2.features)
            self.assertEqual(p1.sources, p2.sources)
            self.assertEqual(p1.ticks, p2.ticks)
            self.assertEqual(p1.init_fns, p2.init_fns)
            self.assertEqual(p1.hooks, p2.hooks)
            self.assertEqual(p1.png_overrides, p2.png_overrides)
            self.assertEqual(p1.menus, p2.menus)
            self.assertEqual(p1.ram_layout, p2.ram_layout)
            self.assertEqual(p1.text_slots, p2.text_slots)
            self.assertEqual(p1.degradations, p2.degradations)
            self.assertEqual(p1.dynamic_used_slots, p2.dynamic_used_slots)
            self.assertEqual(p1.dynamic_hook_regs, p2.dynamic_hook_regs)
            self.assertEqual(p1.to_manifest_dict(), p2.to_manifest_dict())

    def test_static_and_dynamic_plans_match_shared_declarations_and_explain_diffs(self) -> None:
        p_static = plan_build(PRESETS["full"], mode="static", img=self.stock_img)
        p_dyn = plan_build(
            PRESETS["full"],
            mode="dynamic",
            img=self.stock_img,
            loader_manifest=self.validated_loader,
        )

        # Shared declarations MUST match identically in content & order
        self.assertEqual(p_static.png_overrides, p_dyn.png_overrides)
        self.assertEqual(p_static.menus, p_dyn.menus)
        self.assertEqual(p_static.ticks, p_dyn.ticks)
        self.assertEqual(p_static.init_fns, p_dyn.init_fns)
        self.assertEqual(p_static.hooks, p_dyn.hooks)
        self.assertEqual(p_static.ram_layout, p_dyn.ram_layout)
        self.assertEqual(p_static.text_slots, p_dyn.text_slots)
        self.assertEqual(p_static.ram_primary_used_bytes, p_dyn.ram_primary_used_bytes)
        self.assertEqual(p_static.ram_ext_used_bytes, p_dyn.ram_ext_used_bytes)

        # Explicit explanation for static-only ui_zh in dynamic mode
        dyn_feat_by_name = {f.name: f for f in p_dyn.features}
        self.assertEqual(dyn_feat_by_name["ui_zh"].status, "static_only")
        self.assertIn("Static-only", dyn_feat_by_name["ui_zh"].reason)
        self.assertTrue(
            any(n.kind == "excluded" and n.feature == "ui_zh" for n in p_dyn.degradations)
        )

        # Gate MUST NOT be filtered wholesale: core files are resident_provided, z52_lv_pipe.c is linked!
        self.assertEqual(dyn_feat_by_name["gate"].status, "resident_provided")
        gate_srcs = {s.path.name: s for s in p_dyn.sources if s.owner == "gate"}
        self.assertEqual(gate_srcs["z52_gate.c"].status, "resident_provided")
        self.assertEqual(gate_srcs["z52_persist.c"].status, "resident_provided")
        self.assertEqual(gate_srcs["z52_fwver.c"].status, "resident_provided")
        self.assertEqual(gate_srcs["z52_lv_pipe.c"].status, "linked")
        self.assertIn("gate", p_dyn.ram_slots_dict)
        self.assertTrue(any(h.feature == "gate" for h in p_dyn.hooks))

        # Every resident source must be marked resident_provided, never linked into WL.PATCH
        res_set = {p.resolve() for p in RESIDENT_LOADER_SOURCES}
        for s in p_dyn.sources:
            if s.status == "linked":
                self.assertNotIn(s.path.resolve(), res_set)

        # N-RAW extra 6 FSFR text slots are pre-allocated in BuildPlan
        fsfr_slots = [ts for ts in p_dyn.text_slots if ts.owner == "nraw_fsfr_fx"]
        self.assertEqual(len(fsfr_slots), 1)
        self.assertEqual(fsfr_slots[0].feature, "nraw_opengate")
        self.assertEqual(fsfr_slots[0].count, 6)

    def test_generators_do_not_reallocate_when_consuming_build_plan(self) -> None:
        if self.stock_img is None:
            self.skipTest("stock eg2270_0120i0.bi required")
        plan = plan_build(PRESETS["full"], mode="static", img=self.stock_img)
        fresh_alloc = TextSlotAllocator.from_target(plan.target)
        cursor_before = fresh_alloc.cursor

        with tempfile.TemporaryDirectory() as td:
            gen_h = Path(td) / "z52_menu_gen.h"
            out_items = generate_menu_tables_header(
                self.stock_img,
                plan.menu_specs,
                gen_h,
                slot_allocator=fresh_alloc,
                target=plan.target,
                allocated_items=plan.allocated_menu_dicts,
            )
            # Allocator cursor MUST NOT advance when pre-allocated BuildPlan items are provided
            self.assertEqual(fresh_alloc.cursor, cursor_before)
            self.assertEqual(fresh_alloc.allocations, [])
            self.assertEqual(out_items, plan.allocated_menu_dicts)

            # NrawOpengateFeature.generate_headers MUST consume ctx.allocated_text_slots without re-allocating
            nraw_feat = next(f for f in plan.active_feature_instances if f.name == "nraw_opengate")
            pb = PatchBuilder(target=plan.target)
            ctx = BuildContext(
                builder=pb,
                gen_dir=Path(td),
                enabled_features=plan.enabled_feature_names,
                profile=plan.profile,
                target=plan.target,
                plan=plan,
                ram_slots=plan.ram_slots_dict,
                text_slots=fresh_alloc,
                allocated_text_slots=plan.text_slot_map,
            )
            nraw_feat.generate_headers(ctx)
            self.assertEqual(fresh_alloc.cursor, cursor_before)
            fsfr_h = (Path(td) / "z52_nraw_vft_fsfr_gen.h").read_text(encoding="utf-8")
            self.assertIn(f"#define Z52_SLOT_FSFR_32_BASE  {plan.text_slot_map['nraw_fsfr_fx'][0]}u", fsfr_h)

    def test_static_dry_run_manifest_ownership(self) -> None:
        if self.stock_img is None:
            self.skipTest("stock eg2270_0120i0.bi required")
        feats = resolve_features(["log", "false_color", "photo_lut"])
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            rep = PatchBuilder().build_features(feats, td_p / "a", "det_a", dry_run=True)
            self.assertEqual(rep["build_plan"]["mode"], "static")
            self.assertTrue(rep["ram_slots"])
            self.assertTrue(rep["menu_items"])
            self.assertTrue(rep["png_overrides"])
            self.assertTrue(rep["hook_chains"])
            for gname in ("z52_ram_slots.h", "z52_menu_gen.h", "z52_png_overrides_gen.h", "z52_hooks.c", "z52_dispatch.c"):
                self.assertTrue((td_p / "a" / "gen" / gname).is_file(), f"Missing generated {gname}")

    def test_eg_only_keyless_build_emits_eg_and_refuses_bin_repack(self) -> None:
        if self.stock_img is None:
            self.skipTest("stock eg2270_0120i0.bi required")
        feats = resolve_features(["gate", "log"])
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            pb = PatchBuilder(
                stock_path=td_p / "missing_stock.bin",
                aes_path=td_p / "missing_aes.bin",
                salt_path=td_p / "missing_salt.bin",
            )
            self.assertIsNone(pb.pkg)
            out_dir = td_p / "eg_out"
            rep = pb.build_features(feats, out_dir, "eg_test", eg_only=True)
            self.assertFalse(rep["dry_run"])
            self.assertTrue(rep["eg_only"])
            self.assertIsNone(rep["package_output"])
            self.assertTrue(Path(rep["eg_output"]).is_file())
            self.assertTrue((out_dir / "manifest.json").is_file())
            fail_dir = td_p / "fail_repack"
            with self.assertRaisesRegex(RuntimeError, r"--eg-only"):
                pb.build_and_verify(fail_dir, "fail_repack", dry_run=False)
            self.assertFalse(fail_dir.exists())
            fail_static = td_p / "fail_static"
            with self.assertRaisesRegex(RuntimeError, r"--eg-only"):
                pb.build_features(feats, fail_static, "fail_static", dry_run=False, eg_only=False)
            self.assertFalse(fail_static.exists())


class TestProfileAndDebugCapabilityGating(unittest.TestCase):
    """§4.2: release|debug isolation, debug_only rejection, and release-loader debug capability gating."""

    def test_release_rejects_debug_only_features_in_both_modes(self) -> None:
        rel_loader = _make_fake_validated_manifest("release")
        for mode in ("static", "dynamic"):
            with self.assertRaisesRegex(ValueError, "Release build rejects debug_only feature"):
                plan_build(
                    [_DebugOptionalCapFeature()],
                    mode=mode,
                    profile="release",
                    loader_manifest=rel_loader if mode == "dynamic" else None,
                )

    def test_release_rejects_debug_loader_manifest(self) -> None:
        dbg_loader = _make_fake_validated_manifest("debug")
        with self.assertRaisesRegex(ValueError, "Release build refuses non-release Loader manifest"):
            plan_build(
                ["false_color"],
                mode="dynamic",
                profile="release",
                loader_manifest=dbg_loader,
            )

    def test_debug_patch_on_release_loader_enforces_required_and_degrades_optional_capabilities(self) -> None:
        rel_loader = _make_fake_validated_manifest("release")
        dbg_loader = _make_fake_validated_manifest("debug")
        self.assertEqual(rel_loader.capabilities & LOADER_CAP_DEBUG_PROFILE, 0)
        self.assertNotEqual(dbg_loader.capabilities & LOADER_CAP_DEBUG_PROFILE, 0)

        # Required debug loader capability -> error on release loader, succeeds on debug loader
        with self.assertRaisesRegex(ValueError, r"dbg_req_cap.*loader_profile=release.*loader_debug_profile"):
            plan_build(
                [_DebugRequiredCapFeature()],
                mode="dynamic",
                profile="debug",
                loader_manifest=rel_loader,
            )
        ok_req = plan_build(
            [_DebugRequiredCapFeature()],
            mode="dynamic",
            profile="debug",
            loader_manifest=dbg_loader,
        )
        self.assertEqual(ok_req.features[0].status, "linked")
        self.assertEqual(ok_req.degradations, ())

        # Optional debug loader capability -> degrades cleanly on release loader and writes report
        deg_plan = plan_build(
            [_DebugOptionalCapFeature()],
            mode="dynamic",
            profile="debug",
            loader_manifest=rel_loader,
        )
        self.assertEqual(deg_plan.features[0].status, "degraded")
        self.assertEqual(deg_plan.features[0].degraded_capabilities, ("loader_debug_profile",))
        self.assertEqual(len(deg_plan.degradations), 1)
        self.assertEqual(deg_plan.degradations[0].kind, "degraded")
        self.assertEqual(deg_plan.degradations[0].capability, "loader_debug_profile")
        self.assertIn("basic mode", deg_plan.degradations[0].reason)
        rep = deg_plan.to_manifest_dict()
        self.assertEqual(len(rep["degradations"]), 1)  # type: ignore[arg-type]


class TestTargetProfileAndMockPortability(unittest.TestCase):
    """§4.3: Single-source TargetProfile, bare fallback removal, mock replacement & refusal."""

    def test_c120_profile_matches_single_source_and_photo_lut_has_no_bare_fallbacks(self) -> None:
        self.assertEqual(Z52_C120_PROFILE.id, "z52_c120")
        self.assertTrue(Z52_C120_PROFILE.flashable)
        self.assertEqual(dict(Z52_C120_PROFILE.fw_funcs), FW_FUNCS)
        self.assertEqual(dict(Z52_C120_PROFILE.fw_hooks), FW_HOOKS)
        self.assertEqual(set(Z52_C120_PROFILE.png_icon_groups.keys()), set(PNG_ICON_GROUPS.keys()))
        self.assertEqual(set(Z52_C120_PROFILE.menu_target_meta.keys()), set(MENU_TARGET_META.keys()))

        photo_lut_src = (ROOT / "features" / "photo" / "photo_lut" / "feature.py").read_text(encoding="utf-8")
        self.assertNotIn("getattr(FW_DATA", photo_lut_src)
        tree = ast.parse(photo_lut_src)
        bare_rom_literals = [
            hex(node.value)
            for node in ast.walk(tree)
            if isinstance(node, ast.Constant)
            and isinstance(node.value, int)
            and not isinstance(node.value, bool)
            and node.value >= 0x40000000
        ]
        self.assertEqual(bare_rom_literals, [], f"Found bare ROM/MMIO address literals in photo_lut/feature.py: {bare_rom_literals}")

    def test_mock_target_is_strictly_non_flashable(self) -> None:
        mock = make_mock_target_profile(Z52_C120_PROFILE, id="sim_z99")
        self.assertFalse(mock.flashable)
        with self.assertRaisesRegex(ValueError, "non-flashable"):
            mock.assert_flashable()

        if STOCK_MAIN_BI.is_file():
            with tempfile.TemporaryDirectory() as td:
                out_dir = Path(td) / "should_not_exist"
                pb = PatchBuilder(target=mock)
                with self.assertRaisesRegex(ValueError, "non-flashable"):
                    pb.build_features([_PortablePilotFeature()], out_dir=out_dir, name="sim_pkg", dry_run=False)
                self.assertFalse(out_dir.exists())
                with self.assertRaisesRegex(ValueError, "non-flashable"):
                    pb.build_and_verify(out_dir=out_dir, name="sim_pkg")
                self.assertFalse(out_dir.exists())

    def test_c120_only_features_do_not_silently_enable_on_other_targets(self) -> None:
        mock_other = make_mock_target_profile(
            Z52_C120_PROFILE,
            id="sim_other",
            capabilities=("png_service", "native_menu", "resource_alloc"),
        )
        for feat_name in ("ui_zh", "nraw_opengate", "raw_precapture", "photo_lut", "log"):
            with self.subTest(feature=feat_name):
                with self.assertRaisesRegex(ValueError, r"sim_other"):
                    plan_build([feat_name], mode="static", target=mock_other)

    def test_mock_target_replaces_png_and_menu_bindings_without_touching_feature_code(self) -> None:
        pilot = _PortablePilotFeature()
        mock_a = make_mock_target_profile(
            Z52_C120_PROFILE,
            id="sim_alpha",
            capabilities=("png_service", "native_menu", "native_vg_gui", "hdr_preview"),
            fw_hooks={
                "mock_png_0": (0x4033626C, 0x40339094),
            },
            png_asset_hook_keys=("mock_png_0",),
            png_icon_groups={
                "pilot_badge": {"kind": "exact_pair", "solid_id": 4001, "outline_id": 4002},
            },
            budget_overrides={
                "text_slot_item_base": 200,
                "text_slot_max": 240,
                "menu_item_id_base": 20000,
            },
        )
        mock_b_meta = {k: dict(v) for k, v in Z52_C120_PROFILE.menu_target_meta.items()}
        mock_b_meta["video"] = {
            **mock_b_meta["video"],
            "stock_count": 20,
            "reuse_hidden_items": ((11, 0x7777),),
        }
        mock_b = make_mock_target_profile(
            Z52_C120_PROFILE,
            id="sim_beta",
            capabilities=("png_service", "native_menu", "native_vg_gui"),  # lacks optional hdr_preview
            fw_hooks={
                "mock_png_alt": (0x40336404, 0x40339094),
            },
            png_asset_hook_keys=("mock_png_alt",),
            png_icon_groups={
                "pilot_badge": {"kind": "exact_pair", "solid_id": 5501, "outline_id": 5502},
            },
            menu_target_meta=mock_b_meta,
            budget_overrides={
                "text_slot_item_base": 210,
                "text_slot_max": 240,
                "menu_item_id_base": 30000,
            },
        )

        plan_a = plan_build([_MockStaticGate(), pilot], mode="static", target=mock_a)
        plan_b = plan_build([_MockStaticGate(), pilot], mode="static", target=mock_b)

        # PNG icon IDs & hook sites changed purely via TargetProfile
        self.assertEqual((plan_a.png_overrides[0].solid_id, plan_a.png_overrides[0].outline_id), (4001, 4002))
        self.assertEqual((plan_b.png_overrides[0].solid_id, plan_b.png_overrides[0].outline_id), (5501, 5502))
        self.assertEqual({h.spec.target_va for h in plan_a.hooks}, {0x4033626C})
        self.assertEqual({h.spec.target_va for h in plan_b.hooks}, {0x40336404})

        # Generated PNG header reflects replaced target icon IDs
        with tempfile.TemporaryDirectory() as td:
            ha = Path(td) / "a.h"
            hb = Path(td) / "b.h"
            generate_png_overrides_header(list(plan_a.png_overrides), ha)
            generate_png_overrides_header(list(plan_b.png_overrides), hb)
            self.assertIn("4001u, 4002u", ha.read_text(encoding="utf-8"))
            self.assertIn("5501u, 5502u", hb.read_text(encoding="utf-8"))

        # Menu IDs, text slots, and hidden-row reuse changed purely via TargetProfile
        self.assertEqual(plan_a.menus[0].label_slot, 200)
        self.assertEqual(plan_a.menus[0].parent_item_id, 20000)
        self.assertIsNone(plan_a.menus[0].reused_stock_row)

        self.assertEqual(plan_b.menus[0].label_slot, 210)
        self.assertEqual(plan_b.menus[0].parent_item_id, 0x7777)
        self.assertEqual(plan_b.menus[0].reused_stock_row, 11)
        self.assertEqual(plan_b.menus[0].opt_item_base, 30000)

        # Optional capability missing on sim_beta -> cleanly degraded with reason
        pilot_a = next(f for f in plan_a.features if f.name == "pilot_portable")
        pilot_b = next(f for f in plan_b.features if f.name == "pilot_portable")
        self.assertEqual(pilot_a.status, "linked")
        self.assertEqual(plan_a.degradations, ())
        self.assertEqual(pilot_b.status, "degraded")
        self.assertEqual(pilot_b.degraded_capabilities, ("hdr_preview",))
        self.assertEqual(len(plan_b.degradations), 1)
        self.assertIn("HDR preview disabled", plan_b.degradations[0].reason)

    def test_missing_required_bindings_report_feature_and_target(self) -> None:
        pilot = _PortablePilotFeature()
        base_mock = make_mock_target_profile(
            Z52_C120_PROFILE,
            id="sim_missing",
            capabilities=("png_service", "native_menu", "native_vg_gui"),
            png_icon_groups={"pilot_badge": {"kind": "exact_pair", "solid_id": 4001, "outline_id": 4002}},
        )

        # 1. Missing required PNG icon group
        m_no_group = make_mock_target_profile(base_mock, id="sim_no_group", png_icon_groups={})
        with self.assertRaisesRegex(ValueError, r"pilot_portable.*sim_no_group.*pilot_badge"):
            plan_build([_MockStaticGate(), pilot], mode="static", target=m_no_group)

        # 2. Missing required PNG hook binding
        m_no_hook = make_mock_target_profile(base_mock, id="sim_no_hook", drop_fw_hooks=("png_asset_get_0",))
        with self.assertRaisesRegex(ValueError, r"pilot_portable.*sim_no_hook.*png_asset_get_0"):
            plan_build([_MockStaticGate(), pilot], mode="static", target=m_no_hook)

        # 3. Missing required native menu target
        m_no_menu = make_mock_target_profile(base_mock, id="sim_no_menu", menu_valid_targets=("photo",))
        with self.assertRaisesRegex(ValueError, r"pilot_portable.*sim_no_menu.*video"):
            plan_build([_MockStaticGate(), pilot], mode="static", target=m_no_menu)

        # 4. Missing required target capability
        m_no_cap = make_mock_target_profile(base_mock, id="sim_no_cap", drop_capabilities=("png_service",))
        with self.assertRaisesRegex(ValueError, r"pilot_portable.*sim_no_cap.*png_service"):
            plan_build([_MockStaticGate(), pilot], mode="static", target=m_no_cap)

        # 4b. Missing native_vg_gui capability rejected when ToggleWidget/PanelWidget needs VG controls
        m_no_vg = make_mock_target_profile(base_mock, id="sim_no_vg", drop_capabilities=("native_vg_gui",))
        with self.assertRaisesRegex(ValueError, r"pilot_portable.*sim_no_vg.*native_vg_gui"):
            plan_build([_MockStaticGate(), pilot], mode="static", target=m_no_vg)

        # 5. Missing hook binding on real pilot feature (PhotoLutFeature) reports photo_lut + target
        m_no_mipu = make_mock_target_profile(
            Z52_C120_PROFILE,
            id="sim_no_mipu",
            drop_fw_hooks=("pc_lv_stage0",),
        )
        with self.assertRaisesRegex(ValueError, r"photo_lut.*sim_no_mipu.*pc_lv_stage0"):
            PhotoLutFeature().hooks(m_no_mipu)

    def test_shrinking_resource_budgets_fails_before_output_and_reports_shortfall(self) -> None:
        # 1. RAM budget shrunk (primary + ext both too small for 4096 B feature)
        m_small_ram = make_mock_target_profile(
            Z52_C120_PROFILE,
            id="sim_small_ram",
            budget_overrides={
                "feature_ram_limit_va": Z52_C120_PROFILE.budgets.primary_feature_ram_start_va + 1024,
                "ext_ram_limit_va": Z52_C120_PROFILE.budgets.ext_ram_va + 1024,
            },
        )
        with self.assertRaisesRegex(ValueError, r"heavy_ram.*available 1024B, shortfall 3072B"):
            plan_build([_HeavyRamFeature()], mode="static", target=m_small_ram)

        # Verify dry-run build fails before creating output directory!
        if STOCK_MAIN_BI.is_file():
            with tempfile.TemporaryDirectory() as td:
                out_dir = Path(td) / "out_ram"
                with self.assertRaisesRegex(ValueError, r"heavy_ram.*shortfall 3072B"):
                    PatchBuilder(target=m_small_ram).build_features(
                        [_HeavyRamFeature()], out_dir=out_dir, name="ram_fail", dry_run=True
                    )
                self.assertFalse(out_dir.exists())

        # 2. Text slot budget shrunk (4 items need 8 slots, give only 5 slots -> shortfall 1 on item 2)
        m_small_text = make_mock_target_profile(
            Z52_C120_PROFILE,
            id="sim_small_text",
            budget_overrides={
                "text_slot_item_base": 180,
                "text_slot_max": 184,  # 5 slots: item 0 (180..181), item 1 (182..183), item 2 needs 2 (avail 1, shortfall 1)
            },
        )
        with self.assertRaisesRegex(ValueError, r"many_menus:menu:many_item_2.*available 1, shortfall 1"):
            plan_build([_MockStaticGate(), _ManyMenuFeature()], mode="static", target=m_small_text)

        # 3. Loader tick budget shrunk
        m_small_ticks = make_mock_target_profile(
            Z52_C120_PROFILE,
            id="sim_small_ticks",
            budget_overrides={"loader_max_ticks": 1},
        )
        with self.assertRaisesRegex(ValueError, r"tick budget exhausted.*sim_small_ticks.*shortfall 1"):
            plan_build(
                [_DebugOptionalCapFeature(), _PortablePilotFeature()],
                mode="dynamic",
                profile="debug",
                target=make_mock_target_profile(
                    m_small_ticks,
                    id="sim_small_ticks",
                    png_icon_groups={"pilot_badge": {"kind": "exact_pair", "solid_id": 4001, "outline_id": 4002}},
                ),
            )

        # 4. Cave budget shrunk
        m_small_cave = make_mock_target_profile(
            Z52_C120_PROFILE,
            id="sim_small_cave",
            budget_overrides={"cave_code_limit": Z52_C120_PROFILE.budgets.cave_code_start + 1024},
        )
        cave = CaveAllocator.from_target(m_small_cave)
        with self.assertRaisesRegex(ValueError, r"pilot_blob.*available 1024B, shortfall 1024B"):
            cave.reserve(2048, "pilot_blob")

    def test_p1_text_slot_guards_static_only_ram_and_mock_id_parity(self) -> None:
        # 1. Mock target cannot reuse flashable target id
        with self.assertRaisesRegex(ValueError, "cannot reuse flashable target id"):
            make_mock_target_profile(Z52_C120_PROFILE, id="z52_c120")

        # 2. Duplicate text_slot_requests owner rejected by plan_build
        class _DupTextA(Feature):
            name = "dup_text_a"
            domain = "video"
            c_sources = (ROOT / "runtime" / "drivers" / "z52_lv_pipe.c",)

            def text_slot_requests(self) -> tuple[tuple[str, int], ...]:
                return (("shared_owner", 2),)

        class _DupTextB(Feature):
            name = "dup_text_b"
            domain = "video"
            c_sources = (ROOT / "runtime" / "drivers" / "z52_lv_pipe.c",)

            def text_slot_requests(self) -> tuple[tuple[str, int], ...]:
                return (("shared_owner", 3),)

        with self.assertRaisesRegex(ValueError, "Duplicate item text slot owner 'shared_owner'"):
            plan_build([_DupTextA(), _DupTextB()], mode="static", target=Z52_C120_PROFILE)

        # 3. Frozen BuildContext rejects undeclared text slot & count mismatch
        plan_ok = plan_build([_DupTextA()], mode="static", target=Z52_C120_PROFILE)
        seeded = TextSlotAllocator.from_target(Z52_C120_PROFILE)
        seeded.cursor = plan_ok.text_slot_item_next
        ctx = BuildContext(
            builder=None,  # type: ignore[arg-type]
            gen_dir=Path("/tmp"),
            enabled_features=plan_ok.enabled_feature_names,
            profile=plan_ok.profile,
            target=Z52_C120_PROFILE,
            plan=plan_ok,
            text_slots=seeded,
            allocated_text_slots=plan_ok.text_slot_map,
        )
        self.assertEqual(ctx.get_text_slot("shared_owner", 2), Z52_C120_PROFILE.budgets.text_slot_item_base)
        with self.assertRaisesRegex(ValueError, "count mismatch"):
            ctx.get_text_slot("shared_owner", 6)
        with self.assertRaisesRegex(ValueError, "Undeclared text slot request"):
            ctx.get_text_slot("typo_owner", 2)
        # Seeded allocator cannot collide with pre-allocated slots
        self.assertGreaterEqual(ctx.text_slots.cursor, Z52_C120_PROFILE.budgets.text_slot_item_base + 2)

        # 4. Excluded static_only feature with ram_bytes > 0 must not reserve RAM in dynamic mode
        class _StaticOnlyRamFeature(Feature):
            name = "static_ram_only"
            domain = "core"
            static_only = True
            ram_bytes = 2048

        dyn_plan = plan_build(
            [_DupTextA(), _StaticOnlyRamFeature()],
            mode="dynamic",
            target=Z52_C120_PROFILE,
        )
        self.assertNotIn("static_ram_only", {r.owner for r in dyn_plan.ram_layout})

        # 5. PatchBuilder.build_features rejects profile mismatch against pre-built plan
        if STOCK_MAIN_BI.is_file():
            b = PatchBuilder(target=Z52_C120_PROFILE)
            dbg_plan = plan_build(["log"], mode="static", profile="debug", target=Z52_C120_PROFILE, img=b.img)
            with tempfile.TemporaryDirectory() as td:
                with self.assertRaisesRegex(ValueError, "BuildPlan profile"):
                    b.build_features([], Path(td), "mismatch", dry_run=True, profile="release", plan=dbg_plan)

    def test_make_hook_all_four_kinds_and_validation(self) -> None:
        t = Z52_C120_PROFILE

        # 1. kind="bl" (2-tuple and explicit 3-tuple)
        h_bl = t.make_hook("lv_disp_submit", "my_bl_fn", stage="after", priority=25, purpose="bl test", feature="demo")
        self.assertEqual(h_bl.kind, "bl")
        self.assertTrue(h_bl.link)
        self.assertEqual((h_bl.target_va, h_bl.orig_callee), (0x402D5C28, t.fw_funcs["fw_disp_lv_submit"]))
        self.assertEqual((h_bl.fn, h_bl.stage, h_bl.priority, h_bl.purpose), ("my_bl_fn", "after", 25, "bl test"))
        self.assertIsNone(h_bl.skip_va)
        self.assertIsNone(h_bl.orig_insn)

        h_bl3 = t.make_hook("og_dims_0", "my_bl3_fn", feature="demo")
        self.assertEqual(h_bl3.kind, "bl")
        self.assertTrue(h_bl3.link)

        # 2. kind="b_call" (3-tuple)
        h_bcall = t.make_hook("lv_disp_task_submit", "my_bcall_fn", stage="before", priority=60, feature="demo")
        self.assertEqual(h_bcall.kind, "b_call")
        self.assertFalse(h_bcall.link)
        self.assertEqual((h_bcall.target_va, h_bcall.orig_callee), (0x402BF514, t.fw_funcs["fw_disp_lv_task_submit"]))

        # 3. kind="b_tail_regs" (3-tuple, before-only)
        h_tail = t.make_hook("lv_mask_0", "my_tail_fn", stage="before", feature="demo")
        self.assertEqual(h_tail.kind, "b_tail_regs")
        self.assertFalse(h_tail.link)
        with self.assertRaisesRegex(ValueError, "only supports stage='before'"):
            t.make_hook("lv_mask_0", "my_tail_fn", stage="after", feature="demo")

        # 4. kind="b_cond_skip" (5-tuple, before-only)
        h_skip = t.make_hook("tdec_e_rel", "my_skip_fn", stage="before", feature="demo")
        self.assertEqual(h_skip.kind, "b_cond_skip")
        self.assertFalse(h_skip.link)
        self.assertEqual(h_skip.target_va, 0x40E765DC)
        self.assertEqual(h_skip.orig_callee, 0x40E765DC + 4)
        self.assertEqual(h_skip.skip_va, t.fw_funcs["fw_tdec_e_rel_skip"])
        self.assertEqual(h_skip.orig_insn, 0xF94362E0)
        with self.assertRaisesRegex(ValueError, "only supports stage='before'"):
            t.make_hook("tdec_e_rel", "my_skip_fn", stage="after", feature="demo")

        # 5. Error validation: missing key & malformed FW_HOOKS entries
        with self.assertRaisesRegex(ValueError, "missing firmware hook binding 'no_such_hook'"):
            t.make_hook("no_such_hook", "my_fn", feature="demo")

        bad_mock = make_mock_target_profile(
            t,
            id="sim_bad_hooks",
            fw_hooks={
                "bad_len": (0x40000000, 0x40000004, "bl", 0),
                "bad_cond3": (0x40000000, 0x40000004, "b_cond_skip"),
                "bad_kind5": (0x40000000, 0x40000004, "bl", 0x40000008, 0xD503201F),
            },
        )
        with self.assertRaisesRegex(ValueError, "unsupported tuple length 4"):
            bad_mock.make_hook("bad_len", "my_fn", feature="demo")
        with self.assertRaisesRegex(ValueError, "requires a 5-tuple"):
            bad_mock.make_hook("bad_cond3", "my_fn", feature="demo")
        with self.assertRaisesRegex(ValueError, "only supported for kind='b_cond_skip'"):
            bad_mock.make_hook("bad_kind5", "my_fn", feature="demo")


class TestBuildPlanCliDynamicDeterminism(unittest.TestCase):
    """End-to-end CLI check: shuffled --features produces byte-identical Pure-RO WL.PATCH + ownership report."""

    @unittest.skipUnless(LOADER_MANIFEST.is_file() and STOCK_MAIN_BI.is_file(), "Loader manifest & stock MAIN required")
    def test_cli_build_patch_shuffled_determinism_and_manifest_plan(self) -> None:
        validated = verify_loader_manifest(LOADER_MANIFEST, expected_profile="release")
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            out1 = td_p / "sd1"
            out2 = td_p / "sd2"
            for out_dir, feats_arg in (
                (out1, "log,false_color,photo_lut"),
                (out2, "photo_lut,false_color,log,photo_lut,gate"),
            ):
                res = subprocess.run(
                    [
                        sys.executable,
                        "-B",
                        str(ROOT / "patch.py"),
                        "--build-patch",
                        "--loader-manifest",
                        str(LOADER_MANIFEST),
                        "--features",
                        feats_arg,
                        "--out-dir",
                        str(out_dir),
                    ],
                    cwd=str(ROOT),
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertEqual(res.returncode, 0, f"patch.py failed:\n{res.stdout}\n{res.stderr}")

            p1 = (out1 / "Z52" / "WL.PATCH").read_bytes()
            p2 = (out2 / "Z52" / "WL.PATCH").read_bytes()
            self.assertEqual(p1, p2, "Shuffled/duplicated CLI --features produced different WL.PATCH bytes")

            hdr = verify_wl_patch_against_manifest(p1, validated)
            self.assertEqual(hdr.data_size, 0)
            self.assertEqual(hdr.bss_size, 0)

            m1 = json.loads((out1 / "patch_manifest.json").read_text(encoding="utf-8"))
            m2 = json.loads((out2 / "patch_manifest.json").read_text(encoding="utf-8"))
            self.assertEqual(m1["build_plan"], m2["build_plan"])
            bp = m1["build_plan"]
            self.assertEqual(bp["mode"], "dynamic")
            self.assertEqual(bp["profile"], "release")
            self.assertEqual(bp["target"]["id"], "z52_c120")
            self.assertTrue(any(r["owner"] == "png_service" for r in bp["ram_layout"]))
            self.assertTrue(any(s["owner"] == "gate" and s["status"] == "linked" for s in bp["sources"]))
            self.assertTrue(any(s["owner"] == "gate" and s["status"] == "resident_provided" for s in bp["sources"]))


class TestPhase0RecursivePageTreeAndStaticPatchExt(unittest.TestCase):
    """UI v4 Phase 0 (C1): recursive page-tree dependencies, capacity/depth, ui_pool, and static patch_ext."""

    def test_recursive_panel_links_subpage_widgets_in_single_feature_build(self) -> None:
        # Root is PanelWidget; Row 0 pushes ListWidget, Row 2 pushes AssetManagerWidget (with optional 5th layer).
        # Even in a standalone single-feature build, planner must pull list.c, file_picker.c, asset_mgr.c, panel.c!
        class _MergedPanelFeature(Feature):
            name = "merged_panel_demo"
            domain = "photo"
            required_capabilities = ("native_menu",)
            c_sources = (ROOT / "runtime" / "drivers" / "z52_lv_pipe.c",)

            def menu_items(self) -> list[PageSpec]:
                return [
                    PageSpec(
                        id="merged_photo_lut",
                        title=Text("照片 LUT", "Photo LUT"),
                        uses_ui_pool=True,
                        subpages=(
                            SubPageSpec(
                                id="lut_select",
                                title=Text("选择 LUT", "Select LUT"),
                                widget=ListWidget(
                                    options=(Text("关", "OFF"), *(Text(f"S{i:02d}", f"S{i:02d}") for i in range(1, 17))),
                                    get_fn="demo_lut_get",
                                    pick_fn="demo_lut_pick",
                                    on_open_fn="demo_lut_open",
                                    get_option_label_fn="demo_lut_opt",
                                ),
                            ),
                            SubPageSpec(
                                id="lut_mgr",
                                title=Text("管理 LUT", "Manage LUT"),
                                widget=AssetManagerWidget(
                                    desc_sym="demo_lut_mgr_desc",
                                    has_options_page=True,
                                ),
                            ),
                        ),
                        widget=PanelWidget(
                            rows=(
                                PanelRowSpec(id="slot", label=Text("当前", "Current"), kind="subpage", sub_page="lut_select"),
                                PanelRowSpec(
                                    id="strength",
                                    label=Text("强度", "Strength"),
                                    values=(Text("25%", "25%"), Text("50%", "50%"), Text("75%", "75%"), Text("100%", "100%")),
                                    get_fn="demo_str_get",
                                    set_fn="demo_str_set",
                                    kind="stepper",
                                ),
                                PanelRowSpec(id="manage", label=Text("管理", "Manage"), kind="subpage", sub_page="lut_mgr"),
                            ),
                            get_fn="demo_panel_get",
                            short_options=(Text("关", "OFF"),),
                        ),
                        after_stock_row=5,
                        target="photo",
                        category="photo",
                    )
                ]

        plan = plan_build([_MergedPanelFeature()], mode="dynamic", target=Z52_C120_PROFILE)
        m = plan.menus[0]
        self.assertEqual(m.capacity, 64)
        self.assertEqual(m.row_slot_pool, "scroll")
        self.assertEqual(m.row_slot_base, Z52_C120_PROFILE.budgets.text_slot_sub_title - 64)
        # 5-layer path: merged_photo_lut -> lut_mgr -> file_picker -> options -> slots
        self.assertEqual(m.max_depth, 5)
        self.assertEqual(m.deepest_path, ("merged_photo_lut", "lut_mgr", "file_picker", "options", "slots"))
        self.assertEqual(m.reachable_kinds, ("panel", "list", "asset_manager", "file_picker"))
        linked_names = {s.path.name for s in plan.sources if s.status == "linked"}
        for expected_c in ("panel.c", "list.c", "file_picker.c", "asset_mgr.c", "z52_vg.c", "z52_gui_object.c", "z52_ui_draw.c"):
            self.assertIn(expected_c, linked_names)
        self.assertNotIn("z52_ui_bars.c", linked_names)

        # Single 64 KiB ui_pool reserved in patch_ext with valid partition static bounds
        self.assertIsNotNone(plan.ui_pool)
        assert plan.ui_pool is not None
        self.assertTrue(plan.ui_pool.consumed)
        self.assertEqual(plan.ui_pool.size, 65536)
        self.assertEqual(plan.ui_pool.arena, "patch_ext")
        self.assertEqual(plan.ui_pool.va, Z52_C120_PROFILE.budgets.patch_ext_ram_va)
        self.assertIn("ui_pool", plan.ram_slots_dict)
        self.assertLessEqual(plan.ui_pool.page_arena_bound, Z52_C120_PROFILE.budgets.ui_pool_page_arena_size)

        # Choice-only single feature must NOT pull panel/list/file_picker/asset_mgr/VG graphics or ui_pool
        choice_plan = plan_build(["false_color"], mode="dynamic", target=Z52_C120_PROFILE)
        choice_srcs = {s.path.name for s in choice_plan.sources if s.status == "linked"}
        for unwanted in ("panel.c", "list.c", "file_picker.c", "asset_mgr.c", "z52_vg.c", "z52_gui_object.c", "z52_ui_draw.c", "z52_ui_bars.c"):
            self.assertNotIn(unwanted, choice_srcs)
        self.assertIsNotNone(choice_plan.ui_pool)
        assert choice_plan.ui_pool is not None
        self.assertFalse(choice_plan.ui_pool.consumed)
        self.assertNotIn("ui_pool", choice_plan.ram_slots_dict)

    def test_page_tree_validation_missing_cycle_depth_long_panel_custom_cap_and_pool_overflow(self) -> None:
        # 1. Missing subpage ID reports root-to-node path
        class _MissingSubFeature(Feature):
            name = "missing_sub"
            domain = "photo"
            c_sources = (ROOT / "runtime" / "drivers" / "z52_lv_pipe.c",)

            def menu_items(self) -> list[PageSpec]:
                return [
                    PageSpec(
                        id="root_p",
                        title=Text("根页", "Root"),
                        widget=PanelWidget(
                            rows=(PanelRowSpec(id="go", label=Text("进入", "Go"), kind="subpage", sub_page="no_such_page"),),
                            get_fn="m_get",
                            short_options=(Text("关", "OFF"),),
                        ),
                        after_stock_row=2,
                        target="photo",
                    )
                ]

        with self.assertRaisesRegex(ValueError, r"missing subpage 'no_such_page'.*root_p -> row:go -> no_such_page"):
            plan_build([_MissingSubFeature()], mode="dynamic", target=Z52_C120_PROFILE)

        # 2. Cyclic subpage reference rejected with exact cycle path
        class _CycleSubFeature(Feature):
            name = "cycle_sub"
            domain = "photo"
            c_sources = (ROOT / "runtime" / "drivers" / "z52_lv_pipe.c",)

            def menu_items(self) -> list[PageSpec]:
                return [
                    PageSpec(
                        id="root_c",
                        title=Text("设置", "Root"),
                        subpages=(
                            SubPageSpec(
                                id="page_a",
                                title=Text("选项 A", "Page A"),
                                widget=PanelWidget(
                                    rows=(PanelRowSpec(id="to_b", label=Text("选项 B", "To B"), kind="subpage", sub_page="page_b"),),
                                    get_fn="a_get",
                                    short_options=(Text("关", "OFF"),),
                                ),
                            ),
                            SubPageSpec(
                                id="page_b",
                                title=Text("选项 B", "Page B"),
                                widget=PanelWidget(
                                    rows=(PanelRowSpec(id="to_a", label=Text("选项 A", "To A"), kind="subpage", sub_page="page_a"),),
                                    get_fn="b_get",
                                    short_options=(Text("关", "OFF"),),
                                ),
                            ),
                        ),
                        widget=PanelWidget(
                            rows=(PanelRowSpec(id="start", label=Text("选项 A", "Start"), kind="subpage", sub_page="page_a"),),
                            get_fn="r_get",
                            short_options=(Text("关", "OFF"),),
                        ),
                        after_stock_row=2,
                        target="photo",
                    )
                ]

        with self.assertRaisesRegex(ValueError, r"cyclic subpage reference.*root_c -> page_a -> page_b -> page_a"):
            plan_build([_CycleSubFeature()], mode="dynamic", target=Z52_C120_PROFILE)

        # 3. Exceeding ViewStack max depth (8) rejected with exact path
        class _TooDeepFeature(Feature):
            name = "too_deep"
            domain = "photo"
            c_sources = (ROOT / "runtime" / "drivers" / "z52_lv_pipe.c",)

            def menu_items(self) -> list[PageSpec]:
                subs = []
                for lvl in range(1, 9):
                    if lvl < 8:
                        w = PanelWidget(
                            rows=(PanelRowSpec(id=f"r{lvl}", label=Text("选项", "Next"), kind="subpage", sub_page=f"lvl_{lvl + 1}"),),
                            get_fn=f"g_{lvl}",
                            short_options=(Text("关", "OFF"),),
                        )
                    else:
                        w = ChoiceWidget(options=(Text("关", "OFF"),), get_fn="g_leaf", pick_fn="p_leaf")
                    subs.append(SubPageSpec(id=f"lvl_{lvl}", title=Text(f"选项 {lvl}", f"L{lvl}"), widget=w))
                return [
                    PageSpec(
                        id="deep_root",
                        title=Text("设置", "Deep"),
                        subpages=tuple(subs),
                        widget=PanelWidget(
                            rows=(PanelRowSpec(id="r0", label=Text("选项", "Go"), kind="subpage", sub_page="lvl_1"),),
                            get_fn="g_0",
                            short_options=(Text("关", "OFF"),),
                        ),
                        after_stock_row=2,
                        target="photo",
                    )
                ]

        with self.assertRaisesRegex(ValueError, r"exceeds ViewStack max depth 8.*lvl_8"):
            plan_build([_TooDeepFeature()], mode="dynamic", target=Z52_C120_PROFILE)

        # 4. Long Panel (10 rows, no subpage) automatically picks scroll pool (106..169) instead of 9-slot opt pool
        class _LongPanelFeature(Feature):
            name = "long_panel"
            domain = "photo"
            c_sources = (ROOT / "runtime" / "drivers" / "z52_lv_pipe.c",)

            def menu_items(self) -> list[PageSpec]:
                rows = tuple(
                    PanelRowSpec(
                        id=f"row_{i}",
                        label=Text(f"项目 {i}", f"Row {i}"),
                        values=(Text("关", "OFF"), Text("开", "ON")),
                        get_fn=f"lp_get_{i}",
                        set_fn=f"lp_set_{i}",
                        kind="toggle",
                    )
                    for i in range(10)
                )
                return [
                    PageSpec(
                        id="long_panel_page",
                        title=Text("设置", "Long Panel"),
                        widget=PanelWidget(rows=rows, get_fn="lp_get_0", short_options=(Text("关", "OFF"),)),
                        after_stock_row=2,
                        target="photo",
                    )
                ]

        lp_plan = plan_build([_LongPanelFeature()], mode="dynamic", target=Z52_C120_PROFILE)
        self.assertEqual(lp_plan.menus[0].capacity, 10)
        self.assertEqual(lp_plan.menus[0].row_slot_pool, "scroll")
        self.assertEqual(lp_plan.menus[0].row_slot_base, Z52_C120_PROFILE.budgets.text_slot_sub_title - 64)

        # 5. Custom domain > 1 item rejected until c120_custom_menu_expand capability exists
        class _TwoCustomItemsFeature(Feature):
            name = "two_custom"
            domain = "video"
            c_sources = (ROOT / "runtime" / "drivers" / "z52_lv_pipe.c",)

            def menu_items(self) -> list[PageSpec]:
                return [
                    PageSpec(
                        id=f"cust_{i}",
                        title=Text(f"自定义{i}", f"Custom {i}"),
                        widget=ChoiceWidget(options=(Text("关", "OFF"),), get_fn=f"cg_{i}", pick_fn=f"cp_{i}"),
                        after_stock_row=5,
                        target="custom",
                    )
                    for i in range(2)
                ]

        with self.assertRaisesRegex(ValueError, r"c120_custom_menu_expand"):
            plan_build([_TwoCustomItemsFeature()], mode="dynamic", target=Z52_C120_PROFILE)

        # 6. GUI ui_pool partition overflow reports exact path, demand, and shortfall
        class _PoolOverflowFeature(Feature):
            name = "pool_ovf"
            domain = "photo"
            c_sources = (ROOT / "runtime" / "drivers" / "z52_lv_pipe.c",)

            def menu_items(self) -> list[PageSpec]:
                return [
                    PageSpec(
                        id="fp_root",
                        title=Text("文件", "Files"),
                        uses_ui_pool=True,
                        widget=FilePickerWidget(on_pick_fn="fp_pick"),
                        after_stock_row=2,
                        target="photo",
                    )
                ]

        tiny_pool_target = make_mock_target_profile(
            Z52_C120_PROFILE,
            id="sim_tiny_ui_pool",
            budget_overrides={
                "ui_pool_size": 36864,
                "ui_pool_page_arena_size": 4096,
                "ui_pool_obj_block_size": 16384,
                "ui_pool_draw_batch_size": 16384,
            },
        )
        with self.assertRaisesRegex(ValueError, r"ui_pool page_arena partition exceeded at fp_root.*shortfall"):
            plan_build([_PoolOverflowFeature()], mode="dynamic", target=tiny_pool_target)

    def test_static_mode_with_gate_preserves_full_cave_and_zeroes_patch_ext_on_early_reset(self) -> None:
        if not STOCK_MAIN_BI.is_file():
            self.skipTest("stock eg2270_0120i0.bi required")

        class _StaticPatchExtFeature(Feature):
            name = "static_pext_demo"
            domain = "photo"
            requires = ("gate",)
            c_sources = (ROOT / "runtime" / "drivers" / "z52_lv_pipe.c",)
            ram_bytes = 65536
            ram_align = 64
            ram_arena = "patch_ext"

        from features.core.gate.feature import GateFeature

        pb = PatchBuilder(target=Z52_C120_PROFILE)
        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td) / "static_pext"
            rep = pb.build_features(
                [GateFeature(), _StaticPatchExtFeature()],
                out_dir=out_dir,
                name="static_pext",
                dry_run=True,
            )
            self.assertEqual(pb.cave.limit_va, Z52_C120_PROFILE.budgets.static_code_limit_va)
            self.assertEqual(pb.cave.limit_va, 0x40B80000)
            self.assertEqual(rep["ram_slots"]["static_pext_demo"]["arena"], "patch_ext")
            self.assertEqual(rep["ram_slots"]["static_pext_demo"]["va"], Z52_C120_PROFILE.budgets.patch_ext_ram_va)
            disp_src = (out_dir / "gen" / "z52_dispatch.c").read_text(encoding="utf-8")
            self.assertIn("z52_static_early_reset_trampoline", disp_src)
            self.assertIn(f"{Z52_C120_PROFILE.budgets.patch_ext_ram_va:#x}ULL", disp_src)
            self.assertIn("z52_gate_early_reset_trampoline(warm_resume);", disp_src)

    def test_patch_ext_cave_secondary_window_sd_staging_guard_and_unwired_menu_gen_fail_fast(self) -> None:
        from z52patch.builder import RamAllocator
        from z52patch.image import Image
        from z52patch.wl_patch import WL_HEADER_STRUCT, emit_wl_entry_source, pack_wl_patch, validate_wl_patch

        b = Z52_C120_PROFILE.budgets
        self.assertEqual(b.patch_ext_ram_size, 3584 * 1024)
        self.assertEqual(b.patch_ext_feature_ram_bytes, 1536 * 1024)
        self.assertEqual((b.patch_ext_ram_va, b.patch_ext_ram_limit_va), (0x0A16C80000, 0x0A16E00000))
        self.assertEqual((b.sd_staging_ram_va, b.sd_staging_ram_size), (0x0A16E00000, 2048 * 1024))
        self.assertEqual(b.patch_ext_ram_code_va, 0x41280000)
        self.assertEqual(b.effective_wl_code_max, 2_621_440)
        self.assertEqual(b.static_code_limit_va, 0x40B80000)

        # Full debug & release plans keep primary identical (nraw_opengate -> patch_ext, debug -> ext)
        from features import PRESETS, resolve_features

        rel_plan = plan_build(resolve_features(list(PRESETS["full"])), mode="dynamic", profile="release")
        dbg_plan = plan_build(
            resolve_features([*PRESETS["full"], "ptp_debug", "observer"]), mode="dynamic", profile="debug"
        )
        self.assertEqual(rel_plan.ram_slots_dict["nraw_opengate"]["arena"], "patch_ext")
        self.assertEqual(dbg_plan.ram_slots_dict["nraw_opengate"]["arena"], "patch_ext")
        self.assertEqual(dbg_plan.ram_slots_dict["ptp_debug"]["arena"], "ext")
        self.assertEqual(dbg_plan.ram_slots_dict["observer"]["arena"], "ext")
        self.assertEqual(rel_plan.ram_primary_used_bytes, dbg_plan.ram_primary_used_bytes)
        self.assertLess(dbg_plan.ram_primary_used_bytes, 24 * 1024)

        # Mock target carving patch_ext inside cave_primary still tightens effective code limits
        carved_mock = make_mock_target_profile(
            Z52_C120_PROFILE,
            id="mock_carved_pext",
            budget_overrides={
                "patch_ext_ram_code_va": 0x40A80000,
                "patch_ext_ram_va": 0x0A16480000,
                "patch_ext_ram_size": 1024 * 1024,
                "patch_ext_ram_limit_va": 0x0A16500000,
                "sd_staging_ram_va": 0x0A16500000,
                "sd_staging_ram_size": 512 * 1024,
            },
        )
        self.assertEqual(carved_mock.budgets.effective_wl_code_max, 0x180000)
        self.assertEqual(carved_mock.budgets.static_code_limit_va, 0x40A80000)

        # Overlapping patch_ext with fixed regions must fail fast
        with self.assertRaisesRegex(ValueError, "overlaps"):
            make_mock_target_profile(
                Z52_C120_PROFILE,
                id="mock_overlap_pext",
                budget_overrides={
                    "patch_ext_ram_va": 0x0A16590000,
                    "patch_ext_ram_size": 0x20000,
                    "patch_ext_ram_limit_va": 0x0A165A0000,
                },
            )

        # Exact 2,621,440 B (64 B header + 2,621,376 B code) accepted; +4 B aligned rejected
        max_code_fit = b.effective_wl_code_max - WL_HEADER_STRUCT.size
        exact_blob = pack_wl_patch(
            b"\xc0\x03\x5f\xd6" * (max_code_fit // 4),
            entry_va=b.wl_load_va,
            loader_id=0x12345678,
            code_max=b.effective_wl_code_max,
        )
        self.assertEqual(len(exact_blob), 2_621_440)
        hdr_ok = validate_wl_patch(
            exact_blob,
            expected_loader_id=0x12345678,
            max_code_size=b.effective_wl_code_max,
            max_file_size=b.effective_wl_code_max,
        )
        self.assertEqual(hdr_ok.code_size, max_code_fit)
        with self.assertRaisesRegex(ValueError, "exceeds"):
            pack_wl_patch(
                b"\xc0\x03\x5f\xd6" * ((max_code_fit // 4) + 1),
                entry_va=b.wl_load_va,
                loader_id=0x12345678,
                code_max=b.effective_wl_code_max,
            )

        # Spillover into cave_secondary patch_ext and strict rejection before 2048 KiB staging window (0x0A16E00000)
        ra = RamAllocator.from_target(Z52_C120_PROFILE, allow_ext=True, allow_patch_ext=True)
        ra.reserve("fill_pri", b.primary_feature_ram_bytes - 1024)
        ra.reserve("fill_ext", 110 * 1024)
        self.assertEqual(ra.reserve("big_buf", 1500 * 1024), 0x0A16C80000)
        with self.assertRaisesRegex(ValueError, "Patch-Extended .* RAM exhausted"):
            ra.reserve("encroach_sd", 36 * 1024 + 64)

        # Dynamic wl_patch_init zeroes cave_secondary patch_ext before hook registration and init_fns
        src_z, _ = emit_wl_entry_source(
            tick_fns=(),
            hook_regs=[(53, 0, "fn_a")],
            init_fns=("fn_init",),
            zero_ram_ranges=[(0x0A16C80000, 0x10000)],
        )
        self.assertLess(src_z.index("0xa16c80000ULL"), src_z.index("register_hook"))
        self.assertLess(src_z.index("dsb ish"), src_z.index("fn_init()"))

        # C3 declarative widgets (FilePicker, InfoViewer, recursive SubPageSpec, all 7 PanelRowSpec kinds)
        # MUST generate valid Pure-RO C bindings and compile cleanly for AArch64!
        if STOCK_MAIN_BI.is_file():
            import shutil
            from tests.helpers import assert_aarch64_pure_ro

            img = Image(STOCK_MAIN_BI.read_bytes()[:-2])
            decl_page = PageSpec(
                id="c3_full_demo",
                title=Text("设置", "Panel"),
                uses_ui_pool=True,
                subpages=(
                    SubPageSpec(
                        id="sub_toggle",
                        title=Text("开关", "Toggle"),
                        widget=ToggleWidget((Text("关", "OFF"), Text("开", "ON")), "demo_tog_get", "demo_tog_pick"),
                    ),
                    SubPageSpec(
                        id="sub_files",
                        title=Text("文件", "Files"),
                        widget=FilePickerWidget(
                            root_dir="IMPORT\\TEST",
                            extensions=(".txt",),
                            on_pick_fn="demo_fp_pick",
                            fixed_first_item=Text("内置默认", "Stock"),
                        ),
                    ),
                    SubPageSpec(
                        id="sub_info",
                        title=Text("说明", "Guide"),
                        widget=InfoViewerWidget(
                            body_zh="这是功能说明信息",
                            body_en="Help text body",
                        ),
                    ),
                ),
                widget=PanelWidget(
                    rows=(
                        PanelRowSpec(id="r_step", label=Text("强度", "Strength"), values=(Text("低", "Low"), Text("高", "High")), get_fn="demo_g0", set_fn="demo_s0", kind="stepper"),
                        PanelRowSpec(id="r_rad", label=Text("类型", "Type"), values=(Text("关", "OFF"), Text("白", "White")), get_fn="demo_g1", set_fn="demo_s1", kind="radio"),
                        PanelRowSpec(id="r_tog", label=Text("音频", "Audio"), get_fn="demo_g2", set_fn="demo_s2", kind="toggle"),
                        PanelRowSpec(id="r_num", label=Text("微调", "Fine"), kind="number", get_fn="demo_g3", set_fn="demo_s3", min_val=-10, max_val=10, step=2, unit=Text("dB", "dB"), previewable=True, preview_fn="demo_prev3", cancel_fn="demo_cancel3"),
                        PanelRowSpec(id="r_act", label=Text("执行", "Run"), kind="action", action_fn="demo_act4", is_busy_fn="demo_busy4", confirm_prompt=Text("确认执行?", "Run now?")),
                        PanelRowSpec(id="r_info", label=Text("版本", "Version"), kind="info", value_label_fn="demo_val5"),
                        PanelRowSpec(id="r_sub1", label=Text("子页", "Sub"), kind="subpage", sub_page="sub_toggle"),
                        PanelRowSpec(id="r_sub2", label=Text("文件", "Files"), kind="subpage", sub_page="sub_files"),
                        PanelRowSpec(id="r_sub3", label=Text("说明", "Guide"), kind="subpage", sub_page="sub_info"),
                    ),
                    get_fn="demo_g0",
                    short_options=(Text("关", "OFF"),),
                ),
                target="photo",
                after_stock_row=2,
            )
            with tempfile.TemporaryDirectory() as td:
                td_p = Path(td)
                out_h = td_p / "z52_menu_gen.h"
                generate_menu_tables_header(img, [decl_page], out_h, target=Z52_C120_PROFILE)
                gen_txt = out_h.read_text(encoding="utf-8")
                self.assertIn("#define Z52_UI_MENU_USES_POOL", gen_txt)
                self.assertIn("z52_bind_item_0_r6", gen_txt)
                self.assertIn("z52_bind_item_0_r7", gen_txt)
                self.assertIn("z52_bind_item_0_r8", gen_txt)
                self.assertIn("Z52_PANEL_ROW_NUMBER", gen_txt)
                self.assertIn("Z52_PANEL_ROW_ACTION", gen_txt)
                self.assertIn("Z52_PANEL_ROW_INFO", gen_txt)
                self.assertIn("z52_menu_panel_menu_custom", gen_txt)
                self.assertIn("z52_menu_sub_photo_exit", gen_txt)
                if shutil.which("clang"):
                    assert_aarch64_pure_ro(
                        self,
                        [
                            ROOT / "runtime" / "ui" / "z52_ui_memory.c",
                            ROOT / "runtime" / "ui" / "z52_view_stack.c",
                            ROOT / "runtime" / "ui" / "z52_widgets.c",
                            ROOT / "runtime" / "ui" / "widgets" / "panel.c",
                            ROOT / "runtime" / "ui" / "widgets" / "file_picker.c",
                            ROOT / "runtime" / "ui" / "widgets" / "info_viewer.c",
                            ROOT / "runtime" / "ui" / "z52_menu_kit.c",
                        ],
                        include_dirs=[
                            ROOT / "firmware" / "z52_c120",
                            ROOT / "runtime" / "core",
                            ROOT / "runtime" / "services",
                            ROOT / "runtime" / "drivers",
                            ROOT / "runtime" / "ui",
                            td_p,
                        ],
                        ram_slots={"gate": (0x0A165F0100, 0x640), "ui_pool": (0x0A16C80000, 65536)},
                    )

        # Verify layout.toml SSOT generates z52_memory_map_gen.h macros matching TargetBudgets
        from z52patch.builder import write_memory_map_header

        with tempfile.TemporaryDirectory() as td:
            mm_txt = write_memory_map_header(Z52_C120_PROFILE, Path(td) / "z52_memory_map_gen.h").read_text(encoding="utf-8")
            self.assertIn(f"#define Z52_MM_PATCH_EXT_RAM_VA       {b.patch_ext_ram_va:#x}ULL", mm_txt)
            self.assertIn(f"#define Z52_MM_PATCH_EXT_RAM_SIZE     {b.patch_ext_ram_size:#x}u", mm_txt)
            self.assertIn(f"#define Z52_MM_WL_EFFECTIVE_CODE_MAX  {b.effective_wl_code_max:#x}u", mm_txt)


if __name__ == "__main__":
    unittest.main()
