/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * GPRs, CR fields, LR and CTR must have their architectural values in the
 * signal frame of a faulting load or store, also when they were modified
 * earlier in the same translation block and are overwritten later in it.
 */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <asm/ptrace.h>

#define STEPS 64

/* Changed by the signal handler. */
static volatile int step, failures;

static void check(const char *name, uint64_t got, uint64_t want)
{
    if (got != want) {
        printf("step %d: %s is %lx, expected %lx\n", step, name,
               (long)got, (long)want);
        failures++;
    }
}

static void handler(int sig, siginfo_t *info, void *puc)
{
    ucontext_t *uc = puc;
    unsigned long *r = uc->uc_mcontext.gp_regs;
    uint64_t j = step;
    /* cmpdi crN, j, 32: LT, GT or EQ */
    uint32_t crf = j < 32 ? 8 : j > 32 ? 4 : 2;

    check("r14", r[14], j);
    check("r15", r[15], j * 3 + 5);
    check("r16", r[16], ~j);
    check("r17", r[17], j << 33);
    check("lr", r[PT_LNK], j * 3 + 5);
    check("ctr", r[PT_CTR], ~j);
    check("cr2", (r[PT_CCR] >> (4 * (7 - 2))) & 0xf, crf);
    check("cr6", (r[PT_CCR] >> (4 * (7 - 6))) & 0xf, crf);
    check("ca", (r[PT_XER] >> 29) & 1, j != 0);
    step++;
    r[PT_NIP] += 4;
}

static void __attribute__((noinline)) run(void *addr)
{
    asm volatile(
        "mflr 18\n"
        ".set n, 0\n"
        ".rept 64\n"
        "li 14, n\n"
        "mulli 15, 14, 3\n"
        "addi 15, 15, 5\n"
        "not 16, 14\n"
        "sldi 17, 14, 33\n"
        "mtlr 15\n"
        "mtctr 16\n"
        "cmpdi 2, 14, 32\n"
        "cmpdi 6, 14, 32\n"
        "addic 19, 14, -1\n"
        ".if (n %% 4) == 0\n ld 14, 0(%0)\n"
        ".elseif (n %% 4) == 1\n stw 15, 0(%0)\n"
        ".elseif (n %% 4) == 2\n lbz 16, 0(%0)\n"
        ".else\n std 17, 0(%0)\n.endif\n"
        /* Overwrite everything, so that the values above are dead. */
        "li 14, 0\n li 15, 0\n li 16, 0\n li 17, 0\n"
        "mtlr 14\n mtctr 14\n"
        "cmpd 2, 14, 14\n cmpd 6, 14, 14\n"
        "addic 19, 14, 0\n"
        ".set n, n + 1\n"
        ".endr\n"
        "mtlr 18\n"
        : : "b"(addr)
        : "r14", "r15", "r16", "r17", "r18", "r19", "lr", "ctr",
          "cr2", "cr6", "xer", "memory");
}

int main(void)
{
    struct sigaction sa = { .sa_sigaction = handler, .sa_flags = SA_SIGINFO };
    void *bad = mmap(NULL, 65536, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS,
                     -1, 0);

    sigaction(SIGSEGV, &sa, NULL);
    run(bad);
    if (step != STEPS) {
        printf("%d steps, expected %d\n", step, STEPS);
        failures++;
    }
    printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
