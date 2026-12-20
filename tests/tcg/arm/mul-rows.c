/*
 * Test the inner loop of a Montgomery multiplication that does two rows of
 * both products at once, for which there is a special translation.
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

/* U: t in r0, a in ip, m in r4, n in lr, x in r6, y in r3 */
#define UMAAL0(C, M)  "umaal r6, " C ", r3, " M "\n"
#define UMAAL1(C, M)  "umaal r6, " C ", " M ", r3\n"
#define ROW(U, H, L, T)                                         \
    "ldr r6, [r0, #" H "]\n"                                    \
    "ldr r3, [ip, #" H "]\n" U("r7", "r1")                      \
    "ldr r3, [r4, #" H "]\n" U("r8", "r2")                      \
    "ldr r3, [ip, #" L "]\n" U("r5", "r9")                      \
    "ldr r3, [r4, #" L "]\n" U("r11", "r10")                    \
    "str r6, [r0, #" T "]\n"
#define LOOP(NAME, MODE, NOP, U, LABEL)                         \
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
        ROW(U, "8", "4", "0") ROW(U, "12", "8", "4")            \
        "add r0, r0, #8\n"                                      \
        "add ip, ip, #8\n"                                      \
        "add r4, r4, #8\n"                                      \
        "subs lr, lr, #2\n"                                     \
        "bne " LABEL "\n"                                       \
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

/* A branch to a global label is always 32 bits wide in T32. */
LOOP("fast0", ".arm", "", UMAAL0, "1b");
LOOP("fast1", ".arm", "", UMAAL1, "fast1_loop");
LOOP("slow", ".arm", "nop\n", UMAAL0, "1b");
LOOP("fast0t", ".thumb", "", UMAAL0, "1b");
LOOP("fast1t", ".thumb", "", UMAAL1, "fast1t_loop");
LOOP("slowt", ".thumb", "nop\n", UMAAL0, "1b");

typedef void Fn(State *);
Fn fast0, fast1, slow, fast0t, fast1t, slowt;
extern char fast0_loop[], fast1_loop[], slow_loop[];
extern char fast0t_loop[], fast1t_loop[], slowt_loop[];

static const struct {
    Fn *fn;
    char *loop;
} fast[4] = {
    { fast0, fast0_loop }, { fast1, fast1_loop },
    { fast0t, fast0t_loop }, { fast1t, fast1t_loop },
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
    uint8_t *mem = mmap(NULL, 5 * page, PROT_READ | PROT_WRITE,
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
        static const int ptrs[3] = { 0, 12, 4 };

        for (int j = 0; j < 14; j++) {
            a.r[j] = value();
        }
        for (int j = 0; j < 3; j++) {
            uint32_t ofs = near ? base + rnd() % near : rnd() % (3 * page);

            a.r[ptrs[j]] = (uintptr_t)p + (ofs & (rnd() % 16 ? -4 : -1));
        }
        if (rnd() % 4 == 0) {
            a.r[12] = a.r[4];
        }
        a.cpsr = rnd() & 0xf8000000;
        a.r[13] = rnd() % 8 ? 2 + rnd() % 64 * 2 : rnd() % 4096;
        b = a;

        run(fast[i % 4].fn, fast[i % 4].loop, &a);
        memcpy(result, p, 2 * page);
        memcpy(p, init, 2 * page);
        if (i & 2) {
            run(slowt, slowt_loop, &b);
        } else {
            run(slow, slow_loop, &b);
        }
        if (b.addr) {
            b.pc -= i & 2 ? 2 : 4;  /* the nop */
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
