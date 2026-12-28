/* Soft-float smoke test for the TMS9995, a 16-bit machine with no FPU. Every
   float and double operation lowers to a runtime/softfloat.c helper call, so
   this exercises the whole soft-float path end to end: double arithmetic, the
   comparisons, negation, and the integer and float-width conversions. It
   returns 42 on success, or the number of the first failing check.

   The whole image (this test plus soft64.c and softfloat.c) must fit below the
   0xF000 on-chip region, and the soft-float library is itself about 53 KiB of
   code, so the test is deliberately compact: it touches each helper family
   rather than every case. */

int
main(void)
{
    double a = 3.5, b = 2.0;

    if (a + b != 5.5)
        return 1;
    if (a - b != 1.5)
        return 2;
    if (a * b != 7.0)
        return 3;
    if (a / b != 1.75)
        return 4;

    if (!(a > b) || a < b || a == b || !(a != b))
        return 5;

    if (-a != -3.5)
        return 6;

    if ((int)a != 3 || (double)7 != 7.0)
        return 7;

    {
        float f = 1.5f;
        if ((double)f != 1.5 || (float)a != 3.5f)
            return 8;
    }

    return 42;
}
