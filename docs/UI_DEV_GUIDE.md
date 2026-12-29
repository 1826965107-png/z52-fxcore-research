# UI 开发指南（FXCore）

本文档说明如何用 FXCore 声明式 UI 体系在机身原生菜单中新增页面、组合控件、接入原生 OpenVG 矢量控件与原厂 `0x021` 确认弹窗。底层逆向地址见 [原生菜单与 HUD](reference/UI_MENU.md)，红线约束见 [开发规范](../AGENTS.md)。

---

## 1. 分层架构

```text
features/<domain>/<name>/feature.py   ← 声明 PageSpec + 控件 + 双语 Text(zh, en)
        │
        ▼ (编译期生成 gen/z52_menu_gen.h)
runtime/ui/z52_view_stack.c           ← 8 层 PageBinding 页面栈、统一编辑/预览协议、旧事件与热拔卡作废
runtime/ui/z52_ui_memory.c            ← 64 KiB GUI 专属池（page_arena / obj_block / draw_batch，按需预留）
runtime/ui/widgets/*.c                ← 独立 Pure-RO 控件（按需链接，零业务耦合）
runtime/ui/z52_ui_draw.c              ← 6 类控件几何布局与矢量批生成（按需链接，零硬编码地址）
        │
        ▼ (统一快照 z52_ui_view_snapshot_t + 值语义矢量命令批)
runtime/ui/z52_menu_kit.c             ← 尼康原生窗口/事件表/文本槽/叶页 0x4B19 右值列/0x021 弹窗适配
runtime/drivers/z52_gui_object.c      ← 单一原厂 GUI 覆盖对象（Fenestra 挂载/撤销/摘除/隔离生命周期）
runtime/drivers/z52_vg.c              ← 同步 GRAPHIC 任务 OpenVG IPC 批执行与无条件裁剪还原
```

业务功能统一从 [z52patch/ui_schema.py](../z52patch/ui_schema.py) 直接导入 `PageSpec`、`SubPageSpec`、控件类型与 `Text`，只写声明与极简回调（`plan.py` 递归解析可达子页依赖、栈深 `<= 8`、文本池与 `ui_pool` 预算），**严禁**经 `menu_gen`/`builder` 转发导入、直接访问尼康窗口偏移或调用 `fw_text_*` / `fw_menu_*`。

---

## 2. 内置控件速查

| 控件 | 源码 | 适用场景 | 交互与视觉 |
| --- | --- | --- | --- |
| `ChoiceWidget` | `widgets/choice.c` | 1–9 项静态单选（如 Log、伪色） | `OK`/右键立即选中并返回；支持可选 `confirm_prompt` 弹原厂 `0x021` 是/否弹窗 |
| `ToggleWidget` | `widgets/panel.c` + `z52_ui_draw.c` | 独立 2 态开关 | 原生 OpenVG 圆角胶囊开关（ON/OFF 及置灰态），行文案与右值列自动省略「开/关」字样；`←` 返回上级，右键/`OK`/拨轮原地切换 |
| `PanelWidget` + `PanelRowSpec` | `widgets/panel.c` | 1–64 行参数面板（超 9 行或含子页自动走 64 槽滚动池；照片 LUT、视频 Log LUT、自定义快门音、柔光、颗粒、N-RAW 码率、实况照片、AI 识别增强） | 支持 7 类行控件：`stepper`/`radio`/`toggle`/`subpage`/`number`/`action`/`info`，支持 `visible_if` 稳定 `row_id` 焦点恢复与 `panel_on_refresh` 行数重算、`action` 行右侧动态值标签及只读说明行。全站统一**暂存浏览/编辑两态**与左标题像素自适应右值列宽：浏览态 `←` 返回上级、`OK`/右键进入暂存编辑/切开关/进子页/执行动作，主/副拨轮首格进入编辑并步进 1 格（零写入）；编辑态右侧方块条原地不变宽并展开 `◀ … ▶`、其余行置灰锁定 `↑/↓`、右对齐底栏切换为「`←→调节 [OK]存 [MENU]取消`」，`MENU`/`BACK` 零写入取消回浏览态，`OK` 仅在变值时提交一次（支持失败保留草稿与延迟保存重试） |
| `InfoViewerWidget` | `widgets/info_viewer.c` | 只读长文说明/诊断分页 | 按像素宽度与 UTF-16 容量自动折行并分页，支持上下翻页与返回 |
| `ListWidget` | `widgets/list.c` | 1–17 项动态滚动单选（16 槽 LUT / 快门音子页） | 支持 `on_open_fn` 懒扫描 SD、动态行文案与可选 `get_subtitle_fn` 卷标识底栏 |
| `FilePickerWidget` | `widgets/file_picker.c` | 独立 SD 卡子目录文件选择页（如 `pcnnp_af` Row 1「加载SD模型」） | 声明 `root_dir`/多后缀 `extensions`（如 `(".pcn", ".bin")`）/`fixed_first_item`/`on_pick_fn` 及可选 `next_page`（支持提交后经 `Z52_NAV_PUSH` 安全压入详情子页及 `Z52_VIEW_RES_BEGIN_CONFIRM` 覆盖确认），页内 `ui_pool.page_arena` 支持子目录逐段进退、目录优先自然排序、`FileRef` 身份锁定与卷代次绑定，只读按需链接不引入写事务 |
| `AssetManagerWidget` | `widgets/asset_mgr.c` | 4 层双卡导入/删除管理器 | 显式卷切换 + `FilePicker` + 可选选项页 + 槽位页（含在用置灰拦截）+ `confirm.c`（`0x021` 弹窗），经 `z52_asset_svc` 同卷事务提交 |
| `Confirm`（辅助服务） | `widgets/confirm.c` | 任意破坏性/覆盖操作二次确认 | 调 `z52_ui_confirm_set_prompt()` + 返回 `Z52_VIEW_RES_BEGIN_CONFIRM` 即自动弹出原厂 `0x021` 弹窗（默认高亮「否」） |

---

## 3. 快速示例

### 3.1 静态单选（`ChoiceWidget`）

```python
PageSpec(
    id="false_color",
    title=Text("曝光色彩", "False color"),
    widget=ChoiceWidget(
        options=(Text("关闭", "OFF"), Text("ARRI IRE", "ARRI IRE"), Text("SmallHD IRE", "SmallHD IRE")),
        short_options=(Text("关", "OFF"), Text("ARRI", "ARRI"), Text("SmHD", "SmHD")),
        get_fn="z52_false_color_menu_get",
        pick_fn="z52_false_color_menu_pick",
        setting_key="false_color.mode",
        # 可选：confirm_prompt=Text("确认切换?", "Apply change?"),
    ),
    after_stock_row=9,
    target="video",   # photo | video | custom | setup | camera_sounds
    category="display",
)
```

### 3.2 参数面板与声明式行控件（`PanelWidget` + `PanelRowSpec`）

每一行都是独立的声明式行控件，**无需手写 `if (row == 0)` 或字符串拼接**：

```python
PageSpec(
    id="photo_fx_mist",
    title=Text("柔光滤镜", "Mist filter"),
    widget=PanelWidget(
        rows=(
            PanelRowSpec(
                id="type",
                label=Text("类型", "Type"),
                values=(Text("关", "OFF"), Text("白柔", "White"), Text("黑柔", "Black")),
                get_fn="z52_photo_fx_mist_type_get",
                set_fn="z52_photo_fx_mist_type_set",
                kind="radio",          # 循环切换 + 3 格单点亮小方块
            ),
            PanelRowSpec(
                id="strength",
                label=Text("强度", "Strength"),
                values=(Text("1/4", "1/4"), Text("1/2", "1/2"), Text("1", "1")),
                get_fn="z52_photo_fx_mist_str_get",
                set_fn="z52_photo_fx_mist_str_set",
                kind="stepper",        # 限位步进 + 3 格累加小方块
                is_disabled_fn="z52_photo_fx_mist_is_off",  # 为关时自动置灰并屏蔽输入
            ),
        ),
        get_fn="z52_photo_fx_mist_menu_get",
        get_short_label_fn="z52_photo_fx_mist_panel_short_label",  # 或直接填 short_options=(...)
    ),
    after_stock_row=16,
    target="photo",
    category="photo",
)
```

C 侧只需提供极简 `uint32_t get(void)` / `int set(uint32_t v)`（返回 `Z52_COMMIT_OK` / `Z52_COMMIT_ERR_REJECTED` / `Z52_COMMIT_APPLIED_PENDING` / `Z52_COMMIT_ERR_SAVE_FAILED`，以及可选 `uint8_t is_disabled(void)` / `uint8_t is_visible(void)`），`panel.c` 自动处理：
- 左标签 / 右对齐数值（原厂 `0x4B19`，空闲槽 `274..299`） / 最右固定宽度 OpenVG 矢量控件三列布局：左标签 `+0xC0` 自动限宽防碰撞，开关行自动省略冗余数值；
- 统一浏览/编辑态导航：浏览态 `←` 返回上级、`OK`/右键进入行编辑/切开关/进子页、前后拨轮首格进入暂存编辑；编辑态 `←/→`/拨轮限位调节、`↑/↓` 锁行、`MENU`/`BACK` 零写入取消、`OK` 仅在变值时提交一次并返回浏览态；
- 禁用行（及编辑态下非当前行）原厂置灰与输入拦截；
- 最右侧原生 OpenVG 矢量控件（经单一原厂 GUI 覆盖对象 `z52_gui_object` + 同步 `GRAPHIC` IPC `z52_vg` 渲染，零自制 PNG）：支持 6 类矢量控件（`SEGMENTS` 2–8 格累加、`RADIO` 2–8 格单选胶囊、`SLIDER` 连续滑条、`BIDIR` 双向零点刻度条、`TOGGLE` 圆角胶囊开关、`SUBPAGE` 右指 `>` 箭头）；浏览态与编辑态轨道坐标零位移，进编辑态在两侧预留槽展开边界感知 `◀ … ▶` 箭头，焦点黄底行自动切高对比深色方案。

### 3.3 独立复用 `FilePicker`（声明式 `SubPageSpec` / 只读 `PageBinding`）

在 `feature.py` 中优先通过 `SubPageSpec` + `FilePickerWidget` 声明子页，生成器会自动输出只读 `z52_page_binding_t` 并完成 `ui_pool` 预算与依赖链接；若需在自定义 C 控件内手动压栈，直接传入静态只读 `z52_page_binding_t`：

```c
static const z52_widget_file_picker_t k_my_picker = {
    .title          = {"选择文件", "Select file"},
    .dir            = "IMPORT\\MYDIR",
    .ext_filter     = ".cfg",
    .on_file_picked = my_on_file_picked,
    .user_ctx       = NULL,
};
static const z52_page_binding_t k_my_picker_binding = {
    .page         = &k_z52_widget_file_picker_page.base,
    .config       = &k_my_picker,
    .feature_id   = 0x01u,
    .page_id      = 0x1001u,
    .commit_nav   = Z52_NAV_POP,
    .flags        = Z52_BIND_F_CARD_BOUND | Z52_BIND_F_USES_UI_POOL,
    .arena_budget = 4096u,
};
/* 经只读 PageBinding 入栈（fp_on_enter 自动扫描目录） */
z52_view_push(vs, &k_my_picker_binding, 0u);
```

---

## 4. 校验红线与开发检查清单

1. **双语与字库**：所有中文字符在构建期自动核验 C1.20 `face[2]` 字库（缺字直接构建失败）；子页 UTF-16LE 行缓冲上限 40 字符（`FilePicker` 显示上限 38 字符 / 980 px）；父菜单右侧 `short_options` 显示宽度 ≤ 6 半角单位（防止撞 `>` 箭头）。
2. **Pure-RO 与 RAM**：控件代码必须 `data=0 B, bss=0 B`，零堆分配；会话状态统一放 `z52_ui_shared_ram_t`（16 KiB 上限，`0x0A1659C000..0x0A1659FFFF`，`_Static_assert` 守门）。
3. **验证流程**：新增或修改菜单后必跑 `python3 tools/selftest.py`（含多控件独立与组合回归）并在无头 QEMU 中留存中/英双语原图核对无空白、叠字、错位或遮挡。
