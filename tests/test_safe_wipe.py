"""Contract, Pure-RO linkage, and host filesystem tests for safe_wipe."""
from __future__ import annotations

import unittest

from features import PRESETS, REGISTRY, resolve_features
from features.storage.safe_wipe import feature as sw_feature_mod
from features.storage.safe_wipe.feature import SafeWipeFeature
from tests.helpers import compile_and_run_host_c
from z52patch.plan import plan_build
from z52patch.ui_schema import PanelWidget

FEAT_DIR = sw_feature_mod.HERE


class TestSafeWipeContract(unittest.TestCase):
    def test_feature_declaration_and_menu(self) -> None:
        feat = REGISTRY["safe_wipe"]()
        self.assertIsInstance(feat, SafeWipeFeature)
        self.assertIn("safe_wipe", PRESETS["full"])
        self.assertEqual(feat.domain, "storage")
        self.assertEqual(feat.patch_init_fn, "z52_safe_wipe_init")
        self.assertIsNone(feat.tick_fn)
        self.assertEqual(feat.required_capabilities, ("native_menu",))
        self.assertEqual(feat.ram_bytes, 798720)
        self.assertEqual(feat.ram_arena, "patch_ext")

        pages = feat.menu_items()
        self.assertEqual([p.id for p in pages], ["safe_wipe"])
        page = pages[0]
        self.assertEqual((page.target, page.category, page.after_stock_row), ("photo", "storage", 9))
        self.assertIsInstance(page.widget, PanelWidget)
        rows = {r.id: r for r in page.widget.rows}
        self.assertEqual(list(rows), ["card_a", "card_b", "scan", "clear_a", "clear_b", "kept"])
        for rid in ("card_a", "card_b", "kept"):
            self.assertEqual(rows[rid].kind, "info")
        for rid in ("scan", "clear_a", "clear_b"):
            self.assertEqual(rows[rid].kind, "action")
            self.assertEqual(rows[rid].is_busy_fn, "z52_safe_wipe_is_busy")
        self.assertIsNone(rows["scan"].confirm_prompt)
        self.assertIsNotNone(rows["clear_a"].confirm_prompt)
        self.assertIsNotNone(rows["clear_b"].confirm_prompt)
        self.assertEqual(rows["clear_a"].is_disabled_fn, "z52_safe_wipe_clear_a_disabled")
        self.assertEqual(rows["clear_b"].is_disabled_fn, "z52_safe_wipe_clear_b_disabled")
        # The protective scope is visible in the permanent panel, not only in docs.
        self.assertIn("Z52", rows["kept"].label.zh)
        self.assertIn("Z52", rows["kept"].label.en)

    def test_full_profile_plans_in_both_modes(self) -> None:
        for mode in ("dynamic", "static"):
            plan = plan_build(resolve_features(list(PRESETS["full"])), mode=mode, profile="release")
            self.assertTrue(any(m.spec.id == "safe_wipe" for m in plan.menus))
            slot = next(x for x in plan.ram_layout if x.owner == "safe_wipe")
            self.assertEqual(slot.size, SafeWipeFeature.ram_bytes)
            self.assertEqual(slot.align, 64)
            names = {p.path.name for p in plan.sources if getattr(p, "status", "") == "linked"}
            self.assertIn("safe_wipe.c", names)
            self.assertIn("safe_wipe_menu.c", names)
            self.assertNotIn("ptp_debug.c", names)
            self.assertNotIn("observer.c", names)


class TestSafeWipeHost(unittest.TestCase):
    def test_filesystem_boundary_and_worker(self) -> None:
        compile_and_run_host_c(
            self,
            r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>

uint8_t g_safe_wipe_ram_buf[798720] __attribute__((aligned(64)));

#include "safe_wipe.h"
#include "z52_i18n.h"
#include "z52_widgets.h"

/* Include the production translation units in this isolated host binary. */
#include "safe_wipe.c"
#include "safe_wipe_menu.c"

#define CHECK(x) do { \
    if (!(x)) { \
        fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); \
        return 1; \
    } \
} while (0)

#define FAKE_MAX 192
#define FAKE_FLAG_FAT32 1u
#define FAKE_FLAG_BAD_LFN 2u

typedef struct fake_node {
    char path[160];
    uint32_t attr;
    uint64_t size;
    uint32_t flags;
    int alive;
} fake_node_t;

static fake_node_t g_nodes[FAKE_MAX];
static uint32_t g_nnodes;
static uint32_t g_gen_a;
static uint32_t g_gen_b;
static int g_recording;
static int g_still_busy;
static int change_cid, stat_trap;
static char cid_fail_drive;
z52_view_stack_t sw_host_stack;
int sw_host_still(void) { return g_still_busy; }
int sw_host_cid(char drive, uint8_t *cid) {
    if (cid_fail_drive == drive) return 0;
    memset(cid, drive + change_cid, 16);
    return change_cid >= 0;
}
void z52_fs_dcache_clean(const void *p, uint32_t n) { (void)p; (void)n; }
void z52_fs_dcache_inv(void *p, uint32_t n) { (void)p; (void)n; }
static uint32_t g_disp_state = 2u;
static int g_auto_worker = 1;
static int inject_photo, dir_fault, protected_attempts, unlink_fault, enum_fault;
static int g_unlinks;
static int g_unlink_outside_dcim;
static int g_enum_outside_dcim;
static int g_change_after;
static int g_record_after;
static int g_leave_menu_after;
static int g_corrupt_name_after;
static uint64_t g_ticks;
static uint32_t g_native_enum_eof = 0x80000030u;

uint32_t z52_ui_effective_lang(void) { return FW_LANG_ZH; }

int z52_rtos_host_create_and_start(
    void (*entry)(uintptr_t), uintptr_t ctx, void *stack, size_t stack_bytes,
    uint32_t prio, uint32_t cpu_hint, int pin_cpu, int32_t *out_id) {
    (void)entry; (void)ctx; (void)stack; (void)stack_bytes;
    (void)prio; (void)cpu_hint; (void)pin_cpu;
    *out_id = 42;
    return 0;
}
void z52_rtos_host_sleep_ms(uint32_t ms) {
    (void)ms;
    if (g_auto_worker && z52_safe_wipe_is_busy()) z52_safe_wipe_service_once();
}
int z52_rtos_host_wait_signal_ms(uint32_t timeout_ms) { (void)timeout_ms; return 0; }
int z52_rtos_host_signal(int32_t task_id) { (void)task_id; return 0; }
uint32_t z52_rtos_host_cpu_id(void) { return 0u; }
z52_irq_flags_t z52_rtos_host_irq_save(void) { return 0u; }
void z52_rtos_host_irq_restore(z52_irq_flags_t flags) { (void)flags; }

uint32_t z52_cam_host_shoot_mode(void) { return 0u; }
uint32_t z52_cam_host_disp_state(void) { return g_disp_state; }
int z52_cam_host_is_recording(void) { return g_recording; }
int z52_cam_host_is_hsfc_active(void) { return 0; }
int z52_cam_host_is_hdr_disp(void) { return 0; }
int z52_cam_host_is_silent_mode(void) { return 0; }
int z52_cam_host_is_audio_busy(void) { return 0; }
int z52_cam_host_is_electronic_shutter(void) { return 0; }
uint64_t z52_mem_host_cntpct(void) { g_ticks += 1000000ULL; return g_ticks; }
uint64_t z52_mem_host_cntfrq(void) { return 1000000ULL; }

uint32_t z52_fs_mount_gen(char drive) {
    if (drive == 'A') return g_gen_a;
    if (drive == 'B') return g_gen_b;
    return 0u;
}

static int fake_is_dcim_path(const char *path) {
    return ((strncmp(path, "A:\\DCIM\\", 8) == 0) ||
            (strncmp(path, "B:\\DCIM\\", 8) == 0));
}

static void fake_add(const char *path, uint32_t attr, uint64_t size, uint32_t flags) {
    if (g_nnodes >= FAKE_MAX) {
        fprintf(stderr, "fake node capacity exceeded\n");
        return;
    }
    fake_node_t *n = &g_nodes[g_nnodes++];
    strncpy(n->path, path, sizeof(n->path) - 1u);
    n->path[sizeof(n->path) - 1u] = '\0';
    n->attr = attr;
    n->size = size;
    n->flags = flags;
    n->alive = 1;
}

static void fake_reset(void) {
    g_nnodes = 0u;
    g_gen_a = 3u;
    g_gen_b = 0u;
    g_recording = 0;
    g_still_busy = change_cid = stat_trap = 0;
    cid_fail_drive = 0;
    sw_host_stack.depth = 1;
    sw_host_stack.session_gen = 12;
    sw_host_stack.frames[0].page_gen = 37;
    g_disp_state = 2u;
    g_auto_worker = 1;
    inject_photo = dir_fault = protected_attempts = unlink_fault = enum_fault = 0;
    g_unlinks = 0;
    g_unlink_outside_dcim = 0;
    g_enum_outside_dcim = 0;
    g_change_after = 0;
    g_record_after = 0;
    g_leave_menu_after = 0;
    g_corrupt_name_after = 0;
    g_ticks = 0ULL;
    g_native_enum_eof = 0x80000030u;
    memset(z52_safe_wipe_ram(), 0, sizeof(*z52_safe_wipe_ram()));
    z52_safe_wipe_init();
}

static fake_node_t *fake_find(const char *path) {
    for (uint32_t i = 0u; i < g_nnodes; i++) {
        if (g_nodes[i].alive && strcmp(g_nodes[i].path, path) == 0) return &g_nodes[i];
    }
    return NULL;
}

static int fake_alive(const char *path) {
    return fake_find(path) != NULL;
}

int32_t fw_fs_dir_exists(const char *path) {
    if (dir_fault && !--dir_fault) return -1;
    fake_node_t *n = fake_find(path);
    return (n && (n->attr & 0x10u)) ? 0 : -1;
}

int32_t fw_fs_stat(const char *path, void *out) {
    fake_node_t *n = fake_find(path);
    if (!n || stat_trap == 1) return -1;
    if (stat_trap == 2) change_cid++;
    if (stat_trap == 3) sw_host_stack.session_gen++;
    if (stat_trap == 4) g_still_busy = 1;
    if (stat_trap == 5) n->attr |= 1;
    if (stat_trap == 6) n->size++;
    if (stat_trap == 7) g_recording = 1;
    if (stat_trap == 8) g_disp_state = 1;
    uint8_t *e = out;
    e[FW_FS_ENTRY_ATTR_OFF] = n->attr;
    memcpy(e + FW_FS_STAT_SIZE_LO_OFF, &n->size, 8);
    return 0;
}

int32_t fw_fs_unlink(const char *path) {
    if (!fake_is_dcim_path(path)) {
        g_unlink_outside_dcim = 1;
        return -1;
    }
    fake_node_t *n = fake_find(path);
    if (!n || (n->attr & 0x10u)) return -1;
    if (n->attr & 7u) protected_attempts++;
    if (unlink_fault && !--unlink_fault) return -1;
    n->alive = 0;
    g_unlinks++;
    if (inject_photo && g_unlinks == 1)
        fake_add("A:\\DCIM\\100NIKON\\DSC_8888.JPG", 0x20, 111, 0);
    if (g_change_after > 0 && g_unlinks == g_change_after) g_gen_a += 2u;
    if (g_record_after > 0 && g_unlinks == g_record_after) g_recording = 1;
    if (g_leave_menu_after > 0 && g_unlinks == g_leave_menu_after) g_disp_state = 0u;
    if (g_corrupt_name_after > 0 && g_unlinks == g_corrupt_name_after) {
        fake_node_t *keep = fake_find("A:\\DCIM\\100NIKON\\KEEP.TXT");
        if (keep) keep->flags |= FAKE_FLAG_BAD_LFN;
    }
    return 0;
}

int32_t fw_fs_enum_dir(const char *dir, uint8_t attr_mask, int32_t (*cb)(const void *entry)) {
    if ((strncmp(dir, "A:\\DCIM", 7) != 0 && strncmp(dir, "B:\\DCIM", 7) != 0)) {
        g_enum_outside_dcim = 1;
    }
    if (!fake_find(dir) || !(fake_find(dir)->attr & 0x10u)) return (int32_t)0x80000030u;
    if (enum_fault && !--enum_fault) return -1;
    const size_t dlen = strlen(dir);
    for (uint32_t i = 0u; i < g_nnodes; i++) {
        const fake_node_t *n = &g_nodes[i];
        if (!n->alive || strncmp(n->path, dir, dlen) != 0 || n->path[dlen] != '\\') continue;
        const char *base = n->path + dlen + 1u;
        if (base[0] == '\0' || strchr(base, '\\') != NULL) continue;
        if (((n->attr & 0x10u) ? 0x10u : 0x20u) & attr_mask) {
            /* Nothing: construct the native-shaped 0x220 entry below. */
        } else {
            continue;
        }
        uint8_t e[0x220];
        memset(e, 0, sizeof(e));
        const size_t blen = strlen(base);
        for (size_t k = 0u; k < blen && k < 14u; k++) e[k] = (uint8_t)base[k];
        if (n->flags & FAKE_FLAG_BAD_LFN) {
            e[FW_FS_ENTRY_LFN_OFF] = 0x2Du;
            e[FW_FS_ENTRY_LFN_OFF + 1u] = 0x4Eu;
        } else if (!(n->flags & FAKE_FLAG_FAT32)) {
            for (size_t k = 0u; k < blen && k < 62u; k++) {
                e[FW_FS_ENTRY_LFN_OFF + k * 2u] = (uint8_t)base[k];
                e[FW_FS_ENTRY_LFN_OFF + k * 2u + 1u] = 0u;
            }
        }
        e[FW_FS_ENTRY_ATTR_OFF] = (uint8_t)n->attr;
        for (uint32_t b = 0u; b < 8u; b++) {
            e[FW_FS_STAT_SIZE_LO_OFF + b] = (uint8_t)((n->size >> (b * 8u)) & 0xFFu);
        }
        if (cb(e) != 0) break;
    }
    return (int32_t)g_native_enum_eof;
}

static void add_file(const char *path, uint64_t size, uint32_t flags) {
    fake_add(path, 0x20u, size, flags);
}

static int test_basic_boundary_and_clear(void) {
    fake_reset();
    g_gen_a = 3u;
    g_gen_b = 5u;
    fake_add("A:\\DCIM", 0x10u, 0, 0);
    fake_add("A:\\DCIM\\100NIKON", 0x10u, 0, 0);
    fake_add("A:\\DCIM\\100NIKON\\EXTRA", 0x10u, 0, 0);
    fake_add("B:\\DCIM", 0x10u, 0, 0);
    fake_add("B:\\DCIM\\100NIKON", 0x10u, 0, 0);
    fake_add("A:\\Z52", 0x10u, 0, 0);
    fake_add("A:\\Z52\\LIB", 0x10u, 0, 0);
    fake_add("A:\\IMPORT", 0x10u, 0, 0);

    static const char *const k_ext[] = {".NEF", ".JPG", ".MOV", ".NEV", ".MP4"};
    uint32_t exp_a_files = 0u;
    uint64_t exp_a_bytes = 0ULL;
    for (int i = 0; i < 40; i++) {
        char path[160];
        snprintf(path, sizeof(path), "A:\\DCIM\\100NIKON\\DSC_%05d%s", i, k_ext[i % 5]);
        const uint64_t sz = 1000ULL + (uint64_t)i * 17ULL;
        add_file(path, sz, (i == 3) ? FAKE_FLAG_FAT32 : 0u);
        exp_a_files++;
        exp_a_bytes += sz;
    }
    add_file("A:\\DCIM\\ROOT.JPG", 222ULL, 0u);
    add_file("A:\\DCIM\\100NIKON\\EXTRA\\clip.mov", 333ULL, 0u);
    add_file("A:\\DCIM\\100NIKON\\EXTRA\\FAT_0001.HIF", 444ULL, FAKE_FLAG_FAT32);
    exp_a_files += 3u;
    exp_a_bytes += 999ULL;
    add_file("A:\\DCIM\\100NIKON\\NOTE.TXT", 50ULL, 0u);
    add_file("A:\\DCIM\\100NIKON\\NOT_MEDIA.JPGX", 51ULL, 0u);

    add_file("B:\\DCIM\\100NIKON\\B_0001.NEF", 100ULL, 0u);
    add_file("B:\\DCIM\\100NIKON\\B_0002.JPG", 200ULL, 0u);
    add_file("A:\\Z52\\WL.PATCH", 691568ULL, 0u);
    add_file("A:\\Z52\\CFG0.BIN", 128ULL, 0u);
    add_file("A:\\Z52\\LIB\\S01.ZPL", 3264ULL, 0u);
    add_file("A:\\IMPORT\\X.CUBE", 900ULL, 0u);
    add_file("B:\\Z52\\WL.PATCH", 691568ULL, 0u);

    CHECK(z52_safe_wipe_action_scan() == Z52_COMMIT_OK);
    CHECK(z52_safe_wipe_is_busy() == 0u);
    z52_safe_wipe_summary_t *a = z52_safe_wipe_summary(0u);
    z52_safe_wipe_summary_t *b = z52_safe_wipe_summary(1u);
    CHECK(a && b);
    CHECK(a->state == Z52_SAFE_WIPE_ST_OK && a->mount_gen == 3u);
    CHECK(a->files == exp_a_files && a->bytes == exp_a_bytes && a->partial == 0u);
    CHECK(b->state == Z52_SAFE_WIPE_ST_OK && b->mount_gen == 5u);
    CHECK(b->files == 2u && b->bytes == 300ULL && b->partial == 0u);
    CHECK(g_enum_outside_dcim == 0 && g_unlinks == 0);
    CHECK(z52_safe_wipe_clear_a_disabled() == 0u);
    CHECK(z52_safe_wipe_clear_b_disabled() == 0u);

    char label[96];
    const char *txt = z52_safe_wipe_card_value_a(FW_LANG_ZH, label, sizeof(label));
    CHECK(txt == label && strstr(label, "项 ") != NULL && strstr(label, "K") != NULL);

    CHECK(z52_safe_wipe_action_clear_a() == Z52_COMMIT_OK);
    CHECK(z52_safe_wipe_is_busy() == 0u);
    CHECK(g_unlink_outside_dcim == 0 && g_enum_outside_dcim == 0);
    CHECK(g_unlinks == (int)exp_a_files);
    CHECK(a->state == Z52_SAFE_WIPE_ST_OK && a->files == 0u && a->partial == 0u);
    CHECK(a->last_deleted == exp_a_files && a->last_bytes == exp_a_bytes);
    CHECK(!fake_alive("A:\\DCIM\\100NIKON\\DSC_00000.NEF"));
    CHECK(!fake_alive("A:\\DCIM\\100NIKON\\EXTRA\\clip.mov"));
    CHECK(!fake_alive("A:\\DCIM\\ROOT.JPG"));
    CHECK(fake_alive("A:\\DCIM\\100NIKON\\NOTE.TXT"));
    CHECK(fake_alive("A:\\DCIM\\100NIKON\\NOT_MEDIA.JPGX"));
    CHECK(fake_alive("A:\\Z52\\WL.PATCH"));
    CHECK(fake_alive("A:\\Z52\\CFG0.BIN"));
    CHECK(fake_alive("A:\\Z52\\LIB\\S01.ZPL"));
    CHECK(fake_alive("A:\\IMPORT\\X.CUBE"));
    CHECK(fake_alive("B:\\Z52\\WL.PATCH"));
    CHECK(fake_alive("B:\\DCIM\\100NIKON\\B_0001.NEF"));
    CHECK(b->files == 2u && b->last_deleted == 0u);
    CHECK(z52_safe_wipe_clear_a_disabled() == 1u);
    txt = z52_safe_wipe_card_value_a(FW_LANG_ZH, label, sizeof(label));
    CHECK(strstr(txt, "请重启") != NULL);

    CHECK(z52_safe_wipe_action_clear_b() == Z52_COMMIT_OK);
    CHECK(g_unlinks == (int)exp_a_files + 2);
    CHECK(b->files == 0u && b->last_deleted == 2u && b->last_bytes == 300ULL);
    CHECK(!fake_alive("B:\\DCIM\\100NIKON\\B_0001.NEF"));
    CHECK(!fake_alive("B:\\DCIM\\100NIKON\\B_0002.JPG"));
    CHECK(fake_alive("B:\\Z52\\WL.PATCH"));
    CHECK(z52_safe_wipe_clear_b_disabled() == 1u);
    CHECK(z52_safe_wipe_action_clear_b() == Z52_COMMIT_ERR_REJECTED);
    CHECK(g_unlink_outside_dcim == 0 && g_enum_outside_dcim == 0);
    return 0;
}

static void setup_four_media(void) {
    fake_reset();
    g_gen_a = 3u;
    fake_add("A:\\DCIM", 0x10u, 0, 0);
    fake_add("A:\\DCIM\\100NIKON", 0x10u, 0, 0);
    add_file("A:\\DCIM\\100NIKON\\DSC_0001.NEF", 100ULL, 0u);
    add_file("A:\\DCIM\\100NIKON\\DSC_0002.JPG", 200ULL, 0u);
    add_file("A:\\DCIM\\100NIKON\\DSC_0003.MOV", 300ULL, 0u);
    add_file("A:\\DCIM\\100NIKON\\DSC_0004.MP4", 400ULL, 0u);
    add_file("A:\\DCIM\\100NIKON\\KEEP.TXT", 1ULL, 0u);
    add_file("A:\\Z52\\WL.PATCH", 691568ULL, 0u);
}

static int test_mount_generation_abort(void) {
    setup_four_media();
    CHECK(z52_safe_wipe_action_scan() == Z52_COMMIT_OK);
    CHECK(z52_safe_wipe_can_clear(0u) == 1);
    g_unlinks = 0;
    g_change_after = 2;
    CHECK(z52_safe_wipe_action_clear_a() == Z52_COMMIT_OK);
    z52_safe_wipe_summary_t *a = z52_safe_wipe_summary(0u);
    CHECK(a->state == Z52_SAFE_WIPE_ST_ERROR && a->last_err == Z52_SAFE_WIPE_ERR_CHANGED);
    CHECK(a->last_deleted == 2u && a->partial == 1u && g_unlinks == 2);
    CHECK(!fake_alive("A:\\DCIM\\100NIKON\\DSC_0001.NEF"));
    CHECK(fake_alive("A:\\DCIM\\100NIKON\\DSC_0003.MOV"));
    CHECK(fake_alive("A:\\DCIM\\100NIKON\\DSC_0004.MP4"));
    CHECK(fake_alive("A:\\DCIM\\100NIKON\\KEEP.TXT"));
    CHECK(fake_alive("A:\\Z52\\WL.PATCH"));
    CHECK(g_unlink_outside_dcim == 0 && g_enum_outside_dcim == 0);
    char buf[96];
    CHECK(strcmp(z52_safe_wipe_card_value_a(FW_LANG_ZH, buf, sizeof(buf)), "已删2项/中断") == 0);
    CHECK(strcmp(z52_safe_wipe_card_value_a(FW_LANG_EN, buf, sizeof(buf)), "Stopped 2 done") == 0);
    CHECK(z52_safe_wipe_can_clear(0u) == 0);
    return 0;
}

static int test_recording_abort(void) {
    setup_four_media();
    CHECK(z52_safe_wipe_action_scan() == Z52_COMMIT_OK);
    g_unlinks = 0;
    g_record_after = 1;
    CHECK(z52_safe_wipe_action_clear_a() == Z52_COMMIT_OK);
    z52_safe_wipe_summary_t *a = z52_safe_wipe_summary(0u);
    CHECK(a->state == Z52_SAFE_WIPE_ST_ERROR && a->last_err == Z52_SAFE_WIPE_ERR_RECORDING);
    CHECK(a->last_deleted == 1u && g_unlinks == 1);
    CHECK(!fake_alive("A:\\DCIM\\100NIKON\\DSC_0001.NEF"));
    CHECK(fake_alive("A:\\DCIM\\100NIKON\\DSC_0002.JPG"));
    CHECK(fake_alive("A:\\Z52\\WL.PATCH"));
    /* A rejected clear before the busy state must not delete anything. */
    g_recording = 0;
    CHECK(z52_safe_wipe_action_clear_a() == Z52_COMMIT_ERR_REJECTED);
    CHECK(g_unlinks == 1);
    return 0;
}

static int test_partial_delete_is_not_reported_as_success(void) {
    setup_four_media();
    CHECK(z52_safe_wipe_action_scan() == Z52_COMMIT_OK);
    /* Preflight matches the preview. An unopenable entry appears during the
     * wipe. The four known media files are removed, but the operation must
     * finish as PARTIAL rather than falsely claiming a complete clear. */
    g_corrupt_name_after = 1;
    CHECK(z52_safe_wipe_action_clear_a() == Z52_COMMIT_OK);
    z52_safe_wipe_summary_t *a = z52_safe_wipe_summary(0u);
    CHECK(a->state == Z52_SAFE_WIPE_ST_ERROR && a->last_err == Z52_SAFE_WIPE_ERR_PARTIAL);
    CHECK(a->last_deleted == 4u && a->partial == 1u);
    CHECK(fake_alive("A:\\DCIM\\100NIKON\\KEEP.TXT"));
    CHECK(fake_alive("A:\\Z52\\WL.PATCH"));
    CHECK(g_unlink_outside_dcim == 0 && g_enum_outside_dcim == 0);
    char buf[96];
    CHECK(strcmp(z52_safe_wipe_card_value_a(FW_LANG_EN, buf, sizeof(buf)), "Stopped 4 done") == 0);
    return 0;
}

static int test_stale_preview_refuses_delete(void) {
    setup_four_media();
    CHECK(z52_safe_wipe_action_scan() == Z52_COMMIT_OK);
    /* New media appears after the preview. Clear must refuse before touching
     * anything, because the confirmation's count no longer describes DCIM. */
    add_file("A:\\DCIM\\100NIKON\\NEW.JPG", 500ULL, 0u);
    CHECK(z52_safe_wipe_action_clear_a() == Z52_COMMIT_OK);
    z52_safe_wipe_summary_t *a = z52_safe_wipe_summary(0u);
    CHECK(a->state == Z52_SAFE_WIPE_ST_ERROR && a->last_err == Z52_SAFE_WIPE_ERR_STALE);
    CHECK(a->last_deleted == 0u && g_unlinks == 0);
    CHECK(fake_alive("A:\\DCIM\\100NIKON\\DSC_0001.NEF"));
    CHECK(fake_alive("A:\\DCIM\\100NIKON\\DSC_0004.MP4"));
    CHECK(fake_alive("A:\\DCIM\\100NIKON\\NEW.JPG"));
    CHECK(fake_alive("A:\\DCIM\\100NIKON\\KEEP.TXT"));
    CHECK(fake_alive("A:\\Z52\\WL.PATCH"));
    CHECK(z52_safe_wipe_can_clear(0u) == 0);
    char buf[96];
    CHECK(strcmp(z52_safe_wipe_card_value_a(FW_LANG_ZH, buf, sizeof(buf)), "请重扫") == 0);
    /* A fresh preview sees all five files and allows the deliberate clear. */
    CHECK(z52_safe_wipe_action_scan() == Z52_COMMIT_OK);
    CHECK(a->state == Z52_SAFE_WIPE_ST_OK && a->files == 5u);
    CHECK(z52_safe_wipe_action_clear_a() == Z52_COMMIT_OK);
    CHECK(a->last_deleted == 5u && a->last_err == Z52_SAFE_WIPE_OK);
    CHECK(fake_alive("A:\\DCIM\\100NIKON\\KEEP.TXT"));
    CHECK(fake_alive("A:\\Z52\\WL.PATCH"));
    return 0;
}

static int test_leaving_menu_aborts_next_unlink(void) {
    setup_four_media();
    CHECK(z52_safe_wipe_action_scan() == Z52_COMMIT_OK);
    g_unlinks = 0;
    g_leave_menu_after = 1;
    CHECK(z52_safe_wipe_action_clear_a() == Z52_COMMIT_OK);
    z52_safe_wipe_summary_t *a = z52_safe_wipe_summary(0u);
    CHECK(a->state == Z52_SAFE_WIPE_ST_ERROR && a->last_err == Z52_SAFE_WIPE_ERR_LEFT_MENU);
    CHECK(a->last_deleted == 1u && g_unlinks == 1);
    CHECK(!fake_alive("A:\\DCIM\\100NIKON\\DSC_0001.NEF"));
    CHECK(fake_alive("A:\\DCIM\\100NIKON\\DSC_0002.JPG"));
    CHECK(fake_alive("A:\\DCIM\\100NIKON\\DSC_0003.MOV"));
    CHECK(fake_alive("A:\\DCIM\\100NIKON\\KEEP.TXT"));
    CHECK(fake_alive("A:\\Z52\\WL.PATCH"));
    CHECK(g_unlink_outside_dcim == 0 && g_enum_outside_dcim == 0);
    return 0;
}

static int test_empty_unmounted_and_partial(void) {
    fake_reset();
    g_gen_a = 3u;
    g_gen_b = 0u;
    fake_add("A:\\DCIM", 0x10u, 0, 0);
    CHECK(z52_safe_wipe_action_scan() == Z52_COMMIT_OK);
    z52_safe_wipe_summary_t *a = z52_safe_wipe_summary(0u);
    z52_safe_wipe_summary_t *b = z52_safe_wipe_summary(1u);
    CHECK(a->state == Z52_SAFE_WIPE_ST_OK && a->files == 0u && a->partial == 0u);
    CHECK(b->state == Z52_SAFE_WIPE_ST_UNMOUNTED);
    CHECK(z52_safe_wipe_clear_a_disabled() == 1u && z52_safe_wipe_clear_b_disabled() == 1u);
    char buf[96];
    CHECK(strcmp(z52_safe_wipe_card_value_a(FW_LANG_ZH, buf, sizeof(buf)), "无照片视频") == 0);
    CHECK(strcmp(z52_safe_wipe_card_value_b(FW_LANG_ZH, buf, sizeof(buf)), "未插卡") == 0);
    CHECK(strcmp(z52_safe_wipe_card_value_a(FW_LANG_EN, buf, sizeof(buf)), "Empty") == 0);
    CHECK(strcmp(z52_safe_wipe_card_value_b(FW_LANG_EN, buf, sizeof(buf)), "No card") == 0);

    fake_reset();
    g_gen_a = 3u;
    g_gen_b = 0u;
    fake_add("A:\\DCIM", 0x10u, 0, 0);
    fake_add("A:\\DCIM\\100NIKON", 0x10u, 0, 0);
    add_file("A:\\DCIM\\100NIKON\\GOOD.JPG", 10ULL, 0u);
    add_file("A:\\DCIM\\100NIKON\\BAD.NEF", 20ULL, FAKE_FLAG_BAD_LFN);
    add_file("A:\\Z52\\WL.PATCH", 691568ULL, 0u);
    CHECK(z52_safe_wipe_action_scan() == Z52_COMMIT_OK);
    a = z52_safe_wipe_summary(0u);
    CHECK(a->state == Z52_SAFE_WIPE_ST_OK && a->files == 1u && a->partial == 1u);
    CHECK(z52_safe_wipe_can_clear(0u) == 0);
    CHECK(z52_safe_wipe_action_clear_a() == Z52_COMMIT_ERR_REJECTED);
    CHECK(g_unlinks == 0 && fake_alive("A:\\DCIM\\100NIKON\\BAD.NEF"));
    CHECK(strstr(z52_safe_wipe_card_value_a(FW_LANG_ZH, buf, sizeof(buf)), "部分") != NULL);
    return 0;
}

static int test_preview_and_protected_files(void) {
    const char *orig = "A:\\DCIM\\100NIKON\\DSC_0001.NEF";
    const char *fresh = "A:\\DCIM\\100NIKON\\DSC_8888.JPG";
    setup_four_media();
    CHECK(z52_safe_wipe_action_scan() == 0);
    fake_find(orig)->alive = 0;
    add_file(fresh, 100, 0);
    CHECK(z52_safe_wipe_action_clear_a() == 0);
    CHECK(!g_unlinks && fake_alive(fresh));
    CHECK(z52_safe_wipe_summary(0)->last_err == Z52_SAFE_WIPE_ERR_STALE);

    setup_four_media();
    CHECK(z52_safe_wipe_action_scan() == 0);
    inject_photo = 1;
    CHECK(z52_safe_wipe_action_clear_a() == 0);
    CHECK(g_unlinks == 4 && fake_alive(fresh));
    CHECK(z52_safe_wipe_summary(0)->last_err == Z52_SAFE_WIPE_ERR_PARTIAL);
    CHECK(!z52_safe_wipe_can_clear(0));
    for (unsigned attr = 1; attr <= 4; attr *= 2) {
        setup_four_media();
        fake_find(orig)->attr |= attr;
        fake_add("A:\\DCIM\\HOLD", 0x10 | attr, 0, 0);
        add_file("A:\\DCIM\\HOLD\\KEEP.JPG", 200, 0);
        add_file("A:\\DCIM\\._DSC.JPG", 100, 0);
        CHECK(z52_safe_wipe_action_scan() == 0);
        CHECK(z52_safe_wipe_summary(0)->files == 3);
        CHECK(z52_safe_wipe_action_clear_a() == 0);
        CHECK(g_unlinks == 3 && !protected_attempts && fake_alive(orig));
        CHECK(fake_alive("A:\\DCIM\\HOLD\\KEEP.JPG") && fake_alive("A:\\DCIM\\._DSC.JPG"));
    }
    return 0;
}

static int test_revalidation_and_cancellation(void) {
    /* Force changes between stat and unlink, even without a new mount. */
    for (int trap = 1; trap <= 8; ++trap) {
        setup_four_media();
        CHECK(z52_safe_wipe_action_scan() == 0);
        stat_trap = trap;
        CHECK(z52_safe_wipe_action_clear_a() == 0);
        CHECK(!g_unlinks && z52_safe_wipe_summary(0)->state == Z52_SAFE_WIPE_ST_ERROR);
        CHECK(!z52_safe_wipe_can_clear(0));
    }
    for (int fault = 1; fault <= 5; ++fault) {
        setup_four_media();
        CHECK(z52_safe_wipe_action_scan() == 0);
        if (fault == 1) g_disp_state = 1;
        if (fault == 2) ++sw_host_stack.session_gen;
        if (fault == 3) change_cid = -1;
        if (fault == 4) change_cid = 1;
        if (fault == 5) g_still_busy = 1;
        CHECK(z52_safe_wipe_action_clear_a() == Z52_COMMIT_ERR_REJECTED && !g_unlinks);
    }
    setup_four_media();
    CHECK(z52_safe_wipe_action_scan() == 0);
    g_auto_worker = 0;
    CHECK(z52_safe_wipe_action_clear_a() == 0);
    CHECK(z52_safe_wipe_start_scan() == Z52_SAFE_WIPE_ERR_BUSY);
    CHECK(z52_safe_wipe_action_clear_a() == Z52_COMMIT_ERR_REJECTED);
    ++sw_host_stack.session_gen;
    z52_safe_wipe_service_once();
    z52_safe_wipe_service_once();
    CHECK(!g_unlinks && !z52_safe_wipe_is_busy());
    CHECK(z52_safe_wipe_summary(0)->last_err == Z52_SAFE_WIPE_ERR_LEFT_MENU);
    return 0;
}

static int test_directory_failure_and_capacity(void) {
    for (int fault = 0; fault < 4; ++fault) {
        setup_four_media();
        CHECK(z52_safe_wipe_action_scan() == 0);
        if (fault == 0) dir_fault = 3; /* root at start of apply */
        if (fault == 1) enum_fault = 1;
        if (fault == 2) dir_fault = 4; /* final rescan */
        if (fault == 3) unlink_fault = 2;
        CHECK(z52_safe_wipe_action_clear_a() == 0);
        CHECK(g_unlinks == (fault == 2 ? 4 : fault == 3 ? 1 : 0));
        CHECK(z52_safe_wipe_summary(0)->state == Z52_SAFE_WIPE_ST_ERROR);
        CHECK(!z52_safe_wipe_can_clear(0));
    }
    setup_four_media();
    add_file("A:\\DCIM\\BIG.NEV", 9ULL << 30, 0);
    CHECK(z52_safe_wipe_action_scan() == 0);
    CHECK(z52_safe_wipe_summary(0)->bytes == (9ULL << 30) + 1000);
    CHECK(z52_safe_wipe_action_clear_a() == 0);
    CHECK(z52_safe_wipe_summary(0)->last_bytes == (9ULL << 30) + 1000);
    CHECK(!sw_path_ok('A', "B:\\DCIM\\a.JPG", 13));
    CHECK(!sw_path_ok('A', "A:\\DCIM\\..\\a.JPG", 16));
    CHECK(!sw_path_ok('A', "A:\\DCIM\\a.TXT", 13));
    setup_four_media();
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    ram->cb.list = &ram->lists[0];
    strcpy(ram->cb.dir, "A:\\DCIM");
    ram->cb.offset = Z52_SAFE_WIPE_LIST_BYTES - 1;
    uint8_t raw[0x220] = {0};
    CHECK(sw_record(&ram->cb, "ABC.JPG", raw) == Z52_SAFE_WIPE_ERR_LIMIT);
    CHECK(!ram->lists[0].used && !g_unlinks);
    return 0;
}

static int test_scan_resilience_and_optional_cid(void) {
    /* Real menu layouts can report disp state 3 while remaining in a menu.
     * It is still a valid guarded page; only active playback/live view is
     * outside the protected transaction. */
    setup_four_media();
    g_disp_state = 3;
    CHECK(z52_safe_wipe_action_scan() == 0);
    CHECK(z52_safe_wipe_summary(0)->state == Z52_SAFE_WIPE_ST_OK);
    CHECK(z52_safe_wipe_summary(0)->files == 4u);
    CHECK(z52_safe_wipe_can_clear(0u) == 1);
    CHECK(z52_safe_wipe_action_clear_a() == 0);
    CHECK(z52_safe_wipe_summary(0)->last_deleted == 4u);

    /* A read-only preview is allowed to finish after leaving its page.
     * Its session token is stale, so the count remains visible but Delete
     * stays disabled and the UI asks for a rescan. */
    setup_four_media();
    g_auto_worker = 0;
    CHECK(z52_safe_wipe_start_scan() == 0);
    ++sw_host_stack.session_gen;
    z52_safe_wipe_service_once();
    CHECK(z52_safe_wipe_summary(0)->state == Z52_SAFE_WIPE_ST_OK);
    CHECK(z52_safe_wipe_summary(0)->files == 4u);
    CHECK(!z52_safe_wipe_current(0u) && !z52_safe_wipe_can_clear(0u));
    char text[96];
    CHECK(strcmp(z52_safe_wipe_card_value_a(FW_LANG_ZH, text, sizeof(text)), "请重扫") == 0);

    /* Some cards/controllers cannot expose hardware CID. Mount generation
     * still protects the transaction when CID was unavailable from preview. */
    fake_reset();
    g_gen_a = 3u;
    g_gen_b = 5u;
    cid_fail_drive = 'B';
    fake_add("B:\\DCIM", 0x10u, 0, 0);
    fake_add("B:\\DCIM\\100NIKON", 0x10u, 0, 0);
    add_file("B:\\DCIM\\100NIKON\\B.JPG", 123ULL, 0u);
    CHECK(z52_safe_wipe_action_scan() == 0);
    z52_safe_wipe_summary_t *b = z52_safe_wipe_summary(1u);
    CHECK(b->state == Z52_SAFE_WIPE_ST_OK && b->files == 1u && b->bytes == 123ULL);
    CHECK(!z52_safe_wipe_ram()->lists[1].cid_valid);
    CHECK(z52_safe_wipe_can_clear(1u) == 1);
    CHECK(z52_safe_wipe_action_clear_b() == 0);
    CHECK(b->last_deleted == 1u && b->last_err == Z52_SAFE_WIPE_OK);
    return 0;
}

static int test_native_enum_end_status(void) {
    /* Physical firmware ends a complete fw_fs_enum_dir at 0x80000030.
     * Scanning must treat it as complete and count the entire directory,
     * while a different negative status still fails closed. */
    setup_four_media();
    g_native_enum_eof = 0x80000030u;
    CHECK(z52_safe_wipe_action_scan() == 0);
    CHECK(z52_safe_wipe_summary(0)->state == Z52_SAFE_WIPE_ST_OK);
    CHECK(z52_safe_wipe_summary(0)->files == 4u);
    CHECK(z52_safe_wipe_can_clear(0u) == 1);
    CHECK(z52_safe_wipe_action_clear_a() == 0);
    CHECK(z52_safe_wipe_summary(0)->last_deleted == 4u);
    CHECK(z52_safe_wipe_summary(0)->last_err == Z52_SAFE_WIPE_OK);

    setup_four_media();
    g_native_enum_eof = 0x80000031u;
    CHECK(z52_safe_wipe_action_scan() == 0);
    CHECK(z52_safe_wipe_summary(0)->state == Z52_SAFE_WIPE_ST_ERROR);
    CHECK(z52_safe_wipe_summary(0)->last_err == Z52_SAFE_WIPE_ERR_IO);
    CHECK(!z52_safe_wipe_can_clear(0u));
    return 0;
}

int main(void) {
    if (test_basic_boundary_and_clear() != 0) return 1;
    if (test_mount_generation_abort() != 0) return 2;
    if (test_recording_abort() != 0) return 3;
    if (test_partial_delete_is_not_reported_as_success() != 0) return 4;
    if (test_stale_preview_refuses_delete() != 0) return 5;
    if (test_leaving_menu_aborts_next_unlink() != 0) return 6;
    if (test_empty_unmounted_and_partial() != 0) return 7;
    if (test_preview_and_protected_files() != 0) return 8;
    if (test_revalidation_and_cancellation() != 0) return 9;
    if (test_directory_failure_and_capacity() != 0) return 10;
    if (test_scan_resilience_and_optional_cid() != 0) return 11;
    if (test_native_enum_end_status() != 0) return 12;
    printf("safe_wipe host tests OK\n");
    return 0;
}
""",
            include_dirs=(FEAT_DIR,),
            ram_slots=r"""
#include <stdint.h>
extern uint8_t g_safe_wipe_ram_buf[798720];
#define Z52_RAM_SAFE_WIPE_VA ((uint64_t)(uintptr_t)g_safe_wipe_ram_buf)
#define Z52_RAM_SAFE_WIPE_SIZE 798720u
""",
            extra_flags=(
                "-Wall", "-Wextra", "-Werror",
                "-DZ52_SW_HOST_TEST", "-DZ52_RTOS_HOST_HOOKS",
                "-DZ52_CAM_STATE_HOST_HOOKS",
                "-DZ52_MEM_HOST_TIMER_HOOKS",
                "-DZ52_I18N_HOST_TEST",
            ),
            exe_name="test_safe_wipe_host",
        )


if __name__ == "__main__":
    unittest.main()
