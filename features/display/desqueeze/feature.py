"""Opt-in movie monitor experiment, using only existing ABI v3 slots."""
from pathlib import Path

from z52patch.builder import Feature, LvPipeRequest, SettingSpec
from z52patch.target import load_target
from z52patch.ui_schema import ChoiceWidget, PageSpec, Text

HERE = Path(__file__).resolve().parent
RATIOS = ("1.25", "1.30", "1.33", "1.50", "1.60", "1.80", "2.00")


class DesqueezeFeature(Feature):
    name = "desqueeze"
    domain = "display"
    description = "Experimental anamorphic movie monitor (session only)"
    requires = ("gate",)
    supported_targets = ("z52_c120",)
    required_capabilities = ("native_menu", "c120_lv_pipe")
    c_sources = (HERE / "desqueeze.c",)
    include_dirs = (HERE,)
    uses_mp_disp = True
    ram_bytes = 64

    def settings(self):
        return (SettingSpec(key_id=0x0D01, key="desqueeze.ratio", c_name="desqueeze_ratio",
                            value_type="u8", storage="session", max_val=len(RATIOS)),)

    def menu_items(self):
        choices = (Text("关闭", "Off"),) + tuple(Text(r + "x", r + "x") for r in RATIOS)
        return [PageSpec(
            id=self.name, title=Text("变形镜头还原", "Anamorphic view"),
            target="video", category="display",
            widget=ChoiceWidget(options=choices, short_options=choices,
                                get_fn="z52_dsq_get", pick_fn="z52_dsq_pick",
                                setting_key="desqueeze.ratio"))]

    def lv_requests(self):
        return (LvPipeRequest(stage="display_geometry", access="hw_config",
                              resource="disp_geom_hw", shoot_modes=("video",),
                              callback_fn="z52_dsq_after", purpose="Fit movie monitor window"),)

    def hooks(self, target=None):
        t = target or load_target()
        hooks = []
        for i in range(4):
            for stage in ("before", "after"):
                hooks.append(t.make_hook(f"lv_window_{i}", f"z52_dsq_{stage}",
                                         stage=stage, priority=80, feature=self.name))
        for i in range(2):
            hooks.append(t.make_hook(f"lv_mask_{i}", "z52_dsq_mask",
                                     stage="before", priority=80, feature=self.name))
        return hooks
