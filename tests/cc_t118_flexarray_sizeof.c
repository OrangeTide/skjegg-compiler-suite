/* cc_t118_flexarray_sizeof.c : sizeof a struct with a trailing flexible array
   member.  The size is the offset of the flexible member (already aligned to
   the struct alignment), and the member contributes nothing itself.  A past
   bug sized the incomplete array as base*(-1), so the member subtracted its
   element width from the struct size and sizeof came out one element short
   (e.g. 16 instead of 24 on ILP32).  Checked with data-model-invariant
   relations so it passes under both ILP32 and LP64. */

struct ent {
    struct ent *next;
    unsigned    hash;
    long long   ikey;
    void       *skey;
    long long   val[];      /* flexible array member */
};

static char buf[64];

int
main(void)
{
    struct ent *e = (struct ent *)buf;
    unsigned long base = (unsigned long)e;
    unsigned long voff = (unsigned long)&e->val[0];
    int off = (int)(voff - base);               /* the member's true offset */
    int r = 0;

    /* sizeof equals the (aligned) offset of the flexible member */
    if ((int)sizeof(struct ent) == off) r += 1;
    /* the struct is at least large enough to hold every fixed member */
    if ((int)sizeof(struct ent) >= off) r += 2;
    /* a long long forces 8-byte alignment of the whole struct */
    if (sizeof(struct ent) % 8 == 0) r += 4;
    /* the element stride is the base type's size, not the array's */
    if (sizeof(e->val[0]) == 8) r += 8;

    return r;        /* expect 15 */
}
