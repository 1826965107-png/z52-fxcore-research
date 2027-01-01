"""Host unit & C runtime tests for declarative widgets, bilingual i18n, and ViewStack v4 rendering."""
from __future__ import annotations

import shutil
import tempfile
import unittest
from pathlib import Path

from features import REGISTRY
from tests.helpers import compile_and_run_host_c
from z52patch.image import ROOT
from z52patch.menu_gen import allocate_menu_items
from z52patch.ui_schema import (
    PageSpec,
    PanelRowSpec,
    PanelWidget,
    Text,
    ToggleWidget,
    analyze_page_tree,
    target_face2_glyphs,
)


class TestUiSchemaAndBilingualValidation(unittest.TestCase):
    def test_all_registered_features_use_declarative_pagespec_and_valid_bilingual_text(self) -> None:
        all_specs: list[PageSpec] = []
        owners: list[str] = []
        for name, feat_cls in REGISTRY.items():
            feat = feat_cls()
            for spec in feat.menu_items():
                self.assertIsInstance(
                    spec, PageSpec, f"Feature '{name}' menu item '{spec.id}' must be migrated to PageSpec"
                )
                all_specs.append(spec)
                owners.append(name)

        self.assertEqual(len([s for s in all_specs if s.id != "desqueeze"]), 13)
        self.assertEqual(owners.count("desqueeze"), 1)
        alloc = allocate_menu_items(all_specs, feature_owners=owners)
        self.assertEqual(len(alloc), 14)
        self.assertEqual(len({a["id"] for a in alloc}), 14)
        self.assertIn("desqueeze", {a["id"] for a in alloc})
        self.assertIn("safe_wipe", {a["id"] for a in alloc})
        for removed in ("photo_lut_strength", "photo_lut_mgr", "log_lut_mgr", "shutter_sound_mgr"):
            self.assertNotIn(removed, {a["id"] for a in alloc})

        for a in alloc:
            self.assertTrue(a["title"])
            self.assertTrue(a["title_zh"])

    def test_schema_rejects_invalid_bilingual_text_and_duplicate_ids(self) -> None:
        with self.assertRaises(ValueError):
            Text("", "English")
        with self.assertRaises(ValueError):
            Text("中文", "")
        with self.assertRaises(ValueError):
            Text("A" * 25, "OK")
        with self.assertRaises(ValueError):
            Text("OK", "B" * 25)
        import dataclasses
        from z52patch.target import Z52_C120_PROFILE

        if target_face2_glyphs(Z52_C120_PROFILE) is not None:
            bad_zh_spec = PageSpec(
                id="bad_zh",
                title=Text("伪色", "False color"),  # '伪' is missing from C1.20 face[2]
                widget=ToggleWidget((Text("关闭", "OFF"), Text("开启", "ON")), "g", "p"),
            )
            with self.assertRaises(ValueError):
                analyze_page_tree(bad_zh_spec, target=Z52_C120_PROFILE)
            bad_ascii_in_zh_spec = PageSpec(
                id="bad_ascii_zh",
                title=Text("类型 < 关 >", "Type < OFF >"),  # '<' is missing from C1.20 face[2]
                widget=ToggleWidget((Text("关闭", "OFF"), Text("开启", "ON")), "g", "p"),
            )
            with self.assertRaises(ValueError):
                analyze_page_tree(bad_ascii_in_zh_spec, target=Z52_C120_PROFILE)

        sim_target = dataclasses.replace(
            Z52_C120_PROFILE,
            id="sim_wide_font",
            flashable=False,
            budgets=dataclasses.replace(Z52_C120_PROFILE.budgets, face2_va=0, face2_size=0),
        )
        analyze_page_tree(
            PageSpec(
                id="sim_zh",
                title=Text("伪色", "False color"),
                widget=ToggleWidget((Text("关闭", "OFF"), Text("开启", "ON")), "g", "p"),
            ),
            target=sim_target,
        )
        v2 = (Text("关", "OFF"), Text("开", "ON"))
        with self.assertRaises(ValueError):
            PanelWidget(
                rows=(
                    PanelRowSpec("dup", Text("类型", "Type"), v2, "g0", "s0"),
                    PanelRowSpec("dup", Text("强度", "Strength"), v2, "g1", "s1"),
                ),
                get_fn="g",
                get_short_label_fn="sl",
            )
        with self.assertRaises(ValueError):
            PanelRowSpec("bad_kind", Text("强度", "Strength"), v2, "g0", "s0", kind="bogus")
        with self.assertRaises(ValueError):
            PanelRowSpec("too_few", Text("强度", "Strength"), (Text("关", "OFF"),), "g0", "s0")
        p1 = PageSpec(
            id="dup_page",
            title=Text("测试", "Test"),
            widget=ToggleWidget((Text("关闭", "OFF"), Text("开启", "ON")), "g", "p"),
            target="video",
            after_stock_row=7,
        )
        with self.assertRaises(ValueError):
            allocate_menu_items([p1, p1])


class TestWidgetsAndI18nHostRuntime(unittest.TestCase):
    @unittest.skipUnless(shutil.which("clang"), "Host clang required")
    def test_choice_panel_list_asset_mgr_and_utf8_ellipsis_runtime(self) -> None:
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern uint8_t g_ui_ram_buf[0x4000];
uint8_t g_ui_ram_buf[0x4000] __attribute__((aligned(16)));
uint32_t g_rec_active_word = 0u;
static uint8_t g_ui_pool_buf[65536] __attribute__((aligned(64)));

static uint32_t g_lang = 1u; /* 1=EN, 8=ZH */
uint32_t z52_ui_effective_lang(void) { return g_lang; }

#include "z52_widgets.h"
#include "z52_asset_svc.h"

/* Stubs for FS & Browse I/O used by FilePicker & AssetManagerWidget */
static uint32_t g_mock_mount_gen = 1u;
int z52_fs_is_mounted(void) { return (g_mock_mount_gen & 1u) != 0u; }
uint32_t z52_fs_mount_gen(char drive) { (void)drive; return g_mock_mount_gen; }
int32_t z52_fs_mkdir_p(const char *p, char d) { (void)p; (void)d; return 0; }
static uint32_t mock_bio_drive_count(void *u) { (void)u; return 1u; }
static char mock_bio_drive_at(void *u, uint32_t i) { (void)u; return (i == 0u) ? 'A' : '\0'; }
static uint32_t mock_bio_mount_gen(void *u, char d) { (void)u; return (d == 'A') ? g_mock_mount_gen : 0u; }
static int mock_bio_read_cid(void *u, char d, uint8_t cid[16]) { (void)u; (void)d; memset(cid, 0x22, 16u); return 1; }
static int mock_bio_is_rec(void *u) { (void)u; return 0; }
static int mock_bio_dir_exists(void *u, char d, uint32_t g, const char *rel) { (void)u; (void)d; (void)g; (void)rel; return 1; }
static int32_t mock_bio_enum_dir(void *u, char d, uint32_t g, const char *rel, z52_browse_emit_fn_t emit, void *ectx) {
    (void)u; (void)d; (void)g;
    if (rel && strstr(rel, "PRESETS") != NULL) {
        z52_browse_raw_entry_t e0 = { "alpha_q_very_long_lut_filename_v1.cfg", "ALPHA1.CFG", 512u, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t e1 = { "beta_warm_2383.cfg", "BETA.CFG", 512u, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t e2 = { "gamma_bw.cfg", "GAMMA.CFG", 512u, 0u, 0u, 1u, 0u };
        emit(ectx, &e0); emit(ectx, &e1); emit(ectx, &e2);
    } else {
        z52_browse_raw_entry_t e0 = { "alpha_q_very_long_lut_filename_v1.cube", "ALPHA1.CUB", 512u, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t e1 = { "beta_warm_2383.cube", "BETA.CUB", 512u, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t e2 = { "gamma_bw.cube", "GAMMA.CUB", 512u, 0u, 0u, 1u, 0u };
        emit(ectx, &e0); emit(ectx, &e1); emit(ectx, &e2);
    }
    return Z52_ASSET_OK;
}
static const z52_browse_io_t k_mock_browse_io = {
    .drive_count  = mock_bio_drive_count,
    .drive_at     = mock_bio_drive_at,
    .mount_gen    = mock_bio_mount_gen,
    .read_cid     = mock_bio_read_cid,
    .is_recording = mock_bio_is_rec,
    .dir_exists   = mock_bio_dir_exists,
    .enum_dir     = mock_bio_enum_dir,
};
int32_t z52_fs_list_dir(
    const char *dir, const char *ext, z52_fs_dir_item_t *out, uint32_t max_items, uint32_t *out_cnt, char *out_drive) {
    (void)dir; (void)ext; (void)out; (void)max_items;
    *out_cnt = 0u;
    *out_drive = 'A';
    return 0;
}

/* Mock Choice */
static uint32_t g_choice_val = 0u;
static uint32_t g_choice_picks = 0u;
static uint32_t mock_choice_get(void) { return g_choice_val; }
static int mock_choice_pick(uint32_t v) { g_choice_val = v; g_choice_picks++; return 0; }

static const z52_bilingual_text_t k_choice_opts[3] = {
    {"关闭", "OFF"}, {"ARRI IRE", "ARRI IRE"}, {"SmallHD IRE", "SmallHD IRE"}
};
static const z52_bilingual_text_t k_choice_shorts[3] = {
    {"关", "OFF"}, {"ARRI", "ARRI"}, {"SmHD", "SmHD"}
};
static const z52_widget_choice_t k_choice_w = {
    {"曝光色彩", "False color"}, k_choice_opts, k_choice_shorts, 3u, mock_choice_get, mock_choice_pick, NULL, {NULL, NULL}
};
static const z52_page_binding_t k_choice_bind = {
    &k_z52_widget_choice_page.base, &k_choice_w, 1u, 1u, Z52_NAV_CLOSE, 0u, 0u
};

/* Mock Panel composed of 4 declarative Row Controls (Radio + Stepper with disabled guard + Toggle + Subpage) */
static uint32_t g_panel_type = 1u;
static int32_t g_panel_val = 1;
static uint32_t g_panel_tog = 0u;
static uint8_t g_panel_row1_disabled = 0u;
static uint32_t mock_panel_type_get(void) { return g_panel_type; }
static int mock_panel_type_set(uint32_t v) { g_panel_type = v; return 0; }
static uint32_t mock_panel_val_get(void) { return (uint32_t)g_panel_val; }
static int mock_panel_val_set(uint32_t v) { g_panel_val = (int32_t)v; return 0; }
static uint32_t mock_panel_tog_get(void) { return g_panel_tog; }
static int mock_panel_tog_set(uint32_t v) { g_panel_tog = v ? 1u : 0u; return 0; }
static uint8_t mock_panel_row1_is_disabled(void) { return g_panel_row1_disabled; }
static const char *mock_panel_short(uint32_t v) { (void)v; return "W 1/2"; }
static const z52_bilingual_text_t k_panel_type_vals[3] = {
    {"关", "OFF"}, {"白柔", "White"}, {"黑柔", "Black"}
};
static const z52_bilingual_text_t k_panel_str_vals[3] = {
    {"1/4", "1/4"}, {"1/2", "1/2"}, {"1", "1"}
};
static const char *mock_panel_sub_val(uint32_t lang, char *buf, uint32_t cap) {
    (void)buf; (void)cap;
    return (lang == FW_LANG_ZH) ? "内置" : "Stock";
}
static const z52_widget_page_t k_mock_sub_page = {
    .base = {
        .flags = 0u,
        .viewport_rows = 6u,
    },
    .build_snapshot = NULL,
};
static const z52_page_binding_t k_mock_sub_bind = {
    &k_mock_sub_page.base, NULL, 2u, 99u, Z52_NAV_POP, 0u, 0u
};
static const z52_panel_row_desc_t k_panel_rows[4] = {
    {
        .row_id = 1u, .label = {"类型", "Type"}, .value_labels = k_panel_type_vals,
        .kind = Z52_PANEL_ROW_RADIO, .count = 3u,
        .get_val = mock_panel_type_get, .set_val = mock_panel_type_set,
    },
    {
        .row_id = 2u, .label = {"强度", "Strength"}, .value_labels = k_panel_str_vals,
        .kind = Z52_PANEL_ROW_STEPPER, .count = 3u,
        .get_val = mock_panel_val_get, .set_val = mock_panel_val_set,
        .is_disabled = mock_panel_row1_is_disabled,
    },
    {
        .row_id = 3u, .label = {"启用预览", "Preview"}, .value_labels = NULL,
        .kind = Z52_PANEL_ROW_TOGGLE, .count = 2u,
        .get_val = mock_panel_tog_get, .set_val = mock_panel_tog_set,
    },
    {
        .row_id = 4u, .label = {"子页", "Subpage"}, .value_labels = NULL,
        .kind = Z52_PANEL_ROW_SUBPAGE, .count = 0u,
        .get_value_label = mock_panel_sub_val, .sub_binding = &k_mock_sub_bind,
    },
};
static uint32_t g_panel_exit_calls = 0u;
static void mock_panel_exit(void) { g_panel_exit_calls++; }
static const z52_widget_panel_t k_panel_w = {
    .title = {"柔光滤镜", "Mist filter"},
    .rows = k_panel_rows,
    .row_count = 4u,
    .get_value = mock_panel_val_get,
    .get_short_label = mock_panel_short,
    .on_exit = mock_panel_exit,
};
static const z52_page_binding_t k_panel_bind = {
    &k_z52_widget_panel_page.base, &k_panel_w, 2u, 10u, Z52_NAV_STAY, 0u, 0u
};

/* Mock standalone FilePicker (independent of AssetManager) */
static uint32_t g_fp_picked_cnt = 0u;
static char g_fp_picked_name[32] = {0};
static z52_view_result_t mock_fp_picked(
    uint32_t idx, const z52_file_ref_t *ref, const void *user_ctx) {
    (void)idx; (void)user_ctx;
    g_fp_picked_cnt++;
    if (ref) z52_ui_strlcpy(g_fp_picked_name, ref->display_name, sizeof(g_fp_picked_name));
    z52_view_result_t r = {0};
    r.op = Z52_VIEW_RES_POP;
    r.dirty_mask = Z52_VIEW_DIRTY_FULL;
    return r;
}
static const z52_widget_file_picker_t k_fp_w = {
    .title = {"选择配置", "Pick preset"},
    .dir = "PRESETS",
    .ext_filter = ".cfg",
    .on_file_picked = mock_fp_picked,
    .user_ctx = NULL,
    .browse_io = &k_mock_browse_io,
};
static const z52_page_binding_t k_fp_bind = {
    &k_z52_widget_file_picker_page.base, &k_fp_w, 2u, 20u, Z52_NAV_POP,
    Z52_BIND_F_CARD_BOUND | Z52_BIND_F_USES_UI_POOL, 0u
};

/* Mock Multi-Layer AssetManager */
static uint8_t g_slot_occ[17] = {0};
static uint32_t g_import_calls = 0u;
static uint32_t g_delete_calls = 0u;
static int mock_am_info(
    uint32_t s, char drive, char *buf, uint32_t cap, uint32_t *crc_out, uint32_t *sz_out) {
    (void)drive;
    if (crc_out) *crc_out = g_slot_occ[s] ? (0x1000u + s) : 0u;
    if (sz_out) *sz_out = g_slot_occ[s] ? 3264u : 0u;
    if (!g_slot_occ[s]) return 0;
    if (buf && cap > 0u) z52_ui_strlcpy(buf, "ExistingLUT", cap);
    return 1;
}
static int32_t mock_am_import(
    const z52_file_ref_t *ref, const z52_slot_ref_t *sref, uint32_t opt) {
    (void)ref; (void)opt;
    g_slot_occ[sref->slot] = 1u;
    g_import_calls++;
    return 0;
}
static int32_t mock_am_delete(const z52_slot_ref_t *sref) {
    g_slot_occ[sref->slot] = 0u;
    g_delete_calls++;
    return 0;
}
static const z52_import_option_t k_am_opts[2] = {
    {"N-Log", 0u, "N-Log"},
    {"S-Log3", 1u, "S-Log3"},
};
static const z52_asset_mgr_desc_t k_am_desc = {
    .asset_class = Z52_ASSET_CLASS_PHOTO_LUT,
    .import_dir = "IMPORT\\PHOTO",
    .ext_filter = ".cube",
    .slot_min = 1u,
    .slot_max = 16u,
    .get_slot_info = mock_am_info,
    .import_file = mock_am_import,
    .delete_slot = mock_am_delete,
    .option_title = "Source Log",
    .option_title_zh = "源 Log",
    .options = k_am_opts,
    .option_count = 2u,
};
static const z52_widget_asset_mgr_t k_am_w = {
    {"导入照片 LUT", "Import Photo LUT"}, &k_am_desc, &k_mock_browse_io
};
static const z52_page_binding_t k_am_bind = {
    &k_z52_widget_am_home_page.base, &k_am_w, 3u, 30u, Z52_NAV_STAY,
    Z52_BIND_F_CARD_BOUND | Z52_BIND_F_USES_UI_POOL, 0u
};

static int send_evt(z52_view_stack_t *vs, uint32_t fw_evt, int16_t delta) {
    const z52_view_frame_t *top = z52_view_current(vs);
    assert(top != NULL);
    z52_ui_action_t act;
    assert(z52_view_normalize_fw_event(fw_evt, delta, vs->domain, vs->session_gen, top->page_gen, vs->bound_mount_gen, &act));
    return z52_view_dispatch_event(vs, &act, vs->bound_mount_gen);
}

int main(void) {
    z52_ui_mem_t *mem = z52_ui_mem();
    z52_ui_mem_init(mem, g_ui_pool_buf, 32768u, 16384u, 16384u);

    z52_view_stack_t *vs = z52_ui_view_stack();
    z52_ui_view_snapshot_t snap;
    char buf[64];

    /* 1. ChoiceWidget EN + ZH snapshot & single commit (Z52_NAV_CLOSE closes stack) */
    z52_view_stack_init(vs, 1u, 'A', 1u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_choice_bind, 0u) == Z52_VIEW_OK);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert(strcmp(snap.title, "False color") == 0);
    assert(snap.row_count == 3u && snap.checked_row == 0);
    assert((snap.input_caps & Z52_UI_CAP_STAY_ON_PICK) != 0u);
    assert(strcmp(z52_widget_choice_parent_value(&k_choice_w, FW_LANG_ZH, buf, sizeof(buf)), "关") == 0);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
    assert(strcmp(snap.title, "曝光色彩") == 0);
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 0u, FW_LANG_ZH, buf, sizeof(buf), snap.row_cfg), "关闭") == 0);
    vs->frames[0].row = 2u;
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CLOSED);
    assert(g_choice_val == 2u && g_choice_picks == 1u && vs->depth == 0u);

    /* 2. PanelWidget v4 staged-edit protocol: dial 1st-click enters edit + steps 1 unit (0 premature commits) */
    z52_view_stack_init(vs, 0u, 'A', 1u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_panel_bind, 0u) == Z52_VIEW_OK);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert((snap.input_caps & (Z52_UI_CAP_STAY_ON_PICK | Z52_UI_CAP_DIAL | Z52_UI_CAP_EDIT)) ==
           (Z52_UI_CAP_STAY_ON_PICK | Z52_UI_CAP_DIAL | Z52_UI_CAP_EDIT));
    assert(strcmp(snap.subtitle, "L Back  [OK] Edit") == 0);
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 0u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "Type") == 0);
    assert(strcmp(snap.format_row_value(vs, z52_view_current(vs), 0u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "White") == 0);
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 1u, FW_LANG_ZH, buf, sizeof(buf), snap.row_cfg), "强度") == 0);
    assert(strcmp(snap.format_row_value(vs, z52_view_current(vs), 1u, FW_LANG_ZH, buf, sizeof(buf), snap.row_cfg), "1/2") == 0);

    /* Browse-mode dial 1st click enters staged edit + steps +1 (staged=2, g_panel_val still 1 = 0 writes!) */
    vs->frames[0].row = 1u;
    assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_R, 1) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && vs->edit.staged_val == 2 && g_panel_val == 1);
    /* Sub-dial left steps back to 1 (dirty=0), BACK cancels cleanly with 0 commits */
    assert(send_evt(vs, Z52_FW_EVT_SUB_DIAL_L, 1) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.staged_val == 1 && vs->edit.dirty == 0u);
    assert(send_evt(vs, Z52_FW_EVT_BACK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && g_panel_val == 1);

    /* OK enters active edit mode: edit bar arrows, other rows dimmed, footer updates */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && vs->edit.target_row == 1u && vs->edit.staged_val == 1);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
    assert(strcmp(snap.subtitle, "←→调节 [OK]存 [MENU]取消") == 0);
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 1u, FW_LANG_ZH, buf, sizeof(buf), snap.row_cfg), "强度") == 0);
    assert(strcmp(snap.format_row_value(vs, z52_view_current(vs), 1u, FW_LANG_ZH, buf, sizeof(buf), snap.row_cfg), "1/2") == 0);
    assert(snap.is_row_disabled(0u, snap.row_cfg) == 1u && snap.is_row_disabled(1u, snap.row_cfg) == 0u);
    {
        z52_ui_control_t ectrl = {0};
        assert(snap.get_row_control(1u, snap.row_cfg, &ectrl) == 1u &&
               ectrl.kind == Z52_UI_CTRL_SEGMENTS && ectrl.value == 2 &&
               (ectrl.flags & Z52_UI_CTRL_F_EDITING) != 0u &&
               (ectrl.flags & Z52_UI_CTRL_F_DISABLED) == 0u);
        assert(snap.get_row_control(0u, snap.row_cfg, &ectrl) == 1u &&
               (ectrl.flags & Z52_UI_CTRL_F_DISABLED) != 0u);
    }
    /* RIGHT increments staged_val (updates live display without premature commit); OK commits once -> browse mode */
    assert(send_evt(vs, Z52_FW_EVT_RIGHT, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.staged_val == 2 && g_panel_val == 1);
    assert(strcmp(snap.format_row_value(vs, z52_view_current(vs), 1u, FW_LANG_ZH, buf, sizeof(buf), snap.row_cfg), "1") == 0);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && g_panel_val == 2);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
    assert(strcmp(snap.subtitle, "← 返回  [OK] 编辑") == 0);
    assert(snap.is_row_disabled(0u, snap.row_cfg) == 0u);
    assert(strcmp(snap.format_row_value(vs, z52_view_current(vs), 1u, FW_LANG_ZH, buf, sizeof(buf), snap.row_cfg), "1") == 0);
    g_panel_val = 1;

    /* Dynamic ZH ASCII sanitizer maps all 18 missing face[2] ASCII chars cleanly */
    assert(z52_ui_sanitize_zh_ascii_cp('_') == '-');
    assert(z52_ui_sanitize_zh_ascii_cp('j') == 'J');
    assert(z52_ui_sanitize_zh_ascii_cp('Y') == 'y');
    assert(z52_ui_sanitize_zh_ascii_cp('Q') == '?');
    assert(z52_ui_sanitize_zh_ascii_cp('A') == 'A');
    printf("SANITIZED_ASCII=");
    for (uint32_t c = 0x20u; c <= 0x7Eu; c++) {
        putchar((int)z52_ui_sanitize_zh_ascii_cp(c));
    }
    putchar('\n');

    /* 3. Multi-layer AssetManager ViewStack: Home -> Files -> Options -> Slots -> Confirm -> Cancel -> Back restore */
    g_slot_occ[1] = 1u; /* Pre-occupy S01 to test overwrite confirm */
    z52_ui_ram()->active_lang = FW_LANG_ZH;
    z52_view_stack_init(vs, 0u, 'A', 1u, FW_LANG_ZH);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_am_bind, 0u) == Z52_VIEW_OK);
    assert(vs->depth == 1u);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
    assert(snap.row_count == 2u && (snap.input_caps & Z52_UI_CAP_BACK) == 0u);
    assert(strcmp(snap.title, "导入照片 LUT") == 0);
    assert(strcmp(z52_widget_am_parent_value(&k_am_w, FW_LANG_ZH, buf, sizeof(buf)), "1/16") == 0);

    /* Push Layer 1: FileBrowser */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 2u);
    vs->frames[1].row = 2u; /* gamma_bw.cube */
    /* Push Layer 2: ImportOptions */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 3u);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
    assert(strcmp(snap.title, "源 Log") == 0);
    /* Push Layer 3: TargetSlots (row 0 = S02 + New, row 1 = S01 ExistingLUT) */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 4u);
    vs->frames[3].row = 1u; /* Select occupied S01 */
    /* First OK enters in-place Confirm (depth stays 4, 0 commits!) */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 4u && vs->edit.mode == Z52_VIEW_EDIT_CONFIRM && g_import_calls == 0u);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
    assert(strstr(snap.format_row(vs, z52_view_current(vs), 1u, FW_LANG_ZH, buf, sizeof(buf), snap.row_cfg), "确认覆盖 A 卡 - S01?"));
    /* Left cancels confirm ONLY (stays at depth 4, 0 commits!) */
    assert(send_evt(vs, Z52_FW_EVT_LEFT, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 4u && vs->edit.mode == Z52_VIEW_EDIT_NONE && g_import_calls == 0u);
    /* Left pops TargetSlots -> ImportOptions (depth 3) */
    assert(send_evt(vs, Z52_FW_EVT_LEFT, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 3u);
    /* Left pops ImportOptions -> FileBrowser (depth 2) AND restores exact cursor row=2! */
    assert(send_evt(vs, Z52_FW_EVT_LEFT, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->depth == 2u && z52_view_current(vs)->row == 2u);

    /* Now actually confirm overwrite on S01 -> 1 commit, POP_TO unwinds to Home with bilingual status! */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED); /* -> Options */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED); /* -> Slots */
    vs->frames[3].row = 1u;
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED); /* -> Confirm */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED); /* -> Commit & POP_TO Home */
    assert(g_import_calls == 1u && vs->depth == 1u);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
    assert(strcmp(snap.title, "已保存 A 卡 - S01") == 0);

    /* P0-1 regression: Moving cursor off confirming row (S01 -> S02) then pressing OK MUST drop stale confirm
     * with ZERO commits and NEVER fall through to execute another row! */
    g_slot_occ[1] = 1u;
    g_slot_occ[2] = 1u;
    g_import_calls = 0u;
    z52_view_stack_init(vs, 0u, 'A', g_mock_mount_gen, FW_LANG_ZH);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_am_bind, 0u) == Z52_VIEW_OK);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED); /* Files */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED); /* Options */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED); /* Slots */
    vs->frames[3].row = 1u;
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED); /* Confirm S01 */
    assert(vs->edit.mode == Z52_VIEW_EDIT_CONFIRM && vs->edit.target_slot == 1u);
    vs->frames[3].row = 2u;
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_DROPPED_STALE);
    assert(g_import_calls == 0u && vs->edit.mode == Z52_VIEW_EDIT_NONE);
    /* Re-enter confirm on S02 for the card-swap regression below */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_CONFIRM && vs->edit.target_slot == 2u);

    /* P0-2 regression: Card swap (mount_gen 1 -> 3) drops stale confirm with 0 commits and resets CARD_BOUND stack */
    g_mock_mount_gen = 3u;
    {
        const z52_view_frame_t *top = z52_view_current(vs);
        z52_ui_action_t act;
        assert(z52_view_normalize_fw_event(Z52_FW_EVT_OK, 0, vs->domain, vs->session_gen, top->page_gen, vs->bound_mount_gen, &act));
        assert(z52_view_dispatch_event(vs, &act, z52_fs_mount_gen('A')) == Z52_VIEW_EVT_DROPPED_STALE);
        assert(g_import_calls == 0u && vs->depth == 0u);
    }
    g_mock_mount_gen = 1u;

    /* 4. P1-3 regression: UTF-8 codepoint-safe middle-ellipsis & strlcat in 51 B buffer */
    z52_ui_format_name("中文电影调色_q_超长名称测试2026.cube", buf, 51u, 16u, 1);
    assert(z52_ui_utf8_u16_len(buf) <= 16u && strlen(buf) < 51u);
    assert(strstr(buf, "...") != NULL && strstr(buf, "中文") != NULL && strstr(buf, "2026") != NULL);

    z52_ui_format_name("一二三四五六七八九十甲乙丙丁戊己庚辛壬癸.cube", buf, 51u, 24u, 1);
    assert(strlen(buf) < 51u && strstr(buf, "...") != NULL && strstr(buf, "壬癸") != NULL);

    z52_ui_format_name("一二三四五六七八九十甲乙丙丁戊己庚辛壬癸子丑寅卯辰.cube", buf, 51u, 24u, 1);
    assert(strlen(buf) < 51u && strstr(buf, "...") != NULL && strstr(buf, "卯辰") != NULL);

    z52_ui_strlcpy(buf, "S01    ", 12u);
    z52_ui_strlcat(buf, "一二三四", 12u);
    assert(strlen(buf) == 10u && strcmp(buf, "S01    一") == 0);

    /* 5. Declarative ChoiceWidget confirm_prompt */
    {
        z52_widget_choice_t cfm_choice = k_choice_w;
        cfm_choice.confirm_prompt.zh = "确认重置?";
        cfm_choice.confirm_prompt.en = "Reset now?";
        z52_page_binding_t cfm_bind = {
            &k_z52_widget_choice_page.base, &cfm_choice, 1u, 2u, Z52_NAV_CLOSE, 0u, 0u
        };
        g_choice_val = 0u;
        z52_ui_ram()->active_lang = FW_LANG_ZH;
        z52_view_stack_init(vs, 1u, 0, 0u, FW_LANG_ZH);
        z52_view_stack_attach_mem(vs, mem);
        assert(z52_view_push(vs, &cfm_bind, 1u) == Z52_VIEW_OK);
        vs->frames[0].row = 2u;
        z52_ui_action_t act;
        assert(z52_view_normalize_fw_event(Z52_FW_EVT_OK, 0, vs->domain, vs->session_gen, vs->frames[0].page_gen, 0u, &act));
        assert(z52_view_dispatch_event(vs, &act, 0u) == Z52_VIEW_EVT_CONSUMED);
        assert(vs->edit.mode == Z52_VIEW_EDIT_CONFIRM);
        assert(strcmp(z52_ui_confirm_get_prompt(), "确认重置?") == 0);
        assert(g_choice_val == 0u);
        assert(z52_view_normalize_fw_event(Z52_FW_EVT_OK, 0, vs->domain, vs->session_gen, vs->frames[0].page_gen, 0u, &act));
        assert(z52_view_dispatch_event(vs, &act, 0u) == Z52_VIEW_EVT_CLOSED);
        assert(g_choice_val == 2u && vs->depth == 0u);
    }

    /* 6. Composed multi-widget tests: Row Controls + Disabled + Toggle + Subpage + FilePicker nesting */
    {
        z52_ui_control_t ctrl = {0};
        z52_view_stack_init(vs, 1u, 'A', 1u, FW_LANG_EN);
        z52_view_stack_attach_mem(vs, mem);
        assert(z52_view_push(vs, &k_choice_bind, 0u) == Z52_VIEW_OK);
        assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
        assert(snap.get_row_control == NULL);
        assert(snap.format_row_value == NULL);

        g_panel_val = 1;
        g_panel_row1_disabled = 1u;
        z52_view_stack_init(vs, 0u, 'A', 1u, FW_LANG_ZH);
        z52_view_stack_attach_mem(vs, mem);
        assert(z52_view_push(vs, &k_panel_bind, 0u) == Z52_VIEW_OK);
        vs->frames[0].row = 1u;
        assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
        assert(snap.is_row_disabled != NULL && snap.is_row_disabled(1u, snap.row_cfg) == 1u);
        assert(snap.get_row_control(1u, snap.row_cfg, &ctrl) == 1u && (ctrl.flags & Z52_UI_CTRL_F_DISABLED) != 0u);
        assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_R, 1) == Z52_VIEW_EVT_CONSUMED);
        assert(g_panel_val == 1 && vs->edit.mode == Z52_VIEW_EDIT_NONE);

        assert(strcmp(snap.format_row(vs, &vs->frames[0], 2u, FW_LANG_ZH, buf, sizeof(buf), snap.row_cfg), "启用预览") == 0);
        assert(strcmp(snap.format_row(vs, &vs->frames[0], 2u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "Preview") == 0);
        assert(strcmp(snap.format_row_value(vs, &vs->frames[0], 2u, FW_LANG_ZH, buf, sizeof(buf), snap.row_cfg), "") == 0);
        assert(snap.get_row_control(2u, snap.row_cfg, &ctrl) == 1u && ctrl.kind == Z52_UI_CTRL_TOGGLE && ctrl.value == 0 && ctrl.count == 2u);
        vs->frames[0].row = 2u;
        assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
        assert(strcmp(snap.subtitle, "← 返回  [OK] 切换") == 0);
        assert(send_evt(vs, Z52_FW_EVT_RIGHT, 0) == Z52_VIEW_EVT_CONSUMED);
        assert(g_panel_tog == 1u && vs->edit.mode == Z52_VIEW_EDIT_NONE);
        assert(snap.get_row_control(2u, snap.row_cfg, &ctrl) == 1u && ctrl.kind == Z52_UI_CTRL_TOGGLE && ctrl.value == 1);
        assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
        assert(g_panel_tog == 0u && vs->edit.mode == Z52_VIEW_EDIT_NONE);

        assert(strcmp(snap.format_row(vs, &vs->frames[0], 3u, FW_LANG_ZH, buf, sizeof(buf), snap.row_cfg), "子页") == 0);
        assert(strcmp(snap.format_row_value(vs, &vs->frames[0], 3u, FW_LANG_ZH, buf, sizeof(buf), snap.row_cfg), "内置") == 0);
        assert(strcmp(snap.format_row(vs, &vs->frames[0], 3u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "Subpage") == 0);
        assert(strcmp(snap.format_row_value(vs, &vs->frames[0], 3u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "Stock") == 0);
        assert(snap.get_row_control(3u, snap.row_cfg, &ctrl) == 1u && ctrl.kind == Z52_UI_CTRL_SUBPAGE && (ctrl.flags & Z52_UI_CTRL_F_DISABLED) == 0u);
        vs->frames[0].row = 3u;
        assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
        assert(strcmp(snap.subtitle, "← 返回  [OK] 进入") == 0);
        assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_R, 1) == Z52_VIEW_EVT_CONSUMED);
        assert(vs->depth == 1u);
        assert(send_evt(vs, Z52_FW_EVT_SUB_DIAL_L, 1) == Z52_VIEW_EVT_CONSUMED);
        assert(vs->depth == 1u);
        assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
        assert(vs->depth == 2u && z52_view_current(vs)->page_id == 99u);
        assert(z52_view_pop(vs) == Z52_VIEW_OK && vs->depth == 1u && vs->frames[0].row == 3u);
        g_panel_row1_disabled = 0u;
        vs->frames[0].row = 1u;
        vs->frames[0].selected_item_id = 2u; /* row 1 stable row_id */

        /* Compose Panel (Layer 0) -> standalone FilePicker (Layer 1) -> pick pops cleanly back to Layer 0 */
        assert(z52_view_push(vs, &k_fp_bind, 1u) == Z52_VIEW_OK);
        assert(vs->depth == 2u);
        assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
        assert(strcmp(snap.title, "选择配置") == 0 && snap.row_count == 3u && (snap.input_caps & Z52_UI_CAP_BACK) != 0u);
        vs->frames[1].row = 1u;
        assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
        assert(g_fp_picked_cnt == 1u && strcmp(g_fp_picked_name, "beta_warm_2383.cfg") == 0);
        assert(vs->depth == 1u && vs->frames[0].row == 1u);
        /* Explicit panel teardown fires only when the owning page is unwound. */
        assert(g_panel_exit_calls == 0u);
        assert(z52_view_pop(vs) == Z52_VIEW_OK && vs->depth == 0u);
        assert(g_panel_exit_calls == 1u);
    }

    printf("WIDGETS_I18N_ALL_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            mock_fw = td_p / "fw_api.h"
            mock_fw.write_text(
                "#ifndef FW_API_H\n#define FW_API_H\n#include <stdint.h>\n"
                "extern uint8_t g_ui_ram_buf[0x4000];\n"
                "extern uint32_t g_rec_active_word;\n"
                "#define Z52_UI_SHARED_RAM_VA   ((uint64_t)(uintptr_t)g_ui_ram_buf)\n"
                "#define Z52_UI_SHARED_RAM_SIZE 0x4000u\n"
                "#define FW_REC_ACTIVE_VA       ((uint64_t)(uintptr_t)&g_rec_active_word)\n"
                "#endif\n",
                encoding="utf-8",
            )
            (td_p / "z52_mem.h").write_text(
                "#ifndef Z52_MEM_H\n#define Z52_MEM_H\n"
                "#include <stddef.h>\n#include <stdint.h>\n"
                "static inline void z52_mem_wmb(void) { __atomic_thread_fence(__ATOMIC_RELEASE); }\n"
                "static inline void z52_mem_zero(void *d, size_t n) { uint8_t *p = (uint8_t *)d; for (size_t i = 0; i < n; i++) p[i] = 0u; }\n"
                "#endif\n",
                encoding="utf-8",
            )
            src = td_p / "test_widgets.c"
            src.write_text(harness, encoding="utf-8")
            run = compile_and_run_host_c(
                self,
                [
                    ROOT / "runtime" / "ui" / "z52_ui_memory.c",
                    ROOT / "runtime" / "ui" / "z52_view_stack.c",
                    ROOT / "runtime" / "ui" / "z52_widgets.c",
                    ROOT / "runtime" / "ui" / "widgets" / "choice.c",
                    ROOT / "runtime" / "ui" / "widgets" / "panel.c",
                    ROOT / "runtime" / "ui" / "widgets" / "list.c",
                    ROOT / "runtime" / "ui" / "widgets" / "confirm.c",
                    ROOT / "runtime" / "ui" / "widgets" / "file_picker.c",
                    ROOT / "runtime" / "ui" / "widgets" / "asset_mgr.c",
                    ROOT / "runtime" / "ui" / "widgets" / "info_viewer.c",
                    ROOT / "runtime" / "services" / "z52_crc32.c",
                    ROOT / "runtime" / "services" / "z52_str.c",
                    ROOT / "runtime" / "services" / "z52_file_browse.c",
                    ROOT / "runtime" / "ui" / "z52_ui_kit.c",
                    src,
                ],
                include_dirs=[
                    td_p,
                    ROOT / "runtime" / "ui",
                    ROOT / "runtime" / "services",
                ],
                extra_flags=("-Wall", "-Wextra", "-Werror", "-DZ52_I18N_HOST_TEST", "-DZ52_FILE_BROWSE_HOST_STANDALONE"),
                work_dir=td_p,
                include_runtime=False,
                include_fw=False,
                exe_name="test_widgets",
            )
            self.assertIn("WIDGETS_I18N_ALL_OK", run.stdout)
            glyphs = target_face2_glyphs()
            if glyphs is not None:
                line = next(ln for ln in run.stdout.splitlines() if ln.startswith("SANITIZED_ASCII="))
                sanitized = line[len("SANITIZED_ASCII="):]
                self.assertEqual(len(sanitized), 95)
                missing = [ch for ch in sanitized if ch not in glyphs]
                self.assertEqual(missing, [], f"Sanitized ASCII still missing from face[2]: {missing!r}")

    def test_static_single_feature_menu_build_links_cleanly(self) -> None:
        """P1-2 regression: static single-feature build of non-FS menu feature (false_color) must link with 0 undefs."""
        stock_eg = ROOT / "local" / "unpacked_z52" / "eg2270_0120i0.bi"
        if not stock_eg.is_file() or not shutil.which("clang"):
            self.skipTest("Stock EG or clang missing")
        from features.core.gate.feature import GateFeature
        from features.display.false_color.feature import FalseColorFeature
        from z52patch.builder import PatchBuilder

        with tempfile.TemporaryDirectory() as td:
            b = PatchBuilder()
            rep = b.build_features([GateFeature(), FalseColorFeature()], Path(td), "fc_static_test", dry_run=True)
            self.assertTrue(rep["dry_run"])
            self.assertEqual(len(rep["menu_items"]), 1)

    def test_panel_rows_clear_press_flash_bit_and_fsfr_uses_mode4(self) -> None:
        """Panel rows clear bit 12 (0x1000), enable 0x4B19 right value slot (0x0D), and emit zero legacy bar PNG IDs."""
        stock_eg = ROOT / "local" / "unpacked_z52" / "eg2270_0120i0.bi"
        if not stock_eg.is_file():
            self.skipTest("Stock EG missing")
        from features.photo.photo_fx.feature import PhotoFxFeature
        from features.video.nraw_opengate.feature import generate_vft_fsfr_header
        from firmware.z52_c120.symbols import FW_FUNCS
        from z52patch.image import Image, MAIN_BYTES
        from z52patch.menu_gen import generate_menu_tables_header

        self.assertEqual(FW_FUNCS["fw_widget_set_enabled"], 0x40402FFC)
        self.assertEqual(FW_FUNCS["fw_widget_set_align"], 0x40402FE0)
        img = Image(stock_eg.read_bytes()[:MAIN_BYTES])
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            menu_h = td_p / "z52_menu_gen.h"
            generate_menu_tables_header(img, PhotoFxFeature().menu_items(), menu_h)
            menu_txt = menu_h.read_text(encoding="utf-8")
            self.assertIn("0x10200du", menu_txt)
            self.assertNotIn("0x103005u", menu_txt)
            self.assertIn("0x40004u", menu_txt)
            self.assertRegex(menu_txt, r"#define\s+Z52_UI_MENU_USES_VG\s+1u")
            self.assertNotIn("z52_ui_bar_pngs_gen.h", menu_txt)
            for dead_id in ("0x064a", "0x064b", "0x064c", "0x064d", "0x064e", "0x064f"):
                self.assertNotIn(dead_id, menu_txt.lower())
            self.assertIn("z52_menu_panel_up_custom", menu_txt)
            self.assertIn("z52_menu_panel_down_custom", menu_txt)
            self.assertIn("z52_menu_panel_left_custom", menu_txt)
            self.assertIn("z52_menu_panel_right_custom", menu_txt)
            self.assertIn("z52_menu_panel_ok_custom", menu_txt)
            self.assertIn("z52_menu_panel_menu_custom", menu_txt)

            fsfr_h = td_p / "z52_nraw_vft_fsfr_gen.h"
            generate_vft_fsfr_header(img, fsfr_h, fsfr_slot_base=220)
            fsfr_txt = fsfr_h.read_text(encoding="utf-8")
            self.assertIn("0x103005u", fsfr_txt)
            self.assertNotIn("0x101205u", fsfr_txt)


if __name__ == "__main__":
    unittest.main()
