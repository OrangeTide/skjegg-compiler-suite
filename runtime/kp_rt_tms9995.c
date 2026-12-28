/* kp_rt_tms9995.c : minimal freestanding Kobold runtime for the 16-bit TMS9995.
 *
 * This is the bring-up runtime for the Kobold front end on the TMS9995 (the
 * "minimal proof" tier: integers, strings, control flow, recursion). It supplies
 * the console write primitives the write/writeln lowering calls, the ARC release
 * thunk, and a main() shim so the program's kp_guest_entry runs under the shared
 * crt (start_tms9995.S, whose _start calls main and whose si3 helpers back the
 * 32-bit integer pair ops). It is compiled by skj-cc-tms9995 and assembled into
 * the flat image by skj-as-tms9995.
 *
 * Scalar model on this target: a Kobold `integer` is 32-bit, carried as a C
 * `long` here (int is 16-bit on the TMS9995). A string value is a pointer to a
 * four-word {refcount, kind, len, cap} descriptor (each word 2 bytes) followed by
 * the bytes and a NUL, the same layout the backend emits for a literal.
 *
 * The managed heap (handle table, gheap, dynamic arrays, maps, coroutines) is not
 * part of this tier: the minimal corpus uses only literal strings, whose refcount
 * is the sticky 0xffff, so kp_release never frees and no allocator is needed yet.
 */

extern int write(int fd, const char *buf, int n);
extern void exit(int code);

/* Runtime faults halt with the Kobold trap exit code 70 (the shared convention
 * across the backends); the crt's exit takes the status from the low byte.  The
 * TMS9995 has a single console with no separate stderr, so a trap stays silent
 * rather than writing a diagnostic into the program's output; the exit code is
 * the observable signal, as the conf_trap corpus checks it elsewhere. */
void kp_trap_index(void)    { exit(70); }
void kp_trap_div_zero(void) { exit(70); }
void kp_trap_overflow(void) { exit(70); }
void kp_abort(void)         { exit(70); }

/* A string descriptor word. The header is four of them; len is word 2. */
#define STR_LEN(h)  (((const unsigned short *)(h))[2])
#define STR_DATA(h) ((const char *)(h) + 8)

void
io_write_str(int fd, const void *h)
{
    if (h == 0)
        return;
    write(fd, STR_DATA(h), (int)STR_LEN(h));
}

void
io_write_char(int fd, int ch)
{
    char c = (char)ch;
    write(fd, &c, 1);
}

void
io_write_int(int fd, long v)
{
    char buf[12];           /* -2147483648 is 11 chars, plus room */
    int n = 0;
    unsigned long u;
    int neg = 0;
    char rev[12];
    int i;

    if (v < 0) {
        neg = 1;
        u = (unsigned long)(-(v + 1)) + 1UL;   /* avoid overflow at LONG_MIN */
    } else {
        u = (unsigned long)v;
    }
    do {
        rev[n++] = (char)('0' + (int)(u % 10UL));
        u /= 10UL;
    } while (u != 0UL);

    i = 0;
    if (neg)
        buf[i++] = '-';
    while (n > 0)
        buf[i++] = rev[--n];
    write(fd, buf, i);
}

/* Write a full 64-bit signed value in decimal.  The Kobold write/writeln lowering
 * calls this for an int64 on a narrow-base target, where there is no managed heap to
 * allocate a formatted string: it is io_write_int widened to 64 bits.  The 64-bit
 * divide and modulo pull the __udivdi3 / __umoddi3 helpers from soft64.c. */
void
io_write_int64(int fd, long long v)
{
    char buf[24];               /* -9223372036854775808 is 20 chars, plus room */
    int n = 0;
    unsigned long long u;
    int neg = 0;
    char rev[24];
    int i;

    if (v < 0) {
        neg = 1;
        u = (unsigned long long)(-(v + 1)) + 1ULL;   /* avoid overflow at LLONG_MIN */
    } else {
        u = (unsigned long long)v;
    }
    do {
        rev[n++] = (char)('0' + (int)(u % 10ULL));
        u /= 10ULL;
    } while (u != 0ULL);

    i = 0;
    if (neg)
        buf[i++] = '-';
    while (n > 0)
        buf[i++] = rev[--n];
    write(fd, buf, i);
}

/* Write a Kobold `real` (IEEE 754 double) in %g form.  The renderer is the same
 * libgcc-free __fmt_greal the C libc's %g path and the other Kobold tiers use
 * (libc/numfmt.c), wrapped here to match kp_io.c's fmt_g: sign, NaN and infinity
 * handled first, then the finite non-negative digits.  Every double operation
 * lowers to a softfloat.c helper, and the formatter divides by powers of ten, so
 * a program that prints a real pulls numfmt.c and the f64 helpers it needs; a
 * program that prints none strips all of them. */
extern int __fmt_greal(char *out, double v, int sig, int alt, int upper);

void
io_write_real(int fd, double x)
{
    char buf[40];
    int n = 0;

    if (x != x) {                       /* NaN */
        write(fd, "nan", 3);
        return;
    }
    if (x < 0.0) {
        buf[n++] = '-';
        x = -x;
    }
    if (x > 0.0 && x + x == x) {         /* infinity */
        buf[n++] = 'i';
        buf[n++] = 'n';
        buf[n++] = 'f';
        write(fd, buf, n);
        return;
    }
    n += __fmt_greal(buf + n, x, 6, 0, 0);
    write(fd, buf, n);
}

/* kp_retain / kp_release (reference counting) live in kp_heap_tms9995.c, the
 * managed-string runtime, which the runner links alongside this file. */

/* The shared crt's _start calls main; the Kobold program body is kp_guest_entry. */
extern void kp_guest_entry(void);

int
main(void)
{
    kp_guest_entry();
    return 0;
}
