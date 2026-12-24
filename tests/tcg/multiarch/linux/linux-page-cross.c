/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Straight-line code that runs from one page into the next.
 *
 * An emulator may translate such code as one block.  Then the block depends
 * on both pages: it must go when either is written, unmapped or loses its
 * permission to execute, and a fault that an instruction of the second page
 * takes, or that fetching it takes, must be reported at that instruction,
 * with the registers as the instructions before it left them.
 *
 * The code is COUNT instructions that each add to the first argument, which
 * the function returns; optionally one of them is a load from the address in
 * the second argument instead.  It is placed so that SPLIT instructions are
 * in the first page.
 */
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#if defined(__riscv) && __riscv_xlen == 64

#define INSN_ADD(imm)  (0x00050513u | (uint32_t)(imm) << 20)  /* addi a0 */
#define INSN_LOAD      0x0005b603u                            /* ld a2, 0(a1) */
#define INSN_RET       0x00008067u
#define UC_REG0(uc)    ((uc)->uc_mcontext.__gregs[10])
#define UC_PC(uc)      ((uc)->uc_mcontext.__gregs[REG_PC])
/* c.addi a0, 1: an instruction of two bytes, to shift the others by. */
#define HAVE_SHORT     1
#define SHORT_LEN      2
#define SHORT_ADD1     0x0505u

#elif defined(__powerpc64__) && _CALL_ELF == 2

#include <asm/ptrace.h>
#define INSN_ADD(imm)  (0x38630000u | (imm))                  /* addi 3, 3 */
#define INSN_LOAD      0xe8a40000u                            /* ld 5, 0(4) */
#define INSN_RET       0x4e800020u
#define UC_REG0(uc)    ((uc)->uc_mcontext.gp_regs[3])
#define UC_PC(uc)      ((uc)->uc_mcontext.gp_regs[PT_NIP])
/*
 * qemu-ppc64le reports a fault on fetching an instruction with the address
 * of the last data fault, so that address is not checked here.
 */
#define FETCH_ADDR_UNRELIABLE 1

#elif defined(__arm__)

#define INSN_ADD(imm)  (0xe2800000u | (imm))                  /* add r0, r0 */
#define INSN_LOAD      0xe5912000u                            /* ldr r2, [r1] */
#define INSN_RET       0xe12fff1eu                            /* bx lr */
#define UC_REG0(uc)    ((uc)->uc_mcontext.arm_r0)
#define UC_PC(uc)      ((uc)->uc_mcontext.arm_pc)

#else
#define SKIP 1
#endif

#ifdef SKIP
int main(void)
{
    return 0;
}
#else

#ifndef FETCH_ADDR_UNRELIABLE
#define FETCH_ADDR_UNRELIABLE 0
#endif

#ifndef HAVE_SHORT
#define HAVE_SHORT 0
#define SHORT_LEN  0
#define SHORT_ADD1 0
#endif

#define COUNT  40
#define SPLIT  17

typedef unsigned long (*fn)(unsigned long, void *);

static long page;
static uint8_t *map;            /* three pages for code, then one for data */
static int failures;

static sigjmp_buf jmp;
/* Written by the signal handler, read after siglongjmp(). */
static volatile unsigned long sig_pc, sig_reg0, sig_addr;
static volatile int sig_no;

static void handler(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = ucv;

    sig_no = sig;
    sig_pc = UC_PC(uc);
    sig_reg0 = UC_REG0(uc);
    sig_addr = (unsigned long)si->si_addr;
    siglongjmp(jmp, 1);
}

static void check(const char *what, unsigned long got, unsigned long want)
{
    if (got != want) {
        printf("FAIL %s: got 0x%lx, want 0x%lx\n", what, got, want);
        failures++;
    }
}

static void put(uint8_t *p, uint32_t insn)
{
    memcpy(p, &insn, 4);
}

/*
 * Write the code so that the instruction with index @split starts @shift
 * bytes before page @pg + 1.  Instruction @load, if not negative, is the load.
 * Return the address of instruction 0.
 */
static uint8_t *emit(int pg, int split, int shift, int count, int load)
{
    uint8_t *boundary = map + (pg + 1) * page;
    uint8_t *start = boundary - 4 * split - shift;
    uint8_t *p = start;

    for (int i = 0; i < count; i++, p += 4) {
        put(p, i == load ? INSN_LOAD : INSN_ADD(1));
    }
    put(p, INSN_RET);
    return start;
}

static void flush(void)
{
    __builtin___clear_cache((char *)map, (char *)map + 3 * page);
}

static unsigned long call(uint8_t *code, unsigned long arg, void *addr)
{
    return ((fn)code)(arg, addr);
}

/*
 * Run the code with @arg as the address it loads from, expecting a fault at
 * instruction @at, whose address is @pc, for the address @addr: @arg for the
 * load, otherwise that of code.
 */
static void expect_fault(const char *what, uint8_t *code, void *arg,
                         unsigned long at, uint8_t *pc, void *addr)
{
    sig_no = 0;
    if (sigsetjmp(jmp, 1) == 0) {
        unsigned long r = call(code, 1000, arg);

        printf("FAIL %s: no fault, result %lu\n", what, r);
        failures++;
        return;
    }
    check(what, sig_no, SIGSEGV);
    check(what, sig_pc, (unsigned long)pc);
    check(what, sig_reg0, 1000 + at);
    if (addr == arg || !FETCH_ADDR_UNRELIABLE) {
        check(what, sig_addr, (unsigned long)addr);
    }
}

static void test_shift(int shift)
{
    uint8_t *second = map + page;
    uint8_t *data = map + 3 * page;
    uint8_t *code, *entry;
    unsigned long extra = 0;
    char what[64];

    /* How many instructions lie wholly in the first page. */
    int in_first = SPLIT;

    mprotect(map, 3 * page, PROT_READ | PROT_WRITE | PROT_EXEC);
    memset(map, 0, 3 * page);
    code = entry = emit(0, SPLIT, shift, COUNT, -1);
    if (shift) {
        /*
         * A short instruction first, so that instruction SPLIT - 1 of the
         * others ends at the boundary less @shift, and instruction SPLIT
         * lies across it.
         */
        uint16_t s = SHORT_ADD1;

        entry = code - SHORT_LEN;
        memcpy(entry, &s, SHORT_LEN);
        extra = 1;
    }
    flush();

    snprintf(what, sizeof(what), "shift %d: first run", shift);
    for (int i = 0; i < 3; i++) {
        check(what, call(entry, 5, data), 5 + COUNT + extra);
    }

    /* Change an instruction of the second page, then one of the first. */
    snprintf(what, sizeof(what), "shift %d: write second page", shift);
    put(code + 4 * (SPLIT + 3), INSN_ADD(7));
    flush();
    check(what, call(entry, 5, data), 5 + COUNT + extra + 6);

    snprintf(what, sizeof(what), "shift %d: write first page", shift);
    put(code + 4 * 2, INSN_ADD(100));
    flush();
    check(what, call(entry, 5, data), 5 + COUNT + extra + 6 + 99);

    /* The instruction that crosses, or the first of the second page. */
    snprintf(what, sizeof(what), "shift %d: write at boundary", shift);
    put(code + 4 * SPLIT, INSN_ADD(11));
    flush();
    check(what, call(entry, 5, data), 5 + COUNT + extra + 6 + 99 + 10);

    /* Restore, and make an instruction of the second page fault. */
    emit(0, SPLIT, shift, COUNT, SPLIT + 5);
    flush();
    snprintf(what, sizeof(what), "shift %d: load succeeds", shift);
    check(what, call(entry, 1000, data), 1000 + COUNT + extra - 1);
    mprotect(data, page, PROT_NONE);
    snprintf(what, sizeof(what), "shift %d: load faults", shift);
    for (int i = 0; i < 2; i++) {
        expect_fault(what, entry, data, SPLIT + 5 + extra,
                     code + 4 * (SPLIT + 5), data);
    }
    mprotect(data, page, PROT_READ | PROT_WRITE);

    /* The second page loses its permissions, after the code has run. */
    emit(0, SPLIT, shift, COUNT, -1);
    flush();
    snprintf(what, sizeof(what), "shift %d: before mprotect", shift);
    check(what, call(entry, 5, data), 5 + COUNT + extra);

    static const int prots[] = { PROT_NONE, PROT_READ, PROT_READ | PROT_WRITE };
    for (int i = 0; i < 3; i++) {
        mprotect(second, page, prots[i]);
        snprintf(what, sizeof(what), "shift %d: second page prot %d",
                 shift, prots[i]);
        /*
         * The instruction that reaches the second page is where the fault
         * is; the address is the first byte that cannot be fetched.
         */
        expect_fault(what, entry, data, in_first + extra,
                     code + 4 * in_first, second);
        mprotect(second, page, PROT_READ | PROT_WRITE | PROT_EXEC);
        snprintf(what, sizeof(what), "shift %d: second page back", shift);
        check(what, call(entry, 5, data), 5 + COUNT + extra);
    }

    /* The second page goes, and comes back with other code. */
    munmap(second, page);
    snprintf(what, sizeof(what), "shift %d: second page unmapped", shift);
    expect_fault(what, entry, data, in_first + extra,
                 code + 4 * in_first, second);
    if (mmap(second, page, PROT_READ | PROT_WRITE | PROT_EXEC,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != second) {
        perror("mmap");
        exit(2);
    }
    if (shift) {
        /* The first half of the instruction across the boundary remains. */
        uint32_t insn = INSN_ADD(1);

        memcpy(second, (uint8_t *)&insn + shift, 4 - shift);
        for (uint8_t *p = second + 4 - shift; p < code + 4 * COUNT; p += 4) {
            put(p, INSN_ADD(3));
        }
        put(code + 4 * COUNT, INSN_RET);
        flush();
        snprintf(what, sizeof(what), "shift %d: second page new", shift);
        check(what, call(entry, 5, data),
              5 + extra + SPLIT + 1 + 3 * (COUNT - SPLIT - 1));
    } else {
        for (int i = SPLIT; i < COUNT; i++) {
            put(code + 4 * i, INSN_ADD(3));
        }
        put(code + 4 * COUNT, INSN_RET);
        flush();
        snprintf(what, sizeof(what), "shift %d: second page new", shift);
        check(what, call(entry, 5, data), 5 + SPLIT + 3 * (COUNT - SPLIT));
    }
}

/* Code that fills the second page and so runs through three pages. */
static void test_three_pages(void)
{
    int count = SPLIT + page / 4 + 9;
    uint8_t *third = map + 2 * page;
    uint8_t *data = map + 3 * page;
    uint8_t *code;

    mprotect(map, 3 * page, PROT_READ | PROT_WRITE | PROT_EXEC);
    memset(map, 0, 3 * page);
    code = emit(0, SPLIT, 0, count, -1);
    flush();
    check("three pages", call(code, 5, data), 5 + count);
    check("three pages again", call(code, 5, data), 5 + count);

    put(third + 4 * 3, INSN_ADD(50));
    flush();
    check("three pages: write third", call(code, 5, data), 5 + count + 49);

    mprotect(third, page, PROT_NONE);
    expect_fault("three pages: third page gone", code, data,
                 SPLIT + page / 4, third, third);
    mprotect(third, page, PROT_READ | PROT_WRITE | PROT_EXEC);
    check("three pages: third page back", call(code, 5, data),
          5 + count + 49);
}

int main(void)
{
    struct sigaction sa = { .sa_sigaction = handler, .sa_flags = SA_SIGINFO };

    page = sysconf(_SC_PAGESIZE);
    map = mmap(NULL, 4 * page, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map == MAP_FAILED) {
        perror("mmap");
        return 2;
    }
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);

    for (int rep = 0; rep < 2; rep++) {
        test_shift(0);
        if (HAVE_SHORT) {
            test_shift(2);
        }
        test_three_pages();
    }

    if (failures) {
        printf("%d failures\n", failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
#endif
