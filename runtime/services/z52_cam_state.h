#ifndef Z52_CAM_STATE_H
#define Z52_CAM_STATE_H

#include <stdint.h>

#include "fw_api.h"

/*
 * Cross-Platform Camera Runtime State Queries (Layer 2 pure header, ZERO writable state).
 *
 * Centralizes read-only queries for shoot mode, display/LiveView state, movie recording,
 * HSFC+ IMB layout state, HDR display flag, and silent shooting mode.
 *
 * NOTE: runtime/services/z52_fs.h preserves z52_fs_is_recording_active() untouched
 * because frozen resident runtime/services/z52_fs.c depends on it.
 */

#ifdef Z52_CAM_STATE_HOST_HOOKS
extern uint32_t z52_cam_host_shoot_mode(void);
extern uint32_t z52_cam_host_disp_state(void);
extern int      z52_cam_host_is_recording(void);
extern int      z52_cam_host_is_hsfc_active(void);
extern int      z52_cam_host_is_hdr_disp(void);
extern int      z52_cam_host_is_silent_mode(void);
extern int      z52_cam_host_is_audio_busy(void);
extern int      z52_cam_host_is_electronic_shutter(void);
#endif

static inline uint32_t z52_cam_shoot_mode(void) {
#ifdef Z52_CAM_STATE_HOST_HOOKS
    return z52_cam_host_shoot_mode();
#elif defined(FW_SHOOT_MODE_VA)
    return *(const volatile uint32_t *)(uintptr_t)FW_SHOOT_MODE_VA;
#else
    return 0u;
#endif
}

static inline int z52_cam_is_photo_mode(void) {
    return (z52_cam_shoot_mode() == 0u) ? 1 : 0;
}

static inline int z52_cam_is_video_mode(void) {
    return (z52_cam_shoot_mode() == 1u) ? 1 : 0;
}

static inline uint32_t z52_cam_disp_state(void) {
#ifdef Z52_CAM_STATE_HOST_HOOKS
    return z52_cam_host_disp_state();
#elif defined(FW_DISP_VA_STATE_VA)
    return *(const volatile uint32_t *)(uintptr_t)FW_DISP_VA_STATE_VA;
#else
    return 0u;
#endif
}

static inline int z52_cam_is_lv_visible(void) {
    return (z52_cam_disp_state() <= 1u) ? 1 : 0;
}

static inline int z52_cam_is_menu_or_pb(void) {
    uint32_t d = z52_cam_disp_state();
    return (d == 2u || d == 3u) ? 1 : 0;
}

/* Return 1 iff camera is in Playback mode (LV_MODE == 11) or active MoviePlay
 * (including Live Photo borrowed-shell playback). LiveView pixel effects
 * (Video 3D LUT, False Color, Photo Mist/Grain) must bypass playback frames
 * even when MoviePlay submits 8-bit NV12 frames with disp_state <= 1. */
static inline int z52_cam_is_playback_active(void) {
#ifdef Z52_CAM_STATE_HOST_HOOKS
    return 0;
#elif defined(__aarch64__) && defined(FW_CAM_MOVIEPLAY_ACTIVE_VA) && defined(FW_CAM_LV_MODE_VA)
    if (*(const volatile uint8_t *)(uintptr_t)FW_CAM_MOVIEPLAY_ACTIVE_VA != 0u) {
        return 1;
    }
    if (*(const volatile uint32_t *)(uintptr_t)FW_CAM_LV_MODE_VA == FW_CAM_LV_MODE_PLAYBACK) {
        return 1;
    }
    return 0;
#elif defined(Z52_CAM_STATE_TEST_PB_VA)
    return (*(const volatile uint32_t *)(uintptr_t)Z52_CAM_STATE_TEST_PB_VA != 0u) ? 1 : 0;
#else
    return 0;
#endif
}

/* Return 1 iff native MoviePlay session is actively running (FW_CAM_MOVIEPLAY_ACTIVE_VA != 0). */
static inline int z52_cam_is_movieplay_active(void) {
#ifdef Z52_CAM_STATE_HOST_HOOKS
    return 0;
#elif defined(__aarch64__) && defined(FW_CAM_MOVIEPLAY_ACTIVE_VA)
    return (*(const volatile uint8_t *)(uintptr_t)FW_CAM_MOVIEPLAY_ACTIVE_VA != 0u) ? 1 : 0;
#elif defined(Z52_CAM_STATE_TEST_MP_VA)
    return (*(const volatile uint32_t *)(uintptr_t)Z52_CAM_STATE_TEST_MP_VA != 0u) ? 1 : 0;
#else
    return 0;
#endif
}

static inline int z52_cam_is_recording(void) {
#ifdef Z52_CAM_STATE_HOST_HOOKS
    return z52_cam_host_is_recording();
#elif defined(FW_MOVIE_REC_STATE_VA)
    return (*(const volatile uint32_t *)(uintptr_t)FW_MOVIE_REC_STATE_VA >= 2u) ? 1 : 0;
#else
    return 0;
#endif
}

static inline int z52_cam_is_still_be_active(void) {
#ifdef Z52_CAM_STATE_HOST_HOOKS
    return 0;
#elif defined(FW_STILL_BE_ACTIVE_CNT_VA)
    return (*(const volatile uint32_t *)(uintptr_t)FW_STILL_BE_ACTIVE_CNT_VA != 0u) ? 1 : 0;
#else
    return 0;
#endif
}

static inline int z52_cam_is_hsfc_active(void) {
#ifdef Z52_CAM_STATE_HOST_HOOKS
    return z52_cam_host_is_hsfc_active();
#elif defined(FW_STILL_IMB_LAYOUT_SEL_VA) && defined(FW_IMB_LAYOUT_HSFC)
    return (*(const volatile uint32_t *)(uintptr_t)FW_STILL_IMB_LAYOUT_SEL_VA == FW_IMB_LAYOUT_HSFC) ? 1 : 0;
#else
    return 0;
#endif
}

static inline int z52_cam_is_hdr_disp(void) {
#ifdef Z52_CAM_STATE_HOST_HOOKS
    return z52_cam_host_is_hdr_disp();
#elif defined(FW_DISP_VA_HDR_VA)
    return (*(const volatile uint8_t *)(uintptr_t)FW_DISP_VA_HDR_VA != 0u) ? 1 : 0;
#else
    return 0;
#endif
}

static inline int z52_cam_is_silent_mode(void) {
#ifdef Z52_CAM_STATE_HOST_HOOKS
    return z52_cam_host_is_silent_mode();
#elif defined(FW_SILENT_MODE_VA)
    return (*(const volatile uint32_t *)(uintptr_t)FW_SILENT_MODE_VA == 1u) ? 1 : 0;
#else
    return 0;
#endif
}

/* Return 1 iff stock AUDIOAPL service is in states {0, 4, 5} (capturing/busy).
 * Matches Audio Manager 0x40E31188 bitmask 0x31 which rejects electronic shutter
 * playback with event 0x04102004 (deadlocking SHTSND if triggered while busy). */
static inline int z52_cam_is_audio_busy(void) {
#ifdef Z52_CAM_STATE_HOST_HOOKS
    return z52_cam_host_is_audio_busy();
#elif defined(FW_AUDIO_SERVICE_STATE_VA)
    uint32_t s = *(const volatile uint32_t *)(uintptr_t)FW_AUDIO_SERVICE_STATE_VA;
    return (s <= 5u && (((1u << s) & 0x31u) != 0u)) ? 1 : 0;
#else
    return 0;
#endif
}

/* Return 1 iff current effective shutter type (prop 0x20E6) is Electronic Shutter (2).
 * Mechanical (0) and Electronic Front-Curtain (1) both return 0. */
static inline int z52_cam_is_electronic_shutter(void) {
#ifdef Z52_CAM_STATE_HOST_HOOKS
    return z52_cam_host_is_electronic_shutter();
#elif defined(FW_EFF_SHUTTER_TYPE_VA)
    return (*(const volatile uint32_t *)(uintptr_t)FW_EFF_SHUTTER_TYPE_VA == 2u) ? 1 : 0;
#else
    return 1;
#endif
}

#endif /* Z52_CAM_STATE_H */
