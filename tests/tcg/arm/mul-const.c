/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Long multiplications and additions by constants with bit 31 set.  TEQ with
 * a rotated immediate clears the carry flag, so that the move always happens,
 * but the translation only finds out after it has split the block.
 */
#include <stdint.h>
#include <stdio.h>

static int errors;

static void check(const char *name, uint64_t got, uint64_t want)
{
    if (got != want) {
        printf("%s: %016llx, not %016llx\n", name,
               (unsigned long long)got, (unsigned long long)want);
        errors++;
    }
}

#define CONST(R, C)  "teq %2, #1020\n ldrcc " R ", =" #C "\n"

#define TEST(C)                                                         \
static void test_##C(uint32_t a, uint32_t b)                            \
{                                                                       \
    uint32_t lo, hi;                                                    \
                                                                        \
    asm("mov r4, #0\n" CONST("r4", C) "umull %0, %1, %2, r4\n"          \
        : "=&r"(lo), "=&r"(hi) : "r"(a) : "r4", "cc");                  \
    check("umull " #C, (uint64_t)hi << 32 | lo, (uint64_t)a * C##u);       \
    asm("mov r4, #0\n" CONST("r4", C) "umull %0, %1, r4, %2\n"          \
        : "=&r"(lo), "=&r"(hi) : "r"(a) : "r4", "cc");                  \
    check("umull2 " #C, (uint64_t)hi << 32 | lo, (uint64_t)a * C##u);      \
    lo = hi = 0;                                                        \
    asm(CONST("%0", C) "umaal %0, %1, %2, %3\n"                         \
        : "+&r"(lo), "+&r"(hi) : "r"(a), "r"(b) : "cc");                \
    check("umaal lo " #C, (uint64_t)hi << 32 | lo, (uint64_t)a * b + C##u); \
    lo = hi = 0;                                                        \
    asm(CONST("%1", C) "umaal %0, %1, %2, %3\n"                         \
        : "+&r"(lo), "+&r"(hi) : "r"(a), "r"(b) : "cc");                \
    check("umaal hi " #C, (uint64_t)hi << 32 | lo, (uint64_t)a * b + C##u); \
}

TEST(0x80000000)
TEST(0xff000000)
TEST(0xfc000000)
TEST(0xff)

int main(void)
{
    static const uint32_t v[] = { 0, 1, 3, 0x7fffffff, 0x80000000, -1u };

    for (int i = 0; i < 6; i++) {
        for (int j = 0; j < 6; j++) {
            test_0x80000000(v[i], v[j]);
            test_0xff000000(v[i], v[j]);
            test_0xfc000000(v[i], v[j]);
            test_0xff(v[i], v[j]);
        }
    }
    return errors != 0;
}
