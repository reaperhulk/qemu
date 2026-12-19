/*
 * CA and CA32 after every instruction that sets the carry, checked against a
 * C model.  Read them with mfxer, with mcrxrx, with both again after a load,
 * and from the signal context.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>

#define XER_CA    (1ull << 29)
#define XER_CA32  (1ull << 18)
#define XER_BITS  (XER_CA | XER_CA32)
#define XER_OV    (1ull << 30)
#define XER_OV32  (1ull << 19)
#define PT_XER    37

typedef struct {
    uint64_t res, xer, xer2;
    uint64_t cr, cr2;
} Out;

static uint64_t mem = 0x5555555555555555ull;
static volatile uint64_t sig_xer;

static void trap_handler(int sig, siginfo_t *si, void *vuc)
{
    ucontext_t *uc = vuc;

    sig_xer = uc->uc_mcontext.gp_regs[PT_XER];
    uc->uc_mcontext.gp_regs[32] += 4;
}

#define DEF(NAME, INSN)                                                 \
static Out do_##NAME(uint64_t a, uint64_t b, uint64_t xer)              \
{                                                                       \
    Out o;                                                              \
    uint64_t r, t;                                                      \
    asm volatile(".machine push\n\t.machine power9\n\t"                 \
                 "mtxer %[xer]\n\t"                                     \
                 INSN "\n\t"                                            \
                 "mfxer %[x1]\n\t"                                      \
                 "mcrxrx 0\n\t"                                         \
                 "mfcr %[c1]\n\t"                                       \
                 /* Again, with a load between the insn and the read. */ \
                 "mtxer %[xer]\n\t"                                     \
                 INSN "\n\t"                                            \
                 "ld %[t], 0(%[mem])\n\t"                               \
                 "mcrxrx 0\n\t"                                         \
                 "mfcr %[c2]\n\t"                                       \
                 "mfxer %[x2]\n\t"                                      \
                 "trap\n\t"                                             \
                 ".machine pop"                                         \
                 : [r] "=&r"(r), [t] "=&r"(t), [x1] "=&r"(o.xer),       \
                   [x2] "=&r"(o.xer2), [c1] "=&r"(o.cr),                \
                   [c2] "=&r"(o.cr2)                                    \
                 : [a] "r"(a), [b] "r"(b), [xer] "r"(xer),              \
                   [mem] "b"(&mem)                                      \
                 : "cr0", "xer", "memory");                             \
    o.res = r;                                                          \
    return o;                                                           \
}

/* x + y + c, as the carry instructions define it */
static uint64_t model_add(uint64_t x, uint64_t y, int c, int *ca, int *ca32)
{
    *ca = ((unsigned __int128)x + y + c) >> 64;
    *ca32 = ((uint64_t)(uint32_t)x + (uint32_t)y + c) >> 32;
    return x + y + c;
}

static uint64_t model_sra(int64_t x, unsigned n, int bits, int *ca, int *ca32)
{
    uint64_t lost = n >= 64 ? -1ull : (1ull << n) - 1;

    if (bits == 32) {
        x = (int32_t)x;
    }
    *ca = *ca32 = x < 0 && (x & lost) != 0;
    return n >= 64 ? x >> 63 : x >> n;
}

#define ADD(X, Y, C)  model_add(X, Y, C, ca, ca32)
#define SRA(N, BITS)  model_sra(a, N, BITS, ca, ca32)

#define INSNS(F)                                                        \
    F(addc,   "addc %[r], %[a], %[b]",    ADD(a, b, 0))                 \
    F(adde,   "adde %[r], %[a], %[b]",    ADD(a, b, c))                 \
    F(addze,  "addze %[r], %[a]",         ADD(a, 0, c))                 \
    F(addme,  "addme %[r], %[a]",         ADD(a, -1ull, c))             \
    F(addic,  "addic %[r], %[a], 0x7fff", ADD(a, 0x7fff, 0))            \
    F(addicm, "addic %[r], %[a], -1",     ADD(a, -1ull, 0))             \
    F(addicr, "addic. %[r], %[a], 1",     ADD(a, 1, 0))                 \
    F(subfc,  "subfc %[r], %[a], %[b]",   ADD(~a, b, 1))                \
    F(subfe,  "subfe %[r], %[a], %[b]",   ADD(~a, b, c))                \
    F(subfes, "subfe %[r], %[a], %[a]",   ADD(~a, a, c))                \
    F(subfze, "subfze %[r], %[a]",        ADD(~a, 0, c))                \
    F(subfme, "subfme %[r], %[a]",        ADD(~a, -1ull, c))            \
    F(subfic, "subfic %[r], %[a], -5",    ADD(~a, -5ull, 1))            \
    F(addeo,  "addeo. %[r], %[a], %[b]",  ADD(a, b, c))                 \
    F(subfeo, "subfeo. %[r], %[a], %[b]", ADD(~a, b, c))                \
    F(sraw,   "sraw %[r], %[a], %[b]",                                  \
      SRA(b & 0x20 ? 64 : b & 0x1f, 32))                                \
    F(srad,   "srad %[r], %[a], %[b]",                                  \
      SRA(b & 0x40 ? 64 : b & 0x3f, 64))                                \
    F(srawi0, "srawi %[r], %[a], 0",      SRA(0, 32))                   \
    F(srawi7, "srawi %[r], %[a], 7",      SRA(7, 32))                   \
    F(sradi0, "sradi %[r], %[a], 0",      SRA(0, 64))                   \
    F(sradi9, "sradi %[r], %[a], 41",     SRA(41, 64))

#define FUNCS(NAME, INSN, MODEL)                                        \
    DEF(NAME, INSN)                                                     \
    static uint64_t model_##NAME(uint64_t a, uint64_t b, int c,         \
                                 int *ca, int *ca32)                    \
    {                                                                   \
        return MODEL;                                                   \
    }
INSNS(FUNCS)

/* mtxer alone: the bits must come back as written. */
DEF(mtxer, "mr %[r], %[a]")

/* The same add, with OV and OV32 in place of CA and CA32. */
DEF(addex, "addex %[r], %[a], %[b], 0")

static int test_addex(uint64_t a, uint64_t b, int c)
{
    int ov, ov32;
    uint64_t res = model_add(a, b, c, &ov, &ov32);
    Out o = do_addex(a, b, c ? XER_OV : 0);
    uint64_t want = (ov ? XER_OV : 0) | (ov32 ? XER_OV32 : 0);
    unsigned crf = ov << 3 | ov32 << 2;

    if (o.res != res || o.xer != want || o.xer2 != want || sig_xer != want ||
        (o.cr >> 28 & 15) != crf || (o.cr2 >> 28 & 15) != crf) {
        printf("FAIL: addex a=%016llx b=%016llx ov=%d: res %016llx "
               "want %016llx, xer %llx %llx %llx want %llx\n",
               (long long)a, (long long)b, c, (long long)o.res,
               (long long)res, (long long)o.xer, (long long)o.xer2,
               (long long)sig_xer, (long long)want);
        return 1;
    }
    return 0;
}

static int check(const char *name, Out o, uint64_t res, int ca, int ca32,
                 uint64_t a, uint64_t b, uint64_t xer)
{
    uint64_t want = (ca ? XER_CA : 0) | (ca32 ? XER_CA32 : 0);
    unsigned crf = ca << 1 | ca32;

    if (o.res != res || (o.xer & XER_BITS) != want ||
        (o.xer2 & XER_BITS) != want || (sig_xer & XER_BITS) != want ||
        (o.cr >> 28 & 3) != crf || (o.cr2 >> 28 & 3) != crf) {
        printf("FAIL: %s a=%016llx b=%016llx xer=%08llx: "
               "res %016llx want %016llx, xer %08llx %08llx %08llx "
               "want %08llx, cr %llx %llx want %x\n", name,
               (long long)a, (long long)b, (long long)xer,
               (long long)o.res, (long long)res, (long long)o.xer,
               (long long)o.xer2, (long long)sig_xer, (long long)want,
               (long long)(o.cr >> 28 & 3), (long long)(o.cr2 >> 28 & 3), crf);
        return 1;
    }
    return 0;
}

static int test(uint64_t a, uint64_t b)
{
    int bad = 0;

    for (int i = 0; i < 4; i++) {
        uint64_t xer = (i & 1 ? XER_CA : 0) | (i & 2 ? XER_CA32 : 0);
        int ca, ca32;
        uint64_t res;

#define RUN(NAME, INSN, MODEL)                                          \
        res = model_##NAME(a, b, i & 1, &ca, &ca32);                    \
        bad |= check(#NAME, do_##NAME(a, b, xer), res, ca, ca32, a, b, xer);
        INSNS(RUN)
        bad |= check("mtxer", do_mtxer(a, b, xer), a, i & 1, i >> 1,
                     a, b, xer);
        bad |= test_addex(a, b, i & 1);
    }
    return bad;
}

int main(void)
{
    static const uint64_t edge[] = {
        0, 1, 2, 5, 0x1f, 0x20, 0x3f, 0x40, 0x7fff,
        0x7fffffff, 0x80000000, 0xffffffff, 0x100000000ull,
        0xfffffffeull, 0x7fffffffffffffffull, 0x8000000000000000ull,
        0xffffffff00000000ull, 0xffffffff7fffffffull,
        0xffffffff80000000ull, 0xfffffffffffffffeull, -1ull,
    };
    const int n = sizeof(edge) / sizeof(edge[0]);
    struct sigaction sa = {
        .sa_sigaction = trap_handler, .sa_flags = SA_SIGINFO
    };
    uint64_t x = 88172645463325252ull;
    int bad = 0;

    sigaction(SIGTRAP, &sa, NULL);
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            bad |= test(edge[i], edge[j]);
        }
    }
    for (int i = 0; i < 200; i++) {
        uint64_t v[2];

        for (int j = 0; j < 2; j++) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            v[j] = x;
        }
        bad |= test(v[0], v[1]);
        bad |= test(v[0], ~v[0]);
    }
    return bad ? EXIT_FAILURE : EXIT_SUCCESS;
}
