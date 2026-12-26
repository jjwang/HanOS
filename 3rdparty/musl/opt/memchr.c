#include <string.h>
#include "hanos_simd.h"

void *memchr(const void *src, int c, size_t n)
{
    const unsigned char *s = src;
    v16u v = hanos_splat8((unsigned char) c);

    while (n >= 16) {
        unsigned m = hanos_mask8(hanos_eq16(hanos_load16(s), v));

        if (m)
            return (void *) (s + __builtin_ctz(m));
        s += 16;
        n -= 16;
    }
    while (n--) {
        if (*s == (unsigned char) c)
            return (void *) s;
        s++;
    }
    return NULL;
}
