"""Contract, ROM-binary, and Pure-RO tests for features/video/h265_opengate."""
from __future__ import annotations

import shutil
import struct
import tempfile
import unittest
from pathlib import Path

from features import PRESETS
from features.video.h265_opengate.feature import H265OpengateFeature
from tests.helpers import assert_aarch64_pure_ro
from z52patch.builder import RUNTIME_INCLUDE_DIRS
from z52patch.hooks import generate_hooks_source
from z52patch.image import ROOT, va_to_offset
from z52patch.plan import plan_build
from z52patch.settings_gen import generate_settings_header
from z52patch.slots import (
    LOADER_SLOT_BY_VA,
    assert_resident_symbols_clean,
    compute_before_only_mask,
    compute_slot_valid_mask,
    generate_loader_slots_header,
    generate_loader_tramps_source,
    slots_for_profile,
)
from z52patch.target import load_target

FW_DIR = ROOT / "firmware" / "z52_c120"
FEAT_DIR = ROOT / "features" / "video" / "h265_opengate"
STOCK_MAIN_BI = ROOT / "local" / "unpacked_z52" / "eg2270_0120i0.bi"

C_SOURCES = (
    FEAT_DIR / "h265_opengate.c",
    FEAT_DIR / "h265_hooks.c",
)


class TestH265OpengateFeature(unittest.TestCase):
    def test_metadata_settings_and_loader_slot_coverage(self) -> None:
        feat = H265OpengateFeature()
        self.assertEqual(feat.name, "h265_opengate")
        self.assertEqual(feat.domain, "video")
        self.assertFalse(feat.debug_only)
        self.assertEqual(feat.requires, ("gate",))
        self.assertEqual(feat.ram_bytes, 512)

        settings = feat.settings()
        self.assertEqual(len(settings), 1)
        self.assertEqual(settings[0].key, "h265_opengate.mode")
        self.assertEqual(settings[0].key_id, 0x0901)

        snor_slot = load_target().snor_key_layout["h265_opengate.mode"]
        self.assertEqual(
            (snor_slot["word"], snor_slot["shift"], snor_slot["mask"]),
            (2, 2, 0x1),
        )

        items = feat.menu_items()
        self.assertEqual(len(items), 1)
        self.assertEqual(items[0].id, "h265_opengate")
        self.assertEqual(items[0].target, "video")

        specs = feat.hooks()
        self.assertEqual(len(specs), 105)
        self.assertEqual(len({s.target_va for s in specs}), 58)

        release_slots = {s.id for s in slots_for_profile("release")}
        for s in specs:
            self.assertIn(s.stage, ("before", "after"))
            self.assertIn(s.kind, ("bl", "b_call", "b_tail_regs", "b_cond_skip"))
            self.assertEqual(s.target_va & 3, 0)
            self.assertIn(s.target_va, LOADER_SLOT_BY_VA, f"Missing loader slot for {s.target_va:#x}")
            slot, site = LOADER_SLOT_BY_VA[s.target_va]
            self.assertIn(slot.id, release_slots)
            self.assertEqual(site.orig_callee, s.orig_callee)
            self.assertEqual(site.kind, s.kind)
            self.assertEqual(site.link, s.link)
            if s.kind == "b_cond_skip":
                self.assertEqual(s.stage, "before")

    def test_release_loader_slot_graduation_and_preset_inclusion(self) -> None:
        release_slots = tuple(slots_for_profile("release"))
        debug_slots = tuple(slots_for_profile("debug"))

        release_ids = {slot.id for slot in release_slots}
        debug_ids = {slot.id for slot in debug_slots}

        self.assertEqual(len(release_ids), 80)
        self.assertEqual(sum(len(slot.sites) for slot in release_slots), 167)
        self.assertEqual(compute_slot_valid_mask(release_slots).bit_count(), 80)

        for sid in range(70, 78):
            with self.subTest(slot=sid):
                self.assertIn(sid, release_ids)
                self.assertIn(sid, debug_ids)

        self.assertNotEqual(compute_before_only_mask(release_slots) & (1 << 74), 0)
        self.assertNotEqual(compute_before_only_mask(debug_slots) & (1 << 74), 0)

        for mode in ("static", "dynamic"):
            with self.subTest(release_mode=mode):
                plan = plan_build(["gate", "h265_opengate"], mode=mode, profile="release")
                self.assertTrue(any(h.fn.startswith("z52_hv_") for h in plan.hook_specs))
                self.assertIn("h265_opengate.mode", {s.spec.key for s in plan.settings})

        self.assertNotIn("h265_opengate", PRESETS["default"])
        self.assertIn("h265_opengate", PRESETS["full"])
        for mode in ("static", "dynamic"):
            with self.subTest(preset="full", mode=mode):
                plan = plan_build(list(PRESETS["full"]), mode=mode, profile="release")
                self.assertTrue(any(h.fn.startswith("z52_hv_") for h in plan.hook_specs))
                self.assertIn("h265_opengate.mode", {s.spec.key for s in plan.settings})

    def test_lv_apply_ordering_with_nraw_opengate(self) -> None:
        plan = plan_build(
            ["gate", "nraw_opengate", "h265_opengate"],
            mode="dynamic",
            profile="debug",
        )
        names = (
            "z52_hv_apply_release",
            "z52_og_apply_before",
            "z52_hv_apply_acquire",
        )
        lv_apply_hooks = sorted(
            (h for h in plan.hook_specs if h.fn in names),
            key=lambda h: h.priority,
        )
        self.assertEqual([h.fn for h in lv_apply_hooks], list(names))
        self.assertEqual([h.priority for h in lv_apply_hooks], [40, 50, 60])

    def test_w5_dec_cb_arbitrator_plan_and_resident_isolation(self) -> None:
        plan_both = plan_build(
            ["gate", "live_photo", "h265_opengate"],
            mode="dynamic",
            profile="debug",
        )
        ram_owners = {slot.owner: slot for slot in plan_both.ram_layout}
        self.assertIn("w5_dec_cb", ram_owners)
        self.assertEqual(ram_owners["w5_dec_cb"].size, 64)
        linked_names = {s.path.name for s in plan_both.sources if s.status == "linked"}
        self.assertIn("z52_w5_dec_cb.c", linked_names)

        plan_none = plan_build(["gate", "log"], mode="dynamic", profile="release")
        self.assertNotIn("w5_dec_cb", {slot.owner for slot in plan_none.ram_layout})
        self.assertNotIn(
            "z52_w5_dec_cb.c",
            {s.path.name for s in plan_none.sources if s.status == "linked"},
        )

        with self.assertRaisesRegex(ValueError, "z52_w5_dec_cb_"):
            assert_resident_symbols_clean({"z52_w5_dec_cb_set": 0x408D4100})

    @unittest.skipUnless(STOCK_MAIN_BI.exists(), "unpacked stock eg2270_0120i0.bi not present")
    def test_stock_binary_branch_sites_and_data_tables(self) -> None:
        fw = STOCK_MAIN_BI.read_bytes()
        feat = H265OpengateFeature()

        # 1. Every hook site must match the exact stock AArch64 instruction encoding.
        for spec in feat.hooks():
            actual = struct.unpack_from("<I", fw, va_to_offset(spec.target_va))[0]
            if spec.kind == "b_cond_skip":
                self.assertEqual(actual, spec.orig_insn)
                continue
            imm = ((spec.orig_callee - spec.target_va) >> 2) & 0x3FFFFFF
            opcode = 0x94000000 if spec.link else 0x14000000
            expected = opcode | imm
            self.assertEqual(
                actual,
                expected,
                f"{'BL' if spec.link else 'B'} mismatch at {spec.target_va:#x} -> {spec.orig_callee:#x} "
                f"(actual={actual:#010x}, expected={expected:#010x})",
            )

        # 2. Pool 0x49 (42 x 0x00FC0000) & Pool 0x50 (5 x 0x009F3400) Mode-2 descriptors.
        self.assertEqual(
            struct.unpack_from("<4I", fw, va_to_offset(0x0A02B47578)),
            (0x200, 0x29580000, 0x00FC0000, 42),
        )
        self.assertEqual(
            struct.unpack_from("<4I", fw, va_to_offset(0x0A02B476B8)),
            (0x200, 0x031C0400, 0x009F3400, 5),
        )

        # 3. NCTG Tag 0x101 getter pointer in .data.
        self.assertEqual(
            struct.unpack_from("<Q", fw, va_to_offset(0x0A02987EF0))[0],
            0x406DB824,
        )

        # 4. H.265 UHD rate-row table entries (8-bit & 10-bit UHD 60p/30p) match {w=3840, h=2160, pad=0}.
        for idx in (0x17, 0x19, 0x31):
            row = fw[va_to_offset(0x428D03C8 + idx * 0x24):va_to_offset(0x428D03C8 + (idx + 1) * 0x24)]
            w, h, pad = struct.unpack_from("<3H", row, 6)
            self.assertEqual((w, h, pad), (3840, 2160, 0))

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_aarch64_pure_ro_and_hook_bindings(self) -> None:
        feat = H265OpengateFeature()
        plan = plan_build(
            ["gate", "h265_opengate"],
            mode="dynamic",
            profile="debug",
        )

        with tempfile.TemporaryDirectory() as td:
            gen_dir = Path(td)
            debug_slots = slots_for_profile("debug")
            generate_settings_header(plan.settings, gen_dir / "z52_settings_gen.h")
            generate_loader_slots_header(gen_dir / "z52_loader_slots_gen.h", slots=debug_slots)
            tramps_c = generate_loader_tramps_source(gen_dir / "z52_loader_tramps_gen.c", slots=debug_slots)
            hooks_c = gen_dir / "z52_hooks.c"
            records = generate_hooks_source(feat.hooks(), hooks_c)
            self.assertEqual(len(records), 58)

            assert_aarch64_pure_ro(
                self,
                [
                    *C_SOURCES,
                    ROOT / "runtime" / "drivers" / "z52_w5_dec_cb.c",
                    ROOT / "runtime" / "drivers" / "z52_mp_disp.c",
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
                    "h265_opengate": (0x0A165F9000, 512),
                    "w5_dec_cb": (0x0A165F9400, 64),
                    "mp_disp": (0x0A165F9440, 128),
                },
                require_text=True,
            )


if __name__ == "__main__":
    unittest.main()
