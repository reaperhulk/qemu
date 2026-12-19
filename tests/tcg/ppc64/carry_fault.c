/*
 * CA, CA32 and the GPRs must be right in the signal frame of a load or store
 * that faults in the middle of a carry chain, and the chain must go on with
 * the right carry after the handler returns.  Each step of the chain is
 * followed by one kind of access, and the access at step K is the one that
 * faults, for each K.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

#define N         6
#define PT_NIP    32
#define PT_XER    37
#define XER_CA    (1ull << 29)
#define XER_CA32  (1ull << 18)
#define XER_BITS  (XER_CA | XER_CA32)

typedef struct {
    uint64_t a[N], b[N];         /* inputs */
    uint64_t res[N], xer;        /* outputs */
    void *ptr[N];
} Args;

/* What the handler saw.  Changed by the signal handler. */
static volatile int faults;
static volatile uint64_t seen_xer, seen_reg[N];

static void handler(int sig, siginfo_t *si, void *vuc)
{
    ucontext_t *uc = vuc;

    seen_xer = uc->uc_mcontext.gp_regs[PT_XER];
    for (int i = 0; i < N; i++) {
        seen_reg[i] = uc->uc_mcontext.gp_regs[14 + i];
    }
    faults++;
    uc->uc_mcontext.gp_regs[PT_NIP] += 4;
}

/* r14-r19: a, then results; r20-r25: b; r26-r31: pointers */
#define STEP(INSN, D, B, P, ACCESS)                                     \
    INSN " " #D "," #D "," #B "\n\t"                                    \
    ACCESS(P)

#define LD(P)     "ld 9, 0(" #P ")\n\t"
#define LWZ(P)    "lwz 9, 0(" #P ")\n\t"
#define LBZ(P)    "lbz 9, 0(" #P ")\n\t"
#define STD(P)    "std 10, 0(" #P ")\n\t"
#define STB(P)    "stb 10, 0(" #P ")\n\t"
#define LDBRX(P)  "ldbrx 9, 0, " #P "\n\t"
#define LXVD2X(P) "lxvd2x 0, 0, " #P "\n\t"
#define STVX(P)   "stvx 0, 0, " #P "\n\t"
#define LDARX(P)  "ldarx 9, 0, " #P "\n\t"
#define TWO(P)    "ld 9, 0(" #P ")\n\tstd 10, 0(" #P ")\n\t"
#define MUL(P)    "mulld 9, 10, 10\n\tld 9, 0(" #P ")\n\t"
#define XOR(P)    "xor 9, 10, 10\n\tld 9, 0(" #P ")\n\t"
#define COPY(P)   "mr 11, 10\n\taddi 11, 11, 1\n\tld 9, 0(" #P ")\n\t"


#define DEF(NAME, FIRST, NEXT, ACCESS)                                  \
static void __attribute__((noinline)) run_##NAME(Args *p)               \
{                                                                       \
    register Args *args asm("r8") = p;                                  \
    asm volatile(                                                       \
        "ld 14, 0(8)\n\tld 15, 8(8)\n\tld 16, 16(8)\n\t"                \
        "ld 17, 24(8)\n\tld 18, 32(8)\n\tld 19, 40(8)\n\t"              \
        "ld 20, 48(8)\n\tld 21, 56(8)\n\tld 22, 64(8)\n\t"              \
        "ld 23, 72(8)\n\tld 24, 80(8)\n\tld 25, 88(8)\n\t"              \
        "ld 26, 152(8)\n\tld 27, 160(8)\n\tld 28, 168(8)\n\t"           \
        "ld 29, 176(8)\n\tld 0, 184(8)\n\tld 12, 192(8)\n\t"            \
        "li 10, 7\n\tmr 7, 0\n\t"                                       \
        "b 1f\n1:\n\t"                  /* a new TB */                  \
        STEP(FIRST, 14, 20, 26, ACCESS)                                 \
        STEP(NEXT, 15, 21, 27, ACCESS)                                  \
        STEP(NEXT, 16, 22, 28, ACCESS)                                  \
        STEP(NEXT, 17, 23, 29, ACCESS)                                  \
        STEP(NEXT, 18, 24, 7, ACCESS)                                   \
        STEP(NEXT, 19, 25, 12, ACCESS)                                  \
        "mfxer 9\n\tstd 9, 144(8)\n\t"                                  \
        "std 14, 96(8)\n\tstd 15, 104(8)\n\tstd 16, 112(8)\n\t"         \
        "std 17, 120(8)\n\tstd 18, 128(8)\n\tstd 19, 136(8)\n\t"        \
        : : "b"(args)                                                   \
        : "r0", "r7", "r9", "r10", "r11", "r12", "r14", "r15", "r16",   \
          "r17", "r18", "r19", "r20", "r21", "r22", "r23", "r24",       \
          "r25", "r26", "r27", "r28", "r29", "cr0", "xer", "fr0", "v0", \
          "memory");                                                    \
}

#define ACCESSES(F) \
    F(LD) F(LWZ) F(LBZ) F(STD) F(STB) F(LDBRX) F(LXVD2X) F(STVX) F(LDARX) \
    F(TWO) F(MUL) F(XOR) F(COPY)

/* subfe D,D,B is ~D + B + CA */
#define DEFS(A)                                                         \
    DEF(add_##A, "addc", "adde", A)                                     \
    DEF(sub_##A, "subfc", "subfe", A)
ACCESSES(DEFS)

static const struct {
    const char *name;
    void (*run)(Args *);
    int sub, per_step;
} tests[] = {
#define ENTRY(A)                                                        \
    { "add " #A, run_add_##A, 0, sizeof(#A) == 4 && #A[0] == 'T' ? 2 : 1 }, \
    { "sub " #A, run_sub_##A, 1, sizeof(#A) == 4 && #A[0] == 'T' ? 2 : 1 },
    ACCESSES(ENTRY)
};

static uint64_t rnd(void)
{
    static uint64_t x = 88172645463325252ull;

    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    switch (x >> 60) {
    case 0 ... 3:
        return -1ull;
    case 4 ... 5:
        return 0;
    case 6:
        return 0xffffffffull;
    case 7:
        return 0xffffffff00000000ull;
    default:
        return x;
    }
}

int main(void)
{
    static uint64_t good[2] __attribute__((aligned(16)));
    struct sigaction sa = { .sa_sigaction = handler, .sa_flags = SA_SIGINFO };
    void *bad = mmap(NULL, 65536, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS,
                     -1, 0);
    int fail = 0;

    sigaction(SIGSEGV, &sa, NULL);
    for (int t = 0; t < sizeof(tests) / sizeof(tests[0]); t++) {
        for (int n = 0; n < 60 * (N + 1); n++) {
            int at = n % (N + 1);     /* N: no fault */
            uint64_t want[N], xer[N], reg[N];
            Args p;
            int c = tests[t].sub;

            for (int i = 0; i < N; i++) {
                uint64_t x;

                p.a[i] = rnd();
                p.b[i] = rnd();
                p.ptr[i] = i == at ? bad : good;
                x = tests[t].sub ? ~p.a[i] : p.a[i];
                want[i] = x + p.b[i] + c;
                xer[i] = ((uint64_t)(uint32_t)x + (uint32_t)p.b[i] + c) >> 32
                         ? XER_CA32 : 0;
                c = ((unsigned __int128)x + p.b[i] + c) >> 64;
                xer[i] |= c ? XER_CA : 0;
            }
            for (int i = 0; i < N; i++) {
                reg[i] = i <= at ? want[i] : p.a[i];
            }
            faults = 0;
            tests[t].run(&p);
            if (faults != (at < N ? tests[t].per_step : 0)) {
                printf("%s at %d: %d faults\n", tests[t].name, at, faults);
                fail = 1;
            }
            if (at < N) {
                if ((seen_xer & XER_BITS) != xer[at]) {
                    printf("%s at %d: xer %llx in the handler, not %llx\n",
                           tests[t].name, at, (long long)seen_xer & XER_BITS,
                           (long long)xer[at]);
                    fail = 1;
                }
                for (int i = 0; i < N; i++) {
                    if (seen_reg[i] != reg[i]) {
                        printf("%s at %d: r%d wrong in the handler\n",
                               tests[t].name, at, 14 + i);
                        fail = 1;
                    }
                }
            }
            if (memcmp(p.res, want, sizeof(want)) ||
                (p.xer & XER_BITS) != xer[N - 1]) {
                printf("%s at %d: wrong result\n", tests[t].name, at);
                fail = 1;
            }
        }
    }
    printf("%s\n", fail ? "FAIL" : "PASS");
    return fail ? EXIT_FAILURE : EXIT_SUCCESS;
}
