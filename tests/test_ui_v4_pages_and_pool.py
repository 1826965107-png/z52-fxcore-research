"""Adversarial Host C tests for UI v4 Phase 3A-1 (C3): ui_pool, PageBinding, editing protocol, confirm & widgets."""
from __future__ import annotations

import shutil
import tempfile
import unittest
from pathlib import Path

from tests.helpers import compile_and_run_host_c
from z52patch.image import ROOT


class TestUiV4PagesPoolAndEditingProtocol(unittest.TestCase):
    @unittest.skipUnless(shutil.which("clang"), "Host clang required")
    def test_pool_lifecycle_transactional_push_pop_to_editing_protocol_confirm_and_widgets(self) -> None:
        harness = r"""
#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern uint8_t g_ui_ram_buf[0x4000];
uint8_t g_ui_ram_buf[0x4000] __attribute__((aligned(16)));
uint32_t g_rec_active_word = 0u;
static uint8_t g_pool_raw[65536] __attribute__((aligned(64)));

static uint32_t g_lang = 1u;
uint32_t z52_ui_effective_lang(void) { return g_lang; }

#include "z52_widgets.h"

static uint32_t g_mount_gen = 1u;
int z52_fs_is_mounted(void) { return (g_mount_gen & 1u) != 0u; }
uint32_t z52_fs_mount_gen(char drive) { (void)drive; return g_mount_gen; }
int32_t z52_fs_mkdir_p(const char *p, char d) { (void)p; (void)d; return 0; }
static uint32_t g_list_dir_calls = 0u;
static char g_last_list_dir[64] = {0};
static uint32_t mock_bio_drive_count(void *u) { (void)u; return 1u; }
static char mock_bio_drive_at(void *u, uint32_t i) { (void)u; return (i == 0u) ? 'A' : '\0'; }
static uint32_t mock_bio_mount_gen(void *u, char d) { (void)u; return (d == 'A') ? g_mount_gen : 0u; }
static int mock_bio_read_cid(void *u, char d, uint8_t cid[16]) { (void)u; (void)d; memset(cid, 0x11, 16u); return 1; }
static int mock_bio_is_rec(void *u) { (void)u; return 0; }
static int mock_bio_dir_exists(void *u, char d, uint32_t g, const char *rel) { (void)u; (void)d; (void)g; (void)rel; return 1; }
static int32_t mock_bio_enum_dir(void *u, char d, uint32_t g, const char *rel, z52_browse_emit_fn_t emit, void *ectx) {
    (void)u; (void)d; (void)g;
    g_list_dir_calls++;
    strncpy(g_last_list_dir, rel ? rel : "", sizeof(g_last_list_dir) - 1u);
    g_last_list_dir[sizeof(g_last_list_dir) - 1u] = '\0';
    if (rel && strstr(rel, "PCNNP") != NULL) {
        z52_browse_raw_entry_t e0 = { "model_v2.pcn", "MODEL_V2.PCN", 1024u, 0u, 0u, 1u, 0u };
        emit(ectx, &e0);
    } else {
        z52_browse_raw_entry_t e0 = { "test_lut_a.cube", "TEST_A.CUB", 1024u, 0u, 0u, 1u, 0u };
        z52_browse_raw_entry_t e1 = { "test_lut_b.cube", "TEST_B.CUB", 1024u, 0u, 0u, 1u, 0u };
        emit(ectx, &e0);
        emit(ectx, &e1);
    }
    return Z52_ASSET_OK;
}
static const z52_browse_io_t k_mock_browse_io = {
    .drive_count = mock_bio_drive_count,
    .drive_at    = mock_bio_drive_at,
    .mount_gen   = mock_bio_mount_gen,
    .read_cid    = mock_bio_read_cid,
    .is_recording = mock_bio_is_rec,
    .dir_exists  = mock_bio_dir_exists,
    .enum_dir    = mock_bio_enum_dir,
};
int32_t z52_fs_list_dir(
    const char *dir, const char *ext, z52_fs_dir_item_t *out, uint32_t max_items, uint32_t *out_cnt, char *out_drive) {
    (void)dir; (void)ext; (void)out; (void)max_items;
    *out_cnt = 0u;
    *out_drive = 'A';
    return 0;
}

static int send_evt(z52_view_stack_t *vs, uint32_t fw_evt, int16_t delta) {
    const z52_view_frame_t *top = z52_view_current(vs);
    assert(top != NULL);
    z52_ui_action_t act;
    assert(z52_view_normalize_fw_event(fw_evt, delta, vs->domain, vs->session_gen, top->page_gen, vs->bound_mount_gen, &act));
    return z52_view_dispatch_event(vs, &act, vs->bound_mount_gen);
}

/* ============================================================================
 * 1. Dedicated 64 KiB ui_pool Partition Lifecycle & Isolation Tests
 * ============================================================================ */
static void test_ui_memory_partitions(void) {
    z52_ui_mem_t mem;
    assert(z52_ui_mem_init(&mem, g_pool_raw, 32768u, 16384u, 16384u) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_is_valid(&mem) == 1);

    /* 1a. page_arena: nested marks, top-page-only guard, scratch rewind, per-page budget, OOM */
    assert(z52_ui_mem_page_begin(&mem, 0u, 10u, 1024u) == Z52_UI_MEM_OK);
    void *p0 = z52_ui_mem_page_alloc(&mem, 0u, 10u, 512u, 16u);
    assert(p0 != NULL && z52_ui_mem_page_used(&mem) >= 512u);
    /* Exceeding per-page budget (1024 B) fails cleanly without changing used bytes */
    uint32_t used_before = z52_ui_mem_page_used(&mem);
    assert(z52_ui_mem_page_alloc(&mem, 0u, 10u, 600u, 16u) == NULL);
    assert(z52_ui_mem_page_used(&mem) == used_before);
    /* Wrong page_gen rejected */
    assert(z52_ui_mem_page_alloc(&mem, 0u, 99u, 16u, 8u) == NULL);

    /* Enter depth 1: suspended parent (depth 0) MUST NOT allocate while depth 1 is top! */
    assert(z52_ui_mem_page_begin(&mem, 1u, 11u, 0u) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_page_alloc(&mem, 0u, 10u, 16u, 8u) == NULL);
    void *p1 = z52_ui_mem_page_alloc(&mem, 1u, 11u, 4096u, 64u);
    assert(p1 != NULL && (((uintptr_t)p1 & 63u) == 0u));

    /* Scratch mark/rewind on top page */
    z52_arena_mark_t smark;
    uint32_t used_at_mark = z52_ui_mem_page_used(&mem);
    assert(z52_ui_mem_scratch_mark(&mem, 1u, 11u, &smark) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_page_alloc(&mem, 1u, 11u, 2048u, 16u) != NULL);
    assert(z52_ui_mem_page_used(&mem) >= used_at_mark + 2048u);
    assert(z52_ui_mem_scratch_rewind(&mem, 1u, 11u, &smark) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_page_used(&mem) == used_at_mark);

    /* OOM on page_arena does NOT corrupt earlier allocations */
    assert(z52_ui_mem_page_alloc(&mem, 1u, 11u, 40000u, 16u) == NULL);
    assert(z52_ui_mem_page_used(&mem) == used_at_mark);

    /* Pop depth 1 restores exact pre-depth-1 usage & remaining capacity */
    assert(z52_ui_mem_page_end(&mem, 1u, 11u) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_page_used(&mem) == used_before);
    assert(z52_ui_mem_page_remaining(&mem) == 32768u - used_before);

    /* 1b. obj_block: 2x8 KiB slots, FREE->ACTIVE->RETIRING->FREE, QUARANTINED & recover, no cross-borrow */
    z52_ui_obj_handle_t h0 = {0}, h1 = {0}, h2 = {0};
    void *op0 = NULL, *op1 = NULL, *op2 = NULL;
    uint32_t os0 = 0u, os1 = 0u, os2 = 0u;
    assert(z52_ui_mem_obj_acquire(&mem, &h0, &op0, &os0) == Z52_UI_MEM_OK && op0 != NULL && os0 == 8192u);
    assert(z52_ui_mem_obj_acquire(&mem, &h1, &op1, &os1) == Z52_UI_MEM_OK && op1 != NULL && op1 != op0);
    assert(z52_ui_mem_obj_acquire(&mem, &h2, &op2, &os2) == Z52_UI_MEM_ERR_BUSY);
    /* Exhausting obj_block MUST NOT touch page_arena */
    assert(z52_ui_mem_page_used(&mem) == used_before);

    /* Retire + release h0; stale h0 rejected after reacquire */
    assert(z52_ui_mem_obj_retire(&mem, h0) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_obj_release(&mem, h0) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_obj_release(&mem, h0) == Z52_UI_MEM_ERR_STALE);
    z52_ui_obj_handle_t h0_new = {0};
    assert(z52_ui_mem_obj_acquire(&mem, &h0_new, &op0, &os0) == Z52_UI_MEM_OK);
    assert(h0_new.slot == h0.slot && h0_new.gen != h0.gen);
    assert(z52_ui_mem_obj_retire(&mem, h0) == Z52_UI_MEM_ERR_STALE); /* Old gen rejected */

    /* Quarantine h1 -> cannot be reacquired until explicitly recovered */
    assert(z52_ui_mem_obj_quarantine(&mem, h1) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_obj_acquire(&mem, &h2, &op2, &os2) == Z52_UI_MEM_ERR_BUSY);
    assert(z52_ui_mem_obj_recover(&mem, h1) == Z52_UI_MEM_OK);
    z52_ui_obj_handle_t h1_rec = {0};
    assert(z52_ui_mem_obj_acquire(&mem, &h1_rec, &op1, &os1) == Z52_UI_MEM_OK && h1_rec.slot == h1.slot);

    /* 1c. draw_batch: double buffer, publish/read refcount, overflow discard, coalescing */
    z52_ui_batch_handle_t d0 = {0}, d1 = {0}, d2 = {0}, r0 = {0};
    void *bp = NULL;
    const void *rbp = NULL;
    uint32_t bcap = 0u, rlen = 0u, rseq = 0u;
    assert(z52_ui_mem_batch_begin_write(&mem, &d0, &bp, &bcap) == Z52_UI_MEM_OK && bcap == 8192u);
    ((uint8_t *)bp)[0] = 0x5Au;
    /* Overflow discard records overflow count & max needed without publishing */
    assert(z52_ui_mem_batch_discard(&mem, d0, 10000u) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_batch_acquire_read(&mem, &r0, &rbp, &rlen, &rseq) == Z52_UI_MEM_ERR_STATE);

    /* Publish batch A, pin reader, publish batch B -> A becomes RETIRED while pinned, freed on reader release */
    assert(z52_ui_mem_batch_begin_write(&mem, &d0, &bp, &bcap) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_batch_publish(&mem, d0, 64u, 1u) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_batch_acquire_read(&mem, &r0, &rbp, &rlen, &rseq) == Z52_UI_MEM_OK);
    assert(r0.slot == d0.slot && rlen == 64u && rseq == 1u);

    assert(z52_ui_mem_batch_begin_write(&mem, &d1, &bp, &bcap) == Z52_UI_MEM_OK && d1.slot != d0.slot);
    assert(z52_ui_mem_batch_publish(&mem, d1, 32u, 2u) == Z52_UI_MEM_OK);
    /* Both slots now occupied (r0 reading RETIRED slot, d1 PUBLISHED): third begin fails cleanly with BUSY */
    assert(z52_ui_mem_batch_begin_write(&mem, &d2, &bp, &bcap) == Z52_UI_MEM_ERR_BUSY);
    assert(z52_ui_mem_batch_release_read(&mem, r0) == Z52_UI_MEM_OK);
    /* Now d0 slot is FREE again; publishing over unread d1 increments coalesce counter */
    assert(z52_ui_mem_batch_begin_write(&mem, &d2, &bp, &bcap) == Z52_UI_MEM_OK && d2.slot == d0.slot);
    assert(z52_ui_mem_batch_publish(&mem, d2, 16u, 3u) == Z52_UI_MEM_OK);

    z52_ui_mem_stats_t stats;
    z52_ui_mem_get_stats(&mem, &stats);
    assert(stats.page_arena_fail_count >= 2u);
    assert(stats.obj_fail_count >= 2u);
    assert(stats.batch_overflow_count >= 1u && stats.batch_overflow_max_need == 10000u);
    assert(stats.batch_coalesce_count >= 1u);

    /* 1d. reset_pages() zeroes page_arena WITHOUT disturbing active obj_block or published draw_batch! */
    assert(z52_ui_mem_reset_pages(&mem) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_page_used(&mem) == 0u);
    z52_ui_mem_get_stats(&mem, &stats);
    assert(stats.obj_mounted == 2u);
    z52_ui_batch_handle_t r2 = {0};
    assert(z52_ui_mem_batch_acquire_read(&mem, &r2, &rbp, &rlen, &rseq) == Z52_UI_MEM_OK);
    assert(r2.slot == d2.slot && rseq == 3u);
    assert(z52_ui_mem_batch_release_read(&mem, r2) == Z52_UI_MEM_OK);
    /* Unpublish clears active published draw batch cleanly */
    assert(z52_ui_mem_batch_unpublish(&mem) == Z52_UI_MEM_OK);
    assert(z52_ui_mem_batch_acquire_read(&mem, &r2, &rbp, &rlen, &rseq) == Z52_UI_MEM_ERR_STATE);
}

/* ============================================================================
 * 2. Transactional OOM PUSH Rollback & Verified POP_TO on 5-Layer Heterogeneous Stack
 * ============================================================================ */
typedef struct oom_ctx {
    uint32_t parent_pauses;
    uint32_t parent_resumes;
    uint32_t child_enters;
    uint32_t child_exits;
    uint32_t child_alloc_bytes;
    int      child_fail_after_alloc;
} oom_ctx_t;

static int oom_parent_enter(z52_view_stack_t *vs, z52_view_frame_t *f, const void *cfg) {
    (void)cfg;
    void *p = z52_view_page_alloc(vs, f, 256u, 16u);
    if (!p) return Z52_VIEW_ERR_OOM;
    z52_view_frame_set_list(f, 3u, 1u, 42u, 0u);
    return Z52_VIEW_OK;
}
static void oom_parent_pause(z52_view_stack_t *vs, z52_view_frame_t *f, const void *cfg) {
    (void)vs; (void)f;
    ((oom_ctx_t *)(uintptr_t)cfg)->parent_pauses++;
}
static void oom_parent_resume(z52_view_stack_t *vs, z52_view_frame_t *f, const void *cfg) {
    (void)vs; (void)f;
    ((oom_ctx_t *)(uintptr_t)cfg)->parent_resumes++;
}
static int oom_child_enter(z52_view_stack_t *vs, z52_view_frame_t *f, const void *cfg) {
    oom_ctx_t *c = (oom_ctx_t *)(uintptr_t)cfg;
    c->child_enters++;
    /* First small alloc succeeds, then big alloc triggers OOM (or explicit fail) */
    void *a = z52_view_page_alloc(vs, f, 128u, 16u);
    if (!a) return Z52_VIEW_ERR_OOM;
    if (c->child_alloc_bytes > 0u) {
        void *b = z52_view_page_alloc(vs, f, c->child_alloc_bytes, 16u);
        if (!b) return Z52_VIEW_ERR_OOM;
    }
    if (c->child_fail_after_alloc) return Z52_VIEW_ERR_OOM;
    z52_view_frame_set_list(f, 2u, 0u, 1u, 0u);
    return Z52_VIEW_OK;
}
static void oom_child_exit(z52_view_stack_t *vs, z52_view_frame_t *f, const void *cfg) {
    (void)vs; (void)f;
    ((oom_ctx_t *)(uintptr_t)cfg)->child_exits++;
}

static void test_transactional_push_oom_and_verified_pop_to(void) {
    z52_ui_mem_t *mem = z52_ui_mem();
    z52_ui_mem_init(mem, g_pool_raw, 32768u, 16384u, 16384u);
    z52_view_stack_t *vs = z52_ui_view_stack();
    z52_view_stack_init(vs, 0u, 'A', 1u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);

    oom_ctx_t ctx = {0};
    z52_view_page_desc_t pdesc = {
        .viewport_rows = 4u,
        .on_enter = oom_parent_enter,
        .on_pause = oom_parent_pause,
        .on_resume = oom_parent_resume,
    };
    z52_view_page_desc_t cdesc = {
        .viewport_rows = 4u,
        .on_enter = oom_child_enter,
        .on_exit = oom_child_exit,
    };
    z52_page_binding_t pbind = { &pdesc, &ctx, 1u, 10u, Z52_NAV_STAY, 0u, 0u };
    z52_page_binding_t cbind = { &cdesc, &ctx, 1u, 11u, Z52_NAV_POP, 0u, 512u /* 512 B budget */ };

    assert(z52_view_push(vs, &pbind, 0u) == Z52_VIEW_OK);
    uint32_t parent_arena = z52_ui_mem_page_used(mem);
    assert(parent_arena >= 256u);

    /* Simulate active edit draft on parent before failed child push */
    vs->edit.mode = Z52_VIEW_EDIT_NUMBER;
    vs->edit.staged_val = 77;
    vs->edit.orig_val = 50;
    vs->edit.dirty = 1u;

    /* Child exceeds its 512 B per-page budget after already allocating 128 B -> rollback MUST rewind ALL 128 B,
     * MUST NOT pause parent, and MUST keep parent edit draft & cursor intact! */
    ctx.child_alloc_bytes = 600u;
    assert(z52_view_push(vs, &cbind, 0u) == Z52_VIEW_ERR_OOM);
    assert(vs->depth == 1u);
    assert(z52_ui_mem_page_used(mem) == parent_arena);
    assert(ctx.parent_pauses == 0u && ctx.parent_resumes == 0u && ctx.child_exits == 0u);
    assert(vs->frames[0].row == 1u && vs->frames[0].selected_item_id == 42u);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && vs->edit.staged_val == 77 && vs->edit.dirty == 1u);

    /* Now clear edit and push a valid 5-layer stack: [Panel(10), AM_Home(20), Files(21), Opts(22), Slots(23)] */
    vs->edit.mode = Z52_VIEW_EDIT_NONE;
    z52_page_binding_t b_am_home = { &cdesc, &ctx, 2u, 20u, Z52_NAV_STAY, 0u, 0u };
    z52_page_binding_t b_files   = { &cdesc, &ctx, 2u, 21u, Z52_NAV_POP,  0u, 0u };
    z52_page_binding_t b_opts    = { &cdesc, &ctx, 2u, 22u, Z52_NAV_POP,  0u, 0u };
    z52_page_binding_t b_slots   = { &cdesc, &ctx, 2u, 23u, Z52_NAV_POP,  0u, 0u };
    ctx.child_alloc_bytes = 64u;
    assert(z52_view_push(vs, &b_am_home, 0u) == Z52_VIEW_OK);
    uint32_t home_gen = z52_view_current(vs)->page_gen;
    uint32_t home_arena = z52_ui_mem_page_used(mem);
    assert(z52_view_push(vs, &b_files, 0u) == Z52_VIEW_OK);
    assert(z52_view_push(vs, &b_opts, 0u) == Z52_VIEW_OK);
    assert(z52_view_push(vs, &b_slots, 0u) == Z52_VIEW_OK);
    assert(vs->depth == 5u);

    /* Stale POP_TO target (wrong gen or non-ancestor binding) MUST refuse to pop ANY layer! */
    assert(z52_view_pop_to(vs, &b_am_home, home_gen + 99u) == Z52_VIEW_ERR_STALE_TARGET);
    assert(vs->depth == 5u);
    assert(z52_view_pop_to(vs, &cbind, home_gen) == Z52_VIEW_ERR_STALE_TARGET);
    assert(vs->depth == 5u);

    /* Valid POP_TO(b_am_home, home_gen) unwinds layers 5,4,3 -> stops at depth 2 (AM_Home), NOT depth 1! */
    ctx.child_exits = 0u;
    assert(z52_view_pop_to(vs, &b_am_home, home_gen) == Z52_VIEW_OK);
    assert(vs->depth == 2u);
    assert(z52_view_current(vs)->page_id == 20u && z52_view_current(vs)->page_gen == home_gen);
    assert(ctx.child_exits == 3u);
    assert(z52_ui_mem_page_used(mem) == home_arena);
    assert(vs->frames[0].page_id == 10u);

    /* Unattached ui_mem MUST reject Z52_BIND_F_USES_UI_POOL even with arena_budget == 0 */
    z52_view_stack_attach_mem(vs, NULL);
    z52_page_binding_t b_need_pool = { &cdesc, &ctx, 2u, 24u, Z52_NAV_POP, Z52_BIND_F_USES_UI_POOL, 0u };
    assert(z52_view_push(vs, &b_need_pool, 0u) == Z52_VIEW_ERR_OOM);
    assert(vs->depth == 2u);
    z52_view_stack_attach_mem(vs, mem);

    /* Ancestor CARD_BOUND invalidation: non-card-bound child on top of card-bound ancestor MUST still reset on swap */
    z52_view_stack_init(vs, 0u, 'A', 1u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    z52_page_binding_t b_card_anc = { &cdesc, &ctx, 2u, 25u, Z52_NAV_STAY, Z52_BIND_F_CARD_BOUND, 0u };
    z52_page_binding_t b_plain_ch = { &cdesc, &ctx, 2u, 26u, Z52_NAV_POP,  Z52_BIND_F_NONE, 0u };
    assert(z52_view_push(vs, &b_card_anc, 0u) == Z52_VIEW_OK);
    assert(z52_view_push(vs, &b_plain_ch, 0u) == Z52_VIEW_OK);
    assert(vs->depth == 2u);
    {
        const z52_view_frame_t *top = z52_view_current(vs);
        z52_ui_action_t act;
        assert(z52_view_normalize_fw_event(Z52_FW_EVT_OK, 0, vs->domain, vs->session_gen, top->page_gen, vs->bound_mount_gen, &act));
        assert(z52_view_dispatch_event(vs, &act, 3u /* card swapped */) == Z52_VIEW_EVT_DROPPED_STALE);
        assert(vs->depth == 0u && z52_ui_mem_page_used(mem) == 0u);
    }

    /* Root REPLACE with impossible arena_budget MUST fail BEFORE tearing down current top frame! */
    z52_view_stack_init(vs, 0u, 'A', 1u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &b_plain_ch, 0u) == Z52_VIEW_OK);
    uint32_t orig_rep_gen = z52_view_current(vs)->page_gen;
    z52_page_binding_t b_huge_budget = { &cdesc, &ctx, 2u, 27u, Z52_NAV_POP, Z52_BIND_F_NONE, 40000u };
    assert(z52_view_replace(vs, &b_huge_budget, 0u) == Z52_VIEW_ERR_OOM);
    assert(vs->depth == 1u && z52_view_current(vs)->page_gen == orig_rep_gen);

    /* Root REPLACE failure during on_enter leaves depth=0 and arena=0 cleanly */
    ctx.child_fail_after_alloc = 1;
    assert(z52_view_replace(vs, &b_plain_ch, 0u) == Z52_VIEW_ERR_OOM);
    assert(vs->depth == 0u && z52_ui_mem_page_used(mem) == 0u);
    ctx.child_fail_after_alloc = 0;
}

/* ============================================================================
 * 3. Editing / Preview / Cancel / Deferred Save / Retry / Async Save Protocol
 * ============================================================================ */
static int32_t  g_num_val = -4;
static int32_t  g_preview_val = -4;
static uint32_t g_preview_calls = 0u;
static uint32_t g_cancel_calls = 0u;
static uint32_t g_commit_calls = 0u;
static uint32_t g_retry_calls = 0u;
static uint32_t g_state_ver = 10u;
static int      g_preview_rc = 0;
static int      g_commit_rc = Z52_COMMIT_OK;
static int      g_retry_rc = Z52_COMMIT_OK;
static uint8_t  g_row0_visible = 1u;
static uint8_t  g_row_all_disabled = 0u;
static uint8_t  g_act_busy = 0u;
static uint32_t g_act_calls = 0u;
static int      g_act_rc = Z52_COMMIT_OK;

static int32_t mock_num_get(void) { return g_num_val; }
static int mock_num_set(int32_t v) {
    g_commit_calls++;
    if (g_commit_rc == Z52_COMMIT_ERR_REJECTED) return Z52_COMMIT_ERR_REJECTED;
    g_num_val = v;
    g_preview_val = g_num_val;
    g_state_ver++;
    return g_commit_rc;
}
static int mock_num_preview(int32_t v, uint32_t edit_gen) {
    (void)edit_gen;
    g_preview_calls++;
    if (g_preview_rc != 0) return g_preview_rc;
    g_preview_val = v;
    return 0;
}
static void mock_num_cancel(uint32_t edit_gen) {
    (void)edit_gen;
    g_cancel_calls++;
    g_preview_val = g_num_val;
}
static int mock_num_retry_save(int32_t val) {
    (void)val;
    g_retry_calls++;
    return g_retry_rc;
}
static uint32_t mock_state_ver(void) { return g_state_ver; }
static uint8_t mock_row0_vis(void) { return g_row0_visible; }
static uint8_t mock_all_dis(void) { return g_row_all_disabled; }
static uint8_t mock_act_is_busy(void) { return g_act_busy; }
static int mock_act_exec(void) { g_act_calls++; return g_act_rc; }
static const char *mock_info_val(uint32_t lang, char *buf, uint32_t cap) {
    (void)buf; (void)cap;
    return (lang == FW_LANG_ZH) ? "v4.0" : "v4.0";
}

static const z52_bilingual_text_t k_rad3[3] = {{"关", "OFF"}, {"A", "A"}, {"B", "B"}};
static uint32_t g_rad_val = 0u;
static uint32_t g_rad_commits = 0u;
static uint32_t mock_rad_get(void) { return g_rad_val; }
static int mock_rad_set(uint32_t v) { g_rad_val = v; g_rad_commits++; return Z52_COMMIT_OK; }

static const z52_panel_row_desc_t k_adv_rows[4] = {
    {
        .row_id = 101u, .label = {"模式", "Mode"}, .value_labels = k_rad3,
        .kind = Z52_PANEL_ROW_RADIO, .count = 3u,
        .get_val = mock_rad_get, .set_val = mock_rad_set,
        .is_visible = mock_row0_vis, .is_disabled = mock_all_dis,
    },
    {
        .row_id = 102u, .label = {"增益", "Gain"}, .value_labels = NULL,
        .kind = Z52_PANEL_ROW_NUMBER, .count = 0u, .previewable = 1u,
        .min_val = -10, .max_val = 10, .step = 3, .unit = {"dB", "dB"},
        .get_i32 = mock_num_get, .set_i32 = mock_num_set,
        .on_preview = mock_num_preview, .on_cancel = mock_num_cancel,
        .on_retry_save = mock_num_retry_save, .get_state_ver = mock_state_ver,
        .is_disabled = mock_all_dis,
    },
    {
        .row_id = 103u, .label = {"校准", "Calib"}, .value_labels = NULL,
        .kind = Z52_PANEL_ROW_ACTION, .count = 0u,
        .on_action = mock_act_exec, .is_busy = mock_act_is_busy,
        .on_retry_save = mock_num_retry_save, .get_state_ver = mock_state_ver,
        .confirm_prompt = {"确认校准?", "Run calib?"},
        .is_disabled = mock_all_dis,
    },
    {
        .row_id = 104u, .label = {"版本", "Ver"}, .value_labels = NULL,
        .kind = Z52_PANEL_ROW_INFO, .count = 0u,
        .get_value_label = mock_info_val,
    },
};
static const z52_widget_panel_t k_adv_panel = {
    {"高级参数", "Advanced"}, k_adv_rows, NULL, 4u, 0u, mock_rad_get, NULL, NULL
};
static const z52_page_binding_t k_adv_bind = {
    &k_z52_widget_panel_page.base, &k_adv_panel, 5u, 50u, Z52_NAV_STAY, 0u, 0u
};

static void test_editing_preview_cancel_retry_async_and_panel_kinds(void) {
    /* Wide int64_t step arithmetic edge cases (no signed overflow, negative zero-crossing, cyclic wrap) */
    assert(z52_view_step_value(-4, 2, -10, 10, 3, 0u) == 2);
    assert(z52_view_step_value(-4, -5, -10, 10, 3, 0u) == -10);
    assert(z52_view_step_value(INT32_MAX - 1, 10, INT32_MIN, INT32_MAX, 100, 0u) == INT32_MAX);
    assert(z52_view_step_value(INT32_MIN + 1, -10, INT32_MIN, INT32_MAX, 100, 0u) == INT32_MIN);
    assert(z52_view_step_value(0, -1, 0, 2, 1, 1u) == 2); /* cyclic wrap 0 -> 2 */
    assert(z52_view_step_value(2, 1, 0, 2, 1, 1u) == 0);  /* cyclic wrap 2 -> 0 */

    z52_ui_mem_t *mem = z52_ui_mem();
    z52_ui_mem_init(mem, g_pool_raw, 32768u, 16384u, 16384u);
    z52_view_stack_t *vs = z52_ui_view_stack();
    z52_view_stack_init(vs, 0u, 'A', 1u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);

    g_row0_visible = 1u; g_row_all_disabled = 0u;
    g_num_val = -4; g_preview_val = -4;
    g_preview_calls = 0u; g_cancel_calls = 0u; g_commit_calls = 0u; g_retry_calls = 0u;
    g_preview_rc = 0; g_commit_rc = Z52_COMMIT_OK; g_retry_rc = Z52_COMMIT_OK;

    assert(z52_view_push(vs, &k_adv_bind, 0u) == Z52_VIEW_OK);
    z52_ui_view_snapshot_t snap;
    char buf[64];

    /* 3a. Cyclic Radio row 0: dial 1st-click left wraps 0->2 without committing; MENU cancels with 0 writes */
    vs->frames[0].row = 0u;
    assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_L, 1) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && (vs->edit.flags & Z52_EDIT_F_CYCLIC) != 0u && vs->edit.staged_val == 2 && g_rad_commits == 0u);
    assert(send_evt(vs, Z52_FW_EVT_MENU, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && g_rad_commits == 0u && g_rad_val == 0u);

    /* 3b. NUMBER row 1 (-10..10 step 3, previewable): dial +1 enters edit + steps -4 -> -1 + fires preview! */
    vs->frames[0].row = 1u;
    assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_R, 1) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && vs->edit.staged_val == -1);
    assert(g_preview_calls == 1u && g_preview_val == -1 && g_commit_calls == 0u && g_num_val == -4);

    /* Step +1 -> +2 (negative zero-crossing), label is clean "Gain" and right value is "+2dB" with BIDIR control */
    assert(send_evt(vs, Z52_FW_EVT_RIGHT, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.staged_val == 2 && g_preview_val == 2);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 1u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "Gain") == 0);
    assert(snap.format_row_value != NULL);
    assert(strcmp(snap.format_row_value(vs, z52_view_current(vs), 1u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "+2dB") == 0);
    {
        z52_ui_control_t ctrl = {0};
        assert(snap.get_row_control != NULL && snap.get_row_control(1u, snap.row_cfg, &ctrl) == 1u);
        assert(ctrl.kind == Z52_UI_CTRL_BIDIR && ctrl.value == 2 && ctrl.min_val == -10 && ctrl.max_val == 10);
        assert((ctrl.flags & Z52_UI_CTRL_F_EDITING) != 0u);
    }

    /* Preview failure -> triggers on_cancel, sets PREVIEW_UNAVAIL, shows "Value only" footer, still editable & cancellable */
    g_preview_rc = -1;
    assert(send_evt(vs, Z52_FW_EVT_RIGHT, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.staged_val == 5 && (vs->edit.flags & Z52_EDIT_F_PREVIEW_UNAVAIL) != 0u);
    assert(g_cancel_calls == 1u && g_preview_val == -4);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert(strstr(snap.subtitle, "Value only") != NULL);
    /* MENU cancels edit -> calls on_cancel again, 0 commits, g_num_val still -4 */
    assert(send_evt(vs, Z52_FW_EVT_MENU, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && g_commit_calls == 0u && g_num_val == -4);

    /* 3c. OK with unchanged value -> 0 commits! */
    g_preview_rc = 0;
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && vs->edit.dirty == 0u);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && g_commit_calls == 0u);

    /* 3d. ERR_REJECTED keeps draft editable; ERR_SAVE_FAILED -> OK calls on_retry_save ONLY (0 extra business commits!) */
    assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_R, 1) == Z52_VIEW_EVT_CONSUMED); /* staged = -1 */
    g_commit_rc = Z52_COMMIT_ERR_REJECTED;
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_COMMIT_FAILED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && vs->edit.staged_val == -1 && g_num_val == -4);

    g_commit_rc = Z52_COMMIT_ERR_SAVE_FAILED;
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_COMMIT_FAILED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && vs->edit.save_state == Z52_EDIT_SAVE_FAILED && g_num_val == -1);
    uint32_t commits_after_apply = g_commit_calls;
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
    assert(strstr(snap.subtitle, "重试") != NULL);
    /* Press OK to retry save -> invokes on_retry_save ONLY, NOT mock_num_set again! */
    g_retry_rc = Z52_COMMIT_OK;
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE);
    assert(g_retry_calls == 1u && g_commit_calls == commits_after_apply);

    /* 3d-2. SAVE_FAILED adversarial:
     *   (i) Unrelated setting_key in notify_save_result MUST NOT clear active SAVE_FAILED edit;
     *   (ii) Re-editing to a new value after SAVE_FAILED MUST commit cleanly (post-apply state_ver updated);
     *   (iii) External state_ver bump during SAVE_FAILED MUST block stale retry with 0 retry calls! */
    g_commit_rc = Z52_COMMIT_ERR_SAVE_FAILED;
    assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_R, 1) == Z52_VIEW_EVT_CONSUMED); /* staged = +2 */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_COMMIT_FAILED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && vs->edit.save_state == Z52_EDIT_SAVE_FAILED && g_num_val == 2);
    /* (i) Unrelated setting key 999u MUST NOT clear edit for row_id=102u */
    assert(z52_view_notify_save_result(vs, 999u, 1u, Z52_COMMIT_OK) == 1);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && vs->edit.save_state == Z52_EDIT_SAVE_FAILED);
    /* (ii) Adjust from +2 -> +5 and commit cleanly */
    g_commit_rc = Z52_COMMIT_OK;
    assert(send_evt(vs, Z52_FW_EVT_RIGHT, 0) == Z52_VIEW_EVT_CONSUMED); /* staged = +5 */
    assert(vs->edit.save_state == Z52_EDIT_SAVE_NONE);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && g_num_val == 5);
    /* (iii) Trigger SAVE_FAILED again, then bump g_state_ver externally -> retry MUST drop as stale! */
    g_commit_rc = Z52_COMMIT_ERR_SAVE_FAILED;
    uint32_t retries_before = g_retry_calls;
    assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_L, 1) == Z52_VIEW_EVT_CONSUMED); /* staged = +2 */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_COMMIT_FAILED);
    assert(vs->edit.save_state == Z52_EDIT_SAVE_FAILED && g_num_val == 2);
    g_state_ver++; /* External subsystem superseded value */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_DROPPED_STALE);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && g_retry_calls == retries_before);
    g_num_val = -1;
    g_preview_val = -1;
    g_commit_rc = Z52_COMMIT_OK;

    /* 3d-3. Row with on_retry_save == NULL returning SAVE_FAILED MUST NOT lie & return OK on retry */
    {
        static const z52_panel_row_desc_t k_noretry_rows[1] = {{
            .row_id = 201u, .label = {"无重试", "NoRetry"},
            .kind = Z52_PANEL_ROW_NUMBER, .min_val = 0, .max_val = 10, .step = 1,
            .get_i32 = mock_num_get, .set_i32 = mock_num_set,
            .on_retry_save = NULL,
        }};
        static const z52_widget_panel_t k_noretry_panel = {
            {"测试", "Test"}, k_noretry_rows, NULL, 1u, 0u, mock_rad_get, NULL, NULL
        };
        static const z52_page_binding_t k_noretry_bind = {
            &k_z52_widget_panel_page.base, &k_noretry_panel, 9u, 90u, Z52_NAV_STAY, 0u, 0u
        };
        g_num_val = 2;
        g_commit_rc = Z52_COMMIT_ERR_SAVE_FAILED;
        assert(z52_view_push(vs, &k_noretry_bind, 0u) == Z52_VIEW_OK);
        assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_R, 1) == Z52_VIEW_EVT_CONSUMED);
        assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_COMMIT_FAILED);
        assert(vs->edit.save_state == Z52_EDIT_SAVE_FAILED);
        assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_COMMIT_FAILED);
        assert(vs->edit.save_state == Z52_EDIT_SAVE_FAILED);
        assert(z52_view_pop(vs) == Z52_VIEW_OK);
        g_num_val = -1;
        g_preview_val = -1;
        g_commit_rc = Z52_COMMIT_OK;
    }

    /* 3e. Async SAVE_PENDING: duplicate OK blocked, stale save_ver ignored, matching ver clears */
    g_commit_rc = Z52_COMMIT_APPLIED_PENDING;
    assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_R, 1) == Z52_VIEW_EVT_CONSUMED); /* staged = +2 */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->last_save_state == Z52_EDIT_SAVE_APPLIED_WAIT && vs->edit.mode == Z52_VIEW_EDIT_NONE);
    uint32_t pending_ver = vs->last_save_ver;
    assert(pending_ver > 0u);
    /* Stale older version ignored */
    assert(z52_view_notify_save_result(vs, vs->last_save_key, pending_ver - 1u, Z52_COMMIT_OK) == 0);
    assert(vs->last_save_state == Z52_EDIT_SAVE_APPLIED_WAIT);
    /* Current version succeeds */
    assert(z52_view_notify_save_result(vs, vs->last_save_key, pending_ver, Z52_COMMIT_OK) == 1);
    assert(vs->last_save_state == Z52_EDIT_SAVE_CONFIRMED);

    /* 3f. Dynamic visible_if hide/unhide + stable row_id focus restore + cancel edit if target hides */
    vs->frames[0].row = 1u;
    vs->frames[0].selected_item_id = 102u; /* Gain */
    g_row0_visible = 0u; /* Hide row 0 (Mode) -> Gain shifts from visible index 1 to 0! */
    uint32_t out_row = 99u, out_cnt = 99u;
    assert(k_z52_widget_panel_page.base.resolve_item_row(&vs->frames[0], 102u, &out_row, &out_cnt, &k_adv_panel) == 1);
    assert(out_row == 0u && out_cnt == 3u);
    /* Start editing row 0 (Mode), then hide row 0 before language refresh -> cancels edit with 0 commits! */
    g_row0_visible = 1u;
    vs->frames[0].row = 0u;
    assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_R, 1) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && vs->edit.target_item_id == 101u);
    uint32_t rad_commits_before_hide = g_rad_commits;
    g_row0_visible = 0u;
    assert(z52_view_on_language_change(vs, FW_LANG_ZH) != 0u);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && g_rad_commits == rad_commits_before_hide);
    g_row0_visible = 1u;

    /* 3f-2. Stale row-index reuse protection when visible_if hides row 0 mid-edit on row 1 (Gain -> Calib shifts into idx 1):
     *   - OK MUST NOT execute Calib (g_act_calls stays 0)!
     *   - MENU cancel MUST STILL invoke Gain's on_cancel by stable row_id=102u (no leaked preview)! */
    g_row0_visible = 1u;
    g_num_val = -4; g_preview_val = -4;
    g_act_calls = 0u;
    vs->frames[0].row = 1u; /* Gain (row_id=102) */
    assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_R, 1) == Z52_VIEW_EVT_CONSUMED); /* staged = -1, preview active */
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && vs->edit.target_item_id == 102u && g_preview_val == -1);
    g_row0_visible = 0u; /* Row 0 hides! Visible index 1 is now Calib (row_id=103), Gain shifted to index 0! */
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_COMMIT_FAILED || vs->edit.mode == Z52_VIEW_EDIT_NONE);
    assert(g_act_calls == 0u && g_num_val == -4); /* NEVER executes Calib! */
    if (vs->edit.mode == Z52_VIEW_EDIT_NUMBER) {
        uint32_t cancels_before = g_cancel_calls;
        assert(send_evt(vs, Z52_FW_EVT_MENU, 0) == Z52_VIEW_EVT_CONSUMED);
        assert(g_cancel_calls == cancels_before + 1u && g_preview_val == -4);
    }
    g_row0_visible = 1u;

    /* 3f-3. Card swap during active edit on non-card-bound panel cancels preview with 0 writes */
    vs->frames[0].row = 1u;
    assert(send_evt(vs, Z52_FW_EVT_MAIN_DIAL_R, 1) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NUMBER && g_preview_val == -1);
    {
        const z52_view_frame_t *top = z52_view_current(vs);
        z52_ui_action_t act;
        uint32_t cancels_before = g_cancel_calls;
        assert(z52_view_normalize_fw_event(Z52_FW_EVT_OK, 0, vs->domain, vs->session_gen, top->page_gen, vs->bound_mount_gen, &act));
        assert(z52_view_dispatch_event(vs, &act, 3u /* card swapped */) == Z52_VIEW_EVT_DROPPED_STALE);
        assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && g_cancel_calls == cancels_before + 1u && g_preview_val == -4 && g_num_val == -4);
    }
    vs->bound_mount_gen = 1u;

    /* 3g. ACTION row busy guard + confirm_prompt; INFO row non-focusable */
    vs->frames[0].row = 2u; /* Action */
    g_act_busy = 1u;
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(g_act_calls == 0u && vs->edit.mode == Z52_VIEW_EDIT_NONE);
    g_act_busy = 0u;
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_CONFIRM && g_act_calls == 0u);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && g_act_calls == 1u);

    vs->frames[0].row = 3u; /* INFO row -> disabled & 0 commits */
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert(snap.is_row_disabled(3u, snap.row_cfg) == 1u);
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE);

    /* 3h. All-disabled page: all_disabled == 1, only read/back, 0 commits */
    g_row_all_disabled = 1u;
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert(snap.all_disabled == 1u && (snap.input_caps & Z52_UI_CAP_READONLY) != 0u);
    g_row_all_disabled = 0u;
}

/* ============================================================================
 * 4. Confirm Context Hardening (Late / Duplicate / Card-Swap / State-Ver Mismatch)
 * ============================================================================ */
static void test_confirm_ctx_hardening(void) {
    z52_ui_mem_t *mem = z52_ui_mem();
    z52_ui_mem_init(mem, g_pool_raw, 32768u, 16384u, 16384u);
    z52_view_stack_t *vs = z52_ui_view_stack();
    z52_view_stack_init(vs, 0u, 'A', 1u, FW_LANG_EN);
    z52_view_stack_attach_mem(vs, mem);
    assert(z52_view_push(vs, &k_adv_bind, 0u) == Z52_VIEW_OK);

    /* Put row 2 (Action with confirm_prompt) into Z52_VIEW_EDIT_CONFIRM */
    g_act_busy = 0u;
    g_act_calls = 0u;
    vs->frames[0].row = 2u;
    assert(send_evt(vs, Z52_FW_EVT_OK, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(vs->edit.mode == Z52_VIEW_EDIT_CONFIRM);

    const z52_view_frame_t *top = z52_view_current(vs);
    uint32_t out_dom = 99u;

    /* Card swap (mount_gen 1 -> 3) MUST reject & disarm with 0 writes */
    z52_ui_confirm_set_prompt("Overwrite?");
    z52_ui_confirm_activate(2u, vs, top);
    assert(z52_ui_confirm_is_active() == 1);
    assert(z52_ui_confirm_take_and_validate(vs, 3u, &out_dom) == 0);
    assert(z52_ui_confirm_is_active() == 0 && out_dom == 2u);

    /* Stale session / closed confirm MUST reject */
    z52_ui_confirm_activate(1u, vs, top);
    vs->session_gen++;
    assert(z52_ui_confirm_take_and_validate(vs, 1u, &out_dom) == 0);
    vs->session_gen--;

    /* Target-slot mismatch MUST reject */
    z52_ui_confirm_activate(1u, vs, top);
    vs->edit.target_slot = 7u;
    assert(z52_ui_confirm_take_and_validate(vs, 1u, &out_dom) == 0);
    vs->edit.target_slot = 0u;

    /* Live business state_ver change while confirm popup is open MUST reject with 0 writes! */
    z52_ui_confirm_activate(1u, vs, top);
    g_state_ver++;
    assert(z52_ui_confirm_take_and_validate(vs, 1u, &out_dom) == 0);
    g_state_ver--;

    /* Valid take succeeds ONCE; immediate duplicate take fails! */
    z52_ui_confirm_activate(1u, vs, top);
    assert(z52_ui_confirm_take_and_validate(vs, 1u, &out_dom) == 1 && out_dom == 1u);
    assert(z52_ui_confirm_take_and_validate(vs, 1u, &out_dom) == 0);
    assert(g_act_calls == 0u);

    /* z52_view_cancel_active_edit clears dangling Z52_VIEW_EDIT_CONFIRM cleanly with 0 writes */
    assert(vs->edit.mode == Z52_VIEW_EDIT_CONFIRM);
    z52_view_cancel_active_edit(vs);
    assert(vs->edit.mode == Z52_VIEW_EDIT_NONE && g_act_calls == 0u);
}

/* ============================================================================
 * 5. InfoViewerWidget UTF-8 Wrapping, \r\n Trimming, Multi-Page Pagination & OOM
 * ============================================================================ */
static const z52_widget_info_viewer_t k_info_w = {
    .title = {"说明", "Guide"},
    .body_zh = "第一行中文说明文字非常长需要自动换行并且保证每个分页行都不截断任何字符\r\n第二段短文\r\n第三行\r\n第四行\r\n第五行\r\n第六行\r\n第七行",
    .body_en = "First line is intentionally long so word wrapping splits cleanly across multiple lines\r\nL2\r\nL3\r\nL4\r\nL5\r\nL6\r\nL7",
    .max_line_px = 500u,
    .max_line_u16 = 24u,
};
static const z52_page_binding_t k_info_bind = {
    &k_z52_widget_info_viewer_page.base, &k_info_w, 6u, 60u, Z52_NAV_POP, 0u, 0u
};
static const z52_page_binding_t k_info_tiny_budget_bind = {
    &k_z52_widget_info_viewer_page.base, &k_info_w, 6u, 61u, Z52_NAV_POP, 0u, 16u /* too tiny -> OOM! */
};

static void test_info_viewer_widget(void) {
    z52_ui_mem_t *mem = z52_ui_mem();
    z52_ui_mem_init(mem, g_pool_raw, 32768u, 16384u, 16384u);
    z52_view_stack_t *vs = z52_ui_view_stack();
    z52_view_stack_init(vs, 0u, 'A', 1u, FW_LANG_ZH);
    z52_view_stack_attach_mem(vs, mem);

    /* OOM on tiny budget rolls back cleanly */
    assert(z52_view_push(vs, &k_info_tiny_budget_bind, 0u) == Z52_VIEW_ERR_OOM);
    assert(vs->depth == 0u && z52_ui_mem_page_used(mem) == 0u);

    /* Normal push builds wrapped lines in page_arena, pop rewinds page_arena to 0! */
    assert(z52_view_push(vs, &k_info_bind, 0u) == Z52_VIEW_OK);
    assert(z52_ui_mem_page_used(mem) > 0u);
    z52_ui_view_snapshot_t snap;
    char buf[64];
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
    assert(snap.row_count == 6u);
    assert(strstr(snap.subtitle, "1/2") != NULL);
    assert((snap.input_caps & Z52_UI_CAP_READONLY) != 0u);
    for (uint32_t i = 0u; i < snap.row_count; i++) {
        const char *ln = snap.format_row(vs, z52_view_current(vs), i, FW_LANG_ZH, buf, sizeof(buf), snap.row_cfg);
        assert(ln != NULL && strchr(ln, '\r') == NULL && strlen(ln) < 51u && z52_ui_utf8_u16_len(ln) <= 24u);
    }
    /* DOWN paginates to page 2/2; UP returns to page 1/2 */
    assert(send_evt(vs, Z52_FW_EVT_DOWN, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
    assert(strstr(snap.subtitle, "2/2") != NULL && snap.row_count >= 1u);
    assert(send_evt(vs, Z52_FW_EVT_UP, 0) == Z52_VIEW_EVT_CONSUMED);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_ZH, &snap));
    assert(strstr(snap.subtitle, "1/2") != NULL);

    /* Language switch to EN rebuilds English wrapped lines AND updates frame->item_count without leaking arena */
    uint32_t used_before_lang = z52_ui_mem_page_used(mem);
    assert(z52_view_on_language_change(vs, FW_LANG_EN) != 0u);
    assert(z52_view_current(vs)->item_count == 6u);
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert(snap.row_count == 6u);
    assert(strcmp(snap.title, "Guide") == 0);
    assert(z52_ui_mem_page_used(mem) == used_before_lang);

    assert(z52_view_pop(vs) == Z52_VIEW_OK);
    assert(vs->depth == 0u && z52_ui_mem_page_used(mem) == 0u);

    /* 5b. FilePicker MUST rescan its own dir even when another FilePicker previously scanned! */
    static const z52_widget_file_picker_t k_fp_a = {
        .title = {"LUT", "LUT"}, .dir = "IMPORT\\PHOTO", .ext_filter = ".cube",
        .browse_io = &k_mock_browse_io,
    };
    static const z52_widget_file_picker_t k_fp_b = {
        .title = {"模型", "Model"}, .dir = "Z52\\PCNNP", .ext_filter = ".PCN",
        .fixed_first_item = {"内置默认", "Stock"},
        .browse_io = &k_mock_browse_io,
    };
    static const z52_page_binding_t k_fp_a_bind = {
        &k_z52_widget_file_picker_page.base, &k_fp_a, 7u, 70u, Z52_NAV_POP, Z52_BIND_F_CARD_BOUND | Z52_BIND_F_USES_UI_POOL, 0u
    };
    static const z52_page_binding_t k_fp_b_bind = {
        &k_z52_widget_file_picker_page.base, &k_fp_b, 7u, 71u, Z52_NAV_POP, Z52_BIND_F_CARD_BOUND | Z52_BIND_F_USES_UI_POOL, 0u
    };
    assert(z52_view_push(vs, &k_fp_a_bind, 0u) == Z52_VIEW_OK);
    assert(z52_view_current(vs)->item_count == 2u && strcmp(g_last_list_dir, "IMPORT\\PHOTO") == 0);
    assert(z52_view_pop(vs) == Z52_VIEW_OK);
    /* Now open different FilePicker B after popping A -> MUST scan PCNNP fresh in page_arena! */
    assert(z52_view_push(vs, &k_fp_b_bind, 0u) == Z52_VIEW_OK);
    assert(strcmp(g_last_list_dir, "Z52\\PCNNP") == 0);
    assert(z52_view_current(vs)->item_count == 2u); /* fixed_first_item + 1 .pcn file */
    assert(z52_widget_build_top_snapshot(vs, FW_LANG_EN, &snap));
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 0u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "Stock") == 0);
    assert(strcmp(snap.format_row(vs, z52_view_current(vs), 1u, FW_LANG_EN, buf, sizeof(buf), snap.row_cfg), "model_v2") == 0);
    assert(z52_view_pop(vs) == Z52_VIEW_OK);
    assert(vs->depth == 0u && z52_ui_mem_page_used(mem) == 0u);
}

int main(void) {
    test_ui_memory_partitions();
    test_transactional_push_oom_and_verified_pop_to();
    test_editing_preview_cancel_retry_async_and_panel_kinds();
    test_confirm_ctx_hardening();
    test_info_viewer_widget();
    printf("UI_V4_C3_ADVERSARIAL_ALL_OK\n");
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
            src = td_p / "test_c3.c"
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
                exe_name="test_c3_pages_pool",
            )
            self.assertIn("UI_V4_C3_ADVERSARIAL_ALL_OK", run.stdout)


if __name__ == "__main__":
    unittest.main()
