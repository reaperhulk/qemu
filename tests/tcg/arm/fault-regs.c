/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Registers at a fault, addresses at a fault, and instruction set switches.
 *
 * The translator may keep guest registers in host registers across a load
 * or store, fold an offset into it, and leave out an alignment check that it
 * has done before.  Each test changes registers just before an access that
 * faults, and compares the signal frame with what it must hold.
 */
#include <assert.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

static sigjmp_buf jb;
static struct {
    int sig;
    uint32_t addr, r[16], cpsr;
} got;
static int errors;

static void handler(int sig, siginfo_t *si, void *uc_)
{
    ucontext_t *uc = uc_;

    got.sig = sig;
    got.addr = (uintptr_t)si->si_addr;
    memcpy(got.r, &uc->uc_mcontext.arm_r0, sizeof(got.r));
    got.cpsr = uc->uc_mcontext.arm_cpsr;
    siglongjmp(jb, 1);
}

static void check(const char *what, uint32_t is, uint32_t want, int line)
{
    if (is != want) {
        printf("line %d: %s is 0x%x, not 0x%x\n", line, what, is, want);
        errors++;
    }
}

/*
 * r0 = base.  Set r2, r3, r4, and the carry, then do the access, which must
 * not let anything after it run.
 */
#define FAULT(base, insn, want_sig, want_addr) do {                     \
        if (!sigsetjmp(jb, 1)) {                                        \
            register uint32_t r0 asm("r0") = (base);                    \
            asm volatile("mov r2, #5\n\t"                               \
                         "add r3, r2, #0x1200\n\t"                      \
                         "mvn r4, r3, ror #7\n\t"                       \
                         "cmp r3, r2\n\t"                               \
                         "add r2, r2, r3, lsl #3\n\t"                   \
                         insn "\n\t"                                    \
                         "mov r2, #0\n\tmov r3, #0\n\tmov r4, #0\n\t"   \
                         : "+r"(r0) : : "r2", "r3", "r4", "r5", "r6",   \
                           "r7", "r8", "d0", "d1", "cc", "memory");     \
            printf("line %d: no fault\n", __LINE__);                    \
            errors++;                                                   \
        } else {                                                        \
            check("signal", got.sig, want_sig, __LINE__);               \
            check("address", got.addr, want_addr, __LINE__);            \
            check("r0", got.r[0], base, __LINE__);                      \
            check("r2", got.r[2], 5 + (0x1205 << 3), __LINE__);         \
            check("r3", got.r[3], 0x1205, __LINE__);                    \
            check("r4", got.r[4], ~(0x1205 >> 7 | 0x1205u << 25),        \
                  __LINE__);                                            \
            check("flags", got.cpsr >> 28, 2, __LINE__);                \
        }                                                               \
    } while (0)

static void test_faults(void)
{
    long page = sysconf(_SC_PAGESIZE);
    uint8_t *m = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint32_t a = (uintptr_t)m, end = a + page;

    assert(m != MAP_FAILED);
    assert(mprotect(m + page, page, PROT_NONE) == 0);

    FAULT(end, "ldr r5, [r0]", SIGSEGV, end);
    FAULT(end, "str r5, [r0, #8]", SIGSEGV, end + 8);
    FAULT(end - 8, "ldr r5, [r0]\n\tldr r5, [r0, #8]", SIGSEGV, end);
    FAULT(end + 16, "ldrb r5, [r0, #-16]", SIGSEGV, end);
    FAULT(end - 4095, "strb r5, [r0, #4095]", SIGSEGV, end);

    /* A misaligned address, with and without an offset. */
    FAULT(a + 2, "ldrd r6, r7, [r0]", SIGBUS, a + 2);
    FAULT(a + 2, "strd r6, r7, [r0, #8]", SIGBUS, a + 10);
    FAULT(a + 1, "ldmia r0, {r5-r8}", SIGBUS, a + 1);
    FAULT(a + 2, "stmia r0, {r5-r8}", SIGBUS, a + 2);
    FAULT(a + 2, "ldrex r5, [r0]", SIGBUS, a + 2);
    FAULT(a + 4, "ldrexd r6, r7, [r0]", SIGBUS, a + 4);
    /* Word alignment says nothing about doublewords. */
    FAULT(a + 4, "ldmia r0, {r5, r6}\n\tldrexd r6, r7, [r0]",
          SIGBUS, a + 4);
    FAULT(a + 4, "ldmia r0, {r5, r6}\n\tadd r5, r0, #2\n\t"
          "ldrex r6, [r5]", SIGBUS, a + 6);

    /* The sum of base and offset wraps. */
    FAULT(0xfffffff0u, "ldr r5, [r0, #0x20]", SIGSEGV, 0x10);
    FAULT(0xfffffffcu, "str r5, [r0, #4]", SIGSEGV, 0);
    FAULT(8, "ldr r5, [r0, #-16]", SIGSEGV, 0xfffffff8u);
    munmap(m, 2 * page);
}

/* Return 0x1000 + x in ARM, 0x2000 + x in Thumb, by the same pattern. */
asm(".text\n.syntax unified\n"
    ".balign 4\n.arm\n.type f_arm,%function\n"
    "f_arm: add r0, r0, #0x1000\n  bx lr\n"
    ".balign 4\n.thumb\n.thumb_func\n.type f_thumb,%function\n"
    "f_thumb: add r0, r0, #0x2000\n  bx lr\n"
    ".balign 4\n.arm\n.type call_arm,%function\n"
    "call_arm: push {r4, lr}\n  blx r1\n  blx r2\n  pop {r4, pc}\n"
    ".balign 4\n.thumb\n.thumb_func\n.type call_thumb,%function\n"
    "call_thumb: push {r4, lr}\n  blx r1\n  blx r2\n"
    "  blx f_arm\n  it ne\n  bxne r3\n  pop {r4, pc}\n"
    ".balign 4\n");
int f_arm(int), f_thumb(int);
int call_arm(int, int (*)(int), int (*)(int));
int call_thumb(int, int (*)(int), int (*)(int), void *);
/* The end of call_thumb again, in ARM. */
asm(".arm\n.type ret_arm,%function\nret_arm: pop {r4, pc}\n");
extern char ret_arm[];
#if defined(__thumb__)
asm(".thumb\n");
#endif

static void test_switch(void)
{
    for (int i = 0; i < 200; i++) {
        check("arm, arm", call_arm(i, f_arm, f_arm), 0x2000 + i, __LINE__);
        check("arm, thumb", call_arm(i, f_arm, f_thumb), 0x3000 + i,
              __LINE__);
        check("thumb, arm", call_thumb(i, f_thumb, f_arm, ret_arm),
              0x4000 + i, __LINE__);
        check("thumb, thumb", call_thumb(i, f_thumb, f_thumb, ret_arm),
              0x5000 + i, __LINE__);
    }
}

static void test_mul(void)
{
    static const uint32_t v[] = {
        0, 1, 2, 0x7fffffff, 0x80000000, 0xfffffffe, 0xffffffff, 0x12345678,
    };

    for (unsigned i = 0; i < 8 * 8 * 8 * 8; i++) {
        volatile uint32_t va = v[i & 7], vb = v[i >> 3 & 7];
        uint32_t a = va, b = vb, lo = v[i >> 6 & 7], hi = v[i >> 9];
        uint32_t l, h;
        uint64_t w, acc = (uint64_t)hi << 32 | lo;

        l = lo, h = hi;
        asm("umaal %0, %1, %2, %3" : "+r"(l), "+r"(h) : "r"(a), "r"(b));
        w = (uint64_t)a * b + lo + hi;
        check("umaal", l, w, __LINE__);
        check("umaal", h, w >> 32, __LINE__);
        l = lo, h = hi;
        asm("umlal %0, %1, %2, %3" : "+r"(l), "+r"(h) : "r"(a), "r"(b));
        w = (uint64_t)a * b + acc;
        check("umlal", l, w, __LINE__);
        check("umlal", h, w >> 32, __LINE__);
        l = lo, h = hi;
        asm("smlal %0, %1, %2, %3" : "+r"(l), "+r"(h) : "r"(a), "r"(b));
        w = (int64_t)(int32_t)a * (int32_t)b + acc;
        check("smlal", l, w, __LINE__);
        check("smlal", h, w >> 32, __LINE__);
    }
}

static uint64_t counter64 __attribute__((aligned(8)));
static uint32_t counter32;

static void *add_thread(void *arg)
{
    for (int i = 0; i < 100000; i++) {
        uint32_t t;

        asm volatile("1: ldrexd r2, r3, [%1]\n\t"
                     "adds r2, r2, #0x40000001\n\tadc r3, r3, #0\n\t"
                     "strexd %0, r2, r3, [%1]\n\tcmp %0, #0\n\tbne 1b"
                     : "=&r"(t) : "r"(&counter64)
                     : "r2", "r3", "cc", "memory");
        asm volatile("1: ldrex r2, [%1]\n\tadd r2, r2, #3\n\t"
                     "strex %0, r2, [%1]\n\tcmp %0, #0\n\tbne 1b"
                     : "=&r"(t) : "r"(&counter32) : "r2", "cc", "memory");
    }
    return NULL;
}

static void test_atomic(void)
{
    pthread_t t[4];

    for (int i = 0; i < 4; i++) {
        assert(pthread_create(&t[i], NULL, add_thread, NULL) == 0);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(t[i], NULL);
    }
    check("counter64", counter64, (uint32_t)(400000ull * 0x40000001),
          __LINE__);
    check("counter64", counter64 >> 32, (400000ull * 0x40000001) >> 32,
          __LINE__);
    check("counter32", counter32, 1200000, __LINE__);
}

int main(void)
{
    struct sigaction sa = { .sa_sigaction = handler, .sa_flags = SA_SIGINFO };

    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    test_mul();
    test_switch();
    test_faults();
    test_atomic();
    /* Again, now that this process has had threads. */
    test_faults();
    return errors != 0;
}
