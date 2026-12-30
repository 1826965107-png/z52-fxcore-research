#ifndef Z52_FW_PLATFORM_BACKEND_H
#define Z52_FW_PLATFORM_BACKEND_H

#include <stddef.h>
#include <stdint.h>

#include "fw_api.h"
#include "z52_mmu_addrs.h"

/*
 * Layer 1 Platform Backend for Nikon Z5 II C1.20 (EXPEED 7 / AArch64 / TOPPERS-FMP).
 *
 * Encapsulates architecture, MMU alias, D-Cache, memory barrier, CPU/IRQ, timer,
 * and RTOS task primitives behind a thin target-replaceable interface shared with
 * future EXPEED 6 (ARMv7 32-bit + uITRON/TOPPERS) targets.
 */

#if (defined(__aarch64__) || defined(__arm__)) && !defined(__linux__) && !defined(__APPLE__) && !defined(_WIN32)
#define FW_BE_BARE_METAL 1
#else
#define FW_BE_BARE_METAL 0
#endif

typedef uint64_t z52_pa_t;
typedef uint64_t z52_irq_flags_t;

#define FW_DCACHE_LINE_BYTES      64u
#define FW_RTOS_ONLINE_CPUS       3u   /* Z5 II EXPEED 7 online cores: CPU0..CPU2 */
#define FW_RTOS_CPU_SLOTS         4u   /* MPIDR_EL1 & 3 array bound */
#define FW_RTOS_CPU_MAIN          0u   /* 0-based logical CPU0 -> TOPPERS prcid 1 */
#define FW_RTOS_CPU_WORKER        2u   /* 0-based logical CPU2 -> TOPPERS prcid 3 */
#define FW_RTOS_PRIO_BG_REALTIME  180u
#define FW_RTOS_PRIO_BG_NORMAL    180u
#define FW_RTOS_PRIO_BG_LOW       185u

/* ---- MMU Cacheable-DRAM Alias Translation ---- */

static inline z52_pa_t fw_be_to_pa(uintptr_t addr, size_t len) {
    if (len == 0u) return (z52_pa_t)0;
    uint64_t a = (uint64_t)addr;
    if ((a >> 34) == 3ULL) a -= FW_MMU_CACHE_ALIAS_OFFSET;
    uint64_t end = a + (uint64_t)len;
    if (end < a) return (z52_pa_t)0;
    if (a >= FW_MMU_IMG_PA_BASE && end <= FW_MMU_IMG_PA_LIMIT) return (z52_pa_t)a;
    if (a >= FW_MMU_SYS_PA_BASE && end <= FW_MMU_SYS_PA_LIMIT) return (z52_pa_t)a;
    return (z52_pa_t)0;
}

static inline uintptr_t fw_be_to_cacheable(uintptr_t addr, size_t len) {
    z52_pa_t pa = fw_be_to_pa(addr, len);
    return (pa != (z52_pa_t)0) ? (uintptr_t)(pa + FW_MMU_CACHE_ALIAS_OFFSET) : (uintptr_t)0;
}

/* ---- D-Cache Maintenance & Memory Barriers ---- */

static inline void fw_be_dsb_sy(void) {
#if defined(__aarch64__) || defined(__arm__)
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

static inline void fw_be_dcache_clean_nodsb(const void *addr, size_t len) {
    if (!addr || len == 0u) return;
#if defined(__aarch64__)
    uintptr_t start = ((uintptr_t)addr) & ~(uintptr_t)(FW_DCACHE_LINE_BYTES - 1u);
    uintptr_t end   = (uintptr_t)addr + len;
    if (end < (uintptr_t)addr) return;
    for (uintptr_t p = start; p < end; p += FW_DCACHE_LINE_BYTES) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    }
#else
    (void)addr;
    (void)len;
#endif
}

static inline void fw_be_dcache_clean(const void *addr, size_t len) {
    if (!addr || len == 0u) return;
    fw_be_dcache_clean_nodsb(addr, len);
    fw_be_dsb_sy();
}

static inline void fw_be_dcache_clean_inv_nodsb(const void *addr, size_t len) {
    if (!addr || len == 0u) return;
#if defined(__aarch64__)
    uintptr_t start = ((uintptr_t)addr) & ~(uintptr_t)(FW_DCACHE_LINE_BYTES - 1u);
    uintptr_t end   = (uintptr_t)addr + len;
    if (end < (uintptr_t)addr) return;
    for (uintptr_t p = start; p < end; p += FW_DCACHE_LINE_BYTES) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
#else
    (void)addr;
    (void)len;
#endif
}

static inline void fw_be_dcache_clean_inv(const void *addr, size_t len) {
    if (!addr || len == 0u) return;
    fw_be_dcache_clean_inv_nodsb(addr, len);
    fw_be_dsb_sy();
}

static inline void fw_be_dcache_inv_nodsb(const void *addr, size_t len) {
    if (!addr || len == 0u) return;
#if defined(__aarch64__)
    uintptr_t raw_start = (uintptr_t)addr;
    uintptr_t raw_end   = raw_start + len;
    if (raw_end < raw_start) return;
    uintptr_t mask = ~(uintptr_t)(FW_DCACHE_LINE_BYTES - 1u);
    uintptr_t p = raw_start & mask;
    if (p < raw_start) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
        p += FW_DCACHE_LINE_BYTES;
    }
    uintptr_t full_end = raw_end & mask;
    while (p < full_end) {
        __asm__ volatile("dc ivac, %0" :: "r"(p) : "memory");
        p += FW_DCACHE_LINE_BYTES;
    }
    if (p < raw_end) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
#else
    (void)addr;
    (void)len;
#endif
}

static inline void fw_be_dcache_inv(const void *addr, size_t len) {
    if (!addr || len == 0u) return;
    fw_be_dcache_inv_nodsb(addr, len);
    fw_be_dsb_sy();
}

/* Pure-RO inline check for AArch64 64-byte DC ZVA permission (DCZID_EL0: DZP==0, BS==4). */
static inline int fw_be_dcache_zva64_ok(void) {
#if defined(__aarch64__)
    uint64_t dczid = 0ULL;
    __asm__ volatile("mrs %0, dczid_el0" : "=r"(dczid));
    return ((dczid & 0x1Fu) == 4u) ? 1 : 0;
#else
    return 0;
#endif
}

/* Prepare a fully-overwritten DMA write buffer: use `dc zva` on interior full 64B-aligned
 * cache lines (when `use_zva != 0`) to avoid RFO read traffic, while strictly keeping
 * `dc civac` on unaligned head/tail lines so pixels outside the crop box are never clobbered. */
static inline void fw_be_dcache_zva_or_inv_nodsb(void *addr, size_t len, int use_zva) {
    if (!addr || len == 0u) return;
#if defined(__aarch64__)
    uintptr_t raw_start = (uintptr_t)addr;
    uintptr_t raw_end   = raw_start + len;
    if (raw_end < raw_start) return;
    uintptr_t mask = ~(uintptr_t)(FW_DCACHE_LINE_BYTES - 1u);
    uintptr_t p = raw_start & mask;
    if (p < raw_start) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
        p += FW_DCACHE_LINE_BYTES;
    }
    uintptr_t full_end = raw_end & mask;
    if (use_zva) {
        while (p < full_end) {
            __asm__ volatile("dc zva, %0" :: "r"(p) : "memory");
            p += FW_DCACHE_LINE_BYTES;
        }
    } else {
        while (p < full_end) {
            __asm__ volatile("dc ivac, %0" :: "r"(p) : "memory");
            p += FW_DCACHE_LINE_BYTES;
        }
    }
    if (p < raw_end) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
#else
    (void)addr;
    (void)len;
    (void)use_zva;
#endif
}

static inline void fw_be_wmb(void) {
#if defined(__aarch64__) || defined(__arm__)
    __asm__ volatile("dmb ishst" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

static inline void fw_be_mb(void) {
#if defined(__aarch64__) || defined(__arm__)
    __asm__ volatile("dmb ish" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static inline void fw_be_rmb(void) {
#if defined(__aarch64__)
    __asm__ volatile("dmb ishld" ::: "memory");
#elif defined(__arm__)
    __asm__ volatile("dmb ish" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

/* ---- CPU / IRQ Critical Section / Monotonic Timer ---- */

static inline z52_irq_flags_t fw_be_irq_save(void) {
#if FW_BE_BARE_METAL && defined(__aarch64__)
    z52_irq_flags_t f = 0ULL;
    __asm__ volatile("mrs %0, daif\n\tmsr daifset, #0xf\n\tisb" : "=&r"(f) :: "memory");
    return f;
#else
    return (z52_irq_flags_t)0;
#endif
}

static inline void fw_be_irq_restore(z52_irq_flags_t flags) {
#if FW_BE_BARE_METAL && defined(__aarch64__)
    __asm__ volatile("msr daif, %0" :: "r"(flags) : "memory");
#else
    (void)flags;
#endif
}

static inline uint32_t fw_be_cpu_id(void) {
#if FW_BE_BARE_METAL && defined(__aarch64__)
    uint64_t v = 0ULL;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(v));
    return (uint32_t)(v & 3ULL);
#else
    return 0u;
#endif
}

static inline uint64_t fw_be_cntpct(void) {
#if FW_BE_BARE_METAL && defined(__aarch64__)
    uint64_t v = 0ULL;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(v) :: "memory");
    return v;
#else
    return 0ULL;
#endif
}

static inline uint64_t fw_be_cntfrq(void) {
#if FW_BE_BARE_METAL && defined(__aarch64__)
    uint64_t v = 0ULL;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
#else
    return 0ULL;
#endif
}

/* ---- TOPPERS-FMP RTOS Task Backend (0-based cpu_hint -> 1-based prcid) ---- */

static inline int fw_be_rtos_create_and_start(
    void (*entry)(uintptr_t ctx),
    uintptr_t ctx,
    void *stack,
    size_t stack_bytes,
    uint32_t prio,
    uint32_t cpu_hint,
    int pin_cpu,
    int32_t *out_id) {
    fw_rtos_task_attr_t attr;
    uint8_t *p = (uint8_t *)&attr;
    for (size_t i = 0u; i < sizeof(attr); i++) p[i] = 0u;
    uint32_t prcid = (cpu_hint < FW_RTOS_ONLINE_CPUS) ? (cpu_hint + 1u) : 1u;
    attr.attr        = 0u;
    attr.exinf       = (uint64_t)ctx;
    attr.entry       = (uint64_t)(uintptr_t)entry;
    attr.prio        = prio;
    attr.stack_bytes = (uint64_t)stack_bytes;
    attr.stack       = (uint64_t)(uintptr_t)stack;
    attr.processor   = prcid;
    attr.affinity    = pin_cpu ? (int32_t)(1u << (prcid - 1u)) : -1;
    int32_t tid = fw_cre_tsk(&attr);
    if (tid <= 0) return -1;
    if (fw_sta_tsk(tid, (uint64_t)ctx) != 0) return -2;
    if (out_id) *out_id = tid;
    return 0;
}

static inline void fw_be_rtos_sleep_ms(uint32_t ms) {
#if FW_BE_BARE_METAL
    (void)fw_dly_tsk(ms);
#else
    (void)ms;
#endif
}

static inline int fw_be_rtos_wait_signal_ms(uint32_t timeout_ms) {
#if FW_BE_BARE_METAL
    return (int)fw_tslp_tsk((int32_t)timeout_ms);
#else
    (void)timeout_ms;
    return 0;
#endif
}

static inline int fw_be_rtos_signal(int32_t task_id) {
#if FW_BE_BARE_METAL
    return (task_id > 0) ? (int)fw_wup_tsk(task_id) : -1;
#else
    (void)task_id;
    return 0;
#endif
}

/* ---- Native GUI Object & Window Struct Offsets (Z5 II C1.20 verified via 0x40334C64/0x403BF628) ---- */

#define FW_GUI_OBJ_SIZE             0xD0u         /* 208 B minimal custom GUI object footprint */
#define FW_GUI_OBJ_FXCORE_ID        0x46584330u   /* Unique non-stock ID "FXC0" */
#define FW_GUI_WIN_CONTAINER0_OFF   0x18u         /* void *container0 (static chrome / title / footer) */
#define FW_GUI_WIN_CONTAINER1_OFF   0x20u         /* void *container1 (scrollable list rows) */
#define FW_GUI_OBJ_ID_OFF           0x00u         /* uint32_t id */
#define FW_GUI_OBJ_RECT_OFF         0x10u         /* int16_t[4] {x0, y0, x1, y1} (clip intersection) */
#define FW_GUI_OBJ_VISIBLE_OFF      0x28u         /* uint8_t visible */
#define FW_GUI_OBJ_DIRTY_OFF        0x3Cu         /* uint8_t dirty */
#define FW_GUI_OBJ_PARENT_OFF       0x40u         /* void *parent */
#define FW_GUI_OBJ_DRAW_V1_OFF      0x48u         /* 2-arg draw callback (unused when V2 set) */
#define FW_GUI_OBJ_DTOR_OFF         0x58u         /* destructor (not called on non-pool objects by win_teardown) */
#define FW_GUI_OBJ_RECT2_OFF        0x60u         /* int16_t[4] {x0, y0, x1, y1} (secondary rect) */
#define FW_GUI_OBJ_DRAW_V2_OFF      0xB0u         /* uint32_t (*)(void *obj, const int16_t *clip, uint32_t (*pred)(void)) */
#define FW_GUI_OBJ_TEXT_RECT_OFF    0xC0u         /* int16_t[4] {x0, y0, x1, y1} (text/content box) */

typedef uint32_t (*fw_be_gui_draw_fn_t)(void *obj, const int16_t *clip, uint32_t (*pred)(void));

static inline void *fw_be_win_list_container(void *window) {
    if (!window) return NULL;
    return *(void *const *)((const uint8_t *)window + FW_GUI_WIN_CONTAINER1_OFF);
}

static inline void fw_be_widget_get_rect(void *widget, int16_t out_xyxy[4]) {
    if (!out_xyxy) return;
    if (!widget) {
        out_xyxy[0] = out_xyxy[1] = out_xyxy[2] = out_xyxy[3] = 0;
        return;
    }
#if FW_BE_BARE_METAL
    fw_widget_get_rect(widget, out_xyxy);
#else
    const int16_t *r = (const int16_t *)((const uint8_t *)widget + FW_GUI_OBJ_RECT_OFF);
    for (uint32_t i = 0u; i < 4u; i++) out_xyxy[i] = r[i];
#endif
}

static inline void fw_be_widget_get_text_rect(const void *widget, int16_t out_xyxy[4]) {
    if (!out_xyxy) return;
    if (!widget) {
        out_xyxy[0] = out_xyxy[1] = out_xyxy[2] = out_xyxy[3] = 0;
        return;
    }
    const volatile int16_t *r = (const volatile int16_t *)((const uint8_t *)widget + FW_GUI_OBJ_TEXT_RECT_OFF);
    for (uint32_t i = 0u; i < 4u; i++) out_xyxy[i] = r[i];
}

static inline void fw_be_widget_set_text_rect(void *widget, const int16_t xyxy[4]) {
    if (!widget || !xyxy) return;
    volatile int16_t *r = (volatile int16_t *)((uint8_t *)widget + FW_GUI_OBJ_TEXT_RECT_OFF);
    for (uint32_t i = 0u; i < 4u; i++) r[i] = xyxy[i];
}

static inline void fw_be_widget_set_rect_full(void *widget, const int16_t xyxy[4]) {
    if (!widget || !xyxy) return;
#if FW_BE_BARE_METAL
    (void)fw_widget_set_rect(widget, xyxy);
#else
    volatile int16_t *r0 = (volatile int16_t *)((uint8_t *)widget + FW_GUI_OBJ_RECT_OFF);
    volatile int16_t *r1 = (volatile int16_t *)((uint8_t *)widget + FW_GUI_OBJ_RECT2_OFF);
    for (uint32_t i = 0u; i < 4u; i++) {
        r0[i] = xyxy[i];
        r1[i] = xyxy[i];
    }
    *(volatile uint8_t *)((uint8_t *)widget + FW_GUI_OBJ_DIRTY_OFF) = 1u;
#endif
    fw_be_widget_set_text_rect(widget, xyxy);
}

static inline void fw_be_gui_obj_set_rect(void *obj, const int16_t xyxy[4]) {
    if (!obj || !xyxy) return;
    volatile int16_t *r0 = (volatile int16_t *)((uint8_t *)obj + FW_GUI_OBJ_RECT_OFF);
    volatile int16_t *r1 = (volatile int16_t *)((uint8_t *)obj + FW_GUI_OBJ_RECT2_OFF);
    for (uint32_t i = 0u; i < 4u; i++) {
        r0[i] = xyxy[i];
        r1[i] = xyxy[i];
    }
}

static inline void fw_be_gui_obj_mark_dirty(void *obj, uint8_t dirty) {
    if (!obj) return;
    *(volatile uint8_t *)((uint8_t *)obj + FW_GUI_OBJ_DIRTY_OFF) = dirty ? 1u : 0u;
}

static inline void fw_be_gui_obj_set_draw_cb(void *obj, fw_be_gui_draw_fn_t cb) {
    if (!obj) return;
    *(volatile uint64_t *)((uint8_t *)obj + FW_GUI_OBJ_DRAW_V2_OFF) = (uint64_t)(uintptr_t)cb;
}

static inline void fw_be_gui_obj_init(void *obj, uint32_t obj_id, const int16_t rect[4], fw_be_gui_draw_fn_t draw_cb) {
    if (!obj) return;
    uint8_t *b = (uint8_t *)obj;
    for (uint32_t i = 0u; i < FW_GUI_OBJ_SIZE; i++) b[i] = 0u;
    *(volatile uint32_t *)(b + FW_GUI_OBJ_ID_OFF)      = obj_id;
    *(volatile uint8_t  *)(b + FW_GUI_OBJ_VISIBLE_OFF) = 1u;
    *(volatile uint8_t  *)(b + FW_GUI_OBJ_DIRTY_OFF)   = 0u; /* Initially disabled until mounted & batch valid */
    if (rect) {
        fw_be_gui_obj_set_rect(obj, rect);
    }
    fw_be_gui_obj_set_draw_cb(obj, draw_cb);
}

static inline int fw_be_vg_get_surface_wh(uint32_t *out_w, uint32_t *out_h) {
    if (!out_w || !out_h) return 0;
#if FW_BE_BARE_METAL
    uint64_t wh = 0ULL;
    fw_vg_get_surface_info(2u, &wh);
    uint32_t w = (uint32_t)(wh & 0xFFFFu);
    uint32_t h = (uint32_t)((wh >> 16u) & 0xFFFFu);
    if (w == 0u || h == 0u) return 0;
    *out_w = w;
    *out_h = h;
    return 1;
#else
    *out_w = 1024u;
    *out_h = 682u;
    return 1;
#endif
}

/* Synchronous OpenVG bottom-left wrappers using caller-cached surface height `sh`
 * (eliminates per-primitive fw_vg_get_surface_info IPC round-trips; exact match to
 * stock 0x402F1464 / 0x402F14CC / 0x402F17A0 Y-flip math). */
static inline void fw_be_vg_set_scissor_tl_with_sh(uint32_t sh, const int16_t *rect_xyxy) {
#if FW_BE_BARE_METAL
    if (rect_xyxy) {
        int32_t ish = (int32_t)sh;
        int16_t bl[4] = {
            rect_xyxy[0],
            (int16_t)(ish - (int32_t)rect_xyxy[3]),
            rect_xyxy[2],
            (int16_t)(ish - (int32_t)rect_xyxy[1]),
        };
        fw_vg_set_scissor_bl(bl);
    } else {
        fw_vg_set_scissor_bl(NULL);
    }
#else
    (void)sh; (void)rect_xyxy;
#endif
}

static inline void fw_be_vg_fill_rect_tl_with_sh(
    uint32_t sh, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color_rgba, int32_t radius) {
#if FW_BE_BARE_METAL
    fw_vg_fill_req_t req;
    req.x          = x;
    req.y          = (int32_t)sh - (y + h);
    req.w          = w;
    req.h          = h;
    req.color_rgba = color_rgba;
    req.radius     = radius;
    req.blend_a    = 0u;
    req.blend_b    = 0u;
    fw_vg_fill_rect_bl(&req);
#else
    (void)sh; (void)x; (void)y; (void)w; (void)h; (void)color_rgba; (void)radius;
#endif
}

static inline void fw_be_vg_stroke_rect_tl_with_sh(
    uint32_t sh, int32_t x, int32_t y, int32_t w, int32_t h,
    uint32_t color_rgba, int32_t stroke_w, int32_t radius) {
#if FW_BE_BARE_METAL
    fw_vg_stroke_rect_bl(x, (int32_t)sh - (y + h), w, h, color_rgba, stroke_w, radius);
#else
    (void)sh; (void)x; (void)y; (void)w; (void)h; (void)color_rgba; (void)stroke_w; (void)radius;
#endif
}

/* ---- Target Storage Volumes, 128-bit Hardware SD CID & Free Space (G1 verified) ---- */

#define FW_BE_MANAGEABLE_DRIVES_MAX 2u
#define FW_BE_HAS_HW_SD_CID         1u

static inline uint32_t fw_be_manageable_drive_count(void) {
    return 2u;
}

static inline char fw_be_manageable_drive_at(uint32_t idx) {
    if (idx == 0u) return 'A';
    if (idx == 1u) return 'B';
    return '\0';
}

/* Read cached 128-bit hardware SD CID for Slot A / Slot B (zero SD I/O, zero resident hooks).
 * Returns 1 if a valid non-zero CID was read, 0 if card absent / unavailable / host build. */
static inline int fw_be_sd_read_cid(char drive, uint8_t out_cid[16]) {
    if (!out_cid) return 0;
    for (uint32_t i = 0u; i < 16u; i++) out_cid[i] = 0u;
    if (drive >= 'a' && drive <= 'z') drive = (char)(drive - ('a' - 'A'));
#if FW_BE_BARE_METAL && defined(FW_SD_CID_A_VA) && defined(FW_SD_CID_B_BASE_VA) && defined(FW_SD_SLOT_B_DEV_VA)
    uint64_t cid_va = 0ULL;
    if (drive == 'A') {
        cid_va = FW_SD_CID_A_VA;
    } else if (drive == 'B') {
        int32_t dev1 = *(volatile const int32_t *)(uintptr_t)FW_SD_SLOT_B_DEV_VA;
        if (dev1 < 0 || dev1 >= 4) {
            return 0;
        }
        cid_va = FW_SD_CID_B_BASE_VA + (uint64_t)(uint32_t)dev1 * FW_SD_CID_B_STRIDE + FW_SD_CID_B_OFF;
    } else {
        return 0;
    }
    fw_be_rmb();
    const volatile uint8_t *src = (const volatile uint8_t *)(uintptr_t)cid_va;
    uint8_t any = 0u;
    for (uint32_t i = 0u; i < 16u; i++) {
        uint8_t b = src[i];
        out_cid[i] = b;
        any |= b;
    }
    fw_be_rmb();
    return (any != 0u) ? 1 : 0;
#else
    (void)drive;
    return 0;
#endif
}

/* Query free bytes on a specific SD volume ("A:" / "B:"). Returns 1 on success, 0 on error. */
static inline int fw_be_fs_get_free_bytes(char drive, uint64_t *out_free_bytes) {
    if (!out_free_bytes) return 0;
    *out_free_bytes = 0ULL;
    if (drive >= 'a' && drive <= 'z') drive = (char)(drive - ('a' - 'A'));
    if (drive != 'A' && drive != 'B') return 0;
#if FW_BE_BARE_METAL
    char drv_str[4];
    drv_str[0] = drive;
    drv_str[1] = ':';
    drv_str[2] = '\0';
    drv_str[3] = '\0';
    uint32_t bpc = 0u, total_c = 0u, free_c = 0u;
    if (fw_fs_get_free_space(drv_str, &bpc, &total_c, &free_c) != 0 || bpc == 0u) {
        return 0;
    }
    *out_free_bytes = (uint64_t)free_c * (uint64_t)bpc;
    return 1;
#else
    return 0;
#endif
}

#endif /* Z52_FW_PLATFORM_BACKEND_H */
