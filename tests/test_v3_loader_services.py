"""Batch 2 host & Unicorn behavioral tests for Loader v3 services:
  - sd_mount_state odd/even mount_gen[2] state machine (single & dual slot, wraparound, lazy init preservation)
  - Strict (drive, mount_gen) FS services & anti-QSD/anti-cross-card drive prefix isolation
  - Single-entry multi-subscriber & nested hook dispatch in Unicorn AArch64
  - --profile release|debug slot filtering, mutual loader_id rejection, debug_only gate, and [DBG] version badge
"""
from __future__ import annotations

import json
import platform
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from firmware.z52_c120.symbols import CAVE_CODE_START, FW_FUNCS, FW_HOOKS, LOADER_RAM_VA, STATE_RAM_VA
from tests.helpers import compile_and_run_host_c, get_cached_loader_dir, prepare_target_gen_dir
from z52patch.builder import RUNTIME_INCLUDE_DIRS, Feature, PatchBuilder
from z52patch.image import Image, branch
from z52patch.linker import compile_and_link
from z52patch.manifest import verify_loader_manifest
from z52patch.slots import (
    LOADER_ABI_VERSION,
    LOADER_CORE_SERVICE_HOOKS,
    assert_resident_symbols_clean,
    generate_loader_slots_header,
    generate_loader_tramps_source,
    parse_loader_slots,
    slots_for_profile,
)
from z52patch.wl_patch import WL_LOAD_VA

try:
    import unicorn
    import unicorn.arm64_const as uc_arm64

    _HAS_UNICORN = True
except ImportError:
    _HAS_UNICORN = False

ROOT = Path(__file__).resolve().parents[1]
FW_DIR = ROOT / "firmware" / "z52_c120"
STOCK_MAIN_BI = ROOT / "local" / "unpacked_z52" / "eg2270_0120i0.bi"


class TestSdMountStateAndProfileIsolation(unittest.TestCase):
    @unittest.skipUnless(STOCK_MAIN_BI.is_file(), "stock MAIN required")
    def test_sd_mount_state_6_sites_match_stock_rom(self) -> None:
        img = Image(STOCK_MAIN_BI.read_bytes()[:-2])
        target = FW_FUNCS["fw_sd_mount_set_state"]
        self.assertEqual(target, 0x4088C364)
        self.assertEqual(struct.unpack("<II", img.read(target, 8)), (0xB9003C01, 0xD65F03C0))
        sd_keys = [k for k, _ in LOADER_CORE_SERVICE_HOOKS if k.startswith("sd_mount_state_")]
        self.assertEqual(len(sd_keys), 6)
        for key in sd_keys:
            call_va, orig_callee = FW_HOOKS[key]
            self.assertEqual(orig_callee, target)
            self.assertEqual(img.read(call_va, 4), branch(call_va, target, link=True))

    def test_profile_slot_filtering_and_debug_only_feature_rejection(self) -> None:
        synthetic_defs = [
            {
                "id": 0,
                "name": "jpeg_kick_0",
                "mode": "single",
                "tramp_kind": "call",
                "orig_sym": "fw_jpeg_kick",
                "hooks": ("jpeg_kick_0",),
            },
            {
                "id": 96,
                "name": "debug_probe_96",
                "mode": "single",
                "tramp_kind": "call",
                "orig_sym": "fw_settings_save",
                "hooks": ("settings_save",),
                "profiles": ("debug",),
            },
        ]
        rel_slots = parse_loader_slots(synthetic_defs, profile="release")
        dbg_slots = parse_loader_slots(synthetic_defs, profile="debug")
        self.assertEqual([s.id for s in rel_slots], [0])
        self.assertEqual([s.id for s in dbg_slots], [0, 96])
        self.assertEqual(len(slots_for_profile("release")), 80)
        self.assertGreater(len(slots_for_profile("debug")), len(slots_for_profile("release")))
        self.assertEqual([s.id for s in slots_for_profile("debug") if "release" not in s.profiles], [64, 65, 66, 67, 68, 69])

        # Release static builder rejects debug_only feature
        class _DummyDebugFeature(Feature):
            name = "dummy_dbg"
            debug_only = True

        if STOCK_MAIN_BI.is_file():
            builder = PatchBuilder()
            with tempfile.TemporaryDirectory() as td:
                with self.assertRaisesRegex(ValueError, "Release build rejects debug_only"):
                    builder.build_features([_DummyDebugFeature()], Path(td), "bad", dry_run=True, profile="release")

        # Resident symbol audit rejects leaked policy symbols
        assert_resident_symbols_clean({"z52_loader_tick": 0x408D4000, "z52_fs_mount_gen": 0x408D4040})
        with self.assertRaisesRegex(ValueError, "leaked forbidden"):
            assert_resident_symbols_clean({"z52_og_settings_before": 0x408D4000})
        with self.assertRaisesRegex(ValueError, "leaked forbidden"):
            assert_resident_symbols_clean({"z52_fs_replace_file": 0x408D4000})

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_host_mount_gen_state_machine_strict_fs_and_fwver_dbg_badge(self) -> None:
        """Link real z52_fs.c and z52_fwver.c on host with mapped RAM + mount_gen state machine to verify:
          1. sd_mount_state odd/even transitions for A & B (incl. 0xFFFFFFFF wraparound)
          2. Strict drive prefix isolation (A:/B:/Q:) with zero QSD usurpation or cross-card fallback
          3. z52_fs_read_file_gen / z52_fs_write_file_gen stale-mount, recording-active, and FW_FS_O_REPLACE truncation
          4. z52_fs_mkdir / z52_fs_mkdir_p drive-conflict and unmounted rejection
          5. z52_fwver_entry renders [DBG] for debug profile and omits [DBG] for release profile
        """
        cc = shutil.which("clang")
        assert cc is not None
        with tempfile.TemporaryDirectory() as td:
            td_p = prepare_target_gen_dir(Path(td))
            mock_dir = td_p / "mock"
            mock_dir.mkdir()
            generate_loader_slots_header(mock_dir / "z52_loader_slots_gen.h")
            (mock_dir / "fw_api.h").write_text(
                r"""
#ifndef FW_API_H
#define FW_API_H
#include <stdint.h>
#include <stddef.h>
extern uint8_t g_state_ram[0x10000];
extern uint8_t g_qsd_mb[0x1000];
extern uint8_t g_qsd_vfs[0x1000];
extern uint8_t g_sd_init_done[2];
extern uint8_t g_sd_mounted[2];
extern uint32_t g_rec_state;
#define Z52_STATE_RAM_VA         ((uint64_t)(uintptr_t)&g_state_ram[0])
#define Z52_STATE_RAM_SIZE       0x10000u
#define Z52_RAM_LOADER_STACK_VA  ((uint64_t)(uintptr_t)&g_state_ram[0xB000])
#define Z52_RAM_LOADER_STACK_SIZE 0x2000u
#define Z52_RAM_LOADER_VA        ((uint64_t)(uintptr_t)&g_state_ram[0xF000])
#define Z52_QEMU_STAGING_VA      ((uint64_t)(uintptr_t)&g_qsd_mb[0])
#define Z52_QEMU_VFS_VA          ((uint64_t)(uintptr_t)&g_qsd_vfs[0])
#define FW_SD_SLOT_INIT_DONE_VA  ((uint64_t)(uintptr_t)&g_sd_init_done[0])
#define FW_MOVIE_REC_STATE_VA    ((uint64_t)(uintptr_t)&g_rec_state)
#define FW_DRAM_BASE             0x0ULL
#define FW_DRAM_LIMIT            0xFFFFFFFFFFFFULL
#define FW_IMG_DRAM_BASE         0x0ULL
#define FW_IMG_DRAM_LIMIT        0xFFFFFFFFFFFFULL
#define FW_SD_STATUS_OK          0x04320080u
#define FW_FS_O_RDONLY           0x000u
#define FW_FS_O_CREAT_WRONLY     0x101u
#define FW_FS_O_REPLACE          0x301u
#define FW_FS_ATTR_NONE          0x00u
#define FW_FS_ATTR_ARCHIVE       0x20u
#define FW_FS_STAT_BUF_SIZE      0x240u
#define FW_FS_STAT_SIZE_LO_OFF   0x218u
#define FW_FS_STAT_SIZE_HI_OFF   0x21Cu
#define FW_FWVER_PROP_UPDATE     0u
#define FW_FWVER_BADGE_WID       1u
#define FW_FWVER_TEXT_WID        2u
#define FW_FWVER_STYLE_BADGE     0u
#define FW_FWVER_STYLE_TEXT      0u
#define FW_FWVER_COLOR_BLACK     0u
#define FW_FWVER_COLOR_WHITE     1u
void fw_dcache_clean(const void *b, uint32_t l);
void fw_dcache_inv(void *b, uint32_t l);
void fw_save_settings(void);
uint32_t fw_sd_slot_is_mounted(uint32_t slot, uint32_t flag, uint8_t *out);
void fw_sd_mount_set_state(void *mount_obj, uint32_t new_state);
int32_t fw_fs_file_exists(const char *path);
int32_t fw_fs_stat(const char *path, void *buf);
int32_t fw_fs_open(const char *path, uint32_t flags, uint32_t attr);
int32_t fw_fs_read(int32_t fd, void *buf, uint32_t len, uint32_t *out);
int32_t fw_fs_write(int32_t fd, const void *buf, uint32_t len, uint32_t *out);
int32_t fw_fs_close(int32_t fd);
int32_t fw_fs_mkdir(const char *p);
int32_t fw_fs_dir_exists(const char *p);
int32_t fw_fs_unlink(const char *p);
int32_t fw_fs_enum_dir(const char *d, uint8_t a, int32_t (*cb)(const void *));
uint64_t fw_fwver_entry(void *w);
uint32_t fw_fwver_is_update(uint32_t p);
void *fw_widget_find(uint32_t wid, void *wl);
void fw_text_store(const char *txt, uint32_t slot, uint32_t style);
void fw_text_bind(void *w, uint32_t s);
void fw_widget_set_fg(void *w, uint32_t i, uint32_t c);
void fw_widget_set_bg(void *w, uint32_t i, uint32_t c);
void fw_widget_show(void *w, uint32_t s);
#endif
""",
                encoding="utf-8",
            )
            # Minimal host harness linking real z52_fs.c & z52_fwver.c + strong z52_loader_get_mount_gen
            harness_c = td_p / "host_test.c"
            harness_c.write_text(
                r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "fw_api.h"

uint8_t g_state_ram[0x10000];
uint8_t g_qsd_mb[0x1000];
uint8_t g_qsd_vfs[0x1000];
uint8_t g_sd_init_done[2];
uint8_t g_sd_mounted[2];
uint32_t g_rec_state;

/* Mock native FW symbols */
static uint32_t g_mount_obj_state[2];
static int g_a_has_cfg = 0, g_b_has_cfg = 0;
static char g_last_write_path[128];
static char g_last_fwver_text[64];
static uint32_t g_mid_read_bump_slot = 99u;

void fw_dcache_clean(const void *b, uint32_t l) { (void)b; (void)l; }
void fw_dcache_inv(void *b, uint32_t l) { (void)b; (void)l; }
uint32_t fw_sd_slot_is_mounted(uint32_t slot, uint32_t flag, uint8_t *out) {
    (void)flag;
    if (slot < 2u) { *out = g_sd_mounted[slot]; return FW_SD_STATUS_OK; }
    return 1u;
}
void fw_sd_mount_set_state(void *mount_obj, uint32_t new_state) {
    uint32_t slot = *(uint32_t *)mount_obj;
    if (slot < 2u) g_mount_obj_state[slot] = new_state;
}
int32_t fw_fs_file_exists(const char *path) {
    if (strcmp(path, "A:\\Z52\\CFG0.BIN") == 0) return g_a_has_cfg ? 0 : -1;
    if (strcmp(path, "B:\\Z52\\CFG0.BIN") == 0) return g_b_has_cfg ? 0 : -1;
    return -1;
}
int32_t fw_fs_stat(const char *path, void *buf) {
    uint8_t *b = (uint8_t *)buf;
    memset(b, 0, FW_FS_STAT_BUF_SIZE);
    if (fw_fs_file_exists(path) < 0) return -1;
    b[FW_FS_STAT_SIZE_LO_OFF] = 4u;
    return 0;
}
static uint32_t g_last_open_flags;
static uint32_t g_b_file_len = 4u;
static uint8_t  g_b_file_buf[32] = "BBBB";

int32_t fw_fs_open(const char *path, uint32_t flags, uint32_t attr) {
    (void)attr;
    g_last_open_flags = flags;
    if (flags == FW_FS_O_RDONLY) {
        if (strcmp(path, "A:\\Z52\\CFG0.BIN") == 0 && g_a_has_cfg) return 10;
        if (strcmp(path, "B:\\Z52\\CFG0.BIN") == 0 && g_b_has_cfg) return 11;
        return -1;
    }
    assert(flags == FW_FS_O_REPLACE);
    if (strcmp(path, "B:\\Z52\\CFG0.BIN") == 0) {
        g_b_file_len = 0u; /* O_TRUNC clears prior contents */
    }
    strncpy(g_last_write_path, path, sizeof(g_last_write_path) - 1u);
    return 20;
}
int32_t fw_fs_read(int32_t fd, void *buf, uint32_t len, uint32_t *out) {
    uint32_t avail = (fd == 10) ? 4u : g_b_file_len;
    if (len < avail) return -1;
    memcpy(buf, (fd == 10) ? (const void *)"AAAA" : (const void *)g_b_file_buf, avail);
    *out = avail;
    if (g_mid_read_bump_slot < 2u) {
        extern void z52_loader_sd_mount_trampoline(void *, uint32_t);
        uint32_t obj = g_mid_read_bump_slot;
        g_mid_read_bump_slot = 99u;
        z52_loader_sd_mount_trampoline(&obj, 0u);
    }
    return 0;
}
int32_t fw_fs_write(int32_t fd, const void *buf, uint32_t len, uint32_t *out) {
    (void)fd;
    if (len <= sizeof(g_b_file_buf)) {
        memcpy(g_b_file_buf, buf, len);
        g_b_file_len = len;
    }
    *out = len;
    return 0;
}
int32_t fw_fs_close(int32_t fd) { (void)fd; return 0; }
int32_t fw_fs_mkdir(const char *p) { (void)p; return 0; }
int32_t fw_fs_dir_exists(const char *p) { (void)p; return 0; }
int32_t fw_fs_unlink(const char *p) { (void)p; return 0; }
int32_t fw_fs_enum_dir(const char *d, uint8_t a, int32_t (*cb)(const void *)) { (void)d;(void)a;(void)cb; return 0; }
uint64_t fw_fwver_entry(void *w) { (void)w; return 0; }
uint32_t fw_fwver_is_update(uint32_t p) { (void)p; return 0; }
void *fw_widget_find(uint32_t wid, void *wl) { (void)wl; return (void *)(uintptr_t)(wid + 0x100u); }
void fw_text_store(const char *txt, uint32_t slot, uint32_t style) {
    (void)style;
    if (slot == 269u) {
        strncpy(g_last_fwver_text, txt, sizeof(g_last_fwver_text) - 1u);
        g_last_fwver_text[sizeof(g_last_fwver_text) - 1u] = '\0';
    }
}
void fw_text_bind(void *w, uint32_t s) { (void)w; (void)s; }
void fw_widget_set_fg(void *w, uint32_t i, uint32_t c) { (void)w; (void)i; (void)c; }
void fw_widget_set_bg(void *w, uint32_t i, uint32_t c) { (void)w; (void)i; (void)c; }
void fw_widget_show(void *w, uint32_t s) { (void)w; (void)s; }

/* Include real headers (with host RAM addresses) */
#include "z52_fs.h"
#include "z52_loader_api.h"
#include "z52_loader.h"
#include "z52_fwver.h"

/* Replicate exact sd_mount_state & strong getter from z52_loader.c on host x86_64/AArch64 */
void z52_loader_sd_mount_trampoline(void *mount_obj, uint32_t new_state) {
    z52_loader_ram_t *ram = (z52_loader_ram_t *)(uintptr_t)Z52_RAM_LOADER_VA;
    uint32_t slot = mount_obj ? *(const volatile uint32_t *)mount_obj : 2u;
    if (slot < 2u && new_state != 4u) {
        uint32_t g = __atomic_load_n(&ram->mount_gen[slot], __ATOMIC_RELAXED);
        if ((g & 1u) != 0u) {
            uint32_t next_even = (g + 1u == 0u) ? 2u : (g + 1u);
            __atomic_store_n(&ram->mount_gen[slot], next_even, __ATOMIC_RELEASE);
            ram->mounted_mask &= ~(1u << slot);
        }
    }
    fw_sd_mount_set_state(mount_obj, new_state);
    if (slot < 2u && new_state == 4u) {
        uint32_t g = __atomic_load_n(&ram->mount_gen[slot], __ATOMIC_RELAXED);
        if ((g & 1u) == 0u) {
            __atomic_store_n(&ram->mount_gen[slot], g + 1u, __ATOMIC_RELEASE);
            ram->mounted_mask |= (1u << slot);
        }
    }
}
uint32_t z52_loader_get_mount_gen(uint32_t slot) {
    if (slot >= 2u) return 0u;
    return __atomic_load_n(&((z52_loader_ram_t *)(uintptr_t)Z52_RAM_LOADER_VA)->mount_gen[slot], __ATOMIC_ACQUIRE);
}

int main(void) {
    memset(g_state_ram, 0, sizeof(g_state_ram));
    z52_loader_ram_t *ram = (z52_loader_ram_t *)(uintptr_t)Z52_RAM_LOADER_VA;

    /* 1. Single & dual card mount_gen odd/even transitions */
    uint32_t objA = 0u, objB = 1u, objBad = 2u;
    assert(z52_fs_mount_gen('A') == 0u && z52_fs_mount_gen('B') == 0u);
    z52_loader_sd_mount_trampoline(&objBad, 4u); /* ignored */
    assert(ram->mounted_mask == 0u);

    z52_loader_sd_mount_trampoline(&objA, 2u); /* mounting -> still 0 */
    assert(z52_fs_mount_gen('A') == 0u && g_mount_obj_state[0] == 2u);
    z52_loader_sd_mount_trampoline(&objA, 4u); /* online -> 1 */
    assert(z52_fs_mount_gen('A') == 1u && ram->mounted_mask == 1u);
    z52_loader_sd_mount_trampoline(&objA, 4u); /* idempotent while online */
    assert(z52_fs_mount_gen('A') == 1u);

    z52_loader_sd_mount_trampoline(&objB, 4u); /* dual-card async mount B -> 1 */
    assert(z52_fs_mount_gen('B') == 1u && ram->mounted_mask == 3u);

    z52_loader_sd_mount_trampoline(&objA, 0u); /* unmount A -> 2 (even), B unchanged */
    assert(z52_fs_mount_gen('A') == 2u && z52_fs_mount_gen('B') == 1u && ram->mounted_mask == 2u);
    z52_loader_sd_mount_trampoline(&objA, 4u); /* same-slot hot-swap A -> 3 (strictly new odd!) */
    assert(z52_fs_mount_gen('A') == 3u && ram->mounted_mask == 3u);

    /* Wraparound safety: 0xFFFFFFFF -> unmount -> 2 -> remount -> 3 */
    ram->mount_gen[0] = 0xFFFFFFFFu;
    z52_loader_sd_mount_trampoline(&objA, 0u);
    assert(z52_fs_mount_gen('A') == 2u);
    z52_loader_sd_mount_trampoline(&objA, 4u);
    assert(z52_fs_mount_gen('A') == 3u);

    /* 2. Anti-QSD usurpation & anti-cross-card explicit drive prefix */
    g_sd_init_done[0] = 1u; g_sd_mounted[0] = 1u; g_a_has_cfg = 0;
    g_sd_init_done[1] = 1u; g_sd_mounted[1] = 1u; g_b_has_cfg = 1;
    /* Populate QSD1 with a matching file to verify explicit A:/B: never get usurped by QSD1 */
    volatile z52_qemu_sd_mailbox_t *mb = z52_qemu_sd_mailbox();
    mb->magic = Z52_QEMU_SD_MAGIC;
    mb->flags = Z52_QEMU_SD_FLAG_READY;
    mb->payload_size = 4u;
    mb->payload_va = 0ULL;
    strcpy((char *)mb->rel_path, "Z52\\CFG0.BIN");
    memcpy((void *)(g_qsd_mb + 64), "QQQQ", 4u);

    assert(z52_fs_exists("Q:\\Z52\\CFG0.BIN") == 1);
    assert(z52_fs_exists("A:\\Z52\\CFG0.BIN") == 0); /* NOT usurped by QSD1 or B! */
    assert(z52_fs_exists("B:\\Z52\\CFG0.BIN") == 1);
    uint32_t sz = 0u, got = 0u;
    char buf[8] = {0}, out_drv = 0;
    assert(z52_fs_stat_size("A:\\Z52\\CFG0.BIN", &sz) != Z52_FS_OK);
    assert(z52_fs_stat_size("B:\\Z52\\CFG0.BIN", &sz) == Z52_FS_OK && sz == 4u);
    assert(z52_fs_read_file("B:\\Z52\\CFG0.BIN", buf, sizeof(buf), &got, &out_drv) == Z52_FS_OK);
    assert(got == 4u && out_drv == 'B' && memcmp(buf, "BBBB", 4u) == 0);
    assert(z52_fs_read_file("A:\\Z52\\CFG0.BIN", buf, sizeof(buf), &got, &out_drv) != Z52_FS_OK);

    /* 3. Strict (drive, expected_gen) read & write checks */
    uint32_t genB = z52_fs_mount_gen('B');
    assert(genB == 1u);
    assert(z52_fs_read_file_gen('B', genB + 2u, "Z52\\CFG0.BIN", buf, sizeof(buf), &got) == Z52_FS_ERR_STALE_MOUNT);
    assert(z52_fs_read_file_gen('B', 2u, "Z52\\CFG0.BIN", buf, sizeof(buf), &got) == Z52_FS_ERR_STALE_MOUNT);
    assert(z52_fs_read_file_gen('B', genB, "Z52\\CFG0.BIN", buf, sizeof(buf), &got) == Z52_FS_OK);
    assert(memcmp(buf, "BBBB", 4u) == 0);

    /* Mid-read card yank detected via post-read mount_gen recheck */
    g_mid_read_bump_slot = 1u;
    assert(z52_fs_read_file_gen('B', genB, "Z52\\CFG0.BIN", buf, sizeof(buf), &got) == Z52_FS_ERR_STALE_MOUNT);
    assert(got == 0u);
    assert(z52_fs_mount_gen('B') == 2u);

    /* Remount B (gen=3), test recording-active write block & strict write */
    z52_loader_sd_mount_trampoline(&objB, 4u);
    genB = z52_fs_mount_gen('B');
    assert(genB == 3u);
    g_rec_state = 2u;
    assert(z52_fs_write_file_gen('B', genB, "Z52\\CFG0.BIN", "TEST", 4u) == Z52_FS_ERR_STALE_MOUNT);
    g_rec_state = 0u;
    assert(z52_fs_write_file_gen('B', genB, "Z52\\CFG0.BIN", "LONGER_CFG", 10u) == Z52_FS_OK);
    assert(g_last_open_flags == FW_FS_O_REPLACE && g_b_file_len == 10u);
    assert(z52_fs_write_file_gen('B', genB, "Z52\\CFG0.BIN", "HI", 2u) == Z52_FS_OK);
    assert(g_b_file_len == 2u && memcmp(g_b_file_buf, "HI", 2u) == 0);
    assert(strcmp(g_last_write_path, "B:\\Z52\\CFG0.BIN") == 0);
    assert(z52_fs_write_file_gen('B', genB, "A:\\Z52\\CFG0.BIN", "TEST", 4u) == Z52_FS_ERR_ARG);

    /* mkdir / mkdir_p conflict & unmounted guard + slot_init_done / dir_exists_on_drive */
    assert(z52_fs_slot_init_done(0u) == 1 && z52_fs_slot_init_done(1u) == 1 && z52_fs_slot_init_done(2u) == 0);
    assert(z52_fs_dir_exists_on_drive('Q', "Z52") == 1);
    assert(z52_fs_dir_exists_on_drive('A', "Z52") == 1);
    assert(z52_fs_dir_exists_on_drive('A', "B:\\Z52") == 0);
    assert(z52_fs_mkdir("A:\\Z52", 'Q') == Z52_FS_ERR_ARG);
    g_sd_mounted[0] = 0u;
    assert(z52_fs_dir_exists_on_drive('A', "Z52") == 0);
    assert(z52_fs_mkdir("Z52", 'A') == Z52_FS_ERR_NOT_MOUNTED);
    assert(z52_fs_mkdir_p("A:\\Z52\\LIB", 'A') == Z52_FS_ERR_NOT_MOUNTED);
    g_sd_init_done[0] = 0u;
    assert(z52_fs_slot_init_done(0u) == 0);
    g_sd_init_done[0] = 1u;
    g_sd_mounted[0] = 1u;

    /* 4. Version page 0x2ED [DBG] badge check */
    uint8_t fake_win[64] = {0};
    ram->st.magic = Z52_LOADER_MAGIC;
    ram->st.abi_version = 3u;
    ram->st.loaded = 1u;
    ram->st.tick_count = 8u;
    ram->st.hook_count = 81u;
    ram->st.profile = Z52_LOADER_PROFILE_RELEASE;
    z52_fwver_entry(fake_win);
    assert(strcmp(g_last_fwver_text, "Loader v3 + Patch OK (8T/81H)") == 0);

    ram->st.profile = Z52_LOADER_PROFILE_DEBUG;
    z52_fwver_entry(fake_win);
    assert(strcmp(g_last_fwver_text, "Loader v3 [DBG] OK (8T/81H)") == 0);

    printf("V3_HOST_SERVICES_OK\n");
    return 0;
}
""",
                encoding="utf-8",
            )
            run = compile_and_run_host_c(
                self,
                [
                    ROOT / "runtime" / "services" / "z52_fs.c",
                    ROOT / "runtime" / "core" / "z52_fwver.c",
                    harness_c,
                ],
                include_dirs=[mock_dir],
                extra_flags=("-Wall", "-Wextra", "-Werror", "-include", str(mock_dir / "fw_api.h")),
                work_dir=td_p,
                include_fw=False,
                compiler=cc,
                exe_name="host_test",
            )
            self.assertIn("V3_HOST_SERVICES_OK", run.stdout)

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_host_loader_fast_boot_ready_edge_crc_and_log_policy(self) -> None:
        """Link real runtime/core/z52_loader.c + runtime/services/z52_fs.c natively on host to verify:
          1. Tick 1 lazy init preserves mount_gen and emits zero SD I/O
          2. Physical slot with mount_gen=1 but init_done=0 blocks probes (P-LDR-04)
          3. Card without Z52 directory is pruned in 1 dir_exists RPC (0 file_exists)
          4. Late B-slot mount preempts 14-tick retry backoff on the very next tick (<10 ticks total)
          5. 256 KiB chunked read, 8-bit CRC32, 64-bit word shift + 4B tail, and real entry_fn execution
          6. Success path writes zero Z52\\WL.LOG; failure path (BAD_CRC) still writes Z52\\WL.LOG once
          7. Plain stock card converges to done=1, then hot-swap (gen=3) loads on a single tick
        """
        import binascii

        cc = shutil.which("clang")
        assert cc is not None
        # 12-byte x86_64/arm64-length-4-mod-8 payload: returns 0 (xor eax,eax; ret; nops)
        x86_code = bytes([0x90, 0x90, 0x90, 0x90, 0x31, 0xC0, 0xC3, 0x90, 0x90, 0x90, 0x90, 0x90])
        crc_ok = binascii.crc32(x86_code) & 0xFFFFFFFF
        with tempfile.TemporaryDirectory() as td:
            td_p = prepare_target_gen_dir(Path(td))
            mock_dir = td_p / "mock_ldr"
            mock_dir.mkdir()
            generate_loader_slots_header(mock_dir / "z52_loader_slots_gen.h")
            (mock_dir / "z52_memory_map_gen.h").write_text(
                r"""
#ifndef Z52_MEMORY_MAP_GEN_H
#define Z52_MEMORY_MAP_GEN_H
#include <stdint.h>
extern uint8_t g_state_ram[0x10000];
extern uint8_t g_qsd_mb[0x1000];
extern uint8_t g_qsd_vfs[0x1000];
extern uint8_t g_sd_init_done[2];
#define Z52_STATE_RAM_VA         ((uint64_t)(uintptr_t)&g_state_ram[0])
#define Z52_STATE_RAM_SIZE       0x10000u
#define Z52_RAM_LOADER_STACK_VA  ((uint64_t)(uintptr_t)&g_state_ram[0xB000])
#define Z52_RAM_LOADER_STACK_SIZE 0x2000u
#define Z52_RAM_LOADER_VA        ((uint64_t)(uintptr_t)&g_state_ram[0xF000])
#define Z52_QEMU_STAGING_VA      ((uint64_t)(uintptr_t)&g_qsd_mb[0])
#define Z52_QEMU_VFS_VA          ((uint64_t)(uintptr_t)&g_qsd_vfs[0])
#define Z52_LUT_POOL_VA          ((uint64_t)(uintptr_t)&g_state_ram[0])
#define Z52_LUT_POOL_SIZE        0x1000u
#define Z52_WL_LOAD_VA           0x40900000u
#define Z52_WL_CODE_MAX          0x00100000u
#define Z52_WL_DATA_VA           0x0A16580000ULL
#define Z52_WL_VA_TO_RW_OFFSET   0ULL
#define FW_SD_SLOT_INIT_DONE_VA  ((uint64_t)(uintptr_t)&g_sd_init_done[0])
#define FW_PERSIST_WORD_VA       ((uint64_t)(uintptr_t)&g_state_ram[0x100])
#define FW_PERSIST_WORD2_VA      ((uint64_t)(uintptr_t)&g_state_ram[0x104])
#define FW_DRAM_BASE             0x0ULL
#define FW_DRAM_LIMIT            0xFFFFFFFFFFFFULL
#define FW_IMG_DRAM_BASE         0x0ULL
#define FW_IMG_DRAM_LIMIT        0xFFFFFFFFFFFFULL
#define FW_SD_STATUS_OK          0x04320080u
#define FW_FS_O_RDONLY           0x000u
#define FW_FS_O_CREAT_WRONLY     0x101u
#define FW_FS_O_REPLACE          0x301u
#define FW_FS_ATTR_NONE          0x00u
#define FW_FS_ATTR_ARCHIVE       0x20u
#define FW_FS_STAT_BUF_SIZE      0x240u
#define FW_FS_STAT_SIZE_LO_OFF   0x218u
#define FW_FS_STAT_SIZE_HI_OFF   0x21Cu
#endif
""",
                encoding="utf-8",
            )
            (mock_dir / "fw_api.h").write_text(
                r"""
#ifndef Z52_FW_API_H
#define Z52_FW_API_H
#include "z52_memory_map_gen.h"
void fw_dcache_clean(const void *b, uint32_t l);
void fw_dcache_inv(void *b, uint32_t l);
void fw_save_settings(void);
uint32_t fw_sd_slot_is_mounted(uint32_t slot, uint32_t flag, uint8_t *out);
void fw_sd_mount_set_state(void *mount_obj, uint32_t new_state);
int32_t fw_fs_file_exists(const char *path);
int32_t fw_fs_stat(const char *path, void *buf);
int32_t fw_fs_open(const char *path, uint32_t flags, uint32_t attr);
int32_t fw_fs_read(int32_t fd, void *buf, uint32_t len, uint32_t *out);
int32_t fw_fs_write(int32_t fd, const void *buf, uint32_t len, uint32_t *out);
int32_t fw_fs_close(int32_t fd);
int32_t fw_fs_mkdir(const char *p);
int32_t fw_fs_dir_exists(const char *p);
int32_t fw_fs_unlink(const char *p);
int32_t fw_fs_enum_dir(const char *d, uint8_t a, int32_t (*cb)(const void *));
typedef struct fw_rtos_task_attr {
    uint32_t attr; uint32_t pad0; uint64_t exinf; uint64_t entry;
    uint32_t prio; uint32_t pad1; uint64_t stack_bytes; uint64_t stack;
    uint32_t processor; int32_t affinity;
} fw_rtos_task_attr_t;
int32_t fw_cre_tsk(const void *pk_ctsk);
int32_t fw_sta_tsk(int32_t tskid, uint64_t stacd);
int32_t fw_tslp_tsk(int32_t tmout_ms);
int32_t fw_wup_tsk(int32_t tskid);
int32_t fw_dly_tsk(uint32_t dlytim_ms);
#endif
""",
                encoding="utf-8",
            )
            harness_c = td_p / "host_loader_fast.c"
            harness_c.write_text(
                f"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include "fw_api.h"
#include "z52_fs.h"
#include "z52_gate.h"
#include "z52_loader.h"
#include "z52_osd.h"
#include "z52_persist.h"

uint8_t g_state_ram[0x10000];
uint8_t g_qsd_mb[0x1000];
uint8_t g_qsd_vfs[0x1000];
uint8_t g_sd_init_done[2];
static uint8_t g_sd_mounted[2];
static int g_dir_z52[2];
static int g_has_patch[2];
static int g_has_skip[2];
static uint32_t g_dir_calls[2];
static uint32_t g_exists_calls[2];
static uint32_t g_wl_log_writes;
static uint32_t g_max_read_req;
static uint8_t g_patch_file[0x50000];
static uint32_t g_patch_file_len;
static uint32_t g_read_off;

void fw_dcache_clean(const void *b, uint32_t l) {{ (void)b; (void)l; }}
void fw_dcache_inv(void *b, uint32_t l) {{ (void)b; (void)l; }}
void fw_save_settings(void) {{}}
uint32_t fw_sd_slot_is_mounted(uint32_t slot, uint32_t flag, uint8_t *out) {{
    (void)flag;
    if (slot < 2u) {{ *out = g_sd_mounted[slot]; return FW_SD_STATUS_OK; }}
    return 1u;
}}
void fw_sd_mount_set_state(void *mount_obj, uint32_t new_state) {{
    (void)mount_obj; (void)new_state;
}}
int32_t fw_fs_dir_exists(const char *path) {{
    if (strcmp(path, "A:\\\\Z52") == 0) {{ g_dir_calls[0]++; return g_dir_z52[0] ? 0 : -1; }}
    if (strcmp(path, "B:\\\\Z52") == 0) {{ g_dir_calls[1]++; return g_dir_z52[1] ? 0 : -1; }}
    return -1;
}}
int32_t fw_fs_file_exists(const char *path) {{
    int slot = (path[0] == 'B') ? 1 : 0;
    g_exists_calls[slot]++;
    if (strstr(path, "WL.SKIP")) return g_has_skip[slot] ? 0 : -1;
    if (strstr(path, "WL.PATCH")) return g_has_patch[slot] ? 0 : -1;
    return -1;
}}
int32_t fw_fs_stat(const char *path, void *buf) {{
    if (fw_fs_file_exists(path) < 0) return -1;
    uint8_t *b = (uint8_t *)buf;
    memset(b, 0, FW_FS_STAT_BUF_SIZE);
    b[FW_FS_STAT_SIZE_LO_OFF + 0] = (uint8_t)(g_patch_file_len & 0xFFu);
    b[FW_FS_STAT_SIZE_LO_OFF + 1] = (uint8_t)((g_patch_file_len >> 8) & 0xFFu);
    b[FW_FS_STAT_SIZE_LO_OFF + 2] = (uint8_t)((g_patch_file_len >> 16) & 0xFFu);
    b[FW_FS_STAT_SIZE_LO_OFF + 3] = (uint8_t)((g_patch_file_len >> 24) & 0xFFu);
    return 0;
}}
int32_t fw_fs_open(const char *path, uint32_t flags, uint32_t attr) {{
    (void)attr;
    if (flags == FW_FS_O_RDONLY) {{ g_read_off = 0u; return 10; }}
    if (strstr(path, "WL.LOG")) {{ g_wl_log_writes++; return 20; }}
    return -1;
}}
int32_t fw_fs_read(int32_t fd, void *buf, uint32_t len, uint32_t *out) {{
    (void)fd;
    if (len > g_max_read_req) g_max_read_req = len;
    uint32_t rem = (g_read_off < g_patch_file_len) ? (g_patch_file_len - g_read_off) : 0u;
    uint32_t take = (len < rem) ? len : rem;
    memcpy(buf, g_patch_file + g_read_off, take);
    g_read_off += take;
    *out = take;
    return 0;
}}
int32_t fw_fs_write(int32_t fd, const void *buf, uint32_t len, uint32_t *out) {{
    (void)fd; (void)buf; *out = len; return 0;
}}
int32_t fw_fs_close(int32_t fd) {{ (void)fd; return 0; }}
int32_t fw_fs_mkdir(const char *p) {{ (void)p; return 0; }}
int32_t fw_fs_unlink(const char *p) {{ (void)p; return 0; }}
int32_t fw_fs_enum_dir(const char *d, uint8_t a, int32_t (*cb)(const void *)) {{ (void)d;(void)a;(void)cb; return 0; }}
int32_t fw_cre_tsk(const void *p) {{ (void)p; return -1; }}
int32_t fw_sta_tsk(int32_t id, uint64_t a) {{ (void)id; (void)a; return -1; }}
int32_t fw_tslp_tsk(int32_t ms) {{ (void)ms; return 0; }}
int32_t fw_wup_tsk(int32_t id) {{ (void)id; return 0; }}
int32_t fw_dly_tsk(uint32_t ms) {{ (void)ms; return 0; }}
uint32_t z52_persist_get_field(uint32_t s, uint32_t m, uint32_t d) {{ (void)s;(void)m; return d; }}
void z52_persist_set_field(uint32_t s, uint32_t m, uint32_t v) {{ (void)s;(void)m;(void)v; }}
int z52_osd_acquire(z52_osd_surface_t *o, uint32_t w, uint32_t h) {{ (void)o;(void)w;(void)h; return 0; }}
void z52_osd_fill_box(const z52_osd_surface_t *s, uint32_t x, uint32_t y, uint32_t w, uint32_t h, z52_yuva_t f, z52_yuva_t b) {{ (void)s;(void)x;(void)y;(void)w;(void)h;(void)f;(void)b; }}
void z52_osd_clear_rect(const z52_osd_surface_t *s, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {{ (void)s;(void)x;(void)y;(void)w;(void)h; }}
void z52_osd_draw_text_2x(const z52_osd_surface_t *s, uint32_t x, uint32_t y, const char *t, z52_yuva_t c) {{ (void)s;(void)x;(void)y;(void)t;(void)c; }}

static void build_patch(uint32_t crc_val, uint32_t extra_nops) {{
    static const uint8_t k_code[12] = {{ 0x90,0x90,0x90,0x90, 0x31,0xC0,0xC3,0x90, 0x90,0x90,0x90,0x90 }};
    z52_wl_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = Z52_WL_MAGIC;
    hdr.abi_version = Z52_LOADER_ABI_VERSION;
    hdr.loader_id = 0x12345678u;
    hdr.flags = Z52_WL_FLAG_AUTO_ARM;
    hdr.load_va = Z52_WL_LOAD_VA;
    hdr.entry_va = Z52_WL_LOAD_VA;
    hdr.data_va = Z52_WL_DATA_VA;
    hdr.code_size = 12u + extra_nops;
    hdr.crc32 = crc_val;
    hdr.feature_mask = 0xFu;
    memcpy(g_patch_file, &hdr, sizeof(hdr));
    memcpy(g_patch_file + sizeof(hdr), k_code, 12u);
    if (extra_nops > 0u) {{
        memset(g_patch_file + sizeof(hdr) + 12u, 0x90, extra_nops);
    }}
    g_patch_file_len = (uint32_t)sizeof(hdr) + hdr.code_size;
}}

static void reset_env(void) {{
    memset(g_state_ram, 0, sizeof(g_state_ram));
    memset(g_qsd_mb, 0, sizeof(g_qsd_mb));
    memset(g_qsd_vfs, 0, sizeof(g_qsd_vfs));
    g_sd_init_done[0] = g_sd_init_done[1] = 0u;
    g_sd_mounted[0] = g_sd_mounted[1] = 0u;
    g_dir_z52[0] = g_dir_z52[1] = 0;
    g_has_patch[0] = g_has_patch[1] = 0;
    g_has_skip[0] = g_has_skip[1] = 0;
    g_dir_calls[0] = g_dir_calls[1] = 0u;
    g_exists_calls[0] = g_exists_calls[1] = 0u;
    g_wl_log_writes = 0u;
    g_max_read_req = 0u;
}}

int main(void) {{
    void *code_mem = mmap((void *)(uintptr_t)Z52_WL_LOAD_VA, 0x100000u,
                          PROT_READ | PROT_WRITE | PROT_EXEC,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(code_mem == (void *)(uintptr_t)Z52_WL_LOAD_VA);

    z52_loader_ram_t *ram = (z52_loader_ram_t *)(uintptr_t)Z52_RAM_LOADER_VA;
    uint32_t objA = 0u, objB = 1u;

    /* 1. P-LDR-04 init_done gate + Z52 dir prune on A + immediate late B-slot preemption + zero WL.LOG on OK */
    reset_env();
    build_patch({crc_ok:#010x}u, 0u);
    g_sd_mounted[0] = 1u; g_sd_mounted[1] = 1u;
    g_dir_z52[0] = 0; g_dir_z52[1] = 1; g_has_patch[1] = 1;
    z52_loader_sd_mount_trampoline(&objA, 4u); /* mount_gen[0]=1, init_done[0]=0 */
    for (int i = 0; i < 5; i++) z52_loader_tick();
    assert(g_dir_calls[0] == 0u && g_exists_calls[0] == 0u && ram->st.loaded == 0u);
    assert(z52_loader_get_mount_gen(0u) == 1u);

    /* A completes init_done (no Z52 dir): pruned in 1 dir_exists, 0 file_exists; enters 14-tick backoff */
    g_sd_init_done[0] = 1u;
    z52_loader_tick(); /* tick 6 */
    assert(g_dir_calls[0] == 1u && g_exists_calls[0] == 0u);
    assert(ram->st.last_status == Z52_LOADER_ST_NO_FILE && ram->st.done == 0u);
    z52_loader_tick(); /* tick 7: stays in backoff */
    assert(g_dir_calls[0] == 1u);

    /* B completes mount + init_done -> preempts backoff on the VERY NEXT tick (tick 8)! */
    z52_loader_sd_mount_trampoline(&objB, 4u);
    g_sd_init_done[1] = 1u;
    z52_loader_tick(); /* tick 8 */
    assert(ram->st.loaded == 1u && ram->st.done == 1u && ram->st.last_status == Z52_LOADER_ST_OK);
    assert(ram->st.source == Z52_LOADER_SRC_SD_B && ram->st.probe_ticks == 8u);
    assert(g_wl_log_writes == 0u);
    assert(memcmp((void *)(uintptr_t)Z52_WL_LOAD_VA, g_patch_file + 64, 12u) == 0);

    /* 2. Failure path (BAD_CRC) writes WL.LOG once, loads on tick 2, and leaves loaded=0 */
    reset_env();
    build_patch({crc_ok ^ 0xFF:#010x}u, 0u);
    g_sd_mounted[0] = 1u; g_sd_init_done[0] = 1u; g_dir_z52[0] = 1; g_has_patch[0] = 1;
    z52_loader_sd_mount_trampoline(&objA, 4u);
    z52_loader_tick(); /* tick 1: lazy init only */
    assert(g_dir_calls[0] == 0u && ram->st.done == 0u);
    z52_loader_tick(); /* tick 2: immediate probe -> BAD_CRC + WL.LOG */
    assert(ram->st.loaded == 0u && ram->st.done == 1u && ram->st.last_status == Z52_LOADER_ST_BAD_CRC);
    assert(g_wl_log_writes == 1u);

    /* 3. Plain stock card converges to done=1, then hot-swap gen=3 loads on 1 tick + verifies 256 KiB read chunk */
    reset_env();
    /* Build >256 KiB file to verify Z52_FS_READ_CHUNK == 256 KiB */
    uint32_t extra = 0x40000u; /* 256 KiB extra NOPs -> total code = 256 KiB + 12 B (mod 8 == 4) */
    build_patch(0u, extra);
    /* Compute expected CRC via a quick reference loop matching IEEE 802.3 */
    uint32_t ref_crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < 12u + extra; i++) {{
        ref_crc ^= (uint32_t)g_patch_file[64u + i];
        for (int b = 0; b < 8; b++) ref_crc = (ref_crc >> 1) ^ (0xEDB88320u & -(ref_crc & 1u));
    }}
    ref_crc = ~ref_crc;
    build_patch(ref_crc, extra);

    g_sd_mounted[0] = 1u; g_sd_init_done[0] = 1u; g_dir_z52[0] = 0;
    z52_loader_sd_mount_trampoline(&objA, 4u); /* gen=1 */
    for (int i = 0; i < 150; i++) z52_loader_tick();
    assert(ram->st.loaded == 0u && ram->st.done == 1u && ram->st.last_status == Z52_LOADER_ST_NO_FILE);
    assert(g_dir_calls[0] == 10u && g_exists_calls[0] == 0u);

    /* Hot-swap A -> gen=2 -> gen=3 with valid >256 KiB patch */
    z52_loader_sd_mount_trampoline(&objA, 0u);
    g_dir_z52[0] = 1; g_has_patch[0] = 1;
    z52_loader_sd_mount_trampoline(&objA, 4u);
    z52_loader_tick(); /* single tick hot-swap load! */
    assert(ram->st.loaded == 1u && ram->st.done == 1u && ram->st.last_status == Z52_LOADER_ST_OK);
    assert(ram->st.source == Z52_LOADER_SRC_SD_A && g_wl_log_writes == 0u);
    assert(g_max_read_req == 0x40000u); /* 256 KiB DMA read chunk verified! */

    printf("V3_HOST_LOADER_FAST_OK\\n");
    return 0;
}}
""",
                encoding="utf-8",
            )
            run = compile_and_run_host_c(
                self,
                [
                    ROOT / "runtime" / "core" / "z52_loader.c",
                    ROOT / "runtime" / "services" / "z52_fs.c",
                    harness_c,
                ],
                include_dirs=[mock_dir],
                extra_flags=(
                    "-Wall", "-Wextra", "-Werror",
                    "-DZ52_LOADER_ID_VALUE=0x12345678u",
                ),
                work_dir=td_p,
                include_fw=True,
                compiler=cc,
                exe_name="host_loader_fast",
            )
            self.assertIn("V3_HOST_LOADER_FAST_OK", run.stdout)

    @unittest.skipUnless(
        shutil.which("clang") and platform.machine() in ("x86_64", "AMD64"),
        "clang on x86_64 host required for async worker pthread test",
    )
    def test_real_loader_host_async_worker_and_fallback(self) -> None:
        """Link real z52_loader.c + z52_fs.c with real pthreads (-DZ52_RTOS_HOST_HOOKS) to verify:
          1. z52_loader_tick() returns immediately while async worker blocks inside slow SD read
          2. wl_patch_init() and registered ticks execute on the worker thread (not caller thread)
          3. Idle suppression when z52_loader_tick() pauses, plus immediate wakeup on next tick
          4. No-card timeout converges without spawning any worker task
          5. Hot-swap (gen 1->2->3) wakes idle worker; WL.SKIP, BAD_CRC, INIT_FAIL rollback work
          6. Task spawn failure cleanly falls back to synchronous execution (worker_state==FAILED)
          7. Concurrent multi-thread z52_loader_tick() stress spawns exactly 1 worker with zero lost wakeups
        """
        cc = shutil.which("clang")
        assert cc is not None
        with tempfile.TemporaryDirectory() as td:
            td_p = prepare_target_gen_dir(Path(td))
            mock_dir = td_p / "mock_ldr_async"
            mock_dir.mkdir()
            generate_loader_slots_header(mock_dir / "z52_loader_slots_gen.h")
            (mock_dir / "z52_memory_map_gen.h").write_text(
                r"""
#ifndef Z52_MEMORY_MAP_GEN_H
#define Z52_MEMORY_MAP_GEN_H
#include <stdint.h>
extern uint8_t g_state_ram[0x10000];
extern uint8_t g_qsd_mb[0x1000];
extern uint8_t g_qsd_vfs[0x1000];
extern uint8_t g_sd_init_done[2];
#define Z52_STATE_RAM_VA          ((uint64_t)(uintptr_t)&g_state_ram[0])
#define Z52_STATE_RAM_SIZE        0x10000u
#define Z52_RAM_LOADER_STACK_VA   ((uint64_t)(uintptr_t)&g_state_ram[0xB000])
#define Z52_RAM_LOADER_STACK_SIZE 0x2000u
#define Z52_RAM_LOADER_VA         ((uint64_t)(uintptr_t)&g_state_ram[0xF000])
#define Z52_QEMU_STAGING_VA       ((uint64_t)(uintptr_t)&g_qsd_mb[0])
#define Z52_QEMU_VFS_VA           ((uint64_t)(uintptr_t)&g_qsd_vfs[0])
#define Z52_LUT_POOL_VA           ((uint64_t)(uintptr_t)&g_state_ram[0])
#define Z52_LUT_POOL_SIZE         0x1000u
#define Z52_WL_LOAD_VA            0x40900000u
#define Z52_WL_CODE_MAX           0x00100000u
#define Z52_WL_DATA_VA            0x0A16580000ULL
#define Z52_WL_VA_TO_RW_OFFSET    0ULL
#define FW_SD_SLOT_INIT_DONE_VA   ((uint64_t)(uintptr_t)&g_sd_init_done[0])
#define FW_PERSIST_WORD_VA        ((uint64_t)(uintptr_t)&g_state_ram[0x100])
#define FW_PERSIST_WORD2_VA       ((uint64_t)(uintptr_t)&g_state_ram[0x104])
#define FW_DRAM_BASE              0x0ULL
#define FW_DRAM_LIMIT             0xFFFFFFFFFFFFULL
#define FW_IMG_DRAM_BASE          0x0ULL
#define FW_IMG_DRAM_LIMIT         0xFFFFFFFFFFFFULL
#define FW_SD_STATUS_OK           0x04320080u
#define FW_FS_O_RDONLY            0x000u
#define FW_FS_O_CREAT_WRONLY      0x101u
#define FW_FS_O_REPLACE           0x301u
#define FW_FS_ATTR_NONE           0x00u
#define FW_FS_ATTR_ARCHIVE        0x20u
#define FW_FS_STAT_BUF_SIZE       0x240u
#define FW_FS_STAT_SIZE_LO_OFF    0x218u
#define FW_FS_STAT_SIZE_HI_OFF    0x21Cu
#endif
""",
                encoding="utf-8",
            )
            (mock_dir / "fw_api.h").write_text(
                r"""
#ifndef Z52_FW_API_H
#define Z52_FW_API_H
#include "z52_memory_map_gen.h"
void fw_dcache_clean(const void *b, uint32_t l);
void fw_dcache_inv(void *b, uint32_t l);
void fw_save_settings(void);
uint32_t fw_sd_slot_is_mounted(uint32_t slot, uint32_t flag, uint8_t *out);
void fw_sd_mount_set_state(void *mount_obj, uint32_t new_state);
int32_t fw_fs_file_exists(const char *path);
int32_t fw_fs_stat(const char *path, void *buf);
int32_t fw_fs_open(const char *path, uint32_t flags, uint32_t attr);
int32_t fw_fs_read(int32_t fd, void *buf, uint32_t len, uint32_t *out);
int32_t fw_fs_write(int32_t fd, const void *buf, uint32_t len, uint32_t *out);
int32_t fw_fs_close(int32_t fd);
int32_t fw_fs_mkdir(const char *p);
int32_t fw_fs_dir_exists(const char *p);
int32_t fw_fs_unlink(const char *p);
int32_t fw_fs_enum_dir(const char *d, uint8_t a, int32_t (*cb)(const void *));
typedef struct fw_rtos_task_attr {
    uint32_t attr; uint32_t pad0; uint64_t exinf; uint64_t entry;
    uint32_t prio; uint32_t pad1; uint64_t stack_bytes; uint64_t stack;
    uint32_t processor; int32_t affinity;
} fw_rtos_task_attr_t;
int32_t fw_cre_tsk(const void *pk_ctsk);
int32_t fw_sta_tsk(int32_t tskid, uint64_t stacd);
int32_t fw_tslp_tsk(int32_t tmout_ms);
int32_t fw_wup_tsk(int32_t tskid);
int32_t fw_dly_tsk(uint32_t dlytim_ms);
#endif
""",
                encoding="utf-8",
            )
            harness_c = td_p / "host_loader_async.c"
            harness_c.write_text(
                r"""
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "fw_api.h"
#include "z52_fs.h"
#include "z52_gate.h"
#include "z52_loader.h"
#include "z52_osd.h"
#include "z52_persist.h"
#include "z52_rtos.h"

uint8_t g_state_ram[0x10000] __attribute__((aligned(64)));
uint8_t g_qsd_mb[0x1000];
uint8_t g_qsd_vfs[0x1000];
uint8_t g_sd_init_done[2];
static uint8_t g_sd_mounted[2];
static int g_dir_z52[2];
static int g_has_patch[2];
static int g_has_skip[2];
static uint32_t g_wl_log_writes;
static uint8_t g_patch_file[0x10000];
static uint32_t g_patch_file_len;
static uint32_t g_read_off;

/* Slow-read synchronization gate to prove z52_loader_tick() never blocks */
static pthread_mutex_t g_io_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_io_cv = PTHREAD_COND_INITIALIZER;
static int g_block_reads = 0;
static int g_in_read = 0;
static int g_allow_read_finish = 0;
static uint32_t g_read_calls = 0;

/* RTOS pthread host backend */
static pthread_mutex_t g_rtos_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_rtos_cv = PTHREAD_COND_INITIALIZER;
static pthread_t g_worker_th;
static int g_worker_alive = 0;
static int g_worker_stop = 0;
static int g_wup_cnt = 0;
static int g_fail_spawn = 0;
static uint32_t g_spawn_calls = 0;
static void (*g_worker_fn)(uintptr_t) = NULL;
static uintptr_t g_worker_ctx = 0;

/* Patch init / tick callback instrumentation */
static pthread_t g_main_th;
static uint32_t g_init_calls = 0;
static int g_init_from_worker = 0;
static int g_init_fail_mode = 0;
static uint32_t g_tick_calls = 0;
static int g_tick_from_worker = 0;

static void mock_registered_tick(void) {
    __atomic_add_fetch(&g_tick_calls, 1u, __ATOMIC_RELAXED);
    if (!pthread_equal(pthread_self(), g_main_th)) {
        __atomic_store_n(&g_tick_from_worker, 1, __ATOMIC_RELEASE);
    }
}

static int mock_patch_init_cb(const z52_loader_api_t *api) {
    __atomic_add_fetch(&g_init_calls, 1u, __ATOMIC_RELAXED);
    if (!pthread_equal(pthread_self(), g_main_th)) {
        __atomic_store_n(&g_init_from_worker, 1, __ATOMIC_RELEASE);
    }
    if (api->register_tick(mock_registered_tick) != 0) {
        return -2;
    }
    return g_init_fail_mode ? -1 : 0;
}

static void *rtos_thread_tramp(void *arg) {
    (void)arg;
    g_worker_fn(g_worker_ctx);
    return NULL;
}

int z52_rtos_host_create_and_start(
    void (*entry)(uintptr_t), uintptr_t ctx, void *stack, size_t stack_bytes,
    uint32_t prio, uint32_t cpu_hint, int pin_cpu, int32_t *out_id) {
    assert(stack == (void *)(uintptr_t)Z52_RAM_LOADER_STACK_VA);
    assert(stack_bytes == Z52_RAM_LOADER_STACK_SIZE);
    assert(prio == FW_RTOS_PRIO_BG_LOW);
    assert(cpu_hint == FW_RTOS_CPU_WORKER);
    assert(pin_cpu == 0);
    __atomic_add_fetch(&g_spawn_calls, 1u, __ATOMIC_RELAXED);
    if (g_fail_spawn) {
        return -1;
    }
    pthread_mutex_lock(&g_rtos_mu);
    g_worker_fn = entry;
    g_worker_ctx = ctx;
    g_worker_stop = 0;
    g_wup_cnt = 0;
    int rc = pthread_create(&g_worker_th, NULL, rtos_thread_tramp, NULL);
    assert(rc == 0);
    g_worker_alive = 1;
    pthread_mutex_unlock(&g_rtos_mu);
    if (out_id) *out_id = 77;
    return 0;
}

static void host_sleep_us(uint32_t us) {
    struct timespec ts;
    ts.tv_sec  = (time_t)(us / 1000000u);
    ts.tv_nsec = (long)((us % 1000000u) * 1000u);
    (void)nanosleep(&ts, NULL);
}

void z52_rtos_host_sleep_ms(uint32_t ms) {
    /* Shorten steady-state pace sleep in host tests (still yields cleanly). */
    host_sleep_us((ms >= 10u) ? 2000u : (ms * 1000u));
}

int z52_rtos_host_wait_signal_ms(uint32_t timeout_ms) {
    pthread_mutex_lock(&g_rtos_mu);
    if (g_worker_stop) {
        pthread_mutex_unlock(&g_rtos_mu);
        return -999;
    }
    if (g_wup_cnt > 0) {
        g_wup_cnt--;
        pthread_mutex_unlock(&g_rtos_mu);
        return 0;
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t ns = (uint64_t)ts.tv_nsec + (uint64_t)(timeout_ms > 20u ? 20u : timeout_ms) * 1000000ULL;
    ts.tv_sec += (time_t)(ns / 1000000000ULL);
    ts.tv_nsec = (long)(ns % 1000000000ULL);
    (void)pthread_cond_timedwait(&g_rtos_cv, &g_rtos_mu, &ts);
    int stop = g_worker_stop;
    if (!stop && g_wup_cnt > 0) {
        g_wup_cnt--;
    }
    pthread_mutex_unlock(&g_rtos_mu);
    return stop ? -999 : 0;
}

int z52_rtos_host_signal(int32_t task_id) {
    assert(task_id == 77);
    pthread_mutex_lock(&g_rtos_mu);
    g_wup_cnt++;
    pthread_cond_signal(&g_rtos_cv);
    pthread_mutex_unlock(&g_rtos_mu);
    return 0;
}

uint32_t z52_rtos_host_cpu_id(void) { return 0u; }
z52_irq_flags_t z52_rtos_host_irq_save(void) { return 0ULL; }
void z52_rtos_host_irq_restore(z52_irq_flags_t f) { (void)f; }

static void stop_worker_if_alive(void) {
    pthread_mutex_lock(&g_rtos_mu);
    int alive = g_worker_alive;
    if (alive) {
        g_worker_stop = 1;
        pthread_cond_broadcast(&g_rtos_cv);
    }
    pthread_mutex_unlock(&g_rtos_mu);
    if (alive) {
        pthread_join(g_worker_th, NULL);
        pthread_mutex_lock(&g_rtos_mu);
        g_worker_alive = 0;
        pthread_mutex_unlock(&g_rtos_mu);
    }
}

void fw_dcache_clean(const void *b, uint32_t l) { (void)b; (void)l; }
void fw_dcache_inv(void *b, uint32_t l) { (void)b; (void)l; }
void fw_save_settings(void) {}
uint32_t fw_sd_slot_is_mounted(uint32_t slot, uint32_t flag, uint8_t *out) {
    (void)flag;
    if (slot < 2u) { *out = g_sd_mounted[slot]; return FW_SD_STATUS_OK; }
    return 1u;
}
void fw_sd_mount_set_state(void *mount_obj, uint32_t new_state) { (void)mount_obj; (void)new_state; }
int32_t fw_fs_dir_exists(const char *path) {
    if (strcmp(path, "A:\\Z52") == 0) return g_dir_z52[0] ? 0 : -1;
    if (strcmp(path, "B:\\Z52") == 0) return g_dir_z52[1] ? 0 : -1;
    return -1;
}
int32_t fw_fs_file_exists(const char *path) {
    int slot = (path[0] == 'B') ? 1 : 0;
    if (strstr(path, "WL.SKIP")) return g_has_skip[slot] ? 0 : -1;
    if (strstr(path, "WL.PATCH")) return g_has_patch[slot] ? 0 : -1;
    return -1;
}
int32_t fw_fs_stat(const char *path, void *buf) {
    if (fw_fs_file_exists(path) < 0) return -1;
    uint8_t *b = (uint8_t *)buf;
    memset(b, 0, FW_FS_STAT_BUF_SIZE);
    b[FW_FS_STAT_SIZE_LO_OFF + 0] = (uint8_t)(g_patch_file_len & 0xFFu);
    b[FW_FS_STAT_SIZE_LO_OFF + 1] = (uint8_t)((g_patch_file_len >> 8) & 0xFFu);
    b[FW_FS_STAT_SIZE_LO_OFF + 2] = (uint8_t)((g_patch_file_len >> 16) & 0xFFu);
    b[FW_FS_STAT_SIZE_LO_OFF + 3] = (uint8_t)((g_patch_file_len >> 24) & 0xFFu);
    return 0;
}
int32_t fw_fs_open(const char *path, uint32_t flags, uint32_t attr) {
    (void)attr;
    if (flags == FW_FS_O_RDONLY) { g_read_off = 0u; return 10; }
    if (strstr(path, "WL.LOG")) { __atomic_add_fetch(&g_wl_log_writes, 1u, __ATOMIC_RELAXED); return 20; }
    return -1;
}
int32_t fw_fs_read(int32_t fd, void *buf, uint32_t len, uint32_t *out) {
    (void)fd;
    __atomic_add_fetch(&g_read_calls, 1u, __ATOMIC_RELAXED);
    pthread_mutex_lock(&g_io_mu);
    if (g_block_reads) {
        g_in_read = 1;
        pthread_cond_broadcast(&g_io_cv);
        while (!g_allow_read_finish) {
            pthread_cond_wait(&g_io_cv, &g_io_mu);
        }
    }
    pthread_mutex_unlock(&g_io_mu);
    uint32_t rem = (g_read_off < g_patch_file_len) ? (g_patch_file_len - g_read_off) : 0u;
    uint32_t take = (len < rem) ? len : rem;
    memcpy(buf, g_patch_file + g_read_off, take);
    g_read_off += take;
    *out = take;
    return 0;
}
int32_t fw_fs_write(int32_t fd, const void *buf, uint32_t len, uint32_t *out) { (void)fd; (void)buf; *out = len; return 0; }
int32_t fw_fs_close(int32_t fd) { (void)fd; return 0; }
int32_t fw_fs_mkdir(const char *p) { (void)p; return 0; }
int32_t fw_fs_unlink(const char *p) { (void)p; return 0; }
int32_t fw_fs_enum_dir(const char *d, uint8_t a, int32_t (*cb)(const void *)) { (void)d;(void)a;(void)cb; return 0; }
int32_t fw_cre_tsk(const void *p) { (void)p; return -1; }
int32_t fw_sta_tsk(int32_t id, uint64_t a) { (void)id; (void)a; return -1; }
int32_t fw_tslp_tsk(int32_t ms) { (void)ms; return 0; }
int32_t fw_wup_tsk(int32_t id) { (void)id; return 0; }
int32_t fw_dly_tsk(uint32_t ms) { (void)ms; return 0; }
uint32_t z52_persist_get_field(uint32_t s, uint32_t m, uint32_t d) { (void)s;(void)m; return d; }
void z52_persist_set_field(uint32_t s, uint32_t m, uint32_t v) { (void)s;(void)m;(void)v; }
int z52_osd_acquire(z52_osd_surface_t *o, uint32_t w, uint32_t h) { (void)o;(void)w;(void)h; return 0; }
void z52_osd_fill_box(const z52_osd_surface_t *s, uint32_t x, uint32_t y, uint32_t w, uint32_t h, z52_yuva_t f, z52_yuva_t b) { (void)s;(void)x;(void)y;(void)w;(void)h;(void)f;(void)b; }
void z52_osd_clear_rect(const z52_osd_surface_t *s, uint32_t x, uint32_t y, uint32_t w, uint32_t h) { (void)s;(void)x;(void)y;(void)w;(void)h; }
void z52_osd_draw_text_2x(const z52_osd_surface_t *s, uint32_t x, uint32_t y, const char *t, z52_yuva_t c) { (void)s;(void)x;(void)y;(void)t;(void)c; }

static uint32_t ref_crc32(const uint8_t *buf, uint32_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < len; i++) {
        crc ^= (uint32_t)buf[i];
        for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1u));
    }
    return ~crc;
}

/* Build a 16-byte x86_64 trampoline payload: `movabs rax, &mock_patch_init_cb; jmp rax` */
static void build_cb_patch(int corrupt_crc) {
    uint8_t code[16];
    uintptr_t fn = (uintptr_t)&mock_patch_init_cb;
    code[0] = 0x48; code[1] = 0xB8; /* movabs rax, imm64 */
    memcpy(&code[2], &fn, 8u);
    code[10] = 0xFF; code[11] = 0xE0; /* jmp rax */
    code[12] = 0x90; code[13] = 0x90; code[14] = 0x90; code[15] = 0x90;

    z52_wl_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = Z52_WL_MAGIC;
    hdr.abi_version = Z52_LOADER_ABI_VERSION;
    hdr.loader_id = 0x12345678u;
    hdr.flags = Z52_WL_FLAG_AUTO_ARM;
    hdr.load_va = Z52_WL_LOAD_VA;
    hdr.entry_va = Z52_WL_LOAD_VA;
    hdr.data_va = Z52_WL_DATA_VA;
    hdr.code_size = sizeof(code);
    hdr.crc32 = ref_crc32(code, sizeof(code)) ^ (corrupt_crc ? 0xFFu : 0u);
    hdr.feature_mask = 0xFu;
    memcpy(g_patch_file, &hdr, sizeof(hdr));
    memcpy(g_patch_file + sizeof(hdr), code, sizeof(code));
    g_patch_file_len = (uint32_t)(sizeof(hdr) + sizeof(code));
}

static void reset_env(void) {
    stop_worker_if_alive();
    memset(g_state_ram, 0, sizeof(g_state_ram));
    memset(g_qsd_mb, 0, sizeof(g_qsd_mb));
    memset(g_qsd_vfs, 0, sizeof(g_qsd_vfs));
    g_sd_init_done[0] = g_sd_init_done[1] = 0u;
    g_sd_mounted[0] = g_sd_mounted[1] = 0u;
    g_dir_z52[0] = g_dir_z52[1] = 0;
    g_has_patch[0] = g_has_patch[1] = 0;
    g_has_skip[0] = g_has_skip[1] = 0;
    g_wl_log_writes = 0u;
    g_block_reads = 0;
    g_in_read = 0;
    g_allow_read_finish = 0;
    g_read_calls = 0;
    g_fail_spawn = 0;
    g_spawn_calls = 0;
    g_init_calls = 0;
    g_init_from_worker = 0;
    g_init_fail_mode = 0;
    g_tick_calls = 0;
    g_tick_from_worker = 0;
}

static int wait_u32_eq(volatile uint32_t *ptr, uint32_t want, int max_ms) {
    for (int i = 0; i < max_ms; i++) {
        if (__atomic_load_n(ptr, __ATOMIC_ACQUIRE) == want) return 1;
        host_sleep_us(1000u);
    }
    return __atomic_load_n(ptr, __ATOMIC_ACQUIRE) == want;
}

static int wait_u32_ge(volatile uint32_t *ptr, uint32_t want, int max_ms) {
    for (int i = 0; i < max_ms; i++) {
        if (__atomic_load_n(ptr, __ATOMIC_ACQUIRE) >= want) return 1;
        host_sleep_us(1000u);
    }
    return __atomic_load_n(ptr, __ATOMIC_ACQUIRE) >= want;
}

static void *stress_producer_thread(void *arg) {
    (void)arg;
    for (int i = 0; i < 60; i++) {
        z52_loader_tick();
        host_sleep_us(200u);
    }
    return NULL;
}

int main(void) {
    g_main_th = pthread_self();
    void *code_mem = mmap((void *)(uintptr_t)Z52_WL_LOAD_VA, 0x100000u,
                          PROT_READ | PROT_WRITE | PROT_EXEC,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(code_mem == (void *)(uintptr_t)Z52_WL_LOAD_VA);
    z52_loader_ram_t *ram = (z52_loader_ram_t *)(uintptr_t)Z52_RAM_LOADER_VA;
    uint32_t objA = 0u;

    /* 1. Async non-blocking load: z52_loader_tick() returns immediately while worker blocks in SD read */
    reset_env();
    build_cb_patch(0);
    g_sd_mounted[0] = 1u; g_sd_init_done[0] = 1u; g_dir_z52[0] = 1; g_has_patch[0] = 1;
    g_block_reads = 1;
    z52_loader_sd_mount_trampoline(&objA, 4u);
    z52_loader_tick(); /* tick 1: lazy init only */
    assert(g_spawn_calls == 0u && ram->worker_state == Z52_LOADER_WORKER_IDLE);
    z52_loader_tick(); /* tick 2: spawns worker and returns IMMEDIATELY! */
    assert(ram->worker_state == Z52_LOADER_WORKER_RUNNING && ram->worker_tid == 77);
    assert(g_spawn_calls == 1u && ram->worker_sync_fallbacks == 0u);
    /* Wait until worker is actively inside blocked fw_fs_read */
    pthread_mutex_lock(&g_io_mu);
    while (!g_in_read) {
        pthread_cond_wait(&g_io_cv, &g_io_mu);
    }
    pthread_mutex_unlock(&g_io_mu);
    /* Hammer 20 more ticks while worker is blocked in SD read: must NOT block or re-enter read! */
    for (int i = 0; i < 20; i++) z52_loader_tick();
    assert(__atomic_load_n(&ram->st.loaded, __ATOMIC_ACQUIRE) == 0u);
    assert(__atomic_load_n(&g_read_calls, __ATOMIC_ACQUIRE) == 1u);
    /* Release SD read gate -> worker completes load, init, and pass 1 tick on worker thread! */
    pthread_mutex_lock(&g_io_mu);
    g_allow_read_finish = 1;
    pthread_cond_broadcast(&g_io_cv);
    pthread_mutex_unlock(&g_io_mu);
    assert(wait_u32_eq(&ram->st.loaded, 1u, 1000));
    assert(wait_u32_ge(&g_tick_calls, 1u, 1000));
    assert(g_init_calls == 1u && g_init_from_worker == 1 && g_tick_from_worker == 1);
    assert(ram->worker_sync_fallbacks == 0u && ram->worker_tick_runs >= 1u && ram->worker_passes >= 1u);
    assert(g_wl_log_writes == 0u);

    /* 2. Idle suppression (Menu/Playback pause) + immediate wakeup on next tick */
    host_sleep_us(25000u);
    uint32_t settled_ticks = __atomic_load_n(&g_tick_calls, __ATOMIC_ACQUIRE);
    host_sleep_us(25000u);
    assert(__atomic_load_n(&g_tick_calls, __ATOMIC_ACQUIRE) == settled_ticks);
    z52_loader_tick();
    assert(wait_u32_ge(&g_tick_calls, settled_ticks + 1u, 1000));

    /* 3. No-card boot converges to done=1, NO_FILE without ever spawning a worker task */
    reset_env();
    for (uint32_t i = 0u; i < 4205u; i++) z52_loader_tick();
    assert(ram->st.done == 1u && ram->st.last_status == Z52_LOADER_ST_NO_FILE);
    assert(ram->worker_state == Z52_LOADER_WORKER_IDLE && g_spawn_calls == 0u);

    /* 4. Plain stock card converges to NO_FILE on worker, then hot-swap (gen 3) wakes worker & loads */
    reset_env();
    build_cb_patch(0);
    g_sd_mounted[0] = 1u; g_sd_init_done[0] = 1u; g_dir_z52[0] = 0;
    z52_loader_sd_mount_trampoline(&objA, 4u);
    for (int i = 0; i < 200; i++) {
        z52_loader_tick();
        if (__atomic_load_n(&ram->st.done, __ATOMIC_ACQUIRE) != 0u) break;
        host_sleep_us(1000u);
    }
    assert(wait_u32_eq(&ram->st.done, 1u, 1000));
    assert(ram->st.loaded == 0u && ram->st.last_status == Z52_LOADER_ST_NO_FILE);
    assert(g_spawn_calls == 1u);
    /* Hot-swap gen 1 -> 2 -> 3 with valid patch */
    z52_loader_sd_mount_trampoline(&objA, 0u);
    g_dir_z52[0] = 1; g_has_patch[0] = 1;
    z52_loader_sd_mount_trampoline(&objA, 4u);
    z52_loader_tick();
    assert(wait_u32_eq(&ram->st.loaded, 1u, 1000));
    assert(g_spawn_calls == 1u && ram->worker_sync_fallbacks == 0u);

    /* 5. WL.SKIP, BAD_CRC, and INIT_FAIL rollback on async worker */
    reset_env();
    g_sd_mounted[0] = 1u; g_sd_init_done[0] = 1u; g_dir_z52[0] = 1; g_has_skip[0] = 1; g_has_patch[0] = 1;
    z52_loader_sd_mount_trampoline(&objA, 4u);
    z52_loader_tick(); z52_loader_tick();
    assert(wait_u32_eq(&ram->st.done, 1u, 1000));
    assert(ram->st.loaded == 0u && ram->st.last_status == Z52_LOADER_ST_SKIPPED && g_wl_log_writes == 0u);

    reset_env();
    build_cb_patch(1); /* bad CRC */
    g_sd_mounted[0] = 1u; g_sd_init_done[0] = 1u; g_dir_z52[0] = 1; g_has_patch[0] = 1;
    z52_loader_sd_mount_trampoline(&objA, 4u);
    z52_loader_tick(); z52_loader_tick();
    assert(wait_u32_eq(&ram->st.done, 1u, 1000));
    assert(ram->st.loaded == 0u && ram->st.last_status == Z52_LOADER_ST_BAD_CRC && g_wl_log_writes == 1u);

    reset_env();
    build_cb_patch(0);
    g_init_fail_mode = 1;
    g_sd_mounted[0] = 1u; g_sd_init_done[0] = 1u; g_dir_z52[0] = 1; g_has_patch[0] = 1;
    z52_loader_sd_mount_trampoline(&objA, 4u);
    z52_loader_tick(); z52_loader_tick();
    assert(wait_u32_eq(&ram->st.done, 1u, 1000));
    assert(ram->st.loaded == 0u && ram->st.last_status == Z52_LOADER_ST_INIT_FAIL);
    assert(ram->st.tick_count == 0u && g_wl_log_writes == 1u && g_tick_calls == 0u);

    /* 6. Task spawn failure cleanly falls back to synchronous execution */
    reset_env();
    build_cb_patch(0);
    g_fail_spawn = 1;
    g_sd_mounted[0] = 1u; g_sd_init_done[0] = 1u; g_dir_z52[0] = 1; g_has_patch[0] = 1;
    z52_loader_sd_mount_trampoline(&objA, 4u);
    z52_loader_tick(); z52_loader_tick();
    assert(ram->worker_state == Z52_LOADER_WORKER_FAILED && ram->worker_tid == 0);
    assert(ram->st.loaded == 1u && ram->worker_sync_fallbacks >= 1u);
    assert(g_init_calls == 1u && g_init_from_worker == 0 && g_tick_calls == 1u && g_tick_from_worker == 0);
    z52_loader_tick();
    assert(g_tick_calls == 2u && ram->worker_sync_fallbacks >= 2u);

    /* 7. Concurrent multi-thread producer stress: 4 threads x 60 ticks -> single worker, loaded=1 */
    reset_env();
    build_cb_patch(0);
    g_sd_mounted[0] = 1u; g_sd_init_done[0] = 1u; g_dir_z52[0] = 1; g_has_patch[0] = 1;
    z52_loader_sd_mount_trampoline(&objA, 4u);
    pthread_t prod[4];
    for (int i = 0; i < 4; i++) assert(pthread_create(&prod[i], NULL, stress_producer_thread, NULL) == 0);
    for (int i = 0; i < 4; i++) pthread_join(prod[i], NULL);
    assert(wait_u32_eq(&ram->st.loaded, 1u, 1000));
    assert(wait_u32_ge(&g_tick_calls, 1u, 1000));
    assert(g_spawn_calls == 1u && ram->worker_sync_fallbacks == 0u);
    assert(ram->st.probe_ticks >= 60u && ram->st.probe_ticks <= 240u);

    /* 8. Single-CPU priority-inversion guard: z52_loader_tick() bails cleanly during MAGIC_INITING */
    reset_env();
    ram->st.magic = 0x494E4954u; /* Z52_LOADER_MAGIC_INITING */
    z52_loader_tick();
    assert(ram->st.magic == 0x494E4954u && ram->st.probe_ticks == 0u && g_spawn_calls == 0u);

    /* 9. Card mounted -> worker spawned -> card ejected before probe -> timeout still converges */
    reset_env();
    g_sd_mounted[0] = 1u; g_sd_init_done[0] = 1u; g_dir_z52[0] = 0;
    z52_loader_sd_mount_trampoline(&objA, 4u);
    z52_loader_tick(); /* lazy init */
    /* Simulate card ejected immediately after spawn leaves last_status=IDLE, done=0, worker=RUNNING */
    z52_loader_sd_mount_trampoline(&objA, 0u);
    g_sd_mounted[0] = 0u; g_sd_init_done[0] = 0u;
    /* Manually spawn worker via a brief mount that gets pulled before any online probe succeeds */
    reset_env();
    g_sd_mounted[0] = 1u; g_sd_init_done[0] = 1u; g_dir_z52[0] = 1; g_has_patch[0] = 1;
    g_block_reads = 1;
    z52_loader_sd_mount_trampoline(&objA, 4u);
    z52_loader_tick();
    z52_loader_tick(); /* spawns worker */
    pthread_mutex_lock(&g_io_mu);
    while (!g_in_read) pthread_cond_wait(&g_io_cv, &g_io_mu);
    pthread_mutex_unlock(&g_io_mu);
    /* Pull card mid-read so read sees STALE_MOUNT, then reset last_status=IDLE to test IDLE timeout */
    z52_loader_sd_mount_trampoline(&objA, 0u);
    g_sd_mounted[0] = 0u; g_sd_init_done[0] = 0u;
    pthread_mutex_lock(&g_io_mu);
    g_allow_read_finish = 1;
    pthread_cond_broadcast(&g_io_cv);
    pthread_mutex_unlock(&g_io_mu);
    assert(wait_u32_ge(&ram->worker_passes, 1u, 1000));
    /* Force IDLE/unconverged state while worker is RUNNING & no card is present */
    __atomic_store_n(&ram->st.last_status, Z52_LOADER_ST_IDLE, __ATOMIC_RELEASE);
    __atomic_store_n(&ram->st.done, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&ram->st.probe_ticks, 4199u, __ATOMIC_RELEASE);
    z52_loader_tick(); /* tick 4200 must wake RUNNING worker to finalize done=1, NO_FILE */
    assert(wait_u32_eq(&ram->st.done, 1u, 1000));
    assert(ram->st.last_status == Z52_LOADER_ST_NO_FILE);

    /* 10. Spawn-failed (FAILED) timeout converges synchronously when no card is present */
    reset_env();
    g_fail_spawn = 1;
    g_sd_mounted[0] = 1u; g_sd_init_done[0] = 1u; g_dir_z52[0] = 0;
    z52_loader_sd_mount_trampoline(&objA, 4u);
    z52_loader_tick();
    z52_loader_tick(); /* fails spawn -> worker_state == FAILED */
    assert(ram->worker_state == Z52_LOADER_WORKER_FAILED);
    z52_loader_sd_mount_trampoline(&objA, 0u);
    g_sd_mounted[0] = 0u; g_sd_init_done[0] = 0u;
    ram->st.last_status = Z52_LOADER_ST_IDLE;
    ram->st.done = 0u;
    ram->st.probe_ticks = 4199u;
    z52_loader_tick(); /* tick 4200 must run sync fallback and converge to done=1, NO_FILE */
    assert(ram->st.done == 1u && ram->st.last_status == Z52_LOADER_ST_NO_FILE);

    stop_worker_if_alive();
    printf("V3_HOST_LOADER_ASYNC_OK\n");
    return 0;
}
""",
                encoding="utf-8",
            )
            run = compile_and_run_host_c(
                self,
                [
                    ROOT / "runtime" / "core" / "z52_loader.c",
                    ROOT / "runtime" / "services" / "z52_fs.c",
                    harness_c,
                ],
                include_dirs=[mock_dir],
                extra_flags=(
                    "-Wall", "-Wextra", "-Werror",
                    "-DZ52_LOADER_ID_VALUE=0x12345678u",
                    "-DZ52_RTOS_HOST_HOOKS",
                ),
                link_flags=("-pthread",),
                work_dir=td_p,
                include_fw=True,
                compiler=cc,
                exe_name="host_loader_async",
            )
            self.assertIn("V3_HOST_LOADER_ASYNC_OK", run.stdout)

    @unittest.skipUnless(
        STOCK_MAIN_BI.is_file() and shutil.which("clang"),
        "stock MAIN and clang required for release/debug profile CLI tests",
    )
    def test_cli_release_and_debug_profiles_distinct_ids_and_mutual_rejection(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = prepare_target_gen_dir(Path(td))
            ld_rel, ld_dbg = td_p / "ld_rel", td_p / "ld_dbg"
            sd_rel, sd_dbg = td_p / "sd_rel", td_p / "sd_dbg"

            def _build_profile(prof: str, ld_fallback: Path, sd_dir: Path) -> Path:
                ld_dir = get_cached_loader_dir(prof, ld_fallback)
                r2 = subprocess.run(
                    [
                        sys.executable, "-B", str(ROOT / "patch.py"), "--build-patch", "--profile", prof,
                        "--features", "log",
                        "--loader-manifest", str(ld_dir / "loader_manifest.json"),
                        "--out-dir", str(sd_dir),
                    ],
                    capture_output=True, text=True,
                )
                self.assertEqual(r2.returncode, 0, r2.stderr + r2.stdout)
                return ld_dir

            from concurrent.futures import ThreadPoolExecutor

            with ThreadPoolExecutor(max_workers=2) as pool:
                f_rel = pool.submit(_build_profile, "release", ld_rel, sd_rel)
                f_dbg = pool.submit(_build_profile, "debug", ld_dbg, sd_dbg)
                ld_rel = f_rel.result()
                ld_dbg = f_dbg.result()

            m_rel = json.loads((ld_rel / "loader_manifest.json").read_text(encoding="utf-8"))
            m_dbg = json.loads((ld_dbg / "loader_manifest.json").read_text(encoding="utf-8"))
            self.assertEqual(m_rel["profile"], "release")
            self.assertEqual(m_dbg["profile"], "debug")
            self.assertNotEqual(m_rel["loader_id"], m_dbg["loader_id"])

            # Release build strictly refuses debug loader manifest
            r_bad = subprocess.run(
                [
                    sys.executable, "-B", str(ROOT / "patch.py"), "--build-patch", "--profile", "release",
                    "--features", "log",
                    "--loader-manifest", str(ld_dbg / "loader_manifest.json"),
                    "--out-dir", str(td_p / "bad_out"),
                ],
                capture_output=True, text=True,
            )
            self.assertNotEqual(r_bad.returncode, 0)
            self.assertFalse((td_p / "bad_out").exists())

            # Release WL.PATCH fails pairing against debug loader manifest (and vice versa)
            with self.assertRaisesRegex(ValueError, "loader_id mismatch"):
                from z52patch.manifest import verify_wl_patch_against_manifest

                verify_wl_patch_against_manifest(
                    (sd_rel / "Z52" / "WL.PATCH").read_bytes(),
                    verify_loader_manifest(ld_dbg / "loader_manifest.json"),
                )


@unittest.skipUnless(_HAS_UNICORN and shutil.which("clang"), "Unicorn and clang required")
class TestLoaderV3NestedAndMountGenUnicorn(unittest.TestCase):
    """Unicorn AArch64 tests for nested single-entry hook dispatch & real z52_loader_sd_mount_trampoline + lazy init."""

    STACK_BASE = 0x0A16700000
    STACK_TOP = 0x0A16708000

    def test_unicorn_nested_call_trampoline_and_sd_mount_before_loader_init(self) -> None:
        test_ram = 0x0A16600000
        mount_obj_va = test_ram + 0x100
        with tempfile.TemporaryDirectory() as td:
            td_p = prepare_target_gen_dir(Path(td))
            generate_loader_slots_header(td_p / "z52_loader_slots_gen.h")
            tramps_c = generate_loader_tramps_source(td_p / "z52_loader_tramps_gen.c")
            stubs_c = td_p / "stubs.c"
            stubs_c.write_text(
                f"""
#include "z52_loader.h"
#include "z52_fs.h"
#include "z52_persist.h"
#include "z52_osd.h"

int z52_fs_is_mounted(void) {{ return 1; }}
uint32_t z52_fs_mount_gen(char d) {{ return (d == 'A') ? z52_loader_get_mount_gen(0u) : (d == 'B') ? z52_loader_get_mount_gen(1u) : 0u; }}
int z52_fs_slot_init_done(uint32_t s) {{ (void)s; return 1; }}
int z52_fs_exists(const char *p) {{ (void)p; return 0; }}
int z52_fs_exists_on_drive(char d, const char *p) {{ (void)d;(void)p; return 0; }}
int z52_fs_dir_exists_on_drive(char d, const char *p) {{ (void)d;(void)p; return 0; }}
int32_t z52_fs_read_file(const char *p, void *d, uint32_t m, uint32_t *o, char *dr) {{ (void)p;(void)d;(void)m;(void)o;(void)dr; return -1; }}
int32_t z52_fs_read_file_gen(char d, uint32_t g, const char *p, void *dst, uint32_t m, uint32_t *o) {{ (void)d;(void)g;(void)p;(void)dst;(void)m;(void)o; return -1; }}
int32_t z52_fs_write_file(const char *p, const void *s, uint32_t l, char d) {{ (void)p;(void)s;(void)l;(void)d; return 0; }}
int32_t z52_fs_write_file_gen(char d, uint32_t g, const char *p, const void *s, uint32_t l) {{ (void)d;(void)g;(void)p;(void)s;(void)l; return 0; }}
void z52_fs_dcache_clean(const void *b, uint32_t l) {{ (void)b;(void)l; }}
void z52_fs_dcache_inv(void *b, uint32_t l) {{ (void)b;(void)l; }}
uint32_t z52_persist_get_field(uint32_t s, uint32_t m, uint32_t d) {{ (void)s;(void)m; return d; }}
void z52_persist_set_field(uint32_t s, uint32_t m, uint32_t v) {{ (void)s;(void)m;(void)v; }}
int z52_osd_acquire(z52_osd_surface_t *o, uint32_t w, uint32_t h) {{ (void)o;(void)w;(void)h; return 0; }}
void z52_osd_fill_box(const z52_osd_surface_t *s, uint32_t x, uint32_t y, uint32_t w, uint32_t h, z52_yuva_t f, z52_yuva_t b) {{ (void)s;(void)x;(void)y;(void)w;(void)h;(void)f;(void)b; }}
void z52_osd_clear_rect(const z52_osd_surface_t *s, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {{ (void)s;(void)x;(void)y;(void)w;(void)h; }}
void z52_osd_draw_text_2x(const z52_osd_surface_t *s, uint32_t x, uint32_t y, const char *t, z52_yuva_t c) {{ (void)s;(void)x;(void)y;(void)t;(void)c; }}

/* Nested hook test: slot 0 before -> calls slot 1 trampoline -> returns -> slot 0 after */
void nested_inner_before(uint64_t *regs) {{
    volatile uint64_t *log = (volatile uint64_t *)(uintptr_t){test_ram:#x}ULL;
    log[0] = (log[0] << 4) | 2ULL;
    regs[0] += 10ULL;
}}
void nested_outer_before(uint64_t *regs) {{
    volatile uint64_t *log = (volatile uint64_t *)(uintptr_t){test_ram:#x}ULL;
    log[0] = (log[0] << 4) | 1ULL;
    uint64_t (*inner_tramp)(uint64_t) = (uint64_t (*)(uint64_t))(uintptr_t)z52_tramp_jpeg_kick_1;
    uint64_t inner_ret = inner_tramp(regs[0]);
    regs[0] = inner_ret + 100ULL;
}}
void nested_outer_after(uint64_t *regs) {{
    volatile uint64_t *log = (volatile uint64_t *)(uintptr_t){test_ram:#x}ULL;
    log[0] = (log[0] << 4) | 4ULL;
    regs[0] += 1000ULL;
}}
""",
                encoding="utf-8",
            )
            # Fake fw_jpeg_kick & fw_sd_mount_set_state in a tiny mapped ROM stub region
            fake_jpeg_va = 0x40C0D800
            fake_mount_va = 0x4088C364
            ext_syms = dict(FW_FUNCS)
            blob, syms, _ = compile_and_link(
                [ROOT / "runtime" / "core" / "z52_loader.c", tramps_c, stubs_c],
                CAVE_CODE_START,
                WL_LOAD_VA,
                external_symbols=ext_syms,
                include_dirs=[td_p, *RUNTIME_INCLUDE_DIRS, FW_DIR],
                extra_flags=["-DZ52_LOADER_ID_VALUE=0x12345678u"],
            )

        mu = unicorn.Uc(unicorn.UC_ARCH_ARM64, unicorn.UC_MODE_ARM)
        mu.reg_write(uc_arm64.UC_ARM64_REG_CPACR_EL1, 3 << 20)
        mu.mem_map(CAVE_CODE_START, WL_LOAD_VA - CAVE_CODE_START)
        mu.mem_write(CAVE_CODE_START, blob)
        mu.mem_map(self.STACK_BASE, 0x10000)
        mu.mem_map(STATE_RAM_VA, 0x10000)
        mu.mem_map(test_ram, 0x10000)
        # Map stock callee pages: fw_jpeg_kick (`add x0, x0, #1; ret`) & fw_sd_mount_set_state (`str w1, [x0, #0x3c]; ret`)
        mu.mem_map(fake_jpeg_va & ~0xFFF, 0x2000)
        mu.mem_write(fake_jpeg_va, struct.pack("<II", 0x91000400, 0xD65F03C0))  # add x0, x0, #1; ret
        mu.mem_map(fake_mount_va & ~0xFFF, 0x2000)
        mu.mem_write(fake_mount_va, struct.pack("<II", 0xB9003C01, 0xD65F03C0))  # str w1, [x0, #0x3c]; ret

        sentinel_lr = WL_LOAD_VA - 0x10

        def call_fn(fn_va: int, *args: int) -> int:
            mu.reg_write(uc_arm64.UC_ARM64_REG_SP, self.STACK_TOP)
            mu.reg_write(uc_arm64.UC_ARM64_REG_X30, sentinel_lr)
            for idx, a in enumerate(args):
                mu.reg_write(getattr(uc_arm64, f"UC_ARM64_REG_X{idx}"), a)
            mu.emu_start(fn_va, sentinel_lr, count=50000)
            return mu.reg_read(uc_arm64.UC_ARM64_REG_X0)

        # 1. sd_mount_state runs BEFORE z52_loader_tick (lazy loader_init_ram_if_needed must preserve mount_gen!)
        mu.mem_write(LOADER_RAM_VA, bytes(0x1000))
        mu.mem_write(mount_obj_va, struct.pack("<I", 0) + bytes(0x40))  # slot 0 ('A')
        call_fn(syms["z52_loader_sd_mount_trampoline"], mount_obj_va, 4)
        self.assertEqual(struct.unpack("<I", mu.mem_read(mount_obj_va + 0x3C, 4))[0], 4)
        self.assertEqual(call_fn(syms["z52_loader_get_mount_gen"], 0), 1)

        # Trigger lazy loader_init_ram_if_needed via z52_loader_tick() -> mount_gen[0] MUST remain 1!
        call_fn(syms["z52_loader_tick"])
        self.assertEqual(call_fn(syms["z52_loader_get_mount_gen"], 0), 1)
        self.assertEqual(struct.unpack("<I", mu.mem_read(LOADER_RAM_VA + 0x98C, 4))[0], 1)  # mounted_mask

        # Unmount -> 2, remount -> 3
        call_fn(syms["z52_loader_sd_mount_trampoline"], mount_obj_va, 0)
        self.assertEqual(call_fn(syms["z52_loader_get_mount_gen"], 0), 2)
        call_fn(syms["z52_loader_sd_mount_trampoline"], mount_obj_va, 4)
        self.assertEqual(call_fn(syms["z52_loader_get_mount_gen"], 0), 3)

        # 2. Nested single-entry hook dispatch across slot 0 -> slot 1 -> slot 0 after
        mu.mem_write(test_ram, bytes(64))
        self.assertEqual(call_fn(syms["z52_loader_register_hook"], 0, 0, syms["nested_outer_before"]), 0)
        self.assertEqual(call_fn(syms["z52_loader_register_hook"], 0, 1, syms["nested_outer_after"]), 0)
        self.assertEqual(call_fn(syms["z52_loader_register_hook"], 1, 0, syms["nested_inner_before"]), 0)
        # Flip st.loaded = 1
        mu.mem_write(LOADER_RAM_VA + 8, struct.pack("<I", 1))
        # Input x0=5 -> outer_before calls slot1(5) -> inner_before(+10=15) -> fw_jpeg_kick(+1=16)
        # -> outer_before(+100=116) -> fw_jpeg_kick(+1=117) -> outer_after(+1000=1117)!
        ret = call_fn(syms["z52_tramp_jpeg_kick_0"], 5)
        self.assertEqual(ret, 1117)
        order = struct.unpack("<Q", mu.mem_read(test_ram, 8))[0]
        self.assertEqual(order, 0x124)


if __name__ == "__main__":
    unittest.main()
