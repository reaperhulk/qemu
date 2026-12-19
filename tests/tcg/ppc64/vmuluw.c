/*
 * Check vmuleuw and vmulouw against a C model, over edge and pseudo-random
 * inputs, with and without the destination register aliasing a source.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef __attribute__((vector_size(16))) unsigned int vec;

static int failures;

/* The words of a doubleword in memory order, as the ISA numbers them. */
static vec model(vec a, vec b, int odd)
{
    uint64_t da[2], db[2], dr[2];
    int shift = odd ? 0 : 32;
    vec r;

    memcpy(da, &a, 16);
    memcpy(db, &b, 16);
    for (int i = 0; i < 2; i++) {
        dr[i] = (uint64_t)(uint32_t)(da[i] >> shift) *
                (uint32_t)(db[i] >> shift);
    }
    memcpy(&r, dr, 16);
    return r;
}

static void check(const char *what, vec a, vec b, vec got, vec want)
{
    if (memcmp(&got, &want, 16)) {
        printf("FAIL %s a=%08x%08x%08x%08x b=%08x%08x%08x%08x "
               "got=%08x%08x%08x%08x want=%08x%08x%08x%08x\n", what,
               a[3], a[2], a[1], a[0], b[3], b[2], b[1], b[0],
               got[3], got[2], got[1], got[0],
               want[3], want[2], want[1], want[0]);
        failures++;
    }
}

#define TEST(insn, odd, a, b) do {                                      \
        vec r_, want_ = model(a, b, odd);                               \
        asm(insn " %0,%1,%2" : "=&v"(r_) : "v"(a), "v"(b));             \
        check(insn, a, b, r_, want_);                                   \
        r_ = a;                                                         \
        asm(insn " %0,%0,%1" : "+&v"(r_) : "v"(b));                     \
        check(insn " vrt=vra", a, b, r_, want_);                        \
        r_ = b;                                                         \
        asm(insn " %0,%1,%0" : "+&v"(r_) : "v"(a));                     \
        check(insn " vrt=vrb", a, b, r_, want_);                        \
        r_ = a;                                                         \
        asm(insn " %0,%0,%0" : "+v"(r_));                               \
        check(insn " all same", a, a, r_, model(a, a, odd));            \
    } while (0)

static uint32_t next(void)
{
    static const uint32_t edge[] = {
        0, 1, 2, 0x7fffffff, 0x80000000, 0x80000001, 0xfffffffe, 0xffffffff,
    };
    static uint64_t x = 0x123456789abcdefull;

    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return (x >> 60) < 8 ? edge[(x >> 40) & 7] : x >> 16;
}

int main(void)
{
    for (int i = 0; i < 20000; i++) {
        vec a = { next(), next(), next(), next() };
        vec b = { next(), next(), next(), next() };

        TEST("vmuleuw", 0, a, b);
        TEST("vmulouw", 1, a, b);
    }
    puts(failures ? "FAILED" : "PASS");
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
