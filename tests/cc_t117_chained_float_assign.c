/* cc_t117_chained_float_assign.c : a chained or nested assignment of a floating
   value must carry the left operand's type, so no spurious int-to-float
   conversion is inserted on the outer store.  `a = b = fexpr` typed the inner
   assignment int (lvalue_type had no ND_ASSIGN case and fell to int), so the
   outer store converted an integer to float: an invalid i32-into-f64 on WASM, a
   wrong cvtsi2sd on x86.  Compound assignment (`q = (p += 2.0)`) used as a value
   had the same gap.  Each case checks the resulting float values. */

static int
feq(double a, double b)
{
    double d = a - b;

    if (d < 0)
        d = -d;
    return d < 0.001;
}

int
main(void)
{
    int r = 0;
    double a, b, c = 2.5;
    float fa, fb, fc = 1.25f;
    double x, y, z, w = 3.5;
    double m, n, s;
    double p = 10.0, q;

    a = b = c;                      /* chained double */
    if (feq(a, 2.5) && feq(b, 2.5))
        r += 1;

    fa = fb = fc;                   /* chained float */
    if (feq(fa, 1.25) && feq(fb, 1.25))
        r += 2;

    x = y = z = w;                  /* triple chain */
    if (feq(x, 3.5) && feq(y, 3.5) && feq(z, 3.5))
        r += 4;

    s = (m = n = 4.0) + 1.0;        /* assignment as an rvalue in arithmetic */
    if (feq(s, 5.0) && feq(m, 4.0) && feq(n, 4.0))
        r += 8;

    q = (p += 2.0);                 /* compound assignment as a value */
    if (feq(q, 12.0) && feq(p, 12.0))
        r += 16;

    return r;                       /* 31 when every assignment keeps its type */
}
