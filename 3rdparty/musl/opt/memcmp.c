#include <string.h>
#include "hanos_simd.h"

int memcmp(const void *vl, const void *vr, size_t n)
{
    const unsigned char *l = vl;
    const unsigned char *r = vr;

    while (n >= 16) {
        unsigned diff = (~hanos_mask8(hanos_eq16(hanos_load16(l),
                                                 hanos_load16(r)))) & 0xffff;

        if (diff) {
            int i = __builtin_ctz(diff);

            return (int) l[i] - (int) r[i];
        }
        l += 16;
        r += 16;
        n -= 16;
    }
    while (n && *l == *r) {
        l++;
        r++;
        n--;
    }
    return n ? (int) *l - (int) *r : 0;
}
