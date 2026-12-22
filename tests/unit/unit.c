/* unit.c - what no program can see from inside the VM, tested in C against
 * the VM's own functions (make check-unit, which make check-tools runs too).
 * Everything else is tested by programs: tests/ (docs/TOOLING.md). */
#include <stdio.h>
#include <stdlib.h>

#include "../../src/core/common.h"
#include "../../src/core/regex.h"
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

/* ---- regular expressions ----
 *
 * Every engine of src/core/regex.c must find the same match, with the same
 * groups, from any place, as the Pike VM alone does: random patterns, on
 * random texts with characters of every length and bytes that are not UTF-8.
 * (make check-regex compares the VM with Python's re.) */

static uint64_t rnd_state;
static uint32_t rnd(uint32_t n) { /* 0 <= the result < n */
    rnd_state = rnd_state * 6364136223846793005u + 1442695040888963407u;
    return (uint32_t)(rnd_state >> 33) % n;
}
#define PICK(a) (a)[rnd(sizeof(a) / sizeof *(a))]

static void rnd_alt(StrBuf *b, int depth);
static void rnd_atom(StrBuf *b, int depth) {
    static const char *const CHARS[] = {"a", "b", "c", "a", "b", "é", "€", "😀", "K", "k", " ", "1", "\\n", "\\x{FFFD}"};
    static const char *const SETS[] = {".",    "[ab]", "[^a]", "[a-c]", "\\w", "\\d",      "\\s",     "\\W",
                                       "[é-ü]", "[^é]", "\\pL", "\\p{Lu}", "[^\\w]", "[a€\\d]", "[^\\n ]", "[\\x00-\\x{10FFFF}]"};
    static const char *const ASSERTS[] = {"^", "$", "\\b", "\\B", "\\A", "\\z"};
    static const char *const OPENS[] = {"(", "(", "(?:", "(?i:", "(?m:", "(?s:", "(?P<n>"};
    uint32_t k = rnd(100);
    if (k < 50 || depth <= 0) sb_puts(b, PICK(CHARS));
    else if (k < 68) sb_puts(b, PICK(SETS));
    else if (k < 90) {
        sb_puts(b, PICK(OPENS));
        rnd_alt(b, depth - 1);
        sb_puts(b, ")");
    } else sb_puts(b, PICK(ASSERTS));
}
static void rnd_alt(StrBuf *b, int depth) {
    static const char *const REPEATS[] = {"*", "+", "?", "*?", "+?", "??", "{2}", "{1,3}", "{0,2}?", "{2,}", "{0}"};
    for (uint32_t alts = 1 + rnd(3) / 2; alts; alts--) {
        for (uint32_t n = rnd(4) + (rnd(8) != 0); n; n--) {
            rnd_atom(b, depth);
            if (rnd(3) == 0) sb_puts(b, PICK(REPEATS));
        }
        if (alts > 1) sb_puts(b, "|");
    }
}
static void rnd_text(StrBuf *b) {
    static const char *const PARTS[] = {"a", "b", "c", "a", "b", "aa", "ab", "é", "ü", "€", "😀", "K", "k", "K", " ", "\n", "1", "_",
                                        "\xC3", "\x80", "\xE2\x82", "\xF0\x9F\x98", "\xED\xA0\x80", "\xFF", "\xC0\xAF"};
    bool ascii = rnd(2);
    for (uint32_t n = rnd(4) ? rnd(12) : rnd(300); n; n--) {
        if (ascii) sb_putc(b, "aabbcABk1_ \n"[rnd(12)]);
        else sb_puts(b, PICK(PARTS));
    }
}

static void print_quoted(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) printf((unsigned char)s[i] < 32 || (unsigned char)s[i] > 126 ? "\\x%02X" : "%c", (unsigned char)s[i]);
}

static void same_match(Regex *plain, Regex *re, unsigned engines, const StrBuf *pat, const char *t, size_t n, size_t from) {
    const int64_t *want, *got;
    uint64_t s1 = UINT64_MAX, s2 = UINT64_MAX, s3 = UINT64_MAX;
    int a = regex_search(plain, t, n, from, &want, &s1), b = regex_search(re, t, n, from, &got, &s2);
    int slots = 2 * (regex_groups(re) + 1);
    bool same = a == b && (a != REGEX_MATCH || !memcmp(want, got, (size_t)slots * sizeof *want));
    int only = regex_search(re, t, n, from, NULL, &s3); /* only whether there is one */
    if (same && only == a) return;
    failures++;
    printf("regex: engines %u, pattern ", engines);
    print_quoted(pat->s, pat->n);
    printf(" on ");
    print_quoted(t, n);
    printf(" from %zu: want %d", from, a);
    for (int i = 0; a == REGEX_MATCH && i < slots; i++) printf(" %lld", (long long)want[i]);
    printf(", got %d", b);
    for (int i = 0; b == REGEX_MATCH && i < slots; i++) printf(" %lld", (long long)got[i]);
    printf(", test %d\n", only);
}

static void test_regex_engines(int patterns) {
    static const unsigned ENGINES[] = {0, REGEX_DFA_FIRST, REGEX_DFA_FIRST | REGEX_TINY, REGEX_DFA_FIRST | REGEX_NO_BITS,
                                       REGEX_NO_BITS, REGEX_DFA_FIRST | REGEX_TINY | REGEX_NO_BITS};
    enum { NE = sizeof ENGINES / sizeof *ENGINES };
    int compiled = 0, matches = 0;
    for (int i = 0; i < patterns && failures < 10; i++) {
        rnd_state = (uint64_t)i * 7919 + 1;
        StrBuf pat = {0};
        rnd_alt(&pat, 3);
        sb_putc(&pat, 0), pat.n--;
        char err[256];
        unsigned flags = rnd(8);
        Regex *plain = regex_compile(pat.s, pat.n, flags, err, sizeof err), *re[NE];
        if (!plain) {
            free(pat.s);
            continue;
        }
        compiled++;
        regex_engines(plain, REGEX_PLAIN);
        for (int e = 0; e < NE; e++) {
            re[e] = regex_compile(pat.s, pat.n, flags, err, sizeof err);
            regex_engines(re[e], ENGINES[e]);
        }
        for (int k = 0; k < 6; k++) { /* (the states of one search are there for the next) */
            StrBuf t = {0};
            rnd_text(&t);
            sb_putc(&t, 'a'), t.n--; /* (what is past the end must not matter) */
            size_t from = rnd(3) ? 0 : rnd((uint32_t)t.n + 1);
            for (int e = 0; e < NE; e++) same_match(plain, re[e], ENGINES[e], &pat, t.s, t.n, from);
            uint64_t steps = UINT64_MAX;
            matches += regex_search(plain, t.s, t.n, from, NULL, &steps) == REGEX_MATCH;
            free(t.s);
        }
        for (int e = 0; e < NE; e++) regex_free(re[e]);
        regex_free(plain);
        free(pat.s);
    }
    CHECK(compiled > patterns / 2, "only %d of %d patterns are any", compiled, patterns);
    CHECK(matches > compiled && matches < 6 * compiled, "%d matches in %d searches", matches, 6 * compiled);
}

/* The work of a search is bounded by the text's length times the pattern's,
 * whatever the engine, and a search that may do less stops. */
static void test_regex_steps(void) {
    static const char *const PATTERNS[] = {"(a|a)*x", "(a*)*x", "(a|b)*a(a|b){14}x", "((a?){20}a{20})+x", "(.*)(.*)(.*)x", "a.*x|a.*y", "[ab]+x"};
    enum { N = 100000 };
    char *t = xmalloc(N), err[256];
    for (int i = 0; i < N; i++) t[i] = i % 7 == 3 || i % 11 == 5 ? 'b' : 'a';
    for (size_t k = 0; k < sizeof PATTERNS / sizeof *PATTERNS; k++)
        for (unsigned engines = 0; engines < 16; engines++) {
            Regex *re = regex_compile(PATTERNS[k], strlen(PATTERNS[k]), 0, err, sizeof err);
            regex_engines(re, engines);
            const int64_t *caps;
            uint64_t steps = UINT64_MAX;
            int got = regex_search(re, t, N, 0, &caps, &steps);
            uint64_t used = UINT64_MAX - steps;
            CHECK(used < (uint64_t)N * 1000, "%s, engines %u: %llu steps", PATTERNS[k], engines, (unsigned long long)used);
            CHECK(used > N / 64, "%s, engines %u: only %llu steps", PATTERNS[k], engines, (unsigned long long)used);
            CHECK(got != REGEX_OUT_OF_STEPS, "%s, engines %u: stopped", PATTERNS[k], engines);
            steps = 1000;
            got = regex_search(re, t, N, 0, &caps, &steps);
            CHECK(got == REGEX_OUT_OF_STEPS && steps == 0, "%s, engines %u: not stopped", PATTERNS[k], engines);
            regex_free(re);
        }
    free(t);
}

int main(void) {
    test_lines();
    test_regex_engines(20000);
    test_regex_steps();
    if (failures) {
        printf("check-unit: %d failed\n", failures);
        return 1;
    }
    printf("check-unit: OK\n");
    return 0;
}
