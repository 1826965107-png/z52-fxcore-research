#include "pcnnp_af.h"

/* Spawn only on the first explicit menu request. Stock loader callbacks
 * never access the filesystem, create tasks, or signal a sleeping task. */
static void scan_task(uintptr_t ctx) {
    (void)ctx;
    for (;;) {
        z52_pcnnp_scan_pending();
        (void)z52_rtos_wait_signal_ms(250u);
    }
}

int z52_pcnnp_ensure_worker(void) {
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    const z52_rtos_task_cfg_t cfg = {
        .entry = scan_task,
        .stack = ram->stack,
        .stack_bytes = sizeof(ram->stack),
        .prio = FW_RTOS_PRIO_BG_LOW,
        .cpu_hint = FW_RTOS_CPU_WORKER,
    };
    return z52_rtos_task_spawn_once(&ram->state.worker, &cfg);
}

/* Called only from explicit UI menu pick (task context, never ISR/loader hooks).
 * Wakes scan_task immediately and waits boundedly so the parent menu short label
 * reflects the finished result upon return instead of stalling on "CHECK". */
void z52_pcnnp_notify_and_wait(uint32_t timeout_ms) {
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    volatile z52_pcnnp_af_state_t *st = &ram->state;
    const int32_t tid = z52_rtos_task_id(&ram->state.worker);
    if (tid > 0) {
        (void)z52_rtos_signal(tid);
    }
    if (timeout_ms == 0u) {
        return;
    }
    const uint64_t t0 = z52_mem_now_us();
    const uint64_t limit_us = (uint64_t)timeout_ms * 1000ULL;
    const uint32_t max_steps = (timeout_ms + 9u) / 10u;
    for (uint32_t step = 0u; step < max_steps; ++step) {
        if (__atomic_load_n(&st->sd_busy, __ATOMIC_ACQUIRE) == 0u) {
            return;
        }
        if (z52_mem_now_us() - t0 >= limit_us) {
            return;
        }
        z52_rtos_sleep_ms(10u);
    }
}

void z52_pcnnp_notify_cfg_wait(uint32_t prev_flush_gen, uint32_t timeout_ms) {
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    const int32_t tid = z52_rtos_task_id(&ram->state.worker);
    if (tid > 0) {
        (void)z52_rtos_signal(tid);
    }
    if (timeout_ms == 0u) {
        return;
    }
    const uint64_t t0 = z52_mem_now_us();
    const uint64_t limit_us = (uint64_t)timeout_ms * 1000ULL;
    const uint32_t max_steps = (timeout_ms + 9u) / 10u;
    for (uint32_t step = 0u; step < max_steps; ++step) {
        if (__atomic_load_n(&ram->cfg_flush_gen, __ATOMIC_ACQUIRE) != prev_flush_gen) {
            return;
        }
        if (z52_mem_now_us() - t0 >= limit_us) {
            return;
        }
        z52_rtos_sleep_ms(10u);
    }
}
