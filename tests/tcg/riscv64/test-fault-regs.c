/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Every integer register must have its architectural value in the signal
 * frame of a faulting load or store, also one that was modified earlier in
 * the same translation block and is overwritten later in it.
 *
 * Step J of the straight-line code below changes one register, then does a
 * load or store that faults.  The handler runs the same steps on a model,
 * compares all registers, and skips the faulting instruction.
 */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

#define NREG 24
#define STEPS 240

/* The registers changed, in order; t6 holds the faulting address less 24. */
static const uint8_t regno[NREG] = {
    5, 6, 7, 10, 11, 12, 13, 14, 15, 16, 17, 28,
    29, 30, 9, 18, 19, 20, 21, 22, 23, 24, 25, 26,
};

static uint64_t model[NREG];
/* Changed by the signal handler. */
static volatile int step, failures;
static uint64_t seen_addr, bad;

static void model_step(int j)
{
    int d = j % NREG, a = (j + 7) % NREG;

    switch (j % 5) {
    case 0:
        model[d] += model[a];
        break;
    case 1:
        model[d] = j + 1;
        break;
    case 2:
        model[d] = model[a];
        break;
    case 3:
        model[d] ^= model[a];
        break;
    case 4:
        model[d] = (int64_t)(int32_t)(model[d] + model[a]);
        break;
    }
}

static void handler(int sig, siginfo_t *info, void *puc)
{
    ucontext_t *uc = puc;

    seen_addr = (uintptr_t)info->si_addr;
    model_step(step);
    for (int i = 0; i < NREG; i++) {
        uint64_t got = uc->uc_mcontext.__gregs[regno[i]];
        if (got != model[i]) {
            printf("step %d: x%d is %lx, expected %lx\n",
                   step, regno[i], (long)got, (long)model[i]);
            failures++;
        }
    }
    if (seen_addr != bad) {
        printf("step %d: address %lx\n", step, (long)seen_addr);
        failures++;
    }
    step++;
    uc->uc_mcontext.__gregs[REG_PC] += 4;
}

/* One step: \j, changed register, other register. */
#define CODE \
    ".macro one j, d, a\n" \
    ".if ((\\j) %% 5) == 0\n add \\d, \\d, \\a\n" \
    ".elseif ((\\j) %% 5) == 1\n li \\d, \\j + 1\n" \
    ".elseif ((\\j) %% 5) == 2\n mv \\d, \\a\n" \
    ".elseif ((\\j) %% 5) == 3\n xor \\d, \\d, \\a\n" \
    ".else\n addw \\d, \\d, \\a\n.endif\n" \
    ".if ((\\j) %% 7) == 0\n sd \\d, 24(t6)\n" \
    ".elseif ((\\j) %% 7) == 1\n ld \\d, 24(t6)\n" \
    ".elseif ((\\j) %% 7) == 2\n lw \\a, 24(t6)\n" \
    ".elseif ((\\j) %% 7) == 3\n sb \\a, 24(t6)\n" \
    ".elseif ((\\j) %% 7) == 4\n fld ft0, 24(t6)\n" \
    ".elseif ((\\j) %% 7) == 5\n lbu \\d, 24(t6)\n" \
    ".else\n lhu \\a, 24(t6)\n.endif\n" \
    ".endm\n"

static void __attribute__((noinline)) run(uint64_t *regs, uint64_t addr)
{
    register uint64_t *p asm("a0") = regs;
    register uint64_t q asm("t6") = addr;

    asm volatile(
        ".option push\n.option norvc\n"
        CODE
        "addi sp, sp, -16\n"
        "ld t0, 0(a0)\n ld t1, 8(a0)\n ld t2, 16(a0)\n"
        "ld a1, 32(a0)\n ld a2, 40(a0)\n ld a3, 48(a0)\n ld a4, 56(a0)\n"
        "ld a5, 64(a0)\n ld a6, 72(a0)\n ld a7, 80(a0)\n ld t3, 88(a0)\n"
        "ld t4, 96(a0)\n ld t5, 104(a0)\n ld s1, 112(a0)\n ld s2, 120(a0)\n"
        "ld s3, 128(a0)\n ld s4, 136(a0)\n ld s5, 144(a0)\n ld s6, 152(a0)\n"
        "ld s7, 160(a0)\n ld s8, 168(a0)\n ld s9, 176(a0)\n ld s10, 184(a0)\n"
        "ld a0, 24(a0)\n"
        ".set n, 0\n"
        ".rept 10\n"
        "one n+0, t0, a4\n one n+1, t1, a5\n one n+2, t2, a6\n"
        "one n+3, a0, a7\n one n+4, a1, t3\n one n+5, a2, t4\n"
        "one n+6, a3, t5\n one n+7, a4, s1\n one n+8, a5, s2\n"
        "one n+9, a6, s3\n one n+10, a7, s4\n one n+11, t3, s5\n"
        "one n+12, t4, s6\n one n+13, t5, s7\n one n+14, s1, s8\n"
        "one n+15, s2, s9\n one n+16, s3, s10\n one n+17, s4, t0\n"
        "one n+18, s5, t1\n one n+19, s6, t2\n one n+20, s7, a0\n"
        "one n+21, s8, a1\n one n+22, s9, a2\n one n+23, s10, a3\n"
        ".set n, n+24\n"
        ".endr\n"
        "addi sp, sp, 16\n"
        ".purgem one\n"
        ".option pop\n"
        : "+r"(p), "+r"(q) :
        : "t0", "t1", "t2", "a1", "a2", "a3", "a4", "a5", "a6", "a7",
          "t3", "t4", "t5", "s1", "s2", "s3", "s4", "s5", "s6", "s7",
          "s8", "s9", "s10", "ft0", "memory");
}

int main(void)
{
    struct sigaction sa = { .sa_sigaction = handler, .sa_flags = SA_SIGINFO };
    uint64_t regs[NREG];

    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    bad = (uintptr_t)mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS,
                          -1, 0);
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < NREG; i++) {
            regs[i] = model[i] = 0x123456789abcdef1ull * (i + 1 + round);
        }
        step = 0;
        run(regs, bad - 24);
        if (step != STEPS) {
            printf("%d steps, expected %d\n", step, STEPS);
            failures++;
        }
    }
    printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
