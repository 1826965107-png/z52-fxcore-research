#ifndef Z52_FEAT_SAFE_WIPE_H
#define Z52_FEAT_SAFE_WIPE_H

#include <stddef.h>
#include <stdint.h>

#include "fw_api.h"
#include "z52_cam_state.h"
#include "z52_fs.h"
#include "z52_mem.h"
#include "z52_rtos.h"

/*
 * Selective "安全清卡" / Safe card wipe.
 *
 * Scope is deliberately narrow: only recognized photo/video files below
 * A:\DCIM or B:\DCIM are unlinked. Nothing outside DCIM is traversed, opened
 * for write, renamed, or removed. In particular Z52\ (WL.PATCH, CFG*, LIB,
 * PCNNP*), IMPORT\ and all non-media files inside DCIM are untouched.
 *
 * Cleanup runs on a private low-priority worker. UI callbacks only publish
 * a request and read summaries. A completed wipe requires a camera restart
 * before stock playback/capture uses the card again.
 */

#define Z52_SAFE_WIPE_MAGIC          0x5A355357u /* "Z5SW" */
#define Z52_SAFE_WIPE_VERSION        8u
#define Z52_SAFE_WIPE_DRIVES         2u
#define Z52_SAFE_WIPE_MAX_DEPTH      8u
#define Z52_SAFE_WIPE_NAME_CAP       64u
#define Z52_SAFE_WIPE_PATH_CAP       136u
#define Z52_SAFE_WIPE_LIST_BYTES     (384u * 1024u)
#define Z52_SAFE_WIPE_STACK_BYTES    8192u
#define Z52_SAFE_WIPE_UI_SCAN_MS     2500u
#define Z52_SAFE_WIPE_UI_CLEAR_MS    500u

/* Per-volume scan summary states. */
#define Z52_SAFE_WIPE_ST_UNSCANNED   0u
#define Z52_SAFE_WIPE_ST_OK          1u
#define Z52_SAFE_WIPE_ST_UNMOUNTED   2u
#define Z52_SAFE_WIPE_ST_ERROR       3u

/* Internal worker result codes. */
#define Z52_SAFE_WIPE_OK             0u
#define Z52_SAFE_WIPE_ERR_BUSY       1u
#define Z52_SAFE_WIPE_ERR_ARG        2u
#define Z52_SAFE_WIPE_ERR_IO         3u
#define Z52_SAFE_WIPE_ERR_CHANGED    4u
#define Z52_SAFE_WIPE_ERR_UNLINK     5u
#define Z52_SAFE_WIPE_ERR_RECORDING  6u
#define Z52_SAFE_WIPE_ERR_TASK       7u
#define Z52_SAFE_WIPE_ERR_PARTIAL    8u
#define Z52_SAFE_WIPE_ERR_LEFT_MENU  9u
#define Z52_SAFE_WIPE_ERR_STALE      10u

#define Z52_SAFE_WIPE_ERR_LIMIT      11u

#define Z52_SAFE_WIPE_OP_NONE        0u
#define Z52_SAFE_WIPE_OP_SCAN_BOTH   1u
#define Z52_SAFE_WIPE_OP_CLEAR_ONE   2u

typedef struct z52_safe_wipe_summary {
    uint32_t state;
    uint32_t mount_gen;
    uint32_t files;
    uint32_t partial;
    uint64_t bytes;
    uint32_t last_deleted;
    uint32_t last_err;
    uint64_t last_bytes;
} z52_safe_wipe_summary_t;

/* Serialized records: size (8 LE), attribute (1), absolute ASCII path + NUL.
 * Used length belongs to a single scan and is never extended during clear.
 * cid/cid_valid/pad are reserved legacy layout fields; clear v8 does not read
 * or populate the CID and relies on the Loader mount generation instead. */
typedef struct sw_list {
    uint64_t page;
    uint32_t used;
    uint8_t cid[16];
    uint8_t cid_valid;
    uint8_t pad[3];
    uint8_t records[Z52_SAFE_WIPE_LIST_BYTES];
} sw_list_t;

typedef struct z52_safe_wipe_cb_ctx {
    uint32_t partial, skip_dirs, got_name, error;
    uint32_t total_files, offset, phase;
    uint64_t total_bytes;
    sw_list_t *list;
    char dir[Z52_SAFE_WIPE_PATH_CAP];
    char child[Z52_SAFE_WIPE_NAME_CAP];
} z52_safe_wipe_cb_ctx_t;

/* Diagnostic/progress state is private just like pcnnp_af's RAM slot. */
typedef struct z52_safe_wipe_state {
    uint32_t magic;
    uint32_t version;
    z52_rtos_task_t worker;
    uint32_t busy;
    uint32_t page_exit;       /* cleared on clear start; set only by real panel on_exit */
    uint32_t op;
    uint32_t target_idx;
    uint32_t target_gen;
    uint32_t progress_total;
    uint32_t progress_done;
    uint64_t progress_bytes;
    z52_safe_wipe_summary_t summary[Z52_SAFE_WIPE_DRIVES];
} z52_safe_wipe_state_t;

typedef struct z52_safe_wipe_ram {
    z52_safe_wipe_state_t state;
    uint64_t request_page;
    z52_safe_wipe_cb_ctx_t cb;
    sw_list_t lists[Z52_SAFE_WIPE_DRIVES];
    _Alignas(64) uint8_t stack[Z52_SAFE_WIPE_STACK_BYTES];
} z52_safe_wipe_ram_t;

#include "z52_ram_slots.h"
#if !defined(Z52_RAM_SAFE_WIPE_VA) || !defined(Z52_RAM_SAFE_WIPE_SIZE)
#error "Safe wipe feature requires a planned RAM slot"
#endif
_Static_assert(sizeof(z52_safe_wipe_ram_t) <= Z52_RAM_SAFE_WIPE_SIZE,
               "safe_wipe RAM budget exceeded");
_Static_assert(_Alignof(z52_safe_wipe_ram_t) == 64,
               "safe_wipe RAM must be 64-byte aligned");

static inline z52_safe_wipe_ram_t *z52_safe_wipe_ram(void) {
    return (z52_safe_wipe_ram_t *)(uintptr_t)Z52_RAM_SAFE_WIPE_VA;
}

/* Feature lifecycle / core worker interface. */
uint64_t z52_safe_wipe_page(void);
int z52_safe_wipe_current(uint32_t idx);
void z52_safe_wipe_init(void);
void z52_safe_wipe_menu_exit(void);
void z52_safe_wipe_service_once(void);
int z52_safe_wipe_start_scan(void);
int z52_safe_wipe_start_clear(uint32_t idx);
int z52_safe_wipe_can_clear(uint32_t idx);
uint8_t z52_safe_wipe_is_busy(void);
z52_safe_wipe_summary_t *z52_safe_wipe_summary(uint32_t idx);

#endif /* Z52_FEAT_SAFE_WIPE_H */
