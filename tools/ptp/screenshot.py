"""Stage 1 Screenshot V1 capture, Format 6 YYUV+A8 decode, and pure-stdlib PNG I/O.

Pure Python standard library (zero third-party dependencies). Decodes Nikon EXPEED 7
DISP Layer 0 Format 6 (4:2:2 Y0 Y1 U V + A8 alpha plane) using the exact Q6 signed
matrix formula from DISP +0x2864/+0x2868/+0x286C and blends over black with
`(v * a + 127) // 255`.
"""
from __future__ import annotations

import hashlib
import json
import struct
import time
import zlib
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING, Any

from .proto import (
    FXP2_SNAP_CONS_ALPHA_OPAQUE,
    FXP2_SNAP_CONS_DIRECT_INACTIVE,
    FXP2_SNAP_CONS_STATIC_MENU,
    FXP2_SNAP_FLAG_ALLOW_NON_MENU,
    FXP2_SNAP_OP_ABORT,
    FXP2_SNAP_OP_BEGIN,
    FXP2_SNAP_OP_END,
    FXP2_SNAP_OP_READ,
    FXP2_SNAP_UNIT_AUTO,
    FXP2_SNAP_UNIT_EVF,
    FXP2_SNAP_UNIT_LCD,
    FXP2_ST_ERR_CHANGED,
    DispSnapResp,
    Fxp2Error,
)

if TYPE_CHECKING:
    from .fxp2 import Fxp2Client

DEFAULT_SNAP_CHUNK_SIZE = 262144  # 256 KiB single-slot staging transfer


class ScreenshotError(RuntimeError):
    """Raised when Screenshot V1 validation or frame consistency fails."""


@dataclass(frozen=True)
class ScreenshotResult:
    width: int
    height: int
    rgb: bytes
    png: bytes
    meta: dict[str, Any]
    end_resp: DispSnapResp


def _png_chunk(tag: bytes, data: bytes) -> bytes:
    crc = zlib.crc32(tag)
    crc = zlib.crc32(data, crc) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)


def encode_png_rgb24(width: int, height: int, rgb: bytes, *, level: int = 6) -> bytes:
    """Encode packed RGB888 bytes into a standard 8-bit RGB PNG (pure stdlib)."""
    if width <= 0 or height <= 0:
        raise ValueError(f"Invalid image dimensions: {width}x{height}")
    stride = width * 3
    if len(rgb) != stride * height:
        raise ValueError(f"RGB buffer size mismatch: got {len(rgb)}, expected {stride * height}")
    raw = bytearray((stride + 1) * height)
    mv = memoryview(rgb)
    dst_stride = stride + 1
    for y in range(height):
        src_off = y * stride
        dst_off = y * dst_stride
        raw[dst_off] = 0
        raw[dst_off + 1 : dst_off + dst_stride] = mv[src_off : src_off + stride]
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + _png_chunk(b"IHDR", ihdr)
        + _png_chunk(b"IDAT", zlib.compress(bytes(raw), level))
        + _png_chunk(b"IEND", b"")
    )


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def decode_png_rgb24(png_bytes: bytes) -> tuple[int, int, bytes]:
    """Decode an 8-bit non-interlaced RGB24 PNG into `(width, height, rgb)` (pure stdlib)."""
    if len(png_bytes) < 8 or png_bytes[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("Invalid PNG signature")
    pos = 8
    width = height = 0
    idat_parts: list[bytes] = []
    while pos + 12 <= len(png_bytes):
        clen, tag = struct.unpack_from(">I4s", png_bytes, pos)
        pos += 8
        cdata = png_bytes[pos : pos + clen]
        pos += clen
        (crc_got,) = struct.unpack_from(">I", png_bytes, pos)
        pos += 4
        crc_calc = zlib.crc32(cdata, zlib.crc32(tag)) & 0xFFFFFFFF
        if crc_calc != crc_got:
            raise ValueError(f"PNG CRC mismatch in chunk {tag!r}")
        if tag == b"IHDR":
            width, height, bit_depth, color_type, comp, flt, interlace = struct.unpack(">IIBBBBB", cdata)
            if bit_depth != 8 or color_type != 2 or comp != 0 or flt != 0 or interlace != 0:
                raise ValueError(
                    f"Unsupported PNG format (depth={bit_depth}, ct={color_type}, interlace={interlace})"
                )
        elif tag == b"IDAT":
            idat_parts.append(cdata)
        elif tag == b"IEND":
            break
    if width <= 0 or height <= 0 or not idat_parts:
        raise ValueError("Incomplete PNG data")
    raw = zlib.decompress(b"".join(idat_parts))
    stride = width * 3
    if len(raw) != height * (stride + 1):
        raise ValueError(f"Unexpected decompressed PNG size: {len(raw)} != {height * (stride + 1)}")
    out = bytearray(height * stride)
    bpp = 3
    prev_row = bytes(stride)
    for y in range(height):
        src_off = y * (stride + 1)
        ftype = raw[src_off]
        row_in = raw[src_off + 1 : src_off + 1 + stride]
        if ftype == 0:
            cur = bytearray(row_in)
        elif ftype == 1:
            cur = bytearray(stride)
            for i in range(stride):
                left = cur[i - bpp] if i >= bpp else 0
                cur[i] = (row_in[i] + left) & 0xFF
        elif ftype == 2:
            cur = bytearray((row_in[i] + prev_row[i]) & 0xFF for i in range(stride))
        elif ftype == 3:
            cur = bytearray(stride)
            for i in range(stride):
                left = cur[i - bpp] if i >= bpp else 0
                cur[i] = (row_in[i] + ((left + prev_row[i]) >> 1)) & 0xFF
        elif ftype == 4:
            cur = bytearray(stride)
            for i in range(stride):
                left = cur[i - bpp] if i >= bpp else 0
                up = prev_row[i]
                up_left = prev_row[i - bpp] if i >= bpp else 0
                cur[i] = (row_in[i] + _paeth(left, up, up_left)) & 0xFF
        else:
            raise ValueError(f"Unsupported PNG filter type: {ftype}")
        out[y * stride : (y + 1) * stride] = cur
        prev_row = bytes(cur)
    return width, height, bytes(out)


def unpack_csc_matrix(csc_words: tuple[int, int, int]) -> tuple[int, ...]:
    """Unpack 3 DISP Q6 CSC words (+0x2864/+0x2868/+0x286C) into 9 signed int8 coefficients."""
    coeffs: list[int] = []
    for w in csc_words:
        for col in range(3):
            b = (w >> (col * 8)) & 0xFF
            coeffs.append(b - 256 if b >= 128 else b)
    return tuple(coeffs)


def decode_format6_yyuv_a8_to_rgb24(
    color_plane: bytes | memoryview,
    alpha_plane: bytes | memoryview,
    width: int,
    height: int,
    stride: int,
    astride: int,
    csc_words: tuple[int, int, int],
) -> bytes:
    """Decode DISP Layer 0 Format 6 (4:2:2 Y0 Y1 U V + A8) over black to packed RGB888.

    Matches EXPEED 7 hardware and QEMU `nikon-z63-scanout.h::z63_scanout_yuva`:
      v = clamp((m[r*3]*Y + m[r*3+1]*(U-128) + m[r*3+2]*(V-128) + 32) >> 6, 0, 255)
      out = (v * a + 127) // 255
    """
    if width <= 0 or height <= 0 or (width & 1) != 0:
        raise ValueError(f"Invalid Format 6 dimensions: {width}x{height} (width must be even > 0)")
    if stride < width * 2 or astride < width:
        raise ValueError(f"Invalid strides: stride={stride} astride={astride} for width={width}")
    if len(color_plane) < stride * height:
        raise ValueError(f"Color plane too short: {len(color_plane)} < {stride * height}")
    if len(alpha_plane) < astride * height:
        raise ValueError(f"Alpha plane too short: {len(alpha_plane)} < {astride * height}")

    m0, m1, m2, m3, m4, m5, m6, m7, m8 = unpack_csc_matrix(csc_words)
    if (m0 | m1 | m2 | m3 | m4 | m5 | m6 | m7 | m8) == 0:
        raise ValueError("DISP CSC matrix is all-zero")

    # Precompute 1D tables for exact Q6 integer arithmetic
    r_y = [m0 * y + 32 for y in range(256)]
    g_y = [m3 * y + 32 for y in range(256)]
    b_y = [m6 * y + 32 for y in range(256)]

    r_u = [m1 * (u - 128) for u in range(256)]
    r_v = [m2 * (v - 128) for v in range(256)]
    g_u = [m4 * (u - 128) for u in range(256)]
    g_v = [m5 * (v - 128) for v in range(256)]
    b_u = [m7 * (u - 128) for u in range(256)]
    b_v = [m8 * (v - 128) for v in range(256)]

    # Clamp lookup table covering worst-case Q6 range: (-256*128*3 .. +255*128*3) >> 6 ~ [-1536..+1536]
    # Direct integer clamp is already fast and exact.
    out = bytearray(width * height * 3)
    c_mv = memoryview(color_plane)
    a_mv = memoryview(alpha_plane)
    pairs = width >> 1

    out_idx = 0
    for y in range(height):
        c_row = c_mv[y * stride : y * stride + width * 2]
        a_row = a_mv[y * astride : y * astride + width]
        c_off = 0
        a_off = 0
        for _ in range(pairs):
            y0 = c_row[c_off]
            y1 = c_row[c_off + 1]
            u = c_row[c_off + 2]
            v = c_row[c_off + 3]
            c_off += 4

            a0 = a_row[a_off]
            a1 = a_row[a_off + 1]
            a_off += 2

            ru_rv = r_u[u] + r_v[v]
            gu_gv = g_u[u] + g_v[v]
            bu_bv = b_u[u] + b_v[v]

            if a0 == 255:
                r0 = (r_y[y0] + ru_rv) >> 6
                g0 = (g_y[y0] + gu_gv) >> 6
                b0 = (b_y[y0] + bu_bv) >> 6
                out[out_idx] = 0 if r0 < 0 else (255 if r0 > 255 else r0)
                out[out_idx + 1] = 0 if g0 < 0 else (255 if g0 > 255 else g0)
                out[out_idx + 2] = 0 if b0 < 0 else (255 if b0 > 255 else b0)
            elif a0 != 0:
                r0 = (r_y[y0] + ru_rv) >> 6
                g0 = (g_y[y0] + gu_gv) >> 6
                b0 = (b_y[y0] + bu_bv) >> 6
                r0 = 0 if r0 < 0 else (255 if r0 > 255 else r0)
                g0 = 0 if g0 < 0 else (255 if g0 > 255 else g0)
                b0 = 0 if b0 < 0 else (255 if b0 > 255 else b0)
                out[out_idx] = (r0 * a0 + 127) // 255
                out[out_idx + 1] = (g0 * a0 + 127) // 255
                out[out_idx + 2] = (b0 * a0 + 127) // 255
            # else a0 == 0 -> already 0 in bytearray

            if a1 == 255:
                r1 = (r_y[y1] + ru_rv) >> 6
                g1 = (g_y[y1] + gu_gv) >> 6
                b1 = (b_y[y1] + bu_bv) >> 6
                out[out_idx + 3] = 0 if r1 < 0 else (255 if r1 > 255 else r1)
                out[out_idx + 4] = 0 if g1 < 0 else (255 if g1 > 255 else g1)
                out[out_idx + 5] = 0 if b1 < 0 else (255 if b1 > 255 else b1)
            elif a1 != 0:
                r1 = (r_y[y1] + ru_rv) >> 6
                g1 = (g_y[y1] + gu_gv) >> 6
                b1 = (b_y[y1] + bu_bv) >> 6
                r1 = 0 if r1 < 0 else (255 if r1 > 255 else r1)
                g1 = 0 if g1 < 0 else (255 if g1 > 255 else g1)
                b1 = 0 if b1 < 0 else (255 if b1 > 255 else b1)
                out[out_idx + 3] = (r1 * a1 + 127) // 255
                out[out_idx + 4] = (g1 * a1 + 127) // 255
                out[out_idx + 5] = (b1 * a1 + 127) // 255

            out_idx += 6

    return bytes(out)


def _resolve_unit_arg(unit: str | int) -> int:
    if isinstance(unit, int):
        return unit
    key = unit.strip().lower()
    if key == "lcd":
        return FXP2_SNAP_UNIT_LCD
    if key == "evf":
        return FXP2_SNAP_UNIT_EVF
    if key == "auto":
        return FXP2_SNAP_UNIT_AUTO
    raise ValueError(f"Unknown display unit {unit!r} (expected lcd, evf, or auto)")


def capture_screenshot(
    client: Fxp2Client,
    *,
    unit: str | int = "lcd",
    allow_non_menu: bool = False,
    retries: int = 3,
    chunk_size: int = DEFAULT_SNAP_CHUNK_SIZE,
    out_png: Path | None = None,
    out_meta: Path | None = None,
) -> ScreenshotResult:
    """Capture a single verified static-menu PNG screenshot over FXP2.

    Guarantees:
      - Never outputs a PNG on unknown format, unverified display, staging conflict,
        or mid-transfer buffer/descriptor/CRC inconsistency.
      - Always releases on-camera staging Slot 0 via ABORT on error.
    """
    if retries < 0 or retries > 10:
        raise ValueError(f"retries must be in 0..10 (got {retries})")
    if chunk_size <= 0 or chunk_size > DEFAULT_SNAP_CHUNK_SIZE:
        raise ValueError(f"chunk_size must be in 1..{DEFAULT_SNAP_CHUNK_SIZE} (got {chunk_size})")

    unit_code = _resolve_unit_arg(unit)
    req_flags = FXP2_SNAP_FLAG_ALLOW_NON_MENU if allow_non_menu else 0

    hello = client.hello()
    ident = client.identity()
    profile_name = "debug" if ident.profile == 1 else ("release" if ident.profile == 0 else f"profile_{ident.profile}")

    last_err: str = ""
    attempts_used = 0
    for attempt in range(retries + 1):
        attempts_used = attempt
        t_start = time.monotonic()
        cap_id = 0
        try:
            begin_resp, _ = client.disp_snap(
                FXP2_SNAP_OP_BEGIN,
                unit=unit_code,
                flags=req_flags,
            )
            cap_id = begin_resp.capture_id
            if begin_resp.format != 6:
                raise ScreenshotError(f"Unsupported DISP layer format: {begin_resp.format} (expected 6)")

            raw_buf = bytearray()
            off = 0
            while off < begin_resp.total_bytes:
                want = min(chunk_size, begin_resp.total_bytes - off)
                r_resp, chunk = client.disp_snap(
                    FXP2_SNAP_OP_READ,
                    capture_id=cap_id,
                    offset=off,
                    max_len=want,
                )
                if r_resp.chunk_off != off or r_resp.chunk_len != len(chunk) or not chunk:
                    raise ScreenshotError(
                        f"Snapshot chunk mismatch at off={off}: hdr=({r_resp.chunk_off}, {r_resp.chunk_len}) got={len(chunk)}"
                    )
                if (zlib.crc32(chunk) & 0xFFFFFFFF) != r_resp.chunk_crc32:
                    raise ScreenshotError(f"Snapshot chunk CRC32 mismatch at off={off}")
                raw_buf.extend(chunk)
                off += len(chunk)

            end_resp, _ = client.disp_snap(FXP2_SNAP_OP_END, capture_id=cap_id)
            cap_id = 0  # END released staging slot on camera
            t_xfer_done = time.monotonic()

            host_crc = zlib.crc32(raw_buf) & 0xFFFFFFFF
            if host_crc != end_resp.stream_crc32:
                raise ScreenshotError(
                    f"Host vs camera stream CRC32 mismatch: host={host_crc:#010x} cam={end_resp.stream_crc32:#010x}"
                )

            if not end_resp.is_frame_consistent:
                last_err = (
                    f"Frame changed during capture (attempt {attempt + 1}/{retries + 1}): "
                    f"pre={end_resp.pre_crc32:#010x} stream={end_resp.stream_crc32:#010x} "
                    f"post={end_resp.post_crc32:#010x} flags={end_resp.consistency_dict()}"
                )
                if attempt < retries:
                    continue
                raise ScreenshotError(last_err)

            cf = end_resp.consistency_flags
            is_static_menu = bool(cf & FXP2_SNAP_CONS_STATIC_MENU)
            is_opaque_or_no_vid = bool(cf & (FXP2_SNAP_CONS_DIRECT_INACTIVE | FXP2_SNAP_CONS_ALPHA_OPAQUE))
            if is_static_menu and is_opaque_or_no_vid:
                consistency_label = "verified_static_menu"
                baseline_eligible = True
            elif allow_non_menu:
                consistency_label = "static_reference_only"
                baseline_eligible = False
            else:
                raise ScreenshotError(
                    "Display has translucent pixels over active direct video (V1 requires opaque static menu; "
                    "pass --allow-non-menu for static reference only)"
                )

            mv = memoryview(raw_buf)
            color_plane = mv[: end_resp.color_bytes]
            alpha_plane = mv[end_resp.color_bytes : end_resp.color_bytes + end_resp.alpha_bytes]

            t_dec0 = time.monotonic()
            rgb = decode_format6_yyuv_a8_to_rgb24(
                color_plane,
                alpha_plane,
                end_resp.width,
                end_resp.height,
                end_resp.stride,
                end_resp.astride,
                end_resp.csc,
            )
            t_dec1 = time.monotonic()
            png = encode_png_rgb24(end_resp.width, end_resp.height, rgb)
            t_png1 = time.monotonic()

            disp_name = "LCD" if end_resp.unit == FXP2_SNAP_UNIT_LCD else f"UNIT{end_resp.unit}"
            meta: dict[str, Any] = {
                "schema_version": 1,
                "target": ident.target,
                "profile": profile_name,
                "loader_id": f"{hello.loader_id:#010x}",
                "display_unit": disp_name,
                "unit_id": end_resp.unit,
                "width": end_resp.width,
                "height": end_resp.height,
                "layer_format": "format6_yyuv422_a8",
                "format_code": end_resp.format,
                "stride": end_resp.stride,
                "astride": end_resp.astride,
                "color_bytes": end_resp.color_bytes,
                "alpha_bytes": end_resp.alpha_bytes,
                "total_bytes": end_resp.total_bytes,
                "capture_id": end_resp.capture_id,
                "generation": end_resp.generation,
                "disp_va_state": end_resp.disp_va_state,
                "menu_page": f"{end_resp.menu_page:#05x}",
                "menu_row": end_resp.menu_row,
                "language_id": end_resp.language_id,
                "out_lut": f"{end_resp.out_lut:#x}",
                "color_pa": f"{end_resp.color_pa:#012x}",
                "alpha_pa": f"{end_resp.alpha_pa:#012x}",
                "color_attr": f"{end_resp.color_attr:#06x}",
                "alpha_attr": f"{end_resp.alpha_attr:#06x}",
                "csc_words": [f"{w:#010x}" for w in end_resp.csc],
                "pre_crc32": f"{end_resp.pre_crc32:#010x}",
                "stream_crc32": f"{end_resp.stream_crc32:#010x}",
                "post_crc32": f"{end_resp.post_crc32:#010x}",
                "rgb_sha256": hashlib.sha256(rgb).hexdigest(),
                "png_sha256": hashlib.sha256(png).hexdigest(),
                "consistency": consistency_label,
                "baseline_eligible": baseline_eligible,
                "consistency_flags": end_resp.consistency_dict(),
                "hw_frame_counter_available": False,
                "frame_identity_source": "disp_mmio+menu_state+triple_crc32",
                "retries": attempts_used,
                "timing_ms": {
                    "transfer": round((t_xfer_done - t_start) * 1000.0, 2),
                    "decode": round((t_dec1 - t_dec0) * 1000.0, 2),
                    "png_encode": round((t_png1 - t_dec1) * 1000.0, 2),
                    "total": round((t_png1 - t_start) * 1000.0, 2),
                    "camera_elapsed_us": end_resp.elapsed_us,
                },
            }

            if out_png is not None:
                out_png.parent.mkdir(parents=True, exist_ok=True)
                out_png.write_bytes(png)
            if out_meta is not None:
                out_meta.parent.mkdir(parents=True, exist_ok=True)
                out_meta.write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")

            return ScreenshotResult(
                width=end_resp.width,
                height=end_resp.height,
                rgb=rgb,
                png=png,
                meta=meta,
                end_resp=end_resp,
            )
        except Fxp2Error as exc:
            if cap_id != 0:
                try:
                    client.disp_snap(FXP2_SNAP_OP_ABORT, capture_id=cap_id)
                except Exception:
                    pass
            if exc.status == FXP2_ST_ERR_CHANGED and attempt < retries:
                last_err = str(exc)
                continue
            raise
        except Exception:
            if cap_id != 0:
                try:
                    client.disp_snap(FXP2_SNAP_OP_ABORT, capture_id=cap_id)
                except Exception:
                    pass
            raise

    raise ScreenshotError(last_err or "Screenshot capture exhausted retries")
