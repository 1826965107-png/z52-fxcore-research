"""Cross-check every desqueeze ratio in QEMU against the host geometry program.

Prerequisites: build/loader, build/full, and build/disp-origin from
tools.research.qemu_disp_origin, with Z52_RUN_DIR set to an isolated run dir.
Run from repo root: python3 -B -m tools.research.desqueeze_matrix
"""
from __future__ import annotations

import json
from pathlib import Path
import subprocess
import time

from tools.qemu_harness import FW_DATA, QemuSession, inject_mailbox

ROOT = Path(__file__).resolve().parents[2]
DSQ = ROOT / "features/display/desqueeze"


def host_oracle(out: Path) -> dict[tuple[int, int, int], tuple[int, ...]]:
    exe = out / "dsq_oracle"
    subprocess.run(["gcc", "-O2", "-std=c11", "-I", str(DSQ),
                    "-I", str(ROOT / "firmware/z52_c120"),
                    str(Path(__file__).with_name("dsq_oracle.c")), "-o", str(exe)],
                   check=True)
    result = {}
    for line in subprocess.check_output([str(exe)], text=True).splitlines():
        dev, aspect, idx, ok, x0, y0, x1, y1 = map(int, line.split())
        result[(dev, aspect, idx)] = (ok, x0, y0, x1, y1)
    assert len(result) == 3 * 2 * 7 and all(v[0] for v in result.values())
    return result


def main():
    out = Path("build/research/matrix")
    out.mkdir(parents=True, exist_ok=True)
    oracle = host_oracle(out)
    build = Path("build/full")
    manifest = json.loads((build / "patch_manifest.json").read_text())
    slot = manifest["ram_slots"]["desqueeze"]["va"]
    port = 21876
    base = FW_DATA.DISP1_BASE
    with QemuSession(Path("build/loader/eg2270_loader.bi").resolve(),
                     log_path=out / "qemu.log", gdb_port=None,
                     liveview_timeout=75, boot_retries=1,
                     extra_args=["--reset-settings", "-gdb", f"tcp:127.0.0.1:{port}"]) as sess:
        q = sess.qmp
        inject_mailbox(b"Z52\\WL.PATCH", (build / "Z52/WL.PATCH").read_bytes(), port, qmp=q)
        print(q.wait_loader("OK", timeout=90), flush=True)
        q.key("half", hold=.3, delay=.2)

        def read():
            state = q.read_words(slot, 12)
            size = q.read_words(base + 0x208, 1)[0]
            origin = q.read_words(base + 0x800, 1)[0]
            return state, size, origin

        def wait(label, pred, timeout=100):
            end = time.monotonic() + timeout
            last = None
            while time.monotonic() < end:
                last = read()
                if pred(last):
                    state, size, origin = last
                    print(label, "state", state, "size", hex(size),
                          "origin", hex(origin), flush=True)
                    return last
                time.sleep(0.4)
            raise AssertionError(f"timeout {label}: {last}")

        def tap(key):
            q.key(key, hold=.48, delay=.8)

        current = 0
        q.set_mcu("lever=video")
        # TCG can spend tens of seconds on the video transition. A real
        # camera sleeps after idle input, so give it a harmless half-press
        # every few seconds while waiting instead of letting it power off.
        end = time.monotonic() + 150
        next_wake = 0.0
        baseline_ok = False
        while time.monotonic() < end:
            state, size, origin = read()
            if state[:2] == [0, 0] and size == 0x2400400 and origin == 0x360000:
                baseline_ok = True
                break
            if time.monotonic() >= next_wake:
                q.key("half", hold=.25, delay=.15)
                next_wake = time.monotonic() + 4.0
            time.sleep(0.4)
        assert baseline_ok, f"baseline timeout: state={state} size={hex(size)} origin={hex(origin)}"
        print("baseline", "state", state, "size", hex(size), "origin", hex(origin), flush=True)

        for idx in range(1, 8):
            if q.enter_menu(timeout=24).page == 0x1a:
                for k in ("left", "down", "right"):
                    tap(k)
            q.navigate_menu([(0x105, 16)], out_png=out / f"row-{idx}.png", timeout=24)
            tap("right")
            q.wait_menu_page(0x114)
            for _ in range(abs(idx - current)):
                tap("down" if idx > current else "up")
            q.snap(out / f"choice-{idx}.png")
            tap("ok")
            q.wait_cursor(0x105, 16)
            q.key("half", hold=.5, delay=.1)
            ok, x0, y0, x1, y1 = oracle[(0, 1, idx)]
            assert ok and x0 == 0 and x1 == 1024
            height = y1 - y0
            expected_size = (height << 16) | 1024
            expected_origin = y0 << 16
            expected_shown = y0 | (y1 << 16)
            state, size, origin = wait(
                f"ratio-{idx}", lambda v: v[0][:2] == [idx, idx] and
                v[0][10] == (54 | (630 << 16)) and v[0][11] == expected_shown and
                v[1] == expected_size and v[2] == expected_origin and v[0][7] == 0)
            q.snap(out / f"ratio-{idx}.png", 1)
            current = idx

        if q.enter_menu(timeout=24).page == 0x1a:
            for k in ("left", "down", "right"):
                tap(k)
        q.navigate_menu([(0x105, 16)], out_png=out / "row-off.png", timeout=24)
        tap("right")
        q.wait_menu_page(0x114)
        for _ in range(current):
            tap("up")
        tap("ok")
        q.wait_cursor(0x105, 16)
        q.key("half", hold=.5, delay=.1)
        wait("off", lambda v: v[0][:2] == [0, 0] and v[0][7] == 0 and
             v[1] == 0x2400400 and v[2] == 0x360000)
        q.snap(out / "off.png", 1)
        print("PASS matrix: 7/7 ratios matched host oracle", flush=True)


if __name__ == "__main__":
    main()
