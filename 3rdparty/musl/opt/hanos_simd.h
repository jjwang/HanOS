#pragma once

#include <stdint.h>
#include <stddef.h>

typedef unsigned char v16u __attribute__((vector_size(16)));

static inline __attribute__((always_inline)) v16u hanos_load16(const void *p)
{
    v16u v;
    __asm__ volatile ("movdqu (%1), %0" : "=x"(v) : "r"(p));
    return v;
}

static inline __attribute__((always_inline)) void hanos_store16(void *p, v16u v)
{
    __asm__ volatile ("movdqu %0, (%1)" : : "x"(v), "r"(p) : "memory");
}

static inline __attribute__((always_inline)) unsigned hanos_mask8(v16u v)
{
    unsigned m;
    __asm__ volatile ("pmovmskb %1, %0" : "=r"(m) : "x"(v));
    return m;
}

static inline __attribute__((always_inline)) v16u hanos_zero16(void)
{
    v16u z = { 0 };
    return z;
}

static inline __attribute__((always_inline)) v16u hanos_splat8(unsigned char c)
{
    v16u v = { c, c, c, c, c, c, c, c, c, c, c, c, c, c, c, c };
    return v;
}

static inline __attribute__((always_inline)) v16u hanos_eq16(v16u a, v16u b)
{
    return a == b;
}
