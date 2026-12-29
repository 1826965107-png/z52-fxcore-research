#include "pcnnp_af.h"

/*
 * Clean-room IPU admission gate, in-flight observer, and quiesce drain engine
 * for Nikon Z5 II C1.20 (--profile debug, Loader Slots 80..87 + 0-slot
 * ipu_service callback wrapper at FW_IPU_SVC_CB_SLOT_VA).
 */

static inline uint32_t ipu_load32(const volatile uint32_t *p) {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static inline int ipu_state_ready(volatile z52_pcnnp_af_state_t *st) {
    return __atomic_load_n(&st->magic, __ATOMIC_ACQUIRE) == Z52_PCNNP_MAGIC &&
           st->version == Z52_PCNNP_VERSION;
}

static inline void ipu_mark_gap(volatile z52_pcnnp_ipu_gate_t *ipu) {
    __atomic_store_n(&ipu->observer_gap, 1u, __ATOMIC_RELEASE);
}

/* Bounded atomic reservation adjustment (+1 or -1). Never spins unboundedly. */
static void ipu_release_reservation(volatile z52_pcnnp_ipu_gate_t *ipu) {
    for (uint32_t tries = 0u; tries < Z52_IPU_GATE_CAS_RETRIES; ++tries) {
        uint32_t gw = __atomic_load_n(&ipu->gate_word, __ATOMIC_ACQUIRE);
        if ((gw & Z52_IPU_GATE_RETIRED) != 0u) return;
        const uint32_t cnt = gw & Z52_IPU_GATE_COUNT_MASK;
        if (cnt == 0u || cnt > Z52_IPU_GATE_MAX_RES) {
            ipu_mark_gap(ipu);
            return;
        }
        const uint32_t next = (gw & ~Z52_IPU_GATE_COUNT_MASK) | (cnt - 1u);
        if (__atomic_compare_exchange_n(
                &ipu->gate_word, &gw, next, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return;
        }
    }
    ipu_mark_gap(ipu);
}

static void ipu_adjust_service(volatile z52_pcnnp_ipu_gate_t *ipu, int delta) {
    for (uint32_t tries = 0u; tries < Z52_IPU_GATE_CAS_RETRIES; ++tries) {
        uint32_t cur = __atomic_load_n(&ipu->service_active, __ATOMIC_ACQUIRE);
        if (delta > 0) {
            if (cur >= 64u) {
                ipu_mark_gap(ipu);
                return;
            }
            if (__atomic_compare_exchange_n(
                    &ipu->service_active, &cur, cur + 1u,
                    0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return;
            }
        } else {
            if (cur == 0u || cur > 64u) {
                ipu_mark_gap(ipu);
                return;
            }
            if (__atomic_compare_exchange_n(
                    &ipu->service_active, &cur, cur - 1u,
                    0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return;
            }
        }
    }
    ipu_mark_gap(ipu);
}

void z52_pcnnp_ipu_service_enter(volatile z52_pcnnp_af_state_t *st) {
    if (!st || !ipu_state_ready(st)) return;
    __atomic_add_fetch(&st->ipu.service_calls, 1u, __ATOMIC_ACQ_REL);
    ipu_adjust_service(&st->ipu, +1);
}

void z52_pcnnp_ipu_service_exit(volatile z52_pcnnp_af_state_t *st) {
    if (!st || !ipu_state_ready(st)) return;
    ipu_adjust_service(&st->ipu, -1);
}

#if FW_BE_BARE_METAL && !defined(Z52_PCNNP_HOST_SIM)
static void pcnnp_ipu_service_wrap(uint32_t event_bits) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_ipu_service_enter(st);
    ((void (*)(uint32_t))(uintptr_t)FW_IPU_SVC_FN_VA)(event_bits);
    z52_pcnnp_ipu_service_exit(st);
}
#endif

int z52_pcnnp_ipu_try_hook_service(volatile z52_pcnnp_af_state_t *st) {
    if (!st || !ipu_state_ready(st)) return 0;
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;
    if (ipu_load32(&ipu->service_hooked) != 0u) return 1;
#if FW_BE_BARE_METAL && !defined(Z52_PCNNP_HOST_SIM)
    volatile uint64_t *slot = (volatile uint64_t *)(uintptr_t)FW_IPU_SVC_CB_SLOT_VA;
    const uint64_t wrap_va = (uint64_t)(uintptr_t)&pcnnp_ipu_service_wrap;
    uint64_t cur = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (cur == wrap_va) {
        __atomic_store_n(&ipu->service_hooked, 1u, __ATOMIC_RELEASE);
        return 1;
    }
    if (cur != FW_IPU_SVC_FN_VA) {
        return 0;
    }
    uint64_t expected = FW_IPU_SVC_FN_VA;
    if (__atomic_compare_exchange_n(
            slot, &expected, wrap_va, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        z52_mem_wmb();
        __atomic_store_n(&ipu->service_hooked, 1u, __ATOMIC_RELEASE);
        return 1;
    }
    if (__atomic_load_n(slot, __ATOMIC_ACQUIRE) == wrap_va) {
        __atomic_store_n(&ipu->service_hooked, 1u, __ATOMIC_RELEASE);
        return 1;
    }
    return 0;
#else
    __atomic_store_n(&ipu->service_hooked, 1u, __ATOMIC_RELEASE);
    return 1;
#endif
}

/* -------------------------------------------------------------------------
 * Loader Slots 80..87 callbacks (pure C, bounded atomics, zero blocking).
 * ------------------------------------------------------------------------- */

/* Slot 80: Acquiring callers of fw_ipu_ready (9 BL sites). */
void z52_pcnnp_ipu_ready_acq_after(uint64_t *regs) {
    if (!regs) return;
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    if (!ipu_state_ready(st)) return;
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;

    uint32_t gw = ipu_load32(&ipu->gate_word);
    if ((gw & Z52_IPU_GATE_CLOSED) != 0u) {
        regs[0] = 0ULL;
        __atomic_add_fetch(&ipu->blocked_submits, 1u, __ATOMIC_RELAXED);
        return;
    }
    if ((gw & Z52_IPU_GATE_RETIRED) != 0u) return;
    if ((regs[0] & 1ULL) == 0ULL) return;

    for (uint32_t tries = 0u; tries < Z52_IPU_GATE_CAS_RETRIES; ++tries) {
        gw = __atomic_load_n(&ipu->gate_word, __ATOMIC_ACQUIRE);
        if ((gw & Z52_IPU_GATE_CLOSED) != 0u) {
            regs[0] = 0ULL;
            __atomic_add_fetch(&ipu->blocked_submits, 1u, __ATOMIC_RELAXED);
            return;
        }
        if ((gw & Z52_IPU_GATE_RETIRED) != 0u) return;
        const uint32_t cnt = gw & Z52_IPU_GATE_COUNT_MASK;
        if (cnt >= Z52_IPU_GATE_MAX_RES) {
            regs[0] = 0ULL;
            __atomic_add_fetch(&ipu->blocked_submits, 1u, __ATOMIC_RELAXED);
            return;
        }
        const uint32_t next = (gw & ~Z52_IPU_GATE_COUNT_MASK) | (cnt + 1u);
        if (__atomic_compare_exchange_n(
                &ipu->gate_word, &gw, next, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return;
        }
    }
    regs[0] = 0ULL;
    __atomic_add_fetch(&ipu->blocked_submits, 1u, __ATOMIC_RELAXED);
    ipu_mark_gap(ipu);
}

/* Slot 81: Probe-only caller of fw_ipu_ready (0x40C89518). Never reserves. */
void z52_pcnnp_ipu_ready_probe_after(uint64_t *regs) {
    if (!regs) return;
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    if (!ipu_state_ready(st)) return;
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;
    if ((ipu_load32(&ipu->gate_word) & Z52_IPU_GATE_CLOSED) != 0u) {
        regs[0] = 0ULL;
        __atomic_add_fetch(&ipu->blocked_submits, 1u, __ATOMIC_RELAXED);
    }
}

/* Slot 82: fw_ipu_take (8 BL sites). Release reservation only if node == NULL. */
void z52_pcnnp_ipu_take_after(uint64_t *regs) {
    if (!regs || regs[0] != 0ULL) return;
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    if (!ipu_state_ready(st)) return;
    ipu_release_reservation(&st->ipu);
}

/* Slot 83: fw_ipu_post (7 BL + 1 tail B). Always release reservation after enqueue. */
void z52_pcnnp_ipu_post_after(uint64_t *regs) {
    (void)regs;
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    if (!ipu_state_ready(st)) return;
    ipu_release_reservation(&st->ipu);
}

static int ipu_svc_node_index(uint64_t va, uint32_t *out_idx) {
    if (va < FW_IPU_SVC_NODE_BASE_VA) return 0;
    const uint64_t delta = va - FW_IPU_SVC_NODE_BASE_VA;
    const uint64_t span = (uint64_t)FW_IPU_SVC_NODE_COUNT * FW_IPU_SVC_NODE_STRIDE;
    if (delta >= span || (delta % FW_IPU_SVC_NODE_STRIDE) != 0ULL) return 0;
    *out_idx = (uint32_t)(delta / FW_IPU_SVC_NODE_STRIDE);
    return 1;
}

static int ipu_begin_counter_update(volatile z52_pcnnp_ipu_gate_t *ipu, uint32_t *out_seq) {
    for (uint32_t tries = 0u; tries < Z52_IPU_GATE_CAS_RETRIES; ++tries) {
        uint32_t s = __atomic_load_n(&ipu->seq, __ATOMIC_ACQUIRE);
        if ((s & 1u) != 0u) {
            continue;
        }
        if (__atomic_compare_exchange_n(
                &ipu->seq, &s, s + 1u, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            *out_seq = s + 1u;
            return 1;
        }
    }
    ipu_mark_gap(ipu);
    return 0;
}

static void ipu_end_counter_update(volatile z52_pcnnp_ipu_gate_t *ipu, uint32_t odd_seq) {
    __atomic_store_n(&ipu->seq, odd_seq + 1u, __ATOMIC_RELEASE);
}

static uint32_t ipu_popcount16(uint32_t mask) {
    uint32_t n = 0u;
    while (mask != 0u) {
        mask &= (mask - 1u);
        n++;
    }
    return n;
}

/* Slot 84: fw_ipu_drv_submit (2 BL sites: 0x40C9A878, 0x40C9A8C4).
 * regs[0] = return code (0=ok), regs[3] = x19 (service node in 0x0A02FBAAE0). */
void z52_pcnnp_ipu_submit_after(uint64_t *regs) {
    if (!regs) return;
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    if (!ipu_state_ready(st)) return;
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;

    uint32_t seq = 0u;
    if (!ipu_begin_counter_update(ipu, &seq)) return;

    uint32_t idx = 0u;
    if ((uint32_t)regs[0] != 0u || !ipu_svc_node_index(regs[3], &idx)) {
        if ((uint32_t)regs[0] == 0u) ipu_mark_gap(ipu);
        ipu_end_counter_update(ipu, seq);
        return;
    }

    const uint32_t bit = 1u << idx;
    if ((ipu->pending_mask & bit) != 0u) {
        ipu_mark_gap(ipu);
    } else {
        ipu->pending_mask |= bit;
        ipu->submits++;
        const uint32_t active = ipu_popcount16(ipu->pending_mask);
        if (active > ipu->inflight_peak) ipu->inflight_peak = active;
    }
    ipu_end_counter_update(ipu, seq);
}

/* Slot 85: fw_ipu_drv_complete (0x40C9A4A4).
 * Capture drv_node->assoc (+0x30) before completion returns node to free pool,
 * then retire the service node in pending_mask after the free-pool return. */
void z52_pcnnp_ipu_complete_before(uint64_t *regs) {
    if (!regs) return;
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    if (!ipu_state_ready(st)) return;
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;

    const uint64_t drv_va = regs[0];
    uint64_t svc_va = 0ULL;
    if (drv_va >= FW_IPU_DRV_NODE_BASE_VA) {
        const uint64_t delta = drv_va - FW_IPU_DRV_NODE_BASE_VA;
        const uint64_t span = (uint64_t)FW_IPU_DRV_NODE_COUNT * FW_IPU_DRV_NODE_STRIDE;
        if (delta < span && (delta % FW_IPU_DRV_NODE_STRIDE) == 0ULL) {
            svc_va = z52_mmio_rd64((uintptr_t)(drv_va + FW_IPU_DRV_NODE_ASSOC_OFF));
        }
    }
    for (uint32_t i = 0u; i < Z52_PCNNP_CALLS; ++i) {
        uint64_t free_key = 0ULL;
        if (__atomic_compare_exchange_n(
                &ipu->complete_frame[i], &free_key, (uint64_t)(uintptr_t)regs,
                0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            ipu->complete_svc[i] = svc_va;
            return;
        }
    }
    ipu_mark_gap(ipu);
}

void z52_pcnnp_ipu_complete_after(uint64_t *regs) {
    if (!regs) return;
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    if (!ipu_state_ready(st)) return;
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;

    uint64_t svc_va = 0ULL;
    int found = 0;
    for (uint32_t i = 0u; i < Z52_PCNNP_CALLS; ++i) {
        if (__atomic_load_n(&ipu->complete_frame[i], __ATOMIC_ACQUIRE) ==
            (uint64_t)(uintptr_t)regs) {
            svc_va = ipu->complete_svc[i];
            ipu->complete_svc[i] = 0ULL;
            __atomic_store_n(&ipu->complete_frame[i], 0ULL, __ATOMIC_RELEASE);
            found = 1;
            break;
        }
    }
    if (!found || svc_va == 0ULL) return;

    uint32_t idx = 0u;
    if (!ipu_svc_node_index(svc_va, &idx)) return;

    uint32_t seq = 0u;
    if (!ipu_begin_counter_update(ipu, &seq)) return;
    const uint32_t bit = 1u << idx;
    if ((ipu->pending_mask & bit) != 0u) {
        ipu->pending_mask &= ~bit;
        ipu->completes++;
    }
    ipu_end_counter_update(ipu, seq);
}

/* Slot 86: fw_ipu_drv_reset (0x40C9A694). Invalidate pending mask & latch gap. */
void z52_pcnnp_ipu_reset_before(uint64_t *regs) {
    (void)regs;
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    if (!ipu_state_ready(st)) return;
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;

    uint32_t seq = 0u;
    if (!ipu_begin_counter_update(ipu, &seq)) {
        __atomic_add_fetch(&ipu->resets, 1u, __ATOMIC_RELAXED);
        return;
    }
    ipu->resets++;
    ipu->pending_mask = 0u;
    ipu_mark_gap(ipu);
    ipu_end_counter_update(ipu, seq);
}

/* Slot 87: stock PCNNP ROM->NPU DMA observation (0x40C9BC90, 0x40C9B940).
 * Count non-empty stock DMA writes targeting the NPU NC model window using an
 * atomic counter directly (no contention on ipu->seq across RTOS tasks). */
void z52_pcnnp_dma_obs_before(uint64_t *regs) {
    if (!regs) return;
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    if (!ipu_state_ready(st)) return;
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;

    const uint64_t dst = regs[1];
    const uint32_t len = (uint32_t)regs[3];
    if (len == 0u || dst < FW_PCNNP_NPU_NC_WIN_LO || dst >= FW_PCNNP_NPU_NC_WIN_HI) {
        return;
    }

    __atomic_add_fetch(&ipu->dma_hits, 1u, __ATOMIC_RELEASE);
}

/* -------------------------------------------------------------------------
 * Hardware queue quiescence inspection & bounded admission drain.
 * ------------------------------------------------------------------------- */

#if !defined(Z52_PCNNP_HOST_SIM)
static int ipu_empty_head(uint64_t addr) {
    const uint64_t next = z52_mmio_rd64((uintptr_t)addr);
    const uint64_t prev = z52_mmio_rd64((uintptr_t)(addr + 8u));
    return next == addr && prev == addr;
}

static int ipu_walk_pool(
    uint64_t head, uint64_t first, uint32_t stride, uint32_t max_count,
    uint32_t *out_count) {
    uint64_t prev = head;
    const uint64_t span = (uint64_t)stride * max_count;
    for (uint32_t n = 0u; n <= max_count; ++n) {
        const uint64_t next = z52_mmio_rd64((uintptr_t)prev);
        if (next == head) {
            if (z52_mmio_rd64((uintptr_t)(head + 8u)) != prev) return 0;
            *out_count = n;
            return 1;
        }
        if (n == max_count || next < first || next - first >= span ||
            ((next - first) % stride) != 0ULL ||
            z52_mmio_rd64((uintptr_t)(next + 8u)) != prev) {
            return 0;
        }
        prev = next;
    }
    return 0;
}

/* Boot handshake cmd=5 (len=0xA8, assoc=NULL) may legitimately occupy up to 2
 * nodes in FW_IPU_Q_DRV_ACT_VA (0x0A02DAEFC0) or orphan 1 node from F0F8. */
static int ipu_drv_active_idle(uint32_t *out_boot_nodes) {
    const uint64_t head = FW_IPU_Q_DRV_ACT_VA;
    const uint64_t first = FW_IPU_DRV_NODE_BASE_VA;
    const uint64_t span = (uint64_t)FW_IPU_DRV_NODE_STRIDE * FW_IPU_DRV_NODE_COUNT;
    uint64_t prev = head;
    for (uint32_t n = 0u; n <= 2u; ++n) {
        const uint64_t next = z52_mmio_rd64((uintptr_t)prev);
        if (next == head) {
            if (z52_mmio_rd64((uintptr_t)(head + 8u)) != prev) return 0;
            *out_boot_nodes = n;
            return 1;
        }
        if (n == 2u || next < first || next - first >= span ||
            ((next - first) % FW_IPU_DRV_NODE_STRIDE) != 0ULL ||
            z52_mmio_rd64((uintptr_t)(next + 8u)) != prev) {
            return 0;
        }
        const uint32_t cmd = z52_mmio_rd32((uintptr_t)(next + FW_IPU_DRV_NODE_CMD_OFF));
        const uint32_t len = z52_mmio_rd32((uintptr_t)(next + FW_IPU_DRV_NODE_LEN_OFF));
        const uint64_t assoc = z52_mmio_rd64((uintptr_t)(next + FW_IPU_DRV_NODE_ASSOC_OFF));
        if (cmd != FW_IPU_BOOT_CMD || len != FW_IPU_BOOT_LEN || assoc != 0ULL) {
            return 0;
        }
        prev = next;
    }
    return 0;
}
#endif

static uint32_t ipu_queues_diag(uint32_t *drv_free_out) {
#ifdef Z52_PCNNP_HOST_SIM
    return z52_pcnnp_host_queues_diag(drv_free_out);
#else
    uint32_t bits = 0u;
    uint32_t boot_nodes = 0u;
    uint32_t svc_free = 0u;
    uint32_t drv_free = 0u;
    if (!ipu_empty_head(FW_IPU_Q_SVC_0_VA)) bits |= (1u << 0);
    if (!ipu_empty_head(FW_IPU_Q_SVC_1_VA)) bits |= (1u << 1);
    if (!ipu_empty_head(FW_IPU_Q_SVC_2_VA)) bits |= (1u << 2);
    if (!ipu_empty_head(FW_IPU_Q_DRV_0_VA)) bits |= (1u << 3);
    if (!ipu_drv_active_idle(&boot_nodes)) bits |= (1u << 4);
    if (!ipu_empty_head(FW_IPU_Q_DRV_2_VA)) bits |= (1u << 5);
    if (z52_mmio_rd32((uintptr_t)FW_IPU_IRQ_RD_VA) !=
        z52_mmio_rd32((uintptr_t)FW_IPU_IRQ_WR_VA)) {
        bits |= (1u << 6);
    }
    if (!ipu_walk_pool(FW_IPU_SVC_FREE_HEAD_VA, FW_IPU_SVC_NODE_BASE_VA,
                       FW_IPU_SVC_NODE_STRIDE, FW_IPU_SVC_NODE_COUNT, &svc_free) ||
        svc_free != FW_IPU_SVC_NODE_COUNT) {
        bits |= (1u << 7);
    }
    if (!ipu_walk_pool(FW_IPU_DRV_FREE_HEAD_VA, FW_IPU_DRV_NODE_BASE_VA,
                       FW_IPU_DRV_NODE_STRIDE, FW_IPU_DRV_NODE_COUNT, &drv_free) ||
        drv_free < FW_IPU_DRV_FREE_MIN || drv_free > FW_IPU_DRV_NODE_COUNT ||
        drv_free + boot_nodes > FW_IPU_DRV_NODE_COUNT) {
        bits |= (1u << 8);
    }
    if (drv_free_out) *drv_free_out = drv_free;
    return bits;
#endif
}

int z52_pcnnp_ipu_boot_ready(void) {
    return z52_mmio_rd32((uintptr_t)FW_PCNNP_LOADER_STEP_VA) >= FW_PCNNP_LOADER_STEP_DONE;
}

int z52_pcnnp_ipu_healthy(volatile z52_pcnnp_af_state_t *st) {
    if (!st || !ipu_state_ready(st)) return 0;
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;
    if (ipu_load32(&ipu->fault_isolated) != 0u ||
        ipu_load32(&ipu->observer_gap) != 0u ||
        ipu_load32(&ipu->service_hooked) == 0u ||
        !z52_pcnnp_ipu_boot_ready()) {
        return 0;
    }
    if (ipu_load32(&ipu->live_mask) != 0u) {
        if (ipu_load32(&ipu->dma_hits) != ipu->baseline_dma ||
            ipu_load32(&ipu->resets) != ipu->baseline_reset) {
            return 0;
        }
    }
    return 1;
}

void z52_pcnnp_ipu_retire_if_gapped(volatile z52_pcnnp_af_state_t *st) {
    if (!st || !ipu_state_ready(st)) return;
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;
    if (ipu_load32(&ipu->observer_gap) == 0u) return;
    for (uint32_t tries = 0u; tries < Z52_IPU_GATE_CAS_RETRIES; ++tries) {
        uint32_t gw = ipu_load32(&ipu->gate_word);
        if ((gw & (Z52_IPU_GATE_CLOSED | Z52_IPU_GATE_RETIRED)) != 0u) {
            return;
        }
        if (__atomic_compare_exchange_n(
                &ipu->gate_word, &gw, Z52_IPU_GATE_RETIRED,
                0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return;
        }
    }
}

uint32_t z52_pcnnp_ipu_quiet_check(
    volatile z52_pcnnp_af_state_t *st, uint32_t seq, uint32_t svc_calls, uint32_t *drv_free_out) {
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;
    uint32_t drv_free = 0u;
    uint32_t diag = ipu_queues_diag(&drv_free);
    if (drv_free_out) *drv_free_out = drv_free;

    const uint32_t gw = ipu_load32(&ipu->gate_word);
    uint32_t svc = ipu_load32(&ipu->service_active);
    uint32_t res = gw & 0x7FFFFFFFu;
    if (svc > 0x7Fu) svc = 0x7Fu;
    if (res > 0xFFFu) res = 0xFFFu;
    diag |= (svc << 9) | (res << 16);

    if (ipu_load32(&ipu->pending_mask) != 0u) diag |= (1u << 28);
    if (ipu_load32(&ipu->submits) != ipu_load32(&ipu->completes)) diag |= (1u << 29);
    if ((seq & 1u) != 0u || (gw & Z52_IPU_GATE_CLOSED) == 0u ||
        (gw & Z52_IPU_GATE_RETIRED) != 0u || ipu_load32(&ipu->service_active) != 0u ||
        seq != ipu_load32(&ipu->seq) ||
        svc_calls != ipu_load32(&ipu->service_calls)) {
        diag |= (1u << 30);
    }
    if (!z52_pcnnp_ipu_healthy(st)) diag |= (1u << 31);
    return diag;
}

int z52_pcnnp_ipu_quiet(volatile z52_pcnnp_af_state_t *st, uint32_t seq, uint32_t svc_calls) {
    uint32_t drv_free = 0u;
    return z52_pcnnp_ipu_quiet_check(st, seq, svc_calls, &drv_free) == 0u;
}

void z52_pcnnp_ipu_reopen(volatile z52_pcnnp_af_state_t *st, uint64_t start_us) {
    if (!st || !ipu_state_ready(st)) return;
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;
    ipu->gate_state = Z52_IPU_STATE_OPEN;
    __atomic_fetch_and(&ipu->gate_word, ~Z52_IPU_GATE_CLOSED, __ATOMIC_RELEASE);
    const uint64_t now_us = z52_mem_now_us();
    const uint64_t delta = (now_us >= start_us) ? (now_us - start_us) : 0ULL;
    const uint32_t us = (delta > UINT32_MAX) ? UINT32_MAX : (uint32_t)delta;
    ipu->last_gate_us = us;
    if (us > ipu->max_gate_us) ipu->max_gate_us = us;
}

void z52_pcnnp_ipu_isolate(volatile z52_pcnnp_af_state_t *st, uint32_t err) {
    if (!st || !ipu_state_ready(st)) return;
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;
    uint32_t dummy = 0u;
    ipu->quiet_diag = z52_pcnnp_ipu_quiet_check(
        st, ipu_load32(&ipu->seq), ipu_load32(&ipu->service_calls), &dummy) | (1u << 31);
    __atomic_store_n(&ipu->fault_isolated, 1u, __ATOMIC_RELEASE);
    ipu->gate_state = Z52_IPU_STATE_FAULT_ISOLATED;
    ipu->rollback_pending = 1u;
    ipu->rollback_reason = err;
    st->last_error = err;
}

uint32_t z52_pcnnp_ipu_drain(
    volatile z52_pcnnp_af_state_t *st, int allow_media_absent,
    char drive, uint32_t mount_gen, uint64_t *out_start_us) {
    if (!st || !ipu_state_ready(st) || !out_start_us) return Z52_PCNNP_ERR_IPU_BUSY;
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;
    *out_start_us = 0ULL;
    ipu->quiet_diag = 0u;

    /* Pre-wait briefly for any in-flight jobs to finish before closing admission. */
    for (uint32_t i = 0u; ipu_load32(&ipu->pending_mask) != 0u; ++i) {
        if (!allow_media_absent &&
            (!(mount_gen & 1u) || z52_fs_mount_gen(drive) != mount_gen)) {
            return Z52_PCNNP_ERR_STALE_MOUNT;
        }
        if (!z52_pcnnp_ipu_healthy(st) || i >= Z52_IPU_PENDING_WAIT_TICKS) {
            uint32_t dummy = 0u;
            ipu->quiet_diag = z52_pcnnp_ipu_quiet_check(
                st, ipu_load32(&ipu->seq), ipu_load32(&ipu->service_calls), &dummy);
            return Z52_PCNNP_ERR_IPU_BUSY;
        }
        ipu->quiesce_waits++;
        z52_rtos_sleep_ms(1u);
    }

    if (!allow_media_absent &&
        (!(mount_gen & 1u) || z52_fs_mount_gen(drive) != mount_gen)) {
        return Z52_PCNNP_ERR_STALE_MOUNT;
    }
    if (!z52_pcnnp_ipu_healthy(st)) {
        uint32_t dummy = 0u;
        ipu->quiet_diag = z52_pcnnp_ipu_quiet_check(
            st, ipu_load32(&ipu->seq), ipu_load32(&ipu->service_calls), &dummy);
        return Z52_PCNNP_ERR_IPU_BUSY;
    }

    /* Atomically close admission with bounded CAS retries under active AF traffic. */
    int closed = 0;
    for (uint32_t tries = 0u; tries < Z52_IPU_GATE_CAS_RETRIES; ++tries) {
        uint32_t old = ipu_load32(&ipu->gate_word);
        if ((old & (Z52_IPU_GATE_CLOSED | Z52_IPU_GATE_RETIRED)) != 0u) {
            break;
        }
        if (__atomic_compare_exchange_n(
                &ipu->gate_word, &old, old | Z52_IPU_GATE_CLOSED,
                0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            closed = 1;
            break;
        }
    }
    if (!closed) {
        uint32_t dummy = 0u;
        ipu->quiet_diag = z52_pcnnp_ipu_quiet_check(
            st, ipu_load32(&ipu->seq), ipu_load32(&ipu->service_calls), &dummy);
        return Z52_PCNNP_ERR_IPU_BUSY;
    }

    const uint64_t t0 = z52_mem_now_us();
    *out_start_us = t0;
    ipu->gate_state = Z52_IPU_STATE_DRAINING;

    uint32_t err = Z52_PCNNP_ERR_IPU_BUSY;
    uint32_t prev_seq = UINT32_MAX;
    uint32_t prev_svc = UINT32_MAX;
    uint32_t prev_drv_free = UINT32_MAX;

    for (uint32_t i = 0u; i < Z52_IPU_DRAIN_MAX_TICKS; ++i) {
        if (!allow_media_absent &&
            (!(mount_gen & 1u) || z52_fs_mount_gen(drive) != mount_gen)) {
            err = Z52_PCNNP_ERR_STALE_MOUNT;
            break;
        }
        const uint32_t seq = ipu_load32(&ipu->seq);
        const uint32_t svc = ipu_load32(&ipu->service_calls);
        uint32_t drv_free = 0u;
        const uint32_t diag = z52_pcnnp_ipu_quiet_check(st, seq, svc, &drv_free);
        const uint64_t now_us = z52_mem_now_us();
        if (!z52_pcnnp_ipu_healthy(st) ||
            (now_us >= t0 && (now_us - t0) >= (uint64_t)Z52_IPU_DRAIN_MAX_US)) {
            ipu->quiet_diag = diag ? diag : (1u << 30);
            break;
        }
        if (diag == 0u) {
            if (seq == prev_seq && svc == prev_svc && drv_free == prev_drv_free) {
                ipu->quiet_diag = 0u;
                ipu->gate_state = Z52_IPU_STATE_CLOSED_IDLE;
                return Z52_PCNNP_ERR_OK;
            }
            ipu->quiet_diag = (prev_seq != UINT32_MAX && drv_free != prev_drv_free)
                ? (1u << 8) : (1u << 30);
            prev_seq = seq;
            prev_svc = svc;
            prev_drv_free = drv_free;
        } else {
            ipu->quiet_diag = diag;
            prev_seq = UINT32_MAX;
            prev_svc = UINT32_MAX;
            prev_drv_free = UINT32_MAX;
        }
        ipu->quiesce_waits++;
        z52_rtos_sleep_ms(1u);
    }

    z52_pcnnp_ipu_reopen(st, t0);
    return err;
}
