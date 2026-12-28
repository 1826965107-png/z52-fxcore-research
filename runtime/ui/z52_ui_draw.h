/*
 * z52_ui_draw.h — Hardware-Agnostic Declarative Control Vector Renderer (UI v4 Phase 3A-2).
 *
 * Pure read-only code module (ZERO writable .data/.bss, ZERO heap, ZERO libc,
 * ZERO firmware window offsets or direct OpenVG calls).
 *
 * Converts semantic z52_ui_control_t snapshots + adapter-measured row bounds into
 * z52_vg_builder_t primitive commands for all 6 v4 control kinds:
 *   1. Z52_UI_CTRL_SEGMENTS  — cumulative rounded blocks (2..8) + reserved flanking edit arrows
 *   2. Z52_UI_CTRL_RADIO     — exclusive single-lit rounded block (2..8) + edit arrows
 *   3. Z52_UI_CTRL_SLIDER    — continuous rounded track + fill + crisp thumb marker
 *   4. Z52_UI_CTRL_BIDIR     — bidirectional track + center zero tick + signed fill from zero
 *   5. Z52_UI_CTRL_TOGGLE    — native-look rounded capsule pill with directional knob
 *   6. Z52_UI_CTRL_SUBPAGE   — single right-pointing branch chevron '>'
 *
 * Confirmed visual invariants (03a2_graphics.md):
 *   - Browse and edit share identical centered track coordinates (arrows never shift track).
 *   - Endpoint arrows dim when AT_MIN / AT_MAX.
 *   - High-contrast dark ink on Nikon's yellow focus bar; crisp light ink on black rows.
 */
#ifndef Z52_UI_DRAW_H
#define Z52_UI_DRAW_H

#include <stdint.h>

#include "z52_vg.h"
#include "z52_widgets.h"

/* Layout result computed from a live native row rect (relative geometry, zero fixed screen res) */
typedef struct z52_ui_row_layout {
    z52_vg_rect_t ctrl_rect;  /* Far-right fixed-width vector control column */
    z52_vg_rect_t val_rect;   /* Middle-right native 0x4B19 right-aligned value column */
    int16_t       label_max_x;/* Safe right clip edge for row label text */
    int16_t       _pad;
} z52_ui_row_layout_t;

/* Compute 3-column layout (label / right-aligned value / vector control) relative to live row_rect
 * and the row's control kind (`Z52_UI_CTRL_*`):
 *   - SEGMENTS / RADIO / SLIDER / BIDIR reserve the full track + flanking-arrow column (130 px)
 *   - TOGGLE reserves a compact capsule column aligned to the same visual right edge
 *   - SUBPAGE reserves only a compact '>' chevron column so the value sits snugly beside '>'
 *   - NONE reserves zero control width so INFO/ACTION right values align to the row right edge
 * If has_val_col == 0, val_rect is empty and label_max_x extends up to ctrl_rect with padding. */
void z52_ui_draw_compute_row_layout(
    const z52_vg_rect_t *row_rect,
    uint8_t              ctrl_kind,
    int                  has_val_col,
    z52_ui_row_layout_t *out);

/* Emit primitive commands for one control inside ctrl_rect into builder `b`.
 * Returns Z52_VG_OK on success, Z52_VG_ERR_OVERFLOW if batch capacity exceeded. */
int z52_ui_draw_emit_control(
    z52_vg_builder_t       *b,
    const z52_vg_rect_t    *ctrl_rect,
    const z52_ui_control_t *ctrl);

#endif /* Z52_UI_DRAW_H */
