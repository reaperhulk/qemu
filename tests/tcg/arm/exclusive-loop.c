/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Loops of LDREXD and STREXD as compilers emit them, which QEMU translates
 * as one operation.  Each is compared, registers, flags and memory, with the
 * same loop with a NOP in it, which is translated insn by insn.
 */
#include <assert.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct {
    uint32_t r[12], cpsr;
} Regs;

/* Load r0-r9 from the structure, run the code, store r0-r9 and the flags. */
#define FN(name, body)                                                  \
    void name(Regs *);                                                  \
    asm(".pushsection .text\n.arm\n.balign 64\n"                        \
        ".type " #name ",%function\n" #name ":\n"                       \
        "push {r4-r11, lr}\n mov r12, r0\n ldmia r12, {r0-r9}\n"        \
        body                                                            \
        "stmia r12, {r0-r9}\n mrs r0, cpsr\n str r0, [r12, #48]\n"      \
        "pop {r4-r11, pc}\n.popsection\n")

#define CAS(rd, nop)                                                    \
    "1: ldrexd r4, r5, [r6]\n" nop "cmp r4, r8\n cmpeq r5, r9\n bne 2f\n" \
    "strexd " rd ", r0, r1, [r6]\n cmp " rd ", #0\n bne 1b\n2:\n"
#define ADD(rd, imm, nop)                                               \
    "1: ldrexd r4, r5, [r6]\n" nop "adds r0, r4, #" imm "\n"            \
    "adc r1, r5, #0\n strexd " rd ", r0, r1, [r6]\n cmp " rd ", #0\n"   \
    "bne 1b\n"

FN(cas_r7, CAS("r7", ""));
FN(cas_r7_ref, CAS("r7", "nop\n"));
FN(cas_r4, CAS("r4", ""));
FN(cas_r4_ref, CAS("r4", "nop\n"));
FN(cas_r5, CAS("r5", ""));
FN(cas_r5_ref, CAS("r5", "nop\n"));
FN(add_r7, ADD("r7", "1", ""));
FN(add_r7_ref, ADD("r7", "1", "nop\n"));
FN(add_r4, ADD("r4", "0xff000000", ""));
FN(add_r4_ref, ADD("r4", "0xff000000", "nop\n"));
FN(add_r5, ADD("r5", "0x3fc", ""));
FN(add_r5_ref, ADD("r5", "0x3fc", "nop\n"));
/* After a store, the second one must fail: the monitor is used up. */
FN(cas_then, CAS("r7", "") "strexdeq r2, r8, r9, [r6]\n");
FN(cas_then_ref, CAS("r7", "nop\n") "strexdeq r2, r8, r9, [r6]\n");

static const struct {
    const char *name;
    void (*fn)(Regs *), (*ref)(Regs *);
} tests[] = {
#define T(x) { #x, x, x##_ref }
    T(cas_r7), T(cas_r4), T(cas_r5), T(add_r7), T(add_r4), T(add_r5),
    T(cas_then),
};

static int errors;
static sigjmp_buf jb;
static siginfo_t info;

static void compare(int t)
{
    static const uint32_t v[] = { 0, 1, 0x7fffffff, 0x80000000, 0xffffffff };
    static uint64_t mem __attribute__((aligned(8)));

    for (int i = 0; i < 5 * 5 * 5 * 5; i++) {
        uint64_t old = (uint64_t)v[i / 5 % 5] << 32 | v[i % 5], m[2];
        Regs r[2];

        for (int k = 0; k < 2; k++) {
            for (int j = 0; j < 12; j++) {
                r[k].r[j] = 0x01010101 * j;
            }
            r[k].r[6] = (uintptr_t)&mem;
            r[k].r[8] = v[i / 25 % 5];
            r[k].r[9] = v[i / 125];
            mem = old;
            (k ? tests[t].ref : tests[t].fn)(&r[k]);
            m[k] = mem;
        }
        if (memcmp(&r[0], &r[1], sizeof(Regs)) || m[0] != m[1]) {
            printf("%s: case %d differs\n", tests[t].name, i);
            errors++;
            return;
        }
    }
}

static void handler(int sig, siginfo_t *si, void *uc)
{
    info = *si;
    siglongjmp(jb, 1);
}

static void fault(int t, uintptr_t addr, int sig)
{
    Regs r = { };

    r.r[6] = addr;
    info.si_signo = 0;
    if (!sigsetjmp(jb, 1)) {
        tests[t].fn(&r);
    }
    if (info.si_signo != sig || (uintptr_t)info.si_addr != addr) {
        printf("%s: signal %d at %p, not %d at 0x%lx\n", tests[t].name,
               info.si_signo, info.si_addr, sig, (unsigned long)addr);
        errors++;
    }
}

static uint64_t count[2] __attribute__((aligned(8)));

static void *count_thread(void *arg)
{
    for (int i = 0; i < 100000; i++) {
        Regs r = { };

        r.r[6] = (uintptr_t)&count[0];
        add_r4(&r);
        r.r[6] = (uintptr_t)&count[1];
        r.r[4] = r.r[5] = 0;
        do {
            uint64_t new;

            r.r[8] = r.r[4];
            r.r[9] = r.r[5];
            new = ((uint64_t)r.r[9] << 32 | r.r[8]) + 0x30000001;
            r.r[0] = new;
            r.r[1] = new >> 32;
            cas_r7(&r);
        } while (r.r[4] != r.r[8] || r.r[5] != r.r[9]);
    }
    return NULL;
}

int main(void)
{
    struct sigaction sa = { .sa_sigaction = handler, .sa_flags = SA_SIGINFO };
    long page = getpagesize();
    char *p = mmap(NULL, page, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    pthread_t th[4];

    assert(p != MAP_FAILED);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);

    /* Before and after the first thread: code is translated differently. */
    for (int pass = 0; pass < 2; pass++) {
        for (unsigned t = 0; t < sizeof(tests) / sizeof(tests[0]); t++) {
            compare(t);
            fault(t, (uintptr_t)p + 4, SIGBUS);
        }
        if (pass == 0) {
            for (int i = 0; i < 4; i++) {
                assert(!pthread_create(&th[i], NULL, count_thread, NULL));
            }
            for (int i = 0; i < 4; i++) {
                pthread_join(th[i], NULL);
            }
        }
    }
    munmap(p, page);
    for (unsigned t = 0; t < sizeof(tests) / sizeof(tests[0]); t++) {
        fault(t, (uintptr_t)p, SIGSEGV);
    }
    if (count[0] != 400000 * 0xff000000ull ||
        count[1] != 400000 * 0x30000001ull) {
        printf("counts are 0x%llx and 0x%llx\n", count[0], count[1]);
        errors++;
    }
    return errors != 0;
}
