/* fma.c - x * y + z rounded once, in integers, for hosts whose C library gets
 * it wrong (arith.h, arith_fma). The product of two doubles has 106 bits, so
 * it and z, brought to the exponent of the larger, fit 128, with one bit for
 * all of those shifted out: they only matter to the rounding, since a number
 * that far below the other cannot cancel its first bits. */
#include "arith.h"
#include <math.h>

typedef struct { uint64_t hi, lo; } Wide;

static Wide wide_shr(Wide a, int n) {
    if (!n) return a;
    if (n >= 64) return (Wide){0, n >= 128 ? 0 : n == 64 ? a.hi : a.hi >> (n - 64)};
    return (Wide){a.hi >> n, a.lo >> n | a.hi << (64 - n)};
}

static Wide wide_shl(Wide a, int n) {
    if (!n) return a;
    if (n >= 64) return (Wide){n >= 128 ? 0 : n == 64 ? a.lo : a.lo << (n - 64), 0};
    return (Wide){a.hi << n | a.lo >> (64 - n), a.lo << n};
}

static int wide_cmp(Wide a, Wide b) { return a.hi != b.hi ? (a.hi > b.hi) - (a.hi < b.hi) : (a.lo > b.lo) - (a.lo < b.lo); }
static Wide wide_sub(Wide a, Wide b) { return (Wide){a.hi - b.hi - (a.lo < b.lo), a.lo - b.lo}; }

/* a >> n, with its last bit set if any bit was lost. */
static Wide wide_jam(Wide a, int n) {
    Wide r = wide_shr(a, n);
    r.lo |= wide_cmp(wide_shl(r, n), a) != 0;
    return r;
}

static Wide wide_mul(uint64_t a, uint64_t b) {
    uint64_t al = a & 0xFFFFFFFF, ah = a >> 32, bl = b & 0xFFFFFFFF, bh = b >> 32;
    uint64_t ll = al * bl, mid = ah * bl + (ll >> 32), mid2 = al * bh + (mid & 0xFFFFFFFF); /* (none can overflow) */
    return (Wide){ah * bh + (mid >> 32) + (mid2 >> 32), mid2 << 32 | (ll & 0xFFFFFFFF)};
}

/* |d| = the result * 2^*e, the result in [2^52, 2^53); d is finite and not 0. */
static uint64_t split(double d, int *e) {
    uint64_t u;
    memcpy(&u, &d, 8);
    int x = (int)(u >> 52 & 0x7FF);
    uint64_t m = u & (((uint64_t)1 << 52) - 1);
    if (x) {
        *e = x - 1075;
        return m | (uint64_t)1 << 52;
    }
    int n = arith_clz64(m) - 11;
    *e = -1074 - n;
    return m << n;
}

double fma_exact(double x, double y, double z) {
    if (!isfinite(x) || !isfinite(y) || x == 0 || y == 0) return x * y + z; /* no rounding in x * y */
    if (!isfinite(z)) return z + z;
    if (z == 0) return x * y; /* (that is rounded once, and not 0 unless it underflows, with its own sign) */
    int ex, ey, ez;
    uint64_t mx = split(x, &ex), my = split(y, &ey), mz = split(z, &ez);
    bool neg = signbit(x) != signbit(y), negz = signbit(z) != 0;
    Wide p = wide_shl(wide_mul(mx, my), 20), q = {mz << 9, 0}; /* both in [2^124, 2^126) */
    int e = ex + ey - 20;
    ez -= 73;
    if (e >= ez) {
        q = wide_jam(q, e - ez);
    } else {
        p = wide_jam(p, ez - e);
        e = ez;
    }
    if (neg == negz) {
        p.lo += q.lo;
        p.hi += q.hi + (p.lo < q.lo);
    } else {
        if (wide_cmp(p, q) < 0) {
            Wide t = p;
            p = q;
            q = t;
            neg = negz;
        }
        p = wide_sub(p, q);
        if (!(p.hi | p.lo)) return 0.0;
    }
    /* p * 2^e to a multiple of 2^to: 53 bits, or fewer for a subnormal */
    int bits = p.hi ? 128 - arith_clz64(p.hi) : 64 - arith_clz64(p.lo);
    int to = e + bits - 53;
    if (to < -1074) to = -1074;
    uint64_t m = 0;
    int n = to - e;
    if (n <= 0) {
        m = wide_shl(p, -n).lo;
    } else if (n < 128) { /* (else p, below 2^127, is less than half of 2^n) */
        Wide whole = wide_shr(p, n), rest = wide_sub(p, wide_shl(whole, n));
        int c = wide_cmp(rest, wide_shl((Wide){0, 1}, n - 1));
        m = whole.lo + (c > 0 || (c == 0 && (whole.lo & 1)));
    }
    uint64_t u;
    if (to + 1074 > 2045) u = (uint64_t)0x7FF << 52;
    else u = m + ((uint64_t)(to + 1074) << 52); /* (the 53rd bit adds 1 to the exponent, and so does a carry) */
    u |= (uint64_t)neg << 63;
    double r;
    memcpy(&r, &u, 8);
    return r;
}
