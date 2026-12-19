/*
 * Vector shifts and rotates by a constant that is set in the same block, and
 * rotates of general registers by each immediate, against a C model.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef __attribute__((vector_size(16))) unsigned char vec;

static int failures;

enum { ROTL, SHL, SHR, SAR };

static uint64_t shift(int op, unsigned bits, uint64_t x, uint64_t count)
{
    uint64_t mask = bits == 64 ? -1 : (1ull << bits) - 1;
    unsigned n = count & (bits - 1);

    switch (op) {
    case ROTL:
        return n ? ((x << n) | (x >> (bits - n))) & mask : x;
    case SHL:
        return (x << n) & mask;
    case SHR:
        return x >> n;
    default:
        return ((int64_t)(x << (64 - bits)) >> (64 - bits) >> n) & mask;
    }
}

#define MODEL(T, op, r, a, c) do {                                      \
        T in_[16 / sizeof(T)], n_[16 / sizeof(T)];                      \
        memcpy(in_, &a, 16);                                            \
        memcpy(n_, &c, 16);                                             \
        for (int i_ = 0; i_ < 16 / sizeof(T); i_++) {                   \
            in_[i_] = shift(op, 8 * sizeof(T), in_[i_], n_[i_]);        \
        }                                                               \
        memcpy(&r, in_, 16);                                            \
    } while (0)

/* The count register may be the target, and is read again at the end. */
#define TEST(insn, splat, n, T, op, a) do {                             \
        vec r_, r2_, c_, w_;                                            \
        asm(splat " %2," #n "\n\t"                                      \
            insn " %0,%3,%2\n\t"                                        \
            splat " %1," #n "\n\t"                                      \
            insn " %1,%3,%1"                                            \
            : "=&v"(r_), "=&v"(r2_), "=&v"(c_) : "v"(a));               \
        MODEL(T, op, w_, a, c_);                                        \
        if (memcmp(&r_, &w_, 16) || memcmp(&r2_, &w_, 16)) {            \
            printf("FAIL %s by %s %d\n", insn, splat, n);               \
            failures++;                                                 \
        }                                                               \
    } while (0)

#define SPLATS(insn, n, T, op, a)                                       \
    TEST(insn, "vspltisb", n, T, op, a);                                \
    TEST(insn, "vspltish", n, T, op, a);                                \
    TEST(insn, "vspltisw", n, T, op, a)

#define INSNS(n, a)                                                     \
    SPLATS("vrlb", n, uint8_t, ROTL, a);                                \
    SPLATS("vrlh", n, uint16_t, ROTL, a);                               \
    SPLATS("vrlw", n, uint32_t, ROTL, a);                               \
    SPLATS("vrld", n, uint64_t, ROTL, a);                               \
    SPLATS("vslb", n, uint8_t, SHL, a);                                 \
    SPLATS("vslh", n, uint16_t, SHL, a);                                \
    SPLATS("vslw", n, uint32_t, SHL, a);                                \
    SPLATS("vsld", n, uint64_t, SHL, a);                                \
    SPLATS("vsrb", n, uint8_t, SHR, a);                                 \
    SPLATS("vsrh", n, uint16_t, SHR, a);                                \
    SPLATS("vsrw", n, uint32_t, SHR, a);                                \
    SPLATS("vsrd", n, uint64_t, SHR, a);                                \
    SPLATS("vsrab", n, uint8_t, SAR, a);                                \
    SPLATS("vsrah", n, uint16_t, SAR, a);                               \
    SPLATS("vsraw", n, uint32_t, SAR, a);                               \
    SPLATS("vsrad", n, uint64_t, SAR, a)

/* To another register, which leaves the input alone, and in place. */
#define GPR(insn, n, bits, x) do {                                      \
        uint64_t x_ = x, r_, s_ = x,                                    \
            w_ = shift(ROTL, bits, bits == 32 ? (uint32_t)x : x, n);    \
        asm(insn " %0,%1," #n "\n\t"                                    \
            insn " %2,%2," #n : "=&r"(r_), "+r"(x_), "+r"(s_));         \
        if (r_ != w_ || s_ != w_ || x_ != x) {                          \
            printf("FAIL %s %d of %llx\n", insn, n,                     \
                   (unsigned long long)x);                              \
            failures++;                                                 \
        }                                                               \
    } while (0)

#define GPRS(n, x)                                                      \
    GPR("rotlwi", n, 32, x);                                            \
    GPR("rotldi", n, 64, x)

/* The CR0 update uses 2, 4 and 8, which may then be in host registers. */
#define AFTER_CR0(insn, n, bits, x, y) do {                             \
        uint64_t s_, r_, cr_, sum_ = (x) + (y),                         \
            w_ = shift(ROTL, bits, bits == 32 ? (uint32_t)sum_ : sum_, n); \
        asm("add. %0,%3,%4\n\t"                                         \
            insn " %1,%0," #n "\n\t"                                    \
            "mfcr %2"                                                   \
            : "=&r"(s_), "=&r"(r_), "=&r"(cr_)                          \
            : "r"(x), "r"(y) : "cr0");                                  \
        if (s_ != sum_ || r_ != w_) {                                   \
            printf("FAIL %s %d after add.\n", insn, n);                 \
            failures++;                                                 \
        }                                                               \
    } while (0)

int main(void)
{
    uint64_t x = 0x8123456789abcdefull;

    for (int i = 0; i < 200; i++) {
        uint64_t d[2];
        vec a;

        for (int j = 0; j < 2; j++) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            d[j] = x;
        }
        memcpy(&a, d, 16);

        INSNS(-16, a); INSNS(-15, a); INSNS(-9, a); INSNS(-8, a);
        INSNS(-7, a); INSNS(-1, a); INSNS(0, a); INSNS(1, a);
        INSNS(2, a); INSNS(7, a); INSNS(8, a); INSNS(9, a); INSNS(15, a);

        GPRS(0, x); GPRS(1, x); GPRS(2, x); GPRS(7, x); GPRS(8, x);
        GPRS(15, x); GPRS(16, x); GPRS(17, x); GPRS(24, x); GPRS(30, x);
        GPRS(31, x);
        GPR("rotldi", 32, 64, x); GPR("rotldi", 33, 64, x);
        GPR("rotldi", 48, 64, x); GPR("rotldi", 56, 64, x);
        GPR("rotldi", 63, 64, x);

        AFTER_CR0("rotlwi", 2, 32, x, d[0]);
        AFTER_CR0("rotlwi", 4, 32, x, d[0]);
        AFTER_CR0("rotlwi", 8, 32, x, d[0]);
        AFTER_CR0("rotldi", 2, 64, x, d[0]);
        AFTER_CR0("rotldi", 4, 64, x, d[0]);
        AFTER_CR0("rotldi", 8, 64, x, d[0]);
    }
    puts(failures ? "FAILED" : "PASS");
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
