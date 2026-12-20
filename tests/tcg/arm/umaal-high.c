/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The halves of a UMAAL result in later insns that may be a 64-bit operation
 * or an address on the host: the other half must not show in them.
 */
#include <stdint.h>
#include <stdio.h>

static uint32_t buf[8] = { 11, 22, 33, 44, 55, 66, 77, 88 };
static int errors;

static void check(const char *what, uint32_t got, uint32_t want)
{
    if (got != want) {
        printf("%s: %08x, not %08x\n", what, got, want);
        errors++;
    }
}

/* lo = n * m + lo + hi, and hi */
static uint32_t umaal(uint32_t *hi, uint32_t lo, uint32_t n, uint32_t m)
{
    uint64_t r = (uint64_t)n * m + lo + *hi;

    *hi = r >> 32;
    return r;
}

static void test_uses(uint32_t n, uint32_t m)
{
    uint32_t hi = 5, lo, lo2, hi2, addr, val, sum, carry;
    uint32_t want_hi = 5, want;

    /* An address: what must be added to the low half to get one. */
    want = umaal(&want_hi, 7, n, m);
    addr = (uint32_t)&buf[2] - want;
    lo = 7;
    asm("umaal %[lo], %[hi], %[n], %[m]\n\t"
        "add %[lo], %[lo], %[addr]\n\t"
        "ldr %[val], [%[lo], #4]"
        : [lo] "+&r"(lo), [hi] "+&r"(hi), [val] "=&r"(val)
        : [n] "r"(n), [m] "r"(m), [addr] "r"(addr), "m"(buf));
    check("address", val, buf[3]);
    check("high", hi, want_hi);

    /* The low half itself is the address. */
    hi = 1;
    lo = (uint32_t)&buf[1] - 1 - n * m;
    asm("umaal %[lo], %[hi], %[n], %[m]\n\t"
        "ldr %[val], [%[lo]]"
        : [lo] "+&r"(lo), [hi] "+&r"(hi), [val] "=&r"(val)
        : [n] "r"(n), [m] "r"(m), "m"(buf));
    check("low half as address", val, buf[1]);

    /* An addend and a factor of the next product, and an unsigned carry. */
    hi = 5, lo = 7, hi2 = 9;
    asm("umaal %[lo], %[hi], %[n], %[m]\n\t"
        "mov %[lo2], %[lo]\n\t"
        "umaal %[lo2], %[hi2], %[lo], %[n]\n\t"
        "adds %[sum], %[lo2], %[lo]\n\t"
        "mov %[carry], #0\n\t"
        "adc %[carry], %[carry], #0"
        : [lo] "+&r"(lo), [hi] "+&r"(hi), [lo2] "=&r"(lo2), [hi2] "+&r"(hi2),
          [sum] "=&r"(sum), [carry] "=&r"(carry)
        : [n] "r"(n), [m] "r"(m) : "cc");
    want_hi = 9;
    want = umaal(&want_hi, want, want, n);
    check("chain low", lo2, want);
    check("chain high", hi2, want_hi);
    check("sum", sum, want + lo);
    check("carry", carry, (uint32_t)(want + lo) < want);
}

/*
 * Change the low half with a constant of a byte, which the host may apply to
 * only that byte of its register, and then use it as a 64-bit addend.  The
 * high half is not used, so that the low one may stay where the product was.
 */
#define TEST_BYTE(insn, n, m, result)                                   \
    do {                                                                \
        uint32_t hi = 5, lo = 7, want_hi = 5, want;                     \
                                                                        \
        asm("umaal %[lo], %[hi], %[n], %[m]\n\t"                        \
            insn " %[lo], %[lo], #0xf8\n\t"                             \
            "mov %[hi], #9\n\t"                                         \
            "umaal %[lo], %[hi], %[n], %[m]"                            \
            : [lo] "+&r"(lo), [hi] "+&r"(hi)                            \
            : [n] "r"(n), [m] "r"(m));                                  \
        want = umaal(&want_hi, 7, n, m);                                \
        want_hi = 9;                                                    \
        want = umaal(&want_hi, (result), n, m);                         \
        check(insn " low", lo, want);                                   \
        check(insn " high", hi, want_hi);                               \
    } while (0)

static void test_bytes(uint32_t n, uint32_t m)
{
    TEST_BYTE("orr", n, m, want | 0xf8);
    TEST_BYTE("eor", n, m, want ^ 0xf8);
    TEST_BYTE("and", n, m, want & 0xf8);
    TEST_BYTE("bic", n, m, want & ~0xf8);
    TEST_BYTE("add", n, m, want + 0xf8);
    TEST_BYTE("sub", n, m, want - 0xf8);
}

/* The low half goes to the next iteration, as an addend or an address. */
static void test_loops(uint32_t n, uint32_t m)
{
    uint32_t hi = 5, lo = 7, want_hi = 5, want = 7, i = 5, p, a = 0, out;

    asm("b 1f\n"
        "1: umaal %[lo], %[hi], %[n], %[m]\n\t"
        "str %[lo], [%[out]]\n\t"
        "subs %[i], %[i], #1\n\t"
        "bne 1b"
        : [lo] "+&r"(lo), [hi] "+&r"(hi), [i] "+&r"(i), "=m"(out)
        : [n] "r"(n), [m] "r"(m), [out] "r"(&out) : "cc");
    for (int j = 0; j < 5; j++) {
        want = umaal(&want_hi, want, n, m);
    }
    check("loop low", lo, want);
    check("loop high", hi, want_hi);
    check("loop stored", out, want);

    p = (uint32_t)&buf[0];
    i = 5;
    asm("b 1f\n"
        "1: ldr r4, [%[p]], #4\n\t"
        "add %[a], %[a], r4\n\t"
        "mov r5, #0\n\t"
        "sub %[p], %[p], %[prod]\n\t"
        "umaal %[p], r5, %[n], %[m]\n\t"
        "subs %[i], %[i], #1\n\t"
        "bne 1b"
        : [p] "+&r"(p), [a] "+&r"(a), [i] "+&r"(i)
        : [n] "r"(n), [m] "r"(m), [prod] "r"(n * m), "m"(buf)
        : "r4", "r5", "cc");
    check("loop address", a, 11 + 22 + 33 + 44 + 55);
    check("loop pointer", p, (uint32_t)&buf[5]);
}

int main(void)
{
    static const uint32_t v[] = {
        0, 1, 3, 0x10000, 0x12345678, 0x7fffffff, 0x80000001, 0xffffffff
    };

    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 8; j++) {
            test_uses(v[i], v[j]);
            test_bytes(v[i], v[j]);
            test_loops(v[i], v[j]);
        }
    }
    return errors != 0;
}
