#include "geometry.h"
#include "z52_gate.h"
#include "z52_cam_state.h"
#include "z52_mem.h"
#include "z52_mp_disp.h"
#include "z52_ram_slots.h"

#ifndef Z52_RAM_DESQUEEZE_VA
#error "Missing desqueeze state allocation"
#endif
typedef struct {
    uint32_t selected, applied;
    uintptr_t owner;
    uint32_t dev, aspect;
    uint32_t updates, rejected, refreshes, busy;
    uint32_t last_native, last_shown;
    uint32_t mp_ready;
} dsq_state;
_Static_assert(sizeof(dsq_state) <= Z52_RAM_DESQUEEZE_SIZE, "desqueeze state");
_Static_assert(Z52_RAM_DESQUEEZE_VA % _Alignof(dsq_state) == 0, "desqueeze alignment");

static inline volatile dsq_state *state(void) {
    return (volatile dsq_state *)(uintptr_t)Z52_RAM_DESQUEEZE_VA;
}

uint32_t z52_dsq_get(void) {
    uint32_t idx = __atomic_load_n(&state()->selected, __ATOMIC_ACQUIRE);
    return idx < DSQ_COUNT ? idx : 0u;
}

/* MoviePlay / single-cover preview ratio query; valid only while armed. */
static uint32_t z52_dsq_playback_ratio(void) {
    if (!z52_cam_is_video_mode() || !z52_feature_enabled(Z52_FEAT_DESQUEEZE)) {
        return 0u;
    }
    return z52_dsq_get();
}

int z52_dsq_pick(uint32_t idx) {
    if (idx >= DSQ_COUNT || z52_cam_is_recording()) return -1;
    if (idx) z52_gate_arm_from_menu();
    __atomic_store_n(&state()->selected, idx, __ATOMIC_RELEASE);
    if (idx != 0u) {
        int ok = z52_mp_disp_set_desqueeze(z52_dsq_playback_ratio);
        __atomic_store_n(&state()->mp_ready, ok ? 1u : 0u, __ATOMIC_RELEASE);
    } else {
        z52_mp_disp_clear_desqueeze();
        __atomic_store_n(&state()->mp_ready, 0u, __ATOMIC_RELEASE);
    }
    return 0;
}

static uint32_t wanted(void) {
    return z52_cam_is_video_mode() && !z52_cam_is_playback_active() &&
           z52_feature_enabled(Z52_FEAT_DESQUEEZE) ? z52_dsq_get() : 0u;
}

void z52_dsq_mask(uint64_t *regs) {
    volatile dsq_state *s = state();
    if (wanted() != __atomic_load_n(&s->applied, __ATOMIC_ACQUIRE)) {
        regs[24] |= FW_DSQ_REFRESH_BIT;
        __atomic_add_fetch(&s->refreshes, 1u, __ATOMIC_RELAXED);
    }
}

/* The ABI v3 call trampoline replaces saved x0/x1 with return values.
 * Capture the final dev/aspect after OpenGate and match the same stack frame.
 * A concurrent call passes through unchanged and never owns the first frame. */
void z52_dsq_before(uint64_t *regs) {
    volatile dsq_state *s = state();
    if ((uint32_t)regs[0] > 2u || (uint32_t)regs[1] > 1u ||
        (!z52_dsq_get() && !__atomic_load_n(&s->applied, __ATOMIC_ACQUIRE))) return;
    uintptr_t empty = 0;
    if (!__atomic_compare_exchange_n(&s->owner, &empty, (uintptr_t)regs, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        __atomic_add_fetch(&s->busy, 1u, __ATOMIC_RELAXED);
        return;
    }
    s->dev = (uint32_t)regs[0];
    s->aspect = (uint32_t)regs[1];
}

void z52_dsq_after(uint64_t *regs) {
    volatile dsq_state *s = state();
    if (__atomic_load_n(&s->owner, __ATOMIC_ACQUIRE) != (uintptr_t)regs) return;
    const uintptr_t dst = (uintptr_t)regs[3];
    const uint32_t idx = wanted();
    if ((uint32_t)regs[0] == 1u && !(dst & 1u) && z52_mem_to_pa(dst, 8u)) {
        volatile uint16_t *p = (volatile uint16_t *)dst;
        uint16_t rect[4] = {p[0], p[1], p[2], p[3]};
        if (!idx) {
            __atomic_store_n(&s->applied, 0u, __ATOMIC_RELEASE);
        } else if (dsq_fit(s->dev, s->aspect, idx, rect)) {
            s->last_native = p[1] | ((uint32_t)p[3] << 16);
            p[1] = rect[1];
            p[3] = rect[3];
            s->last_shown = rect[1] | ((uint32_t)rect[3] << 16);
            s->updates++;
            __atomic_store_n(&s->applied, idx, __ATOMIC_RELEASE);
        } else {
            s->rejected++;
            /* The rect was unknown and left untouched. Record that this
             * request was handled so mask polling does not spin refreshes. */
            __atomic_store_n(&s->applied, idx, __ATOMIC_RELEASE);
        }
    } else {
        s->rejected++;
    }
    __atomic_store_n(&s->owner, 0, __ATOMIC_RELEASE);
}
