#include "safe_wipe.h"
#include "z52_widgets.h"

/*
 * Declarative PanelWidget callbacks for 安全清卡 / Safe card wipe.
 * All getters/actions run in camera menu task context. Only bounded waits
 * are allowed here; media deletion always runs on safe_wipe's own worker.
 */

/* One non-zero token identifies this visit to the custom setup page. The
 * ViewStack session generation survives the native confirmation dialog and
 * advances on close or re-entry, including when another custom page opened.
 * Do not require a particular stack depth here: hardware can still be in the
 * native menu while its display state changes during layout transitions.
 * The token gates UI eligibility. The generated PanelWidget also wires
 * z52_safe_wipe_menu_exit as its explicit teardown callback; that callback,
 * not hardware display flags or redraw-prone session state, cancels a live
 * delete when the user actually leaves this panel. */
uint64_t z52_safe_wipe_page(void) {
#ifdef Z52_SW_HOST_TEST
    extern z52_view_stack_t sw_host_stack;
    const z52_view_stack_t *vs = &sw_host_stack;
#else
    const z52_view_stack_t *vs = z52_ui_view_stack();
#endif
    const uint32_t session = __atomic_load_n(&vs->session_gen, __ATOMIC_ACQUIRE);
    return session;
}

static void sw_buf_putc(char *buf, uint32_t cap, uint32_t *pos, char c) {
    if (*pos + 1u >= cap) return;
    buf[*pos] = c;
    (*pos)++;
    buf[*pos] = '\0';
}

static void sw_buf_puts(char *buf, uint32_t cap, uint32_t *pos, const char *s) {
    while (*s != '\0') sw_buf_putc(buf, cap, pos, *s++);
}

static void sw_buf_putu(char *buf, uint32_t cap, uint32_t *pos, uint32_t v) {
    char tmp[11];
    uint32_t n = 0u;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v != 0u && n < (uint32_t)sizeof(tmp));
    while (n > 0u) sw_buf_putc(buf, cap, pos, tmp[--n]);
}

static void sw_buf_put_size(char *buf, uint32_t cap, uint32_t *pos, uint64_t bytes) {
    if (bytes >= (1ULL << 30)) {
        const uint64_t whole = bytes >> 30;
        const uint64_t rem = bytes & ((1ULL << 30) - 1ULL);
        const uint32_t tenth = (uint32_t)((rem * 10ULL) >> 30);
        if (whole <= 0xFFFFFFFFULL) sw_buf_putu(buf, cap, pos, (uint32_t)whole);
        sw_buf_putc(buf, cap, pos, '.');
        sw_buf_putc(buf, cap, pos, (char)('0' + tenth));
        sw_buf_putc(buf, cap, pos, 'G');
    } else if (bytes >= (1ULL << 20)) {
        uint32_t mib = (uint32_t)(bytes >> 20);
        if (mib <= 0xFFFFFFFFu) sw_buf_putu(buf, cap, pos, mib);
        sw_buf_putc(buf, cap, pos, 'M');
    } else if (bytes >= 1024ULL) {
        uint32_t kib = (uint32_t)(bytes >> 10);
        if (kib <= 0xFFFFFFFFu) sw_buf_putu(buf, cap, pos, kib);
        sw_buf_putc(buf, cap, pos, 'K');
    } else {
        uint32_t b = (bytes <= 0xFFFFFFFFULL) ? (uint32_t)bytes : 0xFFFFFFFFu;
        sw_buf_putu(buf, cap, pos, b);
        sw_buf_putc(buf, cap, pos, 'B');
    }
}

static void sw_put_literal(char *buf, uint32_t cap, const char *s) {
    if (!buf || cap == 0u) return;
    uint32_t pos = 0u;
    buf[0] = '\0';
    sw_buf_puts(buf, cap, &pos, s);
}

uint32_t z52_safe_wipe_menu_get(void) {
    return (z52_safe_wipe_is_busy() != 0u) ? 1u : 0u;
}

const char *z52_safe_wipe_short_label(uint32_t idx) {
    (void)idx;
    if (z52_safe_wipe_is_busy() != 0u) {
        return (z52_ui_effective_lang() == FW_LANG_ZH) ? "清卡中" : "Wiping";
    }
    return NULL;
}

static const char *sw_card_value(uint32_t idx, uint32_t lang, char *buf, uint32_t cap) {
    if (!buf || cap == 0u) return "";
    const int zh = (lang == FW_LANG_ZH);
    buf[0] = '\0';
    if (idx >= Z52_SAFE_WIPE_DRIVES) return buf;
    if (z52_safe_wipe_is_busy() != 0u) {
        sw_put_literal(buf, cap, zh ? "处理中" : "Working");
        return buf;
    }

    const z52_safe_wipe_summary_t *s = z52_safe_wipe_summary(idx);
    if (!s) return buf;
    if (s->state == Z52_SAFE_WIPE_ST_UNSCANNED) {
        return zh ? "未扫描" : "Not scanned";
    }
    if (s->state == Z52_SAFE_WIPE_ST_UNMOUNTED) {
        return zh ? "未插卡" : "No card";
    }
    if (s->state == Z52_SAFE_WIPE_ST_ERROR) {
        if (s->last_deleted > 0u) {
            uint32_t pos = 0u;
            sw_buf_puts(buf, cap, &pos, zh ? "已删" : "Stopped ");
            sw_buf_putu(buf, cap, &pos, s->last_deleted);
            if (s->last_err == Z52_SAFE_WIPE_ERR_CHANGED)
                sw_buf_puts(buf, cap, &pos, zh ? "项/卡变更" : " done/changed");
            else if (s->last_err == Z52_SAFE_WIPE_ERR_LEFT_MENU)
                sw_buf_puts(buf, cap, &pos, zh ? "项/已取消" : " done/cancel");
            else if (s->last_err == Z52_SAFE_WIPE_ERR_RECORDING)
                sw_buf_puts(buf, cap, &pos, zh ? "项/相机占用" : " done/busy");
            else if (s->last_err == Z52_SAFE_WIPE_ERR_PARTIAL)
                sw_buf_puts(buf, cap, &pos, zh ? "项/部分" : " done/partial");
            else if (s->last_err == Z52_SAFE_WIPE_ERR_STALE)
                sw_buf_puts(buf, cap, &pos, zh ? "项/请重扫" : " done/rescan");
            else if (s->last_err == Z52_SAFE_WIPE_ERR_IO)
                sw_buf_puts(buf, cap, &pos, zh ? "项/读取失败" : " done/io");
            else if (s->last_err == Z52_SAFE_WIPE_ERR_LIMIT)
                sw_buf_puts(buf, cap, &pos, zh ? "项/文件过多" : " done/limit");
            else
                sw_buf_puts(buf, cap, &pos, zh ? "项/操作失败" : " done/failed");
            return buf;
        }
        if (s->last_err == Z52_SAFE_WIPE_ERR_CHANGED) {
            return zh ? "卡已变更" : "Card changed";
        }
        if (s->last_err == Z52_SAFE_WIPE_ERR_RECORDING) {
            return zh ? "相机占用" : "Camera busy";
        }
        if (s->last_err == Z52_SAFE_WIPE_ERR_TASK) {
            return zh ? "启动失败" : "Start failed";
        }
        if (s->last_err == Z52_SAFE_WIPE_ERR_LIMIT) return zh ? "文件过多" : "List full";
        if (s->last_err == Z52_SAFE_WIPE_ERR_LEFT_MENU) return zh ? "已取消" : "Cancelled";
        if (s->last_err == Z52_SAFE_WIPE_ERR_IO) return zh ? "读取失败" : "Read failed";
        if (s->last_err == Z52_SAFE_WIPE_ERR_STALE) {
            return zh ? "请重扫" : "Rescan";
        }
        return zh ? "操作失败" : "Failed";
    }

    const char drive = (idx == 0u) ? 'A' : 'B';
    if ((s->mount_gen & 1u) == 0u || z52_fs_mount_gen(drive) != s->mount_gen) {
        return zh ? "需重扫" : "Rescan";
    }
    if (s->files && !z52_safe_wipe_current(idx)) return zh ? "请重扫" : "Rescan";
    if (s->files > 0u) {
        uint32_t pos = 0u;
        sw_buf_putu(buf, cap, &pos, s->files);
        sw_buf_puts(buf, cap, &pos, zh ? "项 " : " ");
        sw_buf_put_size(buf, cap, &pos, s->bytes);
        if (s->partial != 0u) sw_buf_puts(buf, cap, &pos, zh ? " 部分" : " part");
        return buf;
    }
    if (s->last_deleted > 0u) {
        uint32_t pos = 0u;
        sw_buf_puts(buf, cap, &pos, zh ? "已清" : "Cleared ");
        sw_buf_putu(buf, cap, &pos, s->last_deleted);
        sw_buf_puts(buf, cap, &pos, zh ? " 请重启" : "; reboot");
        return buf;
    }
    return (s->partial != 0u)
        ? (zh ? "部分未识别" : "Unsupported items")
        : (zh ? "无照片视频" : "Empty");
}

const char *z52_safe_wipe_card_value_a(uint32_t lang, char *buf, uint32_t cap) {
    return sw_card_value(0u, lang, buf, cap);
}

const char *z52_safe_wipe_card_value_b(uint32_t lang, char *buf, uint32_t cap) {
    return sw_card_value(1u, lang, buf, cap);
}

uint8_t z52_safe_wipe_clear_a_disabled(void) {
    return z52_safe_wipe_can_clear(0u) ? 0u : 1u;
}

uint8_t z52_safe_wipe_clear_b_disabled(void) {
    return z52_safe_wipe_can_clear(1u) ? 0u : 1u;
}

static void sw_wait_idle_ms(uint32_t timeout_ms) {
    const uint32_t steps = (timeout_ms + 9u) / 10u;
    for (uint32_t i = 0u; i < steps; i++) {
        if (z52_safe_wipe_is_busy() == 0u) return;
        z52_rtos_sleep_ms(10u);
    }
}

int z52_safe_wipe_action_scan(void) {
    const int rc = z52_safe_wipe_start_scan();
    if (rc != Z52_SAFE_WIPE_OK) return Z52_COMMIT_ERR_REJECTED;
    sw_wait_idle_ms(Z52_SAFE_WIPE_UI_SCAN_MS);
    return Z52_COMMIT_OK;
}

int z52_safe_wipe_action_clear_a(void) {
    const int rc = z52_safe_wipe_start_clear(0u);
    if (rc != Z52_SAFE_WIPE_OK) return Z52_COMMIT_ERR_REJECTED;
    sw_wait_idle_ms(Z52_SAFE_WIPE_UI_CLEAR_MS);
    return Z52_COMMIT_OK;
}

int z52_safe_wipe_action_clear_b(void) {
    const int rc = z52_safe_wipe_start_clear(1u);
    if (rc != Z52_SAFE_WIPE_OK) return Z52_COMMIT_ERR_REJECTED;
    sw_wait_idle_ms(Z52_SAFE_WIPE_UI_CLEAR_MS);
    return Z52_COMMIT_OK;
}
