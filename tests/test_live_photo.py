"""Host unit tests for Continuous Live Photo (Wave5 HEVC driver + Apple/Android dual mux)."""
from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from features.photo.live_photo.feature import LivePhotoFeature
from z52patch.image import ROOT
from z52patch.plan import plan_build
from z52patch.target import Z52_C120_PROFILE

from tests.helpers import (
    assert_aarch64_pure_ro,
    compile_and_run_host_c,
    prepare_target_gen_dir,
    write_mock_ram_slots,
)

MUX_C = ROOT / "runtime" / "codecs" / "z52_live_mux.c"
MUX_NIKON_C = ROOT / "runtime" / "codecs" / "z52_live_mux_nikon.c"
MUX_APPLE_C = ROOT / "runtime" / "codecs" / "z52_live_mux_apple.c"
MUX_ANDROID_C = ROOT / "runtime" / "codecs" / "z52_live_mux_android.c"
AAC_C = ROOT / "runtime" / "codecs" / "z52_aac_enc.c"
AUD_C = ROOT / "runtime" / "drivers" / "z52_audio_rec.c"
W5_C = ROOT / "runtime" / "drivers" / "z52_wave5.c"
BADGE_C = ROOT / "runtime" / "drivers" / "z52_osd_badge.c"
LP_DIR = ROOT / "features" / "photo" / "live_photo"
LP_SOURCES = (
    LP_DIR / "live_photo.c",
    LP_DIR / "live_photo_dcim.c",
    LP_DIR / "live_photo_hooks.c",
    LP_DIR / "live_photo_menu.c",
    LP_DIR / "live_photo_pb.c",
    LP_DIR / "live_photo_pb_sync.c",
)


class TestLivePhotoFeature(unittest.TestCase):
    def test_feature_plan_metadata_and_lv_arbitration(self) -> None:
        plan = plan_build(["gate", "photo_fx", "live_photo"], mode="dynamic", profile="release", target=Z52_C120_PROFILE)
        ram_slots = plan.ram_slots_dict
        self.assertIn("live_photo", ram_slots)
        self.assertEqual(ram_slots["live_photo"]["size"], LivePhotoFeature.ram_bytes)
        keys = {s.spec.key for s in plan.settings}
        self.assertIn("live_photo.mode", keys)
        self.assertIn("live_photo.audio_off", keys)
        self.assertNotIn("live_photo.shutter_mute_off", keys)
        lv_feats = {r.feature: (r.stage, r.access) for r in plan.lv_pipeline}
        self.assertEqual(lv_feats["live_photo"], ("read_only_analysis", "read_only"))
        hooks = LivePhotoFeature().hooks(Z52_C120_PROFILE)
        hook_sites = {(h.target_va, h.stage, h.fn) for h in hooks}
        self.assertIn((Z52_C120_PROFILE.fw_hooks["pb_info_record"][0], "after", "z52_live_photo_pb_info_record_after"), hook_sites)
        self.assertIn((Z52_C120_PROFILE.fw_hooks["pb_fs_open"][0], "before", "z52_live_photo_pb_fs_redirect_before"), hook_sites)
        self.assertIn((Z52_C120_PROFILE.fw_hooks["pb_fs_stat"][0], "before", "z52_live_photo_pb_fs_redirect_before"), hook_sites)
        pb_key_va = Z52_C120_PROFILE.fw_hooks["pb_key_decode"][0]
        self.assertFalse(any(h.target_va == pb_key_va for h in hooks))

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_live_photo_aarch64_pure_ro(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            gen_dir = prepare_target_gen_dir(Path(td))
            write_mock_ram_slots(
                gen_dir,
                {
                    "gate": (0x0A165F0100, 0x640),
                    "live_photo": (0x0A16CD1380, LivePhotoFeature.ram_bytes),
                    "osd_badge": (0x0A16C80000, 2560),
                },
            )
            (gen_dir / "z52_settings_gen.h").write_text(
                "#ifndef Z52_SETTINGS_GEN_H\n#define Z52_SETTINGS_GEN_H\n"
                "#include <stdint.h>\n"
                "static inline uint8_t z52_setting_get_live_photo_mode(void) { return 0; }\n"
                "static inline void z52_setting_set_live_photo_mode(uint8_t v) { (void)v; }\n"
                "static inline uint8_t z52_setting_get_live_photo_audio_off(void) { return 0; }\n"
                "static inline void z52_setting_set_live_photo_audio_off(uint8_t v) { (void)v; }\n"
                "#endif\n",
                encoding="utf-8",
            )
            obj_dir = gen_dir / "_objs"
            assert_aarch64_pure_ro(
                self,
                [MUX_C, MUX_NIKON_C, MUX_APPLE_C, MUX_ANDROID_C, AAC_C, AUD_C, W5_C, BADGE_C, *LP_SOURCES],
                include_dirs=[
                    gen_dir,
                    ROOT / "firmware" / "z52_c120",
                    ROOT / "runtime" / "core",
                    ROOT / "runtime" / "services",
                    ROOT / "runtime" / "drivers",
                    ROOT / "runtime" / "codecs",
                    ROOT / "runtime" / "ui",
                    ROOT / "features" / "photo" / "live_photo",
                ],
                out_dir=obj_dir,
            )
            if shutil.which("llvm-objdump-21"):
                hdis = subprocess.check_output(
                    ["llvm-objdump-21", "-d", str(obj_dir / "live_photo_hooks.o")], text=True
                )
                self.assertIn("dc\tivac", hdis)

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_hevc_apple_and_android_mux_roundtrip_and_failure_cleanup(self) -> None:
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "z52_live_mux.h"

#define MAX_FILES 8
#define MAX_FSIZE (384 * 1024)

typedef struct {
    char     name[64];
    uint8_t  data[MAX_FSIZE];
    uint32_t size;
    uint32_t pos;
    int      used;
    int      open;
} mem_file_t;

typedef struct {
    mem_file_t files[MAX_FILES];
    int fail_write_after;
    int writes_seen;
} mem_fs_t;

static mem_file_t *find_file(mem_fs_t *fs, const char *p) {
    for (int i = 0; i < MAX_FILES; i++) {
        if (fs->files[i].used && strcmp(fs->files[i].name, p) == 0) return &fs->files[i];
    }
    return NULL;
}

static int m_open_read(void *ctx, const char *p, int *out_fd) {
    mem_fs_t *fs = (mem_fs_t *)ctx;
    mem_file_t *f = find_file(fs, p);
    if (!f) return -1;
    f->pos = 0; f->open = 1;
    *out_fd = (int)(f - fs->files);
    return 0;
}

static int m_create_excl(void *ctx, const char *p, int *out_fd) {
    mem_fs_t *fs = (mem_fs_t *)ctx;
    if (find_file(fs, p)) return -1; /* atomic exclusive reject */
    for (int i = 0; i < MAX_FILES; i++) {
        if (!fs->files[i].used) {
            memset(&fs->files[i], 0, sizeof(fs->files[i]));
            strncpy(fs->files[i].name, p, sizeof(fs->files[i].name) - 1);
            fs->files[i].used = 1;
            fs->files[i].open = 1;
            *out_fd = i;
            return 0;
        }
    }
    return -2;
}

static int m_read(void *ctx, int fd, void *buf, uint32_t len, uint32_t *out_got) {
    mem_fs_t *fs = (mem_fs_t *)ctx;
    mem_file_t *f = &fs->files[fd];
    uint32_t avail = (f->pos < f->size) ? (f->size - f->pos) : 0;
    if (avail > len) avail = len;
    memcpy(buf, f->data + f->pos, avail);
    f->pos += avail;
    *out_got = avail;
    return 0;
}

static int m_write(void *ctx, int fd, const void *buf, uint32_t len, uint32_t *out_put) {
    mem_fs_t *fs = (mem_fs_t *)ctx;
    if (fs->fail_write_after > 0 && ++fs->writes_seen >= fs->fail_write_after) {
        *out_put = 0;
        return -1;
    }
    mem_file_t *f = &fs->files[fd];
    if (f->pos + len > MAX_FSIZE) return -1;
    memcpy(f->data + f->pos, buf, len);
    f->pos += len;
    if (f->pos > f->size) f->size = f->pos;
    *out_put = len;
    return 0;
}

static int m_seek(void *ctx, int fd, uint64_t off, uint64_t *out_pos) {
    mem_fs_t *fs = (mem_fs_t *)ctx;
    fs->files[fd].pos = (uint32_t)off;
    if (out_pos) *out_pos = off;
    return 0;
}

static int m_close(void *ctx, int fd) {
    mem_fs_t *fs = (mem_fs_t *)ctx;
    fs->files[fd].open = 0;
    return 0;
}

static int m_remove(void *ctx, const char *p) {
    mem_fs_t *fs = (mem_fs_t *)ctx;
    mem_file_t *f = find_file(fs, p);
    if (!f) return -1;
    f->used = 0;
    return 0;
}

static int contains_bytes(const uint8_t *hay, uint32_t hlen, const void *needle, uint32_t nlen) {
    if (nlen == 0 || nlen > hlen) return 0;
    for (uint32_t i = 0; i + nlen <= hlen; i++) {
        if (memcmp(hay + i, needle, nlen) == 0) return 1;
    }
    return 0;
}

/* Build a minimal stock-like JPEG with EXIF (Orientation + MakerNote 128B + blank UserComment 32B) + SOS + EOI + MPO tail */
static uint32_t make_stock_jpeg(uint8_t *buf) {
    uint32_t p = 0;
    buf[p++] = 0xFF; buf[p++] = 0xD8; /* SOI */
    uint32_t app1_pos = p;
    buf[p++] = 0xFF; buf[p++] = 0xE1;
    buf[p++] = 0; buf[p++] = 0; /* length patched later */
    memcpy(buf + p, "Exif\0\0", 6); p += 6;
    uint32_t tiff = p;
    /* Big-endian TIFF header */
    buf[p++] = 'M'; buf[p++] = 'M'; buf[p++] = 0; buf[p++] = 42;
    buf[p++] = 0; buf[p++] = 0; buf[p++] = 0; buf[p++] = 8;
    /* IFD0: 2 entries (0x0112 Orientation=6, 0x8769 ExifIFD) */
    buf[p++] = 0; buf[p++] = 2;
    uint8_t e_orient[12] = { 0x01,0x12, 0x00,0x03, 0,0,0,1, 0x00,0x06, 0,0 };
    memcpy(buf + p, e_orient, 12); p += 12;
    uint32_t exif_ifd_off = 8 + 2 + 24 + 4;
    uint8_t e_exif[12] = { 0x87,0x69, 0x00,0x04, 0,0,0,1, 0,0,0,(uint8_t)exif_ifd_off };
    memcpy(buf + p, e_exif, 12); p += 12;
    memset(buf + p, 0, 4); p += 4;
    /* ExifIFD: 2 entries (0x927C MakerNote 128B, 0x9286 UserComment 32B) */
    uint32_t mn_off = exif_ifd_off + 2 + 24 + 4;
    uint32_t uc_off = mn_off + 128;
    buf[p++] = 0; buf[p++] = 2;
    uint8_t e_mn[12] = { 0x92,0x7C, 0x00,0x07, 0,0,0,128, 0,0,0,(uint8_t)mn_off };
    memcpy(buf + p, e_mn, 12); p += 12;
    uint8_t e_uc[12] = { 0x92,0x86, 0x00,0x07, 0,0,0,32, 0,0,0,(uint8_t)uc_off };
    memcpy(buf + p, e_uc, 12); p += 12;
    memset(buf + p, 0, 4); p += 4;
    memcpy(buf + tiff + mn_off, "Nikon\0\2\0", 8);
    memset(buf + tiff + uc_off, ' ', 32);
    p = tiff + uc_off + 32;
    uint32_t seglen = p - (app1_pos + 2);
    buf[app1_pos + 2] = (uint8_t)(seglen >> 8);
    buf[app1_pos + 3] = (uint8_t)(seglen & 0xFF);
    /* SOS + dummy scan + EOI */
    buf[p++] = 0xFF; buf[p++] = 0xDA; buf[p++] = 0; buf[p++] = 6; buf[p++] = 1; buf[p++] = 2; buf[p++] = 3; buf[p++] = 4;
    buf[p++] = 0x11; buf[p++] = 0x22; buf[p++] = 0x33;
    buf[p++] = 0xFF; buf[p++] = 0xD9; /* EOI */
    /* Trailing MPO preview bytes */
    memcpy(buf + p, "MPOTAIL_KEEP_ME!", 16); p += 16;
    return p;
}

int main(void) {
    static mem_fs_t fs;
    static uint8_t work[512 * 1024];
    static uint8_t iobuf[128 * 1024];
    static uint8_t prev_i420[64 * 42 * 3 / 2];
    static int16_t pcm_samples[4096 * 2];
    memset(&fs, 0, sizeof(fs));
    memset(prev_i420, 128, sizeof(prev_i420));
    z52_live_preview_t preview = { prev_i420, 64u, 42u };

    /* Synthesize 4096 frames (~85 ms) of 48 kHz stereo tone */
    for (uint32_t i = 0; i < 4096u; i++) {
        int32_t l = (int32_t)((i * 37u) & 255u) * 80 - 10240;
        int32_t r = (int32_t)((i * 53u) & 255u) * 80 - 10240;
        pcm_samples[i * 2u] = (int16_t)l;
        pcm_samples[i * 2u + 1u] = (int16_t)r;
    }
    z52_live_pcm_t pcm = { pcm_samples, 4096u, 1000000ULL };

    /* Seed stock JPEG */
    strcpy(fs.files[0].name, "A:\\DCIM\\100NCZ52\\DSC_0042.JPG");
    fs.files[0].used = 1;
    fs.files[0].size = make_stock_jpeg(fs.files[0].data);

    /* Synthetic HEVC Annex-B AUs: AU0 has VPS(32)+SPS(33)+PPS(34)+IDR(19),
     * AU1..2 have TRAIL_R(1) P-slices (0xD0), au_i has TRAIL_R I-slice (0xD8). */
    static const uint8_t au0[] = {
        0,0,0,1, 0x40,0x01, 0x0C,0x01,0xFF,0xFF, /* VPS type 32 */
        0,0,0,1, 0x42,0x01, 0x01,0x01,0x60,0x00, /* SPS type 33 */
        0,0,0,1, 0x44,0x01, 0xC1,0x73,           /* PPS type 34 */
        0,0,0,1, 0x26,0x01, 0xAC,0xF8,0x68,0x93  /* IDR_W_RADL type 19 */
    };
    static const uint8_t au1[] = { 0,0,0,1, 0x02,0x01, 0xD0,0x0D,0x10 };
    static const uint8_t au2[] = { 0,0,0,1, 0x02,0x01, 0xD0,0x15,0x10 };
    static const uint8_t au_i[] = { 0,0,0,1, 0x02,0x01, 0xD8,0x65,0x09,0xE0 }; /* TRAIL_R slice_type=2 (I) */
    z52_live_au_t aus[3] = {
        { au0, sizeof(au0), 1000000ULL, 1u },
        { au1, sizeof(au1), 1033333ULL, 0u },
        { au2, sizeof(au2), 1066666ULL, 0u },
    };

    z52_live_io_ops_t io = {
        &fs, m_open_read, m_create_excl, m_read, m_write, m_seek, m_close, m_remove, NULL, NULL
    };

    char uuid[37];
    z52_live_format_uuid(uuid, 0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL);
    assert(strlen(uuid) == 36 && uuid[8] == '-' && uuid[13] == '-' && uuid[18] == '-' && uuid[23] == '-');

    /* 1. Apple Live Photo JPEG + MOV (with 48 kHz 24-bit LE lpcm track) */
    uint32_t orient = 0;
    assert(z52_live_mux_apple_jpeg_copy(&io, "A:\\DCIM\\100NCZ52\\DSC_0042.JPG",
                                        "A:\\DCIM\\100LIVE_\\LIVE0042.JPG", uuid,
                                        iobuf, sizeof(iobuf), &orient) == 0);
    assert(orient == 6u);
    mem_file_t *ajpg = find_file(&fs, "A:\\DCIM\\100LIVE_\\LIVE0042.JPG");
    assert(ajpg != NULL && ajpg->size == fs.files[0].size);
    assert(contains_bytes(ajpg->data, ajpg->size, "Apple iOS", 9));
    assert(contains_bytes(ajpg->data, ajpg->size, uuid, 36));
    assert(contains_bytes(ajpg->data, ajpg->size, "MPOTAIL_KEEP_ME!", 16));

    assert(z52_live_mux_apple_mov(&io, "A:\\DCIM\\100LIVE_\\LIVE0042.MOV",
                                  aus, 3, 1280, 852, orient, 1033333ULL, uuid, &pcm, &preview,
                                  work, sizeof(work), iobuf, sizeof(iobuf)) == 0);
    mem_file_t *amov = find_file(&fs, "A:\\DCIM\\100LIVE_\\LIVE0042.MOV");
    assert(amov != NULL && amov->size > 4096u * 6u);
    /* Verify 24B Nikon ftyp ('qt  ', 0, 'qt  ', 'niko') */
    assert(amov->data[3] == 24u && memcmp(amov->data + 4, "ftypqt  ", 8) == 0);
    assert(memcmp(amov->data + 20, "niko", 4) == 0);
    assert(contains_bytes(amov->data, amov->size, "hvc1", 4));
    assert(contains_bytes(amov->data, amov->size, "hvcC", 4));
    assert(contains_bytes(amov->data, amov->size, "NCDT", 4));
    assert(contains_bytes(amov->data, amov->size, "NCHD", 4));
    assert(contains_bytes(amov->data, amov->size, "NCTG", 4));
    assert(contains_bytes(amov->data, amov->size, "NCTH", 4));
    assert(contains_bytes(amov->data, amov->size, "NCVW", 4));
    assert(contains_bytes(amov->data, amov->size, "NCM1", 4));
    assert(contains_bytes(amov->data, amov->size, "NCM2", 4));
    assert(contains_bytes(amov->data, amov->size, "NCDB", 4));
    assert(contains_bytes(amov->data, amov->size, "mebx", 4));
    assert(contains_bytes(amov->data, amov->size, "soun", 4));
    assert(contains_bytes(amov->data, amov->size, "lpcm", 4));
    assert(contains_bytes(amov->data, amov->size, "com.apple.quicktime.content.identifier", 38));
    assert(contains_bytes(amov->data, amov->size, "com.apple.quicktime.still-image-time", 36));
    assert(contains_bytes(amov->data, amov->size, uuid, 36));
    /* Verify 3-byte HEVC AUD emitted at start of mdat (offset 32: 00 00 00 03 46 01 10) */
    static const uint8_t aud_idr[7] = { 0, 0, 0, 3, 0x46, 0x01, 0x10 };
    assert(memcmp(amov->data + 32, aud_idr, 7) == 0);
    /* Verify trak(mebx) is strictly the LAST child of moov so RAM trim works cleanly */
    uint32_t mdat_sz = ((uint32_t)amov->data[24] << 24) | ((uint32_t)amov->data[25] << 16) |
                       ((uint32_t)amov->data[26] << 8) | amov->data[27];
    uint32_t moov_off = 24u + mdat_sz;
    assert(moov_off + 8u <= amov->size && memcmp(amov->data + moov_off + 4, "moov", 4) == 0);
    uint32_t moov_sz = ((uint32_t)amov->data[moov_off] << 24) | ((uint32_t)amov->data[moov_off + 1] << 16) |
                       ((uint32_t)amov->data[moov_off + 2] << 8) | amov->data[moov_off + 3];
    uint32_t cpos = moov_off + 8u, cend = moov_off + moov_sz, last_child = 0u, last_len = 0u;
    while (cpos + 8u <= cend) {
        uint32_t csz = ((uint32_t)amov->data[cpos] << 24) | ((uint32_t)amov->data[cpos + 1] << 16) |
                       ((uint32_t)amov->data[cpos + 2] << 8) | amov->data[cpos + 3];
        assert(csz >= 8u && cpos + csz <= cend);
        last_child = cpos; last_len = csz;
        cpos += csz;
    }
    assert(cpos == cend && memcmp(amov->data + last_child + 4, "trak", 4) == 0);
    assert(contains_bytes(amov->data + last_child, last_len, "mebx", 4));

    /* Video-only fallback when pcm == NULL and preview == NULL */
    assert(z52_live_mux_apple_mov(&io, "A:\\DCIM\\100LIVE_\\LIVE0043.MOV",
                                  aus, 3, 1280, 852, orient, 1033333ULL, uuid, NULL, NULL,
                                  work, sizeof(work), iobuf, sizeof(iobuf)) == 0);
    mem_file_t *amov_vo = find_file(&fs, "A:\\DCIM\\100LIVE_\\LIVE0043.MOV");
    assert(amov_vo != NULL && !contains_bytes(amov_vo->data, amov_vo->size, "lpcm", 4));
    assert(contains_bytes(amov_vo->data, amov_vo->size, "NCDT", 4));

    /* Exclusive create refuses overwriting existing file */
    assert(z52_live_mux_apple_mov(&io, "A:\\DCIM\\100LIVE_\\LIVE0042.MOV",
                                  aus, 3, 1280, 852, orient, 1033333ULL, uuid, &pcm, &preview,
                                  work, sizeof(work), iobuf, sizeof(iobuf)) < 0);

    /* 2. Android Motion Photo single-file JPEG (Nikon 28B ftyp + mp4a AAC-LC + udta/NCDT + SEFT) */
    assert(z52_live_mux_android_jpeg(&io, "A:\\DCIM\\100NCZ52\\DSC_0042.JPG",
                                     "A:\\DCIM\\100LIVE_\\LVP_0042.JPG",
                                     aus, 3, 1280, 852, 1033333ULL, &pcm, &preview,
                                     work, sizeof(work), iobuf, sizeof(iobuf)) == 0);
    mem_file_t *andf = find_file(&fs, "A:\\DCIM\\100LIVE_\\LVP_0042.JPG");
    assert(andf != NULL && andf->size > fs.files[0].size);
    assert(contains_bytes(andf->data, andf->size, "GCamera:MotionPhoto=\"1\"", 23));
    assert(contains_bytes(andf->data, andf->size, "oplus_8388608", 13));
    assert(contains_bytes(andf->data, andf->size, "ftypmp42", 8));
    assert(contains_bytes(andf->data, andf->size, "iso2niko", 8));
    assert(contains_bytes(andf->data, andf->size, "hvc1", 4));
    assert(contains_bytes(andf->data, andf->size, "mp4a", 4));
    assert(contains_bytes(andf->data, andf->size, "esds", 4));
    assert(contains_bytes(andf->data, andf->size, "NCDT", 4));
    static const uint8_t asc_48k_stereo[2] = { 0x11, 0x90 };
    assert(contains_bytes(andf->data, andf->size, asc_48k_stereo, 2));
    assert(memcmp(andf->data + andf->size - 32u, "SEFH", 4) == 0);
    assert(memcmp(andf->data + andf->size - 4u,  "SEFT", 4) == 0);

    /* Android video-only fallback when pcm == NULL */
    assert(z52_live_mux_android_jpeg(&io, "A:\\DCIM\\100NCZ52\\DSC_0042.JPG",
                                     "A:\\DCIM\\100LIVE_\\LVP_0043.JPG",
                                     aus, 3, 1280, 852, 1033333ULL, NULL, NULL,
                                     work, sizeof(work), iobuf, sizeof(iobuf)) == 0);
    mem_file_t *andf_vo = find_file(&fs, "A:\\DCIM\\100LIVE_\\LVP_0043.JPG");
    assert(andf_vo != NULL && !contains_bytes(andf_vo->data, andf_vo->size, "mp4a", 4));
    assert(contains_bytes(andf_vo->data, andf_vo->size, "NCDT", 4));
    m_remove(&fs, "A:\\DCIM\\100LIVE_\\LVP_0043.JPG");

    /* 2b. Native Nikon mvhd/tkhd/mdhd exact timescale=30000, CFR count%3==1 -> -1 frame guard
     * (prevents EXPEED 7 MoviePlay EOF deadlock verified 22/22 on real Z5 II C1.20), and
     * audio duration <= floor(video duration) cap */
    static int16_t long_pcm_buf[16384 * 2];
    memset(long_pcm_buf, 0, sizeof(long_pcm_buf));
    z52_live_pcm_t long_pcm = { long_pcm_buf, 16384u, 1000000ULL }; /* 341 ms > 100.1 ms video */
    {
        /* 4 frames (4 % 3 == 1) -> trimmed by 1 frame to 3 frames (3 % 3 == 0):
         * mvhd has timescale=30000, duration=3003 (0x0BBB), stts=3, AAC capped to floor(100.1ms*48k/1024)=4. */
        z52_live_au_t aus_mod1[5] = {
            { au0,  sizeof(au0),  1000000ULL, 1u },
            { au1,  sizeof(au1),  1033367ULL, 0u },
            { au2,  sizeof(au2),  1066734ULL, 0u },
            { au_i, sizeof(au_i), 1100101ULL, 0u },
            { au1,  sizeof(au1),  1133468ULL, 0u },
        };
        assert(z52_live_mux_android_jpeg(&io, "A:\\DCIM\\100NCZ52\\DSC_0042.JPG",
                                         "A:\\DCIM\\100LIVE_\\LVP_0044.JPG",
                                         aus_mod1, 4, 1280, 852, 1033367ULL, &long_pcm, &preview,
                                         work, sizeof(work), iobuf, sizeof(iobuf)) == 0);
        mem_file_t *m4 = find_file(&fs, "A:\\DCIM\\100LIVE_\\LVP_0044.JPG");
        assert(m4 != NULL);
        static const uint8_t mvhd_30k_3f[24] = {
            'm','v','h','d', 0,0,0,0, 0,0,0,0, 0,0,0,0,
            0x00,0x00,0x75,0x30, 0x00,0x00,0x0B,0xBB
        };
        static const uint8_t stts_3f[16] = { 's','t','t','s', 0,0,0,0, 0,0,0,1, 0,0,0,3 };
        static const uint8_t aac_stts_4[16] = { 's','t','t','s', 0,0,0,0, 0,0,0,1, 0,0,0,4 };
        assert(contains_bytes(m4->data, m4->size, mvhd_30k_3f, 24));
        assert(contains_bytes(m4->data, m4->size, stts_3f, 16));
        assert(contains_bytes(m4->data, m4->size, aac_stts_4, 16));
        m_remove(&fs, "A:\\DCIM\\100LIVE_\\LVP_0044.JPG");

        /* 5 frames (5 % 3 == 2) -> preserved untouched as 5 frames (mvhd=30000/5005=0x138D) */
        assert(z52_live_mux_android_jpeg(&io, "A:\\DCIM\\100NCZ52\\DSC_0042.JPG",
                                         "A:\\DCIM\\100LIVE_\\LVP_0045.JPG",
                                         aus_mod1, 5, 1280, 852, 1033367ULL, NULL, NULL,
                                         work, sizeof(work), iobuf, sizeof(iobuf)) == 0);
        mem_file_t *m5 = find_file(&fs, "A:\\DCIM\\100LIVE_\\LVP_0045.JPG");
        assert(m5 != NULL);
        static const uint8_t mvhd_30k_5f[24] = {
            'm','v','h','d', 0,0,0,0, 0,0,0,0, 0,0,0,0,
            0x00,0x00,0x75,0x30, 0x00,0x00,0x13,0x8D
        };
        static const uint8_t stts_5f[16] = { 's','t','t','s', 0,0,0,0, 0,0,0,1, 0,0,0,5 };
        assert(contains_bytes(m5->data, m5->size, mvhd_30k_5f, 24));
        assert(contains_bytes(m5->data, m5->size, stts_5f, 16));
        m_remove(&fs, "A:\\DCIM\\100LIVE_\\LVP_0045.JPG");

        /* Apple MOV also trims 4 -> 3 frames with native Nikon mvhd=30000/3003 */
        assert(z52_live_mux_apple_mov(&io, "A:\\DCIM\\100LIVE_\\LIVE0044.MOV",
                                      aus_mod1, 4, 1280, 852, orient, 1033367ULL, uuid, &long_pcm, &preview,
                                      work, sizeof(work), iobuf, sizeof(iobuf)) == 0);
        mem_file_t *am4 = find_file(&fs, "A:\\DCIM\\100LIVE_\\LIVE0044.MOV");
        assert(am4 != NULL && contains_bytes(am4->data, am4->size, mvhd_30k_3f, 24));
        m_remove(&fs, "A:\\DCIM\\100LIVE_\\LIVE0044.MOV");
    }

    /* 3. Write failure cleans up incomplete file */
    fs.fail_write_after = 1;
    fs.writes_seen = 0;
    assert(z52_live_mux_apple_mov(&io, "A:\\DCIM\\100LIVE_\\LIVE0099.MOV",
                                  aus, 3, 1280, 852, 1, 1033333ULL, uuid, &pcm, NULL,
                                  work, sizeof(work), iobuf, sizeof(iobuf)) < 0);
    assert(find_file(&fs, "A:\\DCIM\\100LIVE_\\LIVE0099.MOV") == NULL);

    printf("LIVE_PHOTO_MUX_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            hpath = Path(td) / "harness.c"
            hpath.write_text(harness, encoding="utf-8")
            res = compile_and_run_host_c(
                self,
                [hpath, MUX_C, MUX_NIKON_C, MUX_APPLE_C, MUX_ANDROID_C, AAC_C],
                include_dirs=[ROOT / "runtime" / "codecs"],
            )
        self.assertIn("LIVE_PHOTO_MUX_OK", res.stdout)

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_aac_encoder_and_audio_ring_freeze(self) -> None:
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "z52_aac_enc.h"
#include "z52_audio_rec.h"

z52_audio_rec_t *z52_audio_rec_context(void) { return NULL; }

int main(void) {
    static z52_aac_enc_t enc;
    static int16_t pcm[1024 * 2];
    static uint8_t out1[Z52_AAC_MAX_FRAME_OUT];
    static uint8_t out2[Z52_AAC_MAX_FRAME_OUT];

    /* 1. Silence frame */
    z52_aac_enc_init(&enc);
    memset(pcm, 0, sizeof(pcm));
    int n1 = z52_aac_enc_frame(&enc, pcm, out1, sizeof(out1));
    assert(n1 > 4 && n1 <= (int)Z52_AAC_MAX_FRAME_OUT);
    assert((out1[0] >> 5) == 1u); /* ID_CPE = 0b001 */

    /* 2. Stereo tone frames (verify MDCT overlap-add energy & non-silence bitrate) */
    for (uint32_t i = 0; i < 1024u; i++) {
        pcm[i * 2u]     = (int16_t)(((i * 19u) & 255u) * 100 - 12800);
        pcm[i * 2u + 1u] = (int16_t)(((i * 41u) & 255u) * 100 - 12800);
    }
    int n2 = z52_aac_enc_frame(&enc, pcm, out2, sizeof(out2));
    assert(n2 > n1 && n2 >= 120 && n2 <= (int)Z52_AAC_MAX_FRAME_OUT);
    assert((out2[0] >> 5) == 1u);
    int n3 = z52_aac_enc_frame(&enc, pcm, out2, sizeof(out2));
    assert(n3 >= 120 && n3 <= (int)Z52_AAC_MAX_FRAME_OUT);

    /* 3. Audio preemption filter contract (allow own, 0x4203010F shutter/beep, >=0x42030110 ISR) */
    static z52_audio_rec_t rec;
    static uint8_t stage_dummy[16];
    static int16_t ring[Z52_AUD_RING_FRAMES * 2u];
    static int16_t frozen[4096u * 2u];
    z52_audio_rec_init(&rec, stage_dummy, 0x1C0u);
    z52_aud_msg_t foreign;
    memset(&foreign, 0, sizeof(foreign));
    foreign.id = 0x42030106u; /* GO */
    assert(z52_audio_rec_should_preempt(&rec, &foreign) == 0); /* IDLE never preempts */
    rec.phase = Z52_AUD_PHASE_RUNNING;
    assert(z52_audio_rec_should_preempt(&rec, &rec.msg[0]) == 0); /* own message allowed */
    assert(z52_audio_rec_should_preempt(&rec, &foreign) == 1);    /* competing session preempts */
    foreign.id = 0x42030101u;
    assert(z52_audio_rec_should_preempt(&rec, &foreign) == 1);
    foreign.id = 0x4203010Eu;
    assert(z52_audio_rec_should_preempt(&rec, &foreign) == 1);
    foreign.id = 0x4203010Fu; /* stock shutter/beep TX must NEVER preempt */
    assert(z52_audio_rec_should_preempt(&rec, &foreign) == 0);
    foreign.id = 0x42030116u; /* audio DMA ISR notification must NEVER preempt */
    assert(z52_audio_rec_should_preempt(&rec, &foreign) == 0);

    /* 4. Audio ring freeze across wraparound boundary */
    rec.pcm_ring = ring;
    /* Place 48000 valid frames wrapping across ring end: start at RING_FRAMES - 2000 */
    uint32_t wr = 46000u;
    rec.ring_wr_frame = wr;
    rec.ring_valid_frames = 48000u;
    rec.ring_total_pushed = 48000ULL;
    rec.ring_first_us = 1000000ULL; /* covers [1000000, 2000000) us */
    uint32_t base_idx = (wr + Z52_AUD_RING_FRAMES - rec.ring_valid_frames) % Z52_AUD_RING_FRAMES;
    for (uint32_t i = 0; i < 48000u; i++) {
        uint32_t idx = (base_idx + i) % Z52_AUD_RING_FRAMES;
        ring[idx * 2u] = (int16_t)(i & 0x7FFF);
        ring[idx * 2u + 1u] = (int16_t)(-(int32_t)(i & 0x7FFF));
    }
    /* Freeze 2000..4000 frames crossing the wraparound at frame 2000 */
    uint64_t t_start = 1000000ULL + (1500ULL * 1000000ULL) / 48000ULL;
    uint64_t t_end   = 1000000ULL + (3500ULL * 1000000ULL) / 48000ULL;
    uint32_t got = 0;
    uint64_t out_first = 0;
    assert(z52_audio_rec_freeze_window(&rec, t_start, t_end, frozen, 4096u, &got, &out_first) == 0);
    assert(got >= 1998u && got <= 2002u);
    assert(frozen[0] >= 1499 && frozen[0] <= 1501);
    assert(frozen[0] == -frozen[1]);
    /* Sample 600 into frozen is past the ring boundary (frame ~2100) */
    assert(frozen[600 * 2] == (int16_t)(frozen[0] + 600));

    printf("AAC_AND_AUDIO_RING_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            gen_dir = prepare_target_gen_dir(Path(td))
            hpath = Path(td) / "harness_aac.c"
            hpath.write_text(harness, encoding="utf-8")
            res = compile_and_run_host_c(
                self,
                [hpath, AAC_C, AUD_C],
                include_dirs=[
                    gen_dir,
                    ROOT / "firmware" / "z52_c120",
                    ROOT / "runtime" / "core",
                    ROOT / "runtime" / "drivers",
                    ROOT / "runtime" / "codecs",
                ],
            )
        self.assertIn("AAC_AND_AUDIO_RING_OK", res.stdout)

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_playback_bridge_helpers_and_cache(self) -> None:
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "live_photo.h"

/* Pure helpers from live_photo_pb.c (compiled with -DZ52_LP_PB_HOST_PURE_ONLY) */
uint32_t z52_lp_pb_make_media_fid(uint32_t orig_fid, uint8_t is_mp4);
int      z52_lp_pb_format_real_mov_path(char drive, uint32_t file_num, char out[Z52_LP_PB_REAL_PATH_CAP]);
int      z52_lp_pb_format_real_android_path(char drive, uint32_t file_num, char out[Z52_LP_PB_REAL_PATH_CAP]);
int      z52_lp_pb_make_virt_path(const char *orig_path, uint8_t is_mp4, char out[Z52_LP_PB_PATH_CAP]);
int      z52_lp_pb_path_eq_ci(const char *a, const char *b);
void     z52_lp_pb_patch_dcf_record(const uint8_t orig_rec[Z52_LP_PB_REC_BYTES],
                                    uint8_t fake_rec[Z52_LP_PB_REC_BYTES],
                                    uint16_t width, uint16_t height);
int      z52_lp_pb_cache_lookup(const z52_lp_pb_state_t *pb, uint32_t fid, uint32_t mgen,
                                z52_lp_pb_cache_entry_t *out_ent);
void     z52_lp_pb_cache_store(z52_lp_pb_state_t *pb, const z52_lp_pb_cache_entry_t *ent);
int      z52_lp_pb_is_single_page(uint16_t kind, uint16_t page_id);
int      z52_lp_pb_is_movieplay_page(uint16_t kind, uint16_t page_id);
int      z52_lp_pb_trim_moov_buf(uint8_t *b, uint32_t got, uint32_t moov_sz, uint16_t trim);
int      z52_lp_pb_parse_seft_tail(const uint8_t tail32[32], uint32_t file_size,
                                   uint32_t *out_mp_base, uint32_t *out_mp_len);
int      z52_lp_pb_tail_seek_calc(uint32_t cur_pos, uint32_t mp_len, int64_t off,
                                  uint32_t whence, uint32_t *out_new_pos);
int      z52_lp_pb_parse_live_filename(const char *name, uint32_t *out_file_num);

int main(void) {
    /* 1. media_fid construction sets ext_type=5 (MOV) or 7 (MP4) while preserving slot/dir/file */
    uint32_t jpg_fid = (0u << 29) | (100u << 19) | (42u << 5) | 0u;
    uint32_t nef_fid = (1u << 29) | (105u << 19) | (9999u << 5) | 2u;
    assert(z52_lp_pb_make_media_fid(jpg_fid, 0u) == ((0u << 29) | (100u << 19) | (42u << 5) | 5u));
    assert(z52_lp_pb_make_media_fid(nef_fid, 0u) == ((1u << 29) | (105u << 19) | (9999u << 5) | 5u));

    /* 2. Page classification (0x05B3..0x05C4 & 0x05C8..0x05CA & 0x05CC single PB; 0x05C5..0x05C7 grid/zoom excluded) */
    assert(z52_lp_pb_is_single_page(3u, 0x05B3u) == 1);
    assert(z52_lp_pb_is_single_page(3u, 0x05C4u) == 1);
    assert(z52_lp_pb_is_single_page(3u, 0x05C5u) == 0);
    assert(z52_lp_pb_is_single_page(3u, 0x05C7u) == 0);
    assert(z52_lp_pb_is_single_page(3u, 0x05C8u) == 1);
    assert(z52_lp_pb_is_single_page(3u, 0x05C9u) == 1);
    assert(z52_lp_pb_is_single_page(3u, 0x05CAu) == 1);
    assert(z52_lp_pb_is_single_page(3u, 0x05CCu) == 1);
    assert(z52_lp_pb_is_single_page(3u, 0x05CDu) == 0);
    assert(z52_lp_pb_is_single_page(2u, 0x05B3u) == 0);
    assert(z52_lp_pb_is_movieplay_page(3u, 0x05CDu) == 1);
    assert(z52_lp_pb_is_movieplay_page(3u, 0x05CEu) == 1);
    assert(z52_lp_pb_is_movieplay_page(3u, 0x05D4u) == 1);
    assert(z52_lp_pb_is_movieplay_page(3u, 0x05E2u) == 1);
    assert(z52_lp_pb_is_movieplay_page(3u, 0x06ECu) == 0);
    assert(z52_lp_pb_is_movieplay_page(3u, 0x05C8u) == 0);

    /* 3. Real & virtual path formatting + case-insensitive path matching */
    char real_p[Z52_LP_PB_REAL_PATH_CAP];
    assert(z52_lp_pb_format_real_mov_path('A', 42u, real_p) == 1);
    assert(strcmp(real_p, "A:\\DCIM\\100LIVE_\\LIVE0042.MOV") == 0);
    assert(z52_lp_pb_format_real_mov_path('B', 9999u, real_p) == 1);
    assert(strcmp(real_p, "B:\\DCIM\\100LIVE_\\LIVE9999.MOV") == 0);
    assert(z52_lp_pb_format_real_mov_path('C', 1u, real_p) == 0);
    assert(z52_lp_pb_format_real_mov_path('A', 0u, real_p) == 0);
    assert(z52_lp_pb_format_real_mov_path('A', 10000u, real_p) == 0);

    char virt_p[Z52_LP_PB_PATH_CAP];
    char bad_p[Z52_LP_PB_PATH_CAP];
    assert(z52_lp_pb_make_virt_path("A:\\DCIM\\100NCZ52\\DSC_0042.JPG", 0u, virt_p) == 1);
    assert(strcmp(virt_p, "A:\\DCIM\\100NCZ52\\DSC_0042.MOV") == 0);
    assert(z52_lp_pb_make_virt_path("bad", 0u, bad_p) == 0);
    assert(z52_lp_pb_make_virt_path("A:\\DCIM\\100NCZ52\\NOEXT", 0u, bad_p) == 0);

    assert(z52_lp_pb_path_eq_ci("a:\\dcim\\100ncz52\\dsc_0042.mov", virt_p) == 1);
    assert(z52_lp_pb_path_eq_ci("A:\\DCIM\\100NCZ52\\DSC_0042.JPG", virt_p) == 0);
    assert(z52_lp_pb_path_eq_ci("", virt_p) == 0);

    /* 4. 36-byte DCF record patch (non-destructive, 1280x852->1920x1080 FHD res_class=3, 29.97p, movie bit2=1, sound_class=1) */
    uint8_t orig_rec[Z52_LP_PB_REC_BYTES];
    uint8_t fake_rec[Z52_LP_PB_REC_BYTES];
    for (uint32_t i = 0; i < Z52_LP_PB_REC_BYTES; i++) orig_rec[i] = (uint8_t)(0xA0u + i);
    orig_rec[0x04] = 0xFFu;
    orig_rec[0x05] = 0xFBu; /* bit2=0, bit3=1 (chapter) */
    orig_rec[0x06] = 0xFFu; /* bit7=proxy */
    orig_rec[0x0B] = 0xFCu; /* sound_class=0 */
    z52_lp_pb_patch_dcf_record(orig_rec, fake_rec, 1280u, 852u);
    assert(orig_rec[0x04] == 0xFFu); /* source untouched */
    assert(fake_rec[0x04] == 3u);
    assert((fake_rec[0x05] & 0x0Cu) == 0x04u && (fake_rec[0x05] & 0xF3u) == 0xF3u);
    assert((fake_rec[0x06] & 0x80u) == 0u && (fake_rec[0x06] & 0x7Fu) == 0x7Fu);
    assert((fake_rec[0x0B] & 0x03u) == 0x01u && (fake_rec[0x0B] & 0xFCu) == 0xFCu);
    assert((uint16_t)(fake_rec[0x0C] | ((uint16_t)fake_rec[0x0D] << 8)) == 1920u);
    assert((uint16_t)(fake_rec[0x0E] | ((uint16_t)fake_rec[0x0F] << 8)) == 1080u);
    assert(fake_rec[0x00] == orig_rec[0x00] && fake_rec[35] == orig_rec[35]);
    /* Standard Wave5 decoder height (2160p) is preserved verbatim; 720p maps to FHD (res_class=3) */
    z52_lp_pb_patch_dcf_record(orig_rec, fake_rec, 3840u, 2160u);
    assert((uint16_t)(fake_rec[0x0C] | ((uint16_t)fake_rec[0x0D] << 8)) == 3840u);
    assert((uint16_t)(fake_rec[0x0E] | ((uint16_t)fake_rec[0x0F] << 8)) == 2160u);
    z52_lp_pb_patch_dcf_record(orig_rec, fake_rec, 1280u, 720u);
    assert((uint16_t)(fake_rec[0x0C] | ((uint16_t)fake_rec[0x0D] << 8)) == 1920u);
    assert((uint16_t)(fake_rec[0x0E] | ((uint16_t)fake_rec[0x0F] << 8)) == 1080u);

    /* 5. 16-entry (fid, mount_gen) LRU cache, full metadata atomicity & card-swap invalidation */
    z52_lp_pb_state_t pb;
    memset(&pb, 0, sizeof(pb));
    z52_lp_pb_cache_entry_t ent, got;
    assert(z52_lp_pb_cache_lookup(&pb, jpg_fid, 1u, &got) == 0);
    /* Even mount_gen (unmounted) is always rejected */
    memset(&ent, 0, sizeof(ent));
    ent.fid = jpg_fid; ent.mount_gen = 2u; ent.has_mov = 1u; ent.mov_w = 1280u; ent.mov_h = 852u;
    z52_lp_pb_cache_store(&pb, &ent);
    assert(z52_lp_pb_cache_lookup(&pb, jpg_fid, 2u, &got) == 0);
    /* Store & hit full Android metadata on mount_gen=3 */
    ent.mount_gen = 3u; ent.is_mp4 = 1u; ent.mp_base = 100024u; ent.mp_len = 50000u;
    z52_lp_pb_cache_store(&pb, &ent);
    assert(z52_lp_pb_cache_lookup(&pb, jpg_fid, 3u, &got) == 1 && got.has_mov == 1u &&
           got.mov_w == 1280u && got.mov_h == 852u && got.is_mp4 == 1u &&
           got.mp_base == 100024u && got.mp_len == 50000u);
    /* Card swap (mount_gen=5) misses old entry */
    assert(z52_lp_pb_cache_lookup(&pb, jpg_fid, 5u, &got) == 0);
    /* Fill 20 entries on mount_gen=5 -> oldest 4 evicted, latest 16 retained with zero stale fields */
    for (uint32_t i = 1u; i <= 20u; i++) {
        memset(&ent, 0, sizeof(ent));
        ent.fid = (100u << 19) | (i << 5);
        ent.mount_gen = 5u;
        ent.has_mov = (uint8_t)(i & 1u);
        ent.mov_w = 1280u; ent.mov_h = 852u;
        ent.moov_size = 90000u + i; ent.mebx_trim = 513u;
        z52_lp_pb_cache_store(&pb, &ent);
    }
    assert(z52_lp_pb_cache_lookup(&pb, (100u << 19) | (1u << 5), 5u, &got) == 0);
    assert(z52_lp_pb_cache_lookup(&pb, (100u << 19) | (20u << 5), 5u, &got) == 1 &&
           got.has_mov == 0u && got.mov_w == 0u && got.mp_base == 0u && got.is_mp4 == 0u);
    assert(z52_lp_pb_cache_lookup(&pb, (100u << 19) | (19u << 5), 5u, &got) == 1 &&
           got.has_mov == 1u && got.mov_w == 1280u && got.moov_size == 90019u &&
           got.mebx_trim == 513u && got.is_mp4 == 0u && got.mp_base == 0u);

    /* 6. MOVFS_P moov header trim (4B read + SWAR scan across all alignments) */
    uint8_t hdr4[4] = { 0x00u, 0x01u, 0x53u, 0x8Eu }; /* 86926 */
    assert(z52_lp_pb_trim_moov_buf(hdr4, 4u, 86926u, 513u) == 1);
    assert(hdr4[0] == 0x00u && hdr4[1] == 0x01u && hdr4[2] == 0x51u && hdr4[3] == 0x8Du); /* 86413 */
    uint8_t blk[80];
    for (uint32_t shift = 0u; shift < 8u; shift++) {
        for (uint32_t pos = 0u; pos <= 40u; pos++) {
            uint8_t *p = blk + shift;
            uint32_t len = pos + 8u;
            memset(p, 'm', len); /* worst-case dense 'm' bytes */
            p[pos] = 0x00u; p[pos + 1u] = 0x01u; p[pos + 2u] = 0x53u; p[pos + 3u] = 0x8Eu;
            p[pos + 4u] = 'm'; p[pos + 5u] = 'o'; p[pos + 6u] = 'o'; p[pos + 7u] = 'v';
            assert(z52_lp_pb_trim_moov_buf(p, len, 86926u, 513u) == 1);
            assert(p[pos] == 0x00u && p[pos + 1u] == 0x01u && p[pos + 2u] == 0x51u && p[pos + 3u] == 0x8Du);
            assert(z52_lp_pb_trim_moov_buf(p, len, 86926u, 513u) == 0); /* idempotent */
        }
    }

    /* 7. Pure-Android LVP_####.JPG helpers: MP4 fid, real/virt paths, SEFT parser, tail-view seek */
    assert(z52_lp_pb_make_media_fid(jpg_fid, 1u) == ((0u << 29) | (100u << 19) | (42u << 5) | 7u));
    assert(z52_lp_pb_format_real_android_path('A', 42u, real_p) == 1);
    assert(strcmp(real_p, "A:\\DCIM\\100LIVE_\\LVP_0042.JPG") == 0);
    assert(z52_lp_pb_make_virt_path("A:\\DCIM\\100NCZ52\\DSC_0042.JPG", 1u, virt_p) == 1);
    assert(strcmp(virt_p, "A:\\DCIM\\100NCZ52\\DSC_0042.MP4") == 0);

    uint8_t seft[32];
    memset(seft, 0, sizeof(seft));
    memcpy(seft + 0,  "SEFH", 4);
    seft[4] = 107u; seft[8] = 1u;
    seft[12] = 0x00u; seft[13] = 0x00u; seft[14] = 0x30u; seft[15] = 0x0Au;
    uint32_t blk_len = 24u + 50000u;
    seft[16] = (uint8_t)(blk_len); seft[17] = (uint8_t)(blk_len >> 8);
    seft[18] = (uint8_t)(blk_len >> 16); seft[19] = (uint8_t)(blk_len >> 24);
    memcpy(seft + 20, seft + 16, 4);
    seft[24] = 24u;
    memcpy(seft + 28, "SEFT", 4);
    uint32_t mp_base = 0u, mp_len = 0u;
    assert(z52_lp_pb_parse_seft_tail(seft, 100000u + blk_len + 32u, &mp_base, &mp_len) == 1);
    assert(mp_base == 100024u && mp_len == 50000u);
    assert(z52_lp_pb_parse_seft_tail(seft, blk_len + 31u, &mp_base, &mp_len) == 0); /* truncated */
    seft[31] = 'X';
    assert(z52_lp_pb_parse_seft_tail(seft, 100000u + blk_len + 32u, &mp_base, &mp_len) == 0);

    uint32_t npos = 0u;
    assert(z52_lp_pb_tail_seek_calc(0u, 50000u, 1024, 0u, &npos) == 1 && npos == 1024u);
    assert(z52_lp_pb_tail_seek_calc(1024u, 50000u, -24, 1u, &npos) == 1 && npos == 1000u);
    assert(z52_lp_pb_tail_seek_calc(1000u, 50000u, 0, 2u, &npos) == 1 && npos == 50000u);
    assert(z52_lp_pb_tail_seek_calc(1000u, 50000u, -32, 2u, &npos) == 1 && npos == 49968u);
    assert(z52_lp_pb_tail_seek_calc(0u, 50000u, -1, 0u, &npos) == 0);
    assert(z52_lp_pb_tail_seek_calc(0u, 50000u, 50001, 0u, &npos) == 0);
    assert(z52_lp_pb_tail_seek_calc(0u, 50000u, 0, 3u, &npos) == 0);

    /* 8. Strict managed DCIM/100LIVE_/ filename parser (for safe Playback delete sync) */
    uint32_t fnum = 0u;
    assert(z52_lp_pb_parse_live_filename("LIVE0001.JPG", &fnum) == 1 && fnum == 1u);
    assert(z52_lp_pb_parse_live_filename("live9999.mov", &fnum) == 1 && fnum == 9999u);
    assert(z52_lp_pb_parse_live_filename("LVP_6018.JPG", &fnum) == 1 && fnum == 6018u);
    assert(z52_lp_pb_parse_live_filename("lvp_0042.jpg", &fnum) == 1 && fnum == 42u);
    assert(z52_lp_pb_parse_live_filename("LIVE0000.MOV", &fnum) == 0);
    assert(z52_lp_pb_parse_live_filename("LVP_6018.MOV", &fnum) == 0);
    assert(z52_lp_pb_parse_live_filename("DSC_6018.JPG", &fnum) == 0);
    assert(z52_lp_pb_parse_live_filename("LIVE123.MOV", &fnum) == 0);
    assert(z52_lp_pb_parse_live_filename("README.TXT", &fnum) == 0);

    printf("LIVE_PHOTO_PB_HELPERS_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            gen_dir = prepare_target_gen_dir(Path(td))
            hpath = Path(td) / "harness_pb.c"
            hpath.write_text(harness, encoding="utf-8")
            res = compile_and_run_host_c(
                self,
                [hpath, LP_DIR / "live_photo_pb.c"],
                include_dirs=[
                    gen_dir,
                    ROOT / "firmware" / "z52_c120",
                    ROOT / "runtime" / "core",
                    ROOT / "runtime" / "drivers",
                    ROOT / "runtime" / "codecs",
                    LP_DIR,
                ],
                extra_flags=["-DZ52_LP_PB_HOST_PURE_ONLY=1"],
            )
        self.assertIn("LIVE_PHOTO_PB_HELPERS_OK", res.stdout)

    @unittest.skipUnless(shutil.which("clang"), "clang required")
    def test_slot53_retained_frame_tap_and_pingpong_safety(self) -> None:
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fw_api.h"

static uint32_t g_shoot_mode = 0u;
static uint32_t g_disp_state = 0u;
static uint32_t g_pb_active  = 0u;
static uint32_t g_imb_layout = 4u;
static uint64_t g_now_us     = 100000ULL;
static uint32_t g_drv_dim    = (240u << 16) | 320u;
static uint16_t g_drv_ystr   = 320u;
static uint16_t g_drv_uvstr  = 320u;
static uint16_t g_drv_cx0    = 0u;
static int16_t  g_drv_cy0    = 0;
static uint16_t g_drv_cx1    = 320u;
static uint16_t g_drv_cy1    = 240u;
static uint64_t g_queue[4 * FW_LV_QUEUE_STRIDE / 8];
static uint8_t  g_gate_ram[4096] __attribute__((aligned(64)));
static uint8_t  g_lp_ram[32768] __attribute__((aligned(64)));

#undef Z52_STATE_RAM_VA
#undef FW_SHOOT_MODE_VA
#undef FW_DISP_VA_STATE_VA
#undef FW_DISP_DRV_DIM_VA
#undef FW_DISP_DRV_Y_STRIDE_VA
#undef FW_DISP_DRV_UV_STRIDE_VA
#undef FW_DISP_DRV_CROP_X0_VA
#undef FW_DISP_DRV_CROP_Y0_VA
#undef FW_DISP_DRV_CROP_X1_VA
#undef FW_DISP_DRV_CROP_Y1_VA
#undef FW_LV_QUEUE_VA
#undef FW_STILL_IMB_LAYOUT_SEL_VA

#define Z52_STATE_RAM_VA           ((uint64_t)(uintptr_t)g_gate_ram)
#define Z52_RAM_GATE_VA            ((uint64_t)(uintptr_t)(g_gate_ram + 0x100))
#define Z52_RAM_GATE_SIZE          1600u
#define Z52_RAM_LIVE_PHOTO_VA      ((uint64_t)(uintptr_t)g_lp_ram)
#define Z52_RAM_LIVE_PHOTO_SIZE    sizeof(g_lp_ram)
#define FW_SHOOT_MODE_VA           ((uint64_t)(uintptr_t)&g_shoot_mode)
#define FW_DISP_VA_STATE_VA        ((uint64_t)(uintptr_t)&g_disp_state)
#define Z52_CAM_STATE_TEST_PB_VA   ((uint64_t)(uintptr_t)&g_pb_active)
#define FW_STILL_IMB_LAYOUT_SEL_VA ((uint64_t)(uintptr_t)&g_imb_layout)
#define FW_DISP_DRV_DIM_VA        ((uint64_t)(uintptr_t)&g_drv_dim)
#define FW_DISP_DRV_Y_STRIDE_VA   ((uint64_t)(uintptr_t)&g_drv_ystr)
#define FW_DISP_DRV_UV_STRIDE_VA  ((uint64_t)(uintptr_t)&g_drv_uvstr)
#define FW_DISP_DRV_CROP_X0_VA    ((uint64_t)(uintptr_t)&g_drv_cx0)
#define FW_DISP_DRV_CROP_Y0_VA    ((uint64_t)(uintptr_t)&g_drv_cy0)
#define FW_DISP_DRV_CROP_X1_VA    ((uint64_t)(uintptr_t)&g_drv_cx1)
#define FW_DISP_DRV_CROP_Y1_VA    ((uint64_t)(uintptr_t)&g_drv_cy1)
#define FW_LV_QUEUE_VA            ((uint64_t)(uintptr_t)g_queue)

static uint32_t g_inv_calls  = 0u;
#define Z52_MEM_H
static inline uint64_t z52_mem_to_pa(uintptr_t a, size_t l) { return (a && l) ? (uint64_t)a : 0ULL; }
static inline uintptr_t z52_mem_to_cacheable(uintptr_t a, size_t l) { return (a && l) ? a : 0u; }
static inline void z52_mem_dsb_sy(void) {}
static inline void z52_mem_dcache_inv_nodsb(const void *a, size_t l) { (void)a; (void)l; g_inv_calls++; }
static inline void z52_mem_wmb(void) { __atomic_thread_fence(__ATOMIC_RELEASE); }
static inline uint64_t z52_mem_now_us(void) { return g_now_us; }
static inline void z52_mem_copy64(void *dst, const void *src, size_t n) { memcpy(dst, src, n); }

#include "live_photo_hooks.c"

/* Stubs required by live_photo_hooks.c */
static uint8_t g_snap_slots[Z52_LIVE_SNAP_SLOTS][320 * 240 * 3 / 2];

z52_live_photo_state_t *z52_lp_init_if_needed(void) { return lp_state(); }
uint8_t *z52_lp_snap_slot_va(const z52_live_photo_state_t *st, uint32_t slot) {
    (void)st;
    return g_snap_slots[slot % Z52_LIVE_SNAP_SLOTS];
}
int z52_audio_rec_should_preempt(const z52_audio_rec_t *r, const void *m) { (void)r; (void)m; return 0; }
void z52_lp_preempt_all(z52_live_photo_state_t *st) { (void)st; }
void z52_lp_preempt_with_cooldown(z52_live_photo_state_t *st, uint64_t c) { (void)st; (void)c; }
int z52_lp_pb_is_in_playback_or_mp(void) { return 0; }
int z52_feature_enabled(uint32_t f) { (void)f; return 1; }
static uint32_t g_badge_sync_calls = 0u;
static uint8_t  g_badge_last_tag   = 0u;
static int      g_badge_keep_active = 0;
void z52_osd_badge_sync(volatile z52_osd_badge_state_t *st, const z52_osd_badge_spec_t *sp, const z52_osd_badge_draw_t *dr) {
    (void)st; (void)sp;
    g_badge_sync_calls++;
    if (dr) g_badge_last_tag = dr->tag_id;
}
void z52_osd_badge_keep(z52_osd_badge_slot_t slot, z52_osd_badge_refresh_fn_t fn, void *ctx, int active) {
    (void)slot; (void)fn; (void)ctx;
    g_badge_keep_active = active;
}

static void set_retained_node(uint64_t y, uint64_t uv, uint32_t fmt, int busy_a58) {
    memset(g_queue, 0, sizeof(g_queue));
    uint8_t *base = (uint8_t *)g_queue;
    uint8_t *node = base + FW_LV_QUEUE_FIRST;
    node[0] = 1u;
    *(uint64_t *)(node + 0x20) = y;
    *(uint64_t *)(node + 0x28) = uv;
    *(uint32_t *)(node + 0x30) = fmt;
    *(uint64_t *)(node + 0xB0) = FW_LV_RELEASE_FN;
    *(uint64_t *)(base + FW_LV_QUEUE_PREV - 8u) = busy_a58 ? (uint64_t)(uintptr_t)node : 0ULL;
    *(uint64_t *)(base + FW_LV_QUEUE_PREV)      = (uint64_t)(uintptr_t)node;
}

static void fill_req(uint8_t req[0x140], uint64_t y, uint64_t uv, uint32_t fmt) {
    memset(req, 0, 0x140);
    *(uint32_t *)(req + 0x00) = 0u; /* cmd_type = 0 */
    *(uint32_t *)(req + 0x0C) = 0u; /* disp_state = 0 */
    uint8_t *desc = req + 0x08;
    *(uint32_t *)(desc + FW_LV_DESC_FMT_OFF)   = fmt;
    *(uint64_t *)(desc + FW_LV_DESC_Y_VA_OFF)  = y;
    *(uint64_t *)(desc + FW_LV_DESC_UV_VA_OFF) = uv;
}

int main(void) {
    static uint8_t ybuf[4][320 * 240] __attribute__((aligned(64)));
    static uint8_t uvbuf[4][320 * 120] __attribute__((aligned(64)));
    static uint8_t req[0x140] __attribute__((aligned(64)));
    static uint8_t dummy_ring[64];

    for (int i = 0; i < 4; i++) {
        memset(ybuf[i], (uint8_t)(0x20 + i * 0x20), sizeof(ybuf[i])); /* 0x20, 0x40, 0x60, 0x80 */
        memset(uvbuf[i], (uint8_t)(0x80 + i), sizeof(uvbuf[i]));
    }

    z52_live_photo_state_t *st = lp_state();
    memset(st, 0, sizeof(*st));
    st->magic = Z52_LIVE_PHOTO_MAGIC;
    st->mode = Z52_LIVE_MODE_APPLE;
    st->active = 1u;
    st->ring_buf.va = dummy_ring;
    st->lv_warmup_skip = 0u;
    st->lv_mbox.worker_reading_slot = 0xFFFFFFFFu;
    st->lv_mbox.snap_slot = 0u;

    uint64_t regs[2] = { (uint64_t)(uintptr_t)req, 0ULL };

    /* 1. Frame 0: no previous frame yet -> must NOT tap incoming mid-DMA req[0] */
    memset(g_queue, 0, sizeof(g_queue));
    fill_req(req, (uint64_t)(uintptr_t)ybuf[0], (uint64_t)(uintptr_t)uvbuf[0], FW_LV_FMT_NV12_8BIT);
    z52_live_photo_lv_submit_before(regs);
    assert(st->lv_mbox.seq == 0u);
    assert(st->lv_unretained_skips == 1u);

    /* 2. Frame 1: photo_fx already graded retained B0 (+0xA60) to 0x77 while incoming req is B1 (0x40).
     *    live_photo must tap retained B0 (0x77), NOT incoming B1 (0x40), into slot 1 (alternating from 0). */
    g_now_us += 16667ULL;
    memset(ybuf[0], 0x77u, sizeof(ybuf[0]));
    set_retained_node((uint64_t)(uintptr_t)ybuf[0], (uint64_t)(uintptr_t)uvbuf[0], FW_LV_FMT_NV12_8BIT, 0);
    fill_req(req, (uint64_t)(uintptr_t)ybuf[1], (uint64_t)(uintptr_t)uvbuf[1], FW_LV_FMT_NV12_8BIT);
    z52_live_photo_lv_submit_before(regs);
    assert(st->lv_mbox.seq == 1u);
    assert(st->lv_mbox.snap_slot == 1u);
    assert(g_inv_calls >= 2u);
    assert(((const uint8_t *)(uintptr_t)st->lv_mbox.y_va)[0] == 0x77u);
    assert(((const uint8_t *)(uintptr_t)st->lv_mbox.uv_va)[0] == 0x80u);

    /* 3. Frame 2 (+16.7ms < 31ms throttle): throttled, but MUST still advance lv_prev to B2! */
    g_now_us += 16667ULL;
    set_retained_node((uint64_t)(uintptr_t)ybuf[1], (uint64_t)(uintptr_t)uvbuf[1], FW_LV_FMT_NV12_8BIT, 0);
    fill_req(req, (uint64_t)(uintptr_t)ybuf[2], (uint64_t)(uintptr_t)uvbuf[2], FW_LV_FMT_NV12_8BIT);
    z52_live_photo_lv_submit_before(regs);
    assert(st->lv_mbox.seq == 1u);

    /* 4. Frame 3 (+33.3ms >= 31ms): +0xA60 holds B2 (0x60), incoming is B3 (0x80).
     *    Even with worker_reading_slot==0xFFFFFFFF, must alternate to slot 0 (never overwrite slot 1!). */
    g_now_us += 16667ULL;
    set_retained_node((uint64_t)(uintptr_t)ybuf[2], (uint64_t)(uintptr_t)uvbuf[2], FW_LV_FMT_NV12_8BIT, 0);
    fill_req(req, (uint64_t)(uintptr_t)ybuf[3], (uint64_t)(uintptr_t)uvbuf[3], FW_LV_FMT_NV12_8BIT);
    z52_live_photo_lv_submit_before(regs);
    assert(st->lv_mbox.seq == 2u);
    assert(st->lv_mbox.snap_slot == 0u);
    assert(((const uint8_t *)(uintptr_t)st->lv_mbox.y_va)[0] == 0x60u);
    assert(g_snap_slots[1][0] == 0x77u); /* Previous published slot 1 untouched! */

    /* 5. Frame 4: if cap_task is still reading target slot 1 (worker_reading_slot == 1), skip tap safely! */
    g_now_us += 35000ULL;
    st->lv_mbox.worker_reading_slot = 1u;
    set_retained_node((uint64_t)(uintptr_t)ybuf[3], (uint64_t)(uintptr_t)uvbuf[3], FW_LV_FMT_NV12_8BIT, 0);
    fill_req(req, (uint64_t)(uintptr_t)ybuf[0], (uint64_t)(uintptr_t)uvbuf[0], FW_LV_FMT_NV12_8BIT);
    z52_live_photo_lv_submit_before(regs);
    assert(st->lv_mbox.seq == 2u);
    assert(g_snap_slots[1][0] == 0x77u);
    assert(g_snap_slots[0][0] == 0x60u);

    /* 6. Once worker finishes reading slot 1, next frame writes cleanly into slot 1 */
    st->lv_mbox.worker_reading_slot = 0xFFFFFFFFu;
    g_now_us += 35000ULL;
    set_retained_node((uint64_t)(uintptr_t)ybuf[0], (uint64_t)(uintptr_t)uvbuf[0], FW_LV_FMT_NV12_8BIT, 0);
    fill_req(req, (uint64_t)(uintptr_t)ybuf[1], (uint64_t)(uintptr_t)uvbuf[1], FW_LV_FMT_NV12_8BIT);
    z52_live_photo_lv_submit_before(regs);
    assert(st->lv_mbox.seq == 3u);
    assert(st->lv_mbox.snap_slot == 1u);
    assert(((const uint8_t *)(uintptr_t)st->lv_mbox.y_va)[0] == 0x77u);

    /* 7. If +0xA58 is still non-zero (producer not in submission state), reject retained match */
    g_now_us += 35000ULL;
    uint32_t skips_before = st->lv_unretained_skips;
    set_retained_node((uint64_t)(uintptr_t)ybuf[1], (uint64_t)(uintptr_t)uvbuf[1], FW_LV_FMT_NV12_8BIT, 1);
    fill_req(req, (uint64_t)(uintptr_t)ybuf[2], (uint64_t)(uintptr_t)uvbuf[2], FW_LV_FMT_NV12_8BIT);
    z52_live_photo_lv_submit_before(regs);
    assert(st->lv_mbox.seq == 3u);
    assert(st->lv_unretained_skips == skips_before + 1u);

    /* 8. Playback active resets lv_prev_y and re-arms warmup skip */
    g_pb_active = 1u;
    z52_live_photo_lv_submit_before(regs);
    assert(st->lv_prev_y == 0ULL);
    assert(st->lv_warmup_skip == 2u);
    g_pb_active = 0u;

    /* 9. Leaving LiveView resets lv_prev_y and re-arms warmup skip */
    st->lv_prev_y = (uint64_t)(uintptr_t)ybuf[0];
    st->lv_warmup_skip = 0u;
    g_disp_state = 2u;
    z52_live_photo_lv_submit_before(regs);
    assert(st->lv_prev_y == 0ULL);
    assert(st->lv_warmup_skip == 2u);
    assert(g_badge_last_tag == 0u);

    /* 10. LIVE badge syncs on EVERY Slot 53 cmd_type==0 frame (even when 30fps-throttled)
     *     and tracks white (tag=1), yellow capture/mux (tag=2), and HSFC+/OFF hide (tag=0). */
    assert(g_badge_sync_calls >= 8u);
    g_disp_state = 1u;
    g_pb_active  = 0u;
    g_imb_layout = 4u;
    st->capture_state = Z52_LIVE_CAP_IDLE;
    st->mux_state     = Z52_LIVE_MUX_IDLE;
    uint32_t bc0 = g_badge_sync_calls;
    z52_live_photo_lv_submit_before(regs);
    assert(g_badge_sync_calls == bc0 + 1u && g_badge_last_tag == 1u);

    st->capture_state = Z52_LIVE_CAP_POST;
    z52_live_photo_lv_submit_before(regs);
    assert(g_badge_sync_calls == bc0 + 2u && g_badge_last_tag == 2u);

    g_imb_layout = 1u; /* HSFC+ hides LIVE badge immediately */
    z52_live_photo_lv_submit_before(regs);
    assert(g_badge_sync_calls == bc0 + 3u && g_badge_last_tag == 0u);
    assert(g_badge_keep_active == 1);

    st->mode = Z52_LIVE_MODE_OFF;
    z52_live_photo_lv_submit_before(regs);
    assert(g_badge_keep_active == 0);

    printf("LIVE_PHOTO_RETAINED_TAP_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            gen_dir = prepare_target_gen_dir(Path(td))
            hpath = Path(td) / "harness_tap.c"
            hpath.write_text(harness, encoding="utf-8")
            res = compile_and_run_host_c(
                self,
                [hpath],
                include_dirs=[
                    gen_dir,
                    ROOT / "firmware" / "z52_c120",
                    ROOT / "runtime" / "core",
                    ROOT / "runtime" / "services",
                    ROOT / "runtime" / "drivers",
                    ROOT / "runtime" / "codecs",
                    LP_DIR,
                ],
                ram_slots="#ifndef Z52_RAM_SLOTS_H\n#define Z52_RAM_SLOTS_H\n#endif\n",
            )
        self.assertIn("LIVE_PHOTO_RETAINED_TAP_OK", res.stdout)


if __name__ == "__main__":
    unittest.main()
