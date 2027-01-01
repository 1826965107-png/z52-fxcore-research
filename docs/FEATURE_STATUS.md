# Z5 II C1.20 功能清单与路线图

本页是功能状态的唯一事实源。版本详情见 [CHANGELOG](CHANGELOG.md)，实现与命令见各专题。

状态说明：**通过**表示已在该环境验证；**—**表示不适用。QEMU 使用 SD 桩、JPEG 桩和 TCG 计时，无法替代实机写卡、成片与性能。

## 一、已实现功能

以下模块均在 `full` 预设中（`ui_zh` 改写原厂只读表，仅静态构建；仅 `ptp_debug` / `observer` 为 `--profile debug` 专属）。

| 模块 | 功能简介 | 宿主 | QEMU | 实机 | 专题 |
| --- | --- | :---: | :---: | :---: | --- |
| 常驻 Loader（FXCore / ABI v3） | 刷一次的常驻加载器（冻结 ABI v3、`release\|debug` 隔离、128 槽单入口、`sd_mount_state` 挂载追踪与零盲等就绪边缘触发、256 KiB 分块 + 8-bit 查表 CRC32），异常 100% 透传原厂 | 通过 | 通过 | 通过（Nikon Z5 II C1.20 `debug` 档零盲等加载与免写 `WL.LOG` 已实机验证，新 `loader_id` 须重刷匹配 `.bi`，见 [CHANGELOG](CHANGELOG.md#当前版本)） | [架构](ARCHITECTURE.md#挂点与加载) |
| `gate` | 开机门控、暖唤醒清零、SNOR 持久化、版本页 `0x2ED` 与取景管线仲裁 | 通过 | 通过 | 通过 | [架构](ARCHITECTURE.md#状态-ram) |
| `ui_zh` | 简体中文界面与英文 ASCII 字库修正（仅静态构建） | 通过 | 通过 | 通过 | [菜单](reference/UI_MENU.md#中日文界面下的双语-utf-8mode4与按脚本字库绑定) |
| `log` | Multi-Log 录制曲线（N-Log / S-Log3 / Log3G10，40 色色卡 ΔE00 校准） | 通过 | 通过 | 通过 | [ISP](reference/ISP_COLOR.md#视频录制曲线) |
| `log_lut` | 16 槽视频监看 LUT（二合一面板：选择 / 子目录管理，`01: Rec.709` 硬件 DISP；`02..16` 机内 `.cube` 烘焙 `.ZVL` v3 17³ NEON 3D LUT，支持视频档下 Log 片段 MoviePlay 与单图封面预览套用且严格豁免实况/静照/SDR/HLG，双卡身份验证恢复与预校验防污染） | 通过 | 通过（C7 二合一面板、选择/管理 4 层导航与中英文巡检） | 通过（底核监看及视频档 Log 回放/封面 3D LUT 与实况/SDR/静照豁免已实机验证；C7 二合一面板与双卡恢复宿主/QEMU 已验，待 G2 实机确认） | [ISP](reference/ISP_COLOR.md#视频监看) |
| `photo_lut` | 16 槽照片 2A LUT（三合一面板：选择 / 四档暂存强度 / 子目录管理，LV/Still 单锁与已提交/预览物理隔离，原生 Neutral Stage-0 注入 + HUD `[PC] LUT`） | 通过 | 通过（C6 三合一面板、暂存编辑取消零写/单次提交、草稿态 `half+full` 静照零污染、4 层导入往返与中英文截图） | 通过（底核调色已验；C6 三合一面板与单锁隔离宿主/QEMU 已验，待 G2 实机确认） | [ISP](reference/ISP_COLOR.md#照片预览) |
| `photo_fx` | 白/黑柔光（方案 B 各向同性分辨率自适应匹配 + `patch_ext` 12 KiB 滑窗零栈压）与 Fuji 400 / HP5 颗粒（实时取景 + 单拍 JPEG，HSFC+ C15/C30 自动旁路） | 通过 | 通过（P0/P1 基底已验，方案 B 增量直验实机） | 通过（含 C15/C30 旁路及 `0xda08200f` 方案 B 柔光实机验证） | [ISP](reference/ISP_COLOR.md#伪色与-jpeg) |
| `live_photo` | 连续实况照片（EXPEED 7 Wave5 1280×852 @ 20 Mbps 硬件 HEVC 滚环 + 48 kHz 立体声录音/热唤醒自愈 + Nikon 兼容容器 Apple `lpcm` / Android `mp4a` AAC-LC 双格式混流、原厂 `mvhd.timescale=30000` + CFR `count%3==1` 裁 1 帧护栏与音频截齐 `<= 视频时长` + 真实 4:2:2 预览图 `udta/NCDT` + 流水线双线程采集/写卡解耦 + 槽 46 `500 ms` 冷却/短预录弹性后录 + 槽 53 UV 全零暖机帧过滤防首帧绿屏 + 录音期间自动安全静默电子快门防 `SHTSND` 死锁 + 原厂 4 态开关子面板 + `DCIM/100LIVE_/` 冷启剔除/隐藏与多轮游标回放删图实时同步 + Stage 3B 单图回放 `◎ LIVE` 独立槽 2 徽标 + Stage 3C `REC` 键借壳原厂 MoviePlay `0x05CD` 有声回放，支持 Apple `LIVE####.MOV` 与纯 Android `LVP_####.JPG` Tail-View `+0x10/+0x18` 全路径，经 `z52_mp_disp` 支持 LCD `1024×680` 3:2 满屏回放，EVF/HDMI 透传原厂） | 通过 | 部分通过（PB `.data` 挂点、`REC` 位 `0x0A0341E9ED`、原厂 4 态开关与灰显跳过/防误触退出均已验，无真卡写盘/成片） | 通过（Nikon Z5 II C1.20 `debug` 实机验证：冷启半按不花屏、退菜单/冷启首张无绿屏且时长正常、连续成片零错、Apple+Android 有声回放 + LCD `1024×680` 3:2 满屏零 EOF 卡死 `P-PB-02`、回放删图多轮清理至 `DCIM/100LIVE_/` 零残留、电子快门 `SHTSND` 录音态不死锁且关实况即恢复） | [架构](ARCHITECTURE.md#模块入口) |
| `false_color` | ARRI IRE / SmallHD IRE 实时取景伪色（60 FPS） | 通过 | 通过 | 通过 | [ISP](reference/ISP_COLOR.md#伪色与-jpeg) |
| `shutter_sound` | 16 槽自定义快门音（4 行面板：`当前音效` / 3 档 `音量` / `机械快门发声` / `管理音效`；3 组 0 正弦物理建模内置预置 `Leica M`/`Mech DSLR`/`Film Click` + 13 槽机内 `.wav` 转 `.ZSM` 开放至 **1.0 s** `192,000 B` PCM，经共享暂存池 `224 KiB` 分片隔离；纯定点 DSP v2 含 250 Hz HPF 去直偏 + Peak `-6 dBFS`/RMS `-16 dBFS` 双限与软拐点限幅 + 下采样抗混叠 + 大元数据块流式跳过 + 旧 `.ZSM` 自动 `-6 dB` 衰减；慢门后帘 `table_F1F0[0]` 清零防截断 + 槽 2 静音兜底；3 档音量 `{2, 4, 5}` 与机械快门开关零 SNOR 存双副本 SD `CFG0/1.BIN`，静音与录音态自动旁路防 `SHTSND` 死锁） | 通过 | 通过（4 行中英面板、音量/机械开关联动、LiveView 机械/EFCS/电子门控、1.0 s `S04.ZSM` 及槽 2 `64 B` 静音跳过已验） | 通过（Nikon Z5 II C1.20 实机全链已验：1.0 s 级 `AWM.wav`/`manbo` 防炸 DSP 清晰不破音、慢门后帘不再截断完整播完、3 档音量 `{2, 4, 5}` 与机械快门发声开关生效、3 组物理建模内置预置响度与区分度自然，静音/录音旁路正常） | [PITFALLS](PITFALLS.md#p-aud-02-自定义快门音破音与慢门后帘截断) |
| `nraw_opengate` | FX 4K/6K 16:9 与 3:2 OpenGate N-RAW、4 档码率、兼容保存、MP4 代理 SAR，及经 `z52_mp_disp` 实现的 3:2 片段 LCD 满屏 MoviePlay（`1024×680`）与单图封面预览（`1024×682` 及概览/直方图子视口，EVF/HDMI/16:9 透传原厂） | 通过 | 通过 | 通过（含 3:2 N-RAW `.NEV`/`.MP4` 代理 LCD 满屏回放与封面预览实机验证） | [传感器](reference/SENSOR_VIDEO.md) |
| `h265_opengate` | FX H.265 8/10-bit `3840×2560` 3:2 OpenGate（24/25/30p，Pool 0x50 4 槽环 + NCTG 0x101 + 槽 18 6K 过采样待机 3:2 预览；经 `z52_mp_disp` 支持 0 新增槽位 LCD `1024×680` 3:2 满屏 MoviePlay 与 `1024×682` 单图封面预览，EVF/HDMI 与 16:9 片段保持原厂） | 通过 | — | 部分通过（FX 10-bit 30p `3840×2560` 实录成片与 `NCTG[0x0101]`、无闪屏 3:2 待机预览、LCD 3:2 满屏 MoviePlay 与单图封面预览及与 `live_photo` 双向切换共存已实机验证；8-bit / 24p / 25p / DX 自动拦截待实机复核） | [传感器](reference/SENSOR_VIDEO.md#h265-32-opengate) |
| `h265_bitrate` | 视频品质 (H.265) 5 档码率缩放（`PanelWidget` 5 格原生 OpenVG 指示条：`最低 20% / 低 30% / 基本 45% / 中 60% / 正常 100%`），复用冻结槽 77（`hv_rate_0..3`，`priority=40`，0 新增常驻槽位），覆盖 8/10-bit 4K（含 16:9 与 3:2 OpenGate）及 FHD，严格豁免 H.264、8K 与回放（`LV_MODE == 11`），零 SNOR 双副本 SD `CFG0/1.BIN`（`0x0B01`）持久化 | 通过 | 通过（中英文视频菜单 `0x105` 行 15、5 格 OpenVG 指示条浏览/编辑态、暂存提交与 QSD2 会话保持已验，无真卡写盘/实录） | 部分通过（Nikon Z5 II C1.20 实机已验 10-bit 4K30p 16:9 & 3:2 OpenGate `100%/60%/45%/20%`、DX 4K60p `45%` 正常长 GOP/HEVC Level 自动降级及冷启双副本 `CFG0/1.BIN` 自动恢复，全程 `Blackbox = 0`；5 格指示条 UI 及 DX 4K60p `60%` 保护计时待实机复核） | [传感器](reference/SENSOR_VIDEO.md#h265-自定义码率) |
| `raw_precapture` | C15/C30 零重压缩 HE RAW 预拍，联动原生画质、释放模式与 d3 | 通过 | 通过（无写卡） | 通过 | [静照](reference/STILL_CAPTURE.md) |
| LiveView HUD | OpenGate 原生图标与槽 43 公共 PNG 服务（曲线名、`(FC)`/`(LUT)`、`[PC] LUT`） | 通过 | 通过 | 通过 | [菜单](reference/UI_MENU.md#liveview-hud-与原生菜单解锁隐藏开发指南可复用接口) |
| `pcnnp_af` | 动物及车辆 XM6 灵敏度选择条（含 `.data.external.clone` 同步与暖唤醒自认领）与 Phase-2 IPU 门控 NPU 热加载：5 行根面板（`灵敏度` / `启用自定义模型` / `加载SD模型` / `模型槽位` / `全部还原内置`）、**零 SNOR 占用**（全配置与 10 槽 128-bit SD CID + 预期载荷 CRC32 索引落盘至双副本 `Z52/LIB/PCNNP{0,1}.BIN`，总开关统一控制即刻启用/回退原厂与开机自动恢复，关态保留记忆且手选模型自动联动开启）、统一 `IMPORT\PCNNP` 多后缀浏览（`.pcn`/`.bin`）、全 10 槽含 Z8M1 跨机型 `tag` 与 Z8 Bird 744 映射、同槽覆盖 `0x021` 确认弹窗、校验失败 `InfoViewer` 详情页、独立 10 槽查看与单槽确认还原、Clean-Room IPU 骨架+FP16 校验、1,520 KiB 共享暂存池、闭门 64-bit Normal-NC 写入/回读与按槽热拔卡保守自动回滚/`FAULT_ISOLATED` | 通过 | 通过（单入口 `AI识别增强`：0-槽 `ipu_service` 包装、NaN FP16 精确偏移拦截、Z8M1 `slot=4,tag=754 -> Slot 9` 闭门 NC 写入/CRC32 回读与 `内置默认` 闭门 ROM 回滚全链已验） | 通过（Nikon Z5 II C1.20 实机全链已验：XM6 阈值/暖唤醒、`IMPORT\PCNNP` `.pcn`/`.bin` 读取、`PCNNP700`/`740`/`750_CAL`/`744_V4`/`754` 5 槽同时在线与 NPU 零丢作业推理、双副本 `PCNNP{0,1}.BIN` 零 SNOR 持久化、暖待机认领与拔电池断电冷启 5 槽+`高敏` 自动全量恢复、总开关原地秒切回退/热恢复与 `高敏/5槽` 短标、关态冷启保留 `已记忆5`、热拔 A 卡回退与重插免重启重选，全程 `Blackbox = 0`） | [验证步骤](TESTING.md#pcnnp-af) |
| `ptp_debug` (`debug`) | FXP2 USB/PTP 调试、`VBAR_EL1` 兜底/黑匣子、日志流、3 核 HW WP/BP、2×256 KiB 异步 SD I/O、`disp` 只读显示诊断、`screenshot` V1（LCD 静态菜单 PNG 与 SD 槽互斥）、`rtos` 白名单诊断、`shell` 与 GDB RSP | 通过 | 通过（含 `--usbip` 中英文菜单 `screenshot` V1 与 QMP `screendump` 100% 像素一致、暂存槽互斥及 `rtos` 白名单回归） | 部分通过（`--wpd` `shell`/GDB/8 MiB 吞吐、热拔卡 FXP2 熔断，及 `G1` 实机 `disp`、6 项 `rtos` 白名单自动复锁、`screenshot` V1 静态菜单 5 连拍 `P-DBG-04` 已验；录像态写拒绝与无 `WL.DBG` 130 操作码透传留 `G2` 复核） | [调试工具链](DEBUG_TOOLING.md) |
| `observer` (`debug`) | EventTrace 事件追踪、LiveView NV12 ROI FrameSample 与 16 路运行时热探针 | 通过 | 通过 | 通过（FXCore 重构后实机全通零故障） | [调试工具链](DEBUG_TOOLING.md) |

| `safe_wipe` | 安全清卡 v9：设定菜单“格式化存储卡”下方第1行六行面板；仅处理`DCIM`白名单媒体；每卡384KiB冻结预览，整批复扫后按清单直接`fw_fs_unlink`并最终复扫。删除循环不读CID、硬件显示/回放状态或会话刷新；用Loader `mount_gen`防拔插/换卡，录像状态防并发录像，PanelWidget真实`on_exit`只在实际离开页面时取消后续删除；中断摘要显示具体原因。同一v9产物中资产服务对真实B槽改用`mount_gen`+文件CRC身份，修复LUT删除报“存储卡已变更”。零SNOR/槽位，`patch_ext`798,720B | 通过（防误删、原生结束码、B槽独立、挂载/录像、真实面板退出、硬件状态误报不复现、诊断原因、全仓285项/Pure-RO） | 通过（v9 release加载、设定第1行/0x2D7面板、扫描worker、版本9、未卡禁用；无真实SD文件系统） | 部分（v5在A卡删除成功；v6只删B卡1项；v7实机仍立即报已取消；v8移除该误判但暴露资产服务B槽CID问题；v9修正待实机复测，见[步骤](plans/safe-wipe.md#7-受控上机复测)） | [设计验证](plans/safe-wipe.md) |

已知限制：
- MP4 代理仅修正 SPS SAR（`27:32`），编码仍为 `1920×1080`，见[代理限制](reference/SENSOR_VIDEO.md#mp4-代理的限制与验证方法)。
- RAW 预拍仅支持 HE 压缩，C30 RAW+JPEG 长连拍受 SD 写速限制，见[带宽估算](reference/STILL_CAPTURE.md#内存池与带宽)。
- 连续实况照片（`live_photo`）已知局限：流水线双线程下每张仍需约 `1.5 s` 后卷窗口（开机首秒缓冲未满 `12 帧` 前或 `1.5 s` 间隔内快连拍会跳过）；Apple `trak(mebx)` 内存裁剪依赖 `moov` 8 字节头未跨块读边界；纯 Android `LVP_####.JPG` 机内回放 `pb_fs_stat` 仍返回整文件长度（依赖 `MOVFS_P` 经虚表 `SEEK_END`/`+0x10`/`+0x18` 截断）。

- v5 已获用户实机删除成功反馈；v6 的设定菜单位置与提速已离线验证、待实机对比。空间回收、重启后的回放/拍摄与 DCF 缓存长期行为仍应继续观察；它不是原厂格式化的替代品，也不会越过 `DCIM` 白名单。

### 可选实验模块

本研究分支的 [变形镜头还原](reference/SENSOR_VIDEO.md#变形宽银幕反挤压与高速视频) 通过显式选择 `desqueeze` 启用，未加入 `full` 预设。宿主几何测试与 QEMU 七档倍率交叉验收已通过（16:9 视频监看）；H.265 3:2 OpenGate + 1.50× 的显示几何已用隔离放宽模型通过；LCD MoviePlay 与全屏视频封面预览的 16:9/3:2 反挤压几何已通过宿主行为测试，QEMU 已确认回放调度器安装。范围最窄的实机试验候选为仅含 `gate,h265_opengate,nraw_opengate,desqueeze` 的 `minimal` 构建（159,824 B，SHA-256 `5954ded7…`）。用户已在该候选的实机测试中反馈宽幅、普通 16:9 与回放能够正常还原；随后全功能备份加 `desqueeze` 的 `merged-full`（691,568 B，SHA-256 `2c766000…`）也经用户实机反馈正常，未观察到与原功能集合的共存冲突。但倍率开启时，旧普通视频回放也会套用当前比例。原因是倍率仅为会话显示状态，文件未记录拍摄时关联。仍需检查旧片区分、对焦框、触控、录像输出、EVF/HDMI 与长期稳定性。仅作可恢复实机试验，不可作为正式固件。

安全清卡（`safe_wipe`）已加入`full`预设，是不占常驻槽位的动态功能。v5 `443bba8e…`获用户实机删除成功；v6 `59e9bb22…`在B卡256GB删除第一项后误停；v7 `19632741…`移除CID/会话复核，但实机点击删除仍立即显示“已取消”；v8 `28266f7d…`改为PanelWidget真实退出回调，v9继续包含该修正并把版本号升为9。当前v9 `a52b94a4…`（712,492B）同时修复真实B槽硬件CID不稳定：资产服务对native B槽只用`mount_gen`和文件CRC/大小，不再跨操作比对会变化的CID，直接处理LUT槽位删除报“存储卡已变更”。真实B槽连续删除待复测。详见[安全清卡](plans/safe-wipe.md)与[CHANGELOG](CHANGELOG.md)。

## 二、待开发功能

以下方向仅有 ROM 线索，尚未实现；未经同意不新增常驻挂点。

| 候选方向 | 域 | 难度 | 已知线索与主要待解问题 | 依据 |
| --- | --- | --- | --- | --- |
| H.265 4.8K 3:2 OpenGate | `video` | 中 | `4800×3200` 24–30p（`3840×2560` 已转正进 `release`），待解更高分辨率 Pool 0x49/0x50 预算与 Wave5 码率上限 | [传感器](reference/SENSOR_VIDEO.md#h265-32-opengate) |
| 原生 3:2 方形像素 MP4 代理 | `video` | 中 | 需先比对实机 NEV/MP4 同帧裁剪，再追 ISP 缩放与编码输入 | [代理限制](reference/SENSOR_VIDEO.md#mp4-代理的限制与验证方法) |
| 变形宽银幕监看联动 | `display` | 中 | 取景框、触摸坐标、放大导航、回放与 LCD/EVF 一致性 | [传感器](reference/SENSOR_VIDEO.md#变形宽银幕反挤压与高速视频) |
| 高级 Picture Control / 黑白滤镜 | `photo` | 中 | 复用 `MIPU_LV`，需与 Still ISP 和 `photo_lut` 隔离 | [ISP](reference/ISP_COLOR.md#后续可开发功能) |
| HDR PQ/HLG 转 SDR 监看 | `display` | 中 | DISP Curve A + 3×3 矩阵 + Curve B，待校准高光压缩与 EVF | [ISP](reference/ISP_COLOR.md#后续可开发功能) |
| 示波器 / 波形 / 直方图 / 斑马纹 | `display` | 中高 | WB 别名 + `z52_osd` 1/4 下采样，需满足 60 fps / ≤0.4 ms 预算 | [ISP](reference/ISP_COLOR.md#后续可开发功能) |
| 拍照实时伪色 | `photo` / `display` | 中 | 复用 8-bit NEON 伪色，需保护半按/释放/回放不污染 JPEG/RAW | [ISP](reference/ISP_COLOR.md#后续可开发功能) |
| ProRes 422 / RAW HQ | `video` | **高风险** | `BProResCodecService` 是否响应硬件编码器未证实，超时易卡死 | [传感器](reference/SENSOR_VIDEO.md#prores-422-hq422ltproxy-与-raw-hq) |
| 1080p 200/240p 高速视频 | `video` | **高风险** | Area 8 读出仅 672 行，画质与音视频同步待解 | [传感器](reference/SENSOR_VIDEO.md#变形宽银幕反挤压与高速视频) |

## 三、硬件边界与排除项

| 项目 | 结论 | 依据 |
| --- | --- | --- |
| FX 6K60 / FX 4K60 | 硬件不支持 | IMX410 12-bit 全宽约 30 fps；几何表无 FX 4K60 路径，见[移植边界](reference/SENSOR_VIDEO.md#z5-ii-与-z6-iii-移植边界) |
| 高速 14-bit（>16.6 fps） | 硬件不支持 | `0x41146A1C/6B0C` 限制全像素 14-bit ≤16.60 fps |
| Custom-DISP | 无需开发 | 原厂已内置 `d16`/`d17`/`g15`/`g16` |

## 四、资源预算

基线见 [CHANGELOG「当前版本」](CHANGELOG.md#当前版本)，全代码 `data = 0 B, bss = 0 B`，内存布局由 [layout.toml](../firmware/z52_c120/layout.toml) 统一维护（`patch.py --show-layout`）。

| 资源 | 容量 | 当前占用 | 余量 | 说明 |
| --- | ---: | ---: | ---: | --- |
| Loader 逻辑槽 | 128 槽 | `release`: 80 槽（167+9 点）；`debug`: 86 槽（179+9 点） | 42–48 槽 | `sd_mount_state` 6 点为 0 槽被动服务；`70..77`（`h265_opengate`）与 `78..87`（`pcnnp_af`）已转正进 `release`，仅 `64..69`（`ptp_debug`）保持 `debug` 专属 |
| Loader 代码洞（`0x408D4000..0x408FFFFF`） | 180,224 B | `release`: 38,308 B；`debug`: 38,900 B | 141,324–141,916 B | 含常驻异步工作任务调度；须刷写匹配同版 `loader_id` 的 `.bi`（见 [CHANGELOG](CHANGELOG.md#当前版本)） |
| Loader 状态页（`+0xF000`）与工作栈（`+0xB000`） | 4,096 B + 8,192 B | 状态 `2,512 B`；工作栈实机峰值 `3,664 B`（QEMU `1,200–1,256 B`） | 状态 `1,584 B`；栈实机余 `4,528 B` | `st`/`ticks`/`hooks[128][2]`/`api`/`mount_gen`/异步工作任务状态（`+0x9B0..+0x9CF`）+ 8 KiB 低优先级任务栈（冷启/暖唤醒由 `early_reset` 清零） |
| 主功能区 State RAM（`+0x0100..+0xAFFF`） | 44,800 B | `release`: 23,552 B；`debug`: 23,552 B | 21,248 B | 业务小状态块（含 `pcnnp_af` 8 KiB 工作栈）与公共服务槽（`png_service`/`card_cfg`/`w5_dec_cb`/`mp_disp`/`file_browse`/`asset_svc`/`staging_arb`）；禁入常驻工作栈 `+0xB000..+0xCFFF`（8 KiB）与驱动专属区 `+0xD000..+0xEFFF`（8 KiB） |
| 扩展功能区 RAM（`0x0A16580000..0x0A1659BFFF`） | 114,688 B | `release`: 0 B；`debug`: 103,424 B | 11,264–114,688 B | `debug` 显式存放 `ptp_debug`（37 KiB）+ `observer`（64 KiB）；顶 16 KiB（`0x0A1659C000`）为 UI 共享区与 ViewStack |
| 补丁扩容 RAM（`0x0A16C80000..0x0A16FFFFFF`） | 3,584 KiB | 非暂存区 `1,158,528 B`（`ui_pool 64 KiB` + `shutter_sound 192 KiB` + `photo_fx_scratch 12 KiB` + `nraw_opengate 32 KiB` + `raw_precapture 25 KiB` + `live_photo 24 KiB` + `safe_wipe v9 780 KiB`）+ 共享暂存池 2,048 KiB | 功能区 `404.6 KiB` | 独立部署在实机验证未用 `cave_secondary`（下留 36 KiB 护栏），`WL.PATCH` 代码窗恢复满额 `2,560 KiB`（`2,621,440 B`）、静态上限恢复 `0x40B80000`；顶 `2,048 KiB`（`0x0A16E00000..0x0A16FFFFFF`）由 `z52_staging_pool.h` 与 BuildPlan `staging_owners` 原子仲裁供 `shutter_sound`（224 KiB 分片）/ `pcnnp_af` / `ptp_debug` 复用 |
| 共享 LUT 池（`0x0A165A0000..0x0A165DFFFF`） | 256 KiB | 192 KiB | 64 KiB | 照片 16 槽 + 拟合区 + 视频当前槽/暂存 + 临时区 |
| SNOR Word 1..4（`0x0F0B/20/2C/4B`） | 52 bit | `release`: 47 bit；`debug`: 47 bit | 5 bit | 均为 u8 宿主项（含 C5 三类资产 3×2-bit 见证位；`pcnnp_af` 迁至零 SNOR 双副本卡配释放 Word 2 bits 3–4），见[持久化](ARCHITECTURE.md#断电持久化) |

| 模块 | `ram_bytes` | 逻辑槽 | SNOR 位 | 菜单入口 |
| --- | ---: | --- | --- | --- |
| `gate` | 1,600 | 17、53 | 管理四字 | 版本页 `0x2ED` |
| `log` | 3,584 | 43（经 `png_service`） | W1 8–9 | 视频 `0x105 → 0x114` |
| `false_color` | 64 | 经 `gate` | W1 0–1 | 视频 `0x105` 首屏 |
| `log_lut` | 1,024 | 43（经 `png_service`）、44、63 | W4 5–9；W1 4–5 | 视频 `0x105 → 0x114` |
| `ui_zh` | 0 | — | — | — |
| `shutter_sound` | 196,608 | — | W3 8–12；W2 5–6（音量与机械发声存 SD `CFG0/1.BIN` 零 SNOR） | 设定 `0x2D5 → 0x2D7` |
| `photo_lut` | 1,024 | 3、4、7、9、12、13、43、49–52 | W4 0–4；W3 6–7；W1 2–3 | 照片 `0x01A → 0x0BC` |
| `photo_fx` | 256（+ `patch_ext` 12,288 B LV/Still 滑窗暂存） | 0、1、17、53 | W3 0–5 | 照片 `0x01A → 0x0BC` |
| `live_photo` | 24,576（`patch_ext`，含双 8 KiB 任务栈） | 10、14、15、21、22、23、34、43（经 `png_service`）、46、48、53 | W4 10–12；W2 0–1 | 照片 `0x01A` 子面板 |
| `nraw_opengate` | 32,592（`patch_ext`） | 24 槽（含共享槽 37） | W1 6–7/10–11；W2 8–12 | 原生 `0x111`、`0x113` |
| `h265_opengate` | 512 | 70–77 + 共享槽 5/16/18/20/25/26/28/45/47/54–56/59/60 | W2 2 | 视频 `0x105` 首屏 |
| `h265_bitrate` | 64 | 共享槽 77（`hv_rate_0..3`，`priority=40`） | —（零 SNOR，双副本 `Z52/CFG0/1.BIN` `0x0B01`） | 视频 `0x105` 首屏 |
| `pcnnp_af` | 10,496（含 v5 IPU 遥测、8 KiB 任务栈、10 槽元数据与 SD 配置状态） | 78–87 | —（零 SNOR，双副本 `Z52/LIB/PCNNP{0,1}.BIN`） | 照片 `0x01A → 0x0BC`（`AI识别增强` 5 行面板 + `加载SD模型`/`模型槽位`/`模型加载失败` 3 子页） |
| `safe_wipe` | 798,720（`patch_ext`，双 384 KiB 冻结清单与控制区对齐 + 8 KiB 后台任务栈） | — | — | 设定 `0x297` 原生第0行“格式化存储卡”下方第1行 → `0x2D7`（`安全清卡` 6 行面板） |
| `raw_precapture` | 25,600（`patch_ext`，256 槽在途帧表） | 30–42（含共享槽 37） | — | 原生 `0x01A`、`0x02D` |
