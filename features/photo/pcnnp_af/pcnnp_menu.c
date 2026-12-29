#include "pcnnp_af.h"
#include "z52_i18n.h"
#include "z52_ui_kit.h"

/*
 * Declarative UI / MenuApp callbacks for PCNNP AF:
 *   - Sensitivity stepper & Auto-Load toggle (zero-SNOR SD dual-copy persisted)
 *   - FilePicker on_pick + overwrite confirmation + InfoViewer error detail
 *   - 10-slot Model Slots subpage & Restore All action
 */

static uint32_t pcnnp_popcount_slots(uint32_t mask) {
    uint32_t n = 0u;
    mask &= Z52_PCNNP_ALL_SLOTS_MASK;
    for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
        if ((mask & (1u << s)) != 0u) n++;
    }
    return n;
}

static void pcnnp_fmt_slot_prefix(char *buf, uint32_t cap, uint32_t slot) {
    if (!buf || cap < 4u) return;
    buf[0] = 'S';
    buf[1] = (char)('0' + (slot / 10u));
    buf[2] = (char)('0' + (slot % 10u));
    buf[3] = '\0';
}

uint32_t z52_pcnnp_menu_get(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_init_if_needed(st);
    return st->mode <= Z52_PCNNP_MODE_SD_STOCK ? st->mode : 0u;
}

static void pcnnp_menu_pick(uint32_t idx) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_init_if_needed(st);
    const uint32_t next = idx <= Z52_PCNNP_MODE_STRICT ? idx : Z52_PCNNP_MODE_STOCK;
    const uint32_t prev_gen = __atomic_load_n(&ram->cfg_flush_gen, __ATOMIC_ACQUIRE);
    const uint32_t prev_edit = __atomic_load_n(&ram->user_mode_edit, __ATOMIC_ACQUIRE);
    uint32_t next_gen = (prev_edit >> 8u) + 1u;
    if ((next_gen & 0x00FFFFFFu) == 0u) next_gen = 1u;
    __atomic_store_n(&ram->user_mode_edit, (next_gen << 8u) | (next & 0xFFu), __ATOMIC_RELEASE);
    __atomic_store_n(&st->mode, next, __ATOMIC_RELEASE);
    __atomic_store_n(&st->persist_loaded, 1u, __ATOMIC_RELEASE);
    if (next) z52_gate_arm_from_menu();
    __atomic_store_n(&ram->cfg_dirty, 1u, __ATOMIC_RELEASE);
    if (!st->xm6_foreign) {
        (void)z52_pcnnp_apply_xm6_tables(st, z52_pcnnp_effective_xm6_mode(next));
    }
    if (!z52_cam_is_recording() && z52_pcnnp_ensure_worker() == 0) {
        z52_pcnnp_notify_cfg_wait(prev_gen, 500u);
    } else if (z52_cam_is_recording()) {
        st->persist_error = 1u;
    }
}

static const uint8_t k_pcnnp_step_to_mode[3] = {
    Z52_PCNNP_MODE_STRICT,
    Z52_PCNNP_MODE_STOCK,
    Z52_PCNNP_MODE_HIGH_SENS,
};

uint32_t z52_pcnnp_sens_get(void) {
    const uint32_t mode = z52_pcnnp_menu_get();
    if (mode == Z52_PCNNP_MODE_STRICT) return 0u;
    if (mode == Z52_PCNNP_MODE_HIGH_SENS) return 2u;
    return 1u;
}

int z52_pcnnp_sens_set(uint32_t step) {
    if (step >= 3u) step = 1u;
    pcnnp_menu_pick((uint32_t)k_pcnnp_step_to_mode[step]);
    return 0;
}

uint32_t z52_pcnnp_auto_load_get(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_init_if_needed(st);
    return __atomic_load_n(&ram->auto_load_en, __ATOMIC_ACQUIRE) ? 1u : 0u;
}

int z52_pcnnp_auto_load_set(uint32_t val) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_init_if_needed(st);
    const uint32_t prev_gen = __atomic_load_n(&ram->cfg_flush_gen, __ATOMIC_ACQUIRE);
    const uint8_t en = (val != 0u) ? 1u : 0u;
    const uint32_t prev_edit = __atomic_load_n(&ram->user_auto_edit, __ATOMIC_ACQUIRE);
    uint32_t next_gen = (prev_edit >> 8u) + 1u;
    if ((next_gen & 0x00FFFFFFu) == 0u) next_gen = 1u;
    __atomic_store_n(&ram->user_auto_edit, (next_gen << 8u) | (uint32_t)en, __ATOMIC_RELEASE);
    __atomic_store_n(&ram->auto_load_en, en, __ATOMIC_RELEASE);

    /* Master "Custom Models" switch (governs both immediate NPU state and boot auto-load):
     * Publish rollback / boot-restore work BEFORE cfg_dirty = 1 so scan_task executes NPU
     * work first and bumps cfg_flush_gen only after BOTH NPU state and SD config are final. */
    const uint32_t saved = __atomic_load_n(&ram->saved_mask, __ATOMIC_ACQUIRE);
    const uint32_t live  = __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE);
    int needs_npu_work = 0;
    if (en == 0u) {
        uint8_t cur_br = Z52_PCNNP_RESTORE_PENDING;
        (void)__atomic_compare_exchange_n(
            &ram->boot_restore_state, &cur_br, Z52_PCNNP_RESTORE_DONE,
            0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE) != 0u) {
            __atomic_add_fetch(&st->sd_request, 1u, __ATOMIC_RELEASE);
        }
        if (live != 0u && __atomic_load_n(&st->ipu.fault_isolated, __ATOMIC_ACQUIRE) == 0u) {
            __atomic_fetch_or(&ram->rollback_slot_mask, live, __ATOMIC_RELEASE);
            st->ipu.rollback_reason = Z52_PCNNP_ERR_OK;
            __atomic_store_n(&st->ipu.rollback_pending, 1u, __ATOMIC_RELEASE);
            needs_npu_work = 1;
        }
    } else if (__atomic_load_n(&st->ipu.fault_isolated, __ATOMIC_ACQUIRE) == 0u) {
        if (st->ipu.rollback_reason == Z52_PCNNP_ERR_OK &&
            __atomic_load_n(&st->ipu.rollback_pending, __ATOMIC_ACQUIRE) != 0u) {
            __atomic_store_n(&ram->rollback_slot_mask, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&st->ipu.rollback_pending, 0u, __ATOMIC_RELEASE);
        }
        const uint32_t pending = saved & ~live;
        if (pending != 0u) {
            uint8_t cur_br = __atomic_load_n(&ram->boot_restore_state, __ATOMIC_ACQUIRE);
            if (cur_br == Z52_PCNNP_RESTORE_DONE || cur_br == Z52_PCNNP_RESTORE_IDLE) {
                ram->boot_restore_tries = 0u;
                ram->boot_restore_backoff = 0u;
                for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
                    if ((pending & (1u << s)) != 0u) {
                        ram->restore_slot_err[s] = Z52_PCNNP_RERR_NONE;
                    }
                }
                if (__atomic_compare_exchange_n(
                        &ram->boot_restore_state, &cur_br, Z52_PCNNP_RESTORE_PENDING,
                        0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    needs_npu_work = 1;
                }
            }
        }
    }
    __atomic_store_n(&ram->cfg_dirty, 1u, __ATOMIC_RELEASE);
    if (!z52_cam_is_recording() && z52_pcnnp_ensure_worker() == 0) {
        z52_pcnnp_notify_cfg_wait(prev_gen, needs_npu_work ? Z52_PCNNP_SCAN_WAIT_MS : 500u);
    } else if (z52_cam_is_recording()) {
        st->persist_error = 1u;
    }
    return Z52_COMMIT_OK;
}

const char *z52_pcnnp_short_label(uint32_t idx) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_init_if_needed(st);
    int zh = z52_ui_effective_lang() == FW_LANG_ZH;
    if (st->ipu.fault_isolated) return zh ? "错误" : "FAULT";
    if (st->xm6_foreign) return zh ? "冲突" : "CONFLICT";
    if (st->persist_error) return zh ? "未保存" : "UNSAVED";
    const uint32_t live_cnt = pcnnp_popcount_slots(
        __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE));
    if (live_cnt > 0u) {
        const char *base;
        if (idx == Z52_PCNNP_MODE_HIGH_SENS) {
            base = zh ? "高敏" : "HI";
        } else if (idx == Z52_PCNNP_MODE_STRICT) {
            base = zh ? "低敏" : "LO";
        } else {
            base = zh ? "标准" : "STD";
        }
        z52_ui_strlcpy(ram->short_label_buf, base, (uint32_t)sizeof(ram->short_label_buf));
        z52_ui_strlcat(ram->short_label_buf, "/", (uint32_t)sizeof(ram->short_label_buf));
        char num[4];
        if (live_cnt >= 10u) {
            num[0] = '1'; num[1] = '0'; num[2] = '\0';
        } else {
            num[0] = (char)('0' + live_cnt); num[1] = '\0';
        }
        z52_ui_strlcat(ram->short_label_buf, num, (uint32_t)sizeof(ram->short_label_buf));
        z52_ui_strlcat(ram->short_label_buf, zh ? "槽" : "S", (uint32_t)sizeof(ram->short_label_buf));
        return ram->short_label_buf;
    }
    return NULL;
}

z52_view_result_t z52_pcnnp_model_on_pick(
    uint32_t idx, const z52_file_ref_t *ref, const void *user_ctx) {
    (void)idx;
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_init_if_needed(st);

    z52_view_result_t res = {0};
    if (!ref) {
        (void)z52_pcnnp_restore_slots_request(st, ram, Z52_PCNNP_ALL_SLOTS_MASK);
        res.op = Z52_VIEW_RES_POP;
        res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
        return res;
    }

    uint32_t target_slot = 0u;
    if (user_ctx != Z52_FP_PICK_CONFIRMED &&
        z52_pcnnp_probe_live_overwrite_slot(st, ref, &target_slot)) {
        char prompt[48];
        char sfx[4];
        pcnnp_fmt_slot_prefix(sfx, (uint32_t)sizeof(sfx), target_slot);
        if (z52_ui_effective_lang() == FW_LANG_ZH) {
            z52_ui_strlcpy(prompt, "覆盖", (uint32_t)sizeof(prompt));
            z52_ui_strlcat(prompt, sfx, (uint32_t)sizeof(prompt));
            z52_ui_strlcat(prompt, "已有模型?", (uint32_t)sizeof(prompt));
        } else {
            z52_ui_strlcpy(prompt, "Overwrite ", (uint32_t)sizeof(prompt));
            z52_ui_strlcat(prompt, sfx, (uint32_t)sizeof(prompt));
            z52_ui_strlcat(prompt, " model?", (uint32_t)sizeof(prompt));
        }
        z52_ui_confirm_set_prompt(prompt);
        res.op = Z52_VIEW_RES_BEGIN_CONFIRM;
        res.post_nav = Z52_NAV_POP;
        res.param = target_slot;
        res.value = 1;
        res.dirty_mask = Z52_VIEW_DIRTY_ROW | Z52_VIEW_DIRTY_STATUS;
        return res;
    }

    const uint32_t pick_rc = z52_pcnnp_request_file_scan_ref(st, ref);
    if (pick_rc != Z52_PCNNP_ERR_OK && pick_rc != Z52_PCNNP_ERR_CANCELLED) {
        res.op = Z52_VIEW_RES_PUSH;
        res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
        return res;
    }
    res.op = Z52_VIEW_RES_POP;
    res.dirty_mask = Z52_VIEW_DIRTY_FULL | Z52_VIEW_DIRTY_TITLE;
    return res;
}

const char *z52_pcnnp_error_detail(uint32_t lang, char *buf, uint32_t cap) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_init_if_needed(st);
    if (!buf || cap == 0u) return "";
    const int zh = (lang == FW_LANG_ZH);
    const uint32_t err = __atomic_load_n(&st->last_error, __ATOMIC_ACQUIRE);

    buf[0] = '\0';
    if (ram->selected_name[0] != '\0') {
        z52_ui_strlcpy(buf, zh ? "文件:" : "File: ", cap);
        z52_ui_strlcat(buf, ram->selected_name, cap);
        z52_ui_strlcat(buf, "\n", cap);
    }

    const char *reason;
    switch (err) {
        case Z52_PCNNP_ERR_BAD_MAGIC:
            reason = zh ? "非PCNNP/Z8M1模型文件" : "Not a PCNNP/Z8M1 model file";
            break;
        case Z52_PCNNP_ERR_BAD_VER:
            reason = zh ? "模型头版本或保留字不符" : "Unsupported header version";
            break;
        case Z52_PCNNP_ERR_BAD_SIZE:
            reason = zh ? "文件大小与目标槽不符" : "File size mismatches slot";
            break;
        case Z52_PCNNP_ERR_BAD_CRC:
            reason = zh ? "CRC32校验失败(文件损坏)" : "CRC32 mismatch (corrupted)";
            break;
        case Z52_PCNNP_ERR_SHAPE_MISMATCH:
            reason = zh ? "无匹配的本机IPU槽位" : "No matching Z5 II IPU slot";
            break;
        case Z52_PCNNP_ERR_SKELETON:
            reason = zh ? "IPU指令结构不匹配" : "IPU instruction structure mismatch";
            break;
        case Z52_PCNNP_ERR_FP16_INVALID:
            reason = zh ? "FP16权重含非法数值" : "Invalid FP16 weight (NaN/Inf/subnormal)";
            break;
        case Z52_PCNNP_ERR_BAD_PADDING:
            reason = zh ? "文件校验数据错误" : "Non-zero file tail padding";
            break;
        case Z52_PCNNP_ERR_RECORDING:
            reason = zh ? "录像中无法切换模型" : "Cannot switch while recording";
            break;
        case Z52_PCNNP_ERR_IPU_BUSY:
            reason = zh ? "IPU正被占用,请重试" : "IPU busy, please retry";
            break;
        case Z52_PCNNP_ERR_STAGING_BUSY:
            reason = zh ? "暂存区被占用,请重试" : "Staging pool busy, retry";
            break;
        case Z52_PCNNP_ERR_NO_NPU_POOL:
            reason = zh ? "NPU内存池未准备好" : "NPU DRAM pool not ready";
            break;
        case Z52_PCNNP_ERR_READBACK_FAIL:
            reason = zh ? "写入回读校验失败,已自动还原" : "Write readback failed; restored ROM";
            break;
        case Z52_PCNNP_ERR_ROLLBACK_FAIL:
        case Z52_PCNNP_ERR_FAULT_ISOLATED:
            reason = zh ? "已触发保护隔离,请重启相机" : "Fault isolated; reboot camera";
            break;
        case Z52_PCNNP_ERR_STALE_MOUNT:
            reason = zh ? "存储卡已变更,请重新进入" : "Card changed; reopen menu";
            break;
        case Z52_PCNNP_ERR_IO_FAIL:
            reason = zh ? "读取SD卡文件失败" : "SD file read failed";
            break;
        default:
            reason = zh ? "模型校验未通过" : "Model validation failed";
            break;
    }
    z52_ui_strlcat(buf, reason, cap);
    z52_ui_strlcat(buf, zh ? "\n按←返回重选" : "\nPress L to go back", cap);
    return buf;
}

const char *z52_pcnnp_model_row_value(uint32_t lang, char *buf, uint32_t cap) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_init_if_needed(st);
    const int zh = (lang == FW_LANG_ZH);
    if (__atomic_load_n(&st->ipu.fault_isolated, __ATOMIC_ACQUIRE)) {
        return zh ? "错误隔离" : "FAULT";
    }
    if (__atomic_load_n(&ram->boot_restore_state, __ATOMIC_ACQUIRE) == Z52_PCNNP_RESTORE_RUNNING) {
        return zh ? "恢复中" : "Restoring";
    }
    if (__atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE)) {
        return zh ? "加载中" : "Loading";
    }
    if (__atomic_load_n(&st->ipu.rollback_pending, __ATOMIC_ACQUIRE)) {
        return zh ? "还原中" : "Restoring";
    }
    if (!st->sd_finished) {
        return "";
    }
    if (st->last_error == Z52_PCNNP_ERR_RECORDING) return zh ? "录制中" : "REC";
    if (st->last_error == Z52_PCNNP_ERR_CANCELLED) return zh ? "已取消" : "Cancel";
    if (st->last_error == Z52_PCNNP_ERR_IPU_BUSY) return zh ? "IPU占用" : "IPU Busy";
    if (st->last_error == Z52_PCNNP_ERR_STAGING_BUSY) return zh ? "PTP占用" : "Stage Busy";
    if (st->last_error == Z52_PCNNP_ERR_NO_NPU_POOL) return zh ? "NPU未准备" : "No NPU";
    if (st->last_error == Z52_PCNNP_ERR_READBACK_FAIL) return zh ? "校验回滚" : "Rolled Back";
    if (st->last_error == Z52_PCNNP_ERR_STALE_MOUNT ||
        (st->sd_drive != 0u &&
         (!(st->sd_mount_gen & 1u) ||
          z52_fs_mount_gen((char)st->sd_drive) != st->sd_mount_gen))) {
        return zh ? "卡已变更" : "Card Changed";
    }
    if (ram->selected_name[0] == '\0') {
        return st->last_error ? (zh ? "无效路径" : "Invalid") : "";
    }
    const uint32_t slot = (st->sd_slot < FW_PCNNP_SLOT_COUNT) ? st->sd_slot : 0u;
    const uint32_t slot_bit = 1u << slot;
    if (st->last_error == Z52_PCNNP_ERR_BAD_MAGIC || st->last_error == Z52_PCNNP_ERR_BAD_VER ||
        st->last_error == Z52_PCNNP_ERR_BAD_SIZE || st->last_error == Z52_PCNNP_ERR_IO_FAIL) {
        return zh ? "文件格式错" : "Bad File";
    }
    if (st->last_error == Z52_PCNNP_ERR_SHAPE_MISMATCH) {
        return zh ? "无匹配槽" : "No Slot";
    }
    pcnnp_fmt_slot_prefix(buf, cap, slot);
    if (st->last_error == Z52_PCNNP_ERR_SKELETON) {
        z52_ui_strlcat(buf, zh ? "(结构错)" : " (Skel)", cap);
    } else if (st->last_error == Z52_PCNNP_ERR_FP16_INVALID) {
        z52_ui_strlcat(buf, zh ? "(FP16错)" : " (FP16)", cap);
    } else if (st->sd_reject_mask || st->last_error) {
        z52_ui_strlcat(buf, zh ? "(失败)" : " (FAIL)", cap);
    } else if ((__atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE) & slot_bit) != 0u) {
        return "";
    } else if (st->sd_stock_mask) {
        z52_ui_strlcat(buf, zh ? "(同内置)" : " (Stock)", cap);
    } else {
        return "";
    }
    return buf;
}

const char *z52_pcnnp_slots_summary(uint32_t lang, char *buf, uint32_t cap) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_init_if_needed(st);
    const int zh = (lang == FW_LANG_ZH);
    const uint32_t live_cnt = pcnnp_popcount_slots(
        __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE));
    if (live_cnt == 0u) {
        const uint32_t saved_cnt = pcnnp_popcount_slots(
            __atomic_load_n(&ram->saved_mask, __ATOMIC_ACQUIRE));
        if (saved_cnt == 0u) {
            return zh ? "全部内置" : "All ROM";
        }
        if (!buf || cap < 12u) return "";
        if (zh) {
            z52_ui_strlcpy(buf, "已记忆", cap);
            char num[4];
            if (saved_cnt >= 10u) {
                num[0] = '1'; num[1] = '0'; num[2] = '\0';
            } else {
                num[0] = (char)('0' + saved_cnt); num[1] = '\0';
            }
            z52_ui_strlcat(buf, num, cap);
        } else {
            if (saved_cnt >= 10u) {
                z52_ui_strlcpy(buf, "10", cap);
            } else {
                buf[0] = (char)('0' + saved_cnt); buf[1] = '\0';
            }
            z52_ui_strlcat(buf, " Saved", cap);
        }
        return buf;
    }
    if (!buf || cap < 8u) return "";
    if (live_cnt >= 10u) {
        z52_ui_strlcpy(buf, "10/10", cap);
    } else {
        buf[0] = (char)('0' + live_cnt);
        buf[1] = '/';
        buf[2] = '1';
        buf[3] = '0';
        buf[4] = '\0';
    }
    z52_ui_strlcat(buf, zh ? "自定义" : " Custom", cap);
    return buf;
}

uint8_t z52_pcnnp_has_live(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_init_if_needed(st);
    const uint32_t active =
        __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE) |
        __atomic_load_n(&ram->saved_mask, __ATOMIC_ACQUIRE);
    return (active != 0u) ? 1u : 0u;
}

uint8_t z52_pcnnp_is_busy(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_init_if_needed(st);
    return (__atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&st->ipu.rollback_pending, __ATOMIC_ACQUIRE) != 0u) ? 1u : 0u;
}

const char *z52_pcnnp_restore_all_value(uint32_t lang, char *buf, uint32_t cap) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_init_if_needed(st);
    const int zh = (lang == FW_LANG_ZH);
    const uint32_t cnt = pcnnp_popcount_slots(
        __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE) |
        __atomic_load_n(&ram->saved_mask, __ATOMIC_ACQUIRE));
    if (cnt == 0u || !buf || cap < 8u) return "";
    if (cnt >= 10u) {
        z52_ui_strlcpy(buf, "10", cap);
    } else {
        buf[0] = (char)('0' + cnt);
        buf[1] = '\0';
    }
    z52_ui_strlcat(buf, zh ? "槽" : (cnt == 1u ? " slot" : " slots"), cap);
    return buf;
}

int z52_pcnnp_restore_all_action(void) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_init_if_needed(st);
    return z52_pcnnp_restore_slots_request(st, ram, Z52_PCNNP_ALL_SLOTS_MASK);
}

static uint8_t pcnnp_slot_is_active(uint32_t slot) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_init_if_needed(st);
    const uint32_t active =
        __atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE) |
        __atomic_load_n(&ram->saved_mask, __ATOMIC_ACQUIRE);
    return ((active & (1u << slot)) != 0u) ? 1u : 0u;
}

static const char *pcnnp_slot_value(uint32_t slot, uint32_t lang, char *buf, uint32_t cap) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_init_if_needed(st);
    const int zh = (lang == FW_LANG_ZH);
    const uint32_t bit = 1u << slot;
    if ((__atomic_load_n(&st->ipu.live_mask, __ATOMIC_ACQUIRE) & bit) != 0u) {
        if (ram->slot_name[slot][0] != '\0') {
            z52_ui_strlcpy(buf, ram->slot_name[slot], cap);
            return buf;
        }
        return zh ? "已生效" : "LIVE";
    }
    switch (ram->restore_slot_err[slot]) {
        case Z52_PCNNP_RERR_NO_CARD:      return zh ? "无卡" : "No Card";
        case Z52_PCNNP_RERR_CID_MISMATCH: return zh ? "卡不符" : "Card Mismatch";
        case Z52_PCNNP_RERR_NOT_FOUND:    return zh ? "未找到" : "Missing";
        case Z52_PCNNP_RERR_MODIFIED:     return zh ? "已修改" : "Modified";
        case Z52_PCNNP_RERR_INVALID:      return zh ? "加载失败" : "Load Fail";
        default: break;
    }
    if ((__atomic_load_n(&ram->saved_mask, __ATOMIC_ACQUIRE) & bit) != 0u) {
        return zh ? "已记忆" : "Saved";
    }
    return zh ? "内置" : "ROM";
}

static int pcnnp_slot_restore(uint32_t slot) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_init_if_needed(st);
    return z52_pcnnp_restore_slots_request(st, ram, 1u << slot);
}

#define PCNNP_DEFINE_SLOT_UI(s) \
    uint8_t z52_pcnnp_slot_is_stock_##s(void) { return (uint8_t)(!pcnnp_slot_is_active(s##u)); } \
    const char *z52_pcnnp_slot_value_##s(uint32_t lang, char *buf, uint32_t cap) { \
        return pcnnp_slot_value(s##u, lang, buf, cap); \
    } \
    int z52_pcnnp_slot_restore_##s(void) { return pcnnp_slot_restore(s##u); }

PCNNP_DEFINE_SLOT_UI(0)
PCNNP_DEFINE_SLOT_UI(1)
PCNNP_DEFINE_SLOT_UI(2)
PCNNP_DEFINE_SLOT_UI(3)
PCNNP_DEFINE_SLOT_UI(4)
PCNNP_DEFINE_SLOT_UI(5)
PCNNP_DEFINE_SLOT_UI(6)
PCNNP_DEFINE_SLOT_UI(7)
PCNNP_DEFINE_SLOT_UI(8)
PCNNP_DEFINE_SLOT_UI(9)
