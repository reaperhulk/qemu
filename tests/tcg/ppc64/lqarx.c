/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * lqarx after a narrower load and reserve in the same block: stqcx. must
 * compare with the value that lqarx loaded.
 */
#include <stdint.h>
#include <stdio.h>

static uint64_t mem[4] __attribute__((aligned(16)));

int main(void)
{
    int bad = 0;

    for (int i = 0; i < 3; i++) {
        uint64_t hi = 0x1122334455667788ull * (i + 1), lo = ~hi, cr;

        mem[0] = lo;
        mem[1] = hi;
        mem[2] = 5;
        asm volatile("ldarx 9, 0, %2\n"
                     "stdcx. 9, 0, %2\n"
                     "lqarx 10, 0, %1\n"
                     "addi 10, 10, 1\n"
                     "addi 11, 11, 2\n"
                     "stqcx. 10, 0, %1\n"
                     "mfcr %0\n"
                     : "=r"(cr)
                     : "b"(mem), "b"(mem + 2)
                     : "r9", "r10", "r11", "cr0", "memory");
        if (!(cr >> 29 & 1)
            || mem[0] + mem[1] != lo + hi + 3) {
            printf("%d: cr %lx mem %lx %lx\n", i, (long)cr,
                   (long)mem[0], (long)mem[1]);
            bad = 1;
        }
    }
    return bad;
}
