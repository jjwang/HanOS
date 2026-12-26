#include <string.h>
#include "hanos_simd.h"

size_t strnlen(const char *s, size_t n)
{
    const char *a = s;

    while (n && ((uintptr_t) s & 15)) {
        if (!*s)
            return (size_t) (s - a);
        s++;
        n--;
    }

    v16u z = hanos_zero16();

    while (n >= 16) {
        unsigned m = hanos_mask8(hanos_eq16(hanos_load16(s), z));

        if (m)
            return (size_t) (s - a) + (size_t) __builtin_ctz(m);
        s += 16;
        n -= 16;
    }
    while (n--) {
        if (!*s)
            return (size_t) (s - a);
        s++;
    }
    return (size_t) (s - a);
}
