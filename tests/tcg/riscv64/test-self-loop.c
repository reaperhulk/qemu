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

#define PC 0
#define A0 10
#define T0 5
#define T1 6
#define T2 7
#define T3 28
#define T5 30

extern char loop_start[];
uint64_t spin(uint64_t n, uint64_t *sum);
asm(".pushsection .text\n.balign 64\n.type spin,%function\n"
    "spin: li t0, 0\n li t1, 0\n li t2, 7\n li t3, 0\n j loop_start\n"
    "loop_start:\n"
    "addi t0, t0, 3\n add t1, t1, t0\n xor t2, t2, t1\n"
    "mul t3, t1, t2\n addi t5, t0, 1\n"
    "addi a0, a0, -1\n bnez a0, loop_start\n"
    "xor a0, t1, t2\n xor a0, a0, t3\n sd t0, 0(a1)\n ret\n"
    ".popsection\n");

/*
 * Add up words of @p and @q, in a loop that needs more registers than the
 * host has.  Each turn writes t6 and t4 at its start and at its end, and does
 * not read what they were before.  Store t6, the number of turns and t4 to
 * @out.
 */
extern char many_p[], many_q[], many_out[];
void many(uint64_t n, uint32_t *p, uint32_t *q, uint64_t *out);
asm(".pushsection .text\n.balign 64\n.type many,%function\n"
    "many: addi sp, sp, -64\n sd s1, 0(sp)\n sd s2, 8(sp)\n sd s3, 16(sp)\n"
    "sd s4, 24(sp)\n sd s5, 32(sp)\n sd s6, 40(sp)\n sd s11, 48(sp)\n"
    "li t6, 100\n li t4, 200\n li s1, 1\n li s2, 2\n li s3, 3\n li s4, 4\n"
    "li s5, 5\n li s6, 6\n li s11, 0\n j many_p\n"
    "many_p: lwu t6, 0(a1)\n addi a1, a1, 4\n"
    "many_q: lwu t4, 0(a2)\n addi a2, a2, 4\n"
    "add s1, s1, t6\n xor s2, s2, t4\n add s3, s3, s1\n add s4, s4, s2\n"
    "xor s5, s5, s3\n add s6, s6, s4\n addi s11, s11, 1\n"
    "xor s1, s1, s5\n xor s2, s2, s6\n add s3, s3, s2\n add s4, s4, s1\n"
    "xor t6, s1, s4\n xor t4, s2, s3\n"
    "addi a0, a0, -1\n bnez a0, many_p\n"
    "many_out: sd t6, 0(a3)\n sd s11, 8(a3)\n sd t4, 16(a3)\n"
    "ld s1, 0(sp)\n ld s2, 8(sp)\n ld s3, 16(sp)\n ld s4, 24(sp)\n"
    "ld s5, 32(sp)\n ld s6, 40(sp)\n ld s11, 48(sp)\n addi sp, sp, 64\n"
    "ret\n.popsection\n");

static volatile int in_loop, stop, errors;
static uint64_t total;
static uint32_t *fault_page;

static void on_segv(int sig, siginfo_t *si, void *uc_)
{
    unsigned long *r = ((ucontext_t *)uc_)->uc_mcontext.__gregs;

    assert(r[PC] == (uintptr_t)many_p || r[PC] == (uintptr_t)many_q);
    assert(si->si_addr == fault_page);
    /* The code there stores what the registers are now. */
    r[PC] = (uintptr_t)many_out;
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
        ((uint32_t *)p)[i] = 1000 + i * 77777;
    }
    for (int np = 0; np < 6; np++) {
        for (int nq = 0; nq < 6; nq++) {
            for (int n = 1; n < 7; n++) {
                uint64_t s1 = 1, s2 = 2, s3 = 3, s4 = 4, s5 = 5, s6 = 6;
                uint64_t t6 = 100, t4 = 200, turns = 0, out[3];

                while (turns < n && turns < np) {
                    t6 = fault_page[turns - np];
                    if (turns == nq) {
                        break;
                    }
                    t4 = fault_page[turns - nq];
                    s1 += t6;
                    s2 ^= t4;
                    s3 += s1;
                    s4 += s2;
                    s5 ^= s3;
                    s6 += s4;
                    s1 ^= s5;
                    s2 ^= s6;
                    s3 += s2;
                    s4 += s1;
                    t6 = s1 ^ s4;
                    t4 = s2 ^ s3;
                    turns++;
                }
                many(n, fault_page - np, fault_page - nq, out);
                if (out[0] != t6 || out[1] != turns || out[2] != t4) {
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
    unsigned long *r = ((ucontext_t *)uc_)->uc_mcontext.__gregs;

    if (r[PC] == (uintptr_t)loop_start) {
        uint64_t done = total - r[A0];

        in_loop++;
        if (r[T0] != done * 3 || r[T1] != tri(done) * 3 ||
            (done && r[T5] != done * 3 + 1)) {
            errors++;
        }
        if (stop) {
            /* Leave the loop after one more iteration. */
            r[A0] = 1;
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
        0x00000513, /* li a0, 0 */
        0x00158593, /* 1: addi a1, a1, 1 */
        0x00000013, /* nop */
        0xfe050ce3, /* beqz a0, 1b */
        0x00008067, /* ret */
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
    total = 0; /* 2^64 iterations, unless the handler can change a0 */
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
        p[2] = 0x02a00513; /* li a0, 42 */
        __builtin___clear_cache((char *)p, (char *)(p + 8));
        pthread_join(th, &ret);
        assert(ret == (void *)42);
    }
    if (errors) {
        printf("%d errors\n", errors);
    }
    return errors != 0;
}
