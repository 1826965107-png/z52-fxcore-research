"""Diagnostic: poll Direct Input and feature state across menu/lever changes.

Run with Z52_QEMU_DIR pointing at build/disp-origin from qemu_disp_origin.py.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import time

from tools.qemu_harness import FW_DATA, QemuSession, inject_mailbox


def dump(q, slot_va, label):
    base = FW_DATA.DISP1_BASE
    state = []
    if slot_va:
        state = [hex(v) for v in q.read_words(slot_va, 12)]
    direct = [hex(v) for v in q.read_words(base + 0x200, 5)]
    tail = [hex(v) for v in q.read_words(base + 0x250, 10)]
    print(label, "shoot/disp", [hex(v) for v in q.read_words(FW_DATA.SHOOT_MODE_VA, 1)],
          "direct", direct, "tail", tail, "state", state, flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("build")
    ap.add_argument("out")
    ap.add_argument("--choose", action="store_true")
    ap.add_argument("--off", action="store_true")
    ap.add_argument("--port", type=int, default=21900)
    args = ap.parse_args()
    build = Path(args.build)
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    manifest = json.loads((build / "patch_manifest.json").read_text())
    slot = manifest.get("ram_slots", {}).get("desqueeze", {}).get("va")
    with QemuSession(Path("build/loader/eg2270_loader.bi").resolve(),
                     log_path=out / "qemu.log", gdb_port=None,
                     extra_args=["--reset-settings", "-gdb", f"tcp:127.0.0.1:{args.port}"],
                     liveview_timeout=75, boot_retries=1) as sess:
        q = sess.qmp
        inject_mailbox(b"Z52\\WL.PATCH", (build / "Z52/WL.PATCH").read_bytes(),
                       args.port, qmp=q)
        print(q.wait_loader("OK", timeout=90), flush=True)
        q.set_mcu("lever=video")
        try:
            q.wait_liveview(mode=1, timeout=35)
        except TimeoutError as exc:
            print("baseline wait:", exc, flush=True)
        dump(q, slot, "start-video")
        q.snap(out / "start-video.png")
        if args.choose:
            opening = q.enter_menu(timeout=24)
            if opening.page == 0x1a:
                for k in ("left", "down", "right"):
                    q.key(k, hold=.48, delay=.82)
            q.navigate_menu([(0x105, 16)], out_png=out / "menu.png", timeout=24)
            for k in ("right",):
                q.key(k, hold=.48, delay=.82)
            for _ in range(4):
                q.key("down", hold=.48, delay=.82)
            q.snap(out / "choice.png")
            q.key("ok", hold=.48, delay=.82)
            q.snap(out / "after-ok.png")
            q.key("half", hold=.5, delay=.2)
            for n in range(1, 7):
                time.sleep(1.0)
                dump(q, slot, f"after-half-{n}")
            q.snap(out / "selected.png")
        if args.off:
            q.enter_menu(timeout=24)
            q.navigate_menu([(0x105, 16)], out_png=out / "menu-off.png", timeout=24)
            q.key("right", hold=.48, delay=.82)
            for _ in range(4):
                q.key("up", hold=.48, delay=.82)
            q.snap(out / "choice-off.png")
            q.key("ok", hold=.48, delay=.82)
            q.key("half", hold=.5, delay=.2)
            for n in range(1, 9):
                time.sleep(1.0)
                dump(q, slot, f"after-off-{n}")
            q.snap(out / "off.png")
        print("switching photo", flush=True)
        q.set_mcu("lever=photo")
        for n in range(1, 9):
            time.sleep(1.0)
            dump(q, slot, f"photo-{n}")
        q.snap(out / "photo.png")
        print("switching video", flush=True)
        q.set_mcu("lever=video")
        for n in range(1, 9):
            time.sleep(1.0)
            dump(q, slot, f"video-{n}")
        q.snap(out / "video.png")
        print("done", flush=True)


if __name__ == "__main__":
    main()
