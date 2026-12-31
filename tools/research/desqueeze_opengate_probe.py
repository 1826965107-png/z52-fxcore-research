"""QEMU check: H.265 3:2 OpenGate + 1.50x desqueeze, using display origin build."""
from __future__ import annotations

import json
from pathlib import Path
import time

from tools.qemu_harness import FW_DATA, QemuSession, inject_mailbox


def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default="build/full")
    ap.add_argument("--out", default="build/opengate-probe")
    ap.add_argument("--port", type=int, default=21910)
    args = ap.parse_args()
    build, out = Path(args.build), Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    manifest = json.loads((build / "patch_manifest.json").read_text())
    slot = manifest["ram_slots"]["desqueeze"]["va"]

    with QemuSession(Path("build/loader/eg2270_loader.bi").resolve(),
                     log_path=out / "qemu.log", gdb_port=None,
                     extra_args=["--reset-settings", "-gdb", f"tcp:127.0.0.1:{args.port}"],
                     liveview_timeout=75, boot_retries=1) as sess:
        q = sess.qmp
        inject_mailbox(b"Z52\\WL.PATCH", (build / "Z52/WL.PATCH").read_bytes(),
                       args.port, qmp=q)
        print(q.wait_loader("OK", timeout=90), flush=True)
        q.key("half", hold=.3, delay=.2)

        base = FW_DATA.DISP1_BASE

        def dump(label):
            state = q.read_words(slot, 12)
            size = q.read_words(base + 0x208, 1)[0]
            origin = q.read_words(base + 0x800, 1)[0]
            yptr = q.read_words(base + 0x210, 2)
            return state, size, origin, yptr

        def wait(label, pred, timeout=45):
            end = time.monotonic() + timeout
            got = None
            while time.monotonic() < end:
                got = dump(label)
                if pred(got):
                    print(label, "state", got[0], "size", hex(got[1]),
                          "origin", hex(got[2]), "yptr", [hex(x) for x in got[3]],
                          flush=True)
                    return got
                time.sleep(0.7)
            raise AssertionError(f"timeout: {label}, last={got}")

        def tap(k):
            q.key(k, hold=.48, delay=.82)

        def open_video_menu(row):
            if q.enter_menu(timeout=24).page == 0x1a:
                for k in ("left", "down", "right"):
                    tap(k)
            q.navigate_menu([(0x105, row)], out_png=out / f"row{row}.png", timeout=24)
            tap("right")

        def choose(row, downs, label):
            open_video_menu(row)
            for _ in range(downs):
                tap("down")
            tap("ok")
            q.wait_cursor(0x105, row)
            q.key("half", hold=.5, delay=.1)

        q.set_mcu("lever=video")
        end = time.monotonic() + 150
        next_wake = 0.0
        baseline_ok = False
        while time.monotonic() < end:
            got = dump("video-stock")
            if got[1] == 0x2400400 and got[2] == 0x360000:
                print("video-stock state", got[0], "size", hex(got[1]),
                      "origin", hex(got[2]), flush=True)
                baseline_ok = True
                break
            if time.monotonic() >= next_wake:
                q.key("half", hold=.25, delay=.15)
                next_wake = time.monotonic() + 4.0
            time.sleep(0.4)
        assert baseline_ok, "baseline timeout"

        choose(16, 4, "desqueeze-150")
        wait("16x9-150", lambda v: v[0][:2] == [4, 4] and
             v[1] == 0x1800400 and v[2] == 0x960000)
        q.snap(out / "16x9-150.png", 1)

        # Enter with desqueeze already active, then turn OpenGate on. This avoids
        # reopening the video menu after the emulator's unmodelled 0x15432004 write.
        choose(14, 1, "opengate-on")
        wait("og-150", lambda v: v[0][:2] == [4, 4] and
             v[1] == 0x1c60400 and v[2] == 0x720000, timeout=60)
        q.snap(out / "opengate-150.png", 1)
        print("PASS", flush=True)


if __name__ == "__main__":
    main()
