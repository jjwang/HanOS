#include <string.h>
#include "hanos_simd.h"

size_t strlen(const char *s)
{
    const char *a = s;

    while ((uintptr_t) s & 15) {
        if (!*s)
            return (size_t) (s - a);
        s++;
    }

    v16u z = hanos_zero16();

    for (;;) {
        unsigned m = hanos_mask8(hanos_eq16(hanos_load16(s), z));

        if (m)
            return (size_t) (s - a) + (size_t) __builtin_ctz(m);
        s += 16;
    }
}
