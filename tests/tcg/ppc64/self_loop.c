/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Loops of a single translation block, which QEMU may run without storing
 * the guest registers: a signal during the loop must see them, also when it
 * changes them, a fault in any turn must see those of that turn, and another
 * thread must be able to change the code.
 */
#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

#if !defined(_CALL_ELF) || _CALL_ELF != 2
/* The code below calls code by address, which ELFv1 does through a descriptor. */
int main(void)
{
    return 0;
}
#else

#define NIP 32
#define CTR 35
#define XER 37
#define CCR 38
#define XER_CA 0x20000000ul
#define CR0_GT 0x40000000ul

/* Each turn takes the carry and sets CR0 with addic. */
extern char loop_start[];
uint64_t spin(uint64_t n, uint64_t *sum);
asm(".pushsection .text\n.balign 64\n.type spin,@function\n"
    "spin: li 5, 0\n li 6, 0\n li 7, 7\n li 8, 0\n b loop_start\n"
    "loop_start:\n"
    "addi 5, 5, 3\n add 6, 6, 5\n xor 7, 7, 6\n"
    "mulld 8, 6, 7\n addi 10, 5, 1\n"
    "addic. 3, 3, -1\n bne 0, loop_start\n"
    "xor 3, 6, 7\n xor 3, 3, 8\n std 5, 0(4)\n blr\n"
    ".popsection\n");

/*
 * Add up words of @p and @q, in a loop that needs more registers than the
 * host has, and that counts with CTR.  Each turn writes r14 and r15 at its
 * start and at its end, and does not read what they were before.  Store
 * r14, the number of turns and r15 to @out.
 */
extern char many_p[], many_q[], many_out[];
void many(uint64_t n, uint32_t *p, uint32_t *q, uint64_t *out);
asm(".pushsection .text\n.balign 64\n.type many,@function\n"
    "many: stdu 1, -64(1)\n std 14, 32(1)\n std 15, 40(1)\n std 16, 48(1)\n"
    "li 14, 100\n li 15, 200\n li 7, 1\n li 8, 2\n li 9, 3\n li 10, 4\n"
    "li 11, 5\n li 12, 6\n li 16, 0\n mtctr 3\n addic 3, 3, 0\n"
    "cmpdi 3, 0\n b many_p\n"
    "many_p: lwz 14, 0(4)\n addi 4, 4, 4\n"
    "many_q: lwz 15, 0(5)\n addi 5, 5, 4\n"
    "add 7, 7, 14\n xor 8, 8, 15\n add 9, 9, 7\n add 10, 10, 8\n"
    "xor 11, 11, 9\n add 12, 12, 10\n addi 16, 16, 1\n"
    "xor 7, 7, 11\n xor 8, 8, 12\n add 9, 9, 8\n addc 10, 10, 7\n"
    "xor 14, 7, 10\n xor 15, 8, 9\n"
    "bdnz many_p\n"
    "many_out: std 14, 0(6)\n std 16, 8(6)\n std 15, 16(6)\n"
    "ld 14, 32(1)\n ld 15, 40(1)\n ld 16, 48(1)\n addi 1, 1, 64\n"
    "blr\n.popsection\n");

static volatile int in_loop, stop, errors;
static uint64_t total, fault_n, fault_ca;
static uint32_t *fault_page;

static void on_segv(int sig, siginfo_t *si, void *uc_)
{
    unsigned long *r = ((ucontext_t *)uc_)->uc_mcontext.gp_regs;
    uint64_t turns = r[16];

    assert(r[NIP] == (uintptr_t)many_p || r[NIP] == (uintptr_t)many_q);
    assert(si->si_addr == fault_page);
    if (r[CTR] != fault_n - turns || (r[CCR] >> 28) != CR0_GT >> 28 ||
        !!(r[XER] & XER_CA) != (turns ? fault_ca : 0)) {
        printf("fault in turn %lu of %lu: ctr %lu cr %08lx xer %08lx\n",
               (unsigned long)turns, (unsigned long)fault_n, r[CTR], r[CCR],
               r[XER]);
        errors++;
    }
    /* The code there stores what the registers are now. */
    r[NIP] = (uintptr_t)many_out;
}

static void test_faults(void)
{
    struct sigaction sa = { .sa_sigaction = on_segv, .sa_flags = SA_SIGINFO };
    int size = getpagesize();
    char *p = mmap(NULL, 2 * size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    assert(p != MAP_FAILED);
    assert(!mprotect(p + size, size, PROT_NONE));
    fault_page = (uint32_t *)(p + size);
    sigaction(SIGSEGV, &sa, NULL);
    for (int i = 0; i < size / 4; i++) {
        ((uint32_t *)p)[i] = 0xf0000000u + i * 77777;
    }
    for (int np = 0; np < 6; np++) {
        for (int nq = 0; nq < 6; nq++) {
            for (int n = 1; n < 7; n++) {
                uint64_t s1 = 1, s2 = 2, s3 = 3, s4 = 4, s5 = 5, s6 = 6;
                uint64_t r14 = 100, r15 = 200, turns = 0, out[3];

                fault_ca = 0;
                while (turns < n && turns < np) {
                    r14 = fault_page[turns - np];
                    if (turns == nq) {
                        break;
                    }
                    r15 = fault_page[turns - nq];
                    s1 += r14;
                    s2 ^= r15;
                    s3 += s1;
                    s4 += s2;
                    s5 ^= s3;
                    s6 += s4;
                    s1 ^= s5;
                    s2 ^= s6;
                    s3 += s2;
                    fault_ca = s4 + s1 < s4;
                    s4 += s1;
                    r14 = s1 ^ s4;
                    r15 = s2 ^ s3;
                    turns++;
                }
                fault_n = n;
                many(n, fault_page - np, fault_page - nq, out);
                if (out[0] != r14 || out[1] != turns || out[2] != r15) {
                    printf("%d words, %d words, %d turns: %lu %lu %lu\n",
                           np, nq, n, (unsigned long)out[0],
                           (unsigned long)out[1], (unsigned long)out[2]);
                    errors++;
                }
            }
        }
    }
    signal(SIGSEGV, SIG_DFL);
}

/* 1 + 2 + ... + n, modulo 2^64 */
static uint64_t tri(uint64_t n)
{
    return n & 1 ? (n + 1) / 2 * n : n / 2 * (n + 1);
}

static void on_alarm(int sig, siginfo_t *si, void *uc_)
{
    unsigned long *r = ((ucontext_t *)uc_)->uc_mcontext.gp_regs;

    if (r[NIP] == (uintptr_t)loop_start) {
        uint64_t done = total - r[3];

        in_loop++;
        if (r[5] != done * 3 || r[6] != tri(done) * 3 ||
            (done && (r[10] != done * 3 + 1 ||
                      !!(r[XER] & XER_CA) != (r[3] + 1 != 0) ||
                      (r[CCR] >> 28) != ((int64_t)r[3] < 0 ? 8 : 4)))) {
            errors++;
        }
        if (stop) {
            /* Leave the loop after one more iteration. */
            r[3] = 1;
        }
    }
}

static void *run_code(void *p)
{
    return (void *)(uintptr_t)((uint64_t (*)(void))p)();
}

int main(void)
{
    static const uint32_t code[] = {
        0x38600000, /* li r3, 0 */
        0x38840001, /* 1: addi r4, r4, 1 */
        0x34630000, /* addic. r3, r3, 0 */
        0x4182fff8, /* beq 1b */
        0x4e800020, /* blr */
    };
    struct sigaction sa = {
        .sa_sigaction = on_alarm, .sa_flags = SA_SIGINFO | SA_RESTART
    };
    struct itimerval it = { { 0, 1000 }, { 0, 1000 } };
    uint64_t r, want, want2;
    pthread_t th;
    uint32_t *p;
    void *ret;

    test_faults();

    total = 30000000;
    want = spin(total, &want2);
    sigaction(SIGALRM, &sa, NULL);
    setitimer(ITIMER_REAL, &it, NULL);
    for (int i = 0; i < 200 && in_loop < 20; i++) {
        if (spin(total, &r) != want || r != want2) {
            printf("wrong result\n");
            errors++;
        }
    }
    assert(in_loop);
    stop = 1;
    total = 0; /* 2^64 iterations, unless the handler can change r3 */
    spin(total, &r);
    memset(&it, 0, sizeof(it));
    setitimer(ITIMER_REAL, &it, NULL);

    p = mmap(NULL, getpagesize(), PROT_READ | PROT_WRITE | PROT_EXEC,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(p != MAP_FAILED);
    for (int i = 0; i < 20; i++) {
        memcpy(p, code, sizeof(code));
        __builtin___clear_cache((char *)p, (char *)(p + 8));
        assert(!pthread_create(&th, NULL, run_code, p));
        usleep(i * 1000);
        p[2] = 0x3463002a; /* addic. r3, r3, 42 */
        __builtin___clear_cache((char *)p, (char *)(p + 8));
        pthread_join(th, &ret);
        assert(ret == (void *)42);
    }
    if (errors) {
        printf("%d errors\n", errors);
    }
    return errors != 0;
}
#endif
