#include "z52_view_stack.h"

const z52_page_binding_t *z52_view_frame_binding(const z52_view_frame_t *f) {
    if (!f || f->binding_va == 0ULL) {
        return (const z52_page_binding_t *)0;
    }
    return (const z52_page_binding_t *)(uintptr_t)f->binding_va;
}

static const z52_view_page_desc_t *frame_desc(const z52_view_frame_t *f) {
    const z52_page_binding_t *b = z52_view_frame_binding(f);
    return b ? b->page : (const z52_view_page_desc_t *)0;
}

static const void *frame_cfg(const z52_view_frame_t *f) {
    const z52_page_binding_t *b = z52_view_frame_binding(f);
    return b ? b->config : (const void *)0;
}

static uint16_t page_viewport(const z52_view_page_desc_t *desc) {
    return (desc && desc->viewport_rows > 0u) ? desc->viewport_rows : 6u;
}

static void clamp_scroll(z52_view_frame_t *f, const z52_view_page_desc_t *desc) {
    if (f->item_count == 0u) {
        f->row = 0u;
        f->scroll_top = 0u;
        f->flags |= Z52_VIEW_FRAME_F_EMPTY;
        return;
    }
    f->flags &= (uint16_t)~Z52_VIEW_FRAME_F_EMPTY;
    if (f->row >= f->item_count) {
        f->row = (uint16_t)(f->item_count - 1u);
    }
    uint16_t vp = page_viewport(desc);
    if (f->row < f->scroll_top) {
        f->scroll_top = f->row;
    } else if ((uint32_t)f->row >= (uint32_t)f->scroll_top + (uint32_t)vp) {
        f->scroll_top = (uint16_t)(f->row - vp + 1u);
    }
    if (f->item_count <= vp) {
        f->scroll_top = 0u;
    } else if (f->scroll_top > (uint16_t)(f->item_count - vp)) {
        f->scroll_top = (uint16_t)(f->item_count - vp);
    }
}

static void clear_edit_state(z52_view_stack_t *vs) {
    z52_mem_zero(&vs->edit, sizeof(vs->edit));
}

static uint32_t alloc_page_gen(z52_view_stack_t *vs) {
    vs->next_page_gen++;
    if (vs->next_page_gen == 0u) {
        vs->next_page_gen = 1u;
    }
    return vs->next_page_gen;
}

static uint32_t alloc_edit_gen(z52_view_stack_t *vs) {
    vs->next_edit_gen++;
    if (vs->next_edit_gen == 0u) {
        vs->next_edit_gen = 1u;
    }
    return vs->next_edit_gen;
}

static uint32_t bump_session_gen(z52_view_stack_t *vs) {
    vs->session_gen++;
    if (vs->session_gen == 0u) {
        vs->session_gen = 1u;
    }
    return vs->session_gen;
}

static int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

int32_t z52_view_step_value(
    int32_t current, int32_t delta, int32_t min_val, int32_t max_val, int32_t step, uint8_t cyclic) {
    if (max_val < min_val) {
        max_val = min_val;
    }
    int64_t lo = (int64_t)min_val;
    int64_t hi = (int64_t)max_val;
    int64_t cur = (int64_t)clamp_i32(current, min_val, max_val);
    int64_t st = (step > 0) ? (int64_t)step : 1;
    if (delta == 0 || lo == hi) {
        return (int32_t)cur;
    }
    if (cyclic) {
        int64_t span = hi - lo;
        int64_t count = (span / st) + 1;
        if (count <= 1) {
            return (int32_t)lo;
        }
        int64_t idx = (cur - lo) / st;
        int64_t d = (int64_t)delta % count;
        int64_t nxt = (idx + d) % count;
        if (nxt < 0) nxt += count;
        int64_t val = lo + nxt * st;
        if (val > hi) val = hi;
        return (int32_t)val;
    }
    /* Non-cyclic bounded wide arithmetic: never wraps around, handles non-divisible intervals & zero crossing */
    int64_t prod = (int64_t)delta * st;
    int64_t next64 = cur + prod;
    if (next64 < lo) next64 = lo;
    if (next64 > hi) next64 = hi;
    return (int32_t)next64;
}

static void cancel_active_edit(z52_view_stack_t *vs, const z52_view_frame_t *top) {
    if (!vs || vs->edit.mode == Z52_VIEW_EDIT_NONE) {
        return;
    }
    if (vs->edit.mode == Z52_VIEW_EDIT_NUMBER && top && vs->edit.page_gen == top->page_gen) {
        const z52_view_page_desc_t *desc = frame_desc(top);
        if (desc && desc->on_cancel &&
            ((vs->edit.flags & (Z52_EDIT_F_PREVIEW_ACTIVE | Z52_EDIT_F_PREVIEWABLE)) != 0u)) {
            uint8_t prev_lock = vs->dispatch_lock;
            vs->dispatch_lock = 1u;
            desc->on_cancel(top, vs->edit.target_row, vs->edit.target_item_id, vs->edit.edit_gen, frame_cfg(top));
            vs->dispatch_lock = prev_lock;
        }
    }
    clear_edit_state(vs);
}

void z52_view_cancel_active_edit(z52_view_stack_t *vs) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC || vs->dispatch_lock != 0u) {
        return;
    }
    cancel_active_edit(vs, z52_view_current(vs));
}

static void invoke_preview_for_edit(z52_view_stack_t *vs, const z52_view_frame_t *top) {
    if (!vs || !top || vs->edit.mode != Z52_VIEW_EDIT_NUMBER) {
        return;
    }
    if ((vs->edit.flags & Z52_EDIT_F_PREVIEWABLE) == 0u ||
        (vs->edit.flags & Z52_EDIT_F_PREVIEW_UNAVAIL) != 0u) {
        return;
    }
    const z52_view_page_desc_t *desc = frame_desc(top);
    if (!desc || !desc->on_preview) {
        return;
    }
    vs->dispatch_lock = 1u;
    int prc = desc->on_preview(
        top, vs->edit.target_row, vs->edit.target_item_id,
        vs->edit.staged_val, vs->edit.edit_gen, frame_cfg(top));
    vs->dispatch_lock = 0u;
    if (prc == 0) {
        vs->edit.flags |= Z52_EDIT_F_PREVIEW_ACTIVE;
    } else {
        /* Preview unavailable or failed: revoke partial preview, keep draft editable & cancellable */
        if (desc->on_cancel) {
            vs->dispatch_lock = 1u;
            desc->on_cancel(top, vs->edit.target_row, vs->edit.target_item_id, vs->edit.edit_gen, frame_cfg(top));
            vs->dispatch_lock = 0u;
        }
        vs->edit.flags &= (uint8_t)~Z52_EDIT_F_PREVIEW_ACTIVE;
        vs->edit.flags |= Z52_EDIT_F_PREVIEW_UNAVAIL;
    }
}

static int find_frame_index(const z52_view_stack_t *vs, const z52_view_frame_t *frame) {
    if (!vs || !frame) return -1;
    for (uint32_t i = 0u; i < Z52_VIEW_STACK_MAX_DEPTH; i++) {
        if (&vs->frames[i] == frame) {
            return (int)i;
        }
    }
    return -1;
}

void *z52_view_page_alloc(
    z52_view_stack_t *vs, const z52_view_frame_t *frame, uint32_t size, uint32_t align) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC || !vs->ui_mem || !frame) {
        return NULL;
    }
    int idx = find_frame_index(vs, frame);
    if (idx < 0) {
        return NULL;
    }
    return z52_ui_mem_page_alloc(vs->ui_mem, (uint32_t)idx, frame->page_gen, size, align);
}

int z52_view_page_set_instance(
    z52_view_stack_t *vs, const z52_view_frame_t *frame, void *instance, uint32_t size) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC || !vs->ui_mem || !frame) {
        return Z52_UI_MEM_ERR_ARG;
    }
    int idx = find_frame_index(vs, frame);
    if (idx < 0) {
        return Z52_UI_MEM_ERR_STALE;
    }
    return z52_ui_mem_page_set_instance(vs->ui_mem, (uint32_t)idx, frame->page_gen, instance, size);
}

void *z52_view_page_get_instance(
    const z52_view_stack_t *vs, const z52_view_frame_t *frame) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC || !vs->ui_mem || !frame) {
        return NULL;
    }
    int idx = find_frame_index(vs, frame);
    if (idx < 0) {
        return NULL;
    }
    return z52_ui_mem_page_get_instance(vs->ui_mem, (uint32_t)idx, frame->page_gen);
}

void z52_view_set_status(
    z52_view_stack_t *vs, uint32_t page_gen, uint8_t severity, int32_t code) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC) return;
    vs->status_page_gen = page_gen;
    vs->status_severity = severity;
    vs->status_code     = code;
    vs->pending_dirty  |= Z52_VIEW_DIRTY_STATUS;
}

void z52_view_clear_status(z52_view_stack_t *vs) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC) return;
    vs->status_page_gen = 0u;
    vs->status_severity = Z52_STATUS_NONE;
    vs->status_code     = 0;
}

int z52_view_notify_save_result(
    z52_view_stack_t *vs, uint32_t setting_key, uint32_t save_ver, int rc) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC || save_ver == 0u) {
        return 0;
    }
    /* Ignore stale older notifications so an old failure never overwrites a newer valid state */
    if (vs->last_save_key == setting_key && save_ver < vs->last_save_ver) {
        return 0;
    }
    vs->last_save_key = setting_key;
    vs->last_save_ver = save_ver;
    if (rc == Z52_COMMIT_OK) {
        vs->last_save_state = Z52_EDIT_SAVE_CONFIRMED;
        if (vs->edit.mode == Z52_VIEW_EDIT_NUMBER &&
            vs->edit.save_state == Z52_EDIT_SAVE_FAILED &&
            (setting_key == 0u || vs->edit.target_item_id == 0u || vs->edit.target_item_id == setting_key)) {
            vs->edit.save_state = Z52_EDIT_SAVE_CONFIRMED;
            clear_edit_state(vs);
        }
    } else {
        vs->last_save_state = Z52_EDIT_SAVE_FAILED;
        const z52_view_frame_t *top = z52_view_current(vs);
        if (top) {
            z52_view_set_status(vs, top->page_gen, Z52_STATUS_ERROR, rc);
        }
    }
    vs->pending_dirty |= Z52_VIEW_DIRTY_STATUS;
    return 1;
}

void z52_view_frame_set_list(
    z52_view_frame_t *frame, uint16_t item_count, uint16_t row, uint32_t selected_item_id, uint16_t scroll_top) {
    if (!frame) return;
    frame->item_count = item_count;
    frame->row = row;
    frame->selected_item_id = selected_item_id;
    frame->scroll_top = scroll_top;
    clamp_scroll(frame, frame_desc(frame));
}

void z52_view_stack_init(
    z52_view_stack_t *vs, uint8_t domain, char drive, uint32_t mount_gen, uint8_t language) {
    if (!vs) return;
    uint32_t prev_sess = (vs->magic == Z52_VIEW_STACK_MAGIC) ? vs->session_gen : 0u;
    uint32_t prev_pgen = (vs->magic == Z52_VIEW_STACK_MAGIC) ? vs->next_page_gen : 0u;
    uint32_t prev_egen = (vs->magic == Z52_VIEW_STACK_MAGIC) ? vs->next_edit_gen : 0u;
    z52_ui_mem_t *prev_mem = (vs->magic == Z52_VIEW_STACK_MAGIC) ? vs->ui_mem : (z52_ui_mem_t *)0;
    z52_mem_zero(vs, sizeof(*vs));
    vs->magic           = Z52_VIEW_STACK_MAGIC;
    vs->domain          = domain;
    vs->bound_drive     = (uint8_t)drive;
    vs->bound_mount_gen = mount_gen;
    vs->language        = language;
    vs->session_gen     = prev_sess;
    vs->next_page_gen   = prev_pgen;
    vs->next_edit_gen   = prev_egen;
    vs->ui_mem          = prev_mem;
    if (prev_mem && z52_ui_mem_is_valid(prev_mem)) {
        (void)z52_ui_mem_reset_pages(prev_mem);
    }
    (void)bump_session_gen(vs);
}

void z52_view_stack_attach_mem(z52_view_stack_t *vs, z52_ui_mem_t *ui_mem) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC) return;
    vs->ui_mem = ui_mem;
}

static uint16_t compute_frame_flags(const z52_page_binding_t *binding) {
    uint16_t f = 0u;
    if ((binding->flags & Z52_BIND_F_CARD_BOUND) != 0u ||
        (binding->page && (binding->page->flags & Z52_VIEW_PAGE_F_CARD_BOUND) != 0u)) {
        f |= Z52_VIEW_FRAME_F_CARD_BOUND;
    }
    return f;
}

/* Transactional PUSH:
 *   1. Check depth & arena budget (leaving parent completely untouched on failure).
 *   2. Open page_arena mark for child at depth = vs->depth.
 *   3. Construct candidate child frame & invoke on_enter().
 *   4. On failure: rewind mark, zero candidate frame, keep parent focus/draft/depth intact!
 *   5. On success: cancel any active parent edit, pause parent, increment depth, publish! */
int z52_view_push(
    z52_view_stack_t *vs, const z52_page_binding_t *binding, uint32_t param) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC || !binding || !binding->page) {
        return Z52_VIEW_ERR_ARG;
    }
    if (vs->dispatch_lock != 0u) {
        vs->recursive_blocks++;
        return Z52_VIEW_ERR_RECURSIVE;
    }
    if (vs->depth >= Z52_VIEW_STACK_MAX_DEPTH) {
        vs->stack_full_count++;
        vs->push_fail_count++;
        vs->last_status = (uint8_t)(-Z52_VIEW_ERR_STACK_FULL);
        if (vs->depth > 0u) {
            z52_view_set_status(vs, vs->frames[vs->depth - 1u].page_gen, Z52_STATUS_ERROR, Z52_VIEW_ERR_STACK_FULL);
        }
        return Z52_VIEW_ERR_STACK_FULL;
    }

    uint32_t child_depth = (uint32_t)vs->depth;
    uint32_t child_pgen  = alloc_page_gen(vs);

    /* Open page_arena scope for candidate child before pausing parent */
    int mem_opened = 0;
    if (vs->ui_mem && z52_ui_mem_is_valid(vs->ui_mem)) {
        uint32_t req_budget = (uint32_t)binding->arena_budget;
        if ((binding->flags & Z52_BIND_F_USES_UI_POOL) != 0u && !vs->ui_mem->pool_attached) {
            vs->push_fail_count++;
            vs->last_status = (uint8_t)(-Z52_VIEW_ERR_OOM);
            if (vs->depth > 0u) {
                z52_view_set_status(vs, vs->frames[vs->depth - 1u].page_gen, Z52_STATUS_ERROR, Z52_VIEW_ERR_OOM);
            }
            return Z52_VIEW_ERR_OOM;
        }
        int mrc = z52_ui_mem_page_begin(vs->ui_mem, child_depth, child_pgen, req_budget);
        if (mrc != Z52_UI_MEM_OK) {
            vs->push_fail_count++;
            int err = (mrc == Z52_UI_MEM_ERR_OOM) ? Z52_VIEW_ERR_OOM : Z52_VIEW_ERR_STACK_FULL;
            vs->last_status = (uint8_t)(-err);
            if (vs->depth > 0u) {
                z52_view_set_status(vs, vs->frames[vs->depth - 1u].page_gen, Z52_STATUS_ERROR, err);
            }
            return err;
        }
        mem_opened = 1;
    } else if ((binding->flags & Z52_BIND_F_USES_UI_POOL) != 0u) {
        vs->push_fail_count++;
        vs->last_status = (uint8_t)(-Z52_VIEW_ERR_OOM);
        if (vs->depth > 0u) {
            z52_view_set_status(vs, vs->frames[vs->depth - 1u].page_gen, Z52_STATUS_ERROR, Z52_VIEW_ERR_OOM);
        }
        return Z52_VIEW_ERR_OOM;
    }

    z52_view_frame_t *child = &vs->frames[child_depth];
    z52_mem_zero(child, sizeof(*child));
    child->feature_id = binding->feature_id;
    child->page_id    = binding->page_id;
    child->flags      = compute_frame_flags(binding);
    child->page_gen   = child_pgen;
    child->param      = param;
    child->binding_va = (uint64_t)(uintptr_t)binding;

    int enter_rc = Z52_VIEW_OK;
    if (binding->page->on_enter) {
        vs->dispatch_lock = 1u;
        enter_rc = binding->page->on_enter(vs, child, binding->config);
        vs->dispatch_lock = 0u;
    }

    if (enter_rc != Z52_VIEW_OK) {
        /* Transactional rollback: rewind child's arena mark & keep parent 100% untouched */
        if (mem_opened) {
            (void)z52_ui_mem_page_end(vs->ui_mem, child_depth, child_pgen);
        }
        z52_mem_zero(child, sizeof(*child));
        vs->push_fail_count++;
        vs->last_status = (uint8_t)((enter_rc < 0) ? (-enter_rc) : enter_rc);
        if (vs->depth > 0u) {
            z52_view_set_status(vs, vs->frames[vs->depth - 1u].page_gen, Z52_STATUS_ERROR, enter_rc);
        }
        return enter_rc;
    }

    /* Child prepared cleanly: now pause parent and commit new stack top */
    if (vs->depth > 0u) {
        z52_view_frame_t *parent = &vs->frames[vs->depth - 1u];
        const z52_view_page_desc_t *pdesc = frame_desc(parent);
        cancel_active_edit(vs, parent);
        parent->flags |= Z52_VIEW_FRAME_F_PAUSED;
        if (pdesc && pdesc->on_pause) {
            vs->dispatch_lock = 1u;
            pdesc->on_pause(vs, parent, frame_cfg(parent));
            vs->dispatch_lock = 0u;
        }
    } else {
        clear_edit_state(vs);
    }

    vs->depth++;
    clamp_scroll(child, binding->page);
    vs->last_status = 0u;
    vs->pending_dirty |= (Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE);
    return Z52_VIEW_OK;
}

static void resume_top_frame(z52_view_stack_t *vs) {
    if (vs->depth == 0u) return;
    z52_view_frame_t *parent = &vs->frames[vs->depth - 1u];
    const z52_view_page_desc_t *pdesc = frame_desc(parent);
    uint16_t saved_row     = parent->row;
    uint16_t saved_scroll  = parent->scroll_top;
    uint32_t saved_item_id = parent->selected_item_id;
    parent->flags &= (uint16_t)~Z52_VIEW_FRAME_F_PAUSED;

    if (pdesc && pdesc->on_resume) {
        vs->dispatch_lock = 1u;
        pdesc->on_resume(vs, parent, frame_cfg(parent));
        vs->dispatch_lock = 0u;
    }
    /* Restore position by stable item_id first; fallback to nearest valid row or empty-safe state. */
    if (pdesc && pdesc->resolve_item_row) {
        uint32_t resolved_row = saved_row;
        uint32_t resolved_cnt = parent->item_count;
        vs->dispatch_lock = 1u;
        int found = pdesc->resolve_item_row(parent, saved_item_id, &resolved_row, &resolved_cnt, frame_cfg(parent));
        vs->dispatch_lock = 0u;
        parent->item_count = (resolved_cnt > 0xFFFFu) ? 0xFFFFu : (uint16_t)resolved_cnt;
        if (parent->item_count == 0u) {
            parent->row = 0u;
            parent->scroll_top = 0u;
            parent->selected_item_id = 0u;
        } else if (found && resolved_row < parent->item_count) {
            parent->row = (uint16_t)resolved_row;
            parent->scroll_top = saved_scroll;
        } else {
            parent->row = (resolved_row < parent->item_count)
                ? (uint16_t)resolved_row
                : (uint16_t)(parent->item_count - 1u);
            parent->scroll_top = saved_scroll;
            parent->selected_item_id = 0u;
        }
    }
    clamp_scroll(parent, pdesc);
    vs->pending_dirty |= (Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE);
}

static void exit_and_unwind_top(z52_view_stack_t *vs) {
    uint32_t idx = (uint32_t)vs->depth - 1u;
    z52_view_frame_t *top = &vs->frames[idx];
    const z52_view_page_desc_t *tdesc = frame_desc(top);
    uint32_t top_pgen = top->page_gen;

    cancel_active_edit(vs, top);
    if (tdesc && tdesc->on_exit) {
        vs->dispatch_lock = 1u;
        tdesc->on_exit(vs, top, frame_cfg(top));
        vs->dispatch_lock = 0u;
    }
    if (vs->ui_mem && z52_ui_mem_is_valid(vs->ui_mem)) {
        (void)z52_ui_mem_page_end(vs->ui_mem, idx, top_pgen);
    }
    if (vs->status_page_gen == top_pgen) {
        z52_view_clear_status(vs);
    }
    z52_mem_zero(top, sizeof(*top));
    vs->depth--;
}

int z52_view_pop(z52_view_stack_t *vs) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC) {
        return Z52_VIEW_ERR_ARG;
    }
    if (vs->dispatch_lock != 0u) {
        vs->recursive_blocks++;
        return Z52_VIEW_ERR_RECURSIVE;
    }
    if (vs->depth == 0u || vs->depth > Z52_VIEW_STACK_MAX_DEPTH) {
        return Z52_VIEW_ERR_STACK_EMPTY;
    }

    exit_and_unwind_top(vs);
    resume_top_frame(vs);
    return Z52_VIEW_OK;
}

int z52_view_pop_to(
    z52_view_stack_t *vs, const z52_page_binding_t *target_binding, uint32_t target_page_gen) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC || !target_binding || target_page_gen == 0u) {
        return Z52_VIEW_ERR_ARG;
    }
    if (vs->dispatch_lock != 0u) {
        vs->recursive_blocks++;
        return Z52_VIEW_ERR_RECURSIVE;
    }
    if (vs->depth == 0u || vs->depth > Z52_VIEW_STACK_MAX_DEPTH) {
        return Z52_VIEW_ERR_STACK_EMPTY;
    }

    /* Verify target ancestor exists on current stack with exact (binding, page_gen) */
    int target_idx = -1;
    uint64_t want_va = (uint64_t)(uintptr_t)target_binding;
    for (uint32_t i = 0u; i < (uint32_t)vs->depth; i++) {
        if (vs->frames[i].binding_va == want_va && vs->frames[i].page_gen == target_page_gen) {
            target_idx = (int)i;
            break;
        }
    }
    if (target_idx < 0) {
        return Z52_VIEW_ERR_STALE_TARGET;
    }

    if ((uint32_t)(target_idx + 1) == (uint32_t)vs->depth) {
        /* Already at target frame */
        vs->pending_dirty |= Z52_VIEW_DIRTY_FULL;
        return Z52_VIEW_OK;
    }

    while ((uint32_t)vs->depth > (uint32_t)(target_idx + 1)) {
        exit_and_unwind_top(vs);
    }
    resume_top_frame(vs);
    return Z52_VIEW_OK;
}

int z52_view_replace(
    z52_view_stack_t *vs, const z52_page_binding_t *binding, uint32_t param) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC || !binding || !binding->page) {
        return Z52_VIEW_ERR_ARG;
    }
    if (vs->dispatch_lock != 0u) {
        vs->recursive_blocks++;
        return Z52_VIEW_ERR_RECURSIVE;
    }
    if (vs->depth == 0u || vs->depth > Z52_VIEW_STACK_MAX_DEPTH) {
        return Z52_VIEW_ERR_STACK_EMPTY;
    }

    /* Pre-check pool attachment & post-unwind arena budget BEFORE tearing down current top */
    uint32_t idx = (uint32_t)vs->depth - 1u;
    if ((binding->flags & Z52_BIND_F_USES_UI_POOL) != 0u &&
        (!vs->ui_mem || !z52_ui_mem_is_valid(vs->ui_mem) || !vs->ui_mem->pool_attached)) {
        vs->push_fail_count++;
        return Z52_VIEW_ERR_OOM;
    }
    if (binding->arena_budget > 0u && vs->ui_mem && z52_ui_mem_is_valid(vs->ui_mem)) {
        if (!vs->ui_mem->pool_attached) {
            vs->push_fail_count++;
            return Z52_VIEW_ERR_OOM;
        }
        uint32_t base_used = (idx < Z52_UI_MEM_MAX_PAGES && vs->ui_mem->pages[idx].active)
            ? vs->ui_mem->pages[idx].used_at_enter
            : z52_ui_mem_page_used(vs->ui_mem);
        uint32_t avail_after_pop = (vs->ui_mem->page_arena.capacity >= base_used)
            ? (vs->ui_mem->page_arena.capacity - base_used)
            : 0u;
        if ((uint32_t)binding->arena_budget > avail_after_pop) {
            vs->push_fail_count++;
            z52_view_set_status(vs, vs->frames[idx].page_gen, Z52_STATUS_ERROR, Z52_VIEW_ERR_OOM);
            return Z52_VIEW_ERR_OOM;
        }
    }

    exit_and_unwind_top(vs);

    /* Push replacement into exact same depth */
    uint32_t new_pgen = alloc_page_gen(vs);
    int mem_opened = 0;
    if (vs->ui_mem && z52_ui_mem_is_valid(vs->ui_mem)) {
        int mrc = z52_ui_mem_page_begin(vs->ui_mem, idx, new_pgen, (uint32_t)binding->arena_budget);
        if (mrc != Z52_UI_MEM_OK) {
            vs->push_fail_count++;
            resume_top_frame(vs);
            return Z52_VIEW_ERR_OOM;
        }
        mem_opened = 1;
    }

    z52_view_frame_t *slot = &vs->frames[idx];
    z52_mem_zero(slot, sizeof(*slot));
    slot->feature_id = binding->feature_id;
    slot->page_id    = binding->page_id;
    slot->flags      = compute_frame_flags(binding);
    slot->page_gen   = new_pgen;
    slot->param      = param;
    slot->binding_va = (uint64_t)(uintptr_t)binding;

    int enter_rc = Z52_VIEW_OK;
    if (binding->page->on_enter) {
        vs->dispatch_lock = 1u;
        enter_rc = binding->page->on_enter(vs, slot, binding->config);
        vs->dispatch_lock = 0u;
    }
    if (enter_rc != Z52_VIEW_OK) {
        if (mem_opened) {
            (void)z52_ui_mem_page_end(vs->ui_mem, idx, new_pgen);
        }
        z52_mem_zero(slot, sizeof(*slot));
        vs->push_fail_count++;
        resume_top_frame(vs);
        return enter_rc;
    }

    vs->depth++;
    clamp_scroll(slot, binding->page);
    vs->pending_dirty |= (Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE);
    return Z52_VIEW_OK;
}

const z52_view_frame_t *z52_view_current(const z52_view_stack_t *vs) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC || vs->depth == 0u || vs->depth > Z52_VIEW_STACK_MAX_DEPTH) {
        return (const z52_view_frame_t *)0;
    }
    return &vs->frames[vs->depth - 1u];
}

uint32_t z52_view_refresh(z52_view_stack_t *vs, uint32_t dirty_mask) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC) {
        return Z52_VIEW_DIRTY_NONE;
    }
    uint32_t merged = dirty_mask | (uint32_t)vs->pending_dirty;
    vs->pending_dirty = 0u;
    if (merged == Z52_VIEW_DIRTY_NONE || vs->depth == 0u || vs->depth > Z52_VIEW_STACK_MAX_DEPTH) {
        return Z52_VIEW_DIRTY_NONE;
    }
    const z52_view_frame_t *top = &vs->frames[vs->depth - 1u];
    const z52_view_page_desc_t *desc = frame_desc(top);
    if (!desc || !desc->on_refresh) {
        return merged;
    }
    uint8_t prev_lock = vs->dispatch_lock;
    vs->dispatch_lock = 1u;
    uint32_t applied = desc->on_refresh(top, merged, frame_cfg(top));
    vs->dispatch_lock = prev_lock;
    return applied;
}

void z52_view_reset(z52_view_stack_t *vs, uint32_t reason) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC) {
        return;
    }
    if (vs->dispatch_lock != 0u) {
        vs->recursive_blocks++;
        return;
    }
    if (vs->depth > Z52_VIEW_STACK_MAX_DEPTH) {
        vs->depth = Z52_VIEW_STACK_MAX_DEPTH;
    }

    if (reason == Z52_VIEW_RESET_NORMAL) {
        /* Unwind top-to-bottom calling on_cancel (if editing) + on_exit once per frame (never on_resume). */
        while (vs->depth > 0u) {
            exit_and_unwind_top(vs);
        }
    } else {
        /* Warm resume: NEVER invoke callbacks on stale frames.
         * Card swap: revoke live hardware preview if active, then wipe frames immediately. */
        if (reason == Z52_VIEW_RESET_CARD_SWAP && vs->depth > 0u &&
            vs->edit.mode == Z52_VIEW_EDIT_NUMBER &&
            (vs->edit.flags & Z52_EDIT_F_PREVIEW_ACTIVE) != 0u) {
            cancel_active_edit(vs, &vs->frames[vs->depth - 1u]);
        } else {
            clear_edit_state(vs);
        }
        z52_mem_zero(vs->frames, sizeof(vs->frames));
        vs->depth = 0u;
    }

    /* Rewind ONLY page_arena; obj_block and draw_batch stay reserved until driver confirms removal */
    if (vs->ui_mem && z52_ui_mem_is_valid(vs->ui_mem)) {
        (void)z52_ui_mem_reset_pages(vs->ui_mem);
    }
    z52_view_clear_status(vs);
    vs->pending_dirty = 0u;
    (void)bump_session_gen(vs);
}

uint32_t z52_view_on_language_change(z52_view_stack_t *vs, uint8_t new_language) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC) {
        return Z52_VIEW_DIRTY_NONE;
    }
    vs->language = new_language;
    /* If active edit target disappeared or became hidden/disabled, cancel cleanly with 0 writes. */
    if (vs->depth > 0u && vs->edit.mode != Z52_VIEW_EDIT_NONE) {
        z52_view_frame_t *top = &vs->frames[vs->depth - 1u];
        const z52_view_page_desc_t *desc = frame_desc(top);
        if (desc && desc->resolve_item_row && vs->edit.target_item_id != 0u) {
            uint32_t rrow = top->row;
            uint32_t rcnt = top->item_count;
            vs->dispatch_lock = 1u;
            int found = desc->resolve_item_row(top, vs->edit.target_item_id, &rrow, &rcnt, frame_cfg(top));
            vs->dispatch_lock = 0u;
            if (!found) {
                cancel_active_edit(vs, top);
                if (rcnt > 0u && rrow < rcnt) {
                    top->row = (uint16_t)rrow;
                }
            } else if (rrow < rcnt) {
                vs->edit.target_row = (uint16_t)rrow;
                top->row = (uint16_t)rrow;
            }
        }
    }
    /* Never clears the stack or alters settings; refreshes current view only. */
    return z52_view_refresh(vs, Z52_VIEW_DIRTY_LANGUAGE | Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE);
}

/* ---- Native C1.20 event normalization & unified event router ---- */

int z52_view_normalize_fw_event(
    uint32_t fw_event_code,
    int16_t  dial_steps,
    uint8_t  domain,
    uint32_t session_gen,
    uint32_t page_gen,
    uint32_t mount_gen,
    z52_ui_action_t *out_act) {
    if (!out_act) return 0;
    z52_mem_zero(out_act, sizeof(*out_act));
    out_act->domain      = domain;
    out_act->session_gen = session_gen;
    out_act->page_gen    = page_gen;
    out_act->mount_gen   = mount_gen;

    int32_t abs_steps = (dial_steps > 0)
        ? (int32_t)dial_steps
        : (dial_steps < 0 ? -(int32_t)dial_steps : 1);
    int16_t steps = (abs_steps > 32767) ? (int16_t)32767 : (int16_t)abs_steps;

    switch (fw_event_code) {
        case Z52_FW_EVT_UP:
            out_act->kind   = Z52_UI_ACT_MOVE_UP;
            out_act->source = Z52_UI_SRC_KEY;
            out_act->delta  = -1;
            return 1;
        case Z52_FW_EVT_DOWN:
            out_act->kind   = Z52_UI_ACT_MOVE_DOWN;
            out_act->source = Z52_UI_SRC_KEY;
            out_act->delta  = 1;
            return 1;
        case Z52_FW_EVT_LEFT:
            out_act->kind   = Z52_UI_ACT_MOVE_LEFT;
            out_act->source = Z52_UI_SRC_KEY;
            out_act->delta  = -1;
            return 1;
        case Z52_FW_EVT_RIGHT:
            out_act->kind   = Z52_UI_ACT_MOVE_RIGHT;
            out_act->source = Z52_UI_SRC_KEY;
            out_act->delta  = 1;
            return 1;
        case Z52_FW_EVT_OK:
            out_act->kind   = Z52_UI_ACT_CONFIRM;
            out_act->source = Z52_UI_SRC_KEY;
            return 1;
        case Z52_FW_EVT_TOUCH_OK:
            out_act->kind   = Z52_UI_ACT_CONFIRM;
            out_act->source = Z52_UI_SRC_TOUCH;
            return 1;
        case Z52_FW_EVT_TOUCH_DOWN:
            out_act->kind   = Z52_UI_ACT_TOUCH_HIT;
            out_act->source = Z52_UI_SRC_TOUCH;
            return 1;
        case Z52_FW_EVT_BACK:
            out_act->kind   = Z52_UI_ACT_BACK;
            out_act->source = Z52_UI_SRC_KEY;
            return 1;
        case Z52_FW_EVT_MAIN_DIAL_L:
            out_act->kind   = Z52_UI_ACT_ADJUST;
            out_act->source = Z52_UI_SRC_DIAL_MAIN;
            out_act->delta  = (int16_t)-steps;
            return 1;
        case Z52_FW_EVT_MAIN_DIAL_R:
            out_act->kind   = Z52_UI_ACT_ADJUST;
            out_act->source = Z52_UI_SRC_DIAL_MAIN;
            out_act->delta  = steps;
            return 1;
        case Z52_FW_EVT_SUB_DIAL_L:
            out_act->kind   = Z52_UI_ACT_ADJUST;
            out_act->source = Z52_UI_SRC_DIAL_SUB;
            out_act->delta  = (int16_t)-steps;
            return 1;
        case Z52_FW_EVT_SUB_DIAL_R:
            out_act->kind   = Z52_UI_ACT_ADJUST;
            out_act->source = Z52_UI_SRC_DIAL_SUB;
            out_act->delta  = steps;
            return 1;
        case Z52_FW_EVT_MENU:
            out_act->kind   = Z52_UI_ACT_EXIT;
            out_act->source = Z52_UI_SRC_KEY;
            out_act->delta  = 0; /* Soft exit: cancels active edit/confirm first, closes in browse mode */
            return 1;
        case Z52_FW_EVT_HALF_PRESS_EXIT:
            out_act->kind   = Z52_UI_ACT_EXIT;
            out_act->source = Z52_UI_SRC_KEY;
            out_act->delta  = 1; /* Hard forced exit: always cancels & unwinds entire stack */
            return 1;
        default:
            out_act->kind = Z52_UI_ACT_NONE;
            return 0; /* Unmanaged native event -> passthrough */
    }
}

static int invoke_commit(
    z52_view_stack_t *vs,
    const z52_view_frame_t *top,
    const z52_view_page_desc_t *desc,
    z52_view_commit_t *commit) {
    if (!desc || !desc->on_commit) {
        vs->commit_count++;
        return Z52_COMMIT_OK;
    }
    vs->dispatch_lock = 1u;
    int rc = desc->on_commit(top, commit, frame_cfg(top));
    vs->dispatch_lock = 0u;
    if (rc == Z52_COMMIT_OK || rc == Z52_COMMIT_APPLIED_PENDING) {
        vs->commit_count++;
    }
    return rc;
}

static int apply_post_commit_nav(
    z52_view_stack_t *vs,
    uint8_t nav,
    const z52_page_binding_t *pop_target_binding,
    uint32_t pop_target_gen,
    uint32_t dirty_mask) {
    if (nav == Z52_NAV_DEFAULT && vs->depth > 0u) {
        const z52_page_binding_t *tb = z52_view_frame_binding(&vs->frames[vs->depth - 1u]);
        nav = tb ? tb->commit_nav : Z52_NAV_STAY;
        if (nav == Z52_NAV_DEFAULT) nav = Z52_NAV_STAY;
    }
    switch (nav) {
        case Z52_NAV_POP:
            if (vs->depth > 1u) {
                (void)z52_view_pop(vs);
                (void)z52_view_refresh(vs, dirty_mask | Z52_VIEW_DIRTY_FULL);
                return Z52_VIEW_EVT_CONSUMED;
            }
            z52_view_reset(vs, Z52_VIEW_RESET_NORMAL);
            return Z52_VIEW_EVT_CLOSED;

        case Z52_NAV_POP_TO:
            if (z52_view_pop_to(vs, pop_target_binding, pop_target_gen) == Z52_VIEW_OK) {
                (void)z52_view_refresh(vs, dirty_mask | Z52_VIEW_DIRTY_FULL);
                return Z52_VIEW_EVT_CONSUMED;
            }
            /* Stale ancestor target: do NOT cross-pop blindly; refresh current frame */
            (void)z52_view_refresh(vs, dirty_mask | Z52_VIEW_DIRTY_STATUS);
            return Z52_VIEW_EVT_CONSUMED;

        case Z52_NAV_PUSH:
            if (pop_target_binding && z52_view_push(vs, pop_target_binding, 0u) == Z52_VIEW_OK) {
                (void)z52_view_refresh(vs, dirty_mask | Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE);
                return Z52_VIEW_EVT_CONSUMED;
            }
            (void)z52_view_refresh(vs, dirty_mask | Z52_VIEW_DIRTY_STATUS);
            return Z52_VIEW_EVT_CONSUMED;

        case Z52_NAV_CLOSE:
            z52_view_reset(vs, Z52_VIEW_RESET_NORMAL);
            return Z52_VIEW_EVT_CLOSED;

        case Z52_NAV_STAY:
        default:
            (void)z52_view_refresh(vs, dirty_mask | Z52_VIEW_DIRTY_ROW | Z52_VIEW_DIRTY_STATUS);
            return Z52_VIEW_EVT_CONSUMED;
    }
}

int z52_view_dispatch_event(
    z52_view_stack_t      *vs,
    const z52_ui_action_t *act,
    uint32_t               current_mount_gen) {
    if (!vs || vs->magic != Z52_VIEW_STACK_MAGIC || !act) {
        return Z52_VIEW_EVT_PASSTHROUGH;
    }
    if (act->kind == Z52_UI_ACT_NONE) {
        return Z52_VIEW_EVT_PASSTHROUGH;
    }
    if (vs->dispatch_lock != 0u) {
        vs->recursive_blocks++;
        return Z52_VIEW_EVT_DROPPED_STALE;
    }
    if (vs->depth == 0u || vs->depth > Z52_VIEW_STACK_MAX_DEPTH) {
        vs->dropped_events++;
        return Z52_VIEW_EVT_DROPPED_STALE;
    }

    z52_view_frame_t *top = &vs->frames[vs->depth - 1u];
    const z52_page_binding_t *binding = z52_view_frame_binding(top);
    const z52_view_page_desc_t *desc = binding ? binding->page : (const z52_view_page_desc_t *)0;
    if (!binding || !desc) {
        vs->dropped_events++;
        return Z52_VIEW_EVT_DROPPED_STALE;
    }

    /* 1. Card-swap / mount_gen invalidation check (covers top & any card-bound ancestor, 0 commits) */
    if (vs->bound_mount_gen != 0u && current_mount_gen != vs->bound_mount_gen) {
        int has_card_bound = (vs->edit.mode == Z52_VIEW_EDIT_CONFIRM);
        for (uint32_t i = 0u; i < (uint32_t)vs->depth && !has_card_bound; i++) {
            if ((vs->frames[i].flags & Z52_VIEW_FRAME_F_CARD_BOUND) != 0u) {
                has_card_bound = 1;
            }
        }
        if (has_card_bound) {
            z52_view_reset(vs, Z52_VIEW_RESET_CARD_SWAP);
            vs->dropped_events++;
            return Z52_VIEW_EVT_DROPPED_STALE;
        }
    }

    /* 2. Ownership & generation validation */
    if (act->domain != vs->domain ||
        act->session_gen != vs->session_gen ||
        act->page_gen != top->page_gen) {
        vs->dropped_events++;
        return Z52_VIEW_EVT_DROPPED_STALE;
    }
    if (act->feature_id != 0u && act->feature_id != top->feature_id) {
        vs->dropped_events++;
        return Z52_VIEW_EVT_DROPPED_STALE;
    }
    if (act->mount_gen != 0u && vs->bound_mount_gen != 0u && act->mount_gen != vs->bound_mount_gen) {
        vs->dropped_events++;
        return Z52_VIEW_EVT_DROPPED_STALE;
    }
    if (act->has_row) {
        if (top->item_count == 0u || act->row >= top->item_count) {
            vs->dropped_events++;
            return Z52_VIEW_EVT_DROPPED_STALE;
        }
    }

    /* Clear expired status notice on the next valid user action */
    if (vs->status_severity != Z52_STATUS_NONE) {
        z52_view_clear_status(vs);
    }

    /* Global exit action:
     *   - Hard forced exit (half-press, delta != 0): always cancel preview & unwind entire stack.
     *   - Soft MENU (0x2AA, delta == 0): cancel active edit/confirm first (0 writes, stay in browse),
     *     otherwise unwind entire stack cleanly. */
    if (act->kind == Z52_UI_ACT_EXIT) {
        if (act->delta == 0 && vs->edit.mode != Z52_VIEW_EDIT_NONE) {
            cancel_active_edit(vs, top);
            (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_STATUS);
            return Z52_VIEW_EVT_CONSUMED;
        }
        z52_view_reset(vs, Z52_VIEW_RESET_NORMAL);
        return Z52_VIEW_EVT_CLOSED;
    }

    /* 3. Highest priority: active in-place confirmation (Back ONLY cancels confirm, never pops page) */
    if (vs->edit.mode == Z52_VIEW_EDIT_CONFIRM) {
        if (vs->edit.page_gen != top->page_gen ||
            (vs->bound_mount_gen != 0u && vs->edit.mount_gen != current_mount_gen)) {
            clear_edit_state(vs);
            vs->dropped_events++;
            return Z52_VIEW_EVT_DROPPED_STALE;
        }
        if (act->kind == Z52_UI_ACT_BACK || act->kind == Z52_UI_ACT_MOVE_LEFT) {
            clear_edit_state(vs);
            (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_ROW | Z52_VIEW_DIRTY_STATUS);
            return Z52_VIEW_EVT_CONSUMED;
        }
        if (act->kind == Z52_UI_ACT_CONFIRM) {
            /* If cursor moved away from the pending confirmation row, drop stale confirm with ZERO writes
             * and NEVER fall through to execute another row! */
            if (top->row != vs->edit.target_row) {
                clear_edit_state(vs);
                vs->dropped_events++;
                (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_ROW | Z52_VIEW_DIRTY_STATUS);
                return Z52_VIEW_EVT_DROPPED_STALE;
            } else {
                if (top->item_count == 0u || vs->edit.target_row >= top->item_count) {
                    clear_edit_state(vs);
                    vs->dropped_events++;
                    return Z52_VIEW_EVT_DROPPED_STALE;
                }
                if (desc->get_state_ver) {
                    uint32_t cur_ver = desc->get_state_ver(top, vs->edit.target_row, binding->config);
                    if (cur_ver != vs->edit.state_ver) {
                        clear_edit_state(vs);
                        vs->dropped_events++;
                        return Z52_VIEW_EVT_DROPPED_STALE;
                    }
                }
                z52_view_commit_t c;
                z52_mem_zero(&c, sizeof(c));
                c.kind               = Z52_VIEW_COMMIT_CONFIRM;
                c.post_nav           = vs->edit.post_nav;
                c.row                = vs->edit.target_row;
                c.item_id            = vs->edit.target_item_id;
                c.target_slot        = vs->edit.target_slot;
                c.value              = vs->edit.staged_val;
                c.state_ver          = vs->edit.state_ver;
                c.edit_gen           = vs->edit.edit_gen;
                c.pop_target_binding = vs->edit.pop_target_binding;
                c.pop_target_gen     = vs->edit.pop_target_gen;

                int rc = invoke_commit(vs, top, desc, &c);
                if (rc == Z52_COMMIT_OK || rc == Z52_COMMIT_APPLIED_PENDING) {
                    clear_edit_state(vs);
                    return apply_post_commit_nav(
                        vs, c.post_nav, c.pop_target_binding, c.pop_target_gen,
                        Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_STATUS);
                }
                /* Commit failed: retain retryable confirmation state & surface error status */
                z52_view_set_status(vs, top->page_gen, Z52_STATUS_ERROR, rc);
                (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_STATUS);
                return Z52_VIEW_EVT_COMMIT_FAILED;
            }
        } else {
            /* Consume other keys without leaking while confirming */
            return Z52_VIEW_EVT_CONSUMED;
        }
    }

    /* 4. Second priority: active in-place edit (adjust stages + previews; BACK cancels 0 writes; OK commits once) */
    if (vs->edit.mode == Z52_VIEW_EDIT_NUMBER) {
        if (vs->edit.page_gen != top->page_gen ||
            (vs->edit.mount_gen != 0u && vs->edit.mount_gen != current_mount_gen)) {
            int swapped = (vs->edit.mount_gen != 0u && vs->edit.mount_gen != current_mount_gen);
            cancel_active_edit(vs, top);
            if (swapped) {
                vs->bound_mount_gen = current_mount_gen;
            }
            vs->dropped_events++;
            (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_STATUS);
            return Z52_VIEW_EVT_DROPPED_STALE;
        }
        if (act->kind == Z52_UI_ACT_BACK) {
            /* Physical cancel (MENU/BACK): revoke preview & discard draft with ZERO writes */
            cancel_active_edit(vs, top);
            (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_STATUS);
            return Z52_VIEW_EVT_CONSUMED;
        }
        if (act->kind == Z52_UI_ACT_ADJUST ||
            act->kind == Z52_UI_ACT_MOVE_UP ||
            act->kind == Z52_UI_ACT_MOVE_DOWN ||
            act->kind == Z52_UI_ACT_MOVE_LEFT ||
            act->kind == Z52_UI_ACT_MOVE_RIGHT) {
            int32_t d = (act->kind == Z52_UI_ACT_MOVE_UP || act->kind == Z52_UI_ACT_MOVE_RIGHT)
                ? 1
                : ((act->kind == Z52_UI_ACT_MOVE_DOWN || act->kind == Z52_UI_ACT_MOVE_LEFT)
                    ? -1
                    : (int32_t)act->delta);
            int32_t next_v = z52_view_step_value(
                vs->edit.staged_val, d,
                vs->edit.min_val, vs->edit.max_val, vs->edit.step,
                (uint8_t)((vs->edit.flags & Z52_EDIT_F_CYCLIC) != 0u));
            if (vs->edit.save_state == Z52_EDIT_SAVE_FAILED && next_v != vs->edit.staged_val) {
                /* User edited to a new value after a prior save failure -> fresh commit required */
                vs->edit.save_state = Z52_EDIT_SAVE_NONE;
                vs->edit.flags &= (uint8_t)~Z52_EDIT_F_COMMITTED;
            }
            vs->edit.staged_val = next_v;
            vs->edit.dirty = (vs->edit.staged_val != vs->edit.orig_val) ? 1u : 0u;
            invoke_preview_for_edit(vs, top);
            (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_ROW | Z52_VIEW_DIRTY_STATUS);
            return Z52_VIEW_EVT_CONSUMED;
        }
        if (act->kind == Z52_UI_ACT_CONFIRM) {
            /* Guard against duplicate OK commit */
            if ((vs->edit.flags & Z52_EDIT_F_COMMITTED) != 0u &&
                vs->edit.save_state != Z52_EDIT_SAVE_FAILED) {
                clear_edit_state(vs);
                (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_ROW);
                return Z52_VIEW_EVT_CONSUMED;
            }

            /* Retry-save-only path when business already applied but persistence failed */
            if (vs->edit.save_state == Z52_EDIT_SAVE_FAILED) {
                /* Verify business state has NOT been superseded before retrying stale save! */
                if (desc->get_state_ver) {
                    uint32_t cur_ver = desc->get_state_ver(top, vs->edit.target_row, binding->config);
                    if (cur_ver != vs->edit.state_ver) {
                        cancel_active_edit(vs, top);
                        vs->dropped_events++;
                        (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_STATUS);
                        return Z52_VIEW_EVT_DROPPED_STALE;
                    }
                }
                z52_view_commit_t c;
                z52_mem_zero(&c, sizeof(c));
                c.kind               = Z52_VIEW_COMMIT_EDIT;
                c.post_nav           = vs->edit.post_nav;
                c.row                = vs->edit.target_row;
                c.item_id            = vs->edit.target_item_id;
                c.target_slot        = vs->edit.target_slot;
                c.value              = clamp_i32(vs->edit.staged_val, vs->edit.min_val, vs->edit.max_val);
                c.state_ver          = vs->edit.state_ver;
                c.edit_gen           = vs->edit.edit_gen;
                c.setting_key        = vs->last_save_key;
                c.save_ver           = vs->last_save_ver;
                c.pop_target_binding = vs->edit.pop_target_binding;
                c.pop_target_gen     = vs->edit.pop_target_gen;

                int rrc = Z52_COMMIT_ERR_SAVE_FAILED;
                if (desc->on_retry_save) {
                    vs->dispatch_lock = 1u;
                    rrc = desc->on_retry_save(top, &c, binding->config);
                    vs->dispatch_lock = 0u;
                }
                if (rrc == Z52_COMMIT_OK || rrc == Z52_COMMIT_APPLIED_PENDING) {
                    vs->last_save_state = (rrc == Z52_COMMIT_OK)
                        ? Z52_EDIT_SAVE_CONFIRMED
                        : Z52_EDIT_SAVE_APPLIED_WAIT;
                    clear_edit_state(vs);
                    return apply_post_commit_nav(
                        vs, c.post_nav, c.pop_target_binding, c.pop_target_gen,
                        Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_STATUS);
                }
                z52_view_set_status(vs, top->page_gen, Z52_STATUS_ERROR, rrc);
                (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_STATUS);
                return Z52_VIEW_EVT_COMMIT_FAILED;
            }

            /* Re-verify business state version before applying */
            if (desc->get_state_ver) {
                uint32_t cur_ver = desc->get_state_ver(top, vs->edit.target_row, binding->config);
                if (cur_ver != vs->edit.state_ver) {
                    cancel_active_edit(vs, top);
                    vs->dropped_events++;
                    (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_STATUS);
                    return Z52_VIEW_EVT_DROPPED_STALE;
                }
            }

            /* Unchanged value: end preview cleanly & ZERO writes (on_commit NOT invoked) */
            if (!vs->edit.dirty || vs->edit.staged_val == vs->edit.orig_val) {
                cancel_active_edit(vs, top);
                (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_STATUS);
                return Z52_VIEW_EVT_CONSUMED;
            }

            int32_t final_val = clamp_i32(vs->edit.staged_val, vs->edit.min_val, vs->edit.max_val);
            z52_view_commit_t c;
            z52_mem_zero(&c, sizeof(c));
            c.kind               = Z52_VIEW_COMMIT_EDIT;
            c.post_nav           = vs->edit.post_nav;
            c.row                = vs->edit.target_row;
            c.item_id            = vs->edit.target_item_id;
            c.target_slot        = vs->edit.target_slot;
            c.value              = final_val;
            c.state_ver          = vs->edit.state_ver;
            c.edit_gen           = vs->edit.edit_gen;
            c.pop_target_binding = vs->edit.pop_target_binding;
            c.pop_target_gen     = vs->edit.pop_target_gen;

            int rc = invoke_commit(vs, top, desc, &c);
            if (rc == Z52_COMMIT_OK || rc == Z52_COMMIT_APPLIED_PENDING) {
                vs->edit.flags |= Z52_EDIT_F_COMMITTED;
                if (c.save_ver != 0u) {
                    vs->last_save_key = c.setting_key;
                    vs->last_save_ver = c.save_ver;
                } else if (rc == Z52_COMMIT_APPLIED_PENDING) {
                    vs->last_save_key = c.setting_key;
                    vs->last_save_ver = (vs->last_save_ver + 1u) ? (vs->last_save_ver + 1u) : 1u;
                }
                vs->last_save_state = (rc == Z52_COMMIT_OK)
                    ? Z52_EDIT_SAVE_CONFIRMED
                    : Z52_EDIT_SAVE_APPLIED_WAIT;
                clear_edit_state(vs);
                return apply_post_commit_nav(
                    vs, c.post_nav, c.pop_target_binding, c.pop_target_gen,
                    Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_STATUS);
            }
            if (rc == Z52_COMMIT_ERR_SAVE_FAILED) {
                /* Business value applied, persistence save failed: snapshot post-apply state_ver
                 * so save-only retry rejects stale overwrites and fresh re-edits can commit cleanly. */
                vs->edit.flags     |= Z52_EDIT_F_COMMITTED;
                vs->edit.save_state = Z52_EDIT_SAVE_FAILED;
                vs->edit.orig_val   = final_val;
                vs->edit.dirty      = 0u;
                if (desc->get_state_ver) {
                    vs->edit.state_ver = desc->get_state_ver(top, vs->edit.target_row, binding->config);
                }
                vs->last_save_state = Z52_EDIT_SAVE_FAILED;
                vs->last_save_key   = c.setting_key;
                if (c.save_ver != 0u) {
                    vs->last_save_ver = c.save_ver;
                } else {
                    vs->last_save_ver = (vs->last_save_ver + 1u) ? (vs->last_save_ver + 1u) : 1u;
                }
                z52_view_set_status(vs, top->page_gen, Z52_STATUS_ERROR, rc);
                (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_ROW | Z52_VIEW_DIRTY_STATUS);
                return Z52_VIEW_EVT_COMMIT_FAILED;
            }
            /* Z52_COMMIT_ERR_REJECTED: business rejected before apply -> keep draft & show reason */
            z52_view_set_status(vs, top->page_gen, Z52_STATUS_ERROR, rc);
            (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_STATUS);
            return Z52_VIEW_EVT_COMMIT_FAILED;
        }
        return Z52_VIEW_EVT_CONSUMED;
    }

    /* 5. Empty or all-disabled list safety: allow back/reading only, never fabricate selection/commit */
    if ((top->item_count == 0u || (top->flags & Z52_VIEW_FRAME_F_ALL_DISABLED) != 0u) &&
        (act->kind == Z52_UI_ACT_CONFIRM || act->kind == Z52_UI_ACT_TOUCH_HIT || act->kind == Z52_UI_ACT_ADJUST)) {
        return Z52_VIEW_EVT_CONSUMED;
    }

    /* Update cursor on valid touch-hit before page on_event */
    uint16_t touch_prev_scroll = top->scroll_top;
    if (act->kind == Z52_UI_ACT_TOUCH_HIT && act->has_row) {
        top->row = (uint16_t)act->row;
        top->selected_item_id = act->hit_item_id;
        clamp_scroll(top, desc);
    }

    /* 6. Dispatch to top page on_event under dispatch_lock (forbids recursive stack mutation) */
    z52_view_result_t res;
    z52_mem_zero(&res, sizeof(res));
    res.op = Z52_VIEW_RES_DEFAULT;

    if (desc->on_event) {
        vs->dispatch_lock = 1u;
        res = desc->on_event(vs, top, act, binding->config);
        vs->dispatch_lock = 0u;
    }

    /* 7. Apply single deferred transition + single merged refresh */
    switch (res.op) {
        case Z52_VIEW_RES_PASSTHROUGH:
            return Z52_VIEW_EVT_PASSTHROUGH;

        case Z52_VIEW_RES_CONSUMED:
            (void)z52_view_refresh(vs, res.dirty_mask);
            return Z52_VIEW_EVT_CONSUMED;

        case Z52_VIEW_RES_PUSH:
            if (z52_view_push(vs, res.next_binding, res.param) == Z52_VIEW_OK) {
                (void)z52_view_refresh(vs, res.dirty_mask | Z52_VIEW_DIRTY_FULL);
            } else {
                (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_STATUS);
            }
            return Z52_VIEW_EVT_CONSUMED;

        case Z52_VIEW_RES_POP:
            if (vs->depth > 1u) {
                (void)z52_view_pop(vs);
                (void)z52_view_refresh(vs, res.dirty_mask | Z52_VIEW_DIRTY_FULL);
                return Z52_VIEW_EVT_CONSUMED;
            }
            z52_view_reset(vs, Z52_VIEW_RESET_NORMAL);
            return Z52_VIEW_EVT_CLOSED;

        case Z52_VIEW_RES_POP_TO:
            if (z52_view_pop_to(vs, res.next_binding, res.target_page_gen) == Z52_VIEW_OK) {
                (void)z52_view_refresh(vs, res.dirty_mask | Z52_VIEW_DIRTY_FULL);
            } else {
                (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_STATUS);
            }
            return Z52_VIEW_EVT_CONSUMED;

        case Z52_VIEW_RES_REPLACE:
            if (z52_view_replace(vs, res.next_binding, res.param) == Z52_VIEW_OK) {
                (void)z52_view_refresh(vs, res.dirty_mask | Z52_VIEW_DIRTY_FULL);
                return Z52_VIEW_EVT_CONSUMED;
            }
            if (vs->depth == 0u) {
                return Z52_VIEW_EVT_CLOSED;
            }
            (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_STATUS);
            return Z52_VIEW_EVT_CONSUMED;

        case Z52_VIEW_RES_COMMIT: {
            z52_view_commit_t c;
            z52_mem_zero(&c, sizeof(c));
            c.kind               = Z52_VIEW_COMMIT_DIRECT;
            c.post_nav           = res.post_nav;
            c.row                = top->row;
            c.item_id            = res.item_id ? res.item_id : top->selected_item_id;
            c.target_slot        = res.param;
            c.value              = res.value;
            c.pop_target_binding = res.next_binding;
            c.pop_target_gen     = res.target_page_gen;

            int rc = invoke_commit(vs, top, desc, &c);
            if (rc == Z52_COMMIT_OK || rc == Z52_COMMIT_APPLIED_PENDING) {
                if (c.save_ver != 0u) {
                    vs->last_save_key = c.setting_key;
                    vs->last_save_ver = c.save_ver;
                } else if (rc == Z52_COMMIT_APPLIED_PENDING) {
                    vs->last_save_key = c.setting_key;
                    vs->last_save_ver = (vs->last_save_ver + 1u) ? (vs->last_save_ver + 1u) : 1u;
                }
                vs->last_save_state = (rc == Z52_COMMIT_OK)
                    ? Z52_EDIT_SAVE_CONFIRMED
                    : Z52_EDIT_SAVE_APPLIED_WAIT;
                return apply_post_commit_nav(
                    vs, c.post_nav, c.pop_target_binding, c.pop_target_gen,
                    res.dirty_mask | Z52_VIEW_DIRTY_ROW);
            }
            z52_view_set_status(vs, top->page_gen, Z52_STATUS_ERROR, rc);
            (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_STATUS);
            return Z52_VIEW_EVT_COMMIT_FAILED;
        }

        case Z52_VIEW_RES_BEGIN_EDIT: {
            int32_t step = (res.step > 0) ? res.step : 1;
            clear_edit_state(vs);
            vs->edit.mode           = Z52_VIEW_EDIT_NUMBER;
            vs->edit.flags          = (uint8_t)(res.edit_flags & (Z52_EDIT_F_PREVIEWABLE | Z52_EDIT_F_CYCLIC));
            vs->edit.save_state     = Z52_EDIT_SAVE_NONE;
            vs->edit.target_row     = top->row;
            vs->edit.post_nav       = res.post_nav ? res.post_nav : Z52_NAV_STAY;
            vs->edit.target_drive   = vs->bound_drive;
            vs->edit.target_item_id = res.item_id ? res.item_id : top->selected_item_id;
            vs->edit.min_val        = res.min_val;
            vs->edit.max_val        = (res.max_val >= res.min_val) ? res.max_val : res.min_val;
            vs->edit.orig_val       = clamp_i32(res.value, vs->edit.min_val, vs->edit.max_val);
            vs->edit.staged_val     = vs->edit.orig_val;
            vs->edit.step           = step;
            vs->edit.target_slot    = res.param;
            vs->edit.page_gen       = top->page_gen;
            vs->edit.mount_gen      = vs->bound_mount_gen;
            vs->edit.edit_gen       = alloc_edit_gen(vs);
            vs->edit.pop_target_binding = res.next_binding;
            vs->edit.pop_target_gen     = res.target_page_gen;
            if (desc->get_state_ver) {
                vs->edit.state_ver = desc->get_state_ver(top, top->row, binding->config);
            }
            /* First-click dial entry: apply initial_delta ONCE immediately without committing */
            if (res.initial_delta != 0) {
                vs->edit.staged_val = z52_view_step_value(
                    vs->edit.orig_val, (int32_t)res.initial_delta,
                    vs->edit.min_val, vs->edit.max_val, vs->edit.step,
                    (uint8_t)((vs->edit.flags & Z52_EDIT_F_CYCLIC) != 0u));
                vs->edit.dirty = (vs->edit.staged_val != vs->edit.orig_val) ? 1u : 0u;
                invoke_preview_for_edit(vs, top);
            }
            (void)z52_view_refresh(vs, res.dirty_mask | Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_STATUS);
            return Z52_VIEW_EVT_CONSUMED;
        }

        case Z52_VIEW_RES_BEGIN_CONFIRM:
            clear_edit_state(vs);
            vs->edit.mode               = Z52_VIEW_EDIT_CONFIRM;
            vs->edit.target_row         = top->row;
            vs->edit.post_nav           = res.post_nav;
            vs->edit.target_drive       = vs->bound_drive;
            vs->edit.target_item_id     = res.item_id ? res.item_id : top->selected_item_id;
            vs->edit.target_slot        = res.param;
            vs->edit.staged_val         = res.value;
            vs->edit.page_gen           = top->page_gen;
            vs->edit.mount_gen          = vs->bound_mount_gen;
            vs->edit.edit_gen           = alloc_edit_gen(vs);
            vs->edit.pop_target_binding = res.next_binding;
            vs->edit.pop_target_gen     = res.target_page_gen;
            if (desc->get_state_ver) {
                vs->edit.state_ver = desc->get_state_ver(top, top->row, binding->config);
            }
            (void)z52_view_refresh(vs, res.dirty_mask | Z52_VIEW_DIRTY_ROW | Z52_VIEW_DIRTY_STATUS);
            return Z52_VIEW_EVT_CONSUMED;

        case Z52_VIEW_RES_CLOSE:
            z52_view_reset(vs, Z52_VIEW_RESET_NORMAL);
            return Z52_VIEW_EVT_CLOSED;

        case Z52_VIEW_RES_RESET:
            z52_view_reset(vs, Z52_VIEW_RESET_NORMAL);
            return Z52_VIEW_EVT_CONSUMED;

        case Z52_VIEW_RES_DEFAULT:
        default:
            if (act->kind == Z52_UI_ACT_MOVE_UP && top->item_count > 0u) {
                uint16_t prev_scroll = top->scroll_top;
                top->row = (top->row == 0u) ? (uint16_t)(top->item_count - 1u) : (uint16_t)(top->row - 1u);
                top->selected_item_id = 0u;
                clamp_scroll(top, desc);
                (void)z52_view_refresh(
                    vs, (top->scroll_top != prev_scroll) ? Z52_VIEW_DIRTY_FULL : Z52_VIEW_DIRTY_ROW);
                return Z52_VIEW_EVT_CONSUMED;
            }
            if (act->kind == Z52_UI_ACT_MOVE_DOWN && top->item_count > 0u) {
                uint16_t prev_scroll = top->scroll_top;
                top->row = (uint16_t)((top->row + 1u) % top->item_count);
                top->selected_item_id = 0u;
                clamp_scroll(top, desc);
                (void)z52_view_refresh(
                    vs, (top->scroll_top != prev_scroll) ? Z52_VIEW_DIRTY_FULL : Z52_VIEW_DIRTY_ROW);
                return Z52_VIEW_EVT_CONSUMED;
            }
            if (act->kind == Z52_UI_ACT_TOUCH_HIT && act->has_row && top->item_count > 0u) {
                (void)z52_view_refresh(
                    vs, (top->scroll_top != touch_prev_scroll) ? Z52_VIEW_DIRTY_FULL : Z52_VIEW_DIRTY_ROW);
                return Z52_VIEW_EVT_CONSUMED;
            }
            if (act->kind == Z52_UI_ACT_BACK || act->kind == Z52_UI_ACT_MOVE_LEFT) {
                if (vs->depth > 1u) {
                    (void)z52_view_pop(vs);
                    (void)z52_view_refresh(vs, Z52_VIEW_DIRTY_FULL);
                    return Z52_VIEW_EVT_CONSUMED;
                }
                z52_view_reset(vs, Z52_VIEW_RESET_NORMAL);
                return Z52_VIEW_EVT_CLOSED;
            }
            return Z52_VIEW_EVT_PASSTHROUGH;
    }
}
