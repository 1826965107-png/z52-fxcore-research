# 变更记录

按时间倒序，只记录关键版本里程碑与结论。具体 CRC 与产物见同版 `manifest.json` / `loader_manifest.json`，故障细节见 [PITFALLS](PITFALLS.md)。

`loader_id` 改变时须重刷匹配的 `eg2270_loader.bi`，并同步替换 `SD:/Z52/WL.PATCH`。

## 当前版本

| 项 | 值 |
| --- | --- |
| 日期 / 分支 | 2026-12-30 · `main` · **P0/P1 Cortex-A53 性能与缓存优化 + 柔光方案 B 各向同性预览/成片匹配（双档常驻零漂移）** |
| 常驻 Loader (`release` / `debug`) | FXCore / ABI v3：**双档常驻逐字节零漂移、免重刷 `.bi`**——`release` 维持 **`loader_id = 0x53f14b68`**（80 / 128 逻辑槽，167+9 点，cave `36,660 / 180,224 B`，`pre_backfill_sha256 = 4557f26d76fb...`，`eg_sha256 = e608d216d828...`）；`debug` 维持 **`loader_id = 0x751f5a4a`**（86 / 128 槽，179+9 点，cave `37,252 / 180,224 B`，`pre_backfill_sha256 = ace3f6c5e3ee...`，`eg_sha256 = c48375de2dae...`）。机身若尚未刷入本版 `loader_id`，须先按 [P-LDR-05](PITFALLS.md#p-ldr-05-已加载-debug-补丁时直接机内刷机卡死在-2030) 进入纯原厂态重刷匹配 `eg2270_loader.bi` 并同步替换 `WL.PATCH`（`WL.SKIP` 不可撤销常驻刷写，回退须重刷旧版或原厂包） |
| 动态补丁 (`debug full` / `release full`) | `debug full`（13 动态模块，含 `ptp_debug`, `observer`）：`732,120 B`（较优化前仍缩减 `29,136 B`，`code = 732,056 B / 770,048 B, data = 0 B, bss = 0 B`，`crc32 = 0xda08200f`，`primary = 52,992 B, ext = 114,688 B, patch_ext = 186,112 / 294,912 B` + 1,520 KiB 共享暂存池），11 周期任务、11 菜单、153 挂点；`release full`：`659,128 B`（`code = 659,064 B, data = 0 B, bss = 0 B`，`crc32 = 0x511d7f3d`） |
| 验证 | **宿主**：`selftest.py` 全 34 模块 262 用例全绿（`7 skipped` 因宿主 Python 未装 Unicorn；含方案 B 全 10 分辨率参数表、各向同性 `H==V` 对称性、`1024↔4096` 逐像素一致性、`1024↔6048` 物理边缘光晕匹配、反汇编验证 `fx_apply_mist_fast` 栈帧 `<= 384 B`、Pure-RO `data=0 B, bss=0 B`、双档常驻 Loader 零漂移与 `check_docs` 0 问题）。**QEMU**：前序 P0/P1 裸机 Cortex-A53 NEON 与无头 Z5 II 全系统已通过；方案 B 增量按用户指示免跑 QEMU 直接实机核验。**实机**：通过（Nikon Z5 II C1.20 `debug` `crc32 = 0xda08200f`，免重刷 `.bi`，实机核验通过）。 |

### `photo_fx` 柔光方案 B：各向同性预览/成片匹配与 `patch_ext` 零栈压滑窗（双档常驻零漂移）

- **全分辨率统一物理光晕（[photo_fx_kernel.c](../features/photo/photo_fx/photo_fx_kernel.c) / [photo_fx.h](../features/photo/photo_fx/photo_fx.h) / [photo_fx.c](../features/photo/photo_fx/photo_fx.c) / [feature.py](../features/photo/photo_fx/feature.py) / [test_photo_fx.py](../tests/test_photo_fx.py)）**：
  - 新增纯整数自适应参数选择 `z52_photo_fx_select_mist_params()`，锁定目标有效扩散标准差 `σ_H = σ_V ≈ 0.592% W` 且强制 `h_passes == v_passes`（圆形对称光晕），统一覆盖 LCD `1024`（`cs=2, 4×4`）、EVF `1280`（`cs=3, 1×1`）、LV `1440/1620`（`cs=3, 2×2`）/`1920/2048`（`cs=3, 4×4`）、FX S `3024`（`cs=4, 2×2`）、DX L `3984`（`cs=4, 4×4`）、FX M `4528`（`cs=5, 1×1`）与 FX L `6048`（`cs=5, 2×2`），消除原 LCD `1024×682`（`cs=3`）与 24 MP/DX/M 成片之间相对光晕扩散半径及小高光稀释差异；
  - 新增 `cell_shift == 2`（4×4）纯 8-bit NEON 下采样与 `vqtbl1q_u8` 16 像素水平插值内核，以及支持 `v_passes ∈ {1, 2, 3, 4}` 的 9 行环 NEON 二项垂直模糊（`[1,2,1]/4` 至 `[1,8,28,56,70,56,28,8,1]/256`）；删除旧 `z52_photo_fx_apply_y_plane_shift`，统一为 `z52_photo_fx_apply_y_plane_ex()`；
  - 针对实机 `TFTDIR` 任务仅 4 KiB 栈的硬约束，在 `patch_ext` 预留 `photo_fx_scratch`（12 KiB = 6 KiB LV + 6 KiB Still，复用 `z52_photo_fx_state_t` 原 `_pad1` 为 `jpeg_busy` 原子锁隔离双路径，主区 RAM 零增长），将 `fx_apply_mist_fast` 栈帧从 `~2.8 KiB` 压降至 `384 B`。

### P0/P1 Cortex-A53 性能与缓存优化（柔光颗粒 / 伪色 / OpenVG / 非驻留编译调优，双档常驻零漂移）

- **非驻留代码 Cortex-A53 调度调优（[wl_patch.py](../z52patch/wl_patch.py) / [builder.py](../z52patch/builder.py)）**：
  - 仅在非驻留 `WL.PATCH` 与静态功能编译路径追加 `-mcpu=cortex-a53 -fno-unroll-loops`（保持 `linker.py` 默认参数不动，双档常驻 Loader 零漂移），兼顾 Cortex-A53 顺序双发射指令调度并避免 LLVM 激进 4× 循环展开膨胀，`debug full` 与 `release full` 补丁体积分别反降 `~31 KiB` 与 `~27 KiB`。
- **`photo_fx` 柔光与颗粒 NEON 全面升级（[photo_fx_kernel.c](../features/photo/photo_fx/photo_fx_kernel.c) / [test_photo_fx.py](../tests/test_photo_fx.py)）**：
  - 颗粒核心改用逐比特等价的 `vuzp2q_s8 + vshrq_n_s8(..., 1) + vsqaddq_u8`（零 `sqxtun` 16 位拓宽），保留 8 像素 NEON 尾部与全部 5 组预览 CRC32 基线；纯颗粒模式改为行对共享 `clump` 与 `vzip1q_s8` 并将 `strip_rows` 放宽至 `(w <= 2048) ? 8 : 4`；
  - 将高分取景（`cell_shift == 4`）与 24 MP JPEG（`cell_shift == 5`）升级为纯 8-bit NEON 柔光主循环（`shift==5` 直接 32 px 权重 `vrshrn_n_u16(..., 5)`），模式分支外提，下采样改为直接在 `hrow` 行缓冲内行主序累加（零中间拷贝），扩展 NEON 水平模糊与垂直插值至 `shift=4/5`；`shift==4/5`（`w>=2048`）下采样仅失效抽样行，将其余行 `dc ivac` 延后至写回前 4 行 L1D 热条带执行。
- **伪色 LiveView 条带、零 RFO 与自动分段融合内核（[z52_lv_pipe.h](../runtime/drivers/z52_lv_pipe.h) / [z52_lv_pipe.c](../runtime/drivers/z52_lv_pipe.c) / [z52_mem.h](../runtime/core/z52_mem.h) / [fw_platform_backend.h](../firmware/z52_c120/fw_platform_backend.h) / [test_false_color.py](../tests/test_false_color.py)）**：
  - NV12/NV16 条带扩至 8 行合并一次 `dsb sy`；新增 `DCZID_EL0` 门控的 `z52_mem_dcache_zva_or_inv_nodsb()`，仅对裁剪框内部完整 64 B 对齐 UV 缓存行发射 `dc zva` 消除 RFO 读带宽，未对齐首尾边沿严格维持 `dc civac` 零越界；
  - `lv_prepare_fc_planar()` 复用 `z52_lv_pipe_cache_t` 既有头填充位（零 RAM 增量，维持 `1,600 B`）自动检测 `<= 6` 连续常色段灰度基底 LUT（自动命中 ARRI IRE，不破坏分层包含），分发至零溢出单遍 Y+UV 融合 NEON `vqtbx1q_u8` 内核；通用 LUT（SmallHD 12 段及任意 LUT）改用 1 KiB 栈 `cb_tmp` 两遍常驻寄存器查表，消除每 64 像素 8 次 `vld1q_u8_x4` 重载。
- **OpenVG 2D 驱动裁剪剔除与直调底层封装（[z52_vg.c](../runtime/drivers/z52_vg.c) / [symbols.py](../firmware/z52_c120/symbols.py) / [fw_api.h](../firmware/z52_c120/fw_api.h) / [fw_platform_backend.h](../firmware/z52_c120/fw_platform_backend.h) / [test_ui_v4_graphics.py](../tests/test_ui_v4_graphics.py)）**：
  - 经 C1.20 ROM ELF64 反汇编核实原厂底左坐标系同步封装 `fw_vg_set_scissor_bl`（`0x402F1354`）、`fw_vg_fill_rect_bl`（`0x402F1524`）、`fw_vg_stroke_rect_bl`（`0x402F1820`），默认后端按批缓存一次 `sh` 消除逐图元冗余 `fw_vg_get_surface_info` IPC；
  - 在 `z52_vg_execute_batch` 入口前增加 CPU 侧有效裁剪框包围盒剔除（描边矩形按 `(stroke_w + 1) / 2` 外扩防误裁），保留原 `exec_arrow` 几何精度不降级。

### 槽 37 `flag_pred_eval` 按需动态挂载消除冷启对焦掉帧（双档常驻零漂移）

- **框架层默认撤防与按需门控（[z52_ram.h](../runtime/core/z52_ram.h) / [z52_gate.h](../runtime/core/z52_gate.h) / [wl_patch.py](../z52patch/wl_patch.py) / [nraw_opengate.c](../features/video/nraw_opengate/nraw_opengate.c) / [raw_precapture.c](../features/photo/raw_precapture/raw_precapture.c) / [test_architecture_audit.py](../tests/test_architecture_audit.py) / [PITFALLS.md](PITFALLS.md#p-lv-10-槽-37-flag_pred_eval-常驻跳板高频保存恢复导致半按对焦掉帧)）**：
  - 经 12 组离线 `WL.OBS` 对照定位：只要 `hooks[37][0] != NULL`，常驻 `b_cond_skip` 跳板在 `flag_pred_eval`（`0x403A8D98`）高频循环中保存/恢复 `416 B` + `q0..q8` 导致冷启半按对焦掉 `50~100 ms`；取消注册槽 37 后全功能 13F 连续 5/5 次半按 0 丢帧。
  - `wl_patch_init()` 现默认将 `hooks[37][0]` 置空走 8 指令快路径并缓存分发入口至 `z52_gate_state_t.slot37_entry_va`（免重刷 `.bi`）；`nraw_opengate`（仅视频模式 6K 首次恢复前）与 `raw_precapture`（仅 C15/C30 生效期）通过 `z52_slot37_set_demand()` 按需短暂挂载，`test_architecture_audit.py` 新增 `test_slot37_flag_pred_eval_uses_on_demand_gate` 强制防呆；`debug full` 实机（`crc32 = 0xdb52ea73`）验证冷启对焦恢复正常。

### 冷启首次 LiveView 半按对焦丢帧根因修复与公共层收口（双档常驻零漂移）

- **消除 LiveView `0x41013668` 同步 SD 阻塞与架构硬门禁（[asset_mgr.c](../runtime/ui/widgets/asset_mgr.c) / [z52_asset_svc.h](../runtime/services/z52_asset_svc.h) / [z52_asset_svc.c](../runtime/services/z52_asset_svc.c) / [test_architecture_audit.py](../tests/test_architecture_audit.py) / [PITFALLS.md](PITFALLS.md#p-lv-09-liveview-tick-同步-sd-io-阻塞-0x41013668-导致半按丢帧)）**：
  - `z52_asset_ensure_dirs()` 从 3 个资产功能 LiveView tick（`photo_lut` / `log_lut` / `shutter_sound`）统一收口至 [asset_mgr.c](../runtime/ui/widgets/asset_mgr.c) 菜单打开/切卡时按已有 `desc->import_dir` 执行（`lib_dir` 由 `z52_asset_svc.c` 导入时按需创建，零新增结构体字段）；
  - 新增零 I/O 快路径 `z52_asset_cfg_flush_if_dirty()`（内置录像守卫，未脏直接返回），彻底消除冷启 `0x41013668` 约 `234 ms` SD VFS 阻塞引发的首次 LiveView 半按 `83.4 ms` 丢 4 帧问题；
  - `test_architecture_audit.py` 新增 `test_no_blocking_asset_sd_io_in_liveview_ticks`，静态硬禁任何 `z52_*_tick()` 调用 `z52_asset_ensure_dirs(` 或无条件 `z52_asset_cfg_sync(`。
- **HUD PNG 缓存一致性收口至公共驱动（[z52_png_service.h](../runtime/drivers/z52_png_service.h) / [z52_png_service.c](../runtime/drivers/z52_png_service.c) / [log.c](../features/video/log/log.c) / [z52_log_lut.c](../features/video/log_lut/z52_log_lut.c) / [photo_lut.c](../features/photo/photo_lut/photo_lut.c)）**：
  - 利用 `z52_png_service_state_t` 既有保留位新增 `replaced_active_mask`（零结构体膨胀），由服务层统一在替换态穿透缓存、切回原厂时做单次穿透刷新、稳态原厂零穿透；业务选择器移除全部手动 `bypass_cache = 1u`。
- **`ptp_debug` 空闲开销优化（[z52_ptp_debug.c](../features/debug/ptp_debug/z52_ptp_debug.c) / [z52_ptp_internal.h](../features/debug/ptp_debug/z52_ptp_internal.h) / [z52_ptp_mem.c](../features/debug/ptp_debug/z52_ptp_mem.c) / [DEBUG_TOOLING.md](DEBUG_TOOLING.md)）**：
  - 物理 SD 卡（`'A'`/`'B'`）按 `(drive, mount_gen)` 缓存 `WL.DBG` 门控结果（消除 20 Hz 稳态 SD VFS 轮询，拔卡经被动 `mount_gen` 零 IPC 熔断，USB 会话变更自动复核，QEMU `'Q'` 盘保持不变）；USB 空闲无会话时后台任务睡眠由 `2 ms` 降至 `100 ms`（`z52_rtos_signal` 保持 `< 10 µs` 即时唤醒）；`z52_ptp_vbar_ensure_local()` 增加无锁只读快路径。

### `pcnnp_af` 零 SNOR 双副本 SD 持久化、「启用自定义模型」总开关与模块化拆分（双档常驻零漂移）

- **零 SNOR 占用与独立双副本 SD 配置（[settings_catalog.py](../firmware/z52_c120/settings_catalog.py) / [pcnnp_cfg.h](../features/photo/pcnnp_af/pcnnp_cfg.h) / [pcnnp_cfg.c](../features/photo/pcnnp_af/pcnnp_cfg.c) / [feature.py](../features/photo/pcnnp_af/feature.py)）**：
  - 将 `pcnnp_af.mode`（`0x0A01`）移出 SNOR 并列入 `SETTINGS_RETIRED_KEY_IDS` 永不复用，**释放 Word 2 bits 3–4（2 bit SNOR，全局占用降至 `47/52 bit`、余 `5 bit`）**；
  - 新增 `Z52\LIB\PCNNP0.BIN` / `PCNNP1.BIN`（定长 `2,048 B`，`magic="Z5PN"`、`version=1`、单调 `seq`、全记录 IEEE CRC32，存 `sensitivity_mode`、`auto_load` 及 10 槽 `drive`/`128-bit HW SD CID`/`rel_path`/`short_rel`/`expected_payload_crc32`/`expected_file_size`/`expected_header_end`），严格锁定补丁来源卷，交替写非活跃副本并强制整文件回读校验；双副本均坏或遇未来版本时锁存只读绝不覆写；编解码与临时会话全部复用 `1,520 KiB` 共享暂存池，**`pcnnp_af` 固定 RAM 保持 `6,400 B` 零扩张**且全部 `pcnnp_*.o` 栈帧严格 `< 1 KiB`。
- **5 行根面板与开机/暖唤醒后台异步恢复（[pcnnp_af.c](../features/photo/pcnnp_af/pcnnp_af.c) / [pcnnp_menu.c](../features/photo/pcnnp_af/pcnnp_menu.c) / [pcnnp_worker.c](../features/photo/pcnnp_af/pcnnp_worker.c)）**：
  - 根页 `AI识别增强` 升级为 5 行无滚动面板（`灵敏度` / `启用自定义模型` / `加载SD模型` / `模型槽位` / `全部还原内置`）：Row 1 `启用自定义模型`（`ToggleWidget`，默认开启，0 bit SNOR）统一控制即刻启用/停用与开机自启——切 `关` 立刻将在线自定义槽回退原厂 ROM 但保留 `PCNNP{0,1}.BIN` 记忆且下次开机保持原厂；切 `开` 立即后台校验 128-bit SD CID、文件大小、骨架/FP16 与预期 `payload_crc32` 并热加载所有已记忆槽位；关态下手动加载新模型自动联动开启总开关；开机/暖唤醒在 IPU 就绪稳定且非录制态下先恢复 XM6 灵敏度，再在总开关开启时自动恢复全部已记忆槽位（单槽失败静默跳过并在 `模型槽位` 标注原因，用户操作或录像立即让位；运行期热拔卡仍立即回退 ROM 且重插不静默复载）。
- **按职责拆分单文件、测试与独立对抗审查收口（[pcnnp_xm6.c](../features/photo/pcnnp_af/pcnnp_xm6.c) / [pcnnp_npu.c](../features/photo/pcnnp_af/pcnnp_npu.c) / [pcnnp_menu.c](../features/photo/pcnnp_af/pcnnp_menu.c) / [test_pcnnp_af_runtime.py](../tests/test_pcnnp_af_runtime.py)）**：
  - 将原 `pcnnp_af.c` 按职责拆分为 `pcnnp_xm6.c`（XM6 阈值）、`pcnnp_npu.c`（NPU NC 写入与回滚）、`pcnnp_menu.c`（唯一依赖 UI 层的菜单回调）、`pcnnp_cfg.{h,c}`（双副本 SD 配置）与 `pcnnp_af.c`（核心生命周期、流式校验与后台恢复调度），并将 `tests/test_pcnnp_af.py` 拆分为静态契约/纯校验测试与独立运行时集成测试 [test_pcnnp_af_runtime.py](../tests/test_pcnnp_af_runtime.py)；
  - 完成独立对抗审查全项修复：消除录制期 4 Hz 读卡/空耗重试、固件 `z52_fs_*` 与 `Z52_ASSET_ERR_*` 错误码 `-4/-2` 碰撞及中程录制 `-8` 误判 `STALE_MOUNT`、`verify_selected_file` 持续持有暂存池至落盘完毕并抽离 `noinline` 落盘辅助降栈帧、不可恢复失败清 `cfg_dirty` 杜绝唤醒死循环、以单字原子 `(gen<<8)|val` 消除并发提交丢修改、`restore_slots_request` CAS 失败路径同步清持久化、`cfg_flush_gen` 前置快照消除 500 ms 菜单等待、以及 B 槽未完成初始化瞬态重试与 `已记忆N` 槽位摘要。

### 常驻 Loader 零盲等加载提速（方案 A，0 新增挂点 / ABI v3 不变）

- **就绪边缘即刻触发与目录剪枝（[z52_loader.h](../runtime/core/z52_loader.h) / [z52_loader.c](../runtime/core/z52_loader.c) / [z52_fs.h](../runtime/services/z52_fs.h) / [z52_fs.c](../runtime/services/z52_fs.c)）**：
  - 经 C1.20 ROM 反汇编复核 `fw_sd_mount_set_state(..., 4)`（`0x408797d0`）与 `FW_SD_SLOT_INIT_DONE_VA[slot] = 1`（`0x40878ea4`）均为原厂挂载与开机卡初始化终态标记；移除原 `Z52_LOADER_START_TICKS = 210`（~1.5 s）固定盲等，改由 `z52_loader_tick()` 首拍懒初始化后对物理槽按 `(mount_gen & 1) && z52_fs_slot_init_done(slot)`、对 `Q` 盘按 `mount_gen & 1` 零盲等就绪边缘触发（复用 `+0x9AC` `next_probe_tick`，保持 `sizeof(z52_loader_ram_t) == 0x9B0` 与 ABI v3 `struct_size == 192 B` 不变）。
  - 瞬态 `NO_FILE`/`READ_ERR` 重试步长由 `70` ticks（~0.5 s）缩至 `14` ticks（~0.1 s，上限 `10` / `15` 次），且新奇数 `mount_gen`（双卡晚挂载或热拔插）下一拍立即抢跑复探。
  - 每盘探测前先以单次 `z52_fs_dir_exists_on_drive(drv, "Z52")` 剪枝无 `Z52` 目录的卡片（A 卡无 `Z52`、补丁在 B 卡时直省 6 次 `file_exists`）；`WL.SKIP` 优先与 FAT32 8.3 短名回退规则保持不变。
- **I/O 与校验快路径（[z52_fs.c](../runtime/services/z52_fs.c) / [z52_loader.c](../runtime/core/z52_loader.c)）**：
  - 去除加载成功路径同步写 `Z52\WL.LOG`（避免阻塞首拍与重复写卡，保留全部失败路径写盘）；
  - `Z52_FS_READ_CHUNK` 由 `64 KiB` 升至 `256 KiB`（零栈增量，保持 512 B 扇区对齐 DMA）；`crc32_update()` 升级为 Pure-RO 1 KiB 8-bit 查表（~8× 提速）；64 B 头部前移改为 `volatile uint64_t` 字循环 + 4 B 尾补齐。

### PCNNP AF 4 行 UI 重构、多后缀/Z8 Bird 744 兼容与对抗审查收口（双档常驻零漂移）

- **全站叶页右值列按左标题像素动态扩列（[z52_ui_draw.c](../runtime/ui/z52_ui_draw.c) / [z52_menu_kit.c](../runtime/ui/z52_menu_kit.c) / [panel.c](../runtime/ui/widgets/panel.c)）**：
  - 将 OpenVG 非 `SUBPAGE` 控件的 `max_vw` 上限由 `220 px` 放宽至 `420 px`，并在 `z52_menu_kit.c` 依据 C1.20 `face[2]` 像素宽（`menu_glyph_px` / `estimate_menu_text_px`）动态分配 `val_rect.x0` 与 `label_max_x`，彻底修复 `灵敏度` 等 OpenVG 条形行右侧长文本（如 `高(弱光/小目标)`）在留白充足时被错误截断的问题；同时支持 `PanelWidget` 的 `action` 行渲染右值标签，并新增 `panel_on_refresh()` 在 `visible_if` 行动态隐藏时同步回夹 `frame->item_count` 与焦点行号。
- **`pcnnp_af` 4 行根面板、10 槽子页、覆盖确认与校验失败详情页（[pcnnp_af/feature.py](../features/photo/pcnnp_af/feature.py) / [pcnnp_af.h](../features/photo/pcnnp_af/pcnnp_af.h) / [pcnnp_af.c](../features/photo/pcnnp_af/pcnnp_af.c) / [pcnnp_validate.c](../features/photo/pcnnp_af/pcnnp_validate.c) / [z52_pcnnp_addrs.h](../firmware/z52_c120/z52_pcnnp_addrs.h) / [menu_gen.py](../z52patch/menu_gen.py) / [z52_file_browse.c](../runtime/services/z52_file_browse.c)）**：
  - 根页收束为 4 行固定无滚动面板（`灵敏度`、`加载SD模型`、`模型槽位`、`全部还原内置`），外层短标自定义生效时自动附加 `+N`；`加载SD模型` 支持 `;` 分隔多后缀 `.pcn;.bin` 及 Z8 Bird 744（`raw_slot=0, payload=0x178E2E, hdr_end=0xB0 -> Slot 8`）与 `.BIN` 兜底文件名解析，常规与成功加载态右侧留空，仅瞬态/报错显示简标；`模型槽位` 独立展示 `S00:人物(700)..S09:飞机(754)`（消除 C1.20 `face[2]` 宽空格错位与缺字），支持单槽确认还原与按槽独立管理；
  - 选中已有自定义槽时轻量探头识别目标槽并触发原生 `0x021` 确认弹窗（`覆盖Sxx已有模型?`）；校验/加载失败自动压入 `pcnnp_af_err`（`InfoViewerWidget`）展示完整文件名与中英失败原因。`Z52_PCNNP_CHUNK_BYTES` 调为 `512 B`，维持 `ram_bytes = 6,400 B` 零扩张。
- **独立对抗审查 P0/P1/P2 全项收口（[z52_view_stack.h](../runtime/ui/z52_view_stack.h) / [z52_view_stack.c](../runtime/ui/z52_view_stack.c) / [file_picker.c](../runtime/ui/widgets/file_picker.c) / [z52_menu_kit.c](../runtime/ui/z52_menu_kit.c) / [pcnnp_af.c](../features/photo/pcnnp_af/pcnnp_af.c)）**：
  - 新增 `Z52_NAV_PUSH` 提交后压栈动作，根除 `fp_on_commit` 在 `dispatch_lock == 1` 内递归调用 `z52_view_push` 触发 `Z52_VIEW_ERR_RECURSIVE` 导致覆盖确认后失败弹窗静默丢失（P0 #1）；
  - 将 10 槽卷归属收敛为 64-bit 原子 `slot_vol[10]` 并在关门提交点先于 `ipu.live_mask` 发布，消除 SMP 核间 `z52_pcnnp_tick()` 误读旧卷导致误回滚（P0 #2）；
  - `confirm_popup_finish()` 在非 `CLOSED` 返回路径兜底撤销悬空 `Z52_VIEW_EDIT_CONFIRM`，防止 `0x021` 关闭后确认态锁死（P0 #3）；
  - 修复 `pcnnp_probe_live_overwrite_slot()` 在 `selected_rel_path` 为空时失效（`pcnnp_source_t.is_probe`）、`rollback_slot_mask`/`rollback_pending` 丢唤醒与无活跃槽残留、`request_file_scan_ref()` CAS 失败读旧错码及无槽错误误带 `S00` 前缀问题，并补齐对应宿主单测。

### `pcnnp_af` 与 `h265_opengate` 转正进 `--profile release`

- **释放 `debug_only` 门控并并入 `PRESETS["full"]`（[loader_slots.py](../firmware/z52_c120/loader_slots.py) / [features/__init__.py](../features/__init__.py) / [pcnnp_af/feature.py](../features/photo/pcnnp_af/feature.py) / [h265_opengate/feature.py](../features/video/h265_opengate/feature.py)）**：
  - 将逻辑槽 `70..77`（`h265_opengate`，8 槽 23 点）与 `78..87`（`pcnnp_af`，10 槽 35 点）开放给 `release` 档，`release` 常驻增至 80 / 128 槽（167+9 点，`loader_id = 0x23bca089`），**`ptp_debug`（槽 `64..69`）与 `observer` 仍严格保持 `debug_only`、对 `release` 零代码零挂点**；`PRESETS["full"]` 增至全部 13 个正式模块（动态 11 模块 + 常驻 `gate` + 静态 `ui_zh`）。

### 共享暂存池统一收编与 `staging_owners` 单一事实源（双档常驻零漂移）

- **回收 `shutter_work` 96 KiB 并解除 `lut_pool` 跨领域耦合（[shutter_sound/feature.py](../features/audio/shutter_sound/feature.py) / [shutter_sound.h](../features/audio/shutter_sound/shutter_sound.h) / [shutter_sound.c](../features/audio/shutter_sound/shutter_sound.c) / [z52_wav_io.h](../runtime/codecs/z52_wav_io.h) / [z52_wav_io.c](../runtime/codecs/z52_wav_io.c)）**：
  - 删除 `shutter_sound` 独占的 96 KiB `shutter_work` 槽，将其 `.ZSM` 缓冲（96 KiB）与 WAV 流式读入窗（16 KiB）统一收进 1,520 KiB 共享暂存池 `Z52_SD_STAGING_VA`（128 KiB 分片，原子互斥归属 `Z52_STAGE_OWNER_SHUTTER`），回收 `patch_ext` **96 KiB**（`release` 降至 `64 KiB`，`debug` 降至 `170 KiB`）并彻底移除 `shutter_sound` / `z52_wav_io.c` 对 `z52_lut_io.h` 与 `lut_scratch_lock` 的依赖。
- **统一 `pcnnp_af` 目录至 `IMPORT\PCNNP` 并支持热插拔免重启重选（[pcnnp_af/feature.py](../features/photo/pcnnp_af/feature.py) / [pcnnp_af.c](../features/photo/pcnnp_af/pcnnp_af.c) / [pcnnp_worker.c](../features/photo/pcnnp_af/pcnnp_worker.c) / [file_picker.c](../runtime/ui/widgets/file_picker.c)）**：
  - 将模型浏览根目录由 `Z52\PCNNP` 同步为 `IMPORT\PCNNP`，与 `IMPORT\{PHOTO,VIDEO,SOUND}` 规范统一；
  - 解除模型选择对开机 `loader->patch_mount_gen` 的过度锁死（同次删除单消费者特例 `FilePickerWidget.get_drive_fn` 与 `z52_pcnnp_patch_drive`），改按本次选中 `FileRef` 的活跃 `(drive, mount_gen)` 锁定事务：拔卡仍立即自动回退原厂 ROM 且插回绝不静默复载，但用户重插卡或插 B 卡后**无需重启**即可重新手动进列表点选加载（与 `photo_lut` / `log_lut` / `shutter_sound` 行为一致；`WL.DBG` 调试门控仍维持开机代次熔断）。
- **消除 `stage_owner` 双源硬编码与旧别名（[z52_staging_pool.h](../runtime/services/z52_staging_pool.h) / [builder.py](../z52patch/builder.py) / [plan.py](../z52patch/plan.py) / [layout.toml](../firmware/z52_c120/layout.toml) / [tools/ptp/](../tools/ptp/proto.py)）**：
  - 由各功能通过 `Feature.staging_owners` 声明互斥归属名，`BuildPlan` 统一校验重名、按序分配 `1..N` 并同时生成 `gen/z52_ram_slots.h`（`Z52_STAGE_OWNER_<NAME>`）与 `patch_manifest.json`（`"staging_owners"`）；Layer-2 [z52_staging_pool.h](../runtime/services/z52_staging_pool.h) 仅保留 `Z52_STAGE_OWNER_NONE = 0u`，宿主 `tools/ptp/` 直接从清单解析归属名；同步将 `layout.toml` 中 `debug_staging_size` 规范为 `staging_pool_size` 并物理删除 `Z52_PTP_SD_STAGING_VA` 别名。

### PCNNP AF Phase-2（IPU 门控 NPU 热加载与保守 ROM 回滚）

- **IPU 门控槽位与 1,520 KiB 共享暂存池（[layout.toml](../firmware/z52_c120/layout.toml) / [symbols.py](../firmware/z52_c120/symbols.py) / [loader_slots.py](../firmware/z52_c120/loader_slots.py) / [z52_pcnnp_addrs.h](../firmware/z52_c120/z52_pcnnp_addrs.h) / [z52_staging_pool.h](../runtime/services/z52_staging_pool.h)）**：
  - 新增逻辑槽 `80..87`（32 处调用点：`fw_ipu_ready` 准入与探测、`fw_ipu_take`、`fw_ipu_post`、`fw_ipu_drv_{submit,complete,reset}`、`fw_pcnnp_dma`），不新增跳板种类。
  - 将 `ram.patch_ext` 调整为 `1,808 KiB`（288 KiB 功能区 + 顶 1,520 KiB `0x0A16404000..0x0A1657FFFF` 共享暂存池，覆盖全部 10 槽最大模型 `0x178E2E` 与截图 V1），新增 Layer-2 头文件 [z52_staging_pool.h](../runtime/services/z52_staging_pool.h) 经 BuildPlan 64 B `staging_arb` 槽原子仲裁 `NONE`/`PTP_FS`/`PTP_SNAP`/`PCNNP` 互斥借用，统一迁移 `ptp_debug` 消除重复 `stage_owner`。
- **Clean-Room IPU 校验、闭门 64-bit NC 写入与保守自动回滚（[pcnnp_validate.c](../features/photo/pcnnp_af/pcnnp_validate.c) / [pcnnp_ipu_gate.c](../features/photo/pcnnp_af/pcnnp_ipu_gate.c) / [pcnnp_af.c](../features/photo/pcnnp_af/pcnnp_af.c) / [z52_ctl.py](../tools/z52_ctl.py)）**：
  - 支持全 10 槽（`700..754`）与 Z8M1 跨机型 `+0x20 (tag)` 路由（含 `slot=4, tag=754 -> Z5 II Slot 9`）；Clean-Room 逐字比对 IPU 指令骨架并拒绝任意 Inf/NaN/非规格化 FP16 系数（记录精确失败字节偏移）。
  - 0-槽 CAS 包装 `ipu_service (0x0A02FBAA58 -> 0x40C9A300)`，关门排空（120 ms 超时 + 双采样队列静止校验 + `EFC0` 开机 `cmd=5, len=0xA8` 白名单）后在 Normal-NC VA 执行 64-bit `volatile` 写入 + `dsb sy` + 全量 NC 回读/CRC32 复核；写入/回读/静止校验异常或运行期热拔卡/换卡触发保守 ROM 回滚，回滚失败锁存 `FAULT_ISOLATED` 保持关门拒绝后续热更。诊断布局升级至 v5（内嵌 `ipu` 遥测块，`ram_bytes = 6,400 B`）。

### FXCore UI v4 · G2（阶段 4 实机终验与 UI/触控硬化）

- **G2 实机抓屏与真机交互硬化（[z52_menu_kit.c](../runtime/ui/z52_menu_kit.c) / [z52_gui_object.c](../runtime/drivers/z52_gui_object.c) / [z52_ui_draw.c](../runtime/ui/z52_ui_draw.c) / [asset_mgr.c](../runtime/ui/widgets/asset_mgr.c) / [file_picker.c](../runtime/ui/widgets/file_picker.c) / [fw_api.h](../firmware/z52_c120/fw_api.h)；双档常驻零漂移、免重刷 `.bi`）**：
  - 2026-12-29 · 经 `z52_ptp.py --wpd push-patch` 完成静态菜单截图 V1、主副物理拨轮、EVF↔LCD、暖唤醒、照片 LUT 草稿态半按秒拍零污染、单卡 `.ZSM` 导入/删除、无卡透传与 A→B 槽换插恢复实机终验，现场闭环 6 处 UI/布局/触控问题。
  - **视口与对齐统一**：新增 `FW_SUB_GEOM_PANEL_28/30`（`y1 = 430`）阻止滚动列表与滚条覆盖底部 `430..480` 提示栏，移除 `file_picker.c`/`asset_mgr.c` 过期 `<= 6` 底栏隐藏限制并按 28 单元统一截断右对齐底栏防止左溢压侧边栏；`layout_rows_top_aligned()` 统一绕过原厂 `fw_menu_layout_rows`（`0x403b90f0`）对 `<= 2` 行页的 +58px 居中偏移，并在 `z52_menu_sub_entry_domain` 无 VG 分支补全 `layout_rows_top_aligned` + `FW_SUB_HDR_SKIP_AUTO_LAYOUT` + `mark_list_container_dirty`，一并消除 `0x021` 返回居中跳变、视频域首帧漏绘及 `0x2d7` 返回后按 OK 概率卡死。
  - **右值列与灰显可读性**：`z52_menu_kit.c` 按左标题实测宽动态计算右值列截断上限防撞车；`asset_mgr.c` 将 `使用中`/`In use` 迁至右对齐值列与 `当前` 视觉统一；`z52_ui_draw.c` 放开灰显控件的暗灰数值填充（`0x6E6E6EFF`）；`z52_gui_object.c` 包装 `container->draw_v2` 在标准绘制帧内保活叠加对象并同步触控焦点；面板导航不再跳过灰显行（仅屏蔽激活、编辑态偏离自动回正），杜绝触控聚焦灰显行锁死交互。

### FXCore UI v4 · C7（阶段 3C 全量迁移与旧代码清零）

- **`log_lut` 与 `shutter_sound` 2→1 面板收束与 C6 硬化防线全量对齐（[features/video/log_lut/](../features/video/log_lut/feature.py) / [features/audio/shutter_sound/](../features/audio/shutter_sound/feature.py)；双档常驻零漂移、免重刷 `.bi`）**：
  - `log_lut` 将自有视频入口 `log_lut` + `log_lut_mgr` 收束为单一 `PanelWidget`（`当前 LUT` → `log_lut_select` `ListWidget` + `管理 LUT` → `log_lut_manage` `AssetManagerWidget`，独立 `log` 入口保持不变）；`shutter_sound` 将 `shutter_sound` + `shutter_sound_mgr` 收束为单一 `PanelWidget`（`当前音效` → `shutter_sound_select` + `管理音效` → `shutter_sound_manage`）。
  - 两者均对齐 C6 全部安全防线：`pending_slot` 与生效 `mode` 物理分离（跨启未验证前绝不应用至硬件/HUD，父页与行 0 统一示 `重选`/`Resel`）；选槽先读盘并完整校验 CRC/尺寸/载荷（`shutter_sound` 严格借用独立 96 KiB `shutter_work` 隔离播放缓冲 `custom_pcm`）后再调用 `z52_asset_confirm_selection()` 落盘 `CFG0/CFG1`，拒绝路径零污染配置与在用缓冲；关键入口实时校验活跃卷 `(mount_gen, 128-bit CID)` 根除热拔 TOCTOU；选择子页底栏展示当前浏览卷标识且优先遵循用户切换的管理卷而不改写活跃卷。
  - 同次物理删除旧根页 `log_lut_mgr`/`shutter_sound_mgr`、废弃常量 `LOG_LUT_MGR_*`/`MGR_*`、旧回调 `z52_log_lut_menu_pick`/`z52_shutter_sound_menu_pick` 与废弃字段 `zsm_hdr_staging[64]`。
- **`pcnnp_af` Row 1「SD模型」切换至声明式 `FilePickerWidget`（[features/photo/pcnnp_af/](../features/photo/pcnnp_af/feature.py) / [file_picker.c](../runtime/ui/widgets/file_picker.c) / [ui_schema.py](../z52patch/ui_schema.py) / [menu_gen.py](../z52patch/menu_gen.py)）**：
  - 为 `FilePickerWidget` 最小扩展可选 `get_drive_fn`（锁定补丁来源卷并强制 `lock_strict=1`、绝不跨卷搜索 A/B），保持只读按需链接（仅拉入 `z52_file_browse.c` + `file_picker.c`，零 `z52_asset_svc.c`/`card_cfg` 依赖）。
  - `pcnnp_af` Row 1 接入 `FilePickerWidget(root_dir="Z52\\PCNNP", extensions=(".pcn",), fixed_first_item=Text("内置默认", "Stock (ROM)"))`，支持多级子目录 `FileRef`、FAT32 8.3 SFN 回退、QSD2 子目录匹配、录制禁扫、原子取消与暖唤醒恢复（`ram_bytes = 5,952 B`），同次物理删除私有页面 `k_z52_pcnnp_model_binding`/`model_subpage_*` 及全部 `dir_items`/`z52_fs_list_dir` 依赖。
- **公共遗留物理清零与文档收口（[z52_ui_kit.h](../runtime/ui/z52_ui_kit.h) / [z52_ui_kit.c](../runtime/ui/z52_ui_kit.c) / [z52_widgets.h](../runtime/ui/z52_widgets.h)）**：
  - 最后一个消费者切换完成后，物理删除固定区 `dir_items[64]`（释放 **5,632 B**，固定共享区 `z52_ui_shared_ram_t` 降至 `8,296 / 16,384 B`）、废弃字段 `am_selected_file`/`am_file_count` 与旧宏 `Z52_UI_MAX_DIR_FILES`（统一为 `Z52_UI_MAX_ROWS`）；将 `z52_ui_pager_desc_t.on_select` 升级为带错误返回码的 `int (*)(uint32_t)` 并供三类资产统一复用；同步修订 `README.md`、`README.en.md`、`docs/UI_DEV_GUIDE.md`、`docs/FEATURE_STATUS.md` 与 `docs/CHANGELOG.md`（未过 G2 项统一标注待实机确认）。

### FXCore UI v4 · C6（阶段 3B 照片 LUT 与强度切换）

- **照片 LUT 三合一面板与暂存强度编辑（[features/photo/photo_lut/feature.py](../features/photo/photo_lut/feature.py) / [photo_lut.h](../features/photo/photo_lut/photo_lut.h) / [photo_lut.c](../features/photo/photo_lut/photo_lut.c) / [list.c](../runtime/ui/widgets/list.c) / [z52_menu_kit.c](../runtime/ui/z52_menu_kit.c)；双档常驻零漂移、免重刷 `.bi`）**：
  - 将原 3 个照片菜单根项收敛为唯一根页 `PageSpec(id="photo_lut", PanelWidget, uses_ui_pool=True)`：行 0 `当前 LUT` 压入嵌套 `ListWidget`（`关闭` + 16 槽，右对齐标注 `当前`/`Active` 并在底栏展示当前浏览卷标识，优先遵循用户切换的管理卷而不改写活跃卷；先读盘并完整校验 CRC/尺寸/四档 `.ZPL` 合法性再落盘 `CFG0/CFG1`，显式拒绝空槽与外部替换/损坏槽且零覆写卡配），行 1 `强度` 四档步进器（`25%`/`50%`/`75%`/`100%`，`OK`/拨轮首格进暂存编辑、`OK` 单次提交、`MENU`/`BACK`/半按/换卡/源变更零写撤销，并在禁用/预览/提交入口实时校验活跃卷存活性根除 B 卡热拔 TOCTOU，唯一 2-bit SNOR Word 3 编码 `100%→0, 25%→1, 50%→2, 75%→3`），行 2 `管理 LUT` 压入嵌套 `AssetManagerWidget`（默认 4 层、支持可选选项页 5 层往返）。父页短标优先槽号并带强度（如 `S01 75%`，待确认/待重选统一示 `重选`/`Resel`）；`LUT=OFF` 或待重选时禁用强度行；嵌套无 VG 子页压栈同步标记原生覆盖对象与容器脏重绘避免残影。
  - **物理隔离待恢复槽与生效槽**：新增独立 `pending_slot`、`active_name`、`biz_ver` 与预览计数（`z52_photo_lut_state_t = 960 B <= 1024 B`），未验证槽绝不写入 `mode`、不驱动 `MIPU` 或 HUD `[PC] LUT` 图标；同槽换源递增 `biz_ver` 自动作废旧草稿。
  - **同次物理清零旧入口与旧回调**：物理删除旧根页 `photo_lut_strength` / `photo_lut_mgr` 及其生成菜单表/事件分支，物理删除 `z52_photo_lut_strength_menu_get`、`z52_photo_lut_strength_menu_pick` 与旧 `void z52_photo_lut_menu_pick` 全部声明、实现、绑定与 ELF 符号（按用途保留 `SettingSpec(c_name="photo_lut_strength")` 与 `tools/z52_ctl.py` 诊断字段）。
- **预览/静照物理隔离与 G1 并发单锁必改项（[z52_isp_mipu.h](../runtime/drivers/z52_isp_mipu.h) / [z52_isp_mipu_internal.h](../runtime/drivers/z52_isp_mipu_internal.h) / [z52_isp_mipu.c](../runtime/drivers/z52_isp_mipu.c) / [z52_isp_mipu_still.c](../runtime/drivers/z52_isp_mipu_still.c) / [z52_cam_state.h](../runtime/services/z52_cam_state.h) / [z52_lut_io.h](../runtime/services/z52_lut_io.h)；0 新增常驻挂点）**：
  - 将 `z52_isp_mipu.c` 中 LV 槽 12（`pc_lv_stage0`）与 Still FE 槽 13（`pc_still_stage0`, `still_r == 0`）原先独立的 `lv_s0_in_use`/`still_s0_in_use` 合并为保护 `lv_meta + 0x3D0` 的单一原子锁 `lv_meta_s0_in_use`（Still BE `meta_m + 0x300` 维持独立 `still_be_s0_in_use`），消除半按秒拍瞬间 Stage-0 配方覆盖竞争。
  - 在 [z52_lut_io.h](../runtime/services/z52_lut_io.h) 单源划分照片 LUT 池分区（`+0x10000` 4 KiB 暂存、`+0x11000` 16 KiB 拟合工作区、`+0x15000` 2×1 KiB 预览双缓冲并经 `_Static_assert` 锁定互不重叠）并在 `z52_isp_mipu_ram_t`（维持 `4,096 B`）物理隔离已提交调色参数与临时预览参数（附单调 `preview_session_gen` / `preview_revoked_gen`）：`z52_isp_mipu_still.c` 永远只读已提交 `st->grade`，并在全部 Still S0/S1 `before` 挂点（槽 3/7/13）入口原子清零 `preview_active = 0` 并推进撤销代次；`MIPU_LV` 仅在非菜单/非回放/非录制/非静照态且会话有效时消费预览参数，菜单态 `on_preview` 诚实回退 `-1`（`仅调值`）确保零误触发。

### FXCore UI v4 · C5（阶段 3A-3 公共资产服务与子目录文件选择）

- **只读子目录浏览与目标隔离 SD CID 服务（[z52_file_browse.h](../runtime/services/z52_file_browse.h) / [z52_file_browse.c](../runtime/services/z52_file_browse.c) / [fw_platform_backend.h](../firmware/z52_c120/fw_platform_backend.h)；双档常驻零漂移、免重刷 `.bi`）**：
  - 在 `firmware/z52_c120/` 统一接入 `fw_fs_get_free_space (0x402E43D4)`、硬件双槽 128-bit SD CID 只读辅助（`hw_sd_cid` 能力门控）与目标可管理盘符表 `manageable_drives = ("A", "B")`，`runtime/services/` 零裸 ROM/MMIO 地址且对 `runtime/ui/` 零反向依赖。
  - `z52_file_browse` 使用私有 `256 B` RAM 槽（`file_browse`，绝不碰 `0x0A165DFFC0` 常驻目录上下文）直调 `fw_fs_enum_dir`，支持子目录逐段解析（拒绝 `..`/绝对路径/卷前缀穿越）、exFAT LFN 与 FAT32 8.3 SFN 解析身份（`FileRef`）、目录优先与组内自然排序及按卷建目录（`z52_asset_ensure_dirs`），无资产消费者时按需零链接。
- **同卷两阶段资产事务、单一所有者 `card_cfg` 与跨卡防静默套用（[z52_asset_svc.h](../runtime/services/z52_asset_svc.h) / [z52_asset_svc.c](../runtime/services/z52_asset_svc.c) / [settings_catalog.py](../firmware/z52_c120/settings_catalog.py)）**：
  - 按 `P-FS-01` 实现同卷锁定 `(drive, mount_gen, 128-bit SD CID)` 的两阶段替换/删除事务：`Sxx.TMP` 分块写入 + 512 B 流式回读校验 -> `Sxx.JRN` 预写日志 -> `Sxx.BAK`/`Sxx.DEL` 旧副本保留 -> 正式替换复验 -> 仅在旧副本清理完成后摘除 `Sxx.JRN`，覆盖各阶段中断恢复、短写、缺空间、只读卷与在用槽保护（提交前复核录制态/代次/CID/在用并加槽写锁）。
  - 统一 `card_cfg` 单一所有者读写与 2-bit SNOR 滚动见证位（`photo_lut.witness` / `log_lut.witness` / `shutter_sound.witness`），彻底拦截“换卡重选同号槽或录制中断后插回含旧 `CFG` 的补丁卡”静默套用旧资产，录制期间保持「已应用、待保存」并支持热拔卡/换卡即时作废。
  - 提供独立异步任务槽（`(req_id, session_gen, page_gen)` 隔离、不持有任何 UI 指针、提交点前可取消、退页后安全收尾且不触碰 GUI 池）。
- **三类纯候选编解码器与业务调用方同步前移、零双轨写入（[z52_cube_fit_photo.c](../runtime/codecs/z52_cube_fit_photo.c) / [z52_cube_fit_video.c](../runtime/codecs/z52_cube_fit_video.c) / [z52_wav_io.c](../runtime/codecs/z52_wav_io.c) / [photo_lut.c](../features/photo/photo_lut/photo_lut.c) / [z52_log_lut.c](../features/video/log_lut/z52_log_lut.c) / [shutter_sound.c](../features/audio/shutter_sound/shutter_sound.c) / [file_picker.c](../runtime/ui/widgets/file_picker.c) / [asset_mgr.c](../runtime/ui/widgets/asset_mgr.c)）**：
  - **物理删除 `runtime/services/z52_fs_replace.c` 与 `z52_fs_replace_file()`**；三类 codec 全部收敛为纯内存候选生成 + 校验并直返规范 `Z52_ASSET_ERR_*`，同步前移 `photo_lut` / `log_lut` / `shutter_sound` 至锁定卷扫描、完整内容+CID 恢复与在用保护，并为 `shutter_sound` 独立预留 `96 KiB` `shutter_work`（`patch_ext`）转换工作区彻底隔离 `custom_pcm` 播放缓冲。
  - `FilePickerWidget` 切至 `ui_pool.page_arena` 实现单 ViewStack 层子目录进退、路径历史与光标恢复；`AssetManagerWidget` 支持显式双卡管理卷切换、同卷严格校验与在用槽置灰拦截（带「正在使用，请先切换」提示）。

### FXCore UI v4 · C4（阶段 3A-2 原厂对象与 OpenVG 一步矢量化）

- **同步 OpenVG 矢量批处理与单一原厂 GUI 挂载驱动（[z52_vg.h](../runtime/drivers/z52_vg.h) / [z52_vg.c](../runtime/drivers/z52_vg.c) / [z52_gui_object.h](../runtime/drivers/z52_gui_object.h) / [z52_gui_object.c](../runtime/drivers/z52_gui_object.c) / [fw_platform_backend.h](../firmware/z52_c120/fw_platform_backend.h)；双档常驻零漂移、免重刷 `.bi`）**：
  - 在 `firmware/z52_c120/` 接入 C1.20 核实的同步 `GRAPHIC` 任务 OpenVG IPC 封装（`fw_vg_get_surface_info` 8 字节出参 / `fw_vg_set_scissor_tl` / `fw_vg_fill_rect_tl` / `fw_vg_stroke_rect_tl` / `fw_vg_finish`）与原厂容器/控件原语（`fw_gui_container_{add,remove,find_node,mark_dirty}`、`fw_widget_{get,set}_rect`、`FW_SUB_HDR_SKIP_AUTO_LAYOUT`），并在 `profile.py` 宣告 `native_vg_gui` 能力。
  - `z52_vg` 严格执行零跨帧 VG 句柄、20 B 值语义命令批、溢出追踪丢弃（绝不发布截断批）、`surface ∩ viewport ∩ native_clip` 裁剪与正常/异常路径无条件 `set_scissor(NULL)` 还原；`z52_gui_object` 按 Fenestra 生命周期在 `[win+0x20]` 尾挂单一覆盖对象（`0xD0 B` + cookie），支持代次句柄校验、防重入/绘制中拒摘除、首错锁存降级、正常/强制离页（含 `0x021` 弹窗销毁底层窗口前）幂等撤销+容器移除+成员二次复核与不可确认移除块永久隔离（`QUARANTINED`）。
- **6 类声明式矢量控件、叶页独立右对齐数值列 `0x4B19` 与旧条形 PNG 路径清零（[z52_ui_draw.h](../runtime/ui/z52_ui_draw.h) / [z52_ui_draw.c](../runtime/ui/z52_ui_draw.c) / [z52_menu_kit.c](../runtime/ui/z52_menu_kit.c) / [panel.c](../runtime/ui/widgets/panel.c) / [menu_gen.py](../z52patch/menu_gen.py) / [plan.py](../z52patch/plan.py) / [png_gen.py](../z52patch/png_gen.py)）**：
  - 新增目标无关 `z52_ui_draw` 统一渲染 6 类矢量控件（`SEGMENTS`、`RADIO`、`SLIDER`、`BIDIR`、`TOGGLE`、`SUBPAGE`），采用左标签 / 右对齐数值 / 最右固定宽度矢量控件三列布局：浏览与编辑态轨道坐标零位移、端点箭头边界变暗、黄底焦点条高对比配色、双向条零值无填充，并将 `PanelWidget` `NUMBER` 行直接接入原生连续 `SLIDER`/`BIDIR`（取代 C3 的 8 格量化）。
  - 叶页释放独立右对齐原厂数值槽 `0x4B19`（使用 G1 核实空闲槽 `274..299`，绝不碰槽 25），`panel.c` 将文案拆分为纯标签 `format_row` 与右对齐数值 `format_row_value`（开关行空值不重复），并对左标签 `+0xC0` 文本盒做防碰撞限宽。
  - **同次物理清零旧自制条形 PNG 路径**：物理删除 `z52patch/ui_bar_pngs.py`、`runtime/ui/z52_ui_bars.c`、生成头 `z52_ui_bar_pngs_gen.h`、`0x064A..0x064F` 虚拟条形图标映射、`FW_ICON_MENU_TOGGLE_*`、`z52_ui_row_bar_t`/`get_row_bar`/`bar_active`/`bar_item_idx` 与 `png_gen.py` 合成 `"menu_ui_bars"` 条目（保留 `z52_png_service` 与 Slot 43 供 HUD 徽标使用）；`plan.py` 仅在页面实际消费矢量控件时按需链接 `z52_vg.c`/`z52_gui_object.c`/`z52_ui_draw.c` 与 `ui_pool`。

### FXCore UI v4 · C3（阶段 3A-1 页面、专属池与编辑协议）

- **只读 `PageBinding` 与 64 KiB GUI 专属池（[z52_ui_memory.h](../runtime/ui/z52_ui_memory.h) / [z52_ui_memory.c](../runtime/ui/z52_ui_memory.c) / [z52_view_stack.h](../runtime/ui/z52_view_stack.h) / [z52_view_stack.c](../runtime/ui/z52_view_stack.c) / [menu_gen.py](../z52patch/menu_gen.py)；双档常驻零漂移、免重刷 `.bi`）**：
  - 将 `ViewStack` 栈帧（32 B/帧、上限 8 层）切为每帧独立绑定只读 `z52_page_binding_t`，入栈预检深度/池预算与 `ui_pool` 挂载并在失败时逆序完整回退；`POP_TO` 校验目标绑定与 `page_gen`；全栈扫描 `CARD_BOUND` 处理换卡失效并支持 `Z52_VIEW_RESET_{NORMAL,CARD_SWAP,WARM_RESUME}` 彻底回收页内线性区。
  - 新增 `z52_ui_memory` 独占 `ui_pool`（`64 KiB` @ `patch_ext`，分 `32 KiB page_arena` / `16 KiB obj_block` / `16 KiB draw_batch`，无消费者时零分配），提供栈深度页标记、单对象块借还隔离与双缓冲绘制槽；固定区 `z52_ui_shared_ram_t` 保持 `13,696 B`（`<= 16 KiB`）。
- **统一编辑协议、物理取消键、7 类行控件与右对齐底栏（[panel.c](../runtime/ui/widgets/panel.c) / [info_viewer.c](../runtime/ui/widgets/info_viewer.c) / [z52_menu_kit.c](../runtime/ui/z52_menu_kit.c) / [ui_schema.py](../z52patch/ui_schema.py)）**：
  - 统一编辑/预览草稿状态机：`OK`/拨轮首格进暂存编辑态（0 写入）、`←/→`/拨轮改草稿并合并 `on_preview`、物理取消键 `MENU (0x2AA)` / `BACK (0x2AB)` 调用幂等 `on_cancel` 零写入退回浏览态（浏览态 `MENU` 维持退回顶层菜单栏）、`OK` 仅在变值时提交一次并区分 `Z52_COMMIT_{OK,APPLIED_PENDING,ERR_REJECTED,ERR_SAVE_FAILED}`（已应用待保存失败后仅重试仍有效的最新版本保存）；`0x021` 确认框绑定页面代次、卷代次与目标版本，默认高亮「否」，迟到/换卡/行号失配确认均直接丢弃且不触发写入并自动清理确认态。
  - `PanelWidget` 完整支持 7 类声明式行控件（`stepper`/`radio`/`toggle`/`subpage`/`number`/`action`/`info`）与 `visible_if` 稳定 `row_id` 焦点恢复与防错行提交，新增 Pure-RO 只读长文分页控件 `InfoViewerWidget`；底栏提示 `0x7FC` 在 `has_subtitle == 2` 时启用 `FW_WIDGET_ALIGN_RIGHT` 并对齐行右边线 `x1 = 704`（叶页独立右对齐数值列 `0x4B19` 待 C4 OpenVG 替换 `z52_ui_bars` 释放该槽后一次落地）。
  - **同步前移调用方与零兼容清理**：全部 9 个受签名变更影响的业务功能（`log`/`false_color`/`log_lut`/`shutter_sound`/`photo_lut`/`photo_fx`/`nraw_opengate`/`live_photo`/`pcnnp_af`）及 5 个控件同步更新至 `int` 返回码与 `PageBinding` 契约，物理删除死函数 `z52_ui_format_bar`、死 RAM 字段 `title_buf`/`bar_window`、重复工具 `vs_zero_bytes`/`cp_px_width`/`menu_bind_utf8`/`amw_file_label`/`amw_rescan_files`/`amw_format_sd_dir_subtitle`、无用 `vis_to_abs[64]` 与过渡包装。

### FXCore UI v4 · C2（阶段 1 截图与只读诊断）

- **静态菜单 `screenshot` V1 与独占单槽暂存互斥（仅 `--profile debug`，`release` 补丁与双档常驻逐字节零漂移、零新增 RAM）**：
  - 在 [z52_ptp_addrs.h](../firmware/z52_c120/z52_ptp_addrs.h) 补充 C1.20 核实 `FW_UI_LANG_VA (0x0A03058E28)` 与 `DISP0`/`DISP1` 只读寄存器偏移；新增 Pure-RO 子模块 [z52_ptp_diag.c](../features/debug/ptp_debug/z52_ptp_diag.c)（复用既有 `37 KiB` `ptp_debug` 核心区与 `8 KiB` 任务栈，不新增 RTOS 任务）。
  - 协议新增 `FXP2_CMD_DISP_INFO (0x001E)`、`FXP2_CMD_DISP_SNAP (0x001F)`、`FXP2_CMD_RTOS_DIAG (0x0020)`、能力位 `FXP2_CAP_{DISP_DIAG,SCREENSHOT,RTOS_DIAG}`（bits 17..19）与状态码 `ERR_BUSY (10)` / `ERR_UNSUPPORTED (11)` / `ERR_CHANGED (12)`。
  - 引入原子 CAS `stage_owner`（`NONE`/`FS`/`SNAP`）保护 `Z52_SD_STAGING_VA`：截图仅在无活跃 SD 流时独占借用单槽 0（`256 KiB` 沿用既有 `FXP2_OP_FETCH` 通道），期间拒绝 `FS_OPEN`/`FS_CRC32`/`FS_WRITE` 且不侵入 `z52_ptp_fs` 4 态异步流水线，并在 `END`/`ABORT`/`CANCEL`/断线/`WL.DBG` 撤销时自动释放。
  - 一致性先于速度：V1 仅开放已验证 LCD（`DISP1` `out_mode=0`）Format 6 `YYUV+A8` 单槽静态菜单（显式拒绝 EVF/未知格式/Layer 1/多槽/未授权非菜单），逐页 `AT S1E1R` 验 NC DRAM（`0x44`，不对普通内存盲目失效缓存），以采集前后描述符（含 `l0_layer_req` 稳态对比，兼容真机 EXPEED 7 稳态 `0x3` 见 [P-DBG-04](PITFALLS.md#p-dbg-04-真机-expeed-7-disp1-0x2684-稳态读-0x3-且-lcdevf-共用-disp1)）+ 菜单状态 + `pre_crc32 == stream_crc32 == post_crc32` 防 ABA 撕裂；宿主新增纯标准库 [screenshot.py](../tools/ptp/screenshot.py)（Q6 矩阵解码、PNG 编解码、严格拒写坏图与结构化元数据 JSON）。
- **只读显示诊断与机身端审计 `rtos` 白名单**：
  - [tools/ptp/cmd_debug.py](../tools/ptp/cmd_debug.py) / [shell.py](../tools/ptp/shell.py) 新增 `disp`、`screenshot` 与 `rtos <list|disp|ref-tsk|imb|sd|props>` 子命令；`disp` 与 `rtos list/disp` 纯只读无需解锁，其余涉及原厂函数调用的白名单项强制机身端解锁校验与宿主 `_with_write` 自动复锁、未知操作码默认拒 `ERR_BAD_CMD`、原子 `diag_busy` 拒重入且输出有界带 `truncated` 标志。

### FXCore UI v4 · C1（阶段 0 底座）

- **`ram.patch_ext` 扩至 `1 MiB` 与静态单包安全闭环（双档常驻零漂移、免重刷 `.bi`）**：[layout.toml](../firmware/z52_c120/layout.toml) 将 `ram.patch_ext` 由 `768 KiB` 扩至 `1,024 KiB`（`0x0A16480000..0x0A1657FFFF`，低 `512 KiB` 功能区 + 顶 `512 KiB` SD 乒乓暂存，`WL_EFFECTIVE_CODE_MAX = 1.5 MiB / 1,572,864 B`），同步更新 [z52_patcher.html](../tools/z52_patcher.html)、[sd.py](../tools/ptp/sd.py) 与边界回归测试；静态模式经 `TargetBudgets.static_code_limit_va (0x40A80000)` 收紧代码洞上限，并在含 `gate` 时由 `gen/z52_dispatch.c::z52_static_early_reset_trampoline` 在冷启/暖唤醒先清零已分配 `patch_ext` 槽再转入常驻 `z52_gate_early_reset_trampoline`（不改常驻源码一字节）。
- **局部有界 Arena 原语与递归页面树规划**：新增 Pure-RO 头文件 [z52_arena.h](../runtime/services/z52_arena.h)（`init`/`alloc`/`alloc_zero`/`mark`/`rewind`/`reset`/`contains_live`，防溢出/跨池/重复回退/旧句柄）；[ui_schema.py](../z52patch/ui_schema.py) 新增 `SubPageSpec`、`FilePickerWidget`、单源 `WIDGET_METADATA` 与 `analyze_page_tree()`，[plan.py](../z52patch/plan.py) 统一完成递归可达控件链接、深度 `<= 8`、长面板/可达列表自动切 64 槽滚动池、`custom` 域 `c120_custom_menu_expand` 能力门控与 `ui_pool`（`64 KiB`）零消费者不分配/三分分区上界校验；物理移除 `builder.py` 冗余 UI 类型转发并将全部 `features/` 切至直引 `z52patch.ui_schema`，同步补录阶段 0 实测基线、时序图与交接清单至 [00_architecture.md](plans/fxcore_ui_v4/00_architecture.md#阶段-0-基线与完成条件核对c1-落盘)。

### PCNNP AF（PR #6 & UI 演进）

- **全站 `PanelWidget` 统一浏览/编辑两态、动态中文缺字净化与 XM6 暖唤醒自认领（双档常驻零漂移、免重刷 `.bi`）**：
  - 全站 6 个 `PanelWidget`（柔光、颗粒、LUT 强度、N-RAW 码率、实况照片、AI 识别增强）及 `ToggleWidget` 统一升级为**浏览/编辑两态**（[panel.c](../runtime/ui/widgets/panel.c) / [z52_menu_kit.c](../runtime/ui/z52_menu_kit.c) / [menu_gen.py](../z52patch/menu_gen.py) / 旧 `ui_bar_pngs.py` / 旧 `z52_ui_bars.c`，后于 C4 统一替换为 OpenVG 矢量绘制并物理删除）：浏览态 `←` 全站统一退回上级菜单、`OK`/右键按行类型进入原地编辑态（`stepper`/`radio`）、直接翻转开关（`toggle`）或压入嵌套子页（`subpage`），前后拨轮仍可快捷微调参数行；右侧进度条槽升级为 6 个原厂 `130×36` GRAY8 槽（`0x064A..0x064F`），小方块固定占用居中 `104 px`、两侧预留 `13 px` 箭头位，进编辑态展开 `◀ … ▶` 边界感知箭头且**不缩小或位移进度条**（行文本不加方括号、与进度条留足间距），同页其余行及右侧图标自动置灰且 `↑/↓` 锁定焦点、底栏切为「`← → 调节  [OK] 完成`」，`OK` 一次提交并留在浏览态不误退。
  - 在 [z52_i18n.h](../runtime/ui/z52_i18n.h) 与 [z52_menu_kit.c](../runtime/ui/z52_menu_kit.c) 新增 `z52_ui_sanitize_zh_ascii_cp()`，凡动态串含非 ASCII 命中 C1.20 中文字库 `face[2]` 时自动将缺失的 18 个 ASCII 字符（含 `_` → `-` 等）替换为 `face[2]` 已有字形，彻底根治中文行拼接下划线文件名出现缺字方块的问题（纯英文行保持 `face[0x10]` 原样不变）。
  - 在 [pcnnp_af.c](../features/photo/pcnnp_af/pcnnp_af.c) 新增 `xm6_find_known_profile()`：首次接管（`!xm6_backup_ready`）时自动识别 XM6 DRAM（活动段与非零 `.data.external.clone`）中跨休眠/暖唤醒或软重载保留的己方 3 组已知档位，根除重连/暖唤醒后主菜单误报 `冲突`（同时保持 active≠clone 与外部篡改 `777` 的严格熔断保护）。
- **单入口合并面板、`PanelWidget` `kind="subpage"` 嵌套子页与父菜单右值防遮挡（双档常驻零漂移、免重刷 `.bi`）**：在 Layer-2 UI 框架新增通用 `PanelRowSpec(kind="subpage")`（右对齐 `>` 箭头 PNG、动态 `value_label_fn`、`OK`/右键压栈 `ViewStack` 子页并在子页层自动以透明占位 PNG 屏蔽原厂图标槽），并为所有父菜单右列值控件 `0x4B19` 补上基于估算宽度与原厂 `fw_widget_set_align (0x40402FE0)` 的超宽自动右对齐向左扩展（短值维持居中对齐相邻原厂项，超 `104 px` 自动右对齐锚定 `x1=608` 彻底杜绝压住独立 `>` 箭头 `0x4B1A`）；[features/photo/pcnnp_af/feature.py](../features/photo/pcnnp_af/feature.py) 收敛为照片菜单唯一入口 **`AI识别增强`** / **`AI Subject AF`**，页内两行分别为 Row 0 `灵敏度` 3 格选择条与 Row 1 `SD模型 >` 嵌套文件列表（开机/进列表/`LEFT` 取消零读体，仅显式选中单文件时后台校验，并预留二期 NPU 接口 `z52_pcnnp_npu_apply_verified()` / `z52_pcnnp_npu_restore_stock()`）。
- **PR #6 底核**：[PCNNP AF](../features/photo/pcnnp_af/feature.py) 仅进 `debug`，沿用 `0x610d9399` 常驻（`release` `0xa0ec6e4a` 零漂移）。切档和恢复前对 XM6 活动段（`.data.external`）及 `crt0` 备份段（`.data.external.clone`）均执行 `dc civac` 刷新与双表一致性校验，备份段非零时先写备份段再写活动段，根除照片↔视频切换触发 XM6 `crt0_init_data_sections` 覆回原厂表与误报 `冲突` 的真机缺陷；拆分纯头验证器 [pcnnp_validate.c](../features/photo/pcnnp_af/pcnnp_validate.c) 并复用 [z52_mem.h](../runtime/core/z52_mem.h) 原语。

### PR #5 实机基线

Nikon Z5 II C1.20（`0xaba1064e`）实机已验证 H.265 10-bit 30p `3840×2560` 成片（HEVC SPS + `NCTG[0x0101]` 均 `3840×2560`）、无闪屏真实 3:2 待机预览、机内 3:2 ↔ `◎ LIVE` 双向流畅回放零卡死、以及视频拨杆开槽 04 3D LUT 回放 `◎ LIVE` 不再误叠滤镜；8-bit / 24p / 25p / DX 自动拦截待实机复核。

### FXCore（冻结 ABI v3）

- **Wave5 MoviePlay 解码回调多属主仲裁与回放管线旁路（[z52_w5_dec_cb.c](../runtime/drivers/z52_w5_dec_cb.c) / [plan.py](../z52patch/plan.py) / [z52_cam_state.h](../runtime/services/z52_cam_state.h) / [z52_lv_pipe.c](../runtime/drivers/z52_lv_pipe.c) / [photo_fx.c](../features/photo/photo_fx/photo_fx.c) / [live_photo_pb.c](../features/photo/live_photo/live_photo_pb.c) / [h265_opengate.c](../features/video/h265_opengate/h265_opengate.c)；双档常驻 Loader 零漂移、免重刷 `.bi`）**：
  - 实机定位 `3:2 .MOV` 退播时原厂 `0x40727F48 → 0x40CF67C8 → 0x40CFAC80` 会再次调用 `w5_dec_init` 却不再触发 `w5_open_01`，使 `FW_W5_DEC_CB_SLOT_VA (0x0A02FC5828)` 残留 `h265_opengate` 包装器并阻塞 `live_photo` 回放起播；新增 Layer-2 Pure-RO 仲裁驱动 `z52_w5_dec_cb`（按需分配 64 B 主 RAM、0 新增常驻槽、`OWNER_H265_OG` / `OWNER_LIVE_PHOTO` 独立登记、全清自动还原 `0x402FD08C`），并一次性消费 `W5_DEC_CTX+0x1C` 令牌，彻底根治 3:2 ↔ `◎ LIVE` 双向回放冲突。
  - 在 `z52_cam_state.h` 新增只读 `z52_cam_is_playback_active()`（`FW_CAM_MOVIEPLAY_ACTIVE_VA != 0 || FW_CAM_LV_MODE_VA == 11`），由 `z52_lv_pipe.c` 与 `photo_fx.c` 统一旁路回放与 MoviePlay 8-bit NV12 帧，修复视频拨杆开启自定义 3D LUT 时回放 `◎ LIVE` 实况照片被误叠滤镜的问题（实机验证通过）。

- **H.265 3:2 OpenGate（PR #5，[features/video/h265_opengate/](../features/video/h265_opengate/feature.py) / [z52_h265_og_addrs.h](../firmware/z52_c120/z52_h265_og_addrs.h) / [z52_pb_bridge_addrs.h](../firmware/z52_c120/z52_pb_bridge_addrs.h) / [test_h265_opengate.py](../tests/test_h265_opengate.py)；仅 `--profile debug`，`release` 常驻 `0xa0ec6e4a` 逐字节零漂移、`debug` 常驻升级至 `0xdd844dcc` 须重刷 `.bi`）**：
  - 合入 `h265_opengate`（512 B RAM、SNOR Word 2 bit 2、视频首屏菜单、仅 `--profile debug` 专属槽 `70..77`），通过 Pool 0x50 4 槽 `0xBB5600` 环（3 态原子事务锁防嵌套重入死锁）、Pool 0x49 容量校验、HEVC 编码器描述符白名单与 NCTG Tag `0x101` 封装，实现 FX H.265 8/10-bit `3840×2560` 24/25/30p 3:2 录制。
  - **实机根因修复（取景与待机）**：将 `dx_blocked` 改读真实生效画幅 `prop[0x2024]`（`0x0A03EB4B5C` / `lv_cfg+0x378`）；补全 6 个 6K `.data` 几何词同步（独立 `geom_swapped` 防与 `nraw_opengate` 冲突）与 `REC6` 已知原厂计划（`6064×1138` 等）豁免及每次 `og_plan` 重覆写；限定 `lv_compare` 仅在稳态视频 LV（`LV_MODE == 8`）触发修复菜单退出黑屏；复用现有槽 18（`0x40EA2CD0`，唯一调用点 `0x40F4D10C`）置位 `lv_cfg+0xCFC = 1` 解锁 6K 过采样待机 3:2 预览，0 新增常驻槽实现无闪屏真实 3:2 取景。
  - **实机根因修复（0 新增槽机内 MoviePlay 3:2 回放）**：定位实机回放态 `LV_MODE == 11` 且 DCF 将 3:2 `.MOV` 记为 `3840×2160` 导致 Wave5 `0x40C342DC` SPS 校验卡死；在已有槽 77（精准门控 `LV_MODE == 11` + `W5_DEC_CTX+0x14..+0x20` 键匹配 + 空闲态）预留 `3840×2560` 解码池并原子挂载纯 RAM `FW_W5_DEC_CB_SLOT_VA` 包装器，在 Wave5 打开（`flags & 1`）按 `MOVFS_P` 解封装真实尺寸同步 `IMPRSZ` 裁剪 `0x0A032E19F4 -> 3840×2560`（普通 16:9 UHD 立即恢复 `height = 2160`），并在 Wave5 关闭（`flags & 0x10`）即时自还原回调指针（与 `live_photo` 互不抢占）。
  - **测试对齐 `AGENTS.md`**：移除 PR #5 原带 2,750 行 x86 假硬件/RTOS 空壳桩与非法 mock `z52_ram_slots.h`，改写为 197 行原厂 ROM 58 挂点编码 + Pool 0x49/0x50/NCTG/UHD rate 表契约与 AArch64 Pure-RO 绑定测试。

- **电子快门 `SHTSND` 录音态死锁根治、首帧暖机绿屏过滤与实况菜单精简（[z52_cam_state.h](../runtime/services/z52_cam_state.h) / [shutter_sound.c](../features/audio/shutter_sound/shutter_sound.c) / [live_photo.c](../features/photo/live_photo/live_photo.c) / [live_photo_hooks.c](../features/photo/live_photo/live_photo_hooks.c) / [z52_wave5.c](../runtime/drivers/z52_wave5.c) / [feature.py](../features/photo/live_photo/feature.py)；双档常驻零漂移、免重刷 `.bi`）**：
  - 实机定位 `SHTSND`（TID `163`）在实况录音（`AUDIOAPL` 状态 `5`）期间被 `shutter_sound` 触发时，原厂音频管理器 `0x40E31188` 返回 `0x04102004` 而 `0x40F6FFA0` 仅认 `0x04102005`，导致 `0x0A03D200D8` 永久卡 `1` 并无限死等 `CapSsEf`（[P-AUD-01](PITFALLS.md#p-aud-01-电子快门无声)）。
  - 在 `z52_cam_state.h` 新增只读 `z52_cam_is_audio_busy()`，`shutter_sound.c` 遇录音态（`0/4/5`）立即置 `0x220A = 0` 且不覆写音量/不提前锁存，回空闲 `1` 立即恢复；`live_photo.c` 在 `z52_audio_rec_start()` 前先静默 `FW_SHUTTER_VOL_VA` 并在 `lp_stop_audio_wait()` 后还原，同时物理移除无效的「快门静音」菜单行并退役 SNOR 键 `0x0803`（释放 Word 2 bit 1）。
  - 在 `live_photo_hooks.c` 的槽 53 入口增加 4 带 8 点 UV 合法性抽查（过滤冷启/退菜单最初 ~130 ms `U < 16 && V < 16` 的全零暖机帧）与 2 帧过渡跳过，并在 `z52_wave5.c` 将借出的 4 个 NV12 输入槽 UV 预填为 `0x80`（中性黑），避免首个 IDR 编入绿屏参考帧。

- **连续实况照片回放 EOF 卡死根治、冷启首张时长保障、删图同步与流水线连拍（[z52_live_mux.c](../runtime/codecs/z52_live_mux.c) / [z52_live_mux_android.c](../runtime/codecs/z52_live_mux_android.c) / [z52_live_mux_apple.c](../runtime/codecs/z52_live_mux_apple.c) / [live_photo_pb.c](../features/photo/live_photo/live_photo_pb.c) / [live_photo_pb_sync.c](../features/photo/live_photo/live_photo_pb_sync.c) / [live_photo.c](../features/photo/live_photo/live_photo.c) / [live_photo_hooks.c](../features/photo/live_photo/live_photo_hooks.c)；`release` `0xa0ec6e4a` / `debug` `0xf95f840f` 常驻双档逐字节零漂移、免重刷 `.bi`）**：
  - **对齐原厂 `mvhd.timescale = 30000` 与 `Vf % 3 == 1` 裁 1 帧护栏（[P-PB-02](PITFALLS.md#p-pb-02-cfr-总帧数-vf--3--1-触发原厂-movieplay-eof-死锁)）**：CFR 模式下 `mvhd`/`vide.tkhd`/`vide.mdhd` 统一采用 `timescale = 30000, duration = count * 1001`，并在遇 `count > 1 && (count % 3 == 1)` 时裁去 1 个尾帧（`33 ms`，对齐 `count % 3 == 0`），规避 EXPEED 7 原厂 MoviePlay 在 `Vf % 3 == 1` 时的 EOF 死锁（22/22 实机样本 100% 吻合）；`soun.tkhd` 向下取整且 AAC/LPCM 截齐 `<= floor(视频时长)`，Apple `mebx` 同步使用 `mvhd` 时基；[live_photo_pb.c](../features/photo/live_photo/live_photo_pb.c) 补勾 `vtable+0x18`（`0x4071DBF4` / `0x406C7530`）媒体直读封装。
  - **回放删图实时同步与多轮游标清理（零常驻槽）**：`z52_lp_pb_bg_step()` 追踪当前回放原图路径，单图删除后立即核验原图消失并卸载 `DCIM/100LIVE_/` 伴生文件；同时监测卡上原厂 DCF 目录表总文件数下降（覆盖多选/网格/全删），`lp_pb_reconcile_live_dir()` 通过 `recon_skip` 游标与单次最多 16 轮连续批扫彻底清理超 32 项的受管 `LIVE####.{JPG,MOV}` / `LVP_####.JPG` 孤儿文件；安卓模式下优先探测 `LVP_####.JPG` 防止旧日期 `.MOV` 串播。
  - **采集→混流流水线交接、冷启抢占加固与短预录时长补足**：`lp_worker_step_capture()` 在将冻结缓冲交接给 `mux_task` 后立即释放 `capture_state -> IDLE`（保留 `mux_state == IDLE` 门控防踩冻结缓冲），将最短连拍触发间隔由 `~2.6 s` 缩至 `~1.5 s`（徽标黄灯同步覆盖 `mux_state != IDLE`）；[live_photo.c](../features/photo/live_photo/live_photo.c) 与 [z52_wave5.c](../runtime/drivers/z52_wave5.c) 引入 `SEQ_CST` Dekker 屏障与 `worker_busy == 0` 后的二次 `z52_w5_close()`，已实机验证根除冷启刚进取景半按快门触发槽 46 抢占时取景花屏重启；同时将槽 46 `imb_layout_check` 冷却缩至 `500 ms`（视频/回放抢占保持 `2.0 s`），并在预录偏短（窗口 `< 75` 帧）时将后录弹性延长至最多 `2.2 s`，避免冷启半按后首张实况偏短（`~1.3 s`）。

- **无密钥 `--eg-only` QEMU 构建模式（PR #4，[patch.py](../patch.py) / [builder.py](../z52patch/builder.py)；纯构建工具，常驻与动态补丁逐字节零漂移）**：
  - `PatchBuilder` 在缺少 `local/keys_backup/` 或 `local/origin_bin/` 时自动回退读取 `local/unpacked_z52/<stock_eg_filename>`（仍由 `Image` 强校验原厂 `MAIN` 长度与 SHA-256）；新增 `--eg-only` 支持 `--build-loader` 与静态构建输出 `eg2270_*.bi` + `manifest.json`（及 `loader_manifest.json`）并跳过加密 `.bin` 重打包，与 `--emit-fxpatch`/`--build-patch` 互斥；无密钥未传 `--eg-only`/`--dry-run` 时在创建输出目录与写盘前即时拒绝。

- **跨平台离线 HTML `.fxpatch` 还原器（[z52_patcher.html](../tools/z52_patcher.html)；纯宿主工具，常驻与动态补丁逐字节零漂移）**：
  - 新增零外链、严格 CSP（`default-src 'none'`）的离线单文件图形界面工具，与 [cipher_patch.py](../z52patch/cipher_patch.py) 1:1 校验对齐（严格 Stored-ZIP / RFC 8259 JSON / 纯 JS SHA-256 兼容 `file://` / 默认 `.DO_NOT_FLASH` 安全后缀），附带中英文切换、系统深浅色与可选 `WL.PATCH`（`WL52` / ABI v3 / Pure-RO / CRC32 / `loader_id`）配对核验；同步在 [test_cipher_patch.py](../tests/test_cipher_patch.py) 补齐 Node.js 离线引擎对齐与篡改回归测试，并更新中英文 README。

- **连续实况照片 Stage 3A/3B/3C（Nikon 兼容双格式混流 + Apple/纯 Android 机内有声回放 + 独立对抗审查加固；`release` `0xa0ec6e4a` / `debug` `0xf95f840f` 常驻双档逐字节零漂移、免重刷 `.bi`）**：
  - **Nikon 兼容混流器（[z52_live_mux_nikon.c](../runtime/codecs/z52_live_mux_nikon.c) / [z52_live_mux.c](../runtime/codecs/z52_live_mux.c) / [z52_live_mux_apple.c](../runtime/codecs/z52_live_mux_apple.c) / [z52_live_mux_android.c](../runtime/codecs/z52_live_mux_android.c)）**：落地 SPS `conformance_window` 裁剪（`1280×864 → 1280×852`）、真实 PTL `hvcC`、每帧 3 B HEVC AUD、IDR GOP 分 chunk、`30000/1001` CFR 与 `udta/NCDT`（`NCHD` + `NCTG` + 冻结窗口 `320×212` 缩图编码的 4 张 4:2:2 基准 JPEG + `NCDB`）；Apple `.MOV` 使用 24 B `ftyp 'niko'` 并将 `trak(mebx)` 严格置于 `moov` 末尾（兼顾 iOS 封面时间与机内内存裁剪）；Android `LVP_####.JPG` 内嵌 28 B `ftyp 'niko'` + `mp4a` AAC-LC（24 帧分 chunk）+ `udta/NCDT`（`0x31=2, 0x33=16, 0x34=48000`），保留完整 Google XMP / OPPO `oplus_8388608` / Samsung `SEFT`；同步修复 [z52_wave5.c](../runtime/drivers/z52_wave5.c) NV12 槽位按 32 行对齐避免相邻槽位 UV 越界。
  - **Stage 3A/3B/3C 回放桥与纯 Android Tail-View（[live_photo_pb.c](../features/photo/live_photo/live_photo_pb.c) / [z52_pb_bridge_addrs.h](../firmware/z52_c120/z52_pb_bridge_addrs.h)）**：新增冷启 `DCIM/100LIVE_/` DCF 内存表剔除；回放 `mux_task` 异步按盒结构校验 `LIVE####.MOV` 并自动回退探测纯 Android `LVP_####.JPG`（解析末尾 `SEFT` 定位 `[mp_base, mp_len)`），经 `z52_osd_badge` 独立槽 2（`y=204`，与取景槽 1 `y=168` 彻底分离）显示 `◎ LIVE` 徽标；按 `REC` 经 DCF 节点 `format_mask`（MOV `bit 5` / MP4 `bit 7`）+ 槽 21/22/23 + 纯 RAM 包装（`FW_W5_DEC_CB_SLOT_VA` 同步 Wave5 解码几何与 `FW_MOVCS_CROP_WH_VA` `IMPRSZ` 源裁剪至 `1280×852`、持久化 `FW_NCTG_VTABLE_VA` / `FW_MP_VTABLE_VA` `open/read/seek` 提供 Apple 8 字节 SWAR `moov` 裁剪与 Android Tail-View 虚拟切片）启动原厂 MoviePlay `0x05CD`。
  - **独立对抗审查加固与实机稳定性收口（C1–C4 / H1–H5 / M1 / M3 / M5 / L1 / L3 + `P-PB-01`）**：`lp_pb_app_active_wrap` 优先处理 `EXIT_0/1` 并移除 `0x4063A824` 返回后的嵌套 `page_lock`/`goto_page_ex`/`0x06EC` 重载，`lp_pb_check_exit` 严格等待 `FW_W5_VDI_BASE_VA == 0` 排空后再还原 MoviePlay 虚表；写盘前自动清理托管目录 `DCIM/100LIVE_/` 内同号陈旧 `LIVE/LVP_` 伴随文件解决删图重号首张缺失（不动原厂 `DCIM/NNNNCZ52/`）；`Both` 模式抢占将 SD 读写切片降至 `256 KiB` 并在每帧/每次 I/O 边界检查取消，配合 `4.0 s` 排空上限消除拍后秒按回放卡死；`redirect_active` 升为 3 态原子生命周期，`z52_imb_release` / `z52_w5_open` / `z52_lp_pb_cache` 全线原子加固。
  - **通用面板交互与原厂 4 态开关升级（旧 `z52_ui_bars.c` / [z52_png_service.h](../runtime/drivers/z52_png_service.h) / [z52_menu_kit.c](../runtime/ui/z52_menu_kit.c) / [menu_gen.py](../z52patch/menu_gen.py) / 旧 `ui_bar_pngs.py`，后于 C4 升级为 OpenVG 矢量开关并物理删除）**：`Z52_UI_BAR_TOGGLE` 改为运行期直查原厂 PNG 资源表 `0x1259..0x125C`（`96×46 RGBA` 黄灯 ON / 灰灯 OFF 及半透明置灰态，零原厂素材拷入补丁并物理删除旧合成开关生成器）；同步原厂全局禁用表 `fw_menu_set_item_disabled`，为所有 `PanelWidget` 落地上下键自动跳过灰显行及禁用行 `OK`/触屏不退出并弹回启用行；实况菜单录音/快门静音升级为二值开关，父菜单改用紧凑短标（`关 / Apple / 安卓 / 双模`）。

- **跨平台（EXPEED 6/7）核心原语抽象与收口（Phase 1–3；`release` `0xa0ec6e4a` / `debug` `0xf95f840f` 双档常驻逐字节零漂移、免重刷 `.bi`）**：
  - **Phase 1（后端/内存/运行态/RTOS）**：新增 [fw_platform_backend.h](../firmware/z52_c120/fw_platform_backend.h) 收敛 EXPEED 7 / TOPPERS-FMP 平台后端（`z52_pa_t`/`z52_irq_flags_t`/Cache/屏障/计时/RTOS 映射）；扩充 [z52_mem.h](../runtime/core/z52_mem.h)（`__may_alias__` 修复 `z52_mem_copy64()` 严格别名 UB 并补 4B 快路径，新增屏障/volatile 拷贝/MMIO/计时原语，全量迁走非驻留裸 `dmb ish*` 并删除测试正则 hack）；新增 [z52_rtos.h](../runtime/core/z52_rtos.h)（3 态幂等 `z52_rtos_task_spawn_once`、零内核对象任务态轻同步与临界区，将 `live_photo.c` 拆为独立 `cap_task`/`mux_task` 修复部分失败踩栈 bug 且保持原调度节奏不变）；新增 [z52_cam_state.h](../runtime/services/z52_cam_state.h) 并物理删除同址重复宏 `FW_OG_SHOOT_MODE_VA`、`FW_STILL_MOVIE_REC_STATE_VA`、`Z52_SILENT_MODE_VA`。
  - **Phase 2（构建助手/IMB/OSD 徽章/CRC32）**：在 [target.py](../z52patch/target.py) 新增 `TargetProfile.make_hook()` 穿透替换全部 9 个 `feature.py` 手拆挂点样板并清除 `Z52_C120_PROFILE` 默认参数，由 [builder.py](../z52patch/builder.py) 生成 `Z52_TARGET_ID` 替换 `z52_ptp_debug.c` 硬编码目标名；新增 [z52_imb.h](../runtime/drivers/z52_imb.h)（分离 `.pa`/`.va`）迁移 `z52_wave5.c`/`live_photo.c`；新增按需链接左栏固定槽位徽标引擎 [z52_osd_badge.c](../runtime/drivers/z52_osd_badge.c) 迁移 `photo_fx`/`live_photo`（冻结 `z52_osd.{h,c}` 零改动）；新增 64 B 查表流式 [z52_crc32.c](../runtime/services/z52_crc32.c) 替换全部 7 份非驻留实现并物理删除 `z52_lut_io.c`，于 [z52_lut_io.h](../runtime/services/z52_lut_io.h) 收口 `z52_lut_scratch_try_lock/unlock`。
  - **Phase 3（独立对抗评审与文档同步）**：完成 4 项硬实证对抗评审（0 BLOCKER，补强 `z52_rtos_sem_post`/`event_set_bits` `SEQ_CST`、`z52_imb_borrow` 零 PA 拒绝与 `z52_osd_badge_sync` 无符号槽位校验），全仓旧接口/重复宏/裸屏障/硬编码目标名零残留，同步收口 `AGENTS.md` 与架构/状态文档。

- **连续实况照片 Stage 2（48 kHz 立体声录音 + Apple `lpcm` / Android `mp4a` AAC-LC 双标准混流 + 快门静音；常驻一次性合入槽 10/15/18/21/22/23，须重刷 `.bi`，后续 Stage 3 免再重刷）**：
  - **目标与驱动层**：新增 [z52_audio_rec_addrs.h](../firmware/z52_c120/z52_audio_rec_addrs.h)、[z52_pb_bridge_addrs.h](../firmware/z52_c120/z52_pb_bridge_addrs.h) 与 Pure-RO 录音驱动 [z52_audio_rec.c](../runtime/drivers/z52_audio_rec.c)（复用原厂 SoundTest 消息 `0x42030101..10B` 与原厂 1 MB DMA 环 `0x0A03352BF0`，无锁回调暂存 + worker 线程 WM8962 R21/R22 取消静音/还原，槽 10 抢占守卫放行 `0x4203010F` 快门/提示音）。
  - **编码与混流层**：新增独立零依赖 Pure-RO ISO 14496-3 AAC-LC 48 kHz 立体声编码器 [z52_aac_enc.c](../runtime/codecs/z52_aac_enc.c)（512 点 FFT MDCT + Codebook 11，`AudioSpecificConfig = 0x11 0x90`，`<256 B` 栈）；升级 [z52_live_mux.c](../runtime/codecs/z52_live_mux.c) 支持 Apple `.MOV` 三轨（`hvc1` + `mebx` + 24-bit LE `lpcm`）与 Android `LVP_####.JPG` 双轨（`hvc1` + `mp4a`/`esds`），音频关闭或缺失时自动回退纯视频。
  - **菜单、设置与 Stage 3A / 双线程零 UAF 优化**：`live_photo` 升级为 `PanelWidget` 子面板（格式 / 实况录音 / 快门静音），新增 SNOR W2 bits 0–1（`live_photo.audio_off`、`live_photo.shutter_mute_off`），扩展 RAM 槽增至 `14,336 B`，零常驻槽实现 `FW_SHUTTER_VOL_VA` 录音期间静音并自动恢复；拆分为双线程（`cap_task` pri 180 / `4,864 B` 栈专职 Wave5 + 音频滚环，`mux_task` pri 185 / `4,096 B` 栈专职 AAC-LC + SD 写卡），以单一原子 CAS 状态机 `mux_state`（`IDLE/PENDING/RUNNING`）+ `lp_mux_cancel_and_drain` 严格保证仅在两线程均归零后才释放 `PID 0x29`（根除 UAF 花屏），含 WM8962 热唤醒全零块掉电自愈、64-bit 拷贝、循环 `yield`/取消与 `0.5 s` IDR；Apple 与 Android `LVP_####.JPG` 统一归口 `DCIM/100LIVE_/`（对齐 Z8 保持主目录零重复）并挂载槽 15（`dcf_dir_filter`）；Stage 3B 回放徽标与 3C REC 机内播待推进。
  - **架构与拆 TU 收口（常驻双档零漂移）**：将 `z52_mem_now_us()` / `z52_mem_zero()` / `z52_mem_copy64()` 收敛至 [z52_mem.h](../runtime/core/z52_mem.h)、将 `fw_rtos_task_attr_t` 与 `z52_audio_rec_addrs.h` 统一归口 [fw_api.h](../firmware/z52_c120/fw_api.h)、在 [z52_audio_rec.c](../runtime/drivers/z52_audio_rec.c) 封装 `z52_audio_rec_should_preempt()` 消除业务层消息号泄漏；将 `z52_live_mux.c`（1,219 行）拆为 `z52_live_mux{,_apple,_android}.c` + `z52_live_mux_internal.h`，将 `live_photo.c`（1,188 行）拆为 `live_photo{,_dcim,_hooks,_menu}.c` + `live_photo_internal.h`（同时删废弃 `dir_len` 并收敛测试 `RELEASE_LOADER_ID` 单源基线）。

- **连续实况照片 Stage 1（EXPEED 7 Wave5 硬件 HEVC + Apple/Android 双格式；常驻新增槽 14/46/48，须重刷 `.bi`）**：
  - **目标与驱动层**：新增 [z52_wave5_addrs.h](../firmware/z52_c120/z52_wave5_addrs.h)（21 项 C1.20 实机核验 Wave5 入口/状态表地址）与 Pure-RO 驱动 [z52_wave5.c](../runtime/drivers/z52_wave5.c)（空闲客户端 4、`1280×852 @ 20 Mbps` 8-bit HEVC Main、2×2 双线性 Y/UV 缩放、按需借用 `PID 0x29` 并在槽 14/46 抢占时原子释放 + 2 秒冷却）。
  - **封装与业务层**：新增 Pure-RO 编解码封装器 [z52_live_mux.c](../runtime/codecs/z52_live_mux.c)（Apple QuickTime `.MOV` + `mebx` + 原位 MakerNote `0x0011` UUID 保 MPO；Android 单文件 JPEG + `804 B` Google XMP + MP4 + `SEFT` + `oplus_8388608`，支持 Z5 II `64 KiB` APP1 + `102 KiB` SOS 头部与 `415 B` HEVC SPS）及 [features/photo/live_photo/](../features/photo/live_photo/feature.py)（12 KiB 扩展 RAM、SNOR W4 bits 10–12、照片菜单 `OFF / Apple / Android / Both`、Slot 53 WB `DC CIVAC` 30 fps 乒乓无撕裂快照、prio 181 后台任务）；Stage 1.5 加固（常驻零漂移）：按 C1.20 ROM（`0x40888128..0x408881A4`）核验的位域直接解包 `file_id`（`slot/dir_num/file_num`）精确匹配双卡槽与自定义目录/前缀，改用单飞状态机自然合并连拍/备份卡写盘并超时释放纯 RAW 挂起，新增取景页 `LIVE` OSD 状态徽标（白框待命 / 黄框后录合成，切模式自动擦除），并优化 [z52_wave5.c](../runtime/drivers/z52_wave5.c) 64-bit 码流搬移。

- **FXCore 全仓架构重构与收口（阶段 ①–③；`release` `loader_id = 0x45d3ec03` 与 `debug` 常驻双档全程逐字节零漂移、免重刷 `.bi`）**：
  - **阶段 ①（`debug` 模块化拆薄与目标去硬编码，`907dce0`..`ada9709`）**：将 `ptp_debug` 拆为 `z52_ptp_{debug,usb,mem,wp,fs}.c`，将 `observer` 拆为 `z52_observer.c` + `z52_obs_{sample,hotprobe}.c`；将 `tools/ptp/shell.py` 拆分为 `shell.py` + `cmd_debug.py` + `cmd_fs.py`（零转发壳），抽取 `rtos.py` / `analysis.py` 共享逻辑并消除 `tools/ptp/` 中 `z52_c120` 裸地址硬编码；测试拆分 `test_ptp_{firmware,host}.py`。
  - **阶段 ②（目标单一事实源与 `--target` 解耦，`bffda52`..`ae27b5c`）**：收敛测试公共夹具至 `tests/helpers.py`（物理删除旧过渡夹具与旧基线重复用例）；`firmware/z52_c120/layout.toml` 与 `builder.py::emit_target_headers()` 统一生成 `gen/z52_memory_map_gen.h` 与 `gen/z52_fw_addrs_gen.h`，合并原独立 OpenGate Python 地址表并删除重复裸地址宏；全仓构建/工具改为经 `z52patch/target.py::load_target()` 加载，新增 `patch.py --target <id>` 与 `tools/z52_ptp.py --target <id>`，`plan_build()` 拆分为聚焦子阶段，`test_architecture_audit.py` 硬守零直接 `firmware.z52_c120` 导入与零跨功能包含。
  - **阶段 ③（构建器/QEMU 归口、C 巨石拆分与文档对齐，`59db537`..本提交）**：在 `z52patch/linker.py` 抽取共享 AArch64 重定位器并消除 `wl_patch.py` 重复实现；将 `wl_patch.py` 拆分为 `slots.py` + `manifest.py` + `wl_patch.py`（零 Compat Shim）；将 `menu_gen.py` 生成主函数拆分为内聚子函数；QMP/GDB/QSD2 与 `QemuSession` 单向收敛至 [tools/qemu_harness.py](../tools/qemu_harness.py) 并瘦身 [tools/z52_ctl.py](../tools/z52_ctl.py)；拆分四个 C 巨石文件（`z52_lv_pipe.c` + `z52_lv_lut3d.c`、`z52_isp_mipu.c` + `z52_isp_mipu_still.c`、`photo_fx.c` + `photo_fx_kernel.c`、`nraw_opengate.c` + `nraw_menu.c` + `nraw_hooks.c`）；同步全仓减法式文档重构。

- **UI 菜单修复与 500 ms 电子快门音导入（`db92f44`，常驻零漂移）**：
  - 修复 `0x113` FSFR 列表与面板控件 UTF-16LE 绑定、面板禁用态/进度条/闪屏问题；将 UI 共享区扩至 **16 KiB**（`0x0A1659C000..0x0A1659FFFF`），文本槽上限由 24 码元扩至 **40 字符**（文件浏览 38 字符 / 980 px）；[z52_wav_io.c](../runtime/codecs/z52_wav_io.c) 与 `shutter_sound` 支持最长 **500 ms**（`<=96,064 B` `.ZSM`，96 KiB 扩展 RAM 槽，兼容旧 7,776 B 文件）。

- **USB/PTP 调试通道三项端到端性能优化（Opt 2/3/4，仅 `--profile debug`；`release` 常驻 `loader_id = 0x45d3ec03` 零漂移、无需重刷，设计见 [DEBUG_TOOLING](DEBUG_TOOLING.md)）**：
  - **Opt 2（纯 C# 二进制帧 WPD 桥）**：[wpd_bridge.py](../tools/ptp/wpd_bridge.py) 移除每包 JSON/Base64 PowerShell 循环，改为 C# `RunBinaryLoop()` + `ExecRaw()` 原生二进制流直通（`Z52WPD1\n`、直接 `Marshal.Copy`、16 MiB 帧上限、`TRANSFER_CONTEXT` `finally` 释放与 Python `Ctrl-C`/断流自动销毁）。
  - **Opt 3（2×256 KiB 异步乒乓写 + 后台预读）**：[layout.toml](../firmware/z52_c120/layout.toml) 将 `ram.patch_ext` 扩至 `768 KiB`（256 KiB 功能 + 512 KiB 双缓冲，`WL_EFFECTIVE_CODE_MAX = 1.75 MiB`，零常驻 Loader 修改）；新增 `FXP2_CAP_FS_PIPELINE`（`1<<16`）、4 态 SPSC 异步写（`0=FREE→3=FILLING→1=QUEUED→2=WRITING`，免逐块 `FETCH`）与 `FXP2_FS_OPEN_FLAG_PREFETCH`（记录 `fs_file_size` 避免越界预读，消费时再提交统计）；`sd.py` 清理前复核录像态与槽位 `mount_gen`。
  - **Opt 4（TOPPERS/FMP 即时唤醒与真实时钟节拍）**：接入原厂 `fw_tslp_tsk (0x40186F2C)` + `fw_wup_tsk (0x401870B8)` 替代 `fw_dly_tsk(2)` 轮询（每 32 次忙循环让出 1 ms 防饿死低优先级任务）；`ptp_refresh_gate()` 改用 `CNTPCT_EL0`/`CNTFRQ_EL0` 严格按 50 ms 真实时间节拍轮询 `WL.DBG`。
  - **验证**：独立对抗审查（C1/H1/H2/M1–M3/LOW 1–4 闭环）；宿主 199 项 + QEMU 两套 USB/IP E2E + **实机 Nikon Z5 II C1.20（`WL.PATCH` `399,320 B, crc32=0x4795e359`）全 4 传输模式通过**：`--wpd`（8–16 MiB `raw_push=16.36–18.74` / `e2e_push=10.46` / `crc32=34.19–35.91` / `pull=13.09–13.44 MiB/s`，写/拉提速 3.0×–5.9× / 4.3×，100 RPC `123 req/s`）、`--usb`（8 MiB `17.93 / 9.93 / 34.67 / 10.17 MiB/s`，100 RPC `99.1 req/s` +42%）、`--ssh --wpd/--usb` 与全量 62 条 `shell` 命令 + 18 个 GDB RSP 包 + 23 条 `monitor` + `Z1`/`Z2`/`D` 全过，末态零异常。

- **通用交互调试终端、标准 AArch64 GDB RSP 实时桩、6 槽硬件断点与 `tools/ptp/` 模块化（仅 `--profile debug`；`release` 常驻零漂移）**：
  - **6 槽 3 核非停机硬件执行断点（[z52_ptp_wp.c](../features/debug/ptp_debug/z52_ptp_wp.c) / [z52_vbar_vec.S](../features/debug/ptp_debug/z52_vbar_vec.S)）**：支持 `DBGBVR0..5_EL1`（`EC=0x31`）+ 无阻塞 `snap_lock` 抓取完整 31-GPR + `SP`/`ELR`/`SPSR`/`FAR`/`ESR`/`TPIDR` 命中快照（`BP_SET`/`BP_CLEAR`/`DBG_SNAP`、`ptp_debug` RAM 37 KiB）；硬拒 Loader cave、原厂 VBAR、自有 `.text.vbar` 与 `.text` 向量处理器区间。
  - **统一终端与标准 GDB RSP（[z52_ptp.py](../tools/z52_ptp.py) / [shell.py](../tools/ptp/shell.py) / [gdb_stub.py](../tools/ptp/gdb_stub.py)）**：`tools/ptp/` 拆分为 8 个单一职责模块；统一单一入口支持彩色交互 `shell`（双栏 `help`、`clear`/`cls`、`cd -`、严格缺参校验，`NO_COLOR`/非 TTY 自动纯文本）、`gdb-stub`、`-c` 批量、符号/子命令 Tab 补全、`disasm`/`dump`/`find`/`strings`/`prop`/`cat`/`cancel`、全 128 槽 `trace`（微秒延迟表 + `--json`）与 `sample status|cancel`；GDB RSP 完整支持 `target.xml`、513 线程分页与批量 TCB 上下文缓存、`Z1`/`Z2..Z4`→`T05hwbreak`/`T05watch`/`T05rwatch`/`T05awatch` 与 AArch64 `vCont;s` 非停机视图步进、`monitor probe/trace/bt/prop/sysregs/crash/log/sd/sym/disasm` 与正常/异常断连自动撤防断点/热探针（已通过真实 GNU `gdb-multiarch` 17.1 实机全量验收与 40 命令 Shell 实机回归）；同步修复 `Fxp2Client._ensure_hello()` 在 `cancel()` 先行时漏填 `session_id` 的缺陷，并以标准库 `binascii.crc_hqx` 将 `tools/selftest.py` 缩短至 ~20 s。

- **Stage 3A/3B 观测器与热探针、Stage 3C 3 核 Watchpoint、256 KiB SD I/O 与 `layout.toml` SSOT（仅 `--profile debug`；`release` 常驻零漂移）**：
  - 新增 [layout.toml](../firmware/z52_c120/layout.toml) + [layout.py](../firmware/z52_c120/layout.py) 与 `patch.py --show-layout`（全 13 区无重叠校验与静态生成 `gen/z52_memory_map_gen.h`）。
  - 新增 [features/debug/observer/](../features/debug/observer/feature.py)：Pure-RO 48 KiB EventTrace 循环环（768 条、ABA 安全停机、离线调用树与分位延迟）、有界 LiveView NV12 ROI FrameSample 与 16 路只读 RX 跳板热探针（仅 System DRAM `.text` 单条 32-bit `B/BL` 原子热插拔与断线无损还原）。
  - `ptp_debug` 拆分为 `z52_ptp_{debug,wp,fs}.c`；在 `VBAR_EL1` IRQ 入口落地基于 `config_gen`/`cpu_synced_gen[4]` 的无锁 3 核同步与 `EL1t` 解屏蔽 `SPSR.D`；新增 FXP2 256 KiB SD 流式读写与机内物理回读 CRC32（实机 S1–S6 并发压测 23,955+ Watchpoint 命中零崩溃、108.7 MB 原厂固件机内 CRC32 `34.70 MiB/s`）。

- **`VBAR_EL1` 安全访存兜底、崩溃黑匣子与 `rtos_printf` 日志流（Stage 2B，仅 `--profile debug`；`release` 常驻零漂移）**：
  - 新增 2 KiB 对齐 16 槽 `VBAR_EL1` 异常表与 8 个无栈叶探针（仅 `EC=0x25` 命中探针区间时恢复返回 `ERR_FAULT`；意外崩溃写 4 KiB 黑匣子并无损转交原厂）；新增 `debug` 专属槽 68/69（`rtos_printf_log` / `rtos_mod_log`）与 16 KiB `nofp+nosimd` 日志环；实机通过真机 Data Abort 自动恢复（`ESR=0x96000004`）与 82 模块日志流验证。

- **无密钥密文差分补丁工具链（`z52.ciphertext-patch/v1`，纯宿主工具，常驻零漂移）**：
  - 新增纯标准库 [cipher_patch.py](../z52patch/cipher_patch.py) 与零第三方依赖 CLI [z52_patcher.py](../tools/z52_patcher.py)（`inspect`/`apply`，默认保留 `.DO_NOT_FLASH`、绝不覆盖已有文件、写后强制 `fsync` + 回读校验）；[patch.py](../patch.py) 集成 `--emit-fxpatch`（仅在 `verify_package_pair` 通过后生成，严禁包含密钥、盐或未改动原厂明文）。

- **LiveView 管线仲裁、运行库五目录收口与旧遗留清理（常驻 `loader_id = 0x45d3ec03` 零漂移）**：
  - 补丁侧运行库全部归位至 `runtime/{core,services,drivers,ui,codecs}/`（根目录零 `.c/.h`），新增 `z52_str` 切断 `runtime/codecs/` 对 `runtime/ui/` 的反向依赖；新增 [lv_gen.py](../z52patch/lv_gen.py) 与 `Feature.lv_requests()` 声明式 LiveView 管线仲裁，全功能迁走驱动发布/借用/去重 API（零直访驱动控制块）。

- **声明式控件、双语渲染与 7 功能菜单全量迁移（常驻零漂移）**：
  - 新增 [ui_schema.py](../z52patch/ui_schema.py)（`PageSpec`、`Text(zh, en)`、`Choice`/`Toggle`/`Panel`/`List`/`FilePicker`/`AssetManager` 控件）、[z52_i18n.h](../runtime/ui/z52_i18n.h) 与 [z52_widgets.c](../runtime/ui/z52_widgets.c)；[z52_menu_kit.c](../runtime/ui/z52_menu_kit.c) 全量切至 `fw_text_store_utf8` + `mode=4` 与按脚本隔离字库缓存（根治 `'q'` 缺字），补齐面板主/副拨轮 `0x2C9..0x2CC` 路由并完成 7 功能 12 菜单迁移。

- **类型化设置、卡上双副本配置与加强版 8 层 ViewStack（常驻零漂移）**：
  - 新增 [settings_catalog.py](../firmware/z52_c120/settings_catalog.py)、[settings_gen.py](../z52patch/settings_gen.py) 与 [z52_settings.c](../runtime/services/z52_settings.c)（构建期全局位片冲突/退役键校验与四态解码，7 功能 11 项 SNOR 设置全量迁移）；新增 [z52_card_cfg.c](../runtime/services/z52_card_cfg.c)（`Z5CF` v1 `CFG0/CFG1.BIN` 双副本交替校验、严格绑定 `(drive, mount_gen)`、录像停写、拔卡作废）；新增 [z52_view_stack.c](../runtime/ui/z52_view_stack.c) 固定 8 层栈与事件归一化路由。

- **统一 `TargetProfile` / `BuildPlan` 与槽 43 公共 PNG 服务（常驻零漂移）**：
  - 新增 [profile.py](../firmware/z52_c120/profile.py)、[target.py](../z52patch/target.py)（含非可刷模拟目标）与唯一规划入口 [plan.py](../z52patch/plan.py)（一次规划、只读消费、`profile`/能力门禁）；新增 [png_catalog.py](../firmware/z52_c120/png_catalog.py)、[png_gen.py](../z52patch/png_gen.py) 与 [z52_png_service.c](../runtime/drivers/z52_png_service.c) 统一解耦 `log`/`log_lut`/`photo_lut` 槽 43 图标覆盖。

- **Loader v3 定稿（需重刷匹配的 `eg2270_loader.bi` 并同步替换 `SD:/Z52/WL.PATCH`）**：
  - 常驻源归位并经 `RESIDENT_LOADER_SOURCES` 显式列举与 `assert_resident_symbols_clean()` 审计；ABI v3 扩展至 128 逻辑槽单入口（多订阅在补丁 `z52_wl_entry.c` 静态分发，状态页缩至 `2,480 B`），硬强制 Pure-RO（`data=0, bss=0`）。
  - 新增 0 逻辑槽被动核心服务 `sd_mount_state`（拦截 `fw_sd_mount_set_state @ 0x4088C364` 6 处 `BL`）维护奇偶 `mount_gen[2]`，`z52_fs.c` 补齐严格 `(drive, mount_gen)` 读写与 `Q → A → B` 单卷锁定探测（保留 8.3 短名回退）；确立 `--profile release|debug` 隔离（`release = 0x45d3ec03`、`debug` 独立 `loader_id` 并在版本页标注 `[DBG]`）。

## Loader v2（已停用）

| 日期 | 提交 | `loader_id` | 结论 |
| --- | --- | --- | --- |
| 2026-12-22 | `b09cf0b` | `0x2b168337` | 53/64 槽（98 点，29,144 B）：视频自定义槽升级为单模式 17³ NEON 3D LUT（`.ZVL` v3）并根治槽 17 双重处理；修复 H.265 伪色闪烁与 SNOR Word 4/5 误写；16 槽照片/视频 LUT 与快门音机内导入升级；+128 KiB 扩展 RAM 扩容。实机通过 H.265 24/30/60/120p、N-RAW、`g11` 开关、SDR/HLG 跳过与伪色。 |
| 2026-12-21 | 工作区 | `0xccee8139` | 新增 Stage-0 槽 12/13（53 槽 / 98 点）。照片 LUT 切换为原生 Neutral（`0x03C2`）完整 `0x158` B 配方 Stage-0 临时注入与 Stage-2 曲线隔离（实机验证切云创滤镜零串色）；纳入 [nx-jpeg](../tools/nx-jpeg/README.md)；取消 WL Flat 试验方案。 |
| 2026-12-20 | 工作区 | `0x89ac8530` | 完成照片柔光与胶片颗粒（`photo_fx`）：新增独立菜单与 Assist 下方 OSD 徽标；采用原厂 6 缓冲保留帧 `+0xA60` 路径 + 16 像素 NEON 叠加内核，实机 LCD/EVF 无闪烁；HSFC+ C15/C30 下自动旁路预览/徽标/JPEG；新增 SNOR Word 3（`0x0F2C`）持久化。 |
| 2026-12-20 | 工作区 | `0x89ac8530` | 新增 Still MIPU 槽 3/4/7/9（51 槽 / 95 点）。`z52_isp_mipu` 支持静照 `MIPU`（`0x15100000`）2A 硬件调色与 4 档强度菜单，移除旧 JPEG CPU 查表，实机单拍/连拍/预拍通过。 |
| 2026-12-19 | `5922707` | `0x4aef27e1` | 新增 HUD 槽 43/44/63；`False color` 与 `Video Log LUT` 移至视频菜单首屏；HUD 统一显示 `6.0K`/`4.0K` OpenGate 图标、`S·LOG3`/`LOG3G10` 与 `(FC)`/`(LUT)` 徽标；修复首次进菜单标题空白（[P-UI-04](PITFALLS.md#p-ui-04-首次进入菜单时标题空白)）。 |
| 2026-12-18 | `0df1cbc` | `0x4aef27e1` | `raw_precapture` 并入 `full` 预设。 |
| 2026-12-18 | `1d5e951` | `0x04154f3f` | Loader 改为等待原厂 SD 初始化完成标志（[P-LDR-04](PITFALLS.md#p-ldr-04-首次加载时的-sd-探测)）；修复快速关开机释放模式栏不弹与视频预设回退（[P-PWR-02](PITFALLS.md#p-pwr-02-快速关开机后释放模式栏不弹)、[P-PWR-03](PITFALLS.md#p-pwr-03-关机后视频预设回退)）。 |
| 2026-12-18 | `ea8cc92` | `0x14610660` | 新增 UI/HUD 槽 37–42（44 槽 / 82 点），C15/C30 下解锁 `0x01A` 画质行与 `0x02D` 三项选择。 |
| 2026-12-18 | `e1cbf83` | `0xf8804223` | 修复 RAW 预拍拍后卡死（[P-STILL-01](PITFALLS.md#p-still-01-raw-预拍拍后卡死且无文件)）；增加 `NO_FILE`/`READ_ERR` 有界重试，LUT 关闭时启动不探测 SD。 |
| 2026-12-18 | `6f59a03..937519c` | `0x325d8374` | 确立 Loader v2（ABI v2、稀疏逻辑槽 38/73、`b_cond_skip`、结构化 manifest 与原子发布），实现 `runtime/z52_still` 与 `raw_precapture`，清除全部 v1 兼容代码；技术细节见[静照专题](reference/STILL_CAPTURE.md)。 |

## v1 时代（已停用）

ABI v1 每物理点占一槽（上限 64），以下 ID 均不可用于现行 Loader：

| 日期 | `loader_id` | 里程碑 |
| --- | --- | --- |
| 2026-12-17 | `0x2bad793d` | 63/64 槽：确立常驻零策略边界（槽 19/62 回归通用），Multi-Log 实机 40 色 ΔE00 校准（见[ISP 专题](reference/ISP_COLOR.md#视频录制曲线)），修复 LUT 锁清零（[P-CLR-03](PITFALLS.md#p-clr-03-lut-槽全显示-empty)）与电子快门无声（[P-AUD-01](PITFALLS.md#p-aud-01-电子快门无声)），补发 N-RAW 同尺寸换画幅取景重建。 |
| 2026-12-17 | `0x66fbc9fa` | 53 槽版：确立三引擎分工（照片 `MIPU_LV`、视频监看 DISP、伪色 WB 别名）。 |
| 2026-12-16 | `0x1867c68e` | 18 槽初版：跑通“常驻 Loader + SD 卡 `WL.PATCH`”动态加载架构。 |
