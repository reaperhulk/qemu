/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Comparing a sum with one of its addends gives the carry of the addition,
 * and the x86-64 backend may take that from the host carry flag.  Check it
 * with insns in between that keep or change the flag, and with overlapping
 * and reused registers.  The expected values use no comparisons.
 */
#include <stdint.h>
#include <stdio.h>

static int failures;

static uint64_t carry(uint64_t a, uint64_t b)
{
    return ((a & b) | ((a | b) & ~(a + b))) >> 63;
}

static uint64_t ltu(uint64_t a, uint64_t b)
{
    return ((~a & b) | ((~a | b) & (a - b))) >> 63;
}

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

/* CODE gets a, b and x, and sets d and e.  Nothing else may change. */
#define RUN(CODE, WANT_D, WANT_E) do {                                      \
    uint64_t a = a0, b = b0, x = x0, d = 5, e = 6;                          \
    asm volatile(CODE : [a] "+r"(a), [b] "+r"(b), [x] "+r"(x),              \
                        [d] "+r"(d), [e] "+r"(e)                            \
                      : [m] "r"(mem) : "memory");                           \
    check(CODE " -> d", a0, b0, d, WANT_D);                                 \
    check(CODE " -> e", a0, b0, e, WANT_E);                                 \
    check(CODE " -> x", a0, b0, x, x0);                                     \
} while (0)

static void test(uint64_t a0, uint64_t b0, uint64_t x0)
{
    uint64_t mem[2] = { x0, 0 };
    uint64_t s = a0 + b0, c = carry(a0, b0), t = s + x0, k = carry(s, x0);

    /* At once, after insns that keep the flag, and after ones that do not. */
    RUN("add %[d],%[a],%[b]; sltu %[e],%[d],%[a]", s, c);
    RUN("add %[d],%[a],%[b]; sltu %[e],%[d],%[b]", s, c);
    RUN("add %[d],%[a],%[b]; ld %[a],0(%[m]); sd %[d],8(%[m]);"
        "sltu %[e],%[d],%[b]", s, c);
    RUN("add %[d],%[a],%[b]; mul %[e],%[x],%[a]; sltu %[e],%[d],%[a]", s, c);
    RUN("add %[d],%[a],%[b]; mulhu %[a],%[x],%[a]; sltu %[e],%[d],%[b]", s, c);
    RUN("add %[d],%[a],%[b]; xor %[e],%[x],%[a]; sltu %[e],%[d],%[a]", s, c);

    /* The sum, or the carry, replaces an input. */
    RUN("mv %[d],%[a]; add %[d],%[d],%[b]; sltu %[e],%[d],%[b]", s, c);
    RUN("add %[d],%[a],%[b]; sltu %[a],%[d],%[a]; mv %[e],%[a]", s, c);
    RUN("add %[d],%[a],%[b]; mv %[e],%[d]; sltu %[d],%[d],%[a]", c, s);

    /* Two additions before their carries, read in either order. */
    RUN("add %[d],%[a],%[b]; add %[e],%[d],%[x]; sltu %[a],%[e],%[x];"
        "sltu %[d],%[d],%[b]; mv %[e],%[a]", c, k);
    RUN("add %[d],%[a],%[b]; add %[e],%[d],%[x]; sltu %[a],%[d],%[b];"
        "sltu %[d],%[e],%[x]; mv %[e],%[a]", k, c);

    /* The carry goes into the next addition, with and without a gap. */
    RUN("add %[d],%[a],%[b]; sltu %[e],%[d],%[a]; add %[e],%[e],%[x]",
        s, c + x0);
    RUN("add %[d],%[a],%[b]; sltu %[e],%[d],%[a]; ld %[b],0(%[m]);"
        "add %[e],%[b],%[e]", s, c + x0);

    RUN("add %[d],%[a],%[b]; sltu %[e],%[d],%[a]; sd %[d],8(%[m]);"
        "add %[a],%[x],%[e]; mv %[d],%[a]", x0 + c, c);
    RUN("add %[d],%[a],%[b]; sltu %[e],%[d],%[a]; add %[a],%[x],%[e];"
        "add %[d],%[a],%[e]", x0 + 2 * c, c);

    /* The flag is wanted again after the addition of the carry. */
    RUN("add %[d],%[a],%[b]; sltu %[e],%[d],%[a]; add %[a],%[x],%[e];"
        "addi %[d],%[e],-1; sltiu %[e],%[d],-1; mv %[d],%[a]", x0 + c, c);
    RUN("add %[d],%[a],%[b]; add %[a],%[a],%[x]; sltu %[e],%[d],%[b];"
        "add %[e],%[e],%[x]; addi %[d],%[e],-1; sltiu %[a],%[d],-1",
        c + x0 - 1, c + x0);

    /* Likewise, with the host flag gone before the carry is wanted. */
    RUN("add %[d],%[a],%[b]; xor %[a],%[a],%[x]; sltu %[e],%[d],%[b];"
        "add %[e],%[e],%[x]", s, c + x0);
    RUN("add %[d],%[a],%[b]; xor %[a],%[a],%[x]; sltu %[e],%[d],%[b];"
        "add %[e],%[e],%[a]", s, c + (a0 ^ x0));
    RUN("add %[d],%[a],%[b]; xor %[a],%[a],%[x]; sltu %[e],%[d],%[b];"
        "add %[e],%[e],%[e]", s, 2 * c);

    /* Not the carry: the addend, or the sum, has changed. */
    RUN("add %[d],%[a],%[b]; mv %[a],%[x]; sltu %[e],%[d],%[a]",
        s, ltu(s, x0));
    RUN("add %[d],%[a],%[b]; addi %[d],%[d],1; sltu %[e],%[d],%[a]",
        s + 1, ltu(s + 1, a0));
    RUN("mv %[d],%[a]; add %[d],%[d],%[b]; sltu %[e],%[a],%[d]",
        s, ltu(a0, s));
    RUN("mv %[d],%[a]; add %[d],%[d],%[d]; sltu %[e],%[d],%[a]",
        2 * a0, carry(a0, a0));
    RUN("addw %[d],%[a],%[b]; sltu %[e],%[d],%[a]",
        (int64_t)(int32_t)s, ltu((int64_t)(int32_t)s, a0));

    /* Constants. */
    RUN("addi %[d],%[a],-1; sltu %[e],%[d],%[a]", a0 - 1, carry(a0, -1));
    RUN("addi %[d],%[a],9; sltiu %[e],%[d],9", a0 + 9, carry(a0, 9));
    RUN("addi %[d],%[a],1; seqz %[e],%[d]", a0 + 1, carry(a0, 1));

    /* The carry minus one, whose register is not used again in the block. */
    RUN("add %[d],%[a],%[b]; sltu %[e],%[d],%[a]; addi %[d],%[e],-1;"
        "sltu %[e],%[d],%[e]; j 1f; 1:", c - 1, c);

    /* A branch between them. */
    RUN("add %[d],%[a],%[b]; beqz %[x],1f; add %[d],%[d],%[x]; 1:"
        "sltu %[e],%[d],%[a]", t, ltu(t, a0));
}

int main(void)
{
    static const uint64_t v[] = {
        0, 1, 2, 9, 0x7fffffffffffffff, 0x8000000000000000,
        0x8000000000000001, 0xfffffffffffffff7, 0xfffffffffffffffe,
        0xffffffffffffffff, 0x123456789abcdef0, 0xedcba98765432110,
    };
    const int n = sizeof(v) / sizeof(v[0]);

    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            for (int k = 0; k < n; k++) {
                test(v[i], v[j], v[k]);
            }
        }
    }
    return failures != 0;
}
