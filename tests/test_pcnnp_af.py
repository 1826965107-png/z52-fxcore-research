"""Contract, ROM-binary, pure-validator, and Pure-RO tests for features/photo/pcnnp_af."""

from __future__ import annotations

import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import MagicMock, patch

from features.photo.pcnnp_af.feature import PcnnpAfFeature
from tests.helpers import (
    assert_aarch64_pure_ro,
    compile_and_run_host_c,
    get_cached_loader_dir,
)
from tools import z52_ctl
from z52patch.builder import RUNTIME_INCLUDE_DIRS
from z52patch.ui_schema import FilePickerWidget, PanelWidget, SubPageSpec, Text
from z52patch.image import Image, ROOT
from z52patch.plan import plan_build
from z52patch.settings_gen import generate_settings_header
from z52patch.slots import (
    LOADER_SLOT_BY_VA,
    assert_resident_symbols_clean,
    slots_for_profile,
)
from z52patch.target import load_target

FW_DIR = ROOT / "firmware" / "z52_c120"
FEAT_DIR = ROOT / "features" / "photo" / "pcnnp_af"
STOCK_MAIN_BI = ROOT / "local" / "unpacked_z52" / "eg2270_0120i0.bi"


class TestPcnnpAfFeature(unittest.TestCase):
    def test_metadata_settings_and_hooks(self) -> None:
        feat = PcnnpAfFeature()

        self.assertEqual(feat.name, "pcnnp_af")
        self.assertEqual(feat.domain, "photo")
        self.assertFalse(feat.debug_only)
        self.assertEqual(feat.ram_bytes, 10496)
        self.assertEqual(feat.ram_align, 64)
        self.assertEqual(feat.staging_owners, ("PCNNP",))
        self.assertEqual(feat.supported_targets, ("z52_c120",))
        self.assertEqual(feat.requires, ("gate",))

        # Zero SNOR bit consumption: pcnnp_af.mode retired (0x0A01) and migrated to SD dual-copy PCNNP0/1.BIN
        self.assertEqual(feat.settings(), ())
        tp = load_target()
        self.assertNotIn("pcnnp_af.mode", tp.snor_key_layout)
        self.assertIn(0x0A01, tp.settings_retired_key_ids)

        items = feat.menu_items()
        self.assertEqual(len(items), 1)
        self.assertEqual(items[0].target, "photo")
        self.assertEqual(items[0].title, Text("AI识别增强", "AI Subject AF"))
        widget = items[0].widget
        self.assertIsInstance(widget, PanelWidget)
        self.assertEqual(len(widget.rows), 5)
        sens_row, auto_load_row, model_row, all_slots_row, restore_all = widget.rows
        self.assertEqual(sens_row.id, "sensitivity")
        self.assertEqual(sens_row.kind, "stepper")
        self.assertEqual(
            tuple(sens_row.values),
            (
                Text("低(减少误识别)", "Low (Strict)"),
                Text("中(标准默认)", "Mid (Stock)"),
                Text("高(弱光/小目标)", "High (LowLight)"),
            ),
        )
        self.assertEqual(auto_load_row.id, "auto_load")
        self.assertEqual(auto_load_row.label, Text("启用自定义模型", "Custom Models"))
        self.assertEqual(auto_load_row.kind, "toggle")
        self.assertEqual(auto_load_row.get_fn, "z52_pcnnp_auto_load_get")
        self.assertEqual(auto_load_row.set_fn, "z52_pcnnp_auto_load_set")
        self.assertEqual(model_row.id, "model")
        self.assertEqual(model_row.kind, "subpage")
        self.assertEqual(model_row.sub_page, "pcnnp_af_model")
        self.assertIsNone(model_row.sub_page_sym)
        self.assertEqual(model_row.value_label_fn, "z52_pcnnp_model_row_value")
        self.assertEqual(all_slots_row.id, "all_slots")
        self.assertEqual(all_slots_row.kind, "subpage")
        self.assertEqual(all_slots_row.sub_page, "pcnnp_af_slots")
        self.assertEqual(all_slots_row.value_label_fn, "z52_pcnnp_slots_summary")
        self.assertEqual(restore_all.id, "restore_all")
        self.assertEqual(restore_all.kind, "action")
        self.assertEqual(restore_all.visible_if_fn, "z52_pcnnp_has_live")
        self.assertEqual(restore_all.action_fn, "z52_pcnnp_restore_all_action")
        self.assertEqual(len(widget.short_options), 4)
        self.assertEqual(widget.get_short_label_fn, "z52_pcnnp_short_label")

        self.assertEqual(len(items[0].subpages), 3)
        sp, sp_slots, sp_err = items[0].subpages
        self.assertIsInstance(sp, SubPageSpec)
        self.assertEqual(sp.id, "pcnnp_af_model")
        self.assertEqual(sp.title, Text("加载SD模型", "Load SD Model"))
        self.assertTrue(sp.uses_ui_pool)
        self.assertIsInstance(sp.widget, FilePickerWidget)
        self.assertEqual(sp.widget.root_dir, "IMPORT\\PCNNP")
        self.assertEqual(sp.widget.extensions, (".pcn", ".bin"))
        self.assertIsNone(sp.widget.fixed_first_item)
        self.assertEqual(sp.widget.on_pick_fn, "z52_pcnnp_model_on_pick")
        self.assertEqual(sp.widget.next_page, "pcnnp_af_err")

        self.assertIsInstance(sp_slots, SubPageSpec)
        self.assertEqual(sp_slots.id, "pcnnp_af_slots")
        self.assertEqual(sp_slots.title, Text("模型槽位", "Model Slots"))
        self.assertTrue(sp_slots.uses_ui_pool)
        self.assertIsInstance(sp_slots.widget, PanelWidget)
        self.assertEqual(len(sp_slots.widget.rows), 10)
        self.assertEqual(sp_slots.widget.rows[9].label, Text("S09:飞机(754)", "S09 Plane (754)"))
        self.assertEqual(sp_slots.widget.rows[9].is_disabled_fn, "z52_pcnnp_slot_is_stock_9")

        self.assertIsInstance(sp_err, SubPageSpec)
        self.assertEqual(sp_err.id, "pcnnp_af_err")
        self.assertEqual(sp_err.widget_kind, "info_viewer")
        self.assertEqual(sp_err.widget.get_text_fn, "z52_pcnnp_error_detail")

        specs = feat.hooks()
        self.assertEqual(len(specs), 39)
        self.assertEqual(len({s.target_va for s in specs}), 35)
        rel_ids = {s.id for s in slots_for_profile("release")}
        for s in specs:
            self.assertIn(s.stage, ("before", "after"))
            self.assertIn(s.kind, ("bl", "b_call"))
            self.assertEqual(s.target_va & 3, 0)
            self.assertIn(s.target_va, LOADER_SLOT_BY_VA)
            slot, site = LOADER_SLOT_BY_VA[s.target_va]
            self.assertIn(slot.id, rel_ids)
            self.assertEqual(site.orig_callee, s.orig_callee)

    def test_release_loader_graduation_and_on_demand_linking(self) -> None:
        rel_slots = slots_for_profile("release")
        dbg_slots = slots_for_profile("debug")

        self.assertEqual(len(rel_slots), 80)
        self.assertEqual(sum(len(s.sites) for s in rel_slots), 167)

        rel_ids = {s.id for s in rel_slots}
        dbg_ids = {s.id for s in dbg_slots}
        for sid in range(78, 88):
            self.assertIn(sid, rel_ids)
            self.assertIn(sid, dbg_ids)

        # On-demand read-only FilePicker linking in both release and debug: links z52_file_browse.c
        # + file_picker.c + file_browse RAM slot ONLY, NEVER z52_asset_svc.c / asset_mgr.c / z52_card_cfg.c.
        for prof in ("release", "debug"):
            for mode in ("dynamic", "static"):
                plan = plan_build(["gate", "pcnnp_af"], mode=mode, profile=prof)
                linked = {p.name for p in plan.linked_sources}
                self.assertIn("z52_file_browse.c", linked)
                self.assertIn("file_picker.c", linked)
                self.assertIn("file_browse", plan.ram_slots_dict)
                self.assertNotIn("z52_asset_svc.c", linked)
                self.assertNotIn("asset_mgr.c", linked)
                self.assertNotIn("z52_card_cfg.c", linked)
                self.assertNotIn("asset_svc", plan.ram_slots_dict)
                self.assertNotIn("card_cfg", plan.ram_slots_dict)
                self.assertEqual(len(plan.menus), 1)
                self.assertEqual(plan.menus[0].max_depth, 3)
                self.assertIn("file_picker", plan.menus[0].reachable_kinds)
                self.assertNotIn("asset_manager", plan.menus[0].reachable_kinds)

    def test_stock_rom_hooks_descriptors_and_xm6_tables(self) -> None:
        if not STOCK_MAIN_BI.exists():
            self.skipTest("local C1.20 image unavailable")

        im = Image(STOCK_MAIN_BI.read_bytes()[:-2])
        feat = PcnnpAfFeature()

        # 1. Verify all 35 physical hook sites encode exact AArch64 BL or B to orig_callee
        checked_sites: set[int] = set()
        for spec in feat.hooks():
            if spec.target_va in checked_sites:
                continue
            checked_sites.add(spec.target_va)
            insn = im.u32(spec.target_va)
            exp_op = 0x05 if spec.kind == "b_call" else 0x25
            self.assertEqual(insn >> 26, exp_op, f"Expected {spec.kind} at {spec.target_va:#x}")
            imm26 = insn & 0x03FFFFFF
            if imm26 & 0x02000000:
                imm26 -= 0x04000000
            self.assertEqual(
                spec.target_va + (imm26 << 2),
                spec.orig_callee,
                f"Branch target mismatch at {spec.target_va:#x}",
            )

        # 2. Verify all 10 stock PCNNP ROM descriptors, header bounds, and zero tail padding
        header = (FW_DIR / "z52_pcnnp_addrs.h").read_text(encoding="utf-8")
        pairs = re.findall(r"\{(0x[\da-fA-F]+)u, (0x[\da-fA-F]+)u\}", header)
        self.assertEqual(len(pairs), 10)
        for i, (lo, hi) in enumerate(pairs):
            entry = 0x0A02813840 + 24 * i
            start, end = im.u64(entry), im.u64(entry + 8)
            self.assertEqual((start, end), (int(lo, 16), int(hi, 16)))
            self.assertIn(im.u32(entry + 16), (0, end - start))
            hdr_end = im.u32(start + 0x18)
            payload = im.u32(start + 0x20)
            total = im.u32(start + 0x28)
            self.assertLessEqual(hdr_end, 256)
            self.assertLessEqual(total, end - start)
            self.assertEqual((hdr_end + payload + 15) & ~15, total)
            if total > hdr_end + payload:
                self.assertEqual(
                    im.read(start + hdr_end + payload, total - (hdr_end + payload)),
                    bytes(total - (hdr_end + payload)),
                )

        # 3. Verify CEVA-XM6 AI ELF (0x417998E0) stock Animal (52B) & Vehicle (44B) tables
        elf_va = 0x417998E0
        self.assertEqual(im.read(elf_va, 4), b"\x7fELF")
        e_phoff, = struct.unpack_from("<I", im.read(elf_va + 28, 4), 0)
        e_phentsize, e_phnum = struct.unpack_from("<HH", im.read(elf_va + 42, 4), 0)

        def read_xm6_va(target_va: int, length: int) -> bytes:
            for idx in range(e_phnum):
                ph = im.read(elf_va + e_phoff + idx * e_phentsize, e_phentsize)
                p_type, p_off, p_va, _, p_filesz = struct.unpack_from("<IIIII", ph, 0)
                if p_type == 1 and p_va <= target_va and target_va + length <= p_va + p_filesz:
                    return im.read(elf_va + p_off + (target_va - p_va), length)
            self.fail(f"XM6 VA {target_va:#x} not found in AI ELF")

        expected_animal = (
            struct.pack("<10h", 941, 941, 801, 801, 801, 801, 941, 941, 801, 801)
            + struct.pack("<10h", *([300] * 10))
            + struct.pack("<3I", 0x3E99999A, 0x3F000000, 0x3F4CCCCD)
        )
        expected_vehicle = (
            struct.pack("<8h", *([981] * 8))
            + struct.pack("<8h", *([300] * 8))
            + struct.pack("<3I", 0x3E99999A, 0x3F000000, 0x3F4CCCCD)
        )
        self.assertEqual(read_xm6_va(0x421F17A8, 52), expected_animal)
        self.assertEqual(read_xm6_va(0x421FD388, 44), expected_vehicle)

        # 4. Verify ELF2_AI .data.external & .data.external.clone section addresses/sizes
        e_shoff, = struct.unpack_from("<I", im.read(elf_va + 32, 4), 0)
        e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", im.read(elf_va + 46, 6), 0)
        shstr_hdr = im.read(elf_va + e_shoff + e_shstrndx * e_shentsize, e_shentsize)
        shstr_off, shstr_sz = struct.unpack_from("<II", shstr_hdr, 16)
        shstr = im.read(elf_va + shstr_off, shstr_sz)
        sec_map: dict[str, tuple[int, int, int]] = {}
        for idx in range(e_shnum):
            sh = im.read(elf_va + e_shoff + idx * e_shentsize, e_shentsize)
            sh_name, sh_type, _, sh_addr, _, sh_size = struct.unpack_from("<IIIIII", sh, 0)
            nm = shstr[sh_name:shstr.find(b"\x00", sh_name)].decode("ascii", "replace")
            sec_map[nm] = (sh_type, sh_addr, sh_size)
        self.assertEqual(sec_map[".data.external"], (1, 0x421F0000, 0x4F9B8))
        self.assertEqual(sec_map[".data.external.clone"], (8, 0x42243A80, 0x4F9B8))

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_aarch64_pure_ro_civac_and_stack_frames(self) -> None:
        feat = PcnnpAfFeature()
        plan = plan_build(["gate", "pcnnp_af"], mode="dynamic", profile="debug")

        with tempfile.TemporaryDirectory() as td:
            gen_dir = Path(td)
            generate_settings_header(plan.settings, gen_dir / "z52_settings_gen.h")
            check_srcs = (
                *feat.c_sources,
                ROOT / "runtime" / "services" / "z52_file_browse.c",
                ROOT / "runtime" / "ui" / "widgets" / "file_picker.c",
            )
            undef_by_src = assert_aarch64_pure_ro(
                self,
                check_srcs,
                include_dirs=[FW_DIR, FEAT_DIR, gen_dir, *RUNTIME_INCLUDE_DIRS],
                ram_slots={r.owner: (r.va, r.size) for r in plan.ram_layout},
                staging_owners=plan.staging_owners,
                require_text=True,
            )
            self.assertNotIn("z52_fs_dcache_inv", undef_by_src["pcnnp_af.c"])
            self.assertNotIn("fw_dcache_inv", undef_by_src["pcnnp_af.c"])
            self.assertNotIn("z52_fs_list_dir", undef_by_src["pcnnp_af.c"])
            self.assertNotIn("fw_pcnnp_dma", undef_by_src["pcnnp_af.c"])
            self.assertNotIn("fw_pcnnp_dma", undef_by_src["pcnnp_ipu_gate.c"])
            self.assertNotIn("fw_fs_write", undef_by_src["pcnnp_af.c"])
            self.assertIn("z52_crc32_update", undef_by_src["pcnnp_af.c"])
            self.assertIn("z52_crc32", undef_by_src["pcnnp_validate.c"])

        for src in (
            FEAT_DIR / "pcnnp_af.c",
            FEAT_DIR / "pcnnp_af.h",
            FEAT_DIR / "pcnnp_cfg.c",
            FEAT_DIR / "pcnnp_cfg.h",
            FEAT_DIR / "pcnnp_ipu_gate.c",
            FEAT_DIR / "pcnnp_menu.c",
            FEAT_DIR / "pcnnp_npu.c",
            FEAT_DIR / "pcnnp_validate.c",
            FEAT_DIR / "pcnnp_worker.c",
            FEAT_DIR / "pcnnp_xm6.c",
        ):
            # Strip comments before checking forbidden C identifiers/legacy tokens
            raw = src.read_text(encoding="utf-8")
            code = re.sub(r"/\*.*?\*/|//[^\n]*", "", raw, flags=re.S)
            for forbidden in (
                "z52_fs_dcache_inv",
                "pcnnp_dmb_st",
                "pcnnp_cpu_slot",
                "pcnnp_dsb_sy",
                "k_crc32_nibble",
                "__asm__",
                "fw_pcnnp_dma",
                "allow_npu_write",
                "fw_fs_write",
                "dir_items",
                "am_file_count",
                "z52_fs_list_dir",
                "k_z52_pcnnp_model_binding",
                "k_z52_pcnnp_model_page",
                "model_menu_open",
                "model_menu_pick",
                "model_subpage_",
            ):
                self.assertNotIn(forbidden, code, f"{forbidden} found in {src.name}")

        if STOCK_MAIN_BI.exists():
            with tempfile.TemporaryDirectory() as td:
                loader = get_cached_loader_dir("debug", Path(td) / "loader")
                out = Path(td) / "patch"
                subprocess.run(
                    [
                        sys.executable, "-B", str(ROOT / "patch.py"),
                        "--build-patch", "--profile", "debug",
                        "--features", "pcnnp_af",
                        "--loader-manifest", str(loader / "loader_manifest.json"),
                        "--out-dir", str(out),
                    ],
                    check=True,
                    stdout=subprocess.PIPE,
                )
                objdump = shutil.which("llvm-objdump-21") or shutil.which("llvm-objdump")
                if objdump:
                    objs = sorted((out / "debug_objs").glob("*_pcnnp_*.o"))
                    self.assertEqual(len(objs), 8)
                    found_civac = False
                    for obj in objs:
                        disasm = subprocess.check_output([objdump, "-d", str(obj)], text=True)
                        if re.search(r"\bdc\s+civac\b", disasm):
                            found_civac = True
                        for m in re.finditer(r"sub\s+sp,\s+sp,\s+#0x([0-9a-fA-F]+)", disasm):
                            self.assertLess(
                                int(m.group(1), 16),
                                0x400,
                                f"Excessive stack frame in {obj.name}: {m.group(0)}",
                            )
                    self.assertTrue(found_civac, "Expected dc civac in pcnnp_af AArch64 output")

        # Resident Loader symbol hygiene check
        assert_resident_symbols_clean({"z52_loader_tick", "z52_tramp_pcnnp_load"})
        with self.assertRaises(ValueError):
            assert_resident_symbols_clean({"z52_pcnnp_init"})

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_read_only_qmp_status(self) -> None:
        """Verify z52_ctl._cmd_pcnnp_status decodes real C-populated z52_pcnnp_af_state_t v5 bytes."""
        self.assertNotIn("pcnnp-allow-write", z52_ctl._HANDLERS)
        self.assertNotIn("pcnnp-set", z52_ctl._HANDLERS)

        # Populate a real C z52_pcnnp_af_state_t instance and dump its raw words so
        # any struct layout / offset drift between pcnnp_af.h and tools/z52_ctl.py fails loudly.
        c_probe = r"""
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "pcnnp_af.h"

int main(void) {
    z52_pcnnp_af_state_t st;
    memset(&st, 0, sizeof(st));
    st.magic = Z52_PCNNP_MAGIC;
    st.version = Z52_PCNNP_VERSION;
    st.mode = 3u;
    st.sd_format_mask = 5u;
    st.sd_crc_mask = 4u;
    st.sd_reject_mask = 2u;
    st.last_error = 2u;
    st.sd_drive = 'Q';
    st.sd_stock_mask = 1u;
    st.sd_slot_err[1] = 2u;
    st.ipu.service_hooked = 1u;
    st.ipu.live_mask = (1u << 9u);
    st.ipu.commit_count = 7u;
    st.ipu.rollback_count = 2u;
    st.ipu.service_calls = 42u;
    st.ipu.last_fail_offset = 0x3Au;
    st.ipu.live_crc32[9] = 0x145F6F17u;
    st.ipu.rom_crc32[9] = 0xA00B1350u;

    const uint32_t *w = (const uint32_t *)&st;
    printf("HEAD:");
    for (size_t i = 0; i < 45; ++i) printf("%s%u", i ? "," : "", w[i]);
    printf("\nIPU:");
    const uint32_t *iw = (const uint32_t *)((const uint8_t *)&st + offsetof(z52_pcnnp_af_state_t, ipu));
    for (size_t i = 0; i < 50; ++i) printf("%s%u", i ? "," : "", iw[i]);
    printf("\n");
    return 0;
}
"""
        run = compile_and_run_host_c(
            self,
            c_probe,
            include_dirs=[FEAT_DIR, FW_DIR, *RUNTIME_INCLUDE_DIRS],
            ram_slots={
                "pcnnp_af": (0x0A165F2080, 10496),
                "staging_arb": (0x0A165F4AC0, 64),
            },
            staging_owners=((1, "PCNNP"),),
            exe_name="test_pcnnp_v5_parity",
        )
        head_words = ipu_words = None
        for line in run.stdout.splitlines():
            if line.startswith("HEAD:"):
                head_words = [int(x) for x in line[5:].split(",")]
            elif line.startswith("IPU:"):
                ipu_words = [int(x) for x in line[4:].split(",")]
        assert head_words is not None and ipu_words is not None

        ctx = MagicMock()
        qmp = ctx.qmp.return_value.__enter__.return_value
        qmp.read_words.side_effect = [head_words, ipu_words, [0], [0x5A353250, 4] + [0] * 43]
        with patch.object(z52_ctl, "resolve_feature_ram_va", return_value=1), patch.object(
            z52_ctl, "_dump_json"
        ) as dump:
            z52_ctl._cmd_pcnnp_status(ctx)
            values = dump.call_args.args[0]
            self.assertEqual(values["sd_slot_err"], [0, 2] + [0] * 8)
            for key, value in (("format", 5), ("crc", 4), ("reject", 2), ("stock", 1)):
                self.assertEqual(values[f"sd_{key}_mask"], hex(value))
            self.assertTrue(values["ipu"]["service_hooked"])
            self.assertEqual(values["ipu"]["live_mask"], hex(1 << 9))
            self.assertEqual(values["ipu"]["commit_count"], 7)
            self.assertEqual(values["ipu"]["rollback_count"], 2)
            self.assertEqual(values["ipu"]["service_calls"], 42)
            self.assertEqual(values["ipu"]["last_fail_offset"], hex(0x3A))
            self.assertEqual(values["ipu"]["live_crc32"][9], hex(0x145F6F17))
            self.assertEqual(values["ipu"]["rom_crc32"][9], hex(0xA00B1350))
            with self.assertRaisesRegex(SystemExit, "PCNNP v5"):
                z52_ctl._cmd_pcnnp_status(ctx)

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_host_c_pure_validators_and_crc32(self) -> None:
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "z52_crc32.c"
#include "pcnnp_validate.c"

#define SLOT_CAP 0x40000u
#define HDR_END  0xB0u
#define PADDING  10u
#define PAYLOAD  (SLOT_CAP - HDR_END - PADDING)
#define Z_SIZE   (Z52_PCNNP_Z8M1_HEADER_SIZE + PAYLOAD)

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, sizeof(v)); }

static void build_stock_hdr(uint8_t *buf, uint32_t work) {
    memset(buf, 0, 256u);
    memcpy(buf, "PCNNP\0\0\0", 8u);
    put32(buf + 0x08u, FW_PCNNP_HDR_SIZE);
    put32(buf + 0x0Cu, 1u);
    put32(buf + 0x10u, FW_PCNNP_VERSION);
    put32(buf + 0x14u, work);
    put32(buf + 0x18u, HDR_END);
    put32(buf + 0x20u, PAYLOAD);
    put32(buf + 0x28u, SLOT_CAP);
    put32(buf + 0x40u, 1u);
    put32(buf + 0x44u, 2u);
    put32(buf + 0x48u, 0x20u);
    put32(buf + 0x50u, 384u);
    put32(buf + 0x54u, 256u);
    put32(buf + 0x58u, 3u);
}

static void build_z8m1_hdr(uint8_t *zh, uint32_t slot, uint32_t payload, uint32_t pcrc, uint32_t tag) {
    memset(zh, 0, Z52_PCNNP_Z8M1_HEADER_SIZE);
    memcpy(zh, "Z8M1", 4u);
    put32(zh + 0x04u, Z52_PCNNP_Z8M1_VERSION);
    put32(zh + 0x08u, slot);
    put32(zh + 0x10u, payload);
    put32(zh + 0x14u, pcrc);
    put32(zh + 0x1Cu, HDR_END);
    put32(zh + 0x20u, tag);
    put32(zh + 0x3Cu, z52_crc32(zh, 0x3Cu));
}

int main(void) {
    /* 1. Streaming CRC-32 standard vector */
    const uint8_t vec[] = "123456789";
    assert(z52_crc32(vec, 9u) == 0xCBF43926u);
    assert(z52_crc32(NULL, 0u) == 0u);
    uint32_t c = z52_crc32_update(Z52_CRC32_INIT, vec, 4u);
    c = z52_crc32_update(c, vec + 4u, 5u);
    assert(z52_crc32_final(c) == 0xCBF43926u);

    /* 2. Raw PCNNP header validation */
    uint8_t stock[256], cand[256];
    build_stock_hdr(stock, 0x60000u);
    memcpy(cand, stock, sizeof(cand));

    assert(z52_pcnnp_validate_header(stock, 256u, SLOT_CAP, cand, 256u, SLOT_CAP) == Z52_PCNNP_ERR_OK);
    assert(z52_pcnnp_validate_header(NULL, 256u, SLOT_CAP, cand, 256u, SLOT_CAP) == Z52_PCNNP_ERR_BAD_SIZE);
    assert(z52_pcnnp_validate_header(stock, 0x8Fu, SLOT_CAP, cand, 256u, SLOT_CAP) == Z52_PCNNP_ERR_BAD_SIZE);
    assert(z52_pcnnp_validate_header(stock, 256u, SLOT_CAP, cand, 256u, SLOT_CAP + 1u) == Z52_PCNNP_ERR_BAD_SIZE);

    cand[0] ^= 1u;
    assert(z52_pcnnp_validate_header(stock, 256u, SLOT_CAP, cand, 256u, SLOT_CAP) == Z52_PCNNP_ERR_BAD_MAGIC);

    memcpy(cand, stock, sizeof(cand));
    put32(cand + 0x10u, 0x0202u);
    assert(z52_pcnnp_validate_header(stock, 256u, SLOT_CAP, cand, 256u, SLOT_CAP) == Z52_PCNNP_ERR_BAD_VER);

    memcpy(cand, stock, sizeof(cand));
    put32(cand + 0x14u, 0x60001u);
    assert(z52_pcnnp_validate_header(stock, 256u, SLOT_CAP, cand, 256u, SLOT_CAP) == Z52_PCNNP_ERR_WORK_OVERFLOW);

    memcpy(cand, stock, sizeof(cand));
    put32(cand + 0x14u, 0x5FFFFu);
    assert(z52_pcnnp_validate_header(stock, 256u, SLOT_CAP, cand, 256u, SLOT_CAP) == Z52_PCNNP_ERR_SHAPE_MISMATCH);

    memcpy(cand, stock, sizeof(cand));
    put32(cand + 0x28u, SLOT_CAP - 16u);
    assert(z52_pcnnp_validate_header(stock, 256u, SLOT_CAP, cand, 256u, SLOT_CAP) == Z52_PCNNP_ERR_BAD_SIZE);
    assert(z52_pcnnp_validate_header(stock, 256u, SLOT_CAP, cand, 256u, SLOT_CAP - 16u) == Z52_PCNNP_ERR_SHAPE_MISMATCH);

    memcpy(cand, stock, sizeof(cand));
    cand[HDR_END - 1u] ^= 1u;
    assert(z52_pcnnp_validate_header(stock, 256u, SLOT_CAP, cand, 256u, SLOT_CAP) == Z52_PCNNP_ERR_SHAPE_MISMATCH);

    const uint32_t bad_stock_cases[][2] = {
        {0x40u, 2u}, {0x44u, 0u}, {0x48u, 0x10u},
        {0x18u, 0x90u}, {0x20u, 0u}, {0x28u, HDR_END},
    };
    memcpy(cand, stock, sizeof(cand));
    for (size_t i = 0; i < sizeof(bad_stock_cases) / sizeof(bad_stock_cases[0]); ++i) {
        uint8_t bad[256];
        memcpy(bad, stock, sizeof(bad));
        put32(bad + bad_stock_cases[i][0], bad_stock_cases[i][1]);
        assert(z52_pcnnp_validate_header(bad, 256u, SLOT_CAP, cand, 256u, SLOT_CAP) == Z52_PCNNP_ERR_SHAPE_MISMATCH);
    }

    /* 3. Z8M1 v1 header validation (including non-zero ecosystem tag=754) */
    uint8_t zh[64];
    uint32_t out_pay = 0u, out_crc = 0u, out_end = 0u, out_tot = 0u;
    build_z8m1_hdr(zh, 9u, PAYLOAD, 0xEEDC884Bu, 754u);
    assert(z52_pcnnp_validate_z8m1_header(
        stock, 256u, SLOT_CAP, zh, 64u, Z_SIZE,
        &out_pay, &out_crc, &out_end, &out_tot) == Z52_PCNNP_ERR_OK);
    assert(out_pay == PAYLOAD && out_crc == 0xEEDC884Bu && out_end == HDR_END && out_tot == SLOT_CAP);

    zh[0x3Cu] ^= 1u;
    assert(z52_pcnnp_validate_z8m1_header(
        stock, 256u, SLOT_CAP, zh, 64u, Z_SIZE,
        &out_pay, &out_crc, &out_end, &out_tot) == Z52_PCNNP_ERR_BAD_CRC);

    build_z8m1_hdr(zh, 9u, PAYLOAD, 0x11223344u, 754u);
    zh[0] ^= 1u;
    assert(z52_pcnnp_validate_z8m1_header(
        stock, 256u, SLOT_CAP, zh, 64u, Z_SIZE,
        &out_pay, &out_crc, &out_end, &out_tot) == Z52_PCNNP_ERR_BAD_MAGIC);

    for (uint32_t off = 0x24u; off < 0x3Cu; ++off) {
        build_z8m1_hdr(zh, 9u, PAYLOAD, 0x11223344u, 754u);
        zh[off] = 1u;
        put32(zh + 0x3Cu, z52_crc32(zh, 0x3Cu));
        assert(z52_pcnnp_validate_z8m1_header(
            stock, 256u, SLOT_CAP, zh, 64u, Z_SIZE,
            &out_pay, &out_crc, &out_end, &out_tot) == Z52_PCNNP_ERR_BAD_VER);
    }

    build_z8m1_hdr(zh, 10u, PAYLOAD, 0x11223344u, 0u);
    assert(z52_pcnnp_validate_z8m1_header(
        stock, 256u, SLOT_CAP, zh, 64u, Z_SIZE,
        &out_pay, &out_crc, &out_end, &out_tot) == Z52_PCNNP_ERR_SHAPE_MISMATCH);
    /* Cross-body container from >10-slot body carrying valid universal tag=754 resolves to Slot 9 */
    build_z8m1_hdr(zh, 12u, PAYLOAD, 0x11223344u, 754u);
    assert(z52_pcnnp_validate_z8m1_header(
        stock, 256u, SLOT_CAP, zh, 64u, Z_SIZE,
        &out_pay, &out_crc, &out_end, &out_tot) == Z52_PCNNP_ERR_OK);

    build_z8m1_hdr(zh, 9u, PAYLOAD - 1u, 0x11223344u, 754u);
    assert(z52_pcnnp_validate_z8m1_header(
        stock, 256u, SLOT_CAP, zh, 64u, Z_SIZE,
        &out_pay, &out_crc, &out_end, &out_tot) == Z52_PCNNP_ERR_BAD_SIZE);

    /* 4. z52_pcnnp_parse_model dispatch & slot-index guard (tag=0 uses raw slot=4) */
    z52_pcnnp_model_t m;
    build_z8m1_hdr(zh, 4u, PAYLOAD, 0xEEDC884Bu, 0u);
    assert(z52_pcnnp_parse_model(stock, SLOT_CAP, 9u, zh, 64u, Z_SIZE, &m) == Z52_PCNNP_ERR_SHAPE_MISMATCH);
    assert(z52_pcnnp_parse_model(stock, SLOT_CAP, 4u, zh, 64u, Z_SIZE, &m) == Z52_PCNNP_ERR_OK);
    assert(m.z8m1 == 1u && m.expected_crc == 0xEEDC884Bu && m.total == SLOT_CAP);

    assert(z52_pcnnp_parse_model(stock, SLOT_CAP, 0u, stock, 256u, SLOT_CAP, &m) == Z52_PCNNP_ERR_OK);
    assert(m.z8m1 == 0u && m.end == HDR_END && m.payload == PAYLOAD && m.total == SLOT_CAP);

    /* 5. Z8M1 slot auto-detection (prefers tag +0x20 -> Z5 II slot, falls back to +0x08 when tag==0) */
    uint32_t det_slot = 99u;
    build_z8m1_hdr(zh, 9u, PAYLOAD, 0xEEDC884Bu, 754u);
    assert(z52_pcnnp_detect_z8m1_slot(zh, 64u, &det_slot) == 1 && det_slot == 9u);
    /* Cross-body Z8/FurryKON Z8M1 (slot=4, tag=754) MUST route to Z5 II Slot 9! */
    build_z8m1_hdr(zh, 4u, PAYLOAD, 0xEEDC884Bu, 754u);
    assert(z52_pcnnp_detect_z8m1_slot(zh, 64u, &det_slot) == 1 && det_slot == 9u);
    assert(z52_pcnnp_parse_model(stock, SLOT_CAP, 9u, zh, 64u, Z_SIZE, &m) == Z52_PCNNP_ERR_OK);
    assert(z52_pcnnp_parse_model(stock, SLOT_CAP, 4u, zh, 64u, Z_SIZE, &m) == Z52_PCNNP_ERR_SHAPE_MISMATCH);
    /* Unknown non-zero tag rejected even if raw slot < 10 */
    build_z8m1_hdr(zh, 4u, PAYLOAD, 0xEEDC884Bu, 999u);
    assert(z52_pcnnp_detect_z8m1_slot(zh, 64u, &det_slot) == 0);
    /* Z8 Bird 744 Z8M1 container routing: raw_slot=0, tag=1..99, payload=0x178E2E, hdr_end=0xB0 -> Slot 8 */
    build_z8m1_hdr(zh, 0u, FW_PCNNP_Z8_BIRD744_PAYLOAD, 0x12345678u, 4u);
    put32(zh + 0x1Cu, FW_PCNNP_Z8_BIRD744_HDR_END);
    assert(z52_pcnnp_detect_z8m1_slot(zh, 64u, &det_slot) == 1 && det_slot == 8u);
    /* Negative Bird 744 routing checks: tag>=100, raw_slot!=0, wrong payload, wrong hdr_end */
    build_z8m1_hdr(zh, 0u, FW_PCNNP_Z8_BIRD744_PAYLOAD, 0x12345678u, 100u);
    put32(zh + 0x1Cu, FW_PCNNP_Z8_BIRD744_HDR_END);
    assert(z52_pcnnp_detect_z8m1_slot(zh, 64u, &det_slot) == 0);
    build_z8m1_hdr(zh, 1u, FW_PCNNP_Z8_BIRD744_PAYLOAD, 0x12345678u, 4u);
    put32(zh + 0x1Cu, FW_PCNNP_Z8_BIRD744_HDR_END);
    assert(z52_pcnnp_detect_z8m1_slot(zh, 64u, &det_slot) == 0);
    build_z8m1_hdr(zh, 0u, PAYLOAD, 0x12345678u, 4u);
    put32(zh + 0x1Cu, FW_PCNNP_Z8_BIRD744_HDR_END);
    assert(z52_pcnnp_detect_z8m1_slot(zh, 64u, &det_slot) == 0);
    build_z8m1_hdr(zh, 0u, FW_PCNNP_Z8_BIRD744_PAYLOAD, 0x12345678u, 4u);
    put32(zh + 0x1Cu, 0x90u);
    assert(z52_pcnnp_detect_z8m1_slot(zh, 64u, &det_slot) == 0);
    /* Legacy tag==0 falls back to raw slot +0x08 */
    build_z8m1_hdr(zh, 2u, PAYLOAD, 0xEEDC884Bu, 0u);
    assert(z52_pcnnp_detect_z8m1_slot(zh, 64u, &det_slot) == 1 && det_slot == 2u);
    build_z8m1_hdr(zh, 10u, PAYLOAD, 0xEEDC884Bu, 0u);
    assert(z52_pcnnp_detect_z8m1_slot(zh, 64u, &det_slot) == 0);
    assert(z52_pcnnp_detect_z8m1_slot(stock, 256u, &det_slot) == 0);

    assert(z52_pcnnp_parse_filename_slot("SLOT00.PCN") == 0);
    assert(z52_pcnnp_parse_filename_slot("slot09.pcn") == 9);
    assert(z52_pcnnp_parse_filename_slot("SLOT09.BIN") == 9);
    assert(z52_pcnnp_parse_filename_slot("SUB\\slot08.bin") == 8);
    assert(z52_pcnnp_parse_filename_slot("SUB\\SLOT09.PCN") == 9);
    assert(z52_pcnnp_parse_filename_slot("SUB/NESTED/slot03.pcn") == 3);
    assert(z52_pcnnp_parse_filename_slot("FURSUIT_V33C.PCN") == -1);
    assert(z52_pcnnp_parse_filename_slot("V33\\FURSUIT_V33C.PCN") == -1);
    assert(z52_pcnnp_parse_filename_slot("SLOT10.PCN") == -1);
    assert(z52_pcnnp_parse_filename_slot("SUB\\") == -1);

    /* 6. Clean-room IPU command stream skeleton & FP16 validator */
    static uint16_t rom_stream[9 + 256 + 16];
    static uint16_t cand_stream[9 + 256 + 16];
    rom_stream[0] = 0x4080u; /* ctrl */
    rom_stream[1] = 0x7000u; /* shift */
    rom_stream[2] = 0x4480u; /* ctrl */
    rom_stream[3] = 0x4C20u; /* geom hi */
    rom_stream[4] = 0x0020u; /* geom lo */
    rom_stream[5] = 0xA200u; /* coeff block with bias (256 + 16 halfwords) */
    rom_stream[6] = 0x0000u;
    rom_stream[7] = 0x0000u;
    for (uint32_t k = 0u; k < 272u; ++k) rom_stream[8u + k] = 0x3C00u; /* +1.0 FP16 */
    rom_stream[8u + 272u] = 0x0000u; /* end terminator */
    memcpy(cand_stream, rom_stream, sizeof(rom_stream));
    const uint32_t sbytes = (uint32_t)sizeof(rom_stream);
    uint32_t fail_off = 0u;

    /* Stock identical fast-path */
    assert(z52_pcnnp_validate_payload_stream((const uint8_t *)cand_stream, (const uint8_t *)rom_stream, sbytes, &fail_off) == Z52_PCNNP_ERR_OK);
    assert(fail_off == UINT32_MAX);
    /* Valid modified weights (+0.0, -0.0, -1.0, +2.0) pass */
    cand_stream[8u] = 0x0000u;  /* +0.0 */
    cand_stream[9u] = 0x8000u;  /* -0.0 */
    cand_stream[10u] = 0xBC00u; /* -1.0 */
    cand_stream[11u] = 0x4000u; /* +2.0 */
    assert(z52_pcnnp_validate_payload_stream((const uint8_t *)cand_stream, (const uint8_t *)rom_stream, sbytes, &fail_off) == Z52_PCNNP_ERR_OK);
    /* NaN rejected with exact byte offset */
    cand_stream[12u] = 0x7E00u;
    assert(z52_pcnnp_validate_payload_stream((const uint8_t *)cand_stream, (const uint8_t *)rom_stream, sbytes, &fail_off) == Z52_PCNNP_ERR_FP16_INVALID);
    assert(fail_off == 12u * 2u);
    /* +Inf rejected */
    cand_stream[12u] = 0x7C00u;
    assert(z52_pcnnp_validate_payload_stream((const uint8_t *)cand_stream, (const uint8_t *)rom_stream, sbytes, &fail_off) == Z52_PCNNP_ERR_FP16_INVALID);
    /* Subnormal rejected */
    cand_stream[12u] = 0x0001u;
    assert(z52_pcnnp_validate_payload_stream((const uint8_t *)cand_stream, (const uint8_t *)rom_stream, sbytes, &fail_off) == Z52_PCNNP_ERR_FP16_INVALID);
    cand_stream[12u] = 0x3C00u;
    /* Corrupted opcode/geometry rejected as SKELETON with exact byte offset */
    cand_stream[3u] = 0x4C21u;
    assert(z52_pcnnp_validate_payload_stream((const uint8_t *)cand_stream, (const uint8_t *)rom_stream, sbytes, &fail_off) == Z52_PCNNP_ERR_SKELETON);
    assert(fail_off == 3u * 2u);

    printf("PCNNP_VALIDATORS_OK\n");
    return 0;
}
"""
        res = compile_and_run_host_c(
            self,
            harness,
            include_dirs=[FW_DIR, FEAT_DIR, *RUNTIME_INCLUDE_DIRS],
            exe_name="test_pcnnp_validators",
        )
        self.assertIn("PCNNP_VALIDATORS_OK", res.stdout)

        # Real-ROM P0-1 regression: validate ALL 10 real C1.20 ROM payloads (with 1 valid weight
        # perturbed so the bytes_equal fast-path is bypassed) AND verify NaN detection on 0x8xxx & 0x7Exx.
        if STOCK_MAIN_BI.exists():
            rom_harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pcnnp_validate.h"

static uint32_t find_first_coeff_off(const uint8_t *buf, uint32_t len) {
    uint32_t n = len >> 1u;
    uint32_t i = 0u;
    while (i < n) {
        uint16_t op = pcnnp_rd_le16(buf + i * 2u);
        if ((op & 0xF8FFu) == 0xA000u || ((op & 0xF800u) == 0x8000u && (op & 0x000Fu) == 0u)) {
            return (i + 3u) * 2u;
        }
        if ((op & 0xFE0Fu) == 0x7E00u) { i += 4u; continue; }
        if (op == 0x200Cu || op == 0x2200u || op == 0x3000u || op == 0x3100u || op == 0x3200u || op == 0x3300u) { i += 6u; continue; }
        if ((op & 0xFF00u) == 0x4C00u || op == 0x2808u || op == 0x2818u || op == 0x2828u || op == 0x280Cu || op == 0x281Cu || op == 0x282Cu) { i += 2u; continue; }
        if (op == 0x68A0u || op == 0x69A0u || op == 0x6820u || op == 0x6680u || op == 0x6600u || op == 0x6780u || op == 0x6700u) { i += 3u; continue; }
        if (op == 0x4400u) { i += 8u; continue; }
        i += 1u;
    }
    return UINT32_MAX;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    assert(f != NULL);
    static const uint32_t bounds[10][2] = {
        {0x42040000u, 0x42180000u}, {0x421B0000u, 0x421E0000u},
        {0x421E0000u, 0x42230000u}, {0x42230000u, 0x42350000u},
        {0x424D0000u, 0x425F0000u}, {0x42770000u, 0x42870000u},
        {0x42870000u, 0x428A0000u}, {0x428A0000u, 0x428D0000u},
        {0x42350000u, 0x424D0000u}, {0x425F0000u, 0x42770000u},
    };
    const uint32_t rom_base = 0x40160000u;
    for (uint32_t s = 0u; s < 10u; ++s) {
        uint8_t hdr[256];
        assert(fseek(f, (long)(bounds[s][0] - rom_base), SEEK_SET) == 0);
        assert(fread(hdr, 1u, sizeof(hdr), f) == sizeof(hdr));
        uint32_t he = pcnnp_rd_le32(hdr + 0x18u);
        uint32_t plen = pcnnp_rd_le32(hdr + 0x20u);
        uint8_t *rom = (uint8_t *)malloc(plen);
        uint8_t *cand = (uint8_t *)malloc(plen);
        assert(rom && cand);
        assert(fseek(f, (long)(bounds[s][0] - rom_base + he), SEEK_SET) == 0);
        assert(fread(rom, 1u, plen, f) == plen);
        memcpy(cand, rom, plen);
        uint32_t coff = find_first_coeff_off(rom, plen);
        assert(coff != UINT32_MAX);
        uint16_t orig = pcnnp_rd_le16(cand + coff);
        uint16_t alt = (orig == 0x3C00u) ? 0x4000u : 0x3C00u;
        cand[coff] = (uint8_t)(alt & 0xFFu);
        cand[coff + 1u] = (uint8_t)(alt >> 8u);
        uint32_t fail_off = 0u;
        uint32_t rc = z52_pcnnp_validate_payload_stream(cand, rom, plen, &fail_off);
        assert(rc == Z52_PCNNP_ERR_OK && fail_off == UINT32_MAX);
        /* Inject NaN at exact coeff offset -> MUST fail with FP16_INVALID + exact offset */
        cand[coff] = 0x00u; cand[coff + 1u] = 0x7Eu;
        rc = z52_pcnnp_validate_payload_stream(cand, rom, plen, &fail_off);
        assert(rc == Z52_PCNNP_ERR_FP16_INVALID && fail_off == coff);
        free(rom);
        free(cand);
    }
    fclose(f);
    printf("ALL_10_ROM_SLOTS_VALIDATED_OK\n");
    return 0;
}
"""
            with tempfile.TemporaryDirectory() as td:
                td_p = Path(td)
                src_p = td_p / "test_all10.c"
                src_p.write_text(
                    rom_harness.replace("assert(argc == 2);\n    FILE *f = fopen(argv[1], \"rb\");",
                                        f"(void)argc; (void)argv;\n    FILE *f = fopen(\"{STOCK_MAIN_BI.as_posix()}\", \"rb\");"),
                    encoding="utf-8",
                )
                rom_res = compile_and_run_host_c(
                    self,
                    [FEAT_DIR / "pcnnp_validate.c", ROOT / "runtime" / "services" / "z52_crc32.c", src_p],
                    include_dirs=[FEAT_DIR, FW_DIR, ROOT / "runtime" / "services"],
                    exe_name="test_all10_rom_slots",
                    work_dir=td_p,
                )
                self.assertIn("ALL_10_ROM_SLOTS_VALIDATED_OK", rom_res.stdout)


if __name__ == "__main__":
    unittest.main()
