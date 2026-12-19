/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * In QEMU, dcbz drops a reservation in the block that it clears, and no
 * other.  The reserved memory is zero before, so that the store conditional
 * cannot notice the dcbz by the value.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>

static uint8_t buf[4096] __attribute__((aligned(4096)));
static int failures;

/* MID is between dcbz and the store: nothing, or the end of the block. */
#define TEST(LD, ST, MID, res, zero, want_ok)                           \
    do {                                                                \
        uint64_t *mem = (uint64_t *)(res);                              \
        uint32_t cr;                                                    \
                                                                        \
        memset(buf, 0, sizeof(buf));                                    \
        asm volatile(LD " 14, 0, %1\n dcbz 0, %2\n" MID "\n"            \
                     ST " %3, 0, %1\n mfcr %0\n"                        \
                     : "=&r"(cr) : "b"(mem), "b"(zero), "r"(-1ul)       \
                     : "r14", "cr0", "memory");                         \
        if (((cr >> 29) & 1) != (want_ok) || (*mem != 0) != (want_ok)) {\
            printf("line %d: cr0 %x, memory %lx\n", __LINE__,           \
                   cr >> 28, (long)*mem);                               \
            failures++;                                                 \
        }                                                               \
    } while (0)

#define TEST_ALL(res, zero, want_ok)                                    \
    do {                                                                \
        TEST("lwarx", "stwcx.", "", res, zero, want_ok);                \
        TEST("ldarx", "stdcx.", "", res, zero, want_ok);                \
        TEST("lwarx", "stwcx.", "b 1f\n 1:", res, zero, want_ok);       \
        TEST("ldarx", "stdcx.", "b 1f\n 1:", res, zero, want_ok);       \
    } while (0)

int main(void)
{
    unsigned long size = getauxval(AT_DCACHEBSIZE);
    uint8_t *p = buf + 1024;

    if (size < 16 || size > 1024) {
        printf("unexpected block size %lu\n", size);
        return EXIT_FAILURE;
    }

    TEST_ALL(p, p, 0);
    TEST_ALL(p + size - 8, p, 0);
    TEST_ALL(p, p + size - 1, 0);

    TEST_ALL(p, p + size, 1);
    TEST_ALL(p, p - 1, 1);

    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
