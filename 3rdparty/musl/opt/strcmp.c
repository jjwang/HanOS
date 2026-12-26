#include <string.h>
#include "hanos_simd.h"

int strcmp(const char *l, const char *r)
{
    v16u z = hanos_zero16();

    for (;;) {
        uintptr_t ol = (uintptr_t) l & 4095;
        uintptr_t orr = (uintptr_t) r & 4095;

        if (ol <= 4080 && orr <= 4080) {
            v16u a = hanos_load16(l);
            v16u b = hanos_load16(r);
            unsigned dm = (~hanos_mask8(hanos_eq16(a, b))) & 0xffff;
            unsigned zm = hanos_mask8(hanos_eq16(a, z));
            unsigned stop = dm | zm;

            if (stop) {
                int i = __builtin_ctz(stop);

                if (!(dm & (1u << i)))
                    return 0;
                return (int) (unsigned char) l[i]
                    - (int) (unsigned char) r[i];
            }
            l += 16;
            r += 16;
        } else {
            for (int i = 0; i < 16; i++) {
                unsigned char a = (unsigned char) l[i];
                unsigned char b = (unsigned char) r[i];

                if (a != b)
                    return (int) a - (int) b;
                if (!a)
                    return 0;
            }
            l += 16;
            r += 16;
        }
    }
}
