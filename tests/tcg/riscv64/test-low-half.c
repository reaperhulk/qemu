/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * 32-bit insns extend their results, and TCG may let another 32-bit insn
 * use the value from before that.  Check chains of them, also where that
 * value is gone or where the high half of the result matters.
 */
#include <stdint.h>
#include <stdio.h>

static int failures;

static void check(const char *what, uint64_t a, uint64_t b,
                  uint64_t got, uint64_t want)
{
    if (got != want) {
        printf("FAIL %s a=%016llx b=%016llx got %016llx want %016llx\n", what,
               (unsigned long long)a, (unsigned long long)b,
               (unsigned long long)got, (unsigned long long)want);
        failures++;
    }
}

static uint64_t sx(uint64_t x)
{
    return (x & 0xffffffff) - ((x & 0x80000000) << 1);
}

#define RUN(CODE, WANT_D, WANT_E) do {                                      \
    uint64_t a = a0, b = b0, d = 5, e = 6;                                  \
    asm volatile(CODE : [a] "+r"(a), [b] "+r"(b),                           \
                        [d] "+r"(d), [e] "+r"(e)                            \
                      : [m] "r"(&mem) : "memory");                          \
    check(CODE " -> d", a0, b0, d, WANT_D);                                 \
    check(CODE " -> e", a0, b0, e, WANT_E);                                 \
} while (0)

static void test(uint64_t a0, uint64_t b0)
{
    uint64_t mem = 0, s = sx(a0 + b0);

    /* Uses of the low half only. */
    RUN("addw %[d],%[a],%[b]; addw %[e],%[d],%[a]", s, sx(s + a0));
    RUN("addw %[d],%[a],%[b]; subw %[e],%[a],%[d]", s, sx(a0 - s));
    RUN("addw %[d],%[a],%[b]; mulw %[e],%[d],%[d]", s, sx(s * s));
    RUN("addw %[d],%[a],%[b]; slliw %[e],%[d],7", s, sx(s << 7));
    RUN("addw %[d],%[a],%[b]; srliw %[e],%[d],7", s, (s & 0xffffffff) >> 7);
    RUN("addw %[d],%[a],%[b]; sraiw %[e],%[d],7", s, sx(s >> 7));
    RUN("addw %[d],%[a],%[b]; addw %[d],%[d],%[b]; addw %[d],%[d],%[a];"
        "mv %[e],%[d]", sx(2 * s), sx(2 * s));
    RUN("sext.w %[d],%[a]; addw %[e],%[d],%[b]", sx(a0), s);
    RUN("addw %[d],%[a],%[b]; addw %[e],%[d],%[b]; sw %[e],0(%[m]);"
        "lwu %[d],0(%[m])", (s + b0) & 0xffffffff, sx(s + b0));

    /* The value before the extension is gone. */
    RUN("sext.w %[d],%[a]; addi %[a],%[a],1; addw %[e],%[d],%[b]",
        sx(a0), s);
    RUN("sext.w %[d],%[a]; addi %[d],%[d],1; addw %[e],%[d],%[b]",
        sx(a0) + 1, sx(s + 1));
    RUN("sext.w %[a],%[a]; addw %[d],%[a],%[b]; mv %[e],%[a]", s, sx(a0));
    RUN("sext.w %[d],%[a]; mv %[a],%[b]; beqz %[b],1f; addi %[a],%[a],3;"
        "1: addw %[e],%[d],%[a]", sx(a0), sx(a0 + b0 + (b0 ? 3 : 0)));

    /* The high half matters. */
    RUN("addw %[d],%[a],%[b]; add %[e],%[d],%[a]", s, s + a0);
    RUN("addw %[d],%[a],%[b]; srli %[e],%[d],7", s, s >> 7);
    RUN("addw %[d],%[a],%[b]; srli %[e],%[d],31", s, s >> 31);
    RUN("addw %[d],%[a],%[b]; xor %[e],%[d],%[a]", s, s ^ a0);
    RUN("addw %[d],%[a],%[b]; mul %[e],%[d],%[b]", s, s * b0);
    RUN("addw %[d],%[a],%[b]; sd %[d],0(%[m]); ld %[e],0(%[m])", s, s);
    RUN("addw %[d],%[a],%[b]; slli %[e],%[d],31", s, s << 31);
}

int main(void)
{
    static const uint64_t v[] = {
        0, 1, 2, 0x7fffffff, 0x80000000, 0xffffffff, 0x100000000,
        0x17fffffff, 0x180000000, 0x7fffffffffffffff, 0x8000000000000000,
        0xffffffff7fffffff, 0xffffffffffffffff, 0x123456789abcdef0,
        0xedcba98765432110,
    };
    const int n = sizeof(v) / sizeof(v[0]);

    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            test(v[i], v[j]);
        }
    }
    return failures != 0;
}
