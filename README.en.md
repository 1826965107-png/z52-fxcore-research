<div align="center">

# Nikon Z5 II C1.20 Custom Firmware Toolchain

[简体中文](README.md) · English

**An open-source FXCore toolkit for firmware research and AArch64 patch development on the Nikon Z5 II C1.20**

Build **a standalone static firmware image** or pair the **FXCore resident Loader (frozen ABI v3)** with **a dynamic patch on an SD card**.

[![Target](https://img.shields.io/badge/Target-Nikon%20Z5%20II%20C1.20-007ACC?style=flat-square)](#)
[![Arch](https://img.shields.io/badge/Arch-AArch64%20EXPEED%207-4B5563?style=flat-square)](#)
[![Runtime](https://img.shields.io/badge/Patch-Pure--RO%20(data%3D0%2C%20bss%3D0)-16A34A?style=flat-square)](#)
[![Project](https://img.shields.io/badge/Nature-Non--Profit%20%2F%20Research-EA580C?style=flat-square)](#nonprofit-status-and-disclaimer)

[Related projects](#related-projects) · [Features](#features) · [Quick start](#quick-start) · [Build modes](#build-modes) · [Camera menus](#camera-menus) · [Feature status](docs/FEATURE_STATUS.md) · [Documentation](docs/README.md) · [Development guidelines](AGENTS.md)

</div>

---

> [!WARNING]
> **For research and education only. Use at your own risk.**
> - The repository excludes Nikon firmware, keys, private dumps and copyrighted assets. You must obtain all original materials legally.
> - Keep the default `.DO_NOT_FLASH` suffix on firmware packages. QEMU can boot the EXPEED 7 MAIN image (`.bi`) directly. Package verification checks the file structure only. **It cannot guarantee that flashing is safe.**
> - In dynamic mode, the camera's Loader and `WL.PATCH` must have identical `loader_id` values. If the Loader ABI or slot table changes, you must reflash the matching `eg2270_loader.bi`.

---

## Related projects

This project draws inspiration from the following open-source projects in its architecture, firmware analysis, and feature research:

- **[WonderLantern/Fenestra](https://github.com/WonderLantern/Fenestra)** — Modular camera runtime architecture, separation between shared core and loadable modules, multi-model porting structure, and EXPEED 7 SD-card dynamic patch loading (`WL.PATCH` / `WL.SKIP`).
- **[z63patch](https://github.com/RdWing/z63patch)** — Nikon Z-series patch toolchain organization and low-level reverse-engineering ideas.
- **[NikonFirmwarePatch](https://github.com/XinmiaoZhao/NikonFirmwarePatch)** — Nikon firmware unpacking, repacking, and verification research.
- **[Z63-Ultra](https://github.com/J-X-C-Z/Z63-Ultra)** — Video and camera feature expansion ideas on contemporary EXPEED 7 bodies.
- **[FurryKON](https://github.com/ye602a/FurryKON)** — Nikon Z5 II / EXPEED 7 NPU (`PCNNP v2.01` / `Z8M1`) AI subject-detection model format, IPU quiesce gating, and safe hot-loading research.

---

## Features

The `full` preset includes all fifteen built-in modules below, including Safe card wipe. `desqueeze` remains opt-in. See [feature status](docs/FEATURE_STATUS.md) for verification results and hardware limits.

| Area | Feature | What it does |
| --- | --- | --- |
| Deployment | **FXCore resident Loader and SD patch** | Flash the resident Loader once and update features later by simply replacing `SD:/Z52/WL.PATCH`. Missing card/patch, failed checks, or `WL.SKIP` cleanly restore stock behavior. |
| Core | **Settings & menu framework (`gate`)** | Handles startup safety checks, sleep/wake recovery, persistent settings, bilingual custom menus, and firmware version page status. |
| Recording | **Multi-Log (`log`)** | Adds **S-Log3** and **Log3G10** recording profiles alongside N-Log (calibrated against a 40-patch color chart). |
| Monitoring | **16 video LUT slots (`log_lut`)** | Built-in `01: Rec.709` uses zero-CPU hardware rendering; slots `02–16` import `.cube` files directly on-camera from `SD:/IMPORT/VIDEO/` with overwrite/delete, banding-free dithering, and Log MoviePlay/cover preview grading. Active in Log tone only. |
| Video | **N-RAW OpenGate (`nraw_opengate`)** | Enables FX `6K`/`4K` `3:2` OpenGate and `16:9` N-RAW (`24p`/`25p`/`30p`) with 4 quality levels, corrected MP4 proxy SAR, and 3:2 full-screen LCD playback/cover preview. |
| Video | **H.265 3:2 OpenGate (`h265_opengate`)** | Enables FX `3840×2560` `3:2` OpenGate H.265 (8/10-bit `24p`/`25p`/`30p`) with clean 3:2 Live View framing and 3:2 full-screen LCD playback/cover preview. |
| Video | **Video quality (H.265) (`h265_bitrate`)** | Reuses frozen Slot 77 for 5-step H.265 bitrate scaling (5-segment native OpenVG stepper: `Min 20%`/`Low 30%`/`Basic 45%`/`Med 60%`/`Norm 100%`) across 8/10-bit 4K (16:9 & 3:2 OpenGate) and FHD, exempting H.264/8K/playback, with zero-SNOR dual-copy `Z52/CFG0/1.BIN` persistence. |
| AI AF | **AI Subject AF (`pcnnp_af`)** | Provides CEVA-XM6 Animal/Vehicle sensitivity tuning (`Low`/`Med`/`High`), a `Custom Models` master toggle (immediately switches between custom NPU slots and stock ROM while preserving saved slots, and governs boot auto-restore), and IPU-gated NPU model hot-loading from `SD:/IMPORT/PCNNP/` (`.pcn`/`.bin`, PCNNP v2.01 / Z8M1 v1 incl. Z8 Bird 744 across all 10 slots; compatible models can be obtained from [YCX81/expeed7-models](https://github.com/YCX81/expeed7-models) or [FurryKON](https://github.com/ye602a/FurryKON)). Uses zero SNOR bits (all settings and 10-slot CID+CRC metadata persist in dual-copy `Z52/LIB/PCNNP{0,1}.BIN`), with a dedicated 10-slot status/restore subpage, overwrite confirmation dialog, validation error detail popup, and per-slot card-removal ROM rollback. |
| Photo color | **16 photo 3D LUT slots (`photo_lut`)** | Unified `Photo LUT` panel for slot selection (`OFF` + `01–16`), live 4-step strength adjustment (`25%`/`50%`/`75%`/`100%`; `OK` to save, `BACK`/`MENU` to cancel), and on-camera `.cube` import/delete from `SD:/IMPORT/PHOTO/`. Uses hardware color grading for both Live View and stills, isolates Picture Controls, and displays `[PC] LUT`. |
| Photo effects | **Mist and film grain (`photo_fx`)** | White/Black Mist (`1/4`, `1/2`, `1`) and Film Grain (Fuji 400 / HP5, `Low`/`Med`/`High`) with live preview, single-shot JPEG output, and `(MIST)`/`(GRN)`/`(M+G)` badges. Automatically pauses in `C15`/`C30` high-speed bursts. |
| Live Photo | **Continuous Live Photo (`live_photo`)** | Hardware rolling buffer capturing ~3 s of video around the shutter plus 48 kHz stereo audio (Apple `.MOV`, Android Motion Photo, or both; automatically mutes electronic shutter sound during audio capture). Stored in a hidden folder, shows an `◎ LIVE` badge in playback, and plays 3:2 full-screen with sound via `REC`. |
| Bursts | **RAW pre-release capture (`raw_precapture`)** | Unlocks HE `RAW+NORMAL` / `RAW` pre-release capture in `C15`/`C30` without recompression, using native image quality and `d3` timing settings. |
| Exposure | **Live View false color (`false_color`)** | Real-time 60 fps `ARRI IRE` and `SmallHD IRE` exposure overlay (automatically pauses the video monitoring LUT while active). |
| Audio | **16 custom shutter sound slots (`shutter_sound`)** | Built-in `Leica M`, `Mech DSLR`, and `Film Click` physically modeled presets (`01–03`) plus slots `04–16` imported directly on-camera from `SD:/IMPORT/SOUND/*.wav` up to **1.0 s** (with anti-clipping DSP v2, rear-curtain fix, 3-level SD volume, and mechanical shutter sound toggle). Automatically disabled in silent mode and during Live Photo audio capture. |
| Storage | **Safe card wipe (`safe_wipe`)** | Adds a dedicated six-row panel directly below Setup → `Format memory card`: scan both cards, freeze a read-only preview, confirm, then delete only whitelisted photos/videos under `DCIM`. Preserves `Z52/` (patch, configs, LUTs, shutter sounds and models) and `IMPORT/`. v9 is field-verified on the Z5 II C1.20 for B-card cleanup and LUT-slot deletion; see [safe-wipe research and validation](docs/plans/safe-wipe.md). |
| Interface | **Chinese UI and Live View HUD (`ui_zh` / HUD)** | Static builds support Simplified Chinese and English font fixes; Live View HUD displays `6K`/`4K` OpenGate icons, `S·LOG3`/`LOG3G10` labels, `(FC)`/`(LUT)` badges, and `[PC] LUT`. |
| Debugging | **USB/PTP debug & observer (`--profile debug`)** | Debug-profile only (zero bytes in `release`): gated by `Z52/WL.DBG`, providing the `z52_ptp.py` interactive shell, menu screenshots, live patch push, GDB stub, and crash/log diagnostics. See [debug tooling](docs/DEBUG_TOOLING.md). |

> [!NOTE]
> **Known limits.** MP4 proxy correction changes only the SAR in the H.264 SPS. Encoded resolution stays at `1920×1080`. RAW pre-release capture requires HE compression. Long C30 RAW+JPEG bursts can outpace SD writes. Photo mist/film grain pause Live View preview and badges in HSFC+ C15/C30 (JPEG is bypassed as well) and resume in other release modes. FX 6K60 and 4K60 are unsupported. See [feature status](docs/FEATURE_STATUS.md) for hardware limits and planned work.
>
> **Research-branch additions.** `full` now contains 15 modules (adding `safe_wipe`). Anamorphic `desqueeze` remains opt-in through `--features desqueeze` and is not included in `full` by default. The field-tested full-feature candidate is `full + desqueeze + safe_wipe`.

---

## Quick start

Run commands from the repository root. Install Python 3, `cryptography`, `clang` with `aarch64-none-elf` support, `llvm-objdump-21` and `llvm-readelf-21`. Keep the original materials locally as read-only inputs in `local/origin_bin/Z5_2_0120.bin`, `local/unpacked_z52/` and `local/keys_backup/` (`local/` is gitignored; never commit or share keys, original images or private dumps). For host tests or QEMU development without `local/keys_backup/`, `local/unpacked_z52/eg2270_0120i0.bi` alone suffices with `--eg-only` to emit `eg2270_*.bi` and `loader_manifest.json` (skipping encrypted `.bin` repack) and continue with `--build-patch`.

```bash
python3 patch.py --list
python3 patch.py --preset full --dry-run
PYTHONDONTWRITEBYTECODE=1 python3 tools/selftest.py
```

| Preset | Modules | Purpose |
| --- | --- | --- |
| `base` | `gate` | Startup controls, persistence, version page and Live View frame handling |
| `log` | `base` + `log` | Multi-Log recording with N-Log, S-Log3 and Log3G10 |
| `default` | `log` + `ui_zh` | Adds Simplified Chinese and font fixes in static builds only |
| `full` | All 15 built-in modules | `gate`, `log`, `false_color`, `log_lut`, `ui_zh`, `shutter_sound`, `photo_lut`, `photo_fx`, `nraw_opengate`, `h265_opengate`, `h265_bitrate`, `raw_precapture`, `live_photo`, `pcnnp_af`, `safe_wipe`; optionally add `desqueeze` |

To check one module, run `python3 patch.py --features log_lut --dry-run`. The resolver adds `gate` and `log` and checks RAM allocations and image edit ranges.

---

## Build modes

| Scenario | Build | Archive together |
| --- | --- | --- |
| Debug in QEMU or modify stock read-only tables with `ui_zh` | Static (`--preset full`) | `eg2270_full.bi`, encrypted package with `.DO_NOT_FLASH` and `manifest.json` |
| Deploy FXCore Loader for the first time or change its slot table, ABI or profile | Run `--build-loader`, then `--build-patch` (defaults to `--profile release`) | `eg2270_loader.bi`, `loader_manifest.json`, `Z52/WL.PATCH` and `patch_manifest.json` |
| Update dynamic features with a matching resident Loader (ABI v3) already installed | Run `--build-patch` with the installed version's `--loader-manifest` | Original `loader_manifest.json`, new `Z52/WL.PATCH`, `patch_manifest.json` and `gen/` |

> [!TIP]
> The `full` preset depends on the build mode. In dynamic mode, `gate` lives in the Loader. Installing `ui_zh` requires changes to read-only font and pointer tables, beyond what an SD patch can do. See the [build process](docs/ARCHITECTURE.md#从构建命令到相机启动).

**1. Static firmware** — All selected features are built into the firmware without requiring `SD:/Z52/WL.PATCH` (works across SD card swaps/formats; QEMU can also boot the MAIN image at `build/full/eg2270_full.bi`).

```bash
python3 patch.py --preset full --out-dir build/full --emit-fxpatch
```

**2. FXCore resident Loader (ABI v3) and dynamic patch** — Defaults to `--profile release` and `--target z52_c120`; the builder validates the ABI v3 Loader manifest before atomically publishing `WL.PATCH` (`--profile debug` isolates outputs to `build/loader_debug` / `build/sd_card_debug` with a distinct `loader_id`).

```bash
python3 patch.py --build-loader --out-dir build/loader --emit-fxpatch
# Keyless QEMU build of eg2270_loader.bi + loader_manifest.json (skips encrypted .bin; mutually exclusive with --emit-fxpatch):
# python3 patch.py --build-loader --out-dir build/loader --eg-only
python3 patch.py --build-patch --preset full \
  --loader-manifest build/loader/loader_manifest.json --out-dir build/sd_card
```

**3. Keyless end-user reconstruction (`.fxpatch` / `z52.ciphertext-patch/v1`)** — `--emit-fxpatch` emits a deterministic ciphertext differential archive only after `verify_package_pair` passes (zero keys, zero salts, zero unmodified stock plaintext). End users need only the official stock `Z5_2_0120.bin` and the `.fxpatch` file to reconstruct a byte-verified firmware package locally:

- **GUI (cross-platform offline single-file HTML)**: Open [tools/z52_patcher.html](tools/z52_patcher.html) directly in any modern browser on Windows, macOS, or Linux (zero external requests or uploads, system light/dark theme, Chinese/English toggle, built-in pure-JS SHA-256 fallback for `file://`, `.DO_NOT_FLASH` safety suffix by default, optional `WL.PATCH` ABI v3 / `loader_id` pairing check, and feature highlights).
- **CLI (stdlib-only Python, with `fsync` + full-file readback verification)**:

```bash
python3 tools/z52_patcher.py inspect Z5_2_0120_loader.fxpatch
python3 tools/z52_patcher.py apply Z5_2_0120.bin Z5_2_0120_loader.fxpatch
```

- **Pairing and fallback.** The Loader rejects a mismatched `loader_id` or invalid CRC. A missing card or file, failed validation or the presence of `Z52/WL.SKIP` restores stock behavior. The Loader also recognizes FAT32 short names `WL~1.PAT` / `WL.PAT` and `WL~1.SKI` / `WL.SKI`.
- **Keep previous manifests.** Never overwrite the `loader_manifest.json` for the installed Loader. The builder can only verify the supplied manifest. It cannot read the camera directly.

### SD card layout

```text
IMPORT/                     User source files (read-only on camera; never modified or deleted)
├── PHOTO/*.cube            Source 3D LUTs for photo import (17³ / 33³ / 65³ .cube)
├── VIDEO/*.cube            Source 3D LUTs for video monitoring import (17³ / 33³ / 65³ .cube)
├── SOUND/*.wav             Source shutter sounds (8/16/24-bit mono/stereo .wav)
└── PCNNP/*.pcn|*.bin       AI Subject AF NPU models (PCNNP v2.01 or Z8M1 v1 incl. Z8 Bird 744; read-only on camera)

Z52/
├── WL.PATCH                Dynamic Pure-RO patch matching the installed resident Loader (ABI v3) loader_id
├── WL.SKIP                 Optional. Bypass the patch while keeping the Loader installed
├── WL.DBG                  Optional (`--profile debug` only). Enables the FXP2 USB/PTP debug channel
├── CFG0.BIN / CFG1.BIN     Dual-copy on-card settings (shutter volume/mechanical switch, H.265 bitrate, LUT recovery records)
└── LIB/                    Converted library files managed by the camera's Import/Delete menus
    ├── PHOTO/S01..S16.ZPL  Photo 3D LUTs (3,264 B; 4-strength MIPU 2A hardware grades)
    ├── VIDEO/S02..S16.ZVL  Video monitoring LUTs (20,036 B; .ZVL v3 17³ tetrahedral 3D LUT)
    ├── SOUND/S04..S16.ZSM  Shutter sounds (<=192,064 B, up to 1.0 s 48 kHz 16-bit stereo PCM; compatible with legacy 500 ms / 7,776 B)
    └── PCNNP{0,1}.BIN      AI Subject AF dual-copy config (2,048 B: sensitivity, Custom Models toggle, 10-slot CID/CRC index)
```

> [!TIP]
> **Where to get AI AF models:** This repository does not bundle third-party or stock NPU model weights. Download compatible EXPEED 7 `.bin` / `.pcn` / Z8M1 models from **[YCX81/expeed7-models](https://github.com/YCX81/expeed7-models)** (multi-subject model collection) or **[FurryKON](https://github.com/ye602a/FurryKON)**, copy them into `SD:/IMPORT/PCNNP/` (subdirectories supported), and load them on-camera via **Photo shooting → `AI Subject AF` → `Load SD Model`**.

### Safe card wipe (`safe_wipe`, research branch)

Safe card wipe is a **media cleanup tool for patched cards**. It is neither stock formatting nor data recovery. Open **Setup → the row directly below `Format memory card` → `Safe card wipe`**:

- The panel contains `Card A media`, `Card B media`, `Scan both cards`, `Delete A preview`, `Delete B preview`, and `Keep Z52 and IMPORT`.
- Scanning performs a read-only walk of `A:\DCIM\` / `B:\DCIM\` and freezes the removable list. It matches only whitelisted photo/video extensions: NEF, NRW, JPG/JPEG, HIF/HEIF, TIF/TIFF, DNG, MOV, MP4, NEV, MTS/M2TS and AVI, case-insensitively. Directories, dot-prefixed files, read-only/hidden/system items, non-media files and other trees are never deleted.
- Before deleting, an independent rescan compares every path, size and attribute. Execution follows only the frozen list and ends with a final verification pass. New or changed files are not swept in, and partial failures are never reported as full success.
- Wait for `Cleared N; reboot`, make sure the card LED is idle, then **fully power-cycle** the camera so stock DCF indexes are rebuilt. An interruption reports a specific reason such as card changed, cancelled, camera busy, partial, rescan, read failure, list full or operation failed. Deleted files cannot be rolled back.
- Protected assets are `Z52\WL.PATCH`, `CFG*.BIN`, LUTs/shutter sounds/models under `LIB\`, and source files under `IMPORT\`. Stock formatting remains available, but it still erases the patch and all card assets.
- **Identity policy:** the delete loop does not depend on hardware CID or transient menu/playback flags. Slot A assets retain hardware-CID + mount-generation checks. Because the real B-slot cached CID is unstable, native B-slot asset operations use Loader mount generation plus complete file CRC/size and recovery-record consistency. Hot removal still aborts; across a cold boot, B-slot identity cannot distinguish two physically different cards carrying identical content.
- v9 has been field-confirmed on a Nikon Z5 II C1.20 for multi-file B-card wipe and photo/video LUT slot delete/recovery. See the [safe-wipe research document](docs/plans/safe-wipe.md) for implementation boundaries, historical failure samples and controlled retest steps.

### Disable or roll back a patch

1. If you used 6K or OpenGate N-RAW, switch back to standard FX 4K 16:9 before shutdown. See [video startup behavior](docs/reference/SENSOR_VIDEO.md#视频开机窗口刷新和-mp4-代理).
2. Wait for the card access light to go out, then turn off the camera normally. Never remove the card or disconnect power during a write.
3. Place `Z52/WL.SKIP` (short name `WL~1.SKI`) on the card and power on. The firmware version page shows `Loader v3 (WL.SKIP)` when all dynamic features are disabled and stock behavior is active. To disable just one module, use a `WL.PATCH` that omits it and matches the installed `loader_id`.
4. Restoring an earlier resident Loader or stock firmware requires reflashing the corresponding package. Replacing `WL.PATCH` alone cannot restore it.

---

## Camera menus

| Menu path | Options and behavior |
| --- | --- |
| Photo shooting → `Photo LUT` | Unified 3-in-1 panel (parent summary e.g. `S01 75%`): `Current LUT` selects `OFF` or imported slots `01–16`; `Strength` adjusts `25%`/`50%`/`75%`/`100%` in place (Main/Sub dial steps immediately, `OK` saves, `MENU`/`BACK` cancels); `Manage LUT` browses `SD:/IMPORT/PHOTO/` subdirectories to import `.cube` files or confirm-delete slots (source untouched). |
| Photo shooting → `Mist filter` | `Type` (`OFF`/`White`/`Black`) and `Strength` (`1/4`/`1/2`/`1`); shared between preview and JPEG, paused in C15/C30. |
| Photo shooting → `Film grain` | `Style` (`OFF`/`Fuji 400`/`HP5`) and `Strength` (`Low`/`Med`/`High`); dynamic live grain, paused in C15/C30. |
| Photo shooting → `Live Photo` | `Format` (`OFF`/`Apple`/`Android`/`Both`) and `Audio Rec` toggle (pauses electronic shutter sound while active). Playback shows `◎ LIVE` and plays with sound via `REC`. |
| Photo shooting → Image quality, release mode `C15`/`C30` and `d3` | Uses existing menus. Select `RAW+NORMAL`, `RAW`, or `NORMAL` in C15/C30 and set pre-release duration via `d3`. |
| Photo shooting → `AI Subject AF` | 5-row panel (zero SNOR bits; parent summary appends `/NS` when custom models are active, e.g. `HI/5S`): `Sensitivity` (`Low`/`Med`/`High` 3-step bar), `Custom Models` (master switch: `OFF` immediately restores stock ROM while keeping saved slots; `ON` immediately restores saved slots via CID+CRC and enables boot auto-load), `Load SD Model` (browse `SD:/IMPORT/PCNNP/` for `.pcn`/`.bin` with overwrite confirmation & validation error detail popup), `Model Slots` (inspect all 10 slots & confirm single-slot ROM restore), and `Restore All ROM` (shown when live or saved slots exist; clears saved slots; per-slot hot-eject auto-restores ROM). |
| Video recording → `H.265 3:2 OpenGate` | `OFF (16:9 UHD)` / `ON (3840x2560 3:2)` |
| Video recording → `Video quality (H.265)` | 5-segment bitrate stepper: `Min 20%`, `Low 30%`, `Basic 45%`, `Med 60%`, `Norm 100%` (zero-SNOR dual-copy `Z52/CFG0/1.BIN`; applies to 8/10-bit 4K/FHD & 3:2 OpenGate, exempts H.264/8K/playback). |
| Video recording → `Log settings` | `N-Log`, `S-Log3`, `Log3G10` |
| Video recording → `Video Log LUT` | `Current LUT` selects `OFF`, built-in `01: Rec.709`, or imported slots `02–16` (Log tone only, paused by False color); `Manage LUT` imports `.cube` files from `SD:/IMPORT/VIDEO/` or deletes slots. |
| Video recording → `False color` | `OFF`, `ARRI IRE`, `SmallHD IRE` |
| Video file type → `N-RAW` → Frame size/frame rate | FX `6K`/`4K`, `3:2` or `16:9`, at `30p`/`25p`/`24p` |
| Video recording → `Video quality (N-RAW)` | `Normal`, `Basic`, `Low`, `Fine`. See [estimated write rates](docs/reference/SENSOR_VIDEO.md#n-raw-四档写入量估算). |
| Setup → Camera sounds → `Shutter sound` | 4-row panel: `Current Sound` selects `OFF`, built-in `01–03` (`Leica M`/`Mech DSLR`/`Film Click`), or imported slots `04–16`; `Volume` (`Low`/`Med`/`High`, SD-persisted); `Mech. Shutter Sound` (`OFF`/`ON`, default OFF, SD-persisted; always disabled in silent mode); `Manage Sound` imports `.wav` files (up to 1.0 s) from `SD:/IMPORT/SOUND/` or deletes slots. |
| Setup → `Safe card wipe` (directly below Format memory card) | `Card A media` / `Card B media` / `Scan both cards` / `Delete A preview` / `Delete B preview` / `Keep Z52 and IMPORT`; removes only whitelisted `DCIM` media, preserves the patch and all assets, and requires a reboot after completion. |
| Setup → Firmware version | Fourth line from the bottom shows `WL` (dynamic patch status) or `CF` (static build). |

---

## Import LUTs and shutter sounds

Photo LUTs, video monitoring LUTs and custom shutter sounds are **imported directly on-camera from the SD card** without host-side pre-conversion:

1. Copy standard `.cube` (`17³`/`33³`/`65³`) or `.wav` (8/16/24-bit, mono/stereo) files to `IMPORT/PHOTO/`, `IMPORT/VIDEO/` or `IMPORT/SOUND/` on the SD card.
2. Open `Photo LUT → Manage LUT`, `Video Log LUT → Manage LUT` or `Shutter sound → Manage Sound` in the camera menu. Scroll with Up and Down. Right or OK opens the highlighted item (including subdirectories and pagination). Left restores the previous list and cursor.
3. Choose `+ New` for the first free slot or select an existing slot and confirm replacement with OK. Left cancels confirmation. The camera saves the converted file under `Z52/LIB/`.
4. Photo LUTs automatically inject the native Neutral (`0x03C2`) Stage-0 recipe and isolate active Picture Controls and Cloud Recipes. Deleting a slot uses a 2-tap confirmation and removes only the library file under `Z52/LIB/`, **leaving `IMPORT/` source files untouched**.

Use [nx-jpeg](tools/nx-jpeg/README.md) for batch full-resolution 16-bit TIFF export from legacy NEF files. `tools/prepare_wav.py --gen-builtin` is only needed when regenerating the three built-in shutter sound C tables.

---

## Repository layout

On the host, Python reads the original image, resolves dependencies, generates C code and trampolines, then packages and verifies the output. On the camera, read-only AArch64 code (`data=0 B, bss=0 B`) handles startup, menus, hardware drivers and callbacks at stock call sites.

<details>
<summary>Show the directory tree</summary>

```text
Z52_CUSTOM_FIRMWARE/
├── patch.py                        Build static images, FXCore resident Loader and dynamic WL.PATCH (--target / --profile release|debug)
├── firmware/z52_c120/              Layer 1. Z5 II C1.20 target single source of truth
│   ├── layout.toml / layout.py     RAM/ROM/cave budgets & auto-generated C header source
│   ├── profile.py                  Single-source TargetProfile identity, capabilities and budgets
│   ├── package.json                Original package fingerprint, five members and segment offsets
│   ├── symbols.py / fw_api.h       Stock functions, data and hooks shared by Python and C
│   ├── loader_slots.py             Sparse ABI v3 logical slot table (128 single-entry slots)
│   ├── menu_catalog.py / png_catalog.py / settings_catalog.py   Stock menus, slot-43 PNG groups and SNOR 4-word catalog
│   └── z52_*_addrs.h               MMU, DISP, MIPU, OG, HUD, PTP and stills hardware constants
├── z52patch/                       Layer 2. Target-independent host builder
│   ├── target.py / plan.py         TargetProfile (load_target), non-flashable mock targets and read-only BuildPlan
│   ├── image.py / builder.py       VA/offset conversion, original value checks, emit_target_headers, RamAllocator and TextSlotAllocator
│   ├── hooks.py / slots.py / manifest.py / wl_patch.py   Static trampolines, ABI v3 slots/manifests, WL52 linking and atomic publish
│   ├── ui_schema.py / menu_gen.py  Declarative bilingual widgets/pages, menus and event tables
│   ├── settings_gen.py / png_gen.py / lv_gen.py   Typed settings, shared PNG overrides and Live View pipeline arbitration
│   ├── linker.py                   Shared AArch64 relocation and Pure-RO (data=0, bss=0) linker
│   └── crypto.py / package.py / verify.py / cipher_patch.py   Unpacking, repacking, verification and keyless .fxpatch
├── runtime/                        Layer 2. Read-only camera services without libc or libm (5 role subdirs)
│   ├── core/                       z52_gate, z52_loader, z52_fwver, z52_ram.h, z52_mem.h
│   ├── services/                   z52_persist, z52_fs, z52_file_browse, z52_asset_svc, z52_settings, z52_card_cfg, z52_lut_io, z52_staging_pool.h, z52_str, z52_arena.h
│   ├── drivers/                    z52_lv_pipe/lut3d, z52_disp_va, z52_isp_mipu/still, z52_still, z52_hud, z52_osd, z52_png_service, z52_vg, z52_gui_object
│   ├── ui/                         z52_menu_kit, z52_ui_kit, z52_ui_memory, z52_ui_draw, z52_view_stack, widgets/*, z52_i18n.h
│   └── codecs/                     z52_cube_fit (photo/video), z52_wav_io (on-demand, zero dependency on ui/)
├── features/                       Layer 3. Feature & debug modules (zero raw addresses, cross-feature includes or driver bypasses)
│   ├── __init__.py                 ALL_FEATURES, PRESETS, conflict and dependency resolution
│   ├── core/                       gate, ui_zh
│   ├── video/                      log, log_lut, nraw_opengate (core / nraw_menu / nraw_hooks), h265_opengate, h265_bitrate
│   ├── photo/                      photo_lut, photo_fx (core / photo_fx_kernel), raw_precapture, live_photo, pcnnp_af
│   ├── display/                    false_color, desqueeze
│   ├── audio/                      shutter_sound
│   ├── storage/                    safe_wipe (Setup entry, frozen list, background delete, explicit panel-exit cancel)
│   └── debug/                      ptp_debug (core/mem/usb), observer (trace/sample/hotprobe; debug profile only)
├── tests/                          Host unit tests (tests/helpers.py), Unicorn code slices and C fault injection tests
├── tools/                          selftest, check_docs, z52_patcher (CLI + offline HTML), z52_ptp + tools/ptp/*, qemu_harness + z52_ctl
├── qemu/                           Emulator patches, synthetic SNOR, NAND setup and launch scripts
├── docs/                           Documentation index in docs/README.md
└── build/                          Local images, patches, manifests and intermediate files
```

</details>

Before changing a feature, read the [development guidelines](AGENTS.md) and [architecture](docs/ARCHITECTURE.md). For a short example, follow the [false color declaration](features/display/false_color/feature.py) through its [callback](features/display/false_color/false_color.c) to the [Live View driver](runtime/drivers/z52_lv_pipe.c). For troubleshooting, start with [common symptoms](docs/PITFALLS.md#按现象排查).

---

## Nonprofit status and disclaimer

This personal, nonprofit open-source research project shares techniques for camera firmware reverse engineering and systems development.

- **Nonprofit.** All code and documentation are freely available. The project sells no firmware, flashing packages or paid unlock services.
- **No warranty or liability.** The project is provided **AS IS**. The author accepts no liability for direct or indirect losses arising from using, modifying, building or flashing these materials, including camera damage, bricking, data loss, failed shoots and loss of warranty. You assume all risks and consequences.
- **Trademarks.** This project is independent of Nikon Corporation. Nikon, EXPEED, N-Log, N-RAW and other trademarks belong to their respective owners.

---

## Voluntary donations

If this project has helped you, you can support ongoing development and maintenance by buying me a coffee. **Donations primarily cover everyday development expenses such as AI subscriptions.**

> Donations are entirely optional. They create no service commitment, commercial transaction or after-sales warranty. All open-source materials remain freely available to everyone.

<div align="center">
  <img src="docs/assets/donate_alipay.jpg" alt="Alipay donation QR code" width="260" />
  <br />
  <sub>Scan with Alipay to donate. Thank you for supporting open-source research.</sub>
</div>
