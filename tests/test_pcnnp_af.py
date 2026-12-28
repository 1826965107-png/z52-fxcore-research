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
from z52patch.ui_schema import PanelWidget, Text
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
        self.assertEqual(feat.ram_bytes, 5696)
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
        self.assertEqual(model_row.sub_page_sym, "k_z52_pcnnp_model_binding")
        self.assertEqual(model_row.value_label_fn, "z52_pcnnp_model_row_value")
        self.assertEqual(len(widget.short_options), 4)
        self.assertEqual(widget.get_short_label_fn, "z52_pcnnp_short_label")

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
            undef_by_src = assert_aarch64_pure_ro(
                self,
                feat.c_sources,
                include_dirs=[FW_DIR, FEAT_DIR, gen_dir, *RUNTIME_INCLUDE_DIRS],
                ram_slots={r.owner: (r.va, r.size) for r in plan.ram_layout},
                require_text=True,
            )
            self.assertNotIn("z52_fs_dcache_inv", undef_by_src["pcnnp_af.c"])
            self.assertNotIn("fw_dcache_inv", undef_by_src["pcnnp_af.c"])
            self.assertIn("z52_crc32_update", undef_by_src["pcnnp_af.c"])
            self.assertIn("z52_crc32", undef_by_src["pcnnp_validate.c"])

        for src in (FEAT_DIR / "pcnnp_af.c", FEAT_DIR / "pcnnp_validate.c", FEAT_DIR / "pcnnp_worker.c"):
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
            ):
                self.assertNotIn(forbidden, code, f"{forbidden} found in {src.name}")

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
    assert(z52_pcnnp_parse_filename_slot("FURSUIT_V33C.PCN") == -1);
    assert(z52_pcnnp_parse_filename_slot("SLOT10.PCN") == -1);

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


if __name__ == "__main__":
    unittest.main()
