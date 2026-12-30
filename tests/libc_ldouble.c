/* libc long double (%Lf / %Le / %Lg) self-check.  snprintf renders a long
   double through the printf engine's L-modifier path, and each case compares
   the exact string.  Returns 42 when every case holds.

   Gated on __skj_f80__: a target without a working 80-bit long double (m68k)
   cannot form a long double value, so there the test is a trivial pass.  Where
   it runs, the arithmetic is deterministic (the x87 extended format is the same
   bit layout on every target), so the expected strings are identical. */

#include <stdio.h>
#include <string.h>

#ifdef __skj_f80__

static int fails;

static void
eq(const char *fmt, long double v, const char *want)
{
    char buf[64];
    snprintf(buf, sizeof buf, fmt, v);
    if (strcmp(buf, want) != 0)
        fails++;
}

int
main(void)
{
    /* %Lf fixed notation, default and explicit precision */
    eq("%Lf", 3.5L, "3.500000");
    eq("%.2Lf", 2.5L, "2.50");
    eq("%.0Lf", 7.0L, "7");
    eq("%Lf", -0.25L, "-0.250000");
    eq("%8.2Lf", 1.5L, "    1.50");
    eq("%-8.2Lf|", 1.5L, "1.50    |");   /* note: trailing text via want only */

    /* %Le scientific notation */
    eq("%Le", 12345.0L, "1.234500e+04");
    eq("%.2Le", 0.00125L, "1.25e-03");

    /* %Lg: trailing zeros stripped, style chosen by exponent */
    eq("%Lg", 0.0001L, "0.0001");
    eq("%Lg", 100000.0L, "100000");
    eq("%Lg", 1000000.0L, "1e+06");
    eq("%Lg", 3.5L, "3.5");

    /* extended precision past what a double carries: 2^-32 added to 1 is still
       distinct in extended, and prints its exact tail at high precision */
    {
        long double one = 1.0L, eps = 1.0L;
        int i;
        for (i = 0; i < 32; i++)
            eps /= 2.0L;                 /* 2^-32 = 2.3283064365386962890625e-10 */
        eq("%.20Lf", one + eps, "1.00000000023283064365");
    }

    return fails == 0 ? 42 : 1;
}

#else

int
main(void)
{
    return 42;                           /* no long double on this target */
}

#endif
