/* decimal.c - doubles as decimal text and back: the fewest digits that read
 * back as the same double, by Raffaello Giulietti's Schubfach ("The Schubfach
 * way to render doubles", 2020): the double and the two halfway points beside
 * it are scaled by a power of ten so that at most one or two integers, or
 * multiples of ten, lie between those, and one of these has the digits. All in
 * integers, with no search and no strtod. */
#include <float.h>
#include <math.h>
#include <stdio.h>

#include "common.h"
#include "pow10.inc"

/* The upper 64 bits of g * m, g of 128 bits, with the lowest of them set if
 * anything below is (but 1, which g's rounding may have made). */
static uint64_t scale(const uint64_t g[2], uint64_t m) {
#ifdef __SIZEOF_INT128__
    __extension__ typedef unsigned __int128 u128;
    u128 low = (u128)g[1] * m, high = (u128)g[0] * m + (uint64_t)(low >> 64);
    return (uint64_t)(high >> 64) | ((uint64_t)high > 1);
#else
    uint64_t part[2], carry = 0;
    for (int i = 1; i >= 0; i--) { /* g[i] * m + carry, by halves */
        uint64_t a = g[i] >> 32, b = (uint32_t)g[i], c = m >> 32, d = (uint32_t)m;
        uint64_t bd = b * d, bc = b * c, ad = a * d, mid = (bd >> 32) + (uint32_t)bc + (uint32_t)ad;
        uint64_t lo = mid << 32 | (uint32_t)bd, hi = a * c + (bc >> 32) + (ad >> 32) + (mid >> 32);
        lo += carry;
        hi += lo < carry;
        part[i] = lo;
        carry = hi;
    }
    return carry | (part[0] > 1);
#endif
}

/* floor(log2(10^e)), floor(log10(2^e)) and floor(log10(3/4 * 2^e)), for the
 * exponents there are (">>" is arithmetic in every compiler this builds with). */
static int log2_pow10(int e) { return (e * 1741647) >> 19; }
static int log10_pow2(int e) { return (e * 1262611) >> 22; }
static int log10_pow2_34(int e) { return (e * 1262611 - 524031) >> 22; }

/* d (finite, above 0) as digits * 10^*exp, with the fewest digits. */
static uint64_t shortest(double d, int *exp) {
    uint64_t bits;
    memcpy(&bits, &d, sizeof bits);
    uint64_t frac = bits & ((1ull << 52) - 1);
    int be = (int)(bits >> 52 & 0x7FF);
    uint64_t c = be ? frac | 1ull << 52 : frac;
    int q = (be ? be : 1) - 1075;
    /* The doubles below a power of two are half as far as those above. */
    bool closer = frac == 0 && be > 1, even = (c & 1) == 0;
    int k = closer ? log10_pow2_34(q) : log10_pow2(q);
    int h = q + log2_pow10(-k) + 1;
    const uint64_t *g = POW10[-k - POW10_MIN];
    uint64_t low = scale(g, (4 * c - 2 + closer) << h), v = scale(g, (4 * c) << h), high = scale(g, (4 * c + 2) << h);
    if (!even) low++, high--; /* (a halfway point reads back as the even one of its two) */
    uint64_t s = v / 4;
    if (s >= 10) { /* with a digit less */
        uint64_t t = s / 10;
        bool down = low <= 40 * t, up = 40 * t + 40 <= high;
        if (down != up) {
            *exp = k + 1;
            return t + up;
        }
    }
    bool down = low <= 4 * s, up = 4 * s + 4 <= high;
    *exp = k;
    if (down != up) return s + up;
    uint64_t mid = 4 * s + 2;
    return s + (v > mid || (v == mid && (s & 1)));
}

char *fmt_u64(char *end, uint64_t u) {
    static const char PAIRS[] = "00010203040506070809101112131415161718192021222324252627282930313233343536373839404142434445464748"
                                "49505152535455565758596061626364656667686970717273747576777879808182838485868788899091929394959697"
                                "9899";
    while (u >= 100) end -= 2, memcpy(end, PAIRS + u % 100 * 2, 2), u /= 100;
    if (u >= 10) end -= 2, memcpy(end, PAIRS + u * 2, 2);
    else *--end = (char)('0' + u);
    return end;
}

char *fmt_i64(char *end, int64_t i) {
    end = fmt_u64(end, i < 0 ? 0 - (uint64_t)i : (uint64_t)i);
    if (i < 0) *--end = '-';
    return end;
}

size_t fmt_double(double d, char *buf, size_t n) {
    char out[48], *o = out;
    if (d != d) {
        memcpy(o, "nan", 3), o += 3;
        goto done;
    }
    if (signbit(d)) *o++ = '-', d = -d;
    if (d > DBL_MAX) {
        memcpy(o, "inf", 3), o += 3;
        goto done;
    }
    /* Exact integers within double's 53-bit significand (plain form). */
    if (d < 9007199254740992.0 && (double)(int64_t)d == d) {
        char num[24], *at = fmt_u64(num + sizeof num, (uint64_t)d);
        memcpy(o, at, (size_t)(num + sizeof num - at));
        o += num + sizeof num - at;
        goto done;
    }
    int e;
    uint64_t digits = shortest(d, &e);
    while (digits % 10 == 0) digits /= 10, e++;
    char num[24], *at = fmt_u64(num + sizeof num, digits);
    int nd = (int)(num + sizeof num - at), x = e + nd - 1; /* the first digit is of 10^x */
    if (x >= 16 || x < -4) { /* d.ddde+xx, as Python's repr chooses */
        *o++ = at[0];
        if (nd > 1) {
            *o++ = '.';
            memcpy(o, at + 1, (size_t)nd - 1), o += nd - 1;
        }
        *o++ = 'e';
        *o++ = x < 0 ? '-' : '+';
        unsigned ux = (unsigned)(x < 0 ? -x : x);
        if (ux < 10) *o++ = '0';
        char ex[8], *ea = fmt_u64(ex + sizeof ex, ux);
        memcpy(o, ea, (size_t)(ex + sizeof ex - ea)), o += ex + sizeof ex - ea;
    } else if (x < 0) { /* 0.000ddd */
        memcpy(o, "0.0000", 6);
        o += 1 - x;
        memcpy(o, at, (size_t)nd), o += nd;
    } else if (nd > x + 1) { /* dd.ddd */
        memcpy(o, at, (size_t)x + 1), o += x + 1;
        *o++ = '.';
        memcpy(o, at + x + 1, (size_t)(nd - x - 1)), o += nd - x - 1;
    } else { /* ddd000 */
        memcpy(o, at, (size_t)nd), o += nd;
        for (int k = nd; k <= x; k++) *o++ = '0';
    }
done:;
    size_t len = (size_t)(o - out);
    if (!n) return len;
    if (len >= n) len = n - 1;
    memcpy(buf, out, len);
    buf[len] = 0;
    return len;
}

/* m * 10^e exactly rounded, if that takes one operation on exact doubles
 * (William Clinger, "How to read floating point numbers accurately", 1990). */
bool exact_double(uint64_t m, int e, double *d) {
    static const double TENS[] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                                  1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
#if FLT_EVAL_METHOD == 0 /* (an x87 would round twice) */
    if (m > 1ull << 53 || e < -22 || e > 22) return false;
    *d = e < 0 ? (double)m / TENS[-e] : (double)m * TENS[e];
    return true;
#else
    (void)TENS;
    if (m > 1ull << 53 || e != 0) return false;
    *d = (double)m;
    return true;
#endif
}
