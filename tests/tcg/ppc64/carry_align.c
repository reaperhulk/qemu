/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * XER[CA] at a fault.  The translator may leave the carry in the host's
 * carry flag if the next insns overwrite it, and take it from there when a
 * load or store in between faults.
 */
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <ucontext.h>

static sigjmp_buf jb;
static unsigned long xer;
static int sig, errors;

static void handler(int s, siginfo_t *si, void *uc_)
{
    ucontext_t *uc = uc_;

    sig = s;
    xer = uc->uc_mcontext.gp_regs[PT_XER];
    siglongjmp(jb, 1);
}

/* CA is set if a + b carries.  The last addc would make it the opposite. */
#define FAULT(a, b, insn, addr, want_sig) do {                             \
        unsigned long a_ = (a), b_ = (b), sum_, t_;                        \
        int want = a_ + b_ < a_;                                           \
        if (!sigsetjmp(jb, 1)) {                                           \
            asm volatile("addc %0, %2, %3\n\t" insn "\n\t"                 \
                         "addc %1, %5, %5\n\t"                             \
                         : "=&r"(sum_), "=&r"(t_)                          \
                         : "r"(a_), "r"(b_), "b"(addr),                    \
                           "r"(want ? 0UL : -1UL)                          \
                         : "r9", "r10", "r11", "cr0", "xer", "memory");    \
            printf("%s: no fault\n", insn);                                \
            errors++;                                                      \
        } else if (sig != want_sig || ((xer >> 29) & 1) != want) {         \
            printf("%s: signal %d, CA %d, not %d and %d\n", insn, sig,     \
                   (int)(xer >> 29) & 1, want_sig, want);                  \
            errors++;                                                      \
        }                                                                  \
    } while (0)

#define BOTH(insn, addr, want_sig) do {                                    \
        FAULT(-1UL, 2, insn, addr, want_sig);                              \
        FAULT(1, 2, insn, addr, want_sig);                                 \
    } while (0)

int main(void)
{
    struct sigaction sa = { .sa_sigaction = handler, .sa_flags = SA_SIGINFO };
    char *p = mmap(NULL, 0x20000, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (p == MAP_FAILED || mprotect(p + 0x10000, 0x10000, PROT_NONE)) {
        return 1;
    }
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);

    for (int i = 0; i < 3; i++) {
        BOTH("ld 9, 0(%4)", p + 0x10000, SIGSEGV);
        BOTH("std 9, 8(%4)", p + 0x10000, SIGSEGV);
        BOTH("ldarx 9, 0, %4", p + 0x10000, SIGSEGV);
        BOTH("ldarx 9, 0, %4", p + 4, SIGBUS);
        BOTH("lwarx 9, 0, %4", p + 2, SIGBUS);
        BOTH("lqarx 10, 0, %4", p + 8, SIGBUS);
        BOTH("ld 9, 0(%4)\n\tldarx 9, 0, %4", p + 4, SIGBUS);
    }
    return errors != 0;
}
