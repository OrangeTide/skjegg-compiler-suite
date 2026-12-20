/* floatcmp: compare two textual IEEE values for bit equality.
 *
 * USAGE: floatcmp f32|f64 A B
 *   exit 0  A and B denote the same value (any NaN equals any NaN)
 *   exit 1  they differ
 *   exit 2  usage or parse error
 *
 * The cwasm fuzz harness uses this to compare float results across two runtimes
 * that format floats differently, so a string compare will not do.  The compare
 * is on the stored bits, which distinguishes positive and negative zero.  All
 * NaNs count as equal: the WASM spec leaves a NaN payload nondeterministic, and
 * though the fuzzer canonicalizes NaNs so the two runtimes agree anyway, the
 * NaN-class rule is the safety net for any that reach the boundary uncanonical.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int
main(int argc, char **argv)
{
    char *e1, *e2;

    if (argc != 4)
        return 2;

    if (strcmp(argv[1], "f32") == 0) {
        float a = strtof(argv[2], &e1);
        float b = strtof(argv[3], &e2);

        if (e1 == argv[2] || e2 == argv[3])
            return 2;
        if (isnan(a) && isnan(b))
            return 0;
        return memcmp(&a, &b, sizeof a) == 0 ? 0 : 1;
    }

    if (strcmp(argv[1], "f64") == 0) {
        double a = strtod(argv[2], &e1);
        double b = strtod(argv[3], &e2);

        if (e1 == argv[2] || e2 == argv[3])
            return 2;
        if (isnan(a) && isnan(b))
            return 0;
        return memcmp(&a, &b, sizeof a) == 0 ? 0 : 1;
    }

    return 2;
}
