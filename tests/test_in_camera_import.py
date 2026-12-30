"""Host end-to-end unit tests for z52_ui_kit, z52_wav_io, and z52_cube_fit (OKLab 2A & VA)."""
from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from tests.helpers import assert_aarch64_pure_ro, compile_and_run_host_c, prepare_target_gen_dir

ROOT = Path(__file__).resolve().parents[1]
RUNTIME_DIR = ROOT / "runtime"
FW_DIR = ROOT / "firmware" / "z52_c120"


@unittest.skipUnless(shutil.which("clang"), "clang is required for C host tests")
class TestInCameraImportRuntime(unittest.TestCase):
    def test_ui_kit_name_ellipsis_pager_and_asset_mgr_and_cube_fit(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            mock = td_p / "mock"
            mock.mkdir()

            (mock / "fw_api.h").write_text(
                r"""
#ifndef Z52_FW_API_H
#define Z52_FW_API_H
#include <stdint.h>
#include <stddef.h>
extern uint8_t g_ui_ram[0x4000];
extern uint8_t g_state_ram[0x100];
extern uint8_t g_lut_scratch[0x4000];
extern uint8_t g_lut_import_work[0xE000];
extern uint8_t g_photo_pool[24][4096];
extern uint8_t g_video_pool[15][512];
#define Z52_STATE_RAM_VA       ((uint64_t)(uintptr_t)&g_state_ram[0])
#define Z52_STATE_RAM_SIZE     0x100u
#define Z52_UI_SHARED_RAM_VA   ((uint64_t)(uintptr_t)&g_ui_ram[0])
#define Z52_UI_SHARED_RAM_SIZE 0x4000u
#define Z52_LUT_IMPORT_WORK_VA   ((uint64_t)(uintptr_t)&g_lut_import_work[0])
#define Z52_LUT_IMPORT_WORK_SIZE 0x0000E000u
#define Z52_LUT_SCRATCH_VA     ((uint64_t)(uintptr_t)&g_lut_scratch[0])
#define Z52_LUT_SCRATCH_LOCK_VA (Z52_STATE_RAM_VA + 0x98ULL)
#define Z52_LUT_PHOTO_POOL_VA  ((uint64_t)(uintptr_t)&g_photo_pool[0][0])
#define Z52_LUT_VIDEO_POOL_VA  ((uint64_t)(uintptr_t)&g_video_pool[0][0])
#define FW_FS_O_REPLACE 0x301u
#define FW_FS_O_RDONLY 0u
#define FW_FS_ATTR_ARCHIVE 0x20u
#define FW_FS_ATTR_NONE 0u
int32_t fw_fs_open(const char *, uint32_t, uint32_t);
int32_t fw_fs_read(int32_t, void *, uint32_t, uint32_t *);
int32_t fw_fs_write(int32_t, const void *, uint32_t, uint32_t *);
int32_t fw_fs_close(int32_t);
#endif
""",
                encoding="utf-8",
            )
            (mock / "z52_ram.h").write_text('#include "fw_api.h"\n', encoding="utf-8")
            (mock / "z52_disp_va_addrs.h").write_text('#include "fw_api.h"\n', encoding="utf-8")
            (mock / "z52_isp_mipu_addrs.h").write_text((FW_DIR / "z52_isp_mipu_addrs.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock / "z52_fs.h").write_text(
                '#include "fw_api.h"\n'
                "extern unsigned char g_vfs[2112];\n"
                "#define Z52_QEMU_VFS_VA ((uintptr_t)g_vfs)\n"
                + (RUNTIME_DIR / "services" / "z52_fs.h").read_text(encoding="utf-8"),
                encoding="utf-8",
            )
            (mock / "z52_lut_io.h").write_text(
                r"""
#ifndef Z52_LUT_IO_H
#define Z52_LUT_IO_H
#include <stdint.h>
#include "fw_api.h"
#include "z52_fs.h"
#define Z52_LUT_SLOT_STRIDE 0x4000u
#define Z52_ZLUT_BASE_NEUTRAL 1u
#define Z52_LUT_POOL_HOST_DYNAMIC   1
#define Z52_LUT_PHOTO_SLOTS_SIZE    0x00010000u
#define Z52_LUT_PHOTO_STAGE_VA      (Z52_LUT_PHOTO_POOL_VA + 0x10000ULL)
#define Z52_LUT_PHOTO_STAGE_SIZE    0x00001000u
#define Z52_LUT_PHOTO_FIT_WORK_VA   (Z52_LUT_PHOTO_POOL_VA + 0x11000ULL)
#define Z52_LUT_PHOTO_FIT_WORK_SIZE 0x00004000u
#define Z52_LUT_PHOTO_PREVIEW_VA    (Z52_LUT_PHOTO_POOL_VA + 0x15000ULL)
#define Z52_LUT_PHOTO_PREVIEW_SIZE  0x00000800u
extern unsigned char g_v3d_stage[24576];
#define Z52_LUT_VIDEO_3D_STAGE_VA ((uintptr_t)g_v3d_stage)
#define Z52_V3D_MAGIC           0x31443356u
#define Z52_V3D_GRID            17u
#define Z52_V3D_ENTRIES         (17u * 17u * 17u)
#define Z52_V3D_LOG_C_LO        64u
#define Z52_V3D_LOG_C_HI        192u
#define Z52_V3D_PW_C_LO         32u
#define Z52_V3D_PW_C_HI         224u
typedef struct z52_video_3dlut {
    uint32_t magic;
    uint32_t crc32;
    uint16_t grid;
    uint8_t  c_lo;
    uint8_t  c_hi;
    uint32_t slot;
    uint32_t reserved[12];
    uint8_t  y1d[256];
    uint8_t  table[Z52_V3D_ENTRIES][4];
} z52_video_3dlut_t;
static inline uint8_t *z52_lut_slot_ptr(uint32_t k, uint32_t s) { (void)k; (void)s; return NULL; }
static inline int z52_lut_scratch_try_lock(void) {
    volatile uint32_t *lock = (volatile uint32_t *)(uintptr_t)Z52_LUT_SCRATCH_LOCK_VA;
    return (__atomic_exchange_n(lock, 1u, __ATOMIC_ACQUIRE) == 0u) ? 1 : 0;
}
static inline void z52_lut_scratch_unlock(void) {
    volatile uint32_t *lock = (volatile uint32_t *)(uintptr_t)Z52_LUT_SCRATCH_LOCK_VA;
    __atomic_store_n(lock, 0u, __ATOMIC_RELEASE);
}
#endif
""",
                encoding="utf-8",
            )
            (mock / "z52_mem.h").write_text(
                "#ifndef Z52_MEM_H\n#define Z52_MEM_H\n"
                "#include <stddef.h>\n#include <stdint.h>\n"
                "static inline void z52_mem_wmb(void) { __atomic_thread_fence(__ATOMIC_RELEASE); }\n"
                "static inline void z52_mem_zero(void *d, size_t n) { uint8_t *p = (uint8_t *)d; for (size_t i = 0; i < n; i++) p[i] = 0u; }\n"
                "#endif\n",
                encoding="utf-8",
            )
            (mock / "z52_crc32.h").write_text((RUNTIME_DIR / "services" / "z52_crc32.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock / "z52_isp_mipu.h").write_text((RUNTIME_DIR / "drivers" / "z52_isp_mipu.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock / "z52_str.h").write_text((RUNTIME_DIR / "services" / "z52_str.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock / "z52_view_stack.h").write_text((RUNTIME_DIR / "ui" / "z52_view_stack.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock / "z52_ui_kit.h").write_text((RUNTIME_DIR / "ui" / "z52_ui_kit.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock / "z52_cube_fit.h").write_text((RUNTIME_DIR / "codecs" / "z52_cube_fit.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock / "z52_cube_fit_internal.h").write_text((RUNTIME_DIR / "codecs" / "z52_cube_fit_internal.h").read_text(encoding="utf-8"), encoding="utf-8")

            # Copy sources so #include "..." resolves cleanly
            for rel_src in (
                "services/z52_crc32.c",
                "services/z52_str.c",
                "services/z52_card_cfg.c",
                "services/z52_file_browse.c",
                "services/z52_asset_svc.c",
                "ui/z52_ui_kit.c",
                "codecs/z52_cube_fit.c",
                "codecs/z52_cube_fit_video.c",
                "codecs/z52_cube_fit_photo.c",
            ):
                src_p = RUNTIME_DIR / rel_src
                (td_p / src_p.name).write_text(src_p.read_text(encoding="utf-8"), encoding="utf-8")

            test_c = td_p / "test_main.c"
            test_c.write_text(
                r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "z52_ui_kit.h"
#include "z52_widgets.h"
#include "z52_asset_svc.h"
#include "z52_cube_fit.h"
#include "z52_cube_fit_internal.h"

uint32_t z52_ui_effective_lang(void) { return 1u; }

uint8_t g_ui_ram[0x4000];
uint8_t g_ui_pool_buf[65536] __attribute__((aligned(64)));
uint8_t g_state_ram[0x100];
uint8_t g_lut_scratch[0x4000];
uint8_t g_lut_import_work[0xE000] __attribute__((aligned(16)));
uint8_t g_photo_pool[24][4096];
uint8_t g_video_pool[15][512];
unsigned char g_vfs[2112];
unsigned char g_v3d_stage[24576];

/* Stubs for FS & Browse/Asset I/O */
void z52_fs_dcache_clean(const void *b, uint32_t l) { (void)b; (void)l; }
void z52_fs_dcache_inv(void *b, uint32_t l) { (void)b; (void)l; }
int z52_fs_is_mounted(void) { return 1; }
uint32_t z52_fs_mount_gen(char d) { return (d == 'A' || d == 'B') ? 1u : 0u; }
static int g_mkdir_cnt;
int32_t z52_fs_mkdir_p(const char *p, char d) { (void)p; (void)d; g_mkdir_cnt++; return 0; }
int32_t z52_fs_list_dir(const char *d, const char *e, z52_fs_dir_item_t *o, uint32_t m, uint32_t *c, char *dr) {
    (void)d; (void)e; (void)o; (void)m; *c = 0u; if (dr) *dr = 'A'; return 0;
}

static const char cube[] = "LUT_3D_SIZE 2\n0 0 0\n1 0 0\n0 1 0\n1 1 0\n0 0 1\n1 0 1\n0 1 1\n1 1 1\n";
static uint32_t g_stream_pos;

static uint32_t mock_bio_drive_count(void *u) { (void)u; return 1u; }
static char mock_bio_drive_at(void *u, uint32_t i) { (void)u; return (i == 0u) ? 'A' : '\0'; }
static uint32_t mock_bio_mount_gen(void *u, char d) { (void)u; return (d == 'A' || d == 'B') ? 1u : 0u; }
static int mock_bio_read_cid(void *u, char d, uint8_t cid[16]) { (void)u; memset(cid, (d == 'A') ? 0xAA : 0xBB, 16u); return 1; }
static int mock_bio_is_rec(void *u) { (void)u; return 0; }
static int mock_bio_dir_exists(void *u, char d, uint32_t g, const char *rel) { (void)u; (void)d; (void)g; (void)rel; return 1; }
static int32_t mock_bio_mkdir_p(void *u, char d, uint32_t g, const char *rel) { (void)u; (void)d; (void)g; (void)rel; g_mkdir_cnt++; return Z52_ASSET_OK; }
static int32_t mock_bio_enum_dir(void *u, char d, uint32_t g, const char *rel, z52_browse_emit_fn_t emit, void *ectx) {
    (void)u; (void)d; (void)g; (void)rel;
    z52_browse_raw_entry_t e0 = { "Kodak_2383_D65_Warm_Cine_v2.cube", "KODAK238.CUB", 1000u, 0u, 0u, 1u, 0u };
    z52_browse_raw_entry_t e1 = { "Fuji400.cube", "FUJI400.CUB", 1000u, 0u, 0u, 1u, 0u };
    emit(ectx, &e0);
    emit(ectx, &e1);
    return Z52_ASSET_OK;
}
static const z52_browse_io_t k_bio = {
    .drive_count  = mock_bio_drive_count,
    .drive_at     = mock_bio_drive_at,
    .mount_gen    = mock_bio_mount_gen,
    .read_cid     = mock_bio_read_cid,
    .is_recording = mock_bio_is_rec,
    .dir_exists   = mock_bio_dir_exists,
    .enum_dir     = mock_bio_enum_dir,
    .mkdir_p      = mock_bio_mkdir_p,
};

static int32_t mock_aio_open_read(void *u, char d, uint32_t g, const char *rel) {
    (void)u; (void)d; (void)g; (void)rel;
    g_stream_pos = 0u;
    return 1;
}
static int32_t mock_aio_read_chunk(void *u, int32_t fd, void *dst, uint32_t want, uint32_t *got) {
    (void)u; (void)fd;
    uint32_t total = (uint32_t)(sizeof(cube) - 1u);
    uint32_t left = (g_stream_pos < total) ? (total - g_stream_pos) : 0u;
    if (want > left) want = left;
    if (want > 0u) memcpy(dst, cube + g_stream_pos, want);
    g_stream_pos += want;
    *got = want;
    return Z52_ASSET_OK;
}
static void mock_aio_close_fd(void *u, int32_t fd) { (void)u; (void)fd; }
static const z52_asset_io_t k_aio = {
    .drive_count  = mock_bio_drive_count,
    .drive_at     = mock_bio_drive_at,
    .mount_gen    = mock_bio_mount_gen,
    .read_cid     = mock_bio_read_cid,
    .is_recording = mock_bio_is_rec,
    .open_read    = mock_aio_open_read,
    .read_chunk   = mock_aio_read_chunk,
    .close_fd     = mock_aio_close_fd,
};

static uint32_t g_active = 0u;
static uint32_t p_get(void) { return g_active; }
static int p_sel(uint32_t idx) { g_active = idx; return Z52_COMMIT_OK; }
static void p_fmt(uint32_t idx, char *out, uint32_t cap) {
    if (idx == 3u) { out[0] = 0; return; }
    if (idx == 0u) z52_ui_strlcpy(out, "OFF", cap);
    else { char n[8]; z52_ui_fmt_u32(n, sizeof(n), idx, 2u); z52_ui_strlcpy(out, n, cap); }
}
static const z52_ui_pager_desc_t k_pager = { 17u, p_get, p_sel, p_fmt };

static int g_occ[17], g_last_slot;
static uint32_t g_input;
static int g_src_untouched = 1;
static int am_info(uint32_t s, char d, char *o, uint32_t c, uint32_t *crc, uint32_t *sz) {
    (void)d;
    if (crc) *crc = g_occ[s] ? (0x2000u + s) : 0u;
    if (sz) *sz = g_occ[s] ? 3264u : 0u;
    if (!g_occ[s]) return 0;
    if (o && c > 0u) z52_ui_strlcpy(o, "TestLUT", c);
    return 1;
}
static int32_t am_imp(const z52_file_ref_t *ref, const z52_slot_ref_t *sref, uint32_t opt) {
    (void)ref;
    g_input = opt;
    g_last_slot = (int)sref->slot;
    g_occ[sref->slot] = 1;
    return 0;
}
static int32_t am_del(const z52_slot_ref_t *sref) { g_occ[sref->slot] = 0; return 0; }
static const z52_asset_mgr_desc_t k_mgr = {
    .asset_class   = Z52_ASSET_CLASS_PHOTO_LUT,
    .import_dir    = "IMPORT\\PHOTO",
    .ext_filter    = ".cube",
    .slot_min      = 1u,
    .slot_max      = 16u,
    .get_slot_info = am_info,
    .import_file   = am_imp,
    .delete_slot   = am_del,
};

int main(void) {
    /* 1. Name middle-ellipsis & short badge */
    char disp[32], shrt[8];
    z52_ui_format_name("Kodak_2383_D65_Warm_Cine_v2.cube", disp, sizeof(disp), 20u, 1);
    assert(strlen(disp) == 20u);
    assert(strstr(disp, "...") != NULL);
    assert(strncmp(disp, "Kodak_2383", 10u) == 0);
    z52_ui_make_short_name(disp, shrt, sizeof(shrt));
    assert(strcmp(shrt, "Kodak2") == 0);

    z52_ui_pager_open(&k_pager);
    assert(z52_ui_ram()->count == 16);
    assert(strcmp(z52_ui_pager_row_label(&k_pager, 3), "04") == 0);
    z52_ui_pager_pick(&k_pager, 15);
    z52_ui_pager_open(&k_pager);
    assert(g_active == 16 && z52_ui_ram()->cursor == 15);
    z52_ui_pager_pick(&k_pager, 16);
    assert(g_active == 16);

    /* Multi-layer AssetManager via 8-layer ViewStack (z52_widgets.c) + 64 KiB ui_pool */
    z52_ui_mem_t *mem = z52_ui_mem();
    assert(z52_ui_mem_init(mem, g_ui_pool_buf, 32768u, 16384u, 16384u) == Z52_UI_MEM_OK);
    z52_view_stack_t *vs = z52_ui_view_stack();
    z52_ui_view_snapshot_t snap;
    char rbuf[64];
    const z52_widget_asset_mgr_t w_mgr = { {"导入照片", "Import Photo"}, &k_mgr, &k_bio };
    const z52_page_binding_t b_mgr = {
        &k_z52_widget_am_home_page.base, &w_mgr, 1u, 1u, Z52_NAV_STAY,
        Z52_BIND_F_CARD_BOUND | Z52_BIND_F_USES_UI_POOL, 0u
    };
    #define AM_EVT(evt) do { \
        z52_ui_action_t _a; \
        assert(z52_view_normalize_fw_event((evt), 0, vs->domain, vs->session_gen, z52_view_current(vs)->page_gen, vs->bound_mount_gen, &_a)); \
        assert(z52_view_dispatch_event(vs, &_a, vs->bound_mount_gen) == Z52_VIEW_EVT_CONSUMED); \
    } while (0)
    #define AM_PICK(ridx) do { vs->frames[vs->depth - 1u].row = (ridx); AM_EVT(Z52_FW_EVT_OK); } while (0)
    #define AM_BACK()     do { AM_EVT(Z52_FW_EVT_LEFT); } while (0)

    z52_view_stack_init(vs, 0u, 'A', 1u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &b_mgr, 0u) == Z52_VIEW_OK);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap) && snap.row_count == 1u);
    AM_PICK(0u); /* Home -> Files (natural sort: [0]=Fuji400, [1]=Kodak_2383...) */
    AM_PICK(1u); /* Files[1] -> Slots */
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap) && snap.row_count == 1u);
    AM_BACK();   /* Slots -> Files (cursor restored to 1) */
    assert(z52_view_current(vs)->row == 1u);
    AM_PICK(1u); /* Files[1] -> Slots */
    AM_PICK(0u); /* Slots[0] (+New) -> import S01 & POP_TO Home */
    assert(g_occ[1] && vs->depth == 1u && z52_view_current(vs)->item_count == 2u);
    g_occ[16] = 1;
    AM_PICK(0u); /* Home -> Files */
    AM_PICK(0u); /* Files[0] -> Slots (S02 +New, S01, S16) */
    assert(z52_ui_ram()->count == 3 && z52_ui_ram()->slots[2] == 16);
    AM_PICK(2u); /* Enter in-place overwrite confirm on S16 */
    assert(vs->edit.mode == Z52_VIEW_EDIT_CONFIRM);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert(strstr(snap.format_row(vs, z52_view_current(vs), 2u, FW_LANG_EN, rbuf, sizeof(rbuf), snap.row_cfg), "replace Card A - S16?"));
    AM_PICK(2u); /* Confirm overwrite -> S16 saved */
    assert(g_last_slot == 16 && g_occ[1] && vs->depth == 1u);
    AM_PICK(1u); /* Home -> DeleteSlots (S01, S16) */
    assert(z52_view_current(vs)->item_count == 2u);
    AM_PICK(1u); /* Enter in-place delete confirm on S16 */
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert(strstr(snap.format_row(vs, z52_view_current(vs), 1u, FW_LANG_EN, rbuf, sizeof(rbuf), snap.row_cfg), "Confirm"));
    AM_BACK();   /* Cancel confirm ONLY (stays on DeleteSlots, S16 untouched) */
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && g_occ[16]);
    AM_PICK(1u);
    AM_PICK(1u); /* Confirm delete S16 */
    assert(!g_occ[16] && g_occ[1] && g_src_untouched && vs->depth == 1u);

    const z52_import_option_t curves[] = {
        {"N-Log", Z52_INPUT_NLOG, "N-Log"}, {"S-Log3", Z52_INPUT_SLOG3, "S-Log3"}, {"Linear", Z52_INPUT_LINEAR, "Linear"}
    };
    z52_asset_mgr_desc_t video = k_mgr;
    video.asset_class = Z52_ASSET_CLASS_VIDEO_LUT;
    video.options = curves;
    video.option_count = 3;
    video.option_title = "LUT input curve";
    video.slot_min = 2;
    const z52_widget_asset_mgr_t w_vid = { {"导入视频", "Import Video"}, &video, &k_bio };
    const z52_page_binding_t b_vid = {
        &k_z52_widget_am_home_page.base, &w_vid, 2u, 2u, Z52_NAV_STAY,
        Z52_BIND_F_CARD_BOUND | Z52_BIND_F_USES_UI_POOL, 0u
    };
    z52_view_stack_init(vs, 1u, 'A', 1u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &b_vid, 0u) == Z52_VIEW_OK);
    AM_PICK(0u); /* Home -> Files ([0]=Fuji400, [1]=Kodak_2383_D65_Warm_Cine_v2) */
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert(strlen(snap.format_row(vs, z52_view_current(vs), 1u, FW_LANG_EN, rbuf, sizeof(rbuf), snap.row_cfg)) > 20);
    AM_PICK(0u); /* Files[0] (Fuji400) -> Options */
    assert(vs->depth == 3u && z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert(snap.subtitle && strstr(snap.subtitle, "Fuji400") != NULL);
    AM_PICK(1u); /* Options[1] -> Slots */
    AM_BACK();   /* Slots -> Options (cursor restored to 1) */
    assert(vs->depth == 3u && z52_view_current(vs)->row == 1u);
    AM_BACK();   /* Options -> Files (cursor restored to 0) */
    assert(vs->depth == 2u && z52_view_current(vs)->row == 0u && z52_view_current(vs)->item_count == 2u);
    AM_PICK(0u);
    AM_PICK(0u);
    AM_PICK(0u);
    assert(g_input == Z52_INPUT_NLOG && g_last_slot == 2);

    /* Pure-candidate codec roundtrip (zero direct SD writes!) on locked FileRef */
    z52_dir_entry_t ent;
    memset(&ent, 0, sizeof(ent));
    strcpy(ent.name, "Vision_SLog3.cube");
    strcpy(ent.short_name, "VISION.CUB");
    ent.size = (uint32_t)(sizeof(cube) - 1u);
    ent.flags = Z52_FREF_F_HAS_LFN | Z52_FREF_F_HAS_SHORT;
    z52_file_ref_t fref_a, fref_b;
    uint8_t cid_a[16], cid_b[16];
    memset(cid_a, 0xAA, 16u);
    memset(cid_b, 0xBB, 16u);
    assert(z52_file_ref_build('A', 1u, cid_a, 1, "IMPORT\\VIDEO", "", "", 0u, &ent, &fref_a) == Z52_ASSET_OK);
    assert(z52_file_ref_build('B', 1u, cid_b, 1, "IMPORT\\VIDEO", "", "", 0u, &ent, &fref_b) == Z52_ASSET_OK);

    static uint8_t zvl_buf[Z52_ZVL_FILE_SIZE];
    static z52_video_3dlut_t v, reload;
    z52_zvl_header_t vh;
    uint32_t out_len = 0u;
    assert(z52_zvl_build_candidate(&fref_a, 1u, &k_aio, zvl_buf, sizeof(zvl_buf), &out_len, &vh) == Z52_ASSET_ERR_ARG);
    assert(z52_zvl_build_candidate(&fref_a, 16u, &k_aio, zvl_buf, sizeof(zvl_buf), &out_len, &vh) == Z52_ASSET_OK);
    assert(out_len == Z52_ZVL_FILE_SIZE);
    assert(z52_zvl_validate_and_decode(zvl_buf, out_len, 16u, &vh, &v) == Z52_ASSET_OK);
    assert(v.c_lo == Z52_V3D_PW_C_LO && v.c_hi == Z52_V3D_PW_C_HI);
    assert(z52_zvl_build_candidate(&fref_b, 16u, &k_aio, zvl_buf, sizeof(zvl_buf), &out_len, &vh) == Z52_ASSET_OK);
    /* 2^3 identity must fill every Q15 node in Z52_LUT_IMPORT_WORK_VA cleanly. */
    const z52_cube_parsed_t *parsed = (const z52_cube_parsed_t *)(uintptr_t)Z52_LUT_IMPORT_WORK_VA;
    assert(parsed->neut_n == 2u);
    for (unsigned j = 0; j < 4913; ++j) {
        assert(parsed->rgb17[3u * j + 0u] == ((j / 289u) << 11));
        assert(parsed->rgb17[3u * j + 1u] == (((j / 17u) % 17u) << 11));
        assert(parsed->rgb17[3u * j + 2u] == ((j % 17u) << 11));
    }
    assert(z52_zvl_validate_and_decode(zvl_buf, out_len, 16u, &vh, &reload) == Z52_ASSET_OK);
    assert(memcmp(&reload, &v, sizeof(v)) == 0);
    /* Corrupt last byte -> CRC reject leaves reload untouched */
    zvl_buf[out_len - 1u] ^= 1u;
    assert(z52_zvl_validate_and_decode(zvl_buf, out_len, 16u, &vh, &reload) == Z52_ASSET_ERR_VERIFY);
    assert(memcmp(&reload, &v, sizeof(v)) == 0);

    static uint8_t zpl_buf[Z52_ZPL_FILE_SIZE];
    z52_zpl_header_t ph;
    z52_mipu_grade_t live[4] = {0};
    assert(z52_zpl_build_candidate(&fref_a, &k_aio, zpl_buf, sizeof(zpl_buf), &out_len, &ph) == Z52_ASSET_OK);
    assert(out_len == Z52_ZPL_FILE_SIZE);
    zpl_buf[out_len - 1u] ^= 1u;
    assert(z52_zpl_validate_and_decode(zpl_buf, out_len, &ph, live) == Z52_ASSET_ERR_VERIFY);
    assert(!live[0].flags);
    zpl_buf[out_len - 1u] ^= 1u;
    assert(z52_zpl_validate_and_decode(zpl_buf, out_len, &ph, live) == Z52_ASSET_OK);
    assert((live[0].flags & Z52_MIPU_GRADE_VALID) != 0u);

    /* 4. Identity Q15 17^3 -> Video 3D LUT + MIPU 2A 4-strength grades (NULL neut_raw fallback) */
    static uint16_t rgb17[Z52_CUBE_RGB17_ELEMS];
    for (uint32_t r = 0u; r < 17u; r++)
        for (uint32_t g = 0u; g < 17u; g++)
            for (uint32_t b = 0u; b < 17u; b++) {
                uint16_t *p = rgb17 + (((r * 17u + g) * 17u + b) * 3u);
                p[0] = (uint16_t)(r << 11);
                p[1] = (uint16_t)(g << 11);
                p[2] = (uint16_t)(b << 11);
            }
    static z52_video_3dlut_t v3d;
    z52_cube_bake_video_3dlut(rgb17, NULL, 0u, 2u, &v3d);
    assert(v3d.magic == Z52_V3D_MAGIC);
    assert(v3d.grid == 17u);
    assert(v3d.c_lo == Z52_V3D_PW_C_LO && v3d.c_hi == Z52_V3D_PW_C_HI);
    assert(v3d.y1d[0] == 0u && v3d.y1d[128] == 128u && v3d.y1d[255] == 255u);
    assert(v3d.table[0][3] == 0u && v3d.table[255][3] == 0u);
    for (uint32_t k = 256u; k < Z52_V3D_ENTRIES; k++) {
        assert(v3d.table[k][3] == 0u);
    }
    /* Neutral center node (8, 8, 8) of identity LUT must have dy==0 (stored as 128), cb==128, cr==128 */
    uint32_t mid = (8u * 17u + 8u) * 17u + 8u;
    assert(v3d.table[mid][0] == 128u);
    assert(v3d.table[mid][1] == 128u && v3d.table[mid][2] == 128u);

    z52_mipu_grade_t grades[4];
    z52_cube_fit_mipu_grades(rgb17, NULL, 0u, grades);
    for (int i = 0; i < 4; i++) {
        assert((grades[i].flags & Z52_MIPU_GRADE_VALID) != 0u);
        assert((grades[i].flags & Z52_MIPU_GRADE_MONO) == 0u);
        assert(grades[i].cmat[0] + grades[i].cmat[1] + grades[i].cmat[2] == 1024);
        assert(grades[i].cmat[3] + grades[i].cmat[4] + grades[i].cmat[5] == 1024);
        assert(grades[i].cmat[6] + grades[i].cmat[7] + grades[i].cmat[8] == 1024);
    }

    /* 5. Monochrome Q15 17^3 with red-heavy channel mix optimizes M1 away from BT.601 */
    for (uint32_t r = 0u; r < 17u; r++)
        for (uint32_t g = 0u; g < 17u; g++)
            for (uint32_t b = 0u; b < 17u; b++) {
                uint16_t *p = rgb17 + (((r * 17u + g) * 17u + b) * 3u);
                uint32_t y = (uint32_t)((r * 70u + g * 20u + b * 10u) * 32768u / 1600u);
                p[0] = p[1] = p[2] = (uint16_t)y;
            }
    z52_cube_fit_mipu_grades(rgb17, NULL, 0u, grades);
    assert((grades[3].flags & Z52_MIPU_GRADE_MONO) != 0u);
    assert(grades[3].cmat[0] > 500 && grades[3].cmat[0] + grades[3].cmat[1] + grades[3].cmat[2] == 1024);
    assert(grades[3].cmat[0] == grades[3].cmat[3] && grades[3].cmat[1] == grades[3].cmat[4] && grades[3].cmat[2] == grades[3].cmat[5]);

    /* 6. Auto-create asset dirs via non-UI service z52_asset_ensure_dirs (once per mount_gen) */
    g_mkdir_cnt = 0;
    z52_asset_ensure_dirs(1u << 0, "IMPORT\\VIDEO", "Z52\\LIB\\VIDEO", &k_bio);
    z52_asset_ensure_dirs(1u << 0, "IMPORT\\VIDEO", "Z52\\LIB\\VIDEO", &k_bio);
    assert(g_mkdir_cnt >= 2);

    printf("IN_CAMERA_IMPORT_ALL_OK\n");
    return 0;
}
""",
                encoding="utf-8",
            )
            run = compile_and_run_host_c(
                self,
                [
                    td_p / "z52_crc32.c",
                    td_p / "z52_str.c",
                    td_p / "z52_card_cfg.c",
                    td_p / "z52_file_browse.c",
                    td_p / "z52_asset_svc.c",
                    td_p / "z52_ui_kit.c",
                    ROOT / "runtime" / "ui" / "z52_ui_memory.c",
                    ROOT / "runtime" / "ui" / "z52_view_stack.c",
                    ROOT / "runtime" / "ui" / "z52_widgets.c",
                    ROOT / "runtime" / "ui" / "widgets" / "confirm.c",
                    ROOT / "runtime" / "ui" / "widgets" / "file_picker.c",
                    ROOT / "runtime" / "ui" / "widgets" / "asset_mgr.c",
                    td_p / "z52_cube_fit.c",
                    td_p / "z52_cube_fit_video.c",
                    td_p / "z52_cube_fit_photo.c",
                    test_c,
                ],
                include_dirs=[
                    mock,
                    ROOT / "runtime" / "services",
                    ROOT / "runtime" / "ui",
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
                exe_name="test_import",
            )
            self.assertIn("IN_CAMERA_IMPORT_ALL_OK", run.stdout)

    def test_streaming_32cube_resampling_tetrahedral_and_monotone_photo_fit(self) -> None:
        """Verify 32^3 streaming trilinear resampling (no mid-gray cliff), DOMAIN_MIN/MAX,
        exact tetrahedral neutral isolation, PAV monotone Photo RGB65, bounded CPXS,
        and piecewise Video LUT Q4 neutral y1d."""
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            mock = td_p / "mock"
            mock.mkdir()
            (mock / "fw_api.h").write_text(
                r"""
#ifndef Z52_FW_API_H
#define Z52_FW_API_H
#include <stdint.h>
#include <stddef.h>
extern uint8_t g_lut_pool[0x40000];
extern uint8_t g_state_ram[0x100];
#define Z52_STATE_RAM_VA          ((uint64_t)(uintptr_t)&g_state_ram[0])
#define Z52_LUT_POOL_VA           ((uint64_t)(uintptr_t)&g_lut_pool[0])
#define Z52_LUT_POOL_HOST_DYNAMIC 1
#endif
""",
                encoding="utf-8",
            )
            (mock / "z52_ram.h").write_text('#include "fw_api.h"\n', encoding="utf-8")
            (mock / "z52_isp_mipu_addrs.h").write_text((FW_DIR / "z52_isp_mipu_addrs.h").read_text(encoding="utf-8"), encoding="utf-8")
            (mock / "z52_fs.h").write_text(
                '#include "fw_api.h"\n'
                "extern unsigned char g_vfs[2112];\n"
                "#define Z52_QEMU_VFS_VA ((uintptr_t)g_vfs)\n"
                + (RUNTIME_DIR / "services" / "z52_fs.h").read_text(encoding="utf-8"),
                encoding="utf-8",
            )
            (mock / "z52_mem.h").write_text(
                "#ifndef Z52_MEM_H\n#define Z52_MEM_H\n"
                "#include <stddef.h>\n#include <stdint.h>\n"
                "static inline void z52_mem_wmb(void) { __atomic_thread_fence(__ATOMIC_RELEASE); }\n"
                "static inline void z52_mem_zero(void *d, size_t n) { uint8_t *p = (uint8_t *)d; for (size_t i = 0; i < n; i++) p[i] = 0u; }\n"
                "#endif\n",
                encoding="utf-8",
            )
            test_c = td_p / "test_algo.c"
            test_c.write_text(
                r"""
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "z52_cube_fit_internal.h"

uint8_t g_lut_pool[0x40000] __attribute__((aligned(64)));
uint8_t g_state_ram[0x100];
unsigned char g_vfs[2112];

static const char *g_buf = NULL;
static uint32_t g_len = 0u, g_pos = 0u;

static uint32_t m_dc(void *u) { (void)u; return 1u; }
static char     m_da(void *u, uint32_t i) { (void)u; return (i == 0u) ? 'A' : '\0'; }
static uint32_t m_mg(void *u, char d) { (void)u; return (d == 'A') ? 1u : 0u; }
static int      m_cid(void *u, char d, uint8_t c[16]) { (void)u; (void)d; memset(c, 0x33, 16u); return 1; }
static int      m_rec(void *u) { (void)u; return 0; }
static int32_t  m_open(void *u, char d, uint32_t g, const char *r) { (void)u; (void)d; (void)g; (void)r; g_pos = 0u; return 1; }
static int32_t  m_read(void *u, int32_t fd, void *dst, uint32_t want, uint32_t *got) {
    (void)u; (void)fd;
    uint32_t left = (g_pos < g_len) ? (g_len - g_pos) : 0u;
    if (want > left) want = left;
    if (want > 0u) memcpy(dst, g_buf + g_pos, want);
    g_pos += want;
    *got = want;
    return Z52_ASSET_OK;
}
static void m_close(void *u, int32_t fd) { (void)u; (void)fd; }

static const z52_asset_io_t k_io = {
    .drive_count = m_dc, .drive_at = m_da, .mount_gen = m_mg,
    .read_cid = m_cid, .is_recording = m_rec,
    .open_read = m_open, .read_chunk = m_read, .close_fd = m_close,
};

static z52_file_ref_t make_fref(const char *name) {
    z52_dir_entry_t ent;
    memset(&ent, 0, sizeof(ent));
    strcpy(ent.name, name);
    strcpy(ent.short_name, "TEST.CUB");
    ent.size = g_len;
    ent.flags = Z52_FREF_F_HAS_LFN | Z52_FREF_F_HAS_SHORT;
    uint8_t cid[16];
    memset(cid, 0x33, 16u);
    z52_file_ref_t fref;
    assert(z52_file_ref_build('A', 1u, cid, 1, "IMPORT\\PHOTO", "", "", 0u, &ent, &fref) == Z52_ASSET_OK);
    return fref;
}

int main(void) {
    /* 1. 32^3 streaming trilinear resampling: exact mid-gray (zero 2x slope cliff)
     *    + exact neutral diagonal capture + off-diagonal tint isolated by tetrahedral eval. */
    char *cube32 = (char *)malloc(2u * 1024u * 1024u);
    assert(cube32 != NULL);
    int off = sprintf(cube32, "TITLE \"Test32\"\nLUT_3D_SIZE 32\nDOMAIN_MIN 0.0 0.0 0.0\nDOMAIN_MAX 1.0 1.0 1.0\n");
    for (int ib = 0; ib < 32; ib++) {
        for (int ig = 0; ig < 32; ig++) {
            for (int ir = 0; ir < 32; ir++) {
                float r = (float)ir / 31.0f;
                float g = (float)ig / 31.0f;
                float b = (float)ib / 31.0f;
                float or_, og, ob;
                if (ir == ig && ig == ib) {
                    /* Monotone filmic shoulder + slight warm split tone */
                    float t = r;
                    or_ = fminf(1.0f, t * (1.05f - 0.05f * t * t));
                    og  = fminf(1.0f, t * (1.00f - 0.02f * t * t));
                    ob  = fminf(1.0f, 0.01f + 0.96f * t * (0.98f + 0.02f * t));
                } else {
                    /* Strong off-diagonal shift to test tetrahedral isolation on neutral axis */
                    float sat = fabsf(r - g) + fabsf(g - b);
                    or_ = fminf(1.0f, fmaxf(0.0f, r * 0.92f + g * 0.08f + 0.10f * sat));
                    og  = fminf(1.0f, fmaxf(0.0f, g * 0.95f + b * 0.05f - 0.08f * sat));
                    ob  = fminf(1.0f, fmaxf(0.0f, b * 0.90f + r * 0.10f + 0.06f * sat));
                }
                off += sprintf(cube32 + off, "%.6f %.6f %.6f\n", or_, og, ob);
            }
        }
    }
    g_buf = cube32; g_len = (uint32_t)off;
    z52_file_ref_t fref = make_fref("Test32.cube");
    z52_cube_parsed_t *parsed = (z52_cube_parsed_t *)(uintptr_t)Z52_LUT_IMPORT_WORK_VA;
    char title[64];
    uint16_t sz = 0u;
    assert(z52_cf_stream_parse_cube_ref(&fref, &k_io, parsed, title, sizeof(title), &sz) == Z52_ASSET_OK);
    assert(sz == 32u && parsed->neut_n == 32u);

    /* Verify linear 32^3 mid-gray has NO 2x slope cliff (exact 0.5000 = 16384 at k=8) */
    off = sprintf(cube32, "LUT_3D_SIZE 32\n");
    for (int ib = 0; ib < 32; ib++)
        for (int ig = 0; ig < 32; ig++)
            for (int ir = 0; ir < 32; ir++)
                off += sprintf(cube32 + off, "%.6f %.6f %.6f\n", ir / 31.0f, ig / 31.0f, ib / 31.0f);
    g_buf = cube32; g_len = (uint32_t)off;
    fref = make_fref("Lin32.cube");
    assert(z52_cf_stream_parse_cube_ref(&fref, &k_io, parsed, title, sizeof(title), &sz) == Z52_ASSET_OK);
    for (uint32_t k = 0u; k < 17u; k++) {
        uint32_t idx = ((k * 17u + k) * 17u + k) * 3u;
        int32_t want = (int32_t)(k << 11);
        assert(abs((int32_t)parsed->rgb17[idx + 0u] - want) <= 1);
        assert(abs((int32_t)parsed->rgb17[idx + 1u] - want) <= 1);
        assert(abs((int32_t)parsed->rgb17[idx + 2u] - want) <= 1);
    }

    /* 2. Exact tetrahedral neutral isolation: huge off-diagonal color, pure neutral diagonal */
    static uint16_t diag_cube[Z52_CUBE_RGB17_ELEMS];
    for (uint32_t r = 0u; r < 17u; r++) {
        for (uint32_t g = 0u; g < 17u; g++) {
            for (uint32_t b = 0u; b < 17u; b++) {
                uint16_t *p = diag_cube + (((r * 17u + g) * 17u + b) * 3u);
                if (r == g && g == b) {
                    p[0] = p[1] = p[2] = (uint16_t)(r << 11);
                } else {
                    p[0] = 32768u; p[1] = 0u; p[2] = 0u; /* pure red off-diagonal! */
                }
            }
        }
    }
    for (int i = 0; i <= 100; i++) {
        float t = (float)i / 100.0f;
        float r, g, b;
        z52_cf_eval_rgb17_u16(diag_cube, t, t, t, &r, &g, &b);
        assert(fabsf(r - t) < 1e-4f && fabsf(g - t) < 1e-4f && fabsf(b - t) < 1e-4f);
    }

    /* 3. Non-default DOMAIN_MIN / DOMAIN_MAX remapping (DOMAIN_MAX 2.0 -> input 1.0 reads 0.5) */
    off = sprintf(cube32, "LUT_3D_SIZE 17\nDOMAIN_MIN 0.0 0.0 0.0\nDOMAIN_MAX 2.0 2.0 2.0\n");
    for (int ib = 0; ib < 17; ib++)
        for (int ig = 0; ig < 17; ig++)
            for (int ir = 0; ir < 17; ir++)
                off += sprintf(cube32 + off, "%.6f %.6f %.6f\n", ir / 16.0f, ig / 16.0f, ib / 16.0f);
    g_buf = cube32; g_len = (uint32_t)off;
    fref = make_fref("Dom2.cube");
    assert(z52_cf_stream_parse_cube_ref(&fref, &k_io, parsed, title, sizeof(title), &sz) == Z52_ASSET_OK);
    float dr, dg, db;
    z52_cf_eval_rgb17_u16(parsed->rgb17, 1.0f, 1.0f, 1.0f, &dr, &dg, &db);
    assert(fabsf(dr - 0.5f) < 1e-3f && fabsf(dg - 0.5f) < 1e-3f && fabsf(db - 0.5f) < 1e-3f);
    z52_cf_pchip_neutral(parsed->neut_raw, parsed->neut_n, 1.0f, &dr, &dg, &db);
    assert(fabsf(dr - 0.5f) < 1e-3f && fabsf(dg - 0.5f) < 1e-3f && fabsf(db - 0.5f) < 1e-3f);

    /* 4. Photo LUT MIPU 2A fitter: strict RGB65 monotonicity on monotone shoulder + bounded CPXS */
    off = sprintf(cube32, "LUT_3D_SIZE 32\n");
    for (int ib = 0; ib < 32; ib++) {
        for (int ig = 0; ig < 32; ig++) {
            for (int ir = 0; ir < 32; ir++) {
                float r = ir / 31.0f, g = ig / 31.0f, b = ib / 31.0f;
                /* Soft highlight roll-off + warm shadow/cool highlight split + gentle hue shift */
                float or_ = fminf(1.0f, powf(r, 0.90f) * 0.985f + 0.008f + 0.03f * (r - b));
                float og  = fminf(1.0f, powf(g, 0.95f) * 0.990f + 0.004f);
                float ob  = fminf(1.0f, powf(b, 1.02f) * 0.960f + 0.015f - 0.02f * (r - b));
                if (or_ < 0.0f) or_ = 0.0f;
                if (og  < 0.0f) og  = 0.0f;
                if (ob  < 0.0f) ob  = 0.0f;
                off += sprintf(cube32 + off, "%.6f %.6f %.6f\n", or_, og, ob);
            }
        }
    }
    g_buf = cube32; g_len = (uint32_t)off;
    fref = make_fref("Filmic32.cube");
    assert(z52_cf_stream_parse_cube_ref(&fref, &k_io, parsed, title, sizeof(title), &sz) == Z52_ASSET_OK);

    z52_mipu_grade_t grades[4];
    z52_cube_fit_mipu_grades(parsed->rgb17, parsed->neut_raw, parsed->neut_n, grades);
    for (int gi = 0; gi < 4; gi++) {
        assert((grades[gi].flags & Z52_MIPU_GRADE_VALID) != 0u);
        assert((grades[gi].flags & Z52_MIPU_GRADE_MONO) == 0u);
        for (int ch = 0; ch < 3; ch++) {
            for (int k = 0; k < 64; k++) {
                assert(grades[gi].rgb65[ch][k + 1] >= grades[gi].rgb65[ch][k]);
            }
        }
        for (int s = 0; s < 32; s++) {
            for (int r = 0; r < 4; r++) {
                assert(grades[gi].cpxs[r][s] >= -1024 && grades[gi].cpxs[r][s] <= 1024);
            }
            for (int r = 4; r < 6; r++) {
                assert(grades[gi].cpxs[r][s] >= -512 && grades[gi].cpxs[r][s] <= 512);
            }
        }
    }

    /* 5. Video 3D LUT bake: piecewise [32..224] + non-zero Q4 sub-LSB frac + neutral dy==0 */
    static z52_video_3dlut_t v3d;
    z52_cube_bake_video_3dlut(parsed->rgb17, parsed->neut_raw, parsed->neut_n, 3u, &v3d);
    assert(v3d.c_lo == Z52_V3D_PW_C_LO && v3d.c_hi == Z52_V3D_PW_C_HI);
    int nonzero_frac = 0;
    for (uint32_t i = 0u; i < 256u; i++) {
        assert(v3d.table[i][3] <= 15u);
        if (v3d.table[i][3] != 0u) nonzero_frac++;
    }
    assert(nonzero_frac > 100);
    for (uint32_t i = 256u; i < Z52_V3D_ENTRIES; i++) {
        assert(v3d.table[i][3] == 0u);
    }
    /* Every neutral axis node (yi, 8, 8) must have exact dy == 0 (stored as 128) */
    for (uint32_t yi = 0u; yi < 17u; yi++) {
        uint32_t idx = (yi * 17u + 8u) * 17u + 8u;
        assert(v3d.table[idx][0] == 128u);
    }

    free(cube32);
    printf("ALGO_UPGRADES_ALL_OK\n");
    return 0;
}
""",
                encoding="utf-8",
            )
            run = compile_and_run_host_c(
                self,
                [
                    RUNTIME_DIR / "services" / "z52_crc32.c",
                    RUNTIME_DIR / "services" / "z52_str.c",
                    RUNTIME_DIR / "services" / "z52_card_cfg.c",
                    RUNTIME_DIR / "services" / "z52_file_browse.c",
                    RUNTIME_DIR / "services" / "z52_asset_svc.c",
                    RUNTIME_DIR / "codecs" / "z52_cube_fit.c",
                    RUNTIME_DIR / "codecs" / "z52_cube_fit_video.c",
                    RUNTIME_DIR / "codecs" / "z52_cube_fit_photo.c",
                    test_c,
                ],
                include_dirs=[
                    mock,
                    RUNTIME_DIR / "services",
                    RUNTIME_DIR / "drivers",
                    RUNTIME_DIR / "codecs",
                ],
                extra_flags=(
                    "-Wall", "-Wextra", "-Werror", "-lm",
                    "-DZ52_FILE_BROWSE_HOST_STANDALONE",
                    "-DZ52_ASSET_SVC_HOST_STANDALONE",
                    "-DZ52_CARD_CFG_HOST_STANDALONE",
                ),
                work_dir=td_p,
                include_runtime=False,
                include_fw=False,
                exe_name="test_algo",
            )
            self.assertIn("ALGO_UPGRADES_ALL_OK", run.stdout)

    def test_cube_fit_and_lut_drivers_stack_usage_under_budget(self) -> None:
        """Verify AArch64 Pure-RO and strict per-function stack limits across codecs & LUT/MIPU drivers."""
        budgets = [
            (RUNTIME_DIR / "codecs" / "z52_cube_fit.c", 4096),
            (RUNTIME_DIR / "codecs" / "z52_cube_fit_video.c", 4096),
            (RUNTIME_DIR / "codecs" / "z52_cube_fit_photo.c", 4096),
            (RUNTIME_DIR / "drivers" / "z52_isp_mipu.c", 1024),
            (RUNTIME_DIR / "drivers" / "z52_isp_mipu_still.c", 1024),
            (RUNTIME_DIR / "drivers" / "z52_lv_lut3d.c", 3072),
        ]
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            assert_aarch64_pure_ro(
                self,
                [p for p, _ in budgets],
                include_dirs=[
                    FW_DIR,
                    RUNTIME_DIR / "core",
                    RUNTIME_DIR / "services",
                    RUNTIME_DIR / "drivers",
                    RUNTIME_DIR / "ui",
                    RUNTIME_DIR / "codecs",
                ],
                ram_slots={
                    "gate": (0x0A165F0100, 0x640),
                },
                extra_flags=("-fstack-usage",),
                out_dir=td_p,
            )
            for src_path, limit in budgets:
                su_file = td_p / f"{src_path.stem}.su"
                self.assertTrue(su_file.exists(), f".su file not emitted for {src_path.name}")
                worst_fn, worst_bytes = "", 0
                for line in su_file.read_text(encoding="utf-8").splitlines():
                    parts = line.split("\t")
                    if len(parts) >= 2:
                        sz = int(parts[1])
                        if sz > worst_bytes:
                            worst_fn, worst_bytes = parts[0], sz
                        self.assertLessEqual(
                            sz, limit,
                            f"{parts[0]} uses {sz} B stack (limit {limit} B)",
                        )
                self.assertGreater(worst_bytes, 0, f"empty stack usage output for {src_path.name} ({worst_fn})")


if __name__ == "__main__":
    unittest.main()
