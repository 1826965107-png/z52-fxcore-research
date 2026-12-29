"""Debug-only XM6 threshold tuning and gated PCNNP/Z8M1 NPU hot-loading."""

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
        "CEVA-XM6 AI subject-detection threshold tuning and IPU-gated SD PCNNP/Z8M1 "
        "NPU hot-loading with ROM rollback"
    )
    supported_targets = ("z52_c120",)
    required_capabilities = ("native_menu", "c120_pcnnp_af", "snor_settings")
    requires = ("gate",)
    c_sources = (
        FEAT_DIR / "pcnnp_af.c",
        FEAT_DIR / "pcnnp_ipu_gate.c",
        FEAT_DIR / "pcnnp_validate.c",
        FEAT_DIR / "pcnnp_worker.c",
        ROOT / "runtime" / "services" / "z52_crc32.c",
    )
    include_dirs = (FEAT_DIR,)
    patch_init_fn = "z52_pcnnp_init"
    tick_fn = "z52_pcnnp_tick"
    ram_bytes = 6400  # v5 state (+IPU gate telemetry) + aligned I/O + 4 KiB worker stack + paths
    ram_align = 64
    staging_owners = ("PCNNP",)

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
                            root_dir="IMPORT\\PCNNP",
                            extensions=(".pcn",),
                            fixed_first_item=Text("内置默认", "Stock (ROM)"),
                            on_pick_fn="z52_pcnnp_model_on_pick",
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
            specs.append(t.make_hook(key, "z52_pcnnp_load_before", stage="before", feature=self.name))
            specs.append(t.make_hook(key, "z52_pcnnp_load_after", stage="after", feature=self.name))

        # Slot 79: CEVA-XM6 AI ELF loader, one physical site.
        specs.append(t.make_hook("xm6_elf_load", "z52_pcnnp_xm6_elf_before", stage="before", feature=self.name))
        specs.append(t.make_hook("xm6_elf_load", "z52_pcnnp_xm6_elf_after", stage="after", feature=self.name))

        # Slot 80: IPU readiness acquiring checks (9 BL sites).
        for i in range(9):
            specs.append(t.make_hook(f"ipu_ready_acq_{i}", "z52_pcnnp_ipu_ready_acq_after", stage="after", feature=self.name))

        # Slot 81: IPU readiness probe-only check (0x40C89518).
        specs.append(t.make_hook("ipu_ready_probe", "z52_pcnnp_ipu_ready_probe_after", stage="after", feature=self.name))

        # Slot 82: IPU service-node take (8 BL sites).
        for i in range(8):
            specs.append(t.make_hook(f"ipu_take_{i}", "z52_pcnnp_ipu_take_after", stage="after", feature=self.name))

        # Slot 83: IPU service-node post (7 BL + 1 tail B).
        for i in range(8):
            specs.append(t.make_hook(f"ipu_post_{i}", "z52_pcnnp_ipu_post_after", stage="after", feature=self.name))

        # Slot 84: IPU driver job submit (2 BL sites).
        for i in range(2):
            specs.append(t.make_hook(f"ipu_drv_submit_{i}", "z52_pcnnp_ipu_submit_after", stage="after", feature=self.name))

        # Slot 85: IPU driver job completion (1 BL site).
        specs.append(t.make_hook("ipu_drv_complete", "z52_pcnnp_ipu_complete_before", stage="before", feature=self.name))
        specs.append(t.make_hook("ipu_drv_complete", "z52_pcnnp_ipu_complete_after", stage="after", feature=self.name))

        # Slot 86: IPU driver reset / recovery (1 BL site).
        specs.append(t.make_hook("ipu_drv_reset", "z52_pcnnp_ipu_reset_before", stage="before", feature=self.name))

        # Slot 87: Stock PCNNP ROM->NPU DRAM DMA sites (2 BL sites).
        for i in range(2):
            specs.append(t.make_hook(f"pcnnp_dma_{i}", "z52_pcnnp_dma_obs_before", stage="before", feature=self.name))

        return specs
