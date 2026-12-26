#include <string.h>
#include "hanos_simd.h"

void *memset(void *dest, int c, size_t n)
{
    unsigned char *d = dest;

    if (n >= 16) {
        v16u v = hanos_splat8((unsigned char) c);

        while (n >= 64) {
            hanos_store16(d, v);
            hanos_store16(d + 16, v);
            hanos_store16(d + 32, v);
            hanos_store16(d + 48, v);
            d += 64;
            n -= 64;
        }
        while (n >= 16) {
            hanos_store16(d, v);
            d += 16;
            n -= 16;
        }
        if (n)
            hanos_store16(d + n - 16, v);
    } else {
        while (n--)
            *d++ = (unsigned char) c;
    }
    return dest;
}
