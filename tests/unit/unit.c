/* unit.c - what no program can see from inside the VM, tested in C against
 * the VM's own functions (make check-unit, which make check-tools runs too).
 * Everything else is tested by programs: tests/ (docs/TOOLING.md). */
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "../../src/core/common.h"
#include "../../src/core/arith.h"
#include "../../src/core/crc32.h"
#include "../../src/core/regex.h"
#include "../../src/core/sha256.h"
#include "../../src/heap/heap.h"
#include "../../src/heap/numeric.h"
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

/* ---- the heap: objects in the chunks, and messages ----
 *
 * A message is planned, allocated as one block and built (src/heap/copy.c), and
 * the receiver adopts the block as a chunk of its heap. Here random graphs of
 * every kind of object that can be sent, with sharing and cycles, are copied,
 * and each copy is walked beside its original, before and after collections of
 * the receiver's heap, and after the copy's lists, maps and buffers have grown
 * out of the block. */

static Process *fragment(VM *vm) { /* as sched.c's: a heap to build messages in */
    Process *f = proc_new(vm);
    f->is_frag = true;
    f->slabs = false;
    return f;
}

/* v, of from's, in to's heap by way of the fragment f, as a message goes. */
static Word deliver(Process *from, Process *f, Process *to, Word v) {
    f->heap = NULL;
    f->heap_bytes = f->objects_allocated = 0;
    Word c = msg_copy(from, f, v, T_R);
    gc_adopt(to, f->heap, f->heap_bytes, f->objects_allocated);
    f->heap = NULL;
    f->heap_bytes = f->objects_allocated = 0;
    return c;
}

enum { NODES = 60 };
static Obj *node[NODES];
static uint8_t def_types[3] = {T_I64, T_R, T_R};
static StructDef unit_def = {.name = "Unit", .module = "unit", .nfields = 3, .types = def_types};
static bool for_wire; /* graphs that another VM can make: no closures, and a struct it has */

static uint32_t rnd_len(void) { /* mostly short; now and then too much for the block */
    switch (rnd(8)) {
    case 0: return rnd(400);
    case 1: return rnd(60);
    default: return rnd(9);
    }
}

static Obj *rnd_node(Process *p) {
    char text[600];
    uint32_t n = rnd_len();
    for (uint32_t i = 0; i < n; i++) text[i] = (char)('a' + rnd(26));
    switch (rnd(10)) {
    case 0: return &str_new(p, text, n)->h;
    case 1: {
        ObjBytes *b = bytes_new(p, rnd(2) ? n : 0);
        bytes_append(p, b, text, rnd(2) ? n : 0);
        return &b->h;
    }
    case 2: {
        ObjArray *a = array_new(p, T_F64, n);
        for (uint32_t i = 0; i < n; i++) a->data[i].f = i + 0.5;
        return &a->h;
    }
    case 3: return &array_new(p, T_R, n)->h;
    case 4: {
        ObjStruct *s = struct_new(p, for_wire ? &VM_BUILTIN_DEFS[BUILTIN_NODEEVENT] : &unit_def);
        s->fields[0].i = n;
        return &s->h;
    }
    case 5: case 6: return &list_new(p, rnd(2) ? n : 0)->h;
    case 7: return &map_new(p)->h;
    case 8:
        if (for_wire) return &map_new(p)->h;
        return &closure_new(p, (struct Function *)(void *)&unit_def, rnd(5))->h; /* (its code is never looked at) */
    default: return num_from_i64(p, rnd(2) ? T_BIG : T_DEC, (int64_t)rnd(1000) - 500, false);
    }
}

/* A value for a slot: a number, null or any node. */
static Word rnd_slot(uint8_t *tag) {
    *tag = rnd(3) ? T_R : T_I64;
    if (*tag == T_I64) return (Word){.i = rnd(50)};
    return (Word){.r = rnd(8) ? node[rnd(NODES)] : NULL};
}

static Obj *rnd_graph(Process *p) {
    for (int i = 0; i < NODES; i++) node[i] = rnd_node(p);
    for (int i = 0; i < NODES; i++) {
        uint32_t n = rnd_len();
        uint8_t t, kt;
        switch (node[i]->kind) {
        case OBJ_ARRAY: {
            ObjArray *a = (ObjArray *)node[i];
            if (a->elem == T_R)
                for (uint32_t k = 0; k < a->len; k++) a->data[k].r = node[rnd(NODES)];
            break;
        }
        case OBJ_STRUCT:
            for (uint32_t k = 1; k < ((ObjStruct *)node[i])->def->nfields; k++)
                if (((ObjStruct *)node[i])->def->types[k] == T_R) ((ObjStruct *)node[i])->fields[k].r = node[rnd(NODES)];
            break;
        case OBJ_LIST:
            for (uint32_t k = 0; k < n; k++) {
                Word v = rnd_slot(&t);
                list_push(p, (ObjList *)node[i], v, t);
            }
            break;
        case OBJ_CLOSURE: {
            ObjClosure *c = (ObjClosure *)node[i];
            for (uint32_t k = 0; k < c->nup; k++) c->up[k] = rnd_slot(&c->tags[k]);
            break;
        }
        case OBJ_MAP: {
            ObjMap *m = (ObjMap *)node[i];
            uint32_t drop = rnd(3); /* how many of three entries are deleted again */
            for (uint32_t k = 0; k < n; k++) {
                Word key = rnd_slot(&kt), v = rnd_slot(&t);
                map_set(p, m, key, kt, v, t);
                if (rnd(3) < drop) map_delete(m, key, kt);
            }
            break;
        }
        default: break;
        }
    }
    return node[rnd(NODES)];
}

static struct { const Obj *a, *b; } pair[NODES + 1];
static int npairs;
static bool pair_up(const Obj *a, const Obj *b) { /* whether b is what a's copy must be */
    if (!a || !b) return a == b;
    for (int i = 0; i < npairs; i++)
        if (pair[i].a == a || pair[i].b == b) return pair[i].a == a && pair[i].b == b;
    pair[npairs].a = a, pair[npairs++].b = b;
    return a != b && a->kind == b->kind;
}
static bool same_slot(Word a, uint8_t at, Word b, uint8_t bt) {
    return at == bt && (at == T_R ? pair_up(a.r, b.r) : a.u == b.u);
}

static bool same_object(const Obj *a, const Obj *b) {
    switch (a->kind) {
    case OBJ_STRING: {
        const ObjString *x = (const ObjString *)a, *y = (const ObjString *)b;
        return x->len == y->len && !memcmp(x->data, y->data, (size_t)x->len + 1);
    }
    case OBJ_BYTES: {
        const ObjBytes *x = (const ObjBytes *)a, *y = (const ObjBytes *)b;
        return x->len == y->len && (!x->len || !memcmp(x->data, y->data, x->len));
    }
    case OBJ_ARRAY: {
        const ObjArray *x = (const ObjArray *)a, *y = (const ObjArray *)b;
        if (x->len != y->len || x->elem != y->elem) return false;
        for (uint32_t i = 0; i < x->len; i++)
            if (!same_slot(x->data[i], x->elem, y->data[i], y->elem)) return false;
        return true;
    }
    case OBJ_STRUCT: {
        const ObjStruct *x = (const ObjStruct *)a, *y = (const ObjStruct *)b;
        if (x->def != y->def) return false;
        for (uint32_t i = 0; i < x->def->nfields; i++)
            if (!same_slot(x->fields[i], x->def->types[i], y->fields[i], y->def->types[i])) return false;
        return true;
    }
    case OBJ_LIST: {
        const ObjList *x = (const ObjList *)a, *y = (const ObjList *)b;
        if (x->len != y->len) return false;
        for (uint32_t i = 0; i < x->len; i++)
            if (!same_slot(x->items[i], x->tags[i], y->items[i], y->tags[i])) return false;
        return true;
    }
    case OBJ_CLOSURE: {
        const ObjClosure *x = (const ObjClosure *)a, *y = (const ObjClosure *)b;
        if (x->fn != y->fn || x->nup != y->nup) return false;
        for (uint32_t i = 0; i < x->nup; i++)
            if (!same_slot(x->up[i], x->tags[i], y->up[i], y->tags[i])) return false;
        return true;
    }
    case OBJ_MAP: { /* the live entries in order, each found by its key */
        const ObjMap *x = (const ObjMap *)a;
        ObjMap *y = (ObjMap *)b;
        if (x->count != y->count) return false;
        uint32_t k = 0;
        for (uint32_t i = 0; i < x->nentries; i++) {
            const MapEntry *e = &x->entries[i];
            if (!e->live) continue;
            while (k < y->nentries && !y->entries[k].live) k++;
            if (k == y->nentries) return false;
            MapEntry *f = &y->entries[k++];
            if (!same_slot(e->key, e->ktag, f->key, f->ktag) || !same_slot(e->val, e->vtag, f->val, f->vtag)) return false;
            if (map_find(y, f->key, f->ktag) != f) return false;
        }
        return true;
    }
    default: return num_equal(a, b);
    }
}

/* Whether b is a copy of a: the same objects with the same contents, joined
 * in the same way, and none of them a's own. */
static bool same_graph(const Obj *a, const Obj *b) {
    npairs = 0;
    if (!pair_up(a, b)) return false;
    for (int i = 0; i < npairs; i++)
        if (!same_object(pair[i].a, pair[i].b)) return false;
    return true;
}

/* Fresh garbage, into every hole a collection left. */
static void litter(Process *p, int n) {
    for (int i = 0; i < n; i++) {
        ObjArray *a = array_new(p, T_I64, rnd(40) ? rnd(20) : rnd(300));
        memset(a->data, 0xEE, a->len * sizeof(Word));
    }
}

static void test_messages(int graphs) {
    struct_def_init_refs(&unit_def);
    VM *vm = vm_new();
    vm->gc_verify = true;
    Process *a = proc_new(vm), *b = proc_new(vm), *f = fragment(vm);
    int bad = 0, in_block = 0;
    for (int i = 0; i < graphs && bad < 5; i++) {
        rnd_state = (uint64_t)i;
        Obj *root = rnd_graph(a);
        bool direct = i % 4 == 3; /* a spawn's argument: into the heap itself */
        uint64_t before = b->heap_bytes;
        Obj *copy = direct ? msg_copy(a, b, (Word){.r = root}, T_R).r : deliver(a, f, b, (Word){.r = root}).r;
        bool ok = same_graph(root, copy);
        uint64_t bytes = 0; /* what the copy's objects take is what the heap was charged */
        for (int k = 0; k < npairs; k++) bytes += obj_footprint(pair[k].b);
        CHECK(!ok || b->heap_bytes - before == bytes, "graph %d: %llu bytes charged for %llu", i,
              (unsigned long long)(b->heap_bytes - before), (unsigned long long)bytes);
        for (int k = 0; k < npairs; k++) in_block += pair[k].b->slab != 0;
        int64_t h = handle_new(b, copy);
        for (int round = 0; round < 4 && ok; round++) { /* minor and major collections, the holes reused after each */
            b->gc_major_req = round == 1;
            gc_collect(b);
            litter(b, 100);
            ok = same_graph(root, copy);
        }
        CHECK(ok, "graph %d: its copy differs", i);
        if (!ok) bad++;
        /* the same growth of each, out of the block */
        for (int k = 0; k < npairs && ok; k++) {
            for (int side = 0; side < 2; side++) {
                Process *p = side ? b : a;
                Obj *o = (Obj *)(side ? pair[k].b : pair[k].a);
                for (int n = 0; n < 1 + k % 40; n++) {
                    Word w = {.i = n + 1000};
                    if (o->kind == OBJ_LIST) list_push(p, (ObjList *)o, w, T_I64);
                    if (o->kind == OBJ_MAP) map_set(p, (ObjMap *)o, w, T_I64, w, T_I64);
                    if (o->kind == OBJ_BYTES) bytes_append(p, (ObjBytes *)o, "grown", 5);
                }
            }
        }
        for (int round = 0; round < 3 && ok; round++) {
            b->gc_major_req = round == 1;
            gc_collect(b);
            litter(b, 100);
            ok = same_graph(root, copy);
            CHECK(ok, "graph %d: its copy differs once grown", i);
        }
        handle_free(b, h);
        if (i % 16 == 15) { /* (or some of the next copies share a heap with these) */
            b->gc_major_req = a->gc_major_req = true;
            gc_collect(b);
            gc_collect(a);
            CHECK(b->heap_bytes == 0, "graph %d: %llu bytes left of nothing", i, (unsigned long long)b->heap_bytes);
            CHECK(!b->blocks, "graph %d: a block is still young", i);
        }
    }
    CHECK(!vm->slabs || in_block > graphs * 5, "only %d objects were in blocks", in_block);
    proc_free(f);
    proc_free(b);
    proc_free(a);
    vm_free(vm);
}

/* A frame's bytes, made into a message in f and taken by b, as from another
 * VM. False if they are refused, with nothing left behind. */
static bool arrive(Process *f, Process *b, const uint8_t *s, size_t n, Word *out) {
    jmp_buf jb;
    jmp_buf *outer = b->jb;
    volatile bool ok = false;
    f->heap = NULL;
    f->heap_bytes = f->objects_allocated = 0;
    b->jb = f->jb = &jb;
    if (!VM_SETJMP(jb)) {
        node_decode_message(f, b, s, n, out);
        ok = true;
    }
    b->jb = outer;
    f->jb = NULL;
    b->exception = NULL; /* (the refusal, which b would keep) */
    if (ok) gc_adopt(b, f->heap, f->heap_bytes, f->objects_allocated);
    else gc_free_list(f->heap);
    f->heap = NULL;
    f->heap_bytes = f->objects_allocated = 0;
    return ok;
}

/* Messages from another VM (src/native/dist.c), which are read twice: once for
 * the size of their block, once to make them. The same random graphs, each
 * compared with its original as above; then its bytes cut short, or with some
 * changed, which are refused or give some value that a collection can walk. */
static void test_node_messages(int graphs) {
    VM *vm = vm_new();
    vm->gc_verify = true;
    Process *a = proc_new(vm), *b = proc_new(vm), *f = fragment(vm);
    int bad = 0, objects = 0, refused = 0, taken = 0;
    for_wire = true;
    for (int i = 0; i < graphs && bad < 5; i++) {
        rnd_state = (uint64_t)i;
        Obj *root = rnd_graph(a);
        if (i % 50 == 7) { /* a map of more than is reserved for at once */
            ObjMap *m = map_new(a);
            for (int k = 0; k < 1000 + (int)rnd(2000); k++) map_set(a, m, (Word){.i = k}, T_I64, (Word){.r = root}, T_R);
            root = &m->h;
        }
        ObjBytes *e = node_encode_value(a, a, (Word){.r = root}, T_R);
        uint64_t before = b->heap_bytes;
        Word w = {0};
        bool ok = arrive(f, b, bytes_data(e), e->len, &w) && same_graph(root, w.r);
        uint64_t bytes = 0;
        int small = 0, apart = 0; /* objects that belong in the block, and those of them that are not */
        for (int k = 0; k < npairs; k++) {
            const Obj *o = pair[k].b;
            size_t size = obj_footprint(o);
            bytes += size;
            if (size > GC_SMALL_MAX || o->kind == OBJ_BIG || o->kind == OBJ_DEC) continue;
            small++;
            apart += !o->slab;
            CHECK(!o->slab || o->off % 16 == 0, "node graph %d: an object at %u in its block", i, o->off);
        }
        CHECK(!vm->slabs || small < 2 || !apart, "node graph %d: %d of %d small objects are not in the block", i, apart, small);
        objects += small;
        CHECK(!ok || b->heap_bytes - before == bytes, "node graph %d: %llu bytes charged for %llu", i,
              (unsigned long long)(b->heap_bytes - before), (unsigned long long)bytes);
        int64_t h = handle_new(b, w.r);
        for (int round = 0; round < 3 && ok; round++) {
            b->gc_major_req = round == 1;
            gc_collect(b);
            litter(b, 100);
            ok = same_graph(root, w.r);
        }
        for (int k = 0; k < npairs && ok; k++) /* grown out of the block */
            for (int side = 0; side < 2; side++) {
                Process *p = side ? b : a;
                Obj *o = (Obj *)(side ? pair[k].b : pair[k].a);
                for (int n = 0; n < 1 + k % 40; n++) {
                    Word v = {.i = n + 1000};
                    if (o->kind == OBJ_LIST) list_push(p, (ObjList *)o, v, T_I64);
                    if (o->kind == OBJ_MAP) map_set(p, (ObjMap *)o, v, T_I64, v, T_I64);
                    if (o->kind == OBJ_BYTES) bytes_append(p, (ObjBytes *)o, "grown", 5);
                }
            }
        gc_collect(b);
        litter(b, 100);
        ok = ok && same_graph(root, w.r);
        CHECK(ok, "node graph %d: what arrives differs", i);
        if (!ok) bad++;
        handle_free(b, h);
        uint8_t *s = xmalloc((size_t)e->len + 1);
        memcpy(s, bytes_data(e), e->len);
        s[e->len] = T_I64;
        CHECK(!arrive(f, b, s, (size_t)e->len + 1, &w), "node graph %d: taken with a byte after it", i);
        s = xrealloc(s, e->len); /* (just its size, for a memory checker to see a read past it) */
        for (int k = 0; k < 20; k++) {
            uint32_t n = k % 4 ? e->len : rnd(e->len);
            memcpy(s, bytes_data(e), n);
            for (uint32_t c = k % 4 ? 1 + rnd(3) : 0; c; c--) s[rnd(2) ? rnd(n) : rnd(n < 40 ? n : 40)] = (uint8_t)rnd(rnd(2) ? 20 : 256);
            if (arrive(f, b, s, n, &w)) {
                taken++;
                gc_collect(b);
            } else {
                refused++;
            }
        }
        free(s);
        b->gc_major_req = true;
        gc_collect(b);
        CHECK(b->heap_bytes == 0, "node graph %d: %llu bytes left of nothing", i, (unsigned long long)b->heap_bytes);
        if (i % 16 == 15) {
            a->gc_major_req = true;
            gc_collect(a);
        }
    }
    for_wire = false;
    CHECK(objects > graphs * 5, "only %d small objects from a node", objects);
    CHECK(refused > graphs * 5 && taken > graphs, "%d damaged messages refused, %d taken", refused, taken);
    proc_free(f);
    proc_free(b);
    proc_free(a);
    vm_free(vm);
}

/* A message of more small objects than a block holds, from this VM or from
 * another: the others come as objects of their own. */
static void test_huge_message(bool wire) {
    VM *vm = vm_new();
    Process *a = proc_new(vm), *b = proc_new(vm), *f = fragment(vm);
    enum { N = 12000, LEN = 200 };
    ObjList *l = list_new(a, N);
    for (int i = 0; i < N; i++) {
        ObjArray *e = array_new(a, T_I64, LEN);
        for (int k = 0; k < LEN; k++) e->data[k].i = i;
        list_push(a, l, (Word){.r = &e->h}, T_R);
    }
    Word w = {.r = &l->h};
    if (wire) {
        ObjBytes *e = node_encode_value(a, a, w, T_R);
        CHECK(arrive(f, b, bytes_data(e), e->len, &w), "a huge message is refused");
    } else {
        w = deliver(a, f, b, w);
    }
    ObjList *c = w.r;
    int64_t h = handle_new(b, &c->h);
    for (int round = 0; round < 2; round++) {
        int block = 0, bad = 0;
        for (int i = 0; i < N; i++) {
            const ObjArray *e = c->items[i].r;
            block += e->h.slab != 0;
            for (int k = 0; k < LEN; k++) bad += e->data[k].i != i;
        }
        CHECK(!bad, "%d numbers of a huge message changed", bad);
        CHECK(!vm->slabs || (block > N / 2 && block < N), "%d of %d objects in the block", block, N);
        gc_collect(b);
    }
    handle_free(b, h);
    b->gc_major_req = true;
    gc_collect(b);
    CHECK(b->heap_bytes == 0 && b->chunk_bytes == 0, "%llu bytes left of a huge message", (unsigned long long)b->chunk_bytes);
    proc_free(f);
    proc_free(b);
    proc_free(a);
    vm_free(vm);
}

/* A receiver keeps up with its messages: the blocks of those it has dropped
 * are freed, and one it still holds a string of goes when that does. */
static void test_blocks_freed(void) {
    VM *vm = vm_new();
    if (!vm->slabs) { /* (AddressSanitizer: every object from malloc) */
        vm_free(vm);
        return;
    }
    Process *a = proc_new(vm), *b = proc_new(vm), *f = fragment(vm);
    ObjList *l = list_new(a, 4);
    for (int i = 0; i < 30; i++) list_push(a, l, (Word){.r = &str_new(a, "a string of some length", 23)->h}, T_R);
    int64_t kept = 0;
    uint64_t most = 0;
    for (int i = 0; i < 5000; i++) {
        ObjList *c = deliver(a, f, b, (Word){.r = &l->h}).r;
        CHECK(((Obj *)c->items[0].r)->slab && c->h.slab, "message %d is not in a block", i);
        if (i == 100) kept = handle_new(b, c->items[7].r);
        if (b->gc_pending) gc_collect(b);
        if (b->chunk_bytes > most) most = b->chunk_bytes;
    }
    CHECK(most < 1 << 20, "%llu bytes of blocks at once", (unsigned long long)most);
    gc_collect(b);
    for (int i = 0; i < 20; i++) { /* a minor collection takes off just what the message had added */
        uint64_t before = b->heap_bytes, majors = b->gc_majors;
        deliver(a, f, b, (Word){.r = &l->h});
        CHECK(b->heap_bytes > before, "a message of no bytes");
        gc_collect(b);
        CHECK(b->gc_majors == majors, "not a minor collection");
        CHECK(b->heap_bytes == before, "%llu bytes after a dropped message, not %llu", (unsigned long long)b->heap_bytes,
              (unsigned long long)before);
    }
    b->gc_major_req = true;
    gc_collect(b);
    CHECK(b->chunk_bytes > 0 && b->chunk_bytes < 4096, "%llu bytes for the block kept", (unsigned long long)b->chunk_bytes);
    CHECK(!memcmp(((ObjString *)handle_get(b, kept))->data, "a string of some length", 24), "the string kept changed");
    handle_free(b, kept);
    b->gc_major_req = true;
    gc_collect(b);
    CHECK(b->chunk_bytes == 0, "%llu bytes for nothing", (unsigned long long)b->chunk_bytes);
    proc_free(f);
    proc_free(b);
    proc_free(a);
    vm_free(vm);
}

/* Objects of every size up to GC_SMALL_MAX are in the chunks, whatever holes
 * are left there, and one kept at each collection does not cost a chunk. */
static void test_chunk_sizes(void) {
    VM *vm = vm_new();
    if (!vm->slabs) {
        vm_free(vm);
        return;
    }
    Process *p = proc_new(vm);
    for (uint32_t n = 0; sizeof(ObjArray) + n * sizeof(Word) <= GC_SMALL_MAX + 64; n++) {
        size_t size = sizeof(ObjArray) + n * sizeof(Word);
        ObjArray *a = array_new(p, T_I64, n);
        CHECK((a->h.slab != 0) == (size <= GC_SMALL_MAX), "an object of %zu bytes: %u granules", size, a->h.slab);
        for (uint32_t i = 0; i < n; i++) CHECK(a->data[i].u == 0, "an array of %u is not zeroed", n);
        memset(a->data, 0xEE, n * sizeof(Word));
    }
    int64_t h[8] = {0};
    for (int i = 0; i < 20000; i++) {
        ObjArray *a = array_new(p, T_I64, 34 + rnd(200)); /* 288 to 2,048 bytes and a little */
        for (uint32_t k = 0; k < a->len; k++) CHECK(a->data[k].u == 0, "array %d is not zeroed", i);
        for (uint32_t k = 0; k < a->len; k++) a->data[k].i = i;
        if (!p->gc_pending) continue;
        int k = (int)rnd(8); /* this one stays for a while */
        if (h[k]) {
            const ObjArray *o = (const ObjArray *)handle_get(p, h[k]);
            for (uint32_t j = 1; j < o->len; j++) CHECK(o->data[j].i == o->data[0].i, "an array kept was written over");
            handle_free(p, h[k]);
        }
        h[k] = handle_new(p, &a->h);
        gc_collect(p);
    }
    CHECK(p->chunk_bytes < 4 << 20, "%llu bytes of chunks", (unsigned long long)p->chunk_bytes);
    proc_free(p);
    vm_free(vm);
}

/* The search for the lines a collection left free, against a plain loop: every
 * length and start, for marks in runs of any length, with what would mislead
 * it just past the end. */
static void test_find_line(void) {
    uint8_t lines[64];
    rnd_state = 1;
    for (int round = 0; round < 400; round++) {
        uint32_t most = 1 + rnd(40);
        for (uint32_t i = 0, set = rnd(2); i < sizeof lines; set = !set)
            for (uint32_t k = 1 + rnd(most); k && i < sizeof lines; k--) lines[i++] = (uint8_t)set;
        for (uint32_t n = 0; n <= 40; n++)
            for (uint32_t i = 0; i <= n; i++)
                for (int set = 0; set < 2; set++) {
                    uint32_t want = i, past = lines[n];
                    while (want < n && lines[want] != set) want++;
                    lines[n] = (uint8_t)set;
                    uint32_t got = gc_find_line(lines, n, i, set);
                    lines[n] = (uint8_t)past;
                    CHECK(got == want, "line %u of %u, for a mark of %d: %u, not %u", i, n, set, got, want);
                }
    }
}

/* Small objects in a heap whose holes are all short, as one stays from each line
 * or few. After a collection, 32-byte arrays must fill every free line before
 * the heap takes another chunk, be zeroed, and leave those that stayed alone. */
static void test_short_holes(void) {
    VM *vm = vm_new();
    if (!vm->slabs) {
        vm_free(vm);
        return;
    }
    Process *p = proc_new(vm);
    static int64_t kept[4000];
    rnd_state = 1;
    for (int k = 0; k < 4000; k++) {
        ObjArray *a = NULL;
        for (int i = (int)rnd(12); i >= 0; i--) { /* up to 3 lines, the last array of which stays */
            a = array_new(p, T_I64, 1);
            CHECK(a->h.slab == 2 && a->data[0].u == 0, "an array is not 32 bytes, zeroed");
            a->data[0].i = k;
        }
        kept[k] = handle_new(p, &a->h);
        if (p->gc_pending) gc_collect(p);
    }
    for (int round = 0; round < 3; round++) {
        p->gc_major_req = true;
        gc_collect(p);
        uint64_t bytes, lines, used, now;
        gc_chunk_usage(p, &bytes, &lines, &used);
        CHECK(lines - used > 1000, "only %llu lines are free", (unsigned long long)(lines - used));
        for (uint64_t i = (lines - used) * 4; i > 0; i--) {
            ObjArray *a = array_new(p, T_I64, 1);
            CHECK(a->data[0].u == 0, "an array in a hole is not zeroed");
            a->data[0].i = -1;
        }
        now = p->chunk_bytes;
        CHECK(now == bytes, "%llu bytes of chunks, not %llu, with lines free", (unsigned long long)now, (unsigned long long)bytes);
        array_new(p, T_I64, 1);
        CHECK(p->chunk_bytes > bytes, "every line was full, but one more array fit");
    }
    for (int k = 0; k < 4000; k++) {
        const ObjArray *a = (const ObjArray *)handle_get(p, kept[k]);
        CHECK(a->len == 1 && a->data[0].i == k, "array %d was written over", k);
    }
    proc_free(p);
    vm_free(vm);
}

/* ---- hashes ----
 *
 * The processor's instructions for SHA-256, or the plain C where it has none,
 * and CRC-32 however this build makes it: known answers, and random data of
 * every length around their blocks, at every alignment, given whole and in
 * pieces, against the plain C and a CRC a bit at a time. */
static void digest(const void *data, size_t n, size_t piece, bool plain, uint8_t out[32]) {
    sha256_plain = plain;
    Sha256 s;
    sha256_init(&s);
    CHECK(!plain || !s.hw, "the plain C was not used");
    for (size_t i = 0; i < n; i += piece) sha256_update(&s, (const uint8_t *)data + i, n - i < piece ? n - i : piece);
    sha256_final(&s, out);
    sha256_plain = false;
}

static void test_hashes(void) {
    static const struct { const char *text, *hex; } KNOWN[] = { /* FIPS 180-4's examples, and none */
        {"", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
        {"abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
        {"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
         "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"},
    };
    uint8_t a[32], b[32];
    for (size_t i = 0; i < sizeof KNOWN / sizeof *KNOWN; i++)
        for (int plain = 0; plain < 2; plain++) {
            char hex[65];
            digest(KNOWN[i].text, strlen(KNOWN[i].text), 1000, plain, a);
            for (int k = 0; k < 32; k++) snprintf(hex + 2 * k, 3, "%02x", a[k]);
            CHECK(!strcmp(hex, KNOWN[i].hex), "SHA-256 of \"%s\" (%s) is %s", KNOWN[i].text, plain ? "plain" : "hardware", hex);
        }
    static uint8_t data[1100];
    rnd_state = 1;
    for (size_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)rnd(256);
    CHECK(crc32("123456789", 9) == 0xCBF43926u && crc32("", 0) == 0, "CRC-32's known answers");
    for (size_t n = 0; n < 1000; n++) {
        const uint8_t *d = data + n % 17;
        digest(d, n, 2000, false, a);
        digest(d, n, 1 + rnd(150), n % 2, b);
        CHECK(!memcmp(a, b, 32), "SHA-256 of %zu bytes differs in pieces", n);
        digest(d, n, 2000, true, b);
        CHECK(!memcmp(a, b, 32), "SHA-256 of %zu bytes differs from the plain C's", n);
        uint32_t c = 0xFFFFFFFFu;
        for (size_t i = 0; i < n; i++) {
            c ^= d[i];
            for (int k = 0; k < 8; k++) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0);
        }
        CHECK(crc32(d, n) == (c ^ 0xFFFFFFFFu), "the CRC-32 of %zu bytes", n);
    }
    printf("check-unit: SHA-256 with %s\n", sha256_has_hw() ? "the processor's instructions" : "plain C alone");
}

/* ---- fma ----
 *
 * The one written in integers, which stands in for a C library's that rounds
 * twice, against the library's own where that is right: at the edges, and for
 * random numbers whose product and sum are near each other, cancel, overflow
 * or are subnormal. */
static double from_bits(uint64_t u) {
    double d;
    memcpy(&d, &u, 8);
    return d;
}

static uint64_t fma_check(double x, double y, double z) {
    double got = fma_exact(x, y, z);
    uint64_t g;
    memcpy(&g, &got, 8);
#ifndef __OpenBSD__
    double want = fma(x, y, z);
    CHECK((got != got && want != want) || !memcmp(&got, &want, 8), "fma(%a, %a, %a) is %a, not %a", x, y, z, want, got);
#endif
    return g;
}

static void test_fma(void) {
    static const double EDGES[] = {0.0, -0.0, 5e-324, -5e-324, 1e-323, 2.2250738585072014e-308, 2.225073858507201e-308, 0.5,
        0.49999999999999994, 1.0, -1.0, 1.0000000000000002, 1.5, -1.5, 9007199254740991.0, 1e300, 1.7976931348623157e308,
        -1.7976931348623157e308, 1.4916681462400413e-154, 1.3407807929942596e154, INFINITY, -INFINITY, NAN};
    enum { N = sizeof EDGES / sizeof *EDGES };
    for (int i = 0; i < N * N * N; i++) fma_check(EDGES[i % N], EDGES[i / N % N], EDGES[i / N / N]);
    /* Known: just under 1.5, and just over 0.5, of the smallest double. */
    double tiny = 5e-324;
    CHECK(fma_check(tiny, 0.49999999999999994, tiny) == 1, "just under 1.5 of the smallest double");
    CHECK(fma_check(tiny, 0.5, tiny) == 2, "1.5 of the smallest double, to even");
    CHECK(fma_check(tiny, 0.5000000000000001, 0.0) == 1 && fma_check(tiny, 0.5, 0.0) == 0, "about half of the smallest double");
    rnd_state = 1;
    for (int i = 0; i < 2000000; i++) {
        uint64_t u[3];
        for (int k = 0; k < 3; k++) {
            u[k] = (uint64_t)rnd(1u << 30) << 34 ^ (uint64_t)rnd(1u << 30) << 12 ^ rnd(1u << 12);
            if (rnd(4) == 0) u[k] &= ~(uint64_t)0 << rnd(53); /* few bits: ties */
        }
        double x = from_bits(u[0]), y = from_bits(u[1]), z = from_bits(u[2]);
        if (i & 1) { /* z about as large as the product, or its negative, or near the smallest */
            int e = (int)rnd(8) ? (int)rnd(240) - 120 : 0;
            y = ldexp(frexp(y, &(int){0}), i & 2 ? (int)rnd(2000) - 1000 : -1040 - (int)rnd(60));
            x = ldexp(frexp(x, &(int){0}), i & 2 ? 0 : (int)rnd(40));
            z = i & 4 ? ldexp(-x * y, e / 60) : ldexp(frexp(z, &(int){0}), ilogb(x * y == 0 || !isfinite(x * y) ? 1e-300 : x * y) + e);
        }
        fma_check(x, y, z);
    }
}

int main(void) {
    test_fma();
    crc32_init();
    test_hashes();
    test_chunk_sizes();
    test_find_line();
    test_short_holes();
    test_blocks_freed();
    test_huge_message(false);
    test_huge_message(true);
    test_messages(2000);
    test_node_messages(1000);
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
