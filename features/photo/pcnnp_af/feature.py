"""Debug-only XM6 threshold tuning and PCNNP/Z8M1 model verification."""

from __future__ import annotations

from pathlib import Path

from z52patch.builder import Feature, SettingSpec
from z52patch.hooks import HookSpec
from z52patch.image import ROOT
from z52patch.target import TargetProfile, load_target
from z52patch.ui_schema import (
    FilePickerWidget,
    PageSpec,
    PanelRowSpec,
    PanelWidget,
    SubPageSpec,
    Text,
)

FEAT_DIR = Path(__file__).resolve().parent


class PcnnpAfFeature(Feature):
    name = "pcnnp_af"
    domain = "photo"
    description = (
        "CEVA-XM6 AI subject-detection threshold tuning and SD PCNNP/Z8M1 "
        "read-only model verification (--profile debug)"
    )
    debug_only = True
    supported_targets = ("z52_c120",)
    required_capabilities = ("native_menu", "c120_pcnnp_af", "snor_settings")
    requires = ("gate",)
    c_sources = (
        FEAT_DIR / "pcnnp_af.c",
        FEAT_DIR / "pcnnp_validate.c",
        FEAT_DIR / "pcnnp_worker.c",
        ROOT / "runtime" / "services" / "z52_crc32.c",
    )
    include_dirs = (FEAT_DIR,)
    tick_fn = "z52_pcnnp_tick"
    ram_bytes = 5952  # state + aligned I/O + 4 KiB worker stack + rel/short/display model paths
    ram_align = 64

    def settings(self) -> tuple[SettingSpec, ...]:
        return (
            SettingSpec(
                key_id=0x0A01,
                key="pcnnp_af.mode",
                c_name="pcnnp_af_mode",
                value_type="u8",
                storage="snor",
                default=0,
                min_val=0,
                max_val=3,
            ),
        )

    def menu_items(self) -> list[PageSpec]:
        return [
            PageSpec(
                id="pcnnp_af",
                title=Text("AI识别增强", "AI Subject AF"),
                widget=PanelWidget(
                    rows=(
                        PanelRowSpec(
                            id="sensitivity",
                            label=Text("灵敏度", "Sensitivity"),
                            values=(
                                Text("低(减少误识别)", "Low (Strict)"),
                                Text("中(标准默认)", "Mid (Stock)"),
                                Text("高(弱光/小目标)", "High (LowLight)"),
                            ),
                            get_fn="z52_pcnnp_sens_get",
                            set_fn="z52_pcnnp_sens_set",
                            kind="stepper",
                        ),
                        PanelRowSpec(
                            id="model",
                            label=Text("SD模型", "SD Model"),
                            kind="subpage",
                            value_label_fn="z52_pcnnp_model_row_value",
                            sub_page="pcnnp_af_model",
                        ),
                    ),
                    get_fn="z52_pcnnp_menu_get",
                    short_options=(
                        Text("标准", "STD"),
                        Text("高敏", "HIGH"),
                        Text("防误", "STRC"),
                        Text("标准", "STD"),
                    ),
                    get_short_label_fn="z52_pcnnp_short_label",
                ),
                subpages=(
                    SubPageSpec(
                        id="pcnnp_af_model",
                        title=Text("SD模型", "SD Model"),
                        widget=FilePickerWidget(
                            root_dir="Z52\\PCNNP",
                            extensions=(".pcn",),
                            fixed_first_item=Text("内置默认", "Stock (ROM)"),
                            on_pick_fn="z52_pcnnp_model_on_pick",
                            get_drive_fn="z52_pcnnp_patch_drive",
                        ),
                        uses_ui_pool=True,
                    ),
                ),
                after_stock_row=9,
                category="photo",
                target="photo",
                uses_ui_pool=True,
            ),
        ]

    def hooks(self, target: TargetProfile | None = None) -> list[HookSpec]:
        t = target or load_target()
        specs: list[HookSpec] = []

        # Slot 78: PCNNP model DMA loader, two physical sites.
        for key in ("pcnnp_load_0", "pcnnp_load_1"):
            specs.append(
                t.make_hook(
                    key,
                    "z52_pcnnp_load_before",
                    stage="before",
                    feature=self.name,
                )
            )
            specs.append(
                t.make_hook(
                    key,
                    "z52_pcnnp_load_after",
                    stage="after",
                    feature=self.name,
                )
            )

        # Slot 79: CEVA-XM6 AI ELF loader, one physical site.
        specs.append(
            t.make_hook(
                "xm6_elf_load",
                "z52_pcnnp_xm6_elf_before",
                stage="before",
                feature=self.name,
            )
        )
        specs.append(
            t.make_hook(
                "xm6_elf_load",
                "z52_pcnnp_xm6_elf_after",
                stage="after",
                feature=self.name,
            )
        )
        return specs
