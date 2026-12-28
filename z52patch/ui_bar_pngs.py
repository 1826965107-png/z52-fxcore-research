"""Pure-stdlib build-time generator for adaptive small-block GRAY8 PNGs (v3).

Generates crisp 130x36 8-bit grayscale (color_type=0) PNGs for Nikon's native
right-column menu icon slot (Slot 43 png_service, flags=FW_PNG_ASSET_FLAGS_GRAY8).
Using 6 native 130x36 GRAY8 slots (0x064A..0x064F) reserves fixed 13px flanking
margins for active-edit '<' and '>' arrows so blocks keep identical width and
position across browse and edit states without shrinking or horizontal shift.
Binary toggle rows (Z52_UI_BAR_TOGGLE) do not embed synthetic PNGs: they resolve
directly to Nikon's genuine 4-state stock ROM toggle PNGs at runtime via
z52_png_lookup_stock_asset().
"""
from __future__ import annotations

import struct
import zlib
from pathlib import Path

# 6 valid stock 130x36 GRAY8 icon slots (native 130x36 matches PNG_W=130 1:1 so Nikon's
# layout cache matches exact icon geometry across menus)
UI_BAR_ICON_IDS: tuple[int, ...] = (0x064A, 0x064B, 0x064C, 0x064D, 0x064E, 0x064F)
UI_BAR_ICON_SLOTS = len(UI_BAR_ICON_IDS)

PNG_W = 130
PNG_H = 36


def _png_chunk(tag: bytes, payload: bytes) -> bytes:
    crc = zlib.crc32(tag + payload) & 0xFFFFFFFF
    return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", crc)


def _encode_gray8_png(w: int, h: int, pixels: bytearray) -> bytes:
    raw = bytearray()
    for y in range(h):
        raw.append(0)  # filter type 0 (None)
        raw.extend(pixels[y * w : (y + 1) * w])
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 0, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + _png_chunk(b"IHDR", ihdr)
        + _png_chunk(b"IDAT", zlib.compress(bytes(raw), 9))
        + _png_chunk(b"IEND", b"")
    )


def _draw_rounded_block(
    pixels: bytearray,
    w: int,
    h: int,
    x0: int,
    y0: int,
    bw: int,
    bh: int,
    r: int,
    filled: bool,
) -> None:
    """Draw a crisp anti-aliased rounded small block (solid when filled, crisp frame+tint when unfilled)."""
    for dy in range(bh):
        py = y0 + dy
        if py < 0 or py >= h:
            continue
        cy = min(dy, bh - 1 - dy)
        for dx in range(bw):
            px = x0 + dx
            if px < 0 or px >= w:
                continue
            cx = min(dx, bw - 1 - dx)
            if cx < r and cy < r:
                ox = r - 0.5 - cx
                oy = r - 0.5 - cy
                dist = (ox * ox + oy * oy) ** 0.5
                if dist > r + 0.35:
                    continue
                edge_cov = max(0.0, min(1.0, (r + 0.35 - dist) / 0.9))
                is_border = dist >= (r - 1.6)
            else:
                edge_cov = 1.0
                is_border = (cx < 2) or (cy < 2)

            if filled:
                val = int(round(255.0 * edge_cov))
            else:
                base = 175.0 if is_border else 44.0
                val = int(round(base * edge_cov))
            if val > pixels[py * w + px]:
                pixels[py * w + px] = val


def _draw_arrow_tri(
    pixels: bytearray,
    w: int,
    h: int,
    base_x: int,
    mid_y: int,
    half_h: int,
    direction: int,
    val: int,
) -> None:
    """Draw a crisp horizontal triangle ('<' if direction=-1, '>' if direction=+1).

    The vertical base lies at ``base_x``; the pointed tip extends outward to
    ``base_x + direction * half_h``.
    """
    for dy in range(-half_h, half_h + 1):
        py = mid_y + dy
        if py < 0 or py >= h:
            continue
        span = half_h - abs(dy)
        for step in range(span + 1):
            px = base_x + direction * step
            if 0 <= px < w and val > pixels[py * w + px]:
                pixels[py * w + px] = val


def render_bar_png(mode: int, value: int, count: int) -> bytes:
    """Render an adaptive N-block rounded bar PNG (130x36 GRAY8).

    mode == 1 (SEGMENTS):      blocks 0..value-1 filled (value=0 -> all dim)
    mode == 2 (RADIO):         only block `value` filled (0..count-1)
    mode == 5 (SEGMENTS_EDIT): active-edit SEGMENTS with flanking '< >' arrows
    mode == 6 (RADIO_EDIT):    active-edit RADIO with flanking '< >' arrows

    Blocks always occupy the exact same centered 104px span (x=13..116) in both
    browse and edit modes so adding '<' and '>' arrows never shrinks or shifts bars.
    """
    pixels = bytearray(PNG_W * PNG_H)
    is_edit = mode in (5, 6)
    base_mode = mode - 4 if is_edit else mode
    gap = 5 if count <= 4 else 3
    usable_w = 104
    bw = (usable_w - (count - 1) * gap) // count
    bh = 20
    r = 4 if bw >= 14 else 2
    total_w = count * bw + (count - 1) * gap
    start_x = (PNG_W - total_w) // 2
    y0 = (PNG_H - bh) // 2

    if is_edit:
        can_left = (value > 1) if base_mode == 1 else (value > 0)
        can_right = (value < count) if base_mode == 1 else (value + 1 < count)
        mid_y = PNG_H // 2
        _draw_arrow_tri(pixels, PNG_W, PNG_H, 8, mid_y, 6, -1, 255 if can_left else 85)
        _draw_arrow_tri(pixels, PNG_W, PNG_H, PNG_W - 9, mid_y, 6, +1, 255 if can_right else 85)

    for k in range(count):
        if base_mode == 1:
            lit = k < value
        elif base_mode == 2:
            lit = (k == value)
        else:
            lit = False
        bx = start_x + k * (bw + gap)
        _draw_rounded_block(pixels, PNG_W, PNG_H, bx, y0, bw, bh, r, filled=lit)
    return _encode_gray8_png(PNG_W, PNG_H, pixels)


def render_empty_png() -> bytes:
    """Render a transparent 130x36 GRAY8 PNG (masks raw stock icon slots on nested layers)."""
    return _encode_gray8_png(PNG_W, PNG_H, bytearray(PNG_W * PNG_H))


def render_chevron_png(*, dim: bool = False) -> bytes:
    """Render a crisp right-aligned '>' chevron in 130x36 GRAY8 matching Nikon branch rows."""
    pixels = bytearray(PNG_W * PNG_H)
    tip_x = PNG_W - 14  # aligns cleanly with the right edge of the centered 104px block span
    mid_y = PNG_H // 2  # y=18
    arm = 9
    thickness = 3
    val = 85 if dim else 240
    for dy in range(-arm, arm + 1):
        y = mid_y + dy
        x_center = tip_x - abs(dy)
        for dx in range(-thickness + 1, 1):
            x = x_center + dx
            if 0 <= x < PNG_W and 0 <= y < PNG_H:
                pixels[y * PNG_W + x] = val
    return _encode_gray8_png(PNG_W, PNG_H, pixels)


def generate_ui_bar_pngs_header(out_path: Path, counts: tuple[int, ...] = (3, 4)) -> None:
    """Emit gen/z52_ui_bar_pngs_gen.h with adaptive small-block GRAY8 PNGs."""
    unique_counts = sorted({c for c in counts if 2 <= c <= 8})
    if not unique_counts:
        unique_counts = [3, 4]

    lines: list[str] = [
        "/* Auto-generated adaptive small-block GRAY8 PNG icons. Do not edit. */",
        "#ifndef Z52_UI_BAR_PNGS_GEN_H",
        "#define Z52_UI_BAR_PNGS_GEN_H",
        "",
        "#include <stdint.h>",
        "",
        f"#define Z52_UI_BAR_ICON_SLOTS {UI_BAR_ICON_SLOTS}u",
        f"static const uint16_t k_z52_ui_bar_icon_ids[{UI_BAR_ICON_SLOTS}] = {{ "
        + ", ".join(f"{iid:#x}u" for iid in UI_BAR_ICON_IDS)
        + " };",
        "",
        "typedef struct z52_ui_bar_png_entry {",
        "    uint8_t        mode;",
        "    uint8_t        value;",
        "    uint8_t        count;",
        "    uint8_t        _pad;",
        "    uint32_t       size;",
        "    const uint8_t *data;",
        "} z52_ui_bar_png_entry_t;",
        "",
    ]

    entries: list[tuple[int, int, int, str, int]] = []
    for cnt in unique_counts:
        # Mode 1: SEGMENTS (value 0..cnt)
        for val in range(0, cnt + 1):
            sym = f"k_z52_bar_seg_c{cnt}_v{val}"
            png = render_bar_png(1, val, cnt)
            hex_bytes = ", ".join(f"0x{b:02x}u" for b in png)
            lines.append(f"static const uint8_t {sym}[{len(png)}] = {{ {hex_bytes} }};")
            entries.append((1, val, cnt, sym, len(png)))
        # Mode 2: RADIO (value 0..cnt-1; active index block lit)
        for val in range(0, cnt):
            sym = f"k_z52_bar_rad_c{cnt}_v{val}"
            png = render_bar_png(2, val, cnt)
            hex_bytes = ", ".join(f"0x{b:02x}u" for b in png)
            lines.append(f"static const uint8_t {sym}[{len(png)}] = {{ {hex_bytes} }};")
            entries.append((2, val, cnt, sym, len(png)))
        # Mode 5: SEGMENTS_EDIT (active-edit mode with flanking '< >' arrows, value 1..cnt)
        for val in range(1, cnt + 1):
            sym = f"k_z52_bar_sege_c{cnt}_v{val}"
            png = render_bar_png(5, val, cnt)
            hex_bytes = ", ".join(f"0x{b:02x}u" for b in png)
            lines.append(f"static const uint8_t {sym}[{len(png)}] = {{ {hex_bytes} }};")
            entries.append((5, val, cnt, sym, len(png)))
        # Mode 6: RADIO_EDIT (active-edit mode with flanking '< >' arrows, value 0..cnt-1)
        for val in range(0, cnt):
            sym = f"k_z52_bar_rade_c{cnt}_v{val}"
            png = render_bar_png(6, val, cnt)
            hex_bytes = ", ".join(f"0x{b:02x}u" for b in png)
            lines.append(f"static const uint8_t {sym}[{len(png)}] = {{ {hex_bytes} }};")
            entries.append((6, val, cnt, sym, len(png)))

    empty_png = render_empty_png()
    chev_png = render_chevron_png(dim=False)
    chev_dim_png = render_chevron_png(dim=True)
    lines.extend([
        f"static const uint8_t k_z52_ui_bar_empty_png[{len(empty_png)}] = {{ "
        + ", ".join(f"0x{b:02x}u" for b in empty_png)
        + " };",
        f"static const uint8_t k_z52_ui_bar_chevron_png[{len(chev_png)}] = {{ "
        + ", ".join(f"0x{b:02x}u" for b in chev_png)
        + " };",
        f"static const uint8_t k_z52_ui_bar_chevron_dim_png[{len(chev_dim_png)}] = {{ "
        + ", ".join(f"0x{b:02x}u" for b in chev_dim_png)
        + " };",
        "",
        f"static const z52_ui_bar_png_entry_t k_z52_ui_bar_pngs[{len(entries)}] = {{",
    ])
    for mode, val, cnt, sym, sz in entries:
        lines.append(f"    {{{mode}u, {val}u, {cnt}u, 0u, {sz}u, {sym}}},")
    lines.extend([
        "};",
        "",
        "static inline int z52_ui_bar_lookup_png(",
        "    uint8_t mode, uint8_t value, uint8_t count,",
        "    const uint8_t **out_data, uint32_t *out_size) {",
        f"    for (uint32_t i = 0u; i < {len(entries)}u; i++) {{",
        "        const z52_ui_bar_png_entry_t *e = &k_z52_ui_bar_pngs[i];",
        "        if (e->mode == mode && e->value == value && e->count == count) {",
        "            *out_data = e->data;",
        "            *out_size = e->size;",
        "            return 1;",
        "        }",
        "    }",
        "    return 0;",
        "}",
        "",
        "#endif /* Z52_UI_BAR_PNGS_GEN_H */",
    ])

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
