#!/usr/bin/env python3
"""Headless QEMU USB/IP end-to-end verification for Stage 2 (`--profile debug` FXP2).

Verifies:
  1. Without Z52\\WL.DBG: 100% stock passthrough (130 PTP ops, FXP2 HELLO -> 0x2005).
  2. With Z52\\WL.DBG staged in QSD2: 134 PTP ops (0x95E0..0x95E3), HELLO, IDENTITY,
     STATUS, SYSREGS, TRANSLATE, MEM_READ, invalid-VA fault rejection, read-only default,
     UNLOCK_WRITE + RAM write/readback + Flash write hard-rejection, disconnect/reopen
     session auto-revoking write lock, `tasks` enumeration, and `stack <tid>` inspection.
  3. Menu state (where periodic_tick 0x41013668 does NOT run): proves independent RTOS
     task stays alive (`task_ticks` advances) and `SYSREGS`/`TRANSLATE`/`MEM_READ`/`tasks`
     work cleanly in Menu as well as LiveView.
"""
from __future__ import annotations

import json
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from tools.ptp import (  # noqa: E402
    FXP2_CAP_DISP_DIAG,
    FXP2_CAP_RTOS_DIAG,
    FXP2_CAP_SCREENSHOT,
    FXP2_CMD_RTOS_DIAG,
    FXP2_MEM_FLAG_BYPASS_TRANSLATE,
    FXP2_OP_HELLO,
    FXP2_SNAP_OP_ABORT,
    FXP2_SNAP_OP_BEGIN,
    FXP2_ST_ERR_BUSY,
    FXP2_ST_ERR_UNSUPPORTED,
    Fxp2Client,
    Fxp2Error,
    QemuUsbIpTransport,
    RC_OP_NOT_SUPPORTED,
    capture_screenshot,
    decode_png_rgb24,
)
from tools.qemu_harness import (  # noqa: E402
    DEFAULT_USBIP_SOCK,
    RUN_DIR,
    QemuSession,
    vfs_stage_files,
)


def main() -> int:
    loader_bi = ROOT / "build" / "loader_debug" / "eg2270_loader.bi"
    loader_manifest = ROOT / "build" / "loader_debug" / "loader_manifest.json"
    wl_patch = ROOT / "build" / "sd_card_debug" / "Z52" / "WL.PATCH"
    patch_manifest = ROOT / "build" / "sd_card_debug" / "patch_manifest.json"
    for p in (loader_bi, loader_manifest, wl_patch, patch_manifest):
        if not p.is_file():
            raise SystemExit(f"Missing debug build artifact: {p}")
    expected_loader_id = int(json.loads(loader_manifest.read_text(encoding="utf-8"))["loader_id"], 16)
    patch_doc = json.loads(patch_manifest.read_text(encoding="utf-8"))
    staging_owners = {int(k): str(v) for k, v in patch_doc.get("staging_owners", {}).items()}

    usbip_sock = DEFAULT_USBIP_SOCK
    log_path = RUN_DIR / "z52_ptp_e2e.log"

    print(f"[*] Starting headless QEMU with --usbip {usbip_sock} ...")
    with QemuSession(loader_bi, log_path=log_path, usbip_sock=usbip_sock) as sess:
        assert sess.qmp is not None
        q = sess.qmp
        print("[+] LiveView reached; staging debug WL.PATCH (no WL.DBG yet) ...")
        vfs_stage_files({"Z52\\WL.PATCH": wl_patch.read_bytes()}, qmp=q, generation=1)
        lst = q.wait_loader("OK", timeout=45.0)
        print(f"[+] Loader v3 OK: {lst}")
        time.sleep(0.5)

        # --- Phase 1: No WL.DBG -> stock 130 ops & HELLO returns 0x2005 ---
        with QemuUsbIpTransport(str(usbip_sock), timeout=15.0) as tr:
            di_off = tr.get_device_info()
            print(f"[+] [No WL.DBG] Device={di_off.manufacturer} {di_off.model} ops={len(di_off.operations)}")
            assert len(di_off.operations) == 130, f"Expected 130 stock ops, got {len(di_off.operations)}"
            assert FXP2_OP_HELLO not in di_off.operations
            resp_off = tr.transaction(FXP2_OP_HELLO, expect_data=True)
            assert resp_off.code == RC_OP_NOT_SUPPORTED, f"Expected 0x2005, got {resp_off.code:#06x}"
            print("[+] [No WL.DBG] Verified 130 stock ops and 0x2005 gate rejection")

        # --- Phase 2: Stage Z52\WL.DBG -> 134 ops & full LiveView FXP2 monitor ---
        vfs_stage_files({"Z52\\WL.PATCH": wl_patch.read_bytes(), "Z52\\WL.DBG": b"1"}, qmp=q, generation=2)
        time.sleep(0.4)  # let background RTOS task refresh gate (~50ms period)

        with QemuUsbIpTransport(str(usbip_sock), timeout=15.0) as tr:
            di_on = tr.get_device_info()
            print(f"[+] [WL.DBG ON] ops={len(di_on.operations)} (0x95E0 present={FXP2_OP_HELLO in di_on.operations})")
            assert len(di_on.operations) == 134, f"Expected 134 ops, got {len(di_on.operations)}"
            assert all(op in di_on.operations for op in (0x95E0, 0x95E1, 0x95E2, 0x95E3))

            c = Fxp2Client(tr, staging_owners=staging_owners)
            h = c.hello()
            assert h.gate_active and h.task_running and not h.write_unlocked
            assert h.loader_id == expected_loader_id
            assert (h.caps & (FXP2_CAP_DISP_DIAG | FXP2_CAP_SCREENSHOT | FXP2_CAP_RTOS_DIAG)) == (
                FXP2_CAP_DISP_DIAG | FXP2_CAP_SCREENSHOT | FXP2_CAP_RTOS_DIAG
            ), f"Missing C2 caps in HELLO: {h.caps:#x}"
            ident = c.identity()
            assert ident.target == "z52_c120" and ident.task_id > 0 and ident.task_ticks > 0
            print(f"[+] [LiveView] HELLO + IDENTITY OK (task_id={ident.task_id}, ticks={ident.task_ticks})")

            # C2: Read-only DISP_INFO in LiveView + strict screenshot rejection outside static menu & on EVF
            d_lv = c.disp_info()
            assert d_lv.units[1].running and d_lv.units[1].l0_format == 6
            assert not d_lv.menu_valid and d_lv.stage_owner_name == "NONE"
            try:
                capture_screenshot(c, unit="lcd", retries=0)
                raise AssertionError("Expected screenshot V1 to reject non-menu LiveView")
            except Fxp2Error as exc:
                assert exc.status == FXP2_ST_ERR_UNSUPPORTED, f"Expected ERR_UNSUPPORTED, got {exc}"
            try:
                capture_screenshot(c, unit="evf", retries=0)
                raise AssertionError("Expected screenshot V1 to reject unverified EVF")
            except Fxp2Error as exc:
                assert exc.status == FXP2_ST_ERR_UNSUPPORTED, f"Expected ERR_UNSUPPORTED, got {exc}"
            print(
                f"[+] [C2 LiveView] disp_info OK (LCD {d_lv.units[1].roi_w}x{d_lv.units[1].roi_h} "
                f"fmt={d_lv.units[1].l0_format} attr={d_lv.units[1].color_attr:#06x}); non-menu & EVF rejected cleanly"
            )

            # C2: Audited RTOS diagnostic whitelist (RO ops, unknown op rejection, unlock-gated ops, truncation)
            dver, op_mask, unlock_mask = c.rtos_diag_list()
            assert dver == 1 and op_mask == 0x3F and unlock_mask == 0x3C
            _dsum = c.rtos_diag_disp()
            assert _dsum.units[1].running
            try:
                c.rtos_diag(99)
                raise AssertionError("Expected unknown RTOS diag op to fail with ERR_BAD_CMD")
            except Fxp2Error as exc:
                assert exc.status == 1, f"Expected ERR_BAD_CMD(1), got {exc}"
            try:
                c.rtos_diag_ref_tsk(ident.task_id)
                raise AssertionError("Expected ref_tsk to fail while read-only")
            except Fxp2Error as exc:
                assert exc.status == 3, f"Expected ERR_READ_ONLY(3), got {exc}"
            c.unlock_write()
            rtsk = c.rtos_diag_ref_tsk(ident.task_id)
            assert rtsk.fw_rc == 0 and rtsk.stksz == 8192 and rtsk.tskpri == 180
            imb_pools, imb_trunc = c.rtos_diag_imb_pools(0, 64)
            assert len(imb_pools) == 64 and not imb_trunc
            sd_diag = c.rtos_diag_sd_slots()
            assert sd_diag.stage_owner == 0 and not sd_diag.snap_active
            props_all, props_trunc = c.rtos_diag_props()
            assert len(props_all) == 8 and not props_trunc
            props_cut, props_cut_trunc = c.rtos_diag_props(max_out=24)
            assert len(props_cut) == 3 and props_cut_trunc
            c.lock_write()
            print(
                f"[+] [C2 RTOS Diag] Whitelist OK (ref_tsk tid={rtsk.tid} stat={rtsk.stat_name} pri={rtsk.tskpri}, "
                f"imb={sum(1 for p in imb_pools if p.active)}/64 active, props={len(props_all)}, trunc_check=OK)"
            )

            sr = c.sysregs()
            assert sr.current_el == 0x4, f"Unexpected CurrentEL={sr.current_el:#x}"
            assert sr.ttbr0_el1 != 0
            assert 0x40900000 <= sr.vbar_el1 < 0x40B80000 and (sr.vbar_el1 & 0x7FF) == 0, (
                f"Expected 2 KiB-aligned wrapper VBAR_EL1 in WL.PATCH RX, got {sr.vbar_el1:#x}"
            )
            print(f"[+] [LiveView] SYSREGS OK (TTBR0={sr.ttbr0_el1:#x}, VBAR={sr.vbar_el1:#x}, OSLSR={sr.oslsr_el1:#x})")

            cd0 = c.crash_dump()
            assert cd0.magic == 0x4242355A and cd0.vbar_active_va == sr.vbar_el1
            assert cd0.vbar_installed_mask != 0 and not cd0.crash_valid
            print(f"[+] [LiveView] VBAR_EL1 Blackbox OK (installed_mask={cd0.vbar_installed_mask:#x})")

            tr_ram = c.translate(0x0A165F0000)
            assert not tr_ram.fault and not tr_ram.is_device and not tr_ram.is_flash
            tr_flash = c.translate(0x45980000)
            assert tr_flash.is_flash
            tr_bad = c.translate(0xDEADBEEF0000)
            assert tr_bad.fault
            print(f"[+] [LiveView] TRANSLATE OK (RAM PA={tr_ram.pa:#x}, flash={tr_flash.is_flash}, bad_fault={tr_bad.fault})")

            gate_hdr = c.mem_read(0x0A165F0000, 16, width=4)
            assert gate_hdr[:4] == b"G25Z" or gate_hdr[:4] == b"Z52G" or struct.unpack("<I", gate_hdr[:4])[0] == 0x5A353247
            print(f"[+] [LiveView] MEM_READ OK (gate magic={struct.unpack('<I', gate_hdr[:4])[0]:#010x})")

            # Illegal address must fail cleanly with FXP2_ST_ERR_FAULT (4)
            try:
                c.mem_read(0xDEADBEEF0000, 4, width=4)
                raise AssertionError("Expected Fxp2Error on unmapped address")
            except Fxp2Error as exc:
                assert exc.status == 4, f"Expected ERR_FAULT(4), got {exc}"
            print("[+] [LiveView] Illegal address rejected cleanly (ERR_FAULT)")

            # Stage 2B: Deliberately bypass AT S1E1R pre-check to trigger a REAL CPU Data Abort (EC=0x25)
            # and verify VBAR_EL1 +0x200 recovers gracefully without crashing the camera!
            try:
                c.mem_read(0xDEADBEEF0000, 4, width=4, flags=FXP2_MEM_FLAG_BYPASS_TRANSLATE)
                raise AssertionError("Expected Fxp2Error on bypassed unmapped address Data Abort")
            except Fxp2Error as exc:
                assert exc.status == 4, f"Expected ERR_FAULT(4) after Data Abort, got {exc}"
            cd1 = c.crash_dump()
            assert cd1.probe_fault_total >= 1, f"Expected probe_fault_total>=1, got {cd1.probe_fault_total}"
            assert cd1.last_fault_far == 0xDEADBEEF0000, f"Unexpected fault FAR={cd1.last_fault_far:#x}"
            assert ((cd1.last_fault_esr >> 26) & 0x3F) == 0x25, f"Unexpected fault ESR={cd1.last_fault_esr:#x}"
            assert not cd1.crash_valid, "Probe Data Abort must NOT trigger crash blackbox"
            # Camera must still be completely alive and responsive after Data Abort recovery
            assert struct.unpack("<I", c.mem_read(0x0A165F0000, 4, width=4))[0] == 0x5A353247
            print(
                f"[+] [Stage 2B] Real CPU Data Abort recovered cleanly! "
                f"(probe_faults={cd1.probe_fault_total}, ESR={cd1.last_fault_esr:#x}, FAR={cd1.last_fault_far:#x})"
            )

            # Read-only default -> MEM_WRITE must fail with ERR_READ_ONLY (3)
            scratch_va = 0x0A165EFD00  # unused tail of QSD2 page
            try:
                c.mem_write(scratch_va, struct.pack("<I", 0x12345678), width=4)
                raise AssertionError("Expected ERR_READ_ONLY before unlock")
            except Fxp2Error as exc:
                assert exc.status == 3, f"Expected ERR_READ_ONLY(3), got {exc}"

            # Unlock write -> safe RAM write works, Flash write STILL hard-rejected (7)
            unlocked, _gen, _ticks = c.unlock_write()
            assert unlocked == 1
            c.mem_write(scratch_va, struct.pack("<I", 0xA55A1234), width=4)
            rb = struct.unpack("<I", c.mem_read(scratch_va, 4, width=4))[0]
            assert rb == 0xA55A1234, f"Write readback mismatch: {rb:#x}"
            try:
                c.mem_write(0x45980000, struct.pack("<I", 0xDEADBEEF), width=4)
                raise AssertionError("Expected ERR_FLASH_FORBIDDEN on SNOR_USER")
            except Fxp2Error as exc:
                assert exc.status == 7, f"Expected ERR_FLASH_FORBIDDEN(7), got {exc}"
            print("[+] [LiveView] UNLOCK_WRITE + RAM write/readback + Flash hard-forbid OK")

            # Enumerate live RTOS tasks & inspect stack
            tasks = c.read_tasks()
            assert len(tasks) >= 20, f"Expected >=20 RTOS tasks, got {len(tasks)}"
            dbg_task = next((t for t in tasks if t.tid == ident.task_id), None)
            assert dbg_task is not None, f"Debug task tid={ident.task_id} not in TCB table"
            stk = c.read_task_stack(ident.task_id)
            assert stk.task.stack_size == 8192 and stk.high_water_bytes > 0
            print(f"[+] [LiveView] tasks={len(tasks)}, debug task tid={dbg_task.tid} stack_hwm={stk.high_water_bytes}/{stk.task.stack_size}B")

            # Disconnect/reopen session MUST auto-revoke write lock
            tr.reopen_session(session_id=2)
            h2 = c.hello()
            assert not h2.write_unlocked, "Write unlock was NOT revoked across session reopen!"
            try:
                c.mem_write(scratch_va, struct.pack("<I", 0xCAFEBABE), width=4)
                raise AssertionError("Write succeeded after session reopen!")
            except Fxp2Error as exc:
                assert exc.status == 3, f"Expected ERR_READ_ONLY(3), got {exc}"
            print("[+] [LiveView] Session close/reopen auto-revoked write lock OK")

            # --- Phase 3: Enter Menu (periodic_tick stopped!) and verify FXP2 stays online ---
            for attempt in range(4):
                q.key("menu", hold=0.45, delay=1.20)
                t0 = time.monotonic()
                while time.monotonic() - t0 < 5.0:
                    if q.menu_state() is not None:
                        break
                    time.sleep(0.2)
                if q.menu_state() is not None:
                    break
            ms = q.menu_state()
            assert ms is not None, "Camera did not enter Menu after pressing MENU"
            st_m1 = c.status()
            time.sleep(0.25)
            st_m2 = c.status()
            assert st_m1.disp_va_state == 2, f"Expected menu disp_va_state=2, got {st_m1.disp_va_state}"
            assert st_m2.task_ticks > st_m1.task_ticks, (
                f"RTOS debug task stalled in Menu: {st_m1.task_ticks} -> {st_m2.task_ticks}"
            )
            sr_m = c.sysregs()
            assert sr_m.vbar_el1 == sr.vbar_el1
            tr_m = c.translate(0x0A165F0000)
            assert not tr_m.fault
            rd_m = c.mem_read(0x0A165F0000, 4, width=4)
            assert struct.unpack("<I", rd_m)[0] == 0x5A353247
            tasks_m = c.read_tasks()
            assert len(tasks_m) >= 20
            print(
                f"[+] [Menu page={ms.page:#x}] Independent RTOS task alive "
                f"(ticks {st_m1.task_ticks} -> {st_m2.task_ticks}), SYSREGS/TRANSLATE/MEM_READ/tasks OK!"
            )

            # Stage 2B: Pull real stock runtime logs via FXP2_CMD_LOG_READ
            lchunk = c.log_read(0, max_bytes=3800)
            print(
                f"[+] [Stage 2B] stock log ring: entries={lchunk.entry_count}, "
                f"written={lchunk.total_written}B, dropped={lchunk.dropped_bytes}B, chunk={len(lchunk.raw)}B"
            )
            if lchunk.text:
                for line in lchunk.text.splitlines()[:5]:
                    print(f"    | {line}")
            assert lchunk.entry_count > 0 and lchunk.total_written > 0 and len(lchunk.raw) > 0, (
                "Expected real stock runtime log entries in ring buffer!"
            )

            # Also verify Slot 68 (fw_rtos_printf 0x40C05710 AAPCS64 va_list capture) live on AArch64!
            c.unlock_write()
            fmt_va = 0x0A165EFD20
            c.mem_write(fmt_va, b"stage2b_printf=%d hex=0x%x\x00\x00\x00\x00\x00\x00", width=4)
            # Snapshot cursor right before calling fw_rtos_printf so we don't have to wade through old mod logs
            pre_seq = c.log_read(0, max_bytes=16).total_written
            c.native_call(0x40C05710, [fmt_va, 2026, 0xBEEF])
            c.lock_write()
            collected = ""
            cur_seq = pre_seq
            for _ in range(8):
                ch = c.log_read(cur_seq, max_bytes=3800)
                collected += ch.text
                cur_seq = ch.next_seq
                if "stage2b_printf=2026 hex=0xbeef" in collected or cur_seq >= ch.total_written:
                    break
            assert "stage2b_printf=2026 hex=0xbeef" in collected, (
                f"Expected fw_rtos_printf formatted line in log ring, got: {collected[:400]!r}"
            )
            print("[+] [Stage 2B] Live fw_rtos_printf (0x40C05710) AAPCS64 va_list capture verified!")

            # --- Phase 4 (C2): Staging Mutex + EN & ZH Menu Screenshot V1 vs QMP screendump ---
            # 4a. Staging mutex: BEGIN holds Slot 0 (stage_owner=PTP_SNAP) and blocks FS_CRC32 with ERR_BUSY
            b_resp, _ = c.disp_snap(FXP2_SNAP_OP_BEGIN, unit=1)
            assert b_resp.active and c.disp_info().stage_owner_name == "PTP_SNAP"
            try:
                c.fs_crc32("A:\\Z52\\WL.PATCH")
                raise AssertionError("Expected FS_CRC32 to fail with ERR_BUSY while screenshot holds staging")
            except Fxp2Error as exc:
                assert exc.status == FXP2_ST_ERR_BUSY, f"Expected ERR_BUSY(10), got {exc}"
            c.disp_snap(FXP2_SNAP_OP_ABORT, capture_id=b_resp.capture_id)
            assert c.disp_info().stage_owner_name == "NONE"
            print("[+] [C2 Mutex] DISP_SNAP exclusive staging borrow blocks FS_CRC32 (ERR_BUSY) and releases on ABORT")

            # 4b. Switch UI language to English (lang=1), re-enter Menu, and verify exact pixel match vs QMP
            def _switch_lang_and_reopen_menu(lang_id: int, prev_frame):
                # State-driven exit from Menu -> LiveView before switching language
                for _ in range(4):
                    if q.menu_state() is None:
                        break
                    q.key("menu", hold=0.45, delay=1.0)
                    t0 = time.monotonic()
                    while time.monotonic() - t0 < 5.0:
                        if q.menu_state() is None:
                            break
                        time.sleep(0.2)
                assert q.menu_state() is None, "Failed to exit Menu before switching language"
                c.unlock_write()
                c.native_call(0x40338F2C, [lang_id])  # fw_language_set(lang_id)
                c.lock_write()
                # State-driven re-entry into Menu so UI redraws in the requested language
                for _ in range(4):
                    if q.menu_state() is not None:
                        break
                    q.key("menu", hold=0.45, delay=1.2)
                    t0 = time.monotonic()
                    while time.monotonic() - t0 < 5.0:
                        if q.menu_state() is not None:
                            break
                        time.sleep(0.2)
                assert q.menu_state() is not None, f"Camera did not re-enter Menu for lang={lang_id}"
                return q.wait_screen_stable(before=prev_frame, samples=2, interval=0.25)

            q_init = q.wait_screen_stable(samples=2, interval=0.25)
            q_en = _switch_lang_and_reopen_menu(1, q_init)
            en_png = RUN_DIR / "c2_menu_en.png"
            en_meta = RUN_DIR / "c2_menu_en.json"
            s_en = capture_screenshot(c, unit="lcd", retries=3, out_png=en_png, out_meta=en_meta)
            assert s_en.width == q_en.width and s_en.height == q_en.height
            assert s_en.meta["consistency"] == "verified_static_menu" and s_en.meta["baseline_eligible"]
            assert s_en.meta["target"] == "z52_c120" and s_en.meta["profile"] == "debug"
            assert s_en.meta["display_unit"] == "LCD" and s_en.meta["layer_format"] == "format6_yyuv422_a8"
            assert s_en.meta["language_id"] == 1, f"Expected English lang=1, got {s_en.meta['language_id']}"
            assert s_en.rgb == q_en.rgb, (
                f"EN screenshot RGB mismatch vs QMP screendump! "
                f"diff_bytes={sum(a != b for a, b in zip(s_en.rgb, q_en.rgb))}"
            )
            dw, dh, drgb = decode_png_rgb24(en_png.read_bytes())
            assert (dw, dh, drgb) == (q_en.width, q_en.height, q_en.rgb)
            print(
                f"[+] [C2 Screenshot EN] 100% EXACT pixel match vs QMP screendump! "
                f"({s_en.width}x{s_en.height}, page={s_en.meta['menu_page']}, "
                f"timing={s_en.meta['timing_ms']}, sha={s_en.meta['rgb_sha256'][:16]})"
            )

            # 4c. Switch UI language to Simplified Chinese (lang=8), re-enter same menu, and verify exact match
            q_zh = _switch_lang_and_reopen_menu(8, q_en)
            zh_png = RUN_DIR / "c2_menu_zh.png"
            zh_meta = RUN_DIR / "c2_menu_zh.json"
            s_zh = capture_screenshot(c, unit="lcd", retries=3, out_png=zh_png, out_meta=zh_meta)
            assert s_zh.width == q_zh.width and s_zh.height == q_zh.height
            assert s_zh.meta["consistency"] == "verified_static_menu" and s_zh.meta["baseline_eligible"]
            assert s_zh.meta["language_id"] == 8, f"Expected Chinese lang=8, got {s_zh.meta['language_id']}"
            assert s_zh.rgb == q_zh.rgb, (
                f"ZH screenshot RGB mismatch vs QMP screendump! "
                f"diff_bytes={sum(a != b for a, b in zip(s_zh.rgb, q_zh.rgb))}"
            )
            assert s_zh.rgb != s_en.rgb, "Expected ZH and EN menu pixels to differ!"
            print(
                f"[+] [C2 Screenshot ZH] 100% EXACT pixel match vs QMP screendump! "
                f"({s_zh.width}x{s_zh.height}, page={s_zh.meta['menu_page']}, "
                f"timing={s_zh.meta['timing_ms']}, sha={s_zh.meta['rgb_sha256'][:16]})"
            )

        # CLI smoke for `z52_ptp.py crash-dump`, `log`, `disp`, `rtos list`, and `screenshot`
        cd_cli = subprocess.check_output(
            [sys.executable, str(ROOT / "tools" / "z52_ptp.py"), "--usbip", str(usbip_sock), "crash-dump"],
            text=True,
        )
        assert "VBAR_EL1:" in cd_cli and "probe_faults=" in cd_cli, f"Unexpected crash-dump CLI output: {cd_cli}"
        log_cli = subprocess.check_output(
            [sys.executable, str(ROOT / "tools" / "z52_ptp.py"), "--usbip", str(usbip_sock), "log"],
            text=True,
        )
        assert len(log_cli.strip()) > 0, "Expected non-empty output from `z52_ptp.py log`"
        disp_cli = subprocess.check_output(
            [sys.executable, str(ROOT / "tools" / "z52_ptp.py"), "--usbip", str(usbip_sock), "disp"],
            text=True,
        )
        assert "Display State:" in disp_cli and "LCD" in disp_cli, f"Unexpected disp CLI output: {disp_cli}"
        rtos_cli = subprocess.check_output(
            [sys.executable, str(ROOT / "tools" / "z52_ptp.py"), "--usbip", str(usbip_sock), "rtos", "list"],
            text=True,
        )
        assert "Audited RTOS Diagnostic Whitelist" in rtos_cli, f"Unexpected rtos CLI output: {rtos_cli}"
        cli_png = RUN_DIR / "c2_menu_cli.png"
        cli_meta = RUN_DIR / "c2_menu_cli.json"
        shot_cli = subprocess.check_output(
            [
                sys.executable, str(ROOT / "tools" / "z52_ptp.py"), "--usbip", str(usbip_sock),
                "screenshot", str(cli_png), "--meta", str(cli_meta),
            ],
            text=True,
        )
        assert "verified_static_menu" in shot_cli and cli_png.is_file() and cli_meta.is_file()
        assert decode_png_rgb24(cli_png.read_bytes())[2] == q_zh.rgb
        print("[+] [Stage 2B + C2] CLI `crash-dump`, `log`, `disp`, `rtos list`, & `screenshot` ALL OK!")

    print("[+] STAGE 2 QEMU USB/IP E2E ALL PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
