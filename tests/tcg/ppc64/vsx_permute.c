/*
 * xxpermdi and xxsldwi: every immediate, with distinct registers and with
 * the target aliasing either source or both.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Words in register order: w[0] is the most significant. */
typedef struct {
    uint32_t w[4];
} V;

#define LOAD(R, P)  "lxvw4x " #R ", 0, %[" #P "]\n\t"

/* T, A and B are VSR numbers; A is loaded after B, so A wins if A == B. */
#define DEF(INSN, IMM, T, A, B)                                         \
static void INSN##_##IMM##_##T##_##A##_##B(V *t, const V *a, const V *b) \
{                                                                       \
    asm volatile(LOAD(B, b) LOAD(A, a)                                  \
                 #INSN " " #T ", " #A ", " #B ", " #IMM "\n\t"          \
                 /* Read T whole, as a vector insn does. */             \
                 "xxlor 10, " #T ", " #T "\n\t"                         \
                 "stxvw4x 10, 0, %[t]\n\t"                              \
                 : : [t] "b"(t), [a] "b"(a), [b] "b"(b)                 \
                 : "memory", "vs10", "vs" #T, "vs" #A, "vs" #B);        \
}

#define REGS(F, I, N)                                                   \
    F(I, N, 1, 2, 3) F(I, N, 2, 2, 3) F(I, N, 3, 2, 3) F(I, N, 2, 2, 2) \
    F(I, N, 1, 2, 2) F(I, N, 40, 41, 41)                                \
    F(I, N, 40, 41, 5) F(I, N, 41, 41, 42) F(I, N, 42, 41, 42)
#define ALL(F)                                                          \
    REGS(F, xxpermdi, 0) REGS(F, xxpermdi, 1)                           \
    REGS(F, xxpermdi, 2) REGS(F, xxpermdi, 3)                           \
    REGS(F, xxsldwi, 0) REGS(F, xxsldwi, 1)                             \
    REGS(F, xxsldwi, 2) REGS(F, xxsldwi, 3)

ALL(DEF)

static const struct {
    void (*fn)(V *, const V *, const V *);
    const char *name;
    int permdi, imm, same;
} tests[] = {
#define ENT(INSN, IMM, T, A, B)                                         \
    { INSN##_##IMM##_##T##_##A##_##B,                                   \
      #INSN " " #T "," #A "," #B "," #IMM,                              \
      #INSN[2] == 'p', IMM, A == B },
    ALL(ENT)
};

int main(void)
{
    uint32_t x = 1;

    for (int round = 0; round < 8; round++) {
        V a, b, t, e;

        for (int i = 0; i < 4; i++) {
            a.w[i] = round ? x = x * 1664525 + 1013904223 : 0xa0 + i;
            b.w[i] = round ? x = x * 1664525 + 1013904223 : 0xb0 + i;
        }
        for (int i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
            const V *vb = tests[i].same ? &a : &b;
            int imm = tests[i].imm;

            for (int j = 0; j < 4; j++) {
                if (tests[i].permdi) {
                    const V *s = j < 2 ? &a : vb;
                    int dw = j < 2 ? imm >> 1 : imm & 1;
                    e.w[j] = s->w[dw * 2 + (j & 1)];
                } else {
                    e.w[j] = imm + j < 4 ? a.w[imm + j] : vb->w[imm + j - 4];
                }
            }
            tests[i].fn(&t, &a, &b);
            if (memcmp(&t, &e, sizeof(t))) {
                printf("FAIL: %s\n", tests[i].name);
                return 1;
            }
        }
    }
    return 0;
}
