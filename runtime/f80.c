/* f80.c : software 80-bit extended-precision float (x87 format).
 *
 * The compiler toolkit grows an 80-bit extended floating type (C `long double`,
 * Pascal `extended`).  On x86-64 it is native x87; on every other target the
 * backend lowers each extended operation to a call into this library.  The
 * library is also linked into the compilers themselves, where it bakes an
 * extended literal or initializer into its 80-bit byte image.
 *
 * Representation.  A value is the x86 80-bit format stored as 10 canonical
 * little-endian bytes, the same bits x87 `fld`/`fstp tword` read, so a value is
 * bit-for-bit identical across every target including the hardware one:
 *
 *   bytes 0..7  64-bit significand, little-endian, with an EXPLICIT integer bit
 *               at bit 63 (the x87 format carries the leading 1, unlike IEEE
 *               binary32/64 which leave it implicit)
 *   bytes 8..9  bit 15 sign, bits 14..0 the 15-bit exponent, bias 16383
 *
 * The storage slot a target reserves is wider (16 bytes on x86-64, 12 on the
 * 32-bit targets); only the low 10 bytes carry the value.  Every routine reads
 * and writes those bytes explicitly, so the code is endianness-independent and
 * needs no struct punning: it runs the same on big-endian ColdFire as on a
 * little-endian host.
 *
 * The arithmetic is integer-only (the float/double conversions touch bits
 * through a union, never an FP computation), so it compiles under both the GNU
 * cross toolchains and skj-cc itself (for the WASM and TMS9995 targets), using
 * only C99 and `unsigned long long`: no __int128, no <stdint.h>.
 *
 * Rounding is round-to-nearest, ties to even.  Infinities, NaNs, signed zero
 * and subnormals are handled; the x87 exception flags and the directed rounding
 * modes are out of scope.
 */

typedef unsigned long long u64;
typedef unsigned int u32;
typedef long long i64;

#define EXP_BIAS   16383
#define EXP_MAX    0x7fff          /* inf / NaN exponent field */
#define BIT63      0x8000000000000000ULL
#define FRAC63     0x7fffffffffffffffULL

/* A value taken apart for computation.  `sig` is a 64-bit significand with its
   leading set bit at bit 63 (for a finite nonzero value); `exp` is the
   unbiased exponent of that integer bit, so the value is
   (-1)^sign * (sig / 2^63) * 2^exp.  `cls` tags the non-finite cases. */
enum f80_cls {
    F80_ZERO,
    F80_NORMAL,
    F80_INF,
    F80_NAN,
};

struct f80u {
    int sign;
    int exp;
    u64 sig;
    int cls;
};

/****************************************************************
 * Byte-level pack / unpack (canonical little-endian)
 ****************************************************************/

static u64
load_sig(const unsigned char *p)
{
    return (u64)p[0]        | ((u64)p[1] << 8)  | ((u64)p[2] << 16) |
           ((u64)p[3] << 24) | ((u64)p[4] << 32) | ((u64)p[5] << 40) |
           ((u64)p[6] << 48) | ((u64)p[7] << 56);
}

static unsigned
load_se(const unsigned char *p)
{
    return (unsigned)p[8] | ((unsigned)p[9] << 8);
}

static void
store_bytes(unsigned char *p, u64 sig, unsigned se)
{
    p[0] = (unsigned char)(sig);
    p[1] = (unsigned char)(sig >> 8);
    p[2] = (unsigned char)(sig >> 16);
    p[3] = (unsigned char)(sig >> 24);
    p[4] = (unsigned char)(sig >> 32);
    p[5] = (unsigned char)(sig >> 40);
    p[6] = (unsigned char)(sig >> 48);
    p[7] = (unsigned char)(sig >> 56);
    p[8] = (unsigned char)(se);
    p[9] = (unsigned char)(se >> 8);
}

static void
unpack(const void *v, struct f80u *o)
{
    const unsigned char *p = v;
    u64 sig = load_sig(p);
    unsigned se = load_se(p);
    unsigned exp = se & 0x7fff;

    o->sign = (se >> 15) & 1;
    o->sig = sig;

    if (exp == EXP_MAX) {
        if ((sig & FRAC63) == 0 && (sig & BIT63) != 0)
            o->cls = F80_INF;
        else
            o->cls = F80_NAN;
        return;
    }
    if (exp == 0 && sig == 0) {
        o->cls = F80_ZERO;
        return;
    }

    o->cls = F80_NORMAL;
    if (exp == 0) {
        /* subnormal: the integer bit is 0; normalize so bit 63 is set and
           carry the downward exponent adjustment */
        o->exp = 1 - EXP_BIAS;
        while ((sig & BIT63) == 0) {
            sig <<= 1;
            o->exp--;
        }
        o->sig = sig;
    } else {
        o->exp = (int)exp - EXP_BIAS;
        /* a normalized value has bit 63 set; a legacy unnormal (bit 63 clear
           with a nonzero exponent) is renormalized, which is the value it
           denotes */
        while ((o->sig & BIT63) == 0 && o->sig != 0) {
            o->sig <<= 1;
            o->exp--;
        }
    }
}

static void
set_zero(void *v, int sign)
{
    store_bytes(v, 0, sign ? 0x8000u : 0u);
}

static void
set_inf(void *v, int sign)
{
    store_bytes(v, BIT63, (sign ? 0x8000u : 0u) | EXP_MAX);
}

static void
set_nan(void *v)
{
    /* a quiet NaN: integer bit and the next fraction bit set */
    store_bytes(v, BIT63 | 0x4000000000000000ULL, EXP_MAX);
}

/* Pack a finite value (sign, unbiased integer-bit exponent, 64-bit significand
   with bit 63 set) plus the dropped low bits for rounding.  `guard` is the most
   significant dropped bit; `sticky` is the OR of every lower dropped bit.
   Rounds to nearest, ties to even, and handles overflow to infinity and
   underflow to a subnormal or zero. */
static void
pack_round(void *v, int sign, int exp, u64 sig, int guard, int sticky)
{
    if (sig == 0) {
        set_zero(v, sign);
        return;
    }
    /* normalize: bit 63 must be set */
    while ((sig & BIT63) == 0) {
        sig <<= 1;
        sig |= (u64)guard;
        guard = sticky;     /* only approximate once past one extra bit, but we
                               never enter here with both guard and sticky live
                               after an aligned op */
        sticky = 0;
        exp--;
    }

    int biased = exp + EXP_BIAS;

    if (biased >= EXP_MAX) {
        set_inf(v, sign);
        return;
    }

    if (biased <= 0) {
        /* subnormal: shift right so the stored exponent is 0 (integer-bit
           exponent 1 - EXP_BIAS), accumulating guard/sticky */
        int shift = 1 - biased;
        if (shift >= 65) {
            /* the leading bit lands below the guard position, so the value is
               under half the smallest subnormal and rounds to zero.  At
               shift == 64 the leading bit is exactly the guard bit, which can
               still round up to the smallest subnormal, so that runs the loop */
            set_zero(v, sign);
            return;
        }
        int i;
        for (i = 0; i < shift; i++) {
            sticky |= guard;
            guard = (int)(sig & 1);
            sig >>= 1;
        }
        int roundup = guard && (sticky || (sig & 1));
        if (roundup)
            sig++;
        /* a carry into bit 63 promotes the subnormal to the smallest normal,
           which store_bytes encodes by the exponent field, so just store */
        store_bytes(v, sig, (sign ? 0x8000u : 0u) |
                    (unsigned)((sig & BIT63) ? 1u : 0u));
        return;
    }

    int roundup = guard && (sticky || (sig & 1));
    if (roundup) {
        sig++;
        if (sig == 0) {
            /* carried out of bit 63: significand becomes 1.0, exponent up */
            sig = BIT63;
            biased++;
            if (biased >= EXP_MAX) {
                set_inf(v, sign);
                return;
            }
        }
    }
    store_bytes(v, sig, (sign ? 0x8000u : 0u) | (unsigned)biased);
}

/****************************************************************
 * 128-bit significand helpers
 ****************************************************************/

/* 64x64 -> 128 unsigned multiply, no __int128. */
static void
mul64(u64 a, u64 b, u64 *hi, u64 *lo)
{
    u64 al = a & 0xffffffffu, ah = a >> 32;
    u64 bl = b & 0xffffffffu, bh = b >> 32;
    u64 ll = al * bl;
    u64 lh = al * bh;
    u64 hl = ah * bl;
    u64 hh = ah * bh;
    u64 cross = (ll >> 32) + (lh & 0xffffffffu) + (hl & 0xffffffffu);

    *lo = (ll & 0xffffffffu) | (cross << 32);
    *hi = hh + (lh >> 32) + (hl >> 32) + (cross >> 32);
}

/* Normalize a 128-bit significand (hi:lo) whose value is
   (-1)^sign * (hi:lo / 2^127) * 2^exp, with an optional incoming sticky, then
   round to a 64-bit significand and pack.  The leading set bit is expected at
   or below bit 127; it is shifted up to bit 127 first. */
static void
norm_round_128(void *v, int sign, int exp, u64 hi, u64 lo, int sticky_in)
{
    if (hi == 0 && lo == 0) {
        set_zero(v, sign);
        return;
    }
    /* bring the leading bit to bit 127 */
    while ((hi & BIT63) == 0) {
        hi = (hi << 1) | (lo >> 63);
        lo <<= 1;
        exp--;
    }
    /* result significand is the high 64 bits; the low 64 bits are rounding
       information: bit 63 of lo is the guard, the rest (and any incoming
       sticky) are sticky */
    u64 sig = hi;
    int guard = (int)((lo >> 63) & 1);
    int sticky = sticky_in || (lo & FRAC63) != 0;

    pack_round(v, sign, exp, sig, guard, sticky);
}

/****************************************************************
 * Arithmetic
 ****************************************************************/

void
__skj_f80_neg(void *out, const void *a)
{
    const unsigned char *p = a;
    store_bytes(out, load_sig(p), load_se(p) ^ 0x8000u);
}

void
__skj_f80_abs(void *out, const void *a)
{
    const unsigned char *p = a;
    store_bytes(out, load_sig(p), load_se(p) & 0x7fffu);
}

/* Shared core for add and subtract: `subtract` flips b's sign first. */
static void
addsub(void *out, const void *va, const void *vb, int subtract)
{
    struct f80u a, b;

    unpack(va, &a);
    unpack(vb, &b);
    if (subtract)
        b.sign ^= 1;

    /* non-finite cases */
    if (a.cls == F80_NAN || b.cls == F80_NAN) {
        set_nan(out);
        return;
    }
    if (a.cls == F80_INF || b.cls == F80_INF) {
        if (a.cls == F80_INF && b.cls == F80_INF) {
            if (a.sign != b.sign) {
                set_nan(out);           /* inf - inf */
                return;
            }
            set_inf(out, a.sign);
            return;
        }
        set_inf(out, a.cls == F80_INF ? a.sign : b.sign);
        return;
    }
    if (a.cls == F80_ZERO && b.cls == F80_ZERO) {
        /* -0 only when both are -0 (round to nearest) */
        set_zero(out, a.sign && b.sign);
        return;
    }
    if (a.cls == F80_ZERO) {
        store_bytes(out, b.sig, (b.sign ? 0x8000u : 0u) |
                    (unsigned)(b.exp + EXP_BIAS));
        return;
    }
    if (b.cls == F80_ZERO) {
        store_bytes(out, a.sig, (a.sign ? 0x8000u : 0u) |
                    (unsigned)(a.exp + EXP_BIAS));
        return;
    }

    /* order so a has the larger (or equal) exponent */
    if (a.exp < b.exp) {
        struct f80u t = a;
        a = b;
        b = t;
    }

    /* place a's significand in the high word of a 128-bit value (its low word
       is zero), then shift b's down by the exponent difference, collecting the
       bits that fall off bit 0 into a sticky flag */
    u64 ahi = a.sig, alo = 0;
    u64 bhi = b.sig, blo = 0;
    int diff = a.exp - b.exp;
    int sticky = 0;

    if (diff >= 128) {
        sticky = (bhi | blo) != 0;
        bhi = 0;
        blo = 0;
    } else {
        int sh = diff;
        while (sh >= 64) {
            sticky |= (blo != 0);
            blo = bhi;
            bhi = 0;
            sh -= 64;
        }
        if (sh > 0) {
            sticky |= (blo & ((1ULL << sh) - 1)) != 0;
            blo = (blo >> sh) | (bhi << (64 - sh));
            bhi >>= sh;
        }
    }

    int exp = a.exp;

    if (a.sign == b.sign) {
        /* magnitudes add; track the carry out of the high word (bit 128) */
        u64 lo = alo + blo;
        u64 carry = (lo < alo) ? 1 : 0;
        u64 s = ahi + bhi;
        int cout = (s < ahi) ? 1 : 0;
        u64 hi = s + carry;
        if (hi < s)
            cout = 1;
        if (cout) {
            /* the sum reached bit 128; shift right one so the leading bit is
               back at bit 127 and bump the exponent */
            sticky |= (int)(lo & 1);
            lo = (lo >> 1) | (hi << 63);
            hi = (hi >> 1) | BIT63;
            exp++;
        }
        norm_round_128(out, a.sign, exp, hi, lo, sticky);
    } else {
        /* magnitudes subtract.  a has the larger exponent, but at equal
           exponent b's significand may exceed a's, so compare the 128-bit
           magnitudes and subtract the smaller from the larger. */
        int result_sign;
        u64 hi, lo;

        if (ahi > bhi || (ahi == bhi && alo >= blo)) {
            result_sign = a.sign;
            lo = alo - blo;
            hi = ahi - bhi - ((alo < blo) ? 1 : 0);
        } else {
            result_sign = b.sign;
            lo = blo - alo;
            hi = bhi - ahi - ((blo < alo) ? 1 : 0);
        }

        if (sticky) {
            /* the subtrahend had extra bits below bit 0, so the true difference
               is one ulp smaller with a nonzero fraction beneath it */
            if (lo == 0)
                hi--;
            lo--;
            sticky = 1;
        }

        if (hi == 0 && lo == 0 && !sticky) {
            set_zero(out, 0);           /* exact cancellation rounds to +0 */
            return;
        }
        norm_round_128(out, result_sign, exp, hi, lo, sticky);
    }
}

void
__skj_f80_add(void *out, const void *a, const void *b)
{
    addsub(out, a, b, 0);
}

void
__skj_f80_sub(void *out, const void *a, const void *b)
{
    addsub(out, a, b, 1);
}

void
__skj_f80_mul(void *out, const void *va, const void *vb)
{
    struct f80u a, b;

    unpack(va, &a);
    unpack(vb, &b);

    if (a.cls == F80_NAN || b.cls == F80_NAN) {
        set_nan(out);
        return;
    }
    if (a.cls == F80_INF || b.cls == F80_INF) {
        if (a.cls == F80_ZERO || b.cls == F80_ZERO) {
            set_nan(out);               /* 0 * inf */
            return;
        }
        set_inf(out, a.sign ^ b.sign);
        return;
    }
    if (a.cls == F80_ZERO || b.cls == F80_ZERO) {
        set_zero(out, a.sign ^ b.sign);
        return;
    }

    u64 hi, lo;
    mul64(a.sig, b.sig, &hi, &lo);
    /* value = (hi:lo / 2^126) * 2^(a.exp + b.exp); express as /2^127 by adding
       one to the exponent */
    norm_round_128(out, a.sign ^ b.sign, a.exp + b.exp + 1, hi, lo, 0);
}

/* 128/64 unsigned divide, precondition hi < d, giving a 64-bit quotient and a
   64-bit remainder.  Restoring bit-by-bit; no 64-bit divide instruction. */
static u64
div128by64(u64 hi, u64 lo, u64 d, u64 *rem)
{
    u64 q = 0;
    int i;

    for (i = 0; i < 64; i++) {
        /* shift the 128-bit (hi:lo) left by one into a running remainder hi */
        u64 top = hi >> 63;
        hi = (hi << 1) | (lo >> 63);
        lo <<= 1;
        q <<= 1;
        if (top || hi >= d) {
            hi -= d;
            q |= 1;
        }
    }
    *rem = hi;
    return q;
}

void
__skj_f80_div(void *out, const void *va, const void *vb)
{
    struct f80u a, b;

    unpack(va, &a);
    unpack(vb, &b);

    if (a.cls == F80_NAN || b.cls == F80_NAN) {
        set_nan(out);
        return;
    }
    if (a.cls == F80_INF) {
        if (b.cls == F80_INF) {
            set_nan(out);               /* inf / inf */
            return;
        }
        set_inf(out, a.sign ^ b.sign);
        return;
    }
    if (b.cls == F80_INF) {
        set_zero(out, a.sign ^ b.sign);
        return;
    }
    if (b.cls == F80_ZERO) {
        if (a.cls == F80_ZERO)
            set_nan(out);               /* 0 / 0 */
        else
            set_inf(out, a.sign ^ b.sign);
        return;
    }
    if (a.cls == F80_ZERO) {
        set_zero(out, a.sign ^ b.sign);
        return;
    }

    /* q = (a.sig << 63) / b.sig, a value in (2^62, 2^64): numerator high word is
       a.sig >> 1 < 2^63 <= b.sig, so the quotient fits 64 bits */
    u64 numhi = a.sig >> 1;
    u64 numlo = a.sig << 63;
    u64 rem;
    u64 q = div128by64(numhi, numlo, b.sig, &rem);

    /* q has 63 or 64 significant bits; continue the division two more steps so
       the rounding has a guard bit in either case (one extra bit if q is
       already bit-63 normalized, two if norm_round_128 must shift it up one) */
    int nb0, nb1;
    u64 rr = rem;
    u64 half = b.sig - rr;              /* rr < b.sig, so half > 0 */
    if (rr >= half) { nb0 = 1; rr -= half; } else { nb0 = 0; rr += rr; }
    half = b.sig - rr;
    if (rr >= half) { nb1 = 1; rr -= half; } else { nb1 = 0; rr += rr; }
    u64 lo = ((u64)nb0 << 63) | ((u64)nb1 << 62);

    /* value a/b = (q / 2^63) * 2^(a.exp - b.exp).  Passing q in the high word of
       the 128-bit significand, norm_round_128 reads it as (q / 2^63) * 2^exp, so
       the integer-bit exponent is exactly a.exp - b.exp. */
    norm_round_128(out, a.sign ^ b.sign, a.exp - b.exp, q, lo, rr != 0);
}

/****************************************************************
 * Comparison: -1 (a<b), 0 (a==b), 1 (a>b), 2 (unordered)
 ****************************************************************/

int
__skj_f80_cmp(const void *va, const void *vb)
{
    struct f80u a, b;

    unpack(va, &a);
    unpack(vb, &b);

    if (a.cls == F80_NAN || b.cls == F80_NAN)
        return 2;

    int az = (a.cls == F80_ZERO);
    int bz = (b.cls == F80_ZERO);
    if (az && bz)
        return 0;                       /* +0 == -0 */

    /* compare by sign, then by magnitude */
    int asign = az ? 0 : a.sign;
    int bsign = bz ? 0 : b.sign;
    if (asign != bsign)
        return asign ? -1 : 1;          /* negative < positive */

    /* same sign; compare magnitudes, then flip for negatives */
    int mag;
    if (a.cls == F80_INF || b.cls == F80_INF) {
        int ai = (a.cls == F80_INF), bi = (b.cls == F80_INF);
        mag = ai - bi;                  /* inf > finite; inf == inf */
    } else if (az || bz) {
        mag = (az ? 0 : 1) - (bz ? 0 : 1);
    } else if (a.exp != b.exp) {
        mag = (a.exp > b.exp) ? 1 : -1;
    } else if (a.sig != b.sig) {
        mag = (a.sig > b.sig) ? 1 : -1;
    } else {
        mag = 0;
    }
    if (asign)
        mag = -mag;
    return mag;
}

/****************************************************************
 * Integer conversions
 ****************************************************************/

void
__skj_u64_to_f80(void *out, u64 v)
{
    if (v == 0) {
        set_zero(out, 0);
        return;
    }
    int exp = 63;
    u64 sig = v;
    while ((sig & BIT63) == 0) {
        sig <<= 1;
        exp--;
    }
    /* exact: at most 64 significant bits, which the significand holds */
    store_bytes(out, sig, (unsigned)(exp + EXP_BIAS));
}

void
__skj_i64_to_f80(void *out, i64 v)
{
    if (v < 0) {
        u64 mag = (u64)(-(v + 1)) + 1;  /* negate without overflow at INT64_MIN */
        __skj_u64_to_f80(out, mag);
        ((unsigned char *)out)[9] |= 0x80;
    } else {
        __skj_u64_to_f80(out, (u64)v);
    }
}

void
__skj_i32_to_f80(void *out, int v)
{
    __skj_i64_to_f80(out, (i64)v);
}

void
__skj_u32_to_f80(void *out, u32 v)
{
    __skj_u64_to_f80(out, (u64)v);
}

/* Truncate toward zero to an unsigned 64-bit magnitude; also return the sign.
   Saturates a too-large or non-finite value to ~0. */
static u64
to_u64_mag(const void *v, int *sign, int *overflow)
{
    struct f80u a;
    unpack(v, &a);
    *sign = a.sign;
    *overflow = 0;

    if (a.cls == F80_NAN) {
        *overflow = 1;
        return 0;
    }
    if (a.cls == F80_INF) {
        *overflow = 1;
        return ~0ULL;
    }
    if (a.cls == F80_ZERO || a.exp < 0)
        return 0;
    if (a.exp >= 64) {
        *overflow = 1;
        return ~0ULL;
    }
    /* integer part: drop the 63 - exp fractional bits */
    return a.sig >> (63 - a.exp);
}

i64
__skj_f80_to_i64(const void *v)
{
    int sign, ovf;
    u64 mag = to_u64_mag(v, &sign, &ovf);

    if (sign)
        return -(i64)mag;
    return (i64)mag;
}

u64
__skj_f80_to_u64(const void *v)
{
    int sign, ovf;
    u64 mag = to_u64_mag(v, &sign, &ovf);

    if (sign)
        return (u64)(-(i64)mag);
    return mag;
}

int
__skj_f80_to_i32(const void *v)
{
    return (int)__skj_f80_to_i64(v);
}

u32
__skj_f80_to_u32(const void *v)
{
    return (u32)__skj_f80_to_i64(v);
}

/****************************************************************
 * IEEE binary64 / binary32 conversions (bit-level, no FP math)
 ****************************************************************/

void
__skj_f64_to_f80(void *out, double dv)
{
    union { double d; u64 u; } u;
    u.d = dv;
    u64 bits = u.u;
    int sign = (int)(bits >> 63);
    int exp = (int)((bits >> 52) & 0x7ff);
    u64 mant = bits & 0xfffffffffffffULL;

    if (exp == 0x7ff) {
        if (mant)
            set_nan(out);
        else
            set_inf(out, sign);
        return;
    }
    if (exp == 0 && mant == 0) {
        set_zero(out, sign);
        return;
    }

    int e;
    u64 sig;
    if (exp == 0) {
        /* subnormal double: normalize */
        e = 1 - 1023;
        sig = mant << 11;               /* move into the 63..0 field */
        while ((sig & BIT63) == 0) {
            sig <<= 1;
            e--;
        }
    } else {
        e = exp - 1023;
        sig = BIT63 | (mant << 11);     /* restore the implicit leading 1 */
    }
    /* widening is always exact */
    store_bytes(out, sig, (sign ? 0x8000u : 0u) | (unsigned)(e + EXP_BIAS));
}

double
__skj_f80_to_f64(const void *v)
{
    struct f80u a;
    union { double d; u64 u; } u;

    unpack(v, &a);

    if (a.cls == F80_NAN) {
        u.u = 0x7ff8000000000000ULL;
        return u.d;
    }
    if (a.cls == F80_INF) {
        u.u = 0x7ff0000000000000ULL | ((u64)a.sign << 63);
        return u.d;
    }
    if (a.cls == F80_ZERO) {
        u.u = (u64)a.sign << 63;
        return u.d;
    }

    int biased = a.exp + 1023;
    /* round the 64-bit significand to 53 bits: keep the top 53, round on the
       low 11 */
    u64 sig = a.sig;
    int guard = (int)((sig >> 10) & 1);
    int sticky = (sig & 0x3ffULL) != 0;
    u64 frac = sig >> 11;               /* 53 bits incl. the leading 1 */

    if (biased >= 0x7ff) {
        u.u = 0x7ff0000000000000ULL | ((u64)a.sign << 63);
        return u.d;
    }
    if (biased <= 0) {
        /* subnormal double */
        int shift = 1 - biased;
        if (shift >= 54) {
            u.u = (u64)a.sign << 63;
            return u.d;
        }
        /* reconstruct full 53-bit value then shift with rounding */
        u64 full = frac;                /* has the implicit 1 at bit 52 */
        int i;
        for (i = 0; i < shift; i++) {
            sticky |= guard;
            guard = (int)(full & 1);
            full >>= 1;
        }
        if (guard && (sticky || (full & 1)))
            full++;
        u.u = ((u64)a.sign << 63) | full;
        return u.d;
    }

    u64 m52 = frac & 0xfffffffffffffULL; /* drop the implicit leading 1 */
    u64 result = ((u64)a.sign << 63) | ((u64)biased << 52) | m52;
    if (guard && (sticky || (frac & 1))) {
        result++;                       /* carry ripples into exp correctly */
    }
    u.u = result;
    return u.d;
}

void
__skj_f32_to_f80(void *out, float fv)
{
    union { float f; u32 u; } u;
    u.f = fv;
    u32 bits = u.u;
    int sign = (int)(bits >> 31);
    int exp = (int)((bits >> 23) & 0xff);
    u32 mant = bits & 0x7fffffu;

    if (exp == 0xff) {
        if (mant)
            set_nan(out);
        else
            set_inf(out, sign);
        return;
    }
    if (exp == 0 && mant == 0) {
        set_zero(out, sign);
        return;
    }

    int e;
    u64 sig;
    if (exp == 0) {
        e = 1 - 127;
        sig = (u64)mant << 40;          /* 23-bit frac up toward bit 63 */
        while ((sig & BIT63) == 0) {
            sig <<= 1;
            e--;
        }
    } else {
        e = exp - 127;
        sig = BIT63 | ((u64)mant << 40);
    }
    store_bytes(out, sig, (sign ? 0x8000u : 0u) | (unsigned)(e + EXP_BIAS));
}

float
__skj_f80_to_f32(const void *v)
{
    /* go through double, then round double -> float; two roundings can differ
       from a direct extended -> single rounding in rare cases, acceptable for
       this best-effort path */
    union { float f; u32 u; } uf;
    struct f80u a;

    unpack(v, &a);

    if (a.cls == F80_NAN) {
        uf.u = 0x7fc00000u;
        return uf.f;
    }
    if (a.cls == F80_INF) {
        uf.u = 0x7f800000u | ((u32)a.sign << 31);
        return uf.f;
    }
    if (a.cls == F80_ZERO) {
        uf.u = (u32)a.sign << 31;
        return uf.f;
    }

    int biased = a.exp + 127;
    u64 sig = a.sig;
    int guard = (int)((sig >> 39) & 1);
    int sticky = (sig & 0x7fffffffffULL) != 0;
    u64 frac = sig >> 40;               /* 24 bits incl. leading 1 */

    if (biased >= 0xff) {
        uf.u = 0x7f800000u | ((u32)a.sign << 31);
        return uf.f;
    }
    if (biased <= 0) {
        int shift = 1 - biased;
        if (shift >= 25) {
            uf.u = (u32)a.sign << 31;
            return uf.f;
        }
        u64 full = frac;
        int i;
        for (i = 0; i < shift; i++) {
            sticky |= guard;
            guard = (int)(full & 1);
            full >>= 1;
        }
        if (guard && (sticky || (full & 1)))
            full++;
        uf.u = ((u32)a.sign << 31) | (u32)full;
        return uf.f;
    }

    u32 m23 = (u32)(frac & 0x7fffffULL);
    u32 result = ((u32)a.sign << 31) | ((u32)biased << 23) | m23;
    if (guard && (sticky || (frac & 1)))
        result++;
    uf.u = result;
    return uf.f;
}

/****************************************************************
 * Host helper: bake a double literal into the 80-bit image.  Named for the
 * compilers, which call it directly (not through the lowered-call ABI).
 ****************************************************************/

void
skj_f80_from_double(void *out, double v)
{
    __skj_f64_to_f80(out, v);
}

/* Copy one extended value (its 16-byte storage slot) from src to dst.  The
   software lowering uses this for a long double load, store, or local move. */
void
__skj_f80_copy(void *dst, const void *src)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    int i;

    for (i = 0; i < 16; i++)
        d[i] = s[i];
}

/****************************************************************
 * Host self-test (F80_SELFTEST): check against the host's native 80-bit
 * long double as an oracle.  Only built on an x86 host where long double is
 * the x87 extended format; compile with -DF80_SELFTEST.
 ****************************************************************/

#ifdef F80_SELFTEST
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* declarations for the public entry points (the library has no header) */
void __skj_f80_add(void *, const void *, const void *);
void __skj_f80_sub(void *, const void *, const void *);
void __skj_f80_mul(void *, const void *, const void *);
void __skj_f80_div(void *, const void *, const void *);
int  __skj_f80_cmp(const void *, const void *);
void __skj_i64_to_f80(void *, i64);
i64  __skj_f80_to_i64(const void *);
void __skj_f64_to_f80(void *, double);
double __skj_f80_to_f64(const void *);
void __skj_f32_to_f80(void *, float);
float __skj_f80_to_f32(const void *);

static int failures;
static int checks;

/* load a native long double from a 10-byte image */
static long double
img_to_ld(const void *p)
{
    long double x = 0.0L;
    memcpy(&x, p, 10);
    return x;
}

static void
ld_to_img(void *p, long double x)
{
    memcpy(p, &x, 10);
}

static void
expect_eq_ld(const char *what, const unsigned char *got, long double ref)
{
    unsigned char refimg[16];
    if (ref != ref)
        return;                         /* NaN: bit pattern not comparable */
    memset(refimg, 0, sizeof refimg);
    ld_to_img(refimg, ref);
    checks++;
    if (memcmp(got, refimg, 10) != 0) {
        failures++;
        long double g = img_to_ld(got);
        fprintf(stderr, "FAIL %s: got %.21Lg ref %.21Lg\n", what, g, ref);
    }
}

static int wide_exp;

static long double
rand_ld(void)
{
    /* a value with a full ~64-bit mantissa and an exponent that, in wide mode,
       reaches the extremes of the extended range so overflow to infinity,
       underflow to subnormal, and subnormal arithmetic are all exercised */
    unsigned long long m = ((unsigned long long)rand() << 40) ^
                           ((unsigned long long)rand() << 20) ^
                           (unsigned long long)rand();
    int e = wide_exp ? ((rand() % 32900) - 16450) : ((rand() % 160) - 80);
    long double v = (long double)m;
    v = ldexpl(v, e - 63);
    if (rand() & 1)
        v = -v;
    return v;
}

int
main(void)
{
    unsigned char a[16], b[16], r[16];
    int i;

    /* conversions: f64 -> f80 -> f64 round trip is exact */
    double dv[] = { 0.0, -0.0, 1.0, -1.0, 0.5, 3.14159265358979, 1e308,
                    1e-308, 123456789.0, 2.5e-10 };
    for (i = 0; i < (int)(sizeof dv / sizeof dv[0]); i++) {
        __skj_f64_to_f80(a, dv[i]);
        expect_eq_ld("f64->f80", a, (long double)dv[i]);
        double back = __skj_f80_to_f64(a);
        checks++;
        if (!(back == dv[i] || (dv[i] != dv[i] && back != back))) {
            failures++;
            fprintf(stderr, "FAIL f80->f64: %g != %g\n", back, dv[i]);
        }
    }

    /* integer conversions */
    long long iv[] = { 0, 1, -1, 2, -2, 255, 256, -256, 1000000000LL,
                       -1000000000LL, 9223372036854775807LL,
                       (-9223372036854775807LL - 1) };
    for (i = 0; i < (int)(sizeof iv / sizeof iv[0]); i++) {
        __skj_i64_to_f80(a, iv[i]);
        expect_eq_ld("i64->f80", a, (long double)iv[i]);
        long long back = __skj_f80_to_i64(a);
        checks++;
        if (back != iv[i]) {
            failures++;
            fprintf(stderr, "FAIL f80->i64: %lld != %lld\n", back, iv[i]);
        }
    }

    /* f32 round trip */
    float fv[] = { 0.0f, 1.0f, -1.0f, 0.25f, 3.5f, 1e20f, 1e-20f };
    for (i = 0; i < (int)(sizeof fv / sizeof fv[0]); i++) {
        __skj_f32_to_f80(a, fv[i]);
        expect_eq_ld("f32->f80", a, (long double)fv[i]);
        float back = __skj_f80_to_f32(a);
        checks++;
        if (back != fv[i]) {
            failures++;
            fprintf(stderr, "FAIL f80->f32: %g != %g\n", back, fv[i]);
        }
    }

    /* specials: infinities and their arithmetic */
    {
        long double pinf = HUGE_VALL, ninf = -HUGE_VALL;
        unsigned char one[16], two[16];
        ld_to_img(a, pinf);
        ld_to_img(b, ninf);
        ld_to_img(one, 1.0L);
        ld_to_img(two, 2.0L);
        __skj_f80_add(r, a, one);  expect_eq_ld("inf+1", r, pinf);
        __skj_f80_mul(r, a, two);  expect_eq_ld("inf*2", r, pinf);
        __skj_f80_add(r, a, b);    checks++;  /* inf + -inf = nan */
        if (!(img_to_ld(r) != img_to_ld(r))) { failures++; fprintf(stderr, "FAIL inf-inf not nan\n"); }
        __skj_f80_div(r, one, a);  expect_eq_ld("1/inf", r, 1.0L / pinf);
    }

    /* random arithmetic against the x87 oracle, requiring bit-exact results.
       Two passes: moderate exponents, then the full extended range. */
    int pass;
    for (pass = 0; pass < 2; pass++) {
        wide_exp = pass;
        srand(12345);
        for (i = 0; i < 200000; i++) {
            long double la = rand_ld();
            long double lb = rand_ld();
            ld_to_img(a, la);
            ld_to_img(b, lb);

            __skj_f80_add(r, a, b);
            expect_eq_ld("add", r, la + lb);
            __skj_f80_sub(r, a, b);
            expect_eq_ld("sub", r, la - lb);
            __skj_f80_mul(r, a, b);
            expect_eq_ld("mul", r, la * lb);
            if (lb != 0.0L) {
                __skj_f80_div(r, a, b);
                expect_eq_ld("div", r, la / lb);
            }

            int c = __skj_f80_cmp(a, b);
            int cref = (la != la || lb != lb) ? 2 :
                       (la < lb) ? -1 : (la > lb) ? 1 : 0;
            checks++;
            if (c != cref) {
                failures++;
                if (failures < 20)
                    fprintf(stderr, "FAIL cmp: %.21Lg ? %.21Lg got %d ref %d\n",
                            la, lb, c, cref);
            }
        }
    }

    printf("f80 self-test: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
#endif /* F80_SELFTEST */
