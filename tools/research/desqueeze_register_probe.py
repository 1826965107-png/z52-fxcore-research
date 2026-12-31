"""QEMU runtime probe: selecting a ratio installs mp_disp playback dispatchers."""
from __future__ import annotations

import json
from pathlib import Path
import time
import argparse

from tools.qemu_harness import QemuSession, inject_mailbox

SLOTS = (0x0A047C4358, 0x0A047C9EA0, 0x0A049AE978)
ORIGS = (0x4072309C, 0x40728470, 0x407E9468)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default="build/full")
    ap.add_argument("--row", type=int, default=16)
    ap.add_argument("--port", type=int, default=21877)
    args = ap.parse_args()
    out = Path("build/register-probe")
    out.mkdir(parents=True, exist_ok=True)
    build = Path(args.build)
    manifest = json.loads((build / "patch_manifest.json").read_text())
    slot = manifest["ram_slots"]["desqueeze"]["va"]
    mp_va = manifest["ram_slots"]["mp_disp"]["va"]
    port = args.port
    with QemuSession(Path("build/loader/eg2270_loader.bi").resolve(),
                     log_path=out / "qemu.log", gdb_port=None,
                     liveview_timeout=75, boot_retries=1,
                     extra_args=["--reset-settings", "-gdb", f"tcp:127.0.0.1:{port}"]) as sess:
        q = sess.qmp
        inject_mailbox(b"Z52\\WL.PATCH", (build / "Z52/WL.PATCH").read_bytes(), port, qmp=q)
        print(q.wait_loader("OK", timeout=90), flush=True)
        before = [q.read_words(a, 2) for a in SLOTS]
        before_fn = q.read_words(mp_va + 0x20, 2)
        print("before", [[hex(x) for x in p] for p in before], flush=True)
        print("before desq_fn", [hex(x) for x in before_fn], flush=True)

        def tap(k):
            q.key(k, hold=.48, delay=.8)

        opening = q.enter_menu(timeout=24)
        if opening.page == 0x1a:
            for k in ("left", "down", "right"):
                tap(k)
        q.navigate_menu([(0x105, args.row)], out_png=out / "row.png", timeout=24)
        tap("right")
        q.wait_menu_page(0x114)
        for _ in range(4):
            tap("down")
        q.snap(out / "choice.png")
        tap("ok")
        q.wait_cursor(0x105, args.row)
        time.sleep(0.8)
        state = q.read_words(slot, 13)
        after = [q.read_words(a, 2) for a in SLOTS]
        after_fn = q.read_words(mp_va + 0x20, 2)
        print("state", [hex(x) for x in state], flush=True)
        print("after", [[hex(x) for x in p] for p in after], flush=True)
        print("after desq_fn", [hex(x) for x in after_fn], flush=True)
        words_before = [p[0] | (p[1] << 32) for p in before]
        words_after = [p[0] | (p[1] << 32) for p in after]
        assert state[0] == 4 and state[-1] == 1, state
        assert before_fn == [0, 0] and after_fn != [0, 0]
        assert words_before == words_after
        assert all(a != o for a, o in zip(words_after, ORIGS))
        print("PASS register", flush=True)


if __name__ == "__main__":
    main()
