/*
 * vperm: every control byte in every position, random controls, and the
 * target aliasing each source.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Bytes in register order: b[0] is the most significant. */
typedef union {
    uint8_t b[16];
    uint64_t d[2];
} __attribute__((aligned(16))) V;

static V swap(const V *x)
{
    V r;

    for (int i = 0; i < 16; i++) {
        r.b[i] = x->b[__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ ? 15 - i : i];
    }
    return r;
}

#define DEF(T)                                                          \
static V vperm_##T(const V *a, const V *b, const V *c)                  \
{                                                                       \
    V ma = swap(a), mb = swap(b), mc = swap(c), mt;                     \
    asm volatile("lvx 1, 0, %1\n\tlvx 2, 0, %2\n\tlvx 3, 0, %3\n\t"     \
                 "vperm " #T ", 1, 2, 3\n\t"                            \
                 "stvx " #T ", 0, %0\n\t"                               \
                 : : "b"(&mt), "b"(&ma), "b"(&mb), "b"(&mc)             \
                 : "memory", "v0", "v1", "v2", "v3");                   \
    return swap(&mt);                                                   \
}
DEF(0) DEF(1) DEF(2) DEF(3)

static uint32_t seed = 1;

static uint8_t rnd(void)
{
    seed = seed * 1664525 + 1013904223;
    return seed >> 24;
}

static int check(const V *a, const V *b, const V *c)
{
    static V (*const fn[])(const V *, const V *, const V *) = {
        vperm_0, vperm_1, vperm_2, vperm_3
    };
    V e;

    for (int i = 0; i < 16; i++) {
        int s = c->b[i] & 0x1f;
        e.b[i] = s < 16 ? a->b[s] : b->b[s - 16];
    }
    for (int i = 0; i < 4; i++) {
        V t = fn[i](a, b, c);
        if (memcmp(&t, &e, sizeof(t))) {
            printf("FAIL: vperm %d\n", i);
            return 1;
        }
    }
    return 0;
}

int main(void)
{
    V a, b, c;

    for (int n = 0; n < 4096 + 4096; n++) {
        for (int i = 0; i < 16; i++) {
            a.b[i] = rnd();
            b.b[i] = rnd();
            c.b[i] = rnd();
        }
        if (n < 4096) {
            c.b[n & 15] = n >> 4;
        }
        if (check(&a, &b, &c)) {
            return 1;
        }
    }
    return 0;
}
