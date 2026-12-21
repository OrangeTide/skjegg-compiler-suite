/* list.c : scrt neutral list runtime (__scrt_list_*). */

struct scrt_list {
    int count;
    int elem[];
};

extern void *__scrt_arena_alloc(int size);

int
__scrt_list_index(struct scrt_list *l, int idx)
{
    return l->elem[idx - 1];
}

int
__scrt_list_len(struct scrt_list *l)
{
    return l->count;
}

struct scrt_list *
__scrt_list_append(struct scrt_list *l, int val)
{
    int nc = l->count + 1;
    struct scrt_list *r = __scrt_arena_alloc(4 + nc * 4);

    r->count = nc;
    for (int i = 0; i < l->count; i++)
        r->elem[i] = l->elem[i];
    r->elem[l->count] = val;
    return r;
}

struct scrt_list *
__scrt_list_delete(struct scrt_list *l, int idx)
{
    int nc = l->count - 1;
    struct scrt_list *r = __scrt_arena_alloc(4 + nc * 4);
    int j = 0;

    r->count = nc;
    for (int i = 0; i < l->count; i++) {
        if (i != idx - 1)
            r->elem[j++] = l->elem[i];
    }
    return r;
}

struct scrt_list *
__scrt_list_set(struct scrt_list *l, int idx, int val)
{
    struct scrt_list *r = __scrt_arena_alloc(4 + l->count * 4);

    r->count = l->count;
    for (int i = 0; i < l->count; i++)
        r->elem[i] = l->elem[i];
    r->elem[idx - 1] = val;
    return r;
}

struct scrt_list *
__scrt_list_slice(struct scrt_list *l, int lo, int hi)
{
    int nc = hi - lo + 1;
    struct scrt_list *r = __scrt_arena_alloc(4 + nc * 4);

    r->count = nc;
    for (int i = 0; i < nc; i++)
        r->elem[i] = l->elem[lo - 1 + i];
    return r;
}

int
__scrt_list_contains(struct scrt_list *l, int val)
{
    for (int i = 0; i < l->count; i++) {
        if (l->elem[i] == val)
            return 1;
    }
    return 0;
}
