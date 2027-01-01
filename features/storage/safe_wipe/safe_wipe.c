#include "safe_wipe.h"

/*
 * Worker-only filesystem traversal and deletion. No UI, no mutable globals,
 * no libc. A non-zero callback return stops the stock enumerator early.
 */

enum { SW_PREVIEW, SW_COMPARE, SW_VERIFY };

typedef struct sw_stats {
    uint32_t files;
    uint32_t partial;
    uint64_t bytes;
} sw_stats_t;

static int sw_str_eq_nocase_prefix(const char *a, const char *b, uint32_t n) {
    for (uint32_t i = 0u; i < n; i++) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'a' && ca <= 'z') ca = (char)(ca - ('a' - 'A'));
        if (cb >= 'a' && cb <= 'z') cb = (char)(cb - ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return 1;
}

static uint32_t sw_cstr_len(const char *s, uint32_t cap) {
    uint32_t n = 0u;
    while (n < cap && s[n] != '\0') n++;
    return n;
}

static int sw_is_media_name(const char *name) {
    static const char *const k_ext[] = {
        "NEF", "NRW", "JPG", "JPEG", "HIF", "HEIF", "TIF", "TIFF", "DNG",
        "MOV", "MP4", "NEV", "MTS", "M2TS", "AVI",
    };
    uint32_t n = sw_cstr_len(name, Z52_SAFE_WIPE_NAME_CAP);
    uint32_t dot = n;
    for (uint32_t i = n; i > 0u; i--) {
        if (name[i - 1u] == '.') {
            dot = i - 1u;
            break;
        }
    }
    if (dot == n || dot + 1u >= n) return 0;
    const char *ext = name + dot + 1u;
    uint32_t elen = n - dot - 1u;
    for (uint32_t i = 0u; i < (uint32_t)(sizeof(k_ext) / sizeof(k_ext[0])); i++) {
        const char *cand = k_ext[i];
        uint32_t clen = sw_cstr_len(cand, 8u);
        if (elen == clen && sw_str_eq_nocase_prefix(ext, cand, clen)) return 1;
    }
    return 0;
}

static int sw_name_char_ok(uint16_t ch) {
    if (ch < 0x20u || ch > 0x7eu) return 0;
    switch (ch) {
        case '"': case '*': case '/': case ':': case '<':
        case '>': case '?': case '\\': case '|':
            return 0;
        default:
            return 1;
    }
}

/*
 * Reopenable ASCII name from a native fw_fs_enum_dir entry. exFAT supplies
 * UTF-16LE LFN at +0x0E. FAT32 leaves that field empty, so use the 8.3 name
 * at +0x00. Non-ASCII names are deliberately refused rather than mangled.
 */
static int sw_entry_name(const uint8_t *e, char *out, uint32_t cap) {
    if (!e || !out || cap < 2u) return 0;
    const uint16_t first = (uint16_t)e[FW_FS_ENTRY_LFN_OFF] |
                           ((uint16_t)e[FW_FS_ENTRY_LFN_OFF + 1u] << 8u);
    uint32_t n = 0u;
    if (first != 0u) {
        int term = 0;
        for (uint32_t k = 0u; k + 1u < cap && k < 255u; k++) {
            const uint16_t ch = (uint16_t)e[FW_FS_ENTRY_LFN_OFF + k * 2u] |
                                ((uint16_t)e[FW_FS_ENTRY_LFN_OFF + k * 2u + 1u] << 8u);
            if (ch == 0u) {
                term = 1;
                break;
            }
            if (!sw_name_char_ok(ch)) return 0;
            out[n++] = (char)ch;
        }
        if (!term) return 0;
    } else {
        while (n + 1u < cap && n < FW_FS_ENTRY_LFN_OFF && e[n] != 0u) {
            const uint8_t ch = e[n];
            if (!sw_name_char_ok(ch)) return 0;
            out[n] = (char)ch;
            n++;
        }
        if (n >= FW_FS_ENTRY_LFN_OFF || e[n] != 0u) return 0;
    }
    out[n] = '\0';
    if (n == 0u || out[0] == ' ' || out[n - 1u] == ' ' || out[n - 1u] == '.') return 0;
    return 1;
}

static uint64_t sw_entry_size(const uint8_t *e) {
    uint64_t sz = 0ULL;
    for (uint32_t b = 0u; b < 8u; b++) {
        sz |= ((uint64_t)e[FW_FS_STAT_SIZE_LO_OFF + b]) << (b * 8u);
    }
    return sz;
}

static int sw_enum_ok(int32_t rc) {
    /* C1.20 returns 0x80000030 when the native enumerator reaches its
     * normal end-of-directory. Our callbacks only return non-zero on an
     * explicit error, so do not truncate a scan while accepting that normal
     * completion status (the same contract used by runtime/services/z52_fs.c
     * and z52_file_browse.c). */
    return rc == 0 || (uint32_t)rc == 0x80000030u;
}

static int sw_path_join(char *out, uint32_t cap, const char *parent, const char *name) {
    uint32_t pn = sw_cstr_len(parent, cap);
    uint32_t nn = sw_cstr_len(name, cap);
    if (pn == 0u || nn == 0u || pn + 1u + nn + 1u > cap) return 0;
    for (uint32_t i = 0u; i < pn; i++) out[i] = parent[i];
    out[pn] = '\\';
    for (uint32_t i = 0u; i < nn; i++) out[pn + 1u + i] = name[i];
    out[pn + 1u + nn] = '\0';
    /* "X:\" + relative path <= FW_FS_REL_PATH_MAX + NUL. */
    if (pn + 1u + nn > 3u + FW_FS_REL_PATH_MAX) return 0;
    return 1;
}


/* Include only unprotected regular files and directories. Reject all other
 * attribute bits, including read-only, hidden, system and volume labels. */
static int sw_allowed(uint8_t attr) {
    return (attr & ~(FW_FS_ATTR_ARCHIVE | FW_FS_ATTR_SUBDIR)) == 0u;
}

static int sw_equal(const uint8_t *a, const uint8_t *b, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) if (a[i] != b[i]) return 0;
    return 1;
}

static int sw_cid(char drive, uint8_t cid[16]) {
#ifdef Z52_SW_HOST_TEST
    extern int sw_host_cid(char, uint8_t *);
    return sw_host_cid(drive, cid);
#else
    return fw_be_sd_read_cid(drive, cid);
#endif
}

int z52_safe_wipe_current(uint32_t idx) {
    if (idx >= Z52_SAFE_WIPE_DRIVES || z52_safe_wipe_is_busy()) return 0;
    const sw_list_t *list = &z52_safe_wipe_ram()->lists[idx];
    uint8_t cid[16];
    return list->page && z52_safe_wipe_page() == list->page &&
           (!list->cid_valid ||
            (sw_cid(idx ? 'B' : 'A', cid) && sw_equal(list->cid, cid, sizeof(cid))));
}

static uint32_t sw_card_guard(char drive, uint32_t gen, const sw_list_t *list) {
    uint8_t cid[16];
    if (!(gen & 1u) || z52_fs_mount_gen(drive) != gen)
        return Z52_SAFE_WIPE_ERR_CHANGED;
    if (list->cid_valid &&
        (!sw_cid(drive, cid) || !sw_equal(cid, list->cid, sizeof(cid))))
        return Z52_SAFE_WIPE_ERR_CHANGED;
    return Z52_SAFE_WIPE_OK;
}

static uint32_t sw_guard(char drive, uint32_t gen, const sw_list_t *list) {
#ifdef Z52_SW_HOST_TEST
    extern int sw_host_still(void);
    if (sw_host_still()) return Z52_SAFE_WIPE_ERR_RECORDING;
#endif
    if (z52_cam_is_recording() || z52_cam_is_still_be_active()) return Z52_SAFE_WIPE_ERR_RECORDING;
    if (!list->page || z52_safe_wipe_page() != list->page ||
        !z52_cam_is_menu_or_pb() || z52_cam_is_playback_active())
        return Z52_SAFE_WIPE_ERR_LEFT_MENU;
    return sw_card_guard(drive, gen, list);
}

/* Read-only preview may finish after the operator leaves the page. During
 * compare/verify, every directory read also observes the full transaction
 * guard and aborts if the page visit, CID, mount or camera state changes. */
static uint32_t sw_scan_guard(char drive, uint32_t gen, const sw_list_t *list) {
    const z52_safe_wipe_cb_ctx_t *c = &z52_safe_wipe_ram()->cb;
    return (c->phase == SW_PREVIEW) ?
        sw_card_guard(drive, gen, list) : sw_guard(drive, gen, list);
}

static uint32_t sw_record(z52_safe_wipe_cb_ctx_t *c, const char *name, const uint8_t *entry) {
    char path[Z52_SAFE_WIPE_PATH_CAP];
    if (!sw_path_join(path, sizeof(path), c->dir, name)) return Z52_SAFE_WIPE_ERR_PARTIAL;
    uint32_t len = sw_cstr_len(path, sizeof(path)) + 1u;
    uint64_t size = sw_entry_size(entry);
    if (UINT64_MAX - c->total_bytes < size) return Z52_SAFE_WIPE_ERR_LIMIT;
    if (c->phase != SW_VERIFY) {
        sw_list_t *list = c->list;
        uint32_t n = 9u + len;
        if (c->offset > sizeof(list->records) - n) return Z52_SAFE_WIPE_ERR_LIMIT;
        uint8_t *dst = list->records + c->offset;
        const uint8_t *size_le = entry + FW_FS_STAT_SIZE_LO_OFF;
        if (c->phase == SW_PREVIEW) {
            z52_mem_copy64(dst, size_le, 8u);
            dst[8] = entry[FW_FS_ENTRY_ATTR_OFF];
            z52_mem_copy64(dst + 9, path, len);
        } else if (c->offset + n > list->used || !sw_equal(dst, size_le, 8u) ||
                   dst[8] != entry[FW_FS_ENTRY_ATTR_OFF] ||
                   !sw_equal(dst + 9, (const uint8_t *)path, len)) {
            return Z52_SAFE_WIPE_ERR_STALE;
        }
        c->offset += n;
    }
    c->total_files++;
    c->total_bytes += size;
    return Z52_SAFE_WIPE_OK;
}

static int32_t sw_count_cb(const void *entry) {
    z52_safe_wipe_cb_ctx_t *c = &z52_safe_wipe_ram()->cb;
    if (c->error) return 1;
    if (!entry) { c->error = Z52_SAFE_WIPE_ERR_IO; return 1; }
    const uint8_t *e = entry;
    uint8_t attr = e[FW_FS_ENTRY_ATTR_OFF];
    if (!sw_allowed(attr) || (attr & FW_FS_ATTR_SUBDIR)) return 0;
    char name[Z52_SAFE_WIPE_NAME_CAP];
    if (!sw_entry_name(e, name, sizeof(name))) { c->partial = 1u; return 0; }
    if (name[0] != '.' && sw_is_media_name(name)) c->error = sw_record(c, name, e);
    return c->error != 0u;
}

static int32_t sw_subdir_cb(const void *entry) {
    z52_safe_wipe_cb_ctx_t *c = &z52_safe_wipe_ram()->cb;
    if (c->error) return 1;
    if (!entry) { c->error = Z52_SAFE_WIPE_ERR_IO; return 1; }
    const uint8_t *e = entry;
    uint8_t attr = e[FW_FS_ENTRY_ATTR_OFF];
    if (!sw_allowed(attr) || !(attr & FW_FS_ATTR_SUBDIR) || c->got_name) return 0;
    if (c->skip_dirs) { --c->skip_dirs; return 0; }
    c->got_name = 1u;
    if (!sw_entry_name(e, c->child, sizeof(c->child))) {
        c->partial = 1u;
        c->child[0] = '\0';
    }
    return 0;
}

/* Never make nested filesystem calls from inside a native enum callback. */
static uint32_t sw_scan_dir(char drive, uint32_t gen, const char *dir, uint32_t depth) {
    z52_safe_wipe_cb_ctx_t *c = &z52_safe_wipe_ram()->cb;
    if (depth > Z52_SAFE_WIPE_MAX_DEPTH) return Z52_SAFE_WIPE_ERR_PARTIAL;
    uint32_t rc = sw_scan_guard(drive, gen, c->list);
    if (rc) return rc;
    if (fw_fs_dir_exists(dir) != 0) return Z52_SAFE_WIPE_ERR_IO;
    z52_mem_copy64(c->dir, dir, sw_cstr_len(dir, sizeof(c->dir)) + 1u);
    int32_t erc = fw_fs_enum_dir(dir, FW_FS_DIR_ATTR_ALL, sw_count_cb);
    if (c->error) return c->error;
    if (!sw_enum_ok(erc)) return Z52_SAFE_WIPE_ERR_IO;
    for (uint32_t index = 0; ; index++) {
        rc = sw_scan_guard(drive, gen, c->list);
        if (rc) return rc;
        c->skip_dirs = index;
        c->got_name = 0u;
        erc = fw_fs_enum_dir(dir, FW_FS_DIR_ATTR_ALL, sw_subdir_cb);
        if (c->error) return c->error;
        if (!sw_enum_ok(erc)) return Z52_SAFE_WIPE_ERR_IO;
        if (!c->got_name) break;
        if (!c->child[0] || c->child[0] == '.') continue;
        char child[Z52_SAFE_WIPE_PATH_CAP];
        if (!sw_path_join(child, sizeof(child), dir, c->child)) return Z52_SAFE_WIPE_ERR_PARTIAL;
        rc = sw_scan_dir(drive, gen, child, depth + 1u);
        if (rc) return rc;
    }
    return Z52_SAFE_WIPE_OK;
}

static uint32_t sw_scan(uint32_t idx, uint32_t gen, uint32_t phase, sw_stats_t *stats) {
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    sw_list_t *list = &ram->lists[idx];
    z52_safe_wipe_cb_ctx_t *c = &ram->cb;
    char root[] = "A:\\DCIM";
    if (idx) root[0] = 'B';
    z52_mem_zero(c, sizeof(*c));
    c->list = list;
    c->phase = phase;
    uint32_t rc = sw_scan_dir(root[0], gen, root, 0u);
    if (!rc) rc = sw_scan_guard(root[0], gen, list);
    if (!rc && phase == SW_COMPARE && (c->offset != list->used || c->partial))
        rc = Z52_SAFE_WIPE_ERR_STALE;
    if (!rc && phase == SW_PREVIEW) list->used = c->offset;
    stats->files = c->total_files;
    stats->bytes = c->total_bytes;
    stats->partial = c->partial;
    return rc;
}

static void sw_scan_one(uint32_t idx) {
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    z52_safe_wipe_summary_t *s = &ram->state.summary[idx];
    sw_list_t *list = &ram->lists[idx];
    z52_mem_zero(s, sizeof(*s));
    list->used = 0;
    list->page = ram->request_page;
    list->cid_valid = 0u;
    char drive = idx ? 'B' : 'A';
    s->mount_gen = z52_fs_mount_gen(drive);
    if (!(s->mount_gen & 1u)) {
        s->state = Z52_SAFE_WIPE_ST_UNMOUNTED;
        return;
    }
    list->cid_valid = sw_cid(drive, list->cid) ? 1u : 0u;
    sw_stats_t stats = {0};
    uint32_t rc = sw_scan(idx, s->mount_gen, SW_PREVIEW, &stats);
    s->last_err = rc;
    s->state = rc ? Z52_SAFE_WIPE_ST_ERROR : Z52_SAFE_WIPE_ST_OK;
    s->partial = rc || stats.partial;
    s->files = stats.files;
    s->bytes = stats.bytes;
}

/* Revalidate every component independently of the original directory walk. */
static int sw_path_ok(char drive, const char *path, uint32_t len) {
    if (len <= 8u || len > FW_FS_REL_PATH_MAX + 3u || path[0] != drive ||
        !sw_equal((const uint8_t *)path + 1, (const uint8_t *)":\\DCIM\\", 7u)) return 0;
    uint32_t start = 8u;
    for (uint32_t i = start; i <= len; ++i) {
        if (i == len || path[i] == '\\') {
            if (i == start || i - start >= Z52_SAFE_WIPE_NAME_CAP ||
                path[start] == '.' || path[start] == ' ' || path[i-1] == '.' || path[i-1] == ' ') return 0;
            if (i == len) return sw_is_media_name(path + start);
            start = i + 1u;
        } else if (!sw_name_char_ok((uint8_t)path[i])) return 0;
    }
    return 0;
}

/* Iterate exclusively over the immutable list. Never discover new targets
 * once the preflight pass has finished. All path operations are slot-specific. */
static uint32_t sw_apply(uint32_t idx, uint32_t gen, z52_safe_wipe_summary_t *s) {
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    const sw_list_t *list = &ram->lists[idx];
    const char drive = idx ? 'B' : 'A';
    if (list->used > sizeof(list->records)) return Z52_SAFE_WIPE_ERR_STALE;
    /* Fail before touching the first item if DCIM became inaccessible
     * between preflight and the start of the delete transaction. */
    char root[] = "A:\\DCIM";
    root[0] = drive;
    if (fw_fs_dir_exists(root) != 0) return Z52_SAFE_WIPE_ERR_IO;
    for (uint32_t off = 0; off < list->used;) {
        uint32_t rc = sw_guard(drive, gen, list);
        if (rc) return rc;
        if (list->used - off < 10u || s->last_deleted >= s->files) return Z52_SAFE_WIPE_ERR_STALE;
        const uint8_t *rec = list->records + off;
        const char *path = (const char *)rec + 9;
        uint32_t left = list->used - off - 9u;
        uint32_t n = sw_cstr_len(path, left);
        if (n == left || !sw_path_ok(drive, path, n)) return Z52_SAFE_WIPE_ERR_STALE;
        uint8_t *st = ram->stat_buf;
        z52_mem_zero(st, FW_FS_STAT_BUF_SIZE);
        st[FW_FS_ENTRY_ATTR_OFF] = 0xffu;
        z52_fs_dcache_clean(st, FW_FS_STAT_BUF_SIZE);
        int32_t sr = fw_fs_stat(path, st);
        z52_fs_dcache_inv(st, FW_FS_STAT_BUF_SIZE);
        if (sr != 0) return Z52_SAFE_WIPE_ERR_IO;
        uint8_t attr = st[FW_FS_ENTRY_ATTR_OFF];
        if (!sw_allowed(attr) || (attr & FW_FS_ATTR_SUBDIR) || attr != rec[8] ||
            !sw_equal(st + FW_FS_STAT_SIZE_LO_OFF, rec, 8)) return Z52_SAFE_WIPE_ERR_STALE;
        rc = sw_guard(drive, gen, list);
        if (rc) return rc;
        if (fw_fs_unlink(path) != 0) return Z52_SAFE_WIPE_ERR_UNLINK;
        s->last_deleted++;
        s->last_bytes += sw_entry_size(st);
        ram->state.progress_done = s->last_deleted;
        ram->state.progress_bytes = s->last_bytes;
        off += n + 10u;
    }
    if (s->last_deleted != s->files || s->last_bytes != s->bytes) return Z52_SAFE_WIPE_ERR_PARTIAL;
    return sw_guard(drive, gen, list);
}

static void sw_clear_one(uint32_t idx, uint32_t gen) {
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    z52_safe_wipe_summary_t *s = &ram->state.summary[idx];
    sw_stats_t stats = {0};
    uint32_t rc = sw_scan(idx, gen, SW_COMPARE, &stats);
    if (!rc && (stats.files != s->files || stats.bytes != s->bytes)) rc = Z52_SAFE_WIPE_ERR_STALE;
    if (!rc) rc = sw_apply(idx, gen, s);
    if (!rc) {
        rc = sw_scan(idx, gen, SW_VERIFY, &stats);
        if (!rc && (stats.files || stats.partial)) rc = Z52_SAFE_WIPE_ERR_PARTIAL;
    }
    s->last_err = rc;
    s->partial = rc != 0;
    s->state = rc ? Z52_SAFE_WIPE_ST_ERROR : Z52_SAFE_WIPE_ST_OK;
    if (!rc) {
        s->files = 0;
        s->bytes = 0;
    }
    ram->lists[idx].used = 0;
}

void z52_safe_wipe_init(void) {
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    if (ram->state.magic == Z52_SAFE_WIPE_MAGIC &&
        ram->state.version == Z52_SAFE_WIPE_VERSION) return;
    /* BuildPlan already clears the arena. Only the valid lengths and
     * ownership fields have to be reset here, never the running stack. */
    z52_mem_zero(&ram->state, sizeof(ram->state));
    ram->request_page = 0;
    for (uint32_t i = 0; i < Z52_SAFE_WIPE_DRIVES; ++i) {
        ram->lists[i].used = 0;
        ram->lists[i].page = 0;
    }
    ram->state.version = Z52_SAFE_WIPE_VERSION;
#if defined(__aarch64__)
    __asm__ volatile("dmb ishst" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
    ram->state.magic = Z52_SAFE_WIPE_MAGIC;
}

static void sw_worker_entry(uintptr_t ctx) {
    (void)ctx;
    for (;;) {
        z52_safe_wipe_service_once();
        (void)z52_rtos_wait_signal_ms(500u);
    }
}

static int sw_ensure_worker(void) {
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    const z52_rtos_task_cfg_t cfg = {
        .entry = sw_worker_entry,
        .ctx = 0u,
        .stack = ram->stack,
        .stack_bytes = sizeof(ram->stack),
        .prio = FW_RTOS_PRIO_BG_LOW,
        .cpu_hint = FW_RTOS_CPU_WORKER,
    };
    return z52_rtos_task_spawn_once(&ram->state.worker, &cfg);
}

static void sw_wake_worker(void) {
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    const int32_t tid = z52_rtos_task_id(&ram->state.worker);
    if (tid > 0) (void)z52_rtos_signal(tid);
}

void z52_safe_wipe_service_once(void) {
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    uint32_t queued = 1u;
    if (!__atomic_compare_exchange_n(&ram->state.busy, &queued, 2u, 0,
                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;

    const uint32_t op = ram->state.op;
    if (op == Z52_SAFE_WIPE_OP_SCAN_BOTH) {
        sw_scan_one(0u);
        sw_scan_one(1u);
    } else if (op == Z52_SAFE_WIPE_OP_CLEAR_ONE) {
        const uint32_t idx = ram->state.target_idx;
        if (idx < Z52_SAFE_WIPE_DRIVES) {
            sw_clear_one(idx, ram->state.target_gen);
        }
    }
    ram->state.op = Z52_SAFE_WIPE_OP_NONE;
    __atomic_store_n(&ram->state.busy, 0u, __ATOMIC_RELEASE);
}

uint8_t z52_safe_wipe_is_busy(void) {
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    if (ram->state.magic != Z52_SAFE_WIPE_MAGIC) return 0u;
    return (__atomic_load_n(&ram->state.busy, __ATOMIC_ACQUIRE) != 0u) ? 1u : 0u;
}

z52_safe_wipe_summary_t *z52_safe_wipe_summary(uint32_t idx) {
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    if (ram->state.magic != Z52_SAFE_WIPE_MAGIC) z52_safe_wipe_init();
    return (idx < Z52_SAFE_WIPE_DRIVES) ? &ram->state.summary[idx] : NULL;
}

static int sw_begin(uint32_t op, uint32_t idx, uint32_t gen) {
    z52_safe_wipe_init();
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    uint64_t page = z52_safe_wipe_page();
    if (!page) return Z52_SAFE_WIPE_ERR_LEFT_MENU;
    uint32_t idle = 0;
    if (!__atomic_compare_exchange_n(&ram->state.busy, &idle, 3u, 0,
                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return Z52_SAFE_WIPE_ERR_BUSY;
    ram->request_page = page;
    ram->state.op = op;
    ram->state.target_idx = idx;
    ram->state.target_gen = gen;
    ram->state.progress_total = 0u;
    ram->state.progress_done = 0u;
    ram->state.progress_bytes = 0ULL;
    if (op == Z52_SAFE_WIPE_OP_CLEAR_ONE && idx < Z52_SAFE_WIPE_DRIVES) {
        ram->state.progress_total = ram->state.summary[idx].files;
    }
    if (sw_ensure_worker() != 0) {
        ram->state.op = Z52_SAFE_WIPE_OP_NONE;
        for (uint32_t i = 0u; i < Z52_SAFE_WIPE_DRIVES; i++) {
            ram->state.summary[i].state = Z52_SAFE_WIPE_ST_ERROR;
            ram->state.summary[i].last_err = Z52_SAFE_WIPE_ERR_TASK;
        }
        __atomic_store_n(&ram->state.busy, 0u, __ATOMIC_RELEASE);
        return Z52_SAFE_WIPE_ERR_TASK;
    }
    __atomic_store_n(&ram->state.busy, 1u, __ATOMIC_RELEASE);
    sw_wake_worker();
    return Z52_SAFE_WIPE_OK;
}

int z52_safe_wipe_start_scan(void) {
    return sw_begin(Z52_SAFE_WIPE_OP_SCAN_BOTH, 0u, 0u);
}

int z52_safe_wipe_can_clear(uint32_t idx) {
    if (idx >= Z52_SAFE_WIPE_DRIVES) return 0;
    z52_safe_wipe_summary_t *s = z52_safe_wipe_summary(idx);
    if (!s || __atomic_load_n(&z52_safe_wipe_ram()->state.busy, __ATOMIC_ACQUIRE) != 0u) return 0;
    if (s->state != Z52_SAFE_WIPE_ST_OK || s->files == 0u || s->partial != 0u ||
        s->last_err != Z52_SAFE_WIPE_OK) return 0;
    const char drive = (idx == 0u) ? 'A' : 'B';
    const sw_list_t *list = &z52_safe_wipe_ram()->lists[idx];
    return list->used && sw_guard(drive, s->mount_gen, list) == Z52_SAFE_WIPE_OK;
}

int z52_safe_wipe_start_clear(uint32_t idx) {
    if (!z52_safe_wipe_can_clear(idx)) return Z52_SAFE_WIPE_ERR_ARG;
    z52_safe_wipe_summary_t *s = z52_safe_wipe_summary(idx);
    return sw_begin(Z52_SAFE_WIPE_OP_CLEAR_ONE, idx, s->mount_gen);
}
