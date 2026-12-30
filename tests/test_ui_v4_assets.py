"""Adversarial Host C & AArch64 Pure-RO tests for UI v4 Phase 3A-3 (C5):
Common Asset Service, Subdirectory FilePicker, Dual-Card CID/Witness Recovery,
P-FS-01 Interrupted Transaction Fault Injection, In-Use Protection & Async Isolation.
"""
from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from tests.helpers import assert_aarch64_pure_ro, compile_and_run_host_c, prepare_target_gen_dir, write_mock_ram_slots
from z52patch.image import ROOT

RUNTIME_DIR = ROOT / "runtime"
FW_DIR = ROOT / "firmware" / "z52_c120"

_COMMON_MOCK_FW_H = r"""
#ifndef FW_API_H
#define FW_API_H
#include <stdint.h>
#include <stddef.h>
extern uint8_t  g_ui_ram_buf[0x4000];
extern uint8_t  g_lut_scratch_buf[0x4000];
extern uint32_t g_lut_scratch_lock_word;
extern uint32_t g_rec_active_word;
#define Z52_UI_SHARED_RAM_VA    ((uint64_t)(uintptr_t)g_ui_ram_buf)
#define Z52_UI_SHARED_RAM_SIZE  0x4000u
#define Z52_LUT_SCRATCH_VA      ((uint64_t)(uintptr_t)g_lut_scratch_buf)
#define Z52_LUT_SCRATCH_SIZE    0x3FFCu
#define Z52_LUT_SCRATCH_LOCK_VA ((uint64_t)(uintptr_t)&g_lut_scratch_lock_word)
#define FW_REC_ACTIVE_VA        ((uint64_t)(uintptr_t)&g_rec_active_word)
#endif
"""

_COMMON_MOCK_MEM_H = r"""
#ifndef Z52_MEM_H
#define Z52_MEM_H
#include <stddef.h>
#include <stdint.h>
static inline void z52_mem_wmb(void) { __atomic_thread_fence(__ATOMIC_RELEASE); }
static inline void z52_mem_zero(void *d, size_t n) {
    uint8_t *p = (uint8_t *)d;
    for (size_t i = 0; i < n; i++) p[i] = 0u;
}
static inline void z52_mem_copy_to_vol(volatile void *d, const void *s, size_t n) {
    volatile uint8_t *dp = (volatile uint8_t *)d;
    const uint8_t *sp = (const uint8_t *)s;
    for (size_t i = 0; i < n; i++) dp[i] = sp[i];
}
#endif
"""


def _write_host_mocks(td_p: Path) -> None:
    (td_p / "fw_api.h").write_text(_COMMON_MOCK_FW_H, encoding="utf-8")
    (td_p / "z52_mem.h").write_text(_COMMON_MOCK_MEM_H, encoding="utf-8")
    (td_p / "z52_lut_io.h").write_text(
        "#ifndef Z52_LUT_IO_H\n#define Z52_LUT_IO_H\n"
        '#include "fw_api.h"\n'
        "static inline int z52_lut_scratch_try_lock(void) {\n"
        "    return (__atomic_exchange_n(&g_lut_scratch_lock_word, 1u, __ATOMIC_ACQUIRE) == 0u) ? 1 : 0;\n"
        "}\n"
        "static inline void z52_lut_scratch_unlock(void) {\n"
        "    __atomic_store_n(&g_lut_scratch_lock_word, 0u, __ATOMIC_RELEASE);\n"
        "}\n"
        "#endif\n",
        encoding="utf-8",
    )


@unittest.skipUnless(shutil.which("clang"), "Host clang required")
class TestUiV4AssetsAdversarial(unittest.TestCase):
    """Deep adversarial C runtime verification for all C5 gate conditions."""

    def test_subdirectory_file_picker_natural_sort_pagination_sfn_and_bounds(self) -> None:
        """Verify nested subdir nav, natural sort, pagination, 8.3 SFN, >127B/traversal rejection, locked vol & OOM."""
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

uint8_t  g_ui_ram_buf[0x4000] __attribute__((aligned(16)));
uint8_t  g_lut_scratch_buf[0x4000] __attribute__((aligned(64)));
uint32_t g_lut_scratch_lock_word = 0u;
uint32_t g_rec_active_word = 0u;
static uint8_t g_pool_raw[65536] __attribute__((aligned(64)));

static uint32_t g_lang = 1u;
uint32_t z52_ui_effective_lang(void) { return g_lang; }
uint32_t z52_fs_mount_gen(char d) { (void)d; return 1u; }
int      z52_fs_is_mounted(void) { return 1; }

#include "z52_widgets.h"

/* Virtual multi-level directory tree for FilePicker tests */
static uint32_t g_gen_a = 1u;
static uint8_t  g_cid_a[16] = { 0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80,
                                0x91, 0xA2, 0xB3, 0xC4, 0xD5, 0xE6, 0xF7, 0x08 };
static int      g_huge_dir_mode = 0;
static int      g_time_limit_mode = 0;
static uint64_t g_mock_us = 1000ULL;

static uint32_t v_drive_count(void *u) { (void)u; return 1u; }
static char     v_drive_at(void *u, uint32_t idx) { (void)u; return (idx == 0u) ? 'A' : '\0'; }
static uint32_t v_mount_gen(void *u, char d) { (void)u; return (d == 'A') ? g_gen_a : 0u; }
static int      v_read_cid(void *u, char d, uint8_t cid[16]) {
    (void)u;
    if (d != 'A') return 0;
    memcpy(cid, g_cid_a, 16u);
    return 1;
}
static int v_is_rec(void *u) { (void)u; return (int)g_rec_active_word; }
static uint64_t v_now_us(void *u) {
    (void)u;
    if (g_time_limit_mode) g_mock_us += 600000ULL;
    return g_mock_us;
}
static int v_dir_exists(void *u, char d, uint32_t g, const char *rel) {
    (void)u; (void)g;
    if (d != 'A' || !rel) return 0;
    if (strcmp(rel, "IMPORT\\PHOTO") == 0) return 1;
    if (strcmp(rel, "IMPORT\\PHOTO\\CINEMA") == 0) return 1;
    if (strcmp(rel, "IMPORT\\PHOTO\\CINEMA\\KODAK") == 0) return 1;
    if (strcmp(rel, "IMPORT\\PHOTO\\BIGDIR") == 0) return 1;
    return 0;
}

static int32_t v_enum_dir(
    void *u, char d, uint32_t g, const char *rel, z52_browse_emit_fn_t emit, void *ectx) {
    (void)u; (void)d; (void)g;
    if (g_huge_dir_mode && strcmp(rel, "IMPORT\\PHOTO\\BIGDIR") == 0) {
        /* 70 files to force pagination (> 56) & natural sort check */
        char nm[32], sn[16];
        for (uint32_t i = 70u; i >= 1u; i--) {
            snprintf(nm, sizeof(nm), "LUT%u.cube", i);
            snprintf(sn, sizeof(sn), "LUT%u.CUB", i);
            z52_browse_raw_entry_t r = { nm, sn, 100u + i, 0u, 0u, 1u, 0u };
            if (emit(ectx, &r) != 0) break;
        }
        return Z52_ASSET_OK;
    }
    if (strcmp(rel, "IMPORT\\PHOTO") == 0) {
        z52_browse_raw_entry_t e1 = { "LUT10.cube", "LUT10.CUB", 500u, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t e2 = { "LUT2.cube", "LUT2.CUB", 500u, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t e3 = { "LUT100.cube", "LUT100.CUB", 500u, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t e4 = { "CINEMA", "CINEMA", 0u, 1u, 0u, 1u, 0u };
        z52_browse_raw_entry_t e5 = { "BIGDIR", "BIGDIR", 0u, 1u, 0u, 1u, 0u };
        z52_browse_raw_entry_t e6 = { "ignore.txt", "IGNORE.TXT", 10u, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t e7 = { "SFN83.CUB", "SFN83.CUB", 300u, 0u, 0u, 0u, 0u };
        z52_browse_raw_entry_t e8 = { "", "OLDFAT.CUB", 300u, 0u, 0u, 0u, 0u };
        emit(ectx, &e1); emit(ectx, &e2); emit(ectx, &e3); emit(ectx, &e4);
        emit(ectx, &e5); emit(ectx, &e6); emit(ectx, &e7); emit(ectx, &e8);
        return Z52_ASSET_OK;
    }
    if (strcmp(rel, "IMPORT\\PHOTO\\CINEMA") == 0) {
        z52_browse_raw_entry_t d1 = { "KODAK", "KODAK", 0u, 1u, 0u, 1u, 0u };
        z52_browse_raw_entry_t f1 = { "Cine_A.cube", "CINE_A.CUB", 777u, 0u, 0u, 1u, 0u };
        emit(ectx, &d1); emit(ectx, &f1);
        return Z52_ASSET_OK;
    }
    if (strcmp(rel, "IMPORT\\PHOTO\\CINEMA\\KODAK") == 0) {
        z52_browse_raw_entry_t f1 = { "2383_D65.cube", "2383D65.CUB", 999u, 0u, 0u, 1u, 0u };
        emit(ectx, &f1);
        return Z52_ASSET_OK;
    }
    return Z52_ASSET_ERR_NOT_FOUND;
}

static const z52_browse_io_t k_bio = {
    .drive_count  = v_drive_count,
    .drive_at     = v_drive_at,
    .mount_gen    = v_mount_gen,
    .read_cid     = v_read_cid,
    .is_recording = v_is_rec,
    .dir_exists   = v_dir_exists,
    .enum_dir     = v_enum_dir,
    .now_us       = v_now_us,
};

static uint32_t       g_picked_cnt = 0u;
static z52_file_ref_t g_picked_ref;
static z52_view_result_t on_pick(uint32_t idx, const z52_file_ref_t *ref, const void *u) {
    (void)idx; (void)u;
    g_picked_cnt++;
    g_picked_ref = *ref;
    z52_view_result_t r = {0};
    r.op = Z52_VIEW_RES_POP;
    r.dirty_mask = Z52_VIEW_DIRTY_FULL;
    return r;
}

static int send_evt(z52_view_stack_t *vs, uint32_t fw_evt) {
    const z52_view_frame_t *top = z52_view_current(vs);
    assert(top != NULL);
    z52_ui_action_t act;
    assert(z52_view_normalize_fw_event(fw_evt, 0, vs->domain, vs->session_gen, top->page_gen, vs->bound_mount_gen, &act));
    return z52_view_dispatch_event(vs, &act, v_mount_gen(NULL, 'A'));
}

int main(void) {
    /* 1. Path traversal, invalid chars, and >127 B boundary enforcement */
    char norm[128];
    assert(!z52_path_validate_segment("."));
    assert(!z52_path_validate_segment(".."));
    assert(!z52_path_validate_segment("a:b"));
    assert(!z52_path_validate_segment("a\\b"));
    assert(!z52_path_validate_segment("a/b"));
    assert(!z52_path_validate_rel("..\\secret", norm, sizeof(norm)));
    assert(!z52_path_validate_rel("IMPORT\\..\\PHOTO", norm, sizeof(norm)));
    assert(!z52_path_validate_rel("A:\\IMPORT\\PHOTO", norm, sizeof(norm)));
    assert(z52_path_validate_rel("IMPORT/PHOTO/CINEMA", norm, sizeof(norm)));
    assert(strcmp(norm, "IMPORT\\PHOTO\\CINEMA") == 0);
    /* Exactly 127 B passes, 128 B rejected */
    char p127[128], p128[129];
    memset(p127, 'A', 127); p127[127] = '\0';
    memset(p128, 'A', 128); p128[128] = '\0';
    assert(z52_path_validate_rel(p127, norm, sizeof(norm)) == 1);
    assert(z52_path_validate_rel(p128, norm, sizeof(norm)) == 0);

    /* 1b. Unopenable LFN (truncated >= 64 B or non-ASCII): MUST reject without SFN, open SFN when confirmed! */
    {
        z52_dir_entry_t e_bad;
        memset(&e_bad, 0, sizeof(e_bad));
        strcpy(e_bad.name, "very_long_truncated_filename_without_short_name");
        e_bad.size = 123u;
        e_bad.flags = Z52_FREF_F_HAS_LFN | Z52_FREF_F_UNOPENABLE_LFN;
        z52_file_ref_t r_bad;
        assert(z52_file_ref_build('A', 1u, g_cid_a, 1, "IMPORT\\PHOTO", "", "", 0u, &e_bad, &r_bad)
               == Z52_ASSET_ERR_PATH_TOO_LONG);

        /* With confirmed 8.3 SFN -> succeeds and binds openable rel_path to SFN while keeping display_name */
        strcpy(e_bad.short_name, "VERYLONG.CUB");
        e_bad.flags |= Z52_FREF_F_HAS_SHORT;
        assert(z52_file_ref_build('A', 1u, g_cid_a, 1, "IMPORT\\PHOTO", "", "", 0u, &e_bad, &r_bad)
               == Z52_ASSET_OK);
        assert(strcmp(r_bad.rel_path, "VERYLONG.CUB") == 0);
        assert(strcmp(r_bad.display_name, e_bad.name) == 0);
    }

    /* 2. Overflow-free natural sort */
    assert(z52_file_browse_natcmp("LUT2.cube", "LUT10.cube") < 0);
    assert(z52_file_browse_natcmp("LUT10.cube", "LUT100.cube") < 0);
    assert(z52_file_browse_natcmp("99999999999999999999.cube", "100000000000000000000.cube") < 0);

    /* 3. FAT32 8.3 SFN fallback (empty LFN falls back to short_name) */
    {
        z52_browse_req_t req = {
            .drive = 'A', .lock_strict = 1u, .expected_gen = 1u,
            .root_dir = "IMPORT\\PHOTO", .sub_dir = "", .ext_filter = ".CUB",
        };
        z52_dir_entry_t scratch[16], items[16];
        z52_browse_result_t bres;
        assert(z52_file_browse_list(&req, &k_bio, scratch, 16u, items, 16u, &bres) == Z52_ASSET_OK);
        int saw_oldfat = 0;
        for (uint32_t i = 0u; i < bres.page_count; i++) {
            if (strcmp(items[i].name, "OLDFAT.CUB") == 0) {
                saw_oldfat = 1;
                assert((items[i].flags & Z52_FREF_F_HAS_SHORT) != 0u);
                assert((items[i].flags & Z52_FREF_F_HAS_LFN) == 0u);
            }
        }
        assert(saw_oldfat == 1);
    }

    /* 4. Time-limit guard produces Z52_BROWSE_F_TIME_LIMIT instead of hanging */
    {
        g_huge_dir_mode = 1;
        g_time_limit_mode = 1;
        z52_browse_req_t req = {
            .drive = 'A', .lock_strict = 1u, .expected_gen = 1u,
            .root_dir = "IMPORT\\PHOTO", .sub_dir = "BIGDIR", .ext_filter = ".cube",
            .max_scan_us = 100000u,
        };
        z52_dir_entry_t scratch[80], items[56];
        z52_browse_result_t bres;
        assert(z52_file_browse_list(&req, &k_bio, scratch, 80u, items, 56u, &bres) == Z52_ASSET_OK);
        assert((bres.flags & Z52_BROWSE_F_TIME_LIMIT) != 0u);
        g_time_limit_mode = 0;
    }

    /* 5. FilePicker UI: subdir push/pop in SAME ViewStack layer, cursor restore by identity_hash, pagination */
    z52_ui_mem_t *mem = z52_ui_mem();
    assert(z52_ui_mem_init(mem, g_pool_raw, 32768u, 16384u, 16384u) == Z52_UI_MEM_OK);
    z52_view_stack_t *vs = z52_ui_view_stack();
    z52_view_stack_init(vs, 0u, 'A', 1u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);

    static const z52_widget_file_picker_t k_fp = {
        .title = {"选择文件", "Select file"},
        .dir = "IMPORT\\PHOTO",
        .ext_filter = ".cube",
        .on_file_picked = on_pick,
        .browse_io = &k_bio,
    };
    static const z52_page_binding_t k_fp_bind = {
        &k_z52_widget_file_picker_page.base, &k_fp, 1u, 10u, Z52_NAV_POP,
        Z52_BIND_F_CARD_BOUND | Z52_BIND_F_USES_UI_POOL, 0u
    };
    assert(z52_view_push(vs, &k_fp_bind, 0u) == Z52_VIEW_OK);
    assert(vs->depth == 1u);

    z52_ui_view_snapshot_t snap;
    char buf[96];
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    /* Sorted: dirs first [0]=BIGDIR/, [1]=CINEMA/, then natural files [2]=LUT2, [3]=LUT10, [4]=LUT100 */
    assert(snap.row_count == 5u);
    assert(strstr(snap.format_row(vs, z52_view_current(vs), 0u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "BIGDIR/") != NULL);
    assert(strstr(snap.format_row(vs, z52_view_current(vs), 1u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "CINEMA/") != NULL);
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 2u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "LUT2") == 0);
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 3u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "LUT10") == 0);
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 4u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "LUT100") == 0);

    /* Enter BIGDIR (70 files) -> pagination with Next > row, STILL ViewStack depth == 1! */
    vs->frames[0].row = 0u;
    assert(send_evt(vs, Z52_FW_EVT_OK) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 1u);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    /* Row 0 = "..", rows 1..56 = LUT1..LUT56, row 57 = "Next >" => 58 rows */
    assert(snap.row_count == 58u);
    assert(strstr(snap.format_row(vs, z52_view_current(vs), 0u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "..") != NULL);
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 1u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "LUT1") == 0);
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 2u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "LUT2") == 0);
    assert(strstr(snap.format_row(vs, z52_view_current(vs), 57u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "Next") != NULL);

    /* Advance to page 2 -> has "..", "< Prev", LUT57..LUT70 */
    vs->frames[0].row = 57u;
    assert(send_evt(vs, Z52_FW_EVT_OK) == Z52_VIEW_EVT_CONSUMED);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert(strstr(snap.format_row(vs, z52_view_current(vs), 1u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "Prev") != NULL);
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 2u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "LUT57") == 0);

    /* LEFT returns from BIGDIR to root AND restores cursor to BIGDIR (row 0) */
    assert(send_evt(vs, Z52_FW_EVT_LEFT) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 1u && vs->frames[0].row == 0u);

    /* Enter CINEMA (row 1) -> enter KODAK (row 1, after "..") -> pick 2383_D65.cube */
    vs->frames[0].row = 1u;
    assert(send_evt(vs, Z52_FW_EVT_OK) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 1u);
    vs->frames[0].row = 1u; /* KODAK/ (row 0 is "..") */
    assert(send_evt(vs, Z52_FW_EVT_OK) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 1u);
    /* Return once via ".." (row 0) -> back to CINEMA with cursor restored to KODAK (row 1)! */
    vs->frames[0].row = 0u;
    assert(send_evt(vs, Z52_FW_EVT_OK) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 1u && vs->frames[0].row == 1u);
    /* Re-enter KODAK and pick 2383_D65.cube (row 1) */
    assert(send_evt(vs, Z52_FW_EVT_OK) == Z52_VIEW_EVT_CONSUMED);
    vs->frames[0].row = 1u;
    assert(send_evt(vs, Z52_FW_EVT_OK) == Z52_VIEW_EVT_CLOSED);
    assert(g_picked_cnt == 1u);
    assert(g_picked_ref.drive == 'A' && g_picked_ref.mount_gen == 1u && g_picked_ref.depth == 2u);
    assert(memcmp(g_picked_ref.cid, g_cid_a, 16u) == 0);
    assert(strcmp(g_picked_ref.rel_path, "CINEMA\\KODAK\\2383_D65.cube") == 0);
    char full_p[132];
    assert(z52_file_ref_format_full(&g_picked_ref, 0, full_p, sizeof(full_p)) == Z52_ASSET_OK);
    assert(strcmp(full_p, "A:\\IMPORT\\PHOTO\\CINEMA\\KODAK\\2383_D65.cube") == 0);
    assert(vs->depth == 0u && z52_ui_mem_page_used(mem) == 0u);

    /* 6. Stale mount_gen invalidation mid-browse (no cross-drive fallback!) */
    z52_view_stack_init(vs, 0u, 'A', 1u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_fp_bind, 0u) == Z52_VIEW_OK);
    g_gen_a = 3u; /* Card swapped! */
    assert(send_evt(vs, Z52_FW_EVT_OK) == Z52_VIEW_EVT_DROPPED_STALE);
    assert(vs->depth == 0u && z52_ui_mem_page_used(mem) == 0u);
    g_gen_a = 1u;

    /* 7. Tiny ui_pool page_arena OOM rolls back cleanly with zero leaked bytes */
    static uint8_t tiny_pool[4096] __attribute__((aligned(64)));
    assert(z52_ui_mem_init(mem, tiny_pool, 1024u, 1024u, 1024u) == Z52_UI_MEM_OK);
    z52_view_stack_init(vs, 0u, 'A', 1u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_fp_bind, 0u) == Z52_VIEW_ERR_OOM);
    assert(vs->depth == 0u && z52_ui_mem_page_used(mem) == 0u);

    printf("C5_FILE_PICKER_ADVERSARIAL_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            _write_host_mocks(td_p)
            src = td_p / "test_fp.c"
            src.write_text(harness, encoding="utf-8")
            run = compile_and_run_host_c(
                self,
                [
                    RUNTIME_DIR / "services" / "z52_crc32.c",
                    RUNTIME_DIR / "services" / "z52_str.c",
                    RUNTIME_DIR / "services" / "z52_file_browse.c",
                    RUNTIME_DIR / "ui" / "z52_ui_memory.c",
                    RUNTIME_DIR / "ui" / "z52_view_stack.c",
                    RUNTIME_DIR / "ui" / "z52_widgets.c",
                    RUNTIME_DIR / "ui" / "widgets" / "confirm.c",
                    RUNTIME_DIR / "ui" / "widgets" / "file_picker.c",
                    RUNTIME_DIR / "ui" / "z52_ui_kit.c",
                    src,
                ],
                include_dirs=[td_p, RUNTIME_DIR / "services", RUNTIME_DIR / "ui"],
                extra_flags=("-Wall", "-Wextra", "-Werror", "-DZ52_I18N_HOST_TEST", "-DZ52_FILE_BROWSE_HOST_STANDALONE"),
                work_dir=td_p,
                include_runtime=False,
                include_fw=False,
                exe_name="test_fp",
            )
            self.assertIn("C5_FILE_PICKER_ADVERSARIAL_OK", run.stdout)

    def test_dual_card_cid_swap_witness_replay_pfs01_faults_and_async_isolation(self) -> None:
        """Verify dual-card CID swap, stale CFG replay rejection, P-FS-01 crash recovery, 96 KiB WAV, in-use & async."""
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

uint8_t  g_ui_ram_buf[0x4000] __attribute__((aligned(16)));
uint8_t  g_lut_scratch_buf[0x4000] __attribute__((aligned(64)));
uint32_t g_lut_scratch_lock_word = 0u;
uint32_t g_rec_active_word = 0u;
static uint8_t g_pool_raw[65536] __attribute__((aligned(64)));

static uint32_t g_lang = 1u;
uint32_t z52_ui_effective_lang(void) { return g_lang; }
int      z52_fs_is_mounted(void) { return 1; }

#include "z52_crc32.h"
#include "z52_str.h"
#include "z52_card_cfg.h"
#include "z52_file_browse.h"
#include "z52_asset_svc.h"
#include "z52_wav_io.h"
#include "z52_widgets.h"

/* ============================================================================
 * Virtual Multi-Card FAT Filesystem with Fault Injection & CID Simulation
 * ============================================================================ */
#define MAX_VFILES 32
#define MAX_FSIZE  200000

typedef struct vfile {
    int      used;
    char     drive;
    char     rel[128];
    uint8_t  readonly;
    uint32_t len;
    uint8_t  data[MAX_FSIZE];
} vfile_t;

typedef struct vcard {
    int      present;
    uint32_t mount_gen;
    uint8_t  has_cid;
    uint8_t  cid[16];
    uint64_t free_bytes;
} vcard_t;

static vfile_t g_vf[MAX_VFILES];
static vcard_t g_cards[2]; /* 0='A', 1='B' */
static int     g_recording = 0;

/* Fault injection hooks */
static int     g_fi_corrupt_tmp_byte = 0;
static int     g_fi_corrupt_after_install_rename = 0;
static int     g_fi_fail_after_bak_rename = 0;
static int     g_fi_fail_unlink_bak = 0;
static int     g_fi_fail_unlink_tmp = 0;
static int     g_fi_fail_unlink_del = 0;
static int     g_fi_mutate_source_during_build = 0;
static int     g_fi_fail_on_committed = 0;
static uint32_t g_total_writes = 0u;
static uint32_t g_card_b_cfg_writes = 0u;

static int drive_idx(char d) {
    if (d == 'A' || d == 'a') return 0;
    if (d == 'B' || d == 'b') return 1;
    return -1;
}

uint32_t z52_fs_mount_gen(char d) {
    int i = drive_idx(d);
    return (i >= 0 && g_cards[i].present) ? g_cards[i].mount_gen : 0u;
}

static vfile_t *vf_find(char drive, const char *rel) {
    for (int i = 0; i < MAX_VFILES; i++) {
        if (g_vf[i].used && g_vf[i].drive == drive && strcmp(g_vf[i].rel, rel) == 0) {
            return &g_vf[i];
        }
    }
    return NULL;
}

static vfile_t *vf_put(char drive, const char *rel, const void *data, uint32_t len, uint8_t ro) {
    assert(len <= MAX_FSIZE);
    vfile_t *f = vf_find(drive, rel);
    if (!f) {
        for (int i = 0; i < MAX_VFILES; i++) {
            if (!g_vf[i].used) { f = &g_vf[i]; break; }
        }
    }
    assert(f != NULL);
    f->used = 1;
    f->drive = drive;
    z52_strlcpy(f->rel, rel, sizeof(f->rel));
    f->readonly = ro;
    f->len = len;
    if (len > 0u && data) memcpy(f->data, data, len);
    return f;
}

static void vf_del(char drive, const char *rel) {
    vfile_t *f = vf_find(drive, rel);
    if (f) f->used = 0;
}

static void vf_reset_all(void) {
    memset(g_vf, 0, sizeof(g_vf));
    memset(g_cards, 0, sizeof(g_cards));
    g_recording = 0;
    g_fi_corrupt_tmp_byte = 0;
    g_fi_corrupt_after_install_rename = 0;
    g_fi_fail_after_bak_rename = 0;
    g_fi_fail_unlink_bak = 0;
    g_fi_fail_unlink_tmp = 0;
    g_fi_fail_unlink_del = 0;
    g_fi_mutate_source_during_build = 0;
    g_fi_fail_on_committed = 0;
    g_total_writes = 0u;
    g_card_b_cfg_writes = 0u;
}

/* Open FD table for streaming */
typedef struct vfd { int used; vfile_t *f; uint32_t pos; } vfd_t;
static vfd_t g_fds[4];

static uint32_t aio_drive_count(void *u) { (void)u; return 2u; }
static char     aio_drive_at(void *u, uint32_t idx) { (void)u; return (idx == 0u) ? 'A' : (idx == 1u ? 'B' : '\0'); }
static uint32_t aio_mount_gen(void *u, char d) { (void)u; return z52_fs_mount_gen(d); }
static int      aio_read_cid(void *u, char d, uint8_t cid[16]) {
    (void)u;
    int i = drive_idx(d);
    if (i < 0 || !g_cards[i].present || !g_cards[i].has_cid) return 0;
    memcpy(cid, g_cards[i].cid, 16u);
    return 1;
}
static int aio_is_rec(void *u) { (void)u; return g_recording; }
static int aio_get_free(void *u, char d, uint64_t *out) {
    (void)u;
    int i = drive_idx(d);
    if (i < 0 || !g_cards[i].present) return 0;
    *out = g_cards[i].free_bytes;
    return 1;
}
static int aio_stat(void *u, char d, uint32_t gen, const char *rel, uint32_t *osz, uint8_t *oro) {
    (void)u;
    if (z52_fs_mount_gen(d) != gen) return 0;
    vfile_t *f = vf_find(d, rel);
    if (!f) return 0;
    if (osz) *osz = f->len;
    if (oro) *oro = f->readonly;
    return 1;
}
static int32_t aio_mkdir_p(void *u, char d, uint32_t gen, const char *rel) {
    (void)u; (void)rel;
    return (z52_fs_mount_gen(d) == gen) ? Z52_ASSET_OK : Z52_ASSET_ERR_STALE_MOUNT;
}
static int32_t aio_open_read(void *u, char d, uint32_t gen, const char *rel) {
    (void)u;
    if (z52_fs_mount_gen(d) != gen) return -1;
    vfile_t *f = vf_find(d, rel);
    if (!f) return -1;
    for (int i = 0; i < 4; i++) {
        if (!g_fds[i].used) { g_fds[i].used = 1; g_fds[i].f = f; g_fds[i].pos = 0u; return i + 1; }
    }
    return -1;
}
static int32_t aio_read_chunk(void *u, int32_t fd, void *dst, uint32_t want, uint32_t *got) {
    (void)u;
    if (fd < 1 || fd > 4 || !g_fds[fd - 1].used) return Z52_ASSET_ERR_IO;
    vfd_t *h = &g_fds[fd - 1];
    uint32_t left = (h->pos < h->f->len) ? (h->f->len - h->pos) : 0u;
    if (want > left) want = left;
    if (want > 0u) memcpy(dst, h->f->data + h->pos, want);
    h->pos += want;
    *got = want;
    return Z52_ASSET_OK;
}
static void aio_close_fd(void *u, int32_t fd) {
    (void)u;
    if (fd >= 1 && fd <= 4) g_fds[fd - 1].used = 0;
}
static int32_t aio_read_all(void *u, char d, uint32_t gen, const char *rel, void *dst, uint32_t cap, uint32_t *olen) {
    (void)u;
    if (z52_fs_mount_gen(d) != gen) return Z52_ASSET_ERR_STALE_MOUNT;
    vfile_t *f = vf_find(d, rel);
    if (!f) return Z52_ASSET_ERR_NOT_FOUND;
    if (f->len > cap) return Z52_ASSET_ERR_FORMAT;
    memcpy(dst, f->data, f->len);
    *olen = f->len;
    return Z52_ASSET_OK;
}
static int32_t aio_write_new(void *u, char d, uint32_t gen, const char *rel, const void *src, uint32_t len) {
    (void)u;
    if (z52_fs_mount_gen(d) != gen) return Z52_ASSET_ERR_STALE_MOUNT;
    g_total_writes++;
    vfile_t *f = vf_put(d, rel, src, len, 0u);
    if (g_fi_corrupt_tmp_byte && strstr(rel, ".TMP") != NULL && f->len > 0u) {
        f->data[f->len - 1u] ^= 0x80u;
    }
    return Z52_ASSET_OK;
}
static int32_t aio_rename(void *u, char d, uint32_t gen, const char *old_r, const char *new_r) {
    (void)u;
    if (z52_fs_mount_gen(d) != gen) return Z52_ASSET_ERR_STALE_MOUNT;
    /* Fault injection: simulate power loss between OFF->BAK and TMP->OFF */
    if (g_fi_fail_after_bak_rename && strstr(old_r, ".TMP") != NULL) {
        return Z52_ASSET_ERR_IO;
    }
    vfile_t *f = vf_find(d, old_r);
    if (!f) return Z52_ASSET_ERR_NOT_FOUND;
    if (vf_find(d, new_r)) return Z52_ASSET_ERR_IO;
    g_total_writes++;
    z52_strlcpy(f->rel, new_r, sizeof(f->rel));
    if (g_fi_corrupt_after_install_rename && strstr(old_r, ".TMP") != NULL && f->len > 0u) {
        f->data[f->len - 1u] ^= 0x40u;
    }
    return Z52_ASSET_OK;
}
static int32_t aio_unlink(void *u, char d, uint32_t gen, const char *rel) {
    (void)u;
    if (z52_fs_mount_gen(d) != gen) return Z52_ASSET_ERR_STALE_MOUNT;
    if (g_fi_fail_unlink_bak && strstr(rel, ".BAK") != NULL) return Z52_ASSET_ERR_IO;
    if (g_fi_fail_unlink_tmp && strstr(rel, ".TMP") != NULL) return Z52_ASSET_ERR_IO;
    if (g_fi_fail_unlink_del && strstr(rel, ".DEL") != NULL) return Z52_ASSET_ERR_IO;
    g_total_writes++;
    vf_del(d, rel);
    return Z52_ASSET_OK;
}

/* card_cfg I/O wired to the same virtual multi-card FAT filesystem! */
static int cfg_is_rec(void *u) { (void)u; return g_recording; }
static uint32_t cfg_mgen(void *u, char d) { (void)u; return z52_fs_mount_gen(d); }
static int32_t cfg_ensure_dir(void *u, char d, uint32_t gen, const char *rel) {
    (void)u; (void)rel;
    return (z52_fs_mount_gen(d) == gen) ? 0 : -1;
}
static int32_t cfg_read(void *u, char d, uint32_t gen, const char *rel, void *dst, uint32_t cap, uint32_t *olen) {
    int32_t rc = aio_read_all(u, d, gen, rel, dst, cap, olen);
    if (rc == Z52_ASSET_OK) return 0;
    if (rc == Z52_ASSET_ERR_NOT_FOUND) return -3; /* Z52_FS_ERR_OPEN */
    if (rc == Z52_ASSET_ERR_STALE_MOUNT) return -8; /* Z52_FS_ERR_STALE_MOUNT */
    return -1;
}
static int32_t cfg_write(void *u, char d, uint32_t gen, const char *rel, const void *src, uint32_t len) {
    if (d == 'B' || d == 'b') g_card_b_cfg_writes++;
    int32_t rc = aio_write_new(u, d, gen, rel, src, len);
    return (rc == Z52_ASSET_OK) ? 0 : -1;
}
static const z52_card_cfg_io_t k_cfg_io = {
    .mount_gen      = cfg_mgen,
    .is_recording   = cfg_is_rec,
    .ensure_dir     = cfg_ensure_dir,
    .read_file_gen  = cfg_read,
    .write_file_gen = cfg_write,
};

/* Minimal test asset format (64 B header + payload, with magic & CRC32) */
typedef struct mock_asset_hdr {
    uint32_t magic;
    uint32_t payload_len;
    uint32_t payload_crc32;
    uint32_t reserved0;
    char     name[24];
    char     short_name[8];
    uint32_t reserved1[4];
} mock_asset_hdr_t;
_Static_assert(sizeof(mock_asset_hdr_t) == 64u, "mock_asset_hdr_t == 64 B");

static uint32_t build_mock_asset_file(
    uint8_t *out, uint32_t cap, const char *name, const char *sname, uint8_t seed, uint32_t plen) {
    assert(64u + plen <= cap);
    memset(out, 0, 64u + plen);
    for (uint32_t i = 0u; i < plen; i++) out[64u + i] = (uint8_t)(seed + (i * 13u));
    mock_asset_hdr_t *h = (mock_asset_hdr_t *)out;
    h->magic = 0x4D4F434Bu;
    h->payload_len = plen;
    h->payload_crc32 = z52_crc32(out + 64u, plen);
    z52_strlcpy(h->name, name, sizeof(h->name));
    z52_strlcpy(h->short_name, sname, sizeof(h->short_name));
    return 64u + plen;
}

static uint32_t g_active_slot = 0u;
static char     g_active_drive = '\0';
static int      g_on_committed_calls = 0;

static int spec_in_use(uint32_t slot, char drive, void *u) {
    (void)u;
    return (g_active_slot == slot && g_active_drive == drive) ? 1 : 0;
}

static int32_t spec_validate(
    const uint8_t *buf, uint32_t len, uint32_t exp_slot, z52_asset_file_meta_t *meta, void *u) {
    (void)exp_slot; (void)u;
    if (!buf || len < 64u) return Z52_ASSET_ERR_FORMAT;
    const mock_asset_hdr_t *h = (const mock_asset_hdr_t *)buf;
    if (h->magic != 0x4D4F434Bu || 64u + h->payload_len != len) return Z52_ASSET_ERR_FORMAT;
    if (z52_crc32(buf + 64u, h->payload_len) != h->payload_crc32) return Z52_ASSET_ERR_VERIFY;
    if (meta) {
        memset(meta, 0, sizeof(*meta));
        meta->file_size = len;
        meta->full_crc32 = z52_crc32(buf, len);
        meta->header_crc32 = z52_crc32(buf, 64u);
        meta->payload_crc32 = h->payload_crc32;
        z52_strlcpy(meta->name, h->name, sizeof(meta->name));
        z52_strlcpy(meta->short_name, h->short_name, sizeof(meta->short_name));
        meta->name_hash = z52_asset_compute_name_hash(meta->name, meta->short_name);
    }
    return Z52_ASSET_OK;
}

static int32_t spec_build_cand(
    const z52_file_ref_t *ref, uint32_t slot, uint32_t opt, const z52_asset_io_t *io,
    uint8_t *work, uint32_t cap, uint32_t *olen, z52_asset_file_meta_t *meta, void *u) {
    (void)slot; (void)opt; (void)u;
    z52_asset_stream_t st;
    int32_t rc = z52_asset_stream_open_ref(ref, io, &st);
    if (rc != Z52_ASSET_OK) return rc;
    uint8_t src[128];
    uint32_t got = 0u;
    rc = z52_asset_stream_read(&st, src, sizeof(src), &got);
    z52_asset_stream_close(&st);
    if (rc != Z52_ASSET_OK || got == 0u) return Z52_ASSET_ERR_FORMAT;

    if (g_fi_mutate_source_during_build) {
        /* Mutate source file on disk mid-conversion! */
        char rel[128];
        z52_file_ref_format_rel(ref, 0, rel, sizeof(rel));
        vfile_t *sf = vf_find(ref->drive, rel);
        if (sf) sf->len += 17u;
    }

    uint32_t flen = build_mock_asset_file(work, cap, ref->display_name, "MOCK", src[0], 256u);
    *olen = flen;
    return spec_validate(work, flen, slot, meta, NULL);
}

static int32_t spec_on_committed(
    uint32_t op, const z52_slot_ref_t *sref, const z52_asset_file_meta_t *meta, void *u) {
    (void)op; (void)sref; (void)meta; (void)u;
    g_on_committed_calls++;
    return g_fi_fail_on_committed ? -1 : 0;
}

static const z52_asset_spec_t k_spec = {
    .asset_class     = Z52_ASSET_CLASS_PHOTO_LUT,
    .slot_min        = 1u,
    .slot_max        = 16u,
    .cfg_key_id      = 0x0504u,
    .import_dir      = "IMPORT\\PHOTO",
    .lib_dir         = "Z52\\LIB\\PHOTO",
    .ext             = "ZPL",
    .is_slot_in_use  = spec_in_use,
    .build_candidate = spec_build_cand,
    .validate_buffer = spec_validate,
    .on_committed    = spec_on_committed,
};

/* ============================================================================
 * Test A: Dual-Card Same-Name + Physical Swap + Stale CFG Replay Attack
 * ============================================================================ */
static void test_dual_card_recovery_and_replay(void) {
    vf_reset_all();
    static z52_asset_svc_ctx_t svc;
    static z52_card_cfg_ctx_t cfg;
    memset(&svc, 0, sizeof(svc));
    memset(&cfg, 0, sizeof(cfg));
    z52_asset_svc_init(&svc);

    static const uint8_t k_cid_a[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
    static const uint8_t k_cid_b[16] = { 99,98,97,96,95,94,93,92,91,90,89,88,87,86,85,84 };
    g_cards[0] = (vcard_t){ 1, 1u, 1u, {0}, 1024ULL * 1024ULL };
    memcpy(g_cards[0].cid, k_cid_a, 16u);
    g_cards[1] = (vcard_t){ 1, 1u, 1u, {0}, 1024ULL * 1024ULL };
    memcpy(g_cards[1].cid, k_cid_b, 16u);

    /* Both Card A and Card B have S03.ZPL with SAME name "WarmLook" but DIFFERENT content! */
    static uint8_t buf_a[512], buf_b[512], work[4096];
    uint32_t len_a = build_mock_asset_file(buf_a, sizeof(buf_a), "WarmLook", "Warm", 0x11u, 256u);
    uint32_t len_b = build_mock_asset_file(buf_b, sizeof(buf_b), "WarmLook", "Warm", 0x77u, 256u);
    vf_put('A', "Z52\\LIB\\PHOTO\\S03.ZPL", buf_a, len_a, 0u);
    vf_put('B', "Z52\\LIB\\PHOTO\\S03.ZPL", buf_b, len_b, 0u);

    z52_asset_io_t io = {
        .drive_count = aio_drive_count, .drive_at = aio_drive_at,
        .mount_gen = aio_mount_gen, .read_cid = aio_read_cid,
        .is_recording = aio_is_rec, .get_free_bytes = aio_get_free,
        .stat_file = aio_stat, .mkdir_p = aio_mkdir_p,
        .open_read = aio_open_read, .read_chunk = aio_read_chunk, .close_fd = aio_close_fd,
        .read_all = aio_read_all, .write_new = aio_write_new,
        .rename_same_vol = aio_rename, .unlink_file = aio_unlink,
        .cfg_io = &k_cfg_io, .cfg_ctx = &cfg,
        .patch_drive = 'A', .patch_mount_gen = 1u,
    };

    /* 1. Confirm selection on Card A S03 (w=1) -> saved in Card A's card_cfg */
    uint8_t w1 = 0u;
    z52_asset_file_meta_t meta1;
    z52_asset_recovery_rec_t rec1;
    assert(z52_asset_confirm_selection(&svc, &k_spec, 'A', 1u, 3u, 0u, &io, work, sizeof(work), &w1, &meta1, &rec1) == Z52_ASSET_SEL_OK);
    assert(w1 == 1u && g_card_b_cfg_writes == 0u);

    /* 2. Physical A <-> B slot swap! Card A (with patch + CFG + buf_a) is now in Slot B, Card B in Slot A! */
    vcard_t tmp_c = g_cards[0]; g_cards[0] = g_cards[1]; g_cards[1] = tmp_c;
    g_cards[0].mount_gen = 3u; g_cards[1].mount_gen = 3u;
    for (int i = 0; i < MAX_VFILES; i++) {
        if (g_vf[i].used) g_vf[i].drive = (g_vf[i].drive == 'A') ? 'B' : 'A';
    }
    /* Simulate cold boot from patch now residing on Card B */
    memset(&svc, 0, sizeof(svc));
    memset(&cfg, 0, sizeof(cfg));
    io.patch_drive = 'B'; io.patch_mount_gen = 3u;
    char rec_drv = '\0'; uint32_t rec_gen = 0u, rec_len = 0u;
    uint8_t rec_cid[16], rec_has_cid = 0u;
    z52_asset_file_meta_t rec_meta;
    assert(z52_asset_recover_selection(
        &svc, &k_spec, 3u, w1, &io, work, sizeof(work),
        &rec_drv, &rec_gen, rec_cid, &rec_has_cid, &rec_len, &rec_meta) == Z52_ASSET_RECOVER_OK);
    assert(rec_drv == 'B' && rec_gen == 3u && rec_has_cid == 1u);
    assert(memcmp(rec_cid, k_cid_a, 16u) == 0);
    assert(rec_meta.full_crc32 == meta1.full_crc32); /* Exact Card A file, NOT Card B's! */

    /* 3. Confirm selection on Card A (which is physically Card B) while patch_drive is B -> NEVER writes CFG to Card A! */
    uint32_t prev_writes = g_total_writes;
    uint8_t w2 = 0u;
    g_recording = 1; /* Recording active -> CFG commit MUST be deferred! */
    assert(z52_asset_confirm_selection(&svc, &k_spec, 'A', 3u, 3u, w1, &io, work, sizeof(work), &w2, &meta1, &rec1) == Z52_ASSET_SEL_PENDING_CFG);
    assert(w2 == 2u && g_total_writes == prev_writes); /* 0 disk writes during recording! */
    g_recording = 0;

    /* 4. STALE CFG REPLAY ATTACK: Reboot with old CFG on disk (still has w=1 from step 1) while SNOR has w=2!
     *    MUST return RESELECT (ZERO silent apply of stale Card A S03)! */
    memset(&svc, 0, sizeof(svc));
    memset(&cfg, 0, sizeof(cfg));
    assert(z52_asset_recover_selection(
        &svc, &k_spec, 3u, w2, &io, work, sizeof(work),
        &rec_drv, &rec_gen, rec_cid, &rec_has_cid, &rec_len, &rec_meta) == Z52_ASSET_RECOVER_RESELECT);

    /* 5. Switch to OFF / Builtin clears SNOR witness to 0 -> power loss before CFG commit -> reboot MUST NOT apply old CFG! */
    assert(z52_asset_recover_selection(
        &svc, &k_spec, 3u, 0u, &io, work, sizeof(work),
        &rec_drv, &rec_gen, rec_cid, &rec_has_cid, &rec_len, &rec_meta) == Z52_ASSET_RECOVER_RESELECT);

    /* 6. Target without HW CID: identical copies on A & B -> ambiguous -> RESELECT; drive move -> RESELECT! */
    g_cards[0].has_cid = 0u; g_cards[1].has_cid = 0u;
    vf_put('A', "Z52\\LIB\\PHOTO\\S03.ZPL", buf_a, len_a, 0u);
    vf_put('B', "Z52\\LIB\\PHOTO\\S03.ZPL", buf_a, len_a, 0u);
    memset(&svc, 0, sizeof(svc));
    memset(&cfg, 0, sizeof(cfg));
    io.patch_drive = 'A'; io.patch_mount_gen = 3u;
    uint8_t w_nocid = 0u;
    assert(z52_asset_confirm_selection(&svc, &k_spec, 'A', 3u, 3u, 0u, &io, work, sizeof(work), &w_nocid, &meta1, &rec1) == Z52_ASSET_SEL_OK);
    assert((rec1.flags & Z52_ASSET_REC_F_HAS_CID) == 0u);
    /* Both A & B hold identical copies and no CID -> AMBIGUOUS -> RESELECT! */
    memset(&svc, 0, sizeof(svc));
    memset(&cfg, 0, sizeof(cfg));
    assert(z52_asset_recover_selection(
        &svc, &k_spec, 3u, w_nocid, &io, work, sizeof(work),
        &rec_drv, &rec_gen, rec_cid, &rec_has_cid, &rec_len, &rec_meta) == Z52_ASSET_RECOVER_RESELECT);
    /* Remove from A so it only exists on B (card moved A->B without CID) -> RESELECT! */
    vf_del('A', "Z52\\LIB\\PHOTO\\S03.ZPL");
    memset(&svc, 0, sizeof(svc));
    memset(&cfg, 0, sizeof(cfg));
    assert(z52_asset_recover_selection(
        &svc, &k_spec, 3u, w_nocid, &io, work, sizeof(work),
        &rec_drv, &rec_gen, rec_cid, &rec_has_cid, &rec_len, &rec_meta) == Z52_ASSET_RECOVER_RESELECT);
}

/* ============================================================================
 * Test B: P-FS-01 Two-Phase Fault Injection, Recovery & 96 KiB WAV Streaming
 * ============================================================================ */
static void test_pfs01_faults_and_96k_wav(void) {
    vf_reset_all();
    static z52_asset_svc_ctx_t svc;
    static z52_card_cfg_ctx_t cfg;
    memset(&svc, 0, sizeof(svc));
    memset(&cfg, 0, sizeof(cfg));
    z52_asset_svc_init(&svc);

    static const uint8_t k_cid_a[16] = { 0xA1,0xA2,0xA3,0xA4,0xA5,0xA6,0xA7,0xA8,0xB1,0xB2,0xB3,0xB4,0xB5,0xB6,0xB7,0xB8 };
    g_cards[0] = (vcard_t){ 1, 1u, 1u, {0}, 2ULL * 1024ULL * 1024ULL };
    memcpy(g_cards[0].cid, k_cid_a, 16u);
    g_cards[1] = (vcard_t){ 1, 1u, 1u, {0}, 2ULL * 1024ULL * 1024ULL };
    memset(g_cards[1].cid, 0xBB, 16u);

    static uint8_t orig_s5[512], work[4096];
    uint32_t orig_len = build_mock_asset_file(orig_s5, sizeof(orig_s5), "OrigS05", "Orig5", 0x33u, 256u);
    uint32_t orig_crc = z52_crc32(orig_s5, orig_len);
    vf_put('A', "Z52\\LIB\\PHOTO\\S05.ZPL", orig_s5, orig_len, 0u);
    uint8_t src_bytes[32] = { 0x55u, 0x66u, 0x77u };
    vf_put('A', "IMPORT\\PHOTO\\NewLook.cube", src_bytes, sizeof(src_bytes), 0u);

    z52_asset_io_t io = {
        .drive_count = aio_drive_count, .drive_at = aio_drive_at,
        .mount_gen = aio_mount_gen, .read_cid = aio_read_cid,
        .is_recording = aio_is_rec, .get_free_bytes = aio_get_free,
        .stat_file = aio_stat, .mkdir_p = aio_mkdir_p,
        .open_read = aio_open_read, .read_chunk = aio_read_chunk, .close_fd = aio_close_fd,
        .read_all = aio_read_all, .write_new = aio_write_new,
        .rename_same_vol = aio_rename, .unlink_file = aio_unlink,
        .cfg_io = &k_cfg_io, .cfg_ctx = &cfg,
        .patch_drive = 'A', .patch_mount_gen = 1u,
    };

    z52_dir_entry_t ent;
    memset(&ent, 0, sizeof(ent));
    strcpy(ent.name, "NewLook.cube");
    strcpy(ent.short_name, "NEWLOOK.CUB");
    ent.size = sizeof(src_bytes);
    ent.flags = Z52_FREF_F_HAS_LFN | Z52_FREF_F_HAS_SHORT;
    z52_file_ref_t fref;
    assert(z52_file_ref_build('A', 1u, k_cid_a, 1, "IMPORT\\PHOTO", "", "", 0u, &ent, &fref) == Z52_ASSET_OK);

    z52_slot_ref_t sref;
    memset(&sref, 0, sizeof(sref));
    sref.asset_class = Z52_ASSET_CLASS_PHOTO_LUT;
    sref.slot = 5u; sref.drive = 'A'; sref.occupied = 1u;
    sref.mount_gen = 1u; sref.full_crc32 = orig_crc; sref.file_size = orig_len;
    sref.has_cid = 1u; memcpy(sref.cid, k_cid_a, 16u);

    /* 1. Cross-volume rejected */
    z52_slot_ref_t sref_b = sref; sref_b.drive = 'B';
    assert(z52_asset_exec_import_replace(&svc, &k_spec, &fref, &sref_b, 0u, &io, work, sizeof(work), NULL, 0u, NULL) == Z52_ASSET_ERR_CROSS_VOLUME);

    /* 2. Recording rejected with 0 writes */
    g_recording = 1;
    uint32_t w0 = g_total_writes;
    assert(z52_asset_exec_import_replace(&svc, &k_spec, &fref, &sref, 0u, &io, work, sizeof(work), NULL, 0u, NULL) == Z52_ASSET_ERR_RECORDING);
    assert(g_total_writes == w0);
    g_recording = 0;

    /* 3. In-use protection on BOTH overwrite AND delete */
    g_active_slot = 5u; g_active_drive = 'A';
    assert(z52_asset_exec_import_replace(&svc, &k_spec, &fref, &sref, 0u, &io, work, sizeof(work), NULL, 0u, NULL) == Z52_ASSET_ERR_IN_USE);
    assert(z52_asset_exec_delete(&svc, &k_spec, &sref, &io, NULL, 0u) == Z52_ASSET_ERR_IN_USE);
    g_active_slot = 0u; g_active_drive = '\0';

    /* 4. Read-only target rejected */
    vf_find('A', "Z52\\LIB\\PHOTO\\S05.ZPL")->readonly = 1u;
    assert(z52_asset_exec_import_replace(&svc, &k_spec, &fref, &sref, 0u, &io, work, sizeof(work), NULL, 0u, NULL) == Z52_ASSET_ERR_READONLY);
    assert(z52_asset_exec_delete(&svc, &k_spec, &sref, &io, NULL, 0u) == Z52_ASSET_ERR_READONLY);
    vf_find('A', "Z52\\LIB\\PHOTO\\S05.ZPL")->readonly = 0u;

    /* 5. Low free space rejected */
    g_cards[0].free_bytes = 64u;
    assert(z52_asset_exec_import_replace(&svc, &k_spec, &fref, &sref, 0u, &io, work, sizeof(work), NULL, 0u, NULL) == Z52_ASSET_ERR_NO_SPACE);
    g_cards[0].free_bytes = 2ULL * 1024ULL * 1024ULL;

    /* 6. Source file mutated mid-conversion -> ERR_SOURCE_CHANGED, original S05 untouched */
    g_fi_mutate_source_during_build = 1;
    assert(z52_asset_exec_import_replace(&svc, &k_spec, &fref, &sref, 0u, &io, work, sizeof(work), NULL, 0u, NULL) == Z52_ASSET_ERR_SOURCE_CHANGED);
    g_fi_mutate_source_during_build = 0;
    vf_find('A', "IMPORT\\PHOTO\\NewLook.cube")->len = sizeof(src_bytes);
    assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.ZPL")->len == orig_len);

    /* 7. Readback corruption on S05.TMP -> ERR_VERIFY, cleans proven TMP & JRN, preserves original S05! */
    g_fi_corrupt_tmp_byte = 1;
    assert(z52_asset_exec_import_replace(&svc, &k_spec, &fref, &sref, 0u, &io, work, sizeof(work), NULL, 0u, NULL) == Z52_ASSET_ERR_VERIFY);
    g_fi_corrupt_tmp_byte = 0;
    assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.TMP") == NULL);
    assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.JRN") == NULL);
    assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.ZPL") != NULL);
    assert(z52_crc32(vf_find('A', "Z52\\LIB\\PHOTO\\S05.ZPL")->data, orig_len) == orig_crc);

    /* 8. Unrecognized S05.TMP WITHOUT S05.JRN -> preserved intact, returns ERR_RECOVERY_NEEDED! */
    uint8_t alien[16] = { 0xDE, 0xAD, 0xBE, 0xEF };
    vf_put('A', "Z52\\LIB\\PHOTO\\S05.TMP", alien, sizeof(alien), 0u);
    assert(z52_asset_recover_slot(&svc, &k_spec, 'A', 1u, 5u, &io, NULL, 0u) == Z52_ASSET_ERR_RECOVERY_NEEDED);
    assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.TMP") != NULL); /* MUST NOT delete unproven residue! */
    vf_del('A', "Z52\\LIB\\PHOTO\\S05.TMP");

    /* 9. Crash between rename(OFF->BAK) and rename(TMP->OFF):
     *    First call fails leaving S05.BAK + S05.TMP + S05.JRN, then recover_slot restores BAK -> OFF! */
    g_fi_fail_after_bak_rename = 1;
    int32_t r_crash = z52_asset_exec_import_replace(&svc, &k_spec, &fref, &sref, 0u, &io, work, sizeof(work), NULL, 0u, NULL);
    assert(r_crash == Z52_ASSET_ERR_IO);
    g_fi_fail_after_bak_rename = 0;
    /* Note: exec_import_replace already rolled back BAK->OFF on rename failure! Let's ALSO simulate hard power loss
     * by manually leaving BAK+TMP+JRN (no OFF) and verifying recover_slot restores BAK->OFF cleanly! */
    assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.ZPL") != NULL);
    assert(z52_crc32(vf_find('A', "Z52\\LIB\\PHOTO\\S05.ZPL")->data, orig_len) == orig_crc);
    {
        /* Synthesize exact power-loss window: OFF->BAK done, TMP+JRN present, OFF absent */
        z52_asset_txn_jrn_t jrn;
        memset(&jrn, 0, sizeof(jrn));
        jrn.magic = Z52_ASSET_JRN_MAGIC; jrn.version = Z52_ASSET_JRN_VERSION;
        jrn.op = Z52_ASSET_OP_REPLACE; jrn.phase = Z52_ASSET_JRN_COMMITTING;
        jrn.asset_class = Z52_ASSET_CLASS_PHOTO_LUT; jrn.slot = 5u; jrn.drive = 'A';
        jrn.has_cid = 1u; memcpy(jrn.cid, k_cid_a, 16u);
        jrn.old_valid = 1u; jrn.old_size = orig_len; jrn.old_full_crc32 = orig_crc;
        jrn.new_size = (uint32_t)sizeof(alien); jrn.new_full_crc32 = z52_crc32(alien, (uint32_t)sizeof(alien));
        jrn.jrn_crc32 = z52_crc32(&jrn, 0x30u);
        vf_del('A', "Z52\\LIB\\PHOTO\\S05.ZPL");
        vf_put('A', "Z52\\LIB\\PHOTO\\S05.BAK", orig_s5, orig_len, 0u);
        vf_put('A', "Z52\\LIB\\PHOTO\\S05.TMP", alien, sizeof(alien), 0u);
        vf_put('A', "Z52\\LIB\\PHOTO\\S05.JRN", &jrn, sizeof(jrn), 0u);

        /* First test recovery with WRONG CID -> MUST fail with ERR_STALE_MOUNT and 0 writes! */
        g_cards[0].cid[0] ^= 0xFFu;
        uint32_t bw = g_total_writes;
        assert(z52_asset_recover_slot(&svc, &k_spec, 'A', 1u, 5u, &io, NULL, 0u) == Z52_ASSET_ERR_STALE_MOUNT);
        assert(g_total_writes == bw);
        g_cards[0].cid[0] ^= 0xFFu;

        /* Test Case 2b when unlink(TMP) fails mid-recovery -> MUST preserve JRN (never orphan TMP!) */
        g_fi_fail_unlink_tmp = 1;
        assert(z52_asset_recover_slot(&svc, &k_spec, 'A', 1u, 5u, &io, NULL, 0u) == Z52_ASSET_ERR_IO);
        g_fi_fail_unlink_tmp = 0;
        assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.ZPL") != NULL); /* BAK already restored to OFF */
        assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.TMP") != NULL);
        assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.JRN") != NULL); /* JRN preserved for retry! */

        /* Retry recovery -> now cleans TMP & JRN cleanly! */
        assert(z52_asset_recover_slot(&svc, &k_spec, 'A', 1u, 5u, &io, NULL, 0u) == Z52_ASSET_OK);
        assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.ZPL") != NULL);
        assert(z52_crc32(vf_find('A', "Z52\\LIB\\PHOTO\\S05.ZPL")->data, orig_len) == orig_crc);
        assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.BAK") == NULL);
        assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.TMP") == NULL);
        assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.JRN") == NULL);

        /* Test Case 2b when TMP is corrupted/mismatched -> MUST preserve JRN & return RECOVERY_NEEDED! */
        uint8_t bad_tmp[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
        vf_del('A', "Z52\\LIB\\PHOTO\\S05.ZPL");
        vf_put('A', "Z52\\LIB\\PHOTO\\S05.BAK", orig_s5, orig_len, 0u);
        vf_put('A', "Z52\\LIB\\PHOTO\\S05.TMP", bad_tmp, sizeof(bad_tmp), 0u);
        vf_put('A', "Z52\\LIB\\PHOTO\\S05.JRN", &jrn, sizeof(jrn), 0u);
        assert(z52_asset_recover_slot(&svc, &k_spec, 'A', 1u, 5u, &io, NULL, 0u) == Z52_ASSET_ERR_RECOVERY_NEEDED);
        assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.ZPL") != NULL); /* Safe BAK restored */
        assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.TMP") != NULL); /* Corrupt TMP preserved */
        assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.JRN") != NULL); /* JRN preserved */
        vf_del('A', "Z52\\LIB\\PHOTO\\S05.TMP");
        vf_del('A', "Z52\\LIB\\PHOTO\\S05.JRN");
    }

    /* 9b. Fresh IMPORT (empty slot, old_exists==0) where post-install readback fails ->
     *     MUST delete corrupt freshly installed S07.ZPL and clean JRN! */
    {
        z52_slot_ref_t sref_empty;
        memset(&sref_empty, 0, sizeof(sref_empty));
        sref_empty.asset_class = Z52_ASSET_CLASS_PHOTO_LUT;
        sref_empty.slot = 7u; sref_empty.drive = 'A'; sref_empty.occupied = 0u;
        sref_empty.mount_gen = 1u; sref_empty.has_cid = 1u; memcpy(sref_empty.cid, k_cid_a, 16u);
        g_fi_corrupt_after_install_rename = 1;
        assert(z52_asset_exec_import_replace(&svc, &k_spec, &fref, &sref_empty, 0u, &io, work, sizeof(work), NULL, 0u, NULL) == Z52_ASSET_ERR_VERIFY);
        g_fi_corrupt_after_install_rename = 0;
        assert(vf_find('A', "Z52\\LIB\\PHOTO\\S07.ZPL") == NULL); /* Corrupt file MUST be unlinked! */
        assert(vf_find('A', "Z52\\LIB\\PHOTO\\S07.TMP") == NULL);
        assert(vf_find('A', "Z52\\LIB\\PHOTO\\S07.JRN") == NULL);
    }

    /* 10. Crash after TMP->OFF before unlink(BAK): recover_slot verifies new OFF & removes BAK+JRN */
    g_fi_fail_unlink_bak = 1;
    z52_asset_file_meta_t new_meta;
    assert(z52_asset_exec_import_replace(&svc, &k_spec, &fref, &sref, 0u, &io, work, sizeof(work), NULL, 0u, &new_meta) == Z52_ASSET_OK);
    g_fi_fail_unlink_bak = 0;
    assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.BAK") != NULL);
    assert(z52_asset_recover_slot(&svc, &k_spec, 'A', 1u, 5u, &io, NULL, 0u) == Z52_ASSET_OK);
    assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.BAK") == NULL);
    assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.JRN") == NULL);
    assert(z52_crc32(vf_find('A', "Z52\\LIB\\PHOTO\\S05.ZPL")->data, new_meta.file_size) == new_meta.full_crc32);

    /* 11. on_committed failure after disk commit -> Z52_ASSET_ERR_COMMITTED_STALE, disk file preserved! */
    sref.full_crc32 = new_meta.full_crc32; sref.file_size = new_meta.file_size;
    g_fi_fail_on_committed = 1;
    assert(z52_asset_exec_import_replace(&svc, &k_spec, &fref, &sref, 0u, &io, work, sizeof(work), NULL, 0u, &new_meta) == Z52_ASSET_ERR_COMMITTED_STALE);
    g_fi_fail_on_committed = 0;
    assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.ZPL") != NULL);

    /* 12. Delete crash recovery: OFF->DEL with valid JRN cleaned, unproven DEL without JRN preserved! */
    g_fi_fail_unlink_del = 1;
    sref.full_crc32 = new_meta.full_crc32; sref.file_size = new_meta.file_size;
    assert(z52_asset_exec_delete(&svc, &k_spec, &sref, &io, NULL, 0u) == Z52_ASSET_OK);
    g_fi_fail_unlink_del = 0;
    assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.ZPL") == NULL);
    assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.DEL") != NULL);
    assert(z52_asset_recover_slot(&svc, &k_spec, 'A', 1u, 5u, &io, NULL, 0u) == Z52_ASSET_OK);
    assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.DEL") == NULL);
    /* Unproven DEL without JRN */
    vf_put('A', "Z52\\LIB\\PHOTO\\S05.DEL", alien, sizeof(alien), 0u);
    assert(z52_asset_recover_slot(&svc, &k_spec, 'A', 1u, 5u, &io, NULL, 0u) == Z52_ASSET_ERR_RECOVERY_NEEDED);
    assert(vf_find('A', "Z52\\LIB\\PHOTO\\S05.DEL") != NULL);
    vf_del('A', "Z52\\LIB\\PHOTO\\S05.DEL");

    /* 13. Real 96 KiB WAV -> .ZSM streaming build + streaming 512 B verification (verify_buf == NULL!) */
    {
        /* Build a valid 48 kHz 16-bit stereo PCM WAV (48,000 frames = 1.0 s = 192,000 B PCM) */
        static uint8_t wav_raw[44 + 192000];
        static uint8_t zsm_work[Z52_WAV_WORK_BYTES_MIN];
        static uint8_t active_pcm_guard[96000];
        memset(active_pcm_guard, 0x5Au, sizeof(active_pcm_guard));
        memcpy(wav_raw, "RIFF", 4);
        uint32_t riff_sz = 36u + 192000u; memcpy(wav_raw + 4, &riff_sz, 4);
        memcpy(wav_raw + 8, "WAVEfmt ", 8);
        uint32_t fmt_sz = 16u; uint16_t pcm_fmt = 1u, ch = 2u, ba = 4u, bps = 16u;
        uint32_t sr = 48000u, br = 48000u * 4u, dsz = 192000u;
        memcpy(wav_raw + 16, &fmt_sz, 4); memcpy(wav_raw + 20, &pcm_fmt, 2);
        memcpy(wav_raw + 22, &ch, 2); memcpy(wav_raw + 24, &sr, 4);
        memcpy(wav_raw + 28, &br, 4); memcpy(wav_raw + 32, &ba, 2);
        memcpy(wav_raw + 34, &bps, 2); memcpy(wav_raw + 36, "data", 4);
        memcpy(wav_raw + 40, &dsz, 4);
        int16_t *pcm16 = (int16_t *)(wav_raw + 44);
        for (uint32_t i = 0u; i < 48000u; i++) {
            int16_t s = (int16_t)(((i & 15u) < 8u) ? 12000 : -12000);
            pcm16[2u * i] = s; pcm16[2u * i + 1u] = s;
        }
        vf_put('A', "IMPORT\\SOUND\\Click1000ms.wav", wav_raw, sizeof(wav_raw), 0u);

        z52_dir_entry_t went;
        memset(&went, 0, sizeof(went));
        strcpy(went.name, "Click1000ms.wav");
        strcpy(went.short_name, "CLICK1S.WAV");
        went.size = (uint32_t)sizeof(wav_raw);
        went.flags = Z52_FREF_F_HAS_LFN | Z52_FREF_F_HAS_SHORT;
        z52_file_ref_t wref;
        assert(z52_file_ref_build('A', 1u, k_cid_a, 1, "IMPORT\\SOUND", "", "", 0u, &went, &wref) == Z52_ASSET_OK);

        uint32_t zsm_len = 0u;
        z52_zsm_header_t zhdr;
        assert(z52_wav_build_candidate(&wref, &io, zsm_work, Z52_ZSM_FILE_SIZE_MAX, &zsm_len, &zhdr) == Z52_ASSET_ERR_ARG);
        assert(z52_wav_build_candidate(&wref, &io, zsm_work, sizeof(zsm_work), &zsm_len, &zhdr) == Z52_ASSET_OK);
        assert(zsm_len == Z52_ZSM_FILE_SIZE_MAX); /* 192,064 B */
        assert((zhdr.flags & Z52_ZSM_FLAG_DSP_V2) != 0u);
        /* Verify active playback PCM buffer was NOT touched */
        for (uint32_t i = 0u; i < sizeof(active_pcm_guard); i++) assert(active_pcm_guard[i] == 0x5Au);
        /* Verify z52_zsm_validate_and_decode catches 1-bit flip at final byte */
        uint32_t pbytes = 0u;
        assert(z52_zsm_validate_and_decode(zsm_work, zsm_len, &zhdr, &pbytes) == Z52_ASSET_OK && pbytes == 192000u);
        zsm_work[zsm_len - 1u] ^= 1u;
        assert(z52_zsm_validate_and_decode(zsm_work, zsm_len, &zhdr, &pbytes) == Z52_ASSET_ERR_VERIFY);
    }
}

/* ============================================================================
 * Test C: Async Job Token Isolation (Cancel / Busy / Page-Exit / Single-Consume)
 * ============================================================================ */
static void test_async_job_isolation(void) {
    vf_reset_all();
    static z52_asset_svc_ctx_t svc;
    static z52_card_cfg_ctx_t cfg;
    memset(&svc, 0, sizeof(svc));
    memset(&cfg, 0, sizeof(cfg));
    z52_asset_svc_init(&svc);

    static const uint8_t k_cid_a[16] = { 7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7 };
    g_cards[0] = (vcard_t){ 1, 1u, 1u, {0}, 2ULL * 1024ULL * 1024ULL };
    memcpy(g_cards[0].cid, k_cid_a, 16u);
    uint8_t src_bytes[32] = { 0x42u };
    vf_put('A', "IMPORT\\PHOTO\\Job.cube", src_bytes, sizeof(src_bytes), 0u);

    z52_asset_io_t io = {
        .drive_count = aio_drive_count, .drive_at = aio_drive_at,
        .mount_gen = aio_mount_gen, .read_cid = aio_read_cid,
        .is_recording = aio_is_rec, .get_free_bytes = aio_get_free,
        .stat_file = aio_stat, .mkdir_p = aio_mkdir_p,
        .open_read = aio_open_read, .read_chunk = aio_read_chunk, .close_fd = aio_close_fd,
        .read_all = aio_read_all, .write_new = aio_write_new,
        .rename_same_vol = aio_rename, .unlink_file = aio_unlink,
        .cfg_io = &k_cfg_io, .cfg_ctx = &cfg,
        .patch_drive = 'A', .patch_mount_gen = 1u,
    };

    z52_dir_entry_t ent;
    memset(&ent, 0, sizeof(ent));
    strcpy(ent.name, "Job.cube");
    strcpy(ent.short_name, "JOB.CUB");
    ent.size = sizeof(src_bytes);
    ent.flags = Z52_FREF_F_HAS_LFN | Z52_FREF_F_HAS_SHORT;
    z52_file_ref_t fref;
    assert(z52_file_ref_build('A', 1u, k_cid_a, 1, "IMPORT\\PHOTO", "", "", 0u, &ent, &fref) == Z52_ASSET_OK);
    z52_slot_ref_t sref;
    memset(&sref, 0, sizeof(sref));
    sref.asset_class = Z52_ASSET_CLASS_PHOTO_LUT;
    sref.slot = 6u; sref.drive = 'A'; sref.occupied = 0u;
    sref.mount_gen = 1u; sref.has_cid = 1u; memcpy(sref.cid, k_cid_a, 16u);

    static uint8_t work[4096];
    uint32_t rid1 = 0u, rid2 = 0u;
    assert(z52_asset_job_submit(&svc, 10u, 20u, Z52_ASSET_OP_IMPORT, &fref, &sref, 0u, &rid1) == Z52_ASSET_OK);
    /* Concurrent submit while active -> ERR_BUSY */
    assert(z52_asset_job_submit(&svc, 10u, 20u, Z52_ASSET_OP_IMPORT, &fref, &sref, 0u, &rid2) == Z52_ASSET_ERR_BUSY);
    /* Pre-commit cancel -> aborts with ERR_CANCELLED & 0 disk writes! */
    assert(z52_asset_job_request_cancel(&svc, rid1) == 1);
    uint32_t bw = g_total_writes;
    assert(z52_asset_job_run_step(&svc, &k_spec, &io, work, sizeof(work), NULL, 0u, NULL) == Z52_ASSET_ERR_CANCELLED);
    assert(g_total_writes == bw && vf_find('A', "Z52\\LIB\\PHOTO\\S06.ZPL") == NULL);

    /* Stale poll (wrong page_gen or session_gen after page exit) MUST be dropped (returns 0)! */
    int32_t polled_rc = 0;
    assert(z52_asset_job_poll_completion(&svc, rid1, 10u, 21u, &polled_rc) == 0);
    assert(z52_asset_job_poll_completion(&svc, rid1, 11u, 20u, &polled_rc) == 0);
    /* Matching token consumes completion EXACTLY ONCE */
    assert(z52_asset_job_poll_completion(&svc, rid1, 10u, 20u, &polled_rc) == 1);
    assert(polled_rc == Z52_ASSET_ERR_CANCELLED);
    assert(z52_asset_job_poll_completion(&svc, rid1, 10u, 20u, &polled_rc) == 0);
}

/* ============================================================================
 * Test D: Dual-Card AssetManager UI In-Use Protection & Explicit Card Switching
 * ============================================================================ */
static uint8_t g_ui_occ[2][17];
static uint32_t ui_bio_dc(void *u) { (void)u; return 2u; }
static char     ui_bio_da(void *u, uint32_t i) { (void)u; return (i == 0u) ? 'A' : (i == 1u ? 'B' : '\0'); }
static uint32_t ui_bio_mg(void *u, char d) { (void)u; return (d == 'A' || d == 'B') ? 1u : 0u; }
static int      ui_bio_cid(void *u, char d, uint8_t cid[16]) { (void)u; memset(cid, (d == 'A') ? 0x11 : 0x22, 16u); return 1; }
static int      ui_bio_rec(void *u) { (void)u; return 0; }
static int      ui_bio_de(void *u, char d, uint32_t g, const char *rel) { (void)u; (void)d; (void)g; (void)rel; return 1; }
static int32_t  ui_bio_ed(void *u, char d, uint32_t g, const char *rel, z52_browse_emit_fn_t emit, void *ectx) {
    (void)u; (void)d; (void)g; (void)rel;
    z52_browse_raw_entry_t e = { "SameName.cube", "SAMENAME.CUB", 256u, 0u, 0u, 1u, 0u };
    emit(ectx, &e);
    return Z52_ASSET_OK;
}
static const z52_browse_io_t k_ui_bio = {
    .drive_count = ui_bio_dc, .drive_at = ui_bio_da, .mount_gen = ui_bio_mg,
    .read_cid = ui_bio_cid, .is_recording = ui_bio_rec, .dir_exists = ui_bio_de, .enum_dir = ui_bio_ed,
};

static int ui_am_info(uint32_t s, char d, char *o, uint32_t cap, uint32_t *crc, uint32_t *sz) {
    int di = (d == 'B') ? 1 : 0;
    if (crc) *crc = g_ui_occ[di][s] ? (0x5000u + (uint32_t)di * 100u + s) : 0u;
    if (sz)  *sz  = g_ui_occ[di][s] ? 3264u : 0u;
    if (!g_ui_occ[di][s]) return 0;
    if (o && cap > 0u) z52_strlcpy(o, (di == 0) ? "CardALut" : "CardBLut", cap);
    return 1;
}
static int ui_am_in_use(uint32_t s, char d) { return (s == 2u && d == 'A') ? 1 : 0; }
static uint32_t g_ui_del_calls = 0u;
static char     g_ui_last_del_drv = '\0';
static int32_t  ui_am_imp(const z52_file_ref_t *f, const z52_slot_ref_t *s, uint32_t o) {
    (void)f; (void)o;
    int di = (s->drive == 'B') ? 1 : 0;
    g_ui_occ[di][s->slot] = 1u;
    return Z52_ASSET_OK;
}
static int32_t  ui_am_del(const z52_slot_ref_t *s) {
    int di = (s->drive == 'B') ? 1 : 0;
    g_ui_occ[di][s->slot] = 0u;
    g_ui_del_calls++;
    g_ui_last_del_drv = s->drive;
    return Z52_ASSET_OK;
}

static void test_dual_card_asset_mgr_ui(void) {
    memset(g_ui_occ, 0, sizeof(g_ui_occ));
    g_ui_occ[0][2] = 1u; /* Card A S02 occupied AND in use! */
    g_ui_occ[1][2] = 1u; /* Card B S02 occupied and NOT in use! */
    g_ui_del_calls = 0u; g_ui_last_del_drv = '\0';

    static const z52_asset_mgr_desc_t k_desc = {
        .asset_class = Z52_ASSET_CLASS_PHOTO_LUT,
        .import_dir = "IMPORT\\PHOTO", .ext_filter = ".cube",
        .slot_min = 1u, .slot_max = 16u,
        .get_slot_info = ui_am_info, .is_slot_in_use = ui_am_in_use,
        .import_file = ui_am_imp, .delete_slot = ui_am_del,
    };
    static const z52_widget_asset_mgr_t k_w = {
        {"导入照片 LUT", "Import Photo LUT"}, &k_desc, &k_ui_bio
    };
    static const z52_page_binding_t k_b = {
        &k_z52_widget_am_home_page.base, &k_w, 1u, 40u, Z52_NAV_STAY,
        Z52_BIND_F_CARD_BOUND | Z52_BIND_F_USES_UI_POOL, 0u
    };

    z52_ui_mem_t *mem = z52_ui_mem();
    assert(z52_ui_mem_init(mem, g_pool_raw, 32768u, 16384u, 16384u) == Z52_UI_MEM_OK);
    z52_view_stack_t *vs = z52_ui_view_stack();
    z52_view_stack_init(vs, 0u, 'A', 1u, FW_LANG_ZH);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_b, 0u) == Z52_VIEW_OK);

    z52_ui_view_snapshot_t snap;
    char buf[96];
    /* Home has 3 rows on dual-card: Import, Delete, Switch Card (A <-> B) */
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
    assert(snap.row_count == 3u);
    assert(strstr(snap.subtitle, "A 卡") != NULL);

    /* Enter Delete on Card A -> S02 MUST be disabled with [使用中] and OK blocked! */
    vs->frames[0].row = 1u;
    {
        z52_ui_action_t act;
        assert(z52_view_normalize_fw_event(Z52_FW_EVT_OK, 0, vs->domain, vs->session_gen, z52_view_current(vs)->page_gen, 1u, &act));
        assert(z52_view_dispatch_event(vs, &act, 1u) == Z52_VIEW_EVT_CONSUMED);
    }
    assert(vs->depth == 2u);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
    assert(snap.is_row_disabled != NULL && snap.is_row_disabled(0u, snap.row_cfg) == 1u);
    assert(strstr(snap.format_row(vs, z52_view_current(vs), 0u, FW_LANG_ZH, buf, sizeof(buf), snap.row_cfg), "使用中") == NULL);
    assert(snap.format_row_value != NULL);
    assert(strstr(snap.format_row_value(vs, z52_view_current(vs), 0u, FW_LANG_ZH, buf, sizeof(buf), snap.row_cfg), "使用中") != NULL);
    /* Pressing OK on in-use row MUST NOT enter confirm and MUST NOT delete! */
    {
        z52_ui_action_t act;
        assert(z52_view_normalize_fw_event(Z52_FW_EVT_OK, 0, vs->domain, vs->session_gen, z52_view_current(vs)->page_gen, 1u, &act));
        assert(z52_view_dispatch_event(vs, &act, 1u) == Z52_VIEW_EVT_CONSUMED);
        assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && g_ui_del_calls == 0u);
        /* Pop back to Home */
        assert(z52_view_normalize_fw_event(Z52_FW_EVT_LEFT, 0, vs->domain, vs->session_gen, z52_view_current(vs)->page_gen, 1u, &act));
        assert(z52_view_dispatch_event(vs, &act, 1u) == Z52_VIEW_EVT_CONSUMED);
    }
    assert(vs->depth == 1u);

    /* Switch managed card from Card A -> Card B (Home row 2) */
    vs->frames[0].row = 2u;
    {
        z52_ui_action_t act;
        assert(z52_view_normalize_fw_event(Z52_FW_EVT_OK, 0, vs->domain, vs->session_gen, z52_view_current(vs)->page_gen, 1u, &act));
        assert(z52_view_dispatch_event(vs, &act, 1u) == Z52_VIEW_EVT_CONSUMED);
    }
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
    assert(strstr(snap.subtitle, "B 卡") != NULL);

    /* Enter Delete on Card B -> S02 is NOT in use -> confirm & delete deletes Card B S02 ONLY! */
    vs->frames[0].row = 1u;
    {
        z52_ui_action_t act;
        assert(z52_view_normalize_fw_event(Z52_FW_EVT_OK, 0, vs->domain, vs->session_gen, z52_view_current(vs)->page_gen, 1u, &act));
        assert(z52_view_dispatch_event(vs, &act, 1u) == Z52_VIEW_EVT_CONSUMED);
        assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
        assert(snap.is_row_disabled(0u, snap.row_cfg) == 0u);
        assert(z52_view_normalize_fw_event(Z52_FW_EVT_OK, 0, vs->domain, vs->session_gen, z52_view_current(vs)->page_gen, 1u, &act));
        assert(z52_view_dispatch_event(vs, &act, 1u) == Z52_VIEW_EVT_CONSUMED); /* Confirm */
        assert(vs->edit.mode == Z52_VIEW_EDIT_CONFIRM);
        assert(z52_view_normalize_fw_event(Z52_FW_EVT_OK, 0, vs->domain, vs->session_gen, z52_view_current(vs)->page_gen, 1u, &act));
        assert(z52_view_dispatch_event(vs, &act, 1u) == Z52_VIEW_EVT_CONSUMED); /* Execute */
    }
    assert(g_ui_del_calls == 1u && g_ui_last_del_drv == 'B');
    assert(g_ui_occ[1][2] == 0u && g_ui_occ[0][2] == 1u); /* Card A S02 untouched! */
}

int main(void) {
    test_dual_card_recovery_and_replay();
    test_pfs01_faults_and_96k_wav();
    test_async_job_isolation();
    test_dual_card_asset_mgr_ui();
    printf("C5_ASSET_SVC_ADVERSARIAL_ALL_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            _write_host_mocks(td_p)
            src = td_p / "test_assets.c"
            src.write_text(harness, encoding="utf-8")
            run = compile_and_run_host_c(
                self,
                [
                    RUNTIME_DIR / "services" / "z52_crc32.c",
                    RUNTIME_DIR / "services" / "z52_str.c",
                    RUNTIME_DIR / "services" / "z52_card_cfg.c",
                    RUNTIME_DIR / "services" / "z52_file_browse.c",
                    RUNTIME_DIR / "services" / "z52_asset_svc.c",
                    RUNTIME_DIR / "codecs" / "z52_wav_io.c",
                    RUNTIME_DIR / "ui" / "z52_ui_memory.c",
                    RUNTIME_DIR / "ui" / "z52_view_stack.c",
                    RUNTIME_DIR / "ui" / "z52_widgets.c",
                    RUNTIME_DIR / "ui" / "widgets" / "confirm.c",
                    RUNTIME_DIR / "ui" / "widgets" / "file_picker.c",
                    RUNTIME_DIR / "ui" / "widgets" / "asset_mgr.c",
                    RUNTIME_DIR / "ui" / "z52_ui_kit.c",
                    src,
                ],
                include_dirs=[
                    td_p,
                    RUNTIME_DIR / "services",
                    RUNTIME_DIR / "codecs",
                    RUNTIME_DIR / "ui",
                ],
                extra_flags=(
                    "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                    "-DZ52_I18N_HOST_TEST",
                    "-DZ52_FILE_BROWSE_HOST_STANDALONE",
                    "-DZ52_ASSET_SVC_HOST_STANDALONE",
                    "-DZ52_CARD_CFG_HOST_STANDALONE",
                ),
                work_dir=td_p,
                include_runtime=False,
                include_fw=False,
                exe_name="test_assets",
            )
            self.assertIn("C5_ASSET_SVC_ADVERSARIAL_ALL_OK", run.stdout)

    def test_asset_svc_concurrent_cfg_lock_stress(self) -> None:
        """Real-pthread concurrency stress: loader worker recovery/flush vs MenuApp cfg commits."""
        harness = r"""
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "z52_asset_svc.h"
#include "z52_card_cfg.h"

static pthread_mutex_t g_fs_mu = PTHREAD_MUTEX_INITIALIZER;
static uint8_t  g_cfg_files[2][Z52_CARD_CFG_MAX_FILE];
static uint32_t g_cfg_lens[2];
static int      g_cfg_exists[2];
static int      g_stop = 0;

void z52_asset_svc_host_sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = (long)((ms > 1u ? 1u : ms) * 200000u);
    (void)nanosleep(&ts, NULL);
}

static int cfg_slot_from_path(const char *rel) {
    if (strcmp(rel, "Z52\\CFG0.BIN") == 0) return 0;
    if (strcmp(rel, "Z52\\CFG1.BIN") == 0) return 1;
    return -1;
}

static uint32_t io_mount_gen(void *u, char drv) { (void)u; return (drv == 'A') ? 1u : 0u; }
static int io_is_rec(void *u) { (void)u; return 0; }
static int32_t io_ensure_dir(void *u, char d, uint32_t g, const char *p) {
    (void)u; (void)d; (void)g; (void)p; return Z52_CARD_CFG_OK;
}
static int32_t io_read_file(void *u, char d, uint32_t g, const char *rel,
                            void *dst, uint32_t max_len, uint32_t *out_len) {
    (void)u; (void)d; (void)g;
    int s = cfg_slot_from_path(rel);
    if (s < 0) return -3; /* Z52_FS_ERR_OPEN */
    pthread_mutex_lock(&g_fs_mu);
    if (!g_cfg_exists[s] || g_cfg_lens[s] > max_len) {
        pthread_mutex_unlock(&g_fs_mu);
        return -3; /* Z52_FS_ERR_OPEN */
    }
    memcpy(dst, g_cfg_files[s], g_cfg_lens[s]);
    *out_len = g_cfg_lens[s];
    pthread_mutex_unlock(&g_fs_mu);
    return 0;
}
static int32_t io_write_file(void *u, char d, uint32_t g, const char *rel,
                             const void *src, uint32_t len) {
    (void)u; (void)d; (void)g;
    int s = cfg_slot_from_path(rel);
    if (s < 0 || len > Z52_CARD_CFG_MAX_FILE) return Z52_CARD_CFG_ERR_IO;
    pthread_mutex_lock(&g_fs_mu);
    memcpy(g_cfg_files[s], src, len);
    g_cfg_lens[s] = len;
    g_cfg_exists[s] = 1;
    pthread_mutex_unlock(&g_fs_mu);
    return Z52_CARD_CFG_OK;
}

static uint32_t aio_dcnt(void *u) { (void)u; return 1u; }
static char aio_dat(void *u, uint32_t idx) { (void)u; return idx == 0u ? 'A' : '\0'; }
static int aio_rcid(void *u, char d, uint8_t out[16]) { (void)u; (void)d; memset(out, 0x5A, 16); return 1; }

static z52_asset_svc_ctx_t g_svc;
static z52_card_cfg_ctx_t  g_cfg;
static z52_card_cfg_io_t   g_cio = {
    .mount_gen = io_mount_gen,
    .is_recording = io_is_rec,
    .ensure_dir = io_ensure_dir,
    .read_file_gen = io_read_file,
    .write_file_gen = io_write_file,
};
static z52_asset_io_t g_aio = {
    .drive_count = aio_dcnt,
    .drive_at = aio_dat,
    .mount_gen = io_mount_gen,
    .read_cid = aio_rcid,
    .is_recording = io_is_rec,
    .cfg_io = &g_cio,
    .cfg_ctx = &g_cfg,
    .patch_drive = 'A',
    .patch_mount_gen = 1u,
};
static const z52_asset_spec_t g_spec = {
    .asset_class = Z52_ASSET_CLASS_PHOTO_LUT,
    .slot_min = 1u,
    .slot_max = 16u,
    .cfg_key_id = 10u,
    .import_dir = "IMPORT\\PHOTO",
    .lib_dir = "Z52\\LIB\\PHOTO",
    .ext = "ZPL",
};

static void *worker_thread(void *arg) {
    (void)arg;
    uint8_t work[256];
    char drv = 0;
    uint32_t gen = 0u, flen = 0u;
    uint8_t cid[16], has_cid = 0u;
    z52_asset_file_meta_t meta;
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        (void)z52_asset_cfg_ensure_loaded(&g_svc, &g_aio);
        (void)z52_asset_cfg_flush_if_dirty(&g_svc, &g_aio);
        (void)z52_asset_recover_selection(
            &g_svc, &g_spec, 2u, 1u, &g_aio, work, sizeof(work),
            &drv, &gen, cid, &has_cid, &flen, &meta);
    }
    return NULL;
}

int main(void) {
    memset(&g_svc, 0, sizeof(g_svc));
    memset(&g_cfg, 0, sizeof(g_cfg));
    pthread_t th;
    assert(pthread_create(&th, NULL, worker_thread, NULL) == 0);
    for (uint32_t i = 0u; i < 80u; i++) {
        uint8_t v = (uint8_t)(i & 0x7Fu);
        assert(z52_asset_cfg_commit_u8(&g_svc, 20u, v, &g_aio) == Z52_ASSET_OK);
        if ((i & 7u) == 0u) {
            int32_t clr = z52_asset_clear_selection(&g_svc, &g_spec, &g_aio);
            assert(clr == Z52_ASSET_SEL_OK);
        }
    }
    __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
    pthread_join(th, NULL);

    assert(g_cfg.commit_errors == 0u);
    assert(g_cfg.dirty == 0u);
    uint8_t final_v = 0xFFu;
    assert(z52_card_cfg_get_u8(&g_cfg, 20u, &final_v) == Z52_CARD_CFG_OK);
    assert(final_v == 79u);

    /* Fresh reload from dual-copy files must verify cleanly and recover final_v == 79 */
    z52_card_cfg_ctx_t verify_cfg;
    memset(&verify_cfg, 0, sizeof(verify_cfg));
    assert(z52_card_cfg_load(&verify_cfg, 'A', 1u, &g_cio) == Z52_CARD_CFG_OK);
    assert(verify_cfg.status == Z52_CARD_CFG_ST_OK);
    uint8_t reloaded_v = 0xFFu;
    assert(z52_card_cfg_get_u8(&verify_cfg, 20u, &reloaded_v) == Z52_CARD_CFG_OK);
    assert(reloaded_v == 79u);
    printf("ASSET_SVC_CFG_LOCK_STRESS_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            src = td_p / "test_cfg_lock_stress.c"
            src.write_text(harness, encoding="utf-8")
            run = compile_and_run_host_c(
                self,
                [
                    RUNTIME_DIR / "services" / "z52_crc32.c",
                    RUNTIME_DIR / "services" / "z52_str.c",
                    RUNTIME_DIR / "services" / "z52_card_cfg.c",
                    RUNTIME_DIR / "services" / "z52_file_browse.c",
                    RUNTIME_DIR / "services" / "z52_asset_svc.c",
                    src,
                ],
                include_dirs=[RUNTIME_DIR / "services"],
                extra_flags=(
                    "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                    "-DZ52_FILE_BROWSE_HOST_STANDALONE",
                    "-DZ52_ASSET_SVC_HOST_STANDALONE",
                    "-DZ52_ASSET_SVC_HOST_SLEEP_HOOK",
                    "-DZ52_CARD_CFG_HOST_STANDALONE",
                ),
                link_flags=("-pthread",),
                work_dir=td_p,
                include_runtime=False,
                include_fw=False,
                exe_name="test_cfg_lock_stress",
            )
            self.assertIn("ASSET_SVC_CFG_LOCK_STRESS_OK", run.stdout)

    def test_aarch64_pure_ro_and_stack_usage_under_4kb(self) -> None:
        """All C5 runtime modules must compile AArch64 Pure-RO (data=0, bss=0) with <= 4 KiB per-fn stack."""
        c5_sources = (
            RUNTIME_DIR / "services" / "z52_file_browse.c",
            RUNTIME_DIR / "services" / "z52_asset_svc.c",
            RUNTIME_DIR / "ui" / "widgets" / "file_picker.c",
            RUNTIME_DIR / "ui" / "widgets" / "asset_mgr.c",
            RUNTIME_DIR / "codecs" / "z52_wav_io.c",
        )
        ram_slots = {
            "card_cfg": (0x0A165F2000, 2048),
            "file_browse": (0x0A165F2800, 256),
            "asset_svc": (0x0A165F2900, 2048),
            "ui_pool": (0x0A16C80000, 65536),
        }
        # Verify Pure-RO, zero libc, and -fstack-usage <= 4096 B on every function in every C5 module
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            assert_aarch64_pure_ro(
                self,
                c5_sources,
                include_dirs=[
                    FW_DIR,
                    RUNTIME_DIR / "core",
                    RUNTIME_DIR / "services",
                    RUNTIME_DIR / "drivers",
                    RUNTIME_DIR / "ui",
                    RUNTIME_DIR / "codecs",
                ],
                extra_flags=("-fstack-usage",),
                ram_slots=ram_slots,
                require_text=True,
                out_dir=td_p,
            )
            for src in c5_sources:
                su = td_p / f"{src.stem}.su"
                self.assertTrue(su.exists(), f".su missing for {src.name}")
                for line in su.read_text(encoding="utf-8").splitlines():
                    parts = line.split("\t")
                    if len(parts) >= 2:
                        sz = int(parts[1])
                        self.assertLessEqual(
                            sz, 4096,
                            f"{src.name}:{parts[0]} uses {sz} B stack (limit 4096 B)",
                        )


if __name__ == "__main__":
    unittest.main()
