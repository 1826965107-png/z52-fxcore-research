/*
 * Nikon Z5 II (C1.20) `--profile debug` Display Diagnostics, Screenshot V1
 * (exclusive single-slot staging borrow), and Audited RTOS Diagnostic Whitelist.
 *
 * Pure-RO (data=0 B, bss=0 B, zero libc/libm). All mutable state lives inside
 * the existing 16 KiB z52_ptp_debug_ram_t core slot (zero extra RAM budget).
 *
 * Cache ownership invariant:
 *   DISP0/DISP1 OSD Layer 0 planes live in target DRAM (on C1.20 System DRAM NC
 *   window 0x0A19400000..0x0A3FFFFFFF). Every 4 KiB page is verified via AT S1E1R
 *   before reading; we read the validated physical VA directly and NEVER issue
 *   blind D-cache invalidation over arbitrary normal CPU memory.
 */
#include "z52_ptp_internal.h"
#include "z52_crc32.h"

#define Z52_SNAP_MAX_TOTAL_BYTES (16u * 1024u * 1024u)
#define Z52_SNAP_MAX_DIM         4096u
#define Z52_SNAP_MAX_STRIDE      8192u
#define Z52_DIAG_MAX_IMB_PID     128u

/* ---- Exclusive Z52_SD_STAGING_VA Ownership Helpers ---- */

int z52_ptp_stage_try_acquire_fs(z52_ptp_debug_ram_t *st) {
    uint32_t cur = __atomic_load_n(&st->stage_owner, __ATOMIC_ACQUIRE);
    if (cur == Z52_PTP_STAGE_OWNER_FS) {
        return 1;
    }
    uint32_t none = Z52_PTP_STAGE_OWNER_NONE;
    return __atomic_compare_exchange_n(
        &st->stage_owner, &none, Z52_PTP_STAGE_OWNER_FS,
        0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? 1 : 0;
}

void z52_ptp_stage_release_fs(z52_ptp_debug_ram_t *st) {
    uint32_t expected = Z52_PTP_STAGE_OWNER_FS;
    (void)__atomic_compare_exchange_n(
        &st->stage_owner, &expected, Z52_PTP_STAGE_OWNER_NONE,
        0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

static int ptp_stage_try_acquire_snap(z52_ptp_debug_ram_t *st) {
    if (st->fs_fd >= 0 ||
        __atomic_load_n(&st->fs_close_pending, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&st->fs_pipe_slot_st[0], __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&st->fs_pipe_slot_st[1], __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&st->fs_rd_pre_busy, __ATOMIC_ACQUIRE) != 0u) {
        return 0;
    }
    /* Reclaim an orphaned SNAP from an interrupted persistent-session client (e.g. --wpd)
     * since ptp_snap_begin runs exclusively on the worker task (req_state == RUNNING). */
    uint32_t cur = __atomic_load_n(&st->stage_owner, __ATOMIC_ACQUIRE);
    if (cur == Z52_PTP_STAGE_OWNER_SNAP) {
        z52_mem_zero(&st->snap, sizeof(st->snap));
    } else {
        uint32_t none = Z52_PTP_STAGE_OWNER_NONE;
        if (!__atomic_compare_exchange_n(
                &st->stage_owner, &none, Z52_PTP_STAGE_OWNER_SNAP,
                0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return 0;
        }
    }
    /* Re-verify no FS stream raced before claim */
    if (st->fs_fd >= 0 ||
        __atomic_load_n(&st->fs_close_pending, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&st->fs_pipe_slot_st[0], __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&st->fs_pipe_slot_st[1], __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&st->fs_rd_pre_busy, __ATOMIC_ACQUIRE) != 0u) {
        uint32_t snap = Z52_PTP_STAGE_OWNER_SNAP;
        (void)__atomic_compare_exchange_n(
            &st->stage_owner, &snap, Z52_PTP_STAGE_OWNER_NONE,
            0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        return 0;
    }
    return 1;
}

void z52_ptp_snap_abort_active(z52_ptp_debug_ram_t *st) {
    z52_mem_zero(&st->snap, sizeof(st->snap));
    uint32_t expected = Z52_PTP_STAGE_OWNER_SNAP;
    (void)__atomic_compare_exchange_n(
        &st->stage_owner, &expected, Z52_PTP_STAGE_OWNER_NONE,
        0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

/* ---- Safe Target MMIO, DRAM & Menu State Readers ---- */

static inline uint32_t ptp_disp_rd32(uint32_t unit, uint32_t off) {
#ifdef Z52_PTP_HOST_TEST
    return z52_ptp_host_disp_rd32(unit, off);
#else
    uint64_t base = (unit == 0u) ? (uint64_t)FW_DISP0_BASE : (uint64_t)FW_DISP1_BASE;
    return z52_mmio_rd32((uintptr_t)(base + (uint64_t)off));
#endif
}

static uint64_t ptp_disp_bus_to_dram_pa(uint64_t bus, uint64_t len) {
    if (len == 0ULL) {
        return 0ULL;
    }
    uint64_t pa = bus;
    if ((pa >> FW_DISP_BUS_ALIAS_SHIFT) == FW_DISP_BUS_ALIAS_TAG) {
        pa -= FW_DISP_BUS_ALIAS_OFFSET;
    }
    uint64_t end = pa + len;
    if (end < pa) {
        return 0ULL;
    }
    if (pa >= FW_MMU_SYS_PA_BASE && end <= FW_MMU_SYS_PA_LIMIT) {
        return pa;
    }
    if (pa >= FW_MMU_IMG_PA_BASE && end <= FW_MMU_IMG_PA_LIMIT) {
        return pa;
    }
    return 0ULL;
}

static uint32_t ptp_pack_attr(const fxp2_translate_resp_t *tr) {
    return (tr->attr & 0xFFu)
         | (tr->fault ? FXP2_DISP_ATTR_FAULT : 0u)
         | (tr->is_device ? FXP2_DISP_ATTR_DEVICE : 0u)
         | (tr->is_flash ? FXP2_DISP_ATTR_FLASH : 0u);
}

static int ptp_validate_dram_pages(uint64_t pa, uint32_t len, uint32_t *out_attr) {
    if (pa == 0ULL || len == 0u) {
        if (out_attr) *out_attr = FXP2_DISP_ATTR_FAULT;
        return 0;
    }
    uint64_t end = pa + (uint64_t)len;
    if (end < pa) {
        if (out_attr) *out_attr = FXP2_DISP_ATTR_FAULT;
        return 0;
    }
    uint64_t page = pa & ~0xFFFULL;
    uint64_t last_page = (end - 1ULL) & ~0xFFFULL;
    uint32_t first_attr = 0u;
    int have_first = 0;
    for (;;) {
        fxp2_translate_resp_t tr;
        z52_mem_zero(&tr, sizeof(tr));
        z52_ptp_translate_va(page, 0u, &tr);
        uint32_t packed = ptp_pack_attr(&tr);
        if (!have_first) {
            first_attr = packed;
            have_first = 1;
        }
        if (tr.fault != 0u || tr.is_device != 0u || tr.is_flash != 0u ||
            (tr.attr & 0xFFu) != FW_DISP_VERIFIED_NC_MAIR_ATTR || packed != first_attr) {
            if (out_attr) *out_attr = packed;
            return 0;
        }
        if (page == last_page) {
            break;
        }
        page += 0x1000ULL;
    }
    if (out_attr) *out_attr = first_attr;
    return 1;
}

static const uint8_t *ptp_surface_read_ptr(uint64_t pa, uint32_t len) {
#ifdef Z52_PTP_HOST_TEST
    return z52_ptp_host_surface_ptr(pa, len);
#else
    (void)len;
    return (const uint8_t *)(uintptr_t)pa;
#endif
}

static void ptp_read_disp_unit(uint32_t unit, fxp2_disp_unit_info_t *out) {
    z52_mem_zero(out, sizeof(*out));
    out->unit_id = unit;
    out->control = ptp_disp_rd32(unit, FW_DISP_R_CONTROL);
    out->out_mode = ptp_disp_rd32(unit, FW_DISP_R_OUTMODE) & 1u;
    out->out_w = ptp_disp_rd32(unit, out->out_mode ? FW_DISP_R_W1 : FW_DISP_R_W0) & 0xFFFFu;
    out->out_h = ptp_disp_rd32(unit, out->out_mode ? FW_DISP_R_H1 : FW_DISP_R_H0) & 0xFFFFu;
    out->out_lut = ptp_disp_rd32(unit, FW_DISP_R_OUTLUT);

    out->direct_ctrl = ptp_disp_rd32(unit, FW_DISP_R_DIRECT_CTRL);
    out->direct_fmt  = ptp_disp_rd32(unit, FW_DISP_R_DIRECT_FMT) & 0x1Fu;
    uint32_t dsz     = ptp_disp_rd32(unit, FW_DISP_R_DIRECT_SIZE);
    out->direct_w    = dsz & 0xFFFFu;
    out->direct_h    = (dsz >> 16) & 0x3FFFu;

    out->l0_format    = ptp_disp_rd32(unit, FW_DISP_R_L0_FORMAT) & 7u;
    out->l0_roien     = ptp_disp_rd32(unit, FW_DISP_R_L0_ROIEN) & 0x3FFu;
    out->l0_layer_req = ptp_disp_rd32(unit, FW_DISP_R_L0_LAYERREQ);
    out->l1_roien     = ptp_disp_rd32(unit, FW_DISP_R_L1_ROIEN) & 0x3FFu;

    uint32_t ext   = ptp_disp_rd32(unit, FW_DISP_R_L0_ROIEXT);
    out->roi_w     = ext & 0xFFFFu;
    out->roi_h     = (ext >> 16) & 0x3FFFu;
    out->origin_xy = ptp_disp_rd32(unit, FW_DISP_R_L0_ORIGIN);
    out->place_xy  = ptp_disp_rd32(unit, FW_DISP_R_L0_PLACE);
    out->stride    = ptp_disp_rd32(unit, FW_DISP_R_L0_STRIDE) & 0xFFFFu;
    out->astride   = ptp_disp_rd32(unit, FW_DISP_R_L0_ASTRIDE) & 0xFFFFu;
    out->csc[0]    = ptp_disp_rd32(unit, FW_DISP_R_L0_CSC0) & 0x00FFFFFFu;
    out->csc[1]    = ptp_disp_rd32(unit, FW_DISP_R_L0_CSC1) & 0x00FFFFFFu;
    out->csc[2]    = ptp_disp_rd32(unit, FW_DISP_R_L0_CSC2) & 0x00FFFFFFu;

    uint64_t cbus = (uint64_t)ptp_disp_rd32(unit, FW_DISP_R_L0_ADDR0_LO)
                  | ((uint64_t)(ptp_disp_rd32(unit, FW_DISP_R_L0_ADDR0_HI) & 0xFu) << 32);
    uint64_t abus = (uint64_t)ptp_disp_rd32(unit, FW_DISP_R_L0_ALPHA0_LO)
                  | ((uint64_t)(ptp_disp_rd32(unit, FW_DISP_R_L0_ALPHA0_HI) & 0xFu) << 32);

    uint64_t cbytes = (uint64_t)out->stride * (uint64_t)out->roi_h;
    uint64_t abytes = (uint64_t)out->astride * (uint64_t)out->roi_h;
    out->color_pa = ptp_disp_bus_to_dram_pa(cbus, (cbytes > 0ULL) ? cbytes : 4ULL);
    out->alpha_pa = ptp_disp_bus_to_dram_pa(abus, (abytes > 0ULL) ? abytes : 4ULL);

    if (out->color_pa != 0ULL) {
        fxp2_translate_resp_t tr;
        z52_mem_zero(&tr, sizeof(tr));
        z52_ptp_translate_va(out->color_pa, 0u, &tr);
        out->color_attr = ptp_pack_attr(&tr);
    } else {
        out->color_attr = FXP2_DISP_ATTR_FAULT;
    }
    if (out->alpha_pa != 0ULL) {
        fxp2_translate_resp_t tr;
        z52_mem_zero(&tr, sizeof(tr));
        z52_ptp_translate_va(out->alpha_pa, 0u, &tr);
        out->alpha_attr = ptp_pack_attr(&tr);
    } else {
        out->alpha_attr = FXP2_DISP_ATTR_FAULT;
    }
}

#ifndef Z52_PTP_HOST_TEST
static int ptp_sys_ram_ok(uint64_t va, uint32_t bytes) {
    if ((va & 3ULL) != 0ULL || bytes == 0u) return 0;
    if (va < FW_MMU_SYS_PA_BASE || va + (uint64_t)bytes > FW_MMU_SYS_PA_LIMIT || va + (uint64_t)bytes < va) {
        return 0;
    }
    fxp2_translate_resp_t tr;
    z52_mem_zero(&tr, sizeof(tr));
    z52_ptp_translate_va(va, 0u, &tr);
    return (tr.fault == 0u && tr.is_device == 0u) ? 1 : 0;
}
#endif

static void ptp_read_disp_info(const z52_ptp_debug_ram_t *st, fxp2_disp_info_resp_t *out) {
    z52_mem_zero(out, sizeof(*out));
    out->cntpct_el0 = z52_mem_cntpct();
    out->cntfrq_el0 = z52_mem_cntfrq();
    out->stage_owner = __atomic_load_n(&st->stage_owner, __ATOMIC_ACQUIRE);

#ifdef Z52_PTP_HOST_TEST
    z52_ptp_host_ui_state(
        &out->disp_va_state, &out->va_variant, &out->shoot_mode,
        &out->language_id, &out->state_flags, &out->menu_page,
        &out->menu_row, &out->menu_count, &out->ui_stack_depth,
        &out->menu_items_va, &out->menu_events_va);
#else
    out->disp_va_state = z52_cam_disp_state();
    out->va_variant    = *(const volatile uint32_t *)(uintptr_t)FW_VA_VARIANT_VA;
    out->shoot_mode    = z52_cam_shoot_mode();
    out->language_id   = *(const volatile uint32_t *)(uintptr_t)FW_UI_LANG_VA;
    if (z52_cam_is_recording())       out->state_flags |= FXP2_DISP_STATE_FLAG_REC;
    if (z52_cam_is_playback_active()) out->state_flags |= FXP2_DISP_STATE_FLAG_PLAYBACK;
    if (z52_cam_is_hdr_disp())        out->state_flags |= FXP2_DISP_STATE_FLAG_HDR;

    /* Safe walk of stock UI window stack matching tools/qemu_harness.py::menu_state()
     * (disp_va_state == 2 is LCD Menu; disp_va_state == 3 is EVF Menu on Z5 II C1.20). */
    if (out->disp_va_state == 2u || out->disp_va_state == 3u) {
        uint64_t stack_va = *(const volatile uint64_t *)(uintptr_t)FW_UI_STACK_PTR_VA;
        if (ptp_sys_ram_ok(stack_va, 24u)) {
            const volatile uint32_t *hdr = (const volatile uint32_t *)(uintptr_t)stack_va;
            uint32_t stride = hdr[0];
            uint32_t cap    = hdr[1];
            uint32_t depth  = hdr[2];
            uint64_t arr_va = (uint64_t)hdr[4] | ((uint64_t)hdr[5] << 32);
            out->ui_stack_depth = depth;
            if (stride == 8u && depth > 0u && depth <= cap && cap <= 256u) {
                uint64_t top_slot = arr_va + (uint64_t)(depth - 1u) * 8ULL;
                if (ptp_sys_ram_ok(top_slot, 8u)) {
                    uint64_t win_va = *(const volatile uint64_t *)(uintptr_t)top_slot;
                    if (ptp_sys_ram_ok(win_va, 23u * 4u)) {
                        const volatile uint32_t *win = (const volatile uint32_t *)(uintptr_t)win_va;
                        uint64_t desc_va = (uint64_t)win[20] | ((uint64_t)win[21] << 32);
                        if (ptp_sys_ram_ok(desc_va, 9u * 4u)) {
                            const volatile uint32_t *desc = (const volatile uint32_t *)(uintptr_t)desc_va;
                            uint32_t row   = (win[12] >> 16) + (win[22] & 0xFFFFu);
                            uint32_t count = desc[8] & 0xFFFFu;
                            if (row < count) {
                                out->menu_page      = win[0] >> 16;
                                out->menu_row       = row;
                                out->menu_count     = count;
                                out->menu_items_va  = (uint64_t)desc[4] | ((uint64_t)desc[5] << 32);
                                out->menu_events_va = (uint64_t)desc[6] | ((uint64_t)desc[7] << 32);
                                out->state_flags   |= FXP2_DISP_STATE_FLAG_MENU_VALID;
                            }
                        }
                    }
                }
            }
        }
    }
#endif

    ptp_read_disp_unit(0u, &out->units[0]);
    ptp_read_disp_unit(1u, &out->units[1]);
}

/* ---- FXP2_CMD_DISP_INFO (100% read-only) ---- */

uint32_t z52_ptp_exec_disp_info(z52_ptp_debug_ram_t *st, uint32_t *out_len) {
    fxp2_disp_info_resp_t resp;
    ptp_read_disp_info(st, &resp);
    z52_mem_copy64(st->resp_buf, &resp, sizeof(resp));
    *out_len = (uint32_t)sizeof(resp);
    return FXP2_ST_OK;
}

/* ---- Screenshot V1 Helpers & FXP2_CMD_DISP_SNAP ---- */

static void ptp_fill_snap_resp(
    const z52_ptp_debug_ram_t *st,
    uint32_t op,
    uint32_t chunk_off,
    uint32_t chunk_len,
    uint32_t chunk_crc,
    uint32_t cons_flags,
    fxp2_disp_snap_resp_t *out) {
    const z52_ptp_snap_state_t *sn = &st->snap;
    z52_mem_zero(out, sizeof(*out));
    out->op                = op;
    out->active            = sn->active;
    out->capture_id        = sn->capture_id;
    out->generation        = sn->generation;
    out->unit              = sn->unit;
    out->format            = sn->format;
    out->width             = sn->width;
    out->height            = sn->height;
    out->stride            = sn->stride;
    out->astride           = sn->astride;
    out->color_bytes       = sn->color_bytes;
    out->alpha_bytes       = sn->alpha_bytes;
    out->total_bytes       = sn->total_bytes;
    out->chunk_off         = chunk_off;
    out->chunk_len         = chunk_len;
    out->chunk_crc32       = chunk_crc;
    out->pre_crc32         = sn->pre_crc32;
    out->stream_crc32      = ~sn->stream_crc_state;
    out->post_crc32        = sn->post_crc32;
    out->consistency_flags = cons_flags;
    out->csc[0]            = sn->csc[0];
    out->csc[1]            = sn->csc[1];
    out->csc[2]            = sn->csc[2];
    out->disp_va_state     = sn->disp_va_state;
    out->menu_page         = sn->menu_page;
    out->menu_row          = sn->menu_row;
    out->language_id       = sn->language_id;
    out->color_attr        = sn->color_attr;
    out->alpha_attr        = sn->alpha_attr;
    out->out_lut           = sn->out_lut;
    out->color_pa          = sn->color_pa;
    out->alpha_pa          = sn->alpha_pa;
    uint64_t now_us        = z52_mem_now_us();
    out->elapsed_us        = (now_us >= sn->start_us) ? (now_us - sn->start_us) : 0ULL;
}

static int ptp_snap_desc_matches(const z52_ptp_snap_state_t *sn, const fxp2_disp_unit_info_t *u) {
    return ((u->control & 3u) == 3u &&
            u->out_mode == sn->out_mode &&
            u->l0_format == sn->format &&
            u->l0_roien == 1u &&
            u->l1_roien == 0u &&
            u->l0_layer_req == sn->l0_layer_req &&
            u->roi_w == sn->width &&
            u->roi_h == sn->height &&
            u->stride == sn->stride &&
            u->astride == sn->astride &&
            u->origin_xy == 0u &&
            u->place_xy == 0u &&
            u->color_pa == sn->color_pa &&
            u->alpha_pa == sn->alpha_pa &&
            u->csc[0] == sn->csc[0] &&
            u->csc[1] == sn->csc[1] &&
            u->csc[2] == sn->csc[2]) ? 1 : 0;
}

static int ptp_snap_menu_matches(const z52_ptp_snap_state_t *sn, const fxp2_disp_info_resp_t *info) {
    if (info->disp_va_state != sn->disp_va_state || info->language_id != sn->language_id) {
        return 0;
    }
    if ((sn->state_flags & FXP2_DISP_STATE_FLAG_MENU_VALID) != 0u) {
        if ((info->state_flags & FXP2_DISP_STATE_FLAG_MENU_VALID) == 0u) return 0;
        if (info->menu_page != sn->menu_page ||
            info->menu_row != sn->menu_row ||
            info->menu_count != sn->menu_count) {
            return 0;
        }
    }
    return 1;
}

static uint32_t ptp_snap_compute_plane_crc(
    uint64_t color_pa, uint32_t color_bytes,
    uint64_t alpha_pa, uint32_t alpha_bytes,
    uint32_t *out_alpha_min) {
    const uint8_t *cptr = ptp_surface_read_ptr(color_pa, color_bytes);
    const uint8_t *aptr = ptp_surface_read_ptr(alpha_pa, alpha_bytes);
    uint32_t crc = 0xFFFFFFFFu;
    if (cptr && color_bytes > 0u) {
        crc = z52_crc32_update(crc, cptr, color_bytes);
    }
    uint32_t amin = 0xFFu;
    if (aptr && alpha_bytes > 0u) {
        crc = z52_crc32_update(crc, aptr, alpha_bytes);
        if (out_alpha_min) {
            for (uint32_t i = 0u; i < alpha_bytes; i++) {
                uint32_t a = aptr[i];
                if (a < amin) amin = a;
            }
        }
    } else {
        amin = 0u;
    }
    if (out_alpha_min) {
        *out_alpha_min = amin;
    }
    return ~crc;
}

static uint32_t ptp_snap_begin(
    z52_ptp_debug_ram_t *st, const fxp2_disp_snap_req_t *req, uint32_t *out_len) {
    if (!ptp_stage_try_acquire_snap(st)) {
        return FXP2_ST_ERR_BUSY;
    }

    fxp2_disp_info_resp_t info;
    ptp_read_disp_info(st, &info);

    uint32_t unit = req->unit;
    if (unit == FXP2_SNAP_UNIT_AUTO) {
        if ((info.units[FW_DISP_VERIFIED_SCREENSHOT_UNIT].control & 3u) == 3u) {
            unit = FW_DISP_VERIFIED_SCREENSHOT_UNIT;
        } else {
            z52_ptp_snap_abort_active(st);
            return FXP2_ST_ERR_UNSUPPORTED;
        }
    }
    /* V1 strictly permits only verified display unit (LCD = unit 1) */
    if (unit != FW_DISP_VERIFIED_SCREENSHOT_UNIT || unit >= FW_DISP_UNIT_COUNT) {
        z52_ptp_snap_abort_active(st);
        return FXP2_ST_ERR_UNSUPPORTED;
    }

    const fxp2_disp_unit_info_t *u = &info.units[unit];
    /* On Z5 II C1.20 (P-DBG-04), LCD and EVF share DISP1 (unit 1):
     *   LCD: out_mode=0, control=0x13 (bits[1:0]==3), 1024x682, disp_va_state=2
     *   EVF: out_mode=1, control=0x12 (bits[1:0]==2), 1280x960, disp_va_state=3
     * Also real EXPEED 7 steadily reads l0_layer_req==3 (never clears to 0 as in QEMU),
     * so stability is verified via pre/mid/read/post descriptor match + triple-CRC32. */
    if ((u->control & 3u) != 3u ||
        u->out_mode != 0u ||
        u->l0_format != 6u ||
        u->l0_roien != 1u ||
        u->l1_roien != 0u ||
        u->origin_xy != 0u ||
        u->place_xy != 0u ||
        (u->csc[0] | u->csc[1] | u->csc[2]) == 0u) {
        z52_ptp_snap_abort_active(st);
        return FXP2_ST_ERR_UNSUPPORTED;
    }
    if ((req->flags & FXP2_SNAP_FLAG_ALLOW_NON_MENU) == 0u) {
        if (info.disp_va_state != 2u || (info.state_flags & FXP2_DISP_STATE_FLAG_MENU_VALID) == 0u) {
            z52_ptp_snap_abort_active(st);
            return FXP2_ST_ERR_UNSUPPORTED;
        }
    }
    if (u->roi_w == 0u || u->roi_h == 0u ||
        (u->roi_w & 1u) != 0u ||
        u->roi_w > Z52_SNAP_MAX_DIM || u->roi_h > Z52_SNAP_MAX_DIM ||
        u->stride < u->roi_w * 2u || u->stride > Z52_SNAP_MAX_STRIDE ||
        u->astride < u->roi_w || u->astride > Z52_SNAP_MAX_DIM) {
        z52_ptp_snap_abort_active(st);
        return FXP2_ST_ERR_UNSUPPORTED;
    }
    if ((u->stride & 3u) != 0u || (u->color_pa & 3ULL) != 0ULL || (u->alpha_pa & 3ULL) != 0ULL) {
        z52_ptp_snap_abort_active(st);
        return FXP2_ST_ERR_ALIGN;
    }

    uint64_t cbytes64 = (uint64_t)u->stride * (uint64_t)u->roi_h;
    uint64_t abytes64 = (uint64_t)u->astride * (uint64_t)u->roi_h;
    uint64_t total64  = cbytes64 + abytes64;
    if (cbytes64 == 0ULL || abytes64 == 0ULL ||
        total64 < cbytes64 || total64 > (uint64_t)Z52_SNAP_MAX_TOTAL_BYTES) {
        z52_ptp_snap_abort_active(st);
        return FXP2_ST_ERR_OVERFLOW;
    }
    uint32_t cbytes = (uint32_t)cbytes64;
    uint32_t abytes = (uint32_t)abytes64;
    uint32_t total  = (uint32_t)total64;

    /* Reject overlapping color/alpha spans */
    if (u->color_pa < u->alpha_pa + abytes64 && u->alpha_pa < u->color_pa + cbytes64) {
        z52_ptp_snap_abort_active(st);
        return FXP2_ST_ERR_BAD_ARG;
    }

    /* Validate every 4 KiB page via AT S1E1R (no Fault, no Device, no Flash) */
    uint32_t cattr = 0u, aattr = 0u;
    if (!ptp_validate_dram_pages(u->color_pa, cbytes, &cattr) ||
        !ptp_validate_dram_pages(u->alpha_pa, abytes, &aattr)) {
        z52_ptp_snap_abort_active(st);
        return FXP2_ST_ERR_FAULT;
    }

    uint32_t cap_id = st->snap_seq + 1u;
    if (cap_id == 0u) cap_id = 1u;
    st->snap_seq = cap_id;

    z52_ptp_snap_state_t *sn = &st->snap;
    z52_mem_zero(sn, sizeof(*sn));
    sn->active           = 1u;
    sn->capture_id       = cap_id;
    sn->session_id       = st->req_session;
    sn->generation       = st->req_gen;
    sn->unit             = unit;
    sn->format           = u->l0_format;
    sn->width            = u->roi_w;
    sn->height           = u->roi_h;
    sn->stride           = u->stride;
    sn->astride          = u->astride;
    sn->color_bytes      = cbytes;
    sn->alpha_bytes      = abytes;
    sn->total_bytes      = total;
    sn->cursor           = 0u;
    sn->stream_crc_state = 0xFFFFFFFFu;
    sn->csc[0]           = u->csc[0];
    sn->csc[1]           = u->csc[1];
    sn->csc[2]           = u->csc[2];
    sn->disp_va_state    = info.disp_va_state;
    sn->menu_page        = info.menu_page;
    sn->menu_row         = info.menu_row;
    sn->menu_count       = info.menu_count;
    sn->language_id      = info.language_id;
    sn->color_attr       = cattr;
    sn->alpha_attr       = aattr;
    sn->out_mode         = u->out_mode;
    sn->out_lut          = u->out_lut;
    sn->direct_ctrl      = u->direct_ctrl;
    sn->direct_fmt       = u->direct_fmt;
    sn->l0_layer_req     = u->l0_layer_req;
    sn->state_flags      = info.state_flags;
    sn->req_flags        = req->flags;
    sn->color_pa         = u->color_pa;
    sn->alpha_pa         = u->alpha_pa;
    sn->start_us         = z52_mem_now_us();

    uint32_t alpha_min = 0xFFu;
    sn->pre_crc32 = ptp_snap_compute_plane_crc(sn->color_pa, cbytes, sn->alpha_pa, abytes, &alpha_min);
    sn->alpha_min = alpha_min;

    /* Re-read descriptors immediately after pre-CRC to detect mid-snapshot flip */
    fxp2_disp_info_resp_t mid;
    ptp_read_disp_info(st, &mid);
    if (!ptp_snap_desc_matches(sn, &mid.units[unit]) || !ptp_snap_menu_matches(sn, &mid)) {
        z52_ptp_snap_abort_active(st);
        return FXP2_ST_ERR_CHANGED;
    }

    uint32_t cons = FXP2_SNAP_CONS_DESC_STABLE | FXP2_SNAP_CONS_MENU_STABLE;
    if (sn->l0_layer_req == 0u) {
        cons |= FXP2_SNAP_CONS_LAYER_REQ_ZERO;
    }
    if (sn->disp_va_state == 2u && (sn->state_flags & FXP2_DISP_STATE_FLAG_MENU_VALID) != 0u) {
        cons |= FXP2_SNAP_CONS_STATIC_MENU;
    }
    if ((sn->direct_ctrl & 3u) != 3u || sn->direct_fmt == 0u) {
        cons |= FXP2_SNAP_CONS_DIRECT_INACTIVE;
    }
    if (sn->alpha_min == 0xFFu) {
        cons |= FXP2_SNAP_CONS_ALPHA_OPAQUE;
    }

    fxp2_disp_snap_resp_t resp;
    ptp_fill_snap_resp(st, FXP2_SNAP_OP_BEGIN, 0u, 0u, 0u, cons, &resp);
    z52_mem_copy64(st->resp_buf, &resp, sizeof(resp));
    *out_len = (uint32_t)sizeof(resp);
    return FXP2_ST_OK;
}

static uint32_t ptp_snap_read(
    z52_ptp_debug_ram_t *st, const fxp2_disp_snap_req_t *req, uint32_t *out_len) {
    z52_ptp_snap_state_t *sn = &st->snap;
    if (__atomic_load_n(&st->stage_owner, __ATOMIC_ACQUIRE) != Z52_PTP_STAGE_OWNER_SNAP ||
        sn->active == 0u ||
        sn->session_id != st->req_session ||
        sn->generation != st->req_gen ||
        sn->capture_id != req->capture_id ||
        st->fs_fd >= 0) {
        return FXP2_ST_ERR_BAD_ARG;
    }
    if (req->offset != sn->cursor || req->max_len == 0u || req->max_len > Z52_SD_CHUNK_SIZE) {
        return FXP2_ST_ERR_BAD_ARG;
    }
    if (req->offset >= sn->total_bytes) {
        return FXP2_ST_ERR_BAD_ARG;
    }

    /* Check descriptor stability before copying chunk */
    fxp2_disp_info_resp_t cur;
    ptp_read_disp_info(st, &cur);
    if (!ptp_snap_desc_matches(sn, &cur.units[sn->unit]) || !ptp_snap_menu_matches(sn, &cur)) {
        z52_ptp_snap_abort_active(st);
        return FXP2_ST_ERR_CHANGED;
    }

    uint32_t rem = sn->total_bytes - req->offset;
    uint32_t want = (req->max_len < rem) ? req->max_len : rem;
    uint8_t *dst = ptp_sd_staging_slot(0u);

    uint32_t copied = 0u;
    uint32_t off = req->offset;
    if (off < sn->color_bytes) {
        uint32_t c_rem = sn->color_bytes - off;
        uint32_t c_take = (want < c_rem) ? want : c_rem;
        const uint8_t *csrc = ptp_surface_read_ptr(sn->color_pa, sn->color_bytes);
        if (!csrc) {
            z52_ptp_snap_abort_active(st);
            return FXP2_ST_ERR_FAULT;
        }
        z52_mem_copy64(dst, csrc + off, c_take);
        copied += c_take;
        off += c_take;
    }
    if (copied < want) {
        uint32_t a_off = off - sn->color_bytes;
        uint32_t a_take = want - copied;
        const uint8_t *asrc = ptp_surface_read_ptr(sn->alpha_pa, sn->alpha_bytes);
        if (!asrc) {
            z52_ptp_snap_abort_active(st);
            return FXP2_ST_ERR_FAULT;
        }
        z52_mem_copy64(dst + copied, asrc + a_off, a_take);
        copied += a_take;
    }

    sn->stream_crc_state = z52_crc32_update(sn->stream_crc_state, dst, copied);
    uint32_t chunk_crc = ~z52_crc32_update(0xFFFFFFFFu, dst, copied);
    sn->cursor += copied;

    fxp2_disp_snap_resp_t resp;
    ptp_fill_snap_resp(st, FXP2_SNAP_OP_READ, req->offset, copied, chunk_crc, 0u, &resp);
    z52_mem_copy64(st->resp_buf, &resp, sizeof(resp));
    *out_len = (uint32_t)sizeof(resp);
    st->resp_bulk_slot = 0u;
    st->resp_bulk_len = copied;
    return FXP2_ST_OK;
}

static uint32_t ptp_snap_end(
    z52_ptp_debug_ram_t *st, const fxp2_disp_snap_req_t *req, uint32_t *out_len) {
    z52_ptp_snap_state_t *sn = &st->snap;
    if (__atomic_load_n(&st->stage_owner, __ATOMIC_ACQUIRE) != Z52_PTP_STAGE_OWNER_SNAP ||
        sn->active == 0u ||
        sn->session_id != st->req_session ||
        sn->generation != st->req_gen ||
        sn->capture_id != req->capture_id) {
        return FXP2_ST_ERR_BAD_ARG;
    }

    fxp2_disp_info_resp_t after1;
    ptp_read_disp_info(st, &after1);
    uint32_t post_crc = ptp_snap_compute_plane_crc(
        sn->color_pa, sn->color_bytes, sn->alpha_pa, sn->alpha_bytes, NULL);
    sn->post_crc32 = post_crc;
    fxp2_disp_info_resp_t after2;
    ptp_read_disp_info(st, &after2);

    uint32_t cons = 0u;
    if (ptp_snap_desc_matches(sn, &after1.units[sn->unit]) &&
        ptp_snap_desc_matches(sn, &after2.units[sn->unit])) {
        cons |= FXP2_SNAP_CONS_DESC_STABLE;
        if (sn->l0_layer_req == 0u) {
            cons |= FXP2_SNAP_CONS_LAYER_REQ_ZERO;
        }
    }
    if (ptp_snap_menu_matches(sn, &after1) && ptp_snap_menu_matches(sn, &after2)) {
        cons |= FXP2_SNAP_CONS_MENU_STABLE;
    }
    if (sn->cursor == sn->total_bytes && (~sn->stream_crc_state) == sn->pre_crc32) {
        cons |= FXP2_SNAP_CONS_PRE_EQ_STREAM;
    }
    if (post_crc == sn->pre_crc32) {
        cons |= FXP2_SNAP_CONS_POST_EQ_PRE;
    }
    if (sn->disp_va_state == 2u && (sn->state_flags & FXP2_DISP_STATE_FLAG_MENU_VALID) != 0u) {
        cons |= FXP2_SNAP_CONS_STATIC_MENU;
    }
    if (((sn->direct_ctrl & 3u) != 3u || sn->direct_fmt == 0u) &&
        ((after2.units[sn->unit].direct_ctrl & 3u) != 3u || after2.units[sn->unit].direct_fmt == 0u)) {
        cons |= FXP2_SNAP_CONS_DIRECT_INACTIVE;
    }
    if (sn->alpha_min == 0xFFu) {
        cons |= FXP2_SNAP_CONS_ALPHA_OPAQUE;
    }

    fxp2_disp_snap_resp_t resp;
    ptp_fill_snap_resp(st, FXP2_SNAP_OP_END, sn->cursor, 0u, 0u, cons, &resp);
    resp.active = 0u;

    /* Release exclusive staging slot ownership before returning */
    z52_ptp_snap_abort_active(st);

    z52_mem_copy64(st->resp_buf, &resp, sizeof(resp));
    *out_len = (uint32_t)sizeof(resp);
    return FXP2_ST_OK;
}

uint32_t z52_ptp_exec_disp_snap(z52_ptp_debug_ram_t *st, uint32_t *out_len) {
    *out_len = 0u;
    if (st->req_len < sizeof(fxp2_disp_snap_req_t)) {
        return FXP2_ST_ERR_BAD_ARG;
    }
    fxp2_disp_snap_req_t req;
    z52_mem_copy64(&req, st->req_buf, sizeof(req));

    if (req.op == FXP2_SNAP_OP_STATUS) {
        fxp2_disp_snap_resp_t resp;
        ptp_fill_snap_resp(st, FXP2_SNAP_OP_STATUS, st->snap.cursor, 0u, 0u, 0u, &resp);
        z52_mem_copy64(st->resp_buf, &resp, sizeof(resp));
        *out_len = (uint32_t)sizeof(resp);
        return FXP2_ST_OK;
    }
    if (req.op == FXP2_SNAP_OP_BEGIN) {
        return ptp_snap_begin(st, &req, out_len);
    }
    if (req.op == FXP2_SNAP_OP_READ) {
        return ptp_snap_read(st, &req, out_len);
    }
    if (req.op == FXP2_SNAP_OP_END) {
        return ptp_snap_end(st, &req, out_len);
    }
    if (req.op == FXP2_SNAP_OP_ABORT) {
        fxp2_disp_snap_resp_t resp;
        ptp_fill_snap_resp(st, FXP2_SNAP_OP_ABORT, st->snap.cursor, 0u, 0u, 0u, &resp);
        resp.active = 0u;
        z52_ptp_snap_abort_active(st);
        z52_mem_copy64(st->resp_buf, &resp, sizeof(resp));
        *out_len = (uint32_t)sizeof(resp);
        return FXP2_ST_OK;
    }
    return FXP2_ST_ERR_BAD_CMD;
}

/* ---- Audited On-Camera Read-Only Diagnostic Whitelist (FXP2_CMD_RTOS_DIAG) ---- */

static const uint32_t k_diag_prop_whitelist[FW_DIAG_PROP_COUNT] = {
    FW_PROP_VIEW_ASSIST_G14,  /* 0x040018C6: Custom Setting g14 View Assist */
    FW_PROP_VIDEO_FILE_TYPE,  /* 0x06000F06: Video file type */
    FW_PROP_ID_LV_HUD_QUAL,   /* 0x00002403: LiveView HUD quality */
    FW_PROP_ID_LV_HUD_QUAL_STAR, /* 0x00002404: LiveView HUD star */
    FW_PROP_ID_LV_HUD_VID_FMT,/* 0x0000243E: LiveView HUD video fmt */
    FW_PROP_NRAW_TONE_MODE,   /* 0x04000F4C: N-RAW tone mode */
    FW_PROP_TONE_H265_MP4,    /* 0x06000F3D: H.265 MP4 tone */
    FW_PROP_TONE_H265_MOV,    /* 0x06000F3E: H.265 MOV tone */
};

uint32_t z52_ptp_exec_rtos_diag(z52_ptp_debug_ram_t *st, uint32_t *out_len) {
    *out_len = 0u;
    if (st->req_len < sizeof(fxp2_rtos_diag_req_t)) {
        return FXP2_ST_ERR_BAD_ARG;
    }
    fxp2_rtos_diag_req_t req;
    z52_mem_copy64(&req, st->req_buf, sizeof(req));

    /* Reject concurrent re-entry */
    uint32_t idle = 0u;
    if (!__atomic_compare_exchange_n(
            &st->diag_busy, &idle, 1u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return FXP2_ST_ERR_BUSY;
    }

    uint64_t t0_us = z52_mem_now_us();
    uint32_t max_payload = FXP2_MAX_RESP_BODY - (uint32_t)sizeof(fxp2_rtos_diag_resp_hdr_t);
    if (req.max_out != 0u && req.max_out < max_payload) {
        max_payload = req.max_out;
    }

    fxp2_rtos_diag_resp_hdr_t hdr;
    z52_mem_zero(&hdr, sizeof(hdr));
    hdr.op_id = req.op_id;

    uint8_t *payload = st->resp_buf + sizeof(fxp2_rtos_diag_resp_hdr_t);
    uint32_t status = FXP2_ST_OK;

    switch (req.op_id) {
    case FXP2_DIAG_OP_LIST: {
        fxp2_diag_list_resp_t body;
        body.version     = FXP2_DIAG_VERSION;
        body.op_mask     = FXP2_DIAG_OP_MASK_ALL;
        body.unlock_mask = FXP2_DIAG_OP_MASK_UNLOCK;
        body.reserved    = 0u;
        uint32_t n = (max_payload >= sizeof(body)) ? (uint32_t)sizeof(body) : max_payload;
        if (n < sizeof(body)) hdr.truncated = 1u;
        z52_mem_copy64(payload, &body, n);
        hdr.payload_len    = n;
        hdr.total_items    = 6u;
        hdr.returned_items = 6u;
        break;
    }
    case FXP2_DIAG_OP_DISP_SUMMARY: {
        fxp2_disp_info_resp_t info;
        ptp_read_disp_info(st, &info);
        uint32_t n = (max_payload >= sizeof(info)) ? (uint32_t)sizeof(info) : max_payload;
        if (n < sizeof(info)) hdr.truncated = 1u;
        z52_mem_copy64(payload, &info, n);
        hdr.payload_len    = n;
        hdr.total_items    = 1u;
        hdr.returned_items = (n == sizeof(info)) ? 1u : 0u;
        break;
    }
    case FXP2_DIAG_OP_REF_TSK: {
        if (!ptp_write_is_authorized(st, st->req_session)) {
            status = FXP2_ST_ERR_READ_ONLY;
            break;
        }
#ifdef Z52_PTP_HOST_TEST
        uint32_t max_tid = 513u;
#else
        uint32_t max_tid = *(const volatile uint32_t *)(uintptr_t)FW_RTOS_MAX_TSKID_VA;
#endif
        if (req.arg0 == 0u || req.arg0 > max_tid) {
            status = FXP2_ST_ERR_BAD_ARG;
            break;
        }
        uint8_t rtsk_buf[128];
        z52_mem_zero(rtsk_buf, sizeof(rtsk_buf));
#ifdef Z52_PTP_HOST_TEST
        int32_t rc = z52_ptp_host_ref_tsk((int32_t)req.arg0, rtsk_buf);
#else
        int32_t rc = fw_ref_tsk((int32_t)req.arg0, rtsk_buf);
#endif
        hdr.fw_rc = rc;
        fxp2_diag_ref_tsk_t rec;
        z52_mem_zero(&rec, sizeof(rec));
        rec.tid = req.arg0;
        z52_mem_copy64(rec.rtsk, rtsk_buf, sizeof(rec.rtsk));
        uint32_t n = (max_payload >= sizeof(rec)) ? (uint32_t)sizeof(rec) : max_payload;
        if (n < sizeof(rec)) hdr.truncated = 1u;
        z52_mem_copy64(payload, &rec, n);
        hdr.payload_len    = n;
        hdr.total_items    = 1u;
        hdr.returned_items = (n == sizeof(rec)) ? 1u : 0u;
        break;
    }
    case FXP2_DIAG_OP_IMB_POOLS: {
        if (!ptp_write_is_authorized(st, st->req_session)) {
            status = FXP2_ST_ERR_READ_ONLY;
            break;
        }
        uint32_t start = req.arg0;
        uint32_t count = (req.arg1 == 0u) ? 64u : req.arg1;
        if (start >= Z52_DIAG_MAX_IMB_PID || count > Z52_DIAG_MAX_IMB_PID) {
            status = FXP2_ST_ERR_BAD_ARG;
            break;
        }
        if (start + count > Z52_DIAG_MAX_IMB_PID) {
            count = Z52_DIAG_MAX_IMB_PID - start;
        }
        uint32_t max_recs = max_payload / (uint32_t)sizeof(fxp2_diag_imb_pool_t);
        uint32_t take = (count <= max_recs) ? count : max_recs;
        if (take < count) {
            hdr.truncated = 1u;
        }
        for (uint32_t i = 0u; i < take; i++) {
            uint32_t pid = start + i;
            fxp2_diag_imb_pool_t rec;
            rec.pid = pid;
#ifdef Z52_PTP_HOST_TEST
            rec.active      = z52_ptp_host_imb_pid_active(pid);
            rec.free_bytes  = rec.active ? z52_ptp_host_imb_free(pid) : 0u;
            rec.total_bytes = rec.active ? z52_ptp_host_imb_total(pid) : 0u;
#else
            rec.active      = fw_imb_pid_active(pid);
            rec.free_bytes  = rec.active ? fw_imb_pool_free_query(pid, 0u) : 0u;
            rec.total_bytes = rec.active ? fw_imb_pool_total_query(pid, 0u) : 0u;
#endif
            z52_mem_copy64(payload + i * (uint32_t)sizeof(rec), &rec, sizeof(rec));
        }
        hdr.total_items    = count;
        hdr.returned_items = take;
        hdr.payload_len    = take * (uint32_t)sizeof(fxp2_diag_imb_pool_t);
        break;
    }
    case FXP2_DIAG_OP_SD_SLOTS: {
        if (!ptp_write_is_authorized(st, st->req_session)) {
            status = FXP2_ST_ERR_READ_ONLY;
            break;
        }
        fxp2_diag_sd_slots_t rec;
        z52_mem_zero(&rec, sizeof(rec));
        uint8_t m0 = 0u, m1 = 0u;
#ifdef Z52_PTP_HOST_TEST
        rec.active_slot = z52_ptp_host_sd_active_slot();
        rec.slot0_rc    = z52_ptp_host_sd_slot_mounted(0u, &m0);
        rec.slot1_rc    = z52_ptp_host_sd_slot_mounted(1u, &m1);
#else
        rec.active_slot = fw_sd_active_slot();
        rec.slot0_rc    = fw_sd_slot_is_mounted(0u, 0u, &m0);
        rec.slot1_rc    = fw_sd_slot_is_mounted(1u, 0u, &m1);
#endif
        rec.slot0_mounted   = (uint32_t)m0;
        rec.slot1_mounted   = (uint32_t)m1;
        rec.slot0_mount_gen = z52_fs_mount_gen('A');
        rec.slot1_mount_gen = z52_fs_mount_gen('B');
        rec.stage_owner     = __atomic_load_n(&st->stage_owner, __ATOMIC_ACQUIRE);
        rec.fs_fd_open      = (st->fs_fd >= 0) ? 1u : 0u;
        rec.snap_active     = st->snap.active;
        uint32_t n = (max_payload >= sizeof(rec)) ? (uint32_t)sizeof(rec) : max_payload;
        if (n < sizeof(rec)) hdr.truncated = 1u;
        z52_mem_copy64(payload, &rec, n);
        hdr.payload_len    = n;
        hdr.total_items    = 1u;
        hdr.returned_items = (n == sizeof(rec)) ? 1u : 0u;
        break;
    }
    case FXP2_DIAG_OP_PROP_WHITELIST: {
        if (!ptp_write_is_authorized(st, st->req_session)) {
            status = FXP2_ST_ERR_READ_ONLY;
            break;
        }
        uint32_t max_recs = max_payload / (uint32_t)sizeof(fxp2_diag_prop_item_t);
        uint32_t take = (FW_DIAG_PROP_COUNT <= max_recs) ? FW_DIAG_PROP_COUNT : max_recs;
        if (take < FW_DIAG_PROP_COUNT) {
            hdr.truncated = 1u;
        }
        for (uint32_t i = 0u; i < take; i++) {
            fxp2_diag_prop_item_t item;
            item.prop_id = k_diag_prop_whitelist[i];
#ifdef Z52_PTP_HOST_TEST
            item.value   = z52_ptp_host_prop_get(item.prop_id);
#else
            item.value   = fw_prop_get(item.prop_id);
#endif
            z52_mem_copy64(payload + i * (uint32_t)sizeof(item), &item, sizeof(item));
        }
        hdr.total_items    = FW_DIAG_PROP_COUNT;
        hdr.returned_items = take;
        hdr.payload_len    = take * (uint32_t)sizeof(fxp2_diag_prop_item_t);
        break;
    }
    default:
        status = FXP2_ST_ERR_BAD_CMD;
        break;
    }

    uint64_t t1_us = z52_mem_now_us();
    hdr.elapsed_us = (t1_us >= t0_us) ? (t1_us - t0_us) : 0ULL;
    __atomic_store_n(&st->diag_busy, 0u, __ATOMIC_RELEASE);

    if (status == FXP2_ST_OK) {
        z52_mem_copy64(st->resp_buf, &hdr, sizeof(hdr));
        *out_len = (uint32_t)sizeof(hdr) + hdr.payload_len;
    }
    return status;
}
