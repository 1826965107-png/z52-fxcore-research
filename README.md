<div align="center">

# Nikon Z5 II C1.20 自制固件工具链

简体中文 · [English](README.en.md)

**面向 Nikon Z5 II C1.20 的 FXCore 开源研究与 AArch64 补丁构建工具链**

支持 **一体化静态固件** 与 **FXCore 常驻加载器（冻结 ABI v3）+ SD 卡动态补丁** 双模式

[![Target](https://img.shields.io/badge/Target-Nikon%20Z5%20II%20C1.20-007ACC?style=flat-square)](#)
[![Arch](https://img.shields.io/badge/Arch-AArch64%20EXPEED%207-4B5563?style=flat-square)](#)
[![Runtime](https://img.shields.io/badge/Patch-Pure--RO%20(data%3D0%2C%20bss%3D0)-16A34A?style=flat-square)](#)
[![Project](https://img.shields.io/badge/Nature-Non--Profit%20%2F%20Research-EA580C?style=flat-square)](#公益性质与免责声明)

[参考项目](#参考项目) · [主要功能](#主要功能features) · [快速开始](#快速开始) · [构建模式](#构建模式) · [机身菜单](#机身菜单速查) · [功能清单](docs/FEATURE_STATUS.md) · [文档索引](docs/README.md) · [开发规范](AGENTS.md)

</div>

---

> [!WARNING]
> **仅供技术研究与学习交流，风险自负。**
> - 本仓库**不包含**任何尼康原厂固件、密钥、私人转储或版权资产，所有原厂材料须由用户自行合法准备。
> - 默认固件包保留 `.DO_NOT_FLASH` 后缀。`.bi` 为 EXPEED 7 MAIN 镜像，可直接用于 QEMU。打包校验通过仅说明文件结构与预期一致，**不保证刷机安全**。
> - 动态模式要求机身 Loader 与 `WL.PATCH` 的 `loader_id` 严格一致；Loader 的 ABI 或槽表变化后需要重刷匹配的 `eg2270_loader.bi`。

---

## 参考项目

本项目在架构设计、固件分析与功能探索中参考了以下开源项目，特此致谢：

- **[WonderLantern/Fenestra](https://github.com/WonderLantern/Fenestra)**：参考其模块化相机运行时架构、共享核心与扩展模块分层、跨机型移植文档思路，以及 EXPEED 7 固件研究与 SD 卡动态补丁加载（`WL.PATCH` / `WL.SKIP`）机制。
- **[z63patch](https://github.com/RdWing/z63patch)**：参考尼康 Z 系列补丁构建工具链组织方式与部分底层逆向思路。
- **[NikonFirmwarePatch](https://github.com/XinmiaoZhao/NikonFirmwarePatch)**：参考尼康固件解包、重打包与校验相关研究。
- **[Z63-Ultra](https://github.com/J-X-C-Z/Z63-Ultra)**：参考同代 EXPEED 7 机型的视频与机身功能扩展思路。
- **[FurryKON](https://github.com/ye602a/FurryKON)**：参考 Nikon Z5 II / EXPEED 7 NPU（`PCNNP v2.01` / `Z8M1`）AI 识别模型格式、IPU 排空门控与安全热加载研究。

---

## 主要功能（Features）

以下模块均已包含在 `full` 预设中，详细规格、实机状态与硬件边界见[功能清单](docs/FEATURE_STATUS.md)：

| 类别 | 功能 | 说明 |
| --- | --- | --- |
| **动态加载** | **FXCore 常驻加载器 + SD 动态补丁** | 只需刷入一次常驻加载器，日常更新功能仅需替换 SD 卡里的 `Z52/WL.PATCH`；无卡、缺文件、校验不通过或放入 `WL.SKIP` 时完全退回原厂行为 |
| **系统底座** | **设置保存与菜单框架 (`gate`)** | 负责开机安全门控、断电/休眠状态恢复、机身设置自动保存、中英双语扩展菜单与固件版本页状态显示 |
| **视频曲线** | **Multi-Log (`log`)** | 在原生 N-Log 基础上新增 **S-Log3** 与 **Log3G10** 录制曲线（经 40 色卡校准） |
| **视频监看** | **16 槽视频监看 LUT (`log_lut`)** | 内置 `01: Rec.709`（零 CPU 占用硬件还原）；槽 `02–16` 支持直接在机内从 `SD:/IMPORT/VIDEO/` 导入 `.cube` 文件并覆盖或删除，支持视频档 Log 片段机内回放与封面预览套用（无断层抖动），仅在 Log 模式下生效 |
| **视频拍摄** | **N-RAW OpenGate (`nraw_opengate`)** | 解锁 FX 全画幅 `6K`/`4K` 的 `3:2` 片门全开（OpenGate）与 `16:9` N-RAW（`24p`/`25p`/`30p`），提供 4 档画质码率、代理比例修正及 LCD 3:2 满屏回放/封面预览 |
| **视频拍摄** | **H.265 3:2 OpenGate (`h265_opengate`)** | 解锁 FX 全画幅 `3840×2560` 3:2 OpenGate H.265（8/10-bit `24p`/`25p`/`30p`），含无闪屏 3:2 待机预览及 LCD 3:2 满屏回放/封面预览 |
| **视频拍摄** | **视频品质 (H.265) (`h265_bitrate`)** | 复用冻结槽 77 提供 5 档 H.265 码率缩放（5 格原生 OpenVG 指示条：`最低 20%`/`低 30%`/`基本 45%`/`中 60%`/`正常 100%`），覆盖 8/10-bit 4K（含 16:9 与 3:2 OpenGate）及 FHD，严格豁免 H.264/8K/回放，零 SNOR 存双副本 `Z52/CFG0/1.BIN` |
| **AI 对焦** | **AI 识别增强 (`pcnnp_af`)** | 提供动物/车辆 XM6 检测灵敏度调节（低/中/高）、`启用自定义模型` 总开关与 IPU 门控 NPU 模型热加载：支持从 `SD:/IMPORT/PCNNP/` 校验并热切全 10 槽 `.pcn`/`.bin`（原厂 PCNNP v2.01 / Z8M1 v1，含 Z8 Bird 744；兼容模型可前往 [YCX81/expeed7-models](https://github.com/YCX81/expeed7-models) 或 [FurryKON](https://github.com/ye602a/FurryKON) 获取）模型，零 SNOR 占用（全部配置与 10 槽索引落盘至双副本 `Z52/LIB/PCNNP{0,1}.BIN`，含 128-bit SD CID 与预期 CRC32 校验，总开关一键控制即刻启用/回退原厂与开机自启）、独立 10 槽查看与单槽/全部还原内置、同槽覆盖确认弹窗、校验失败详情页及按槽热拔卡自动回滚 |
| **照片调色** | **16 槽照片 3D LUT (`photo_lut`)** | 在单一「照片 LUT」面板内完成选槽（`关闭` + `01–16`）、4 档强度实时预览与调节（`25%`/`50%`/`75%`/`100%`，`OK` 保存、`BACK`/`MENU` 取消不写入）以及机内子目录导入/删除 `.cube`；取景与成片均走硬件调色，自动隔离原厂优化校准并显示 `[PC] LUT` 图标 |
| **照片效果** | **柔光与胶片颗粒 (`photo_fx`)** | 提供白柔/黑柔（`1/4`、`1/2`、`1`）与胶片颗粒（Fuji 400 / HP5，弱/中/强），支持取景实时预览、单拍 JPEG 直出与屏幕 `(MIST)`/`(GRN)`/`(M+G)` 提示；高速连拍 `C15`/`C30` 下自动暂停，切回常规模式恢复 |
| **实况照片** | **连续实况照片 (`live_photo`)** | 硬件实时缓存快门前后约 3 秒高清视频与 48 kHz 立体声（支持 Apple `.MOV`、Android 动态照片或双格式，录音时自动静默电子快门并在结束后恢复）；集中存放在隐藏目录，回放显示 `◎ LIVE` 徽标，按 `REC` 键机内 3:2 满屏有声播放 |
| **静照连拍** | **RAW 预拍 (`raw_precapture`)** | 在 `C15`/`C30` 高速画面捕捉中解锁无重压缩的高效率 `RAW+NORMAL` / `RAW` 预拍，直接沿用原厂画质与 `d3` 预拍时长设置 |
| **取景辅助** | **实时取景伪色 (`false_color`)** | 支持 `ARRI IRE` 与 `SmallHD IRE` 两套标准，60 FPS 实时曝光映射（开启时自动暂停视频监看 LUT） |
| **音频定制** | **16 槽自定义快门音 (`shutter_sound`)** | 内置 `Leica M`、`Mech DSLR`、`Film Click` 3 组物理建模音效，槽 `04–16` 支持直接在机内从 `SD:/IMPORT/SOUND/` 导入最长 **1.0 s** `.wav` 音频（内建防炸定点 DSP 与慢门后帘防截断），提供 3 档 SD 音量与机械快门发声开关；静音模式与实况录音自动停用 |
| **存储工具** | **安全清卡 (`safe_wipe`)** | 在设定菜单“格式化存储卡”正下方提供独立六行面板：分别扫描 A/B 卡、冻结预览清单、二次确认后只删除 `DCIM` 白名单照片和视频；完整保留 `Z52/`（补丁、配置、LUT、快门声、模型）与 `IMPORT/`。v9 已实机验证 B 卡清卡与 LUT 槽位删除，详见[安全清卡研究与验证](docs/plans/safe-wipe.md) |
| **界面增强** | **中文界面与取景图标 (`ui_zh` / HUD)** | 静态构建支持简体中文界面与英文字库修正；取景画面同步显示 `6K`/`4K` OpenGate 图标、`S·LOG3`/`LOG3G10` 曲线名、`(FC)`/`(LUT)` 徽标与 `[PC] LUT` 标识 |
| **开发调试** | **USB/PTP 调试与观测 (`--profile debug`)** | 仅开发调试档启用（正式版零代码）：需 `Z52/WL.DBG` 授权，提供 `z52_ptp.py` 交互终端、菜单截图、补丁直推、GDB 联调与日志/异常排查，详见[调试工具链](docs/DEBUG_TOOLING.md) |

> [!NOTE]
> **已知限制**：MP4 代理仅修正 H.264 SPS 的 SAR（编码分辨率仍为 `1920×1080`）；RAW 预拍仅支持 HE 压缩，长时间 C30 RAW+JPEG 连拍可能受 SD 写速限制而积压；照片柔光/颗粒在 HSFC+ C15/C30 下暂停取景预览与徽标（JPEG 同样旁路），切回其他释放模式自动恢复。硬件限制（如 FX 6K60/4K60 不支持）与待开发路线见[功能清单](docs/FEATURE_STATUS.md)。
>
> **研究分支附加功能**：`full` 现包含 15 个模块（新增 `safe_wipe`）；`desqueeze` 变形镜头反挤压显示仍需显式 `--features desqueeze` 启用，不默认加入 `full`。本次实机使用的全功能候选为 `full + desqueeze + safe_wipe`。

---

## 快速开始

从仓库根目录运行。需要 Python 3、`cryptography`、支持 `aarch64-none-elf` 的 `clang` / `llvm-objdump-21` / `llvm-readelf-21`，以及本地只读原厂材料 `local/origin_bin/Z5_2_0120.bin`、`local/unpacked_z52/`、`local/keys_backup/`（`local/` 已加入 `.gitignore`，切勿提交或分享密钥、原厂镜像与私人转储）。仅做宿主测试或 QEMU 仿真且无 `local/keys_backup/` 时，只要有 `local/unpacked_z52/eg2270_0120i0.bi`，可加 `--eg-only` 产出 `eg2270_*.bi` 与 `loader_manifest.json`（跳过加密 `.bin` 重打包）并继续 `--build-patch`。

```bash
python3 patch.py --list
python3 patch.py --preset full --dry-run
PYTHONDONTWRITEBYTECODE=1 python3 tools/selftest.py
```

| 预设 / 组合 | 包含模块 | 说明 |
| --- | --- | --- |
| `base` | `gate` | 核心门控、持久化、版本页与取景帧基础设施 |
| `log` | `base` + `log` | Multi-Log 录制曲线（N-Log / S-Log3 / Log3G10） |
| `default` | `log` + `ui_zh` | 加简体中文界面与字库修正（仅静态构建生效） |
| `full` | 全部 15 个内置模块 | 含 `gate`、`log`、`false_color`、`log_lut`、`ui_zh`、`shutter_sound`、`photo_lut`、`photo_fx`、`nraw_opengate`、`h265_opengate`、`h265_bitrate`、`raw_precapture`、`live_photo`、`pcnnp_af`、`safe_wipe`；另可按需追加 `desqueeze` |

单模块验证可用 `python3 patch.py --features log_lut --dry-run`，依赖解析器会自动补齐 `gate`、`log` 并校验 RAM 与镜像编辑范围。

---

## 构建模式

| 场景 | 构建模式 | 必须一起归档的配对文件 |
| --- | --- | --- |
| QEMU 集成调试、启用 `ui_zh` 改写原厂只读表 | 静态一体化（`--preset full`） | `eg2270_full.bi`、加密包（含 `.DO_NOT_FLASH`）、`manifest.json` |
| 首次部署 FXCore 常驻加载器或变更常驻槽表/ABI/构建档案 | 先 `--build-loader`，再 `--build-patch`（默认 `--profile release`） | `eg2270_loader.bi`、`loader_manifest.json`、`Z52/WL.PATCH`、`patch_manifest.json` |
| 机身已是匹配 `loader_id` 的常驻加载器（ABI v3），仅更新动态策略 | 指定已刷入版本的 `--loader-manifest` 重新 `--build-patch` | 原 `loader_manifest.json`、新 `Z52/WL.PATCH`、`patch_manifest.json` 与 `gen/` |

> [!TIP]
> 同一个 `full` 预设在动态与静态模式下分工不同：动态模式下 `gate` 常驻于 Loader，`ui_zh` 修改原厂只读字库/指针表，无法仅靠 SD 补丁安装。详见[构建流程](docs/ARCHITECTURE.md#从构建命令到相机启动)。

**1. 静态一体化固件**（无需 `SD:/Z52/WL.PATCH`，换卡或机内格式化不丢失功能；也适合 QEMU 直接启动，MAIN 输出至 `build/full/eg2270_full.bi`）：

```bash
python3 patch.py --preset full --out-dir build/full --emit-fxpatch
```

**2. FXCore 常驻加载器（ABI v3）+ 动态补丁**（默认 `--profile release`、`--target z52_c120`，构建前校验 ABI v3 loader manifest，验证通过后原子写出 `WL.PATCH`；开发调试可传 `--profile debug`，输出隔离至 `build/loader_debug` / `build/sd_card_debug` 并拥有独立 `loader_id`）：

```bash
python3 patch.py --build-loader --out-dir build/loader --emit-fxpatch
# 无密钥仅构建 QEMU 用 eg2270_loader.bi + loader_manifest.json（跳过加密 .bin，与 --emit-fxpatch 互斥）：
# python3 patch.py --build-loader --out-dir build/loader --eg-only
python3 patch.py --build-patch --preset full \
  --loader-manifest build/loader/loader_manifest.json --out-dir build/sd_card
```

**3. 终端用户无密钥还原（`.fxpatch` / `z52.ciphertext-patch/v1`）**：开发者侧 `--emit-fxpatch` 仅在 `verify_package_pair` 通过后生成无密钥密文差分归档（不含密钥、盐或未改动原厂明文）。终端用户无需密钥、LLVM 或任何第三方库，仅凭官方原厂 `Z5_2_0120.bin` 与 `.fxpatch` 即可逐字节还原出校验后的固件包：

- **图形界面（跨平台离线单文件）**：直接用 Windows / macOS / Linux 现代浏览器离线双击打开 [tools/z52_patcher.html](tools/z52_patcher.html)（零外链零上传、跟随系统深浅色、支持中/英文切换、内置纯 JS SHA-256 离线引擎、默认保留 `.DO_NOT_FLASH` 安全后缀，并附带可选 `WL.PATCH` ABI v3 / `loader_id` 配对核验与特色功能一览）。
- **命令行（纯标准库 CLI，带 `fsync` + 落盘整文件回读校验）**：

```bash
# 查看 .fxpatch 元数据（profile、loader_id 或 static 模式提示）
python3 tools/z52_patcher.py inspect Z5_2_0120_loader.fxpatch

# 从官方原厂固件还原（适用于 Loader 或静态 full 的 .fxpatch）
python3 tools/z52_patcher.py apply Z5_2_0120.bin Z5_2_0120_loader.fxpatch
```

- **配对与透传**：Loader 拒收 `loader_id` 不符或 CRC 错误的补丁。无卡、缺文件、校验失败或存在 `Z52/WL.SKIP` 时完全透传原厂行为。FAT32 卡上的 8.3 短名 `WL~1.PAT` / `WL.PAT`、`WL~1.SKI` / `WL.SKI` 同样识别。
- **保留历史 manifest**：切勿覆盖已刷入机身版本的 `loader_manifest.json`，构建器只能校验指定清单，无法直接读取机身。

### SD 卡目录结构

```text
IMPORT/                     用户放入的原始文件（机内只读，导入和删除均不修改源文件）
├── PHOTO/*.cube            待导入的照片 3D LUT（17³ / 33³ / 65³ .cube）
├── VIDEO/*.cube            待导入的视频监看 3D LUT（17³ / 33³ / 65³ .cube）
├── SOUND/*.wav             待导入的电子快门音（8/16/24-bit 单声道/立体声 .wav）
└── PCNNP/*.pcn|*.bin       AI 识别增强 NPU 模型文件（原厂格式 PCNNP v2.01 或跨机型 Z8M1 v1，含 Z8 Bird 744；机内只读）

Z52/
├── WL.PATCH                动态补丁（Pure-RO，与机身常驻加载器 ABI v3 的 loader_id 严格配对）
├── WL.SKIP                 可选：存在时跳过补丁并透传原厂（常驻加载器仍保留）
├── WL.DBG                  可选（仅 --profile debug）：存在时开启 FXP2 USB/PTP 调试通道
├── CFG0.BIN / CFG1.BIN     双副本卡内配置（快门音量、机械声开关、H.265 码率、LUT 恢复记录等）
└── LIB/                    机内导入后自动生成的库文件（删除槽位仅删此目录对应文件）
    ├── PHOTO/S01..S16.ZPL  照片 3D LUT（3,264 B，含 4 档 MIPU 2A 硬件参数）
    ├── VIDEO/S02..S16.ZVL  视频监看 LUT（20,036 B，.ZVL v3 17³ 四面体 3D LUT）
    ├── SOUND/S04..S16.ZSM  自定义快门音（≤192,064 B，最长 1.0 s 48 kHz 16-bit 立体声 PCM；兼容旧 500 ms / 7,776 B）
    └── PCNNP{0,1}.BIN      AI 识别增强双副本配置（2,048 B，含灵敏度、启用自定义模型开关与 10 槽 CID/CRC 索引）
```

> [!TIP]
> **AI 识别模型获取**：本仓库不包含任何第三方或原厂 NPU 模型权重；兼容的 EXPEED 7 识别模型（`.bin` / `.pcn` / Z8M1）可前往 **[YCX81/expeed7-models](https://github.com/YCX81/expeed7-models)**（多类别模型合集）或 **[FurryKON](https://github.com/ye602a/FurryKON)** 下载，放入 `SD:/IMPORT/PCNNP/`（支持子目录）后即可在机内「照片拍摄 → `AI识别增强` → `加载SD模型`」校验并热加载。

### 安全清卡（`safe_wipe`，研究分支）

安全清卡是给装了动态补丁的卡使用的**媒体清理工具**，不是原厂格式化，也不是数据恢复工具。入口在 **设定 → 格式化存储卡正下方一行 → 安全清卡**：

- 面板提供 `A卡影像`、`B卡影像`、`扫描两张卡`、`删除A卡预览项`、`删除B卡预览项` 与 `保留Z52和IMPORT` 六行。
- 扫描只读遍历 `A:\DCIM\` / `B:\DCIM\` 并冻结当前可删清单；只匹配白名单照片/视频（NEF、NRW、JPG/JPEG、HIF/HEIF、TIF/TIFF、DNG、MOV、MP4、NEV、MTS/M2TS、AVI，大小写不敏感）。不删目录、点开头文件、只读/隐藏/系统项、非媒体文件或其他目录。
- 删除前独立复扫并逐项比对路径、大小和属性；执行阶段按冻结清单删除并最终复扫。新出现或发生变化的文件不会被顺手删掉，部分失败不会伪装成成功。
- 删除确认后等待 `已清 N 项 请重启`，等写卡灯熄灭再**完全关机重启**，让原厂重建 DCF 索引。中断时摘要会区分卡变更、已取消、相机占用、部分、请重扫、读取失败、文件过多或操作失败；已经删除的文件无法回滚。
- 清卡过程不会触碰 `Z52\WL.PATCH`、`CFG*.BIN`、`LIB\` 内的 LUT/快门声/模型或 `IMPORT\` 源文件。普通整理仍可使用原厂格式化，但格式化会清空卡内动态补丁与资产。
- **身份校验策略**：删除循环不依赖硬件 CID 或瞬时菜单/回放状态；A 槽资产继续使用硬件 CID + 挂载代次，B 槽因实机缓存 CID 不稳定，native 资产操作改用加载器挂载代次 + 文件完整 CRC/大小 + 恢复记录一致性。热拔插仍会中止，B 槽跨冷启不能靠 CID 区分内容完全相同的两张卡。
- v9 的 B 卡多文件清理、照片/视频 LUT 删除与恢复已在 Z5 II C1.20 实机反馈正常；实现边界、历代失败样本和受控复测步骤见[安全清卡专题](docs/plans/safe-wipe.md)。

### 回退与停用

1. 等写卡指示灯熄灭后正常关机，写入期间不要拔卡或断电。
2. 在 SD 卡放入 `Z52/WL.SKIP`（或短名 `WL~1.SKI`）后开机，固件版本页显示 `Loader v3 (WL.SKIP)` 即表示已停用全部动态功能并透传原厂。也可以换成同 `loader_id`、不含某个模块的 `WL.PATCH`。
3. 停用前若使用过 6K 或 OpenGate N-RAW，建议先切回普通 FX 4K 16:9 再关机，见[视频开机规则](docs/reference/SENSOR_VIDEO.md#视频开机窗口刷新和-mp4-代理)。
4. 退回旧版常驻 Loader 或原厂固件需要重刷对应的包，只替换 `WL.PATCH` 不够。

---

## 机身菜单速查

| 机身路径 | 选项与行为 |
| --- | --- |
| 照片拍摄 → `照片 LUT` | 三合一面板（外层简显如 `S01 75%`）：`当前 LUT` 选择 `关闭` 或已导入槽 `01–16`；`强度` 原地调节 `25%`/`50%`/`75%`/`100%`（主/副拨轮直接调档，`OK` 确认、`MENU`/`BACK` 取消）；`管理 LUT` 从 `SD:/IMPORT/PHOTO/` 浏览子目录导入 `.cube` 或二次确认删除槽位（不动源文件） |
| 照片拍摄 → `柔光滤镜` | `类型`（`关`/`白柔`/`黑柔`）与 `强度`（`1/4`/`1/2`/`1`）；取景与 JPEG 共用强度，C15/C30 下自动暂停 |
| 照片拍摄 → `质感噪点` | `风格`（`关`/`FUJI400`/`HP5`）与 `强度`（`弱`/`中`/`强`）；取景动态颗粒，C15/C30 下自动暂停 |
| 照片拍摄 → `动态照片` | `格式`（`关`/`Apple`/`安卓`/`双模`）与 `实况录音` 开关（录音时自动暂停电子快门音）；回放带 `◎ LIVE` 徽标，按 `REC` 键有声回放 |
| 照片拍摄 → 图像品质 + 释放模式 `C15`/`C30` + `d3` | 沿用原厂菜单。C15/C30 下图像品质可选 `RAW+NORMAL` / `RAW` / `NORMAL`，`d3` 设置预拍时长 |
| 照片拍摄 → `AI识别增强` | 5 行面板（零 SNOR 占用，外层自定义生效时附 `/N槽`，如 `高敏/5槽`）：`灵敏度`（`低`/`中`/`高` 3 格选择条）、`启用自定义模型`（总开关：切 `关` 立刻回退原厂但保留槽位记忆，切 `开` 立即按 CID+CRC 恢复并开启开机自启）、`加载SD模型`（从 `SD:/IMPORT/PCNNP/` 选 `.pcn`/`.bin` 热加载进 NPU，覆盖已有槽弹 `0x021` 确认、校验失败弹错误详情页）、`模型槽位`（查看全 10 槽内置/自定义/记忆/跳过状态并单槽确认还原）与 `全部还原内置`（仅自定义或已记忆槽存在时显示，彻底还原并清空记忆；按槽热拔卡自动回退） |
| 视频拍摄 → `H.265 3:2 片门全开` | `关闭 (16:9 UHD)` / `开启 (3840×2560 3:2)` |
| 视频拍摄 → `视频品质 (H.265)` | 5 格码率指示条：`最低 20%`、`低 30%`、`基本 45%`、`中 60%`、`正常 100%`（零 SNOR，存双副本 `Z52/CFG0/1.BIN`；覆盖 8/10-bit 4K/FHD 与 3:2 OpenGate，自动豁免 H.264/8K/回放） |
| 视频拍摄 → `Log 设置` | `N-Log`、`S-Log3`、`Log3G10` |
| 视频拍摄 → `视频 Log LUT` | `当前 LUT` 选择 `关闭`、内置 `01: Rec.709` 或已导入槽 `02–16`（仅 Log 生效，开伪色时暂停）；`管理 LUT` 从 `SD:/IMPORT/VIDEO/` 导入 `.cube` 或删除槽位 |
| 视频拍摄 → `曝光色彩` | `关闭`、`ARRI IRE`、`SmallHD IRE` |
| 视频文件类型 → `N-RAW` → 画面尺寸/帧频 | FX `6K`/`4K` 的 `3:2` 与 `16:9`（`30p`/`25p`/`24p`） |
| 视频拍摄 → `视频品质 (N-RAW)` | `正常`、`基本`、`低`、`精细`，写入量参考[N-RAW 估算](docs/reference/SENSOR_VIDEO.md#n-raw-四档写入量估算) |
| 设定 → 照相机声音 → `自定义快门音` | 4 行面板：`当前音效` 选择 `关闭`、内置 `01–03`（`Leica M`/`Mech DSLR`/`Film Click`）或已导入槽 `04–16`；`音量`（`低`/`中`/`高`，存 SD 卡）；`机械快门发声`（`关闭`/`开启`，默认关闭，存 SD 卡；静音模式始终停用）；`管理音效` 从 `SD:/IMPORT/SOUND/` 导入 `.wav`（最长 1.0 s）或删除槽位 |
| 设定 → `安全清卡`（格式化存储卡正下方） | `A卡影像` / `B卡影像` / `扫描两张卡` / `删除A卡预览项` / `删除B卡预览项` / `保留Z52和IMPORT`；只清 `DCIM` 白名单媒体，保留动态补丁与全部资源，完成后需重启 |
| 设定 → 固件版本 | 底部第 4 行显示 `WL`（动态补丁运行状态）或 `CF`（静态构建） |

---

## 导入 LUT 与快门音

照片 LUT、视频监看 LUT 与自定义快门音均支持**机内直接从 SD 卡导入**，无需电脑端预转换：

1. 将标准 `.cube`（`17³`/`33³`/`65³`）或 `.wav`（8/16/24-bit，单声道/立体声）直接拷贝到 SD 卡对应目录：`IMPORT/PHOTO/`、`IMPORT/VIDEO/`、`IMPORT/SOUND/`。
2. 在机身菜单进入 `照片 LUT → 管理 LUT`、`视频 Log LUT → 管理 LUT` 或 `自定义快门音 → 管理音效`。上下滚动，右键或 OK 进入（支持子目录与分页），左键逐级返回并恢复上一层光标。
3. `+ 新建` 使用首个可写空槽。覆盖时直接选已有槽，核对 `确认覆盖 Sxx?` 后再按 OK。左键取消确认。保存至 `Z52/LIB/`，无需先删除。
4. 照片 LUT 自动注入原生 Neutral（`0x03C2`）Stage-0 完整配方并隔离机身优化校准与云创滤镜。删除槽位采用二段确认，仅删除 `Z52/LIB/` 下的库文件，**不触碰 `IMPORT/` 源文件**。

旧 NEF 可通过 [nx-jpeg](tools/nx-jpeg/README.md) 批量导出原尺寸 16 位 TIFF；`tools/prepare_wav.py --gen-builtin` 仅用于重新生成内置 3 组快门音源码表。

---

## 仓库结构

仓库分为电脑端与相机端两部分。电脑端 Python 解析只读原厂镜像、解析功能依赖、生成 C 代码与跳板并打包校验；相机端纯只读 AArch64 代码（`data=0 B, bss=0 B`）负责启动门控、菜单交互、硬件驱动与原厂调用点回调。

<details>
<summary>展开查看完整目录结构</summary>

```text
Z52_CUSTOM_FIRMWARE/
├── patch.py                       构建入口：静态固件、FXCore 常驻加载器、动态 WL.PATCH（--target / --profile release|debug）
├── firmware/z52_c120/             第一层：Z5 II C1.20 目标单一事实源（纯目标事实）
│   ├── layout.toml / layout.py    RAM/ROM/洞分区预算与自动生成 C 头源
│   ├── profile.py                 TargetProfile 单源目标描述与能力/预算表
│   ├── package.json               原包指纹、5 成员列表与段偏移
│   ├── symbols.py / fw_api.h      Python 与 C 共用的原厂函数、数据与挂点
│   ├── loader_slots.py            ABI v3 稀疏逻辑槽表（128 槽单入口）
│   ├── menu_catalog.py / png_catalog.py / settings_catalog.py   原生菜单、槽 43 PNG 图标组与 SNOR 四字目录
│   └── z52_*_addrs.h              MMU、DISP、MIPU、OG、HUD、PTP 与静照纯硬件常量
├── z52patch/                      第二层：电脑端构建器（目标无关）
│   ├── target.py / plan.py        TargetProfile（load_target）、模拟目标隔离与统一只读 BuildPlan
│   ├── image.py / builder.py      VA↔偏移转换、原值校验、emit_target_headers、RamAllocator 与 TextSlotAllocator
│   ├── hooks.py / slots.py / manifest.py / wl_patch.py   静态跳板、ABI v3 槽表/清单校验、WL52 链接与原子发布
│   ├── ui_schema.py / menu_gen.py 声明式双语控件/页面校验、菜单与事件表生成
│   ├── settings_gen.py / png_gen.py / lv_gen.py   类型化设置、公共 PNG 覆盖与 LiveView 管线仲裁校验
│   ├── linker.py                  AArch64 Pure-RO（data=0, bss=0）共用重定位与链接器
│   └── crypto.py / package.py / verify.py / cipher_patch.py   解包、重打包、校验与无密钥 .fxpatch
├── runtime/                       第二层：相机端公共服务（Pure-RO，零 libc/libm，五子目录职责隔离）
│   ├── core/                      z52_gate、z52_loader、z52_fwver、z52_ram.h、z52_mem.h
│   ├── services/                  z52_persist、z52_fs、z52_file_browse、z52_asset_svc、z52_settings、z52_card_cfg、z52_lut_io、z52_staging_pool.h、z52_str、z52_arena.h
│   ├── drivers/                   z52_lv_pipe/lut3d、z52_disp_va、z52_isp_mipu/still、z52_still、z52_hud、z52_osd、z52_png_service、z52_vg、z52_gui_object
│   ├── ui/                        z52_menu_kit、z52_ui_kit、z52_ui_memory、z52_ui_draw、z52_view_stack、widgets/*、z52_i18n.h
│   └── codecs/                    z52_cube_fit（photo/video）、z52_wav_io（按需链接，不依赖 ui/）
├── features/                      第三层：业务与调试功能策略（禁止裸地址、跨功能包含与绕过驱动直访状态）
│   ├── __init__.py                ALL_FEATURES、PRESETS 与冲突/依赖解析
│   ├── core/                      gate、ui_zh
│   ├── video/                     log、log_lut、nraw_opengate（核心 / nraw_menu / nraw_hooks）、h265_opengate、h265_bitrate
│   ├── photo/                     photo_lut、photo_fx（主体 / photo_fx_kernel）、raw_precapture、live_photo、pcnnp_af
│   ├── display/                   false_color、desqueeze
│   ├── audio/                     shutter_sound
│   ├── storage/                   safe_wipe（设定菜单入口、冻结清单、后台删除与显式面板退出取消）
│   └── debug/                     ptp_debug（任务/访存/USB）、observer（EventTrace/采样/热探针；仅 debug 档）
├── tests/                         宿主单测（tests/helpers.py 统一底座）、Unicorn 切片与 C 故障注入回归
├── tools/                         selftest、check_docs、z52_patcher（CLI + 离线 HTML）、z52_ptp + tools/ptp/*、qemu_harness + z52_ctl
├── qemu/                          仿真器补丁、合成 SNOR、NAND 初始化与启动脚本
├── docs/                          文档，入口见 docs/README.md
└── build/                         本地生成的镜像、补丁、manifest 与中间文件
```

</details>

新增或修改功能前先读[开发规范](AGENTS.md)和[架构说明](docs/ARCHITECTURE.md)，可以从[伪色声明](features/display/false_color/feature.py) → [回调](features/display/false_color/false_color.c) → [取景驱动](runtime/drivers/z52_lv_pipe.c)这条最短的链路读起。遇到问题先查[按现象排查](docs/PITFALLS.md#按现象排查)。

---

## 公益性质与免责声明

本项目为**个人兴趣驱动的公益、非盈利开源研究项目**，旨在分享相机固件逆向与系统开发的技术思路：

- **非盈利**：所有代码与文档免费开源，不出售任何固件、刷机包或付费解锁服务。
- **不担保、不担责**：本项目按“现状”（AS IS）提供，作者不对任何因使用、修改、构建或刷入本项目相关产物所导致的相机损坏、变砖、数据丢失、拍摄失败或保修失效等直接或间接损失承担任何责任。是否使用及一切后果均由使用者自行承担。
- **版权声明**：本项目与 Nikon Corporation 无任何关联；“Nikon”、“EXPEED”、“N-Log”、“N-RAW” 等商标归原权利人所有。

---

## 自愿捐赠

如果你觉得这个项目对你有帮助，且愿意支持后续开发维护，欢迎自愿请我喝杯咖啡。**所有捐赠将主要用于补贴 AI 订阅费等日常开发开销。**

> 捐赠完全自愿，**不构成任何服务承诺、商业交易或售后担保**；即使不捐赠也可以自由使用本项目的全部开源内容。

<div align="center">
  <img src="docs/assets/donate_alipay.jpg" alt="支付宝收款码" width="260" />
  <br />
  <sub>支付宝扫码自愿赞助（感谢支持公益开源）</sub>
</div>
