/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Registers in the signal frame of a fault, after random straight-line code.
 *
 * Each program is one block: instructions that set registers (also to
 * constants), loads and stores that succeed, and at the end one that faults.
 * More registers are live than a host has, so some get spilled.  The signal
 * handler compares every register with a model that has run the same program.
 *
 * The accesses that succeed go to a data page, to the page that holds the
 * program, or to a page with other code that has been executed.  If the
 * emulator write-protects pages with translated code, the last two make a
 * store fault in the emulator, which must then retry it.
 */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

/* ADDI is only used to move the base addresses. */
enum op { LI, ADD, XOR, LD, LWU, LBU, SD, SB, NR_OPS, ADDI };

#if defined(__riscv) && __riscv_xlen == 64

/* x30 and x31 are the addresses for accesses that fail and succeed. */
static const uint8_t regno[] = {
    5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20,
    21, 22, 23, 24, 25, 26, 27, 28, 29,
};
#define BAD   30
#define GOOD  31
#define INSN_RET  0x00008067
#define UC_REG(uc, n)  ((uc)->uc_mcontext.__gregs[n])
#define UC_PC(uc)      ((uc)->uc_mcontext.__gregs[REG_PC])

static uint32_t encode(enum op op, int d, int a, int b, int imm)
{
    switch (op) {
    case LI:
        return 0x13 | d << 7 | (uint32_t)imm << 20;
    case ADDI:
        return 0x13 | d << 7 | a << 15 | (uint32_t)imm << 20;
    case ADD:
        return 0x33 | d << 7 | a << 15 | b << 20;
    case XOR:
        return 0x4033 | d << 7 | a << 15 | b << 20;
    case LD:
        return 0x3003 | d << 7 | a << 15 | imm << 20;
    case LWU:
        return 0x6003 | d << 7 | a << 15 | imm << 20;
    case LBU:
        return 0x4003 | d << 7 | a << 15 | imm << 20;
    case SD:
        return 0x3023 | (imm & 31) << 7 | a << 15 | d << 20 | (imm >> 5) << 25;
    case SB:
        return 0x0023 | (imm & 31) << 7 | a << 15 | d << 20 | (imm >> 5) << 25;
    default:
        abort();
    }
}

/* Load x5 to x31 from regs[], then run the code at the first argument. */
asm(".text\n.globl run\n.type run, @function\n"
    "run: addi sp, sp, -112\n"
    ".irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11\n"
    "  sd s\\n, 8 * \\n(sp)\n.endr\n"
    "  sd ra, 96(sp)\n"
    "  mv ra, a0\n  mv a0, a1\n"
    ".irp n, 5, 6, 7, 8, 9, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, "
    "23, 24, 25, 26, 27, 28, 29, 30, 31\n"
    "  ld x\\n, 8 * \\n(a0)\n.endr\n"
    "  ld a0, 80(a0)\n"
    "  jr ra\n"
    ".globl run_exit\nrun_exit:\n"
    ".irp n, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11\n"
    "  ld s\\n, 8 * \\n(sp)\n.endr\n"
    "  ld ra, 96(sp)\n  addi sp, sp, 112\n  ret\n"
    ".size run, . - run\n");

#elif defined(__powerpc64__) && _CALL_ELF == 2

#include <asm/ptrace.h>

static const uint8_t regno[] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 15, 16, 17, 18, 19,
    20, 21, 22, 23, 24, 25, 26, 27, 28, 29,
};
#define BAD   30
#define GOOD  31
#define INSN_RET  0x4e800020
#define UC_REG(uc, n)  ((uc)->uc_mcontext.gp_regs[n])
#define UC_PC(uc)      ((uc)->uc_mcontext.gp_regs[PT_NIP])

static uint32_t encode(enum op op, int d, int a, int b, int imm)
{
    imm &= 0xffff;
    switch (op) {
    case LI:
        return 14u << 26 | d << 21 | imm;
    case ADDI:
        return 14u << 26 | d << 21 | a << 16 | imm;
    case ADD:
        return 31u << 26 | d << 21 | a << 16 | b << 11 | 266 << 1;
    case XOR:
        return 31u << 26 | a << 21 | d << 16 | b << 11 | 316 << 1;
    case LD:
        return 58u << 26 | d << 21 | a << 16 | imm;
    case LWU:
        return 32u << 26 | d << 21 | a << 16 | imm;
    case LBU:
        return 34u << 26 | d << 21 | a << 16 | imm;
    case SD:
        return 62u << 26 | d << 21 | a << 16 | imm;
    case SB:
        return 38u << 26 | d << 21 | a << 16 | imm;
    default:
        abort();
    }
}

/* Load r3 to r12 and r14 to r31 from regs[], then run the code. */
asm(".text\n.globl run\n.type run, @function\n"
    "run: mflr 0\n  std 0, 16(1)\n  stdu 1, -192(1)\n"
    ".irp n, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, "
    "30, 31\n"
    "  std \\n, 8 * \\n - 64(1)\n.endr\n"
    "  mtctr 3\n  mr 3, 4\n"
    ".irp n, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 15, 16, 17, 18, 19, 20, 21, "
    "22, 23, 24, 25, 26, 27, 28, 29, 30, 31\n"
    "  ld \\n, 8 * \\n(3)\n.endr\n"
    "  ld 3, 24(3)\n"
    "  bctr\n"
    ".globl run_exit\nrun_exit:\n"
    ".irp n, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, "
    "30, 31\n"
    "  ld \\n, 8 * \\n - 64(1)\n.endr\n"
    "  addi 1, 1, 192\n  ld 0, 16(1)\n  mtlr 0\n  blr\n"
    ".size run, . - run\n");

#else
#define UNSUPPORTED
#endif

#ifdef UNSUPPORTED
int main(void)
{
    printf("SKIP: no code generator for this architecture\n");
    return EXIT_SUCCESS;
}
#else

#define NREG  ((int)sizeof(regno))
#define PROGRAMS   3000
#define MAX_INSNS  60
#define SLOTS      16           /* doublewords that accesses can reach */
#define SLOT_OFS   2048         /* where they are in each page */

void run(void *code, uint64_t *regs);
extern char run_exit[];

static uint64_t model[32], mem[SLOTS];
static uint32_t *code, *other;
static uint64_t bad_addr, bad_pc;
static int program, good_page;
static volatile int failures, faults;
static uint64_t seed = 1;
/* How far the base registers are from the first slot now. */
static int base_ofs[2];

static unsigned rnd(unsigned n)
{
    seed = seed * 6364136223846793005ull + 1442695040888963407ull;
    return (seed >> 33) % n;
}

static void handler(int sig, siginfo_t *info, void *puc)
{
    ucontext_t *uc = puc;

    faults++;
    if (UC_PC(uc) != bad_pc || (uintptr_t)info->si_addr != bad_addr) {
        printf("program %d: fault at pc %lx address %lx, expected %lx %lx\n",
               program, (long)UC_PC(uc), (long)info->si_addr,
               (long)bad_pc, (long)bad_addr);
        exit(EXIT_FAILURE);
    }
    for (int i = 0; i < NREG + 2; i++) {
        int r = i < NREG ? regno[i] : i == NREG ? BAD : GOOD;
        uint64_t got = UC_REG(uc, r);
        if (got != model[r]) {
            printf("program %d, page %d: r%d is %lx, expected %lx\n", program,
                   good_page, r, (long)got, (long)model[r]);
            failures++;
        }
    }
    UC_PC(uc) = (uintptr_t)run_exit;
}

/*
 * Set every register from others set just before, so that the registers of
 * the host all hold values that are not in memory yet.
 */
static uint32_t *gen_pressure(uint32_t *p)
{
    int a = regno[0], b = regno[1], first = rnd(NREG);

    for (int i = 0; i < NREG; i++) {
        int d = regno[(first + i) % NREG];

        *p++ = encode(ADD, d, a, b, 0);
        model[d] = model[a] + model[b];
        b = a;
        a = d;
    }
    return p;
}

/* Append one random insn and run it on the model. */
static uint32_t *gen(uint32_t *p, int fault)
{
    enum op op = fault ? LD + rnd(NR_OPS - LD) : rnd(NR_OPS);
    int d = regno[rnd(NREG)], a = regno[rnd(NREG)], b = regno[rnd(NREG)];
    int imm = 0, ofs = 0;
    uint8_t *m;

    if (op == LI) {
        imm = (int)rnd(4096) - 2048;
    } else if (op >= LD) {
        a = fault ? BAD : GOOD;
        imm = rnd(SLOTS) * 8;
        if (op == LBU || op == SB) {
            imm += rnd(8);
        } else if (op == LWU) {
            imm += rnd(2) * 4;
        }
        if (rnd(2)) {
            /* Modify the base too. */
            int move = (int)rnd(64) * 8 - 256 - base_ofs[fault];

            *p++ = encode(ADDI, a, a, 0, move);
            base_ofs[fault] += move;
            model[a] += move;
        }
        ofs = base_ofs[fault];
    }
    *p = encode(op, d, a, b, imm - ofs);
    if (fault) {
        bad_pc = (uintptr_t)p;
        bad_addr = model[BAD] + imm - ofs;
        return p + 1;
    }

    m = (uint8_t *)mem + imm;
    switch (op) {
    case LI:
        model[d] = (int64_t)imm;
        break;
    case ADD:
        model[d] = model[a] + model[b];
        break;
    case XOR:
        model[d] = model[a] ^ model[b];
        break;
    case LD:
        memcpy(&model[d], m, 8);
        break;
    case LWU: {
        uint32_t w;
        memcpy(&w, m, 4);
        model[d] = w;
        break;
    }
    case LBU:
        model[d] = *m;
        break;
    case SD:
        memcpy(m, &model[d], 8);
        break;
    case SB:
        *m = model[d];
        break;
    default:
        abort();
    }
    return p + 1;
}

int main(void)
{
    struct sigaction sa = { .sa_sigaction = handler, .sa_flags = SA_SIGINFO };
    const int rwx = PROT_READ | PROT_WRITE | PROT_EXEC;
    const int priv = MAP_PRIVATE | MAP_ANONYMOUS;
    uint64_t regs[32], *page[3];
    void *bad;

    bad = mmap(NULL, 65536, PROT_NONE, priv, -1, 0);
    page[0] = mmap(NULL, 65536, PROT_READ | PROT_WRITE, priv, -1, 0);
    code = mmap(NULL, 65536, rwx, priv, -1, 0);
    other = mmap(NULL, 65536, rwx, priv, -1, 0);
    if (bad == MAP_FAILED || page[0] == MAP_FAILED || code == MAP_FAILED ||
        other == MAP_FAILED) {
        perror("mmap");
        return EXIT_FAILURE;
    }
    page[1] = (uint64_t *)code;
    page[2] = (uint64_t *)other;
    other[0] = INSN_RET;
    __builtin___clear_cache((char *)other, (char *)(other + 1));
    sigaction(SIGSEGV, &sa, NULL);

    for (program = 0; program < PROGRAMS; program++) {
        uint64_t *slots;
        uint32_t *p = code;

        good_page = program % 3;
        slots = page[good_page] + SLOT_OFS / 8;
        for (int i = 0; i < NREG; i++) {
            model[regno[i]] = ((uint64_t)rnd(1u << 31) << 33) ^ rnd(1u << 31);
        }
        model[BAD] = (uintptr_t)bad + SLOT_OFS;
        model[GOOD] = (uintptr_t)slots;
        memcpy(regs, model, sizeof(regs));
        for (int i = 0; i < SLOTS; i++) {
            slots[i] = mem[i] = ~(uint64_t)rnd(1u << 31) * 0x10001;
        }

        base_ofs[0] = base_ofs[1] = 0;
        for (int n = rnd(MAX_INSNS); n > 0; n--) {
            p = gen(p, 0);
        }
        if (program & 1) {
            p = gen_pressure(p);
            for (int n = rnd(4); n > 0; n--) {
                p = gen(p, 0);
            }
        }
        p = gen(p, 1);
        __builtin___clear_cache((char *)code, (char *)p);

        /* Have the other code page executed, after the stores above. */
        ((void (*)(void))other)();
        run(code, regs);

        if (faults != program + 1) {
            printf("program %d: %d faults\n", program, faults);
            return EXIT_FAILURE;
        }
        if (memcmp(slots, mem, sizeof(mem))) {
            printf("program %d, page %d: wrong memory contents\n",
                   program, good_page);
            failures++;
        }
        if (failures > 20) {
            break;
        }
    }
    printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
#endif
