/*
 * Test constants that go through the stack into 64-bit operations.
 *
 * When QEMU forwards the store to the load, it knows the value of the
 * register.  With bit 31 set, that must not be sign-extended.  All registers
 * are in use and a helper is called in between, so that no host register
 * holds the constant.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

/* Load r3 - r12 and lr from r0, with constant C on the stack. */
#define BEFORE(C)                                       \
    "push {r4-r11, lr}\n"                               \
    "sub sp, sp, #12\n"                                 \
    "adds r3, r0, r1\n"                                 \
    "movw r11, #:lower16:" #C "\n"                      \
    "movt r11, #:upper16:" #C "\n"                      \
    "str r11, [sp]\n"                                   \
    "ldr r12, [r0, #36]\n"                              \
    "ldr r9, [r0, #24]\n"                               \
    "ldr r3, [r0]\n"                                    \
    "ldr r5, [r0, #8]\n"                                \
    "ldr r10, [r0, #28]\n"                              \
    "ldr r7, [r0, #16]\n"                               \
    "ldr r11, [r0, #32]\n"                              \
    "ldr r6, [r0, #12]\n"                               \
    "ldr r4, [r0, #4]\n"                                \
    "ldr r8, [r0, #20]\n"                               \
    "ldr lr, [r0, #40]\n"                               \
    "subs r11, r7, lr\n"                                \
    "usad8 r3, r4, r5\n"
#define AFTER                                           \
    "stm r1, {r3-r12, lr}\n"                            \
    "add sp, sp, #12\n"                                 \
    "pop {r4-r11, pc}\n"
#define FUNC(NAME, C, INSNS)                            \
    void NAME(const uint32_t *in, uint32_t *out);       \
    asm(".text\n.arm\n.balign 4\n"                      \
        ".type " #NAME ", %function\n"                  \
        #NAME ":\n" BEFORE(C) INSNS AFTER)
#define FUNCS(N, C)                                                     \
    FUNC(hi_##N, C, "ldr r6, [sp]\numaal r9, r6, r5, r7\n");            \
    FUNC(lo_##N, C, "ldr r9, [sp]\numaal r9, r6, r5, r7\n");            \
    FUNC(rn_##N, C, "ldr r5, [sp]\numaal r9, r6, r5, r7\n");            \
    FUNC(mull_##N, C, "ldr r7, [sp]\numull r9, r6, r5, r7\n")

FUNCS(0, 0xffffffff);
FUNCS(1, 0xffffff77);
FUNCS(2, 0xfffff000);
FUNCS(3, 0xff001000);
FUNCS(4, 0x80000000);
FUNCS(5, 0x7fffffff);
FUNCS(6, 1);
FUNCS(7, 0);

static const uint32_t in[11] = {
    0x9abcdef1, 0xf1234567, 0xfedcba98, 0x89abcdef, 0x80000001, 0xdeadbeef,
    0x7fffffff, 0xfffffff3, 0x13579bdf, 0xc0000003, 0xa5a5a5a5,
};

static int errors;

static void check(const char *what, uint32_t c, const uint32_t *out,
                  uint64_t want)
{
    uint64_t got = out[6] | (uint64_t)out[3] << 32;

    if (got != want) {
        printf("FAIL: %s, %08x: %016" PRIx64 ", not %016" PRIx64 "\n",
               what, c, got, want);
        errors++;
    }
}

#define TEST(N, C) do {                                         \
        uint32_t out[11];                                       \
        uint64_t r5 = in[2], r6 = in[3], r7 = in[4], r9 = in[6], c = C; \
                                                                \
        hi_##N(in, out);                                        \
        check("umaal, RdHi", c, out, r5 * r7 + r9 + c);         \
        lo_##N(in, out);                                        \
        check("umaal, RdLo", c, out, r5 * r7 + r6 + c);         \
        rn_##N(in, out);                                        \
        check("umaal, Rn", c, out, c * r7 + r6 + r9);           \
        mull_##N(in, out);                                      \
        check("umull, Rm", c, out, r5 * c);                     \
    } while (0)

int main(void)
{
    TEST(0, 0xffffffff);
    TEST(1, 0xffffff77);
    TEST(2, 0xfffff000);
    TEST(3, 0xff001000);
    TEST(4, 0x80000000);
    TEST(5, 0x7fffffff);
    TEST(6, 1);
    TEST(7, 0);
    return errors != 0;
}
