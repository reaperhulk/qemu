/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Flags of subtractions and comparisons whose operands are results of, or
 * are overwritten by, the insns around them.  The asm between two reads of
 * the flags is one TB, so that the translator can combine its ops.
 */
#include <stdint.h>
#include <stdio.h>

static int errors;

static void check(const char *what, uint32_t a, uint32_t b, uint32_t c,
                  uint32_t got, uint32_t want)
{
    if (got != want) {
        printf("%s(%08x, %08x, %08x): %08x, not %08x\n",
               what, a, b, c, got, want);
        errors++;
    }
}

/* NZCV of a - b, at the top as in APSR */
static uint32_t flags(uint32_t a, uint32_t b)
{
    uint32_t d = a - b;

    return (d & 0x80000000) | (d == 0) << 30 | (a >= b) << 29 |
           ((a ^ b) & (a ^ d)) >> 31 << 28;
}

static void test(uint32_t a, uint32_t b, uint32_t c)
{
    uint32_t r, n, f, f2, t;

    /* The second SUBS overwrites its input, which the first one set. */
    asm("subs %[r], %[a], %[b]\n\t"
        "mov %[n], #1\n\t"
        "adc %[n], %[n], #0\n\t"
        "subs %[r], %[r], %[c]\n\t"
        "mrs %[f], apsr\n\t"
        "adc %[n], %[n], #0"
        : [r] "=&r"(r), [n] "=&r"(n), [f] "=&r"(f)
        : [a] "r"(a), [b] "r"(b), [c] "r"(c) : "cc");
    check("subs subs", a, b, c, r, a - b - c);
    check("subs subs carries", a, b, c, n, 1 + (a >= b) + (a - b >= c));
    check("subs subs flags", a, b, c, f & 0xf0000000, flags(a - b, c));

    /* Likewise with a constant. */
    asm("subs %[r], %[a], %[b]\n\t"
        "subs %[r], %[r], #1\n\t"
        "mrs %[f], apsr"
        : [r] "=&r"(r), [f] "=&r"(f) : [a] "r"(a), [b] "r"(b) : "cc");
    check("subs subs 1", a, b, 1, r, a - b - 1);
    check("subs subs 1 flags", a, b, 1, f & 0xf0000000, flags(a - b, 1));

    /* The result replaces the subtrahend, and the operands are the same. */
    r = b;
    asm("subs %[r], %[a], %[r]\n\t"
        "mrs %[f], apsr\n\t"
        "subs %[t], %[r], %[r]\n\t"
        "mrs %[f2], apsr"
        : [r] "+&r"(r), [f] "=&r"(f), [f2] "=&r"(f2), [t] "=&r"(t)
        : [a] "r"(a) : "cc");
    check("subs b", a, b, 0, r, a - b);
    check("subs b flags", a, b, 0, f & 0xf0000000, flags(a, b));
    check("subs same", a, b, 0, t, 0);
    check("subs same flags", a, b, 0, f2 & 0xf0000000, flags(a - b, a - b));

    /* The copy of the input changes before the second SUBS. */
    asm("subs %[r], %[a], %[b]\n\t"
        "mov %[t], %[r]\n\t"
        "add %[t], %[t], %[b]\n\t"
        "subs %[r], %[t], %[c]\n\t"
        "mrs %[f], apsr\n\t"
        "cmp %[r], %[b]\n\t"
        "mrs %[f2], apsr"
        : [r] "=&r"(r), [t] "=&r"(t), [f] "=&r"(f), [f2] "=&r"(f2)
        : [a] "r"(a), [b] "r"(b), [c] "r"(c) : "cc");
    check("changed copy", a, b, c, r, a - c);
    check("changed copy flags", a, b, c, f & 0xf0000000, flags(a, c));
    check("cmp flags", a, b, c, f2 & 0xf0000000, flags(a - c, b));

    /* Only the carry of a CMP is in use, after a SUB of something else. */
    asm("sub %[r], %[b], %[c]\n\t"
        "cmp %[a], %[c]\n\t"
        "mov %[n], #0\n\t"
        "adc %[n], %[n], #0\n\t"
        "rsbs %[r], %[r], %[a]\n\t"
        "mrs %[f], apsr"
        : [r] "=&r"(r), [n] "=&r"(n), [f] "=&r"(f)
        : [a] "r"(a), [b] "r"(b), [c] "r"(c) : "cc");
    check("carry of cmp", a, b, c, n, a >= c);
    check("rsbs", a, b, c, r, a - (b - c));
    check("rsbs flags", a, b, c, f & 0xf0000000, flags(a, b - c));
}

int main(void)
{
    static const uint32_t v[] = {
        0, 1, 2, 0x7ffffffe, 0x7fffffff, 0x80000000, 0x80000001, 0x80000002,
        0xfffffffe, 0xffffffff, 0x12345678, 0xfedcba98
    };
    const int n = sizeof(v) / sizeof(v[0]);

    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            for (int k = 0; k < n; k++) {
                test(v[i], v[j], v[k]);
            }
        }
    }
    return errors != 0;
}
