"""Exploratory QEMU probe for desqueeze geometry across movie record start/stop.

Kept with the research tooling for reproducibility, but not part of the accepted
validation set: TCG never completed the record start/stop sequence reliably.
"""
from __future__ import annotations

import json
from pathlib import Path
import time

from tools.qemu_harness import FW_DATA, QemuSession, inject_mailbox


def main():
    out = Path("build/record-probe")
    out.mkdir(parents=True, exist_ok=True)
    build = Path("build/full")
    manifest = json.loads((build / "patch_manifest.json").read_text())
    slot = manifest["ram_slots"]["desqueeze"]["va"]
    rec_va = FW_DATA.MOVIE_REC_STATE_VA
    base = FW_DATA.DISP1_BASE
    port = 21940
    with QemuSession(Path("build/loader/eg2270_loader.bi").resolve(),
                     log_path=out / "qemu.log", gdb_port=None,
                     extra_args=["--reset-settings", "-gdb", f"tcp:127.0.0.1:{port}"],
                     liveview_timeout=90, boot_retries=1) as sess:
        q = sess.qmp
        inject_mailbox(b"Z52\\WL.PATCH", (build / "Z52/WL.PATCH").read_bytes(), port, qmp=q)
        print(q.wait_loader("OK", timeout=90), flush=True)
        q.key("half", hold=.3, delay=.2)

        def geo():
            return (q.read_words(slot, 12),
                    q.read_words(base + 0x208, 1)[0],
                    q.read_words(base + 0x800, 1)[0],
                    q.read_words(base + 0x210, 2))

        def wait_geo(label, pred, timeout=150, wake=True):
            end = time.monotonic() + timeout
            nxt = 0.0
            last = None
            while time.monotonic() < end:
                last = geo()
                if pred(last):
                    print(label, "state", last[0], "size", hex(last[1]),
                          "origin", hex(last[2]), "yptr", [hex(v) for v in last[3]],
                          flush=True)
                    return last
                if wake and time.monotonic() >= nxt:
                    q.key("half", hold=.25, delay=.15)
                    nxt = time.monotonic() + 4.0
                time.sleep(.4)
            raise AssertionError(f"timeout {label}: {last}")

        q.set_mcu("lever=video")
        wait_geo("baseline", lambda v: v[0][:2] == [0, 0] and
                 v[1] == 0x2400400 and v[2] == 0x360000)

        # Pick 1.50x.
        if q.enter_menu(timeout=24).page == 0x1a:
            for k in ("left", "down", "right"):
                q.key(k, hold=.48, delay=.8)
        q.navigate_menu([(0x105, 16)], out_png=out / "row.png", timeout=24)
        for k in ("right",):
            q.key(k, hold=.48, delay=.8)
        for _ in range(4):
            q.key("down", hold=.48, delay=.8)
        q.key("ok", hold=.48, delay=.8)
        q.wait_cursor(0x105, 16)
        q.key("half", hold=.5, delay=.1)
        wait_geo("x150", lambda v: v[0][:2] == [4, 4] and
                 v[1] == 0x1800400 and v[2] == 0x960000, timeout=60)

        print("record-state-before", q.read_words(rec_va, 1)[0], flush=True)
        q.key("movie", hold=.2, delay=.1)
        rec_on = None
        end = time.monotonic() + 25
        while time.monotonic() < end:
            rec_on = q.read_words(rec_va, 1)[0]
            print("record-state", rec_on, flush=True)
            if rec_on >= 2:
                break
            time.sleep(.6)
        assert rec_on is not None and rec_on >= 2, f"movie did not start: rec={rec_on}"
        q.snap(out / "recording.png", 1)
        during = geo()
        print("during", "state", during[0], "size", hex(during[1]),
              "origin", hex(during[2]), "rec", q.read_words(rec_va, 1)[0], flush=True)
        assert during[0][:2] == [4, 4] and during[1] == 0x1800400 and during[2] == 0x960000

        q.key("movie", hold=.2, delay=.1)
        rec_off = None
        end = time.monotonic() + 25
        while time.monotonic() < end:
            rec_off = q.read_words(rec_va, 1)[0]
            print("record-state-after", rec_off, flush=True)
            if rec_off < 2:
                break
            time.sleep(.6)
        assert rec_off is not None and rec_off < 2, f"movie did not stop: rec={rec_off}"
        after = geo()
        print("after", "state", after[0], "size", hex(after[1]),
              "origin", hex(after[2]), "rec", rec_off, flush=True)
        assert after[0][:2] == [4, 4] and after[1] == 0x1800400 and after[2] == 0x960000
        q.snap(out / "after-record.png", 1)
        print("PASS record", flush=True)


if __name__ == "__main__":
    main()
