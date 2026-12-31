#include "safe_wipe.h"

/*
 * Worker-only filesystem traversal and deletion. No UI, no mutable globals,
 * no libc. A non-zero callback return stops the stock enumerator early.
 */

enum {
    SW_CB_COUNT_MEDIA = 1u,
    SW_CB_COLLECT_MEDIA = 2u,
    SW_CB_NTH_SUBDIR = 3u,
};

typedef struct sw_stats {
    uint32_t files;
    uint32_t deleted;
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
        while (n + 1u < cap && n < 15u && e[n] != 0u) {
            const uint8_t ch = e[n];
            if (!sw_name_char_ok(ch)) return 0;
            out[n] = (char)ch;
            n++;
        }
    }
    out[n] = '\0';
    if (n == 0u || out[0] == ' ' || out[n - 1u] == ' ') return 0;
    if ((n == 1u && out[0] == '.') ||
        (n == 2u && out[0] == '.' && out[1] == '.')) return 0;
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
    return rc == 0 || (uint32_t)rc == 0x80000030u;
}

static int32_t sw_count_cb(const void *entry) {
    if (!entry) return 0;
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    const uint8_t *e = (const uint8_t *)entry;
    const uint8_t attr = e[FW_FS_ENTRY_ATTR_OFF];
    if ((attr & (FW_FS_ATTR_SUBDIR | 0x08u)) != 0u) return 0;

    char name[Z52_SAFE_WIPE_NAME_CAP];
    if (!sw_entry_name(e, name, (uint32_t)sizeof(name))) {
        ram->cb.partial = 1u;
        return 0;
    }
    if (!sw_is_media_name(name)) return 0;

    const uint64_t sz = sw_entry_size(e);
    ram->cb.total_files++;
    if (UINT64_MAX - ram->cb.total_bytes < sz) {
        ram->cb.total_bytes = UINT64_MAX;
    } else {
        ram->cb.total_bytes += sz;
    }
    return 0;
}

static int32_t sw_collect_cb(const void *entry) {
    if (!entry) return 0;
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    const uint8_t *e = (const uint8_t *)entry;
    const uint8_t attr = e[FW_FS_ENTRY_ATTR_OFF];
    if ((attr & (FW_FS_ATTR_SUBDIR | 0x08u)) != 0u) return 0;

    char name[Z52_SAFE_WIPE_NAME_CAP];
    if (!sw_entry_name(e, name, (uint32_t)sizeof(name))) {
        ram->cb.partial = 1u;
        return 0;
    }
    if (!sw_is_media_name(name)) return 0;
    if (ram->cb.count >= Z52_SAFE_WIPE_BATCH) return 1;

    const uint32_t i = ram->cb.count++;
    for (uint32_t k = 0u; k < Z52_SAFE_WIPE_NAME_CAP; k++) {
        ram->cb.names[i][k] = name[k];
        if (name[k] == '\0') break;
    }
    ram->cb.sizes[i] = sw_entry_size(e);
    return (ram->cb.count >= Z52_SAFE_WIPE_BATCH) ? 1 : 0;
}

static int32_t sw_subdir_cb(const void *entry) {
    if (!entry) return 0;
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    const uint8_t *e = (const uint8_t *)entry;
    const uint8_t attr = e[FW_FS_ENTRY_ATTR_OFF];
    if ((attr & FW_FS_ATTR_SUBDIR) == 0u || (attr & 0x08u) != 0u) return 0;

    char name[Z52_SAFE_WIPE_NAME_CAP];
    const int valid = sw_entry_name(e, name, (uint32_t)sizeof(name));
    if (ram->cb.skip_dirs > 0u) {
        ram->cb.skip_dirs--;
        return 0;
    }
    ram->cb.got_name = 1u;
    if (!valid) {
        ram->cb.partial = 1u;
        ram->cb.names[0][0] = '\0';
        return 1;
    }
    for (uint32_t k = 0u; k < Z52_SAFE_WIPE_NAME_CAP; k++) {
        ram->cb.names[0][k] = name[k];
        if (name[k] == '\0') break;
    }
    return 1;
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

static uint32_t sw_abort_reason(char drive, uint32_t expected_gen, int require_menu) {
    if (z52_cam_is_recording() || z52_cam_is_still_be_active()) {
        return Z52_SAFE_WIPE_ERR_RECORDING;
    }
    /* Mutating cleanup may only continue while our menu is still on screen.
     * Leaving the menu is the operator's cancel gesture and gets the camera
     * back to a live shooting state before the next unlink. */
    if (require_menu && !z52_cam_is_menu_or_pb()) {
        return Z52_SAFE_WIPE_ERR_LEFT_MENU;
    }
    if ((expected_gen & 1u) == 0u || z52_fs_mount_gen(drive) != expected_gen) {
        return Z52_SAFE_WIPE_ERR_CHANGED;
    }
    return Z52_SAFE_WIPE_OK;
}

/* Scan one directory recursively; never modifies the card. */
static uint32_t sw_scan_dir(
    char drive, uint32_t gen, const char *dir, uint32_t depth,
    sw_stats_t *stats) {
    uint32_t rc = sw_abort_reason(drive, gen, 0);
    if (rc != Z52_SAFE_WIPE_OK) return rc;
    if (depth > Z52_SAFE_WIPE_MAX_DEPTH) {
        stats->partial = 1u;
        return Z52_SAFE_WIPE_OK;
    }
    if (fw_fs_dir_exists(dir) != 0) return Z52_SAFE_WIPE_OK;

    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    ram->cb.partial = 0u;
    ram->cb.total_files = 0u;
    ram->cb.total_bytes = 0ULL;
    const int32_t erc = fw_fs_enum_dir(dir, FW_FS_DIR_ATTR_ALL, sw_count_cb);
    if (!sw_enum_ok(erc)) return Z52_SAFE_WIPE_ERR_IO;
    if (ram->cb.partial != 0u) stats->partial = 1u;
    if (UINT32_MAX - stats->files < ram->cb.total_files) {
        stats->files = UINT32_MAX;
    } else {
        stats->files += ram->cb.total_files;
    }
    if (UINT64_MAX - stats->bytes < ram->cb.total_bytes) {
        stats->bytes = UINT64_MAX;
    } else {
        stats->bytes += ram->cb.total_bytes;
    }

    for (uint32_t index = 0u; ; index++) {
        rc = sw_abort_reason(drive, gen, 0);
        if (rc != Z52_SAFE_WIPE_OK) return rc;
        ram->cb.skip_dirs = index;
        ram->cb.got_name = 0u;
        ram->cb.partial = 0u;
        ram->cb.names[0][0] = '\0';
        const int32_t drc = fw_fs_enum_dir(dir, FW_FS_DIR_ATTR_ALL, sw_subdir_cb);
        if (!sw_enum_ok(drc)) return Z52_SAFE_WIPE_ERR_IO;
        if (ram->cb.partial != 0u) stats->partial = 1u;
        if (ram->cb.got_name == 0u) break;
        if (ram->cb.names[0][0] == '\0') continue;

        char child[Z52_SAFE_WIPE_PATH_CAP];
        if (!sw_path_join(child, (uint32_t)sizeof(child), dir, ram->cb.names[0])) {
            stats->partial = 1u;
            continue;
        }
        rc = sw_scan_dir(drive, gen, child, depth + 1u, stats);
        if (rc != Z52_SAFE_WIPE_OK) return rc;
    }
    return Z52_SAFE_WIPE_OK;
}

static void sw_scan_one(uint32_t idx) {
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    z52_safe_wipe_summary_t *s = &ram->state.summary[idx];
    for (uint32_t i = 0u; i < sizeof(*s); i++) ((uint8_t *)s)[i] = 0u;
    const char drive = (idx == 0u) ? 'A' : 'B';
    const uint32_t gen = z52_fs_mount_gen(drive);
    s->mount_gen = gen;
    if ((gen & 1u) == 0u) {
        s->state = Z52_SAFE_WIPE_ST_UNMOUNTED;
        return;
    }

    uint32_t rc = sw_abort_reason(drive, gen, 0);
    if (rc != Z52_SAFE_WIPE_OK) {
        s->state = Z52_SAFE_WIPE_ST_ERROR;
        s->last_err = rc;
        return;
    }

    char root[Z52_SAFE_WIPE_PATH_CAP];
    root[0] = drive; root[1] = ':'; root[2] = '\\';
    root[3] = 'D'; root[4] = 'C'; root[5] = 'I'; root[6] = 'M'; root[7] = '\0';
    sw_stats_t stats = {0u, 0u, 0u, 0ULL};
    rc = sw_scan_dir(drive, gen, root, 0u, &stats);
    if (rc == Z52_SAFE_WIPE_OK) rc = sw_abort_reason(drive, gen, 0);
    if (rc == Z52_SAFE_WIPE_OK) {
        s->state = Z52_SAFE_WIPE_ST_OK;
        s->files = stats.files;
        s->bytes = stats.bytes;
        s->partial = stats.partial ? 1u : 0u;
        s->last_err = Z52_SAFE_WIPE_OK;
    } else {
        s->state = Z52_SAFE_WIPE_ST_ERROR;
        s->last_err = rc;
        s->partial = 1u;
    }
}

/*
 * Delete media files directly in one directory, then recurse through its
 * subdirectories by ordinal. Directories themselves are preserved. Unknown
 * files stay in place, so index-based subdirectory traversal stays stable.
 */
static uint32_t sw_delete_dir(
    char drive, uint32_t gen, const char *dir, uint32_t depth, sw_stats_t *stats) {
    uint32_t rc = sw_abort_reason(drive, gen, 1);
    if (rc != Z52_SAFE_WIPE_OK) return rc;
    if (depth > Z52_SAFE_WIPE_MAX_DEPTH) {
        stats->partial = 1u;
        return Z52_SAFE_WIPE_OK;
    }
    if (fw_fs_dir_exists(dir) != 0) return Z52_SAFE_WIPE_OK;

    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    for (;;) {
        rc = sw_abort_reason(drive, gen, 1);
        if (rc != Z52_SAFE_WIPE_OK) return rc;
        ram->cb.count = 0u;
        ram->cb.partial = 0u;
        const int32_t erc = fw_fs_enum_dir(dir, FW_FS_DIR_ATTR_ALL, sw_collect_cb);
        if (!sw_enum_ok(erc)) return Z52_SAFE_WIPE_ERR_IO;
        if (ram->cb.partial != 0u) stats->partial = 1u;
        const uint32_t n = ram->cb.count;
        if (n == 0u) break;

        uint32_t removed = 0u;
        for (uint32_t i = 0u; i < n; i++) {
            rc = sw_abort_reason(drive, gen, 1);
            if (rc != Z52_SAFE_WIPE_OK) return rc;
            char path[Z52_SAFE_WIPE_PATH_CAP];
            if (!sw_path_join(path, (uint32_t)sizeof(path), dir, ram->cb.names[i])) {
                stats->partial = 1u;
                continue;
            }
            if (fw_fs_unlink(path) != 0) return Z52_SAFE_WIPE_ERR_UNLINK;
            removed++;
            stats->deleted++;
            if (UINT64_MAX - stats->bytes < ram->cb.sizes[i]) {
                stats->bytes = UINT64_MAX;
            } else {
                stats->bytes += ram->cb.sizes[i];
            }
            ram->state.progress_done++;
            ram->state.progress_bytes = stats->bytes;
        }
        /* An overlong path cannot be opened and remains in the next scan.
         * Never spin on such entries; report the wipe as incomplete. */
        if (removed == 0u) break;
    }

    for (uint32_t index = 0u; ; index++) {
        rc = sw_abort_reason(drive, gen, 1);
        if (rc != Z52_SAFE_WIPE_OK) return rc;
        ram->cb.skip_dirs = index;
        ram->cb.got_name = 0u;
        ram->cb.partial = 0u;
        ram->cb.names[0][0] = '\0';
        const int32_t drc = fw_fs_enum_dir(dir, FW_FS_DIR_ATTR_ALL, sw_subdir_cb);
        if (!sw_enum_ok(drc)) return Z52_SAFE_WIPE_ERR_IO;
        if (ram->cb.partial != 0u) stats->partial = 1u;
        if (ram->cb.got_name == 0u) break;
        if (ram->cb.names[0][0] == '\0') continue;

        char child[Z52_SAFE_WIPE_PATH_CAP];
        if (!sw_path_join(child, (uint32_t)sizeof(child), dir, ram->cb.names[0])) {
            stats->partial = 1u;
            continue;
        }
        rc = sw_delete_dir(drive, gen, child, depth + 1u, stats);
        if (rc != Z52_SAFE_WIPE_OK) return rc;
    }
    return Z52_SAFE_WIPE_OK;
}

static void sw_clear_one(uint32_t idx, uint32_t expected_gen) {
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    z52_safe_wipe_summary_t *s = &ram->state.summary[idx];
    const char drive = (idx == 0u) ? 'A' : 'B';
    sw_stats_t stats = {0u, 0u, 0u, 0ULL};
    uint32_t rc = sw_abort_reason(drive, expected_gen, 1);
    char root[Z52_SAFE_WIPE_PATH_CAP];
    root[0] = drive; root[1] = ':'; root[2] = '\\';
    root[3] = 'D'; root[4] = 'C'; root[5] = 'I'; root[6] = 'M'; root[7] = '\0';
    if (rc == Z52_SAFE_WIPE_OK) {
        /*
         * The preview may have been taken before leaving the menu, shooting
         * more frames and returning. Re-count immediately before mutating and
         * refuse deletion if either count or total bytes changed. This makes
         * the confirmation describe the same media set that will be removed.
         */
        sw_stats_t now = {0u, 0u, 0u, 0ULL};
        rc = sw_scan_dir(drive, expected_gen, root, 0u, &now);
        if (rc == Z52_SAFE_WIPE_OK &&
            (now.partial != 0u || now.files != s->files || now.bytes != s->bytes)) {
            rc = Z52_SAFE_WIPE_ERR_STALE;
        }
    }
    if (rc == Z52_SAFE_WIPE_OK) {
        rc = sw_delete_dir(drive, expected_gen, root, 0u, &stats);
    }
    if (rc == Z52_SAFE_WIPE_OK) rc = sw_abort_reason(drive, expected_gen, 1);
    if (rc == Z52_SAFE_WIPE_OK && stats.partial != 0u) rc = Z52_SAFE_WIPE_ERR_PARTIAL;

    s->last_deleted = stats.deleted;
    s->last_bytes = stats.bytes;
    if (rc == Z52_SAFE_WIPE_OK) {
        s->state = Z52_SAFE_WIPE_ST_OK;
        s->mount_gen = expected_gen;
        s->files = 0u;
        s->bytes = 0ULL;
        s->partial = stats.partial ? 1u : 0u;
        s->last_err = Z52_SAFE_WIPE_OK;
    } else {
        s->state = Z52_SAFE_WIPE_ST_ERROR;
        s->files = 0u;
        s->bytes = 0ULL;
        s->partial = 1u;
        s->last_err = rc;
    }
}

void z52_safe_wipe_init(void) {
    z52_safe_wipe_ram_t *ram = z52_safe_wipe_ram();
    if (ram->state.magic == Z52_SAFE_WIPE_MAGIC &&
        ram->state.version == Z52_SAFE_WIPE_VERSION) return;
    uint8_t *p = (uint8_t *)ram;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(*ram); i++) p[i] = 0u;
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
    if (ram->state.magic != Z52_SAFE_WIPE_MAGIC) z52_safe_wipe_init();
    if (__atomic_load_n(&ram->state.busy, __ATOMIC_ACQUIRE) == 0u) return;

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
    if (__atomic_load_n(&ram->state.busy, __ATOMIC_ACQUIRE) != 0u) {
        return Z52_SAFE_WIPE_ERR_BUSY;
    }
    ram->state.op = op;
    ram->state.target_idx = idx;
    ram->state.target_gen = gen;
    ram->state.progress_total = 0u;
    ram->state.progress_done = 0u;
    ram->state.progress_bytes = 0ULL;
    if (op == Z52_SAFE_WIPE_OP_CLEAR_ONE && idx < Z52_SAFE_WIPE_DRIVES) {
        ram->state.progress_total = ram->state.summary[idx].files;
    }
    __atomic_store_n(&ram->state.busy, 1u, __ATOMIC_RELEASE);
    if (sw_ensure_worker() != 0) {
        __atomic_store_n(&ram->state.busy, 0u, __ATOMIC_RELEASE);
        ram->state.op = Z52_SAFE_WIPE_OP_NONE;
        for (uint32_t i = 0u; i < Z52_SAFE_WIPE_DRIVES; i++) {
            ram->state.summary[i].state = Z52_SAFE_WIPE_ST_ERROR;
            ram->state.summary[i].last_err = Z52_SAFE_WIPE_ERR_TASK;
        }
        return Z52_SAFE_WIPE_ERR_TASK;
    }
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
    if ((s->mount_gen & 1u) == 0u || z52_fs_mount_gen(drive) != s->mount_gen) return 0;
    return sw_abort_reason(drive, s->mount_gen, 1) == Z52_SAFE_WIPE_OK;
}

int z52_safe_wipe_start_clear(uint32_t idx) {
    if (!z52_safe_wipe_can_clear(idx)) return Z52_SAFE_WIPE_ERR_ARG;
    z52_safe_wipe_summary_t *s = z52_safe_wipe_summary(idx);
    return sw_begin(Z52_SAFE_WIPE_OP_CLEAR_ONE, idx, s->mount_gen);
}
