"""Comprehensive regression tests for Loader boundary, persistence, N-RAW safe save, and module isolation."""
from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from features import PRESETS, resolve_features
from firmware.z52_c120.symbols import CAVE_CODE_START, FW_FUNCS, STATE_RAM_VA
from tests.helpers import compile_aarch64_object, compile_and_run_host_c, prepare_target_gen_dir
from z52patch import PatchBuilder
from z52patch.builder import RUNTIME_INCLUDE_DIRS, RamAllocator
from z52patch.linker import compile_and_link
from z52patch.manifest import compute_loader_abi_hash
from z52patch.slots import (
    LOADER_ABI_VERSION,
    LOADER_BEFORE_ONLY_MASK,
    LOADER_CALL_SITES,
    LOADER_HOOK_SLOTS,
    LOADER_MAX_SLOTS,
    LOADER_SLOT_BY_ID,
    LOADER_VALID_SLOT_MASK,
    RESIDENT_LOADER_SOURCES,
    compute_slot_valid_mask,
    generate_loader_slots_header,
    generate_loader_tramps_source,
    slots_for_profile,
)
from z52patch.wl_patch import WL_LOAD_VA

ROOT = Path(__file__).resolve().parent.parent
STOCK_MAIN_BI = ROOT / "local" / "unpacked_z52" / "eg2270_0120i0.bi"


class TestLoaderBoundary(unittest.TestCase):
    """Section 6A: Frozen Loader v3 boundary, ABI v3, 80/128 sparse logical / 167 physical sites, and FAT32 fallback."""

    def test_canonical_v3_80_logical_167_physical_slots_and_semantics(self) -> None:
        rel_slots = slots_for_profile("release")
        dbg_slots = slots_for_profile("debug")
        rel_sites = tuple(site for s in rel_slots for site in s.sites)
        dbg_sites = tuple(site for s in dbg_slots for site in s.sites)
        self.assertEqual(LOADER_ABI_VERSION, 3)
        self.assertEqual(LOADER_MAX_SLOTS, 128)
        self.assertEqual(len(rel_slots), 80)
        self.assertEqual(len(rel_sites), 167)
        self.assertEqual(len(dbg_slots), 86)
        self.assertEqual(len(dbg_sites), 179)
        self.assertEqual(len(LOADER_HOOK_SLOTS), 86)
        self.assertEqual(len(LOADER_CALL_SITES), 179)

        ids = [s.id for s in rel_slots]
        self.assertEqual(ids, sorted(ids))
        self.assertEqual(len(set(ids)), 80)
        self.assertEqual(compute_slot_valid_mask(rel_slots).bit_count(), 80)
        self.assertEqual(LOADER_VALID_SLOT_MASK.bit_count(), 86)

        # Slot 19 must call stock og_plan_type_mov directly (no resident 6K fallback)
        slot19 = LOADER_SLOT_BY_ID[19]
        self.assertEqual(slot19.name, "og_plan_type_mov")
        self.assertEqual(slot19.mode, "single")
        self.assertEqual(slot19.orig_sym, "fw_og_plan_type_mov")
        self.assertEqual(slot19.sites[0].call_va, 0x4103BB48)
        self.assertEqual(slot19.sites[0].orig_callee, 0x4103E540)
        self.assertEqual(slot19.sites[0].kind, "b_call")

        # Slot 62 must be generic settings_save; slot 63 is hud_assist_slot45_commit; slot 24 is a sparse hole
        slot62 = LOADER_SLOT_BY_ID[62]
        self.assertEqual(slot62.name, "settings_save")
        self.assertEqual(slot62.mode, "single")
        self.assertEqual(slot62.sites[0].call_va, 0x40FE6AB8)
        self.assertEqual(slot62.sites[0].orig_callee, 0x40D6F958)
        self.assertEqual(slot62.sites[0].kind, "bl")
        self.assertIn(63, LOADER_SLOT_BY_ID)
        self.assertEqual(LOADER_SLOT_BY_ID[63].name, "hud_assist_slot45_commit")
        self.assertNotIn(24, LOADER_SLOT_BY_ID)
        self.assertEqual((LOADER_VALID_SLOT_MASK >> 24) & 1, 0)
        self.assertEqual((LOADER_VALID_SLOT_MASK >> 62) & 1, 1)
        self.assertEqual((LOADER_VALID_SLOT_MASK >> 63) & 1, 1)

        # Verify all 9 shared existing slots keep exact minimum v1 IDs
        for exp_id, exp_name, exp_sites in (
            (2, "nraw_rate", 3),
            (6, "og_active", 3),
            (8, "og_coded", 2),
            (11, "og_reduced", 5),
            (16, "og_plan", 2),
            (20, "og_dims", 5),
            (28, "og_cls", 17),
            (45, "og_budget", 2),
            (47, "og_nraw_hdr", 2),
        ):
            s = LOADER_SLOT_BY_ID[exp_id]
            self.assertEqual(s.name, exp_name)
            self.assertEqual(s.mode, "shared")
            self.assertEqual(len(s.sites), exp_sites)

        # Verify 7 new verified still/precapture slots in sparse IDs 30..36 (10 physical sites)
        for exp_id, exp_name, exp_mode, exp_kind, exp_sites in (
            (30, "tdec_e_rel", "single", "cond_skip", 1),
            (31, "frame_dtor_e", "single", "cond_skip", 1),
            (32, "still_reserve", "single", "call", 1),
            (33, "file_prep", "shared", "call", 2),
            (34, "file_write", "shared", "call", 2),
            (35, "fe_be_handoff", "single", "call", 1),
            (36, "precap_submit", "shared", "call", 2),
            (37, "flag_pred_eval", "single", "cond_skip", 1),
            (38, "qual_menu_hide", "single", "call", 1),
            (39, "imenu_qual_lcd", "single", "cond_skip", 1),
            (40, "imenu_qual_evf", "single", "cond_skip", 1),
            (41, "lv_hud_qual", "shared", "call", 3),
            (42, "qual_pref_idx", "shared", "call", 2),
            (14, "w5_bringup", "shared", "call", 2),
            (46, "imb_layout_check", "shared", "call", 2),
            (48, "still_fe_be_handoff", "single", "call", 1),
            (10, "audio_post_preempt", "single", "call", 1),
            (15, "dcf_dir_filter", "single", "call", 1),
            (18, "pb_key_decode", "single", "call", 1),
            (21, "pb_info_record", "single", "call", 1),
            (22, "pb_fs_open", "single", "call", 1),
            (23, "pb_fs_stat", "single", "call", 1),
        ):
            s = LOADER_SLOT_BY_ID[exp_id]
            self.assertEqual(s.name, exp_name)
            self.assertEqual(s.mode, exp_mode)
            self.assertEqual(s.tramp_kind, exp_kind)
            self.assertEqual(len(s.sites), exp_sites)

        # Verify before_only_mask covers exactly tail_regs (26, 27, 59, 60) + cond_skip (30, 31, 37, 39, 40, 74)
        expected_bom = (
            (1 << 26) | (1 << 27) | (1 << 30) | (1 << 31)
            | (1 << 37) | (1 << 39) | (1 << 40)
            | (1 << 59) | (1 << 60) | (1 << 74)
        )
        self.assertEqual(LOADER_BEFORE_ONLY_MASK, expected_bom)

    def test_loader_contains_no_feature_policy_and_preserves_fat32_fallbacks(self) -> None:
        loader_c = (ROOT / "runtime" / "core" / "z52_loader.c").read_text(encoding="utf-8")
        # Resident loader must NOT contain feature implementations, resident 6K fallback, or RAW business logic
        for forbidden in (
            "z52_resident_movie_plan",
            "z52_og_settings_before",
            "z52_photo_lut",
            "z52_log_lut",
            "z52_false_color",
            "z52_shutter_sound",
            "raw_precapture",
            "FW_PROP_USER_QUAL",
            "FW_IMB_PID_HE_STRIP",
        ):
            self.assertNotIn(forbidden, loader_c)

        # Must preserve FAT32 8.3 short-name fallbacks for both WL.PATCH and WL.SKIP
        for required in (
            'Z52\\\\WL.PATCH',
            'Z52\\\\WL~1.PAT',
            'Z52\\\\WL.PAT',
            'Z52\\\\WL.SKIP',
            'Z52\\\\WL~1.SKI',
            'Z52\\\\WL.SKI',
            'Z52_LOADER_ST_NO_FILE',
            'Z52_LOADER_ST_SKIPPED',
            'Z52_LOADER_ST_BAD_ID',
            'Z52_LOADER_ST_BAD_ABI',
            'Z52_LOADER_ST_BAD_CRC',
            'Z52_LOADER_ST_INIT_FAIL',
            'Z52_LOADER_ST_OK',
            'Z52_LOADER_VALID_SLOT_MASK_LO',
            'Z52_LOADER_VALID_SLOT_MASK_HI',
            'Z52_LOADER_BEFORE_ONLY_MASK_LO',
            'Z52_LOADER_BEFORE_ONLY_MASK_HI',
            'z52_loader_sd_mount_trampoline',
            'loader_clear_registrations',
        ):
            self.assertIn(required, loader_c)

        # Dispatch hook must immediately return when loaded == 0
        self.assertIn("ram->st.magic != Z52_LOADER_MAGIC", loader_c)
        self.assertIn("__atomic_load_n(&ram->st.loaded, __ATOMIC_ACQUIRE) == 0u", loader_c)


class TestPersistenceCrossModuleBehavior(unittest.TestCase):
    """Section 6B: Host C behavioral tests for Word 1/Word 2 persistence & legacy migration."""

    @unittest.skipUnless(shutil.which("clang") or shutil.which("cc"), "host C compiler required")
    def test_word2_first_init_legacy_migration_and_isolation(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc")
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

#include "z52_persist.h"

static uint32_t g_save_calls = 0u;
void fw_save_settings(void) { g_save_calls++; }

int z52_persist_read_raw(uint16_t *out_payload) {
    uint32_t w = *(volatile const uint32_t *)(uintptr_t)FW_PERSIST_WORD_VA;
    return z52_persist_decode_word(w, out_payload);
}

static void wr32(uint64_t va, uint32_t v) { *(volatile uint32_t *)(uintptr_t)va = v; }
static uint32_t rd32(uint64_t va) { return *(volatile const uint32_t *)(uintptr_t)va; }

int main(void) {
    void *base = (void *)(uintptr_t)FW_MMU_SYS_PA_BASE;
    assert(mmap(base, 0x20000000, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == base);

    /* 1. Word classification: EMPTY vs VALID vs CORRUPT */
    uint16_t p = 0u;
    assert(z52_persist_classify_word(0x0000005Au, &p) == Z52_PERSIST_WORD_EMPTY);
    uint32_t valid_w1 = z52_persist_encode_word(0x5Au, (uint16_t)(2u << Z52_PERSIST_LOG_SHIFT));
    assert(z52_persist_classify_word(valid_w1, &p) == Z52_PERSIST_WORD_VALID);
    assert(((p >> Z52_PERSIST_LOG_SHIFT) & Z52_PERSIST_LOG_MASK) == 2u);
    assert(z52_persist_classify_word(valid_w1 ^ (1u << 24), &p) == Z52_PERSIST_WORD_CORRUPT);
    assert(z52_persist_classify_word(valid_w1 ^ (1u << 21), &p) == Z52_PERSIST_WORD_CORRUPT);

    /* 2. Word 2 empty -> initializes cleanly preserving stock low byte, independent of Word 1. */
    wr32(FW_PERSIST_WORD_VA, valid_w1);
    wr32(FW_PERSIST_WORD2_VA, 0x000000C3u); /* factory-empty with stock low byte 0xC3 */
    z52_persist2_set_field(4u, 0xFu, 3u);
    uint32_t w2 = rd32(FW_PERSIST_WORD2_VA);
    assert((w2 & 0xFFu) == 0xC3u);
    assert(z52_persist_classify_word(w2, &p) == Z52_PERSIST_WORD_VALID);
    assert((p & 0xFu) == 0u);
    assert(((p >> 4u) & 0xFu) == 3u);
    assert(((p >> Z52_PERSIST2_NRAW_SHIFT) & Z52_PERSIST2_NRAW_MASK) == 0u);

    /* 3. N-RAW initializes Word 2 via z52_persist2_update_word -> preserves stock byte, clean payload. */
    uint32_t w2_nraw = z52_persist2_update_word(0x0000007Eu, Z52_PERSIST2_NRAW_SHIFT, Z52_PERSIST2_NRAW_MASK, 0x13u);
    assert((w2_nraw & 0xFFu) == 0x7Eu);
    assert(z52_persist_classify_word(w2_nraw, &p) == Z52_PERSIST_WORD_VALID);
    assert((p & 0xFFu) == 0u);
    assert(((p >> Z52_PERSIST2_NRAW_SHIFT) & Z52_PERSIST2_NRAW_MASK) == 0x13u);

    /* 4. Explicit low-bit field = 0 into Word 2 remains 0 across subsequent updates. */
    wr32(FW_PERSIST_WORD_VA, valid_w1);
    wr32(FW_PERSIST_WORD2_VA, 0x00000042u);
    z52_persist2_set_field(0u, 0xFu, 0u);
    z52_persist2_set_field(4u, 0xFu, 5u);
    w2 = rd32(FW_PERSIST_WORD2_VA);
    w2 = z52_persist2_update_word(w2, Z52_PERSIST2_NRAW_SHIFT, Z52_PERSIST2_NRAW_MASK, 0x17u);
    assert((w2 & 0xFFu) == 0x42u);
    assert(z52_persist_classify_word(w2, &p) == Z52_PERSIST_WORD_VALID);
    assert((p & 0xFu) == 0u);
    assert(((p >> 4u) & 0xFu) == 5u);
    assert(((p >> Z52_PERSIST2_NRAW_SHIFT) & Z52_PERSIST2_NRAW_MASK) == 0x17u);

    /* 5. Corrupt Word 2 -> recovers cleanly, preserves stock low byte. */
    wr32(FW_PERSIST_WORD_VA, valid_w1);
    wr32(FW_PERSIST_WORD2_VA, 0xDEADBE88u); /* bad CRC, stock low byte 0x88 */
    z52_persist2_set_field(4u, 0xFu, 1u);
    w2 = rd32(FW_PERSIST_WORD2_VA);
    assert((w2 & 0xFFu) == 0x88u);
    assert(z52_persist_classify_word(w2, &p) == Z52_PERSIST_WORD_VALID);
    assert((p & 0xFu) == 0u);
    assert(((p >> 4u) & 0xFu) == 1u);

    /* 6. Multiple updates preserve all fields independently */
    z52_persist2_set_field(0u, 0xFu, 7u);
    z52_persist2_set_field(Z52_PERSIST2_NRAW_SHIFT, Z52_PERSIST2_NRAW_MASK, 0x1Bu);
    z52_persist2_set_field(4u, 0xFu, 4u);
    assert(z52_persist2_get_field(0u, 0xFu, 0u) == 7u);
    assert(z52_persist2_get_field(4u, 0xFu, 0u) == 4u);
    assert(z52_persist2_get_field(Z52_PERSIST2_NRAW_SHIFT, Z52_PERSIST2_NRAW_MASK, 0u) == 0x1Bu);
    assert((rd32(FW_PERSIST_WORD2_VA) & 0xFFu) == 0x88u);
    return 0;
}
"""
        compile_and_run_host_c(self, harness, compiler=cc, exe_name="test_persist")


class TestNrawSaveScopeAndDisarm(unittest.TestCase):
    """Section 6C: N-RAW settings save scope, zero-copy fast path, DISARM safety, and multi-bank isolation."""

    @unittest.skipUnless(
        STOCK_MAIN_BI.exists() and (shutil.which("clang") or shutil.which("cc")),
        "stock MAIN and host C compiler required",
    )
    def test_nraw_save_scope_disarm_and_multibank_c_behavior(self) -> None:
        from features.video.nraw_opengate.feature import generate_vft_fsfr_header
        from z52patch.image import Image

        cc = shutil.which("clang") or shutil.which("cc")
        img = Image(STOCK_MAIN_BI.read_bytes()[:-2])
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

#include "nraw_opengate.c"
#include "nraw_menu.c"

static int g_og_enabled = 1;
int z52_feature_enabled(uint32_t bit) { return bit == (1u << 8) ? g_og_enabled : (bit != 0u); }
void z52_gate_arm_from_menu(void) {}
static uint32_t g_saves = 0u, g_restores = 0u;
void fw_save_settings(void) { g_saves++; }
void fw_fsfr_ok(void *nav) { (void)nav; }
uint32_t fw_prop_get(uint32_t prop_id) { (void)prop_id; return 0u; }
void fw_prop_set(uint32_t prop_id, uint32_t val) { (void)prop_id; (void)val; }
uint32_t fw_prop_set_batch(const uint32_t *keys, const uint32_t *vals, uint32_t n) {
    (void)keys; (void)n;
    g_restores++;
    *(volatile uint32_t *)(uintptr_t)FW_OG_NRAW_SIZE_VA = vals[0];
    return 0u;
}
int z52_mp_disp_set(uint32_t owner, z52_mp_disp_query_fn_t fn) { (void)owner; (void)fn; return 1; }
void z52_mp_disp_clear(uint32_t owner) { (void)owner; }
int z52_mp_disp_read_nctg_snapshot(uint32_t fid, z52_mp_disp_nctg_t *out) {
    (void)fid; (void)out; return 0;
}

int z52_persist_read_raw(uint16_t *out) {
    return z52_persist_decode_word(rd32(FW_PERSIST_WORD_VA), out);
}

static void setup_banks(uint64_t image, uint64_t hdr) {
    uint64_t *table = (uint64_t *)(uintptr_t)FW_OG_SETTINGS_TABLE;
    *(uint64_t *)(uintptr_t)image = FW_OG_SETTINGS_BASE;
    wr32(image + 8u, FW_OG_SETTINGS_LEN);
    wr32(hdr, FW_OG_SETTINGS_COUNT);
    *(uint64_t *)(uintptr_t)(hdr + 8u) = FW_OG_SETTINGS_TABLE;
    for (unsigned i = 0; i < FW_OG_BANK_COUNT; i++) {
        uint64_t bva = FW_OG_BANK_BASE + i * FW_OG_BANK_BYTES;
        table[3 * (FW_OG_BANK_FIRST + i) + 0] = bva;
        table[3 * (FW_OG_BANK_FIRST + i) + 1] = FW_OG_BANK_BYTES;
        memset((void *)(uintptr_t)bva, 0, FW_OG_BANK_BYTES);
        wr32(bva + 4u * OG_SIZE, 4u);
        wr32(bva + 4u * OG_RATE, 6u);
        wr32(bva + 4u * OG_FORMAT, 0x59u);
        wr32(bva + 4u * OG_RESTORE, 0x42u);
    }
}

int main(void) {
    void *base = (void *)(uintptr_t)FW_MMU_SYS_PA_BASE;
    assert(mmap(base, 0x20000000, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == base);

    uint64_t image = FW_MMU_SYS_PA_BASE + 0x20000u;
    uint64_t hdr   = image + 64u;
    volatile z52_nraw_opengate_state_t *st = z52_nraw_og_state();
    z52_nraw_og_init_if_needed(st);

    /* 1. Ordinary FX 4K 16:9 across all 6 banks -> zero-copy fast path (regs[2] == hdr, shadow_saves == 0) */
    setup_banks(image, hdr);
    uint64_t args[3] = {0x10u, image, hdr};
    z52_og_settings_before(args);
    assert(args[2] == hdr);
    assert(st->shadow_saves == 0u);

    /* 2. DX (size=5) across all banks -> zero-copy fast path */
    for (unsigned i = 0; i < FW_OG_BANK_COUNT; i++) {
        wr32(FW_OG_BANK_BASE + i * FW_OG_BANK_BYTES + 4u * OG_SIZE, 5u);
    }
    args[2] = hdr;
    z52_og_settings_before(args);
    assert(args[2] == hdr);
    assert(st->shadow_saves == 0u);

    /* 3. DISARMED + 4K OpenGate (size=4, prev=0) -> safe already, must NOT shadow or create new tag! */
    setup_banks(image, hdr);
    g_og_enabled = 0;
    wr32(FW_PERSIST_WORD_VA, z52_persist_encode_word(0x59u, (1u << Z52_PERSIST_OPENGATE_SHIFT)));
    args[2] = hdr;
    z52_og_settings_before(args);
    assert(args[2] == hdr);
    assert(st->shadow_saves == 0u);

    /* 4. DISARMED + dangerous size=6 in bank 0 + empty Word 2:
     *    MUST STILL convert size 6 -> 4, write restore tag, and preserve stock low byte!
     *    Meanwhile bank 2 (inactive U2 with serialized 6K 24p tag) stays untouched! */
    setup_banks(image, hdr);
    g_og_enabled = 0;
    wr32(FW_OG_NRAW_SIZE_VA, 6u);
    wr32(FW_OG_NRAW_RATE_VA, 7u); /* 25p */
    wr32(FW_PERSIST_WORD_VA, z52_persist_encode_word(0x59u, (uint16_t)(3u << Z52_PERSIST_OPENGATE_SHIFT)));
    wr32(FW_PERSIST_WORD2_VA, 0x000000A5u); /* empty Word 2, stock low byte 0xA5 */
    /* Bank 2: already-serialized 6K 16:9 24p (size=4, rate=8, fmt=2, tag=0x1A) */
    uint64_t b2 = FW_OG_BANK_BASE + 2u * FW_OG_BANK_BYTES;
    wr32(b2 + 4u * OG_SIZE, 4u);
    wr32(b2 + 4u * OG_RATE, 8u);
    wr32(b2 + 4u * OG_FORMAT, z52_persist_encode_word(0x11u, (uint16_t)(2u << Z52_PERSIST_OPENGATE_SHIFT)));
    wr32(b2 + 4u * OG_RESTORE, z52_persist_encode_word(0x22u, (uint16_t)(og_restore_tag(2u, 8u) << Z52_PERSIST2_NRAW_SHIFT)));

    args[2] = hdr;
    z52_og_settings_before(args);
    assert(args[2] != hdr);
    assert(st->shadow_saves == 1u);
    uint64_t *blocks = (uint64_t *)(uintptr_t)rd64(args[2] + 8u) + 3u * FW_OG_BANK_FIRST;
    uint32_t *sb0 = (uint32_t *)(uintptr_t)blocks[0];
    assert(sb0[OG_SIZE] == 4u && sb0[OG_RATE] == 7u);
    assert((sb0[OG_RESTORE] & 0xFFu) == 0xA5u);
    uint16_t p2 = 0u;
    assert(z52_persist_classify_word(sb0[OG_RESTORE], &p2) == Z52_PERSIST_WORD_VALID);
    assert((p2 & 0xFFu) == 0u);
    assert(((p2 >> Z52_PERSIST2_NRAW_SHIFT) & Z52_PERSIST2_NRAW_MASK) == og_restore_tag(3u, 7u));
    /* Bank 2 must NOT have been shadowed (original pointer preserved, independent restore info intact) */
    assert(blocks[3u * 2u] == b2);
    /* Live bank 0 in RAM must remain untouched (size still 6) */
    assert(rd32(FW_OG_NRAW_SIZE_VA) == 6u);

    /* 5. DISARMED + stale restore tag on size=4, fmt=0 -> MUST clear stale tag */
    setup_banks(image, hdr);
    g_og_enabled = 0;
    wr32(FW_PERSIST_WORD2_VA, z52_persist_encode_word(0x77u, (uint16_t)((0x17u << Z52_PERSIST2_NRAW_SHIFT) | 5u)));
    args[2] = hdr;
    z52_og_settings_before(args);
    assert(args[2] != hdr);
    blocks = (uint64_t *)(uintptr_t)rd64(args[2] + 8u) + 3u * FW_OG_BANK_FIRST;
    sb0 = (uint32_t *)(uintptr_t)blocks[0];
    assert(z52_persist_classify_word(sb0[OG_RESTORE], &p2) == Z52_PERSIST_WORD_VALID);
    assert(((p2 >> Z52_PERSIST2_NRAW_SHIFT) & Z52_PERSIST2_NRAW_MASK) == 0u);
    assert((p2 & 0xFu) == 5u); /* Other Word 2 bits untouched */
    assert((sb0[OG_RESTORE] & 0xFFu) == 0x77u);

    /* 6. Manual selection overrides deferred auto-restore */
    g_og_enabled = 1;
    g_restores = 0u;
    st->magic = 0u;
    wr32(FW_SHOOT_MODE_VA, 1u);
    wr32(FW_OG_VIDEO_FILE_TYPE_VA, 6u);
    wr32(FW_OG_NRAW_SIZE_VA, 4u);
    wr32(FW_OG_NRAW_RATE_VA, 6u);
    wr32(FW_PERSIST_WORD_VA, z52_persist_encode_word(0x59u, (uint16_t)(3u << Z52_PERSIST_OPENGATE_SHIFT)));
    wr32(FW_PERSIST_WORD2_VA, z52_persist_encode_word(0x42u, (uint16_t)(og_restore_tag(3u, 6u) << Z52_PERSIST2_NRAW_SHIFT)));
    wr32(FW_OG_LV_PHASE_VA, 3u); /* recording active -> restore deferred */
    z52_nraw_opengate_tick();
    assert(st->restore_checked == 0u && g_restores == 0u);
    /* User manually selects 4K 16:9 -> cancels pending auto-restore */
    z52_nraw_format_menu_pick(Z52_NRAW_FMT_4K_16_9);
    wr32(FW_OG_LV_PHASE_VA, 0u);
    for (unsigned i = 0; i < 30; ++i) z52_nraw_opengate_tick();
    assert(st->restore_checked == 1u && g_restores == 0u);
    assert(rd32(FW_OG_NRAW_SIZE_VA) == 4u);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            from features.video.nraw_opengate.feature import NrawOpengateFeature
            from z52patch.settings_gen import collect_and_validate_settings, generate_settings_header
            from z52patch.target import Z52_C120_PROFILE
            generate_settings_header(
                collect_and_validate_settings([NrawOpengateFeature()], target=Z52_C120_PROFILE),
                td_p / "z52_settings_gen.h",
            )
            generate_vft_fsfr_header(img, td_p / "z52_nraw_vft_fsfr_gen.h", fsfr_slot_base=292)
            compile_and_run_host_c(
                self,
                harness,
                include_dirs=[td_p, ROOT / "features" / "video" / "nraw_opengate"],
                extra_flags=("-Wall", "-Wextra", "-Werror", "-ffunction-sections", "-fdata-sections", "-DZ52_RAM_NRAW_OPENGATE_VA=(Z52_STATE_RAM_VA + 0x1000ULL)"),
                link_flags=("-Wl,--gc-sections",),
                work_dir=td_p,
                compiler=cc,
                exe_name="test_nraw_scope",
            )


class TestModuleIsolationAndPresets(unittest.TestCase):
    """Section 6D: Layering, RAM arena bounds, Pure-RO, and all preset builds."""

    def test_zero_cross_feature_c_includes(self) -> None:
        features_root = ROOT / "features"
        feature_headers: dict[str, set[str]] = {}
        for fdir in features_root.glob("*/*"):
            if fdir.is_dir():
                feature_headers[fdir.name] = {p.name for p in fdir.rglob("*.h")}

        for fdir in features_root.glob("*/*"):
            if not fdir.is_dir():
                continue
            own = fdir.name
            other_hdrs = {h for k, hs in feature_headers.items() if k != own for h in hs}
            for src in list(fdir.rglob("*.c")) + list(fdir.rglob("*.h")):
                txt = src.read_text(encoding="utf-8", errors="ignore")
                for oh in other_hdrs:
                    self.assertNotIn(
                        f'#include "{oh}"',
                        txt,
                        f"Cross-feature include detected: {src.relative_to(ROOT)} includes {oh}",
                    )

    def test_ram_allocator_bounds_for_all_presets(self) -> None:
        from z52patch.target import Z52_C120_PROFILE

        b = Z52_C120_PROFILE.budgets
        for pname, feats in PRESETS.items():
            resolved = resolve_features(list(feats))
            ram = RamAllocator.from_target(
                Z52_C120_PROFILE, allow_ext=True, allow_patch_ext=True
            )
            for feat in resolved:
                if feat.ram_bytes > 0:
                    ram.reserve(
                        feat.name,
                        feat.ram_bytes,
                        align=feat.ram_align,
                        arena=str(getattr(feat, "ram_arena", "auto")),
                    )
            self.assertLessEqual(
                ram.cursor - STATE_RAM_VA,
                0xD000,
                f"Preset '{pname}' RAM {ram.cursor - STATE_RAM_VA:#x} intrudes into +0xD000 driver/loader area",
            )
            self.assertLessEqual(ram.ext_cursor, b.ext_ram_limit_va)
            self.assertLessEqual(
                ram.patch_ext_cursor,
                b.patch_ext_ram_limit_va,
                f"Preset '{pname}' patch_ext RAM {ram.patch_ext_cursor:#x} exceeds staging boundary",
            )

    def test_zero_direct_firmware_target_imports_outside_target_py(self) -> None:
        import ast

        checked: list[Path] = [
            ROOT / "patch.py",
            ROOT / "tools" / "z52_ptp.py",
            ROOT / "tools" / "selftest.py",
            ROOT / "tools" / "qemu_harness.py",
            ROOT / "tools" / "z52_ctl.py",
            ROOT / "tools" / "qemu_ptp_e2e.py",
            ROOT / "tools" / "qemu_observer_e2e.py",
            ROOT / "tools" / "color_eval.py",
            *(ROOT / "z52patch").rglob("*.py"),
            *(ROOT / "features").rglob("*.py"),
            *(ROOT / "tools" / "ptp").rglob("*.py"),
        ]
        target_py = (ROOT / "z52patch" / "target.py").resolve()
        offenders: list[str] = []
        for path in sorted({p.resolve() for p in checked}):
            if path == target_py:
                continue
            tree = ast.parse(path.read_text(encoding="utf-8"), filename=str(path))
            for node in ast.walk(tree):
                if isinstance(node, ast.Import):
                    for alias in node.names:
                        if alias.name == "firmware" or alias.name.startswith("firmware."):
                            offenders.append(f"{path.relative_to(ROOT)}:{node.lineno} import {alias.name}")
                elif isinstance(node, ast.ImportFrom):
                    mod = node.module or ""
                    if mod == "firmware" or mod.startswith("firmware."):
                        offenders.append(f"{path.relative_to(ROOT)}:{node.lineno} from {mod}")
        self.assertEqual(offenders, [], f"Direct firmware.<target> import(s) leaked outside target.py:\n" + "\n".join(offenders))

    def test_features_import_ui_schema_directly_and_arena_stays_layered(self) -> None:
        import ast

        ui_schema_names = {
            "PageSpec",
            "SubPageSpec",
            "Text",
            "ChoiceWidget",
            "ToggleWidget",
            "PanelRowSpec",
            "PanelWidget",
            "ListWidget",
            "FilePickerWidget",
            "AssetManagerWidget",
            "InfoViewerWidget",
        }
        offenders: list[str] = []
        for path in sorted((ROOT / "features").rglob("*.py")):
            tree = ast.parse(path.read_text(encoding="utf-8"), filename=str(path))
            for node in ast.walk(tree):
                if isinstance(node, ast.ImportFrom) and node.module in ("z52patch.menu_gen", "z52patch.builder"):
                    for alias in node.names:
                        if alias.name in ui_schema_names:
                            offenders.append(f"{path.relative_to(ROOT)}:{node.lineno} from {node.module} import {alias.name}")
        self.assertEqual(
            offenders,
            [],
            "Feature declarations must import UI schema types directly from z52patch.ui_schema:\n" + "\n".join(offenders),
        )

        # runtime/services/z52_arena.h must NOT depend on runtime/ui/ or features/
        arena_h = (ROOT / "runtime" / "services" / "z52_arena.h").read_text(encoding="utf-8")
        for forbidden in ("z52_ui_", "z52_menu_", "z52_view_stack", "z52_widgets", "fw_api.h"):
            self.assertNotIn(forbidden, arena_h)

        # runtime/ui/z52_ui_memory.{h,c} must stay cleanly below ViewStack/Widgets/MenuKit/FW
        for fname in ("z52_ui_memory.h", "z52_ui_memory.c"):
            txt = (ROOT / "runtime" / "ui" / fname).read_text(encoding="utf-8")
            for forbidden in ("z52_view_stack", "z52_widgets", "z52_menu_kit", "fw_api.h"):
                self.assertNotIn(forbidden, txt, f"{fname} must not depend on {forbidden}")

        # Legacy pre-v4 UI shims and dead fields must stay completely deleted (zero compatibility forwarding)
        self.assertFalse((ROOT / "z52patch" / "ui_bar_pngs.py").exists(), "Legacy ui_bar_pngs.py must be deleted")
        self.assertFalse((ROOT / "runtime" / "ui" / "z52_ui_bars.c").exists(), "Legacy z52_ui_bars.c must be deleted")
        for rel_p, legacy_syms in (
            ("runtime/ui/z52_ui_kit.h", ("am_pop_to_home", "z52_ui_format_bar", "title_buf", "bar_window", "bar_active", "bar_item_idx")),
            ("runtime/ui/z52_ui_kit.c", ("z52_ui_format_bar",)),
            ("runtime/ui/z52_widgets.h", ("z52_widget_post_dispatch", "stays_on_pick", "intercepts_back", "intercepts_dial", "row_ctx", "z52_ui_row_bar_t", "get_row_bar", "Z52_UI_BAR_SEGMENTS", "row_controls")),
            ("runtime/ui/widgets/choice.c", ("row_controls", "choice_get_row_control")),
            ("runtime/ui/z52_widgets.c", ("z52_widget_post_dispatch",)),
            ("runtime/ui/z52_menu_kit.c", ("z52_menu_ev_ok_exit", "z52_widget_post_dispatch", "menu_bind_utf8", "z52_menu_query_row_bar")),
            ("runtime/ui/z52_view_stack.c", ("vs_zero_bytes",)),
            ("runtime/ui/widgets/asset_mgr.c", ("amw_file_label", "amw_rescan_files", "amw_format_sd_dir_subtitle")),
            ("z52patch/ui_schema.py", ("row_bars", "uses_bars")),
            ("z52patch/menu_gen.py", ("z52_menu_ev_ok_exit", "z52_menu_ok_trans", "ui_bar_pngs", "z52_ui_bar_pngs_gen.h", "row_bars", "row_controls")),
            ("z52patch/png_gen.py", ("ui_bar_pngs", "z52_ui_bar_select_png", "menu_ui_bars")),
        ):
            txt = (ROOT / rel_p).read_text(encoding="utf-8")
            for sym in legacy_syms:
                self.assertIsNone(
                    re.search(rf"\b{re.escape(sym)}\b", txt),
                    f"Legacy symbol {sym!r} must not remain in {rel_p}",
                )

        # C4 layering: runtime/drivers/z52_{vg,gui_object}.{h,c} must NEVER reverse-depend on runtime/ui/
        # and must NEVER hardcode C1.20 ROM/MMIO addresses (those belong in firmware/<target>/).
        for drv_name in ("z52_vg.h", "z52_vg.c", "z52_gui_object.h", "z52_gui_object.c"):
            txt = (ROOT / "runtime" / "drivers" / drv_name).read_text(encoding="utf-8")
            for forbidden in ("z52_ui_kit", "z52_ui_draw", "z52_menu_kit", "z52_view_stack", "z52_widgets"):
                self.assertNotIn(forbidden, txt, f"{drv_name} must not reverse-depend on {forbidden}")
            for raw_addr in ("0x402F", "0x4033", "0x403A", "0x403B", "0x403F", "0x4040", "0x0A16"):
                self.assertNotIn(raw_addr.lower(), txt.lower(), f"{drv_name} must not hardcode C1.20 address {raw_addr}")

    def test_load_target_and_cli_target_flag(self) -> None:
        import sys
        from z52patch.target import Z52_C120_PROFILE, load_target

        self.assertIs(load_target(), Z52_C120_PROFILE)
        self.assertIs(load_target("z52_c120"), Z52_C120_PROFILE)
        with self.assertRaises(ValueError):
            load_target("nonexistent_target")
        with self.assertRaises(ValueError):
            load_target("../escape")

        ok_layout = subprocess.run(
            [sys.executable, "-B", str(ROOT / "patch.py"), "--target", "z52_c120", "--show-layout"],
            capture_output=True, text=True,
        )
        self.assertEqual(ok_layout.returncode, 0, ok_layout.stderr)
        self.assertIn("z52_c120", ok_layout.stdout)

        bad_patch = subprocess.run(
            [sys.executable, "-B", str(ROOT / "patch.py"), "--target", "no_such_cam", "--show-layout"],
            capture_output=True, text=True,
        )
        self.assertNotEqual(bad_patch.returncode, 0)

        ok_ptp = subprocess.run(
            [sys.executable, "-B", str(ROOT / "tools" / "z52_ptp.py"), "--target", "z52_c120", "--help-cmds"],
            capture_output=True, text=True,
        )
        self.assertEqual(ok_ptp.returncode, 0, ok_ptp.stderr)

        bad_ptp = subprocess.run(
            [sys.executable, "-B", str(ROOT / "tools" / "z52_ptp.py"), "--target", "no_such_cam", "info"],
            capture_output=True, text=True,
        )
        self.assertNotEqual(bad_ptp.returncode, 0)

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_missing_ram_slot_triggers_compile_error(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            gen_dir = prepare_target_gen_dir(td_p / "_gen")
            cases: tuple[tuple[str, Path | str, list[Path]], ...] = (
                ("z52_lv_pipe.c", ROOT / "runtime" / "drivers" / "z52_lv_pipe.c", []),
                ("z52_mp_disp.c", ROOT / "runtime" / "drivers" / "z52_mp_disp.c", []),
                ("z52_osd_badge.c", ROOT / "runtime" / "drivers" / "z52_osd_badge.c", []),
                (
                    "nraw_opengate.h",
                    '#include "nraw_opengate.h"\nvoid z52_probe_og(void) { (void)z52_nraw_og_state(); }\n',
                    [ROOT / "features" / "video" / "nraw_opengate"],
                ),
                (
                    "z52_log_lut.h",
                    '#include "z52_log_lut.h"\nvoid z52_probe_lut(void) { (void)z52_log_lut_state(); }\n',
                    [ROOT / "features" / "video" / "log_lut"],
                ),
                (
                    "raw_precapture.c",
                    ROOT / "features" / "photo" / "raw_precapture" / "raw_precapture.c",
                    [ROOT / "features" / "photo" / "raw_precapture"],
                ),
                (
                    "live_photo_internal.h",
                    '#include "live_photo_internal.h"\nvoid z52_probe_lp(void) { (void)lp_state(); }\n',
                    [ROOT / "features" / "photo" / "live_photo"],
                ),
                (
                    "z52_menu_kit.c",
                    ROOT / "runtime" / "ui" / "z52_menu_kit.c",
                    [td_p / "_menu_pool_stub"],
                ),
            )
            stub_dir = td_p / "_menu_pool_stub"
            stub_dir.mkdir(parents=True, exist_ok=True)
            (stub_dir / "z52_menu_gen.h").write_text("#define Z52_UI_MENU_USES_POOL 1u\n", encoding="utf-8")
            (stub_dir / "z52_ram_slots.h").write_text("/* intentionally empty: missing Z52_RAM_UI_POOL_VA */\n", encoding="utf-8")
            for label, src_or_code, extra_inc in cases:
                with self.subTest(src=label):
                    if isinstance(src_or_code, Path):
                        src_path = src_or_code
                    else:
                        src_path = td_p / f"probe_{label.replace('.', '_')}.c"
                        src_path.write_text(src_or_code, encoding="utf-8")
                    res = compile_aarch64_object(
                        src_path,
                        include_dirs=[gen_dir, ROOT / "firmware" / "z52_c120", *RUNTIME_INCLUDE_DIRS, *extra_inc],
                        out_obj=td_p / f"{label}.o",
                    )
                    self.assertNotEqual(res.returncode, 0, f"{label} MUST fail without z52_ram_slots.h")
                    self.assertIn("must be provided by generated z52_ram_slots.h", res.stderr)

    def test_mock_target_isolation_layout_hooks_and_manifest_roundtrip(self) -> None:
        from features.video.nraw_opengate.feature import NrawOpengateFeature
        from z52patch.target import load_target, make_mock_target_profile
        from z52patch.manifest import (
            compute_loader_abi_hash,
            verify_loader_manifest,
            write_loader_manifest,
        )
        from z52patch.slots import REQUIRED_LOADER_SYMBOLS, slots_for_profile
        from z52patch.wl_patch import RuntimeDataPatcher

        base = load_target("z52_c120")

        # TargetProfile.format_layout_table must handle patch_ext_ram_size == 0 without negative sizes
        no_pext = make_mock_target_profile(
            base,
            id="mock_no_pext",
            name="Mock No Patch-Ext",
            budget_overrides={
                "patch_ext_ram_size": 0,
                "patch_ext_ram_code_va": 0,
                "patch_ext_ram_va": 0,
                "patch_ext_ram_limit_va": 0,
            },
        )
        tbl = no_pext.format_layout_table()
        self.assertNotIn(" -", tbl)
        self.assertIn(f"{no_pext.budgets.effective_wl_code_max // 1024} KiB", tbl)

        # NrawOpengateFeature.hooks(target) must honor target's overridden hooks/funcs
        alt_site = 0x41030004
        alt_callee = 0x41030100
        mock_og = make_mock_target_profile(
            base,
            id="mock_og",
            fw_funcs={"fw_nraw_rate_row": alt_callee},
            fw_hooks={"nraw_rate_0": (alt_site, alt_callee)},
        )
        og_hooks = NrawOpengateFeature().hooks(mock_og)
        self.assertTrue(
            any(h.target_va == alt_site and h.orig_callee == alt_callee for h in og_hooks),
            "NrawOpengateFeature.hooks(target) ignored target overrides",
        )

        # RuntimeDataPatcher must check writable .data bounds against img.target, not default z52_c120
        class _DummyImg:
            def __init__(self, target):
                self.target = target
            def read(self, va: int, n: int) -> bytes:
                return b"\x00" * n

        mock_data = make_mock_target_profile(base, id="mock_data")
        object.__setattr__(mock_data, "data_va", 0xB00000000)
        object.__setattr__(mock_data, "data_bytes", 0x10000)
        patcher = RuntimeDataPatcher(_DummyImg(mock_data))  # type: ignore[arg-type]
        patcher.put_u64(0xB00000100, 0x1234, "in-bounds mock data")
        with self.assertRaises(ValueError):
            patcher.put_u64(base.data_va, 0x1234, "z52_c120 data_va must be rejected for mock_data")

        # write_loader_manifest + verify_loader_manifest round-trip with shifted target budgets
        mock_ldr = make_mock_target_profile(
            base,
            id="mock_ldr",
            budget_overrides={
                "cave_code_start": 0x408D0000,
                "wl_load_va": 0x40910000,
                "patch_ext_ram_code_va": 0x40AC0000,
                "state_ram_va": 0x0A166F0000,
                "feature_ram_limit_va": 0x0A166FB000,
                "loader_stack_va": 0x0A166FB000,
                "isp_mipu_ram_va": 0x0A166FD000,
                "disp_va_ram_va": 0x0A166FE000,
                "loader_ram_va": 0x0A166FF000,
            },
        )
        rel_slots = slots_for_profile("release", target=mock_ldr)
        lhash, crc = compute_loader_abi_hash(b"mock-loader", hook_slots=rel_slots, target=mock_ldr.id, profile="release")
        lid = 1 if crc == 0 else crc
        syms = {name: mock_ldr.budgets.cave_code_start + 0x100 + i * 4 for i, name in enumerate(REQUIRED_LOADER_SYMBOLS)}
        for i, s in enumerate(rel_slots):
            syms[s.tramp_sym] = mock_ldr.budgets.cave_code_start + 0x1000 + i * 4
        with tempfile.TemporaryDirectory() as td:
            mpath = Path(td) / "loader_manifest.json"
            write_loader_manifest(
                mpath,
                loader_hash=lhash,
                loader_id=lid,
                hook_slots=rel_slots,
                profile="release",
                pre_backfill_crc32=crc,
                loader_symbols=syms,
                target_profile=mock_ldr,
            )
            val = verify_loader_manifest(
                mpath,
                expected_profile="release",
                verify_companion=False,
                target_profile=mock_ldr,
            )
            self.assertEqual(val.target, "mock_ldr")
            self.assertEqual(val.load_va, 0x40910000)
            self.assertEqual(val.state_ram_va, 0x0A166F0000)
            self.assertEqual(val.loader_ram_va, 0x0A166FF000)


class TestCoreMemoryPrimitives(unittest.TestCase):
    """Host C verification of z52_mem_copy64 strict-aliasing safety & alignment boundary cases."""

    @unittest.skipUnless(shutil.which("clang") or shutil.which("cc"), "host C compiler required")
    def test_z52_mem_copy64_strict_aliasing_and_alignments(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc")
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "z52_mem.h"

typedef struct test_pkt {
    uint32_t tag;
    uint16_t a;
    uint16_t b;
    uint64_t val;
    uint32_t tail[3];
} test_pkt_t;

/* Non-inlined strict-aliasing stress: caller writes typed struct fields, copies through
 * z52_mem_copy64 across 4-mod-8 and 0-mod-8 offsets, then reads back typed fields. */
__attribute__((noinline))
static uint64_t strict_alias_roundtrip(uint32_t seed, size_t off_in_u32) {
    uint32_t raw_src[32];
    uint32_t raw_dst[32];
    memset(raw_src, 0xA5, sizeof(raw_src));
    memset(raw_dst, 0x5A, sizeof(raw_dst));

    test_pkt_t in_pkt;
    in_pkt.tag     = 0xCAFE0000u ^ seed;
    in_pkt.a       = (uint16_t)(seed * 3u + 1u);
    in_pkt.b       = (uint16_t)(seed * 7u + 5u);
    in_pkt.val     = ((uint64_t)seed << 32) | (uint64_t)(seed ^ 0x13579BDFu);
    in_pkt.tail[0] = seed + 11u;
    in_pkt.tail[1] = seed + 22u;
    in_pkt.tail[2] = seed + 33u;

    uint8_t *slot_src = (uint8_t *)&raw_src[off_in_u32]; /* 0 mod 8 if even, 4 mod 8 if odd */
    uint8_t *slot_dst = (uint8_t *)&raw_dst[off_in_u32];
    z52_mem_copy64(slot_src, &in_pkt, sizeof(in_pkt));
    z52_mem_copy64(slot_dst, slot_src, sizeof(in_pkt));

    test_pkt_t out_pkt;
    z52_mem_zero(&out_pkt, sizeof(out_pkt));
    z52_mem_copy64(&out_pkt, slot_dst, sizeof(out_pkt));
    assert(out_pkt.tag == in_pkt.tag);
    assert(out_pkt.a == in_pkt.a && out_pkt.b == in_pkt.b);
    assert(out_pkt.val == in_pkt.val);
    assert(out_pkt.tail[0] == in_pkt.tail[0]);
    assert(out_pkt.tail[1] == in_pkt.tail[1]);
    assert(out_pkt.tail[2] == in_pkt.tail[2]);
    return out_pkt.val ^ (uint64_t)out_pkt.tag;
}

int main(void) {
    /* 1. Strict-aliasing round-trips at 0 mod 8 (off=2) and 4 mod 8 (off=1, 3) */
    for (uint32_t s = 1u; s <= 16u; s++) {
        uint64_t r0 = strict_alias_roundtrip(s, 2u);
        uint64_t r4 = strict_alias_roundtrip(s, 1u);
        uint64_t r4b = strict_alias_roundtrip(s, 3u);
        assert(r0 == r4 && r4 == r4b);
    }

    /* 2. Exhaustive alignment matrix (0..7 x 0..7) x boundary lengths with guard canaries */
    static const size_t k_lens[] = {
        0u, 1u, 2u, 3u, 4u, 5u, 7u, 8u, 9u, 12u, 15u, 16u, 17u,
        24u, 31u, 32u, 33u, 48u, 63u, 64u, 65u, 100u, 127u, 128u, 129u, 255u, 256u, 257u
    };
    uint8_t src_buf[320] __attribute__((aligned(16)));
    uint8_t dst_buf[320] __attribute__((aligned(16)));

    for (size_t i = 0u; i < sizeof(src_buf); i++) {
        src_buf[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);
    }

    for (size_t so = 0u; so < 8u; so++) {
        for (size_t doff = 0u; doff < 8u; doff++) {
            for (size_t li = 0u; li < sizeof(k_lens) / sizeof(k_lens[0]); li++) {
                size_t n = k_lens[li];
                memset(dst_buf, 0xCC, sizeof(dst_buf));
                z52_mem_copy64(dst_buf + 8u + doff, src_buf + 8u + so, n);
                for (size_t k = 0u; k < 8u + doff; k++) {
                    assert(dst_buf[k] == 0xCCu);
                }
                assert(memcmp(dst_buf + 8u + doff, src_buf + 8u + so, n) == 0);
                for (size_t k = 8u + doff + n; k < sizeof(dst_buf); k++) {
                    assert(dst_buf[k] == 0xCCu);
                }
            }
        }
    }

    /* 3. Volatile copy/zero and barriers smoke check */
    volatile uint8_t vbuf[32];
    uint8_t out_v[32];
    z52_mem_zero_vol(vbuf, sizeof(vbuf));
    z52_mem_copy_to_vol(vbuf, src_buf, sizeof(vbuf));
    z52_mem_wmb();
    z52_mem_mb();
    z52_mem_rmb();
    z52_mem_copy_from_vol(out_v, vbuf, sizeof(out_v));
    assert(memcmp(out_v, src_buf, sizeof(out_v)) == 0);
    return 0;
}
"""
        compile_and_run_host_c(
            self,
            harness,
            extra_flags=("-Wall", "-Wextra", "-Werror", "-fstrict-aliasing"),
            compiler=cc,
            exe_name="test_z52_mem_copy64",
        )

    @unittest.skipUnless(shutil.which("clang") or shutil.which("cc"), "host C compiler required")
    def test_z52_crc32_vectors_and_chunked_streaming(self) -> None:
        import zlib

        cc = shutil.which("clang") or shutil.which("cc")
        payload = bytes(((i * 73 + (i >> 3) * 19 + 0x5A) & 0xFF) for i in range(4099))
        expected_payload_crc = zlib.crc32(payload) & 0xFFFFFFFF
        harness = f"""
#include <assert.h>
#include <stddef.h>
#include <stdint.h>

#include "z52_crc32.h"

int main(void) {{
    /* 1. Standard IEEE 802.3 test vectors */
    assert(z52_crc32(NULL, 0u) == 0x00000000u);
    assert(z52_crc32("", 0u) == 0x00000000u);
    static const char k_check[] = "123456789";
    assert(z52_crc32(k_check, 9u) == 0xCBF43926u);
    static const uint8_t k_zero32[32] = {{ 0 }};
    assert(z52_crc32(k_zero32, 32u) == 0x190A55ADu);

    /* 2. Streaming equivalence across prime & mixed chunk boundaries */
    uint8_t data[4099];
    for (size_t i = 0u; i < sizeof(data); i++) {{
        data[i] = (uint8_t)((i * 73u + (i >> 3) * 19u + 0x5Au) & 0xFFu);
    }}
    const uint32_t expected = {expected_payload_crc:#010x}u;
    assert(z52_crc32(data, sizeof(data)) == expected);

    static const size_t k_steps[] = {{ 1u, 2u, 3u, 5u, 7u, 13u, 64u, 257u, 1024u, 4099u }};
    for (size_t si = 0u; si < sizeof(k_steps) / sizeof(k_steps[0]); si++) {{
        size_t step = k_steps[si];
        uint32_t st = Z52_CRC32_INIT;
        for (size_t off = 0u; off < sizeof(data); off += step) {{
            size_t n = sizeof(data) - off;
            if (n > step) n = step;
            st = z52_crc32_update(st, data + off, n);
        }}
        assert(z52_crc32_final(st) == expected);
    }}

    /* Mixed irregular chunking with zero-length & NULL no-op updates */
    uint32_t st = Z52_CRC32_INIT;
    size_t pos = 0u;
    static const size_t k_pattern[] = {{ 0u, 1u, 0u, 17u, 3u, 128u, 7u, 511u, 2u, 37u }};
    size_t pi = 0u;
    while (pos < sizeof(data)) {{
        size_t n = k_pattern[pi % (sizeof(k_pattern) / sizeof(k_pattern[0]))];
        pi++;
        if (n > sizeof(data) - pos) n = sizeof(data) - pos;
        st = z52_crc32_update(st, (n == 0u) ? NULL : (data + pos), n);
        pos += n;
    }}
    assert(z52_crc32_final(st) == expected);
    return 0;
}}
"""
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            main_c = td_p / "test_crc32.c"
            main_c.write_text(harness, encoding="utf-8")
            compile_and_run_host_c(
                self,
                [ROOT / "runtime" / "services" / "z52_crc32.c", main_c],
                extra_flags=("-Wall", "-Wextra", "-Werror"),
                compiler=cc,
                work_dir=td_p,
                exe_name="test_z52_crc32",
            )

    def test_c5_asset_service_layering_zero_residue_and_on_demand_linking(self) -> None:
        """C5 hard guards: zero dual-track/legacy residue, strict layering, single-owner card_cfg, on-demand link."""
        from z52patch.plan import plan_build
        from z52patch.target import Z52_C120_PROFILE

        # 1. z52_fs_replace.c deleted (zero dual-track writing)
        self.assertFalse((ROOT / "runtime" / "services" / "z52_fs_replace.c").exists())

        # 2. Zero residue of removed legacy codec/UI/FS write APIs in runtime/ and features/
        removed_syms = (
            "z52_fs_replace_file",
            "z52_zpl_import_cube",
            "z52_zpl_load_slot",
            "z52_zpl_delete_slot",
            "z52_zvl_import_cube",
            "z52_zvl_load_slot",
            "z52_zvl_delete_slot",
            "z52_wav_import_to_slot",
            "z52_zsm_read_header",
            "z52_zsm_load_slot",
            "z52_zsm_delete_slot",
            "wav_open_rel",
            "z52_ui_ensure_asset_dirs",
        )
        for base in (ROOT / "runtime", ROOT / "features"):
            for src in base.rglob("*"):
                if src.suffix not in (".c", ".h"):
                    continue
                txt = src.read_text(encoding="utf-8")
                for sym in removed_syms:
                    self.assertNotIn(sym, txt, f"Removed legacy symbol '{sym}' leaked in {src}")

        # 3. z52_file_browse & z52_asset_svc layering: zero UI/codec reverse deps, zero 0x0A165DFFC0, zero raw C1.20 addrs
        for rel in (
            "runtime/services/z52_file_browse.h",
            "runtime/services/z52_file_browse.c",
            "runtime/services/z52_asset_svc.h",
            "runtime/services/z52_asset_svc.c",
        ):
            txt = (ROOT / rel).read_text(encoding="utf-8")
            for forbidden_inc in (
                "z52_ui_kit.h", "z52_widgets.h", "z52_view_stack.h", "z52_i18n.h",
                "z52_cube_fit.h", "z52_wav_io.h", "Z52_FS_DIR_CTX_VA",
            ):
                self.assertNotIn(forbidden_inc, txt, f"Forbidden dependency '{forbidden_inc}' in {rel}")
            self.assertNotRegex(txt, r"0x0?A165DFFC0", f"Raw dir ctx address leaked in {rel}")
            self.assertNotRegex(txt, r"0x40[0-9A-Fa-f]{6}|0x0A0[0-9A-Fa-f]{7}", f"Raw C1.20 address leaked in {rel}")

        # 4. Single-owner card_cfg: no feature under features/ calls z52_card_cfg_{load,commit,set_bytes,get_bytes}
        for src in (ROOT / "features").rglob("*.c"):
            txt = src.read_text(encoding="utf-8")
            for fn in ("z52_card_cfg_load", "z52_card_cfg_commit", "z52_card_cfg_set_bytes", "z52_card_cfg_get_bytes"):
                self.assertNotIn(fn, txt, f"Feature {src} violated single-owner card_cfg by calling {fn}")

        # 5. On-demand linking & RAM isolation across feature subsets
        p_pcnnp = plan_build(["gate", "pcnnp_af"], mode="dynamic", profile="debug", target=Z52_C120_PROFILE)
        pcnnp_srcs = {p.name for p in p_pcnnp.linked_sources}
        self.assertNotIn("z52_asset_svc.c", pcnnp_srcs)
        self.assertNotIn("asset_mgr.c", pcnnp_srcs)
        self.assertNotIn("z52_card_cfg.c", pcnnp_srcs)
        self.assertNotIn("asset_svc", p_pcnnp.ram_slots_dict)
        self.assertNotIn("card_cfg", p_pcnnp.ram_slots_dict)

        p_log = plan_build(["gate", "log"], mode="dynamic", profile="release", target=Z52_C120_PROFILE)
        log_srcs = {p.name for p in p_log.linked_sources}
        self.assertNotIn("z52_file_browse.c", log_srcs)
        self.assertNotIn("z52_asset_svc.c", log_srcs)
        self.assertNotIn("file_browse", p_log.ram_slots_dict)
        self.assertNotIn("asset_svc", p_log.ram_slots_dict)
        self.assertNotIn("card_cfg", p_log.ram_slots_dict)

        p_photo = plan_build(["gate", "photo_lut"], mode="dynamic", profile="release", target=Z52_C120_PROFILE)
        photo_srcs = {p.name for p in p_photo.linked_sources}
        self.assertIn("z52_file_browse.c", photo_srcs)
        self.assertIn("z52_asset_svc.c", photo_srcs)
        self.assertIn("z52_card_cfg.c", photo_srcs)
        self.assertNotIn("z52_cube_fit_video.c", photo_srcs)
        self.assertNotIn("z52_wav_io.c", photo_srcs)
        self.assertNotIn("shutter_work", p_photo.ram_slots_dict)
        self.assertNotIn("staging_arb", p_photo.ram_slots_dict)

        p_shutter = plan_build(["gate", "shutter_sound"], mode="dynamic", profile="release", target=Z52_C120_PROFILE)
        self.assertNotIn("shutter_work", p_shutter.ram_slots_dict)
        self.assertIn("staging_arb", p_shutter.ram_slots_dict)
        self.assertEqual(p_shutter.ram_slots_dict["staging_arb"]["size"], 64)
        self.assertEqual(p_shutter.staging_owners_dict, {"0": "NONE", "1": "SHUTTER"})
        self.assertNotIn("z52_lut_io.h", (ROOT / "features" / "audio" / "shutter_sound" / "shutter_sound.c").read_text(encoding="utf-8"))
        self.assertNotIn("z52_lut_io.h", (ROOT / "runtime" / "codecs" / "z52_wav_io.c").read_text(encoding="utf-8"))
        # Staging owner IDs must be BuildPlan-generated SSOT, never hardcoded in Layer-2 or proto.py
        staging_h = (ROOT / "runtime" / "services" / "z52_staging_pool.h").read_text(encoding="utf-8")
        for feat_owner in ("PTP_FS", "PTP_SNAP", "PCNNP", "SHUTTER"):
            self.assertNotIn(f"Z52_STAGE_OWNER_{feat_owner}", staging_h)
        from tools.ptp.proto import format_stage_owner
        self.assertEqual(format_stage_owner(0), "NONE")
        self.assertEqual(format_stage_owner(3), "OWNER_3")
        self.assertEqual(format_stage_owner(3, {3: "PCNNP"}), "PCNNP")

        # 6. Missing Z52_RAM_FILE_BROWSE_VA / Z52_RAM_ASSET_SVC_VA MUST trigger #error on AArch64 compile
        if shutil.which("clang"):
            with tempfile.TemporaryDirectory() as td:
                gen_dir = prepare_target_gen_dir(Path(td))
                (gen_dir / "z52_ram_slots.h").write_text("/* intentionally empty */\n", encoding="utf-8")
                for svc_c in (
                    ROOT / "runtime" / "services" / "z52_file_browse.c",
                    ROOT / "runtime" / "services" / "z52_asset_svc.c",
                ):
                    res = compile_aarch64_object(
                        svc_c,
                        include_dirs=[
                            gen_dir,
                            ROOT / "firmware" / "z52_c120",
                            ROOT / "runtime" / "core",
                            ROOT / "runtime" / "services",
                        ],
                        out_obj=gen_dir / f"{svc_c.stem}.o",
                    )
                    self.assertNotEqual(res.returncode, 0, f"{svc_c.name} MUST fail with #error when RAM slot missing")

    def test_c6_photo_lut_zero_legacy_residuals_and_single_feature_isolation(self) -> None:
        """C6 (Phase 3B) hard guard: single Photo LUT root panel, zero legacy entries/callbacks, clean solo builds."""
        from features import PRESETS, REGISTRY
        from z52patch.plan import plan_build
        from z52patch.target import Z52_C120_PROFILE

        # 1. Single root PageSpec for photo_lut; legacy root pages physically deleted
        photo_specs = REGISTRY["photo_lut"]().menu_items()
        self.assertEqual([s.id for s in photo_specs], ["photo_lut"])
        self.assertEqual(photo_specs[0].widget_kind, "panel")
        all_ids = [s.id for cls in REGISTRY.values() for s in cls().menu_items()]
        self.assertNotIn("photo_lut_strength", all_ids)
        self.assertNotIn("photo_lut_mgr", all_ids)

        # 2. Setting c_name photo_lut_strength & z52_ctl.py diagnostic field preserved
        setting_c_names = {s.c_name for s in REGISTRY["photo_lut"]().settings()}
        self.assertIn("photo_lut_strength", setting_c_names)
        self.assertIn('"photo_lut_strength"', (ROOT / "tools" / "z52_ctl.py").read_text(encoding="utf-8"))

        # 3. Legacy callback symbols zero residual across entire code tree
        forbidden_syms = (
            "z52_photo_lut_strength_menu_get",
            "z52_photo_lut_strength_menu_pick",
        )
        for scan_root in (ROOT / "features", ROOT / "runtime", ROOT / "z52patch"):
            for p in scan_root.rglob("*"):
                if p.suffix not in (".c", ".h", ".py"):
                    continue
                txt = p.read_text(encoding="utf-8", errors="ignore")
                for sym in forbidden_syms:
                    self.assertNotIn(sym, txt, f"Legacy symbol '{sym}' leaked in {p.relative_to(ROOT)}")

        # 4. Solo photo_lut builds in both release & debug have ZERO video LUT / shutter / debug tool deps
        for prof in ("release", "debug"):
            p_solo = plan_build(["gate", "photo_lut"], mode="dynamic", profile=prof, target=Z52_C120_PROFILE)
            self.assertEqual([m.spec.id for m in p_solo.menus], ["photo_lut"])
            self.assertEqual(p_solo.menus[0].max_depth, 4)
            self.assertEqual(
                p_solo.menus[0].deepest_path,
                ("photo_lut", "photo_lut_manage", "file_picker", "slots"),
            )
            solo_srcs = {s.path.name for s in p_solo.sources if s.status == "linked"}
            for banned in ("z52_log_lut.c", "shutter_sound.c", "z52_cube_fit_video.c", "z52_wav_io.c",
                           "z52_ptp_debug.c", "z52_observer.c"):
                self.assertNotIn(banned, solo_srcs, f"Solo photo_lut ({prof}) must not link {banned}")
            self.assertNotIn("shutter_work", p_solo.ram_slots_dict)

        # 5. Full preset in both release & debug has exactly ONE photo_lut root entry
        for prof in ("release", "debug"):
            feats = list(PRESETS["full"])
            if prof == "debug":
                feats = [*feats, "ptp_debug", "observer"]
            p_full = plan_build(feats, mode="dynamic", profile=prof, target=Z52_C120_PROFILE)
            photo_lut_menus = [m for m in p_full.menus if m.feature == "photo_lut"]
            self.assertEqual([m.spec.id for m in photo_lut_menus], ["photo_lut"])

    def test_c7_full_migration_zero_legacy_residuals_and_isolation(self) -> None:
        """C7 (Phase 3C) hard guard: 2->1 log_lut/shutter_sound, FilePicker pcnnp_af, dir_items[64] deleted."""
        from features import PRESETS, REGISTRY
        from z52patch.plan import plan_build
        from z52patch.target import Z52_C120_PROFILE

        # 1. Consolidated root PageSpecs: log_lut (1), shutter_sound (1), pcnnp_af (1 with FilePicker subpage)
        self.assertEqual([s.id for s in REGISTRY["log_lut"]().menu_items()], ["log_lut"])
        self.assertEqual(REGISTRY["log_lut"]().menu_items()[0].widget_kind, "panel")
        self.assertEqual([s.id for s in REGISTRY["shutter_sound"]().menu_items()], ["shutter_sound"])
        self.assertEqual(REGISTRY["shutter_sound"]().menu_items()[0].widget_kind, "panel")
        pcnnp_specs = REGISTRY["pcnnp_af"]().menu_items()
        self.assertEqual([s.id for s in pcnnp_specs], ["pcnnp_af"])
        self.assertEqual([sp.id for sp in pcnnp_specs[0].subpages], ["pcnnp_af_model", "pcnnp_af_slots", "pcnnp_af_err"])
        self.assertEqual(pcnnp_specs[0].subpages[0].widget_kind, "file_picker")
        self.assertEqual(pcnnp_specs[0].subpages[1].widget_kind, "panel")
        self.assertEqual(pcnnp_specs[0].subpages[2].widget_kind, "info_viewer")

        all_ids = [s.id for cls in REGISTRY.values() for s in cls().menu_items()]
        for removed_id in ("photo_lut_strength", "photo_lut_mgr", "log_lut_mgr", "shutter_sound_mgr"):
            self.assertNotIn(removed_id, all_ids)

        # 2. Zero residue of deleted fixed-RAM directory table, private model page, and legacy pick callbacks
        forbidden_tokens = (
            "dir_items",
            "am_file_count",
            "am_selected_file",
            "Z52_UI_MAX_DIR_FILES",
            '"log_lut_mgr"',
            '"shutter_sound_mgr"',
            "shutter_sound_mgr",
            "k_z52_pcnnp_model_binding",
            "z52_log_lut_menu_pick",
            "z52_shutter_sound_menu_pick",
        )
        for scan_root in (ROOT / "features", ROOT / "runtime", ROOT / "z52patch"):
            for p in scan_root.rglob("*"):
                if p.suffix not in (".c", ".h", ".py"):
                    continue
                txt = p.read_text(encoding="utf-8", errors="ignore")
                for tok in forbidden_tokens:
                    self.assertNotIn(tok, txt, f"Removed legacy token '{tok}' leaked in {p.relative_to(ROOT)}")

        # 3. Single-feature isolation for log_lut, shutter_sound, and pcnnp_af
        for prof in ("release", "debug"):
            p_log = plan_build(["gate", "log", "log_lut"], mode="dynamic", profile=prof, target=Z52_C120_PROFILE)
            self.assertEqual([m.spec.id for m in p_log.menus], ["log", "log_lut"])
            log_srcs = {s.path.name for s in p_log.sources if s.status == "linked"}
            for banned in ("photo_lut.c", "shutter_sound.c", "z52_isp_mipu.c", "z52_wav_io.c"):
                self.assertNotIn(banned, log_srcs)

            p_sht = plan_build(["gate", "shutter_sound"], mode="dynamic", profile=prof, target=Z52_C120_PROFILE)
            self.assertEqual([m.spec.id for m in p_sht.menus], ["shutter_sound"])
            sht_srcs = {s.path.name for s in p_sht.sources if s.status == "linked"}
            for banned in ("photo_lut.c", "z52_log_lut.c", "z52_isp_mipu.c", "z52_cube_fit.c"):
                self.assertNotIn(banned, sht_srcs)

        p_pcn = plan_build(["gate", "pcnnp_af"], mode="dynamic", profile="debug", target=Z52_C120_PROFILE)
        self.assertEqual([m.spec.id for m in p_pcn.menus], ["pcnnp_af"])
        pcn_srcs = {s.path.name for s in p_pcn.sources if s.status == "linked"}
        self.assertIn("file_picker.c", pcn_srcs)
        self.assertIn("z52_file_browse.c", pcn_srcs)
        for banned in ("z52_asset_svc.c", "asset_mgr.c", "z52_card_cfg.c"):
            self.assertNotIn(banned, pcn_srcs)

        # 4. Full preset menu counts: release=13, debug=13 (includes h265_opengate + h265_bitrate + pcnnp_af + safe_wipe)
        p_rel = plan_build(list(PRESETS["full"]), mode="dynamic", profile="release", target=Z52_C120_PROFILE)
        self.assertEqual(len(p_rel.menus), 13)
        p_dbg = plan_build(
            [*PRESETS["full"], "ptp_debug", "observer"],
            mode="dynamic", profile="debug", target=Z52_C120_PROFILE,
        )
        self.assertEqual(len(p_dbg.menus), 13)

    def test_zero_raw_clang_invocations_in_tests_outside_helpers(self) -> None:
        """Hard AGENTS.md gate: tests/ must use tests.helpers.{compile_and_run_host_c,assert_aarch64_pure_ro}, never raw clang."""
        import ast

        banned_compilers = frozenset({"clang", "cc", "gcc"})
        violations: list[str] = []
        for py in sorted((ROOT / "tests").glob("test_*.py")):
            tree = ast.parse(py.read_text(encoding="utf-8"), filename=str(py))
            for node in ast.walk(tree):
                if isinstance(node, (ast.List, ast.Tuple)) and node.elts:
                    first = node.elts[0]
                    if isinstance(first, ast.Constant) and first.value in banned_compilers:
                        violations.append(f"{py.name}:{node.lineno}: raw compiler argv {first.value!r}")
                    for elt in node.elts:
                        if isinstance(elt, ast.Constant) and elt.value == "--target=aarch64-none-elf":
                            violations.append(f"{py.name}:{node.lineno}: raw AArch64 clang flag")
        self.assertEqual(
            violations,
            [],
            "Raw clang invocations found outside tests/helpers.py:\n  " + "\n  ".join(violations),
        )

    def test_no_blocking_asset_sd_io_in_liveview_ticks(self) -> None:
        """Hard LiveView gate: feature code must never call z52_asset_ensure_dirs() or z52_asset_cfg_sync().

        Directory creation is centralized in runtime/ui/widgets/asset_mgr.c (menu context only);
        z52_asset_cfg_sync() is private (static) to z52_asset_svc.c and ticks may only call
        the zero-I/O fast path z52_asset_cfg_flush_if_dirty().
        """
        violations: list[str] = []
        for c_file in sorted((ROOT / "features").rglob("*.c")):
            src = c_file.read_text(encoding="utf-8")
            rel = c_file.relative_to(ROOT)
            for banned in ("z52_asset_ensure_dirs(", "z52_asset_cfg_sync("):
                if banned in src:
                    violations.append(f"{rel}: forbidden blocking SD asset call {banned!r} in features/")
        self.assertEqual(
            violations,
            [],
            "Blocking SD asset I/O found in features/:\n  " + "\n  ".join(violations),
        )

    def test_slot37_flag_pred_eval_uses_on_demand_gate(self) -> None:
        """Hard LiveView gate: Slot 37 (flag_pred_eval, 0x403A8D98) is ultra-hot during AF/HUD updates.

        wl_patch_init() disarms hooks[37][0] = NULL by default so the resident b_cond_skip trampoline
        takes its 8-instruction zero-FP fast path; every feature registering 'flag_pred_eval' MUST
        manage its demand via z52_slot37_set_demand().
        """
        violations: list[str] = []
        for fpy in sorted((ROOT / "features").rglob("feature.py")):
            if '"flag_pred_eval"' not in fpy.read_text(encoding="utf-8"):
                continue
            feat_dir = fpy.parent
            c_srcs = "\n".join(c.read_text(encoding="utf-8") for c in sorted(feat_dir.glob("*.c")))
            if "z52_slot37_set_demand(" not in c_srcs:
                violations.append(f"{feat_dir.relative_to(ROOT)}: registers flag_pred_eval without z52_slot37_set_demand()")
        self.assertEqual(
            violations,
            [],
            "Slot 37 (flag_pred_eval) subscribers must gate demand via z52_slot37_set_demand():\n  "
            + "\n  ".join(violations),
        )


if __name__ == "__main__":
    unittest.main()
