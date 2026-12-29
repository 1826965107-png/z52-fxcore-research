#ifndef Z52_FEAT_PCNNP_AF_H
#define Z52_FEAT_PCNNP_AF_H

#include <stddef.h>
#include <stdint.h>

#include "fw_api.h"
#include "z52_gate.h"
#include "z52_settings.h"
#include "z52_mem.h"
#include "z52_fs.h"
#include "z52_file_browse.h"
#include "z52_view_stack.h"
#include "z52_crc32.h"
#include "z52_rtos.h"
#include "z52_cam_state.h"
#include "pcnnp_validate.h"

#define Z52_PCNNP_MAGIC              0x5A353250u
#define Z52_PCNNP_VERSION            4u

/*
 * SNOR Word 2, bits 3..4. Keep this encoding stable.
 * applied_mode represents the effective XM6 threshold mode only.
 */
#define Z52_PCNNP_MODE_STOCK         0u
#define Z52_PCNNP_MODE_HIGH_SENS     1u
#define Z52_PCNNP_MODE_STRICT        2u
#define Z52_PCNNP_MODE_SD_STOCK      3u

#define Z52_PCNNP_PREPARING          1u
#define Z52_PCNNP_QUEUED             2u
#define Z52_PCNNP_RUNNING            3u
#define Z52_PCNNP_SCAN_WAIT_MS       8000u
#define Z52_PCNNP_CALLS              4u
#define Z52_PCNNP_ROOT_DIR           "Z52\\PCNNP"
#define Z52_PCNNP_REL_PATH_CAP       Z52_FILE_REF_PATH_MAX
#define Z52_PCNNP_NAME_CAP           Z52_FILE_REF_NAME_MAX

int z52_pcnnp_ensure_worker(void);
char z52_pcnnp_patch_drive(uint32_t *generation);
void z52_pcnnp_scan_pending(void);
void z52_pcnnp_notify_and_wait(uint32_t timeout_ms);
uint32_t z52_pcnnp_build_model_path(
    char *out, uint32_t cap, char drive, const char *rel_path);

/* Phase-2 NPU model loading contract: passed to z52_pcnnp_npu_apply_verified()
 * strictly on scan_task after full read-only validation, CRC/padding check,
 * EOF check, and (drive, mount_gen) verification all succeed. */
typedef struct z52_pcnnp_verified_model {
    char drive;
    uint32_t mount_gen;
    uint32_t target_slot;      /* Verified Z5 II ROM slot 0..9 */
    uint32_t is_z8m1;          /* 1 = Z8M1 v1 container, 0 = raw PCNNP v2.01 */
    uint32_t is_stock_match;   /* 1 = byte-identical to stock ROM */
    uint32_t header_end;
    uint32_t payload_bytes;
    uint32_t total_bytes;
    uint32_t payload_crc32;
    const char *path;          /* Pinned "<drive>:\\Z52\\PCNNP\\<name>" */
} z52_pcnnp_verified_model_t;

/* Diagnostic layout v4. The private task stack stays out of PTP snapshots. */
typedef struct z52_pcnnp_af_state {
    uint32_t magic, version, mode, applied_mode;
    uint32_t persist_loaded, xm6_elf_loaded, xm6_backup_ready, xm6_patch_count;
    uint32_t xm6_foreign, pcnnp_load_calls, pcnnp_load_completed, load_step_skips;
    uint32_t xm6_busy, xm6_inflight, xm6_reload_pending, persist_error;
    uint64_t xm6_animal_eff_va, xm6_vehicle_eff_va;
    uint32_t sd_request, sd_finished, sd_busy, sd_slot;
    uint32_t sd_format_mask, sd_crc_mask, sd_reject_mask, last_error;
    uint32_t sd_drive, sd_mount_gen, sd_rec_skips, sd_stock_mask;
    uint32_t sd_slot_bytes[FW_PCNNP_SLOT_COUNT];
    uint8_t sd_slot_err[FW_PCNNP_SLOT_COUNT];
    uint32_t sd_queued_request;
    uint64_t load_frame[Z52_PCNNP_CALLS];
    uint32_t load_step_before[Z52_PCNNP_CALLS];
    z52_rtos_task_t worker;
} z52_pcnnp_af_state_t;

typedef struct z52_pcnnp_ram {
    z52_pcnnp_af_state_t state;
    _Alignas(64) uint8_t header[Z52_PCNNP_HEADER_BYTES];
    _Alignas(64) uint8_t chunk[Z52_PCNNP_CHUNK_BYTES];
    _Alignas(64) uint8_t stack[4096];
    _Alignas(64) char selected_rel_path[Z52_PCNNP_REL_PATH_CAP];
    _Alignas(64) char selected_short_rel[Z52_PCNNP_REL_PATH_CAP];
    _Alignas(64) char selected_name[Z52_PCNNP_NAME_CAP];
} z52_pcnnp_ram_t;

#include "z52_ram_slots.h"
#if !defined(Z52_RAM_PCNNP_AF_VA) || !defined(Z52_RAM_PCNNP_AF_SIZE)
#error "PCNNP feature requires a planned RAM slot"
#endif
_Static_assert(sizeof(z52_pcnnp_ram_t) <= Z52_RAM_PCNNP_AF_SIZE, "PCNNP RAM budget");
_Static_assert(_Alignof(z52_pcnnp_ram_t) == 64, "PCNNP I/O alignment");
_Static_assert(offsetof(z52_pcnnp_af_state_t, sd_slot_bytes) == 128 &&
               offsetof(z52_pcnnp_af_state_t, sd_slot_err) == 168 &&
               offsetof(z52_pcnnp_af_state_t, load_frame) == 184 &&
               sizeof(z52_pcnnp_af_state_t) == 240, "pcnnp-status offsets");

static inline z52_pcnnp_ram_t *z52_pcnnp_ram(void) {
    return (z52_pcnnp_ram_t *)(uintptr_t)Z52_RAM_PCNNP_AF_VA;
}

static inline volatile z52_pcnnp_af_state_t *z52_pcnnp_af_state(void) {
    return &z52_pcnnp_ram()->state;
}

const char *z52_pcnnp_short_label(uint32_t idx);

uint32_t z52_pcnnp_apply_xm6_tables(
    volatile z52_pcnnp_af_state_t *st, uint32_t mode);

/* Phase-2 NPU model loading hooks (Phase 1: strictly read-only no-ops). */
uint32_t z52_pcnnp_npu_apply_verified(const z52_pcnnp_verified_model_t *verified);
void z52_pcnnp_npu_restore_stock(void);

void z52_pcnnp_init(void);
void z52_pcnnp_tick(void);
uint32_t z52_pcnnp_menu_get(void);
uint32_t z52_pcnnp_sens_get(void);
int z52_pcnnp_sens_set(uint32_t step);

/* SD model declarative FilePicker subpage callbacks (PanelWidget row 1). */
const char *z52_pcnnp_model_row_value(uint32_t lang, char *buf, uint32_t cap);
z52_view_result_t z52_pcnnp_model_on_pick(
    uint32_t idx, const z52_file_ref_t *ref, const void *user_ctx);

void z52_pcnnp_load_before(uint64_t *regs);
void z52_pcnnp_load_after(uint64_t *regs);
void z52_pcnnp_xm6_elf_before(uint64_t *regs);
void z52_pcnnp_xm6_elf_after(uint64_t *regs);

#endif /* Z52_FEAT_PCNNP_AF_H */
