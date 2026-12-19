/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A comparison result that is added to something is a carry, and the
 * x86-64 backend may add the host carry flag instead of the result.
 * Check the comparisons with every register overlap, with the result
 * used again afterwards, and with other instructions before the add.
 * The expected values use no comparison instructions.
 */
#include <stdint.h>
#include <stdio.h>

static int failures;
static uint64_t mem;

static uint64_t ref_ltu(uint64_t a, uint64_t b)
{
    return ((~a & b) | ((~a | b) & (a - b))) >> 63;
}

static uint64_t ref_lt(uint64_t a, uint64_t b)
{
    return ref_ltu(a ^ (1ull << 63), b ^ (1ull << 63));
}

static void check(const char *what, uint64_t a, uint64_t b, uint64_t x,
                  uint64_t got, uint64_t want)
{
    if (got != want) {
        printf("FAIL %s a=%016llx b=%016llx x=%016llx got %016llx "
               "want %016llx\n", what, (unsigned long long)a,
               (unsigned long long)b, (unsigned long long)x,
               (unsigned long long)got, (unsigned long long)want);
        failures++;
    }
}

/*
 * CMP sets %[y] from %[a] and %[b].  All registers are read back, so an
 * input that is wrongly changed is seen too.  The first add puts the inputs
 * in host registers, and the last two insns delay the store of %[y], so
 * that neither a load nor a store separates the comparison from TAIL.
 */
#define RUN(NAME, CMP, TAIL, WANT_D, WANT_Y) do {                           \
    uint64_t a = a0, b = b0, x = x0, y, z, d = 0;                           \
    asm volatile("add %[z], %[a], %[b]\n\tadd %[z], %[z], %[x]\n\t"         \
                 CMP "\n\t" TAIL "\n\tmv %[z], %[y]\n\tli %[y], 0"           \
        : [a] "+r"(a), [b] "+r"(b), [x] "+r"(x),                            \
          [y] "=&r"(y), [z] "=&r"(z), [d] "+r"(d)                           \
        : [m] "r"(&mem) : "memory");                                        \
    check(NAME ".d", a0, b0, x0, d, WANT_D);                                \
    check(NAME ".y", a0, b0, x0, z, WANT_Y);                                \
    check(NAME ".a", a0, b0, x0, a, a0);                                    \
    check(NAME ".b", a0, b0, x0, b, b0);                                    \
    check(NAME ".x", a0, b0, x0, x, x0);                                    \
} while (0)

#define FORMS(NAME, CMP, C) do {                                            \
    uint64_t c = (C);                                                       \
    /* The result stays live, on either side of the add. */                 \
    RUN(NAME " add x,y", CMP, "add %[d], %[x], %[y]", x0 + c, c);           \
    RUN(NAME " add y,x", CMP, "add %[d], %[y], %[x]", x0 + c, c);           \
    /* The add overwrites the result. */                                    \
    RUN(NAME " y=y+x", CMP, "add %[y], %[y], %[x]", 0, x0 + c);             \
    RUN(NAME " y=x+y", CMP, "add %[y], %[x], %[y]", 0, x0 + c);             \
    /* Both addends are the result. */                                      \
    RUN(NAME " y+y", CMP, "add %[d], %[y], %[y]", c + c, c);                \
    /* Two adds: only the first directly follows. */                        \
    RUN(NAME " twice", CMP,                                                 \
        "add %[d], %[x], %[y]\n\tadd %[d], %[d], %[y]", x0 + c + c, c);     \
    /* Adds of a constant, and word sized. */                               \
    RUN(NAME " addi", CMP, "addi %[d], %[y], 5", c + 5, c);                 \
    RUN(NAME " addw", CMP, "addw %[d], %[x], %[y]",                         \
        (uint64_t)(int64_t)(int32_t)(x0 + c), c);                           \
    RUN(NAME " sub", CMP, "sub %[d], %[x], %[y]", x0 - c, c);               \
    /* Something that changes the host flags, or an access, between. */     \
    RUN(NAME " xor", CMP, "xor %[d], %[x], %[a]\n\tadd %[d], %[d], %[y]",   \
        (x0 ^ a0) + c, c);                                                  \
    RUN(NAME " ld", CMP, "ld %[d], 0(%[m])\n\tadd %[d], %[d], %[y]",        \
        mem + c, c);                                                        \
    RUN(NAME " add", CMP, "add %[d], %[x], %[b]\n\tadd %[d], %[d], %[y]",   \
        x0 + b0 + c, c);                                                    \
} while (0)

/* The result overwrites an input of the comparison. */
static void overlap(uint64_t a0, uint64_t b0, uint64_t x0)
{
    uint64_t c = ref_ltu(a0, b0), r, d;

    r = a0;
    asm volatile("sltu %0, %0, %2\n\tadd %1, %3, %0"
                 : "+r"(r), "=&r"(d) : "r"(b0), "r"(x0));
    check("y=a", a0, b0, x0, d, x0 + c);
    check("y=a.y", a0, b0, x0, r, c);

    r = b0;
    asm volatile("sltu %0, %2, %0\n\tadd %1, %3, %0"
                 : "+r"(r), "=&r"(d) : "r"(a0), "r"(x0));
    check("y=b", a0, b0, x0, d, x0 + c);
    check("y=b.y", a0, b0, x0, r, c);

    /* The sum overwrites an input of the comparison. */
    d = a0;
    asm volatile("sltu %0, %1, %2\n\tadd %1, %1, %0"
                 : "=&r"(r), "+r"(d) : "r"(b0));
    check("d=a", a0, b0, x0, d, a0 + c);
    check("d=a.y", a0, b0, x0, r, c);

    /* 128-bit add, as in a bignum loop. */
    uint64_t lo = a0, hi = x0;
    asm volatile("add %0, %0, %3\n\tsltu %2, %0, %3\n\tadd %1, %1, %2"
                 : "+r"(lo), "+r"(hi), "=&r"(r) : "r"(b0));
    c = ((a0 & b0) | ((a0 | b0) & ~(a0 + b0))) >> 63;
    check("add128.lo", a0, b0, x0, lo, a0 + b0);
    check("add128.hi", a0, b0, x0, hi, x0 + c);
}

/* The comparison ends one block and the add begins the next. */
static void blocks(uint64_t a0, uint64_t b0, uint64_t x0)
{
    uint64_t y, d;

    asm volatile("li %0, 1\n\t"
                 "beqz %4, 1f\n\t"
                 "sltu %0, %2, %3\n"
                 "1:\tadd %1, %4, %0"
                 : "=&r"(y), "=&r"(d) : "r"(a0), "r"(b0), "r"(x0));
    check("block", a0, b0, x0, d, x0 ? x0 + ref_ltu(a0, b0) : 1);
}

int main(void)
{
    static const uint64_t v[] = {
        0, 1, 2, 5, 0x7f, 0x80, 0x7fffffff, 0x80000000, 0xffffffff,
        0x100000000, 0x123456789abcdef0, 0x7fffffffffffffff,
        0x8000000000000000, 0x8000000000000001, 0xffffffff00000000,
        0xffffffff80000000, 0xfffffffffffffffe, 0xffffffffffffffff,
    };
    const int n = sizeof(v) / sizeof(v[0]);

    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            for (int k = 0; k < n; k++) {
                uint64_t a0 = v[i], b0 = v[j], x0 = v[k];

                mem = a0 + x0;
                FORMS("sltu", "sltu %[y], %[a], %[b]", ref_ltu(a0, b0));
                FORMS("sgtu", "sltu %[y], %[b], %[a]", ref_ltu(b0, a0));
                FORMS("sgeu", "sltu %[y], %[a], %[b]\n\txori %[y], %[y], 1",
                      1 - ref_ltu(a0, b0));
                FORMS("slt", "slt %[y], %[a], %[b]", ref_lt(a0, b0));
                FORMS("sltiu", "sltiu %[y], %[a], 5", ref_ltu(a0, 5));
                FORMS("sltiu-1", "sltiu %[y], %[a], -1", ref_ltu(a0, -1));
                FORMS("seqz", "seqz %[y], %[a]", ref_ltu(a0, 1));
                FORMS("snez", "snez %[y], %[a]", ref_ltu(0, a0));
                FORMS("sltz", "slti %[y], %[a], 0", a0 >> 63);
                overlap(a0, b0, x0);
                blocks(a0, b0, x0);
            }
        }
    }
    if (failures) {
        printf("%d failures\n", failures);
        return 1;
    }
    return 0;
}
