#include "z52_wav_io.h"
#include "z52_crc32.h"
#include "z52_str.h"

/* Pure fixed-point anti-clipping DSP parameters (zero float, zero libm) */
#define Z52_DSP_META_SKIP_MAX     (4u * 1024u * 1024u) /* Cap pre-data metadata skip at 4 MiB */
#define Z52_DSP_CHUNK_LIMIT       256u
#define Z52_DSP_HPF_ALPHA_Q15     31719LL  /* fc ~ 250 Hz @ 48 kHz (alpha = 0.967987) */
#define Z52_DSP_HPF_B0_Q15        32243LL  /* (1 + alpha) / 2 = 0.983993 -> 0 dB Nyquist gain */
#define Z52_DSP_TARGET_PEAK       16384ULL /* -6.02 dBFS peak ceiling */
#define Z52_DSP_TARGET_RMS        5200ULL  /* -16.0 dBFS RMS loudness cap */
#define Z52_DSP_MAX_GAIN_Q15      (16ULL << 15u) /* +18 dB net max boost (16x on 6 dB half-scale HPF buffer) */
#define Z52_DSP_SOFT_KNEE         14336LL  /* -7.18 dBFS soft-knee onset */
#define Z52_DSP_SOFT_HEADROOM     2048LL   /* Knee -> ceiling headroom (14336 + 2048 = 16384) */
#define Z52_DSP_FADE_IN_FRAMES    32u      /* 0.67 ms @ 48 kHz */
#define Z52_DSP_FADE_OUT_FRAMES   128u     /* 2.67 ms @ 48 kHz */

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

static uint64_t isqrt64(uint64_t x) {
    uint64_t op  = x;
    uint64_t res = 0ULL;
    uint64_t one = 1ULL << 62u;
    while (one > op) {
        one >>= 2u;
    }
    while (one != 0ULL) {
        if (op >= res + one) {
            op -= res + one;
            res = (res >> 1u) + one;
        } else {
            res >>= 1u;
        }
        one >>= 2u;
    }
    return res;
}

static int16_t soft_limit_sample(int64_t v) {
    int neg = (v < 0);
    int64_t a = neg ? -v : v;
    if (a > Z52_DSP_SOFT_KNEE) {
        int64_t ex = a - Z52_DSP_SOFT_KNEE;
        a = Z52_DSP_SOFT_KNEE + (ex * Z52_DSP_SOFT_HEADROOM) / (ex + Z52_DSP_SOFT_HEADROOM);
        if (a > (int64_t)Z52_DSP_TARGET_PEAK) {
            a = (int64_t)Z52_DSP_TARGET_PEAK;
        }
    }
    return (int16_t)(neg ? -a : a);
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

/* Ensure at least `need` unread bytes are available at wav_buf[*pos .. *len). */
static int wav_ensure_bytes(
    z52_asset_stream_t *st,
    uint8_t            *buf,
    uint32_t            cap,
    uint32_t           *pos,
    uint32_t           *len,
    uint32_t            need,
    int32_t            *out_err) {
    if (need > cap) {
        *out_err = Z52_ASSET_ERR_FORMAT;
        return 0;
    }
    if (*len - *pos >= need) {
        return 1;
    }
    uint32_t rem = *len - *pos;
    if (rem > 0u && *pos > 0u) {
        for (uint32_t k = 0u; k < rem; k++) {
            buf[k] = buf[*pos + k];
        }
    }
    *pos = 0u;
    *len = rem;
    while (*len < need) {
        uint32_t got = 0u;
        int32_t rc = wav_stream_read_chunk(st, buf + *len, cap - *len, &got);
        if (rc != Z52_ASSET_OK) {
            *out_err = rc;
            return 0;
        }
        if (got == 0u) {
            return 0;
        }
        *len += got;
    }
    return 1;
}

/* Stream-skip `skip` bytes across the 16 KiB input window (handles >16 KiB DAW metadata chunks). */
static int wav_skip_bytes(
    z52_asset_stream_t *st,
    uint8_t            *buf,
    uint32_t            cap,
    uint32_t           *pos,
    uint32_t           *len,
    uint64_t            skip,
    int32_t            *out_err) {
    uint32_t avail = *len - *pos;
    if (skip <= (uint64_t)avail) {
        *pos += (uint32_t)skip;
        return 1;
    }
    skip -= (uint64_t)avail;
    *pos = 0u;
    *len = 0u;
    while (skip > 0ULL) {
        uint32_t want = (skip < (uint64_t)cap) ? (uint32_t)skip : cap;
        uint32_t got = 0u;
        int32_t rc = wav_stream_read_chunk(st, buf, want, &got);
        if (rc != Z52_ASSET_OK) {
            *out_err = rc;
            return 0;
        }
        if (got == 0u) {
            return 0;
        }
        skip -= (uint64_t)got;
    }
    return 1;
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
    /* Caller owns exclusive staging buffer (e.g. Z52_STAGE_OWNER_SHUTTER) for the
     * full import+write+verify transaction. Output .ZSM occupies [0..Z52_ZSM_FILE_SIZE_MAX),
     * while the trailing 16 KiB slice serves as the streaming WAV input window. */
    if (!ref || !zsm_out || zsm_cap < Z52_WAV_WORK_BYTES_MIN) return Z52_ASSET_ERR_ARG;

    uint8_t *wav_buf = zsm_out + Z52_ZSM_FILE_SIZE_MAX;
    const uint32_t wav_cap = Z52_WAV_STREAM_BUF_BYTES;

    z52_asset_stream_t st;
    int32_t orc = z52_asset_stream_open_ref(ref, io, &st);
    if (orc != Z52_ASSET_OK) {
        return orc;
    }

    uint32_t pos = 0u;
    uint32_t rd_len = 0u;
    int32_t stream_err = Z52_ASSET_OK;

    if (!wav_ensure_bytes(&st, wav_buf, wav_cap, &pos, &rd_len, 12u, &stream_err)) {
        z52_asset_stream_close(&st);
        return (stream_err != Z52_ASSET_OK) ? stream_err : Z52_ASSET_ERR_FORMAT;
    }

    if (rd_u32_le(wav_buf + pos + 0u) != 0x46464952u || /* "RIFF" */
        rd_u32_le(wav_buf + pos + 8u) != 0x45564157u) { /* "WAVE" */
        z52_asset_stream_close(&st);
        return Z52_ASSET_ERR_FORMAT;
    }
    pos += 12u;

    uint16_t audio_fmt = 0u, channels = 0u, bits = 0u;
    uint32_t sample_rate = 0u;
    uint32_t data_bytes = 0u;
    int found_fmt = 0;
    int found_data = 0;
    uint64_t meta_skipped = 0ULL;

    for (uint32_t ci = 0u; ci < Z52_DSP_CHUNK_LIMIT; ci++) {
        if (!wav_ensure_bytes(&st, wav_buf, wav_cap, &pos, &rd_len, 8u, &stream_err)) {
            break;
        }
        uint32_t cid = rd_u32_le(wav_buf + pos);
        uint32_t csz = rd_u32_le(wav_buf + pos + 4u);
        pos += 8u;

        if (cid == 0x20746D66u) { /* "fmt " */
            if (csz < 16u || !wav_ensure_bytes(&st, wav_buf, wav_cap, &pos, &rd_len, 16u, &stream_err)) {
                z52_asset_stream_close(&st);
                return (stream_err != Z52_ASSET_OK) ? stream_err : Z52_ASSET_ERR_FORMAT;
            }
            audio_fmt   = rd_u16_le(wav_buf + pos + 0u);
            channels    = rd_u16_le(wav_buf + pos + 2u);
            sample_rate = rd_u32_le(wav_buf + pos + 4u);
            bits        = rd_u16_le(wav_buf + pos + 14u);
            pos += 16u;
            found_fmt = 1;
            uint64_t rem_fmt = (uint64_t)(csz - 16u) + (uint64_t)(csz & 1u);
            if (rem_fmt > 0ULL) {
                if (meta_skipped + rem_fmt > (uint64_t)Z52_DSP_META_SKIP_MAX ||
                    !wav_skip_bytes(&st, wav_buf, wav_cap, &pos, &rd_len, rem_fmt, &stream_err)) {
                    z52_asset_stream_close(&st);
                    return (stream_err != Z52_ASSET_OK) ? stream_err : Z52_ASSET_ERR_FORMAT;
                }
                meta_skipped += rem_fmt;
            }
        } else if (cid == 0x61746164u) { /* "data" */
            data_bytes = csz;
            found_data = 1;
            break;
        } else {
            uint64_t skip = (uint64_t)csz + (uint64_t)(csz & 1u);
            if (meta_skipped + skip > (uint64_t)Z52_DSP_META_SKIP_MAX ||
                !wav_skip_bytes(&st, wav_buf, wav_cap, &pos, &rd_len, skip, &stream_err)) {
                z52_asset_stream_close(&st);
                return (stream_err != Z52_ASSET_OK) ? stream_err : Z52_ASSET_ERR_FORMAT;
            }
            meta_skipped += skip;
        }
    }

    if (stream_err != Z52_ASSET_OK) {
        z52_asset_stream_close(&st);
        return stream_err;
    }

    if (!found_fmt || !found_data || audio_fmt != 1u ||
        (channels != 1u && channels != 2u) ||
        (bits != 8u && bits != 16u && bits != 24u) ||
        sample_rate < 8000u || sample_rate > 192000u ||
        data_bytes == 0u) {
        z52_asset_stream_close(&st);
        return Z52_ASSET_ERR_FORMAT;
    }

    uint32_t bps = (uint32_t)(bits / 8u);
    uint32_t frame_bytes = bps * (uint32_t)channels;
    uint32_t total_src_frames = data_bytes / frame_bytes;
    if (total_src_frames == 0u) {
        z52_asset_stream_close(&st);
        return Z52_ASSET_ERR_FORMAT;
    }

    /* Shift initial PCM payload to offset 0 of wav_buf for clean streaming refills */
    uint32_t buf_bytes = rd_len - pos;
    if (buf_bytes > data_bytes) buf_bytes = data_bytes;
    if (buf_bytes > 0u && pos > 0u) {
        for (uint32_t k = 0u; k < buf_bytes; k++) {
            wav_buf[k] = wav_buf[pos + k];
        }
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
    int32_t  peak    = 0;
    int32_t  prev_xl = 0, prev_xr = 0;
    int64_t  y_l_q8  = 0, y_r_q8  = 0;
    int      downsample = (sample_rate > 48000u) ? 1 : 0;

    for (uint32_t i = 0u; i < out_frames; i++) {
        uint64_t pos0_q16 = (uint64_t)i * step_q16;
        uint32_t s0       = (uint32_t)(pos0_q16 >> 16u);
        uint32_t frac     = (uint32_t)(pos0_q16 & 0xFFFFu);
        uint32_t s1       = s0 + 1u;
        uint32_t need_last = s0 + 1u;

        if (downsample) {
            uint64_t pos1_q16 = (uint64_t)(i + 1u) * step_q16;
            s1 = (uint32_t)(pos1_q16 >> 16u);
            if (s1 <= s0) s1 = s0 + 1u;
            need_last = s1 - 1u;
        }

        /* Refill sliding window when needed */
        while (!eof && need_last >= win_start_frame + win_frames) {
            uint32_t keep_from = (s0 > win_start_frame) ? (s0 - win_start_frame) : 0u;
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
        if (downsample) {
            int64_t sum_l = 0, sum_r = 0;
            uint32_t cnt = 0u;
            for (uint32_t j = s0; j < s1; j++) {
                if (j >= win_start_frame && j < win_start_frame + win_frames) {
                    const uint8_t *fj = wav_buf + (j - win_start_frame) * frame_bytes;
                    int32_t lj = decode_sample(fj, bits);
                    int32_t rj = (channels == 2u) ? decode_sample(fj + bps, bits) : lj;
                    sum_l += lj;
                    sum_r += rj;
                    cnt++;
                }
            }
            if (cnt > 0u) {
                l = (int32_t)(sum_l / (int64_t)cnt);
                r = (int32_t)(sum_r / (int64_t)cnt);
            }
        } else if (s0 >= win_start_frame && s0 < win_start_frame + win_frames) {
            uint32_t rel_idx = s0 - win_start_frame;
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

        /* Per-channel DC removal + 1st-order ~250 Hz fixed-point HPF.
         * Prime prev_x on frame 0 to eliminate DC startup step transients, and store
         * Pass-1 output at -6 dB internal headroom (/ 512) so brickwall 0 dBFS vocals
         * cannot hard-clip on HPF phase overshoots before Peak/RMS gain reduction. */
        if (i == 0u) {
            prev_xl = l;
            prev_xr = r;
        }
        int64_t diff_l = ((int64_t)(l - prev_xl)) << 8u;
        int64_t diff_r = ((int64_t)(r - prev_xr)) << 8u;
        prev_xl = l;
        prev_xr = r;
        y_l_q8 = ((diff_l * Z52_DSP_HPF_B0_Q15) / 32768LL) + ((y_l_q8 * Z52_DSP_HPF_ALPHA_Q15) / 32768LL);
        y_r_q8 = ((diff_r * Z52_DSP_HPF_B0_Q15) / 32768LL) + ((y_r_q8 * Z52_DSP_HPF_ALPHA_Q15) / 32768LL);

        int32_t fl = (int32_t)(y_l_q8 / 512LL);
        int32_t fr = (int32_t)(y_r_q8 / 512LL);
        if (fl < -32768) fl = -32768;
        if (fl > 32767)  fl = 32767;
        if (fr < -32768) fr = -32768;
        if (fr > 32767)  fr = 32767;
        int32_t al = (fl < 0) ? -fl : fl;
        int32_t ar = (fr < 0) ? -fr : fr;
        if (al > peak) peak = al;
        if (ar > peak) peak = ar;
        wr_i16_le(dst_pcm + i * 4u, (int16_t)fl);
        wr_i16_le(dst_pcm + i * 4u + 2u, (int16_t)fr);
    }
    z52_asset_stream_close(&st);
    if (stream_err != Z52_ASSET_OK) {
        return stream_err;
    }

    /* Trim trailing silence (~-48 dB below peak, floor -72 dBFS) BEFORE RMS calculation
     * so silent tails cannot artificially deflate measured RMS and over-boost speech. */
    int32_t sil_thr = peak >> 8;
    if (sil_thr < 8) sil_thr = 8;
    uint32_t last_audible = Z52_ZSM_PCM_FRAMES;
    for (uint32_t i = out_frames; i > Z52_ZSM_PCM_FRAMES; i--) {
        int32_t l = (int32_t)rd_i16_le(dst_pcm + (i - 1u) * 4u);
        int32_t r = (int32_t)rd_i16_le(dst_pcm + (i - 1u) * 4u + 2u);
        if (l < 0) l = -l;
        if (r < 0) r = -r;
        if (l >= sil_thr || r >= sil_thr) {
            last_audible = i + Z52_DSP_FADE_OUT_FRAMES;
            break;
        }
    }
    if (last_audible < out_frames) {
        out_frames = last_audible;
    }

    /* Peak (-6 dBFS = 16384) + RMS (-16 dBFS = 5200) dual-limit loudness control + soft-knee limiter */
    if (peak > 0) {
        uint64_t sum_sq = 0ULL;
        for (uint32_t i = 0u; i < out_frames; i++) {
            int64_t l = (int64_t)rd_i16_le(dst_pcm + i * 4u);
            int64_t r = (int64_t)rd_i16_le(dst_pcm + i * 4u + 2u);
            sum_sq += (uint64_t)(l * l) + (uint64_t)(r * r);
        }
        uint64_t mean_sq = sum_sq / ((uint64_t)out_frames * 2ULL);
        uint32_t rms     = (uint32_t)isqrt64(mean_sq);

        uint64_t g_peak   = (Z52_DSP_TARGET_PEAK << 15u) / (uint64_t)peak;
        uint64_t g_rms    = (rms > 0u) ? ((Z52_DSP_TARGET_RMS << 15u) / (uint64_t)rms) : g_peak;
        uint64_t gain_q15 = (g_peak < g_rms) ? g_peak : g_rms;
        if (gain_q15 > Z52_DSP_MAX_GAIN_Q15) gain_q15 = Z52_DSP_MAX_GAIN_Q15;
        if (gain_q15 == 0ULL) gain_q15 = 1ULL;

        for (uint32_t i = 0u; i < out_frames; i++) {
            int64_t l = ((int64_t)rd_i16_le(dst_pcm + i * 4u) * (int64_t)gain_q15) / 32768LL;
            int64_t r = ((int64_t)rd_i16_le(dst_pcm + i * 4u + 2u) * (int64_t)gain_q15) / 32768LL;
            wr_i16_le(dst_pcm + i * 4u, soft_limit_sample(l));
            wr_i16_le(dst_pcm + i * 4u + 2u, soft_limit_sample(r));
        }
    }

    /* Click-free 32-frame (0.67 ms) head fade-in & 128-frame (2.67 ms) tail fade-out */
    for (uint32_t i = 0u; i < Z52_DSP_FADE_IN_FRAMES; i++) {
        int32_t l = ((int32_t)rd_i16_le(dst_pcm + i * 4u) * (int32_t)i) / (int32_t)Z52_DSP_FADE_IN_FRAMES;
        int32_t r = ((int32_t)rd_i16_le(dst_pcm + i * 4u + 2u) * (int32_t)i) / (int32_t)Z52_DSP_FADE_IN_FRAMES;
        wr_i16_le(dst_pcm + i * 4u, (int16_t)l);
        wr_i16_le(dst_pcm + i * 4u + 2u, (int16_t)r);
    }
    for (uint32_t i = out_frames - Z52_DSP_FADE_OUT_FRAMES; i < out_frames; i++) {
        int32_t rem = (int32_t)(out_frames - 1u - i);
        int32_t l = ((int32_t)rd_i16_le(dst_pcm + i * 4u) * rem) / (int32_t)Z52_DSP_FADE_OUT_FRAMES;
        int32_t r = ((int32_t)rd_i16_le(dst_pcm + i * 4u + 2u) * rem) / (int32_t)Z52_DSP_FADE_OUT_FRAMES;
        wr_i16_le(dst_pcm + i * 4u, (int16_t)l);
        wr_i16_le(dst_pcm + i * 4u + 2u, (int16_t)r);
    }

    uint32_t out_pcm_bytes = out_frames * 4u;

    /* Populate 64-byte .ZSM header (NEVER writes official file; z52_asset_svc commits it!) */
    z52_zsm_header_t *hdr = (z52_zsm_header_t *)zsm_out;
    for (uint32_t k = 0u; k < Z52_ZSM_HDR_SIZE; k++) zsm_out[k] = 0u;
    hdr->magic        = Z52_ZSM_MAGIC;
    hdr->version      = Z52_ZSM_VERSION;
    hdr->flags        = Z52_ZSM_FLAG_DSP_V2;
    hdr->pcm_bytes    = out_pcm_bytes;
    hdr->pcm_crc32    = z52_crc32(dst_pcm, out_pcm_bytes);
    hdr->src_rate     = sample_rate;
    hdr->src_channels = channels;
    hdr->src_bits     = bits;
    z52_format_display_name(ref->display_name, hdr->name, sizeof(hdr->name), Z52_STR_DISPLAY_NAME_MAX, 1);
    z52_make_short_name(hdr->name, hdr->short_name, sizeof(hdr->short_name));

    if (out_hdr) *out_hdr = *hdr;
    if (out_len) *out_len = Z52_ZSM_HDR_SIZE + out_pcm_bytes;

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
