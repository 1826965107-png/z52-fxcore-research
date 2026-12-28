"""Declarative UI Page, Subpage, Widget, Bilingual Text schema & single-source page-tree analyzer.

Features declare menus with ``PageSpec`` + ``SubPageSpec`` + ``Text(zh, en)`` + typed widget specs
(``ChoiceWidget``, ``ToggleWidget``, ``PanelWidget``, ``ListWidget``, ``FilePickerWidget``,
``AssetManagerWidget``).

Single-source rules (UI v4 Phase 0):
  - Widget C sources, internal subpages, capabilities, and static page-arena bounds live in
    ``WIDGET_METADATA`` in this module (generators never infer widget dependencies separately).
  - ``analyze_page_tree()`` recursively traverses every reachable page from a root ``PageSpec``,
    validating missing targets, cycles, duplicate IDs, stack depth (<= 8), capabilities,
    display width bounds, row-slot pool selection, and per-partition GUI pool upper bounds.
  - Build-time bilingual validation enforces non-empty ``zh``/``en``, UTF-16LE <= 24 BMP units,
    and C1.20 face[2] cmap coverage (zero missing-glyph tofu boxes on camera).
"""
from __future__ import annotations

import functools
import struct
from collections.abc import Collection
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING

from .image import ROOT, Image, require
from .target import load_target

if TYPE_CHECKING:
    from .target import TargetProfile

UTF16_MAX_CODE_UNITS = 24
DYNAMIC_VALUE_MAX_CHARS = 40

VALID_WIDGET_KINDS: tuple[str, ...] = (
    "choice",
    "toggle",
    "panel",
    "list",
    "file_picker",
    "asset_manager",
    "info_viewer",
)


@functools.lru_cache(maxsize=8)
def _decode_face2_glyphs(
    eg_path: Path,
    face2_va: int,
    face2_size: int,
) -> frozenset[str] | None:
    """Decode a target's Simplified Chinese face[2] exact BMP glyph set."""
    if not eg_path.is_file() or face2_va == 0 or face2_size <= 0:
        return None
    raw = eg_path.read_bytes()[:-2]
    img = Image(raw)
    f2 = img.read(face2_va, face2_size)
    p = 0x57
    chars: set[str] = set()
    prev = -1
    while p + 6 <= len(f2):
        flag, cp, _gid, cnt = struct.unpack_from("<BHHB", f2, p)
        if flag != 0 or (cp <= prev and len(chars) > 10) or cnt == 0:
            break
        for k in range(cnt):
            chars.add(chr(cp + k))
        prev = cp + cnt - 1
        p += 6
    return frozenset(chars)


def target_face2_glyphs(target: TargetProfile | None = None) -> frozenset[str] | None:
    """Return the Simplified Chinese face[2] BMP glyph set for ``target`` (or ``None`` if unavailable)."""
    tp = target or load_target()
    if not tp.stock_eg_filename or tp.budgets.face2_va == 0 or tp.budgets.face2_size <= 0:
        return None
    eg_path = ROOT / "local" / "unpacked_z52" / tp.stock_eg_filename
    return _decode_face2_glyphs(eg_path, tp.budgets.face2_va, tp.budgets.face2_size)


def validate_bilingual_string(s: str, *, field_name: str) -> None:
    require(isinstance(s, str) and len(s) > 0, f"{field_name} must be a non-empty string")
    u16_len = len(s.encode("utf-16-le")) // 2
    require(
        u16_len <= UTF16_MAX_CODE_UNITS,
        f"{field_name}={s!r} exceeds {UTF16_MAX_CODE_UNITS} UTF-16 code units ({u16_len})",
    )


def validate_text_for_target(
    text: Text,
    target: TargetProfile,
    *,
    field_name: str = "Text.zh",
    glyphs: frozenset[str] | None = None,
) -> None:
    """Validate target-specific Simplified Chinese face[2] glyph coverage for ``text``."""
    g = glyphs if glyphs is not None else target_face2_glyphs(target)
    if g is not None and any(ord(ch) >= 0x80 for ch in text.zh):
        missing = [ch for ch in text.zh if ch not in g]
        require(
            not missing,
            f"{field_name}={text.zh!r} contains characters missing from {target.id} face[2]: {''.join(missing)!r}",
        )


@dataclass(frozen=True)
class Text:
    """Bilingual UI text entry (Simplified Chinese + English)."""

    zh: str
    en: str

    def __post_init__(self) -> None:
        validate_bilingual_string(self.en, field_name="Text.en")
        validate_bilingual_string(self.zh, field_name="Text.zh")


@dataclass(frozen=True)
class ChoiceWidget:
    """Declarative single-choice list widget (immediate commit, checkmark, parent right-value)."""

    options: tuple[Text, ...]
    get_fn: str
    pick_fn: str
    short_options: tuple[Text, ...] = ()
    get_short_label_fn: str | None = None
    setting_key: str | None = None
    confirm_prompt: Text | None = None
    row_bars: tuple[tuple[str, int, int], ...] = ()

    def __post_init__(self) -> None:
        require(1 <= len(self.options) <= 9, f"ChoiceWidget must have 1..9 options (got {len(self.options)})")
        if self.short_options:
            require(
                len(self.short_options) == len(self.options),
                f"ChoiceWidget short_options ({len(self.short_options)}) must match options ({len(self.options)})",
            )
        if self.row_bars:
            require(
                len(self.row_bars) == len(self.options),
                f"ChoiceWidget row_bars ({len(self.row_bars)}) must match options ({len(self.options)})",
            )
            for mode, val, cnt in self.row_bars:
                require(mode in ("none", "segments", "radio"), f"ChoiceWidget invalid row_bar mode: {mode!r}")
                if mode != "none":
                    require(2 <= cnt <= 8, f"ChoiceWidget row_bar count must be 2..8 (got {cnt})")
                    require(0 <= val <= cnt, f"ChoiceWidget row_bar value {val} out of range 0..{cnt}")
        require(self.get_fn.isidentifier(), f"ChoiceWidget invalid get_fn: {self.get_fn!r}")
        require(self.pick_fn.isidentifier(), f"ChoiceWidget invalid pick_fn: {self.pick_fn!r}")
        if self.get_short_label_fn is not None:
            require(
                self.get_short_label_fn.isidentifier(),
                f"ChoiceWidget invalid get_short_label_fn: {self.get_short_label_fn!r}",
            )


@dataclass(frozen=True)
class ToggleWidget:
    """Declarative 2-state binary switch (renders stock right-aligned toggle icon, omits ON/OFF text)."""

    options: tuple[Text, Text]
    get_fn: str
    pick_fn: str
    short_options: tuple[Text, Text] | tuple[()] = ()
    setting_key: str | None = None

    def __post_init__(self) -> None:
        require(len(self.options) == 2, "ToggleWidget must have exactly 2 options")
        if self.short_options:
            require(len(self.short_options) == 2, "ToggleWidget short_options must have 2 entries")
        require(self.get_fn.isidentifier(), f"ToggleWidget invalid get_fn: {self.get_fn!r}")
        require(self.pick_fn.isidentifier(), f"ToggleWidget invalid pick_fn: {self.pick_fn!r}")


@dataclass(frozen=True)
class PanelRowSpec:
    """Declarative row control inside a PanelWidget (7 kinds: stepper/radio/toggle/subpage/number/action/info)."""

    id: str
    label: Text
    values: tuple[Text, ...] = ()
    get_fn: str = ""
    set_fn: str = ""
    kind: str = "stepper"  # "stepper" | "radio" | "toggle" | "subpage" | "number" | "action" | "info"
    is_disabled_fn: str | None = None
    enabled_if_fn: str | None = None
    visible_if_fn: str | None = None
    disabled_reason: Text | None = None
    value_label_fn: str | None = None
    sub_page_sym: str | None = None
    sub_page: SubPageSpec | str | None = None
    sub_page_deps: tuple[str, ...] = ()
    sub_page_capacity: int = 64
    sub_page_depth: int = 1
    max_value_width: int = 0
    # Signed numeric bounds (kind == "number")
    min_val: int = 0
    max_val: int = 0
    step: int = 1
    unit: Text | None = None
    format_val_fn: str | None = None
    # Reversible preview, cancel, deferred save retry & state version hooks (optional)
    previewable: bool = False
    preview_fn: str | None = None
    cancel_fn: str | None = None
    retry_save_fn: str | None = None
    state_ver_fn: str | None = None
    # One-shot action hooks (kind == "action")
    action_fn: str | None = None
    is_busy_fn: str | None = None
    confirm_prompt: Text | None = None
    setting_key: str | None = None

    def __post_init__(self) -> None:
        require(bool(self.id), "PanelRowSpec.id must not be empty")
        require(
            self.kind in ("stepper", "radio", "toggle", "subpage", "number", "action", "info"),
            f"PanelRowSpec '{self.id}' invalid kind: {self.kind!r}",
        )
        require(
            0 <= self.max_value_width <= DYNAMIC_VALUE_MAX_CHARS,
            f"PanelRowSpec '{self.id}' max_value_width must be 0..{DYNAMIC_VALUE_MAX_CHARS} (got {self.max_value_width})",
        )
        if self.kind == "subpage":
            has_sym = bool(self.sub_page_sym)
            has_ref = self.sub_page is not None
            require(
                has_sym != has_ref,
                f"PanelRowSpec '{self.id}' subpage must specify exactly one of sub_page or sub_page_sym",
            )
            if has_sym:
                require(
                    bool(self.sub_page_sym) and self.sub_page_sym.isidentifier(),
                    f"PanelRowSpec '{self.id}' subpage requires valid sub_page_sym: {self.sub_page_sym!r}",
                )
                for dep in self.sub_page_deps:
                    require(
                        dep in VALID_WIDGET_KINDS,
                        f"PanelRowSpec '{self.id}' unknown sub_page_deps entry: {dep!r}",
                    )
                require(
                    1 <= self.sub_page_capacity <= 64,
                    f"PanelRowSpec '{self.id}' sub_page_capacity must be 1..64 (got {self.sub_page_capacity})",
                )
                require(
                    1 <= self.sub_page_depth <= 8,
                    f"PanelRowSpec '{self.id}' sub_page_depth must be 1..8 (got {self.sub_page_depth})",
                )
            else:
                if isinstance(self.sub_page, str):
                    require(bool(self.sub_page.strip()), f"PanelRowSpec '{self.id}' sub_page ID must not be empty")
                else:
                    require(
                        isinstance(self.sub_page, SubPageSpec),
                        f"PanelRowSpec '{self.id}' sub_page must be SubPageSpec or str ID",
                    )
        elif self.kind == "number":
            require(
                self.sub_page is None and self.sub_page_sym is None,
                f"PanelRowSpec '{self.id}' kind='number' cannot specify sub_page",
            )
            require(
                -2147483648 <= self.min_val <= self.max_val <= 2147483647,
                f"PanelRowSpec '{self.id}' number bounds [{self.min_val}, {self.max_val}] invalid for int32",
            )
            require(
                1 <= self.step <= 2147483647,
                f"PanelRowSpec '{self.id}' number step must be positive int32 (got {self.step})",
            )
            require(self.get_fn.isidentifier(), f"PanelRowSpec '{self.id}' invalid get_fn: {self.get_fn!r}")
            require(self.set_fn.isidentifier(), f"PanelRowSpec '{self.id}' invalid set_fn: {self.set_fn!r}")
        elif self.kind == "action":
            require(
                self.sub_page is None and self.sub_page_sym is None,
                f"PanelRowSpec '{self.id}' kind='action' cannot specify sub_page",
            )
            require(
                bool(self.action_fn) and self.action_fn.isidentifier(),
                f"PanelRowSpec '{self.id}' action requires valid action_fn: {self.action_fn!r}",
            )
        elif self.kind == "info":
            require(
                self.sub_page is None and self.sub_page_sym is None,
                f"PanelRowSpec '{self.id}' kind='info' cannot specify sub_page",
            )
        else:
            require(
                self.sub_page is None and self.sub_page_sym is None,
                f"PanelRowSpec '{self.id}' kind={self.kind!r} cannot specify sub_page or sub_page_sym",
            )
            if self.kind == "toggle":
                require(
                    len(self.values) in (0, 2),
                    f"PanelRowSpec '{self.id}' toggle must have 0 or 2 values (got {len(self.values)})",
                )
            else:
                require(
                    2 <= len(self.values) <= 8,
                    f"PanelRowSpec '{self.id}' must have 2..8 values (got {len(self.values)})",
                )
            require(self.get_fn.isidentifier(), f"PanelRowSpec '{self.id}' invalid get_fn: {self.get_fn!r}")
            require(self.set_fn.isidentifier(), f"PanelRowSpec '{self.id}' invalid set_fn: {self.set_fn!r}")

        if self.unit is not None:
            require(isinstance(self.unit, Text), f"PanelRowSpec '{self.id}' unit must be a Text instance")
        if self.disabled_reason is not None:
            require(
                isinstance(self.disabled_reason, Text),
                f"PanelRowSpec '{self.id}' disabled_reason must be a Text instance",
            )
        if self.confirm_prompt is not None:
            require(
                isinstance(self.confirm_prompt, Text),
                f"PanelRowSpec '{self.id}' confirm_prompt must be a Text instance",
            )
        for fname, val in (
            ("is_disabled_fn", self.is_disabled_fn),
            ("enabled_if_fn", self.enabled_if_fn),
            ("visible_if_fn", self.visible_if_fn),
            ("value_label_fn", self.value_label_fn),
            ("format_val_fn", self.format_val_fn),
            ("preview_fn", self.preview_fn),
            ("cancel_fn", self.cancel_fn),
            ("retry_save_fn", self.retry_save_fn),
            ("state_ver_fn", self.state_ver_fn),
            ("is_busy_fn", self.is_busy_fn),
        ):
            if val is not None:
                require(val.isidentifier(), f"PanelRowSpec '{self.id}' invalid {fname}: {val!r}")
        if self.previewable:
            require(
                self.kind in ("stepper", "radio", "number"),
                f"PanelRowSpec '{self.id}' previewable=True only supported on stepper/radio/number",
            )


@dataclass(frozen=True)
class PanelWidget:
    """Declarative multi-row parameter panel composed of independent PanelRowSpec controls."""

    rows: tuple[PanelRowSpec, ...]
    get_fn: str
    short_options: tuple[Text, ...] = ()
    get_short_label_fn: str | None = None

    def __post_init__(self) -> None:
        require(1 <= len(self.rows) <= 64, f"PanelWidget must have 1..64 rows (got {len(self.rows)})")
        row_ids = [r.id for r in self.rows]
        require(len(set(row_ids)) == len(row_ids), f"Duplicate PanelRowSpec id in {row_ids}")
        require(self.get_fn.isidentifier(), f"PanelWidget invalid get_fn: {self.get_fn!r}")
        require(
            bool(self.short_options) or self.get_short_label_fn is not None,
            "PanelWidget requires either short_options or get_short_label_fn for parent right-value",
        )
        if self.get_short_label_fn is not None:
            require(
                self.get_short_label_fn.isidentifier(),
                f"PanelWidget invalid get_short_label_fn: {self.get_short_label_fn!r}",
            )


@dataclass(frozen=True)
class ListWidget:
    """Declarative dynamic scrolling selector list (e.g. 16-slot LUT / shutter sound)."""

    options: tuple[Text, ...]
    get_fn: str
    pick_fn: str
    on_open_fn: str
    get_option_label_fn: str
    short_options: tuple[Text, ...] = ()
    get_short_label_fn: str | None = None
    max_value_width: int = 38

    def __post_init__(self) -> None:
        require(1 <= len(self.options) <= 64, f"ListWidget must have 1..64 options (got {len(self.options)})")
        if self.short_options:
            require(len(self.short_options) == len(self.options), "ListWidget short_options length mismatch")
        require(
            0 <= self.max_value_width <= DYNAMIC_VALUE_MAX_CHARS,
            f"ListWidget max_value_width must be 0..{DYNAMIC_VALUE_MAX_CHARS} (got {self.max_value_width})",
        )
        for fname, val in (
            ("get_fn", self.get_fn),
            ("pick_fn", self.pick_fn),
            ("on_open_fn", self.on_open_fn),
            ("get_option_label_fn", self.get_option_label_fn),
        ):
            require(val.isidentifier(), f"ListWidget invalid {fname}: {val!r}")
        if self.get_short_label_fn is not None:
            require(
                self.get_short_label_fn.isidentifier(),
                f"ListWidget invalid get_short_label_fn: {self.get_short_label_fn!r}",
            )


@dataclass(frozen=True)
class FilePickerWidget:
    """Declarative reusable SD file/directory picker (directory push/pop stays within 1 stack layer)."""

    on_pick_fn: str
    root_dir: str = ""
    extensions: tuple[str, ...] = ()
    fixed_first_item: Text | None = None
    capacity: int = 64
    next_page: SubPageSpec | str | None = None
    max_value_width: int = 38

    def __post_init__(self) -> None:
        require(self.on_pick_fn.isidentifier(), f"FilePickerWidget invalid on_pick_fn: {self.on_pick_fn!r}")
        require(1 <= self.capacity <= 64, f"FilePickerWidget capacity must be 1..64 (got {self.capacity})")
        require(
            0 <= self.max_value_width <= DYNAMIC_VALUE_MAX_CHARS,
            f"FilePickerWidget max_value_width must be 0..{DYNAMIC_VALUE_MAX_CHARS} (got {self.max_value_width})",
        )
        if self.next_page is not None:
            if isinstance(self.next_page, str):
                require(bool(self.next_page.strip()), "FilePickerWidget next_page ID must not be empty")
            else:
                require(
                    isinstance(self.next_page, SubPageSpec),
                    "FilePickerWidget next_page must be SubPageSpec or str ID",
                )


@dataclass(frozen=True)
class AssetManagerWidget:
    """Declarative multi-layer ViewStack asset manager (Home -> FileBrowser -> [Options] -> Slots + Confirm)."""

    desc_sym: str
    capacity: int = 64
    has_options_page: bool = False
    max_value_width: int = 38

    def __post_init__(self) -> None:
        require(self.desc_sym.isidentifier(), f"AssetManagerWidget invalid desc_sym: {self.desc_sym!r}")
        require(1 <= self.capacity <= 64, f"AssetManagerWidget capacity must be 1..64 (got {self.capacity})")
        require(
            0 <= self.max_value_width <= DYNAMIC_VALUE_MAX_CHARS,
            f"AssetManagerWidget max_value_width must be 0..{DYNAMIC_VALUE_MAX_CHARS} (got {self.max_value_width})",
        )


@dataclass(frozen=True)
class InfoViewerWidget:
    """Declarative read-only wrapped long-text viewer (paginates in ui_pool page_arena)."""

    body_zh: str = ""
    body_en: str = ""
    get_text_fn: str | None = None
    max_line_px: int = 980
    max_line_u16: int = 38
    capacity: int = 6

    def __post_init__(self) -> None:
        require(
            bool(self.body_en) or self.get_text_fn is not None,
            "InfoViewerWidget requires body_en or get_text_fn",
        )
        if self.get_text_fn is not None:
            require(self.get_text_fn.isidentifier(), f"InfoViewerWidget invalid get_text_fn: {self.get_text_fn!r}")
        require(1 <= self.capacity <= 64, f"InfoViewerWidget capacity must be 1..64 (got {self.capacity})")
        require(64 <= self.max_line_px <= 1024, f"InfoViewerWidget max_line_px out of range: {self.max_line_px}")
        require(4 <= self.max_line_u16 <= 40, f"InfoViewerWidget max_line_u16 out of range: {self.max_line_u16}")


WidgetSpec = (
    ChoiceWidget
    | ToggleWidget
    | PanelWidget
    | ListWidget
    | FilePickerWidget
    | AssetManagerWidget
    | InfoViewerWidget
)


def widget_kind_of(widget: WidgetSpec) -> str:
    if isinstance(widget, ChoiceWidget):
        return "choice"
    if isinstance(widget, ToggleWidget):
        return "toggle"
    if isinstance(widget, PanelWidget):
        return "panel"
    if isinstance(widget, ListWidget):
        return "list"
    if isinstance(widget, FilePickerWidget):
        return "file_picker"
    if isinstance(widget, AssetManagerWidget):
        return "asset_manager"
    if isinstance(widget, InfoViewerWidget):
        return "info_viewer"
    raise TypeError(f"Unsupported widget type: {type(widget)!r}")


@dataclass(frozen=True)
class SubPageSpec:
    """Declarative non-root ViewStack subpage referenced statically by a parent widget."""

    id: str
    title: Text
    widget: WidgetSpec
    required_capabilities: tuple[str, ...] = ()
    uses_ui_pool: bool = False

    def __post_init__(self) -> None:
        require(bool(self.id), "SubPageSpec.id must not be empty")
        _ = widget_kind_of(self.widget)

    @property
    def widget_kind(self) -> str:
        return widget_kind_of(self.widget)


@dataclass(frozen=True)
class PageSpec:
    """Declarative native menu entry + ViewStack root page specification."""

    id: str
    title: Text
    widget: WidgetSpec
    after_stock_row: int = 9
    target: str = "video"
    category: str = "video"
    on_parent_refresh_fn: str | None = None
    subpages: tuple[SubPageSpec, ...] = ()
    required_capabilities: tuple[str, ...] = ()
    uses_ui_pool: bool = False
    max_value_width: int = 0

    def __post_init__(self) -> None:
        require(bool(self.id), "PageSpec.id must not be empty")
        require(bool(self.target and self.target.strip()), f"PageSpec '{self.id}' target must not be empty")
        require(
            0 <= self.max_value_width <= DYNAMIC_VALUE_MAX_CHARS,
            f"PageSpec '{self.id}' max_value_width must be 0..{DYNAMIC_VALUE_MAX_CHARS} (got {self.max_value_width})",
        )
        if self.on_parent_refresh_fn is not None:
            require(
                self.on_parent_refresh_fn.isidentifier(),
                f"PageSpec '{self.id}' invalid on_parent_refresh_fn: {self.on_parent_refresh_fn!r}",
            )
        seen_sub: set[str] = {self.id}
        for sp in self.subpages:
            require(isinstance(sp, SubPageSpec), f"PageSpec '{self.id}' subpages must contain SubPageSpec entries")
            require(
                sp.id not in seen_sub,
                f"Duplicate subpage ID '{sp.id}' in PageSpec '{self.id}'",
            )
            seen_sub.add(sp.id)
        _ = widget_kind_of(self.widget)

    @property
    def widget_kind(self) -> str:
        return widget_kind_of(self.widget)


# ---- Single-source widget dependency, source, and static page-arena metadata ----


@dataclass(frozen=True)
class WidgetMeta:
    """Single-source declaration of a widget kind's C sources, internal pages, and static RAM bounds."""

    kind: str
    c_sources: tuple[tuple[str, str], ...]  # (relative to runtime/ui/, owner tag)
    internal_kinds: tuple[str, ...]
    required_capabilities: tuple[str, ...]
    uses_scroll_pool: bool
    uses_bars: bool
    retained_arena_bytes: int  # Conservative upper bound kept while suspended as ancestor (64B aligned)
    active_scratch_bytes: int  # Conservative transient scratch when active at stack top (64B aligned)


WIDGET_METADATA: dict[str, WidgetMeta] = {
    "choice": WidgetMeta(
        kind="choice",
        c_sources=(("widgets/choice.c", "widget_choice"),),
        internal_kinds=(),
        required_capabilities=("native_menu",),
        uses_scroll_pool=False,
        uses_bars=False,
        retained_arena_bytes=256,
        active_scratch_bytes=256,
    ),
    "toggle": WidgetMeta(
        kind="toggle",
        c_sources=(("widgets/panel.c", "widget_panel"),),
        internal_kinds=("panel",),
        required_capabilities=("native_menu",),
        uses_scroll_pool=False,
        uses_bars=True,
        retained_arena_bytes=256,
        active_scratch_bytes=256,
    ),
    "panel": WidgetMeta(
        kind="panel",
        c_sources=(("widgets/panel.c", "widget_panel"),),
        internal_kinds=(),
        required_capabilities=("native_menu",),
        uses_scroll_pool=False,
        uses_bars=True,
        retained_arena_bytes=512,
        active_scratch_bytes=512,
    ),
    "list": WidgetMeta(
        kind="list",
        c_sources=(("widgets/list.c", "widget_list"),),
        internal_kinds=(),
        required_capabilities=("native_menu",),
        uses_scroll_pool=True,
        uses_bars=False,
        retained_arena_bytes=512,
        active_scratch_bytes=1024,
    ),
    "file_picker": WidgetMeta(
        kind="file_picker",
        c_sources=(("widgets/file_picker.c", "widget_file_picker"),),
        internal_kinds=(),
        required_capabilities=("native_menu",),
        uses_scroll_pool=True,
        uses_bars=False,
        # Retained: 64-entry page dir table (8 KiB) + path stack (512 B) + current path/FileRef (512 B)
        retained_arena_bytes=9216,
        # Active scratch: sort buffer + UTF-8/name normalization temporaries
        active_scratch_bytes=4096,
    ),
    "asset_manager": WidgetMeta(
        kind="asset_manager",
        c_sources=(
            ("widgets/file_picker.c", "widget_file_picker"),
            ("widgets/asset_mgr.c", "widget_asset_mgr"),
        ),
        internal_kinds=("file_picker",),
        required_capabilities=("native_menu",),
        uses_scroll_pool=True,
        uses_bars=False,
        # Home page retained (FilePicker/Options/Slots internal layers accounted explicitly in analyzer)
        retained_arena_bytes=512,
        active_scratch_bytes=512,
    ),
    "info_viewer": WidgetMeta(
        kind="info_viewer",
        c_sources=(("widgets/info_viewer.c", "widget_info_viewer"),),
        internal_kinds=(),
        required_capabilities=("native_menu",),
        uses_scroll_pool=True,
        uses_bars=False,
        retained_arena_bytes=1024,
        active_scratch_bytes=1024,
    ),
}

# Static upper bounds for the non-arena UI pool partitions (single native draw object + double-buffered batches)
UI_POOL_OBJ_BLOCK_STATIC_BOUND = 8192   # 1 active + 1 retiring native GUI object block + callback/context state
UI_POOL_DRAW_BATCH_STATIC_BOUND = 16384  # 2 x 8 KiB double-buffered vector primitive command batches


@dataclass(frozen=True)
class PageTreeAnalysis:
    """Frozen static analysis of a root PageSpec and all recursively reachable subpages."""

    root_id: str
    capacity: int
    row_slot_pool: str  # "opt" | "scroll"
    row_slot_base: int
    max_depth: int
    deepest_path: tuple[str, ...]
    reachable_kinds: tuple[str, ...]
    reachable_pages: tuple[str, ...]
    uses_bars: bool
    uses_ui_pool: bool
    page_arena_peak_bytes: int
    page_arena_peak_path: tuple[str, ...]


def analyze_page_tree(
    root: PageSpec,
    *,
    target: TargetProfile | None = None,
    available_caps: Collection[str] | None = None,
    feature: str | None = None,
) -> PageTreeAnalysis:
    """Recursively resolve all reachable pages, dependencies, stack depth, capacity, and RAM bounds."""
    tp = target or load_target()
    tp.require_menu_target(root.target, feature=feature or root.id)
    face2 = target_face2_glyphs(tp)
    list_capacity = tp.budgets.menu_list_capacity
    max_options = tp.budgets.menu_max_options
    max_stack_depth = tp.budgets.view_stack_max_depth
    slot_sub_title = tp.budgets.text_slot_sub_title
    slot_sub_opt_base = tp.budgets.text_slot_sub_opt_base
    list_base = slot_sub_title - list_capacity

    def _validate_text(t: Text | None, label: str) -> None:
        if t is not None and face2 is not None:
            validate_text_for_target(t, tp, field_name=label, glyphs=face2)

    def _validate_widget_texts(w: WidgetSpec, prefix: str) -> None:
        if isinstance(w, ChoiceWidget):
            for i, opt in enumerate(w.options):
                _validate_text(opt, f"{prefix}.options[{i}]")
            for i, opt in enumerate(w.short_options):
                _validate_text(opt, f"{prefix}.short_options[{i}]")
            _validate_text(w.confirm_prompt, f"{prefix}.confirm_prompt")
        elif isinstance(w, ToggleWidget):
            for i, opt in enumerate(w.options):
                _validate_text(opt, f"{prefix}.options[{i}]")
            for i, opt in enumerate(w.short_options):
                _validate_text(opt, f"{prefix}.short_options[{i}]")
        elif isinstance(w, PanelWidget):
            for i, opt in enumerate(w.short_options):
                _validate_text(opt, f"{prefix}.short_options[{i}]")
            for row in w.rows:
                _validate_text(row.label, f"{prefix}.row[{row.id}].label")
                for i, vt in enumerate(row.values):
                    _validate_text(vt, f"{prefix}.row[{row.id}].values[{i}]")
                _validate_text(row.disabled_reason, f"{prefix}.row[{row.id}].disabled_reason")
                _validate_text(row.unit, f"{prefix}.row[{row.id}].unit")
                _validate_text(row.confirm_prompt, f"{prefix}.row[{row.id}].confirm_prompt")
        elif isinstance(w, ListWidget):
            for i, opt in enumerate(w.options):
                _validate_text(opt, f"{prefix}.options[{i}]")
            for i, opt in enumerate(w.short_options):
                _validate_text(opt, f"{prefix}.short_options[{i}]")
        elif isinstance(w, FilePickerWidget):
            _validate_text(w.fixed_first_item, f"{prefix}.fixed_first_item")
        elif isinstance(w, InfoViewerWidget):
            if w.body_zh and face2 is not None and any(ord(ch) >= 0x80 for ch in w.body_zh):
                missing = [ch for ch in w.body_zh if ch not in ("\n", "\r") and ch not in face2]
                require(
                    not missing,
                    f"{prefix}.body_zh contains characters missing from {tp.id} face[2]: {''.join(missing)!r}",
                )

    _validate_text(root.title, f"PageSpec({root.id}).title")
    for sp in root.subpages:
        _validate_text(sp.title, f"SubPageSpec({sp.id}).title")

    subpage_by_id: dict[str, SubPageSpec] = {sp.id: sp for sp in root.subpages}
    reachable_kinds_list: list[str] = []
    reachable_pages_list: list[str] = []
    max_capacity = 1
    uses_scroll_pool = False
    uses_bars = False
    uses_ui_pool = bool(root.uses_ui_pool)
    max_depth = 1
    deepest_path: tuple[str, ...] = (root.id,)
    peak_arena = 0
    peak_arena_path: tuple[str, ...] = (root.id,)

    def _add_kind(k: str) -> None:
        if k not in reachable_kinds_list:
            reachable_kinds_list.append(k)
        for ik in WIDGET_METADATA[k].internal_kinds:
            if ik not in reachable_kinds_list:
                reachable_kinds_list.append(ik)

    def _note_depth(depth: int, path: tuple[str, ...]) -> None:
        nonlocal max_depth, deepest_path
        if depth > max_stack_depth:
            ctx = f"Feature '{feature}' " if feature else ""
            raise ValueError(
                f"{ctx}page tree exceeds ViewStack max depth {max_stack_depth} "
                f"(depth {depth} at {' -> '.join(path)})"
            )
        if depth > max_depth:
            max_depth = depth
            deepest_path = path

    def _note_arena(bytes_needed: int, path: tuple[str, ...]) -> None:
        nonlocal peak_arena, peak_arena_path
        if bytes_needed > peak_arena:
            peak_arena = bytes_needed
            peak_arena_path = path

    def _check_caps(req_caps: tuple[str, ...], path: tuple[str, ...]) -> None:
        if available_caps is None:
            return
        for cap in req_caps:
            if cap not in available_caps:
                ctx = f"Feature '{feature}' " if feature else ""
                raise ValueError(
                    f"{ctx}page path {' -> '.join(path)} on target '{tp.id}' "
                    f"requires missing capability '{cap}'"
                )

    def _resolve_child(ref: SubPageSpec | str, path: tuple[str, ...]) -> SubPageSpec:
        if isinstance(ref, SubPageSpec):
            return ref
        if ref not in subpage_by_id:
            ctx = f"Feature '{feature}' " if feature else ""
            raise ValueError(
                f"{ctx}missing subpage '{ref}' referenced at {' -> '.join(path)} -> {ref}"
            )
        return subpage_by_id[ref]

    def _visit(
        node_id: str,
        widget: WidgetSpec,
        req_caps: tuple[str, ...],
        node_uses_pool: bool,
        path: tuple[str, ...],
        active_ids: tuple[str, ...],
        ancestors_retained: int,
    ) -> None:
        nonlocal max_capacity, uses_scroll_pool, uses_bars, uses_ui_pool

        kind = widget_kind_of(widget)
        _validate_widget_texts(widget, f"Page({node_id})")
        meta = WIDGET_METADATA[kind]
        _add_kind(kind)
        _check_caps(meta.required_capabilities + req_caps, path)
        reachable_pages_list.append(" -> ".join(path))

        if meta.uses_scroll_pool:
            uses_scroll_pool = True
        if meta.uses_bars:
            uses_bars = True
        if node_uses_pool:
            uses_ui_pool = True

        depth = len(path)
        _note_depth(depth, path)
        _note_arena(ancestors_retained + meta.retained_arena_bytes + meta.active_scratch_bytes, path)

        if isinstance(widget, ChoiceWidget):
            max_capacity = max(max_capacity, len(widget.options))
            if widget.row_bars:
                uses_bars = True
        elif isinstance(widget, ToggleWidget):
            max_capacity = max(max_capacity, 1)
        elif isinstance(widget, ListWidget):
            max_capacity = max(max_capacity, min(list_capacity, len(widget.options)))
        elif isinstance(widget, InfoViewerWidget):
            max_capacity = max(max_capacity, min(list_capacity, widget.capacity))
            uses_ui_pool = True
        elif isinstance(widget, FilePickerWidget):
            max_capacity = max(max_capacity, min(list_capacity, widget.capacity))
            if widget.next_page is not None:
                child = _resolve_child(widget.next_page, path)
                if child.id in active_ids:
                    ctx = f"Feature '{feature}' " if feature else ""
                    raise ValueError(
                        f"{ctx}cyclic subpage reference detected: {' -> '.join((*path, child.id))}"
                    )
                _validate_text(child.title, f"SubPageSpec({child.id}).title")
                _visit(
                    child.id,
                    child.widget,
                    child.required_capabilities,
                    child.uses_ui_pool,
                    (*path, child.id),
                    (*active_ids, child.id),
                    ancestors_retained + meta.retained_arena_bytes,
                )
        elif isinstance(widget, AssetManagerWidget):
            max_capacity = max(max_capacity, min(list_capacity, widget.capacity))
            # Internal ViewStack layers: Home (current) -> FilePicker -> [Options] -> Slots (Confirm is modal: 0 layers)
            fp_meta = WIDGET_METADATA["file_picker"]
            home_retained = ancestors_retained + meta.retained_arena_bytes
            fp_path = (*path, "file_picker")
            _note_depth(len(fp_path), fp_path)
            _note_arena(home_retained + fp_meta.retained_arena_bytes + fp_meta.active_scratch_bytes, fp_path)
            after_fp_retained = home_retained + fp_meta.retained_arena_bytes
            if widget.has_options_page:
                opt_path = (*fp_path, "options")
                _note_depth(len(opt_path), opt_path)
                _note_arena(after_fp_retained + 512 + 512, opt_path)
                slots_path = (*opt_path, "slots")
                slots_retained = after_fp_retained + 512
            else:
                slots_path = (*fp_path, "slots")
                slots_retained = after_fp_retained
            _note_depth(len(slots_path), slots_path)
            _note_arena(slots_retained + 1024 + 1024, slots_path)
        elif isinstance(widget, PanelWidget):
            max_capacity = max(max_capacity, min(list_capacity, len(widget.rows)))
            if len(widget.rows) > max_options:
                uses_scroll_pool = True
            child_retained = ancestors_retained + meta.retained_arena_bytes
            for row in widget.rows:
                if row.kind != "subpage":
                    continue
                uses_scroll_pool = True
                if row.sub_page is not None:
                    row_path = (*path, f"row:{row.id}")
                    child = _resolve_child(row.sub_page, row_path)
                    if child.id in active_ids:
                        ctx = f"Feature '{feature}' " if feature else ""
                        raise ValueError(
                            f"{ctx}cyclic subpage reference detected: {' -> '.join((*path, child.id))}"
                        )
                    _validate_text(child.title, f"SubPageSpec({child.id}).title")
                    _visit(
                        child.id,
                        child.widget,
                        child.required_capabilities,
                        child.uses_ui_pool,
                        (*path, child.id),
                        (*active_ids, child.id),
                        child_retained,
                    )
                else:
                    # Explicit custom C subpage declaration (never guess dependencies from symbol name)
                    assert row.sub_page_sym is not None
                    max_capacity = max(max_capacity, min(list_capacity, row.sub_page_capacity))
                    for dep_kind in row.sub_page_deps:
                        _add_kind(dep_kind)
                        _check_caps(WIDGET_METADATA[dep_kind].required_capabilities, (*path, row.sub_page_sym))
                    sym_path = (*path, row.sub_page_sym)
                    reachable_pages_list.append(" -> ".join(sym_path))
                    _note_depth(depth + row.sub_page_depth, sym_path)
                    dep_peak = max(
                        (
                            WIDGET_METADATA[dk].retained_arena_bytes + WIDGET_METADATA[dk].active_scratch_bytes
                            for dk in row.sub_page_deps
                        ),
                        default=1024,
                    )
                    _note_arena(child_retained + dep_peak, sym_path)

    _visit(
        root.id,
        root.widget,
        root.required_capabilities,
        root.uses_ui_pool,
        (root.id,),
        (root.id,),
        0,
    )

    if max_capacity > max_options:
        uses_scroll_pool = True
    row_slot_pool = "scroll" if uses_scroll_pool else "opt"
    row_slot_base = list_base if uses_scroll_pool else slot_sub_opt_base

    return PageTreeAnalysis(
        root_id=root.id,
        capacity=max_capacity,
        row_slot_pool=row_slot_pool,
        row_slot_base=row_slot_base,
        max_depth=max_depth,
        deepest_path=deepest_path,
        reachable_kinds=tuple(reachable_kinds_list),
        reachable_pages=tuple(reachable_pages_list),
        uses_bars=uses_bars,
        uses_ui_pool=uses_ui_pool,
        page_arena_peak_bytes=peak_arena,
        page_arena_peak_path=peak_arena_path,
    )
