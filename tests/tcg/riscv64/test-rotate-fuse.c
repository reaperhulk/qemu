/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * TCG computes the result of "slli; srli; or" (and its mirror and compressed
 * forms) with a rotate.  Check every shift amount and register pattern
 * against a bit-by-bit reference that uses no immediate shifts, and check
 * the near-misses that are not rotates.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static int failures;

static uint64_t ref_rotl(uint64_t x, unsigned k)
{
    uint64_t r = 0;
    for (unsigned i = 0; i < 64; i++) {
        uint64_t bit = (x >> i) & 1;      /* variable shifts: sll/srl */
        r |= bit << ((i + k) & 63);
    }
    return r;
}

static uint64_t ref_shl(uint64_t x, unsigned k)
{
    volatile unsigned v = k;
    return x << v;
}

static uint64_t ref_shr(uint64_t x, unsigned k)
{
    volatile unsigned v = k;
    return x >> v;
}

static void check(const char *what, unsigned k, uint64_t x,
                  uint64_t got, uint64_t want)
{
    if (got != want) {
        printf("FAIL %s k=%u x=%016llx got %016llx want %016llx\n", what, k,
               (unsigned long long)x, (unsigned long long)got,
               (unsigned long long)want);
        failures++;
    }
}

/* slli t, x, K; srli x, x, 64-K; or x, x, t */
#define V1(K) do {                                                          \
    uint64_t x = in, t;                                                     \
    asm("slli %1, %0, " #K "\n\tsrli %0, %0, 64-" #K "\n\tor %0, %0, %1"    \
        : "+r"(x), "=&r"(t));                                               \
    check("v1", K, in, x, ref_rotl(in, K));                                 \
    check("v1.t", K, in, t, ref_shl(in, K));                                \
} while (0)

/* srli t, x, 64-K; slli x, x, K; or x, t, x */
#define V2(K) do {                                                          \
    uint64_t x = in, t;                                                     \
    asm("srli %1, %0, 64-" #K "\n\tslli %0, %0, " #K "\n\tor %0, %1, %0"    \
        : "+r"(x), "=&r"(t));                                               \
    check("v2", K, in, x, ref_rotl(in, K));                                 \
    check("v2.t", K, in, t, ref_shr(in, 64 - K));                           \
} while (0)

/* slli a, x, K; srli b, x, 64-K; or d, a, b: x is kept */
#define V3(K) do {                                                          \
    uint64_t x = in, a, b, d;                                               \
    asm("slli %0, %3, " #K "\n\tsrli %1, %3, 64-" #K "\n\tor %2, %0, %1"    \
        : "=&r"(a), "=&r"(b), "=&r"(d) : "r"(x));                           \
    check("v3", K, in, d, ref_rotl(in, K));                                 \
    check("v3.a", K, in, a, ref_shl(in, K));                                \
    check("v3.b", K, in, b, ref_shr(in, 64 - K));                           \
} while (0)

/* slli a, x, K; srli b, x, 64-K; or a, b, a: d == a */
#define V4(K) do {                                                          \
    uint64_t x = in, a, b;                                                  \
    asm("slli %0, %2, " #K "\n\tsrli %1, %2, 64-" #K "\n\tor %0, %1, %0"    \
        : "=&r"(a), "=&r"(b) : "r"(x));                                     \
    check("v4", K, in, a, ref_rotl(in, K));                                 \
    check("v4.b", K, in, b, ref_shr(in, 64 - K));                           \
} while (0)

/* Compressed: slli a5, a4, K; c.srli a4, 64-K; c.or a4, a5 */
#define V5(K) do {                                                          \
    register uint64_t a4 asm("a4") = in;                                    \
    register uint64_t a5 asm("a5");                                         \
    asm(".option push\n\t.option rvc\n\t"                                   \
        "slli a5, a4, " #K "\n\tc.srli a4, 64-" #K "\n\tc.or a4, a5\n\t"    \
        ".option pop" : "+r"(a4), "=&r"(a5));                               \
    uint64_t x = a4, t = a5;                                                \
    check("v5", K, in, x, ref_rotl(in, K));                                 \
    check("v5.t", K, in, t, ref_shl(in, K));                                \
} while (0)

/* Compressed: srli a5, a4, 64-K; c.slli a4, K; c.or a4, a5 */
#define V6(K) do {                                                          \
    register uint64_t a4 asm("a4") = in;                                    \
    register uint64_t a5 asm("a5");                                         \
    asm(".option push\n\t.option rvc\n\t"                                   \
        "srli a5, a4, 64-" #K "\n\tc.slli a4, " #K "\n\tc.or a4, a5\n\t"    \
        ".option pop" : "+r"(a4), "=&r"(a5));                               \
    uint64_t x = a4, t = a5;                                                \
    check("v6", K, in, x, ref_rotl(in, K));                                 \
    check("v6.t", K, in, t, ref_shr(in, 64 - K));                           \
} while (0)

/* Near misses, which must behave as three instructions. */
static void near_misses(uint64_t in)
{
    uint64_t x, t, a;

    /* Amounts that do not add up to 64. */
    x = in;
    asm("slli %1, %0, 5\n\tsrli %0, %0, 58\n\tor %0, %0, %1"
        : "+r"(x), "=&r"(t));
    check("sum63", 5, in, x, ref_shl(in, 5) | ref_shr(in, 58));
    /* rA == rX: the second shift reads the shifted value. */
    x = in;
    asm("slli %0, %0, 7\n\tsrli %1, %0, 57\n\tor %0, %0, %1"
        : "+r"(x), "=&r"(t));
    check("a=x", 7, in, x, ref_shl(in, 7) | ref_shr(ref_shl(in, 7), 57));
    /* The or does not combine the two shifts. */
    x = in;
    a = 0x0123456789abcdefull;
    asm("slli %1, %0, 9\n\tsrli %0, %0, 55\n\tor %0, %0, %2"
        : "+r"(x), "=&r"(t) : "r"(a));
    check("or-other", 9, in, x, ref_shr(in, 55) | a);
    check("or-other.t", 9, in, t, ref_shl(in, 9));
    /* Shifts from different sources. */
    x = in;
    asm("slli %1, %2, 3\n\tsrli %0, %0, 61\n\tor %0, %0, %1"
        : "+r"(x), "=&r"(t) : "r"(a));
    check("srcs", 3, in, x, ref_shr(in, 61) | ref_shl(a, 3));
    /* A shift into x0 between: slli zero, ... is a hint, never fused. */
    x = in;
    asm("slli zero, %0, 4\n\tsrli %0, %0, 60\n\tor %0, %0, zero"
        : "+r"(x));
    check("x0", 4, in, x, ref_shr(in, 60));
}

/* Every amount from 1 to 63. */
#define ALL(M) do { \
    M(1); M(2); M(3); M(4); M(5); M(6); M(7); M(8); M(9); M(10); M(11); \
    M(12); M(13); M(14); M(15); M(16); M(17); M(18); M(19); M(20); M(21); \
    M(22); M(23); M(24); M(25); M(26); M(27); M(28); M(29); M(30); M(31); \
    M(32); M(33); M(34); M(35); M(36); M(37); M(38); M(39); M(40); M(41); \
    M(42); M(43); M(44); M(45); M(46); M(47); M(48); M(49); M(50); M(51); \
    M(52); M(53); M(54); M(55); M(56); M(57); M(58); M(59); M(60); M(61); \
    M(62); M(63); \
} while (0)

int main(void)
{
    static const uint64_t edge[] = {
        0, 1, 2, ~0ull, 0x8000000000000000ull, 0x7fffffffffffffffull,
        0x80000000ull, 0xffffffffull, 0x0123456789abcdefull,
        0xfedcba9876543210ull, 0xaaaaaaaaaaaaaaaaull, 0x5555555555555555ull,
    };
    uint64_t seed = 0x9e3779b97f4a7c15ull;

    for (int i = 0; i < 12 + 64; i++) {
        uint64_t in;
        if (i < 12) {
            in = edge[i];
        } else {
            seed ^= seed << 13;   /* xorshift64 */
            seed ^= seed >> 7;
            seed ^= seed << 17;
            in = seed;
        }
        ALL(V1); ALL(V2); ALL(V3); ALL(V4); ALL(V5); ALL(V6);
        near_misses(in);
    }
    printf("%s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
