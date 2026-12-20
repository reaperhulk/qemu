/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Loops of a single translation block, which QEMU may run without storing
 * the guest registers: a signal during the loop must see them, also when it
 * changes them, and another thread must be able to change the code.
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

#define MIN(a, b) ((a) < (b) ? (a) : (b))

extern char loop_start[], loop_end[];
uint32_t spin(uint32_t n, uint32_t *sum);
asm(".pushsection .text\n.arm\n.balign 64\n.type spin,%function\n"
    "spin: push {r4-r8, lr}\n mov r2, #0\n mov r3, #0\n mov r4, #7\n"
    "mov r5, #0\n mov r6, #0\n"
    "loop_start:\n"
    "add r2, r2, #3\n add r3, r3, r2\n eor r4, r4, r3, ror #5\n"
    "umaal r5, r6, r3, r4\n add r7, r2, #1\n"
    "subs r0, r0, #1\n bne loop_start\n"
    "loop_end:\n"
    "eor r0, r3, r4\n eor r0, r0, r5\n eor r0, r0, r6\n str r2, [r1]\n"
    "pop {r4-r8, pc}\n.popsection\n");

/*
 * Load words until @n are done or a load faults, with Z clear and V set.
 * The branches make the loops start at the start of a translation block, so
 * that a fault in the first iteration is one in the loop's block too.
 */
extern char walk_load[], walk_load_cmp[];
void walk(uint32_t n, uint32_t *p);
void walk_cmp(uint32_t *end, uint32_t *p);
asm(".pushsection .text\n.arm\n.balign 64\n.type walk,%function\n"
    "walk: mov r2, #0x80000000\n cmp r2, #1\n b walk_load\n"
    "walk_load: ldr r3, [r1], #4\n subs r0, r0, #2\n bne walk_load\n"
    "bx lr\n.type walk_cmp,%function\n"
    "walk_cmp: mov r2, #0x80000000\n cmp r2, #1\n b 1f\n"
    "1: add r2, r1, #4\n walk_load_cmp: ldr r3, [r1]\n"
    "mov r1, r2\n cmp r1, r0\n bne 1b\n"
    "bx lr\n.popsection\n");

/*
 * Add up words of @p and @q, in a loop that needs most registers.  Each turn
 * writes r6 and ip at its start and at its end, and does not read what they
 * were before.  Store r6, the number of turns and ip to @out.
 */
extern char many_p[], many_q[], many_out[];
void many(uint32_t n, uint32_t *p, uint32_t *q, uint32_t *out);
asm(".pushsection .text\n.arm\n.balign 64\n.type many,%function\n"
    "many: push {r3-r11, lr}\n mov r6, #100\n mov ip, #200\n"
    "mov r4, #1\n mov r5, #2\n mov r7, #3\n mov r8, #4\n mov r9, #5\n"
    "mov r10, #6\n mov r11, #0\n b many_p\n"
    "many_p: ldr r6, [r1], #4\n"
    "many_q: ldr ip, [r2], #4\n"
    "add r4, r4, r6\n eor r5, r5, ip\n add r7, r7, r4\n add r8, r8, r5\n"
    "eor r9, r9, r7\n add r10, r10, r8\n add r11, r11, #1\n"
    "eor r4, r4, r9\n eor r5, r5, r10\n add r7, r7, r5\n add r8, r8, r4\n"
    "eor r6, r4, r8\n eor ip, r5, r7\n"
    "subs r0, r0, #1\n bne many_p\n"
    "many_out: ldr r3, [sp]\n stm r3, {r6, r11, ip}\n"
    "pop {r3-r11, pc}\n.popsection\n");

static volatile int in_loop, stop, errors;
static uint32_t total;

/* The flags of a - b, as in cpsr. */
static uint32_t sub_flags(uint32_t a, uint32_t b)
{
    uint32_t d = a - b;

    return (d & 0x80000000) | (d == 0) << 30 | (a >= b) << 29 |
           ((a ^ b) & (a ^ d)) >> 31 << 28;
}

static uint32_t fault_n, *fault_page;

static void on_segv(int sig, siginfo_t *si, void *uc_)
{
    mcontext_t *mc = &((ucontext_t *)uc_)->uc_mcontext;
    uint32_t done = fault_page - (uint32_t *)mc->arm_r1, want;

    if (mc->arm_pc == (uintptr_t)many_p || mc->arm_pc == (uintptr_t)many_q) {
        /* The code there stores what the registers are now. */
        mc->arm_pc = (uintptr_t)many_out;
        return;
    }
    /* r1 is at the bad page: that many loads were good. */
    assert(si->si_addr == fault_page && !done);
    if (mc->arm_pc == (uintptr_t)walk_load) {
        want = fault_n ? sub_flags(mc->arm_r0 + 2, 2)
                       : sub_flags(0x80000000, 1);
    } else {
        assert(mc->arm_pc == (uintptr_t)walk_load_cmp);
        want = fault_n ? sub_flags(mc->arm_r1, mc->arm_r0)
                       : sub_flags(0x80000000, 1);
    }
    if ((mc->arm_cpsr & 0xf0000000) != want) {
        printf("fault after %u loads: flags %08lx, not %08x\n", fault_n,
               mc->arm_cpsr, want);
        errors++;
    }
    mc->arm_pc = mc->arm_lr;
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
    for (int i = 0; i < 3; i++) {
        for (fault_n = 0; fault_n < 5; fault_n++) {
            walk(0x80000000 + 2 * i, fault_page - fault_n);
            walk(2 * fault_n + 2, fault_page - fault_n);
            walk_cmp(fault_page + 1 + i, fault_page - fault_n);
        }
    }

    for (int i = 0; i < size / 4; i++) {
        ((uint32_t *)p)[i] = 1000 + i;
    }
    for (int np = 0; np < 6; np++) {
        for (int nq = 0; nq < 6; nq++) {
            for (int n = 1; n < 7; n++) {
                uint32_t r4 = 1, r5 = 2, r6 = 100, r7 = 3, r8 = 4, r9 = 5;
                uint32_t r10 = 6, ip = 200, turns = 0, out[3];

                while (turns < n && turns < np) {
                    r6 = fault_page[turns - np];
                    if (turns == nq) {
                        break;
                    }
                    ip = fault_page[turns - nq];
                    r4 += r6;
                    r5 ^= ip;
                    r7 += r4;
                    r8 += r5;
                    r9 ^= r7;
                    r10 += r8;
                    r4 ^= r9;
                    r5 ^= r10;
                    r7 += r5;
                    r8 += r4;
                    r6 = r4 ^ r8;
                    ip = r5 ^ r7;
                    turns++;
                }
                many(n, fault_page - np, fault_page - nq, out);
                if (out[0] != r6 || out[1] != turns || out[2] != ip) {
                    printf("%d words, %d words, %d turns: %u %u %u\n",
                           np, nq, n, out[0], out[1], out[2]);
                    errors++;
                }
            }
        }
    }
    signal(SIGSEGV, SIG_DFL);
}

static void on_alarm(int sig, siginfo_t *si, void *uc_)
{
    ucontext_t *uc = uc_;
    uint32_t pc = uc->uc_mcontext.arm_pc;

    if (pc == (uintptr_t)loop_start) {
        uint64_t done = total - uc->uc_mcontext.arm_r0;

        in_loop++;
        if (uc->uc_mcontext.arm_r2 != (uint32_t)(done * 3) ||
            uc->uc_mcontext.arm_r3 != (uint32_t)(done * (done + 1) / 2 * 3) ||
            (done && uc->uc_mcontext.arm_r7 != (uint32_t)(done * 3 + 1)) ||
            (done && (uc->uc_mcontext.arm_cpsr & 0xf0000000) !=
                     sub_flags(uc->uc_mcontext.arm_r0 + 1, 1))) {
            errors++;
        }
        if (stop) {
            /* Leave the loop after one more iteration. */
            uc->uc_mcontext.arm_r0 = 1;
        }
    }
}

static void *run_code(void *p)
{
    return (void *)(uintptr_t)((uint32_t (*)(void))p)();
}

int main(void)
{
    static const uint32_t code[] = {
        0xe3a00000, /* mov r0, #0 */
        0xe2811001, /* 1: add r1, r1, #1 */
        0xe3500000, /* cmp r0, #0 */
        0x0afffffc, /* beq 1b */
        0xe12fff1e, /* bx lr */
    };
    struct sigaction sa = {
        .sa_sigaction = on_alarm, .sa_flags = SA_SIGINFO | SA_RESTART
    };
    struct itimerval it = { { 0, 1000 }, { 0, 1000 } };
    uint32_t r2, want, want2;
    pthread_t th;
    uint32_t *p;
    void *ret;

    test_faults();

    total = 30000000;
    want = spin(total, &want2);
    sigaction(SIGALRM, &sa, NULL);
    setitimer(ITIMER_REAL, &it, NULL);
    for (int i = 0; i < 200 && in_loop < 20; i++) {
        if (spin(total, &r2) != want || r2 != want2) {
            printf("wrong result\n");
            errors++;
        }
    }
    assert(in_loop);
    stop = 1;
    total = 0; /* 2^32 iterations, unless the handler can change r0 */
    spin(total, &r2);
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
        p[2] = 0xe3b0002a; /* movs r0, #42 */
        __builtin___clear_cache((char *)p, (char *)(p + 8));
        pthread_join(th, &ret);
        assert(ret == (void *)42);
    }
    if (errors) {
        printf("%d errors\n", errors);
    }
    return errors != 0;
}
