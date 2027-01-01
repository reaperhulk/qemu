/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * NEON long multiplies of 32-bit elements, and VZIP.16 of D registers.
 *
 * Both are translated without a helper.  Compare each insn with a model in
 * C, for values that have every carry and sign, and for registers that are
 * the same.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int errors;

static uint64_t rnd_state = 0x9e3779b97f4a7c15ull;

static uint32_t rnd(void)
{
    static const uint32_t edge[] = {
        0, 1, 2, 0x7fffffff, 0x80000000, 0x80000001, 0xfffffffe, 0xffffffff,
        0x0000ffff, 0x00010000, 0xffff0000, 0x8000, 0x7fff,
    };
    uint32_t r;

    rnd_state = rnd_state * 6364136223846793005ull + 1442695040888963407ull;
    r = rnd_state >> 32;
    if ((r & 7) < 3) {
        return edge[(r >> 3) % (sizeof(edge) / sizeof(edge[0]))];
    }
    return r ^ (r << 13);
}

static void check64(const char *what, int i, int lane, uint64_t is,
                    uint64_t want)
{
    if (is != want) {
        printf("%s #%d lane %d: 0x%016llx, not 0x%016llx\n", what, i, lane,
               (unsigned long long)is, (unsigned long long)want);
        errors++;
    }
}

/* v[0..1] = q0 (the accumulator), v[2] = d2, v[3] = d3; the result is q0. */
#define RUN(insn, v) \
    asm volatile("vld1.64 {d0, d1}, [%0]\n\t"                           \
                 "add r12, %0, #16\n\t"                                 \
                 "vld1.64 {d2, d3}, [r12]\n\t"                          \
                 insn "\n\t"                                            \
                 "vst1.64 {d0, d1}, [%0]"                               \
                 : : "r"(v) : "r12", "q0", "q1", "memory")

static uint32_t lo(uint64_t x)
{
    return x;
}

static uint32_t hi(uint64_t x)
{
    return x >> 32;
}

static uint64_t mulu(uint32_t a, uint32_t b)
{
    return (uint64_t)a * b;
}

static uint64_t muls(uint32_t a, uint32_t b)
{
    return (int64_t)(int32_t)a * (int32_t)b;
}

static uint64_t qdmull(uint32_t a, uint32_t b)
{
    if (a == 0x80000000 && b == 0x80000000) {
        return INT64_MAX;
    }
    return muls(a, b) * 2;
}

static void test_mull(int i)
{
    uint64_t in[4], v[4];

    for (int j = 0; j < 4; j++) {
        in[j] = (uint64_t)rnd() << 32 | rnd();
    }

#define T(insn, expr0, expr1) do {                                      \
        memcpy(v, in, sizeof(v));                                       \
        RUN(insn, v);                                                   \
        check64(insn, i, 0, v[0], expr0);                               \
        check64(insn, i, 1, v[1], expr1);                               \
    } while (0)
#define A0 lo(in[2])
#define A1 hi(in[2])
#define B0 lo(in[3])
#define B1 hi(in[3])

    T("vmull.u32 q0, d2, d3", mulu(A0, B0), mulu(A1, B1));
    T("vmull.s32 q0, d2, d3", muls(A0, B0), muls(A1, B1));
    T("vmlal.u32 q0, d2, d3", in[0] + mulu(A0, B0), in[1] + mulu(A1, B1));
    T("vmlal.s32 q0, d2, d3", in[0] + muls(A0, B0), in[1] + muls(A1, B1));
    T("vmlsl.u32 q0, d2, d3", in[0] - mulu(A0, B0), in[1] - mulu(A1, B1));
    T("vmlsl.s32 q0, d2, d3", in[0] - muls(A0, B0), in[1] - muls(A1, B1));
    T("vqdmull.s32 q0, d2, d3", qdmull(A0, B0), qdmull(A1, B1));

    /* By a scalar. */
    T("vmull.u32 q0, d2, d3[0]", mulu(A0, B0), mulu(A1, B0));
    T("vmull.u32 q0, d2, d3[1]", mulu(A0, B1), mulu(A1, B1));
    T("vmull.s32 q0, d2, d3[1]", muls(A0, B1), muls(A1, B1));
    T("vmlal.u32 q0, d2, d3[0]", in[0] + mulu(A0, B0), in[1] + mulu(A1, B0));
    T("vmlal.u32 q0, d2, d3[1]", in[0] + mulu(A0, B1), in[1] + mulu(A1, B1));
    T("vmlal.s32 q0, d2, d3[0]", in[0] + muls(A0, B0), in[1] + muls(A1, B0));
    T("vmlsl.u32 q0, d2, d3[1]", in[0] - mulu(A0, B1), in[1] - mulu(A1, B1));
    T("vmlsl.s32 q0, d2, d3[0]", in[0] - muls(A0, B0), in[1] - muls(A1, B0));
    T("vqdmull.s32 q0, d2, d3[1]", qdmull(A0, B1), qdmull(A1, B1));

    /* The result is one of the factors, or both factors are the same. */
    T("vmull.u32 q1, d2, d3\n\tvmov q0, q1", mulu(A0, B0), mulu(A1, B1));
    T("vmull.s32 q1, d3, d2\n\tvmov q0, q1", muls(A0, B0), muls(A1, B1));
    T("vmull.u32 q0, d2, d2", mulu(A0, A0), mulu(A1, A1));
    T("vmull.s32 q0, d3, d3", muls(B0, B0), muls(B1, B1));
    T("vmlal.u32 q0, d0, d1",
      in[0] + mulu(lo(in[0]), lo(in[1])), in[1] + mulu(hi(in[0]), hi(in[1])));
    T("vmlal.u32 q0, d1, d0[1]",
      in[0] + mulu(lo(in[1]), hi(in[0])), in[1] + mulu(hi(in[1]), hi(in[0])));
#undef T
}

static uint64_t zip16(uint64_t a, uint64_t b, int half)
{
    uint64_t r = 0;

    for (int e = 0; e < 2; e++) {
        r |= (a >> (16 * (2 * half + e)) & 0xffff) << (32 * e);
        r |= (b >> (16 * (2 * half + e)) & 0xffff) << (32 * e + 16);
    }
    return r;
}

static void test_zip(int i)
{
    uint64_t in[4], v[4];

    for (int j = 0; j < 4; j++) {
        in[j] = (uint64_t)rnd() << 32 | rnd();
    }

    memcpy(v, in, sizeof(v));
    RUN("vzip.16 d0, d1", v);
    check64("vzip.16 d0, d1", i, 0, v[0], zip16(in[0], in[1], 0));
    check64("vzip.16 d0, d1", i, 1, v[1], zip16(in[0], in[1], 1));

    memcpy(v, in, sizeof(v));
    RUN("vzip.16 d1, d0", v);
    check64("vzip.16 d1, d0", i, 0, v[0], zip16(in[1], in[0], 1));
    check64("vzip.16 d1, d0", i, 1, v[1], zip16(in[1], in[0], 0));

    memcpy(v, in, sizeof(v));
    RUN("vzip.16 d2, d3\n\tvmov q0, q1", v);
    check64("vzip.16 d2, d3", i, 0, v[0], zip16(in[2], in[3], 0));
    check64("vzip.16 d2, d3", i, 1, v[1], zip16(in[2], in[3], 1));

    /* The same register twice: the low elements, each doubled. */
    memcpy(v, in, sizeof(v));
    RUN("vzip.16 d0, d0", v);
    check64("vzip.16 d0, d0", i, 0, v[0], zip16(in[0], in[0], 0));
    check64("vzip.16 d0, d0", i, 1, v[1], in[1]);
}

int main(void)
{
    for (int i = 0; i < 2000; i++) {
        test_mull(i);
        test_zip(i);
    }
    if (errors) {
        printf("%d errors\n", errors);
        return 1;
    }
    printf("ok\n");
    return 0;
}
