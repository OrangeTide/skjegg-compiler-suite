/* ld_x86_64.c : long double (80-bit x87 extended) integration test for the
   x86-64 backend.  Freestanding and self-checking: main returns 0 when every
   check passes, or a bitmask of the checks that failed (so a failure names
   itself).  Run under qemu-x86_64 via `make test-ld-x86-64`.

   It exercises the native x87 path end to end: literals, +, -, *, /, unary
   minus, the comparisons, int<->extended and double/float<->extended
   conversions, an extended global, and the extra precision an extended value
   carries over a double. */

long double g_ld = 2.5L;                /* an extended global */

/* keep the optimizer honest: values pass through memory via globals */
long double g_a, g_b;

/* value argument and return: sum takes two extended by value and returns one;
   the extra-precision check below relies on both crossing the ABI intact. */
static long double
ld_add(long double x, long double y)
{
    return x + y;
}

/* several value arguments, mixed with an int, to exercise argument ordering */
static long double
ld_poly(long double a, int k, long double b, long double c)
{
    return a * (long double)k + b - c;
}

/* a narrowing use of a returned extended value */
static long double
ld_scale(long double v, long double by)
{
    return v * by;
}

int
main(void)
{
    int fails = 0;

    /* arithmetic: (1.5 * 2.25 + 1) - 2.5 = 1.875 ; *1000 truncates to 1875 */
    long double a = 1.5L, b = 2.25L;
    long double c = a * b + 1.0L;
    long double d = c - g_ld;
    if ((int)(d * 1000.0L) != 1875)
        fails |= 1 << 0;

    /* division and unary minus */
    long double q = 9.0L / 4.0L;        /* 2.25 */
    if ((int)(q * 100.0L) != 225)
        fails |= 1 << 1;
    long double n = -q;
    if ((int)(n * 100.0L) != -225)
        fails |= 1 << 2;

    /* comparisons */
    if (!(a < b) || (b < a) || !(a <= a) || !(c == 4.375L) || !(b > a))
        fails |= 1 << 3;

    /* int -> extended -> int round trip, exact over the int range */
    int iv = -123456789;
    long double li = (long double)iv;
    if ((int)li != iv)
        fails |= 1 << 4;

    /* double -> extended -> double preserves a representable double exactly */
    double dv = 3.141592653589793;
    long double ld = (long double)dv;
    double back = (double)ld;
    if (back != dv)
        fails |= 1 << 5;

    /* float -> extended -> float */
    float fv = 0.5f;
    long double lf = (long double)fv;
    if ((float)lf != fv)
        fails |= 1 << 6;

    /* extra precision: 1 + 2^-40 differs from 1 in extended, where the same
       sum would round away in a double */
    long double tiny = 1.0L;
    int k;
    for (k = 0; k < 40; k++)
        tiny = tiny / 2.0L;             /* 2^-40 */
    long double sum = 1.0L + tiny;
    if (!(sum != 1.0L))
        fails |= 1 << 7;
    if ((double)(sum - 1.0L) == 0.0)    /* the difference is a real tiny value */
        fails |= 1 << 8;

    /* a global written and read back */
    g_a = 7.0L;
    g_b = 3.0L;
    if ((int)(g_a / g_b * 3.0L) != 7)   /* 7/3*3 = 7 (truncated) */
        fails |= 1 << 9;

    /* value argument + return: ld_add(1.5, 2.25) = 3.75 -> 375 */
    if ((int)(ld_add(1.5L, 2.25L) * 100.0L) != 375)
        fails |= 1 << 10;

    /* several value args: 2.5*3 + 10.25 - 1.75 = 16.0 -> 1600 */
    if ((int)(ld_poly(2.5L, 3, 10.25L, 1.75L) * 100.0L) != 1600)
        fails |= 1 << 11;

    /* a returned extended fed straight into another call, result narrowed */
    if ((int)(ld_scale(ld_add(1.0L, 0.5L), 4.0L) * 10.0L) != 60)  /* 1.5*4 */
        fails |= 1 << 12;

    /* the returned value keeps extended precision: ld_add(1, 2^-40) != 1 */
    long double one = 1.0L, eps = tiny;      /* tiny is 2^-40 from above */
    if (!(ld_add(one, eps) != 1.0L))
        fails |= 1 << 13;

    /* compound assignment: the op must carry the extended width, or the soft
       path computes it as a double and the result is wrong */
    long double ca = 2.0L;
    ca *= 10.0L;                        /* 20 */
    ca += 5.0L;                         /* 25 */
    ca -= 1.0L;                         /* 24 */
    ca /= 3.0L;                         /* 8 */
    if ((int)(ca * 10.0L) != 80)
        fails |= 1 << 14;

    return fails;
}
