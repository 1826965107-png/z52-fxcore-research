#include "z52_file_browse.h"
#include "z52_crc32.h"
#include "z52_str.h"

#ifndef Z52_FILE_BROWSE_HOST_STANDALONE
#include "fw_api.h"
#include "fw_platform_backend.h"
#include "z52_fs.h"
#include "z52_mem.h"
#ifndef Z52_RAM_FILE_BROWSE_VA
#error "Z52_RAM_FILE_BROWSE_VA must be provided by generated z52_ram_slots.h"
#endif
#endif

#define Z52_BROWSE_DEFAULT_TIMEOUT_US  500000ULL /* 500 ms bounded scan budget */
#define Z52_BROWSE_MAX_RAW_ENTRIES     2048u     /* Hard guard against runaway FAT directories */

/* ---- Internal Pure Helpers (zero libc, zero writable statics) ---- */

static void fb_zero(void *dst, uint32_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (uint32_t i = 0u; i < n; i++) p[i] = 0u;
}

static void fb_copy(void *dst, const void *src, uint32_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0u; i < n; i++) d[i] = s[i];
}

static int fb_bytes_eq(const uint8_t *a, const uint8_t *b, uint32_t n) {
    for (uint32_t i = 0u; i < n; i++) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

static uint32_t fb_strlen(const char *s) {
    uint32_t n = 0u;
    if (!s) return 0u;
    while (s[n] != '\0') n++;
    return n;
}

static char fb_to_upper(char c) {
    if (c >= 'a' && c <= 'z') return (char)(c - ('a' - 'A'));
    return c;
}

static int fb_is_digit(char c) {
    return (c >= '0' && c <= '9') ? 1 : 0;
}

#ifndef Z52_FILE_BROWSE_HOST_STANDALONE
static int fb_strcasecmp_n(const char *a, const char *b, uint32_t n) {
    for (uint32_t i = 0u; i < n; i++) {
        char ca = fb_to_upper(a[i]);
        char cb = fb_to_upper(b[i]);
        if (ca != cb) return (int)(uint8_t)ca - (int)(uint8_t)cb;
        if (ca == '\0') return 0;
    }
    return 0;
}
#endif

static int fb_ends_with_nocase(const char *s, const char *suffix_list) {
    if (!suffix_list || suffix_list[0] == '\0') return 1;
    if (!s) return 0;
    uint32_t sl = fb_strlen(s);
    const char *p = suffix_list;
    while (*p != '\0') {
        while (*p == ';') p++;
        if (*p == '\0') break;
        const char *q = p;
        while (*q != '\0' && *q != ';') q++;
        uint32_t xl = (uint32_t)(q - p);
        if (xl > 0u && sl >= xl) {
            int match = 1;
            for (uint32_t i = 0u; i < xl; i++) {
                if (fb_to_upper(s[sl - xl + i]) != fb_to_upper(p[i])) {
                    match = 0;
                    break;
                }
            }
            if (match) return 1;
        }
        p = q;
    }
    return 0;
}

char z52_browse_norm_drive(char drive) {
    drive = fb_to_upper(drive);
    if (drive == 'A' || drive == 'B' || drive == 'Q') return drive;
    return '\0';
}

/* ---- Path Validation, Traversal Rejection & Bounded Joining (<= 127 B) ---- */

int z52_path_validate_segment(const char *seg) {
    if (!seg || seg[0] == '\0') return 0;
    if (seg[0] == '.' && (seg[1] == '\0' || (seg[1] == '.' && seg[2] == '\0'))) {
        return 0;
    }
    uint32_t len = 0u;
    while (seg[len] != '\0') {
        unsigned char c = (unsigned char)seg[len];
        if (c < 0x20u || c == '/' || c == '\\' || c == ':' ||
            c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            return 0;
        }
        len++;
        if (len >= Z52_FILE_REF_PATH_MAX) return 0;
    }
    /* Reject trailing dot/space anomalies on FAT/exFAT that could alias */
    if (seg[len - 1u] == ' ') return 0;
    return 1;
}

int z52_path_validate_rel(const char *rel, char *norm_out, uint32_t cap) {
    if (!rel) return 0;
    if (rel[0] == '\0') {
        if (norm_out && cap > 0u) norm_out[0] = '\0';
        return 1;
    }
    /* Reject leading separators or drive prefixes ("A:...", "\...", "/...") */
    if (rel[0] == '\\' || rel[0] == '/') return 0;
    if (rel[1] == ':') return 0;

    char tmp[Z52_FILE_REF_PATH_MAX];
    uint32_t out_pos = 0u;
    const char *p = rel;

    while (*p != '\0') {
        char seg[Z52_FILE_REF_PATH_MAX];
        uint32_t slen = 0u;
        while (*p != '\0' && *p != '\\' && *p != '/') {
            if (slen + 1u >= sizeof(seg)) return 0;
            seg[slen++] = *p++;
        }
        seg[slen] = '\0';
        if (!z52_path_validate_segment(seg)) return 0;

        if (out_pos > 0u) {
            if (out_pos + 1u >= Z52_FILE_REF_PATH_MAX) return 0;
            tmp[out_pos++] = '\\';
        }
        if (out_pos + slen >= Z52_FILE_REF_PATH_MAX) return 0;
        for (uint32_t i = 0u; i < slen; i++) tmp[out_pos++] = seg[i];

        if (*p == '\\' || *p == '/') {
            p++;
            if (*p == '\0') return 0; /* Reject trailing separator */
        }
    }
    tmp[out_pos] = '\0';

    if (norm_out) {
        if (out_pos + 1u > cap) return 0; /* Never silently truncate! */
        fb_copy(norm_out, tmp, out_pos + 1u);
    }
    return 1;
}

int z52_path_join_bounded(const char *base, const char *seg, char *out, uint32_t cap) {
    if (!out || cap == 0u) return 0;
    char norm_base[Z52_FILE_REF_PATH_MAX];
    char norm_seg[Z52_FILE_REF_PATH_MAX];
    if (!z52_path_validate_rel(base ? base : "", norm_base, sizeof(norm_base))) return 0;
    if (!z52_path_validate_rel(seg ? seg : "", norm_seg, sizeof(norm_seg))) return 0;

    uint32_t blen = fb_strlen(norm_base);
    uint32_t slen = fb_strlen(norm_seg);
    uint32_t need = blen + slen + ((blen > 0u && slen > 0u) ? 1u : 0u);
    if (need >= Z52_FILE_REF_PATH_MAX || need + 1u > cap) {
        return 0; /* Strictly reject > 127 B or buffer overflow (no silent truncation) */
    }
    uint32_t pos = 0u;
    if (blen > 0u) {
        fb_copy(out, norm_base, blen);
        pos += blen;
    }
    if (blen > 0u && slen > 0u) {
        out[pos++] = '\\';
    }
    if (slen > 0u) {
        fb_copy(out + pos, norm_seg, slen);
        pos += slen;
    }
    out[pos] = '\0';
    return 1;
}

int z52_path_pop_segment(char *path) {
    if (!path || path[0] == '\0') return 0;
    uint32_t len = fb_strlen(path);
    while (len > 0u) {
        len--;
        if (path[len] == '\\' || path[len] == '/') {
            path[len] = '\0';
            return 1;
        }
    }
    path[0] = '\0';
    return 1;
}

uint32_t z52_dir_entry_identity_hash(int is_dir, const char *name, const char *short_name) {
    uint32_t crc = Z52_CRC32_INIT;
    uint8_t tag = is_dir ? 0xD1u : 0xF1u;
    crc = z52_crc32_update(crc, &tag, 1u);
    if (name) {
        for (uint32_t i = 0u; name[i] != '\0'; i++) {
            uint8_t c = (uint8_t)fb_to_upper(name[i]);
            crc = z52_crc32_update(crc, &c, 1u);
        }
    }
    uint8_t sep = 0x1Fu;
    crc = z52_crc32_update(crc, &sep, 1u);
    if (short_name) {
        for (uint32_t i = 0u; short_name[i] != '\0'; i++) {
            uint8_t c = (uint8_t)fb_to_upper(short_name[i]);
            crc = z52_crc32_update(crc, &c, 1u);
        }
    }
    uint32_t h = z52_crc32_final(crc);
    return (h == 0u) ? 1u : h;
}

int32_t z52_file_ref_build(
    char                   drive,
    uint32_t               mount_gen,
    const uint8_t          cid[16],
    int                    has_cid,
    const char            *root_dir,
    const char            *sub_dir,
    const char            *short_sub_dir,
    uint8_t                depth,
    const z52_dir_entry_t *entry,
    z52_file_ref_t        *out_ref) {
    if (!root_dir || !entry || !out_ref) return Z52_ASSET_ERR_ARG;
    char drv = z52_browse_norm_drive(drive);
    if (drv == '\0' || (mount_gen & 1u) == 0u) return Z52_ASSET_ERR_STALE_MOUNT;
    if (!z52_path_validate_segment(entry->name)) return Z52_ASSET_ERR_PATH_TOO_LONG;

    char norm_root[Z52_FILE_REF_ROOT_MAX];
    if (!z52_path_validate_rel(root_dir, norm_root, sizeof(norm_root))) {
        return Z52_ASSET_ERR_PATH_TOO_LONG;
    }

    char rel_path[Z52_FILE_REF_PATH_MAX];
    if (!z52_path_join_bounded(sub_dir ? sub_dir : "", entry->name, rel_path, sizeof(rel_path))) {
        return Z52_ASSET_ERR_PATH_TOO_LONG;
    }

    /* Validate full relative path ("<root>\\<rel>") also fits strictly within 127 B */
    char check_total[Z52_FILE_REF_PATH_MAX];
    if (!z52_path_join_bounded(norm_root, rel_path, check_total, sizeof(check_total))) {
        return Z52_ASSET_ERR_PATH_TOO_LONG;
    }

    char short_rel[Z52_FILE_REF_PATH_MAX];
    short_rel[0] = '\0';
    uint8_t flags = (uint8_t)(entry->flags & (Z52_FREF_F_DIR | Z52_FREF_F_HAS_LFN | Z52_FREF_F_READONLY | Z52_FREF_F_UNOPENABLE_LFN));
    if (entry->short_name[0] != '\0' && z52_path_validate_segment(entry->short_name)) {
        const char *sbase = (short_sub_dir && short_sub_dir[0] != '\0')
            ? short_sub_dir
            : (sub_dir ? sub_dir : "");
        char check_short_total[Z52_FILE_REF_PATH_MAX];
        if (z52_path_join_bounded(sbase, entry->short_name, short_rel, sizeof(short_rel)) &&
            z52_path_join_bounded(norm_root, short_rel, check_short_total, sizeof(check_short_total))) {
            flags |= Z52_FREF_F_HAS_SHORT;
        } else {
            short_rel[0] = '\0';
        }
    }

    /* 03a3_assets.md: If LFN was truncated or non-ASCII, ONLY confirmed SFN may be opened;
     * never silently open a truncated/mangled LFN! */
    if ((flags & Z52_FREF_F_UNOPENABLE_LFN) != 0u) {
        if ((flags & Z52_FREF_F_HAS_SHORT) == 0u || short_rel[0] == '\0') {
            return Z52_ASSET_ERR_PATH_TOO_LONG;
        }
        z52_strlcpy(rel_path, short_rel, sizeof(rel_path));
        if (!z52_path_join_bounded(norm_root, rel_path, check_total, sizeof(check_total))) {
            return Z52_ASSET_ERR_PATH_TOO_LONG;
        }
    }

    fb_zero(out_ref, (uint32_t)sizeof(*out_ref));
    out_ref->drive         = drv;
    out_ref->flags         = flags;
    out_ref->depth         = depth;
    out_ref->mount_gen     = mount_gen;
    out_ref->size          = entry->size;
    out_ref->identity_hash = entry->identity_hash
        ? entry->identity_hash
        : z52_dir_entry_identity_hash((flags & Z52_FREF_F_DIR) != 0u, entry->name, entry->short_name);
    if (has_cid && cid) {
        fb_copy(out_ref->cid, cid, Z52_FILE_REF_CID_LEN);
        out_ref->flags |= Z52_FREF_F_HAS_CID;
    }
    z52_strlcpy(out_ref->root_dir, norm_root, sizeof(out_ref->root_dir));
    z52_strlcpy(out_ref->rel_path, rel_path, sizeof(out_ref->rel_path));
    z52_strlcpy(out_ref->short_rel_path, short_rel, sizeof(out_ref->short_rel_path));
    z52_strlcpy(out_ref->display_name, entry->name, sizeof(out_ref->display_name));

    /* Compute deterministic source fingerprint from path + size + mount_gen */
    uint32_t crc = Z52_CRC32_INIT;
    crc = z52_crc32_update(crc, &drv, 1u);
    crc = z52_crc32_update(crc, &mount_gen, (uint32_t)sizeof(mount_gen));
    crc = z52_crc32_update(crc, &entry->size, (uint32_t)sizeof(entry->size));
    crc = z52_crc32_update(crc, check_total, fb_strlen(check_total));
    out_ref->src_ver = z52_crc32_final(crc);
    return Z52_ASSET_OK;
}

int32_t z52_file_ref_format_rel(
    const z52_file_ref_t *ref, int use_short, char *out, uint32_t cap) {
    if (!ref || !out || cap == 0u) return Z52_ASSET_ERR_ARG;
    const char *rel = ref->rel_path;
    if (use_short) {
        if ((ref->flags & Z52_FREF_F_HAS_SHORT) == 0u || ref->short_rel_path[0] == '\0') {
            return Z52_ASSET_ERR_NOT_FOUND;
        }
        rel = ref->short_rel_path;
    }
    if (!z52_path_join_bounded(ref->root_dir, rel, out, cap)) {
        return Z52_ASSET_ERR_PATH_TOO_LONG;
    }
    return Z52_ASSET_OK;
}

int32_t z52_file_ref_format_full(
    const z52_file_ref_t *ref, int use_short, char *out, uint32_t cap) {
    if (!ref || !out || cap < 5u) return Z52_ASSET_ERR_ARG;
    char drv = z52_browse_norm_drive(ref->drive);
    if (drv == '\0') return Z52_ASSET_ERR_ARG;
    char rel_buf[Z52_FILE_REF_PATH_MAX];
    int32_t rc = z52_file_ref_format_rel(ref, use_short, rel_buf, sizeof(rel_buf));
    if (rc != Z52_ASSET_OK) return rc;
    uint32_t rlen = fb_strlen(rel_buf);
    if (rlen == 0u || rlen + 4u > cap) return Z52_ASSET_ERR_PATH_TOO_LONG;
    out[0] = drv;
    out[1] = ':';
    out[2] = '\\';
    fb_copy(out + 3u, rel_buf, rlen + 1u);
    return Z52_ASSET_OK;
}

/* ---- Deterministic Natural Sort (Dirs First, Natural Numbers, Reproducible Tie-Break) ---- */

int z52_file_browse_natcmp(const char *a, const char *b) {
    if (!a && !b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    const char *pa = a;
    const char *pb = b;
    int first_tie = 0;

    while (*pa != '\0' && *pb != '\0') {
        if (fb_is_digit(*pa) && fb_is_digit(*pb)) {
            /* Strip leading zeros while preserving raw digit count as tie-breaker */
            const char *za = pa;
            const char *zb = pb;
            while (*pa == '0') pa++;
            while (*pb == '0') pb++;
            const char *da = pa;
            const char *db = pb;
            while (fb_is_digit(*pa)) pa++;
            while (fb_is_digit(*pb)) pb++;
            uint32_t la = (uint32_t)(pa - da);
            uint32_t lb = (uint32_t)(pb - db);
            if (la != lb) return (la < lb) ? -1 : 1;
            for (uint32_t i = 0u; i < la; i++) {
                if (da[i] != db[i]) return (da[i] < db[i]) ? -1 : 1;
            }
            /* Numerically equal: break tie deterministically by leading zero count */
            if (first_tie == 0) {
                uint32_t ta = (uint32_t)(pa - za);
                uint32_t tb = (uint32_t)(pb - zb);
                if (ta != tb) first_tie = (ta < tb) ? -1 : 1;
            }
            continue;
        }
        char ca = fb_to_upper(*pa);
        char cb = fb_to_upper(*pb);
        if (ca != cb) return (int)(uint8_t)ca - (int)(uint8_t)cb;
        if (first_tie == 0 && *pa != *pb) {
            first_tie = (int)(uint8_t)(*pa) - (int)(uint8_t)(*pb);
        }
        pa++;
        pb++;
    }
    if (*pa != *pb) return (*pa == '\0') ? -1 : 1;
    return first_tie;
}

static int fb_entry_cmp(const z52_dir_entry_t *a, const z52_dir_entry_t *b) {
    int adir = (a->flags & Z52_FREF_F_DIR) ? 1 : 0;
    int bdir = (b->flags & Z52_FREF_F_DIR) ? 1 : 0;
    if (adir != bdir) return adir ? -1 : 1; /* Directories ALWAYS first */

    int nc = z52_file_browse_natcmp(a->name, b->name);
    if (nc != 0) return nc;

    /* Deterministic tie-breaker for identical display names */
    int sc = z52_file_browse_natcmp(a->short_name, b->short_name);
    if (sc != 0) return sc;
    if (a->size != b->size) return (a->size < b->size) ? -1 : 1;
    if (a->identity_hash != b->identity_hash) {
        return (a->identity_hash < b->identity_hash) ? -1 : 1;
    }
    return 0;
}

static void fb_sift_down(z52_dir_entry_t *arr, uint32_t start, uint32_t end) {
    uint32_t root = start;
    while (root * 2u + 1u < end) {
        uint32_t child = root * 2u + 1u;
        uint32_t swap = root;
        if (fb_entry_cmp(&arr[swap], &arr[child]) < 0) swap = child;
        if (child + 1u < end && fb_entry_cmp(&arr[swap], &arr[child + 1u]) < 0) {
            swap = child + 1u;
        }
        if (swap == root) return;
        z52_dir_entry_t tmp = arr[root];
        arr[root] = arr[swap];
        arr[swap] = tmp;
        root = swap;
    }
}

void z52_file_browse_sort(z52_dir_entry_t *entries, uint32_t count) {
    if (!entries || count < 2u) return;
    /* In-place O(N log N) heapsort: O(1) stack, Pure-RO, deterministic */
    uint32_t start = count / 2u;
    while (start > 0u) {
        start--;
        fb_sift_down(entries, start, count);
    }
    uint32_t end = count;
    while (end > 1u) {
        end--;
        z52_dir_entry_t tmp = entries[end];
        entries[end] = entries[0];
        entries[0] = tmp;
        fb_sift_down(entries, 0u, end);
    }
}

/* ---- Platform / Host I/O Dispatch ---- */

static uint32_t bio_drive_count(const z52_browse_io_t *io) {
    if (io && io->drive_count) return io->drive_count(io->user);
#ifndef Z52_FILE_BROWSE_HOST_STANDALONE
    return fw_be_manageable_drive_count();
#else
    return 0u;
#endif
}

static char bio_drive_at(const z52_browse_io_t *io, uint32_t idx) {
    if (io && io->drive_at) return z52_browse_norm_drive(io->drive_at(io->user, idx));
#ifndef Z52_FILE_BROWSE_HOST_STANDALONE
    return z52_browse_norm_drive(fw_be_manageable_drive_at(idx));
#else
    (void)idx;
    return '\0';
#endif
}

static uint32_t bio_mount_gen(const z52_browse_io_t *io, char drive) {
    if (io && io->mount_gen) return io->mount_gen(io->user, drive);
#ifndef Z52_FILE_BROWSE_HOST_STANDALONE
    return z52_fs_mount_gen(drive);
#else
    (void)drive;
    return 0u;
#endif
}

static int bio_read_cid(const z52_browse_io_t *io, char drive, uint8_t out_cid[16]) {
    fb_zero(out_cid, 16u);
    if (io && io->read_cid) return io->read_cid(io->user, drive, out_cid);
#ifndef Z52_FILE_BROWSE_HOST_STANDALONE
    if (!z52_browse_native_cid_available(drive)) return 0;
    return fw_be_sd_read_cid(drive, out_cid);
#else
    (void)drive;
    return 0;
#endif
}

int z52_browse_read_cid(const z52_browse_io_t *io, char drive, uint8_t out_cid[16]) {
    if (!out_cid) return 0;
    char d = z52_browse_norm_drive(drive);
    if (d == '\0') {
        fb_zero(out_cid, 16u);
        return 0;
    }
    return bio_read_cid(io, d, out_cid);
}

static int bio_is_recording(const z52_browse_io_t *io) {
    if (io && io->is_recording) return io->is_recording(io->user);
#ifndef Z52_FILE_BROWSE_HOST_STANDALONE
    return z52_fs_is_recording_active();
#else
    return 0;
#endif
}

static uint64_t bio_now_us(const z52_browse_io_t *io) {
    if (io && io->now_us) return io->now_us(io->user);
#ifndef Z52_FILE_BROWSE_HOST_STANDALONE
    return z52_mem_now_us();
#else
    return 0ULL;
#endif
}

static int bio_dir_exists(const z52_browse_io_t *io, char drive, uint32_t gen, const char *rel_dir) {
    if (io && io->dir_exists) return io->dir_exists(io->user, drive, gen, rel_dir);
#ifndef Z52_FILE_BROWSE_HOST_STANDALONE
    if ((gen & 1u) == 0u || z52_fs_mount_gen(drive) != gen) return 0;
    if (drive == 'Q') {
        volatile z52_qemu_vfs_t *vfs = z52_qemu_vfs();
        return (vfs->magic == Z52_QEMU_VFS_MAGIC && vfs->count > 0u) ? 1 : 0;
    }
    char full[Z52_FILE_REF_FULL_MAX];
    uint32_t rlen = fb_strlen(rel_dir);
    if (rlen == 0u || rlen + 4u > sizeof(full)) return 0;
    full[0] = drive; full[1] = ':'; full[2] = '\\';
    fb_copy(full + 3u, rel_dir, rlen + 1u);
    int exists = (fw_fs_dir_exists(full) == 0) ? 1 : 0;
    if (z52_fs_mount_gen(drive) != gen) return 0;
    return exists;
#else
    (void)drive; (void)gen; (void)rel_dir;
    return 0;
#endif
}

#ifndef Z52_FILE_BROWSE_HOST_STANDALONE
/* Native EXPEED 7 fw_fs_enum_dir callback using private Z52_RAM_FILE_BROWSE_VA */
static int32_t fb_native_enum_cb(const void *entry) {
    z52_file_browse_ram_t *ram = z52_file_browse_ram();
    if (!entry || !ram->cb_emit_fn || ram->cb_stop) {
        return 1;
    }
    if (ram->cb_seen >= ram->cb_max_raw) {
        ram->cb_stop = 1u;
        return 1;
    }
    if (ram->cb_deadline_us != 0ULL && (ram->cb_seen & 15u) == 15u) {
        uint64_t now = z52_mem_now_us();
        if (now != 0ULL && now >= ram->cb_deadline_us) {
            ram->cb_time_limited = 1u;
            ram->cb_stop = 1u;
            return 1;
        }
    }
    ram->cb_seen++;

    const uint8_t *e = (const uint8_t *)entry;
    uint8_t attr = e[FW_FS_ENTRY_ATTR_OFF];
    /* Skip volume labels (0x08) */
    if ((attr & 0x08u) != 0u) return 0;

    char short_buf[Z52_FILE_REF_SHORT_MAX];
    uint32_t si = 0u;
    while (si + 1u < sizeof(short_buf) && e[si] != 0u) {
        short_buf[si] = (char)e[si];
        si++;
    }
    short_buf[si] = '\0';

    char name_buf[Z52_FILE_REF_NAME_MAX];
    uint8_t has_lfn = 0u;
    uint8_t lfn_unopenable = 0u;
    uint16_t first_u16 = (uint16_t)e[FW_FS_ENTRY_LFN_OFF] | ((uint16_t)e[FW_FS_ENTRY_LFN_OFF + 1u] << 8u);
    if (first_u16 != 0u) {
        has_lfn = 1u;
        uint32_t ni = 0u;
        for (uint32_t k = 0u; k < 255u; k++) {
            uint16_t ch = (uint16_t)e[FW_FS_ENTRY_LFN_OFF + k * 2u] |
                          ((uint16_t)e[FW_FS_ENTRY_LFN_OFF + k * 2u + 1u] << 8u);
            if (ch == 0u) break;
            if (ni + 1u >= sizeof(name_buf)) {
                lfn_unopenable = 1u;
                break;
            }
            if (ch >= 0x20u && ch <= 0x7Eu) {
                name_buf[ni++] = (char)ch;
            } else {
                name_buf[ni++] = '_';
                lfn_unopenable = 1u;
            }
        }
        name_buf[ni] = '\0';
    } else {
        z52_strlcpy(name_buf, short_buf, sizeof(name_buf));
    }

    uint64_t fsz = 0ULL;
    for (uint32_t b = 0u; b < 8u; b++) {
        fsz |= ((uint64_t)e[FW_FS_STAT_SIZE_LO_OFF + b]) << (b * 8u);
    }

    z52_browse_raw_entry_t raw;
    raw.name           = name_buf;
    raw.short_name     = short_buf;
    raw.size           = (fsz > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)fsz;
    raw.is_dir         = (attr & FW_FS_ATTR_SUBDIR) ? 1u : 0u;
    raw.is_readonly    = (attr & FW_FS_ATTR_READONLY) ? 1u : 0u;
    raw.has_lfn        = has_lfn;
    raw.lfn_unopenable = lfn_unopenable;

    if (ram->cb_emit_fn(ram->cb_emit_ctx, &raw) != 0) {
        ram->cb_stop = 1u;
        return 1;
    }
    return 0;
}

static int32_t fb_enum_qsd2(
    uint32_t expected_gen,
    const char *rel_dir,
    z52_browse_emit_fn_t emit,
    void *emit_ctx) {
    if (z52_fs_mount_gen('Q') != expected_gen) return Z52_ASSET_ERR_STALE_MOUNT;
    volatile z52_qemu_vfs_t *vfs = z52_qemu_vfs();
    if (vfs->magic != Z52_QEMU_VFS_MAGIC) return Z52_ASSET_ERR_NOT_FOUND;

    uint32_t dlen = fb_strlen(rel_dir);
    uint32_t cnt = vfs->count;
    if (cnt > Z52_QEMU_VFS_MAX_FILES) cnt = Z52_QEMU_VFS_MAX_FILES;

    /* Track synthesized direct subdirectory names to avoid duplicates across nested files */
    char seen_dirs[Z52_QEMU_VFS_MAX_FILES][Z52_QEMU_VFS_PATH_MAX];
    uint32_t seen_dir_cnt = 0u;

    for (uint32_t i = 0u; i < cnt; i++) {
        if (z52_fs_mount_gen('Q') != expected_gen) return Z52_ASSET_ERR_STALE_MOUNT;
        volatile const z52_qemu_vfs_entry_t *e = &vfs->entries[i];
        if ((e->flags & Z52_QEMU_VFS_FLAG_VALID) == 0u ||
            (e->flags & Z52_QEMU_VFS_FLAG_DISABLED) != 0u) {
            continue;
        }
        char ep[Z52_QEMU_VFS_PATH_MAX];
        for (uint32_t k = 0u; k < Z52_QEMU_VFS_PATH_MAX; k++) {
            char c = e->rel_path[k];
            ep[k] = (c == '/') ? '\\' : c;
        }
        ep[Z52_QEMU_VFS_PATH_MAX - 1u] = '\0';

        const char *en = ep;
        if (en[0] != '\0' && en[1] == ':') en += 2;
        while (*en == '\\') en++;

        /* Match "<rel_dir>\" prefix (or whole path if rel_dir is empty) */
        const char *rest = en;
        if (dlen > 0u) {
            if (fb_strcasecmp_n(en, rel_dir, dlen) != 0) continue;
            if (en[dlen] != '\\') continue;
            rest = en + dlen + 1u;
        }
        if (rest[0] == '\0') continue;

        /* Check if `rest` contains another '\' => synthesize direct subdirectory! */
        uint32_t sep = 0u;
        while (rest[sep] != '\0' && rest[sep] != '\\') sep++;
        if (rest[sep] == '\\') {
            if (sep == 0u || sep >= Z52_QEMU_VFS_PATH_MAX) continue;
            char dname[Z52_QEMU_VFS_PATH_MAX];
            fb_copy(dname, rest, sep);
            dname[sep] = '\0';
            int dup = 0;
            for (uint32_t d = 0u; d < seen_dir_cnt; d++) {
                if (fb_strlen(seen_dirs[d]) == sep && fb_strcasecmp_n(seen_dirs[d], dname, sep) == 0) {
                    dup = 1;
                    break;
                }
            }
            if (dup) continue;
            if (seen_dir_cnt < Z52_QEMU_VFS_MAX_FILES) {
                z52_strlcpy(seen_dirs[seen_dir_cnt++], dname, sizeof(seen_dirs[0]));
            }
            z52_browse_raw_entry_t raw = {
                .name           = dname,
                .short_name     = "",
                .size           = 0u,
                .is_dir         = 1u,
                .is_readonly    = 0u,
                .has_lfn        = 1u,
                .lfn_unopenable = 0u,
            };
            if (emit(emit_ctx, &raw) != 0) break;
        } else {
            z52_browse_raw_entry_t raw = {
                .name           = rest,
                .short_name     = "",
                .size           = e->payload_size,
                .is_dir         = 0u,
                .is_readonly    = 0u,
                .has_lfn        = 1u,
                .lfn_unopenable = 0u,
            };
            if (emit(emit_ctx, &raw) != 0) break;
        }
    }
    return Z52_ASSET_OK;
}
#endif

static int32_t bio_enum_dir(
    const z52_browse_io_t *io,
    char drive,
    uint32_t expected_gen,
    const char *rel_dir,
    uint32_t max_scan_us,
    z52_browse_emit_fn_t emit,
    void *emit_ctx,
    uint8_t *out_time_limited) {
    if (out_time_limited) *out_time_limited = 0u;
    if (io && io->enum_dir) {
        return io->enum_dir(io->user, drive, expected_gen, rel_dir, emit, emit_ctx);
    }
#ifndef Z52_FILE_BROWSE_HOST_STANDALONE
    if (drive == 'Q') {
        return fb_enum_qsd2(expected_gen, rel_dir, emit, emit_ctx);
    }
    if ((expected_gen & 1u) == 0u || z52_fs_mount_gen(drive) != expected_gen) {
        return Z52_ASSET_ERR_STALE_MOUNT;
    }
    char full[Z52_FILE_REF_FULL_MAX];
    uint32_t rlen = fb_strlen(rel_dir);
    if (rlen == 0u || rlen + 4u > sizeof(full)) return Z52_ASSET_ERR_PATH_TOO_LONG;
    full[0] = drive; full[1] = ':'; full[2] = '\\';
    fb_copy(full + 3u, rel_dir, rlen + 1u);

    z52_file_browse_ram_t *ram = z52_file_browse_ram();
    if (ram->magic != Z52_FILE_BROWSE_RAM_MAGIC) {
        fb_zero(ram, (uint32_t)sizeof(*ram));
        z52_mem_wmb();
        ram->magic = Z52_FILE_BROWSE_RAM_MAGIC;
    }
    if (__atomic_exchange_n(&ram->enum_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        return Z52_ASSET_ERR_BUSY;
    }
    uint64_t now = bio_now_us(io);
    uint64_t budget = (max_scan_us > 0u) ? (uint64_t)max_scan_us : Z52_BROWSE_DEFAULT_TIMEOUT_US;
    ram->cb_emit_ctx     = emit_ctx;
    ram->cb_emit_fn      = emit;
    ram->cb_stop         = 0u;
    ram->cb_seen         = 0u;
    ram->cb_max_raw      = Z52_BROWSE_MAX_RAW_ENTRIES;
    ram->cb_deadline_us  = (now != 0ULL) ? (now + budget) : 0ULL;
    ram->cb_time_limited = 0u;
    z52_mem_wmb();

    int32_t erc = fw_fs_enum_dir(full, FW_FS_DIR_ATTR_ALL, fb_native_enum_cb);
    uint8_t tlim = ram->cb_time_limited;
    ram->cb_emit_fn  = NULL;
    ram->cb_emit_ctx = NULL;
    __atomic_store_n(&ram->enum_lock, 0u, __ATOMIC_RELEASE);

    if (out_time_limited) *out_time_limited = tlim;
    if (z52_fs_mount_gen(drive) != expected_gen) {
        return Z52_ASSET_ERR_STALE_MOUNT;
    }
    if (erc == 0 || (uint32_t)erc == 0x80000030u) {
        return Z52_ASSET_OK;
    }
    return Z52_ASSET_ERR_IO;
#else
    (void)drive; (void)expected_gen; (void)rel_dir; (void)max_scan_us;
    (void)emit; (void)emit_ctx;
    return Z52_ASSET_ERR_ARG;
#endif
}

/* ---- Collector Callback for z52_file_browse_list ---- */

typedef struct fb_collect_ctx {
    z52_dir_entry_t *buf;
    uint32_t         cap;
    uint32_t         count;
    const char      *ext_filter;
    uint8_t          truncated;
    uint8_t          time_limited;
    uint8_t          _pad[2];
    const z52_browse_io_t *io;
    uint64_t         deadline_us;
    uint32_t         seen_raw;
} fb_collect_ctx_t;

static int fb_collect_emit(void *vctx, const z52_browse_raw_entry_t *raw) {
    fb_collect_ctx_t *c = (fb_collect_ctx_t *)vctx;
    if (!c || !raw) return 1;
    c->seen_raw++;
    if (c->deadline_us != 0ULL && (c->seen_raw & 15u) == 15u) {
        uint64_t now = bio_now_us(c->io);
        if (now != 0ULL && now >= c->deadline_us) {
            c->time_limited = 1u;
            c->truncated = 1u;
            return 1;
        }
    }

    const char *name = (raw->name && raw->name[0] != '\0') ? raw->name : raw->short_name;
    if (!name || name[0] == '\0') return 0;
    /* Skip ".", "..", and macOS AppleDouble "._*" metadata files */
    if (name[0] == '.' && (name[1] == '\0' || name[1] == '.' || name[1] == '_')) return 0;
    if (!z52_path_validate_segment(name)) return 0;

    /* Directories are NEVER filtered by ext_filter; regular files ARE filtered */
    if (!raw->is_dir && c->ext_filter && c->ext_filter[0] != '\0') {
        int match_lfn = fb_ends_with_nocase(name, c->ext_filter);
        int match_sfn = (raw->short_name && raw->short_name[0] != '\0')
            ? fb_ends_with_nocase(raw->short_name, c->ext_filter)
            : 0;
        if (!match_lfn && !match_sfn) return 0;
    }

    if (c->count >= c->cap) {
        c->truncated = 1u;
        return 1; /* Stop enumeration immediately once bounded scratch capacity is full */
    }

    z52_dir_entry_t *dst = &c->buf[c->count++];
    fb_zero(dst, (uint32_t)sizeof(*dst));
    uint32_t nlen = fb_strlen(name);
    z52_strlcpy(dst->name, name, sizeof(dst->name));
    if (nlen >= sizeof(dst->name) || raw->lfn_unopenable != 0u) {
        dst->flags |= Z52_FREF_F_UNOPENABLE_LFN;
    }
    if (raw->short_name && raw->short_name[0] != '\0' && z52_path_validate_segment(raw->short_name)) {
        z52_strlcpy(dst->short_name, raw->short_name, sizeof(dst->short_name));
        dst->flags |= Z52_FREF_F_HAS_SHORT;
    }
    dst->size = raw->is_dir ? 0u : raw->size;
    if (raw->is_dir) dst->flags |= Z52_FREF_F_DIR;
    if (raw->has_lfn) dst->flags |= Z52_FREF_F_HAS_LFN;
    if (raw->is_readonly) dst->flags |= Z52_FREF_F_READONLY;
    dst->identity_hash = z52_dir_entry_identity_hash(raw->is_dir != 0u, dst->name, dst->short_name);
    return 0;
}

/* ---- Public Volume Discovery & Bounded Subdirectory Enumeration ---- */

int32_t z52_browse_detect_drives(
    const z52_browse_io_t *io,
    char                   out_drives[4],
    uint32_t               out_gens[4],
    uint32_t              *out_count) {
    if (!out_drives || !out_gens || !out_count) return Z52_ASSET_ERR_ARG;
    *out_count = 0u;
    uint32_t n = 0u;

    /* Check QEMU QSD2 virtual drive first if online */
    uint32_t qgen = bio_mount_gen(io, 'Q');
    if ((qgen & 1u) != 0u && n < 4u) {
        out_drives[n] = 'Q';
        out_gens[n]   = qgen;
        n++;
    }
    uint32_t dcnt = bio_drive_count(io);
    for (uint32_t i = 0u; i < dcnt && n < 4u; i++) {
        char d = bio_drive_at(io, i);
        if (d == '\0' || d == 'Q') continue;
        uint32_t g = bio_mount_gen(io, d);
        if ((g & 1u) != 0u) {
            out_drives[n] = d;
            out_gens[n]   = g;
            n++;
        }
    }
    *out_count = n;
    return Z52_ASSET_OK;
}

int32_t z52_file_browse_list(
    const z52_browse_req_t *req,
    const z52_browse_io_t  *io,
    z52_dir_entry_t        *scratch_buf,
    uint32_t                scratch_cap,
    z52_dir_entry_t        *out_items,
    uint32_t                out_cap,
    z52_browse_result_t    *out_res) {
    if (!req || !req->root_dir || !out_items || out_cap == 0u || !out_res) {
        return Z52_ASSET_ERR_ARG;
    }
    fb_zero(out_res, (uint32_t)sizeof(*out_res));

    if (bio_is_recording(io)) {
        return Z52_ASSET_ERR_RECORDING;
    }

    char rel_dir[Z52_FILE_REF_PATH_MAX];
    if (!z52_path_join_bounded(req->root_dir, req->sub_dir ? req->sub_dir : "", rel_dir, sizeof(rel_dir))) {
        return Z52_ASSET_ERR_PATH_TOO_LONG;
    }

    char drv = z52_browse_norm_drive(req->drive);
    uint32_t gen = 0u;

    if (req->lock_strict || drv != '\0') {
        if (drv == '\0') return Z52_ASSET_ERR_ARG;
        gen = bio_mount_gen(io, drv);
        if ((gen & 1u) == 0u) return Z52_ASSET_ERR_STALE_MOUNT;
        if (req->lock_strict && gen != req->expected_gen) {
            return Z52_ASSET_ERR_STALE_MOUNT;
        }
        if (!bio_dir_exists(io, drv, gen, rel_dir)) {
            if (bio_mount_gen(io, drv) != gen) return Z52_ASSET_ERR_STALE_MOUNT;
            out_res->drive     = drv;
            out_res->mount_gen = gen;
            out_res->has_cid   = (uint8_t)bio_read_cid(io, drv, out_res->cid);
            return Z52_ASSET_OK; /* Empty / absent dir on locked volume — never cross-search! */
        }
    } else {
        /* Initial root discovery ONLY (sub_dir must be empty): pick first online drive with dir */
        if (req->sub_dir && req->sub_dir[0] != '\0') {
            return Z52_ASSET_ERR_ARG; /* Subdirectory navigation MUST always pass locked drive! */
        }
        char drives[4];
        uint32_t gens[4];
        uint32_t dcnt = 0u;
        (void)z52_browse_detect_drives(io, drives, gens, &dcnt);
        if (dcnt == 0u) return Z52_ASSET_ERR_STALE_MOUNT;
        drv = drives[0];
        gen = gens[0];
        for (uint32_t i = 0u; i < dcnt; i++) {
            if (bio_dir_exists(io, drives[i], gens[i], rel_dir)) {
                drv = drives[i];
                gen = gens[i];
                break;
            }
        }
    }

    uint8_t cid_before[16];
    int has_cid_before = bio_read_cid(io, drv, cid_before);

    z52_dir_entry_t *work_buf = (scratch_buf && scratch_cap >= out_cap) ? scratch_buf : out_items;
    uint32_t work_cap = (scratch_buf && scratch_cap >= out_cap) ? scratch_cap : out_cap;

    fb_collect_ctx_t cctx;
    fb_zero(&cctx, (uint32_t)sizeof(cctx));
    cctx.buf        = work_buf;
    cctx.cap        = work_cap;
    cctx.ext_filter = req->ext_filter;
    cctx.io         = io;
    uint64_t now    = bio_now_us(io);
    if (now != 0ULL) {
        uint64_t budget = (req->max_scan_us > 0u) ? (uint64_t)req->max_scan_us : Z52_BROWSE_DEFAULT_TIMEOUT_US;
        cctx.deadline_us = now + budget;
    }

    uint8_t native_tlim = 0u;
    int32_t erc = bio_enum_dir(io, drv, gen, rel_dir, req->max_scan_us, fb_collect_emit, &cctx, &native_tlim);
    if (erc != Z52_ASSET_OK) {
        return erc;
    }

    /* Post-scan mount_gen & CID re-verification catches mid-scan eject/swap */
    if (bio_mount_gen(io, drv) != gen) {
        return Z52_ASSET_ERR_STALE_MOUNT;
    }
    uint8_t cid_after[16];
    int has_cid_after = bio_read_cid(io, drv, cid_after);
    if (has_cid_before != has_cid_after ||
        (has_cid_before && !fb_bytes_eq(cid_before, cid_after, 16u))) {
        return Z52_ASSET_ERR_STALE_MOUNT;
    }

    z52_file_browse_sort(work_buf, cctx.count);

    uint32_t off = req->page_offset;
    if (off >= cctx.count) {
        off = 0u;
    }
    uint32_t copy_n = 0u;
    if (off < cctx.count) {
        copy_n = cctx.count - off;
        if (copy_n > out_cap) copy_n = out_cap;
    }
    if (work_buf != out_items) {
        for (uint32_t i = 0u; i < copy_n; i++) {
            out_items[i] = work_buf[off + i];
        }
    } else if (off > 0u && copy_n > 0u) {
        for (uint32_t i = 0u; i < copy_n; i++) {
            out_items[i] = work_buf[off + i];
        }
    }

    out_res->drive         = drv;
    out_res->mount_gen     = gen;
    out_res->has_cid       = (uint8_t)has_cid_after;
    if (has_cid_after) fb_copy(out_res->cid, cid_after, 16u);
    out_res->total_entries = cctx.count;
    out_res->page_offset   = off;
    out_res->page_count    = copy_n;
    if (cctx.truncated) out_res->flags |= Z52_BROWSE_F_TRUNCATED;
    if (cctx.time_limited || native_tlim) out_res->flags |= Z52_BROWSE_F_TIME_LIMIT;
    if (off > 0u) out_res->flags |= Z52_BROWSE_F_HAS_PREV;
    if (off + copy_n < cctx.count) out_res->flags |= Z52_BROWSE_F_HAS_NEXT;
    return Z52_ASSET_OK;
}

/* ---- Per-Volume Asset Directory Initialization (migrated out of z52_ui_kit.c) ---- */

static int fb_drive_slot_idx(char d) {
    if (d == 'A') return 0;
    if (d == 'B') return 1;
    if (d == 'Q') return 2;
    return -1;
}

void z52_asset_ensure_dirs(
    uint32_t               bit,
    const char            *import_dir,
    const char            *lib_dir,
    const z52_browse_io_t *io) {
    if (bit == 0u || bio_is_recording(io)) return;
#ifndef Z52_FILE_BROWSE_HOST_STANDALONE
    z52_file_browse_ram_t *ram = z52_file_browse_ram();
    if (ram->magic != Z52_FILE_BROWSE_RAM_MAGIC) {
        fb_zero(ram, (uint32_t)sizeof(*ram));
        z52_mem_wmb();
        ram->magic = Z52_FILE_BROWSE_RAM_MAGIC;
    }
#endif
    uint32_t dcnt = bio_drive_count(io);
    for (uint32_t i = 0u; i < dcnt; i++) {
        if (bio_is_recording(io)) return;
        char drv = bio_drive_at(io, i);
        int sidx = fb_drive_slot_idx(drv);
        if (sidx < 0 || drv == 'Q') continue; /* Never mkdir on read-only QSD2 */
        uint32_t gen = bio_mount_gen(io, drv);
        if ((gen & 1u) == 0u) continue;
#ifndef Z52_FILE_BROWSE_HOST_STANDALONE
        if (ram->dirs_init_gen[sidx] != gen) {
            ram->dirs_init_gen[sidx]  = gen;
            ram->dirs_init_mask[sidx] = 0u;
        }
        if ((ram->dirs_init_mask[sidx] & bit) != 0u) continue;
#endif
        int32_t r1 = Z52_ASSET_OK;
        int32_t r2 = Z52_ASSET_OK;
        if (io && io->mkdir_p) {
            if (import_dir) r1 = io->mkdir_p(io->user, drv, gen, import_dir);
            if (lib_dir)    r2 = io->mkdir_p(io->user, drv, gen, lib_dir);
        } else {
#ifndef Z52_FILE_BROWSE_HOST_STANDALONE
            if (import_dir) r1 = (z52_fs_mkdir_p(import_dir, drv) == Z52_FS_OK) ? Z52_ASSET_OK : Z52_ASSET_ERR_IO;
            if (lib_dir)    r2 = (z52_fs_mkdir_p(lib_dir, drv) == Z52_FS_OK) ? Z52_ASSET_OK : Z52_ASSET_ERR_IO;
#endif
        }
        if (bio_mount_gen(io, drv) == gen && r1 == Z52_ASSET_OK && r2 == Z52_ASSET_OK) {
#ifndef Z52_FILE_BROWSE_HOST_STANDALONE
            ram->dirs_init_mask[sidx] |= bit;
#endif
        }
    }
}
