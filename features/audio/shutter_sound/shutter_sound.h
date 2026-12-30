#ifndef Z52_FEAT_SHUTTER_SOUND_H
#define Z52_FEAT_SHUTTER_SOUND_H

#include <stddef.h>
#include <stdint.h>
#include "fw_api.h"
#include "z52_gate.h"
#include "z52_staging_pool.h"

#define Z52_SHUTTER_MAGIC             0x5A353253u  /* "Z52S" */
#define Z52_SHUTTER_VERSION           3u

/* Shutter sound modes: 0=OFF(Stock), 1..3=Built-in, 4..16=Imported WAV slots */
#define Z52_SHUTTER_MODE_STOCK        0u  /* OFF / Stock Nikon Z5 II shutter sound */
#define Z52_SHUTTER_MODE_LEICA        1u  /* Leica M (soft damped cloth-curtain click) */
#define Z52_SHUTTER_MODE_DSLR         2u  /* Mech DSLR (crisp mirror-slap + dual-curtain) */
#define Z52_SHUTTER_MODE_FILM         3u  /* Film Click (sharp rangefinder click) */
#define Z52_SHUTTER_WAV_MIN           4u
#define Z52_SHUTTER_WAV_MAX           16u
#define Z52_SHUTTER_WAV_SLOTS         13u /* Slots 4..16 */
#define Z52_SHUTTER_MODE_MAX          Z52_SHUTTER_WAV_MAX

/* On-card 3-level volume (0=Low->hw 2, 1=Med(default)->hw 4, 2=High->hw 5) */
#define Z52_SHUTTER_VOL_LEVEL_COUNT   3u
#define Z52_SHUTTER_VOL_DEFAULT       1u
#define Z52_SHUTTER_MECH_DEFAULT      0u  /* 0=OFF (electronic shutter only), 1=ON */

/* PCM & staging budgets (EXPEED 7 I2S TX DMA supports up to 65,536 frames = 262,144 B) */
#define Z52_SHUTTER_PCM_BUF_BYTES     192000u /* Up to 1.0 s (48,000 frames) @ 48 kHz 16-bit stereo */
#define Z52_SHUTTER_SILENT_PCM_BYTES  64u     /* 16 stereo frames (0.33 ms, 64B cache-line aligned) */
#define Z52_SHUTTER_REAR_CURTAIN_SLOT 2u      /* sound_id=2 (table_F1F0[0]): slow shutter rear curtain */
#define Z52_SHUTTER_WORK_BYTES        229376u /* 224 KiB slice of shared staging pool (192 KiB .ZSM + 16 KiB WAV) */

#define Z52_SHUTTER_REC_IDLE          0u /* Stock / Builtin 1..3 (no card dependency) */
#define Z52_SHUTTER_REC_PENDING       1u /* Waiting for card mount / idle to verify WAV recovery */
#define Z52_SHUTTER_REC_VERIFIED      2u /* Active WAV slot verified on locked (drive, mount_gen, CID) */
#define Z52_SHUTTER_REC_RESELECT      3u /* Unconfirmed / swapped / stale; prompt user to reselect */

/* Feature gate bitmask fallback (if not yet defined in runtime/z52_gate.h) */
#ifndef Z52_FEAT_SHUTTER_SOUND
#define Z52_FEAT_SHUTTER_SOUND        (1u << 9)
#endif

/*
 * Verified Nikon Z5 II (C1.20) Electronic Shutter Sound path:
 *   1. CaptureService.c (0x40F51FB0 / 0x40F406A8) checks setting 0x220A
 *      (FW_SHUTTER_SND_EN_VA = 0x0A03EB4EF0). Stock Z5 II derives 0x220A from
 *      effective shutter type prop 0x20E6 (FW_EFF_SHUTTER_TYPE_VA = 0x0A03EB4E7C):
 *      0 = mechanical, 1 = EFCS, 2 = electronic shutter.
 *   2. CaptureShutterSound.c (0x40F6FD5C) reads setting 0x02001BBA
 *      (FW_SHUTTER_SND_TYPE_VA = 0x0A03EA8E90, 0..4) -> sound_id (6,13,17,21,25).
 *      On Z5 II, 0x40E31BA4 only serves sound_id 0..7 (10..25 return NULL),
 *      so type must be 0. In slow-shutter mode (0x40F6F908), front curtain
 *      plays table_F1D0[0] (sound_id=1) and rear curtain checks table_F1F0[0]
 *      (FW_SHUTTER_REAR_CURTAIN_TBL_VA = 0x0A02AEF1F0, default 2): when it is
 *      2, rear-curtain close (0x40F6FB6C) aborts any still-playing front sound
 *      via 0x40E2E3CC before playing slot 2. Zeroing table_F1F0[0] while custom
 *      sound is active skips the rear-curtain abort/playback cleanly (slot 2
 *      stays redirected to 64 B silent_pcm as defense-in-depth).
 *   3. Audio Manager (0x40E2E148) checks shutter volume FW_SHUTTER_VOL_VA
 *      (0x0A03A586A4, levels 1..5 -> WM8962 speaker gains 8..12; 0 = muted).
 *      Mapped from SD-persisted 3-level volume {2, 4, 5} (default Med = 4).
 *   4. Silent mode (setting 0x06001BB2, FW_SILENT_MODE_VA = 0x0A03EA8E70) and
 *      AUDIOAPL busy state (FW_AUDIO_SERVICE_STATE_VA = 0x0A02E68938) always
 *      suppress shutter_en to 0 regardless of mechanical-shutter override.
 *   5. Stock DRAM slots 8 & 9 (0x0A1C317980 / 0x0A1C319800) are Beep tones
 *      (AF/UI beeps) and are NOT overwritten; custom_pcm & silent_pcm live in
 *      64B-aligned DMA-clean buffers inside patch_ext RAM.
 */
#ifndef Z52_SHUTTER_SLOTS_VA
#define Z52_SHUTTER_SLOTS_VA          FW_SHUTTER_SLOTS_VA
#endif
#ifndef Z52_SHUTTER_SLOT_COUNT
#define Z52_SHUTTER_SLOT_COUNT        FW_SHUTTER_SLOT_COUNT
#endif
#ifndef Z52_SHUTTER_VOL_VA
#define Z52_SHUTTER_VOL_VA            FW_SHUTTER_VOL_VA
#endif
#ifndef Z52_SHUTTER_SND_EN_VA
#define Z52_SHUTTER_SND_EN_VA         FW_SHUTTER_SND_EN_VA
#endif
#ifndef Z52_SHUTTER_SND_TYPE_VA
#define Z52_SHUTTER_SND_TYPE_VA       FW_SHUTTER_SND_TYPE_VA
#endif
#ifndef Z52_SHUTTER_REAR_CURTAIN_TBL_VA
#define Z52_SHUTTER_REAR_CURTAIN_TBL_VA FW_SHUTTER_REAR_CURTAIN_TBL_VA
#endif

/* Periodic re-verify divider (~8-9 Hz at ~140 Hz tick) to survive late init / mode switches */
#define Z52_SHUTTER_VERIFY_DIV        16u

/* Dynamic audio slot descriptor (stride 0x10 at Z52_SHUTTER_SLOTS_VA) */
typedef struct z52_shutter_slot_desc {
    uint64_t ptr;       /* +0x00: PCM buffer pointer */
    uint32_t byte_len;  /* +0x08: PCM buffer byte length */
    uint32_t reserved;  /* +0x0C: padding / stock flags */
} z52_shutter_slot_desc_t;

_Static_assert(sizeof(z52_shutter_slot_desc_t) == 16u, "slot descriptor must be 16 bytes");

/* Runtime state header at Z52_RAM_SHUTTER_SOUND_VA (+0x00..+0x2F, 48 bytes; ABI-stable for z52_ctl) */
typedef struct z52_shutter_sound_state {
    uint32_t magic;            /* +0x00: Z52_SHUTTER_MAGIC (0x5A353253) */
    uint32_t version;          /* +0x04: Z52_SHUTTER_VERSION (3) */
    uint32_t mode;             /* +0x08: requested mode (0=Stock, 1..3=Built-in, 4..16=WAV) */
    uint32_t applied_mode;     /* +0x0C: currently applied mode */
    uint32_t apply_count;      /* +0x10: number of custom PCM swaps applied */
    uint32_t restore_count;    /* +0x14: number of restorations back to stock */
    uint32_t active_pcm_crc32; /* +0x18: IEEE CRC32 of active custom_pcm buffer (0 when Stock) */
    uint32_t persist_loaded;   /* +0x1C: 1 once SNOR-persisted setting has been synced */
    uint32_t persist_saves;    /* +0x20: number of SNOR save requests issued */
    uint32_t slots_backed_up;  /* +0x24: per-slot backup bitmask (bits 0..7 for non-empty stock slots) */
    uint32_t slots_redirected; /* +0x28: bitmask (bits 0..7) of redirected dynamic slots (0xFF when active) */
    uint32_t verify_div;       /* +0x2C: periodic integrity check divider counter */
} z52_shutter_sound_state_t;

/* Saved stock shutter-sound control registers (+0xB0..+0xBF, 16 bytes) */
typedef struct z52_shutter_saved_ctrl {
    uint32_t shutter_en;       /* +0x00: saved setting 0x220A */
    uint32_t shutter_type;     /* +0x04: saved setting 0x02001BBA */
    uint32_t shutter_vol;      /* +0x08: saved FW_SHUTTER_VOL_VA */
    uint32_t valid;            /* +0x0C: 1 once saved */
} z52_shutter_saved_ctrl_t;

/* Imported WAV slot metadata (48 B per slot x 13 slots = 624 B) */
typedef struct z52_shutter_wav_meta {
    uint8_t  present;
    uint8_t  drive;
    uint8_t  reserved[2];
    uint32_t full_crc32;
    uint32_t file_size;
    char     name[24];
    char     short_name[8];
} z52_shutter_wav_meta_t;

/* Complete feature state RAM block (<= 196,608 B / 192 KiB slot) */
typedef struct z52_shutter_sound_ram {
    z52_shutter_sound_state_t state;                                       /* +0x00..+0x2F (48 B) */
    z52_shutter_slot_desc_t   orig_slots[FW_SHUTTER_SLOT_COUNT];           /* +0x30..+0xAF (128 B) */
    z52_shutter_saved_ctrl_t  saved_ctrl;                                  /* +0xB0..+0xBF (16 B) */
    /* Pending/active separation, active identity & on-card config cache (+0xC0..+0xFF, 64 B) */
    uint32_t                  pending_slot;                                /* +0xC0: persisted WAV slot awaiting recovery */
    uint32_t                  rescan_req;                                  /* +0xC4: deferred drive rescan flag */
    int32_t                   last_select_err;                             /* +0xC8: last explicit slot selection error */
    uint32_t                  active_file_size;                            /* +0xCC: verified .ZSM byte length of active slot */
    char                      active_name[24];                             /* +0xD0..+0xE7: active WAV full name isolated from scan */
    uint8_t                   vol_level;                                   /* +0xE8: 0..2 (default 1=Med -> hw 4) */
    uint8_t                   mech_shutter_sound;                          /* +0xE9: 0=OFF (default), 1=ON */
    uint8_t                   cfg_drive;                                   /* +0xEA: card_cfg synced drive ('A'/'B'/'Q'/0) */
    uint8_t                   cfg_pending_mask;                            /* +0xEB: bit0=vol, bit1=mech deferred during recording */
    uint32_t                  cfg_loaded_gen;                              /* +0xEC: bound_mount_gen of synced card_cfg */
    uint32_t                  cfg_sync_div;                                /* +0xF0: retry throttle divider when card unbound */
    uint8_t                   cfg_synced_once;                             /* +0xF4: 1 once initial card_cfg load attempted */
    uint8_t                   cfg_pending_drive;                           /* +0xF5: volume bound to cfg_pending_mask */
    uint8_t                   rear_curtain_saved;                          /* +0xF6: 1 once orig_rear_curtain_id backed up */
    uint8_t                   _pad_cfg_pend;                               /* +0xF7 */
    uint32_t                  cfg_pending_gen;                             /* +0xF8: mount_gen bound to cfg_pending_mask */
    uint32_t                  orig_rear_curtain_id;                        /* +0xFC: saved table_F1F0[0] (default 2) */
    uint8_t                   silent_pcm[Z52_SHUTTER_SILENT_PCM_BYTES];    /* +0x100..+0x13F (64 B, 64B aligned) */
    uint8_t                   custom_pcm[Z52_SHUTTER_PCM_BUF_BYTES];       /* +0x140..+0x2EF3F (192,000 B, 64B aligned) */
    uint32_t                  wav_scanned;                                 /* +0x2EF40 */
    uint32_t                  wav_loaded_slot;                             /* +0x2EF44: slot (4..16) currently in custom_pcm */
    uint32_t                  active_pcm_bytes;                            /* +0x2EF48: active PCM byte length (<= 192,000 B) */
    uint8_t                   managed_drive;                               /* +0x2EF4C */
    uint8_t                   active_drive;                                /* +0x2EF4D */
    uint8_t                   active_has_cid;                              /* +0x2EF4E */
    uint8_t                   recovery_state;                              /* +0x2EF4F: Z52_SHUTTER_REC_* */
    uint32_t                  managed_mount_gen;                           /* +0x2EF50 */
    uint32_t                  active_mount_gen;                            /* +0x2EF54 */
    uint32_t                  active_full_crc;                             /* +0x2EF58 */
    uint8_t                   snor_witness;                                /* +0x2EF5C */
    uint8_t                   _pad_meta[3];                                /* +0x2EF5D..+0x2EF5F */
    uint8_t                   active_cid[16];                              /* +0x2EF60..+0x2EF6F */
    char                      active_short[8];                             /* +0x2EF70..+0x2EF77: active WAV label isolated from scan */
    z52_shutter_wav_meta_t    wav_slots[Z52_SHUTTER_WAV_SLOTS];            /* +0x2EF78: 624 B */
} z52_shutter_sound_ram_t;

_Static_assert(offsetof(z52_shutter_sound_ram_t, state) == 0x00u, "state offset");
_Static_assert(offsetof(z52_shutter_sound_ram_t, orig_slots) == 0x30u, "orig_slots offset");
_Static_assert(offsetof(z52_shutter_sound_ram_t, saved_ctrl) == 0xB0u, "saved_ctrl offset");
_Static_assert(offsetof(z52_shutter_sound_ram_t, pending_slot) == 0xC0u, "pending_slot offset");
_Static_assert(offsetof(z52_shutter_sound_ram_t, silent_pcm) == 0x100u, "silent_pcm must be 64B aligned");
_Static_assert(offsetof(z52_shutter_sound_ram_t, custom_pcm) == 0x140u, "custom_pcm must be 64B aligned");
_Static_assert(sizeof(z52_shutter_sound_ram_t) <= 196608u, "shutter_sound RAM must fit in 196608 B");

#ifdef Z52_RAM_SHUTTER_SOUND_SIZE
_Static_assert(
    sizeof(z52_shutter_sound_ram_t) <= Z52_RAM_SHUTTER_SOUND_SIZE,
    "z52_shutter_sound_ram_t exceeds allocated RAM slot"
);
#endif

static inline volatile z52_shutter_sound_ram_t *z52_shutter_sound_ram(void) {
    return (volatile z52_shutter_sound_ram_t *)(uintptr_t)Z52_RAM_SHUTTER_SOUND_VA;
}

_Static_assert(
    Z52_SHUTTER_WORK_BYTES <= Z52_SD_STAGING_SIZE,
    "Z52_SHUTTER_WORK_BYTES exceeds shared Z52_SD_STAGING_SIZE"
);

static inline volatile z52_shutter_sound_state_t *z52_shutter_sound_state(void) {
    return &z52_shutter_sound_ram()->state;
}

void        z52_shutter_sound_tick(void);
void        z52_shutter_sound_sync_from_persist(void);
uint32_t    z52_shutter_sound_menu_get(void);
void        z52_shutter_sound_menu_open(void);
int         z52_shutter_sound_pick_slot(uint32_t mode);
int         z52_shutter_sound_select_slot(uint32_t row);
uint32_t    z52_shutter_sound_vol_get(void);
int         z52_shutter_sound_vol_set(uint32_t level);
uint32_t    z52_shutter_sound_mech_get(void);
int         z52_shutter_sound_mech_set(uint32_t enabled);
const char *z52_shutter_sound_menu_option_label(uint32_t row);
const char *z52_shutter_sound_menu_short_label(uint32_t idx);
const char *z52_shutter_sound_select_subtitle(uint32_t lang, char *buf, uint32_t cap);
const char *z52_shutter_sound_panel_current_label(uint32_t lang, char *buf, uint32_t cap);

#endif /* Z52_FEAT_SHUTTER_SOUND_H */
