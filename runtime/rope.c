/* rope.c : scrt neutral rope runtime. */

struct scrt_rope_seg {
    const char *ptr;
    int len;
};

struct scrt_rope {
    int count;
    struct scrt_rope_seg segs[];
};

extern void *__scrt_arena_alloc(int size);

struct scrt_rope *
__scrt_str_concat(struct scrt_rope *a, struct scrt_rope *b)
{
    int total = a->count + b->count;
    struct scrt_rope *r = __scrt_arena_alloc(4 + total * 8);
    int j = 0;

    r->count = total;
    for (int i = 0; i < a->count; i++)
        r->segs[j++] = a->segs[i];
    for (int i = 0; i < b->count; i++)
        r->segs[j++] = b->segs[i];
    return r;
}

int
__scrt_str_eq(struct scrt_rope *a, struct scrt_rope *b)
{
    int alen = 0, blen = 0;
    int ai = 0, ao = 0, bi = 0, bo = 0;

    for (int i = 0; i < a->count; i++)
        alen += a->segs[i].len;
    for (int i = 0; i < b->count; i++)
        blen += b->segs[i].len;
    if (alen != blen)
        return 0;

    while (ai < a->count && bi < b->count) {
        int na = a->segs[ai].len - ao;
        int nb = b->segs[bi].len - bo;
        int n = na < nb ? na : nb;
        for (int k = 0; k < n; k++) {
            if (a->segs[ai].ptr[ao + k] != b->segs[bi].ptr[bo + k])
                return 0;
        }
        ao += n;
        bo += n;
        if (ao >= a->segs[ai].len) {
            ai++;
            ao = 0;
        }
        if (bo >= b->segs[bi].len) {
            bi++;
            bo = 0;
        }
    }
    return 1;
}

int
__scrt_str_len(struct scrt_rope *s)
{
    int len = 0;

    for (int i = 0; i < s->count; i++)
        len += s->segs[i].len;
    return len;
}
