"""CEVA-XM6 threshold tuning and IPU-gated PCNNP/Z8M1 NPU hot-loading."""

from __future__ import annotations

from pathlib import Path

from z52patch.builder import Feature
from z52patch.hooks import HookSpec
from z52patch.image import ROOT
from z52patch.target import TargetProfile, load_target
from z52patch.ui_schema import (
    FilePickerWidget,
    InfoViewerWidget,
    PageSpec,
    PanelRowSpec,
    PanelWidget,
    SubPageSpec,
    Text,
)

FEAT_DIR = Path(__file__).resolve().parent

# Verified Z5 II C1.20 PCNNP model IDs in slot order 0..9.
# All 10 Chinese labels use exactly 2 CJK chars + compact "(ID)" with zero ASCII spaces
# so every row renders in face[2] with identical column alignment.
_PCNNP_SLOT_LABELS: tuple[tuple[str, str], ...] = (
    ("S00:人物(700)", "S00 Person (700)"),
    ("S01:局部(710)", "S01 Crop-2 (710)"),
    ("S02:分类(720)", "S02 Cls-12 (720)"),
    ("S03:动物(740)", "S03 Animal (740)"),
    ("S04:载具(750)", "S04 Vehicle (750)"),
    ("S05:场景(760)", "S05 Scene (760)"),
    ("S06:辅助(1100)", "S06 Aux-1 (1100)"),
    ("S07:精检(1104)", "S07 Refine (1104)"),
    ("S08:鸟类(744)", "S08 Bird (744)"),
    ("S09:飞机(754)", "S09 Plane (754)"),
)


def _slot_action_row(slot: int) -> PanelRowSpec:
    zh_lbl, en_lbl = _PCNNP_SLOT_LABELS[slot]
    return PanelRowSpec(
        id=f"slot_{slot}",
        label=Text(zh_lbl, en_lbl),
        kind="action",
        is_disabled_fn=f"z52_pcnnp_slot_is_stock_{slot}",
        value_label_fn=f"z52_pcnnp_slot_value_{slot}",
        action_fn=f"z52_pcnnp_slot_restore_{slot}",
        is_busy_fn="z52_pcnnp_is_busy",
        confirm_prompt=Text(f"恢复S{slot:02d}为内置?", f"Restore S{slot:02d} to ROM?"),
    )


class PcnnpAfFeature(Feature):
    name = "pcnnp_af"
    domain = "photo"
    description = (
        "CEVA-XM6 AI subject-detection threshold tuning and IPU-gated SD PCNNP/Z8M1 "
        "NPU hot-loading with ROM rollback"
    )
    supported_targets = ("z52_c120",)
    required_capabilities = ("native_menu", "c120_pcnnp_af")
    requires = ("gate",)
    c_sources = (
        FEAT_DIR / "pcnnp_af.c",
        FEAT_DIR / "pcnnp_cfg.c",
        FEAT_DIR / "pcnnp_ipu_gate.c",
        FEAT_DIR / "pcnnp_menu.c",
        FEAT_DIR / "pcnnp_npu.c",
        FEAT_DIR / "pcnnp_validate.c",
        FEAT_DIR / "pcnnp_worker.c",
        FEAT_DIR / "pcnnp_xm6.c",
        ROOT / "runtime" / "services" / "z52_crc32.c",
    )
    include_dirs = (FEAT_DIR,)
    patch_init_fn = "z52_pcnnp_init"
    tick_fn = "z52_pcnnp_tick"
    ram_bytes = 10496  # v5 state (+IPU telemetry) + aligned I/O + 8 KiB worker stack + per-slot meta + SD cfg state
    ram_align = 64
    staging_owners = ("PCNNP",)

    def menu_items(self) -> list[PageSpec]:
        root_rows = (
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
                id="auto_load",
                label=Text("启用自定义模型", "Custom Models"),
                values=(Text("关", "OFF"), Text("开", "ON")),
                get_fn="z52_pcnnp_auto_load_get",
                set_fn="z52_pcnnp_auto_load_set",
                kind="toggle",
            ),
            PanelRowSpec(
                id="model",
                label=Text("加载SD模型", "Load SD Model"),
                kind="subpage",
                value_label_fn="z52_pcnnp_model_row_value",
                sub_page="pcnnp_af_model",
            ),
            PanelRowSpec(
                id="all_slots",
                label=Text("模型槽位", "Model Slots"),
                kind="subpage",
                value_label_fn="z52_pcnnp_slots_summary",
                sub_page="pcnnp_af_slots",
            ),
            PanelRowSpec(
                id="restore_all",
                label=Text("全部还原内置", "Restore All ROM"),
                kind="action",
                visible_if_fn="z52_pcnnp_has_live",
                value_label_fn="z52_pcnnp_restore_all_value",
                action_fn="z52_pcnnp_restore_all_action",
                is_busy_fn="z52_pcnnp_is_busy",
                confirm_prompt=Text("全部还原内置模型?", "Restore all to ROM?"),
            ),
        )
        all_slot_rows = tuple(_slot_action_row(s) for s in range(10))
        return [
            PageSpec(
                id="pcnnp_af",
                title=Text("AI识别增强", "AI Subject AF"),
                widget=PanelWidget(
                    rows=root_rows,
                    get_fn="z52_pcnnp_menu_get",
                    short_options=(
                        Text("标准", "STD"),
                        Text("高敏", "HIGH"),
                        Text("低敏", "LOW"),
                        Text("标准", "STD"),
                    ),
                    get_short_label_fn="z52_pcnnp_short_label",
                ),
                subpages=(
                    SubPageSpec(
                        id="pcnnp_af_model",
                        title=Text("加载SD模型", "Load SD Model"),
                        widget=FilePickerWidget(
                            root_dir="IMPORT\\PCNNP",
                            extensions=(".pcn", ".bin"),
                            on_pick_fn="z52_pcnnp_model_on_pick",
                            next_page="pcnnp_af_err",
                        ),
                        uses_ui_pool=True,
                    ),
                    SubPageSpec(
                        id="pcnnp_af_slots",
                        title=Text("模型槽位", "Model Slots"),
                        widget=PanelWidget(
                            rows=all_slot_rows,
                            get_fn="z52_pcnnp_menu_get",
                            get_short_label_fn="z52_pcnnp_short_label",
                        ),
                        uses_ui_pool=True,
                    ),
                    SubPageSpec(
                        id="pcnnp_af_err",
                        title=Text("模型加载失败", "Model Load Failed"),
                        widget=InfoViewerWidget(
                            get_text_fn="z52_pcnnp_error_detail",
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
