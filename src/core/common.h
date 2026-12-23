/* common.h - allocation helpers, growable arrays, string builders, string maps,
 * error reporting and small file/path utilities shared by every MLWSVM component. */
#ifndef MLWSVM_COMMON_H
#define MLWSVM_COMMON_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
#define MLWS_PRINTF(f, a) __attribute__((format(printf, f, a)))
#define MLWS_NORETURN __attribute__((noreturn))
#define MLWS_COLD __attribute__((cold, noinline))
#define MLWS_NOINLINE __attribute__((noinline))
#define MLWS_ALWAYS_INLINE __attribute__((always_inline))
#define MLWS_PREFETCH(p) __builtin_prefetch((p), 1) /* soon to be read and written; any address will do */
#else
#define MLWS_PRINTF(f, a)
#define MLWS_NORETURN
#define MLWS_COLD
#define MLWS_NOINLINE
#define MLWS_ALWAYS_INLINE
#define MLWS_PREFETCH(p) ((void)(p))
#endif

/* On 32-bit x86, floating point is SSE2's, as on every 64-bit host: the x87's
 * 80-bit intermediate results round differently (the Makefile adds the flags). */
#if defined(__i386__) && !defined(__SSE2_MATH__)
#error "32-bit x86 needs SSE2 floating point: build with -msse2 -mfpmath=sse"
#endif

/* VM memory is little-endian on every host (docs/ADDRESSING.md). A word of it
 * copied with memcpy to or from a host word has its bytes reversed in place by
 * word_le on a big-endian host; elsewhere that is nothing. */
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define MLWS_BIG_ENDIAN 1
#else
#define MLWS_BIG_ENDIAN 0
#endif
static inline void word_le(void *w) {
#if MLWS_BIG_ENDIAN
    uint64_t v;
    memcpy(&v, w, 8);
    v = __builtin_bswap64(v);
    memcpy(w, &v, 8);
#else
    (void)w;
#endif
}

#if defined(_MSC_VER) && !defined(__clang__)
#define MLWS_THREAD_LOCAL __declspec(thread)
#else
#define MLWS_THREAD_LOCAL _Thread_local
#endif

void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t sz);
void *xrealloc(void *p, size_t n);
/* n zeroed bytes alone on their cache lines (the longest a supported CPU has),
 * for what several threads write: a lock beside another one costs both their
 * threads a cache miss at each use. Freed by xfree_line. */
#define CACHE_LINE 128
void *xalloc_line(size_t n);
void xfree_line(void *p);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);

/* Growable array of T: declare with VEC(T) name; zero-initialise before use. */
#define VEC(T) struct { T *v; size_t n, cap; }
#define VEC_GROW(vec, need)                                                    \
    do {                                                                       \
        if ((need) > (vec).cap) {                                              \
            size_t nc_ = (vec).cap ? (vec).cap * 2 : 8;                        \
            while (nc_ < (need)) nc_ *= 2;                                     \
            (vec).v = xrealloc((vec).v, nc_ * sizeof *(vec).v);                \
            (vec).cap = nc_;                                                   \
        }                                                                      \
    } while (0)
#define VEC_PUSH(vec, x)                                                       \
    do {                                                                       \
        VEC_GROW(vec, (vec).n + 1);                                            \
        (vec).v[(vec).n++] = (x);                                              \
    } while (0)
#define VEC_FREE(vec)                                                          \
    do {                                                                       \
        free((vec).v);                                                         \
        (vec).v = NULL;                                                        \
        (vec).n = (vec).cap = 0;                                               \
    } while (0)

typedef VEC(char *) StrVec;

/* String builder. */
typedef struct {
    char *s;
    size_t n, cap;
} StrBuf;
void sb_reserve(StrBuf *b, size_t extra); /* room for extra more, and a NUL */
static inline void sb_putc(StrBuf *b, char c) {
    if (b->n + 2 > b->cap) sb_reserve(b, 1);
    b->s[b->n++] = c;
    b->s[b->n] = 0;
}
void sb_putn(StrBuf *b, const char *s, size_t n);
void sb_puts(StrBuf *b, const char *s);
void sb_printf(StrBuf *b, const char *fmt, ...) MLWS_PRINTF(2, 3);
void sb_vprintf(StrBuf *b, const char *fmt, va_list ap);
void sb_free(StrBuf *b);
/* Append s as a quoted, escaped string literal in MLWSVM assembly syntax. */
void sb_put_quoted(StrBuf *b, const char *s, size_t n);

/* Open-addressing string -> pointer map. Keys are copied. */
typedef struct {
    char **keys;
    void **vals;
    size_t cap, n;
} StrMap;
void smap_put(StrMap *m, const char *key, void *val);
bool smap_get(const StrMap *m, const char *key, void **val);
bool smap_has(const StrMap *m, const char *key);
void smap_free(StrMap *m);

uint32_t hash_bytes(const void *p, size_t n);
/* A string's hash (ObjString.hash): never 0, which means not yet computed.
 * Short strings (the common map-key case) are hashed inline. */
static inline uint32_t hash_string(const void *p, size_t n) {
    uint32_t h;
    if (__builtin_expect(n < 16, 1)) {
        const unsigned char *s = (const unsigned char *)p;
        h = 2166136261u;
        for (size_t i = 0; i < n; i++) h = (h ^ s[i]) * 16777619u;
    } else {
        h = hash_bytes(p, n);
    }
    return h ? h : 1;
}

/* Numbers as text, and back (decimal.c). The fewest digits that read back as d
 * ("nan", "inf", "-inf"), in Python's repr's form but for integers, which have
 * no ".0": its length, cut to fit n with a NUL, as snprintf's. */
size_t fmt_double(double d, char *buf, size_t n);
/* An integer in decimal, into the bytes before end (at most 20): where it starts. */
char *fmt_u64(char *end, uint64_t u);
char *fmt_i64(char *end, int64_t i);
/* m * 10^e, exactly rounded; false: not the easy case (use strtod). */
bool exact_double(uint64_t m, int e, double *d);

/* Errors carry a stable machine-readable code (e.g. "E_ASM_UNDEF_LABEL")
 * and a human-readable message that usually starts with a location. */
typedef struct {
    char code[32];
    char msg[2048];
} MlwsError;
/* Fills e (if non-NULL) and returns false so callers can `return mlws_err(...)`. */
bool mlws_err(MlwsError *e, const char *code, const char *fmt, ...) MLWS_PRINTF(3, 4);
void mlws_err_clear(MlwsError *e);

/* Files and paths. */
char *read_file(const char *path, size_t *len);
bool write_file(const char *path, const void *data, size_t len);
bool file_exists(const char *path);
char *path_dirname(const char *path);
char *path_join(const char *a, const char *b); /* b if it is absolute */
bool path_is_absolute(const char *path);        /* /x; on Windows also \x, C:\x and C:/x */
const char *path_basename(const char *path);
bool str_ends_with(const char *s, const char *suffix);

#endif
