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
        self.assertTrue(feat.debug_only)
        self.assertEqual(feat.ram_bytes, 5952)
        self.assertEqual(feat.ram_align, 64)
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
        self.assertEqual(len(widget.rows), 2)
        sens_row, model_row = widget.rows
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
        self.assertEqual(len(widget.short_options), 4)
        self.assertEqual(widget.get_short_label_fn, "z52_pcnnp_short_label")

        self.assertEqual(len(items[0].subpages), 1)
        sp = items[0].subpages[0]
        self.assertIsInstance(sp, SubPageSpec)
        self.assertEqual(sp.id, "pcnnp_af_model")
        self.assertEqual(sp.title, Text("SD模型", "SD Model"))
        self.assertTrue(sp.uses_ui_pool)
        self.assertIsInstance(sp.widget, FilePickerWidget)
        self.assertEqual(sp.widget.root_dir, "Z52\\PCNNP")
        self.assertEqual(sp.widget.extensions, (".pcn",))
        self.assertEqual(sp.widget.fixed_first_item, Text("内置默认", "Stock (ROM)"))
        self.assertEqual(sp.widget.on_pick_fn, "z52_pcnnp_model_on_pick")
        self.assertEqual(sp.widget.get_drive_fn, "z52_pcnnp_patch_drive")

        specs = feat.hooks()
        self.assertEqual(len(specs), 6)
        self.assertEqual(len({s.target_va for s in specs}), 3)
        debug_ids = {s.id for s in slots_for_profile("debug")}
        for s in specs:
            self.assertIn(s.stage, ("before", "after"))
            self.assertEqual(s.kind, "bl")
            self.assertEqual(s.target_va & 3, 0)
            self.assertIn(s.target_va, LOADER_SLOT_BY_VA)
            slot, site = LOADER_SLOT_BY_VA[s.target_va]
            self.assertIn(slot.id, debug_ids)
            self.assertEqual(site.orig_callee, s.orig_callee)

    def test_release_loader_zero_drift_and_debug_gating(self) -> None:
        rel_slots = slots_for_profile("release")
        dbg_slots = slots_for_profile("debug")

        self.assertEqual(len(rel_slots), 62)
        self.assertEqual(sum(len(s.sites) for s in rel_slots), 109)

        rel_ids = {s.id for s in rel_slots}
        dbg_ids = {s.id for s in dbg_slots}
        for sid in (78, 79):
            self.assertNotIn(sid, rel_ids)
            self.assertIn(sid, dbg_ids)

        with self.assertRaisesRegex(
            ValueError, "Release build rejects debug_only feature"
        ):
            plan_build(["gate", "pcnnp_af"], mode="static", profile="release")
        with self.assertRaisesRegex(
            ValueError, "Release build rejects debug_only feature"
        ):
            plan_build(["gate", "pcnnp_af"], mode="dynamic", profile="release")

        # On-demand read-only FilePicker linking: links z52_file_browse.c + file_picker.c +
        # file_browse RAM slot ONLY, NEVER z52_asset_svc.c / asset_mgr.c / z52_card_cfg.c.
        for mode in ("dynamic", "static"):
            plan = plan_build(["gate", "pcnnp_af"], mode=mode, profile="debug")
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
            self.assertEqual(plan.menus[0].max_depth, 2)
            self.assertIn("file_picker", plan.menus[0].reachable_kinds)
            self.assertNotIn("asset_manager", plan.menus[0].reachable_kinds)

    def test_stock_rom_hooks_descriptors_and_xm6_tables(self) -> None:
        if not STOCK_MAIN_BI.exists():
            self.skipTest("local C1.20 image unavailable")

        im = Image(STOCK_MAIN_BI.read_bytes()[:-2])
        feat = PcnnpAfFeature()

        # 1. Verify all 3 physical hook sites encode exact AArch64 BL to orig_callee
        checked_sites: set[int] = set()
        for spec in feat.hooks():
            if spec.target_va in checked_sites:
                continue
            checked_sites.add(spec.target_va)
            insn = im.u32(spec.target_va)
            self.assertEqual(insn >> 26, 0x25, f"Expected BL at {spec.target_va:#x}")
            imm26 = insn & 0x03FFFFFF
            if imm26 & 0x02000000:
                imm26 -= 0x04000000
            self.assertEqual(
                spec.target_va + (imm26 << 2),
                spec.orig_callee,
                f"BL target mismatch at {spec.target_va:#x}",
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
                require_text=True,
            )
            self.assertNotIn("z52_fs_dcache_inv", undef_by_src["pcnnp_af.c"])
            self.assertNotIn("fw_dcache_inv", undef_by_src["pcnnp_af.c"])
            self.assertNotIn("z52_fs_list_dir", undef_by_src["pcnnp_af.c"])
            self.assertIn("z52_crc32_update", undef_by_src["pcnnp_af.c"])
            self.assertIn("z52_crc32", undef_by_src["pcnnp_validate.c"])

            # Verify dc civac emission and bounded AArch64 stack frames (< 1 KiB) directly
            # on the compiled AArch64 objects (works even in worktrees without local/ ROMs).
            objdump = shutil.which("llvm-objdump-21") or shutil.which("llvm-objdump")
            if objdump:
                from tests.helpers import prepare_target_gen_dir, write_mock_ram_slots
                target_gen = prepare_target_gen_dir(gen_dir / "_gen")
                write_mock_ram_slots(
                    target_gen,
                    {r.owner: (r.va, r.size) for r in plan.ram_layout},
                )
                found_civac = False
                for src in (FEAT_DIR / "pcnnp_af.c", FEAT_DIR / "pcnnp_validate.c", FEAT_DIR / "pcnnp_worker.c"):
                    obj = gen_dir / f"{src.stem}.o"
                    cmd = [
                        "clang", "--target=aarch64-none-elf", "-O2",
                        "-ffreestanding", "-fno-pic",
                        "-fno-asynchronous-unwind-tables", "-fno-unwind-tables",
                        "-Wall", "-Wextra", "-Werror",
                        "-c", str(src), "-o", str(obj),
                        f"-I{FW_DIR}", f"-I{FEAT_DIR}", f"-I{gen_dir}", f"-I{target_gen}",
                        *(f"-I{d}" for d in RUNTIME_INCLUDE_DIRS),
                    ]
                    res = subprocess.run(cmd, capture_output=True, text=True)
                    self.assertEqual(res.returncode, 0, f"AArch64 compile failed for {src.name}:\n{res.stderr}")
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

        for src in (
            FEAT_DIR / "pcnnp_af.c",
            FEAT_DIR / "pcnnp_af.h",
            FEAT_DIR / "pcnnp_validate.c",
            FEAT_DIR / "pcnnp_worker.c",
        ):
            code = src.read_text(encoding="utf-8")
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
                "FW_PCNNP_NPU",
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
                    self.assertEqual(len(objs), 3)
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

    def test_read_only_qmp_status(self) -> None:
        self.assertNotIn("pcnnp-allow-write", z52_ctl._HANDLERS)
        self.assertNotIn("pcnnp-set", z52_ctl._HANDLERS)
        ctx = MagicMock()
        qmp = ctx.qmp.return_value.__enter__.return_value
        words = [0x5A353250, 4, 3, 0] + [0] * 41
        words[24:29] = [5, 4, 2, 2, ord("Q")]
        words[31] = 1
        words[42] = 2 << 8
        qmp.read_words.side_effect = [words, [0], [0x5A353250, 3] + [0] * 43]
        with patch.object(z52_ctl, "resolve_feature_ram_va", return_value=1), patch.object(
            z52_ctl, "_dump_json"
        ) as dump:
            z52_ctl._cmd_pcnnp_status(ctx)
            values = dump.call_args.args[0]
            self.assertEqual(values["sd_slot_err"], [0, 2] + [0] * 8)
            for key, value in (("format", 5), ("crc", 4), ("reject", 2), ("stock", 1)):
                self.assertEqual(values[f"sd_{key}_mask"], hex(value))
            with self.assertRaisesRegex(SystemExit, "PCNNP v4"):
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

    build_z8m1_hdr(zh, 10u, PAYLOAD, 0x11223344u, 754u);
    assert(z52_pcnnp_validate_z8m1_header(
        stock, 256u, SLOT_CAP, zh, 64u, Z_SIZE,
        &out_pay, &out_crc, &out_end, &out_tot) == Z52_PCNNP_ERR_SHAPE_MISMATCH);

    build_z8m1_hdr(zh, 9u, PAYLOAD - 1u, 0x11223344u, 754u);
    assert(z52_pcnnp_validate_z8m1_header(
        stock, 256u, SLOT_CAP, zh, 64u, Z_SIZE,
        &out_pay, &out_crc, &out_end, &out_tot) == Z52_PCNNP_ERR_BAD_SIZE);

    /* 4. z52_pcnnp_parse_model dispatch & slot-index guard (e.g. Z8 slot=4 vs Z5II slot=9) */
    z52_pcnnp_model_t m;
    build_z8m1_hdr(zh, 4u, PAYLOAD, 0xEEDC884Bu, 754u);
    assert(z52_pcnnp_parse_model(stock, SLOT_CAP, 9u, zh, 64u, Z_SIZE, &m) == Z52_PCNNP_ERR_SHAPE_MISMATCH);
    assert(z52_pcnnp_parse_model(stock, SLOT_CAP, 4u, zh, 64u, Z_SIZE, &m) == Z52_PCNNP_ERR_OK);
    assert(m.z8m1 == 1u && m.expected_crc == 0xEEDC884Bu && m.total == SLOT_CAP);

    assert(z52_pcnnp_parse_model(stock, SLOT_CAP, 0u, stock, 256u, SLOT_CAP, &m) == Z52_PCNNP_ERR_OK);
    assert(m.z8m1 == 0u && m.end == HDR_END && m.payload == PAYLOAD && m.total == SLOT_CAP);

    /* 5. Z8M1 slot auto-detection and filename slot parsing */
    uint32_t det_slot = 99u;
    build_z8m1_hdr(zh, 9u, PAYLOAD, 0xEEDC884Bu, 754u);
    assert(z52_pcnnp_detect_z8m1_slot(zh, 64u, &det_slot) == 1 && det_slot == 9u);
    build_z8m1_hdr(zh, 10u, PAYLOAD, 0xEEDC884Bu, 754u);
    assert(z52_pcnnp_detect_z8m1_slot(zh, 64u, &det_slot) == 0);
    assert(z52_pcnnp_detect_z8m1_slot(stock, 256u, &det_slot) == 0);

    assert(z52_pcnnp_parse_filename_slot("SLOT00.PCN") == 0);
    assert(z52_pcnnp_parse_filename_slot("slot09.pcn") == 9);
    assert(z52_pcnnp_parse_filename_slot("SUB\\SLOT09.PCN") == 9);
    assert(z52_pcnnp_parse_filename_slot("SUB/NESTED/slot03.pcn") == 3);
    assert(z52_pcnnp_parse_filename_slot("FURSUIT_V33C.PCN") == -1);
    assert(z52_pcnnp_parse_filename_slot("V33\\FURSUIT_V33C.PCN") == -1);
    assert(z52_pcnnp_parse_filename_slot("SLOT10.PCN") == -1);
    assert(z52_pcnnp_parse_filename_slot("SUB\\") == -1);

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
extern uint8_t  g_pcnnp_ram_buf[6144];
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
static inline void z52_mem_dsb_sy(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void z52_mem_dcache_clean_inv(const void *p, size_t n) { (void)p; (void)n; }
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
extern uint32_t g_loader_step_word;

#define FW_PCNNP_MAGIC_LO            0x4E4E4350u
#define FW_PCNNP_MAGIC_HI            0x00000050u
#define FW_PCNNP_HDR_SIZE            0x50u
#define FW_PCNNP_VERSION             0x0201u
#define FW_PCNNP_SLOT_COUNT          10u
#define FW_PCNNP_TABLE_STRIDE        24u
#define FW_PCNNP_TABLE_VA            ((uint64_t)(uintptr_t)g_pcnnp_table_buf)
#define FW_PCNNP_LOADER_STEP_VA      ((uint64_t)(uintptr_t)&g_loader_step_word)
#define FW_PCNNP_LOADER_STEP_DONE    3u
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
#endif
"""
        mock_ram_slots_h = r"""
#ifndef Z52_RAM_SLOTS_H
#define Z52_RAM_SLOTS_H
#include <stdint.h>
extern uint8_t g_pcnnp_ram_buf[6144];
#define Z52_RAM_PCNNP_AF_VA    ((uint64_t)(uintptr_t)g_pcnnp_ram_buf)
#define Z52_RAM_PCNNP_AF_SIZE  5952u
#endif
"""
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

uint8_t  g_ui_ram_buf[0x4000] __attribute__((aligned(16)));
uint8_t  g_pcnnp_ram_buf[6144] __attribute__((aligned(64)));
uint8_t  g_qsd2_buf[2112] __attribute__((aligned(64)));
uint8_t  g_xm6_mmu_buf[0x200] __attribute__((aligned(64)));
uint8_t  g_xm6_dram_buf[0x100000] __attribute__((aligned(64)));
uint8_t  g_pcnnp_table_buf[10 * 24] __attribute__((aligned(64)));
uint8_t  g_stock_rom_slot9[0x400] __attribute__((aligned(64)));
uint32_t g_loader_step_word = 0u;
uint32_t g_rec_active_word = 0u;
uint32_t g_persisted_mode = 0u;
int      g_gate_armed = 0;

static uint8_t g_pool_raw[65536] __attribute__((aligned(64)));
static uint32_t g_lang = 1u;
uint32_t z52_ui_effective_lang(void) { return g_lang; }
int      z52_fs_is_mounted(void) { return 1; }

#include "pcnnp_af.h"
#include "z52_widgets.h"

/* ---- Mock mount gens, patch drive, virtual SD files & worker hooks ---- */
static char     g_patch_drive = 'A';
static uint32_t g_patch_gen   = 1u;
static uint32_t g_gen_a       = 1u;
static uint32_t g_gen_b       = 1u;
static uint32_t g_gen_q       = 0u;
static uint32_t g_worker_spawn_calls = 0u;
static uint32_t g_worker_notify_calls = 0u;
static int      g_worker_auto_run = 1;
static uint32_t g_enum_calls = 0u;

char z52_pcnnp_patch_drive(uint32_t *generation) {
    if (generation) *generation = g_patch_gen;
    return g_patch_drive;
}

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

/* ---- Mock valid stock PCNNP (slot 9) & Z8M1 v1 (slot 9) payloads ---- */
#define MOCK_SLOT_CAP  0x400u
#define MOCK_HDR_END   0xB0u
#define MOCK_PADDING   10u
#define MOCK_PAYLOAD   (MOCK_SLOT_CAP - MOCK_HDR_END - MOCK_PADDING)
#define MOCK_Z8M1_SIZE (Z52_PCNNP_Z8M1_HEADER_SIZE + MOCK_PAYLOAD)

static uint8_t g_z8m1_file[MOCK_Z8M1_SIZE] __attribute__((aligned(64)));
static uint8_t g_stock_file[MOCK_SLOT_CAP] __attribute__((aligned(64)));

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

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4u); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8u); }

static void init_stock_rom_and_models(void) {
    memset(g_stock_rom_slot9, 0, sizeof(g_stock_rom_slot9));
    memcpy(g_stock_rom_slot9, "PCNNP\0\0\0", 8u);
    put32(g_stock_rom_slot9 + 0x08u, FW_PCNNP_HDR_SIZE);
    put32(g_stock_rom_slot9 + 0x0Cu, 1u);
    put32(g_stock_rom_slot9 + 0x10u, FW_PCNNP_VERSION);
    put32(g_stock_rom_slot9 + 0x14u, 0x10000u);
    put32(g_stock_rom_slot9 + 0x18u, MOCK_HDR_END);
    put32(g_stock_rom_slot9 + 0x20u, MOCK_PAYLOAD);
    put32(g_stock_rom_slot9 + 0x28u, MOCK_SLOT_CAP);
    put32(g_stock_rom_slot9 + 0x40u, 1u);
    put32(g_stock_rom_slot9 + 0x44u, 2u);
    put32(g_stock_rom_slot9 + 0x48u, 0x20u);
    for (uint32_t i = 0u; i < MOCK_PAYLOAD; i++) {
        g_stock_rom_slot9[MOCK_HDR_END + i] = (uint8_t)((i * 7u + 3u) & 0xFFu);
    }
    /* Tail padding bytes [MOCK_HDR_END + MOCK_PAYLOAD .. MOCK_SLOT_CAP) remain 0 */
    memcpy(g_stock_file, g_stock_rom_slot9, sizeof(g_stock_file));

    memset(g_pcnnp_table_buf, 0, sizeof(g_pcnnp_table_buf));
    uint8_t *d9 = g_pcnnp_table_buf + 9u * 24u;
    put64(d9 + 0u, (uint64_t)(uintptr_t)g_stock_rom_slot9);
    put64(d9 + 8u, (uint64_t)(uintptr_t)(g_stock_rom_slot9 + sizeof(g_stock_rom_slot9)));
    put32(d9 + 16u, (uint32_t)sizeof(g_stock_rom_slot9));

    /* Build valid Z8M1 v1 container targeting slot 9 */
    memset(g_z8m1_file, 0, sizeof(g_z8m1_file));
    for (uint32_t i = 0u; i < MOCK_PAYLOAD; i++) {
        g_z8m1_file[Z52_PCNNP_Z8M1_HEADER_SIZE + i] = (uint8_t)((i * 13u + 5u) & 0xFFu);
    }
    uint32_t pcrc = z52_crc32(g_z8m1_file + Z52_PCNNP_Z8M1_HEADER_SIZE, MOCK_PAYLOAD);
    memcpy(g_z8m1_file, "Z8M1", 4u);
    put32(g_z8m1_file + 0x04u, Z52_PCNNP_Z8M1_VERSION);
    put32(g_z8m1_file + 0x08u, 9u);
    put32(g_z8m1_file + 0x10u, MOCK_PAYLOAD);
    put32(g_z8m1_file + 0x14u, pcrc);
    put32(g_z8m1_file + 0x1Cu, MOCK_HDR_END);
    put32(g_z8m1_file + 0x20u, 754u);
    put32(g_z8m1_file + 0x3Cu, z52_crc32(g_z8m1_file, 0x3Cu));

    g_vfiles[0] = (mock_vfile_t){ "A:\\Z52\\PCNNP\\V33\\FURSUIT_V33C.PCN", g_z8m1_file, MOCK_Z8M1_SIZE };
    g_vfiles[1] = (mock_vfile_t){ "A:\\Z52\\PCNNP\\V33\\SLOT09.PCN", g_stock_file, MOCK_SLOT_CAP };
    g_vfiles[2] = (mock_vfile_t){ "A:\\Z52\\PCNNP\\FAT32\\SHORT~1.PCN", g_z8m1_file, MOCK_Z8M1_SIZE };
    g_vfiles[3] = (mock_vfile_t){ "B:\\Z52\\PCNNP\\ROGUE.PCN", g_z8m1_file, MOCK_Z8M1_SIZE };
    g_vfile_count = 4u;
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
        return (strcmp(rel, "Z52\\PCNNP") == 0 ||
                strcmp(rel, "Z52\\PCNNP\\V33") == 0 ||
                strcmp(rel, "Z52\\PCNNP\\FAT32") == 0);
    }
    if (d == 'B') return strcmp(rel, "Z52\\PCNNP") == 0;
    return 0;
}
static int32_t bio_enum(
    void *u, char d, uint32_t g, const char *rel, z52_browse_emit_fn_t emit, void *ectx) {
    (void)u; (void)g;
    g_enum_calls++;
    if (d == 'A' && strcmp(rel, "Z52\\PCNNP") == 0) {
        z52_browse_raw_entry_t d1 = { "V33", "V33", 0u, 1u, 0u, 1u, 0u };
        z52_browse_raw_entry_t d2 = { "FAT32", "FAT32", 0u, 1u, 0u, 1u, 0u };
        z52_browse_raw_entry_t f1 = { "readme.txt", "README.TXT", 10u, 0u, 0u, 1u, 0u };
        emit(ectx, &d1); emit(ectx, &d2); emit(ectx, &f1);
        return Z52_ASSET_OK;
    }
    if (d == 'A' && strcmp(rel, "Z52\\PCNNP\\V33") == 0) {
        z52_browse_raw_entry_t f1 = { "FURSUIT_V33C.PCN", "FURSUIT.PCN", MOCK_Z8M1_SIZE, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t f2 = { "SLOT09.PCN", "SLOT09.PCN", MOCK_SLOT_CAP, 0u, 0u, 1u, 0u };
        emit(ectx, &f1); emit(ectx, &f2);
        return Z52_ASSET_OK;
    }
    if (d == 'A' && strcmp(rel, "Z52\\PCNNP\\FAT32") == 0) {
        z52_browse_raw_entry_t f1 = { "VeryLongModelName.pcn", "SHORT~1.PCN", MOCK_Z8M1_SIZE, 0u, 0u, 1u, 0u };
        emit(ectx, &f1);
        return Z52_ASSET_OK;
    }
    if (d == 'B' && strcmp(rel, "Z52\\PCNNP") == 0) {
        z52_browse_raw_entry_t f1 = { "ROGUE.PCN", "ROGUE.PCN", MOCK_Z8M1_SIZE, 0u, 0u, 1u, 0u };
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

int main(void) {
    init_stock_rom_and_models();
    char pbuf[132];
    char vbuf[64];

    /* 1. Strict root-confined path builder (root, subdir, traversal, truncation, >127 B) */
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "SLOT09.PCN") == 1u);
    assert(strcmp(pbuf, "A:\\Z52\\PCNNP\\SLOT09.PCN") == 0);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'a', "v33/cats/model.pcn") == 1u);
    assert(strcmp(pbuf, "A:\\Z52\\PCNNP\\v33\\cats\\model.pcn") == 0);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'C', "SLOT09.PCN") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "..\\WL.PATCH") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "V33\\..\\WL.PATCH") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', ".\\SLOT09.PCN") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "\\Z52\\PCNNP\\SLOT09.PCN") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "A:\\Z52\\PCNNP\\SLOT09.PCN") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "V33\\") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', "V33\\\\SLOT09.PCN") == 0u);
    assert(z52_pcnnp_build_model_path(pbuf, 20u, 'A', "V33\\FURSUIT_V33C.PCN") == 0u); /* No truncation */
    char too_long[125];
    memset(too_long, 'X', 120u); too_long[120] = '\0';
    assert(z52_pcnnp_build_model_path(pbuf, sizeof(pbuf), 'A', too_long) == 0u); /* > 127 B rel */

    /* 2. FilePickerWidget with get_drive pinned to patch_drive='A' */
    z52_ui_mem_t *mem = z52_ui_mem();
    assert(z52_ui_mem_init(mem, g_pool_raw, 32768u, 16384u, 16384u) == Z52_UI_MEM_OK);
    z52_view_stack_t *vs = z52_ui_view_stack();

    static const z52_widget_file_picker_t k_pcnnp_fp = {
        .title            = {"SD模型", "SD Model"},
        .dir              = "Z52\\PCNNP",
        .ext_filter       = ".pcn",
        .fixed_first_item = {"内置默认", "Stock (ROM)"},
        .on_file_picked   = z52_pcnnp_model_on_pick,
        .browse_io        = &k_bio,
        .get_drive        = z52_pcnnp_patch_drive,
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
    vs->frames[0].row = 1u; /* Row 0 = "..", Row 1 = FURSUIT_V33C.PCN */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CLOSED);
    assert(vs->depth == 0u && z52_ui_mem_page_used(mem) == 0u);

    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    assert(st->last_error == Z52_PCNNP_ERR_OK);
    assert(st->sd_slot == 9u);
    assert(st->sd_format_mask == (1u << 9u));
    assert(st->sd_crc_mask == (1u << 9u));
    assert(strcmp(g_last_opened_path, "A:\\Z52\\PCNNP\\V33\\FURSUIT_V33C.PCN") == 0);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "FURSUIT_V33C(CRC OK)") == 0);

    /* 2b. Navigate root -> V33/ -> pick SLOT09.PCN (stock raw match via basename slot parsing) */
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_ZH);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    vs->frames[0].row = 2u; /* V33/ */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    vs->frames[0].row = 2u; /* SLOT09.PCN */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CLOSED);
    assert(st->last_error == Z52_PCNNP_ERR_OK);
    assert(st->sd_stock_mask == (1u << 9u));
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_ZH, vbuf, sizeof(vbuf)), "SLOT09(内置)") == 0);

    /* 2c. FAT32 8.3 SFN fallback when LFN stat fails on same locked volume */
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    vs->frames[0].row = 1u; /* FAT32/ */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CONSUMED);
    vs->frames[0].row = 1u; /* VeryLongModelName.pcn -> SFN SHORT~1.PCN */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CLOSED);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->sd_crc_mask == (1u << 9u));
    assert(strcmp(g_last_opened_path, "A:\\Z52\\PCNNP\\FAT32\\SHORT~1.PCN") == 0);

    /* 2d. Fixed first item 'Stock (ROM)' (ref == NULL) restores stock cleanly */
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_ZH);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    vs->frames[0].row = 0u; /* Stock (ROM) */
    assert(send_evt(vs, Z52_FW_EVT_OK, g_gen_a) == Z52_VIEW_EVT_CLOSED);
    assert(st->sd_finished == 0u && st->sd_format_mask == 0u && st->last_error == 0u);
    assert(z52_pcnnp_ram()->selected_rel_path[0] == '\0');
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Stock") == 0);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_ZH, vbuf, sizeof(vbuf)), "内置默认") == 0);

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
    strcpy(valid_ref.root_dir, "Z52\\PCNNP");
    strcpy(valid_ref.rel_path, "V33\\FURSUIT_V33C.PCN");
    strcpy(valid_ref.display_name, "FURSUIT_V33C.PCN");
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_RECORDING && st->sd_rec_skips == 1u);
    assert(g_worker_spawn_calls == spawns_before);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "REC") == 0);
    g_rec_active_word = 0u;

    /* 4. Cross-volume, stale mount_gen, wrong root, dir, and traversal rejections */
    spawns_before = g_worker_spawn_calls;

    /* 4a. Pinned get_drive unavailable MUST NOT fall back to drive B! */
    g_patch_drive = '\0'; g_patch_gen = 0u;
    enum_before = g_enum_calls;
    z52_view_stack_init(vs, 0u, '\0', 0u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_pcnnp_fp_bind, 0u) == Z52_VIEW_OK);
    assert(g_enum_calls == enum_before);
    assert(z52_view_current(vs)->item_count == 1u); /* Only Stock (ROM), NEVER drive B's ROGUE.PCN */
    assert(z52_view_pop(vs) == Z52_VIEW_OK);
    g_patch_drive = 'A'; g_patch_gen = 1u;

    /* 4b. Cross-volume FileRef (drive B when patch is on A) rejected */
    z52_file_ref_t bad_ref = valid_ref;
    bad_ref.drive = 'B';
    (void)z52_pcnnp_model_on_pick(1u, &bad_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_STALE_MOUNT && g_worker_spawn_calls == spawns_before);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Card Changed") == 0);

    /* 4c. Stale mount_gen FileRef rejected */
    bad_ref = valid_ref;
    bad_ref.mount_gen = 3u;
    (void)z52_pcnnp_model_on_pick(1u, &bad_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_STALE_MOUNT && g_worker_spawn_calls == spawns_before);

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
    strcpy((char *)vfs->entries[0].rel_path, "Z52/PCNNP/SUB/FUR.PCN");
    vfs->entries[1].payload_va = (uint64_t)(uintptr_t)g_stock_file;
    vfs->entries[1].payload_size = MOCK_SLOT_CAP;
    vfs->entries[1].flags = Z52_QEMU_VFS_FLAG_VALID;
    strcpy((char *)vfs->entries[1].rel_path, "Q:\\Z52\\PCNNP\\SUB\\SLOT09.PCN");

    g_patch_drive = 'Q';
    g_gen_q = (vfs->generation << 1) | 1u;
    g_patch_gen = g_gen_q;
    z52_file_ref_t q_ref;
    memset(&q_ref, 0, sizeof(q_ref));
    q_ref.drive = 'Q';
    q_ref.mount_gen = g_gen_q;
    strcpy(q_ref.root_dir, "Z52\\PCNNP");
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
    (void)z52_pcnnp_model_on_pick(1u, &q_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->sd_stock_mask == (1u << 9u));
    g_gen_q += 2u;
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Card Changed") == 0);

    /* 6. Async request cancellation while worker is queued/running */
    g_patch_drive = 'A'; g_gen_a = 1u; g_patch_gen = 1u;
    g_worker_auto_run = 0;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->sd_busy == Z52_PCNNP_QUEUED);
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Checking") == 0);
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
    assert(strcmp(z52_pcnnp_model_row_value(FW_LANG_EN, vbuf, sizeof(vbuf)), "Stock") == 0);

    /* Post-wakeup pick on new mount_gen succeeds cleanly */
    g_gen_a = 5u; g_patch_gen = 5u;
    valid_ref.mount_gen = 5u;
    (void)z52_pcnnp_model_on_pick(1u, &valid_ref, NULL);
    assert(st->last_error == Z52_PCNNP_ERR_OK && st->sd_crc_mask == (1u << 9u));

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
            (td_p / "z52_memory_map_gen.h").write_text("#pragma once\n", encoding="utf-8")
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
                    ROOT / "runtime" / "ui" / "z52_ui_kit.c",
                    FEAT_DIR / "pcnnp_validate.c",
                    FEAT_DIR / "pcnnp_af.c",
                    src,
                ],
                include_dirs=[td_p, FEAT_DIR, *RUNTIME_INCLUDE_DIRS],
                extra_flags=("-DZ52_I18N_HOST_TEST", "-DZ52_FILE_BROWSE_HOST_STANDALONE"),
                work_dir=td_p,
                ram_slots=mock_ram_slots_h,
                include_runtime=False,
                include_fw=False,
                exe_name="test_pcnnp_fp_integration",
            )
            self.assertIn("PCNNP_FILE_PICKER_INTEGRATION_OK", res.stdout)


if __name__ == "__main__":
    unittest.main()
