/*
 * Indirect jumps after a change of the state that selects a translation.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The translation of vector code depends on vtype and vl.  Reach the same
 * code through an indirect jump with one setting after another, changed by
 * each kind of insn that can do so, directly before the jump and one block
 * earlier.  Also check that an indirect jump does not reach the translation
 * of code that has since been rewritten or unmapped.
 */
#include <assert.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

typedef void fn(void);

/* v8 += 1 in each element; the result tells SEW and VL. */
void add1(void);
/* v8 += 1, after a detour that gives the jump its own block. */
void hop_add1(void);
asm(".option push\n.option arch, +v\n.balign 16\n"
    "add1: vadd.vi v8, v8, 1\n  ret\n"
    "hop_add1: mv t3, ra\n  jalr ra, 0(t4)\n  mv ra, t3\n  ret\n"
    ".option pop\n");

#define RUN(setup, target, out) \
    asm volatile(".option push\n.option arch, +v\n" \
                 "vsetivli zero, 16, e8, m1, ta, ma\n" \
                 "vmv.v.i v8, 0\n" \
                 setup "\n" \
                 "la t4, add1\n" \
                 "jalr ra, 0(%1)\n" \
                 "vsetivli zero, 16, e8, m1, ta, ma\n" \
                 "vse8.v v8, (%0)\n.option pop" \
                 : : "r"(out), "r"(target), "r"(vtype_e32), "r"(2L) \
                 : "ra", "t3", "t4", "t5", "v8", "memory")

static int errors;

static void check(const char *name, const uint8_t *got, int sew, int vl)
{
    uint8_t want[16] = { 0 };

    for (int i = 0; i < vl; i++) {
        want[i * sew] = 1;
    }
    /* Tail-agnostic elements may be left alone or set to all ones. */
    for (int i = 0; i < 16; i++) {
        if (got[i] != want[i] && !(i >= vl * sew && got[i] == 0xff)) {
            printf("%s: byte %d is %d, not %d\n", name, i, got[i], want[i]);
            errors++;
            return;
        }
    }
}

static void test_vector(fn *target, const char *how)
{
    uint8_t out[16];
    long vtype_e32 = 0xd0; /* e32, m1, ta, ma */

    for (int i = 0; i < 50; i++) {
        RUN("vsetivli zero, 16, e8, m1, ta, ma", target, out);
        check(how, out, 1, 16);
        RUN("vsetivli zero, 2, e64, m1, ta, ma", target, out);
        check(how, out, 8, 2);
        RUN("vsetivli zero, 8, e16, m1, ta, ma", target, out);
        check(how, out, 2, 8);
        RUN("vsetvl zero, %3, %2", target, out);
        check(how, out, 4, 2);
        RUN("li t5, 4\n vsetvli zero, t5, e32, m1, ta, ma", target, out);
        check(how, out, 4, 4);
        /* A block of scalar code between the change and the jump. */
        RUN("vsetivli zero, 1, e64, m1, ta, ma\n j 1f\n 1: nop", target, out);
        check(how, out, 8, 1);
        RUN("vsetivli zero, 3, e8, m1, ta, ma\n la t5, 1f\n jr t5\n 1: nop",
            target, out);
        check(how, out, 1, 3);
    }
}

/*
 * One vsetvl and the code after it, with the same state before the vsetvl
 * each time, and sometimes the same state after it as well.  The next block
 * is then in the jump cache with the old state when the new one is needed.
 */
static void test_one_site(void)
{
    static const struct { long vtype; int sew, vl; } t[] = {
        { 0xc0, 1, 16 }, { 0xd8, 8, 2 }, { 0xc0, 1, 16 }, { 0xc8, 2, 8 },
        { 0xc0, 1, 16 }, { 0xd0, 4, 3 }, { 0xc0, 1, 16 }, { 0xc0, 1, 5 },
    };

    for (int i = 0; i < 400; i++) {
        int k = i % 8;
        uint8_t out[16];

        asm volatile(".option push\n.option arch, +v\n"
                     "vsetivli zero, 16, e8, m1, ta, ma\n"
                     "vmv.v.i v8, 0\n"
                     "vsetvl zero, %1, %2\n"
                     "vadd.vi v8, v8, 1\n"
                     "vsetivli zero, 16, e8, m1, ta, ma\n"
                     "vse8.v v8, (%0)\n.option pop"
                     : : "r"(out), "r"((long)t[k].vl), "r"(t[k].vtype)
                     : "v8", "memory");
        check("one vsetvl", out, t[k].sew, t[k].vl);
    }
}

static sigjmp_buf env;

static void segv(int sig)
{
    siglongjmp(env, 1);
}

static void emit_li_ret(uint32_t *p, int val)
{
    p[0] = 0x00000513 | (val << 20);    /* li a0, val */
    p[1] = 0x00008067;                  /* ret */
    __builtin___clear_cache((char *)p, (char *)(p + 2));
}

static void test_rewrite(void)
{
    uint32_t *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int (*volatile f)(void) = (int (*)(void))p;

    assert(p != MAP_FAILED);
    for (int i = 1; i < 200; i++) {
        emit_li_ret(p, i);
        for (int j = 0; j < 5; j++) {
            if (f() != i) {
                printf("stale code after rewrite %d\n", i);
                errors++;
                return;
            }
        }
    }

    signal(SIGSEGV, segv);
    if (sigsetjmp(env, 1) == 0) {
        mprotect(p, 4096, PROT_READ);
        f();
        printf("ran code without PROT_EXEC\n");
        errors++;
    }
    mprotect(p, 4096, PROT_READ | PROT_EXEC);
    if (f() != 199) {
        errors++;
    }
    if (sigsetjmp(env, 1) == 0) {
        munmap(p, 4096);
        f();
        printf("ran unmapped code\n");
        errors++;
    }
    signal(SIGSEGV, SIG_DFL);
}

static void *thread(void *arg)
{
    test_vector(add1, "thread, direct");
    return NULL;
}

int main(void)
{
    pthread_t t[4];

    test_vector(add1, "direct");
    test_vector(hop_add1, "one block later");
    test_one_site();
    test_rewrite();
    for (int i = 0; i < 4; i++) {
        pthread_create(&t[i], NULL, thread, NULL);
    }
    test_vector(hop_add1, "with threads");
    for (int i = 0; i < 4; i++) {
        pthread_join(t[i], NULL);
    }
    test_rewrite();
    if (!errors) {
        printf("PASS\n");
    }
    return errors != 0;
}
