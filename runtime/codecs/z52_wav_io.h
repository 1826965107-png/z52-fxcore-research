#ifndef Z52_WAV_IO_H
#define Z52_WAV_IO_H

#include <stdint.h>
#include "z52_asset_svc.h"

/*
 * Pure-RO In-Camera WAV -> .ZSM Shutter Sound Importer & Library Reader.
 *
 * Stream-converts any standard PCM RIFF/WAVE file (8/16/24-bit, mono/stereo,
 * 8000..192000 Hz) from SD:/IMPORT/SOUND/ into a managed .ZSM binary
 * (64 B header + up to 192,000 B = 1.0 s 48 kHz 16-bit stereo PCM, with
 * box-averaged anti-aliased downsampling, ~250 Hz fixed-point HPF + DC removal,
 * Peak (-6 dBFS) + RMS (-16 dBFS) dual-limit loudness control, soft-knee limiter,
 * trailing silence trim, and 32/128-frame fade-in/out) saved to
 * SD:/Z52/LIB/SOUND/Sxx.ZSM.
 *
 * Zero heap, zero writable .data/.bss, zero libc/libm.
 */

#define Z52_ZSM_MAGIC           0x314D535Au  /* "ZSM1" LE */
#define Z52_ZSM_VERSION         1u
#define Z52_ZSM_FLAG_DSP_V2     (1u << 0)    /* Processed by anti-clipping DSP v2 (HPF + Peak/RMS) */
#define Z52_ZSM_HDR_SIZE        64u
#define Z52_ZSM_PCM_BYTES       7712u        /* 1,928 stereo 48 kHz 16-bit frames (~40.17 ms min) */
#define Z52_ZSM_PCM_FRAMES      1928u
#define Z52_ZSM_PCM_FRAMES_MAX  48000u       /* 1,000 ms (1.0 s) @ 48 kHz stereo */
#define Z52_ZSM_PCM_BYTES_MAX   (Z52_ZSM_PCM_FRAMES_MAX * 4u) /* 192,000 B */
#define Z52_ZSM_FILE_SIZE       (Z52_ZSM_HDR_SIZE + Z52_ZSM_PCM_BYTES)
#define Z52_ZSM_FILE_SIZE_MAX   (Z52_ZSM_HDR_SIZE + Z52_ZSM_PCM_BYTES_MAX) /* 192,064 B */
#define Z52_WAV_STREAM_BUF_BYTES 16384u                                    /* 16 KiB streaming WAV input window */
#define Z52_WAV_WORK_BYTES_MIN   (Z52_ZSM_FILE_SIZE_MAX + Z52_WAV_STREAM_BUF_BYTES) /* 208,448 B */
#define Z52_ZSM_NAME_MAX        24u
#define Z52_ZSM_SHORT_MAX       8u

#define Z52_WAV_OK              0
#define Z52_WAV_ERR_ARG        (-1)
#define Z52_WAV_ERR_OPEN       (-2)
#define Z52_WAV_ERR_FORMAT     (-3)
#define Z52_WAV_ERR_WRITE      (-4)
#define Z52_WAV_ERR_CRC        (-5)

typedef struct z52_zsm_header {
    uint32_t magic;                      /* +0x00: Z52_ZSM_MAGIC */
    uint16_t version;                    /* +0x04: 1 */
    uint16_t flags;                      /* +0x06: Z52_ZSM_FLAG_* (0=legacy 98%FS, bit0=DSP v2) */
    uint32_t pcm_bytes;                  /* +0x08: 4..192000 (multiple of 4) */
    uint32_t pcm_crc32;                  /* +0x0C: IEEE CRC32 of PCM payload */
    char     name[Z52_ZSM_NAME_MAX];     /* +0x10..+0x27: sanitized <=23 char display name */
    char     short_name[Z52_ZSM_SHORT_MAX]; /* +0x28..+0x2F: <=6 char parent short badge */
    uint32_t src_rate;                   /* +0x30: original WAV sample rate */
    uint16_t src_channels;               /* +0x34: 1 or 2 */
    uint16_t src_bits;                   /* +0x36: 8, 16, or 24 */
    uint32_t reserved[2];                /* +0x38..+0x3F: 0 */
} z52_zsm_header_t;

_Static_assert(sizeof(z52_zsm_header_t) == Z52_ZSM_HDR_SIZE, "z52_zsm_header_t must be 64 B");

/* Format managed library path "Z52\\LIB\\SOUND\\Sxx.ZSM" for slot 4..16. */
void z52_zsm_slot_path(uint32_t slot, char *out, uint32_t cap);

/*
 * Pure candidate builder: stream-parses a locked FileRef .wav via z52_asset_svc,
 * resamples up to 1.0 s (192,000 B) 48 kHz 16-bit stereo through the fixed-point
 * anti-clipping DSP chain (HPF + Peak/RMS dual-limit + soft-knee limiter +
 * trailing-silence trim + 32/128-frame fade-in/out) into caller-provided isolated
 * buffer `zsm_out` (>= Z52_WAV_WORK_BYTES_MIN B: [0..Z52_ZSM_FILE_SIZE_MAX) receives
 * the output .ZSM candidate, trailing 16 KiB serves as the WAV streaming input window).
 * NEVER writes SD or touches playback PCM!
 */
int32_t z52_wav_build_candidate(
    const z52_file_ref_t *ref,
    const z52_asset_io_t *io,
    uint8_t              *zsm_out,
    uint32_t              zsm_cap,
    uint32_t             *out_len,
    z52_zsm_header_t     *out_hdr);

/* Pure .ZSM header validator (fast metadata check; zero SD I/O). */
int32_t z52_zsm_validate_header(
    const uint8_t    *raw,
    uint32_t          raw_len,
    z52_zsm_header_t *out_hdr);

/* Pure .ZSM full-file validator & decoder (checks header + exact size + PCM CRC32). */
int32_t z52_zsm_validate_and_decode(
    const uint8_t    *raw,
    uint32_t          raw_len,
    z52_zsm_header_t *out_hdr,
    uint32_t         *out_pcm_bytes);

#endif /* Z52_WAV_IO_H */
