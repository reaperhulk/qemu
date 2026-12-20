/*
 * Test a loop that adds a multiple of one number to another with UMAAL, for
 * which there is a special translation.
 *
 * The same loop with a nop does not get that, and must do the same in all
 * cases: buffers that overlap, accesses that fault, and interrupting signals.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

typedef struct {
    uint32_t r[14];             /* r0 - r12, lr */
    uint32_t cpsr, pc, addr;
} State;

/* t in r0, p in P, end in E, m in r5, c in r6, x in r7, y in r4 */
#define STEP(P, O)                                              \
    "ldr r4, [" P ", #" O "]\n"                                 \
    "ldr r7, [r0, #" O "]\n"                                    \
    "umaal r7, r6, r4, r5\n"                                    \
    "str r7, [r0, #" O "]\n"
#define LOOP(NAME, MODE, NOP, P, CMP, E)                        \
    asm(".text\n.syntax unified\n" MODE "\n.balign 64\n"        \
        ".globl " NAME "\n"                                     \
        ".type " NAME ", %function\n"                           \
        NAME ":\n"                                              \
        "push {r4-r11, lr}\n"                                   \
        "push {r0}\n"                                           \
        "ldr r1, [r0, #56]\n"                                   \
        "msr cpsr_f, r1\n"                                      \
        "ldm r0, {r0-r12, lr}\n"                                \
        "b " NAME "_loop\n"     /* start a TB, with any flags */ \
        ".globl " NAME "_loop\n"                                \
        NAME "_loop:\n1:\n" NOP                                 \
        STEP(P, "0") STEP(P, "4")                               \
        "add r0, r0, #8\n"                                      \
        "add " P ", " P ", #8\n"                                \
        CMP " " P ", " E "\n"                                   \
        "bne 1b\n"                                              \
        "push {r0}\n"                                           \
        "ldr r0, [sp, #4]\n"                                    \
        "add r0, r0, #4\n"                                      \
        "stm r0, {r1-r12, lr}\n"                                \
        "pop {r1}\n"                                            \
        "str r1, [r0, #-4]\n"                                   \
        "mrs r1, cpsr\n"                                        \
        "str r1, [r0, #52]\n"                                   \
        "pop {r0}\n"                                            \
        "pop {r4-r11, pc}\n"                                    \
        COMPILER_MODE)

#ifdef __thumb__
#define COMPILER_MODE  ".thumb\n"
#else
#define COMPILER_MODE  ".arm\n"
#endif

/* The encoding of CMN in T32 is that of CMP with one other bit. */
#define LOOPS(N, P, E)                                          \
    LOOP("fasta" N, ".arm", "", P, "cmp", E);                   \
    LOOP("slowa" N, ".arm", "nop\n", P, "cmp", E);              \
    LOOP("fastt" N, ".thumb", "", P, "cmp", E);                 \
    LOOP("slowt" N, ".thumb", "nop\n", P, "cmp", E)
LOOPS("0", "r1", "r2");
LOOPS("1", "r8", "r9");
LOOPS("2", "r1", "r9");
LOOP("fastt3", ".thumb", "", "r1", "cmn", "r2");
LOOP("slowt3", ".thumb", "nop\n", "r1", "cmn", "r2");

typedef void Fn(State *);

#define DECL(N)  extern Fn N; extern char N##_loop[]
DECL(fasta0); DECL(slowa0); DECL(fastt0); DECL(slowt0);
DECL(fasta1); DECL(slowa1); DECL(fastt1); DECL(slowt1);
DECL(fasta2); DECL(slowa2); DECL(fastt2); DECL(slowt2);
DECL(fastt3); DECL(slowt3);

static const struct {
    Fn *fn[2];
    char *loop[2];
    int nop, p, end;
} loops[7] = {
#define L(F, S, NOP, P, E)  { { F, S }, { F##_loop, S##_loop }, NOP, P, E }
    L(fasta0, slowa0, 4, 1, 2), L(fastt0, slowt0, 2, 1, 2),
    L(fasta1, slowa1, 4, 8, 9), L(fastt1, slowt1, 2, 8, 9),
    L(fasta2, slowa2, 4, 1, 9), L(fastt2, slowt2, 2, 1, 9),
    L(fastt3, slowt3, 2, 1, 2),
};

static State *cur;
static uint32_t cur_loop;
static sigjmp_buf env;
static volatile unsigned ticks;

static void fault(int sig, siginfo_t *info, void *puc)
{
    mcontext_t *mc = &((ucontext_t *)puc)->uc_mcontext;

    memcpy(cur->r, &mc->arm_r0, 13 * 4);
    cur->r[13] = mc->arm_lr;
    cur->cpsr = mc->arm_cpsr;
    cur->pc = mc->arm_pc - cur_loop;
    cur->addr = (uintptr_t)info->si_addr;
    siglongjmp(env, 1);
}

static void tick(int sig)
{
    ticks++;
}

static void run(Fn *fn, void *loop, State *s)
{
    cur = s;
    cur_loop = (uintptr_t)loop;
    s->pc = s->addr = 0;
    if (!sigsetjmp(env, 1)) {
        fn(s);
    }
    s->cpsr &= 0xf8000000;
}

static uint32_t rnd(void)
{
    static uint64_t x = 88172645463325252ull;

    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return x >> 16;
}

static uint32_t value(void)
{
    switch (rnd() % 4) {
    case 0:
        return -1u;
    case 1:
        return rnd() % 2 - rnd() % 2;
    default:
        return rnd();
    }
}

int main(void)
{
    uint32_t page = getpagesize();
    /* No access, 2 * read and write, read only, no access. */
    /* If possible in the middle, so that comparing pointers can overflow. */
    uint8_t *mem = mmap((void *)(0x80000000u - 2 * page), 5 * page,
                        PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint8_t *init = malloc(2 * page), *result = malloc(2 * page);
    struct sigaction sa = { .sa_sigaction = fault, .sa_flags = SA_SIGINFO };
    struct sigaction st = { .sa_handler = tick, .sa_flags = SA_RESTART };
    struct itimerval it = { { 0, 500 }, { 0, 500 } };
    unsigned faults = 0, whole = 0;

    if (mem == MAP_FAILED || !init || !result) {
        return 1;
    }
    for (uint32_t i = 0; i < 5 * page; i += 4) {
        *(uint32_t *)(mem + i) = value();
    }
    memcpy(init, mem + page, 2 * page);
    mprotect(mem, page, PROT_NONE);
    mprotect(mem + 3 * page, page, PROT_READ);
    mprotect(mem + 4 * page, page, PROT_NONE);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGALRM, &st, NULL);
    setitimer(ITIMER_REAL, &it, NULL);

    for (int i = 0; i < 120000; i++) {
        State a = { }, b;
        uint8_t *p = mem + page;
        uint32_t base = rnd() % (3 * page), near = rnd() % 2 ? 600 : 0;
        const int k = i % 7, ptrs[2] = { 0, loops[k].p };

        for (int j = 0; j < 14; j++) {
            a.r[j] = value();
        }
        for (int j = 0; j < 2; j++) {
            uint32_t ofs = near ? base + rnd() % near : rnd() % (3 * page);

            a.r[ptrs[j]] = (uintptr_t)p + (ofs & (rnd() % 16 ? -4 : -1));
        }
        /* Not always a multiple of 8, or after p: then the loop faults. */
        a.r[loops[k].end] = a.r[loops[k].p] +
            (rnd() % 16 ? 8 + rnd() % 64 * 8 : rnd() % 8192 - 1024);
        if (k == 6) {
            a.r[2] = -a.r[2];
            a.r[10] = a.r[1] + 8 + rnd() % 64 * 8;  /* if taken for CMP */
        }
        a.cpsr = rnd() & 0xf8000000;
        b = a;

        run(loops[k].fn[0], loops[k].loop[0], &a);
        memcpy(result, p, 2 * page);
        memcpy(p, init, 2 * page);
        run(loops[k].fn[1], loops[k].loop[1], &b);
        if (b.addr) {
            b.pc -= loops[k].nop;
            faults++;
        } else {
            whole++;
        }
        if (memcmp(&a, &b, sizeof(a)) || memcmp(result, p, 2 * page)) {
            printf("FAIL: case %d\n", i);
            for (int j = 0; j < 17; j++) {
                printf("%2d %08x %08x\n", j, ((uint32_t *)&a)[j],
                       ((uint32_t *)&b)[j]);
            }
            return 1;
        }
        memcpy(p, init, 2 * page);
    }
    if (!faults || !whole || !ticks) {
        printf("FAIL: %u faults, %u without, %u signals\n",
               faults, whole, ticks);
        return 1;
    }
    return 0;
}
