/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * If a load sees another thread's store, then a later load from the same
 * address must not see an older value, such as one that the same thread has
 * stored just before.
 */
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

static uint32_t word __attribute__((aligned(256)));
static bool stop;

static void *writer(void *arg)
{
    while (!__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
        __atomic_store_n(&word, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

/* The branch is there to have the rest in a TB that is not a loop. */
#define TEST(NAME, LOAD)                                        \
static bool test_##NAME(uint32_t even)                          \
{                                                               \
    register uint32_t *p asm("r4") = &word;                     \
    register uint32_t *q asm("r5") = &word;                     \
    uint32_t a, b;                                              \
                                                                \
    asm volatile("b 1f\n"                                       \
                 "1: str %2, [%3]\n"                            \
                 LOAD "\n"                                      \
                 "ldr %1, [%3]"                                 \
                 : "=&r"(a), "=&r"(b)                           \
                 : "r"(even), "r"(p), "r"(q) : "memory", "r3"); \
    return !(a & 1) || b == 1;                                  \
}

TEST(other_register, "ldr %0, [%4]")
TEST(byte, "ldrb %0, [%3]")
TEST(other_byte, "ldrb %0, [%4]")
TEST(offset, "add r3, %3, #4\n ldr %0, [r3, #-4]")

int main(void)
{
    static bool (*const test[])(uint32_t) = {
        test_other_register, test_byte, test_other_byte, test_offset,
    };
    unsigned bad[4] = { 0 };
    pthread_t thread;
    int ret = 0;

    if (pthread_create(&thread, NULL, writer, NULL)) {
        return 1;
    }
    for (uint32_t i = 2; i < 10000000; i += 2) {
        for (int j = 0; j < 4; j++) {
            bad[j] += !test[j](i);
        }
    }
    __atomic_store_n(&stop, true, __ATOMIC_RELAXED);
    pthread_join(thread, NULL);

    for (int j = 0; j < 4; j++) {
        if (bad[j]) {
            printf("FAIL: test %d saw an older value %u times\n", j, bad[j]);
            ret = 1;
        }
    }
    return ret;
}
