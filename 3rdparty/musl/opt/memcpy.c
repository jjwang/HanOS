#include <string.h>
#include "hanos_simd.h"

void *memcpy(void *restrict dest, const void *restrict src, size_t n)
{
    unsigned char *d = dest;
    const unsigned char *s = src;

    if (n >= 16) {
        while (n >= 64) {
            v16u a = hanos_load16(s);
            v16u b = hanos_load16(s + 16);
            v16u c = hanos_load16(s + 32);
            v16u e = hanos_load16(s + 48);

            hanos_store16(d, a);
            hanos_store16(d + 16, b);
            hanos_store16(d + 32, c);
            hanos_store16(d + 48, e);
            d += 64;
            s += 64;
            n -= 64;
        }
        while (n >= 16) {
            hanos_store16(d, hanos_load16(s));
            d += 16;
            s += 16;
            n -= 16;
        }
        if (n)
            hanos_store16(d + n - 16, hanos_load16(s + n - 16));
    } else {
        while (n--)
            *d++ = *s++;
    }
    return dest;
}
