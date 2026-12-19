/*
 * lxvd2x and lxvw4x: the value loaded, read back both as a whole vector and
 * as doublewords, for every target register bank, alignment and RA form.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef union {
    uint8_t b[16];
    uint64_t d[2];
} __attribute__((aligned(16))) V;

static uint8_t buf[64] __attribute__((aligned(16)));

/*
 * Load into VSR N, then store it whole (after a vector op, which reads the
 * register as one unit) and by doublewords.
 */
#define TEST(INSN, N, RA)                                               \
static void INSN##_##N##_##RA(const uint8_t *p)                         \
{                                                                       \
    V whole;                                                            \
    uint64_t hi, lo;                                                    \
    uintptr_t base = RA ? 16 : 0, idx = (uintptr_t)p - base;            \
    asm volatile("mr 9, %[base]\n\t"                                    \
                 #INSN " " #N ", " #RA ", %[idx]\n\t"                   \
                 "xxlxor 40, 40, 40\n\t"                                \
                 "xxlor 41, " #N ", 40\n\t"                             \
                 "stxvd2x 41, 0, %[w]\n\t"                              \
                 "mfvsrd %[hi], " #N "\n\t"                             \
                 "xxswapd 41, " #N "\n\t"                               \
                 "mfvsrd %[lo], 41\n\t"                                 \
                 : [hi] "=&r"(hi), [lo] "=&r"(lo)                       \
                 : [base] "r"(base), [idx] "b"(idx), [w] "b"(&whole)    \
                 : "r9", "memory", "vs" #N, "vs40", "vs41");            \
    printf(#INSN " vs" #N " ra" #RA " +%d %016" PRIx64 " %016" PRIx64   \
           " %016" PRIx64 " %016" PRIx64 "\n", (int)(p - buf), hi, lo,  \
           whole.d[0], whole.d[1]);                                     \
}

#define TESTS(T)                                                        \
    T(lxvd2x, 0, 0) T(lxvd2x, 13, 9) T(lxvd2x, 34, 0) T(lxvd2x, 63, 9)  \
    T(lxvw4x, 0, 0) T(lxvw4x, 13, 9) T(lxvw4x, 34, 0) T(lxvw4x, 63, 9)

TESTS(TEST)

int main(void)
{
    uint32_t x = 0x12345678;

    for (int round = 0; round < 4; round++) {
        for (int i = 0; i < sizeof(buf); i++) {
            x = x * 1664525 + 1013904223;
            buf[i] = round == 0 ? i : round == 1 ? 0xff : x >> 24;
        }
        for (int off = 0; off <= 17; off++) {
#define CALL(INSN, N, RA) INSN##_##N##_##RA(buf + off);
            TESTS(CALL)
        }
    }
    return 0;
}
