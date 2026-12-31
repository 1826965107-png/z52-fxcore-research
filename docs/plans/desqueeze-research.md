# 变形宽银幕反挤压监看与回放：离线原型记录

日期：2026-12-31　基线：`v2.0.0-fxcore`（`54915ba`）　加载器：已安装的 v2.0 `release` 加载器（未修改）

## 1. 结论

- 在现有 v2.0 常驻加载器与 `release` 80 槽表下，新增了一个**仅在选择 `desqueeze` 时编入**的可选模块；未修改原版预设、常驻 Loader 或验证过的基础功能。
- 功能覆盖**视频实时取景 + 机内 LCD 视频回放**：实时取景按倍率缩小输出窗口并在上下加黑边；MoviePlay 与全屏单图视频封面预览按所选倍率在 LCD 上还原画幅。不改变录制的 N-RAW、H.265、MP4 像素或 SAR，不实现 AF 框、触控联动。
- 宿主测试和 QEMU TCG 模拟器已验证 16:9 视频取景的七档倍率与关闭恢复；隔离放宽模型验证了 H.265 3:2 OpenGate + 1.50× 的取景几何；宿主行为测试验证了 16:9 / 3:2 片段的 MoviePlay 与封面回放矩形。最终含回放的回放仲裁补丁已通过 QEMU 运行时注册探针，随后最小候选获得用户实机正向反馈。
- 另构建了只含 `gate,h265_opengate,nraw_opengate,desqueeze` 的最小上机候选（`5954ded7…`），已通过清单/CRC/Pure-RO 配对和 QEMU 回调注册探针。它的实时取景几何来自同一套已测试代码，但最终最小候选自身的实时取景冒烟因 TCG 基线超时未取得正向结果；因此它只是范围更窄的**可恢复实机试验候选**，不是已通过完整模拟验收的成品固件。
- 用户已在 Z5 II 实机装入该最小候选并反馈：反挤压宽幅、普通 16:9 取景与回放均正常。同时确认当前实现的一项行为边界：开启倍率后，卡中此前拍摄的普通视频回放时也会按当前倍率显示，因为倍率只是会话内显示状态，录制文件没有保存“本片是否用反挤压监看”的关联。

## 2. 实现

- 文件：`features/display/desqueeze/{feature.py,desqueeze.c,geometry.h}`、`firmware/z52_c120/z52_dsq_window.h`、`tests/test_desqueeze.py`。
- 倍数：关闭、1.25×、1.30×、1.33×、1.50×、1.60×、1.80×、2.00×。`SettingSpec.storage="session"`，掉电即回关闭，不写 SNOR 或 SD 卡。
- 菜单：`视频拍摄菜单 → 变形镜头还原`；英文 `Anamorphic view`；简体标题使用机内字库已有字形“变形镜头还原”。
- 只复用现有加载器槽：
  - `lv_window_0..3` 的 `before` 记录原厂最终 `dev/aspect`；`after` 在 `fw_lv_window` 返回后校验并改写 `rect.y0/y1`。与 N-RAW、H.265 OpenGate 的窗口回调同槽、按优先级串联。
  - `lv_mask_0..1` 的 `before` 在期望倍率变化时置位原厂刷新标记，沿用 OpenGate 的重算机制。
- 回放：扩展 `runtime/drivers/z52_mp_disp.{c,h}`，增加 `z52_mp_disp_set_desqueeze()` / `z52_mp_disp_clear_desqueeze()` 和只读倍率回调。
  - `desqueeze` 选择非零倍率时注册回调、关闭时清除；状态新增 `mp_ready`，不新增 Loader 槽位。
  - `z52_mp_disp` 状态结构 64 B → 128 B（`MP_DISP_RAM_BYTES=128`），测试预留同步扩大；仍为 Pure-RO 代码，状态位于 BuildPlan 分配的 RAM。
  - MoviePlay Task 1/2 在 16:9 基准（576 行）或 3:2 OpenGate 基准（680 行）上按倍率计算居中偶数高度；单图解码 Worker 对 1024×682 LCD 的全屏视频封面按 16:9 基准 576 行或 3:2 基准 682 行计算居中高度。EVF/HDMI 不匹配 LCD 尺寸守卫，保持原厂。
- 几何：仅当返回矩形精确匹配 C1.20 原厂窗口表（LCD dev 0、EVF dev 1、小视野 EVF dev 2；16:9 或 3:2）时生效。水平边界不变；高度取最近偶数行，`y0` 对齐偶数行，中心误差不超过一行。外部输出 dev 3..11 与未知尺寸一律原样放行。
- 安全边界：仅视频模式且非回放时请求生效；录制中拒绝修改倍率；照片模式恢复状态为 0 且不再改写矩形；状态每次运行清零。

## 3. 构建留痕

使用工作区校验过的 C1.20 原厂组件与 Clang 21.1.8；先按 `release` 重建 Loader 清单（仅用于配对校验，未生成或刷写新 Loader `.bin`），确认 `loader_id` 与已安装的 v2.0 加载器一致；随后用该清单构建动态补丁：

| 构建 | 特性 | WL.PATCH 大小 | SHA-256 | CRC32 | code/data/bss |
| --- | --- | ---: | --- | --- | --- |
| 对照 `control` | v2.0 `full` | 685,624 B | `101c12acac85fb12101b7a44709590d00ee56c05382142752de4979b71ad25e5` | `0xd6f36fc4` | 685,560 / 0 / 0 |
| 单功能 `single` | `desqueeze`（含 gate、mp_disp 等依赖） | 76,128 B | `afe8cb0db52778759b4ec1411a68f8ff515006ce6904ad57433ef852295c85b0` | `0xcd292f3b` | 76,064 / 0 / 0 |
| 最小上机候选 `minimal` | `gate,h265_opengate,nraw_opengate,desqueeze` | 159,824 B | `5954ded787a7e1ee4a48712925901464b1533c64be761f60c460a99678b90594` | `0x9b3feab3` | 159,760 / 0 / 0 |
| 全功能实验 `full` | v2.0 `full` + `desqueeze` | 691,568 B | `2c7660003c09d1b938a4af1ee3e7d3ab288d4690b21844ed1e51be52b7146fca` | `0xb708e5ae` | 691,504 / 0 / 0 |

- 对照补丁 SHA-256 与已安装的 v2.0 `Z52/WL.PATCH` 完全一致，证明本地构建环境与原版配对。
- `minimal` 的清单 SHA-256 为 `6f28fc55179bd1bb2e59a108c8b7eb6b758d2b62ddebca9ccf58bc1bf5a382a6`；`resolved_features` 仅为 `gate,nraw_opengate,h265_opengate,desqueeze`，不编入 LUT、AF、预拍等其他功能，降低实机试验的变量数。其归档位于 `build/research/minimal/`，补丁文件名带 `.DO_NOT_FLASH`。
- 用户要求把 SD 卡中的原全功能备份（`101c12ac…`）与反挤压合并后，使用原厂底包及完整功能集 `gate,log,false_color,log_lut,ui_zh,shutter_sound,photo_lut,photo_fx,live_photo,nraw_opengate,h265_opengate,h265_bitrate,raw_precapture,pcnnp_af,desqueeze` 在独立 `build/merged-full` 重新构建。结果与最终全功能实验版逐字节一致：691,568 B、SHA-256 `2c766000…`、CRC32 `0xb708e5ae`；清单 SHA-256 `d52a04a4ca32ce4342b202e0108c50fc7812b26cea748fc8fde0b0b467429f97`。该合并产物归档于 `build/research/merged-full/`，并纳入 `pairing_merged-full.log` 的 Loader/CRC/Pure-RO 检查。
- 全功能实验补丁比对照多 5,944 B，`pairing` 校验 ABI=3、`loader_id` 与已安装版本一致、Loader 槽位与符号一致；`z52_wl_entry.c` 表明 10 个既有功能注册保持存在，反挤压只挂在既有 `lv_window`/`lv_mask` 槽的并列回调上，回放只扩展已有 `mp_disp` 的三个 RAM 回调槽，没有新增常驻槽位。
- `Z52_RAM_DESQUEEZE` 只分配 64 B；`z52_mp_disp` 预留 64 B → 128 B；`desqueeze.c` 对未知原厂矩形拒绝修改并记录已处理，避免进入“请求已处理但 applied 未更新”的刷新循环。
- 最终构建哈希见上表；`data=0 B, bss=0 B`，对照 SHA-256 与已安装 v2.0 补丁一致。补丁均以 `.DO_NOT_FLASH` 保存，未写入 SD 卡。

## 4. 验证

### 宿主

- `python3 -B tools/selftest.py`：37 个模块共 281 项，267 通过、14 项跳过，含 AArch64 编译链接、Pure-RO 与文档检查。
- 新增 `tests/test_desqueeze.py` 3 项通过：可选模块声明与槽数、全部倍率在 LCD/EVF 标准/小视野/3:2/16:9 下的几何和边界保护、C1.20 ROM 两套原厂表（`0x448971B8` 与 `0x44897398`）及输出 9 相似表核对。
- 扩展 `tests/test_mp_disp.py` 宿主行为测试：验证 MoviePlay 16:9 片段 1.50× 为 `1024×384 @ y=148..532`、3:2 片段为 `1024×454 @ y=112..566`；封面预览 16:9 为 `1024×384 @ y=148..532`、3:2 为 `1024×454 @ y=114..568`；验证关闭倍率后可恢复原版 16:9/3:2 窗口，EVF 保持未改。保留原有 H.265/N-RAW owner、NCTG、LUT 与 P-PB-01 测试。
- 为容纳新增页面，`tests/test_widgets_and_i18n.py` 的菜单总数由 12 改为“原 12 项 + desqueeze 共 13 项”，仍保留原有页面约束检查；`mp_disp` RAM 预留相关 4 处测试改为 128 B。

### QEMU TCG（独立显示偏移实验版）

原版模拟器把 Direct Input 固定画在左上角，无法检验上下偏移；`tools/research/qemu_disp_origin.py` 在独立 `build/disp-origin` 副本的 scanout 中使用 DISP `+0x800` 的位置寄存器，未写入任何倍率或菜单判断。保留未改模拟器对照（`reference01.log`）。

`desqueeze_smoke.py` 在回放改动前的全功能实验补丁（`ad400ba9…`）上取得自动验收 PASS（`build/research/run-smoke.log`；旧构建的同项记录保留于 `run03_smoke.log`）：

| 步骤 | 状态 `[selected, applied, ...]` | DISP1 `+0x208` | DISP1 `+0x800` | 结果 |
| --- | --- | --- | --- | --- |
| 视频 16:9 基线 | `[0, 0, ...]`，updates=0 | `0x2400400`（1024×576） | `0x360000`（y=54） | 原版 |
| 选择 1.50× | `[4, 4, ...]`，updates=2，refreshes=1 | `0x1800400`（1024×384） | `0x960000`（y=150） | 等比无拉伸地恢复 2.667:1 画幅 |
| 选择 2.00× | `[7, 7, ...]`，updates=4，refreshes=3 | `0x1200400`（1024×288） | `0xc60000`（y=198） | 恢复 3.556:1 画幅 |
| 选择关闭 | `[0, 0, ...]`，updates=4，refreshes=4 | `0x2400400`（1024×576） | `0x360000`（y=54） | 恢复原版 16:9 窗口 |

1.50× 时连续采样 Direct Input Y 地址出现多个不同值，证明画面持续更新；`run-smoke/x150.png`、`x200.png`、`off.png` 与寄存器一致。

`desqueeze_matrix.py` 把 `geometry.h` 编译成独立的宿主预测程序 `dsq_oracle.c`，再将全部 7 档倍率在 QEMU 中逐一选择并比对 `state.last_shown`、DISP1 `+0x208`、`+0x800` 与 `rejected` 计数。该矩阵运行在回放改动前的全功能实验补丁（`ad400ba9…`）上得到 `PASS matrix: 7/7 ratios matched host oracle`（`build/research/matrix.log`、`build/research/matrix/`）；回放改动未改 `lv_window/lv_mask` 与 `geometry.h`，最终全功能补丁通过完整宿主回归。

| 倍率 | 预测/实际高度 | 预测/实际 y0 | QEMU `+0x208` | QEMU `+0x800` | 结果 |
| ---: | ---: | ---: | --- | --- | --- |
| 1.25× | 460 | 112 | `0x1cc0400` | `0x700000` | 一致 |
| 1.30× | 444 | 120 | `0x1bc0400` | `0x780000` | 一致 |
| 1.33× | 434 | 124 | `0x1b20400` | `0x7c0000` | 一致 |
| 1.50× | 384 | 150 | `0x1800400` | `0x960000` | 一致 |
| 1.60× | 360 | 162 | `0x1680400` | `0xa20000` | 一致 |
| 1.80× | 320 | 182 | `0x1400400` | `0xb60000` | 一致 |
| 2.00× | 288 | 198 | `0x1200400` | `0xc60000` | 一致 |
| 关闭 | 576 | 54 | `0x2400400` | `0x360000` | 恢复原版 |

测试期间观察到 TCG 在长等待、不停切换拨杆或相机空闲时会出现自动关机/模式切换超时；矩阵脚本通过每次只切一次拨杆、必要时轻按半按唤醒、并避免在切换未完成时再切回照片来稳定完成。矩阵通过的 `qemu.log` 与截图保存在 `build/research/matrix/`。最终回放版补丁构建后，重新运行实时取景冒烟时 TCG 多次停在拨杆切视频前，同一环境用旧补丁对照也出现相同超时，因此未据此判定回放改动回归；改由宿主全量回归与 QEMU 运行时注册探针覆盖。

`desqueeze_register_probe.py` 在最终补丁 `2c766000…` 上 `PASS register`（`build/research/register-probe.log`）：

- 选择 1.50× 前 `mp_disp` 的 `desq_fn=0`；选择后 `desq_fn=0x4097ce70`（有效回调），反挤压状态 `selected=4, mp_ready=1`。
- MoviePlay Task 1/2 与单图解码入口三个指针在操作前后均保持为 `mp_disp` 调度器（`0x40918bb0 / 0x40918dc0 / 0x40918eb0`，不是原厂入口），证明运行时注册成功且未抢占已有 owner。回放矩形计算本身由宿主 C 行为测试覆盖。

### 最小上机候选专项验证

- 最终 `tools/research/verify_pairing.py` 同时校验 `control`、`single`、`minimal`、`full`，全部通过 Loader 清单配对、CRC 与 Pure-RO 布局；日志为 `build/research/pairing_minimal.log`。
- 在工作区更新后的 `desqueeze_register_probe.py` 上对 `minimal` 选择视频菜单第 12 行（1.50×）得到 `PASS register`（`build/research/register-probe-minimal.log`）：
  - 操作前 `mp_disp` 三个入口已是本补丁调度器：`0x40910f70`（`z52_mp_disp_task1_dispatch`）、`0x40911180`（`task2`）、`0x40911270`（`pb_dec`）；操作后三个值保持不变。
  - `desq_fn` 从 `0` 变为 `0x40920540`（清单符号为 `z52_dsq_playback_ratio`），反挤压状态为 `selected=4, applied=0, mp_ready=1`，说明回调注册成功且没有抢占其他回放 owner。`applied=0` 是因为探针在菜单界面内采样，此探针不验证退出菜单后的实时取景几何。
  - 菜单截图为 `build/research/minimal/register-row.png`、`register-choice.png`；归档补丁与 `patch_manifest.json`、`z52_wl_entry.c` 同目录。
- 另尝试用 `desqueeze_smoke.py --row 12` 对 `minimal` 在 `build/disp-origin` 上验证实时取景。TCG 在进入视频基线前超时，`build/research/smoke-minimal.log` 报 `baseline timeout`，`minimal-smoke/qemu.log` 可见在反复半按输入下仍停留在小尺寸叠加 UI，未得到反挤压几何结果。这与之前全功能补丁在相同 TCG 环境卡在进入视频取景的现象一致，但不计为正向验证。

`desqueeze_probe.py` 的补充结果（`build/research/probe150.log`、`probe_off2.log`）：

- 1.50× 后切照片模式，`applied` 立刻归零；TCG 约 5 秒后 Direct Input 恢复为照片全幅 `1024×682`、`y=0`（`0x2aa0400`、`0x0`）。从选倍率到切回视频耗时受 TCG 速度影响，帧地址循环需数秒才恢复。
- 选择关闭后，视频窗口在下一阶段即回到原版 `1024×576`、`y=54`。
- TCG 下 `wait_liveview` 依赖连续两次 Direct Input Y 地址变化，长时间菜单操作或切模式会偶发超时；原版对照 `reference01.log` 在照片切回视频时也出现同类超时，`probe*.log` 的逐秒寄存器/截图采集用于区分真实显示状态与探针时序。

### OpenGate 叠加

- 单独开 H.265 3:2 OpenGate 后读取到 `1024×682`、`y=0`（`0x2aa0400`、`0x0`），模拟器在该阶段可用。
- 叠加测试在标准 47cfbed 模拟器中触发 `Z63 BLK-FAM unmodeled write addr=0x015432004 value=0x101 -- stopping`，进程停机。原因是 video engine 1543 的 retained-start 模型只接受未变化的视频程序，而 OpenGate 需要替换视频程序；把 OpenGate 设置持久化到模拟 SNOR 后重启仍在视频启动重配处被拒绝。
- 为分离“显示几何是否正确”和“编码器/RAW 传输是否被完整建模”，在独立输出 `build/disp-origin-og` 构建测试变体（`qemu_disp_origin.py --test-replan-1543`，环境 `Z52_TEST_ALLOW_VIDEO_REPLAN=1`）：只放宽 engine1543 对 `j=1, mode=1, value=0x101` 的新视频程序启动，并跳过该路径的 NV16 捕获尝试，其他模型保持原样。**这不是对真实编码器的建模，也不产生 OpenGate 成片证据。**
- 使用该变体运行 `desqueeze_opengate_probe.py` 成功（`build/research/opengate-probe-og.log`、`opengate-probe-og/opengate-150.png`）：

| 阶段 | 状态 `[selected, applied, dev, aspect, ...]` | Direct Input `+0x208` | `+0x800` | 说明 |
| --- | --- | --- | --- | --- |
| OpenGate 前 16:9 + 1.50× | `[4, 4, ..., aspect=1, updates=2]` | `0x1800400`（1024×384） | `0x960000`（y=150） | 与原版 16:9 路径一致 |
| 开启 H.265 OpenGate 后 | `[4, 4, dev=0, aspect=0, updates=5]` | `0x1c60400`（1024×454） | `0x720000`（y=114） | `last_native=0x02aa0000`（0..682），`last_shown=0x02380072`（114..568）；与宿主预测一致 |

  QEMU 日志中 `Z9_ENGINE1543_CONTROL base=0x15432000 value=0x101 active=1` 反复被接受，未再停在上报处；这证明**反挤压钩子能把 OpenGate 的 3:2 原厂窗口进一步按 1.50× 重整为 1024×454、顶部 114**，但 OpenGate 的编码、RAW 传输、录像文件和实机显示仍需真实固件/硬件验证。

### 机内 LCD 回放实现验证

- **MoviePlay（视频播放）**：宿主 `z52_mp_disp` 真实函数通过模拟 ROM 回调测试，普通 16:9 片段在 1.50× 下 LCD 矩形为 `1024×384 @ y=148..532`，3:2 OpenGate 片段为 `1024×454 @ y=112..566`；2.00× 对应 `1024×288 @ y=196..484` 与 `1024×340 @ y=170..510`。
- **单图视频封面预览**：1.50× 下普通 16:9 片段为 `1024×384 @ y=148..532`，3:2 OpenGate 片段为 `1024×454 @ y=114..568`；概览/直方图子视口在倍率开启时不做反挤压改写。
- **关闭与回退**：选择关闭调用 `z52_mp_disp_clear_desqueeze()`，清除 `desq_fn` 与 latched 中倍率位；当没有其他 owner 时恢复原厂回调，存在 OpenGate 等 owner 时由它们继续使用 3:2 路径。未知窗口尺寸绝不改写。
- **未闭环**：标准 QEMU 分支未做真实 MoviePlay 解码帧的端到端屏幕像素比对；用户实机反馈已确认基本观感，但自动化像素差异、边界条件与长时间稳定性仍未量化。EVF/HDMI 不应用反挤压。

### 实机反馈（用户执行）

- 使用最小候选 `5954ded7…` 在真机验证后，用户报告：反挤压宽幅显示、普通 16:9 与机内回放能够正常还原。该结果来自用户实机操作，补足离线几何验证，但不等同于自动化像素、长时间稳定性或录像文件输出验收。
- 将 `merged-full`（全功能备份加 `desqueeze`，SHA-256 `2c766000…`）写入同一张 SD 卡后，用户再次实机反馈“合并版也一切正常”。这确认合并产物能够加载并与全功能集合共存，未观察到反挤压与原有 Log/LUT、OpenGate 等模块冲突；反馈未包含每个全功能项的逐项日志，因此不替代各项详细验收或长时间稳定性测试。
- **已确认的缺陷/限制**：倍率开启后，此前拍摄且未使用变形镜头的普通视频在回放时也会套用当前反挤压比例。原因是 `z52_dsq_playback_ratio()` 只查询当前会话倍率，不拥有每段视频的拍摄时倍率。关闭反挤压即可恢复正常回放；要自动区分旧片与本次拍摄片，需要后续增加按文件关联的拍摄标记。

### TCG 稳定性结论

- 当前 QEMU TCG 对宿主负载敏感：相同脚本曾出现启动阶段自动关机、拨杆切视频超过 35 秒、无输入等待期间相机自动休眠等现象。把单次拨杆、定时半按唤醒、避免过密刷新输出和重试策略写入脚本后，最终 `desqueeze_matrix.py` 7/7 通过、`desqueeze_smoke.py` 通过。
- 这属于模拟器实时性和主机负载问题，不是反挤压模块的代码路径；但测试重现性仍依赖机器负载，正式验证应优先在空闲环境或更快的模拟器/实机上执行。
- 最小候选构建后的 `smoke-minimal.log` 再次出现基线阶段超时。因此不能把最小候选表述为“实时取景已在最终补丁上端到端通过模拟”；目前的正向证据来自同一实时取景代码在回放改动前全功能补丁上的七档矩阵与冒烟、最终代码的完整宿主回归，以及最终最小候选上的配对与回放回调注册。

### 模式与联动边界

- **照片模式**：`probe150.log` 验证 1.50× 下切照片后 `applied` 立即归零，Direct Input 最终恢复 1024×682、y=0；代码路径在照片模式不改写矩形。最终修复只动了未知矩形的拒绝记录分支，未改动该照片路径。
- **AF 框 / 触摸 / 导航 / 对焦辅助**：未实现坐标同步，也未在模拟器中通过真实对焦流程验证；当前只对显示窗口几何负责。
- **录像起停 / EVF / HDMI**：倍率选择在检测到录像状态时返回拒绝；录像进行中取景窗口的持续性与编码输出未测；EVF 与 HDMI 保持原厂几何，未做实机确认。

## 5. 风险与后续

- **最小候选与全功能合并版均已有用户实机正向反馈，但并非全面验收**。`.DO_NOT_FLASH` 是刻意保留的警示，不应作为正式固件分发。若继续试更强功能，应先备份当前 SD 卡 `Z52/WL.PATCH`；一旦相机异常、无法回放或取景行为不对，关机并恢复原补丁。目前已知边界包括：旧普通视频在倍率开启时也会被反挤压回放；AF 框、触控、放大导航、EVF/HDMI、长期稳定性及录像输出仍未验收。
- **坐标联动未实现**：仅改显示窗口，AF 对焦框、触摸位置、对焦点、导航缩略图仍按原尺寸计算；若直接带 AF 框监看可能错位，需参考 Z6III 方案逐个映射并验证。
- **回放边界**：机内 LCD 的 MoviePlay 与全屏视频封面已实现反挤压几何，但 EVF/HDMI、子视口、外部软件不自动还原；录像文件保持挤压比例，MP4 SAR/代理、N-RAW 与 H.265 文件内容未被修改。真实播放像素表现与长时间稳定性仍需实机确认。
- **视频模式限制**：回放倍率回调只在视频档生效，避免在照片档回放实况照片时误套反挤压；若在照片档进入视频回放，切回视频档即可应用。
- **模式边界**：录像中禁止选倍率，但录像开始/停止时窗口重算和码流是否受影响尚未验证；N-RAW 与 H.265 OpenGate 叠加需修补模拟器或实机验证；EVF、HDMI、高温/长时间运行未测。
- **持久化**：当前采用会话内设置，避免未经实机验证就占用持久化位；确认稳定后再评估菜单样式、持久化和热键。
