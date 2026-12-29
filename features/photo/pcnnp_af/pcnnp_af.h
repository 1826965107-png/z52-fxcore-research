#ifndef Z52_FEAT_PCNNP_AF_H
#define Z52_FEAT_PCNNP_AF_H

#include <stddef.h>
#include <stdint.h>

#include "fw_api.h"
#include "z52_gate.h"
#include "z52_mem.h"
#include "z52_fs.h"
#include "z52_file_browse.h"
#include "z52_view_stack.h"
#include "z52_widgets.h"
#include "z52_crc32.h"
#include "z52_rtos.h"
#include "z52_cam_state.h"
#include "z52_staging_pool.h"
#include "pcnnp_cfg.h"
#include "pcnnp_validate.h"

#define Z52_PCNNP_MAGIC              0x5A353250u
#define Z52_PCNNP_VERSION            5u

/*
 * Persisted in SD dual-copy Z52\LIB\PCNNP{0,1}.BIN (0 bit SNOR).
 * applied_mode represents the effective XM6 threshold mode only.
 */
#define Z52_PCNNP_MODE_STOCK         0u
#define Z52_PCNNP_MODE_HIGH_SENS     1u
#define Z52_PCNNP_MODE_STRICT        2u
#define Z52_PCNNP_MODE_SD_STOCK      3u

/* Boot / warm-wakeup async restore states */
#define Z52_PCNNP_RESTORE_IDLE       0u
#define Z52_PCNNP_RESTORE_PENDING    1u
#define Z52_PCNNP_RESTORE_RUNNING    2u
#define Z52_PCNNP_RESTORE_DONE       3u
#define Z52_PCNNP_RESTORE_MAX_TRIES  5u

/* Per-slot boot restore skip reasons (shown in Model Slots subpage) */
#define Z52_PCNNP_RERR_NONE          0u
#define Z52_PCNNP_RERR_NO_CARD       1u
#define Z52_PCNNP_RERR_CID_MISMATCH  2u
#define Z52_PCNNP_RERR_NOT_FOUND     3u
#define Z52_PCNNP_RERR_MODIFIED      4u
#define Z52_PCNNP_RERR_INVALID       5u

#define Z52_PCNNP_PREPARING          1u
#define Z52_PCNNP_QUEUED             2u
#define Z52_PCNNP_RUNNING            3u
#define Z52_PCNNP_SCAN_WAIT_MS       8000u
#define Z52_PCNNP_CALLS              4u
#define Z52_PCNNP_ROOT_DIR           "IMPORT\\PCNNP"
#define Z52_PCNNP_REL_PATH_CAP       Z52_FILE_REF_PATH_MAX
#define Z52_PCNNP_NAME_CAP           Z52_FILE_REF_NAME_MAX
#define Z52_PCNNP_SLOT_NAME_CAP      24u
#define Z52_PCNNP_ALL_SLOTS_MASK     ((1u << FW_PCNNP_SLOT_COUNT) - 1u)

/* IPU gate_word bit encoding & drain parameters. */
#define Z52_IPU_GATE_CLOSED          (1u << 31)
#define Z52_IPU_GATE_RETIRED         (1u << 30)
#define Z52_IPU_GATE_COUNT_MASK      0x3FFFFFFFu
#define Z52_IPU_GATE_MAX_RES         768u
#define Z52_IPU_GATE_CAS_RETRIES     32u
#define Z52_IPU_DRAIN_MAX_TICKS      120u
#define Z52_IPU_DRAIN_MAX_US         120000u
#define Z52_IPU_PENDING_WAIT_TICKS   12u

#define Z52_IPU_STATE_OPEN           0u
#define Z52_IPU_STATE_DRAINING       1u
#define Z52_IPU_STATE_CLOSED_IDLE    2u
#define Z52_IPU_STATE_WRITING        3u
#define Z52_IPU_STATE_RESTORING      4u
#define Z52_IPU_STATE_FAULT_ISOLATED 5u

int z52_pcnnp_ensure_worker(void);
void z52_pcnnp_scan_pending(void);
void z52_pcnnp_notify_and_wait(uint32_t timeout_ms);
void z52_pcnnp_notify_cfg_wait(uint32_t prev_flush_gen, uint32_t timeout_ms);
uint32_t z52_pcnnp_build_model_path(
    char *out, uint32_t cap, char drive, const char *rel_path);

/* Phase-2 NPU model loading contract: passed to z52_pcnnp_npu_apply_verified()
 * strictly on scan_task after single-pass read-only staging, CRC/padding/EOF
 * verification, and (drive, mount_gen) checks all succeed. */
typedef struct z52_pcnnp_verified_model {
    char drive;
    uint32_t mount_gen;
    uint32_t target_slot;      /* Verified Z5 II ROM slot 0..9 */
    uint32_t is_z8m1;          /* 1 = Z8M1 v1 container, 0 = raw PCNNP v2.01 */
    uint32_t header_end;
    uint32_t payload_bytes;
    uint32_t payload_crc32;
    uint32_t request;          /* Monotonic sd_request for cancellation checks */
    const uint8_t *staged_payload; /* Owned staging pool pointer [0..payload_bytes) */
    const char *disp_name;     /* Display filename stem source (published before live_mask) */
} z52_pcnnp_verified_model_t;

/* Phase-2 IPU admission gate, quiesce telemetry & live NPU transaction state. */
typedef struct z52_pcnnp_ipu_gate {
    uint32_t gate_word;        /* bit31=CLOSED, bit30=RETIRED, low=active reservations */
    uint32_t service_active;   /* active calls inside stock ipu_service (0x40C9A300) */
    uint32_t service_hooked;   /* 1 once [0x0A02FBAA58] wrapped via CAS */
    uint32_t gate_state;       /* Z52_IPU_STATE_* */
    uint32_t observer_gap;     /* 1 = accounting lost / reset observed; retires open gate */
    uint32_t seq;              /* even when idle, odd during counter update */
    uint32_t pending_mask;     /* 16-bit mask of in-flight IPU service nodes */
    uint32_t submits;
    uint32_t completes;
    uint32_t inflight_peak;
    uint32_t blocked_submits;
    uint32_t resets;
    uint32_t dma_hits;         /* stock DMA writes targeting NPU model pool */
    uint32_t baseline_dma;     /* dma_hits latched at first live commit */
    uint32_t baseline_reset;   /* resets latched at first live commit */
    uint32_t quiesce_waits;
    uint32_t quiet_diag;       /* 32-bit quiet_check() bitmap on IPU_BUSY / FAULT */
    uint32_t live_mask;        /* 10-bit mask of slots currently holding custom NPU weights */
    uint32_t live_gen;         /* bumped on every NPU commit or rollback */
    uint32_t commit_count;
    uint32_t rollback_count;
    uint32_t rollback_pending; /* 1 = conservative ROM rollback requested */
    uint32_t rollback_reason;  /* Z52_PCNNP_ERR_* that triggered rollback */
    uint32_t fault_isolated;   /* 1 = unrecoverable fault; blocks further NPU writes */
    uint32_t last_gate_us;
    uint32_t max_gate_us;
    uint32_t last_copy_us;
    uint32_t last_fail_offset; /* UINT32_MAX when no byte/halfword mismatch */
    uint32_t service_calls;    /* Monotonic invocations of wrapped ipu_service */
    uint32_t live_crc32[FW_PCNNP_SLOT_COUNT];
    uint32_t rom_crc32[FW_PCNNP_SLOT_COUNT];
    uint32_t reserved_pad;     /* Keeps complete_frame[] 8-byte aligned without implicit pad */
    uint64_t complete_frame[Z52_PCNNP_CALLS];
    uint64_t complete_svc[Z52_PCNNP_CALLS];
} z52_pcnnp_ipu_gate_t;

/* Diagnostic layout v5. The private task stack stays out of PTP snapshots. */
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
    z52_pcnnp_ipu_gate_t ipu;
} z52_pcnnp_af_state_t;

typedef struct z52_pcnnp_ram {
    z52_pcnnp_af_state_t state;
    _Alignas(64) uint8_t header[Z52_PCNNP_HEADER_BYTES];
    _Alignas(64) uint8_t probe_hdr[Z52_PCNNP_HEADER_BYTES];
    _Alignas(64) uint8_t chunk[Z52_PCNNP_CHUNK_BYTES];
    _Alignas(64) uint8_t stack[4096];
    _Alignas(64) char selected_rel_path[Z52_PCNNP_REL_PATH_CAP];
    _Alignas(64) char selected_short_rel[Z52_PCNNP_REL_PATH_CAP];
    _Alignas(64) char selected_name[Z52_PCNNP_NAME_CAP];
    uint64_t slot_vol[FW_PCNNP_SLOT_COUNT]; /* low32=mount_gen, bits32..39=drive (atomic STLR/LDAR) */
    char slot_name[FW_PCNNP_SLOT_COUNT][Z52_PCNNP_SLOT_NAME_CAP];
    uint32_t rollback_slot_mask;
    char short_label_buf[16];
    /* Zero-SNOR SD dual-copy config summary & boot/warm-wakeup async restore state */
    uint32_t saved_mask;
    uint32_t pending_clear_mask;
    uint32_t persist_lost_mask;
    uint32_t cfg_flush_gen;
    uint32_t cfg_bound_gen;
    uint32_t user_mode_edit;   /* atomic (gen << 8) | mode: 0 => no menu edit yet */
    uint32_t synced_mode_gen;  /* last user_mode_edit gen flushed to SD */
    uint32_t user_auto_edit;   /* atomic (gen << 8) | auto_load: 0 => no menu edit yet */
    uint32_t synced_auto_gen;  /* last user_auto_edit gen flushed to SD */
    uint8_t  cfg_loaded;
    uint8_t  cfg_dirty;
    uint8_t  auto_load_en;
    uint8_t  boot_restore_state;
    uint8_t  boot_restore_tries;
    uint8_t  boot_ready_ticks;
    uint8_t  boot_restore_backoff;
    uint8_t  cfg_retry_backoff;
    char     cfg_bound_drive;
    uint8_t  restore_slot_err[FW_PCNNP_SLOT_COUNT];
} z52_pcnnp_ram_t;

static inline uint32_t z52_pcnnp_add64(uint64_t a, uint64_t b, uint64_t *out) {
    if (b > UINT64_MAX - a) return 0u;
    *out = a + b;
    return 1u;
}

static inline uint64_t z52_pcnnp_pack_vol(char drive, uint32_t mount_gen) {
    return (((uint64_t)(uint8_t)drive) << 32u) | (uint64_t)mount_gen;
}

#include "z52_ram_slots.h"
#if !defined(Z52_RAM_PCNNP_AF_VA) || !defined(Z52_RAM_PCNNP_AF_SIZE)
#error "PCNNP feature requires a planned RAM slot"
#endif
_Static_assert(sizeof(z52_pcnnp_ram_t) <= Z52_RAM_PCNNP_AF_SIZE, "PCNNP RAM budget");
_Static_assert(_Alignof(z52_pcnnp_ram_t) == 64, "PCNNP I/O alignment");
_Static_assert(offsetof(z52_pcnnp_af_state_t, sd_slot_bytes) == 128 &&
               offsetof(z52_pcnnp_af_state_t, sd_slot_err) == 168 &&
               offsetof(z52_pcnnp_af_state_t, load_frame) == 184 &&
               offsetof(z52_pcnnp_af_state_t, ipu) == 240, "pcnnp-status v5 offsets");
_Static_assert(offsetof(z52_pcnnp_ipu_gate_t, gate_word) == 0 &&
               offsetof(z52_pcnnp_ipu_gate_t, live_mask) == 68 &&
               offsetof(z52_pcnnp_ipu_gate_t, last_fail_offset) == 108 &&
               offsetof(z52_pcnnp_ipu_gate_t, service_calls) == 112 &&
               offsetof(z52_pcnnp_ipu_gate_t, live_crc32) == 116 &&
               offsetof(z52_pcnnp_ipu_gate_t, rom_crc32) == 156 &&
               offsetof(z52_pcnnp_ipu_gate_t, complete_frame) == 200,
               "pcnnp-status v5 ipu_gate offsets");

static inline z52_pcnnp_ram_t *z52_pcnnp_ram(void) {
    return (z52_pcnnp_ram_t *)(uintptr_t)Z52_RAM_PCNNP_AF_VA;
}

static inline volatile z52_pcnnp_af_state_t *z52_pcnnp_af_state(void) {
    return &z52_pcnnp_ram()->state;
}

/* Internal module boundaries across pcnnp_{af,xm6,npu,menu}.c */
void z52_pcnnp_init_if_needed(volatile z52_pcnnp_af_state_t *st);
uint32_t z52_pcnnp_effective_xm6_mode(uint32_t mode);
uint32_t z52_pcnnp_selected_mode(volatile z52_pcnnp_af_state_t *st);
uint32_t z52_pcnnp_scan_error(uint32_t request);
uint64_t z52_pcnnp_rom_slot(uint32_t slot, uint32_t *cap);
void z52_pcnnp_clear_slot_meta(z52_pcnnp_ram_t *ram, uint32_t slot);
void z52_pcnnp_publish_slot_meta(
    z52_pcnnp_ram_t *ram, uint32_t slot, char drive, uint32_t mount_gen, const char *disp_name);
int z52_pcnnp_probe_live_overwrite_slot(
    volatile z52_pcnnp_af_state_t *st, const z52_file_ref_t *ref, uint32_t *out_slot);
int z52_pcnnp_restore_slots_request(
    volatile z52_pcnnp_af_state_t *st, z52_pcnnp_ram_t *ram, uint32_t slot_mask);
uint32_t z52_pcnnp_request_file_scan_ref(
    volatile z52_pcnnp_af_state_t *st, const z52_file_ref_t *ref);

const char *z52_pcnnp_short_label(uint32_t idx);

uint32_t z52_pcnnp_apply_xm6_tables(
    volatile z52_pcnnp_af_state_t *st, uint32_t mode);

/* Phase-2 IPU admission gate & quiesce engine (pcnnp_ipu_gate.c). */
int z52_pcnnp_ipu_try_hook_service(volatile z52_pcnnp_af_state_t *st);
void z52_pcnnp_ipu_service_enter(volatile z52_pcnnp_af_state_t *st);
void z52_pcnnp_ipu_service_exit(volatile z52_pcnnp_af_state_t *st);
int z52_pcnnp_ipu_boot_ready(void);
int z52_pcnnp_ipu_healthy(volatile z52_pcnnp_af_state_t *st);
uint32_t z52_pcnnp_ipu_quiet_check(
    volatile z52_pcnnp_af_state_t *st, uint32_t seq, uint32_t svc_calls, uint32_t *drv_free_out);
int z52_pcnnp_ipu_quiet(volatile z52_pcnnp_af_state_t *st, uint32_t seq, uint32_t svc_calls);
uint32_t z52_pcnnp_ipu_drain(
    volatile z52_pcnnp_af_state_t *st, int allow_media_absent,
    char drive, uint32_t mount_gen, uint64_t *out_start_us);
void z52_pcnnp_ipu_reopen(volatile z52_pcnnp_af_state_t *st, uint64_t start_us);
void z52_pcnnp_ipu_isolate(volatile z52_pcnnp_af_state_t *st, uint32_t err);
void z52_pcnnp_ipu_retire_if_gapped(volatile z52_pcnnp_af_state_t *st);

/* Phase-2 NPU model loading & conservative ROM rollback hooks. */
uint32_t z52_pcnnp_npu_apply_verified(const z52_pcnnp_verified_model_t *verified);
uint32_t z52_pcnnp_npu_restore_slots(uint32_t slot_mask);
uint32_t z52_pcnnp_npu_restore_stock(void);

void z52_pcnnp_init(void);
void z52_pcnnp_tick(void);
uint32_t z52_pcnnp_menu_get(void);
uint32_t z52_pcnnp_sens_get(void);
int z52_pcnnp_sens_set(uint32_t step);
uint32_t z52_pcnnp_auto_load_get(void);
int z52_pcnnp_auto_load_set(uint32_t val);

/* SD model declarative FilePicker & Plan-B per-slot UI callbacks. */
const char *z52_pcnnp_model_row_value(uint32_t lang, char *buf, uint32_t cap);
z52_view_result_t z52_pcnnp_model_on_pick(
    uint32_t idx, const z52_file_ref_t *ref, const void *user_ctx);
const char *z52_pcnnp_error_detail(uint32_t lang, char *buf, uint32_t cap);
const char *z52_pcnnp_slots_summary(uint32_t lang, char *buf, uint32_t cap);
uint8_t z52_pcnnp_has_live(void);
uint8_t z52_pcnnp_is_busy(void);
const char *z52_pcnnp_restore_all_value(uint32_t lang, char *buf, uint32_t cap);
int z52_pcnnp_restore_all_action(void);

#define Z52_PCNNP_DECL_SLOT_UI(s) \
    uint8_t z52_pcnnp_slot_is_stock_##s(void); \
    const char *z52_pcnnp_slot_value_##s(uint32_t lang, char *buf, uint32_t cap); \
    int z52_pcnnp_slot_restore_##s(void)

Z52_PCNNP_DECL_SLOT_UI(0);
Z52_PCNNP_DECL_SLOT_UI(1);
Z52_PCNNP_DECL_SLOT_UI(2);
Z52_PCNNP_DECL_SLOT_UI(3);
Z52_PCNNP_DECL_SLOT_UI(4);
Z52_PCNNP_DECL_SLOT_UI(5);
Z52_PCNNP_DECL_SLOT_UI(6);
Z52_PCNNP_DECL_SLOT_UI(7);
Z52_PCNNP_DECL_SLOT_UI(8);
Z52_PCNNP_DECL_SLOT_UI(9);

/* Slots 78..87 hook callbacks. */
void z52_pcnnp_load_before(uint64_t *regs);
void z52_pcnnp_load_after(uint64_t *regs);
void z52_pcnnp_xm6_elf_before(uint64_t *regs);
void z52_pcnnp_xm6_elf_after(uint64_t *regs);
void z52_pcnnp_ipu_ready_acq_after(uint64_t *regs);
void z52_pcnnp_ipu_ready_probe_after(uint64_t *regs);
void z52_pcnnp_ipu_take_after(uint64_t *regs);
void z52_pcnnp_ipu_post_after(uint64_t *regs);
void z52_pcnnp_ipu_submit_after(uint64_t *regs);
void z52_pcnnp_ipu_complete_before(uint64_t *regs);
void z52_pcnnp_ipu_complete_after(uint64_t *regs);
void z52_pcnnp_ipu_reset_before(uint64_t *regs);
void z52_pcnnp_dma_obs_before(uint64_t *regs);

#ifdef Z52_PCNNP_HOST_SIM
/* Host test seams for simulating hardware queues, NC DRAM slots, CID & SD cfg I/O. */
uint32_t z52_pcnnp_host_queues_diag(uint32_t *drv_free_out);
uint64_t z52_pcnnp_host_npu_slot_dst(uint32_t slot, uint32_t *out_cap, uint64_t *out_rom_va);
void z52_pcnnp_host_after_nc_write(uint32_t slot, uint8_t *nc_body, uint32_t len, int is_rollback);
const z52_pcnnp_cfg_io_t *z52_pcnnp_host_cfg_io(void);
int z52_pcnnp_host_read_cid(char drive, uint8_t out_cid[16]);
#endif

#endif /* Z52_FEAT_PCNNP_AF_H */
