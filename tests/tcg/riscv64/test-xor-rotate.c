/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The halves of a 32-bit rotate, xored to a value one after the other, may
 * become a rotate in TCG.  Check the shift counts, the order of the insns,
 * and the cases that look alike but are not a rotate.
 */
#include <stdint.h>
#include <stdio.h>

static int failures;

static void check(const char *what, int k, uint64_t x, uint64_t got,
                  uint64_t want)
{
    if (got != want) {
        printf("FAIL %s k=%d x=%016llx got %016llx want %016llx\n",
               what, k, (unsigned long long)x,
               (unsigned long long)got, (unsigned long long)want);
        failures++;
    }
}

static uint64_t sllw(uint64_t x, int k)
{
    return (int32_t)((uint32_t)x << k);
}

static uint64_t srlw(uint64_t x, int k)
{
    return (int32_t)((uint32_t)x >> k);
}

/* %0 = d, %1 = l, %2 = h, %3 = x, %4 = a, %5 = y */
#define RUN(WHAT, K, WANT, WANT_L, WANT_H, INSNS) do {                      \
    uint64_t d, l, h, s = x;                                                \
    asm(INSNS                                                               \
        : "=&r"(d), "=&r"(l), "=&r"(h), "+r"(s) : "r"(a), "r"(y));          \
    check(WHAT, K, x, d, WANT);                                             \
    check(WHAT " (left half)", K, x, l, WANT_L);                            \
    check(WHAT " (right half)", K, x, h, WANT_H);                           \
} while (0)

#define ROT(K, R, R1) do {                                                  \
    uint64_t lo = sllw(x, K), hi = srlw(x, R);                              \
    RUN("left first", K, a ^ lo ^ hi, lo, hi,                               \
        "slliw %1, %3, " #K "; srliw %2, %3, " #R ";"                       \
        "xor %0, %4, %1; xor %0, %0, %2");                                  \
    RUN("right shift first", K, a ^ lo ^ hi, lo, hi,                        \
        "srliw %2, %3, " #R "; slliw %1, %3, " #K ";"                       \
        "xor %0, %1, %4; xor %0, %2, %0");                                  \
    RUN("right xor first", K, a ^ lo ^ hi, lo, hi,                          \
        "slliw %1, %3, " #K "; srliw %2, %3, " #R ";"                       \
        "xor %0, %4, %2; xor %0, %0, %1");                                  \
    RUN("in place", K, a ^ lo ^ hi, a ^ lo, hi,                             \
        "slliw %1, %3, " #K "; srliw %2, %3, " #R ";"                       \
        "xor %1, %1, %4; xor %0, %1, %2");                                  \
    RUN("source overwritten", K, a ^ lo ^ hi, lo, hi,                       \
        "slliw %1, %3, " #K "; srliw %3, %3, " #R "; mv %2, %3;"            \
        "xor %0, %4, %1; xor %0, %0, %3");                                  \
    RUN("value xored to itself", K, hi, lo, hi,                             \
        "slliw %1, %3, " #K "; srliw %2, %3, " #R ";"                       \
        "xor %0, %1, %1; xor %0, %0, %2");                                  \
    /* Not rotates. */                                                      \
    RUN("source changes", K, a ^ lo ^ srlw(x + 1, R), lo, srlw(x + 1, R),   \
        "slliw %1, %3, " #K "; addi %3, %3, 1; srliw %2, %3, " #R ";"       \
        "xor %0, %4, %1; xor %0, %0, %2");                                  \
    RUN("two sources", K, a ^ lo ^ srlw(y, R), lo, srlw(y, R),              \
        "slliw %1, %3, " #K "; srliw %2, %5, " #R ";"                       \
        "xor %0, %4, %1; xor %0, %0, %2");                                  \
    RUN("other count", K, a ^ lo ^ srlw(x, R1), lo, srlw(x, R1),            \
        "slliw %1, %3, " #K "; srliw %2, %3, " #R1 ";"                      \
        "xor %0, %4, %1; xor %0, %0, %2");                                  \
    RUN("half changes", K, a ^ (lo + 1) ^ hi, lo + 1, hi,                   \
        "slliw %1, %3, " #K "; srliw %2, %3, " #R "; addi %1, %1, 1;"       \
        "xor %0, %4, %1; xor %0, %0, %2");                                  \
    RUN("sum changes", K, ((a ^ lo) + 1) ^ hi, lo, hi,                      \
        "slliw %1, %3, " #K "; srliw %2, %3, " #R ";"                       \
        "xor %0, %4, %1; addi %0, %0, 1; xor %0, %0, %2");                  \
} while (0)

int main(void)
{
    static const uint64_t v[] = {
        0, 1, 0x80, 0xffff, 0x7fffffff, 0x80000000, 0xffffffff, 0x100000000,
        0x7fffffffffffffff, 0x8000000000000000, 0xffffffffffffffff,
        0x0123456789abcdef, 0xfedcba9876543210,
    };
    enum { N = sizeof(v) / sizeof(v[0]) };

    for (int i = 0; i < N; i++) {
        for (int j = 0; j < N; j++) {
            uint64_t x = v[i], a = v[j], y = v[(i + j + 1) % N];

            ROT(1, 31, 30);
            ROT(7, 25, 24);
            ROT(8, 24, 25);
            ROT(13, 19, 18);
            ROT(16, 16, 15);
            ROT(18, 14, 13);
            ROT(31, 1, 2);
        }
    }
    return failures != 0;
}
