/* unit.c - what no program can see from inside the VM, tested in C against
 * the VM's own functions (make check-unit, which make check-tools runs too).
 * Everything else is tested by programs: tests/ (docs/TOOLING.md). */
#include <float.h>
#include <math.h>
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

/* ---- numbers as text ----
 *
 * fmt_double's digits must read back as the same double, be as few as can be,
 * and of those the nearest to it; and its form is the documented one. Checked
 * with the C library's strtod and printf, on doubles of every kind. */

/* digits (n of them, the first of 10^x) read back as d. */
static bool reads_back(const char *digits, int n, int x, double d) {
    char t[64];
    snprintf(t, sizeof t, "%.*se%d", n, digits, x - n + 1);
    return strtod(t, NULL) == d;
}

static void check_double(double d) {
    char got[64], digits[64], want[64];
    size_t len = fmt_double(d, got, sizeof got);
    CHECK(len == strlen(got), "%a: a length of %zu for %s", d, len, got);
    CHECK(strtod(got, NULL) == d && !signbit(strtod(got, NULL)) == !signbit(d), "%a: %s is another double", d, got);
    if (fabs(d) < 9007199254740992.0 && d == floor(d)) {
        snprintf(want, sizeof want, "%.0f", d);
        CHECK(!strcmp(got, want), "%a: %s, not %s", d, got, want);
        return;
    }
    int n = 0, x = 0, point = -1, first = -1, at = 0;
    for (const char *c = got + (d < 0); *c && *c != 'e'; c++) {
        if (*c == '.') {
            point = at;
            continue;
        }
        at++;
        if (n || *c != '0') {
            if (!n) first = at;
            digits[n++] = *c;
        }
    }
    const char *e = strchr(got, 'e');
    x = (point < 0 ? at : point) - first + (e ? atoi(e + 1) : 0);
    while (n > 1 && digits[n - 1] == '0') n--;
    CHECK(!e == (x >= -4 && x < 16), "%a: %s is in the wrong form", d, got);
    /* None with a digit less: neither of the two nearest that short. */
    d = fabs(d);
    if (n > 1) {
        char less[64];
        memcpy(less, digits, (size_t)n - 1);
        bool down = reads_back(less, n - 1, x, d);
        int k = n - 2, lx = x;
        while (k >= 0 && less[k] == '9') less[k--] = '0';
        if (k >= 0) less[k]++;
        else less[0] = '1', lx++;
        CHECK(!down && !reads_back(less, n - 1, lx, d), "%a: %s has a digit too many", d, got);
    }
    /* The nearest of that many digits, unless it is not d (then the one past d is). */
    snprintf(want, sizeof want, "%.*e", n - 1, d);
    if (strtod(want, NULL) == d) {
        char w[64];
        int m = 0;
        for (const char *c = want; *c != 'e'; c++)
            if (*c != '.') w[m++] = *c;
        CHECK(m == n && !memcmp(w, digits, (size_t)n), "%a: %s, but %s is nearer", d, got, want);
    }
}

static void test_doubles(void) {
    static const struct { double d; const char *text; } KNOWN[] = {
        {0.0, "0"}, {-0.0, "-0"}, {1.0, "1"}, {-1.5, "-1.5"}, {0.1, "0.1"}, {0.3, "0.3"}, {0.1 + 0.2, "0.30000000000000004"},
        {1.0 / 3, "0.3333333333333333"}, {123456.789, "123456.789"}, {1e-4, "0.0001"}, {1.5e-5, "1.5e-05"}, {1e15, "1000000000000000"},
        {9007199254740991.0, "9007199254740991"}, {9007199254740994.0, "9007199254740994"}, {1e16, "1e+16"}, {1e22, "1e+22"},
        {1e23, "1e+23"}, {1e100, "1e+100"}, {18014398509481984.0, "1.8014398509481984e+16"}, {5e-324, "5e-324"},
        {2.2250738585072014e-308, "2.2250738585072014e-308"}, {DBL_MAX, "1.7976931348623157e+308"}, {-DBL_MAX, "-1.7976931348623157e+308"},
        /* powers of two, whose neighbours are not as far on both sides */
        {0x1p-1017, "7.120236347223045e-307"}, {0x1p-44, "5.684341886080802e-14"}, {0x1p-1074, "5e-324"}, {0x1p1023, "8.98846567431158e+307"},
        {INFINITY, "inf"}, {-INFINITY, "-inf"}, {NAN, "nan"},
    };
    char b[64];
    for (size_t i = 0; i < sizeof KNOWN / sizeof *KNOWN; i++) {
        fmt_double(KNOWN[i].d, b, sizeof b);
        CHECK(!strcmp(b, KNOWN[i].text), "%a: %s, not %s", KNOWN[i].d, b, KNOWN[i].text);
    }
    CHECK(fmt_double(0.125, b, 4) == 3 && !strcmp(b, "0.1"), "not cut to 4 bytes: %s", b);
    for (int e = -1074; e < 1024; e++) {
        double p = ldexp(1, e);
        check_double(p);
        check_double(nextafter(p, INFINITY));
        if (p > DBL_TRUE_MIN) check_double(nextafter(p, 0));
    }
    rnd_state = 1;
    for (int i = 0; i < 200000; i++) {
        uint64_t r = (uint64_t)rnd(1u << 31) << 33 ^ (uint64_t)rnd(1u << 31) << 11 ^ rnd(1u << 31);
        double d;
        switch (i % 4) {
        case 0: memcpy(&d, &r, sizeof d); break;
        case 1: d = (double)(int64_t)(r % 2000001 - 1000000) / 100; break;
        case 2: d = (double)(float)(r % 1000003) / 7.0f; break;
        default: d = (double)(r >> 11) * ldexp(1, (int)rnd(80) - 53); break;
        }
        if (isfinite(d)) check_double(d);
        /* and read, where one operation will do */
        uint64_t m = r >> 11 >> rnd(53);
        int e = (int)rnd(45) - 22;
        char t[64];
        snprintf(t, sizeof t, "%llue%d", (unsigned long long)m, e);
        if (exact_double(m, e, &d)) CHECK(d == strtod(t, NULL), "%s reads as %a", t, d);
        else CHECK(FLT_EVAL_METHOD != 0, "%s is not read", t);
        int64_t v = (int64_t)r / ((int64_t)1 << rnd(62));
        char want[32], num[24], *end = num + sizeof num, *at = fmt_i64(end, v);
        int n = snprintf(want, sizeof want, "%lld", (long long)v);
        CHECK(end - at == n && !memcmp(at, want, (size_t)n), "%s is written %.*s", want, (int)(end - at), at);
    }
    static const int64_t INTS[] = {0, 1, -1, 9, 10, 99, 100, 101, 999, 1000, 12345, -100, INT64_MAX, INT64_MIN, 1000000000000000000};
    for (size_t i = 0; i < sizeof INTS / sizeof *INTS; i++) {
        char want[32], num[24], *end = num + sizeof num, *at = fmt_i64(end, INTS[i]);
        int n = snprintf(want, sizeof want, "%lld", (long long)INTS[i]);
        CHECK(end - at == n && !memcmp(at, want, (size_t)n), "%s is written %.*s", want, (int)(end - at), at);
        at = fmt_u64(end, (uint64_t)INTS[i]);
        n = snprintf(want, sizeof want, "%llu", (unsigned long long)INTS[i]);
        CHECK(end - at == n && !memcmp(at, want, (size_t)n), "%s is written %.*s", want, (int)(end - at), at);
    }
}

int main(void) {
    test_doubles();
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
