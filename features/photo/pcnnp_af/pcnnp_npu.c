#include "pcnnp_af.h"

/*
 * Engine B: NPU Normal-NC DRAM pool resolver, closed-gate 64-bit NC write +
 * full readback verification, conservative ROM rollback & Slot 78 DMA hooks.
 */

typedef uint64_t __attribute__((may_alias)) pcnnp_bulk64_t;

static uint32_t pcnnp_nc_equal(
    const volatile uint8_t *nc, const uint8_t *ref, uint32_t len) {
    uint32_t i = 0u;
    if ((((uintptr_t)nc | (uintptr_t)ref) & 7u) == 0u) {
        for (; i + 8u <= len; i += 8u) {
            if (*(const volatile pcnnp_bulk64_t *)(nc + i) !=
                *(const pcnnp_bulk64_t *)(ref + i)) {
                return 0u;
            }
        }
    }
    for (; i < len; ++i) {
        if (nc[i] != ref[i]) return 0u;
    }
    return 1u;
}

uint64_t z52_pcnnp_rom_slot(uint32_t slot, uint32_t *cap) {
    if (slot >= FW_PCNNP_SLOT_COUNT) return 0ULL;
    const uintptr_t desc  = (uintptr_t)(FW_PCNNP_TABLE_VA + (uint64_t)slot * FW_PCNNP_TABLE_STRIDE);
    const uint64_t start  = z52_mmio_rd64(desc);
    const uint64_t end    = z52_mmio_rd64(desc + 8u);
    const uint32_t length = z52_mmio_rd32(desc + 16u);
    if (!fw_pcnnp_rom_matches(slot, start, end) ||
        (length != 0u && length != end - start)) return 0ULL;
    if (cap) *cap = (uint32_t)(end - start);
    return start;
}

/* Resolve the verified Normal-NC NPU DRAM base for a given ROM slot [0..9].
 * Strictly enforces the L2[0..11] Normal-NC window (never touches the WB alias). */
static uint64_t pcnnp_npu_slot_dst(uint32_t slot, uint32_t *out_cap, uint64_t *out_rom_va) {
    if (out_cap) *out_cap = 0u;
    if (out_rom_va) *out_rom_va = 0ULL;
#ifdef Z52_PCNNP_HOST_SIM
    return z52_pcnnp_host_npu_slot_dst(slot, out_cap, out_rom_va);
#else
    if (slot >= FW_PCNNP_SLOT_COUNT || !z52_pcnnp_ipu_boot_ready()) return 0ULL;

    const uint64_t npu_base = z52_mmio_rd64((uintptr_t)FW_PCNNP_NPU_BASE_PTR_VA);
    const uint64_t cfg_ptr  = z52_mmio_rd64((uintptr_t)FW_PCNNP_NPU_CFG_PTR_VA);
    if (npu_base == 0ULL || cfg_ptr == 0ULL || (cfg_ptr & 3ULL) != 0ULL ||
        cfg_ptr > UINT64_MAX - 0x90ULL ||
        z52_mem_to_pa((uintptr_t)cfg_ptr, 0x90u) == 0ULL) {
        return 0ULL;
    }

    const uint32_t sub_off = z52_mmio_rd32((uintptr_t)(cfg_ptr + FW_PCNNP_NPU_CFG_SUBOFF_OFF));
    uint64_t acc = 0ULL;
    uint64_t rom_va = 0ULL;
    uint32_t cap = 0u;
    for (uint32_t i = 0u; i <= slot; ++i) {
        uint32_t span = 0u;
        const uint64_t s = z52_pcnnp_rom_slot(i, &span);
        if (!s || span < 0x90u) return 0ULL;
        if (i < slot) {
            if (!z52_pcnnp_add64(acc, span, &acc)) return 0ULL;
        } else {
            rom_va = s;
            cap = span;
        }
    }

    uint64_t dst_va = 0ULL;
    uint64_t dst_end = 0ULL;
    if (!z52_pcnnp_add64(npu_base, sub_off, &dst_va) ||
        !z52_pcnnp_add64(dst_va, acc, &dst_va) ||
        !z52_pcnnp_add64(dst_va, cap, &dst_end) ||
        (dst_va & 7ULL) != 0ULL ||
        dst_va < FW_PCNNP_NPU_NC_WIN_LO ||
        dst_end > FW_PCNNP_NPU_NC_WIN_HI ||
        dst_end <= dst_va) {
        return 0ULL;
    }
    if (out_cap) *out_cap = cap;
    if (out_rom_va) *out_rom_va = rom_va;
    return dst_va;
#endif
}

static int pcnnp_nc_header_matches_rom(uint64_t nc_base, uint64_t rom_va, uint32_t hdr_end) {
    if (!nc_base || !rom_va || hdr_end < 0x90u || hdr_end > Z52_PCNNP_HEADER_BYTES) return 0;
    return pcnnp_nc_equal(
        (const volatile uint8_t *)(uintptr_t)nc_base,
        (const uint8_t *)(uintptr_t)rom_va,
        hdr_end) != 0u;
}

/* Write payload to Normal-NC DRAM using 64-bit volatile stores + DSB SY, then
 * verify every byte and CRC-32 directly from 64-bit NC DRAM readback. */
static int pcnnp_nc_transfer_and_verify(
    volatile z52_pcnnp_af_state_t *st,
    uint32_t slot,
    uint64_t nc_base,
    uint64_t rom_va,
    uint32_t hdr_end,
    const uint8_t *source,
    uint32_t payload_bytes,
    uint32_t expected_crc,
    int is_rollback,
    uint32_t *out_readback_crc) {
    volatile uint8_t *dst = (volatile uint8_t *)(uintptr_t)(nc_base + hdr_end);
    const uint64_t t0 = z52_mem_now_us();

    uint32_t i = 0u;
    if ((((uintptr_t)dst | (uintptr_t)source) & 7u) == 0u) {
        for (; i + 8u <= payload_bytes; i += 8u) {
            *(volatile pcnnp_bulk64_t *)(dst + i) = *(const pcnnp_bulk64_t *)(source + i);
        }
    }
    for (; i < payload_bytes; ++i) {
        dst[i] = source[i];
    }
    z52_mem_dsb_sy();

    const uint64_t t1 = z52_mem_now_us();
    const uint64_t dt = (t1 >= t0) ? (t1 - t0) : 0ULL;
    st->ipu.last_copy_us = (dt > UINT32_MAX) ? UINT32_MAX : (uint32_t)dt;

#ifdef Z52_PCNNP_HOST_SIM
    z52_pcnnp_host_after_nc_write(slot, (uint8_t *)(uintptr_t)dst, payload_bytes, is_rollback);
#else
    (void)slot;
    (void)is_rollback;
#endif

    /* Full 64-bit NC readback comparison + CRC32 over the exact bytes read back. */
    uint32_t crc = Z52_CRC32_INIT;
    uint32_t fail_off = UINT32_MAX;
    uint8_t word_bytes[8];

    i = 0u;
    if ((((uintptr_t)dst | (uintptr_t)source) & 7u) == 0u) {
        for (; i + 8u <= payload_bytes; i += 8u) {
            const uint64_t got = *(const volatile pcnnp_bulk64_t *)(dst + i);
            const uint64_t exp = *(const pcnnp_bulk64_t *)(source + i);
            if (got != exp && fail_off == UINT32_MAX) {
                uint64_t diff = got ^ exp;
                uint32_t b = 0u;
                while ((diff & 0xFFULL) == 0ULL) {
                    diff >>= 8u;
                    b++;
                }
                fail_off = i + b;
            }
            for (uint32_t b = 0u; b < 8u; ++b) {
                word_bytes[b] = (uint8_t)(got >> (b * 8u));
            }
            crc = z52_crc32_update(crc, word_bytes, 8u);
        }
    }
    for (; i < payload_bytes; ++i) {
        const uint8_t got = dst[i];
        if (got != source[i] && fail_off == UINT32_MAX) fail_off = i;
        crc = z52_crc32_update(crc, &got, 1u);
    }

    z52_mem_mb();
    const uint32_t final_crc = z52_crc32_final(crc);
    if (out_readback_crc) *out_readback_crc = final_crc;
    if (fail_off != UINT32_MAX) st->ipu.last_fail_offset = fail_off;

    return fail_off == UINT32_MAX &&
           final_crc == expected_crc &&
           pcnnp_nc_header_matches_rom(nc_base, rom_va, hdr_end);
}

/* Closed-gate rollback helper for a single slot when gate is already CLOSED. */
static uint32_t pcnnp_rollback_slot_closed(
    volatile z52_pcnnp_af_state_t *st,
    uint32_t slot,
    uint64_t nc_base,
    uint64_t rom_va,
    uint32_t hdr_end,
    uint32_t payload_bytes,
    uint32_t rom_crc,
    uint64_t gate_t0) {
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;
    ipu->gate_state = Z52_IPU_STATE_RESTORING;
    const uint8_t *rom_body = (const uint8_t *)(uintptr_t)(rom_va + hdr_end);
    const uint32_t rb_seq = __atomic_load_n(&ipu->seq, __ATOMIC_ACQUIRE);
    const uint32_t rb_svc = __atomic_load_n(&ipu->service_calls, __ATOMIC_ACQUIRE);
    uint32_t rb_crc = 0u;

    if (!z52_pcnnp_ipu_quiet(st, rb_seq, rb_svc) ||
        !pcnnp_nc_transfer_and_verify(
            st, slot, nc_base, rom_va, hdr_end,
            rom_body, payload_bytes, rom_crc, 1, &rb_crc) ||
        !z52_pcnnp_ipu_quiet(st, rb_seq, rb_svc)) {
        z52_pcnnp_ipu_isolate(st, Z52_PCNNP_ERR_ROLLBACK_FAIL);
        return Z52_PCNNP_ERR_ROLLBACK_FAIL;
    }

    ipu->rollback_count++;
    ipu->live_gen++;
    ipu->live_mask &= ~(1u << slot);
    ipu->live_crc32[slot] = rb_crc;
    ipu->rom_crc32[slot] = rom_crc;
    z52_pcnnp_ipu_reopen(st, gate_t0);
    return Z52_PCNNP_ERR_OK;
}

uint32_t z52_pcnnp_npu_apply_verified(const z52_pcnnp_verified_model_t *verified) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;
    if (!verified || !verified->staged_payload ||
        verified->target_slot >= FW_PCNNP_SLOT_COUNT ||
        verified->payload_bytes == 0u) {
        return Z52_PCNNP_ERR_BAD_SIZE;
    }

    z52_pcnnp_ipu_retire_if_gapped(st);
    if (__atomic_load_n(&ipu->fault_isolated, __ATOMIC_ACQUIRE) != 0u) {
        return Z52_PCNNP_ERR_FAULT_ISOLATED;
    }
    if (z52_cam_is_recording()) return Z52_PCNNP_ERR_RECORDING;
    (void)z52_pcnnp_ipu_try_hook_service(st);
    if (!z52_pcnnp_ipu_boot_ready() || ipu->service_hooked == 0u) {
        return Z52_PCNNP_ERR_NO_NPU_POOL;
    }
    if (!z52_pcnnp_ipu_healthy(st)) {
        return Z52_PCNNP_ERR_IPU_BUSY;
    }

    const uint32_t slot = verified->target_slot;
    uint32_t cap = 0u;
    uint64_t rom_va = 0ULL;
    const uint64_t nc_base = pcnnp_npu_slot_dst(slot, &cap, &rom_va);
    if (!nc_base || !rom_va ||
        verified->header_end > cap ||
        verified->payload_bytes > cap - verified->header_end ||
        verified->payload_bytes > z52_staging_pool_size() ||
        !pcnnp_nc_header_matches_rom(nc_base, rom_va, verified->header_end)) {
        return Z52_PCNNP_ERR_NO_NPU_POOL;
    }

    const uint8_t *staging = verified->staged_payload;
    const uint8_t *rom_body = (const uint8_t *)(uintptr_t)(rom_va + verified->header_end);
    uint32_t fail_off = UINT32_MAX;
    uint32_t rc = z52_pcnnp_validate_payload_stream(
        staging, rom_body, verified->payload_bytes, &fail_off);
    if (rc) {
        ipu->last_fail_offset = fail_off;
        return rc;
    }

    const uint32_t rom_crc = z52_crc32(rom_body, verified->payload_bytes);
    const int is_stock = pcnnp_equal_bytes(staging, rom_body, verified->payload_bytes) != 0u;
    const volatile uint8_t *nc_body =
        (const volatile uint8_t *)(uintptr_t)(nc_base + verified->header_end);

    /* Fast open-gate No-op: skip closing IPU gate if NC DRAM already matches staged bytes. */
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    if (pcnnp_nc_equal(nc_body, staging, verified->payload_bytes) &&
        z52_pcnnp_ipu_healthy(st)) {
        ipu->rom_crc32[slot] = rom_crc;
        ipu->live_crc32[slot] = verified->payload_crc32;
        if (is_stock) {
            __atomic_fetch_and(&ipu->live_mask, ~(1u << slot), __ATOMIC_RELEASE);
            z52_pcnnp_clear_slot_meta(ram, slot);
        } else {
            if (__atomic_load_n(&ipu->live_mask, __ATOMIC_ACQUIRE) == 0u) {
                ipu->baseline_dma = __atomic_load_n(&ipu->dma_hits, __ATOMIC_ACQUIRE);
                ipu->baseline_reset = __atomic_load_n(&ipu->resets, __ATOMIC_ACQUIRE);
            }
            z52_pcnnp_publish_slot_meta(ram, slot, verified->drive, verified->mount_gen, verified->disp_name);
            __atomic_fetch_or(&ipu->live_mask, 1u << slot, __ATOMIC_RELEASE);
        }
        return Z52_PCNNP_ERR_OK;
    }

    /* Final open-gate safety checks before closing admission. */
    rc = z52_pcnnp_scan_error(verified->request);
    if (rc) return rc;
    if (!(verified->mount_gen & 1u) ||
        z52_fs_mount_gen(verified->drive) != verified->mount_gen) {
        return Z52_PCNNP_ERR_STALE_MOUNT;
    }

    uint64_t gate_t0 = 0ULL;
    rc = z52_pcnnp_ipu_drain(st, 0, verified->drive, verified->mount_gen, &gate_t0);
    if (rc) return rc;

    /* ---- Closed-gate atomic NPU write + full NC readback verify ---- */
    const uint32_t seq = __atomic_load_n(&ipu->seq, __ATOMIC_ACQUIRE);
    const uint32_t svc_calls = __atomic_load_n(&ipu->service_calls, __ATOMIC_ACQUIRE);
    const uint32_t closed_dma = __atomic_load_n(&ipu->dma_hits, __ATOMIC_ACQUIRE);
    const uint32_t closed_reset = __atomic_load_n(&ipu->resets, __ATOMIC_ACQUIRE);
    const uint32_t exp_dma = (ipu->live_mask == 0u) ? closed_dma : ipu->baseline_dma;
    const uint32_t exp_reset = (ipu->live_mask == 0u) ? closed_reset : ipu->baseline_reset;

    uint32_t tx_err = z52_pcnnp_scan_error(verified->request);
    if (tx_err == Z52_PCNNP_ERR_OK) {
        if (!pcnnp_nc_header_matches_rom(nc_base, rom_va, verified->header_end)) {
            tx_err = Z52_PCNNP_ERR_NO_NPU_POOL;
        } else if (!z52_pcnnp_ipu_quiet(st, seq, svc_calls) ||
                   closed_dma != exp_dma || closed_reset != exp_reset) {
            tx_err = Z52_PCNNP_ERR_IPU_BUSY;
        }
    }

    if (tx_err != Z52_PCNNP_ERR_OK) {
        z52_pcnnp_ipu_reopen(st, gate_t0);
        return tx_err;
    }

    ipu->gate_state = Z52_IPU_STATE_WRITING;
    ipu->last_fail_offset = UINT32_MAX;
    uint32_t rb_crc = 0u;
    const int write_ok = pcnnp_nc_transfer_and_verify(
        st, slot, nc_base, rom_va, verified->header_end,
        staging, verified->payload_bytes, verified->payload_crc32, 0, &rb_crc);

    const uint32_t post_stop = z52_pcnnp_scan_error(verified->request);
    if (!write_ok || !z52_pcnnp_ipu_quiet(st, seq, svc_calls) ||
        __atomic_load_n(&ipu->dma_hits, __ATOMIC_ACQUIRE) != exp_dma ||
        __atomic_load_n(&ipu->resets, __ATOMIC_ACQUIRE) != exp_reset) {
        tx_err = Z52_PCNNP_ERR_READBACK_FAIL;
    } else if (post_stop != Z52_PCNNP_ERR_OK) {
        tx_err = post_stop;
    } else if (!(verified->mount_gen & 1u) ||
               z52_fs_mount_gen(verified->drive) != verified->mount_gen) {
        tx_err = Z52_PCNNP_ERR_STALE_MOUNT;
    }

    if (tx_err != Z52_PCNNP_ERR_OK) {
        const uint32_t rb_rc = pcnnp_rollback_slot_closed(
            st, slot, nc_base, rom_va, verified->header_end,
            verified->payload_bytes, rom_crc, gate_t0);
        return (rb_rc != Z52_PCNNP_ERR_OK) ? rb_rc : tx_err;
    }

    if (__atomic_load_n(&ipu->live_mask, __ATOMIC_ACQUIRE) == 0u && !is_stock) {
        ipu->baseline_dma = exp_dma;
        ipu->baseline_reset = exp_reset;
    }
    ipu->commit_count++;
    ipu->live_gen++;
    ipu->rom_crc32[slot] = rom_crc;
    ipu->live_crc32[slot] = rb_crc;
    if (is_stock) {
        __atomic_fetch_and(&ipu->live_mask, ~(1u << slot), __ATOMIC_RELEASE);
        z52_pcnnp_clear_slot_meta(ram, slot);
    } else {
        /* Publish slot_name + atomic slot_vol BEFORE live_mask bit (SMP P0 #2). */
        z52_pcnnp_publish_slot_meta(ram, slot, verified->drive, verified->mount_gen, verified->disp_name);
        __atomic_fetch_and(&ram->rollback_slot_mask, ~(1u << slot), __ATOMIC_ACQ_REL);
        __atomic_fetch_or(&ipu->live_mask, 1u << slot, __ATOMIC_RELEASE);
    }
    z52_pcnnp_ipu_reopen(st, gate_t0);
    return Z52_PCNNP_ERR_OK;
}

/* Conservative ROM rollback for selected NPU slots (bitmask over 0..9; zero SD I/O required). */
uint32_t z52_pcnnp_npu_restore_slots(uint32_t slot_mask) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    volatile z52_pcnnp_ipu_gate_t *ipu = &st->ipu;
    z52_pcnnp_ram_t *ram = z52_pcnnp_ram();
    z52_pcnnp_ipu_retire_if_gapped(st);

    const uint32_t target_mask = slot_mask & Z52_PCNNP_ALL_SLOTS_MASK;
    if ((ipu->live_mask & target_mask) == 0u) {
        for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
            if ((target_mask & (1u << s)) != 0u) z52_pcnnp_clear_slot_meta(ram, s);
        }
        if (ipu->live_mask == 0u) ipu->rollback_pending = 0u;
        return Z52_PCNNP_ERR_OK;
    }
    if (__atomic_load_n(&ipu->fault_isolated, __ATOMIC_ACQUIRE) != 0u) {
        return Z52_PCNNP_ERR_FAULT_ISOLATED;
    }
    if (z52_cam_is_recording()) {
        ipu->rollback_pending = 1u;
        return Z52_PCNNP_ERR_RECORDING;
    }
    if (!z52_pcnnp_ipu_healthy(st)) {
        z52_pcnnp_ipu_isolate(st, Z52_PCNNP_ERR_FAULT_ISOLATED);
        return Z52_PCNNP_ERR_FAULT_ISOLATED;
    }

    for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
        if ((ipu->live_mask & target_mask & (1u << s)) == 0u) continue;

        uint32_t cap = 0u;
        uint64_t rom_va = 0ULL;
        const uint64_t nc_base = pcnnp_npu_slot_dst(s, &cap, &rom_va);
        if (!nc_base || !rom_va) {
            z52_pcnnp_ipu_isolate(st, Z52_PCNNP_ERR_NO_NPU_POOL);
            return Z52_PCNNP_ERR_NO_NPU_POOL;
        }

        const uint8_t *rom_hdr = (const uint8_t *)(uintptr_t)rom_va;
        const uint32_t hdr_end = pcnnp_rd_le32(rom_hdr + 0x18u);
        const uint32_t payload = pcnnp_rd_le32(rom_hdr + 0x20u);
        if (hdr_end < 0x90u || hdr_end > Z52_PCNNP_HEADER_BYTES ||
            payload == 0u || hdr_end > cap || payload > cap - hdr_end) {
            z52_pcnnp_ipu_isolate(st, Z52_PCNNP_ERR_ROM_SLOT);
            return Z52_PCNNP_ERR_ROM_SLOT;
        }

        const uint8_t *rom_body = rom_hdr + hdr_end;
        const volatile uint8_t *nc_body =
            (const volatile uint8_t *)(uintptr_t)(nc_base + hdr_end);
        const uint32_t rom_crc = z52_crc32(rom_body, payload);

        if (pcnnp_nc_header_matches_rom(nc_base, rom_va, hdr_end) &&
            pcnnp_nc_equal(nc_body, rom_body, payload) &&
            z52_pcnnp_ipu_healthy(st)) {
            ipu->live_mask &= ~(1u << s);
            ipu->live_crc32[s] = rom_crc;
            ipu->rom_crc32[s] = rom_crc;
            z52_pcnnp_clear_slot_meta(ram, s);
            continue;
        }

        uint64_t gate_t0 = 0ULL;
        const uint32_t drc = z52_pcnnp_ipu_drain(st, 1, 0, 0u, &gate_t0);
        if (drc != Z52_PCNNP_ERR_OK) {
            ipu->rollback_pending = 1u;
            return drc;
        }

        const uint32_t rb_rc = pcnnp_rollback_slot_closed(
            st, s, nc_base, rom_va, hdr_end, payload, rom_crc, gate_t0);
        if (rb_rc != Z52_PCNNP_ERR_OK) {
            return rb_rc;
        }
        z52_pcnnp_clear_slot_meta(ram, s);
    }

    if (ipu->live_mask == 0u) ipu->rollback_pending = 0u;
    return Z52_PCNNP_ERR_OK;
}

uint32_t z52_pcnnp_npu_restore_stock(void) {
    return z52_pcnnp_npu_restore_slots(Z52_PCNNP_ALL_SLOTS_MASK);
}

void z52_pcnnp_load_before(uint64_t *regs) {
    if (!regs) return;
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    z52_pcnnp_init_if_needed(st);
    for (uint32_t i = 0u; i < Z52_PCNNP_CALLS; ++i) {
        uint64_t free_key = 0ULL;
        if (__atomic_compare_exchange_n(&st->load_frame[i], &free_key, (uintptr_t)regs,
                                         0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            st->load_step_before[i] = z52_mmio_rd32((uintptr_t)FW_PCNNP_LOADER_STEP_VA);
            return;
        }
    }
}

void z52_pcnnp_load_after(uint64_t *regs) {
    volatile z52_pcnnp_af_state_t *st = z52_pcnnp_af_state();
    if (st->magic != Z52_PCNNP_MAGIC || st->version != Z52_PCNNP_VERSION) return;
    uint32_t before = FW_PCNNP_LOADER_STEP_DONE;
    for (uint32_t i = 0u; regs && i < Z52_PCNNP_CALLS; ++i) {
        if (__atomic_load_n(&st->load_frame[i], __ATOMIC_ACQUIRE) == (uintptr_t)regs) {
            before = st->load_step_before[i];
            __atomic_store_n(&st->load_frame[i], 0ULL, __ATOMIC_RELEASE);
            break;
        }
    }
    __atomic_add_fetch(&st->pcnnp_load_calls, 1u, __ATOMIC_RELAXED);
    if (before < FW_PCNNP_LOADER_STEP_DONE &&
        z52_mmio_rd32((uintptr_t)FW_PCNNP_LOADER_STEP_VA) == FW_PCNNP_LOADER_STEP_DONE)
        __atomic_add_fetch(&st->pcnnp_load_completed, 1u, __ATOMIC_RELAXED);
    else
        __atomic_add_fetch(&st->load_step_skips, 1u, __ATOMIC_RELAXED);
}
