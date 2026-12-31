"""Build an isolated scanout variant from a prebuilt Wayne-u/z52-qemu 47cfbed.

Use the DISP position register for the direct plane only. No model of the
optics, aspect or menu selection is built into the emulator.
"""
import argparse
import json
import os
from pathlib import Path
import shlex
import subprocess


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="build/disp-origin")
    ap.add_argument("--test-replan-1543", action="store_true",
                    help="isolated research only: admit a new video program "
                         "for H.265 OpenGate; does not model encoder output")
    args = ap.parse_args()
    src = Path(os.environ["Z52_QEMU_DIR"]).resolve()
    if not subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=src,
                                   text=True).startswith("47cfbed"):
        raise ValueError("Expected z52-qemu 47cfbed")
    out = Path(args.out).resolve()
    hw = out / "hw/arm"
    hw.mkdir(parents=True, exist_ok=True)
    (out / "build").mkdir(exist_ok=True)
    name = "nikon-z63-scanout.h"
    text = (src / "hw/arm" / name).read_text()
    # +0x800 low/high halfwords are the horizontal and vertical origin.
    substitutions = [
        ("placed at the top left", "placed at the +0x800 origin"),
        ("    yrow = g_malloc(ys);", """    uint32_t pos = z63_disp_reg(s, 0x800);
    unsigned left = pos & 0xffff, top = pos >> 16;
    if (left >= w || top >= h || vw > w - left || vh > h - top) {
        return false;
    }
    yrow = g_malloc(ys);"""),
        ("dst[y * w + x] = (uint32_t)r << 16",
         "dst[(y + top) * w + x + left] = (uint32_t)r << 16"),
    ]
    for before, after in substitutions:
        if text.count(before) != 1:
            raise ValueError(f"Check scanout source: {before}")
        text = text.replace(before, after)
    (hw / name).write_text(text)
    cwd = src / "build"
    db = json.loads(subprocess.check_output(["ninja", "-t", "compdb", "-x"], cwd=cwd))
    commands = {row["output"]: shlex.split(row["command"]) for row in db}
    obj = "libsystem_arm.a.p/hw_arm_nikon-z63.c.o"
    exe = "qemu-system-aarch64"
    path = str(out / "build" / "origin.o")
    replacements = {
        obj: path, obj + ".d": path + ".d",
        exe: str(out / "build" / exe),
    }
    if args.test_replan_1543:
        zname = "nikon-z63-z9lab.c"
        ztext = (src / "hw/arm" / zname).read_text()
        patches = [
            ("    bool video = current_video || retained_video;",
             "    bool video = current_video || retained_video;\n"
             "    /* Isolated test hook: admit an H.265 OpenGate reconfiguration\n"
             "     * as a new video program. Display geometry can be tested;\n"
             "     * encoder/RAW transport is deliberately not validated. */\n"
             "    const char *z52_relax = g_getenv(\"Z52_TEST_ALLOW_VIDEO_REPLAN\");\n"
             "    bool test_replan = z52_relax && strcmp(z52_relax, \"1\") == 0 &&\n"
             "                       j == 1 && mode == 1 && value == 0x101 &&\n"
             "                       !s->engine1543_active[j];"),
            ("        (mode == 1 && ((!engine1543_ready(s, j) && !retained_video) || s->engine1543_active[j])) ||\n",
             "        (mode == 1 && !test_replan && ((!engine1543_ready(s, j) && !retained_video) || s->engine1543_active[j])) ||\n"
             "        (mode == 1 && test_replan && s->engine1543_active[j]) ||\n"),
            ("    if (s->capture_nv16_model && j == 1 && mode == 1 && !video && !capture_nv16_prepare(s)) {",
             "    if (!test_replan && s->capture_nv16_model && j == 1 && mode == 1 && !video && !capture_nv16_prepare(s)) {"),
            ("        if (current_video) { s->engine1543_video_program_known=true; }",
             "        if (current_video || test_replan) { s->engine1543_video_program_known=true; }"),
            ("        else if (mode == 1 && !video) { capture_nv16_try(s); }",
             "        else if (mode == 1 && !video && !test_replan) { capture_nv16_try(s); }"),
        ]
        for before, after in patches:
            if ztext.count(before) != 1:
                raise ValueError(f"Check z9lab source: {before!r}")
            ztext = ztext.replace(before, after)
        zpath = out / "hw/arm" / zname
        zpath.write_text(ztext)
        zobj = "libqemu-aarch64-softmmu.a.p/hw_arm_nikon-z63-z9lab.c.o"
        zout = str(out / "build" / "origin-z9lab.o")
        replacements[zobj] = zout
        replacements[zobj + ".d"] = zout + ".d"
        zcmd = commands[zobj]
        assert zcmd[0] == "cc" and zcmd.count("-o") == 1
        src_arg = "../hw/arm/" + zname
        assert src_arg in zcmd, src_arg
        zcmd[zcmd.index(src_arg)] = str(zpath)
        zcmd[1:1] = ["-I", str(src / "hw/arm")]
        zcmd = [replacements.get(v, v) for v in zcmd]
        assert zcmd[zcmd.index("-o") + 1] == zout
        subprocess.run(zcmd, cwd=cwd, check=True)
    for target in (obj, exe):
        cmd = commands[target]
        assert cmd[0] == "cc" and obj in cmd and cmd.count("-o") == 1
        if target == obj:
            cmd[1:1] = ["-iquote", str(out)]
        cmd = [replacements.get(v, v) for v in cmd]
        assert cmd[cmd.index("-o")+1].startswith(str(out) + "/")
        subprocess.run(cmd, cwd=cwd, check=True)
    assert str(hw / name) in Path(path + ".d").read_text()


if __name__ == "__main__":
    main()
