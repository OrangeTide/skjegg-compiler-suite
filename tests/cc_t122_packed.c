/* cc_t122_packed.c : __attribute__((packed)) removes inter-field padding, so a
   field follows its predecessor with no alignment gap and the aggregate carries
   no tail padding.  int is 32-bit and short 16-bit on every skjegg target, so
   the sizes and offsets are the same under ILP32 and LP64.  Returns 15. */

struct __attribute__((packed)) P { char a; int b; short c; };
struct Q { char a; int b; short c; };

int
main(void)
{
    struct P p;
    struct Q q;
    int r = 0;

    if (sizeof(struct P) == 7) r += 1;              /* 1 + 4 + 2, no padding */
    if (sizeof(struct Q) == 12) r += 2;             /* 1 +pad + 4 + 2 +pad */
    if ((char *)&p.b - (char *)&p.a == 1) r += 4;   /* packed: b right after a */
    if ((char *)&q.b - (char *)&q.a == 4) r += 8;   /* unpacked: b 4-aligned */

    return r;       /* expect 15 */
}
