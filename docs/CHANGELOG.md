# 变更记录

按时间倒序，只记录关键版本里程碑与结论。具体 CRC 与产物见同版 `manifest.json` / `loader_manifest.json`，故障细节见 [PITFALLS](PITFALLS.md)。

`loader_id` 改变时须重刷匹配的 `eg2270_loader.bi`，并同步替换 `SD:/Z52/WL.PATCH`。

## 当前版本

| 项 | 值 |
| --- | --- |
| 日期 / 分支 | 2026-12-31 · `main` · **`v2.0.0-fxcore` 发布准备：照片/视频 LUT 流式三线性/四面体+连续 CPXS+Bayer 抖动去断层、S-Log3/Log3G10 回放元数据偏移修复、OSD 2 ms 徽标守护与离线 HTML 还原器同步（双档常驻 Loader 逐字节零漂移）** |
| 常驻 Loader (`release` / `debug`) | FXCore / ABI v3（**本次常驻逐字节零漂移，已刷同版 `loader_id` 仅替换 `WL.PATCH` 即可**；从旧版升级须先按 [P-LDR-05](PITFALLS.md#p-ldr-05-已加载-debug-补丁时直接机内刷机卡死在-2030) 进纯原厂态重刷匹配 `eg2270_loader.bi` 并同步替换 `WL.PATCH`）：`release` **`0xa1ded303`**（80 / 128 槽，167+9 点，cave `38,308 / 180,224 B`，`Z5_2_0120_loader.bin.DO_NOT_FLASH` `VERIFIED`）；`debug` **`0x9ecb479b`**（86 / 128 槽，179+9 点，cave `38,900 / 180,224 B`，`Z5_2_0120_loader.bin.DO_NOT_FLASH` `VERIFIED`）。`WL.SKIP` 不可撤销常驻刷写。 |
| 动态补丁 (`debug full` / `release full`) | `debug full`（14 模块，含 `ptp_debug`, `observer`）：`759,912 B`（`code = 759,848 / 2,621,440 B, data = 0 B, bss = 0 B`，`crc32 = 0x63c686d8`，`primary = 23,552 / 44,800 B, ext = 103,424 / 114,688 B, patch_ext = 359,808 / 1,572,864 B` + 2,048 KiB 共享暂存池）；`release full`（12 动态模块）：`685,624 B`（`code = 685,560 / 2,621,440 B, data = 0 B, bss = 0 B`，`crc32 = 0xd6f36fc4`，`primary = 23,552 / 44,800 B, ext = 0 B`）。 |
| 验证 | **宿主**：`selftest.py` 278 项全量通过（36 模块，含照片/视频 LUT 去断层、S-Log3/Log3G10 回放偏移、离线 HTML 还原器与 `check_docs` 0 问题）；双档 `.fxpatch` 经 `z52_patcher.py` 逐字节还原校验通过。**QEMU**：无头 QEMU 中英文验证 FXCore UI v4、`h265_bitrate` 5 格指示条、`pcnnp_af` 闭门读写回滚与 `debug` 档 USB/IP 调试。**实机**：`release`/`debug` 核心功能全链已实机确认，全程 `Blackbox = 0`。 |

### 2027-01-01 v9：B槽资产身份改用挂载代次，修复LUT槽位删除报“存储卡已变更”（实机确认正常）

- **实机反馈**：写入v8并清除旧照片LUT恢复记录后，相机删除旧LUT槽位仍显示“存储卡已变更”，对应`Z52_ASSET_ERR_STALE_MOUNT`。卡内`CFG`证据显示相机在B槽新选择曾把`0a000000000000000000000000000000`写为硬件CID；v6安全清卡在B槽删第一项后误停及本次资产操作失败都指向同一事实：Z5 II C1.20的真实B槽缓存CID不能作为稳定的跨操作身份。
- **修正范围**：`z52_file_browse.c`的native回退CID读取和`z52_asset_svc.c`的native回退CID读取统一调用`z52_browse_native_cid_available()`。真实固件无注入I/O时，A槽继续读取并逐次核对硬件CID；B槽返回“无CID”，由Loader `mount_gen`防止热拔插/槽内换卡，并用完整文件CRC/大小/恢复记录一致性复核内容。QEMU/host测试显式注入的`read_cid`回调保持原样，因此原A/B双卡与CID交换对抗测试继续有效。
- **影响与边界**：此修正覆盖照片LUT、视频监看LUT、快门声和PCNNP共用的资产浏览/导入/删除/恢复路径。B槽此前由v8写入`HAS_CID`的恢复记录会因native live CID改为不可用而进入`RESELECT`，需重新选择；无CID的现有快门声恢复记录可继续用drive+完整CRC验证。B槽跨冷启不能靠硬件CID区分两张内容完全相同且槽号相同的卡，这是规避不稳定CID的明确代价；A槽身份保护不降级。安全清卡自身仍保持v8真实面板退出修复，仅版本号升为9用于产物识别。
- **产物/验证**：`full + desqueeze + safe_wipe` v9为712,492B，SHA-256 `a52b94a490983acf0fc3de3fd5c53e8ba34cabf1cb5fecd9d0581e4a80014ec1`，清单SHA-256 `41c2b2293f3a0be152996f385324c0f5bebeaea0ab721fe119856880838a40c5`，CRC32 `0x445b77c4`，code/data/bss `712,428 / 0 / 0B`，14模块、154 hooks、12 ticks、14 menus、34个runtime数据补丁。定向45项通过（2项因缺原厂素材跳过），全仓285项中271通过、14跳过；独立解包与QEMU成功。
- **实机确认**：用户写入v9后反馈“现在一切正常”。此前卡内检查确认v8安全清卡已实际删除B卡36张JPG，`DCIM`仅余非媒体`NC_FLLST.DAT`；v9则解决了照片/视频LUT槽位删除报“存储卡已变更”的问题。长期DCF索引重建、反复热插拔与不同容量卡组合仍按专项文档继续观察。

### 2027-01-01 安全清卡 v8：改由面板真实退出回调取消，不再读取硬件菜单/回放状态（资产删除仍受B槽不稳定CID影响，由v9接替）

- **v7 实机反馈**：B卡（256GB V30）扫描后点击删除仍立即显示“已取消”，未达到连续删除目标。v7 的 `sw_guard` 新增了 `z52_cam_is_menu_or_pb()` 与 `z52_cam_is_playback_active()` 两个硬件状态门槛；v4/v5 已见过空闲菜单里显示/回放辅助标志误报，这次是把同类不可靠状态重新放回删除路径，导致安全清卡页明明可见，后台却按“离开菜单”中止。
- **v8 修复**：删除循环不再读取硬件显示状态或回放辅助标志。给声明式 `PanelWidget` 增加可选 `on_exit_fn`，生成配置写入 `.on_exit`，由通用面板页在 ViewStack 真正弹出/替换/正常重置时调用；安全清卡绑定 `z52_safe_wipe_menu_exit`。清零 `page_exit` 后开始删除，只有真实面板退出才置位并让下一项前中止；原生 `0x021` 确认框按既有逻辑保持 ViewStack，不会触发退出回调。录像中/相机忙中止、Loader `mount_gen` 换卡中止、冻结清单、删除前整批复扫、逐项路径校验与最终复扫全部保留。
- **产物/验证**：`full + desqueeze + safe_wipe` v8 为712,380B，SHA-256 `28266f7d37eea68bc97eee932acf062a96fbf78ada3423e9bf6166ce51cbed14`，清单 SHA-256 `1bca289b8073230de018f808c48a1e72e7808fe1f0a0ecdc3aa0a763176c5d8b`，CRC32 `0xecdb133f`，code/data/bss `712,316 / 0 / 0B`。14模块、154 hooks、12 ticks、14 menus、34个runtime数据补丁。定向9项与全仓284项（270通过、14跳过）、独立解包及QEMU release加载/UI/worker通过；真实B卡多文件删除仍待复测，详见[安全清卡](plans/safe-wipe.md)。

### 2027-01-01 安全清卡 v7：移除B卡删除循环中可能误判的CID/会话复核（实机仍误报已取消，由v8接替）

- **v6 实机反馈**：设定菜单入口工作正常；A卡无媒体，删除B卡（256GB V30）时显示“已删1项/中断”，第一项删除成功后后台停止。删除接口、冻结清单和首项删除有效；第一项后的逐项复核还依赖B槽硬件CID（此前只在A槽实机验证过）和可能被Setup菜单自动刷新推进的`ViewStack.session_gen`。任一检查误判都会让循环在下一项前停止。v6只显示通用的“中断”而未保存具体错误码，现有证据不能区分当时由哪一项触发。
- **v7修复**：删除循环不再读取硬件CID，只以Loader维护的`mount_gen`识别拔插/换卡；不再用可能自动刷新的会话代号中止后台，改用`z52_cam_is_menu_or_pb()`且非回放、非录像确认仍处于不可拍照的菜单状态。UI删除启用仍要求当前会话和有效预览；预检复查、冻结清单、最终复扫保留。中断摘要新增具体后缀（卡变更、已取消、相机占用、部分、请重扫、读取失败、文件过多、操作失败）。
- **产物/验证**：`full+desqueeze` v7 712,044B，SHA-256 `19632741c42abca963e0d09ae667b454b050a3a5097c6a0c7611a15969867c29`，清单`0396a22667ee5017974977907b22d15ae06069b4194c2c2205291eab2517dc8d`，CRC32 `0xfee71238`，code/data/bss `711,980 / 0 / 0B`。定向与全仓284项270通过14跳过、QEMU见[安全清卡](plans/safe-wipe.md)。真实B卡多文件删除待测试。

### 2027-01-01 安全清卡 v6：移动至设定菜单并减少逐文件同步 RPC（实机入口正常，B卡删除第一项后误停，由v7接替）

- **v5 实机结果**：用户反馈删除成功；此前的48项/434MB预览进入实际删除并完成，未报告异常。这确认真实文件删除和最终复扫主链可用，也为性能/入口调整提供基线。
- **v6 设置菜单入口**：按用户建议把 `safe_wipe` 从照片菜单移到设定菜单（`0x297`），`after_stock_row=0`。QEMU 截图确认原厂第0行是“カードの初期化（フォーマット）”；新版在它正下方第1行显示安全清卡。照片菜单恢复原布局；相应菜单审计从“设定完全只读”更新为只允许该指定注入。
- **v6 速度优化**：保留预览冻结、删除前独立整批复扫逐项比较路径/大小/属性、逐项会话/录像/卡身份检查与最终复扫；移除每个文件在执行循环中额外一次同步 `fw_fs_stat` RPC。每个文件从一次 stat + 一次 unlink 变为一次 unlink，删除存储操作约减半；后台优先级 BG_LOW→BG_NORMAL。没有并发使用多任务调用 FS，也没有削弱录像/换卡/离页中止。真机速度增益尚待同批量对比，不能把调用数减半等同于耗时严格减半。移除576B私有stat缓冲，但特征预算仍保留798,720B。
- **产物与验证**：v6 `full+desqueeze` 为711,504B，SHA-256 `59e9bb223a7579e0b2b534f7d305fa9af611993109275b2e5369aa584d4bdeb4`、清单 `b7348de1fc796d79fadd862b9be2fd29121062f2f426c6fc66e8885eb15d3e59`、CRC32 `0xd8b0a6c0`、code/data/bss `711,440 / 0 / 0B`。定向安全测试、全仓测试与QEMU见[安全清卡](plans/safe-wipe.md)。

### 2027-01-01 安全清卡 v5：移除实机误判删除禁用的状态门槛（用户确认实机删除成功）

- **v4 实机反馈**：A卡成功扫描为48项/434M，B卡无照片视频；删除A行灰置，按OK由相机提示“当前设定下或当前状态下不可用”，未到确认框、未删除。计数可见说明当前页面/预览/CID有效，禁用来自删除启用仍依赖静帧忙/菜单/回放过渡标志之一在空闲菜单保持非零。
- **v5 修复**：`z52_safe_wipe_current()`统一核对非忙、清单非空、会话、挂载代次及已捕获CID；`can_clear`只在此基础上增加非录像。`sw_guard`在后台每项只要求非录像、会话仍属当次页面、卡身份仍一致，不再用静帧后台计数、菜单显示码或回放辅助标志阻止确认。退出清卡页立即推进会话，因此回放/换页仍使旧任务失效；录像仍中止，stat属性/大小与路径核对保留。
- **验证与产物**：更新故障注入后，录像、会话推进、CID改变/失效、挂载代次变化、stat失败、属性/大小改变、并发及原生枚举0x80000030仍按预期通过；全仓284项270通过14跳过。v5 `full + desqueeze` 为709,952 B、SHA-256 `443bba8e95578081c47299d49814b0adaf856ef62693abc25d2d580dba08aee2`、清单 `ce2861150173306891fdfe86e3c3bb25fe0579c2bda1cb9843260eeb8b853025`、CRC32 `0x0ef89496`、code/data/bss `709,888 / 0 / 0 B`。QEMU验证见[安全清卡](plans/safe-wipe.md)。

### 2027-01-01 安全清卡 v4：接受原生目录枚举正常结束码（实机扫描成功、删除行误禁用，由 v5 接替）

- **v3 实机反馈**：v3 上机只按“扫描两张卡”，A/B 均显示“读取失败”，未进入清理、无删除。定位为 v3 将 `fw_fs_enum_dir` 的正常结束码 `0x80000030` 当错误；同仓 `z52_fs.c`、`z52_file_browse.c` 已长期明确接受 `0` 或该结束码。此前 v3 的 QEMU 仅走无卡分支，未覆盖真实挂载枚举，这是离线覆盖不足。
- **v4 修复与验证**：`sw_enum_ok` 接受 0 和 `0x80000030`，拒绝其他错误如 `0x80000031`；保留回调异常错误优先。宿主文件系统桩默认在每次正常枚举结束返回 `0x80000030`，全目录扫描、清理、最终复扫通过；改成 `0x80000031` 时扫描报 `ERR_IO` 且禁用清理。保留 v3 的只读预览离页容错、状态2/3、会话令牌及可选CID规则。284项全仓测试270通过14跳过，QEMU 注入 v4 加载/work/UI通过，真实删除仍待复测。
- **v4 产物**：`full + desqueeze` 710,800 B，SHA-256 `dca77e483bb3364ad061c23b98b682c415b4843fa44a825002e0d0f0dc28a0d3`，清单 SHA-256 `cc409bd8ffdc6c660113e3e9e0063410c6726d187983a4ee1c471c2d4b85f806`，CRC32 `0x4bf3f77a`，code/data/bss `710,736 / 0 / 0 B`。v3 `1d6a2c95…` 保留为实机问题样本并由 v4 接替，详见[安全清卡](plans/safe-wipe.md)。

### 2027-01-01 安全清卡 v3：修正实机只读扫描误报与可选 CID（枚举结束码仍误报，由 v4 接替）

- **实机反馈**：v2 上机只按下“扫描两张卡”，照片为 A 卡“已取消”、B 卡“卡已变更”，未进入清理，未调用删除。静态定位到两条过严保护：A 在只读预览也要求页面深度/完整帧代号并且只接受显示状态 2，B 在硬件 CID 不可读时直接判为换卡。QEMU 读回确认页会话令牌正常非零，但 v2 的“正常”仅在无卡分支被验证，缺少真实 A 卡有卡路径的证据。
- **v3 修复**：只读预览阶段只检查挂载代次与可用 CID，不再因离页或菜单状态 2/3 变化中止，因此可以在后台完成并保留计数；旧清单在 UI 中仍因会话变化显示“请重扫”并禁止删除。清卡页令牌改为单一非零 `ViewStack.session_gen`，不依赖 `depth` 或 `frames[0]`。删除阶段使用 `z52_cam_is_menu_or_pb()`（2 或 3 均为原生菜单状态）并单独拒绝回放、录像和静帧写入，仍逐项校验属性、大小、路径。
- **CID 兼容**：预览时能读硬件 CID 就保存并在每项删除前复核；控制器暂时不提供 CID 时不再拒绝扫描，改由 Loader `mount_gen` 承担拔插/换卡检测。CID 从不可用、可用到变化，或先前已读 CID 后无法再读，仍会中止删除。清单增加 `cid_valid`/padding 后结构大小不变，仍为 `patch_ext` 798,720 B。
- **产物与验证**：提交 `research/safe-wipe-v2` 后续修订，旧 v2 `6c9a45ba…` 不覆盖而保留作实机问题样本。v3 `full + desqueeze` 为 710,736 B、SHA-256 `1d6a2c95858ef3884dae0fa40eb1edd0fe66c037d5e9bc29cb4c5488634e9ba2`、清单 SHA-256 `e5634d9c2d6846387787e77742bca9fe11e765781899e141566db954ad6caebc`、CRC32 `0x14ed8661`、code/data/bss `710,672 / 0 / 0 B`。新增宿主用例验证状态 3 可完成扫描与清理、离页后只读预览仍完成但要求重扫、CID 不可用仍受挂载代次保护；全仓 284 项（270 通过、14 跳过）通过。QEMU 注入 v3 后 Loader OK、magic/version `0x5a355357/3`、扫描请求令牌非零、worker 运行、未卡摘要及禁用行保护正常。真实删除仍待 v3 实机验证，详见[安全清卡](plans/safe-wipe.md)。

### 2027-01-01 安全清卡 v2：只删冻结预览清单并逐项复核（实机只读扫描异常，由 v3 接替）

- **封堵 v1 的误删设计**：首版 `1853c18a…` 在复验时出现同大小文件替换后仍删新文件、删除首项时插入的新文件也被后续枚举发现并删除、只读/隐藏文件仍发出删除请求、显示状态 3 仍运行、目录故障误报完成等问题，明确停用并保留于 `build/research/preflight-0b9bcf1/`。v2 把扫描与删除分开：每卡保存 384 KiB 冻结记录（绝对路径、8 字节大小、原始属性），确认后先独立复扫比对，再只按冻结清单调用 `fw_fs_stat` 和 `fw_fs_unlink`；删除循环不再发现新目录项。结束时再次枚举核对零剩余与零未识别项。
- **身份与生命周期防护**：清单绑定硬件 SD CID、挂载代次及清卡根页代号；根页代号在原厂确认框期间保持，离开或重新进入菜单则变化，旧预览显示“请重扫”并拒绝删除。清理前与逐项删除前后复核录像、静帧忙、显示状态必须为 2、非回放、CID/挂载代次/根页；属性仅允许 ARCHIVE/SUBDIR，点开头媒体与目录跳过。枚举只接受返回码 0，根目录不可读、单项 stat/删除失败、异常属性长度、清单溢出均中止或拒绝，不报告完全成功。
- **资源与构建**：`safe_wipe` 的 `patch_ext` 分配从 12 KiB 增至 798,720 B（控制区、双清单对齐、8 KiB 任务栈），`patch_ext` 总用 1,158,528 B，余 `404.6 KiB`；零 SNOR、零暂存池、零新增 Loader 槽、零常驻改动。最终 `full + desqueeze` 候选为 709,728 B，SHA-256 `6c9a45baa972855346ff4fea20ca4dea2f92210c230bbeed8d75a90ed2b890b4`、CRC32 `0xf5f474b2`、code/data/bss `709,664 / 0 / 0 B`，配对既有 release Loader。单功能 release 106,608 B 与 debug 全功能 784,552 B 均编译及配对通过，不用于上机。
- **验证**：上轮 10 项风险场景在两种模拟文件系统上复测均 `Extra failed 0/10`；新增同大小替换、删除时插入、属性/大小/CID/页号/状态变化、目录和枚举异常、单项删除失败、并发、路径词法、9 GiB 尺寸、清单上限均通过。`selftest.py` 284 项（270 通过、14 跳过）及文档检查通过。最终 release 候选在 QEMU 中加载 `status=OK`，中文六行页、扫描动作、未挂载摘要、后台 worker、灰置删除行按 OK 不执行均验证；QEMU 无真实 A/B 文件系统，未执行真实删除。详见[安全清卡](plans/safe-wipe.md)。

### 2027-01-01 安全清卡 v1（复验未通过，已停用）

- **只删 `DCIM` 媒体，保留动态补丁资源**：新增 `features/storage/safe_wipe/` 并加入 `full`；照片菜单第 11 行进入六行 `PanelWidget`（`A卡影像` / `B卡影像` / `扫描两张卡` / `清空A卡影像` / `清空B卡影像` / `保留Z52其他内容`）。只对 `A:\DCIM`、`B:\DCIM` 递归子树内白名单照片视频（NEF/NRW/JPG/JPEG/HIF/HEIF/TIF/TIFF/DNG/MOV/MP4/NEV/MTS/M2TS/AVI）调用 `fw_fs_unlink`；`Z52\`、`IMPORT\`、非媒体文件与目录本身不碰。原厂设定菜单及原厂格式化保持原样。
- **按需后台 worker 与多层中止**：补丁初始化只清零 12 KiB `patch_ext` 私有 RAM；动作首次执行才创建 8 KiB 栈低优先级任务。单 worker、单在途命令、32 项枚举批次；扫描只读。清理行仅在完整扫描且媒体数大于零时可用，经原厂 `0x021` 确认默认“否”。删除前再次统计数量和总字节，预览后内容变化直接要求重扫且零删除；每次枚举/删除前复核录像/静帧忙、离开菜单、`mount_gen`，任一变化即停止后续文件。部分失败如实报告“已删 N 项/中断”或“部分失败”；成功完成后摘要提示“请重启”，由重启后的原厂重新建立 DCF 索引。
- **零常驻漂移与资源**：不修改 Loader、ABI、槽位表、SNOR、暂存池或原厂包；新增 RAM 仅 `patch_ext` 12,288 B（`0xa16cd7380`），release 全功能实验候选代码/数据 `706,764 / 0 / 0 B`。
- **产物与验证**：最终研究候选为 `full + desqueeze + safe_wipe`，`WL.PATCH` 706,828 B、SHA-256 `1853c18a64306320b3f5b99f661ea6a16e7ed5333953d828c77684848b296660`、CRC32 `0x2eca18db`，配对既有 `release 0xa1ded303` Loader。宿主注入式文件系统测试通过保护边界、跨批次/FAT32、旧预览拒绝、录像/离页/换卡中止与部分失败；QEMU 注入最终候选后确认 Loader OK、照片菜单进入 `0x0BC` 面板、扫描前后摘要由 `Not scanned` 变为 `No card`、worker `0x139` 进入运行态且 `busy=0`。真实 SD 删除/空间回收/重启拍摄仍待受控上机，详见[安全清卡](plans/safe-wipe.md)。

### 2026-12-30 新增视频品质 (H.265) 自定义码率（0 新增常驻槽位，免重刷 `.bi`）

- **复用槽 77 的 Wave5 VBV-VBR 5 档缩放（[features/video/h265_bitrate/](../features/video/h265_bitrate/feature.py) / [SENSOR_VIDEO.md](reference/SENSOR_VIDEO.md#h265-自定义码率)）**：
  - 在已冻结槽 77（`hv_rate_0..3`）以 `priority=40` 挂接 before/after 回调，与 `h265_opengate`（`priority=50`）在两序下完全正交；`tier=0`（100%）零改写透传，缩放档仅在 `LV_MODE != 11`、`codec == 1`、`depth ∈ {8, 10}`、分辨率为 `3840×{2160, 2560}` 或 `1920×1080` 且目标码率落于 Wave5 有效窗口 `[12,000, 576,000,000] bps` 时按比例改写 `dst[7]`（`nominal_bps`），严格豁免 H.264、8K 与回放；
  - 视频菜单 `0x105` 入口采用与 `视频品质 (N-RAW)` 对齐的 `PanelWidget` 5 格原生 OpenVG 指示条（`视频品质 (H.265)` / `Video quality (H.265)`：`最低 20% / 低 30% / 基本 45% / 中 60% / 正常 100%`），设置（`key_id=0x0B01`）经单属主 `z52_asset_svc` / `z52_card_cfg` 落盘至双副本 `Z52/CFG0/1.BIN`，零 SNOR 占用、64 B 主区 State RAM、Pure-RO `data=0 B, bss=0 B`，双档常驻 Loader 逐字节零漂移。

### 2026-12-30 框架层常驻异步工作任务根治冷启半按掉帧（须重刷双档 `.bi` + `WL.PATCH`）

- **实机与 C1.20 ROM 根因闭环（[P-LV-09](PITFALLS.md#p-lv-09-liveview-tick-同步-sd-io-阻塞-0x41013668-导致半按丢帧)）**：
  - C1.20 反汇编与实机 R4-FULL vs R4-CTRL 对照证实：原厂 Mode-5 `R0C1` 每帧 VSYNC 严格限速 `<= 1` 帧且不丢弃 FIFO 积压；常驻挂点 `0x41013668` 位于持 LiveView 互斥锁 `0xA03FB9088` 的主循环 `0x41002148` 中。冷启时同步执行常驻读卡（~50 ms）+ `wl_patch_init()`（`observer_init` ~7.5–16.3 ms）+ 首拍业务 tick 恢复（`log_lut` `37.7 ms` + `photo_lut` `10.6 ms`）导致 `R0C0` 突发涌入 `R0C1` FIFO，造成 `p1/p2`/`a1/a2` 永久滞后并触发 `A+0x910=1` 跳帧（进出菜单重建 LiveView 后清零）。
- **框架层统一根治与并发加固（[z52_loader.c](../runtime/core/z52_loader.c) / [z52_loader.h](../runtime/core/z52_loader.h) / [z52_asset_svc.c](../runtime/services/z52_asset_svc.c) / [layout.toml](../firmware/z52_c120/layout.toml) / [z52_ctl.py](../tools/z52_ctl.py)）**：
  - 在 `ram.primary` `+0xB000..+0xCFFF`（由 `z52_gate_early_reset_trampoline` 在冷启与暖唤醒自动清零）划出 8 KiB 常驻工作栈（主功能区余 `21,312 B`），并在 `z52_loader_ram_t` 末尾 `+0x9B0..+0x9CF` 追加 32 B 异步工作任务状态（保持 `0x000..0x9AF` 与 `z52_loader_api_t` 192 B ABI v3 零偏移变动）；
  - `z52_loader_tick()` 仅做 `<1 µs` 轻量状态检测与 Dekker 唤醒（含单核优先级反转退让与已启任务拔卡超时收敛），将 `z52_loader_try_load()`（含 `wl_patch_init()`）与全部 `ram->ticks[]` 周期分发统一卸载至按需创建的低优先级常驻后台 RTOS 任务（`FW_RTOS_PRIO_BG_LOW=185`、`FW_RTOS_CPU_WORKER=2`，稳态 `<=100 Hz` 合并节拍，菜单/回放自动静默休眠，无卡不创建任务，创建失败安全回退同步路径）；双档 `loader_id` 更新为 `release 0xa1ded303` / `debug 0x9ecb479b`；
  - 针对后台低优先级 worker 与 `MenuApp` 并发窗口，在 `z52_asset_svc` 复用 `reserved0[0]` 增加叶锁 `cfg_lock` 串行化共享 `z52_card_cfg_ctx_t`（`z52_asset_svc_init` 同步改为 CAS + 休眠退让），并在 `photo_lut`/`log_lut`/`shutter_sound` 的 `*_try_recover()` 落盘发布前复核 `(recovery_state, pending_slot, snor_witness)` 防过期冷启恢复覆写用户菜单选择；
  - **全仓自建 RTOS 任务栈实机审计与统一扩至 8 KiB（免重刷 `.bi`）**：实机 `stack 310..314` 排查发现原厂 `fw_fs_*` 调用栈普遍占 `3.5–4.0 KiB`，`live_photo` `mux_task`（`3,744 / 4,096 B`）、`cap_task`（`3,968 / 4,864 B`）与 `pcnnp_af` `scan_task`（`3,472 / 4,096 B`）余量仅 `352–896 B`；现将三者统一扩至 `8,192 B`（`pcnnp_af` `ram_bytes` `6,400 → 10,496 B`，`live_photo` `ram_bytes` `16,384 → 24,576 B`），与 `loader_worker`、`ptp_debug` 对齐全仓 8 KiB 基准。

### 2026-12-30 `cave_secondary` 内存扩容与历史布局解耦（免重刷 `.bi`）

- **`ram.patch_ext` 迁入 `cave_secondary` 并与代码窗彻底解耦（[layout.toml](../firmware/z52_c120/layout.toml) / [layout.py](../firmware/z52_c120/layout.py) / [target.py](../z52patch/target.py) / [builder.py](../z52patch/builder.py)）**：
  - 真机只读 PTP 扫描 `0x0A16C76000..0x0A17001000` 证实原厂代码段止于 `0x0A16C76F2B`、下一段起于 `0x0A17000000`，中间整块 `3,620 KiB`（905 页）为完全未写 LPDDR4 上电底噪（最低 1-bit 比例 `96.78%`、`<80%` 64 B 窗口 0 个）；
  - 将 `ram.patch_ext` 迁至 `0x0A16C80000..0x0A16FFFFFF`（留 36 KiB 安全护栏，总容 **`3,584 KiB = 3.5 MiB`** = 低 `1,536 KiB` 功能区 + 顶 `2,048 KiB` 共享 `Z52_SD_STAGING_VA` 暂存池），`WL.PATCH` 有效代码窗恢复满额 **`2,560 KiB`（`2.5 MiB`）**、`debug` 代码余量由 `472 B` 升至 `1,832 KiB`；移除 `patch_ext <= EXT_RAM_VA` 历史单侧限制与 `layout.py` 双轨回退，升级为全分区两两无重叠校验；
  - 将 `nraw_opengate`（`32,592 B`）显式迁入 `patch_ext`，并将 `ptp_debug`（`37 KiB`）与 `observer`（`64 KiB`）显式归位 `ram.ext`，使 `release`/`debug` `ram.primary` 一致降至 `19,392 / 52,992 B`（余 `33,600 B`），双档常驻 Loader 逐字节零漂移。

### 2026-12-30 LCD 3:2 满屏回放/封面预览与 Log 回放自定义 3D LUT（0 新增常驻槽位）

- **统一回放显示仲裁器（[z52_mp_disp.c](../runtime/drivers/z52_mp_disp.c) / [z52_pb_bridge_addrs.h](../firmware/z52_c120/z52_pb_bridge_addrs.h) / [SENSOR_VIDEO.md](reference/SENSOR_VIDEO.md#32-机内满屏回放与封面预览lcd)）**：
  - 以 0 新增常驻槽位、64 B 主状态 RAM（`mp_disp`）按 `live_photo` > `h265_opengate` > `nraw_opengate` 优先级仲裁；双回调 CAS 包装 MoviePlay Task 1/2（`0x0A047C4358`/`0x0A047C9EA0`）将 LCD `entry[0]` 重写为 `1024×680` 满屏并封堵显示切换竞态，EVF/HDMI 保持原厂；
  - 同步 CAS 包装单图解码/缩放邮箱回调（`0x0A049AE978 → 0x407E9468`），将 H.265 3:2 `.MOV` 与 N-RAW 3:2 `.NEV`/`.MP4` 代理（`NCM2 1920×1080` / `NCM1 640×360`）的 LCD 封面及概览/直方图子视口扩展至 `1024×682` 3:2（快翻 NCTG 未命中经 `0x406C6254(kind=2)` NCTH 安全填充，不改 `[img_info+0x39A/0x39C]`），实机全通。
- **视频档 Log 回放与封面预览恢复自定义 3D LUT（[z52_lv_pipe.c](../runtime/drivers/z52_lv_pipe.c) / [z52_mp_disp.c](../runtime/drivers/z52_mp_disp.c) / [z52_log_lut.c](../features/video/log_lut/z52_log_lut.c) / [live_photo_pb.c](../features/photo/live_photo/live_photo_pb.c)）**：
  - 复用 `z52_lv_pipe_cache_t` 预留字 `+0x634` 作为原子 `pb_lut_inhibit_mask`，`live_photo` 借壳播放期间显式置位 `Z52_LV_PB_INHIBIT_LIVE_PHOTO` 并在完全退出后清除，零跨功能依赖；
  - MoviePlay（槽 53）与单图封面预览（`0x407E9468` 解码后仅处理有效画面矩形、保留 16:9 纯黑边）在视频档开启自定义 3D LUT（`S02..S16`）时，仅对 NCTG 校验为 N-Log（`+0xB0==2`）或 S-Log3/Log3G10（`+0x360`）的 8-bit NV12 视频生效，实况照片、静照、SDR/HLG 视频、伪色与 `photo_fx` 严格豁免，实机验证通过。

### 2026-12-30 并行特性合入（双档常驻零漂移）

- **实况照片与柔光/颗粒并发水平撕裂修复（[live_photo_hooks.c](../features/photo/live_photo/live_photo_hooks.c) / [live_photo.c](../features/photo/live_photo/live_photo.c) / [live_photo.h](../features/photo/live_photo/live_photo.h) / [P-PB-03](PITFALLS.md#p-pb-03-实况照片槽-53-误抓来帧与-lv_mbox-两槽覆写导致水平撕裂)）**：
  - 槽 53 实况抓帧（保持 `priority=70` 位于 `photo_fx` 之后）改采经 `z52_lv_retained` 校验的原厂 `+0xA60` 已完成保留帧（节流前逐帧追踪上一来帧，源帧缓存改用只读 `dc ivac`），根除 ISP DMA 覆写柔光/颗粒旧环帧造成的水平撕裂并使实况视频同步继承柔光/颗粒效果；
  - `lv_mbox` 2 槽乒乓缓冲改为相对 `snap_slot` 严格交替选槽并在目标槽被 `worker_reading_slot` 占用时跳过，消除生产/消费并发撕裂。
- **冷启半按对焦掉帧根治（[z52_gate.h](../runtime/core/z52_gate.h) / [wl_patch.py](../z52patch/wl_patch.py) / [asset_mgr.c](../runtime/ui/widgets/asset_mgr.c) / [z52_png_service.c](../runtime/drivers/z52_png_service.c) / [z52_ptp_debug.c](../features/debug/ptp_debug/z52_ptp_debug.c)）**：
  - 消除 LiveView `0x41013668` 同步 SD 阻塞（[P-LV-09](PITFALLS.md#p-lv-09-liveview-tick-同步-sd-io-阻塞-0x41013668-导致半按丢帧)），HUD PNG 替换态穿透收口至 `z52_png_service`，`ptp_debug` 按 `(drive, mount_gen)` 缓存 `WL.DBG` 并降低空闲唤醒频率；
  - `wl_patch_init()` 默认撤防高频槽 37（`flag_pred_eval`，[P-LV-10](PITFALLS.md#p-lv-10-槽-37-flag_pred_eval-常驻跳板高频保存恢复导致半按对焦掉帧)），仅由 `nraw_opengate` / `raw_precapture` 通过 `z52_slot37_set_demand()` 按需短暂挂载，实机 5/5 次冷启半按 0 丢帧。
- **自定义快门音 v2（[z52_wav_io.c](../runtime/codecs/z52_wav_io.c) / [shutter_sound.c](../features/audio/shutter_sound/shutter_sound.c) / [z52_asset_svc.c](../runtime/services/z52_asset_svc.c) / [P-AUD-02](PITFALLS.md#p-aud-02-自定义快门音破音与慢门后帘截断)）**：
  - 纯定点防炸 DSP v2（`Z52_ZSM_FLAG_DSP_V2`：大元数据跳过、>48 kHz 抗混叠、250 Hz HPF 去直偏、Peak `-6 dBFS`/RMS `-16 dBFS` 双限 + 软拐点限幅，旧 `.ZSM` 自动 `-6 dB`），音效开放至 **1.0 s**（`192,000 B` PCM，`192 KiB` `patch_ext`，224 KiB 暂存分片）；
  - 慢门后帘 `table_F1F0[0]`（`0x0A02AEF1F0`）备份清零 + 槽 2 静音兜底防截断；新增零 SNOR 双副本 SD 3 档音量（`0x0405` `{2, 4, 5}`）与机械快门发声开关（`0x0404`），重做 3 组 0 正弦物理建模预置（`Leica M` / `Mech DSLR` / `Film Click`）。
- **RAW 预拍解除级间池误降级并扩充至 256 槽（[raw_precapture.h](../features/photo/raw_precapture/raw_precapture.h) / [feature.py](../features/photo/raw_precapture/feature.py) / [STILL_CAPTURE.md](reference/STILL_CAPTURE.md#内存池与带宽)）**：
  - 将 `Z52_RP_DEFAULT_MIN_FREE_{35,3F,3E,29}` 默认置 `0`（交由原厂 DAG 事件等待与 `HSFCPROC` 原生限速，杜绝 `PID 0x35`/`0x29`/`0x3E` 正常满载时静默退回 JPG），槽表扩至 **256 槽**（`25,600 B` 迁入 `patch_ext`，覆盖 `PID 0x3F` 225 帧物理上限）；实机 C30 RAW+JPEG 连续 187 张（~3.8 GB）压穿 `PID 0x3E/0x29 == 0` 全绿零错。
- **Cortex-A53 NEON/缓存调优、柔光方案 B 与 `patch_ext` 布局同步（[photo_fx_kernel.c](../features/photo/photo_fx/photo_fx_kernel.c) / [z52_lv_pipe.c](../runtime/drivers/z52_lv_pipe.c) / [z52_vg.c](../runtime/drivers/z52_vg.c) / [layout.toml](../firmware/z52_c120/layout.toml)）**：
  - 非驻留编译追加 `-mcpu=cortex-a53 -fno-unroll-loops`（补丁反降 ~30 KiB）；`photo_fx` 落地方案 B 各向同性柔光（`σ_H = σ_V ≈ 0.592% W`）与 `12 KiB` `patch_ext` 滑窗（`TFTDIR` 栈压降至 `384 B`）；伪色升级 8 行条带 + `dc zva` + ARRI 单遍融合 NEON；`z52_vg` 补裁剪剔除与底左直调封装；
  - `ram.patch_ext` 同步调至 **`1,832 KiB`**（低 `312 KiB` 功能区 + 顶 `1,520 KiB` 共享暂存池，`WL_EFFECTIVE_CODE_MAX = 728 KiB = 745,472 B`，零常驻 Loader 变更）。

## FXCore / ABI v3 历史里程碑

| 日期 | `loader_id` (`rel` / `dbg`) | 里程碑 |
| --- | --- | --- |
| 2026-12-30 | `0xa1ded303` / `0x9ecb479b` | 常驻 Loader 异步工作任务调度（`+0xB000` 8 KiB 工作栈，`0x41013668` `<1 µs` 仅唤醒）与 `z52_asset_svc` `cfg_lock`/恢复防覆写加固，将冷启读卡、`wl_patch_init()` 与全部 `*_tick()` 统一迁离 LiveView 持锁主循环，根治冷启半按对焦掉帧（须重刷双档 `.bi` + `WL.PATCH`）。 |
| 2026-12-30 | `0x53f14b68` / `0x751f5a4a` | `cave_secondary` 3.5 MiB 扩容（`WL.PATCH` 恢复 2.5 MiB）、3:2 满屏回放与 Log 回放 3D LUT、实况撕裂修复与 `pcnnp_af` 零 SNOR 双副本 SD 持久化。 |
| 2026-12-29 | `0x53f14b68` / `0x751f5a4a` | 常驻 Loader 零盲等就绪边缘触发（移除 ~1.5 s 固定等待）、无 `Z52` 目录剪枝、免写成功 `WL.LOG`、`256 KiB` 读块与 8-bit 查表 CRC32 提速。 |
| 2026-12-29 | `0x23bca089` / `0x610d9399` | `pcnnp_af` 4 行 UI 重构、`.pcn`/`.bin` 多后缀与 Z8 Bird 744 兼容、覆盖/错误弹窗与对抗审查 P0–P2 收口；`pcnnp_af` 与 `h265_opengate` 正式转正进 `--profile release`（`release` 80 槽）；共享暂存池 `staging_owners` 单一事实源并回收 `shutter_work` 96 KiB。 |
| 2026-12-28 | `0xa0ec6e4a` / `0x610d9399` | `pcnnp_af` Phase-2 落地：IPU 门控槽 `80..87`、1,520 KiB 共享暂存池、`z52_staging_pool.h`、Clean-Room IPU 校验、闭门 64-bit NC 写入与热拔卡保守 ROM 回滚。 |
| 2026-12-27–29 | `0xa0ec6e4a` / `0xdd844dcc` | **FXCore UI v4（C1–C7 + G2 实机终验）**：`ram.patch_ext` + 静态早清零 + 局部 Arena（C1）；`debug` 静态菜单 `screenshot` V1 与 `disp`/`rtos` 白名单（C2）；只读 `PageBinding`、`64 KiB ui_pool` 与统一草稿编辑协议（C3）；同步 OpenVG 6 类矢量控件、右对齐数值列 `0x4B19` 并物理清零旧条形 PNG（C4）；子目录浏览、128-bit SD CID 与两阶段资产事务 `z52_asset_svc`（C5）；`photo_lut` 三合一面板与 LV/Still 物理隔离单锁（C6）；`log_lut`/`shutter_sound`/`pcnnp_af` 全量迁移并清零 `dir_items[64]`（C7）；G2 实机触控/对齐/回弹收口。 |
| 2026-12-26 | `0xa0ec6e4a` / `0xdd844dcc` | `h265_opengate`（FX H.265 8/10-bit `3840×2560` 3:2 OpenGate、6K 过采样待机 3:2 预览、0 新增槽 MoviePlay 3:2 回放）及 `z52_w5_dec_cb` 多属主解码回调仲裁与回放管线旁路。 |
| 2026-12-25 | `0xa0ec6e4a` / `0xf95f840f` | `live_photo` 完整闭环（Stage 1–3C）：EXPEED 7 Wave5 `1280×852` HEVC + 48 kHz 立体声录音/AAC-LC、Nikon 兼容 Apple `.MOV` / Android `LVP_####.JPG` 双格式、`DCIM/100LIVE_/` 托管与回放删图同步、`REC` 键借壳有声回放、`Vf % 3 == 1` EOF 护栏（[P-PB-02](PITFALLS.md#p-pb-02-cfr-总帧数-vf--3--1-触发原厂-movieplay-eof-死锁)）、首帧绿屏过滤与 `SHTSND` 录音态死锁根治（[P-AUD-01](PITFALLS.md#p-aud-01-电子快门无声)）；离线 HTML `.fxpatch` 还原器与无密钥 `--eg-only` QEMU 构建。 |
| 2026-12-24 | `0xa0ec6e4a` / `0xf95f840f` | 跨 EXPEED 6/7 核心原语抽象（`fw_platform_backend.h`、`z52_mem.h`、`z52_rtos.h`、`z52_cam_state.h`、`z52_imb.h`、`z52_osd_badge.c`、`z52_crc32.c`、`TargetProfile.make_hook()`）。 |
| 2026-12-23 | `0x45d3ec03` / `debug` | FXCore 全仓三阶段重构（`layout.toml` SSOT、`TargetProfile`/`BuildPlan`、运行库五目录 Pure-RO、`ui_schema`/双语/8 层 ViewStack、`settings_catalog`/双副本卡配、槽 43 PNG 服务、无密钥 `.fxpatch` CLI）；`debug` 档 FXP2 完整调试链（`VBAR_EL1` 黑匣子、`rtos_printf` 日志、3 核 HW BP/WP、`observer`/热探针、C# 二进制 WPD 桥、2×256 KiB 异步 SD 流、交互 `shell` 与 GDB RSP）；确立冻结 ABI v3（128 槽单入口 + 0 槽被动 `sd_mount_state` + `release\|debug` 隔离）。 |

## Loader v2（已停用）

| 日期 | 提交 | `loader_id` | 结论 |
| --- | --- | --- | --- |
| 2026-12-22 | `b09cf0b` | `0x2b168337` | 53/64 槽：视频 17³ NEON 3D LUT（`.ZVL` v3）、16 槽照片/视频 LUT 与快门音机内导入、+128 KiB 扩展 RAM。 |
| 2026-12-20–21 | 工作区 | `0x89ac8530` / `0xccee8139` | 照片 LUT Neutral Stage-0 注入 + Still MIPU 2A 硬件调色；`photo_fx` 柔光与胶片颗粒（SNOR Word 3）。 |
| 2026-12-18–19 | `6f59a03..5922707` | `0x325d8374..0x4aef27e1` | 确立 Loader v2（稀疏槽 + `b_cond_skip`）；落地 `raw_precapture` 与 UI/HUD 槽 37–44/63；修复 [P-STILL-01](PITFALLS.md#p-still-01-raw-预拍拍后卡死且无文件)、[P-UI-04](PITFALLS.md#p-ui-04-首次进入菜单时标题空白)、[P-LDR-04](PITFALLS.md#p-ldr-04-首次加载时的-sd-探测)、[P-PWR-02](PITFALLS.md#p-pwr-02-快速关开机后释放模式栏不弹)、[P-PWR-03](PITFALLS.md#p-pwr-03-关机后视频预设回退)。 |

## v1 时代（已停用）

| 日期 | `loader_id` | 里程碑 |
| --- | --- | --- |
| 2026-12-16–17 | `0x1867c68e..0x2bad793d` | 跑通常驻 Loader + `WL.PATCH` 动态加载架构；确立三引擎分工与 Multi-Log 40 色 ΔE00 校准，修复 [P-CLR-03](PITFALLS.md#p-clr-03-lut-槽全显示-empty) 与 [P-AUD-01](PITFALLS.md#p-aud-01-电子快门无声)。 |
