#ifndef Z52_DSQ_WINDOW_H
#define Z52_DSQ_WINDOW_H
#include <stdint.h>

/* The first two entries for each internal output agree in both C1.20 tables.
 * Output 9 duplicates the LCD geometry, so checking dimensions alone is unsafe. */
static inline int fw_dsq_known(uint32_t dev, uint32_t aspect, const uint16_t r[4]) {
    static const uint16_t rects[3][2][4] = {
        {{0,0,1024,682}, {0,54,1024,630}},
        {{0,54,1280,906}, {0,120,1280,840}},
        {{128,138,1152,820}, {128,192,1152,768}},
    };
    if (dev > 2 || aspect > 1) return 0;
    for (unsigned i = 0; i < 4; ++i)
        if (rects[dev][aspect][i] != r[i]) return 0;
    return 1;
}

#define FW_DSQ_REFRESH_BIT 8u
#endif
