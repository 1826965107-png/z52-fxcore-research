#include "z52_widgets.h"

/*
 * Pure read-only declarative widget snapshot dispatch (UI v4 Phase 3A-1).
 * Concrete widget implementations live under runtime/ui/widgets/ (linked on demand).
 * Each frame carries its OWN z52_page_binding_t; zero root-ctx leakage, zero am_pop_to_home hack.
 * ZERO writable .data/.bss, ZERO heap, ZERO libc, ZERO firmware window offsets.
 */

int z52_widget_build_top_snapshot(
    const z52_view_stack_t *vs,
    uint32_t lang,
    z52_ui_view_snapshot_t *out) {
    if (!vs || !out) return 0;
    const z52_view_frame_t *top = z52_view_current(vs);
    const z52_page_binding_t *binding = z52_view_frame_binding(top);
    if (!top || !binding || !binding->page) return 0;
    const z52_widget_page_t *wp = (const z52_widget_page_t *)binding->page;
    if (!wp->build_snapshot) return 0;
    z52_mem_zero(out, sizeof(*out));
    out->checked_row = -1;
    wp->build_snapshot(vs, top, lang, binding->config, out);
    return 1;
}
