"""From repo root: python3 -m tools.research.desqueeze_smoke build/full build/run01.

Uses the DISP Direct Input registers as the observable result. The QEMU TCG
frame-pointer heuristic in wait_liveview can time out during long menu
sequences even while the display plane is updating, so assertions after the
menu use bounded polling of the programmed geometry instead.
"""
import argparse
import json
from pathlib import Path
import time

from tools.qemu_harness import FW_DATA, QemuSession, inject_mailbox


def read_display(q, slot_va):
    base = FW_DATA.DISP1_BASE
    state = q.read_words(slot_va, 12) if slot_va else []
    size = q.read_words(base + 0x208, 1)[0]
    origin = q.read_words(base + 0x800, 2)[0]
    yptr = q.read_words(base + 0x210, 2)
    return state, size, origin, yptr


def run(build, out, row=16, port=21876):
    out.mkdir(parents=True, exist_ok=False)
    manifest = json.loads((build / "patch_manifest.json").read_text())
    slot = manifest["ram_slots"].get("desqueeze")
    with QemuSession(Path("build/loader/eg2270_loader.bi").resolve(),
                     log_path=out / "qemu.log", gdb_port=None,
                     extra_args=["--reset-settings", "-gdb", f"tcp:127.0.0.1:{port}"],
                     liveview_timeout=75, boot_retries=1) as session:
        q = session.qmp
        inject_mailbox(b"Z52\\WL.PATCH", (build / "Z52/WL.PATCH").read_bytes(), port, qmp=q)
        print(q.wait_loader("OK", timeout=90), flush=True)
        q.key("half", hold=.3, delay=.2)

        def wait_for(name, predicate, timeout=40):
            deadline = time.monotonic() + timeout
            last = None
            while time.monotonic() < deadline:
                last = read_display(q, slot["va"] if slot else None)
                if predicate(last):
                    state, size, origin, _ = last
                    print(name, "state", state, "size", hex(size),
                          "origin", hex(origin), flush=True)
                    return last
                time.sleep(0.35)
            raise AssertionError(f"{name}: timeout, last={last}")

        def tap(key):
            q.key(key, hold=.48, delay=.82)

        def choose(steps, label):
            if q.enter_menu(timeout=24).page == 0x1a:
                for key in ("left", "down", "right"):
                    tap(key)
            q.navigate_menu([(0x105, row)], out_png=out / (label + "-row.png"), timeout=24)
            tap("right")
            q.wait_menu_page(0x114)
            for _ in range(abs(steps)):
                tap("down" if steps > 0 else "up")
            q.snap(out / (label + "-choice.png"))
            tap("ok")
            q.wait_cursor(0x105, row)
            q.key("half", hold=.5, delay=.1)

        q.set_mcu("lever=video")
        end = time.monotonic() + 120
        next_wake = 0.0
        baseline_ok = False
        while time.monotonic() < end:
            got = read_display(q, slot["va"] if slot else None)
            if not slot or (got[1] == 0x2400400 and got[2] == 0x360000):
                print("baseline", "state", got[0], "size", hex(got[1]),
                      "origin", hex(got[2]), flush=True)
                baseline_ok = True
                break
            if time.monotonic() >= next_wake:
                q.key("half", hold=.25, delay=.15)
                next_wake = time.monotonic() + 4.0
            time.sleep(0.4)
        assert baseline_ok, "baseline timeout"
        q.snap(out / "baseline.png", 1)
        if slot:
            choose(4, "x150")
            wait_for("x150", lambda v: v[0][:2] == [4, 4] and
                     v[1] == 0x1800400 and v[2] == 0x960000)
            # Two distinct Direct Input Y addresses prove frames keep cycling.
            seen = set()
            for _ in range(12):
                seen.add(tuple(read_display(q, slot["va"])[3]))
                if len(seen) >= 2:
                    break
                time.sleep(0.5)
            assert len(seen) >= 2, f"x150 frame pointer did not advance: {seen}"
            q.snap(out / "x150.png", 1)

            choose(3, "x200")
            wait_for("x200", lambda v: v[0][:2] == [7, 7] and
                     v[1] == 0x1200400 and v[2] == 0xc60000)
            q.snap(out / "x200.png", 1)

            choose(-7, "off")
            wait_for("off", lambda v: v[0][:2] == [0, 0] and
                     v[1] == 0x2400400 and v[2] == 0x360000)
            q.snap(out / "off.png", 1)
        print("PASS", flush=True)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("build", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--row", type=int, default=16,
                    help="desqueeze row in the video shooting menu")
    ap.add_argument("--port", type=int, default=21876)
    args = ap.parse_args()
    run(args.build, args.out, row=args.row, port=args.port)
