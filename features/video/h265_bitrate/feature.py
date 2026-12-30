"""H.265 video quality / custom bitrate (视频品质 (H.265)) feature for Nikon Z5 II C1.20."""
from __future__ import annotations

from pathlib import Path

from z52patch.builder import Feature, SettingSpec
from z52patch.hooks import HookSpec
from z52patch.image import ROOT
from z52patch.target import TargetProfile, load_target
from z52patch.ui_schema import PageSpec, PanelRowSpec, PanelWidget, Text

FEAT_DIR = Path(__file__).resolve().parent


class H265BitrateFeature(Feature):
    name = "h265_bitrate"
    domain = "video"
    description = (
        "Custom H.265 video bitrate tiers (100% / 60% / 45% / 30% / 20%) via "
        "Slot 77 rate-row hook with zero-SNOR dual-copy SD card_cfg persistence"
    )
    supported_targets = ("z52_c120",)
    required_capabilities = ("native_menu", "c120_og_h265", "card_cfg")
    requires = ("gate",)
    c_sources = (
        ROOT / "runtime" / "services" / "z52_fs.c",
        FEAT_DIR / "h265_bitrate.c",
    )
    include_dirs = (FEAT_DIR,)
    patch_init_fn = "z52_h265_bitrate_init"
    tick_fn = "z52_h265_bitrate_tick"
    uses_asset_svc = True
    ram_bytes = 64  # z52_h265_bitrate_state_t (checked by _Static_assert)

    def settings(self) -> tuple[SettingSpec, ...]:
        return (
            SettingSpec(
                key_id=0x0B01,
                key="h265_bitrate.tier",
                c_name="h265_bitrate_tier",
                value_type="u8",
                storage="card",
                default=0,
                min_val=0,
                max_val=4,
            ),
        )

    def menu_items(self) -> list[PageSpec]:
        return [
            PageSpec(
                id="h265_bitrate",
                title=Text("视频品质 (H.265)", "Video quality (H.265)"),
                widget=PanelWidget(
                    rows=(
                        PanelRowSpec(
                            id="bitrate",
                            label=Text("码率", "Bitrate"),
                            values=(
                                Text("最低 20%", "Min 20%"),
                                Text("低 30%", "Low 30%"),
                                Text("基本 45%", "Basic 45%"),
                                Text("中 60%", "Med 60%"),
                                Text("正常 100%", "Norm 100%"),
                            ),
                            get_fn="z52_h265_bitrate_step_get",
                            set_fn="z52_h265_bitrate_step_set",
                            kind="stepper",
                        ),
                    ),
                    get_fn="z52_h265_bitrate_menu_get",
                    short_options=(
                        Text("正常", "NORM"),
                        Text("60%", "60%"),
                        Text("45%", "45%"),
                        Text("30%", "30%"),
                        Text("20%", "20%"),
                    ),
                ),
                after_stock_row=9,
                category="video",
                target="video",
                uses_ui_pool=True,
            )
        ]

    def hooks(self, target: TargetProfile | None = None) -> list[HookSpec]:
        t = target or load_target()
        specs: list[HookSpec] = []
        # Slot 77: H.265 rate-row selector (4 sites, shared cleanly with h265_opengate @ priority=50)
        for i in range(4):
            key = f"hv_rate_{i}"
            specs.append(
                t.make_hook(
                    key,
                    "z52_h265_bitrate_rate_before",
                    stage="before",
                    priority=40,
                    feature=self.name,
                )
            )
            specs.append(
                t.make_hook(
                    key,
                    "z52_h265_bitrate_rate_after",
                    stage="after",
                    priority=40,
                    feature=self.name,
                )
            )
        return specs
