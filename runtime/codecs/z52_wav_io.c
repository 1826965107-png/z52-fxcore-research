#include "z52_wav_io.h"
#include "z52_crc32.h"
#include "z52_str.h"
#include "z52_lut_io.h"

static uint16_t rd_u16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8u);
}

static uint32_t rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

static void wr_i16_le(uint8_t *p, int16_t v) {
    uint16_t u = (uint16_t)v;
    p[0] = (uint8_t)(u & 0xFFu);
    p[1] = (uint8_t)((u >> 8u) & 0xFFu);
}

static int16_t rd_i16_le(const uint8_t *p) {
    return (int16_t)rd_u16_le(p);
}

void z52_zsm_slot_path(uint32_t slot, char *out, uint32_t cap) {
    char num[8];
    z52_strlcpy(out, "Z52\\LIB\\SOUND\\S", cap);
    z52_fmt_u32(num, sizeof(num), slot, 2u);
    z52_strlcat(out, num, cap);
    z52_strlcat(out, ".ZSM", cap);
}

static int16_t decode_sample(const uint8_t *p, uint16_t bits) {
    if (bits == 8u) {
        return (int16_t)(((int32_t)p[0] - 128) << 8);
    }
    if (bits == 16u) {
        return (int16_t)rd_u16_le(p);
    }
    /* 24-bit signed LE: take top 16 bits */
    return (int16_t)((uint16_t)p[1] | ((uint16_t)p[2] << 8u));
}

static int32_t wav_stream_read_chunk(z52_asset_stream_t *st, uint8_t *buf, uint32_t want, uint32_t *out_got) {
    if (out_got) *out_got = 0u;
    if (want == 0u) return Z52_ASSET_OK;
    return z52_asset_stream_read(st, buf, want, out_got);
}

static int zsm_header_valid(const z52_zsm_header_t *h) {
    return h &&
           h->magic == Z52_ZSM_MAGIC &&
           h->version == Z52_ZSM_VERSION &&
           h->pcm_bytes >= 4u &&
           h->pcm_bytes <= Z52_ZSM_PCM_BYTES_MAX &&
           (h->pcm_bytes & 3u) == 0u;
}

int32_t z52_wav_build_candidate(
    const z52_file_ref_t *ref,
    const z52_asset_io_t *io,
    uint8_t              *zsm_out,
    uint32_t              zsm_cap,
    uint32_t             *out_len,
    z52_zsm_header_t     *out_hdr) {
    if (!ref || !zsm_out || zsm_cap < Z52_ZSM_FILE_SIZE_MAX) return Z52_ASSET_ERR_ARG;

    if (!z52_lut_scratch_try_lock()) {
        return Z52_ASSET_ERR_BUSY;
    }

    /* Full 16 KiB shared scratch used as streaming input window; caller's isolated
     * zsm_out (Z52_RAM_SHUTTER_WORK_VA, 96 KiB) receives 64 B header + PCM. */
    uint8_t *wav_buf = (uint8_t *)(uintptr_t)Z52_LUT_SCRATCH_VA;
    const uint32_t wav_cap = 16380u;

    z52_asset_stream_t st;
    int32_t orc = z52_asset_stream_open_ref(ref, io, &st);
    if (orc != Z52_ASSET_OK) {
        z52_lut_scratch_unlock();
        return orc;
    }

    uint32_t rd_len = 0u;
    int32_t rrc = wav_stream_read_chunk(&st, wav_buf, wav_cap, &rd_len);
    if (rrc != Z52_ASSET_OK || rd_len < 44u) {
        z52_asset_stream_close(&st);
        z52_lut_scratch_unlock();
        return (rrc != Z52_ASSET_OK) ? rrc : Z52_ASSET_ERR_FORMAT;
    }

    if (rd_u32_le(wav_buf + 0u) != 0x46464952u || /* "RIFF" */
        rd_u32_le(wav_buf + 8u) != 0x45564157u) { /* "WAVE" */
        z52_asset_stream_close(&st);
        z52_lut_scratch_unlock();
        return Z52_ASSET_ERR_FORMAT;
    }

    uint16_t audio_fmt = 0u, channels = 0u, bits = 0u;
    uint32_t sample_rate = 0u;
    uint32_t data_off = 0u, data_bytes = 0u;
    uint32_t pos = 12u;
    while (pos + 8u <= rd_len) {
        uint32_t cid = rd_u32_le(wav_buf + pos);
        uint32_t csz = rd_u32_le(wav_buf + pos + 4u);
        uint32_t cbody = pos + 8u;
        if (cid == 0x20746D66u && csz >= 16u && cbody + 16u <= rd_len) { /* "fmt " */
            audio_fmt   = rd_u16_le(wav_buf + cbody + 0u);
            channels    = rd_u16_le(wav_buf + cbody + 2u);
            sample_rate = rd_u32_le(wav_buf + cbody + 4u);
            bits        = rd_u16_le(wav_buf + cbody + 14u);
        } else if (cid == 0x61746164u) { /* "data" */
            data_off = cbody;
            data_bytes = csz;
            break;
        }
        uint32_t step = 8u + csz + (csz & 1u);
        if (step < 8u || pos + step <= pos) break;
        pos += step;
    }

    if (audio_fmt != 1u || (channels != 1u && channels != 2u) ||
        (bits != 8u && bits != 16u && bits != 24u) ||
        sample_rate < 8000u || sample_rate > 192000u ||
        data_off == 0u || data_off >= rd_len) {
        z52_asset_stream_close(&st);
        z52_lut_scratch_unlock();
        return Z52_ASSET_ERR_FORMAT;
    }

    uint32_t bps = (uint32_t)(bits / 8u);
    uint32_t frame_bytes = bps * (uint32_t)channels;
    uint32_t total_src_frames = data_bytes / frame_bytes;
    if (total_src_frames == 0u) {
        z52_asset_stream_close(&st);
        z52_lut_scratch_unlock();
        return Z52_ASSET_ERR_FORMAT;
    }

    /* Shift initial PCM payload to offset 0 of wav_buf for clean streaming refills */
    uint32_t buf_bytes = rd_len - data_off;
    if (buf_bytes > data_bytes) buf_bytes = data_bytes;
    for (uint32_t k = 0u; k < buf_bytes; k++) {
        wav_buf[k] = wav_buf[data_off + k];
    }
    uint32_t data_read_total = buf_bytes;
    uint32_t win_start_frame = 0u;
    uint32_t win_frames = buf_bytes / frame_bytes;
    uint32_t leftover = buf_bytes - win_frames * frame_bytes;
    int eof = (data_read_total >= data_bytes) ? 1 : 0;

    /* Compute output frame count (clamped to [Z52_ZSM_PCM_FRAMES, Z52_ZSM_PCM_FRAMES_MAX]) */
    uint64_t step_q16 = (((uint64_t)sample_rate) << 16u) / 48000ULL;
    if (step_q16 == 0ULL) step_q16 = 1ULL;
    uint64_t est_out = (((uint64_t)total_src_frames) * 48000ULL) / (uint64_t)sample_rate;
    uint32_t out_frames = (est_out > (uint64_t)Z52_ZSM_PCM_FRAMES_MAX)
        ? Z52_ZSM_PCM_FRAMES_MAX
        : (uint32_t)est_out;
    if (out_frames < Z52_ZSM_PCM_FRAMES) {
        out_frames = Z52_ZSM_PCM_FRAMES;
    }

    uint8_t *dst_pcm = zsm_out + Z52_ZSM_HDR_SIZE;
    int32_t peak = 0;
    int32_t stream_err = Z52_ASSET_OK;

    for (uint32_t i = 0u; i < out_frames; i++) {
        uint64_t pos_q16 = (uint64_t)i * step_q16;
        uint32_t idx = (uint32_t)(pos_q16 >> 16u);
        uint32_t frac = (uint32_t)(pos_q16 & 0xFFFFu);

        /* Refill sliding window when needed */
        while (!eof && idx + 1u >= win_start_frame + win_frames) {
            uint32_t keep_from = (idx > win_start_frame) ? (idx - win_start_frame) : 0u;
            if (keep_from > win_frames) keep_from = win_frames;
            uint32_t keep_bytes = (win_frames - keep_from) * frame_bytes + leftover;
            uint32_t src_off = keep_from * frame_bytes;
            for (uint32_t k = 0u; k < keep_bytes; k++) {
                wav_buf[k] = wav_buf[src_off + k];
            }
            win_start_frame += keep_from;
            uint32_t rem_data = data_bytes - data_read_total;
            uint32_t want = wav_cap - keep_bytes;
            if (want > rem_data) want = rem_data;
            uint32_t got = 0u;
            int32_t frc = wav_stream_read_chunk(&st, wav_buf + keep_bytes, want, &got);
            if (frc != Z52_ASSET_OK) {
                stream_err = frc;
                eof = 1;
                break;
            }
            if (got == 0u) {
                eof = 1;
                buf_bytes = keep_bytes;
                win_frames = buf_bytes / frame_bytes;
                leftover = buf_bytes - win_frames * frame_bytes;
                break;
            }
            data_read_total += got;
            if (data_read_total >= data_bytes) eof = 1;
            buf_bytes = keep_bytes + got;
            win_frames = buf_bytes / frame_bytes;
            leftover = buf_bytes - win_frames * frame_bytes;
        }
        if (stream_err != Z52_ASSET_OK) break;

        int32_t l = 0, r = 0;
        if (idx >= win_start_frame && idx < win_start_frame + win_frames) {
            uint32_t rel_idx = idx - win_start_frame;
            const uint8_t *f0 = wav_buf + rel_idx * frame_bytes;
            int32_t l0 = decode_sample(f0, bits);
            int32_t r0 = (channels == 2u) ? decode_sample(f0 + bps, bits) : l0;
            if (rel_idx + 1u < win_frames) {
                const uint8_t *f1 = f0 + frame_bytes;
                int32_t l1 = decode_sample(f1, bits);
                int32_t r1 = (channels == 2u) ? decode_sample(f1 + bps, bits) : l1;
                l = l0 + (int32_t)(((int64_t)(l1 - l0) * (int64_t)frac) >> 16u);
                r = r0 + (int32_t)(((int64_t)(r1 - r0) * (int64_t)frac) >> 16u);
            } else {
                l = l0;
                r = r0;
            }
        }
        if (l < -32768) l = -32768;
        if (l > 32767)  l = 32767;
        if (r < -32768) r = -32768;
        if (r > 32767)  r = 32767;
        int32_t al = (l < 0) ? -l : l;
        int32_t ar = (r < 0) ? -r : r;
        if (al > peak) peak = al;
        if (ar > peak) peak = ar;
        wr_i16_le(dst_pcm + i * 4u, (int16_t)l);
        wr_i16_le(dst_pcm + i * 4u + 2u, (int16_t)r);
    }
    z52_asset_stream_close(&st);
    if (stream_err != Z52_ASSET_OK) {
        z52_lut_scratch_unlock();
        return stream_err;
    }

    /* Normalize to 98% full-scale (32112 / 32767) so quiet WAVs play loudly */
    if (peak > 0 && peak != 32112) {
        for (uint32_t i = 0u; i < out_frames; i++) {
            int32_t l = (int32_t)rd_i16_le(dst_pcm + i * 4u);
            int32_t r = (int32_t)rd_i16_le(dst_pcm + i * 4u + 2u);
            l = (int32_t)(((int64_t)l * 32112LL) / (int64_t)peak);
            r = (int32_t)(((int64_t)r * 32112LL) / (int64_t)peak);
            if (l < -32768) l = -32768;
            if (l > 32767)  l = 32767;
            if (r < -32768) r = -32768;
            if (r > 32767)  r = 32767;
            wr_i16_le(dst_pcm + i * 4u, (int16_t)l);
            wr_i16_le(dst_pcm + i * 4u + 2u, (int16_t)r);
        }
    }

    /* Trim trailing silence below ~-48 dB (128) while keeping >= 40 ms min + 64-frame tail */
    uint32_t last_audible = Z52_ZSM_PCM_FRAMES;
    for (uint32_t i = out_frames; i > Z52_ZSM_PCM_FRAMES; i--) {
        int32_t l = (int32_t)rd_i16_le(dst_pcm + (i - 1u) * 4u);
        int32_t r = (int32_t)rd_i16_le(dst_pcm + (i - 1u) * 4u + 2u);
        if (l < 0) l = -l;
        if (r < 0) r = -r;
        if (l >= 128 || r >= 128) {
            last_audible = i + 64u;
            break;
        }
    }
    if (last_audible < out_frames) {
        out_frames = last_audible;
    }

    /* Gentle 64-frame tail fade-out to eliminate click/pop */
    for (uint32_t i = out_frames - 64u; i < out_frames; i++) {
        int32_t rem = (int32_t)(out_frames - 1u - i);
        int32_t l = ((int32_t)rd_i16_le(dst_pcm + i * 4u) * rem) / 64;
        int32_t r = ((int32_t)rd_i16_le(dst_pcm + i * 4u + 2u) * rem) / 64;
        wr_i16_le(dst_pcm + i * 4u, (int16_t)l);
        wr_i16_le(dst_pcm + i * 4u + 2u, (int16_t)r);
    }

    uint32_t out_pcm_bytes = out_frames * 4u;

    /* Populate 64-byte .ZSM header (NEVER writes official file; z52_asset_svc commits it!) */
    z52_zsm_header_t *hdr = (z52_zsm_header_t *)zsm_out;
    for (uint32_t k = 0u; k < Z52_ZSM_HDR_SIZE; k++) zsm_out[k] = 0u;
    hdr->magic        = Z52_ZSM_MAGIC;
    hdr->version      = Z52_ZSM_VERSION;
    hdr->flags        = 0u;
    hdr->pcm_bytes    = out_pcm_bytes;
    hdr->pcm_crc32    = z52_crc32(dst_pcm, out_pcm_bytes);
    hdr->src_rate     = sample_rate;
    hdr->src_channels = channels;
    hdr->src_bits     = bits;
    z52_format_display_name(ref->display_name, hdr->name, sizeof(hdr->name), Z52_STR_DISPLAY_NAME_MAX, 1);
    z52_make_short_name(hdr->name, hdr->short_name, sizeof(hdr->short_name));

    if (out_hdr) *out_hdr = *hdr;
    if (out_len) *out_len = Z52_ZSM_HDR_SIZE + out_pcm_bytes;

    z52_lut_scratch_unlock();
    return Z52_ASSET_OK;
}

int32_t z52_zsm_validate_header(
    const uint8_t    *raw,
    uint32_t          raw_len,
    z52_zsm_header_t *out_hdr) {
    if (!raw || raw_len < Z52_ZSM_HDR_SIZE) return Z52_ASSET_ERR_FORMAT;
    const z52_zsm_header_t *h = (const z52_zsm_header_t *)raw;
    if (!zsm_header_valid(h)) return Z52_ASSET_ERR_FORMAT;
    if (out_hdr) {
        *out_hdr = *h;
        out_hdr->name[Z52_ZSM_NAME_MAX - 1u] = '\0';
        out_hdr->short_name[Z52_ZSM_SHORT_MAX - 1u] = '\0';
    }
    return Z52_ASSET_OK;
}

int32_t z52_zsm_validate_and_decode(
    const uint8_t    *raw,
    uint32_t          raw_len,
    z52_zsm_header_t *out_hdr,
    uint32_t         *out_pcm_bytes) {
    if (!raw || raw_len < Z52_ZSM_HDR_SIZE + 4u) return Z52_ASSET_ERR_FORMAT;
    const z52_zsm_header_t *h = (const z52_zsm_header_t *)raw;
    if (!zsm_header_valid(h) || raw_len != Z52_ZSM_HDR_SIZE + h->pcm_bytes) {
        return Z52_ASSET_ERR_FORMAT;
    }
    const uint8_t *pcm = raw + Z52_ZSM_HDR_SIZE;
    if (z52_crc32(pcm, h->pcm_bytes) != h->pcm_crc32) {
        return Z52_ASSET_ERR_VERIFY;
    }
    if (out_pcm_bytes) *out_pcm_bytes = h->pcm_bytes;
    if (out_hdr) {
        *out_hdr = *h;
        out_hdr->name[Z52_ZSM_NAME_MAX - 1u] = '\0';
        out_hdr->short_name[Z52_ZSM_SHORT_MAX - 1u] = '\0';
    }
    return Z52_ASSET_OK;
}
