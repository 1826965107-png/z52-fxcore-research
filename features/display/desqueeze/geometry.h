#ifndef Z52_DSQ_GEOMETRY_H
#define Z52_DSQ_GEOMETRY_H
#include "z52_dsq_window.h"

#define DSQ_COUNT 8u

/* Fit the whole image at native width. Round height to the nearest even
 * number of rows, then keep the first line even (centre error <= 1 row). */
static inline int dsq_fit(uint32_t dev, uint32_t aspect, uint32_t idx, uint16_t r[4]) {
    static const uint16_t factor[DSQ_COUNT] = {100,125,130,133,150,160,180,200};
    if (!idx || idx >= DSQ_COUNT || !fw_dsq_known(dev, aspect, r)) return 0;
    const uint32_t h = r[3] - r[1];
    const uint32_t out = 2u * ((h * 50u + factor[idx] / 2u) / factor[idx]);
    r[1] += ((h - out) / 2u) & ~1u;
    r[3] = r[1] + out;
    return 1;
}
#endif
