"""Custom Shutter Sound (自定义快门音) feature for Nikon Z5 II (C1.20)."""
from __future__ import annotations

from pathlib import Path

from z52patch.builder import Feature, SettingSpec
from z52patch.image import ROOT
from z52patch.ui_schema import (
    AssetManagerWidget,
    ListWidget,
    PageSpec,
    PanelRowSpec,
    PanelWidget,
    SubPageSpec,
    Text,
)

FEAT_DIR = Path(__file__).resolve().parent


class ShutterSoundFeature(Feature):
    name = "shutter_sound"
    domain = "audio"
    description = "16-slot custom shutter sound (3 built-in presets + 13 SD WAV import/delete slots)"
    required_capabilities = ("native_menu", "c120_shutter_pcm")
    requires = ("gate",)
    c_sources = (
        ROOT / "runtime" / "services" / "z52_fs.c",
        ROOT / "runtime" / "services" / "z52_crc32.c",
        ROOT / "runtime" / "services" / "z52_str.c",
        ROOT / "runtime" / "ui" / "z52_ui_kit.c",
        ROOT / "runtime" / "codecs" / "z52_wav_io.c",
        FEAT_DIR / "shutter_sound.c",
    )
    include_dirs = (FEAT_DIR,)
    tick_fn = "z52_shutter_sound_tick"
    uses_asset_svc = True
    staging_owners = ("SHUTTER",)
    ram_bytes = 196608  # z52_shutter_sound_ram_t (192 KiB: up to 1.0 s PCM + silent rear-curtain PCM + 13-slot metadata)
    ram_arena = "patch_ext"

    def settings(self) -> tuple[SettingSpec, ...]:
        return (
            SettingSpec(
                key_id=0x0401,
                key="shutter_sound.mode",
                c_name="shutter_sound_mode",
                value_type="u8",
                storage="snor",
                default=0,
                min_val=0,
                max_val=16,
                snor_bias=1,
            ),
            SettingSpec(
                key_id=0x0402,
                key="shutter_sound.witness",
                c_name="shutter_sound_witness",
                value_type="u8",
                storage="snor",
                default=0,
                min_val=0,
                max_val=3,
            ),
            SettingSpec(
                key_id=0x0403,
                key="shutter_sound.recovery",
                c_name="shutter_sound_recovery",
                value_type="bytes",
                storage="card",
                default=b"",
                max_len=64,
            ),
            SettingSpec(
                key_id=0x0404,
                key="shutter_sound.mech_sound",
                c_name="shutter_mech_sound",
                value_type="u8",
                storage="card",
                default=0,
                min_val=0,
                max_val=1,
            ),
            SettingSpec(
                key_id=0x0405,
                key="shutter_sound.volume",
                c_name="shutter_sound_vol",
                value_type="u8",
                storage="card",
                default=1,
                min_val=0,
                max_val=2,
            ),
        )

    # Menu metadata constants (item ID 12183, English & Chinese labels)
    MENU_ITEM_ID = 12183
    MENU_LABEL_EN = "Shutter sound"
    MENU_LABEL_ZH = "自定义快门音"

    def menu_items(self) -> list[PageSpec]:
        return [
            PageSpec(
                id="shutter_sound",
                title=Text("自定义快门音", "Shutter sound"),
                widget=PanelWidget(
                    rows=(
                        PanelRowSpec(
                            id="current_sound",
                            label=Text("当前音效", "Current Sound"),
                            kind="subpage",
                            value_label_fn="z52_shutter_sound_panel_current_label",
                            sub_page="shutter_sound_select",
                        ),
                        PanelRowSpec(
                            id="volume",
                            label=Text("音量", "Volume"),
                            values=(
                                Text("低", "Low"),
                                Text("中", "Med"),
                                Text("高", "High"),
                            ),
                            get_fn="z52_shutter_sound_vol_get",
                            set_fn="z52_shutter_sound_vol_set",
                            kind="stepper",
                            setting_key="shutter_sound.volume",
                        ),
                        PanelRowSpec(
                            id="mech_sound",
                            label=Text("机械快门发声", "Mech Shutter Sound"),
                            values=(
                                Text("关闭", "OFF"),
                                Text("开启", "ON"),
                            ),
                            get_fn="z52_shutter_sound_mech_get",
                            set_fn="z52_shutter_sound_mech_set",
                            kind="toggle",
                            setting_key="shutter_sound.mech_sound",
                        ),
                        PanelRowSpec(
                            id="manage",
                            label=Text("管理音效", "Manage Sound"),
                            kind="subpage",
                            sub_page="shutter_sound_manage",
                        ),
                    ),
                    get_fn="z52_shutter_sound_menu_get",
                    get_short_label_fn="z52_shutter_sound_menu_short_label",
                ),
                subpages=(
                    SubPageSpec(
                        id="shutter_sound_select",
                        title=Text("选择快门音", "Select Shutter Sound"),
                        widget=ListWidget(
                            options=(
                                Text("关闭", "OFF"),
                                Text("Leica M", "Leica M"),
                                Text("Mech DSLR", "Mech DSLR"),
                                Text("Film Click", "Film Click"),
                                *(Text(f"S{i:02d}", f"S{i:02d}") for i in range(4, 17)),
                            ),
                            short_options=(
                                Text("关", "OFF"),
                                Text("Leica", "Leica"),
                                Text("DSLR", "DSLR"),
                                Text("Film", "Film"),
                                *(Text(f"S{i:02d}", f"S{i:02d}") for i in range(4, 17)),
                            ),
                            get_fn="z52_shutter_sound_menu_get",
                            pick_fn="z52_shutter_sound_select_slot",
                            on_open_fn="z52_shutter_sound_menu_open",
                            get_option_label_fn="z52_shutter_sound_menu_option_label",
                            get_short_label_fn="z52_shutter_sound_menu_short_label",
                            get_subtitle_fn="z52_shutter_sound_select_subtitle",
                        ),
                    ),
                    SubPageSpec(
                        id="shutter_sound_manage",
                        title=Text("管理快门音", "Manage Shutter Sound"),
                        widget=AssetManagerWidget(
                            desc_sym="z52_shutter_mgr_desc",
                        ),
                        uses_ui_pool=True,
                    ),
                ),
                after_stock_row=2,
                category="audio",
                target="camera_sounds",
                uses_ui_pool=True,
            ),
        ]
