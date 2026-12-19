/*
 * The two halves of a 64x64 bit product, with other insns between the two
 * multiplications, some of which change an operand.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <ucontext.h>

static int failures;
static volatile int faults;   /* changed by the signal handler */

static void handler(int sig, siginfo_t *si, void *vuc)
{
    ucontext_t *uc = vuc;

    faults++;
    uc->uc_mcontext.gp_regs[32] += 4;
}

/* From 32-bit parts, so that this does not use the insns under test. */
static uint64_t mul_hi(uint64_t a, uint64_t b)
{
    uint64_t al = (uint32_t)a, ah = a >> 32, bl = (uint32_t)b, bh = b >> 32;
    uint64_t mid = ah * bl + (al * bl >> 32);
    uint64_t mid2 = al * bh + (uint32_t)mid;

    return ah * bh + (mid >> 32) + (mid2 >> 32);
}

static uint64_t mul_lo(uint64_t a, uint64_t b)
{
    uint64_t al = (uint32_t)a, ah = a >> 32, bl = (uint32_t)b, bh = b >> 32;

    return al * bl + ((ah * bl + al * bh) << 32);
}

static uint64_t mul_shi(uint64_t a, uint64_t b)
{
    return mul_hi(a, b) - ((int64_t)a < 0 ? b : 0) - ((int64_t)b < 0 ? a : 0);
}

/* a: r9, b: r10, results: r11 and r12, scratch: r7 and r8 */
#define CASE(NAME, INSNS, WANT_X, WANT_Y)                               \
    do {                                                                \
        register uint64_t r9 asm("r9") = a;                             \
        register uint64_t r10 asm("r10") = b;                           \
        register uint64_t r11 asm("r11");                               \
        register uint64_t r12 asm("r12");                               \
        uint64_t x, y;                                                  \
        asm volatile(INSNS                                              \
                     : "+r"(r9), "+r"(r10), "=&r"(r11), "=&r"(r12)      \
                     : [mem] "b"(&mem), [bad] "b"(bad)                  \
                     : "r7", "r8", "cr0", "xer", "memory");             \
        x = r11;                                                        \
        y = r12;                                                        \
        if (x != (WANT_X) || y != (WANT_Y)) {                           \
            printf("FAIL: %s a=%llx b=%llx: %llx %llx\n", NAME,         \
                   (long long)a, (long long)b, (long long)x,            \
                   (long long)y);                                       \
            failures++;                                                 \
        }                                                               \
    } while (0)

static void test(uint64_t a, uint64_t b, void *bad)
{
    uint64_t mem = a ^ 0x123456789abcdefull;
    uint64_t lo = mul_lo(a, b), hi = mul_hi(a, b);

    CASE("lo hi", "mulld 11,9,10\n mulhdu 12,9,10\n", lo, hi);
    CASE("hi lo", "mulhdu 12,9,10\n mulld 11,9,10\n", lo, hi);
    CASE("swapped", "mulld 11,9,10\n mulhdu 12,10,9\n", lo, hi);
    CASE("square", "mulld 11,9,9\n mulhdu 12,9,9\n",
         mul_lo(a, a), mul_hi(a, a));
    CASE("a changed", "mulld 11,9,10\n addi 9,9,1\n mulhdu 12,9,10\n",
         lo, mul_hi(a + 1, b));
    CASE("b loaded", "mulhdu 12,9,10\n ld 10,0(%[mem])\n mulld 11,9,10\n",
         mul_lo(a, mem), hi);
    CASE("first writes b", "mulld 10,9,10\n mulhdu 12,9,10\n mr 11,10\n",
         lo, mul_hi(a, lo));
    CASE("second writes a", "mulld 11,9,10\n mulhdu 9,9,10\n mr 12,9\n",
         lo, hi);
    CASE("a changed and back",
         "mulld 11,9,10\n addi 9,9,1\n addi 9,9,-1\n mulhdu 12,9,10\n",
         lo, hi);
    CASE("lo reused", "mulld 11,9,10\n mr 8,11\n li 11,0\n"
         "mulhdu 12,9,10\n mr 11,8\n", lo, hi);
    CASE("hi in between", "mulhdu 12,9,10\n mulhdu 7,10,10\n"
         "mulld 11,9,10\n xor 12,12,7\n", lo, hi ^ mul_hi(b, b));
    CASE("three", "mulld 11,9,10\n mulhdu 12,9,10\n mulld 7,9,10\n"
         "mulhdu 8,9,10\n xor 11,11,12\n xor 12,7,8\n", lo ^ hi, lo ^ hi);
    CASE("signed", "mulld 11,9,10\n mulhd 12,9,10\n", lo, mul_shi(a, b));
    CASE("both high", "mulhdu 11,9,10\n mulhd 12,9,10\n", hi, mul_shi(a, b));
    CASE("32 bit", "mullw 11,9,10\n mulhwu 12,9,10\n clrldi 12,12,32\n",
         (int64_t)(int32_t)a * (int32_t)b,
         (uint64_t)(uint32_t)a * (uint32_t)b >> 32);
    CASE("branch", "mulld 11,9,10\n cmpdi 9,0\n beq 1f\n addi 10,10,1\n"
         "1: mulhdu 12,9,10\n", lo, mul_hi(a, a ? b + 1 : b));
    CASE("record", "mulld. 11,9,10\n mulhdu. 12,9,10\n", lo, hi);
    CASE("fault", "mulld 11,9,10\n ld 8,0(%[bad])\n mulhdu 12,9,10\n",
         lo, hi);
    CASE("fault, hi first",
         "mulhdu 12,9,10\n std 9,0(%[bad])\n mulld 11,9,10\n", lo, hi);
}

#define N 8

/* res[0..N] = a[0..N-1] * b: a row of low halves, then one of high halves */
static void __attribute__((noinline))
mul_row(uint64_t *res, const uint64_t *a, uint64_t b, void *ptr)
{
    asm volatile(
        "ld 14,0(%[a])\n ld 15,8(%[a])\n ld 16,16(%[a])\n ld 17,24(%[a])\n"
        "ld 18,32(%[a])\n ld 19,40(%[a])\n ld 20,48(%[a])\n ld 21,56(%[a])\n"
        "mulld 22,14,%[b]\n mulld 23,15,%[b]\n mulld 24,16,%[b]\n"
        "mulld 25,17,%[b]\n mulld 26,18,%[b]\n mulld 27,19,%[b]\n"
        "mulld 28,20,%[b]\n mulld 29,21,%[b]\n"
        "std 22,0(%[r])\n"
        "ld 0,0(%[p])\n"               /* may fault */
        "mulhdu 0,14,%[b]\n addc 23,23,0\n"
        "mulhdu 0,15,%[b]\n adde 24,24,0\n"
        "mulhdu 0,16,%[b]\n adde 25,25,0\n"
        "mulhdu 0,17,%[b]\n adde 26,26,0\n"
        "mulhdu 0,18,%[b]\n adde 27,27,0\n"
        "mulhdu 0,19,%[b]\n adde 28,28,0\n"
        "mulhdu 0,20,%[b]\n adde 29,29,0\n"
        "mulhdu 0,21,%[b]\n addze 22,0\n"
        "std 23,8(%[r])\n std 24,16(%[r])\n std 25,24(%[r])\n"
        "std 26,32(%[r])\n std 27,40(%[r])\n std 28,48(%[r])\n"
        "std 29,56(%[r])\n std 22,64(%[r])\n"
        : : [r] "b"(res), [a] "b"(a), [b] "r"(b), [p] "b"(ptr)
        : "r0", "r14", "r15", "r16", "r17", "r18", "r19", "r20", "r21",
          "r22", "r23", "r24", "r25", "r26", "r27", "r28", "r29", "xer",
          "memory");
}

static void test_row(const uint64_t *a, uint64_t b, void *ptr)
{
    uint64_t res[N + 1], carry = 0;

    mul_row(res, a, b, ptr);
    for (int i = 0; i <= N; i++) {
        uint64_t lo = i < N ? mul_lo(a[i], b) : 0;
        uint64_t want = lo + carry;

        carry = (i < N ? mul_hi(a[i], b) : 0) + (want < lo);
        if (res[i] != want) {
            printf("FAIL: row word %d: %llx, not %llx\n", i,
                   (long long)res[i], (long long)want);
            failures++;
        }
    }
}

int main(void)
{
    static const uint64_t edge[] = {
        0, 1, 2, 0xffffffff, 0x100000000ull, 0x7fffffffffffffffull,
        0x8000000000000000ull, -2ull, -1ull,
    };
    const int n = sizeof(edge) / sizeof(edge[0]);
    struct sigaction sa = { .sa_sigaction = handler, .sa_flags = SA_SIGINFO };
    void *bad = mmap(NULL, 65536, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS,
                     -1, 0);
    uint64_t x = 88172645463325252ull;

    sigaction(SIGSEGV, &sa, NULL);
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            test(edge[i], edge[j], bad);
        }
    }
    for (int i = 0; i < 500; i++) {
        uint64_t v[N + 1];

        for (int j = 0; j <= N; j++) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            v[j] = (x & 7) ? x : -1ull;
        }
        test(v[0], v[1], bad);
        test_row(v, v[N], i & 1 ? bad : v);
    }
    if (faults != 2 * (n * n + 500) + 250) {
        printf("FAIL: %d faults\n", faults);
        failures++;
    }
    printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
