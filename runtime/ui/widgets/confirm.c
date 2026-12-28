#include "z52_widgets.h"

/*
 * Pure read-only reusable Confirmation Dialog state, validation & prompt helpers (UI v4 Phase 3A-1).
 * Snapshots owning binding, session_gen, page_gen, drive, mount_gen, item_id, target_slot,
 * and state_ver on popup open; rejects closed, late, card-swapped, or target-mismatched confirms
 * with 0 writes.
 * ZERO writable .data/.bss, ZERO heap, ZERO libc, ZERO firmware window offsets.
 */

void z52_ui_confirm_set_prompt(const char *prompt) {
    z52_ui_shared_ram_t *r = z52_ui_ram();
    z52_ui_strlcpy(r->confirm_prompt, prompt ? prompt : "?", sizeof(r->confirm_prompt));
}

void z52_ui_confirm_set_slot_prompt(const z52_bilingual_text_t *prefix, uint32_t slot, uint32_t lang) {
    z52_ui_shared_ram_t *r = z52_ui_ram();
    char num[8];
    z52_ui_strlcpy(r->confirm_prompt, prefix ? z52_ui_tr(prefix, lang) : "", sizeof(r->confirm_prompt));
    z52_ui_fmt_u32(num, sizeof(num), slot, 2u);
    z52_ui_strlcat(r->confirm_prompt, num, sizeof(r->confirm_prompt));
    z52_ui_strlcat(r->confirm_prompt, "?", sizeof(r->confirm_prompt));
}

const char *z52_ui_confirm_get_prompt(void) {
    const z52_ui_shared_ram_t *r = z52_ui_ram();
    return r->confirm_prompt[0] ? r->confirm_prompt : "?";
}

void z52_ui_confirm_activate(
    uint32_t sub_domain, const z52_view_stack_t *vs, const z52_view_frame_t *top) {
    z52_ui_confirm_ctx_t *c = &z52_ui_ram()->confirm;
    z52_mem_zero(c, sizeof(*c));
    if (!vs || !top) {
        return;
    }
    c->active         = 1u;
    c->sub_domain     = (uint8_t)sub_domain;
    c->drive          = (char)vs->bound_drive;
    c->session_gen    = vs->session_gen;
    c->page_gen       = top->page_gen;
    c->mount_gen      = vs->edit.mount_gen;
    c->target_item_id = vs->edit.target_item_id;
    c->target_slot    = vs->edit.target_slot;
    c->state_ver      = vs->edit.state_ver;
    c->owner_binding  = z52_view_frame_binding(top);
}

int z52_ui_confirm_is_active(void) {
    return z52_ui_ram()->confirm.active != 0u;
}

int z52_ui_confirm_take_and_validate(
    const z52_view_stack_t *vs,
    uint32_t live_mount_gen,
    uint32_t *out_sub_domain) {
    z52_ui_confirm_ctx_t snap = z52_ui_ram()->confirm;
    z52_mem_zero(&z52_ui_ram()->confirm, sizeof(z52_ui_ram()->confirm));
    if (out_sub_domain) {
        *out_sub_domain = (uint32_t)snap.sub_domain;
    }
    if (!snap.active || !vs || vs->magic != Z52_VIEW_STACK_MAGIC) {
        return 0;
    }
    const z52_view_frame_t *top = z52_view_current(vs);
    if (!top) {
        return 0;
    }
    if (vs->session_gen != snap.session_gen ||
        top->page_gen != snap.page_gen ||
        z52_view_frame_binding(top) != snap.owner_binding ||
        vs->edit.mode != Z52_VIEW_EDIT_CONFIRM ||
        vs->edit.page_gen != snap.page_gen ||
        vs->edit.target_item_id != snap.target_item_id ||
        vs->edit.target_slot != snap.target_slot ||
        vs->edit.state_ver != snap.state_ver) {
        return 0;
    }
    if (snap.mount_gen != 0u && live_mount_gen != snap.mount_gen) {
        return 0;
    }
    if (snap.owner_binding && snap.owner_binding->page && snap.owner_binding->page->get_state_ver) {
        uint32_t live_ver = snap.owner_binding->page->get_state_ver(
            top, vs->edit.target_row, snap.owner_binding->config);
        if (live_ver != snap.state_ver) {
            return 0;
        }
    }
    return 1;
}

void z52_ui_confirm_clear(void) {
    z52_mem_zero(&z52_ui_ram()->confirm, sizeof(z52_ui_ram()->confirm));
}
