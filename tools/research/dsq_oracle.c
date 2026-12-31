/* Print the geometry expected by the production header for every ratio. */
#include <stdio.h>
#include "geometry.h"

int main(void) {
    /* aspect 0 = 3:2 full-height window, aspect 1 = 16:9 letterboxed. */
    static const uint16_t stock[3][2][4] = {
        {{0, 0, 1024, 682}, {0, 54, 1024, 630}},
        {{0, 54, 1280, 906}, {0, 120, 1280, 840}},
        {{128, 138, 1152, 820}, {128, 192, 1152, 768}},
    };
    for (unsigned dev = 0; dev < 3; ++dev) {
        for (unsigned aspect = 0; aspect < 2; ++aspect) {
            for (unsigned idx = 1; idx < DSQ_COUNT; ++idx) {
                uint16_t r[4];
                for (unsigned i = 0; i < 4; ++i) r[i] = stock[dev][aspect][i];
                int ok = dsq_fit(dev, aspect, idx, r);
                printf("%u %u %u %d %u %u %u %u\n", dev, aspect, idx, ok,
                       r[0], r[1], r[2], r[3]);
            }
        }
    }
    return 0;
}
