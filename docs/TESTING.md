# 测试指南

本页是宿主测试、无头 QEMU 与 ROM 复核的操作手册。QEMU 使用 SD 桩、JPEG 寄存器桩和 TCG 计时，物理卡写入、成片、时序、带宽和散热只能在实机确认。故障根因见[PITFALLS](PITFALLS.md)，各版本结果见[CHANGELOG](CHANGELOG.md)。

## 宿主测试

```bash
PYTHONDONTWRITEBYTECODE=1 python3 tools/selftest.py
```

[selftest.py](../tools/selftest.py) 依次执行宿主单测（公共 C 夹具、Pure-RO 审计、Loader 缓存与 `Z5CF` 编解码收敛在 [tests/helpers.py](../tests/helpers.py)）、AArch64 编译与重定位、原厂包重打包校验、全预设 dry-run 和文档检查。安装 Unicorn 2.1.4 后会额外跑原厂代码切片测试：

```bash
deps=$(mktemp -d)
python3 -m pip install --quiet --target "$deps" --only-binary=:all: unicorn==2.1.4
PYTHONPATH="$deps" python3 -B -m unittest \
  tests.test_wl_patch tests.test_raw_precapture tests.test_architecture_audit \
  tests.test_nraw_opengate tests.test_toolchain -v
PYTHONPATH="$deps" python3 -B tools/research/d0_static_closure.py --emulate
rm -rf "$deps"
```

定向单测示例：`python3 -m unittest tests.test_ptp_firmware tests.test_ptp_host tests.test_in_camera_import tests.test_photo_lut tests.test_shutter_sound -v`；离线色彩评估：`python3 tools/color_eval.py --raw build/colorchecker.raw --out-dir build/color_eval`（不可替代真实面板/JPEG 测量）；NX Studio 附属工具测试见 [tools/nx-jpeg/README.md](../tools/nx-jpeg/README.md)。

## QEMU 快速验证

先按[构建步骤](../README.md)生成产物。默认工作区为 `~/z52-qemu-build`，需已有 `qemu-z63/build/qemu-system-aarch64` 和 `run_z52/nand_z52.img`（环境脚本见 [setup_qemu.sh](../qemu/setup_qemu.sh)、[z52_nand_provision.py](../qemu/z52_nand_provision.py)；测试图可用 `python3 tools/make_sensor_raw.py --chart colorchecker -o build/colorchecker.raw` 生成）。

> **自动化回归脚本优先使用 [tools/qemu_harness.py](../tools/qemu_harness.py) 的 `QemuSession`**（自动启动、重定向日志、连接单 QMP 并按进程组回收）；下述命令行适合快速冒烟或双终端手工排查。

**无头冒烟截屏**（`--wake-hud` 经 QMP `screendump` 抓取唤醒 HUD 后的实拍帧）：

```bash
./qemu/run_z52.sh --fw build/loader_debug/eg2270_loader.bi \
  --raw build/colorchecker.raw --color-pipe auto \
  --headless --wake-hud --timeout 40 --out-png /tmp/z52.png
```

**常驻 Loader 动态注入（双终端）**：开发期默认 `--profile debug` 用 `build/loader_debug/` + `build/sd_card_debug/Z52/WL.PATCH`（`release` 档用 `build/loader/` + `build/sd_card/Z52/WL.PATCH`，须同档配对）：

```bash
# 终端 1：启动 Loader 并开放 QMP 与 GDB
./qemu/run_z52.sh --fw build/loader_debug/eg2270_loader.bi \
  --raw build/colorchecker.raw --color-pipe auto -display none -s

# 终端 2：等待取景就绪后注入 WL.PATCH 并查状态
python3 tools/z52_ctl.py --manifest build/loader_debug/loader_manifest.json \
  loader-inject build/sd_card_debug/Z52/WL.PATCH
python3 tools/z52_ctl.py loader-status
python3 tools/z52_ctl.py --manifest build/sd_card_debug/patch_manifest.json nraw-status
```

确认 `loaded=true`、`abi_version=3`、`profile` 与构建档案一致、`last_status="OK"`，并核对 `patch_crc32`、`tick_count` 与 `hook_count`。

**QSD2 虚拟文件测试**：`QSD1` 用于单文件补丁邮箱，`QSD2` 提供多文件虚拟目录（Loader 亦支持直接从 `QSD2` 读取 `Z52\WL.PATCH`）；`vfs-stage --dir` 自动扫描 `Z52/LIB/{PHOTO/*.ZPL,VIDEO/*.ZVL,SOUND/*.ZSM}` 与 `IMPORT/{PHOTO/*.cube,VIDEO/*.cube,SOUND/*.wav}`，也支持显式 `<rel_path>=<local_file>` 覆盖与 `--clear`：

```bash
qa_dir=$(mktemp -d)
mkdir -p "$qa_dir/IMPORT/PHOTO" "$qa_dir/IMPORT/VIDEO" "$qa_dir/IMPORT/SOUND"
python3 tools/z52_ctl.py vfs-stage --dir "$qa_dir"
python3 tools/z52_ctl.py vfs-status
```

### CLI 控制

`tools/z52_ctl.py` 默认依次查找 `build/sd_card_debug/patch_manifest.json`、`build/sd_card/patch_manifest.json`、`build/full/manifest.json`（多构建并存时建议显式传 `--manifest`）。常用命令（完整列表见 [z52_ctl.py](../tools/z52_ctl.py) 头部用法）：`status`、`menu-status`、`persist-status`、`lv-status`、`log-status`、`arm`/`disarm`、`lut-status`/`lut-set`、`log-lut-status`/`log-lut-set`、`fc-status`/`fc-set`、`shutter-status`/`shutter-set`、`nraw-status`/`nraw-set`。写入动作会改变仿真状态，验证原厂菜单路径时只用查询命令。

### 按键与时序

对应 `qemu-z63/hw/arm/nikon-z63-mcukeys.h`（Z5 II 5×6 `GPIOF` 矩阵与 GPIO 接线）：

| GUI 键盘快捷键 | 机身按键 / 功能 | `mcu-keys` Token |
| --- | --- | --- |
| `↑` / `↓` / `←` / `→` | 十字方向键（菜单导航） | `up` / `down` / `left` / `right` |
| `Enter` / 小键盘 `Enter` | `OK` 确认键 | `ok` |
| `M` / `I` / `D` / `P` | `MENU` / `i` 菜单 / `DISP` / `Playback` | `menu` / `i` / `disp` / `play` |
| `Backspace` / `Delete` | 删除键 (`Delete`) | `delete` |
| `V` | 照片 / 视频拨杆翻转（**保持态**，用 `q.set_mcu(...)`，勿用 `q.key()`） | `lever=photo` / `lever=video` |
| `H` / `Space` / `R` | 半按快门 / 全按快门 / 视频录制键 | `half` / `full` / `movie` |
| `A` / `F1` / `F2` | `AF-ON` / `Fn1` / `Fn2` | `af-on` / `fn` / `fn2` |
| `=` / `-` | 放大 / 缩小 | `zoom-in` / `zoom-out` |
| `W` / `S` / `Q` / `E` | 副选择器（摇杆）上 / 下 / 左 / 右 | `ss-up` / `ss-down` / `ss-left` / `ss-right` |

QMP `qom-set /machine mcu-keys "<token>"` 另支持：`iso`、`exp-comp`、`picture-ctrl`、`release-mode`、`ss-center`、`dial-main=±N`、`dial-sub=±N`（`1..127`）、`mode=AUTO|P|S|A|M|U1|U2|U3`、`power=on|off`。**注意区分两类控制**：普通按键通过 `q.key(...)` 按下并 `""` 释放；`lever=*`、`mode=*`、`power=*` 为**保持态开关**，必须用 `q.set_mcu(...)` 写入且不可用 `""` 清零。

TCG 按键参考时长（完成条件始终以状态变化为准）：

| 操作类型 | `hold`（按下时长） | `delay`（释放间隔） | 备注 |
| --- | ---: | ---: | --- |
| 常规方向键 (`up`/`down`/`left`/`right`) | `0.36s` | `0.25s`（`0.24–0.30s`） | 低于 `0.35s` 易漏键 |
| `ok` / 进入子页 (`right`) | `0.38s` | `0.50–0.80s` | 给子页渲染留足虚拟时间 |
| `menu` 首次唤醒 | `0.45s` | `0.90s` | 先核对窗口与截图，避免重复开关 |

### Z5 II QEMU 菜单坐标、光标记忆与纯方向键 C15 导航速查

1. **左侧标签栏 `screendump` 像素同步**（`1024×682` P6 PPM）：
   - 菜单已打开判据：`rgb(15, 350) < (60, 60, 60)`；
   - 左侧标签栏 `x = 15` 黄色高亮条 `y` 坐标：照片 `45`、视频 `145`、自定义设定 `245`、回放 `345`、设定 `445`、网络 `545`、我的菜单 `645`。
2. **光标记忆与易错页**：
   - `0x01A` 照片拍摄、自定义设定分类与 `0x297` 设定菜单在同会话内**记住上次停留行**；
   - 离开 `d3` 预拍设置页须先按 **`left × 2`** 退回 `d` 分类再关菜单，否则下次重开仍停在 `d3` 内页；`f1`（自定义 `i` 菜单 12 宫格）须按 **`MENU`** 保存退出；
   - **`0x02D` 图像品质为 13 项循环回绕列表**（`0=RAW+FINE★`、`6=RAW`、`10=NORMAL` 默认、`12=BASIC`），**严禁盲目多按 `up` 顶头**（会绕回尾部），必须按精确差值移动；
   - **`0x01A` / `0x297` 常用定位**：`0x01A` 原厂表索引中插槽 2 作用为 `6`、图像品质（`0x02D`）为 `9`（自动导航优先用 `navigate_menu` 读表索引）；`0x297` 顶部 `up × 1` 回绕至「固件版本」，由此 `up × 3` 为「无存储卡时释放快门」、`up × 13` 为「照相机声音」（`up × 12` 为静音模式）。
3. **纯方向键切换 C15 / C30（绕过未映射的 Z5 II 拨轮）**：
   - `z52-qemu` 未重映射 Z5 II `dial-main`/`dial-sub`；无卡仿真下按 `release-mode` 亦不弹释放模式栏。
   - 通过 `f → f1`（自定义 `i` 菜单）将 `レリーズモード`（槽 0 向下 `down × 24`）绑定到槽 0 后，在 LiveView 按 **`i → ok`** 呼出 7 格横向释放模式栏（`0=S, 1=CL, 2=CH, 3=CH+, 4=C15, 5=C30, 6=Self-timer`），方向键选定后 `ok` 提交、`i` 关闭。
4. **QEMU SD 卡环境边界**：
   - `qemu-z63` 中 Z5 II SD1 硬编码 `CARD_INSERTED=0`，SD2 为零 RAM，`cfexpress=on` 仅适用于 Z6 III，LiveView HUD 恒显示 `[ -E- ]`。`QSD1`/`QSD2` 对原厂 FAT/VFS 不可见，真实 SD 落盘 DCIM `.NEF`/`.JPG` 与回放须在实机验证。

### RAM 轮询条件

各功能完整 RAM 布局均已由同版 `patch_manifest.json`（`ram_slots`）记录并可经 `tools/z52_ctl.py <feature>-status` 直接解码（如 `gate`/`persist`/`lv`/`raw_precapture` (`Z5RP`)/`isp_mipu`/`disp_va`/`png_service`）；手写轮询脚本最常用的两个固定基址结构为：

| 状态结构 | 基址 (VA) | 关键轮询字段（字节偏移） | 典型用途 |
| --- | --- | --- | --- |
| `menu_state` | `0x0A165F0060` | `+0x00 video_entry_cnt`, `+0x04 video_refresh_cnt`, `+0x08 open_custom_cnt`, `+0x0C sub_entry_cnt`, `+0x10 pick_cnt`, `+0x14 active_custom_idx` | **UI 导航同步核心判据** |
| `loader_state` | `0x0A165FF000` | `+0x00 magic (0x5A353244)`, `+0x04 abi_version (3)`, `+0x08 loaded`, `+0x1C tick_count`, `+0x20 hook_count`, `+0x24 profile`, `+0x2C last_status`, `+0x30 probe_ticks`, `+0x34 done`, `+0x38 loader_id`, `+0x3C active_slots`; 异步工作任务 `+0x9B0 worker_tid`, `+0x9B4 worker_state`, `+0x9C0 worker_passes`, `+0x9C4 worker_tick_runs`, `+0x9C8 worker_sync_fallbacks` | FXCore 常驻 Loader（ABI v3）状态机、注册数与异步工作任务遥测 |

- **四大同步模式**：
  1. **打开视频主菜单**：按 `menu` 后核对页号 `0x105` 与 `menu_state.video_entry_cnt` 增量（同时证明 `.data` 菜单钩子生效）；
  2. **叶级子页 `OK` 确认返回（`ok_and_wait_parent`）**：记录 `before = video_entry_cnt`，按 `ok` 后轮询 `video_entry_cnt > before` 再稳 `~0.4s`；
  3. **`0x111` 视频文件类型切换提示框**：选中 N-RAW 按 `ok` 会弹 2–3s 提示框，轮询 `video_entry_cnt > before` 最多 `9s`，超时再补按一次 `ok`；
  4. **未知行位探测（如 `0x2D5` 照相机声音）**：按 `right` 前记 `open_custom_cnt`，未递增则 `left + down` 试下一行。

### PCNNP AF

`full` 预设（`release` 与 `debug` 均包含）在照片菜单提供唯一入口 **`AI识别增强`**（`AI Subject AF`，5 行 `PanelWidget`，**零 SNOR 占用**，全部配置与 10 槽索引落盘于补丁来源卷双副本 `Z52/LIB/PCNNP{0,1}.BIN`，外层自定义生效时附加 `/N槽`，如 `高敏/5槽`）：
1. **Row 0 `灵敏度`**（3 格累加原生 OpenVG 矢量条：`低(减少误识别)` / `中(标准默认)` / `高(弱光/小目标)`，右值列按左标题实测像素宽动态扩列、不误截断）：遵循全站统一 `PanelWidget` 浏览/编辑两态，切档后立刻同步写盘至 `PCNNP{0,1}.BIN`（录像中/拔卡仅当次生效并标示 `未保存`）。首次接管（`!xm6_backup_ready`）自动识别 DRAM 中保留的己方 3 组已知档位（要求活动段与非零 `.data.external.clone` 同步一致）；切档时先写备份段再写活动段并执行 `dc civac`。
2. **Row 1 `启用自定义模型`**（`kind="toggle"`，默认开启，落盘于 `PCNNP{0,1}.BIN`）：统一控制即刻启用/停用与开机自启。切为 `关` 立刻把当前在线自定义槽回退原厂 ROM（保留 `PCNNP{0,1}.BIN` 记忆清单，下次开机也保持原厂 ROM、仅恢复 `灵敏度`）；切为 `开` 立即后台逐槽核对 CID + 文件大小 + 骨架/FP16 + 预期 `payload_crc32` 并热加载（开机/暖唤醒同理，单槽失败静默跳过、用户操作或录像立即让位）；关态下手动从 `加载SD模型` 加载新模型会自动联动切回 `开`。
3. **Row 2 `加载SD模型 >`**（`kind="subpage"`，常规空闲与生效态右侧留空，后台自动恢复中示 `恢复中`；按 `OK`/右键压栈声明式 `FilePickerWidget` 浏览在线卡 `IMPORT/PCNNP` 子目录及 `.pcn`/`.bin` 文件）：开机、进入面板与打开子列表均**不读文件内容**；选已有自定义槽弹原厂 `0x021` 确认（`覆盖Sxx已有模型?`）；确认后流式校验头/CRC/骨架与全部 FP16 权重（含 Z8M1 `slot=4, tag=754 -> Slot 9` 及 Z8 Bird 744 `-> Slot 8`），失败经 `Z52_NAV_PUSH` 弹 `模型加载失败`（`InfoViewerWidget`）；通过后闭门 64-bit Normal-NC 写入 + 回读校验，并同步记录盘符、128-bit 硬件 SD CID、路径/8.3 短名与预期 `payload_crc32` 交替写入 `PCNNP{0,1}.BIN`（写后整文件回读核验）。
4. **Row 3 `模型槽位 >`**（右侧显示 `全部内置`、`已记忆N` 或 `N/10自定义`，压栈 10 行 `PanelWidget`：`S00:人物(700)` .. `S09:飞机(754)`）：自定义槽高亮显示文件名，自动恢复跳过的槽标注原因（`无卡`/`卡不符`/`未找到`/`已修改`/`加载失败`），关闭总开关时记住的槽标 `已记忆`；点击可弹 `0x021` 确认单槽还原并同步从 `PCNNP{0,1}.BIN` 清除该槽。
5. **Row 4 `全部还原内置`**（`visible_if_fn="z52_pcnnp_has_live"`，存在在线或已记忆自定义槽时显示，右侧标示 `N槽`，点击弹 `0x021` 确认全部还原并清空 `active_mask = 0` 落盘）。运行期热拔卡按槽独立核对 `slot_vol[10]` 保守回滚 ROM（不抹除持久化清单，重插卡不静默复载）。

- 用同版清单和 `tools/z52_ctl.py pcnnp-status` 查看 v5 状态及内嵌 `ipu` 遥测（`service_hooked`、`gate_state`、`live_mask`、`commit_count`、`rollback_count`、`fault_isolated`、`live_crc32`/`rom_crc32`、`last_gate_us`/`last_copy_us`/`last_fail_offset`）。
- QSD2 端到端回归：向 `IMPORT/PCNNP/` 放入含 NaN FP16 权重的 `BADFP16.PCN`（有效 Z8M1 CRC32）与合法改权重跨机型 `FURRY754.PCN`（`slot=4, tag=754`）。选中 `BADFP16.PCN` 应报 `last_error=15 (FP16_INVALID)`、`last_fail_offset` 命中精确字节偏移、`live_mask=0x0`；选中 `FURRY754.PCN` 应路由至 Slot 9、闭门提交并回读匹配（`live_mask=0x200`、`commit_count=1`、UI 示 `(LIVE)`）；选中 `内置默认` 应闭门回滚 ROM（`live_mask=0x0`、`rollback_count=1`、`live_crc32[9]==rom_crc32[9]`、UI 复原 `Stock`）。
- 实机用同版 manifest 的 `tools/z52_ptp.py` 观测 `ram.pcnnp_af`（`z52_pcnnp_af_state_t` v5）与 `disp`/`rtos`。对比同一主体的识别框，检查冷启/暖唤醒、照片↔视频切换、活跃 AF 追焦期热切与回滚、拔卡自动回滚及 H.265/N-RAW 实录回放。A53 读回无法证明 XM6 已使用新阈值。

### 安全清卡（`safe_wipe`）

宿主定向回归：

```bash
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest tests.test_safe_wipe -v
```

`tests/test_safe_wipe.py` 包含声明/菜单/双模式构建合约（设定 target、排在原生第0行之后、`on_exit_fn=z52_safe_wipe_menu_exit`）及一个宿主 C 测试。后者把真实 `safe_wipe.c`、`safe_wipe_menu.c`（测试以 host flag 读取模拟 ViewStack）与注入式 A/B 文件系统链接，只允许 `fw_fs_unlink` 命中 `A:\DCIM\` 或 `B:\DCIM\`，同时记录意外枚举路径，验证：冻结预览清单、嵌套目录、各类媒体与大小写、FAT32 短名回退、非媒体与 `Z52/IMPORT` 保留、双卡隔离、未插卡与不完整预览禁用；同大小不同名替换、删除时注入新文件、只读/隐藏/系统属性、点开头文件均不误删。另验证属性/大小变化、挂载代次变化、显式面板退出回调、录像、目录或枚举故障、单项删除失败、清单溢出和并发命令保护。v9删除循环继续直接按冻结清单调用一次`fw_fs_unlink`；不读CID、硬件显示状态、回放辅助标志，也不因Setup会话自动刷新而中止。回归测试故意把宿主的硬件显示状态设为0，仍要求扫描和四项删除全部完成；随后调用真实接口`z52_safe_wipe_menu_exit()`模拟面板弹出，要求下一项前立即中止并保留“已删N项/已取消”。删除行可用性仍统一看有效预览、当前页面会话、挂载代次和非录像；后台用录像状态与`mount_gen`保护，并由通用面板`panel_on_exit`在ViewStack实际弹出/替换/正常重置时发出取消信号。`tests/test_widgets_and_i18n.py`另验证PanelWidget的`on_exit`只在真正弹出时调用一次。中断摘要保留具体后缀，包括卡变更、已取消、相机占用、部分、请重扫、读取失败、文件过多、操作失败。模拟枚举结束默认返回 C1.20 实际 `0x80000030`，未知错误 `0x80000031` 拒绝扫描。测试中的 RTOS hooks 同步调用 `z52_safe_wipe_service_once()`，不仿真真实延迟。

v9的资产身份兼容由`tests.test_settings_and_card_cfg.test_native_asset_cid_policy_disables_unstable_b_slot_fallback`覆盖：A/Q保留native硬件CID策略，B/b明确返回不可用，并确认`z52_file_browse.c`与`z52_asset_svc.c`两个native回退点都调用该策略。`tests.test_ui_v4_assets`、`test_photo_lut`、`test_log_lut`、`test_shutter_sound`继续通过显式注入`read_cid`验证双卡、CID交换、恢复、导入、删除与回滚，这些注入路径不受B槽兼容策略影响。真实B槽的跨操作CID不稳定属于实机证据，QEMU无法复现硬件缓存行为。

QEMU 只验证加载路径与 UI/worker 接线：用release Loader启动，经QMP/GDB `inject_mailbox`注入v9 `WL.PATCH`，等待`status=OK`；从设定菜单验证原厂格式化在第0行，安全清卡位于第1行，进入后显示设定子页`0x2D7` 6行；`ok`触发“扫描两张卡”。无真实SD时A/B summary state均为`2=UNMOUNTED`；`safe_wipe` RAM的magic/version为`0x5a355357/9`，扫描请求会话令牌非零、worker运行后busy 0。方向键移到灰显的删除行后按OK，不产生确认动作，摘要不变。日志和截图见`build/research/safe-wipe-v9/`（脚本`qemu_check.py`、`qemu.log`）。QEMU的A/B槽没有真实SD文件系统，不将宿主`unlink`用例冒充实卡删除。

用户已确认v5实机删除成功；v6在B卡（256GB V30）只删第一项后误停；v7实机上点击删除仍立即显示“已取消”；v8改为真实面板退出回调并实际完成B卡36张JPG清理，但随后在B卡删除LUT槽位时暴露资产服务仍比对不稳定B槽CID并报“存储卡已变更”。v9将真实固件native B槽资产身份改为`mount_gen`+文件CRC/大小，A槽继续核对CID；定向45项（2跳过）、全仓285项（271通过、14跳过）、独立解包和QEMU均通过，用户写入v9后确认“现在一切正常”。长期DCF重建、重复热插拔与不同容量卡组合仍按回归清单观察。完整步骤见[安全清卡·受控上机复测](plans/safe-wipe.md#7-受控上机复测)。

## QEMU 自动化与原始启动参数

日常使用 [qemu/run_z52.sh](../qemu/run_z52.sh)（硬件差异见 [FIRMWARE_FORMAT](reference/FIRMWARE_FORMAT.md#qemu-机型适配与硬件差异)）。启动前确保无其他 QEMU 实例；仅缺副本或传 `--reset-settings` 时覆盖 `snor_run.bin`。手工启动判据：`z52_run.log` 出现 `"direct input (live view)"` 后再等约 `3.5s`。

### QMP 单客户端与事件处理

- `-qmp unix:.../qmp.sock,server,nowait` **同一时刻只服务一个 QMP 客户端**。
- 脚本已持 `Z52Qmp` 长连接时，**严禁再经 `subprocess` 调 `tools/z52_ctl.py`**（会抢占同一 socket 导致挂死），改用已有连接上的 `q.read_words()` / `q.menu_state()` / `inject_mailbox(..., qmp=q)`。
- `Z52Qmp.cmd()` 已自动过滤异步 `STOP`/`RESUME`/`SHUTDOWN` 事件包；勿在外部另写裸 socket 轮询。

### GDB RSP 内存注入会暂停 QEMU（必须 `cont` 恢复）

- `QSD1`/`QSD2` 邮箱经 GDB RSP 写入客体内存，结构见 [z52_fs.h](../runtime/services/z52_fs.h) 与 [ARCHITECTURE](ARCHITECTURE.md#状态区周围的内存)。
- **子进程输出勿用未消费的 `PIPE`**：拉起 `run_z52.sh` / QEMU 时须将 `stdout`/`stderr` 重定向到日志文件或 `DEVNULL`（`QemuSession` 已内置处理）。
- **强制规范**：GDB 写内存会隐式暂停 vCPU，完成后须经 QMP 恢复运行（`inject_mailbox(..., qmp=q)`、`vfs_stage_files(..., qmp=q)` 与独立 `z52_ctl.py` 均已自动处理；直接用 `GdbSession` 写完须调 `q.ensure_running()`）。
- **截屏差异**：`scanout-dump` 仅首帧落盘一次；多步菜单/视觉回归统一用 QMP `screendump`（`q.snap()` / `out_png=`）。

### 按状态导航和截图

[tools/qemu_harness.py](../tools/qemu_harness.py) 是 QEMU 通信与控制基础设施的唯一来源（`z52_ctl.py`、`qemu_ptp_e2e.py`、`qemu_observer_e2e.py` 均单向复用），提供 `QemuSession`（自动拉起/回收进程组）、`Z52Qmp`、`key()`、`set_mcu()`、`snap()`、`ok_and_wait_parent`、`wait_loader`、`GdbSession`/`inject_mailbox` 及 `QSD2` 构造接口。范例：

```python
from pathlib import Path
from tools.qemu_harness import RUN_DIR, QemuSession, inject_mailbox

with QemuSession(Path("build/loader_debug/eg2270_loader.bi"), log_path=RUN_DIR / "qa.log") as sess:
    q = sess.qmp
    inject_mailbox(b"Z52\\WL.PATCH", Path("build/sd_card_debug/Z52/WL.PATCH").read_bytes(), qmp=q)
    print(q.wait_loader("OK"))
    q.press_and_verify("menu", lambda: q.menu_state() is not None,
                       hold=0.45, out_png=Path("/tmp/menu.png"))
    print(q.navigate_menu([(0x01A, 9), (0x02D, None)], out_png=Path("/tmp/quality.png")))
    q.press_and_verify("left", lambda: (s := q.menu_state()) is not None
                       and s.page == 0x01A and s.row == 9, out_png=Path("/tmp/parent.png"))
    q.key("half", hold=0.50, delay=0.10)
    q.wait_liveview(mode=0)
```

| 接口 | 完成条件和边界 |
| --- | --- |
| `menu_state()`、`wait_menu_page(page)`、`wait_cursor(page, row)` | 按 `0x403E6FCC → 0x403F63A4` 读窗口栈顶（高 16 位页号，`+0x32` 与 `+0x58` 半字和为绝对行），等待接口要求连续两次一致；共享叶页用 `items_va` 区分。 |
| `navigate_menu(path)` | 从已打开的第一层逐次上下移动，允许越过隐藏行，遇越界/回绕/跨过即停；进下一层前核对当前行事件表右键 `0x2B2` 目标，末项行号可为 `None`，终点不确认。 |
| `press_and_verify(key, verify)` | 条件应从假变真；单次按键后同时验证状态与相对按键前的画面变化，绝不自动重发。 |
| `wait_screen_stable(out_png, ...)` | 默认每 `0.25s` 取样连续 3 帧 RGB 一致；支持 `verify`、`before`、`region=(x,y,w,h)`（动态颗粒/闪烁图标需避开）。 |
| `wait_liveview(mode)` | 照片 `0`、视频 `1` 或 `None`；要求显示状态 `0/1` 且 DISP Direct Input Y 地址变化两次（或传 `counter_va` 看功能帧计数）。 |

画面等待超时会落盘同名 `.timeout.png`（或 `<sock_dir>/last_timeout.png`）。遇超时先核查错误里的状态、末帧截图、`query-status` 与 Loader `probe_ticks`，区分 vCPU 暂停、漏键、重绘延迟或层级错误，**严禁盲目重试**。

## USB/PTP 调试通道（`--profile debug`）

完整架构、红线、命令清单与基准见[调试工具链](DEBUG_TOOLING.md)。无头 QEMU USB/IP 端到端回归：

```bash
PYTHONDONTWRITEBYTECODE=1 python3 tools/qemu_ptp_e2e.py       # Stage 2 USB/IP E2E
PYTHONDONTWRITEBYTECODE=1 python3 tools/qemu_observer_e2e.py  # Stage 3 观测/热探针/WP/BP/GDB E2E
```

## 复核 ROM 调用点

用 `Image` 读取 VA 并封装带可执行节的 ELF64，供 `llvm-objdump-21` 正确解析分支目标：

```python
import struct, subprocess, tempfile
from pathlib import Path
from z52patch.image import Image

image = Image(Path("local/unpacked_z52/eg2270_0120i0.bi").read_bytes()[:-2])
va, size = 0x40F4F034, 16
code = image.read(va, size)
header = struct.pack("<16sHHIQQQIHHHHHH", b"\x7fELF\x02\x01\x01" + bytes(9),
                     2, 183, 1, va, 64, 120 + size, 0, 64, 56, 1, 64, 2, 0)
segment = struct.pack("<IIQQQQQQ", 1, 5, 120, va, va, size, size, 0x1000)
section = struct.pack("<IIQQQQIIQQ", 0, 1, 6, va, 120, size, 0, 0, 4, 0)
with tempfile.NamedTemporaryFile() as f:
    Path(f.name).write_bytes(header + segment + code + bytes(64) + section)
    subprocess.run(["llvm-objdump-21", "-d", f.name], check=True)
```
