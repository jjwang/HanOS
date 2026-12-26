#include <string.h>
#include "hanos_simd.h"

void *memmove(void *dest, const void *src, size_t n)
{
    unsigned char *d = dest;
    const unsigned char *s = src;

    if (d == s || n == 0)
        return dest;
    if (d < s || d >= s + n) {
        if (n >= 16) {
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

    size_t i = n;

    while (i >= 16) {
        i -= 16;
        hanos_store16(d + i, hanos_load16(s + i));
    }
    while (i > 0) {
        i--;
        d[i] = s[i];
    }
    return dest;
}
