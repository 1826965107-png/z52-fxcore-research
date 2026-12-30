#ifndef Z52_FEAT_H265_BITRATE_H
#define Z52_FEAT_H265_BITRATE_H

#include <stddef.h>
#include <stdint.h>

#define Z52_H265_BITRATE_MAGIC          0x5A354252u  /* "Z5BR" */
#define Z52_H265_BITRATE_VERSION        1u

/* 5 bitrate tiers matching Z8 / Z6 III conventions */
#define Z52_H265_BITRATE_STOCK          0u  /* 100% (strict passthrough) */
#define Z52_H265_BITRATE_60             1u  /*  60% */
#define Z52_H265_BITRATE_45             2u  /*  45% */
#define Z52_H265_BITRATE_30             3u  /*  30% */
#define Z52_H265_BITRATE_20             4u  /*  20% */
#define Z52_H265_BITRATE_TIER_COUNT     5u

/* Rate-row structure geometry (36 B table at stock fw_hv_rate) */
#define Z52_H265_RATE_ROW_BYTES         36u
#define Z52_H265_RATE_ROW_CODEC_OFF     0u
#define Z52_H265_RATE_ROW_DEPTH_OFF     4u
#define Z52_H265_RATE_ROW_WIDTH_OFF     6u
#define Z52_H265_RATE_ROW_HEIGHT_OFF    8u
#define Z52_H265_RATE_ROW_BPS_OFF       28u

/* Safety bounds keeping Wave5 target_kbps = bps / 1200 in [10, 480000] */
#define Z52_H265_BITRATE_BPS_MIN        12000u
#define Z52_H265_BITRATE_BPS_MAX_IN     1000000000u
#define Z52_H265_BITRATE_BPS_MAX_OUT    576000000u

/* Pure C helpers (compiled on both AArch64 firmware and host C unit tests) */
struct z52_h265_bitrate_state;

uint32_t z52_h265_bitrate_tier_pct(uint32_t tier);
uint32_t z52_h265_bitrate_step_from_tier(uint32_t tier);
uint32_t z52_h265_bitrate_tier_from_step(uint32_t step);
int      z52_h265_bitrate_key_eligible(
    uint32_t k0, uint32_t k1, uint32_t k2, uint32_t lv_mode, uint32_t playback_mode);
int      z52_h265_bitrate_compute_row(
    const uint8_t row[Z52_H265_RATE_ROW_BYTES], uint32_t tier, uint32_t *out_bps);
int      z52_h265_bitrate_scale_row(
    uint8_t row[Z52_H265_RATE_ROW_BYTES], uint32_t tier, uint32_t *out_bps);
void     z52_h265_bitrate_eval_before(
    volatile struct z52_h265_bitrate_state *st,
    uint32_t cpu,
    int      armed,
    int      feat_enabled,
    uint32_t lv_mode,
    uint32_t playback_mode,
    int      key_ok,
    uint32_t k0,
    uint32_t k1,
    uint32_t k2,
    uint64_t dst_va,
    int      dst_ok);
int      z52_h265_bitrate_eval_after(
    volatile struct z52_h265_bitrate_state *st,
    uint32_t cpu,
    int      armed,
    int      feat_enabled,
    uint8_t *dst_row,
    uint64_t expected_dst_va,
    uint32_t *out_bps);

typedef struct z52_h265_bitrate_state {
    uint32_t magic;              /* +0x00: Z52_H265_BITRATE_MAGIC */
    uint32_t version;            /* +0x04: Z52_H265_BITRATE_VERSION */
    uint8_t  tier;               /* +0x08: 0=100% stock, 1=60%, 2=45%, 3=30%, 4=20% */
    uint8_t  cfg_drive;          /* +0x09: card_cfg synced drive ('A'/'B'/'Q'/0) */
    uint8_t  cfg_synced_once;    /* +0x0A: 1 once initial card_cfg load attempted */
    uint8_t  cfg_pending;        /* +0x0B: 1 if recording-deferred tier commit pending */
    uint32_t cfg_loaded_gen;     /* +0x0C: bound_mount_gen of synced card_cfg */
    uint32_t cfg_pending_gen;    /* +0x10: bound mount_gen for pending commit */
    uint8_t  cfg_pending_drive;  /* +0x14: bound drive for pending commit */
    uint8_t  cfg_sync_div;       /* +0x15: retry divider while unbound */
    uint8_t  reserved0[2];       /* +0x16..+0x17 */
    uint32_t rate_fixes;         /* +0x18: diagnostic counter of scaled rate rows */
    uint8_t  rate_match[4];      /* +0x1C..+0x1F: per-CPU Slot 77 match flag */
    uint64_t saved_rate_dst[4];  /* +0x20..+0x3F: per-CPU Slot 77 saved dst VA */
} z52_h265_bitrate_state_t;

_Static_assert(sizeof(z52_h265_bitrate_state_t) <= 64u,
               "z52_h265_bitrate_state_t must fit in 64 B");

#ifndef Z52_H265_BITRATE_HOST_STANDALONE

#include "z52_gate.h"
#include "z52_mem.h"
#include "z52_rtos.h"
#include "z52_settings.h"
#include "z52_fs.h"
#include "z52_card_cfg.h"
#include "z52_asset_svc.h"
#include "z52_og_addrs.h"
#include "z52_h265_og_addrs.h"
#include "z52_ram_slots.h"

#ifndef Z52_RAM_H265_BITRATE_VA
#error "Z52_RAM_H265_BITRATE_VA missing from z52_ram_slots.h (BuildPlan RAM allocation required)"
#endif

#ifdef Z52_RAM_H265_BITRATE_SIZE
_Static_assert(sizeof(z52_h265_bitrate_state_t) <= Z52_RAM_H265_BITRATE_SIZE,
               "z52_h265_bitrate_state_t exceeds allocated RAM slot");
#endif

static inline volatile z52_h265_bitrate_state_t *z52_h265_bitrate_state(void) {
    return (volatile z52_h265_bitrate_state_t *)(uintptr_t)Z52_RAM_H265_BITRATE_VA;
}

/* Lifecycle and menu entry points */
void     z52_h265_bitrate_init(void);
void     z52_h265_bitrate_tick(void);
uint32_t z52_h265_bitrate_menu_get(void);
int      z52_h265_bitrate_menu_pick(uint32_t idx);
uint32_t z52_h265_bitrate_step_get(void);
int      z52_h265_bitrate_step_set(uint32_t step);

/* Slot 77 (hv_rate_0..3) hook callbacks */
void z52_h265_bitrate_rate_before(uint64_t *regs);
void z52_h265_bitrate_rate_after(uint64_t *regs);

#endif /* !Z52_H265_BITRATE_HOST_STANDALONE */

#endif /* Z52_FEAT_H265_BITRATE_H */
