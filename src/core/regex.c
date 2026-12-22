/* regex.c - see regex.h. A pattern is parsed to a tree and compiled to a small
 * program for Thompson's and Pike's NFA simulation: one thread per state, in
 * priority order, each with its captures. A state is entered once per
 * position, which is what bounds the work, in each of the three engines that
 * run the program ("running", below). */
#include <stdarg.h>
#include <stdio.h>

#include "regex.h"
#include "unicode.h"

#define MAX_PROGRAM 65536     /* instructions */
#define MAX_THREAD_WORDS (1u << 22) /* instructions x capture slots: the scratch memory of a search */
#define MAX_REPEAT 1000
#define MAX_DEPTH 500         /* of parentheses */

/* ---- the tree ---- */

enum { N_EMPTY, N_CHAR, N_ANY, N_CLASS, N_ASSERT, N_CAT, N_ALT, N_REPEAT, N_GROUP };
enum { A_BOL, A_EOL, A_BOT, A_EOT, A_WORD, A_NOT_WORD };

typedef struct Node {
    int kind;
    uint32_t cp;      /* N_CHAR */
    int index;        /* N_CLASS; N_ASSERT: A_*; N_GROUP: its number, or -1 */
    int min, max;     /* N_REPEAT; max -1: no limit */
    bool greedy;
    bool icase, dotall, multiline;
    struct Node *a, *b;
} Node;

/* A class: ranges and named sets, all or'd, perhaps negated. */
enum { S_DIGIT, S_WORD, S_SPACE, S_LETTER, S_NUMBER, S_PUNCT, S_UPPER, S_LOWER };

typedef struct {
    uint32_t lo, hi;
    int set;     /* S_*, or -1 for a range */
    bool negate; /* of the set */
} ClassItem;

typedef struct {
    VEC(ClassItem) items;
    bool negate, icase;
    uint64_t ascii[2]; /* which of the first 128 characters it matches, all told (prepare) */
} Class;

/* ---- the program ---- */

enum { R_CHAR, R_CHAR_I, R_ANY, R_ANY_NL, R_CLASS, R_SPLIT, R_JMP, R_SAVE, R_ASSERT, R_MATCH };

typedef struct {
    uint8_t op;
    uint32_t x, y; /* R_SPLIT: x is preferred */
} RInsn;

/* The backtracker's and the Pike VM's stacks. */
typedef struct {
    uint32_t pc;
    int slot;   /* >= 0: restore the captures' slot to `at` when this comes off the stack */
    int64_t at; /* else: the byte to go on at (the backtracker) */
} Job;

typedef struct Dfa Dfa;
static void dfa_free(Dfa *d);

struct Regex {
    VEC(RInsn) code;
    VEC(Class) classes;
    int groups;
    VEC(char *) names; /* names.v[i]: group i + 1's, or NULL */
    unsigned engines; /* REGEX_PLAIN...: for tests */
    /* what a search looks for first (prepare) */
    bool prepared;
    bool anchored;     /* a match starts at the text's beginning, if anywhere */
    bool nonempty;     /* a match takes a character, and its first byte is in `first` */
    bool lit_whole;    /* `lit` is all there is to match */
    uint8_t ctx_mask;  /* what the pattern's assertions need of the character before (C_*) */
    uint8_t first[256];
    char lit[32];      /* the bytes every match starts with */
    size_t nlit, rare; /* and the rarest of them */
    /* what searches build, and the next one uses (search) */
    int64_t *caps;
    Dfa *dfa;
    void *pike;
    VEC(uint64_t) visited;
    VEC(Job) jobs;
};

/* ---- parsing ---- */

typedef struct {
    Regex *re;
    const unsigned char *s;
    size_t n, i;
    unsigned flags;
    int depth;
    char *err;
    size_t errlen;
    bool failed;
    VEC(Node *) nodes; /* all of them, to free */
} Parser;

static void fail(Parser *p, const char *fmt, ...) MLWS_PRINTF(2, 3);
static void fail(Parser *p, const char *fmt, ...) {
    if (p->failed) return;
    p->failed = true;
    char msg[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    snprintf(p->err, p->errlen, "%s at offset %zu", msg, p->i);
}

static Node *node(Parser *p, int kind) {
    Node *n = xcalloc(1, sizeof *n);
    n->kind = kind;
    n->icase = (p->flags & REGEX_ICASE) != 0;
    n->dotall = (p->flags & REGEX_DOTALL) != 0;
    n->multiline = (p->flags & REGEX_MULTILINE) != 0;
    VEC_PUSH(p->nodes, n);
    return n;
}

static bool more(const Parser *p) { return p->i < p->n; }
static int peek(const Parser *p) { return more(p) ? p->s[p->i] : -1; }
static bool eat(Parser *p, char c) {
    if (peek(p) != (unsigned char)c) return false;
    p->i++;
    return true;
}

static uint32_t next_cp(Parser *p) {
    size_t i = p->i;
    uint32_t cp = uni_utf8_next(p->s, p->n, &i);
    p->i = i;
    return cp;
}

static int hex_digit(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if ((c | 32) >= 'a' && (c | 32) <= 'f') return (c | 32) - 'a' + 10;
    return -1;
}

/* \xHH, \x{H...} or \uHHHH: after the letter. */
static uint32_t parse_hex(Parser *p, int digits) {
    uint32_t cp = 0;
    if (digits == 2 && eat(p, '{')) {
        int k = 0;
        for (; hex_digit(peek(p)) >= 0 && k < 8; k++) cp = cp * 16 + (uint32_t)hex_digit(p->s[p->i++]);
        if (!k || !eat(p, '}') || cp > 0x10FFFF) fail(p, "bad \\x{...}");
        return cp;
    }
    for (int k = 0; k < digits; k++) {
        int d = hex_digit(peek(p));
        if (d < 0) {
            fail(p, "bad hexadecimal escape");
            return 0;
        }
        cp = cp * 16 + (uint32_t)d;
        p->i++;
    }
    return cp;
}

/* \d \w \s and their negations, \p{...}: after the backslash, at the letter. */
static bool parse_set(Parser *p, ClassItem *it) {
    int c = peek(p);
    it->lo = it->hi = 0;
    switch (c) {
    case 'd': case 'D': it->set = S_DIGIT; break;
    case 'w': case 'W': it->set = S_WORD; break;
    case 's': case 'S': it->set = S_SPACE; break;
    case 'p': case 'P': {
        p->i++;
        const char *name;
        size_t len;
        if (eat(p, '{')) {
            name = (const char *)p->s + p->i;
            while (more(p) && peek(p) != '}') p->i++;
            len = (size_t)((const char *)p->s + p->i - name);
            if (!eat(p, '}')) fail(p, "missing } in \\p");
        } else {
            name = (const char *)p->s + p->i;
            len = more(p) ? 1 : 0;
            p->i += len;
        }
        static const struct { const char *name; int set; } SETS[] = {
            {"L", S_LETTER}, {"N", S_NUMBER}, {"P", S_PUNCT}, {"Lu", S_UPPER}, {"Ll", S_LOWER}, {"Nd", S_DIGIT},
        };
        it->set = -1;
        for (size_t k = 0; k < sizeof SETS / sizeof SETS[0]; k++)
            if (strlen(SETS[k].name) == len && !memcmp(SETS[k].name, name, len)) it->set = SETS[k].set;
        if (it->set < 0) fail(p, "unknown class \\p{%.*s}", (int)(len > 20 ? 20 : len), name);
        it->negate = c == 'P';
        return true;
    }
    default: return false;
    }
    it->negate = c >= 'A' && c <= 'Z';
    p->i++;
    return true;
}

/* A character after a backslash, at the letter. */
static uint32_t parse_escape_char(Parser *p) {
    if (!more(p)) {
        fail(p, "a pattern ends in a backslash");
        return 0;
    }
    uint32_t c = next_cp(p);
    switch (c) {
    case 'n': return '\n';
    case 't': return '\t';
    case 'r': return '\r';
    case 'f': return '\f';
    case 'v': return '\v';
    case 'a': return 7;
    case '0': return 0;
    case 'e': return 27;
    case 'x': return parse_hex(p, 2);
    case 'u': return parse_hex(p, 4);
    default:
        if ((c >= '1' && c <= '9')) fail(p, "backreferences are not supported");
        else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) fail(p, "unknown escape \\%c", (char)c);
        return c;
    }
}

static int add_class(Parser *p, Class c) {
    VEC_PUSH(p->re->classes, c);
    return (int)p->re->classes.n - 1;
}

static Node *parse_class(Parser *p) {
    Class c = {0};
    c.icase = (p->flags & REGEX_ICASE) != 0;
    c.negate = eat(p, '^');
    bool first = true;
    while (more(p) && (first || peek(p) != ']')) {
        first = false;
        ClassItem it = {0, 0, -1, false};
        uint32_t lo;
        if (eat(p, '\\')) {
            if (parse_set(p, &it)) {
                VEC_PUSH(c.items, it);
                continue;
            }
            lo = parse_escape_char(p);
        } else {
            lo = next_cp(p);
        }
        uint32_t hi = lo;
        if (peek(p) == '-' && p->i + 1 < p->n && p->s[p->i + 1] != ']') {
            p->i++;
            if (eat(p, '\\')) hi = parse_escape_char(p);
            else hi = next_cp(p);
            if (hi < lo) fail(p, "a range out of order");
        }
        it.lo = lo;
        it.hi = hi;
        VEC_PUSH(c.items, it);
    }
    if (!eat(p, ']')) fail(p, "missing ]");
    Node *n = node(p, N_CLASS);
    n->index = add_class(p, c);
    return n;
}

static Node *parse_alt(Parser *p);

/* (?flags), (?flags:...), (?:...), (?P<name>...), (?<name>...), (...) */
static Node *parse_group(Parser *p) {
    unsigned saved = p->flags;
    bool capture = true, scoped = true;
    char *name = NULL;
    if (eat(p, '?')) {
        capture = false;
        if (peek(p) == 'P' || peek(p) == '<') {
            eat(p, 'P');
            if (!eat(p, '<')) fail(p, "bad group");
            size_t start = p->i;
            while (more(p) && peek(p) != '>') p->i++;
            name = xstrndup((const char *)p->s + start, p->i - start);
            if (!eat(p, '>') || !*name) fail(p, "bad group name");
            capture = true;
        } else if (peek(p) == '=' || peek(p) == '!' || peek(p) == '<') {
            fail(p, "lookaround is not supported");
        } else {
            bool on = true;
            while (more(p) && peek(p) != ':' && peek(p) != ')') {
                int c = p->s[p->i++];
                unsigned f = c == 'i' ? REGEX_ICASE : c == 'm' ? REGEX_MULTILINE : c == 's' ? REGEX_DOTALL : 0;
                if (c == '-') on = false;
                else if (!f) fail(p, "unknown flag");
                else if (on) p->flags |= f;
                else p->flags &= ~f;
            }
            if (eat(p, ')')) { /* for the rest of the enclosing group */
                return node(p, N_EMPTY);
            }
            if (!eat(p, ':')) fail(p, "bad group");
        }
    }
    int index = -1;
    if (capture) {
        index = ++p->re->groups;
        VEC_PUSH(p->re->names, name);
    } else {
        free(name);
    }
    if (++p->depth > MAX_DEPTH) fail(p, "groups nested too deep");
    Node *body = parse_alt(p);
    p->depth--;
    if (!eat(p, ')')) fail(p, "missing )");
    if (scoped) p->flags = saved;
    Node *n = node(p, N_GROUP);
    n->index = index;
    n->a = body;
    return n;
}

static Node *assertion(Parser *p, int which) {
    Node *n = node(p, N_ASSERT);
    n->index = which;
    return n;
}

static Node *parse_atom(Parser *p) {
    if (eat(p, '(')) return parse_group(p);
    if (eat(p, '[')) return parse_class(p);
    if (eat(p, '.')) return node(p, N_ANY);
    if (eat(p, '^')) return assertion(p, A_BOL);
    if (eat(p, '$')) return assertion(p, A_EOL);
    if (eat(p, '\\')) {
        if (eat(p, 'b')) return assertion(p, A_WORD);
        if (eat(p, 'B')) return assertion(p, A_NOT_WORD);
        if (eat(p, 'A')) return assertion(p, A_BOT);
        if (eat(p, 'z')) return assertion(p, A_EOT);
        ClassItem it = {0, 0, -1, false};
        if (parse_set(p, &it)) {
            Class c = {0};
            VEC_PUSH(c.items, it);
            Node *n = node(p, N_CLASS);
            n->index = add_class(p, c);
            return n;
        }
        Node *n = node(p, N_CHAR);
        n->cp = parse_escape_char(p);
        return n;
    }
    int c = peek(p);
    if (c == '*' || c == '+' || c == '?') fail(p, "nothing to repeat");
    Node *n = node(p, N_CHAR);
    n->cp = next_cp(p);
    return n;
}

/* {m}, {m,}, {m,n}: true if there is one (a { that does not start one is a
 * character, as in most engines). */
static bool parse_counts(Parser *p, int *min, int *max) {
    size_t at = p->i;
    if (!eat(p, '{')) return false;
    long lo = 0, hi = -1;
    bool any = false;
    while (peek(p) >= '0' && peek(p) <= '9' && lo <= MAX_REPEAT) lo = lo * 10 + (p->s[p->i++] - '0'), any = true;
    if (any && eat(p, ',')) {
        if (peek(p) >= '0' && peek(p) <= '9') {
            hi = 0;
            while (peek(p) >= '0' && peek(p) <= '9' && hi <= MAX_REPEAT) hi = hi * 10 + (p->s[p->i++] - '0');
        }
    } else {
        hi = lo;
    }
    if (!any || !eat(p, '}')) {
        p->i = at;
        return false;
    }
    if (lo > MAX_REPEAT || hi > MAX_REPEAT) fail(p, "a repeat of more than %d", MAX_REPEAT);
    if (hi >= 0 && hi < lo) fail(p, "a repeat out of order");
    *min = (int)lo;
    *max = (int)hi;
    return true;
}

static Node *parse_repeat(Parser *p) {
    Node *a = parse_atom(p);
    for (;;) {
        int min, max;
        if (eat(p, '*')) min = 0, max = -1;
        else if (eat(p, '+')) min = 1, max = -1;
        else if (eat(p, '?')) min = 0, max = 1;
        else if (!parse_counts(p, &min, &max)) return a;
        Node *n = node(p, N_REPEAT);
        n->a = a;
        n->min = min;
        n->max = max;
        n->greedy = !eat(p, '?');
        a = n;
    }
}

static Node *parse_cat(Parser *p) {
    Node *left = NULL;
    while (more(p) && peek(p) != '|' && peek(p) != ')' && !p->failed) {
        Node *r = parse_repeat(p);
        if (!left) {
            left = r;
            continue;
        }
        Node *n = node(p, N_CAT);
        n->a = left;
        n->b = r;
        left = n;
    }
    return left ? left : node(p, N_EMPTY);
}

static Node *parse_alt(Parser *p) {
    Node *left = parse_cat(p);
    while (eat(p, '|')) {
        Node *n = node(p, N_ALT);
        n->a = left;
        n->b = parse_cat(p);
        left = n;
    }
    return left;
}

/* ---- compiling ---- */

static uint32_t emit(Parser *p, uint8_t op, uint32_t x, uint32_t y) {
    if (p->re->code.n >= MAX_PROGRAM) {
        fail(p, "the pattern is too large");
        return 0;
    }
    RInsn in = {op, x, y};
    VEC_PUSH(p->re->code, in);
    return (uint32_t)p->re->code.n - 1;
}

static uint32_t here(const Parser *p) { return (uint32_t)p->re->code.n; }

static void gen(Parser *p, const Node *n);

/* Whether a tree can match nothing. */
static bool nullable(const Node *n) {
    switch (n->kind) {
    case N_EMPTY: case N_ASSERT: return true;
    case N_CAT: return nullable(n->a) && nullable(n->b);
    case N_ALT: return nullable(n->a) || nullable(n->b);
    case N_GROUP: return nullable(n->a);
    case N_REPEAT: return !n->min || nullable(n->a);
    default: return false;
    }
}

static void set_split(Parser *p, uint32_t at, uint32_t body, bool greedy) {
    p->re->code.v[at].x = greedy ? body : here(p);
    p->re->code.v[at].y = greedy ? here(p) : body;
}

/* A loop. With a body that can match nothing it is (x+)?, with the choice
 * after the body: a pass that matched nothing finds that choice's way back
 * already taken at this position and leaves the loop, as a backtracking matcher
 * does. */
static void gen_star(Parser *p, const Node *body, bool greedy) {
    uint32_t split = emit(p, R_SPLIT, 0, 0);
    gen(p, body);
    if (nullable(body)) {
        uint32_t again = emit(p, R_SPLIT, 0, 0);
        if (p->failed) return;
        set_split(p, split, split + 1, greedy);
        set_split(p, again, split + 1, greedy);
        return;
    }
    emit(p, R_JMP, split, 0);
    if (p->failed) return;
    set_split(p, split, split + 1, greedy);
}

static void gen_repeat(Parser *p, const Node *n) {
    for (int i = 0; i < n->min && !p->failed; i++) gen(p, n->a);
    if (n->max < 0) {
        gen_star(p, n->a, n->greedy);
        return;
    }
    VEC(uint32_t) splits = {0};
    for (int i = n->min; i < n->max && !p->failed; i++) {
        VEC_PUSH(splits, emit(p, R_SPLIT, 0, 0));
        gen(p, n->a);
    }
    for (size_t i = 0; i < splits.n && !p->failed; i++) {
        RInsn *s = &p->re->code.v[splits.v[i]];
        s->x = n->greedy ? splits.v[i] + 1 : here(p);
        s->y = n->greedy ? here(p) : splits.v[i] + 1;
    }
    VEC_FREE(splits);
}

static uint32_t fold(uint32_t cp) { return (uint32_t)((int32_t)cp + uni_record(cp)->d_fold); }

static void gen(Parser *p, const Node *n) {
    if (p->failed) return;
    switch (n->kind) {
    case N_EMPTY: break;
    case N_CHAR:
        if (n->icase) emit(p, R_CHAR_I, fold(n->cp), 0);
        else emit(p, R_CHAR, n->cp, 0);
        break;
    case N_ANY: emit(p, n->dotall ? R_ANY_NL : R_ANY, 0, 0); break;
    case N_CLASS: emit(p, R_CLASS, (uint32_t)n->index, 0); break;
    case N_ASSERT: {
        int a = n->index;
        emit(p, R_ASSERT, (uint32_t)(a == A_BOL && !n->multiline ? A_BOT : a == A_EOL && !n->multiline ? A_EOT : a), 0);
        break;
    }
    case N_CAT:
        gen(p, n->a);
        gen(p, n->b);
        break;
    case N_ALT: {
        uint32_t split = emit(p, R_SPLIT, 0, 0);
        gen(p, n->a);
        uint32_t jmp = emit(p, R_JMP, 0, 0);
        uint32_t second = here(p);
        gen(p, n->b);
        if (p->failed) return;
        p->re->code.v[split].x = split + 1;
        p->re->code.v[split].y = second;
        p->re->code.v[jmp].x = here(p);
        break;
    }
    case N_REPEAT: gen_repeat(p, n); break;
    case N_GROUP:
        if (n->index >= 0) emit(p, R_SAVE, (uint32_t)n->index * 2, 0);
        gen(p, n->a);
        if (n->index >= 0) emit(p, R_SAVE, (uint32_t)n->index * 2 + 1, 0);
        break;
    default: break;
    }
}

void regex_free(Regex *re) {
    if (!re) return;
    VEC_FREE(re->code);
    for (size_t i = 0; i < re->classes.n; i++) VEC_FREE(re->classes.v[i].items);
    VEC_FREE(re->classes);
    for (size_t i = 0; i < re->names.n; i++) free(re->names.v[i]);
    VEC_FREE(re->names);
    free(re->caps);
    dfa_free(re->dfa);
    free(re->pike);
    VEC_FREE(re->visited);
    VEC_FREE(re->jobs);
    free(re);
}

Regex *regex_compile(const char *pattern, size_t n, unsigned flags, char *err, size_t errlen) {
    Regex *re = xcalloc(1, sizeof *re);
    Parser p = {re, (const unsigned char *)pattern, n, 0, flags, 0, err, errlen, false, {0}};
    Node *root = parse_alt(&p);
    if (more(&p)) fail(&p, "unmatched )");
    if (!p.failed) {
        emit(&p, R_SAVE, 0, 0);
        gen(&p, root);
        emit(&p, R_SAVE, 1, 0);
        emit(&p, R_MATCH, 0, 0);
    }
    if (!p.failed && re->code.n * (size_t)(2 * (re->groups + 1)) > MAX_THREAD_WORDS) fail(&p, "the pattern is too large");
    for (size_t i = 0; i < p.nodes.n; i++) free(p.nodes.v[i]);
    VEC_FREE(p.nodes);
    if (p.failed) {
        regex_free(re);
        return NULL;
    }
    return re;
}

int regex_groups(const Regex *re) { return re->groups; }

const char *regex_group_name(const Regex *re, int group) {
    return group >= 1 && (size_t)group <= re->names.n ? re->names.v[group - 1] : NULL;
}

int regex_group_named(const Regex *re, const char *name) {
    for (size_t i = 0; i < re->names.n; i++)
        if (re->names.v[i] && !strcmp(re->names.v[i], name)) return (int)i + 1;
    return -1;
}

/* ---- running ----
 *
 * Three engines run the same program, and find the same match:
 *
 *   the DFA        what the threads of the Pike VM do at a character depends on
 *                  nothing but where they are, so each set of places is a state,
 *                  made when first reached, and what a character leads to is
 *                  looked up. It finds where the match ends, and most often
 *                  where it starts, but no groups.
 *   the backtracker  tries one way after another, as Perl does, but never the
 *                  same instruction twice at one byte, so it is as linear as the
 *                  others. It finds the groups, within the span the DFA found,
 *                  or alone in a short text; its memory is a bit for each
 *                  instruction at each byte.
 *   the Pike VM    every way at once, each with its groups: for spans too long
 *                  for the backtracker, and patterns with too many states.
 *
 * Before any of them, the bytes no match can start with are skipped. What a
 * search builds stays with the regex for the next, within limits. */

#define DFA_MAX_PROGRAM 2048      /* instructions; longer programs do without the DFA */
#define DFA_MAX_BYTES (256u << 10) /* of states; then they are thrown away */
#define BITS_MAX (2u << 20)       /* the backtracker's memory, in bits */
#define KEEP_BYTES (64u << 10)    /* scratch memory kept between searches */
#define SHORT_TEXT 32             /* the backtracker alone, up to this many bytes */
#define SHORT_ANCHORED 512        /* the same, for an anchored pattern with groups */

static bool in_set(uint32_t cp, int set) {
    switch (set) {
    case S_DIGIT: return uni_digit(cp) >= 0;
    case S_WORD: return cp == '_' || uni_is_letter(cp) || uni_is_number(cp);
    case S_SPACE: return uni_has(cp, UNI_P_WHITE);
    case S_LETTER: return uni_is_letter(cp);
    case S_NUMBER: return uni_is_number(cp);
    case S_PUNCT: return uni_is_punct(cp);
    case S_UPPER: return uni_has(cp, UNI_P_UPPER);
    default: return uni_has(cp, UNI_P_LOWER);
    }
}

static bool class_has(const Class *c, uint32_t cp) {
    for (size_t i = 0; i < c->items.n; i++) {
        const ClassItem *it = &c->items.v[i];
        if (it->set >= 0 ? in_set(cp, it->set) != it->negate : cp >= it->lo && cp <= it->hi) return true;
    }
    return false;
}

static bool class_test(const Class *c, uint32_t cp) {
    bool in = class_has(c, cp);
    if (!in && c->icase) {
        const UniRecord *r = uni_record(cp);
        in = class_has(c, (uint32_t)((int32_t)cp + r->d_fold)) || class_has(c, (uint32_t)((int32_t)cp + r->d_lower)) ||
             class_has(c, (uint32_t)((int32_t)cp + r->d_upper));
    }
    return in != c->negate;
}

static bool class_match(const Class *c, uint32_t cp) {
    return cp < 128 ? c->ascii[cp >> 6] >> (cp & 63) & 1 : class_test(c, cp);
}

static bool is_word(uint32_t cp) {
    if (cp < 128) return (cp >= '0' && cp <= '9') || ((cp | 32) >= 'a' && (cp | 32) <= 'z') || cp == '_';
    return in_set(cp, S_WORD);
}

/* Whether an instruction that takes a character takes this one. */
static bool takes(const Regex *re, const RInsn *in, uint32_t cp) {
    switch (in->op) {
    case R_CHAR: return cp == in->x;
    case R_CHAR_I: return fold(cp) == in->x;
    case R_ANY: return cp != '\n';
    case R_ANY_NL: return true;
    case R_CLASS: return class_match(&re->classes.v[in->x], cp);
    default: return false;
    }
}

/* The character before byte i. */
static uint32_t cp_before(const unsigned char *s, size_t i) {
    size_t k = i - 1;
    if (s[k] < 0x80) return s[k];
    while (k > 0 && i - k < 4 && (s[k] & 0xC0) == 0x80) k--;
    size_t at = k;
    uint32_t cp = uni_utf8_next(s, i, &at);
    return at == i ? cp : 0xFFFD;
}

/* What an assertion can see of a place: C_* of the character before it, and of
 * the one after. */
enum { C_BOT = 1, C_NL = 2, C_WORD = 4, C_EOT = 8 };

static unsigned ctx_of(uint32_t cp) { return (cp == '\n' ? C_NL : 0) | (is_word(cp) ? C_WORD : 0); }
static unsigned ctx_before(const unsigned char *s, size_t i) { return i ? ctx_of(cp_before(s, i)) : C_BOT; }
static unsigned ctx_after(const unsigned char *s, size_t n, size_t i) {
    return i < n ? ctx_of(uni_utf8_next(s, n, &i)) : C_EOT;
}

static bool holds(uint32_t which, unsigned before, unsigned after) {
    switch (which) {
    case A_BOT: return before & C_BOT;
    case A_EOT: return after & C_EOT;
    case A_BOL: return before & (C_BOT | C_NL);
    case A_EOL: return after & (C_EOT | C_NL);
    default: return (!(before & C_WORD) != !(after & C_WORD)) == (which == A_WORD);
    }
}

/* ---- what a search looks for first ---- */

/* How common a byte is in text and code, roughly: a search for a literal looks
 * for its rarest. */
static int commonness(unsigned char c) {
    if (c == ' ' || c == 'e' || c == 't') return 9;
    if (c && strchr("aoinshrdlu\n", c)) return 8;
    if (c >= 'a' && c <= 'z') return strchr("jqxz", c) ? 3 : 6;
    if (c >= '0' && c <= '9') return 5;
    if (c >= 0x80) return 5;
    if (c && strchr(".,\"'()=-_/:;", c)) return 5;
    return c >= 'A' && c <= 'Z' ? 4 : 2;
}

static void literal_byte(Regex *re, unsigned char c) { re->lit[re->nlit++] = (char)c; }

/* The bytes every match starts with, and whether they are all of it. */
static void find_literal(Regex *re) {
    uint32_t pc = 0;
    for (size_t k = 0; k < re->code.n; k++) {
        const RInsn *in = &re->code.v[pc];
        if (in->op == R_SAVE) pc++;
        else if (in->op == R_JMP) pc = in->x;
        else if (in->op == R_CHAR && in->x != 0xFFFD && re->nlit + 4 <= sizeof re->lit) {
            StrBuf b = {0};
            uni_utf8_put(&b, in->x);
            size_t i = 0;
            bool ok = uni_utf8_next((const unsigned char *)b.s, b.n, &i) == in->x && i == b.n; /* (not a surrogate) */
            for (size_t j = 0; ok && j < b.n; j++) literal_byte(re, (unsigned char)b.s[j]);
            free(b.s);
            if (!ok) break;
            pc++;
        } else {
            re->lit_whole = in->op == R_MATCH && re->nlit;
            break;
        }
    }
    for (size_t i = 1; i < re->nlit; i++)
        if (commonness((unsigned char)re->lit[i]) < commonness((unsigned char)re->lit[re->rare])) re->rare = i;
}

/* Follow what takes no character from the start, every assertion holding
 * (but the text's beginning, if !bot): the instructions reached that take a
 * character get `first`'s bytes. False: a match, or nothing at all, was
 * reached, so nothing can be said of a first byte. */
static bool find_first(Regex *re, bool bot, bool *any) {
    size_t np = re->code.n, top = 0;
    uint8_t *seen = xcalloc(np, 1);
    uint32_t *stack = xmalloc((2 * np + 4) * sizeof *stack);
    bool empty = false;
    *any = false;
    stack[top++] = 0;
    while (top) {
        uint32_t pc = stack[--top];
        if (seen[pc]) continue;
        seen[pc] = 1;
        const RInsn *in = &re->code.v[pc];
        switch (in->op) {
        case R_JMP: stack[top++] = in->x; break;
        case R_SPLIT: stack[top++] = in->y, stack[top++] = in->x; break;
        case R_SAVE: stack[top++] = pc + 1; break;
        case R_ASSERT:
            if (bot || in->x != A_BOT) stack[top++] = pc + 1;
            break;
        case R_MATCH: empty = true, *any = true; break;
        default:
            *any = true;
            for (uint32_t c = 0; c < 128; c++)
                if (takes(re, in, c)) re->first[c] = 1;
            if (in->op == R_CHAR && in->x != 0xFFFD) {
                if (in->x < 0x80) break;
                StrBuf b = {0};
                uni_utf8_put(&b, in->x);
                re->first[(unsigned char)b.s[0]] = 1;
                free(b.s);
            } else {
                memset(re->first + 128, 1, 128);
            }
        }
    }
    free(seen);
    free(stack);
    return !empty;
}

/* What is worked out once, at the first search. */
static void prepare(Regex *re) {
    re->prepared = true;
    for (size_t i = 0; i < re->classes.n; i++) {
        Class *c = &re->classes.v[i];
        for (uint32_t cp = 0; cp < 128; cp++)
            if (class_test(c, cp)) c->ascii[cp >> 6] |= 1ull << (cp & 63);
    }
    bool any;
    find_first(re, false, &any);
    re->anchored = !any;
    memset(re->first, 0, sizeof re->first);
    re->nonempty = find_first(re, true, &any);
    find_literal(re);
    for (size_t i = 0; i < re->code.n; i++) {
        const RInsn *in = &re->code.v[i];
        if (in->op != R_ASSERT) continue;
        if (in->x == A_BOT) re->ctx_mask |= C_BOT;
        if (in->x == A_BOL) re->ctx_mask |= C_BOT | C_NL;
        if (in->x == A_WORD || in->x == A_NOT_WORD) re->ctx_mask |= C_WORD;
    }
}

/* The first place from i on where a match may start, or n. */
static size_t skip(const Regex *re, const unsigned char *s, size_t n, size_t i) {
    if (re->nlit) {
        size_t m = re->nlit, rare = re->rare;
        if (n - i < m) return n;
        const unsigned char *at = s + i + rare, *last = s + n - m + rare;
        while (at <= last && (at = memchr(at, (unsigned char)re->lit[rare], (size_t)(last - at) + 1))) {
            if (!memcmp(at - rare, re->lit, m)) return (size_t)(at - rare - s);
            at++;
        }
        return n;
    }
    const uint8_t *f = re->first;
    while (n - i >= 4) {
        if (f[s[i]]) return i;
        if (f[s[i + 1]]) return i + 1;
        if (f[s[i + 2]]) return i + 2;
        if (f[s[i + 3]]) return i + 3;
        i += 4;
    }
    while (i < n && !f[s[i]]) i++;
    return i;
}

typedef struct {
    Regex *re;
    const unsigned char *s;
    size_t n;
    int nslots;
    uint64_t steps, budget;
} Run;

/* The next place a match may start, and what looking for it cost. */
static size_t run_skip(Run *r, size_t i) {
    size_t at = skip(r->re, r->s, r->n, i);
    r->steps += (at - i) / 8;
    return at;
}

/* ---- the backtracker ---- */

static bool bits_fit(const Regex *re, size_t span) { return span < BITS_MAX / re->code.n; }

/* The match that starts in s[from, end], if there is one, takes nothing past
 * end, and its groups. */
static int bits_search(Run *r, size_t from, size_t end, int64_t *caps) {
    Regex *re = r->re;
    const RInsn *code = re->code.v;
    const unsigned char *s = r->s;
    size_t np = re->code.n, words = (np * (end - from + 1) + 63) / 64;
    VEC_GROW(re->visited, words);
    memset(re->visited.v, 0, words * sizeof *re->visited.v);
    r->steps += words / 8;
    uint64_t *visited = re->visited.v;
    for (int k = 0; k < r->nslots; k++) caps[k] = -1;
    for (size_t start = from; start <= end;) {
        if (re->nonempty) {
            start = run_skip(r, start);
            if (start >= end) return REGEX_NONE;
        }
        re->jobs.n = 0;
        VEC_PUSH(re->jobs, ((Job){0, -1, (int64_t)start}));
        while (re->jobs.n) {
            Job j = re->jobs.v[--re->jobs.n];
            if (j.slot >= 0) {
                caps[j.slot] = j.at;
                continue;
            }
            uint32_t pc = j.pc;
            size_t i = (size_t)j.at;
            for (;;) {
                size_t bit = (i - from) * np + pc;
                if (visited[bit / 64] >> (bit % 64) & 1) break;
                visited[bit / 64] |= 1ull << (bit % 64);
                if (++r->steps > r->budget) return REGEX_OUT_OF_STEPS;
                const RInsn *in = &code[pc];
                switch (in->op) {
                case R_JMP: pc = in->x; continue;
                case R_SPLIT:
                    VEC_PUSH(re->jobs, ((Job){in->y, -1, (int64_t)i}));
                    pc = in->x;
                    continue;
                case R_SAVE:
                    VEC_PUSH(re->jobs, ((Job){0, (int)in->x, caps[in->x]}));
                    caps[in->x] = (int64_t)i;
                    pc++;
                    continue;
                case R_ASSERT:
                    if (!holds(in->x, ctx_before(s, i), ctx_after(s, r->n, i))) break;
                    pc++;
                    continue;
                case R_MATCH: return REGEX_MATCH;
                default: {
                    if (i >= end) break;
                    size_t next = i + 1;
                    uint32_t cp = s[i];
                    if (cp >= 0x80) next = i, cp = uni_utf8_next(s, r->n, &next);
                    if (next > end || !takes(re, in, cp)) break;
                    i = next;
                    pc++;
                    continue;
                }
                }
                break;
            }
        }
        if (re->anchored || start >= end) break; /* (an anchored search comes here at byte 0 only) */
        uni_utf8_next(s, r->n, &start);
    }
    return REGEX_NONE;
}

/* ---- the Pike VM ---- */

/* A list of threads, in priority order: a sparse set over the program, so a
 * state enters once. A thread's captures are at caps + its place * nslots. */
typedef struct {
    uint32_t *dense, *sparse;
    int64_t *caps;
    uint32_t n;
} Threads;

typedef struct {
    Run *run;
    int64_t *cur;  /* the captures being followed */
    Job *stack;
} Pike;

static bool seen(const Threads *t, uint32_t pc) {
    uint32_t k = t->sparse[pc];
    return k < t->n && t->dense[k] == pc;
}

/* Add a thread at pc, following what takes no input, at byte i. */
static void add_thread(Pike *v, Threads *t, uint32_t pc0, size_t i, unsigned before, unsigned after) {
    const RInsn *code = v->run->re->code.v;
    size_t top = 0, nslots = (size_t)v->run->nslots;
    v->stack[top++] = (Job){pc0, -1, 0};
    while (top) {
        Job f = v->stack[--top];
        if (f.slot >= 0) {
            v->cur[f.slot] = f.at;
            continue;
        }
        uint32_t pc = f.pc;
        if (seen(t, pc)) continue;
        t->sparse[pc] = t->n;
        t->dense[t->n] = pc;
        uint32_t place = t->n++;
        v->run->steps++;
        const RInsn *in = &code[pc];
        switch (in->op) {
        case R_JMP: v->stack[top++] = (Job){in->x, -1, 0}; break;
        case R_SPLIT:
            v->stack[top++] = (Job){in->y, -1, 0};
            v->stack[top++] = (Job){in->x, -1, 0};
            break;
        case R_SAVE:
            v->stack[top++] = (Job){0, (int)in->x, v->cur[in->x]};
            v->cur[in->x] = (int64_t)i;
            v->stack[top++] = (Job){pc + 1, -1, 0};
            break;
        case R_ASSERT:
            if (holds(in->x, before, after)) v->stack[top++] = (Job){pc + 1, -1, 0};
            break;
        default: memcpy(t->caps + place * nslots, v->cur, nslots * sizeof(int64_t)); break;
        }
    }
}

/* As bits_search, with no limit to the span. */
static int pike_search(Run *r, size_t from, size_t end, int64_t *caps) {
    Regex *re = r->re;
    size_t np = re->code.n, nslots = (size_t)r->nslots;
    /* Each split, save and jump adds to the stack at most twice over one state's visit. */
    size_t bytes = (2 * np + 4) * sizeof(Job) + nslots * sizeof(int64_t) + 2 * np * (2 * sizeof(uint32_t) + nslots * sizeof(int64_t));
    char *mem = re->pike;
    if (!mem) {
        mem = xcalloc(1, bytes);
        if (bytes <= KEEP_BYTES) re->pike = mem;
    }
    Pike v = {r, (int64_t *)mem, NULL};
    int64_t *thread_caps = v.cur + nslots;
    v.stack = (Job *)(thread_caps + 2 * np * nslots);
    uint32_t *sets = (uint32_t *)(v.stack + 2 * np + 4);
    Threads a = {sets, sets + np, thread_caps, 0}, b = {sets + 2 * np, sets + 3 * np, thread_caps + np * nslots, 0};
    Threads *cl = &a, *nl = &b;
    bool plain = re->engines & REGEX_PLAIN, skips = re->nonempty && !plain, matched = false;
    int result = REGEX_NONE;
    unsigned before = ctx_before(r->s, from);
    for (size_t i = from;;) {
        if (skips && !matched && !cl->n) {
            size_t at = run_skip(r, i);
            if (at >= end) break;
            if (at != i) i = at, before = ctx_before(r->s, i);
        }
        size_t next = i;
        bool at_end = i >= end;
        uint32_t cp = i < r->n ? uni_utf8_next(r->s, r->n, &next) : 0;
        unsigned here_ctx = i < r->n ? ctx_of(cp) : C_EOT;
        if (!matched && (plain || !re->anchored || i == 0)) { /* a new start, after all the earlier ones in priority */
            for (size_t k = 0; k < nslots; k++) v.cur[k] = -1;
            add_thread(&v, cl, 0, i, before, here_ctx);
        }
        if (!cl->n) break;
        if (r->steps > r->budget) {
            result = REGEX_OUT_OF_STEPS;
            break;
        }
        unsigned next_ctx = ctx_after(r->s, r->n, next);
        /* (from may be inside a character, and what is before the next one all of it) */
        unsigned took_ctx = next - from < 4 ? ctx_before(r->s, next) : here_ctx;
        nl->n = 0;
        for (uint32_t k = 0; k < cl->n; k++) {
            uint32_t pc = cl->dense[k];
            const RInsn *in = &re->code.v[pc];
            r->steps++;
            if (in->op == R_MATCH) {
                memcpy(caps, cl->caps + k * nslots, nslots * sizeof(int64_t));
                matched = true;
                result = REGEX_MATCH;
                break; /* the threads after it have lower priority */
            }
            if (!at_end && takes(re, in, cp)) {
                memcpy(v.cur, cl->caps + k * nslots, nslots * sizeof(int64_t));
                add_thread(&v, nl, pc + 1, next, took_ctx, next_ctx);
            }
        }
        Threads *t = cl;
        cl = nl;
        nl = t;
        if (at_end || (matched && !cl->n)) break;
        i = next;
        before = took_ctx;
    }
    if (mem != re->pike) free(mem);
    return result;
}

/* ---- the DFA ----
 *
 * A state is where the Pike VM's threads are before character i, in priority
 * order and before what takes no character is followed (that may depend on the
 * character after), with what an assertion needs of the character before, and
 * whether there has been a match, after which no new thread starts. */

typedef struct {
    uint32_t off, n; /* its places, in Dfa.places */
    uint32_t next;   /* another with this hash, or 0 */
    uint8_t ctx;
    bool matched;
} DState;

/* What a character leads to from a state: the next one's row in Dfa.trans,
 * shifted past flags for all that needs more than going there. */
enum {
    T_UNKNOWN = 1,     /* not worked out yet */
    T_MATCH = 2,       /* there is a match that ends before this character... */
    T_MATCH_HERE = 4,  /* ...and starts there too */
    T_MATCH_OTHER = 8, /* ...and is not of the thread that was first in the list */
    T_START = 16,      /* to a state with no thread: nothing is being matched */
    T_FRESH = 32,      /* the first thread there started before this character */
    T_LOST = 64,       /* the first thread there was not the first here */
    T_DEAD = 128,      /* to states.v[0]: nothing is being matched, and nothing will be */
    T_SHIFT = 8,
};

#define DFA_HASH 256
#define DFA_WIDE 256 /* results remembered for characters past ASCII */

struct Dfa {
    uint8_t column[128]; /* the characters that nothing in the program tells apart share a column */
    uint32_t ncols;      /* the last is the text's end */
    VEC(uint32_t) trans;
    VEC(DState) states;  /* states.v[0]: no way on */
    VEC(uint32_t) places;
    uint32_t hash[DFA_HASH];
    struct {
        uint32_t row, cp, to;
    } *wide;
    /* scratch */
    uint32_t *mark, *mark2, epoch, *stack, *list;
};

static void dfa_clear(Dfa *d) {
    d->states.n = d->places.n = d->trans.n = 0;
    memset(d->hash, 0, sizeof d->hash);
    if (d->wide) memset(d->wide, 0xFF, DFA_WIDE * sizeof *d->wide);
    DState dead = {0};
    VEC_PUSH(d->states, dead);
    for (uint32_t k = 0; k < d->ncols; k++) VEC_PUSH(d->trans, 0);
}

/* The characters of a set apart from the rest: columns are split by it. */
static void dfa_split(Dfa *d, const uint64_t set[2]) {
    int to[128];
    memset(to, -1, sizeof to);
    bool out[128] = {false};
    for (int c = 0; c < 128; c++)
        if (!(set[c >> 6] >> (c & 63) & 1)) out[d->column[c]] = true;
    for (int c = 0; c < 128; c++) {
        if (!(set[c >> 6] >> (c & 63) & 1)) continue;
        int old = d->column[c];
        if (!out[old]) continue; /* all of the column is in the set */
        if (to[old] < 0) to[old] = (int)d->ncols++;
        d->column[c] = (uint8_t)to[old];
    }
}

static Dfa *dfa_new(const Regex *re) {
    Dfa *d = xcalloc(1, sizeof *d);
    size_t np = re->code.n;
    d->ncols = 1;
    uint64_t alone[2] = {1ull << '\n', 0};
    for (size_t i = 0; i < np; i++) {
        const RInsn *in = &re->code.v[i];
        if (in->op != R_CHAR && in->op != R_CHAR_I) continue;
        for (uint32_t c = 0; c < 128; c++)
            if (takes(re, in, c)) alone[c >> 6] |= 1ull << (c & 63);
    }
    for (uint32_t c = 0; c < 128; c++) {
        uint64_t one[2] = {0, 0};
        one[c >> 6] = alone[c >> 6] & 1ull << (c & 63);
        if (one[c >> 6]) dfa_split(d, one);
    }
    for (size_t i = 0; i < re->classes.n; i++) dfa_split(d, re->classes.v[i].ascii);
    if (re->ctx_mask & C_WORD) {
        uint64_t word[2] = {0, 0};
        for (uint32_t c = 0; c < 128; c++)
            if (is_word(c)) word[c >> 6] |= 1ull << (c & 63);
        dfa_split(d, word);
    }
    d->ncols++; /* the end's */
    d->mark = xcalloc(2 * np + (2 * np + 4) + np, sizeof *d->mark);
    d->mark2 = d->mark + np;
    d->stack = d->mark2 + np;
    d->list = d->stack + 2 * np + 4;
    dfa_clear(d);
    return d;
}

static void dfa_free(Dfa *d) {
    if (!d) return;
    VEC_FREE(d->trans);
    VEC_FREE(d->states);
    VEC_FREE(d->places);
    free(d->wide);
    free(d->mark);
    free(d);
}

/* The state with these places, made if it is new; UINT32_MAX: no room. */
static uint32_t dfa_state(const Regex *re, Dfa *d, const uint32_t *list, uint32_t n, unsigned ctx, bool matched) {
    if (!n && (matched || (re->anchored && !(ctx & C_BOT)))) return 0;
    ctx &= re->ctx_mask;
    uint32_t h = ctx * 2 + matched;
    for (uint32_t k = 0; k < n; k++) h = (h ^ list[k]) * 0x9E3779B1u, h ^= h >> 15;
    h %= DFA_HASH;
    for (uint32_t id = d->hash[h]; id; id = d->states.v[id].next) {
        const DState *t = &d->states.v[id];
        if (t->n == n && t->ctx == ctx && t->matched == matched && (!n || !memcmp(d->places.v + t->off, list, n * sizeof *list)))
            return id;
    }
    size_t bytes = (d->trans.n + d->ncols + d->places.n + n) * sizeof(uint32_t) + (d->states.n + 1) * sizeof(DState);
    if (bytes > DFA_MAX_BYTES || (re->engines & REGEX_TINY && d->states.n > 6)) return UINT32_MAX;
    DState t = {(uint32_t)d->places.n, n, d->hash[h], (uint8_t)ctx, matched};
    uint32_t id = (uint32_t)d->states.n;
    VEC_PUSH(d->states, t);
    for (uint32_t k = 0; k < n; k++) VEC_PUSH(d->places, list[k]);
    for (uint32_t k = 0; k < d->ncols; k++) VEC_PUSH(d->trans, T_UNKNOWN);
    d->hash[h] = id;
    return id;
}

/* What a character (or the text's end: cp is then unused) leads to from the
 * state of a row, as the Pike VM would go; UINT32_MAX: the states are full,
 * and *id_out is not set. */
static uint32_t dfa_step(Run *r, Dfa *d, uint32_t row, uint32_t cp, bool at_end) {
    Regex *re = r->re;
    const RInsn *code = re->code.v;
    DState st = d->states.v[row / d->ncols];
    unsigned after = at_end ? C_EOT : ctx_of(cp);
    uint32_t nlist = 0, flags = 0, first_from = UINT32_MAX;
    bool matched = st.matched;
    if (d->epoch >= UINT32_MAX - 1) {
        memset(d->mark, 0, 2 * re->code.n * sizeof *d->mark);
        d->epoch = 0;
    }
    uint32_t ep = ++d->epoch;
    /* the threads in order, and then, before any match, a new one (k == st.n) */
    uint32_t threads = st.n + (!st.matched && (!re->anchored || st.ctx & C_BOT));
    for (uint32_t k = 0; k < threads; k++) {
        uint32_t top = 0;
        bool hit = false;
        d->stack[top++] = k < st.n ? d->places.v[st.off + k] : 0;
        while (top) {
            uint32_t pc = d->stack[--top];
            if (d->mark[pc] == ep) continue;
            d->mark[pc] = ep;
            r->steps++;
            const RInsn *in = &code[pc];
            if (in->op == R_JMP) d->stack[top++] = in->x;
            else if (in->op == R_SPLIT) d->stack[top++] = in->y, d->stack[top++] = in->x;
            else if (in->op == R_SAVE) d->stack[top++] = pc + 1;
            else if (in->op == R_ASSERT) {
                if (holds(in->x, st.ctx, after)) d->stack[top++] = pc + 1;
            } else if (in->op == R_MATCH) {
                hit = true;
                break;
            } else if (!at_end && takes(re, in, cp) && d->mark2[pc + 1] != ep) {
                d->mark2[pc + 1] = ep;
                if (!nlist) first_from = k;
                d->list[nlist++] = pc + 1;
            }
        }
        if (hit) {
            matched = true;
            flags |= T_MATCH | (k == st.n ? T_MATCH_HERE : k ? T_MATCH_OTHER : 0);
            break;
        }
    }
    if (nlist && first_from == st.n) flags |= T_FRESH;
    else if (nlist && first_from) flags |= T_LOST;
    uint32_t id = at_end ? 0 : dfa_state(re, d, d->list, nlist, after, matched);
    if (id == UINT32_MAX) return UINT32_MAX;
    if (!id) flags |= T_DEAD;
    else if (!nlist && !matched) flags |= T_START;
    return (id * d->ncols) << T_SHIFT | flags;
}

enum { DFA_GAVE_UP = 2 };

typedef struct {
    size_t from;  /* no match starts before this */
    size_t start; /* where the match starts, or SIZE_MAX: at from or after */
    size_t end;
} Span;

/* Where the match at or after byte i is. DFA_GAVE_UP: the states come faster
 * than they are of use; it is at sp->from or after, if there is one. test: any
 * match will do, and where does not matter. */
static int dfa_search(Run *r, size_t i, bool test, Span *sp) {
    Regex *re = r->re;
    if (!re->dfa) re->dfa = dfa_new(re);
    Dfa *d = re->dfa;
    const unsigned char *s = r->s;
    const size_t n = r->n;
    int result = REGEX_NONE;
    bool sure = true; /* that the first thread started at sp->from */
    size_t since = i; /* the last time the states were thrown away */
    unsigned flushes = 0;
    sp->from = i;
    sp->start = SIZE_MAX;
    uint32_t row;
start:
    /* Nothing is being matched. */
    if (re->nonempty) {
        i = run_skip(r, i);
        if (i >= n) return result;
    }
    sp->from = i;
    sure = true;
    {
        uint32_t id = dfa_state(re, d, NULL, 0, ctx_before(s, i), false);
        if (id == UINT32_MAX) {
            dfa_clear(d);
            id = dfa_state(re, d, NULL, 0, ctx_before(s, i), false);
        }
        row = id * d->ncols;
        if (!id) return result;
    }
    for (;;) {
        /* The most common case, a character that only leads on, to itself. */
        const uint32_t *trans = d->trans.v;
        size_t began = i, stop = n - i > 4096 ? i + 4096 : n, next;
        uint32_t t = 0;
        while (i < stop && s[i] < 0x80) {
            t = trans[row + d->column[s[i]]];
            if (t & ((1u << T_SHIFT) - 1)) break;
            row = t >> T_SHIFT;
            i++;
        }
        r->steps += i - began + 1;
        if (r->steps > r->budget) return REGEX_OUT_OF_STEPS;
        if (i == stop && i < n) continue;
        /* One that needs more. */
        bool at_end = i >= n;
        uint32_t cp = 0, *cell;
        next = i;
        if (!at_end) cp = uni_utf8_next(s, n, &next);
        if (cp < 0x80) {
            cell = &d->trans.v[row + (at_end ? d->ncols - 1 : d->column[cp])];
        } else {
            if (!d->wide) {
                d->wide = xmalloc(DFA_WIDE * sizeof *d->wide);
                memset(d->wide, 0xFF, DFA_WIDE * sizeof *d->wide);
            }
            uint32_t k = (cp ^ row * 31) % DFA_WIDE;
            if (d->wide[k].row != row || d->wide[k].cp != cp) {
                d->wide[k].row = row;
                d->wide[k].cp = cp;
                d->wide[k].to = T_UNKNOWN;
            }
            cell = &d->wide[k].to;
        }
        t = *cell;
        if (t & T_UNKNOWN) {
            bool wide = cp >= 0x80;
            size_t at = wide ? 0 : (size_t)(cell - d->trans.v);
            t = dfa_step(r, d, row, cp, at_end);
            if (t == UINT32_MAX) {
                /* Full. Start again, unless that comes too often to be worth it. */
                if (++flushes > 1 && i - since < 8 * d->states.n) return DFA_GAVE_UP;
                since = i;
                DState st = d->states.v[row / d->ncols];
                uint32_t *list = d->list; /* (which dfa_step is done with) */
                if (st.n) memcpy(list, d->places.v + st.off, st.n * sizeof *list);
                dfa_clear(d);
                row = dfa_state(re, d, list, st.n, st.ctx, st.matched) * d->ncols;
                continue;
            }
            if (wide) *cell = t;
            else d->trans.v[at] = t; /* (the rows may have moved) */
        }
        if (t & T_MATCH) {
            result = REGEX_MATCH;
            if (test) return result;
            sp->end = i;
            sp->start = t & T_MATCH_HERE ? i : t & T_MATCH_OTHER || !sure ? SIZE_MAX : sp->from;
        }
        if (at_end || t & T_DEAD) return result;
        if (t & T_FRESH) sp->from = i, sure = true;
        if (t & T_LOST) sure = false;
        i = next;
        if (t & T_START) goto start;
        row = t >> T_SHIFT;
    }
}

/* ---- which engine ---- */

static int span_search(Run *r, size_t from, size_t end, int64_t *caps) {
    if (bits_fit(r->re, end - from) && !(r->re->engines & (REGEX_PLAIN | REGEX_NO_BITS))) return bits_search(r, from, end, caps);
    return pike_search(r, from, end, caps);
}

static int search(Run *r, size_t start, int64_t *caps, bool test) {
    Regex *re = r->re;
    if (re->engines & REGEX_PLAIN) return pike_search(r, start, r->n, caps);
    if (re->anchored && start) return REGEX_NONE;
    if (re->nonempty) {
        if (!re->anchored) start = run_skip(r, start);
        if (start >= r->n) return REGEX_NONE;
    }
    if (re->lit_whole && !re->groups) {
        caps[0] = (int64_t)start;
        caps[1] = (int64_t)(start + re->nlit);
        return REGEX_MATCH;
    }
    /* (the DFA takes each character for what the one after comes after: not so from inside one) */
    bool dfa = re->code.n <= DFA_MAX_PROGRAM && (start == r->n || (r->s[start] & 0xC0) != 0x80);
    /* What is anchored starts in one place, so there is only the end to find, and groups need the backtracker after. */
    size_t alone = re->anchored && re->groups ? SHORT_ANCHORED : SHORT_TEXT;
    if (!dfa || (r->n - start <= alone && !(re->engines & REGEX_DFA_FIRST))) return span_search(r, start, r->n, caps);
    Span sp = {0};
    int got = dfa_search(r, start, test, &sp);
    if (got == DFA_GAVE_UP) return pike_search(r, sp.from, r->n, caps);
    if (got != REGEX_MATCH || test) return got;
    if (sp.start != SIZE_MAX) {
        caps[0] = (int64_t)sp.start;
        caps[1] = (int64_t)sp.end;
        if (!re->groups) return got;
        sp.from = sp.start;
    }
    return span_search(r, sp.from, sp.end, caps);
}

int regex_search(Regex *re, const char *text, size_t n, size_t start, const int64_t **caps, uint64_t *steps) {
    if (!re->prepared) prepare(re);
    Run r = {re, (const unsigned char *)text, n, 2 * (re->groups + 1), 0, *steps};
    if (!re->caps) re->caps = xmalloc((size_t)r.nslots * sizeof *re->caps);
    int result = search(&r, start, re->caps, !caps);
    if (r.steps > r.budget) result = REGEX_OUT_OF_STEPS;
    *steps = result == REGEX_OUT_OF_STEPS ? 0 : r.budget - r.steps;
    if (caps) *caps = re->caps;
    if (re->visited.cap * sizeof *re->visited.v > KEEP_BYTES) VEC_FREE(re->visited);
    if (re->jobs.cap * sizeof *re->jobs.v > KEEP_BYTES) VEC_FREE(re->jobs);
    return result;
}

void regex_engines(Regex *re, unsigned engines) { re->engines = engines; }
