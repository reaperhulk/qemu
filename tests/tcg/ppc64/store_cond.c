/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Store conditional: the result in CR0 and memory, exact registers when the
 * store faults or is not aligned, and atomicity between threads.
 */
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <asm/ptrace.h>

#define THREADS 4
#define LOOPS   200000

static int failures;
static volatile int want_sig, seen;
static uint64_t want_nip, want_addr;
static uint64_t count64;
static uint32_t count32;

static void check(const char *name, uint64_t got, uint64_t want)
{
    if (got != want) {
        printf("%s is %lx, expected %lx\n", name, (long)got, (long)want);
        failures++;
    }
}

static void handler(int sig, siginfo_t *info, void *puc)
{
    ucontext_t *uc = puc;
    unsigned long *r = uc->uc_mcontext.gp_regs;

    check("signal", sig, want_sig);
    check("si_addr", (uintptr_t)info->si_addr, want_addr);
    check("nip", r[PT_NIP], want_nip);
    check("r14", r[14], 0x1111);
    check("r15", r[15], 0x2222);
    check("r16", r[16], 0x3333);
    check("cr0", (r[PT_CCR] >> 28) & 0xf, 4);
    check("ca", (r[PT_XER] >> 29) & 1, 1);
    seen++;
    r[PT_NIP] += 4;
}

/*
 * Reserve at @res and store at @ea.  All that the handler checks is set in
 * the block of the store and dead after it.
 */
#define FAULT(LD, ST, res, ea)                                          \
    do {                                                                \
        asm volatile("lis 17, 1f@highest\n ori 17, 17, 1f@higher\n"     \
                     "sldi 17, 17, 32\n oris 17, 17, 1f@high\n"         \
                     "ori 17, 17, 1f@l\n std 17, 0(%2)\n"               \
                     LD " 18, 0, %0\n"                                  \
                     "li 14, 0x1111\n li 15, 0x2222\n li 16, 0x3333\n"  \
                     "li 17, -1\n addic 17, 17, 1\n cmpdi 0, 14, 0\n"   \
                     "1: " ST " 14, 0, %1\n"                            \
                     "li 14, 0\n li 15, 0\n li 16, 0\n"                 \
                     "addic 17, 14, 0\n cmpd 0, 14, 14\n"               \
                     : : "b"(res), "b"(ea), "b"(&want_nip)              \
                     : "r14", "r15", "r16", "r17", "r18", "cr0", "xer", \
                       "memory");                                       \
    } while (0)

#define TRY(LD, ST, MID, p, new, cr)                                    \
    asm volatile(LD " 14, 0, %1\n" MID "\n" ST " %2, 0, %1\n mfcr %0\n" \
                 : "=&r"(cr) : "b"(p), "r"(new)                         \
                 : "r14", "r15", "cr0", "memory")

static void results(void)
{
    uint64_t v = 0x8000000180000001ull;
    uint32_t w[2] __attribute__((aligned(8))) = { 0xffffffff, 1 };
    uint32_t cr;

    TRY("ldarx", "stdcx.", "", &v, 5ul, cr);
    check("stdcx. cr0", cr >> 28, 2);
    check("stdcx. memory", v, 5);
    TRY("ldarx", "stdcx.", "li 15, 7\n std 15, 0(%1)", &v, 9ul, cr);
    check("failed stdcx. cr0", cr >> 28, 0);
    check("failed stdcx. memory", v, 7);
    TRY("lwarx", "stwcx.", "", w, 0xabcdef0180000002ul, cr);
    check("stwcx. cr0", cr >> 28, 2);
    check("stwcx. low", w[0], 0x80000002);
    TRY("lwarx", "stwcx.", "li 15, 7\n stw 15, 0(%1)", w, 9ul, cr);
    check("failed stwcx. cr0", cr >> 28, 0);
    check("failed stwcx. memory", w[0], 7);
    check("word after stwcx.", w[1], 1);
    TRY("ldarx", "stwcx.", "", &v, 9ul, cr);
    check("other size cr0", cr >> 28, 0);
}

static void *worker(void *arg)
{
    for (int i = 0; i < LOOPS; i++) {
        asm volatile("1: ldarx 14, 0, %0\n addi 14, 14, 1\n"
                     "stdcx. 14, 0, %0\n bne- 1b\n"
                     "2: lwarx 14, 0, %1\n addi 14, 14, 3\n"
                     "stwcx. 14, 0, %1\n bne- 2b\n"
                     : : "b"(&count64), "b"(&count32)
                     : "r14", "cr0", "memory");
    }
    return NULL;
}

int main(void)
{
    struct sigaction sa = { .sa_sigaction = handler, .sa_flags = SA_SIGINFO };
    pthread_t th[THREADS];
    uint64_t *ro = mmap(NULL, 65536, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS,
                        -1, 0);
    uint64_t ok = 0;

    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);

    results();

    want_sig = SIGSEGV;
    want_addr = (uintptr_t)(ro + 1);
    FAULT("ldarx", "stdcx.", ro + 1, ro + 1);
    FAULT("lwarx", "stwcx.", ro + 1, ro + 1);
    check("read-only faults", seen, 2);

    /*
     * No reservation: QEMU has -1 as its address, which is not aligned.
     * LD drops the reservation, and its "#" hides the operands FAULT adds.
     */
    seen = 0;
    want_sig = SIGBUS;
    want_addr = -1;
    FAULT("li 14, 0\n ldarx 18, 0, %0\n stdcx. 14, 0, %0\n #",
          "stdcx.", &ok, -1ul);
    FAULT("li 14, 0\n lwarx 18, 0, %0\n stwcx. 14, 0, %0\n #",
          "stwcx.", &ok, -1ul);
    check("alignment faults", seen, 2);

    for (int i = 0; i < THREADS; i++) {
        pthread_create(&th[i], NULL, worker, NULL);
    }
    for (int i = 0; i < THREADS; i++) {
        pthread_join(th[i], NULL);
    }
    check("count64", count64, THREADS * LOOPS);
    check("count32", count32, THREADS * LOOPS * 3);

    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
