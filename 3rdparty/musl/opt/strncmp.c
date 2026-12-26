#include <string.h>
#include "hanos_simd.h"

int strncmp(const char *l, const char *r, size_t n)
{
    v16u z = hanos_zero16();

    while (n >= 16) {
        v16u a = hanos_load16(l);
        v16u b = hanos_load16(r);
        unsigned dm = (~hanos_mask8(hanos_eq16(a, b))) & 0xffff;
        unsigned zm = hanos_mask8(hanos_eq16(a, z));
        unsigned stop = dm | zm;

        if (stop) {
            int i = __builtin_ctz(stop);

            if (!(dm & (1u << i)))
                return 0;
            return (int) (unsigned char) l[i] - (int) (unsigned char) r[i];
        }
        l += 16;
        r += 16;
        n -= 16;
    }
    while (n && *l == *r) {
        if (!*l)
            return 0;
        l++;
        r++;
        n--;
    }
    return n ? (int) (unsigned char) *l - (int) (unsigned char) *r : 0;
}
