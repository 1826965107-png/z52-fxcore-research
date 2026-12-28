#ifndef Z52_PTP_ADDRS_H
#define Z52_PTP_ADDRS_H

#include <stdint.h>
#include "z52_memory_map_gen.h"
#include "z52_fw_addrs_gen.h"

/*
 * Layer-1 verified Nikon Z5 II (C1.20) USB/PTP & RTOS Task addresses.
 *
 * Disassembly-verified against stock eg2270_0120i0.bi.
 * Used exclusively by `--profile debug` features (`features/debug/ptp_debug/`).
 */

/* ---- Stock PTP runtime globals ---- */
#define FW_PTP_SESSION_VA         0x0A04A1C03CULL /* u32 current PTP session_id (0 = closed) */
#define FW_PTP_LAST_DESC_VA       0x0A04A1C0A8ULL /* const void * cached last descriptor lookup */
#define FW_PTP_OPERATIONS_VA      0x0A04A1C8C8ULL /* { u32 count; u16 ops[]; } (capacity 0x200 B) */
#define FW_PTP_OPERATIONS_CAP     0x200u

/* ---- Stock PTP 64-byte descriptor layout (tables at 0x43F7D860 / 0x43F7DD20 / 0x43F80460) ---- */
#define FW_PTP_DESC_DIR_NONE      0u
#define FW_PTP_DESC_DIR_IN        1u              /* Device -> Host */
#define FW_PTP_DESC_DIR_OUT       2u              /* Host -> Device */

#define FW_PTP_SEND_TIMEOUT_MS    5000u

/* Standard PTP 1.1 response codes */
#define FW_PTP_RC_OK                    0x2001u
#define FW_PTP_RC_GENERAL_ERROR         0x2002u
#define FW_PTP_RC_SESSION_NOT_OPEN      0x2003u
#define FW_PTP_RC_OP_NOT_SUPPORTED      0x2005u
#define FW_PTP_RC_PARAM_NOT_SUPPORTED   0x2006u
#define FW_PTP_RC_INCOMPLETE_TRANSFER   0x2007u
#define FW_PTP_RC_DEVICE_BUSY           0x2019u
#define FW_PTP_RC_INVALID_PARAM         0x201Du

typedef struct fw_ptp_desc {
    uint32_t opcode;      /* +0x00 */
    uint32_t direction;   /* +0x04: 0=NONE, 1=IN, 2=OUT */
    uint32_t allow_nosess;/* +0x08: 1 if allowed without open session */
    uint32_t reserved0;   /* +0x0C */
    uint64_t reserved1;   /* +0x10 */
    uint64_t reserved2;   /* +0x18 */
    uint32_t (*buffer_fn)(void *ctx, void *cmd, void **out_buf, uint32_t *out_cap); /* +0x20 */
    uint32_t (*preflight_fn)(void *ctx, void *cmd);                                 /* +0x28 */
    uint32_t (*execute_fn)(void *ctx, void *cmd);                                   /* +0x30 */
    void     (*cleanup_fn)(void *ctx, void *cmd);                                   /* +0x38 */
} fw_ptp_desc_t;

_Static_assert(sizeof(fw_ptp_desc_t) == 64u, "fw_ptp_desc_t must be 64 bytes");

/* ---- Stock RTOS (SOLID-OS / TOPPERS-FMP) task creation & TCB table ---- */
/* FW_RTOS_MAX_TSKID_VA & FW_RTOS_TCB_PTR_TABLE_VA come from z52_fw_addrs_gen.h;
 * fw_rtos_task_attr_t is defined in fw_api.h for shared release/debug use. */

/* ---- Hard-forbidden Flash / NOR / NAND / BootROM write regions (VA & PA) ---- */
#define FW_BOOTROM_BASE           0x00000000ULL
#define FW_BOOTROM_LIMIT          0x01000000ULL
#define FW_NOR_CTRL_BASE          0x0E000000ULL
#define FW_NOR_CTRL_LIMIT         0x0E010000ULL
#define FW_NAND_CTRL_BASE         0x17800000ULL
#define FW_NAND_CTRL_LIMIT        0x17810000ULL
#define FW_NOR_FLASH_WIN_BASE     0x40000000ULL
#define FW_NOR_FLASH_WIN_LIMIT    0x50000000ULL /* covers NOR image + SNOR_USER (0x45980000..0x48000000) */

/* ---- Stock EL1 Exception Vector Table & Resident Loader Cave (BP redlines) ---- */
/* FW_STOCK_VBAR_EL1_VA, FW_LOADER_CAVE_BASE & FW_LOADER_CAVE_LIMIT come from z52_memory_map_gen.h */
#define FW_STOCK_VBAR_EL1_LIMIT   (FW_STOCK_VBAR_EL1_VA + 0x800ULL)

/* ---- Verified UI Language Global & DISP0/DISP1 Read-Only Diagnostic Offsets (C1.20) ---- */
/* Disassembly-verified from fw_language (0x40338F84): ldr w0, [0x0A03058E28]; ret */
#define FW_UI_LANG_VA             0x0A03058E28ULL

/* Display Units on Z5 II C1.20 (P-DBG-04 hardware verified):
 *   unit 0 (FW_DISP0_BASE 0x15480000): unused/off on Z5 II.
 *   unit 1 (FW_DISP1_BASE 0x15484000): shared by LCD (out_mode=0, 1024x682, disp_va_state=2)
 *                                      and EVF (out_mode=1, 1280x960, disp_va_state=3).
 * V1 screenshot strictly allows verified LCD (unit 1, out_mode=0) Format 6 Normal NC (0x44) static menu surfaces. */
#define FW_DISP_UNIT_COUNT               2u
#define FW_DISP_VERIFIED_SCREENSHOT_UNIT 1u
#define FW_DISP_VERIFIED_NC_MAIR_ATTR    0x44u
#define FW_DISP_BUS_ALIAS_SHIFT          34u
#define FW_DISP_BUS_ALIAS_TAG            3ULL
#define FW_DISP_BUS_ALIAS_OFFSET         0x400000000ULL

#define FW_DISP_R_DIRECT_CTRL     0x0100u
#define FW_DISP_R_DIRECT_FMT      0x0200u
#define FW_DISP_R_DIRECT_SIZE     0x0208u
#define FW_DISP_R_CONTROL         0x1200u
#define FW_DISP_R_H0              0x1328u
#define FW_DISP_R_W0              0x132Cu
#define FW_DISP_R_H1              0x13A8u
#define FW_DISP_R_W1              0x13ACu
#define FW_DISP_R_OUTLUT          0x1530u
#define FW_DISP_R_OUTMODE         0x15CCu
#define FW_DISP_R_L0_FORMAT       0x2200u
#define FW_DISP_R_L0_CANVAS       0x2204u
#define FW_DISP_R_L0_ORIGIN       0x2208u
#define FW_DISP_R_L0_ROIEXT       0x2400u
#define FW_DISP_R_L0_ADDR0_LO     0x2440u
#define FW_DISP_R_L0_ADDR0_HI     0x2444u
#define FW_DISP_R_L0_ALPHA0_LO    0x2500u
#define FW_DISP_R_L0_ALPHA0_HI    0x2504u
#define FW_DISP_R_L0_STRIDE       0x2580u
#define FW_DISP_R_L0_ASTRIDE      0x25C0u
#define FW_DISP_R_L0_PLACE        0x2600u
#define FW_DISP_R_L0_ROIEN        0x2640u
#define FW_DISP_R_L0_LAYERREQ     0x2684u
#define FW_DISP_R_L0_CSC0         0x2864u
#define FW_DISP_R_L0_CSC1         0x2868u
#define FW_DISP_R_L0_CSC2         0x286Cu
#define FW_DISP_R_L1_ROIEN        0x3640u

/* Audited read-only Nikon property IDs exposed by FXP2_DIAG_OP_PROP_WHITELIST */
#define FW_DIAG_PROP_COUNT        8u

#endif /* Z52_PTP_ADDRS_H */
