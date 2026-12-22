/* unit.c - what no program can see from inside the VM, tested in C against
 * the VM's own functions (make check-unit, which make check-tools runs too).
 * Everything else is tested by programs: tests/ (docs/TOOLING.md). */
#include <stdio.h>
#include <stdlib.h>

#include "../../src/core/common.h"
#include "../../src/platform/platform.h"

static int failures;
#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (cond) break;                                                       \
        failures++;                                                            \
        printf("unit.c:%d: ", __LINE__);                                       \
        printf(__VA_ARGS__);                                                   \
        printf("\n");                                                          \
    } while (0)

/* Two locks on one cache line cost the threads that use them, which share
 * nothing else, a cache miss at each use: twelve pairs of processes sending
 * each other messages took up to five times as long. So each lock is alone on
 * its line, and so is all else from xalloc_line, which is zeroed. */
static void test_lines(void) {
    enum { N = 200 };
    static PlatLock *l[N];
    static unsigned char *b[N];
    for (int i = 0; i < N; i++) {
        l[i] = plat_lock_new();
        b[i] = xalloc_line((size_t)i + 1);
        CHECK((uintptr_t)l[i] % CACHE_LINE == 0, "lock %d is not at the start of a cache line", i);
        CHECK((uintptr_t)b[i] % CACHE_LINE == 0, "block %d is not at the start of a cache line", i);
        for (int k = 0; k <= i; k++) CHECK(b[i][k] == 0, "block %d is not zeroed", i);
        memset(b[i], 0xFF, (size_t)i + 1);
    }
    for (int i = 0; i < N; i++)
        for (int j = 0; j < i; j++) {
            CHECK(l[i] != l[j], "locks %d and %d are one", i, j);
            CHECK((uintptr_t)l[i] / CACHE_LINE != (uintptr_t)b[j] / CACHE_LINE, "lock %d shares a line with block %d", i, j);
        }
    for (int i = 0; i < N; i++) { /* each still works, taken while the others are held */
        plat_lock(l[i]);
    }
    for (int i = 0; i < N; i++) {
        plat_unlock(l[i]);
        plat_lock_free(l[i]);
        xfree_line(b[i]);
    }
    plat_lock_free(NULL);
}

int main(void) {
    test_lines();
    if (failures) {
        printf("check-unit: %d failed\n", failures);
        return 1;
    }
    printf("check-unit: OK\n");
    return 0;
}
