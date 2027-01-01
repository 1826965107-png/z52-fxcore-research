"""Selective DCIM media cleanup that keeps dynamic-patch assets intact."""
from __future__ import annotations

from pathlib import Path

from z52patch.builder import Feature
from z52patch.image import ROOT
from z52patch.ui_schema import PageSpec, PanelRowSpec, PanelWidget, Text

HERE = Path(__file__).resolve().parent


class SafeWipeFeature(Feature):
    name = "safe_wipe"
    domain = "storage"
    description = "Selective DCIM photo/video cleanup preserving Z52 patch, LUTs, sounds, models and config"
    supported_targets = ("z52_c120",)
    required_capabilities = ("native_menu",)
    requires = ("gate",)
    c_sources = (
        ROOT / "runtime" / "services" / "z52_fs.c",
        HERE / "safe_wipe.c",
        HERE / "safe_wipe_menu.c",
    )
    include_dirs = (HERE,)
    patch_init_fn = "z52_safe_wipe_init"
    ram_bytes = (12 + 2 * 384) * 1024  # worker + two bounded in-memory previews
    ram_align = 64
    ram_arena = "patch_ext"

    def menu_items(self) -> list[PageSpec]:
        return [
            PageSpec(
                id="safe_wipe",
                title=Text("安全清卡", "Safe card wipe"),
                widget=PanelWidget(
                    rows=(
                        PanelRowSpec(
                            id="card_a",
                            label=Text("A卡影像", "Card A media"),
                            kind="info",
                            value_label_fn="z52_safe_wipe_card_value_a",
                        ),
                        PanelRowSpec(
                            id="card_b",
                            label=Text("B卡影像", "Card B media"),
                            kind="info",
                            value_label_fn="z52_safe_wipe_card_value_b",
                        ),
                        PanelRowSpec(
                            id="scan",
                            label=Text("扫描两张卡", "Scan both cards"),
                            kind="action",
                            action_fn="z52_safe_wipe_action_scan",
                            is_busy_fn="z52_safe_wipe_is_busy",
                        ),
                        PanelRowSpec(
                            id="clear_a",
                            label=Text("删除A卡预览项", "Delete A preview"),
                            kind="action",
                            action_fn="z52_safe_wipe_action_clear_a",
                            is_disabled_fn="z52_safe_wipe_clear_a_disabled",
                            is_busy_fn="z52_safe_wipe_is_busy",
                            confirm_prompt=Text("删除A卡已扫描影像?", "Delete A scanned files?"),
                        ),
                        PanelRowSpec(
                            id="clear_b",
                            label=Text("删除B卡预览项", "Delete B preview"),
                            kind="action",
                            action_fn="z52_safe_wipe_action_clear_b",
                            is_disabled_fn="z52_safe_wipe_clear_b_disabled",
                            is_busy_fn="z52_safe_wipe_is_busy",
                            confirm_prompt=Text("删除B卡已扫描影像?", "Delete B scanned files?"),
                        ),
                        PanelRowSpec(
                            id="kept",
                            label=Text("保留Z52和IMPORT", "Keep Z52 and IMPORT"),
                            kind="info",
                        ),
                    ),
                    get_fn="z52_safe_wipe_menu_get",
                    get_short_label_fn="z52_safe_wipe_short_label",
                    on_exit_fn="z52_safe_wipe_menu_exit",
                ),
                after_stock_row=0,
                target="setup",
                category="setup",
            ),
        ]
