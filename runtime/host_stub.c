/* host_stub.c : stub host operations for standalone MooScript testing */

struct scrt_str {
    int len;
    const char *data;
};

struct scrt_list {
    int count;
    int elem[];
};

struct moo_prop {
    int tag;
    int val;
};

extern void *__scrt_arena_alloc(int size);

struct moo_prop *
__moo_prop_get(const char *obj, struct scrt_str *prop)
{
    struct moo_prop *p = __scrt_arena_alloc(8);

    p->tag = 0;
    p->val = 0;
    return p;
}

void
__moo_prop_set(const char *obj, struct scrt_str *prop, int val)
{
}

int
__moo_obj_valid(const char *obj)
{
    return obj != 0;
}

void
__moo_obj_move(const char *obj, const char *dest)
{
}

const char *
__moo_obj_create(const char *parent)
{
    return 0;
}

void
__moo_obj_recycle(const char *obj)
{
}

const char *
__moo_obj_location(const char *obj)
{
    return 0;
}

struct scrt_list *
__moo_obj_contents(const char *obj)
{
    struct scrt_list *l = __scrt_arena_alloc(4);

    l->count = 0;
    return l;
}

/* Variadic to match toy_host and the moo verb-call ABI: a verb's arguments are
   passed as varargs after the four fixed parameters.  The stub ignores them. */
void
__moo_verb_call(const char *obj, struct scrt_str *verb, int argc, int typemask, ...)
{
}

int
__moo_obj_has_prop(const char *obj, struct scrt_str *name)
{
    return 0;
}

int
__moo_obj_has_verb(const char *obj, struct scrt_str *name)
{
    return 0;
}
