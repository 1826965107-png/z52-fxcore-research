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
        self.assertEqual(feat.ram_bytes, 6400)
        self.assertEqual(feat.ram_align, 64)
        self.assertEqual(feat.staging_owners, ("PCNNP",))
        self.assertEqual(feat.supported_targets, ("z52_c120",))
        self.assertEqual(feat.requires, ("gate",))

        settings = feat.settings()
        self.assertEqual(len(settings), 1)
        setting = settings[0]
        self.assertEqual(setting.key, "pcnnp_af.mode")
        self.assertEqual(setting.key_id, 0x0A01)
        self.assertEqual(setting.storage, "snor")
        self.assertEqual((setting.default, setting.min_val, setting.max_val), (0, 0, 3))

        snor_slot = load_target().snor_key_layout["pcnnp_af.mode"]
        self.assertEqual(
            (snor_slot["word"], snor_slot["shift"], snor_slot["mask"]),
            (2, 3, 0x3),
        )

        items = feat.menu_items()
        self.assertEqual(len(items), 1)
        self.assertEqual(items[0].target, "photo")
        self.assertEqual(items[0].title, Text("AI识别增强", "AI Subject AF"))
        widget = items[0].widget
        self.assertIsInstance(widget, PanelWidget)
        self.assertEqual(len(widget.rows), 4)
        sens_row, model_row, all_slots_row, restore_all = widget.rows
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
            FEAT_DIR / "pcnnp_ipu_gate.c",
            FEAT_DIR / "pcnnp_validate.c",
            FEAT_DIR / "pcnnp_worker.c",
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
                    self.assertEqual(len(objs), 4)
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
                "pcnnp_af": (0x0A165FB700, 6400),
                "staging_arb": (0x0A163FE6C0, 64),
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
                src_p.write_text(rom_harness, encoding="utf-8")
                exe_p = td_p / "test_all10"
                # Compile via compile_and_run_host_c helper? Pass argv via tiny wrapper!
                # Embed STOCK_MAIN_BI path directly so compile_and_run_host_c runs it cleanly.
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

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_host_c_file_picker_integration_path_safety_and_recovery(self) -> None:
        """End-to-end host C test of pcnnp_af.c + FilePickerWidget + z52_file_browse.c:
        fixed 'Stock (ROM)' restore, subdir FileRef + SFN fallback + QSD2 matching,
        cross-volume / stale mount / traversal rejection, recording gate, cancel, & warm wakeup.
        """
        mock_fw_h = r"""
#ifndef FW_API_H
#define FW_API_H
#include <stdint.h>
#include <stddef.h>
extern uint8_t  g_ui_ram_buf[0x4000];
extern uint8_t  g_pcnnp_ram_buf[6656];
extern uint8_t  g_staging_arb_buf[64];
extern uint8_t  g_sd_staging_buf[0x2000];
extern uint8_t  g_qsd2_buf[2112];
extern uint32_t g_rec_active_word;
#define Z52_UI_SHARED_RAM_VA    ((uint64_t)(uintptr_t)g_ui_ram_buf)
#define Z52_UI_SHARED_RAM_SIZE  0x4000u
#define Z52_QEMU_STAGING_VA     ((uint64_t)(uintptr_t)g_qsd2_buf)
#define Z52_QEMU_VFS_VA         ((uint64_t)(uintptr_t)g_qsd2_buf)
#define FW_REC_ACTIVE_VA        ((uint64_t)(uintptr_t)&g_rec_active_word)
#define FW_MOVIE_REC_STATE_VA   ((uint64_t)(uintptr_t)&g_rec_active_word)
int32_t fw_fs_open(const char *path, uint32_t flags, uint32_t attr);
int32_t fw_fs_close(int32_t fd);
int32_t fw_fs_read(int32_t fd, void *buf, uint32_t len, uint32_t *got);
#endif
"""
        mock_mem_h = r"""
#ifndef Z52_MEM_H
#define Z52_MEM_H
#include <stddef.h>
#include <stdint.h>
static inline void z52_mem_wmb(void) { __atomic_thread_fence(__ATOMIC_RELEASE); }
static inline void z52_mem_mb(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void z52_mem_dsb_sy(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void z52_mem_dcache_clean_inv(const void *p, size_t n) { (void)p; (void)n; }
static inline uint64_t z52_mem_now_us(void) {
    static uint64_t t = 1000ULL;
    t += 50ULL;
    return t;
}
static inline void z52_mem_copy64(void *d, const void *s, size_t n) {
    uint8_t *dp = (uint8_t *)d;
    const uint8_t *sp = (const uint8_t *)s;
    for (size_t i = 0; i < n; i++) dp[i] = sp[i];
}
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
static inline void z52_mem_copy_from_vol(void *d, const volatile void *s, size_t n) {
    uint8_t *dp = (uint8_t *)d;
    const volatile uint8_t *sp = (const volatile uint8_t *)s;
    for (size_t i = 0; i < n; i++) dp[i] = sp[i];
}
static inline uint64_t z52_mem_to_pa(uintptr_t va, size_t len) { (void)len; return (uint64_t)va; }
static inline uint16_t z52_mmio_rd16(uintptr_t a) { return *(const volatile uint16_t *)a; }
static inline uint32_t z52_mmio_rd32(uintptr_t a) { return *(const volatile uint32_t *)a; }
static inline uint64_t z52_mmio_rd64(uintptr_t a) { return *(const volatile uint64_t *)a; }
static inline void z52_mmio_wr16(uintptr_t a, uint16_t v) { *(volatile uint16_t *)a = v; }
static inline void z52_mmio_wr32(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
#endif
"""
        mock_addrs_h = r"""
#ifndef Z52_PCNNP_ADDRS_H
#define Z52_PCNNP_ADDRS_H
#include <stdint.h>
extern uint8_t  g_xm6_mmu_buf[0x200];
extern uint8_t  g_xm6_dram_buf[0x100000];
extern uint8_t  g_pcnnp_table_buf[10 * 24];
extern uint8_t  g_stock_rom_slot9[0x400];
extern uint8_t  g_nc_slot9[0x400];
extern uint8_t  g_mock_svc_nodes[16 * 0x48];
extern uint8_t  g_mock_drv_nodes[128 * 0x38];
extern uint32_t g_loader_step_word;

#define FW_PCNNP_MAGIC_LO            0x4E4E4350u
#define FW_PCNNP_MAGIC_HI            0x00000050u
#define FW_PCNNP_HDR_SIZE            0x48u
#define FW_PCNNP_VERSION             0x0201u
#define FW_PCNNP_Z8_BIRD744_PAYLOAD  0x178E2Eu
#define FW_PCNNP_Z8_BIRD744_HDR_END  0xB0u
#define FW_PCNNP_SLOT_COUNT          10u
#define FW_PCNNP_TABLE_STRIDE        24u
#define FW_PCNNP_TABLE_VA            ((uint64_t)(uintptr_t)g_pcnnp_table_buf)
#define FW_PCNNP_LOADER_STEP_VA      ((uint64_t)(uintptr_t)&g_loader_step_word)
#define FW_PCNNP_LOADER_STEP_DONE    15u
#define FW_PCNNP_NPU_NC_WIN_LO       ((uint64_t)(uintptr_t)g_nc_slot9)
#define FW_PCNNP_NPU_NC_WIN_HI       ((uint64_t)(uintptr_t)(g_nc_slot9 + sizeof(g_nc_slot9)))
#define FW_IPU_SVC_NODE_BASE_VA      ((uint64_t)(uintptr_t)g_mock_svc_nodes)
#define FW_IPU_SVC_NODE_STRIDE       0x48u
#define FW_IPU_SVC_NODE_COUNT        16u
#define FW_IPU_DRV_NODE_BASE_VA      ((uint64_t)(uintptr_t)g_mock_drv_nodes)
#define FW_IPU_DRV_NODE_STRIDE       0x38u
#define FW_IPU_DRV_NODE_COUNT        128u
#define FW_IPU_DRV_NODE_ASSOC_OFF    48u
#define FW_XM6_ELF_AI_ROM_VA         0x417998E0ULL

#define FW_XM6_MMU_TBL_VA            ((uint64_t)(uintptr_t)g_xm6_mmu_buf)
#define FW_XM6_MMU_SLOT_EXT          0u
#define FW_XM6_MMU_ENTRY_STRIDE      0x20u
#define FW_XM6_DRAM_WIN_LO           ((uint64_t)(uintptr_t)g_xm6_dram_buf)
#define FW_XM6_DRAM_WIN_HI           ((uint64_t)(uintptr_t)(g_xm6_dram_buf + sizeof(g_xm6_dram_buf)))
#define FW_XM6_ANIMAL_EFF_TH_VA      0x421F17A8u
#define FW_XM6_ANIMAL_REF_TH_VA      0x421F17BCu
#define FW_XM6_ANIMAL_THRESH_VA      0x421F17D0u
#define FW_XM6_ANIMAL_EFF_TH_CNT     10u
#define FW_XM6_ANIMAL_THRESH_CNT     3u
#define FW_XM6_ANIMAL_TBL_BYTES      52u
#define FW_XM6_VEHICLE_EFF_TH_VA     0x421FD388u
#define FW_XM6_VEHICLE_REF_TH_VA     0x421FD398u
#define FW_XM6_VEHICLE_THRESH_VA     0x421FD3A8u
#define FW_XM6_VEHICLE_EFF_TH_CNT    8u
#define FW_XM6_VEHICLE_THRESH_CNT    3u
#define FW_XM6_VEHICLE_TBL_BYTES     44u
#define FW_XM6_CLONE_DELTA           0x53A80u

static inline int fw_pcnnp_rom_matches(uint32_t slot, uint64_t start, uint64_t end) {
    if (slot != 9u) return 0;
    return (start == (uint64_t)(uintptr_t)g_stock_rom_slot9 &&
            end == (uint64_t)(uintptr_t)(g_stock_rom_slot9 + sizeof(g_stock_rom_slot9))) ? 1 : 0;
}
static inline uint32_t fw_pcnnp_slot_model_id(uint32_t slot) {
    static const uint16_t ids[10] = {700u, 710u, 720u, 740u, 750u, 760u, 1100u, 1104u, 744u, 754u};
    return slot < 10u ? (uint32_t)ids[slot] : 0u;
}
static inline int fw_pcnnp_model_id_to_slot(uint32_t id) {
    if (id == 0u) return -1;
    for (uint32_t s = 0u; s < 10u; ++s) {
        if (fw_pcnnp_slot_model_id(s) == id) return (int)s;
    }
    return -1;
}
#endif
"""
        mock_gate_h = r"""
#ifndef Z52_GATE_H
#define Z52_GATE_H
#include <stdint.h>
#define Z52_FEAT_PCNNP_AF 1u
extern int g_gate_armed;
static inline void z52_gate_arm_from_menu(void) { g_gate_armed = 1; }
static inline int  z52_feature_enabled(uint32_t f) { (void)f; return 1; }
#endif
"""
        mock_settings_h = r"""
#ifndef Z52_SETTINGS_H
#define Z52_SETTINGS_H
#include <stdint.h>
#define Z52_SETTING_STATUS_VALID 1
extern uint32_t g_persisted_mode;
static inline int z52_setting_read_pcnnp_af_mode(uint32_t *out) { *out = g_persisted_mode; return Z52_SETTING_STATUS_VALID; }
static inline int z52_setting_set_pcnnp_af_mode(uint32_t v) { g_persisted_mode = v; return 1; }
#endif
"""
        mock_rtos_h = r"""
#ifndef Z52_RTOS_H
#define Z52_RTOS_H
#include <stdint.h>
typedef struct z52_rtos_task {
    int32_t  id;
    uint32_t state;
} z52_rtos_task_t;
static inline void z52_rtos_sleep_ms(uint32_t ms) { (void)ms; }
static inline int32_t z52_rtos_task_id(const volatile z52_rtos_task_t *t) { return t ? t->id : 0; }
static inline int z52_rtos_signal(int32_t tid) { (void)tid; return 0; }
#endif
"""
        mock_ram_slots_h = r"""
#ifndef Z52_RAM_SLOTS_H
#define Z52_RAM_SLOTS_H
#include <stdint.h>
extern uint8_t g_pcnnp_ram_buf[6656];
extern uint8_t g_staging_arb_buf[64];
#define Z52_RAM_PCNNP_AF_VA      ((uint64_t)(uintptr_t)g_pcnnp_ram_buf)
#define Z52_RAM_PCNNP_AF_SIZE    6400u
#define Z52_RAM_STAGING_ARB_VA   ((uint64_t)(uintptr_t)g_staging_arb_buf)
#define Z52_RAM_STAGING_ARB_SIZE 64u
#define Z52_STAGE_OWNER_PCNNP    1u
#define Z52_STAGE_OWNER_PTP_FS   2u
#endif
"""
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

uint8_t  g_ui_ram_buf[0x4000] __attribute__((aligned(16)));
uint8_t  g_pcnnp_ram_buf[6656] __attribute__((aligned(64)));
uint8_t  g_staging_arb_buf[64] __attribute__((aligned(64)));
uint8_t  g_sd_staging_buf[0x2000] __attribute__((aligned(64)));
uint8_t  g_qsd2_buf[2112] __attribute__((aligned(64)));
uint8_t  g_xm6_mmu_buf[0x200] __attribute__((aligned(64)));
uint8_t  g_xm6_dram_buf[0x100000] __attribute__((aligned(64)));
uint8_t  g_pcnnp_table_buf[10 * 24] __attribute__((aligned(64)));
uint8_t  g_stock_rom_slot9[0x400] __attribute__((aligned(64)));
uint8_t  g_nc_slot9[0x400] __attribute__((aligned(64)));
uint8_t  g_mock_svc_nodes[16 * 0x48] __attribute__((aligned(64)));
uint8_t  g_mock_drv_nodes[128 * 0x38] __attribute__((aligned(64)));
uint32_t g_loader_step_word = 15u;
uint32_t g_rec_active_word = 0u;
uint32_t g_persisted_mode = 0u;
int      g_gate_armed = 0;

/* Host-sim NPU & IPU queue control knobs */
static uint32_t g_host_queues_diag = 0u;
static uint32_t g_host_drv_free = 127u;
static int      g_host_npu_ready = 1;
static int      g_host_corrupt_write = 0;
static int      g_host_corrupt_tail = 0;
static int      g_host_corrupt_rollback = 0;
static int      g_host_cancel_mid_write = 0;
static int      g_host_svc_wakeup_mid_write = 0;
static volatile uint32_t *g_host_sd_req_ptr = NULL;
static void (*g_host_svc_bump_fn)(void) = NULL;

uint32_t z52_pcnnp_host_queues_diag(uint32_t *drv_free_out) {
    if (drv_free_out) *drv_free_out = g_host_drv_free;
    return g_host_queues_diag;
}

uint64_t z52_pcnnp_host_npu_slot_dst(uint32_t slot, uint32_t *out_cap, uint64_t *out_rom_va) {
    if (!g_host_npu_ready || slot != 9u) return 0ULL;
    if (out_cap) *out_cap = (uint32_t)sizeof(g_nc_slot9);
    if (out_rom_va) *out_rom_va = (uint64_t)(uintptr_t)g_stock_rom_slot9;
    return (uint64_t)(uintptr_t)g_nc_slot9;
}

void z52_pcnnp_host_after_nc_write(uint32_t slot, uint8_t *nc_body, uint32_t len, int is_rollback) {
    (void)slot;
    if (!is_rollback && g_host_corrupt_write && len > 20u) {
        nc_body[20] ^= 0xFFu;
    }
    if (!is_rollback && g_host_corrupt_tail && len > 0u) {
        nc_body[len - 1u] ^= 0x55u;
    }
    if (!is_rollback && g_host_cancel_mid_write && g_host_sd_req_ptr) {
        g_host_cancel_mid_write = 0;
        (*g_host_sd_req_ptr)++;
    }
    if (!is_rollback && g_host_svc_wakeup_mid_write && g_host_svc_bump_fn) {
        g_host_svc_wakeup_mid_write = 0;
        g_host_svc_bump_fn();
    }
    if (is_rollback && g_host_corrupt_rollback && len > 24u) {
        nc_body[24] ^= 0xFFu;
    }
}

static uint8_t g_pool_raw[65536] __attribute__((aligned(64)));
static uint32_t g_lang = 1u;
uint32_t z52_ui_effective_lang(void) { return g_lang; }
int      z52_fs_is_mounted(void) { return 1; }

#include "pcnnp_af.h"
#include "z52_widgets.h"

/* ---- Mock mount gens, virtual SD files & worker hooks ---- */
static uint32_t g_gen_a       = 1u;
static uint32_t g_gen_b       = 1u;
static uint32_t g_gen_q       = 0u;
static uint32_t g_worker_spawn_calls = 0u;
static uint32_t g_worker_notify_calls = 0u;
static int      g_worker_auto_run = 1;
static uint32_t g_enum_calls = 0u;

uint32_t z52_fs_mount_gen(char drive) {
    if (drive == 'A' || drive == 'a') return g_gen_a;
    if (drive == 'B' || drive == 'b') return g_gen_b;
    if (drive == 'Q' || drive == 'q') return g_gen_q;
    return 0u;
}

int z52_pcnnp_ensure_worker(void) {
    g_worker_spawn_calls++;
    return 0;
}

void z52_pcnnp_notify_and_wait(uint32_t timeout_ms) {
    (void)timeout_ms;
    g_worker_notify_calls++;
    if (g_worker_auto_run) {
        z52_pcnnp_scan_pending();
    }
}

/* ---- Mock valid stock PCNNP (slot 9) & Z8M1 v1 (slot=4, tag=754 -> slot 9) ---- */
/* Valid IPU command stream: 5 hdr words + 3 coeff hdr + 256 weights + 16 biases + 1 end = 281 hw = 562 B */
#define MOCK_SLOT_CAP  0x400u
#define MOCK_HDR_END   0xB0u
#define MOCK_PAYLOAD   (281u * 2u)
#define MOCK_TOTAL     ((MOCK_HDR_END + MOCK_PAYLOAD + 15u) & ~15u)
#define MOCK_Z8M1_SIZE (Z52_PCNNP_Z8M1_HEADER_SIZE + MOCK_PAYLOAD)

static uint8_t g_z8m1_file[MOCK_Z8M1_SIZE] __attribute__((aligned(64)));
static uint8_t g_bad_fp16_z8m1[MOCK_Z8M1_SIZE] __attribute__((aligned(64)));
static uint8_t g_stock_file[MOCK_TOTAL] __attribute__((aligned(64)));

typedef struct mock_vfile {
    const char    *full_path;
    const uint8_t *data;
    uint32_t       size;
} mock_vfile_t;

static mock_vfile_t g_vfiles[6];
static uint32_t     g_vfile_count = 0u;
static int          g_open_idx = -1;
static uint32_t     g_open_off = 0u;
static char         g_last_opened_path[132];

static int path_ieq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = (*a >= 'a' && *a <= 'z') ? (char)(*a - 32) : *a;
        char cb = (*b >= 'a' && *b <= 'z') ? (char)(*b - 32) : *b;
        if (ca != cb) return 0;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0');
}

int32_t z52_fs_stat_size(const char *path, uint32_t *out_size) {
    for (uint32_t i = 0u; i < g_vfile_count; i++) {
        if (path_ieq(g_vfiles[i].full_path, path)) {
            *out_size = g_vfiles[i].size;
            return Z52_FS_OK;
        }
    }
    return Z52_FS_ERR_STAT;
}

int32_t fw_fs_open(const char *path, uint32_t flags, uint32_t attr) {
    (void)flags; (void)attr;
    for (uint32_t i = 0u; i < g_vfile_count; i++) {
        if (path_ieq(g_vfiles[i].full_path, path)) {
            g_open_idx = (int)i;
            g_open_off = 0u;
            z52_strlcpy(g_last_opened_path, path, sizeof(g_last_opened_path));
            return 1;
        }
    }
    return -1;
}

int32_t fw_fs_close(int32_t fd) {
    (void)fd;
    g_open_idx = -1;
    return 0;
}

int32_t fw_fs_read(int32_t fd, void *buf, uint32_t len, uint32_t *got) {
    (void)fd;
    if (g_open_idx < 0 || (uint32_t)g_open_idx >= g_vfile_count) return -1;
    const mock_vfile_t *vf = &g_vfiles[g_open_idx];
    uint32_t rem = (g_open_off < vf->size) ? (vf->size - g_open_off) : 0u;
    uint32_t n = (len < rem) ? len : rem;
    if (n > 0u) memcpy(buf, vf->data + g_open_off, n);
    g_open_off += n;
    *got = n;
    return 0;
}

static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2u); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4u); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8u); }

static void build_ipu_stream(uint8_t *dst, uint16_t weight_val) {
    put16(dst + 0u, 0x4080u);
    put16(dst + 2u, 0x7000u);
    put16(dst + 4u, 0x4480u);
    put16(dst + 6u, 0x4C20u);
    put16(dst + 8u, 0x0020u);
    put16(dst + 10u, 0xA200u); /* coeff block with 256 weights + 16 biases */
    put16(dst + 12u, 0x0000u);
    put16(dst + 14u, 0x0000u);
    for (uint32_t k = 0u; k < 272u; ++k) {
        put16(dst + 16u + 2u * k, weight_val);
    }
    put16(dst + 16u + 2u * 272u, 0x0000u); /* end terminator */
}

static void init_stock_rom_and_models(void) {
    memset(g_stock_rom_slot9, 0, sizeof(g_stock_rom_slot9));
    memcpy(g_stock_rom_slot9, "PCNNP\0\0\0", 8u);
    put32(g_stock_rom_slot9 + 0x08u, FW_PCNNP_HDR_SIZE);
    put32(g_stock_rom_slot9 + 0x0Cu, 1u);
    put32(g_stock_rom_slot9 + 0x10u, FW_PCNNP_VERSION);
    put32(g_stock_rom_slot9 + 0x14u, 0x10000u);
    put32(g_stock_rom_slot9 + 0x18u, MOCK_HDR_END);
    put32(g_stock_rom_slot9 + 0x20u, MOCK_PAYLOAD);
    put32(g_stock_rom_slot9 + 0x28u, MOCK_TOTAL);
    put32(g_stock_rom_slot9 + 0x40u, 1u);
    put32(g_stock_rom_slot9 + 0x44u, 2u);
    put32(g_stock_rom_slot9 + 0x48u, 0x20u);
    build_ipu_stream(g_stock_rom_slot9 + MOCK_HDR_END, 0x3C00u); /* stock +1.0 */
    memcpy(g_stock_file, g_stock_rom_slot9, sizeof(g_stock_file));
    /* Initialize live NPU NC DRAM slot 9 with stock ROM image */
    memcpy(g_nc_slot9, g_stock_rom_slot9, sizeof(g_nc_slot9));

    memset(g_pcnnp_table_buf, 0, sizeof(g_pcnnp_table_buf));
    uint8_t *d9 = g_pcnnp_table_buf + 9u * 24u;
    put64(d9 + 0u, (uint64_t)(uintptr_t)g_stock_rom_slot9);
    put64(d9 + 8u, (uint64_t)(uintptr_t)(g_stock_rom_slot9 + sizeof(g_stock_rom_slot9)));
    put32(d9 + 16u, (uint32_t)sizeof(g_stock_rom_slot9));

    /* Build cross-body FurryKON-style Z8M1 v1 container: raw slot=4, tag=754 -> Z5 II slot 9! */
    memset(g_z8m1_file, 0, sizeof(g_z8m1_file));
    build_ipu_stream(g_z8m1_file + Z52_PCNNP_Z8M1_HEADER_SIZE, 0x4000u); /* custom +2.0 */
    uint32_t pcrc = z52_crc32(g_z8m1_file + Z52_PCNNP_Z8M1_HEADER_SIZE, MOCK_PAYLOAD);
    memcpy(g_z8m1_file, "Z8M1", 4u);
    put32(g_z8m1_file + 0x04u, Z52_PCNNP_Z8M1_VERSION);
    put32(g_z8m1_file + 0x08u, 4u);
    put32(g_z8m1_file + 0x10u, MOCK_PAYLOAD);
    put32(g_z8m1_file + 0x14u, pcrc);
    put32(g_z8m1_file + 0x1Cu, MOCK_HDR_END);
    put32(g_z8m1_file + 0x20u, 754u);
    put32(g_z8m1_file + 0x3Cu, z52_crc32(g_z8m1_file, 0x3Cu));

    /* Build bad-FP16 Z8M1 container (NaN weight inside valid CRC) */
    memcpy(g_bad_fp16_z8m1, g_z8m1_file, sizeof(g_bad_fp16_z8m1));
    put16(g_bad_fp16_z8m1 + Z52_PCNNP_Z8M1_HEADER_SIZE + 20u, 0x7E00u); /* NaN */
    uint32_t bad_crc = z52_crc32(g_bad_fp16_z8m1 + Z52_PCNNP_Z8M1_HEADER_SIZE, MOCK_PAYLOAD);
    put32(g_bad_fp16_z8m1 + 0x14u, bad_crc);
    put32(g_bad_fp16_z8m1 + 0x3Cu, z52_crc32(g_bad_fp16_z8m1, 0x3Cu));

    g_vfiles[0] = (mock_vfile_t){ "A:\\IMPORT\\PCNNP\\V33\\FURSUIT_V33C.PCN", g_z8m1_file, MOCK_Z8M1_SIZE };
    g_vfiles[1] = (mock_vfile_t){ "A:\\IMPORT\\PCNNP\\V33\\SLOT09.PCN", g_stock_file, MOCK_TOTAL };
    g_vfiles[2] = (mock_vfile_t){ "A:\\IMPORT\\PCNNP\\FAT32\\SHORT~1.PCN", g_z8m1_file, MOCK_Z8M1_SIZE };
    g_vfiles[3] = (mock_vfile_t){ "B:\\IMPORT\\PCNNP\\CARD_B.PCN", g_z8m1_file, MOCK_Z8M1_SIZE };
    g_vfiles[4] = (mock_vfile_t){ "A:\\IMPORT\\PCNNP\\V33\\BAD_FP16.PCN", g_bad_fp16_z8m1, MOCK_Z8M1_SIZE };
    g_vfiles[5] = (mock_vfile_t){ "A:\\IMPORT\\PCNNP\\V33\\BAD_FP16.BIN", g_bad_fp16_z8m1, MOCK_Z8M1_SIZE };
    g_vfile_count = 6u;
}

/* ---- Virtual browse_io for FilePickerWidget tests ---- */
static uint32_t bio_dcnt(void *u) { (void)u; return 2u; }
static char     bio_dat(void *u, uint32_t i) { (void)u; return (i == 0u) ? 'A' : 'B'; }
static uint32_t bio_mgen(void *u, char d) { (void)u; return z52_fs_mount_gen(d); }
static int      bio_cid(void *u, char d, uint8_t cid[16]) {
    (void)u;
    if (d == 'A') { memset(cid, 0xAA, 16u); return 1; }
    if (d == 'B') { memset(cid, 0xBB, 16u); return 1; }
    return 0;
}
static int bio_rec(void *u) { (void)u; return (g_rec_active_word >= 2u) ? 1 : 0; }
static int bio_dexists(void *u, char d, uint32_t g, const char *rel) {
    (void)u; (void)g;
    if (d == 'A') {
        return (strcmp(rel, "IMPORT\\PCNNP") == 0 ||
                strcmp(rel, "IMPORT\\PCNNP\\V33") == 0 ||
                strcmp(rel, "IMPORT\\PCNNP\\FAT32") == 0);
    }
    if (d == 'B') return strcmp(rel, "IMPORT\\PCNNP") == 0;
    return 0;
}
static int32_t bio_enum(
    void *u, char d, uint32_t g, const char *rel, z52_browse_emit_fn_t emit, void *ectx) {
    (void)u; (void)g;
    g_enum_calls++;
    if (d == 'A' && strcmp(rel, "IMPORT\\PCNNP") == 0) {
        z52_browse_raw_entry_t d1 = { "V33", "V33", 0u, 1u, 0u, 1u, 0u };
        z52_browse_raw_entry_t d2 = { "FAT32", "FAT32", 0u, 1u, 0u, 1u, 0u };
        z52_browse_raw_entry_t f1 = { "readme.txt", "README.TXT", 10u, 0u, 0u, 1u, 0u };
        emit(ectx, &d1); emit(ectx, &d2); emit(ectx, &f1);
        return Z52_ASSET_OK;
    }
    if (d == 'A' && strcmp(rel, "IMPORT\\PCNNP\\V33") == 0) {
        z52_browse_raw_entry_t f1 = { "FURSUIT_V33C.PCN", "FURSUIT.PCN", MOCK_Z8M1_SIZE, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t f2 = { "SLOT09.PCN", "SLOT09.PCN", MOCK_TOTAL, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t f3 = { "BAD_FP16.BIN", "BADFP16.BIN", MOCK_Z8M1_SIZE, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t f4 = { "notes.txt", "NOTES.TXT", 16u, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t f5 = { "._apple.bin", "._APPLE.BIN", 16u, 0u, 0u, 1u, 0u };
        emit(ectx, &f1); emit(ectx, &f2); emit(ectx, &f3); emit(ectx, &f4); emit(ectx, &f5);
        return Z52_ASSET_OK;
    }
    if (d == 'A' && strcmp(rel, "IMPORT\\PCNNP\\FAT32") == 0) {
        z52_browse_raw_entry_t f1 = { "VeryLongModelName.pcn", "SHORT~1.PCN", MOCK_Z8M1_SIZE, 0u, 0u, 1u, 0u };
        emit(ectx, &f1);
        return Z52_ASSET_OK;
    }
    if (d == 'B' && strcmp(rel, "IMPORT\\PCNNP") == 0) {
        z52_browse_raw_entry_t f1 = { "CARD_B.PCN", "CARD_B.PCN", MOCK_Z8M1_SIZE, 0u, 0u, 1u, 0u };
        emit(ectx, &f1);
        return Z52_ASSET_OK;
    }
    return Z52_ASSET_ERR_NOT_FOUND;
}
static const z52_browse_io_t k_bio = {
    .drive_count  = bio_dcnt,
    .drive_at     = bio_dat,
    .mount_gen    = bio_mgen,
    .read_cid     = bio_cid,
    .is_recording = bio_rec,
    .dir_exists   = bio_dexists,
    .enum_dir     = bio_enum,
};

static int send_evt(z52_view_stack_t *vs, uint32_t fw_evt, uint32_t live_gen) {
    const z52_view_frame_t *top = z52_view_current(vs);
    assert(top != NULL);
    z52_ui_action_t act;
    assert(z52_view_normalize_fw_event(fw_evt, 0, vs->domain, vs->session_gen, top->page_gen, vs->bound_mount_gen, &act));
    return z52_view_dispatch_event(vs, &act, live_gen);
}

static void init_xm6_dram_with_profile(int high_sens) {
    memset(g_xm6_mmu_buf, 0, sizeof(g_xm6_mmu_buf));
    memset(g_xm6_dram_buf, 0, sizeof(g_xm6_dram_buf));
    /* Map XM6 VA base 0x421F0000 (size 1 MB) -> g_xm6_dram_buf */
    put32(g_xm6_mmu_buf + 4u, 0x421F0000u);
    put64(g_xm6_mmu_buf + 8u, (uint64_t)(uintptr_t)g_xm6_dram_buf);
    uint16_t sz_mb = 1u;
    memcpy(g_xm6_mmu_buf + 0x10u, &sz_mb, 2u);

    const int16_t animal_hi[10]  = {820, 820, 680, 680, 680, 680, 820, 820, 680, 680};
    const int16_t animal_st[10]  = {941, 941, 801, 801, 801, 801, 941, 941, 801, 801};
    const uint32_t th_hi[3]      = {0x3E4CCCCDu, 0x3EB33333u, 0x3F266666u};
    const uint32_t th_st[3]      = {0x3E99999Au, 0x3F000000u, 0x3F4CCCCDu};
    const uint16_t veh = high_sens ? 850u : 981u;
    const uint16_t ref = high_sens ? 220u : 300u;
    const int16_t *ani = high_sens ? animal_hi : animal_st;
    const uint32_t *th = high_sens ? th_hi : th_st;

    uint64_t a_off = FW_XM6_ANIMAL_EFF_TH_VA - 0x421F0000u;
    uint64_t v_off = FW_XM6_VEHICLE_EFF_TH_VA - 0x421F0000u;
    for (uint32_t c = 0u; c < 2u; c++) {
        uint64_t delta = c ? FW_XM6_CLONE_DELTA : 0u;
        for (uint32_t i = 0u; i < 10u; i++) {
            uint16_t av = (uint16_t)ani[i];
            memcpy(g_xm6_dram_buf + a_off + delta + 2u * i, &av, 2u);
            memcpy(g_xm6_dram_buf + a_off + delta + 20u + 2u * i, &ref, 2u);
        }
        for (uint32_t i = 0u; i < 8u; i++) {
            memcpy(g_xm6_dram_buf + v_off + delta + 2u * i, &veh, 2u);
            memcpy(g_xm6_dram_buf + v_off + delta + 16u + 2u * i, &ref, 2u);
        }
        for (uint32_t i = 0u; i < 3u; i++) {
            put32(g_xm6_dram_buf + a_off + delta + 40u + 4u * i, th[i]);
            put32(g_xm6_dram_buf + v_off + delta + 32u + 4u * i, th[i]);
        }
    }
}

static void host_bump_service_calls(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ipu_service_enter(st);
    z52_pcnnp_ipu_service_exit(st);
}

int main(void) {
    init_stock_rom_and_models();
    char pbuf[132];
    char vbuf[64];

    /* 1. Strict root-confined path builder (root, subdir, traversal, truncation, >127 B) */
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "SLOT09.PCN") == 1u);
    assert(strcmp(pbuf, "A:\\IMPORT\\PCNNP\\SLOT09.PCN") == 0);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'a', "v33/cats/model.pcn") == 1u);
    assert(strcmp(pbuf, "A:\\IMPORT\\PCNNP\\v33\\cats\\model.pcn") == 0);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'C', "SLOT09.PCN") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "..\\WL.PATCH") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "V33\\..\\WL.PATCH") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', ".\\SLOT09.PCN") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "\\IMPORT\\PCNNP\\SLOT09.PCN") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "A:\\IMPORT\\PCNNP\\SLOT09.PCN") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "V33\\") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "V33\\\\SLOT09.PCN") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, 20u, 'A', "V33\\FURSUIT_V33C.PCN") == 0u); /* No truncation */
    char too_long[125];
    memset(too_long, 'X', 120u); too_long[120] = '\0';
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', too_long) == 0u); /* > 127 B rel */

    /* 2. FilePickerWidget browsing IMPORT\PCNNP on live online drives */
    z52_ui_mem_t *mem = z52_ui_mem();
    assert(z52_ui_mem_init(mem, g_pool_raw, 32768u, 16384u, 16384u) == Z52_UI_MEM_OK);
    z52_view_stack_t *vs = z52_ui_view_stack();

    static const z52_widget_info_viewer_t k_pcnnp_err_cfg = {
        .title        = {"模型加载失败", "Model Load Failed"},
        .body_zh      = NULL,
        .body_en      = NULL,
        .get_text     = z52_pcnnp_error_detail,
        .max_line_px  = 980u,
        .max_line_u16 = 38u,
    };
    static const z52_page_binding_t k_pcnnp_err_bind = {
        &k_z52_widget_info_viewer_page.base, &k_pcnnp_err_cfg, 1u, 102u, Z52_NAV_STAY,
        Z52_BIND_F_USES_UI_POOL, 0u
    };
    static const z52_widget_file_picker_t k_pcnnp_fp = {
        .title            = {"加载SD模型", "Load SD Model"},
        .dir              = "IMPORT\\PCNNP",
        .ext_filter       = ".pcn;.bin",
        .fixed_first_item = {"内置默认", "Stock (ROM)"},
        .on_file_picked   = z52_pcnnp_model_on_pick,
        .next_binding     = &k_pcnnp_err_bind,
        .browse_io        = &k_bio,
    };
    static const z52_page_binding_t k_pcnnp_fp_bind = {
        &k_z52_widget_file_picker_page.base, &k_pcnnp_fp, 1u, 101u, Z52_NAV_POP,
        Z52_BIND_F_CARD_BOUND | Z52_BIND_F_USES_UI_POOL, 0u
    };

    /* 2a. Navigate root -> V33/ -> pick FURSUIT_V33C.PCN (Z8M1 CRC OK) */
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    assert(vs->bound_drive == 'A' && vs->bound_mount_gen == 1u);
    z52_ui_view_snapshot_t snap;
    char rbuf[96];
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    /* Row 0 = Stock (ROM), Row 1 = FAT32/, Row 2 = V33/ */
    assert(snap.row_count == 3u);
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 0u, FW_LANG_EN, rbuf, sizeof(rbuf), snap.row_cfg), "Stock (ROM)") == 0);
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 2u, FW_LANG_EN, rbuf, sizeof(rbuf), snap.row_cfg), "V33/") == 0);

    vs->frames[0].row = 2u; /* Enter V33/ */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 1u);
    /* Multi-extension ".pcn;.bin": Row 0="..", Row 1=BAD_FP16.BIN, Row 2=FURSUIT_V33C.PCN, Row 3=SLOT09.PCN (.txt & ._apple.bin filtered out!) */
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert(snap.row_count == 4u);
    vs->frames[0].row = 2u; /* FURSUIT_V33C.PCN */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CLOSED);
    assert(vs->depth == 0u && z52_ui_mem_page_used(mem) == 0u);

    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    assert(st->last_error == Z52_PCNNP_ERR_OK);
    assert(st->sd_slot == 9u);
    assert(st->sd_format_mask == (1u << 9u));
    assert(st->sd_crc_mask == (1u << 9u));
    assert(st->ipu.live_mask == (1u << 9u));
    assert(st->ipu.commit_count == 1u);
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_z8m1_file + Z52_PCNNP_Z8M1_HEADER_SIZE, MOCK_PAYLOAD) == 0);
    assert(z52_staging_owner_load() == Z52_STAGE_OWNER_NONE);
    assert(strcmp(g_last_opened_path, "A:\\IMPORT\\PCNNP\\V33\\FURSUIT_V33C.PCN") == 0);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "") == 0);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_ZH, vbuf, sizeof(vbuf)), "") == 0);

    /* 2b. Overwrite confirmation when target slot is ALREADY live:
     * (1) Picking BAD_FP16.BIN while Slot 9 is live -> confirm -> YES pushes pcnnp_af_err InfoViewer via Z52_NAV_PUSH (0 recursive_blocks)!
     * (2) Picking SLOT09.PCN -> cancel (BACK) leaves Slot 9 live; confirm (OK) replaces Slot 9 with stock ROM! */
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_ZH);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    vs->frames[0].row = 2u; /* V33/ */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    vs->frames[0].row = 1u; /* BAD_FP16.BIN (valid Z8M1 header targeting live Slot 9 -> triggers confirm!) */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_CONFIRM);
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->recursive_blocks == 0u && vs->depth == 2u);
    assert((const z52_page_binding_t *)(uintptr_t)vs->frames[1].binding_va == &k_pcnnp_err_bind);
    assert(st->last_error == Z52_PCNNP_ERR_FP16_INVALID && st->ipu.live_mask == (1u << 9u));
    /* BACK pops InfoViewer cleanly back to FilePickerWidget at depth 1 */
    assert(send_evt(vs, Z52_FW_EVT_BACK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 1u && (const z52_page_binding_t *)(uintptr_t)vs->frames[0].binding_va == &k_pcnnp_fp_bind);
    /* P1 #4 regression: overwrite probe STILL works even when selected_rel_path[0] == '\0'! */
    z52_pcnnp_ram()->selected_rel_path[0] = '\0';
    vs->frames[0].row = 3u; /* SLOT09.PCN (targets live Slot 9 -> triggers overwrite confirm!) */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_CONFIRM);
    assert(st->ipu.live_mask == (1u << 9u)); /* Still live before user confirms */
    /* Cancel confirm with BACK -> stays on FilePicker, zero overwrite */
    assert(send_evt(vs, Z52_FW_EVT_BACK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && st->ipu.live_mask == (1u << 9u));
    /* Pick again and confirm with OK -> executes overwrite & closes */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_CONFIRM);
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CLOSED);
    assert(st->last_error == Z52_PCNNP_ERR_OK);
    assert(st->sd_stock_mask == (1u << 9u));
    assert(st->ipu.live_mask == 0u);
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_stock_rom_slot9 + MOCK_HDR_END, MOCK_PAYLOAD) == 0);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_ZH, vbuf, sizeof(vbuf)), "S09(同内置)") == 0);

    /* 2c. FAT32 8.3 SFN fallback when LFN stat fails on same locked volume */
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    vs->frames[0].row = 1u; /* FAT32/ */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    vs->frames[0].row = 1u; /* VeryLongModelName.pcn -> SFN SHORT~1.PCN */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CLOSED);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->sd_crc_mask == (1u << 9u));
    assert(st->ipu.live_mask == (1u << 9u));
    assert(strcmp(g_last_opened_path, "A:\\IMPORT\\PCNNP\\FAT32\\SHORT~1.PCN") == 0);

    /* 2d. Fixed first item 'Stock (ROM)' (ref == NULL) triggers gated ROM rollback cleanly */
    uint32_t rb_before = st->ipu.rollback_count;
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_ZH);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    vs->frames[0].row = 0u; /* Stock (ROM) */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CLOSED);
    assert(st->sd_finished == 0u && st->sd_format_mask == 0u && st->last_error == 0u);
    assert(st->ipu.live_mask == 0u && st->ipu.rollback_count == rb_before + 1u);
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_stock_rom_slot9 + MOCK_HDR_END, MOCK_PAYLOAD) == 0);
    assert(z52_pcnnp_ram()->selected_rel_path[0] == '\0');
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "") == 0);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_ZH, vbuf, sizeof(vbuf)), "") == 0);

    /* 3. Recording gate: FilePicker does 0 SD enum & on_pick rejects without spawning worker */
    g_rec_active_word = 2u;
    uint32_t enum_before = g_enum_calls;
    uint32_t spawns_before = g_worker_spawn_calls;
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    assert(g_enum_calls == enum_before);
    assert(z52_view_current(vs)->item_count == 1u); /* Only fixed Stock (ROM) row */
    assert(z52_view_pop(vs) == Z52_VIEW_OK);

    z52_file_ref_t valid_ref;
    memset(&valid_ref, 0, sizeof(valid_ref));
    valid_ref.drive = 'A';
    valid_ref.mount_gen = 1u;
    strcpy(valid_ref.root_dir, "IMPORT\\PCNNP");
    strcpy(valid_ref.rel_path, "V33\\FURSUIT_V33C.PCN");
    strcpy(valid_ref.display_name, "FURSUIT_V33C.PCN");
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_RECORDING && st->sd_rec_skips == 1u);
    assert(g_worker_spawn_calls == spawns_before);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "REC") == 0);
    g_rec_active_word = 0u;

    /* 4. Unmounted cards, Card B fallback, stale mount_gen, wrong root, dir, and traversal rejections */
    spawns_before = g_worker_spawn_calls;

    /* 4a. All cards unmounted -> FilePicker shows only Stock (ROM) without enumerating */
    g_gen_a = 2u; g_gen_b = 2u;
    enum_before = g_enum_calls;
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    assert(g_enum_calls == enum_before);
    assert(z52_view_current(vs)->item_count == 1u);
    assert(z52_view_pop(vs) == Z52_VIEW_OK);

    /* 4b. Card A ejected & Card B online -> explicit pick from Card B works without reboot! */
    g_gen_b = 3u;
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    assert(vs->bound_drive == 'B' && vs->bound_mount_gen == 3u);
    vs->frames[0].row = 1u; /* CARD_B.PCN */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_b) == Z52_VIEW_EVT_CLOSED);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->sd_drive == 'B' && st->sd_mount_gen == 3u);
    assert(st->ipu.live_mask == (1u << 9u));
    assert(strcmp(g_last_opened_path, "B:\\IMPORT\\PCNNP\\CARD_B.PCN") == 0);
    /* Restore ROM & put Card A back online at gen=1 for remaining checks */
    (void)z52_pcnnp_model_on_pick(0u, NULL, NULL);
    assert(st->ipu.live_mask == 0u);
    g_gen_a = 1u; g_gen_b = 1u;
    spawns_before = g_worker_spawn_calls;

    /* 4c. Stale mount_gen FileRef rejected */
    z52_file_ref_t bad_ref = valid_ref;
    bad_ref.mount_gen = 3u;
    (void)z52_pcnnp_model_on_pick(1u, &bad_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_STALE_MOUNT && g_worker_spawn_calls == spawns_before);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Card Changed") == 0);

    /* 4d. Traversal & wrong root_dir & directory flag rejected without touching FS */
    bad_ref = valid_ref;
    strcpy(bad_ref.rel_path, "..\\WL.PATCH");
    (void)z52_pcnnp_model_on_pick(1u, &bad_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_IO_FAIL && g_worker_spawn_calls == spawns_before);
    assert(z52_pcnnp_ram()->selected_rel_path[0] == '\0');
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Invalid") == 0);

    bad_ref = valid_ref;
    strcpy(bad_ref.root_dir, "IMPORT\\PHOTO");
    (void)z52_pcnnp_model_on_pick(1u, &bad_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_IO_FAIL && g_worker_spawn_calls == spawns_before);

    bad_ref = valid_ref;
    bad_ref.flags = Z52_FREF_F_DIR;
    (void)z52_pcnnp_model_on_pick(1u, &bad_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_IO_FAIL && g_worker_spawn_calls == spawns_before);

    /* 5. QSD2 subdirectory matching & 48 B boundary + generation invalidation */
    volatile z52_qemu_vfs_t *vfs = z52_qemu_vfs();
    memset((void *)vfs, 0, sizeof(*vfs));
    vfs->magic = Z52_QEMU_VFS_MAGIC;
    vfs->generation = 5u;
    vfs->count = 2u;
    vfs->entries[0].payload_va = (uint64_t)(uintptr_t)g_z8m1_file;
    vfs->entries[0].payload_size = MOCK_Z8M1_SIZE;
    vfs->entries[0].flags = Z52_QEMU_VFS_FLAG_VALID;
    strcpy((char *)vfs->entries[0].rel_path, "IMPORT/PCNNP/SUB/FUR.PCN");
    vfs->entries[1].payload_va = (uint64_t)(uintptr_t)g_stock_file;
    vfs->entries[1].payload_size = MOCK_TOTAL;
    vfs->entries[1].flags = Z52_QEMU_VFS_FLAG_VALID;
    strcpy((char *)vfs->entries[1].rel_path, "Q:\\IMPORT\\PCNNP\\SUB\\SLOT09.PCN");

    g_gen_q = (vfs->generation << 1) | 1u;
    z52_file_ref_t q_ref;
    memset(&q_ref, 0, sizeof(q_ref));
    q_ref.drive = 'Q';
    q_ref.mount_gen = g_gen_q;
    strcpy(q_ref.root_dir, "IMPORT\\PCNNP");
    strcpy(q_ref.rel_path, "SUB\\FUR.PCN");
    strcpy(q_ref.display_name, "FUR.PCN");
    (void)z52_pcnnp_model_on_pick(1u, &q_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->sd_crc_mask == (1u << 9u));

    /* QSD2 path >= 48 B fails cleanly without prefix match or OOB */
    strcpy(q_ref.rel_path, "SUB\\VERY_LONG_SUBDIR_NAME_THAT_EXCEEDS_QSD2_48B_LIMIT.PCN");
    (void)z52_pcnnp_model_on_pick(1u, &q_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_IO_FAIL && st->sd_format_mask == 0u);

    /* QSD2 generation bump immediately invalidates previously verified state */
    strcpy(q_ref.rel_path, "SUB\\SLOT09.PCN");
    strcpy(q_ref.display_name, "SLOT09.PCN");
    (void)z52_pcnnp_model_on_pick(1u, &q_ref, Z52_FP_PICK_CONFIRMED);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->sd_stock_mask == (1u << 9u));
    g_gen_q += 2u;
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Card Changed") == 0);
    g_gen_q = 0u;

    /* 6. Async request cancellation while worker is queued/running */
    g_gen_a = 1u;
    g_worker_auto_run = 0;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->sd_busy == Z52_PCNNP_QUEUED);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Loading") == 0);
    /* Cancel via Stock (ROM) while worker hasn't run yet -> bumps sd_request, clears path */
    __atomic_store_n(&st->sd_busy, Z52_PCNNP_RUNNING, __ATOMIC_RELEASE);
    (void)z52_pcnnp_model_on_pick(0u, NULL, NULL);
    assert(z52_pcnnp_ram()->selected_rel_path[0] == '\0');
    /* Re-queue and bump sd_request before worker consumes -> Z52_PCNNP_ERR_CANCELLED */
    __atomic_store_n(&st->sd_busy, 0u, __ATOMIC_RELEASE);
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->sd_busy == Z52_PCNNP_QUEUED);
    __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
    z52_pcnnp_scan_pending();
    assert(st->sd_busy == 0u && st->last_error == Z52_PCNNP_ERR_CANCELLED);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Cancel") == 0);
    g_worker_auto_run = 1;

    /* 7. Warm wakeup recovery: patch RAM zeroed while XM6 DRAM retains HIGH_SENS + SNOR=HIGH_SENS */
    init_xm6_dram_with_profile(1);
    g_persisted_mode = Z52_PCNNP_MODE_HIGH_SENS;
    memset(g_pcnnp_ram_buf, 0, sizeof(g_pcnnp_ram_buf));
    z52_pcnnp_tick();
    assert(st->magic == Z52_PCNNP_MAGIC && st->version == Z52_PCNNP_VERSION);
    assert(st->mode == Z52_PCNNP_MODE_HIGH_SENS && st->applied_mode == Z52_PCNNP_MODE_HIGH_SENS);
    assert(st->xm6_foreign == 0u && st->xm6_backup_ready == 1u);
    assert(st->sd_finished == 0u && z52_pcnnp_ram()->selected_rel_path[0] == '\0');
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "") == 0);
    assert(strcmp(z52_pcnnp_slots_summary(FW_LANG_EN, vbuf, sizeof(vbuf)), "All ROM") == 0);
    assert(z52_pcnnp_has_live() == 0u);
    assert(z52_pcnnp_slot_is_stock_9() == 1u);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_EN, vbuf, sizeof(vbuf)), "ROM") == 0);

    /* Post-wakeup pick on new mount_gen succeeds cleanly */
    g_gen_a = 5u;
    valid_ref.mount_gen = 5u;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->sd_crc_mask == (1u << 9u));
    assert(st->ipu.live_mask == (1u << 9u));
    assert(z52_pcnnp_has_live() == 1u && z52_pcnnp_slot_is_stock_9() == 0u);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_EN, vbuf, sizeof(vbuf)), "FURSUIT_V33C") == 0);
    assert(strcmp(z52_pcnnp_slots_summary(FW_LANG_EN, vbuf, sizeof(vbuf)), "1/10 Custom") == 0);
    assert(strcmp(z52_pcnnp_restore_all_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "1 slot") == 0);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "") == 0);
    assert(strcmp(z52_pcnnp_short_label(Z52_PCNNP_MODE_HIGH_SENS), "HI+1") == 0);
    uint32_t commits_after_load = st->ipu.commit_count;

    /* 8. Overwrite confirm triggered when picking live slot; confirmed pick hits fast No-op */
    z52_view_result_t ow = z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(ow.op == Z52_VIEW_RES_BEGIN_CONFIRM && ow.param == 9u);
    assert(strcmp(z52_ui_confirm_get_prompt(), "Overwrite S09 model?") == 0);
    z52_view_result_t ow_ok = z52_pcnnp_model_on_pick(1u, &valid_ref, Z52_FP_PICK_CONFIRMED);
    assert(ow_ok.op == Z52_VIEW_RES_POP);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->ipu.commit_count == commits_after_load);

    /* 9. Conservative hot-eject auto-rollback + reinsert (NO auto-reload) + explicit re-pick WITHOUT reboot */
    g_gen_a = 6u; /* Ejected */
    z52_pcnnp_tick();
    assert(st->ipu.rollback_pending == 1u && st->ipu.rollback_reason == Z52_PCNNP_ERR_STALE_MOUNT);
    z52_pcnnp_scan_pending();
    assert(st->ipu.rollback_pending == 0u && st->ipu.live_mask == 0u);
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_stock_rom_slot9 + MOCK_HDR_END, MOCK_PAYLOAD) == 0);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Card Changed") == 0);

    /* Reinsert Card A at mount_gen=7: MUST NOT auto-reload, but explicit FilePicker re-pick succeeds! */
    g_gen_a = 7u;
    z52_pcnnp_tick();
    assert(st->ipu.live_mask == 0u);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Card Changed") == 0);
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    assert(vs->bound_drive == 'A' && vs->bound_mount_gen == 7u);
    vs->frames[0].row = 2u; /* V33/ */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    vs->frames[0].row = 2u; /* FURSUIT_V33C.PCN */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CLOSED);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->ipu.live_mask == (1u << 9u));
    assert(st->sd_drive == 'A' && st->sd_mount_gen == 7u);
    (void)z52_pcnnp_model_on_pick(0u, NULL, NULL);
    assert(st->ipu.live_mask == 0u);

    /* 10. Shared staging pool contention with PTP FS returns STAGING_BUSY */
    valid_ref.mount_gen = 7u;
    assert(z52_staging_try_acquire(Z52_STAGE_OWNER_PTP_FS) == 1);
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_STAGING_BUSY && st->ipu.live_mask == 0u);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Stage Busy") == 0);
    z52_staging_release(Z52_STAGE_OWNER_PTP_FS);

    /* 11. Bad FP16 candidate (valid CRC, contains NaN) pushes error detail popup before closing IPU gate */
    z52_file_ref_t fp16_ref = valid_ref;
    strcpy(fp16_ref.rel_path, "V33\\BAD_FP16.PCN");
    strcpy(fp16_ref.display_name, "BAD_FP16.PCN");
    z52_view_result_t err_res = z52_pcnnp_model_on_pick(1u, &fp16_ref, NULL);
    assert(err_res.op == Z52_VIEW_RES_PUSH);
    assert(st->last_error == Z52_PCNNP_ERR_FP16_INVALID && st->ipu.live_mask == 0u);
    assert(st->ipu.last_fail_offset == 20u);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "S09 (FP16)") == 0);
    char ebuf[256];
    const char *ed = z52_pcnnp_error_detail(FW_LANG_EN, ebuf, sizeof(ebuf));
    assert(strstr(ed, "BAD_FP16.PCN") != NULL && strstr(ed, "Invalid FP16") != NULL);

    /* 12. IPU admission hooks (Slots 80..85): ready_acq/probe, take, post, submit, complete */
    uint64_t r[8] = {0};
    r[0] = 1ULL; z52_pcnnp_ipu_ready_acq_after(r);
    assert(r[0] == 1ULL && st->ipu.gate_word == 1u);
    r[0] = 1ULL; z52_pcnnp_ipu_ready_probe_after(r);
    assert(r[0] == 1ULL && st->ipu.gate_word == 1u); /* Probe never reserves */
    r[0] = 0ULL; z52_pcnnp_ipu_take_after(r);
    assert(st->ipu.gate_word == 0u); /* NULL take releases reservation */
    r[0] = 1ULL; z52_pcnnp_ipu_ready_acq_after(r);
    assert(st->ipu.gate_word == 1u);
    z52_pcnnp_ipu_post_after(r);
    assert(st->ipu.gate_word == 0u);
    /* Submit & complete tracking on service node #3 and driver node #5 */
    uint64_t svc3 = (uint64_t)(uintptr_t)(g_mock_svc_nodes + 3u * 0x48u);
    uint64_t drv5 = (uint64_t)(uintptr_t)(g_mock_drv_nodes + 5u * 0x38u);
    put64(g_mock_drv_nodes + 5u * 0x38u + 48u, svc3);
    r[0] = 0ULL; r[3] = svc3; z52_pcnnp_ipu_submit_after(r);
    assert(st->ipu.pending_mask == (1u << 3u) && st->ipu.submits == 1u && st->ipu.inflight_peak == 1u);
    r[0] = drv5; z52_pcnnp_ipu_complete_before(r);
    z52_pcnnp_ipu_complete_after(r);
    assert(st->ipu.pending_mask == 0u && st->ipu.completes == 1u);
    assert(st->ipu.observer_gap == 0u);

    /* 13. Busy IPU queue returns IPU_BUSY cleanly and reopens admission */
    g_host_queues_diag = (1u << 4);
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_IPU_BUSY);
    assert((st->ipu.gate_word & Z52_IPU_GATE_CLOSED) == 0u);
    assert(st->ipu.quiet_diag != 0u);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "IPU Busy") == 0);
    g_host_queues_diag = 0u;

    /* 14. Readback fault injection -> automatic closed-gate ROM rollback + gate reopened */
    g_host_corrupt_write = 1;
    uint32_t rb_cnt = st->ipu.rollback_count;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    g_host_corrupt_write = 0;
    assert(st->last_error == Z52_PCNNP_ERR_READBACK_FAIL);
    assert(st->ipu.rollback_count == rb_cnt + 1u);
    assert(st->ipu.live_mask == 0u && st->ipu.fault_isolated == 0u);
    assert((st->ipu.gate_word & Z52_IPU_GATE_CLOSED) == 0u);
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_stock_rom_slot9 + MOCK_HDR_END, MOCK_PAYLOAD) == 0);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Rolled Back") == 0);

    /* 14b. Unaligned tail-byte corruption (last byte of payload) caught with exact last_fail_offset */
    g_host_corrupt_tail = 1;
    rb_cnt = st->ipu.rollback_count;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    g_host_corrupt_tail = 0;
    assert(st->last_error == Z52_PCNNP_ERR_READBACK_FAIL);
    assert(st->ipu.last_fail_offset == MOCK_PAYLOAD - 1u);
    assert(st->ipu.rollback_count == rb_cnt + 1u && st->ipu.live_mask == 0u);
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_stock_rom_slot9 + MOCK_HDR_END, MOCK_PAYLOAD) == 0);

    /* 14c. P0-2: z52_pcnnp_ipu_retire_if_gapped() while CLOSED MUST NOT reopen gate */
    st->ipu.observer_gap = 1u;
    st->ipu.gate_word = Z52_IPU_GATE_CLOSED;
    z52_pcnnp_ipu_retire_if_gapped(st);
    assert(st->ipu.gate_word == Z52_IPU_GATE_CLOSED);
    /* Once OPEN, retire_if_gapped cleanly transitions to RETIRED */
    st->ipu.gate_word = 0u;
    z52_pcnnp_ipu_retire_if_gapped(st);
    assert(st->ipu.gate_word == Z52_IPU_GATE_RETIRED);
    st->ipu.observer_gap = 0u;
    st->ipu.gate_word = 0u;

    /* 14d. P0-3: Pre-drain dma_hits bump before commit MUST NOT trigger false FAULT_ISOLATED */
    uint64_t dma_r[4] = { 0ULL, (uint64_t)(uintptr_t)g_nc_slot9, 0ULL, 64ULL };
    z52_pcnnp_dma_obs_before(dma_r);
    assert(st->ipu.dma_hits == 1u && st->ipu.observer_gap == 0u);
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->ipu.live_mask == (1u << 9u));
    z52_pcnnp_tick();
    assert(st->ipu.fault_isolated == 0u && st->ipu.live_mask == (1u << 9u));

    /* 14e. P2-1 + Plan B: Multi-slot UI check & single-slot rollback leaves other live slots intact */
    st->sd_slot = 0u;
    st->sd_stock_mask = 1u;
    strcpy(z52_pcnnp_ram()->selected_name, "SLOT00.PCN");
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "S00 (Stock)") == 0);
    assert(z52_pcnnp_slot_is_stock_9() == 0u);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_EN, vbuf, sizeof(vbuf)), "FURSUIT_V33C") == 0);
    /* Simulate a second live slot on Card B (Slot 2) coexisting with Slot 9 on Card A */
    g_gen_b = 3u;
    strcpy(z52_pcnnp_ram()->slot_name[2], "CUSTOM_S02");
    z52_pcnnp_ram()->slot_vol[2] = z52_pcnnp_pack_vol('B', 3u);
    st->ipu.live_mask |= (1u << 2u);
    assert(strcmp(z52_pcnnp_slots_summary(FW_LANG_EN, vbuf, sizeof(vbuf)), "2/10 Custom") == 0);
    assert(strcmp(z52_pcnnp_short_label(Z52_PCNNP_MODE_STOCK), "STD+2") == 0);
    /* Per-slot hot-eject test: ejecting Card A rolls back ONLY Slot 9, leaving Card B Slot 2 live! */
    uint32_t saved_gen_a = g_gen_a;
    g_gen_a = saved_gen_a + 1u;
    z52_pcnnp_tick();
    assert((z52_pcnnp_ram()->rollback_slot_mask & (1u << 9u)) != 0u);
    assert((z52_pcnnp_ram()->rollback_slot_mask & (1u << 2u)) == 0u);
    z52_pcnnp_scan_pending();
    assert(st->ipu.live_mask == (1u << 2u));
    assert(z52_pcnnp_slot_is_stock_9() == 1u && z52_pcnnp_slot_is_stock_2() == 0u);
    assert(strcmp(z52_pcnnp_slot_value_2(FW_LANG_EN, vbuf, sizeof(vbuf)), "CUSTOM_S02") == 0);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_EN, vbuf, sizeof(vbuf)), "ROM") == 0);
    g_gen_a = saved_gen_a;
    /* Re-load Slot 9 on Card A, then verify manual single-slot restore of Slot 9 preserves Slot 2 */
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->ipu.live_mask == ((1u << 9u) | (1u << 2u)));
    st->sd_slot = 9u;
    assert(z52_pcnnp_slot_restore_9() == Z52_COMMIT_OK);
    assert(st->ipu.live_mask == (1u << 2u));
    assert(z52_pcnnp_slot_is_stock_9() == 1u && z52_pcnnp_slot_is_stock_2() == 0u);
    assert(strcmp(z52_pcnnp_slot_value_2(FW_LANG_EN, vbuf, sizeof(vbuf)), "CUSTOM_S02") == 0);
    assert(strcmp(z52_pcnnp_slot_value_9(FW_LANG_EN, vbuf, sizeof(vbuf)), "ROM") == 0);
    /* Clean up synthetic Slot 2 bit before next scenarios */
    st->ipu.live_mask = 0u;
    z52_pcnnp_ram()->slot_name[2][0] = '\0';
    z52_pcnnp_ram()->slot_vol[2] = 0ULL;
    g_gen_b = 1u;

    /* 14f. P1-2: Cancellation mid-write rolls back cleanly (never leaves cancelled weights live) */
    g_host_sd_req_ptr = &st->sd_request;
    g_host_cancel_mid_write = 1;
    rb_cnt = st->ipu.rollback_count;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_CANCELLED);
    assert(st->ipu.live_mask == 0u && st->ipu.rollback_count == rb_cnt + 1u);
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_stock_rom_slot9 + MOCK_HDR_END, MOCK_PAYLOAD) == 0);

    /* 14g. P1-6: Unsolicited ipu_service invocation mid-write (service_calls bump) rolls back */
    g_host_svc_bump_fn = host_bump_service_calls;
    g_host_svc_wakeup_mid_write = 1;
    rb_cnt = st->ipu.rollback_count;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_READBACK_FAIL);
    assert(st->ipu.live_mask == 0u && st->ipu.rollback_count == rb_cnt + 1u);
    assert(st->ipu.service_calls >= 1u);
    assert(memcmp(g_nc_slot9 + MOCK_HDR_END, g_stock_rom_slot9 + MOCK_HDR_END, MOCK_PAYLOAD) == 0);

    /* 14h. P1-3: Stale rollback_pending cleared on new valid pick (scan_pending does not wipe it) */
    st->ipu.rollback_pending = 1u;
    st->ipu.rollback_reason = Z52_PCNNP_ERR_STALE_MOUNT;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->ipu.live_mask == (1u << 9u));
    assert(st->ipu.rollback_pending == 0u);
    z52_pcnnp_scan_pending(); /* Must be a no-op, NOT wipe newly loaded Slot 9! */
    assert(st->ipu.live_mask == (1u << 9u) && st->last_error == Z52_PCNNP_ERR_OK);
    (void)z52_pcnnp_model_on_pick(0u, NULL, NULL);
    assert(st->ipu.live_mask == 0u);

    /* 15. Rollback fault injection -> FAULT_ISOLATED (gate stays CLOSED, future picks blocked) */
    g_host_corrupt_write = 1;
    g_host_corrupt_rollback = 1;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    g_host_corrupt_write = 0;
    g_host_corrupt_rollback = 0;
    assert(st->last_error == Z52_PCNNP_ERR_ROLLBACK_FAIL);
    assert(st->ipu.fault_isolated == 1u);
    assert((st->ipu.gate_word & Z52_IPU_GATE_CLOSED) != 0u);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "FAULT") == 0);
    assert(strcmp(z52_pcnnp_short_label(0u), "FAULT") == 0);
    /* Subsequent pick refused immediately with FAULT_ISOLATED */
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_FAULT_ISOLATED);

    printf("PCNNP_FILE_PICKER_INTEGRATION_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            (td_p / "fw_api.h").write_text(mock_fw_h, encoding="utf-8")
            (td_p / "z52_mem.h").write_text(mock_mem_h, encoding="utf-8")
            (td_p / "z52_pcnnp_addrs.h").write_text(mock_addrs_h, encoding="utf-8")
            (td_p / "z52_gate.h").write_text(mock_gate_h, encoding="utf-8")
            (td_p / "z52_settings.h").write_text(mock_settings_h, encoding="utf-8")
            (td_p / "z52_rtos.h").write_text(mock_rtos_h, encoding="utf-8")
            (td_p / "z52_memory_map_gen.h").write_text(
                "#pragma once\n"
                "#include <stdint.h>\n"
                "extern uint8_t g_sd_staging_buf[0x2000];\n"
                "#define Z52_SD_STAGING_VA   ((uint64_t)(uintptr_t)g_sd_staging_buf)\n"
                "#define Z52_SD_STAGING_SIZE 0x2000u\n",
                encoding="utf-8",
            )
            src = td_p / "test_pcnnp_fp.c"
            src.write_text(harness, encoding="utf-8")
            res = compile_and_run_host_c(
                self,
                [
                    ROOT / "runtime" / "services" / "z52_crc32.c",
                    ROOT / "runtime" / "services" / "z52_str.c",
                    ROOT / "runtime" / "services" / "z52_file_browse.c",
                    ROOT / "runtime" / "ui" / "z52_ui_memory.c",
                    ROOT / "runtime" / "ui" / "z52_view_stack.c",
                    ROOT / "runtime" / "ui" / "z52_widgets.c",
                    ROOT / "runtime" / "ui" / "widgets" / "confirm.c",
                    ROOT / "runtime" / "ui" / "widgets" / "file_picker.c",
                    ROOT / "runtime" / "ui" / "widgets" / "info_viewer.c",
                    ROOT / "runtime" / "ui" / "z52_ui_kit.c",
                    FEAT_DIR / "pcnnp_validate.c",
                    FEAT_DIR / "pcnnp_ipu_gate.c",
                    FEAT_DIR / "pcnnp_af.c",
                    src,
                ],
                include_dirs=[td_p, FEAT_DIR, *RUNTIME_INCLUDE_DIRS],
                extra_flags=("-DZ52_I18N_HOST_TEST", "-DZ52_FILE_BROWSE_HOST_STANDALONE", "-DZ52_PCNNP_HOST_SIM"),
                work_dir=td_p,
                ram_slots=mock_ram_slots_h,
                include_runtime=False,
                include_fw=False,
                exe_name="test_pcnnp_fp_integration",
            )
            self.assertIn("PCNNP_FILE_PICKER_INTEGRATION_OK", res.stdout)


if __name__ == "__main__":
    unittest.main()
