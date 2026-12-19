/*
 * Chains of add-with-carry with other insns in between, against a C model.
 * The insns in between must not change the carry, and the carry must be right
 * in the signal context when one of them faults.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <ucontext.h>

#define XER_CA    (1ull << 29)
#define PT_XER    37

typedef unsigned __int128 u128;

typedef struct {
    uint64_t r[3], t[2], xer;
} Out;

static uint64_t mem[4];
static volatile uint64_t sig_xer;
static volatile int nsig;

static void segv_handler(int sig, siginfo_t *si, void *vuc)
{
    ucontext_t *uc = vuc;

    nsig++;
    sig_xer = uc->uc_mcontext.gp_regs[PT_XER];
    uc->uc_mcontext.gp_regs[32] += 4;
}

/* Each sets T to a function of u and v, with scratch memory at m. */
#define FILLERS(F)                                                        \
    F(nop,     "nop",                           0)                        \
    F(mr,      "mr %[T], %[u]",                 u)                        \
    F(li0,     "li %[T], 0",                    0)                        \
    F(mulld,   "mulld %[T], %[u], %[v]",        u * v)                    \
    F(mulldx,  "mulld %[T], %[v], %[v]",        v * v)                    \
    F(mulli,   "mulli %[T], %[u], -77",         u * -77ull)               \
    F(mullw,   "mullw %[T], %[u], %[v]",                                  \
      (int64_t)(int32_t)u * (int32_t)v)                                   \
    F(mulhwu,  "mulhwu %[T], %[u], %[v]; clrldi %[T], %[T], 32",          \
      ((uint64_t)(uint32_t)u * (uint32_t)v) >> 32)                        \
    F(mulhdu,  "mulhdu %[T], %[u], %[v]",       ((u128)u * v) >> 64)      \
    F(mulhd,   "mulhd %[T], %[u], %[v]",                                  \
      ((__int128)(int64_t)u * (int64_t)v) >> 64)                          \
    F(mulboth, "mulld %[T], %[u], %[v]; mulhdu %[T], %[T], %[v]",         \
      ((u128)(u * v) * v) >> 64)                                          \
    F(add,     "add %[T], %[u], %[v]",          u + v)                    \
    F(addself, "mr %[T], %[u]; add %[T], %[T], %[v]; add %[T], %[v], %[T]", \
      u + v + v)                                                          \
    F(addi,    "mr %[T], %[u]; addi %[T], %[T], -1", u - 1)               \
    F(addis,   "mr %[T], %[u]; addis %[T], %[T], 0x7fff", u + 0x7fff0000) \
    F(subf,    "subf %[T], %[u], %[v]",         v - u)                    \
    F(neg,     "neg %[T], %[u]",                -u)                       \
    F(not,     "not %[T], %[u]",                ~u)                       \
    F(and,     "and %[T], %[u], %[v]",          u & v)                    \
    F(xor,     "xor %[T], %[u], %[v]",          u ^ v)                    \
    F(sldi,    "sldi %[T], %[u], 5",            u << 5)                   \
    F(srd,     "srd %[T], %[u], %[v]",                                    \
      v & 64 ? 0 : u >> (v & 63))                                         \
    F(extsw,   "extsw %[T], %[u]",              (int64_t)(int32_t)u)      \
    F(cmp,     "cmpld %[u], %[v]; mfcr %[T]; rlwinm %[T], %[T], 2, 31, 31", \
      u > v)                                                              \
    F(addic,   "mfxer %[T]; addic %[T], %[T], 0; mtxer %[T]; li %[T], 3", 3) \
    F(cntlzd,  "cntlzd %[T], %[u]",             u ? __builtin_clzll(u) : 64) \
    F(ld,      "ld %[T], 8(%[m])",              0x8899aabbccddeeffull)    \
    F(lwa,     "lwa %[T], 12(%[m])",            0xffffffff8899aabbull)    \
    F(lwz,     "lwz %[T], 8(%[m])",             0xccddeeffull)            \
    F(lha,     "lha %[T], 8(%[m])",             0xffffffffffffeeffull)    \
    F(lbz,     "lbz %[T], 9(%[m])",             0xeeull)                  \
    F(ldbrx,   "addi %[T], %[m], 8; ldbrx %[T], 0, %[T]",                 \
      0xffeeddccbbaa9988ull)                                              \
    F(lwbrx,   "addi %[T], %[m], 8; lwbrx %[T], 0, %[T]", 0xffeeddccull)  \
    F(lhbrx,   "addi %[T], %[m], 8; lhbrx %[T], 0, %[T]", 0xffeeull)      \
    F(std,     "std %[u], 16(%[m]); ld %[T], 16(%[m])", u)                \
    F(stb,     "std %[u], 16(%[m]); stb %[v], 16(%[m]); ld %[T], 16(%[m])", \
      (u & ~0xffull) | (v & 0xff))                                        \
    F(sthbrx,  "addi %[T], %[m], 16; std %[u], 16(%[m]);"                 \
               "sthbrx %[v], 0, %[T]; ld %[T], 16(%[m])",                 \
      (u & ~0xffffull) | __builtin_bswap16(v))                            \
    F(fault,   "li %[T], 0; ld %[T], 8(%[T])",  0)

#define DEF(NAME, INSN, MODEL)                                          \
static uint64_t model_##NAME(uint64_t u, uint64_t v)                    \
{                                                                       \
    return MODEL;                                                       \
}                                                                       \
static Out do_##NAME(uint64_t a, uint64_t b, uint64_t u, uint64_t v,    \
                     uint64_t xer)                                      \
{                                                                       \
    Out o = { };                                                        \
    uint64_t T;                                                         \
    asm volatile("li %[t0], 0\n\tli %[T], 0\n\t"                        \
                 "mtxer %[xer]\n\t"                                     \
                 "adde %[r0], %[a], %[b]\n\t"                           \
                 INSN "\n\t"                                            \
                 "adde %[r1], %[b], %[u]\n\t"                           \
                 "mr %[t0], %[T]\n\t"                                   \
                 INSN "\n\t"                                            \
                 "subfe %[r2], %[a], %[v]\n\t"                          \
                 INSN "\n\t"                                            \
                 "mfxer %[x]\n\t"                                       \
                 : [r0] "=&r"(o.r[0]), [r1] "=&r"(o.r[1]),              \
                   [r2] "=&r"(o.r[2]), [t0] "=&r"(o.t[0]),              \
                   [T] "=&b"(T), [x] "=&r"(o.xer)                       \
                 : [a] "r"(a), [b] "r"(b), [u] "r"(u), [v] "r"(v),      \
                   [xer] "r"(xer), [m] "b"(mem)                         \
                 : "cr0", "xer", "memory");                             \
    o.t[1] = T;                                                         \
    return o;                                                           \
}
FILLERS(DEF)

static uint64_t adc(uint64_t x, uint64_t y, int *c)
{
    u128 r = (u128)x + y + *c;

    *c = r >> 64;
    return r;
}

static int check(const char *name, Out o, uint64_t t,
                 uint64_t a, uint64_t b, uint64_t u, uint64_t v, int c0)
{
    int c = c0, bad;
    uint64_t r0 = adc(a, b, &c);
    uint64_t r1 = adc(b, u, &c);
    uint64_t r2 = adc(~a, v, &c);

    bad = o.r[0] != r0 || o.r[1] != r1 || o.r[2] != r2 ||
          o.t[0] != t || o.t[1] != t || !!(o.xer & XER_CA) != c;
    if (nsig) {
        bad |= nsig != 3 || !!(sig_xer & XER_CA) != c;
        nsig = 0;
    }
    if (bad) {
        printf("FAIL: %s a=%llx b=%llx u=%llx v=%llx c=%d: "
               "%llx %llx %llx t %llx %llx xer %llx sig %llx, "
               "want %llx %llx %llx t %llx ca %d\n", name,
               (long long)a, (long long)b, (long long)u, (long long)v, c0,
               (long long)o.r[0], (long long)o.r[1], (long long)o.r[2],
               (long long)o.t[0], (long long)o.t[1], (long long)o.xer,
               (long long)sig_xer, (long long)r0, (long long)r1,
               (long long)r2, (long long)t, c);
    }
    return bad;
}

static int test(uint64_t a, uint64_t b, uint64_t u, uint64_t v)
{
    int bad = 0;

    for (int c = 0; c < 2; c++) {
#define RUN(NAME, INSN, MODEL)                                          \
        mem[1] = 0x8899aabbccddeeffull;                                 \
        bad |= check(#NAME, do_##NAME(a, b, u, v, c ? XER_CA : 0),      \
                     model_##NAME(u, v), a, b, u, v, c);
        FILLERS(RUN)
    }
    return bad;
}

/*
 * Known zeros as operands, so that the host has 0 in a register when the flag
 * is made.  Each subfe of equal operands leaves the carry as it was.
 */
static int test_zero(uint64_t a, uint64_t b)
{
    uint64_t r0, r1, r2, r3, z, xer;
    int c = 0, bad;

    asm volatile("li %[z], 0\n\t"
                 "addc %[r0], %[a], %[b]\n\t"
                 "std %[z], 16(%[m])\n\t"
                 "subfe %[r1], %[z], %[z]\n\t"
                 "std %[z], 24(%[m])\n\t"
                 "subfe %[r2], %[z], %[z]\n\t"
                 "std %[z], 16(%[m])\n\t"
                 "adde %[r3], %[a], %[z]\n\t"
                 "mfxer %[xer]\n\t"
                 : [r0] "=&r"(r0), [r1] "=&r"(r1), [r2] "=&r"(r2),
                   [r3] "=&r"(r3), [z] "=&r"(z), [xer] "=&r"(xer)
                 : [a] "r"(a), [b] "r"(b), [m] "b"(mem)
                 : "xer", "memory");
    bad = r0 != adc(a, b, &c) || r1 != c - 1ull || r2 != c - 1ull;
    bad |= r3 != adc(a, 0, &c) || !!(xer & XER_CA) != c;
    if (bad) {
        printf("FAIL: zero a=%llx b=%llx: %llx %llx %llx %llx %llx\n",
               (long long)a, (long long)b, (long long)r0, (long long)r1,
               (long long)r2, (long long)r3, (long long)xer);
    }
    return bad;
}

int main(void)
{
    static const uint64_t edge[] = {
        0, 1, 0x7fffffff, 0xffffffff, 0x8000000000000000ull, -2ull, -1ull,
    };
    const int n = sizeof(edge) / sizeof(edge[0]);
    struct sigaction sa = {
        .sa_sigaction = segv_handler, .sa_flags = SA_SIGINFO
    };
    uint64_t x = 88172645463325252ull;
    int bad = 0;

    sigaction(SIGSEGV, &sa, NULL);
    for (int i = 0; i < n * n * n * n; i++) {
        bad |= test(edge[i % n], edge[i / n % n], edge[i / n / n % n],
                    edge[i / n / n / n]);
    }
    for (int i = 0; i < 2000; i++) {
        uint64_t v[4];

        for (int j = 0; j < 4; j++) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            v[j] = x;
        }
        bad |= test(v[0], v[1], v[2], v[3]);
        bad |= test_zero(v[0], v[1]);
        bad |= test(v[0], ~v[0], v[0], v[0]);
    }
    return bad ? EXIT_FAILURE : EXIT_SUCCESS;
}
