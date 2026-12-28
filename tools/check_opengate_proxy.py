"""Read-only check of FXCore C1.20 proxy metadata. Never decodes or writes media."""
import argparse
from fractions import Fraction
import json
from pathlib import Path
import struct


def read(f, pos, count, end):
    if pos + count > end:
        raise ValueError("field crosses box boundary")
    f.seek(pos)
    data = f.read(count)
    if len(data) != count:
        raise ValueError("short read")
    return data


def boxes(f, pos, end):
    while pos < end:
        size, name = struct.unpack(">I4s", read(f, pos, 8, end))
        header = 8
        if size == 1:
            size, = struct.unpack(">Q", read(f, pos + 8, 8, end))
            header = 16
        elif not size:
            size = end - pos
        if size < header or pos + size > end:
            raise ValueError(f"invalid box at {pos}")
        yield name, pos + header, pos + size
        pos += size


def children(f, start, end, path):
    for name, a, b in boxes(f, start, end):
        if name != path[0]:
            continue
        if len(path) == 1:
            yield a, b
        else:
            yield from children(f, a, b, path[1:])


def classify(sps):
    # Only match the exact templates from z52_og_proxy_sps_before.
    if sps == bytes.fromhex("6764002aacd301e0089f97ff001b00206e0202020f1c3196"):
        return "FXCore-27:32"
    if (sps[:16] == bytes.fromhex("6764002aacd301e0089f966e02020280")
            and sps[16:].hex() in {"0001f48000753042", "0001f480005dc042", "0001f4000061a842"}):
        return "stock-template"
    return "unknown"


def inspect_proxy(path):
    results = []
    with path.open("rb") as f:
        for a, b in children(f, 0, path.stat().st_size, [b"moov", b"trak"]):
            track = None
            for h, k in children(f, a, b, [b"tkhd"]):
                if k - h >= 84:
                    track = [n / 65536 for n in struct.unpack(">II", read(f, k-8, 8, k))]
            for s, e in children(f, a, b, [b"mdia", b"minf", b"stbl", b"stsd"]):
                for codec, x, y in boxes(f, s+8, e):
                    if codec not in (b"avc1", b"avc3"):
                        continue
                    w, h = struct.unpack(">HH", read(f, x+24, 4, y))
                    if not w or not h or x+78 > y:
                        raise ValueError("invalid visual sample entry")
                    sps, pasp = [], []
                    for key, p, q in boxes(f, x+78, y):
                        if key == b"pasp":
                            pasp.append(struct.unpack(">II", read(f, p, 8, q)))
                        if key == b"avcC":
                            count = read(f, p, 6, q)[5] & 31
                            p += 6
                            for _ in range(count):
                                n, = struct.unpack(">H", read(f, p, 2, q))
                                p += 2
                                sps.append(classify(read(f, p, n, q)))
                                p += n
                    marked = bool(sps) and set(sps) == {"FXCore-27:32"}
                    results.append(dict(size=[w,h], tkhd=track, pasp=pasp, sps=sps,
                                        sps_dar=str(Fraction(w*27,h*32)) if marked else None,
                                        conflicting_pasp=marked and any(not u or u*32 != v*27 for u,v in pasp)))
    return results


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", nargs="+", type=Path)
    failed = False
    for file in parser.parse_args().files:
        try:
            records = inspect_proxy(file)
            if not records:
                raise ValueError("no AVC video sample entry")
            print(json.dumps(dict(file=file.name, tracks=records)))
        except (OSError, ValueError) as exc:
            print(json.dumps(dict(file=file.name, error=str(exc))))
            failed = True
    raise SystemExit(int(failed))
