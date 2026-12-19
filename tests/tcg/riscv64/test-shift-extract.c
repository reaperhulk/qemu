/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A left shift followed by a right shift extracts bits, and TCG may take
 * them from the value before the first shift.  Check every pair of shift
 * counts that matters, with the registers overlapping in each way.
 */
#include <stdint.h>
#include <stdio.h>

static int failures;

static void check(const char *what, int b, int c, uint64_t x,
                  uint64_t got, uint64_t want)
{
    if (got != want) {
        printf("FAIL %s b=%d c=%d x=%016llx got %016llx want %016llx\n",
               what, b, c, (unsigned long long)x,
               (unsigned long long)got, (unsigned long long)want);
        failures++;
    }
}

#define PAIR(B, C) do {                                                     \
    uint64_t t = x << (B), want = t >> (C), r, d, s;                        \
    r = x;                                                                  \
    asm("slli %0, %0, " #B "; srli %0, %0, " #C : "+r"(r));                 \
    check("one register", B, C, x, r, want);                                \
    s = x;                                                                  \
    asm("slli %1, %1, " #B "; srli %0, %1, " #C "; or %1, %0, %1"           \
        : "=&r"(d), "+r"(s));                                               \
    check("shift in place", B, C, x, d, want);                              \
    check("shifted value", B, C, x, s, want | t);                           \
    s = x;                                                                  \
    asm("slli %0, %1, " #B "; addi %1, %1, 1; srli %0, %0, " #C             \
        : "=&r"(d), "+r"(s));                                               \
    check("source changes", B, C, x, d, want);                              \
    check("source", B, C, x, s, x + 1);                                     \
    s = x;                                                                  \
    asm("slli %0, %1, " #B "; addi %0, %0, 1; srli %0, %0, " #C             \
        : "=&r"(d), "+r"(s));                                               \
    check("shifted value changes", B, C, x, d, (t + 1) >> (C));             \
} while (0)

#define PAIRS(C) do {                                                       \
    PAIR(1, C); PAIR(8, C); PAIR(16, C); PAIR(24, C); PAIR(32, C);          \
    PAIR(40, C); PAIR(48, C); PAIR(56, C); PAIR(63, C);                     \
} while (0)

int main(void)
{
    static const uint64_t v[] = {
        0, 1, 0x80, 0xff, 0x8000, 0xffff, 0x7fffffff, 0x80000000, 0xffffffff,
        0x100000000, 0x7fffffffffffffff, 0x8000000000000000,
        0xffffffffffffffff, 0x0123456789abcdef, 0xfedcba9876543210,
    };

    for (int i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        uint64_t x = v[i];

        PAIRS(1); PAIRS(8); PAIRS(16); PAIRS(24); PAIRS(31); PAIRS(32);
        PAIRS(33); PAIRS(40); PAIRS(48); PAIRS(56); PAIRS(59); PAIRS(63);
    }
    return failures != 0;
}
