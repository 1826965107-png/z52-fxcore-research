#ifndef Z52_W5_DEC_CB_H
#define Z52_W5_DEC_CB_H

#include <stdint.h>

/*
 * Layer 2 (runtime/drivers/): Pure-RO Wave5 MoviePlay decoder callback
 * arbitrator for FW_W5_DEC_CB_SLOT_VA (0 new Loader slots).
 *
 * Multiple features (e.g. h265_opengate 3840x2560 MoviePlay crop/height
 * alignment and live_photo 1280x852 MoviePlay geometry alignment) need to run
 * pre-open adjustments before stock FW_W5_DEC_CB_ORIG_VA executes on
 * (flags & 1u). Rather than racing over the single raw RAM function pointer,
 * each feature registers/clears its own independent owner slot here; the
 * dispatcher runs all registered owners and then invokes stock orig(flags)
 * exactly once, restoring FW_W5_DEC_CB_ORIG_VA automatically when all owners
 * clear.
 *
 * Zero writable .data/.bss, zero libc, zero runtime/ui dependency.
 */

typedef void (*z52_w5_dec_cb_fn_t)(uint32_t flags);

enum {
    Z52_W5_DEC_CB_OWNER_H265_OG    = 0u,
    Z52_W5_DEC_CB_OWNER_LIVE_PHOTO = 1u,
    Z52_W5_DEC_CB_OWNER_MAX        = 2u,
};

/* Register an owner pre-open callback and install the shared dispatcher into
 * FW_W5_DEC_CB_SLOT_VA. Returns 1 on success, 0 on invalid owner/fn or if
 * FW_W5_DEC_CB_SLOT_VA holds an unexpected foreign pointer. */
int z52_w5_dec_cb_set(uint32_t owner, z52_w5_dec_cb_fn_t fn);

/* Clear an owner callback; restores FW_W5_DEC_CB_ORIG_VA once all owners are
 * cleared. Safe to call from inside a registered owner callback. */
void z52_w5_dec_cb_clear(uint32_t owner);

/* Return bitmask of currently registered owners (diagnostics / tests). */
uint32_t z52_w5_dec_cb_active_mask(void);

#endif /* Z52_W5_DEC_CB_H */
