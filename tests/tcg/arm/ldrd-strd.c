/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * LDRD and STRD at every alignment.
 *
 * In user mode both are one 64-bit host access at any address that is a
 * multiple of 4.  Check the values at addresses that are 0 and 4 mod 8, the
 * registers and the address at each fault, that a load which faults changes
 * neither register, that an access to an 8-aligned doubleword is atomic, and
 * that at an address that is 4 mod 8 each word is: within a cache line, across
 * two, and across two pages.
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
    uint32_t addr, r[16];
} got;
static int errors;

static void handler(int sig, siginfo_t *si, void *uc_)
{
    ucontext_t *uc = uc_;

    got.sig = sig;
    got.addr = (uintptr_t)si->si_addr;
    memcpy(got.r, &uc->uc_mcontext.arm_r0, sizeof(got.r));
    siglongjmp(jb, 1);
}

static void check(const char *what, uint32_t is, uint32_t want, int line)
{
    if (is != want) {
        printf("line %d: %s is 0x%x, not 0x%x\n", line, what, is, want);
        errors++;
    }
}

#define CHECK(what, is, want)  check(what, is, want, __LINE__)

/* r0 = base, r6 and r7 = the pair.  The access must fault. */
#define FAULT(base, insn, want_sig, want_addr) do {                     \
        if (!sigsetjmp(jb, 1)) {                                        \
            register uint32_t r0 asm("r0") = (base);                    \
            register uint32_t r6 asm("r6") = 0x66660006;                \
            register uint32_t r7 asm("r7") = 0x77770007;                \
            asm volatile(insn "\n\tmov r6, #0\n\tmov r7, #0"            \
                         : "+r"(r0), "+r"(r6), "+r"(r7)                 \
                         : : "cc", "memory");                           \
            printf("line %d: no fault\n", __LINE__);                    \
            errors++;                                                   \
        } else {                                                        \
            CHECK("signal", got.sig, want_sig);                         \
            CHECK("address", got.addr, want_addr);                      \
            CHECK("r0", got.r[0], base);                                \
            CHECK("r6", got.r[6], 0x66660006);                          \
            CHECK("r7", got.r[7], 0x77770007);                          \
        }                                                               \
    } while (0)

static void load(const void *p, uint32_t *lo, uint32_t *hi)
{
    register uint32_t r6 asm("r6"), r7 asm("r7");

    asm volatile("ldrd r6, r7, [%2]" : "=&r"(r6), "=&r"(r7) : "r"(p)
                 : "memory");
    *lo = r6;
    *hi = r7;
}

static void store(void *p, uint32_t lo, uint32_t hi)
{
    register uint32_t r6 asm("r6") = lo, r7 asm("r7") = hi;

    asm volatile("strd r6, r7, [%2]" : : "r"(r6), "r"(r7), "r"(p)
                 : "memory");
}

static void test_values(void)
{
    static uint32_t buf[8] __attribute__((aligned(8)));

    for (int ofs = 0; ofs < 5; ofs++) {
        uint32_t lo, hi;

        for (int i = 0; i < 8; i++) {
            buf[i] = 0x01010101 * (i + 1);
        }
        load(&buf[ofs], &lo, &hi);
        CHECK("low word", lo, 0x01010101 * (ofs + 1));
        CHECK("high word", hi, 0x01010101 * (ofs + 2));

        store(&buf[ofs + 1], 0xaaaa0000 + ofs, 0xbbbb0000 + ofs);
        for (int i = 0; i < 8; i++) {
            uint32_t want = i == ofs + 1 ? 0xaaaa0000 + ofs
                          : i == ofs + 2 ? 0xbbbb0000 + ofs
                          : 0x01010101 * (i + 1);
            CHECK("memory", buf[i], want);
        }
    }

    /* The base register is also the first or the second of the pair. */
    for (int ofs = 0; ofs < 2; ofs++) {
        register uint32_t r2 asm("r2") = (uintptr_t)&buf[ofs];
        register uint32_t r3 asm("r3") = 0;
        uint32_t lo, hi;

        buf[ofs] = 0x11112222;
        buf[ofs + 1] = 0x33334444;
        asm volatile("ldrd r2, r3, [r2]" : "+r"(r2), "+r"(r3) : : "memory");
        lo = r2;
        hi = r3;
        CHECK("low word", lo, 0x11112222);
        CHECK("high word", hi, 0x33334444);

        r2 = 0;
        r3 = (uintptr_t)&buf[ofs];
        asm volatile("ldrd r2, r3, [r3]" : "+r"(r2), "+r"(r3) : : "memory");
        lo = r2;
        hi = r3;
        CHECK("low word", lo, 0x11112222);
        CHECK("high word", hi, 0x33334444);
    }

    /* Offsets, and the base written back. */
    for (int ofs = 0; ofs < 2; ofs++) {
        register uint32_t r0 asm("r0") = (uintptr_t)&buf[ofs];
        register uint32_t r6 asm("r6") = 0x12340000 + ofs;
        register uint32_t r7 asm("r7") = 0x56780000 + ofs;
        uint32_t base, lo, hi;

        asm volatile("strd r6, r7, [r0, #8]!\n\t"
                     "mov r6, #0\n\tmov r7, #0\n\t"
                     "ldrd r6, r7, [r0], #-4"
                     : "+r"(r0), "+r"(r6), "+r"(r7) : : "memory");
        base = r0;
        lo = r6;
        hi = r7;
        CHECK("base", base, (uintptr_t)&buf[ofs + 1]);
        CHECK("low word", lo, 0x12340000 + ofs);
        CHECK("high word", hi, 0x56780000 + ofs);
        CHECK("memory", buf[ofs + 2], 0x12340000 + ofs);
        CHECK("memory", buf[ofs + 3], 0x56780000 + ofs);
    }
}

static void test_faults(void)
{
    long page = sysconf(_SC_PAGESIZE);
    uint8_t *m = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint32_t a = (uintptr_t)m, end = a + page;

    assert(m != MAP_FAILED);
    assert(mprotect(m + page, page, PROT_NONE) == 0);

    /* Not a multiple of 4. */
    for (int i = 1; i < 8; i++) {
        if (i != 4) {
            FAULT(a + i, "ldrd r6, r7, [r0]", SIGBUS, a + i);
            FAULT(a + i, "strd r6, r7, [r0]", SIGBUS, a + i);
            FAULT(a + i, "ldrd r6, r7, [r0, #16]", SIGBUS, a + i + 16);
            FAULT(a + i, "strd r6, r7, [r0, #-8]", SIGBUS, a + i - 8);
        }
    }

    /* The second word is not mapped: the first register must not change. */
    FAULT(end - 4, "ldrd r6, r7, [r0]", SIGSEGV, end);
    FAULT(end - 4, "strd r6, r7, [r0]", SIGSEGV, end);
    FAULT(end - 20, "ldrd r6, r7, [r0, #16]", SIGSEGV, end);
    /* Neither word is. */
    FAULT(end, "ldrd r6, r7, [r0]", SIGSEGV, end);
    FAULT(end + 4, "strd r6, r7, [r0]", SIGSEGV, end + 4);
    FAULT(end - 8, "ldrd r6, r7, [r0, #8]", SIGSEGV, end);

    /* Both words are, and they are the last of the page. */
    store(m + page - 8, 0x89abcdef, 0x01234567);
    {
        uint32_t lo, hi;

        load(m + page - 8, &lo, &hi);
        CHECK("low word", lo, 0x89abcdef);
        CHECK("high word", hi, 0x01234567);
    }
    assert(munmap(m, 2 * page) == 0);
}

/*
 * A doubleword that is 8-aligned is read and written as a whole: a reader
 * never sees one word of an old value and one of a new.
 */
static uint32_t shared[2] __attribute__((aligned(8)));
static volatile int stop;

static void *writer(void *arg)
{
    uint32_t v = 0;

    while (!stop) {
        store(shared, v, ~v);
        v += 0x9e3779b9;
    }
    return NULL;
}

static void test_atomic(void)
{
    pthread_t th;
    int torn = 0;

    store(shared, 0, ~0u);
    assert(pthread_create(&th, NULL, writer, NULL) == 0);
    for (int i = 0; i < 20000000; i++) {
        uint32_t lo, hi;

        load(shared, &lo, &hi);
        torn += lo != ~hi;
    }
    stop = 1;
    pthread_join(th, NULL);
    CHECK("torn doublewords", torn, 0);
}

/*
 * At an address that is 4 mod 8 only each word is atomic.  The host access
 * is still one of 8 bytes, which may cross a cache line or a page, so check
 * that no reader sees a word made of two values, against a writer and with
 * a reader that use either LDRD and STRD or single words.  Every byte of a
 * word that the writer stores is the same.
 */
static uint8_t *word_ptr;
static int word_writer_strd;

static uint32_t load_word(const void *p)
{
    uint32_t r;

    asm volatile("ldr %0, [%1]" : "=&r"(r) : "r"(p) : "memory");
    return r;
}

static void store_word(void *p, uint32_t v)
{
    asm volatile("str %0, [%1]" : : "r"(v), "r"(p) : "memory");
}

static void *word_writer(void *arg)
{
    uint32_t i = 0;

    while (!stop) {
        uint32_t lo = 0x01010101 * (i & 0xff);
        uint32_t hi = 0x01010101 * ((i * 7 + 3) & 0xff);

        if (word_writer_strd) {
            store(word_ptr, lo, hi);
        } else {
            store_word(word_ptr, lo);
            store_word(word_ptr + 4, hi);
        }
        i++;
    }
    return NULL;
}

static int word_is_torn(uint32_t w)
{
    return w != 0x01010101 * (w & 0xff);
}

static void test_word_atomic(void)
{
    long page = sysconf(_SC_PAGESIZE);
    uint8_t *m = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    /* Within a cache line, across two, and across two pages. */
    const long ofs[] = { 4, 60, page - 4 };

    assert(m != MAP_FAILED);
    for (int o = 0; o < 3; o++) {
        /* 1: STR and LDRD, 2: STRD and LDR, 3: STRD and LDRD. */
        for (int mode = 1; mode < 4; mode++) {
            pthread_t th;
            int torn = 0;

            word_ptr = m + ofs[o];
            word_writer_strd = mode & 2;
            stop = 0;
            store(word_ptr, 0, 0);
            assert(pthread_create(&th, NULL, word_writer, NULL) == 0);
            for (int i = 0; i < 3000000; i++) {
                uint32_t lo, hi;

                if (mode & 1) {
                    load(word_ptr, &lo, &hi);
                } else {
                    lo = load_word(word_ptr);
                    hi = load_word(word_ptr + 4);
                }
                torn += word_is_torn(lo) + word_is_torn(hi);
            }
            stop = 1;
            pthread_join(th, NULL);
            if (torn) {
                printf("offset %ld, mode %d:\n", ofs[o], mode);
            }
            CHECK("torn words", torn, 0);
        }
    }
    assert(munmap(m, 2 * page) == 0);
}

int main(void)
{
    struct sigaction sa = {
        .sa_sigaction = handler,
        .sa_flags = SA_SIGINFO | SA_NODEFER,
    };

    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);

    test_values();
    test_faults();
    test_atomic();
    test_word_atomic();

    if (errors) {
        printf("%d errors\n", errors);
        return 1;
    }
    printf("ok\n");
    return 0;
}
