/*
 * Check vsldoi, vshasigmaw and vshasigmad against a C model, for every
 * immediate, over edge and pseudo-random inputs, with and without the
 * destination register aliasing a source.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef __attribute__((vector_size(16))) unsigned long long vec;

/* A vector register as its two doublewords, in the ISA's (BE) order. */
typedef struct {
    uint64_t hi, lo;
} pair;

static vec mk(pair p)
{
    vec r, t;
    asm("mtvsrd %x0, %2\n\t"
        "mtvsrd %x1, %3\n\t"
        "xxpermdi %x0, %x0, %x1, 0"
        : "=&v"(r), "=&v"(t) : "r"(p.hi), "r"(p.lo));
    return r;
}

static pair get(vec v)
{
    pair p;
    vec t;
    asm("mfvsrd %0, %x2\n\t"
        "xxpermdi %x1, %x2, %x2, 2\n\t"
        : "=&r"(p.hi), "=&v"(t) : "v"(v));
    asm("mfvsrd %0, %x1" : "=r"(p.lo) : "v"(t));
    return p;
}

static int failures;

static void check(const char *what, int imm, pair a, pair b, pair got,
                  pair want)
{
    if (got.hi != want.hi || got.lo != want.lo) {
        printf("FAIL %s imm=%d a=%016llx%016llx b=%016llx%016llx "
               "got=%016llx%016llx want=%016llx%016llx\n", what, imm,
               (unsigned long long)a.hi, (unsigned long long)a.lo,
               (unsigned long long)b.hi, (unsigned long long)b.lo,
               (unsigned long long)got.hi, (unsigned long long)got.lo,
               (unsigned long long)want.hi, (unsigned long long)want.lo);
        failures++;
    }
}

static uint8_t byte_of(pair p, int i)
{
    return (i < 8 ? p.hi : p.lo) >> (56 - 8 * (i & 7));
}

static pair model_vsldoi(pair a, pair b, int sh)
{
    pair r = { 0, 0 };
    for (int i = 0; i < 16; i++) {
        int j = i + sh;
        uint64_t v = j < 16 ? byte_of(a, j) : byte_of(b, j - 16);
        if (i < 8) {
            r.hi |= v << (56 - 8 * i);
        } else {
            r.lo |= v << (56 - 8 * (i - 8));
        }
    }
    return r;
}

static uint32_t ror32(uint32_t x, int n)
{
    return (x >> n) | (x << (32 - n));
}

static uint64_t ror64(uint64_t x, int n)
{
    return (x >> n) | (x << (64 - n));
}

static uint32_t sigw(uint32_t x, int st, int bit)
{
    if (!st) {
        return bit ? ror32(x, 17) ^ ror32(x, 19) ^ (x >> 10)
                   : ror32(x, 7) ^ ror32(x, 18) ^ (x >> 3);
    }
    return bit ? ror32(x, 6) ^ ror32(x, 11) ^ ror32(x, 25)
               : ror32(x, 2) ^ ror32(x, 13) ^ ror32(x, 22);
}

static uint64_t sigd(uint64_t x, int st, int bit)
{
    if (!st) {
        return bit ? ror64(x, 19) ^ ror64(x, 61) ^ (x >> 6)
                   : ror64(x, 1) ^ ror64(x, 8) ^ (x >> 7);
    }
    return bit ? ror64(x, 14) ^ ror64(x, 18) ^ ror64(x, 41)
               : ror64(x, 28) ^ ror64(x, 34) ^ ror64(x, 39);
}

static pair model_vshasigmaw(pair a, int st, int six)
{
    uint32_t w[4] = { a.hi >> 32, a.hi, a.lo >> 32, a.lo };
    for (int i = 0; i < 4; i++) {
        w[i] = sigw(w[i], st, (six >> (3 - i)) & 1);
    }
    return (pair){ (uint64_t)w[0] << 32 | w[1], (uint64_t)w[2] << 32 | w[3] };
}

static pair model_vshasigmad(pair a, int st, int six)
{
    return (pair){ sigd(a.hi, st, (six >> 3) & 1),
                   sigd(a.lo, st, (six >> 1) & 1) };
}

static void test_vsldoi(pair a, pair b)
{
    vec va = mk(a), vb = mk(b), vd;

#define SLD(N)                                                           \
    do {                                                                 \
        pair want = model_vsldoi(a, b, N);                               \
        asm("vsldoi %0, %1, %2, " #N : "=v"(vd) : "v"(va), "v"(vb));     \
        check("vsldoi", N, a, b, get(vd), want);                         \
        vd = va;                                                         \
        asm("vsldoi %0, %0, %1, " #N : "+v"(vd) : "v"(vb));              \
        check("vsldoi vD=vA", N, a, b, get(vd), want);                   \
        vd = vb;                                                         \
        asm("vsldoi %0, %1, %0, " #N : "+v"(vd) : "v"(va));              \
        check("vsldoi vD=vB", N, a, b, get(vd), want);                   \
        want = model_vsldoi(a, a, N);                                    \
        vd = va;                                                         \
        asm("vsldoi %0, %0, %0, " #N : "+v"(vd));                        \
        check("vsldoi vD=vA=vB", N, a, a, get(vd), want);                \
    } while (0)

    SLD(0); SLD(1); SLD(2); SLD(3); SLD(4); SLD(5); SLD(6); SLD(7);
    SLD(8); SLD(9); SLD(10); SLD(11); SLD(12); SLD(13); SLD(14); SLD(15);
}

static void test_vshasigma(pair a)
{
    vec va = mk(a), vd;

#define SIG(OP, ST, SIX)                                                 \
    do {                                                                 \
        pair want = model_##OP(a, ST, SIX);                              \
        asm(#OP " %0, %1, " #ST ", " #SIX : "=v"(vd) : "v"(va));         \
        check(#OP, ST * 16 + SIX, a, a, get(vd), want);                  \
        vd = va;                                                         \
        asm(#OP " %0, %0, " #ST ", " #SIX : "+v"(vd));                   \
        check(#OP " vD=vA", ST * 16 + SIX, a, a, get(vd), want);         \
    } while (0)
#define SIG16(OP, ST)                                                    \
    SIG(OP, ST, 0); SIG(OP, ST, 1); SIG(OP, ST, 2); SIG(OP, ST, 3);      \
    SIG(OP, ST, 4); SIG(OP, ST, 5); SIG(OP, ST, 6); SIG(OP, ST, 7);      \
    SIG(OP, ST, 8); SIG(OP, ST, 9); SIG(OP, ST, 10); SIG(OP, ST, 11);    \
    SIG(OP, ST, 12); SIG(OP, ST, 13); SIG(OP, ST, 14); SIG(OP, ST, 15)

    SIG16(vshasigmaw, 0);
    SIG16(vshasigmaw, 1);
    SIG16(vshasigmad, 0);
    SIG16(vshasigmad, 1);
}

static uint64_t rng = 0x123456789abcdef1ull;

static uint64_t next(void)
{
    /* xorshift64 */
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

int main(void)
{
    static const uint64_t edge[] = {
        0, ~0ull, 1, 0x8000000000000000ull, 0x0102030405060708ull,
        0x8000000080000000ull, 0x7fffffff7fffffffull, 0x00000000ffffffffull,
    };
    int n = sizeof(edge) / sizeof(edge[0]);

    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            pair a = { edge[i], edge[j] };
            pair b = { edge[j], ~edge[i] };
            test_vsldoi(a, b);
            test_vshasigma(a);
        }
    }
    for (int i = 0; i < 1000; i++) {
        pair a = { next(), next() };
        pair b = { next(), next() };
        test_vsldoi(a, b);
        test_vshasigma(a);
    }
    printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
