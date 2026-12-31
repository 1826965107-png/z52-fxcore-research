"""Two-stage OpenGate + desqueeze check without dynamic video replan.

Stage `prepare` boots with --reset-settings, enables H.265 3:2 OpenGate and
quits once the display reaches 1024x682. Stage `verify` boots from that saved
SNOR without resetting settings, enters video, and selects 1.50x. Run both
against the same isolated Z52_RUN_DIR and the display-origin QEMU build.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import time

from tools.qemu_harness import FW_DATA, QemuSession, inject_mailbox


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("stage", choices=("prepare", "verify"))
    ap.add_argument("--build", default="build/full")
    ap.add_argument("--out", default="build/opengate-persist")
    ap.add_argument("--port", type=int, default=21920)
    args = ap.parse_args()
    build, out = Path(args.build), Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    manifest = json.loads((build / "patch_manifest.json").read_text())
    slot = manifest["ram_slots"]["desqueeze"]["va"]
    extra = ["--reset-settings"] if args.stage == "prepare" else []
    with QemuSession(Path("build/loader/eg2270_loader.bi").resolve(),
                     log_path=out / f"qemu-{args.stage}.log", gdb_port=None,
                     extra_args=[*extra, "-gdb", f"tcp:127.0.0.1:{args.port}"],
                     liveview_timeout=75, boot_retries=0) as sess:
        q = sess.qmp
        inject_mailbox(b"Z52\\WL.PATCH", (build / "Z52/WL.PATCH").read_bytes(),
                       args.port, qmp=q)
        print(q.wait_loader("OK", timeout=90), flush=True)
        base = FW_DATA.DISP1_BASE

        def geometry():
            return (q.read_words(slot, 12),
                    q.read_words(base + 0x208, 1)[0],
                    q.read_words(base + 0x800, 1)[0])

        def wait(label, pred, timeout=45):
            end = time.monotonic() + timeout
            last = None
            while time.monotonic() < end:
                last = geometry()
                state, size, origin = last
                print(label, "state", state, "size", hex(size),
                      "origin", hex(origin), flush=True)
                if pred(last):
                    return last
                time.sleep(1.0)
            raise AssertionError(f"timeout {label}: {last}")

        def tap(key):
            q.key(key, hold=.48, delay=.82)

        q.set_mcu("lever=video")
        if args.stage == "verify":
            # OpenGate was persisted; allow the slower initial video replan.
            time.sleep(5)
        else:
            q.wait_liveview(mode=1, timeout=35)
        state, size, origin = geometry()
        print("start", state, hex(size), hex(origin), flush=True)

        if args.stage == "prepare":
            # Starting video from photo mode is 16:9; turn OpenGate on once.
            if q.enter_menu(timeout=24).page == 0x1a:
                for k in ("left", "down", "right"):
                    tap(k)
            q.navigate_menu([(0x105, 14)], out_png=out / "prepare-row14.png", timeout=24)
            tap("right")
            tap("down")
            tap("ok")
            q.wait_cursor(0x105, 14)
            q.key("half", hold=.5, delay=.1)
            wait("prepare-opengate", lambda v: v[1] == 0x2aa0400 and v[2] == 0)
            q.snap(out / "prepare-opengate.png", 1)
            time.sleep(2.0)
            print("PASS prepare", flush=True)
            return

        wait("verify-open", lambda v: v[1] == 0x2aa0400 and v[2] == 0, timeout=45)
        q.snap(out / "verify-opengate.png", 1)
        if q.enter_menu(timeout=24).page == 0x1a:
            for k in ("left", "down", "right"):
                tap(k)
        q.navigate_menu([(0x105, 16)], out_png=out / "verify-row16.png", timeout=24)
        tap("right")
        for _ in range(4):
            tap("down")
        tap("ok")
        q.wait_cursor(0x105, 16)
        q.key("half", hold=.5, delay=.1)
        final = wait("verify-og-150", lambda v: v[0][:2] == [4, 4] and
                     v[1] == 0x1c60400 and v[2] == 0x720000, timeout=60)
        q.snap(out / "verify-og-150.png", 1)
        print("PASS verify", final, flush=True)


if __name__ == "__main__":
    main()
