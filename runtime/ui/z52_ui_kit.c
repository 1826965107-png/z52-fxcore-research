#include "z52_ui_kit.h"

/* ---- 1. UI Formatting Helpers (string primitives live in runtime/services/z52_str.c) ---- */

uint32_t z52_ui_fmt_i32(char *dst, uint32_t cap, int32_t val, int force_plus) {
    if (!dst || cap == 0u) return 0u;
    dst[0] = '\0';
    uint32_t pos = 0u;
    uint32_t mag;
    if (val < 0) {
        if (pos + 1u < cap) dst[pos++] = '-';
        /* Wide negation safe for INT32_MIN */
        mag = (uint32_t)(-(int64_t)val);
    } else {
        if (force_plus && val > 0 && pos + 1u < cap) {
            dst[pos++] = '+';
        }
        mag = (uint32_t)val;
    }
    dst[pos] = '\0';
    if (pos < cap) {
        pos += z52_fmt_u32(dst + pos, cap - pos, mag, 1u);
    }
    return pos;
}

/* The formatter returns an empty string for unavailable slots. Freeze the
 * mapping until the next open so a rescan cannot redirect a pending pick. */
void z52_ui_pager_open(const z52_ui_pager_desc_t *desc) {
    z52_ui_shared_ram_t *r = z52_ui_ram();
    r->pager_owner = desc;
    r->count = r->cursor = 0u;
    uint32_t active = desc->get_active();
    for (uint32_t i = 0; i < desc->total_items && i < sizeof(r->slots); ++i) {
        desc->format_item(i, r->row_buf, sizeof(r->row_buf));
        if (!r->row_buf[0]) continue;
        if (i == active) r->cursor = r->count;
        r->slots[r->count++] = (uint8_t)i;
    }
}

int z52_ui_pager_pick(const z52_ui_pager_desc_t *desc, uint32_t row) {
    z52_ui_shared_ram_t *r = z52_ui_ram();
    if (!desc || !desc->on_select || r->pager_owner != desc || row >= r->count) {
        return Z52_COMMIT_ERR_REJECTED;
    }
    return desc->on_select(r->slots[row]);
}

const char *z52_ui_pager_row_label(const z52_ui_pager_desc_t *desc, uint32_t row) {
    z52_ui_shared_ram_t *r = z52_ui_ram();
    if (r->pager_owner != desc || row >= r->count) return NULL;
    desc->format_item(r->slots[row], r->row_buf, sizeof(r->row_buf));
    return r->row_buf;
}

const char *z52_ui_asset_error_text(int32_t rc, uint32_t lang) {
    int zh = (lang == FW_LANG_ZH) ? 1 : 0;
    switch (rc) {
    case Z52_ASSET_OK:                  return zh ? "完成" : "Done";
    case Z52_ASSET_ERR_BUSY:            return zh ? "处理中" : "Busy";
    case Z52_ASSET_ERR_RECORDING:       return zh ? "录制中不可写入" : "Recording active";
    case Z52_ASSET_ERR_STALE_MOUNT:     return zh ? "存储卡已变更" : "Card changed";
    case Z52_ASSET_ERR_CROSS_VOLUME:    return zh ? "仅限同卡操作" : "Same card only";
    case Z52_ASSET_ERR_IN_USE:          return zh ? "正在使用，请先切换" : "In use, switch first";
    case Z52_ASSET_ERR_SLOT_CHANGED:    return zh ? "目标槽位已变更" : "Slot changed";
    case Z52_ASSET_ERR_SOURCE_CHANGED:  return zh ? "源文件已变更" : "Source changed";
    case Z52_ASSET_ERR_NO_SPACE:        return zh ? "空间不足" : "Not enough space";
    case Z52_ASSET_ERR_READONLY:        return zh ? "只读文件" : "Read-only";
    case Z52_ASSET_ERR_FORMAT:          return zh ? "文件格式无效" : "Invalid format";
    case Z52_ASSET_ERR_VERIFY:          return zh ? "校验失败" : "Verify failed";
    case Z52_ASSET_ERR_RECOVERY_NEEDED: return zh ? "请检查存储卡与槽位" : "Check card & slot";
    case Z52_ASSET_ERR_COMMITTED_STALE: return zh ? "已保存，请重新扫描" : "Saved, please rescan";
    case Z52_ASSET_ERR_CANCELLED:       return zh ? "操作已取消" : "Cancelled";
    case Z52_ASSET_ERR_PATH_TOO_LONG:   return zh ? "路径过长" : "Path too long";
    case Z52_ASSET_ERR_NOT_FOUND:       return zh ? "文件不存在" : "Not found";
    case Z52_ASSET_ERR_UNSUPPORTED:     return zh ? "不支持的格式" : "Unsupported";
    case Z52_ASSET_ERR_AMBIGUOUS:       return zh ? "请重新选择" : "Please reselect";
    default:                            return zh ? "写入失败" : "Write error";
    }
}

void z52_ui_format_drive_tag(char drive, uint32_t lang, char *buf, uint32_t cap) {
    if (!buf || cap == 0u) return;
    int zh = (lang == FW_LANG_ZH) ? 1 : 0;
    if (drive == 'A' || drive == 'a') {
        z52_strlcpy(buf, zh ? "A 卡" : "Card A", cap);
    } else if (drive == 'B' || drive == 'b') {
        z52_strlcpy(buf, zh ? "B 卡" : "Card B", cap);
    } else if (drive == 'Q' || drive == 'q') {
        z52_strlcpy(buf, zh ? "测试卡" : "VFS Q", cap);
    } else {
        z52_strlcpy(buf, zh ? "存储卡" : "Card", cap);
    }
}
