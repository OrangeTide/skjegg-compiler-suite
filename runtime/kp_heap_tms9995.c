/* kp_heap_tms9995.c : the managed-string runtime for the 16-bit TMS9995.
 *
 * This is the first managed-heap tier for the Kobold front end on the TMS9995:
 * owned strings with reference-counted lifetime (ARC), over a small in-image
 * heap.  It supplies the string object operations the front end lowers to
 * (concat, char boxing, length, compare, substring, append) and the real
 * kp_retain / kp_release the ARC lowering calls.
 *
 * A string value is a pointer to a four-word {refcount, kind, len, cap}
 * descriptor (each word 2 bytes, big-endian) followed by the bytes and a
 * trailing NUL, the exact layout the backend emits for a literal and that
 * io_write_str reads.  A literal's refcount is the sticky 0xffff: retain and
 * release both leave it alone, so a literal is never freed.  An owned string
 * starts at refcount 1; release frees it at zero.  nil (pointer 0) is the empty
 * string.
 *
 * The allocator is a first-fit free list over a fixed in-image arena (no
 * coalescing and no splitting, so a block returns to its size unchanged and a
 * run of same-size strings reuses cleanly; a varied-size run can fragment,
 * which the small arena bounds anyway).  Every block is an even number of
 * bytes and the arena is word-aligned, since the CPU drops the low bit of an
 * address.  There is no libc, so the byte moves are hand-rolled.
 *
 * The dynamic array and map runtime, string-to-number parsing, and coroutines
 * are not part of this tier.
 */

typedef unsigned short u16;

/* ---- the arena and its first-fit free list ---- */

#ifndef KP_HEAP_WORDS
#define KP_HEAP_WORDS 4096          /* 8 KiB arena, word-aligned by its type */
#endif

static u16 kp_arena[KP_HEAP_WORDS];
static unsigned kp_brk = 0;         /* bytes handed out from the arena by bump */
static u16 *kp_free;                /* head of the free list, or 0 */

/* A block is [size:u16 | payload...]; size counts the whole block including the
 * 2-byte header and is always even.  While free, the first two payload bytes
 * hold the next free block's header pointer. */

static void *
kp_halloc(unsigned n)
{
    unsigned need = (n + 2 + 1) & ~1u;      /* header + n, rounded to even */
    u16 **link = &kp_free;
    u16 *b;

    while (*link) {
        b = *link;
        if (b[0] >= need) {
            *link = *(u16 **)(b + 1);        /* unlink and reuse whole block */
            return (char *)b + 2;
        }
        link = (u16 **)(b + 1);              /* the block's next-free field */
    }
    if (kp_brk + need > (unsigned)(KP_HEAP_WORDS * 2))
        return 0;                            /* out of arena */
    b = (u16 *)((char *)kp_arena + kp_brk);
    b[0] = (u16)need;
    kp_brk += need;
    return (char *)b + 2;
}

static void
kp_hfree(void *p)
{
    u16 *b;

    if (!p)
        return;
    b = (u16 *)((char *)p - 2);
    *(u16 **)(b + 1) = kp_free;
    kp_free = b;
}

/* ---- the string object ---- */

struct kpstr {
    u16 refcount;
    u16 kind;
    u16 len;
    u16 cap;
    char bytes[1];          /* len bytes then a NUL, room up to cap */
};

#define KP_STR_STICKY 0xffffu
#define KP_STR_KIND   1u

static void
kp_bcopy(char *dst, const char *src, unsigned n)
{
    while (n--)
        *dst++ = *src++;
}

/* A new string of len bytes (cap == len), refcount 1, the bytes uninitialised
 * apart from the NUL.  An empty string is nil. */
static struct kpstr *
kp_str_make(unsigned len)
{
    struct kpstr *d;

    if (len == 0)
        return 0;
    d = kp_halloc(8 + len + 1);
    if (!d)
        return 0;
    d->refcount = 1;
    d->kind = KP_STR_KIND;
    d->len = (u16)len;
    d->cap = (u16)len;
    d->bytes[len] = '\0';
    return d;
}

void *
kp_str_concat(void *a, void *b)
{
    struct kpstr *sa = a, *sb = b, *d;
    unsigned la = sa ? sa->len : 0;
    unsigned lb = sb ? sb->len : 0;

    d = kp_str_make(la + lb);
    if (!d)
        return 0;
    if (la)
        kp_bcopy(d->bytes, sa->bytes, la);
    if (lb)
        kp_bcopy(d->bytes + la, sb->bytes, lb);
    return d;
}

void *
kp_str_from_char(int code)
{
    struct kpstr *d = kp_str_make(1);

    if (!d)
        return 0;
    d->bytes[0] = (char)(code & 0xFF);
    return d;
}

/* Length returns a Kobold `integer`, which is 32-bit on every target, so the C
 * result is `long` (32-bit here) not `int` (16-bit here); the front end takes it
 * as a register pair.  The same holds for kp_str_pos below. */
long
kp_str_len(void *s)
{
    struct kpstr *d = s;

    return d ? (long)d->len : 0;
}

/* The address of the bytes, for indexing a character. */
void *
kp_str_base(void *s)
{
    return s ? (char *)s + 8 : 0;
}

int
kp_str_cmp(void *a, void *b)
{
    struct kpstr *sa = a, *sb = b;
    unsigned la = sa ? sa->len : 0;
    unsigned lb = sb ? sb->len : 0;
    unsigned n = la < lb ? la : lb;
    const char *pa = sa ? sa->bytes : "";
    const char *pb = sb ? sb->bytes : "";
    unsigned i;

    for (i = 0; i < n; i++) {
        unsigned char ca = (unsigned char)pa[i];
        unsigned char cb = (unsigned char)pb[i];
        if (ca != cb)
            return ca < cb ? -1 : 1;
    }
    if (la != lb)
        return la < lb ? -1 : 1;
    return 0;
}

/* 1-based position of sub in s, or 0 if absent (an empty needle never matches).
 * Returns a Kobold `integer` (32-bit), so `long` here, like kp_str_len. */
long
kp_str_pos(void *sub, void *s)
{
    struct kpstr *ds = sub, *dd = s;
    unsigned ls = ds ? ds->len : 0;
    unsigned ld = dd ? dd->len : 0;
    unsigned i, j;

    if (ls == 0 || ls > ld)
        return 0;
    for (i = 0; i + ls <= ld; i++) {
        for (j = 0; j < ls; j++)
            if (dd->bytes[i + j] != ds->bytes[j])
                break;
        if (j == ls)
            return (long)(i + 1);
    }
    return 0;
}

/* The substring of count bytes from 1-based index, clamped to the string. */
void *
kp_str_copy(void *s, long index, long count)
{
    struct kpstr *d = s, *ns;
    long len = d ? (long)d->len : 0;
    long avail;

    if (index < 1)
        index = 1;
    if (count < 0 || index > len)
        count = 0;
    else {
        avail = len - (index - 1);
        if (count > avail)
            count = avail;
    }
    ns = kp_str_make((unsigned)count);
    if (count && ns)
        kp_bcopy(ns->bytes, d->bytes + (index - 1), (unsigned)count);
    return ns;
}

/* Append t to s, returning an owned result and consuming one reference of s.
 * Uniquely-owned spare capacity is written in place; otherwise a fresh copy is
 * built and s released. */
void *
kp_str_append(void *s, void *t)
{
    struct kpstr *d = s, *dt = t, *nd;
    unsigned len = d ? d->len : 0;
    unsigned add = dt ? dt->len : 0;
    unsigned nlen = len + add;

    if (add == 0)
        return s;
    if (d && d->refcount == 1 && d->cap >= nlen) {
        kp_bcopy(d->bytes + len, dt->bytes, add);
        d->len = (u16)nlen;
        d->bytes[nlen] = '\0';
        return s;
    }
    nd = kp_str_make(nlen);
    if (!nd)
        return 0;
    if (len)
        kp_bcopy(nd->bytes, d->bytes, len);
    kp_bcopy(nd->bytes + len, dt->bytes, add);
    kp_release(s);
    return nd;
}

void *
kp_str_append_char(void *s, int code)
{
    struct kpstr *d = s, *nd;
    unsigned len = d ? d->len : 0;
    char c = (char)(code & 0xFF);

    if (d && d->refcount == 1 && d->cap >= len + 1) {
        d->bytes[len] = c;
        d->len = (u16)(len + 1);
        d->bytes[len + 1] = '\0';
        return s;
    }
    nd = kp_str_make(len + 1);
    if (!nd)
        return 0;
    if (len)
        kp_bcopy(nd->bytes, d->bytes, len);
    nd->bytes[len] = c;
    kp_release(s);
    return nd;
}

/* ---- dynamic arrays (array of T) ---- */

/* A dynamic array is a descriptor {refcount, kind, len, elemsize, base, cap};
 * base points at a separate storage block so the descriptor stays put across a
 * resize.  This tier carries scalar elements only (layout 0, no handle fields),
 * so a clone copies the bytes and a release frees the storage directly. */
struct kparr {
    u16 refcount;
    u16 kind;
    u16 len;
    u16 elemsize;
    void *base;
    u16 cap;
};

#define KP_ARR_KIND 3u

static void
kp_bzero(char *p, unsigned n)
{
    while (n--)
        *p++ = 0;
}

void *kp_arr_clone(void *a);

/* Resize the array in the designator, returning an owned reference the caller
 * stores back: a fresh array (refcount 1) from nil, otherwise the same array
 * retained and resized in place (shared arrays are made unique first, the
 * copy-on-write discipline).  layout is 0 in this scalar-element tier. */
void *
kp_arr_setlen(void *a, long len, long elemsize, void *layout)
{
    struct kparr *d = a;
    unsigned es, need, old;

    (void)layout;
    if (!d) {
        if (len <= 0)
            return 0;                       /* the empty array is nil */
        d = kp_halloc(sizeof(struct kparr));
        if (!d)
            return 0;
        d->refcount = 1;
        d->kind = KP_ARR_KIND;
        d->len = 0;
        d->elemsize = (u16)elemsize;
        d->base = 0;
        d->cap = 0;
    } else if (d->refcount != 1 && d->refcount != KP_STR_STICKY) {
        struct kparr *c = kp_arr_clone(d);  /* shared: make it unique first */
        d->refcount--;                      /* drop the reference we were handed */
        d = c;
    }
    es = d->elemsize;
    if ((unsigned)len > d->cap) {
        need = (unsigned)len * es;
        void *nb = kp_halloc(need ? need : 1);
        if (!nb)
            return 0;
        if (d->base && d->len)
            kp_bcopy(nb, d->base, (unsigned)d->len * es);
        if (d->base)
            kp_hfree(d->base);
        d->base = nb;
        d->cap = (u16)len;
    }
    old = d->len;
    if ((unsigned)len > old)
        kp_bzero((char *)d->base + old * es, ((unsigned)len - old) * es);
    d->len = (u16)len;
    if (a && d == a && d->refcount != KP_STR_STICKY)
        d->refcount++;                      /* same id returned: retain for the caller */
    return d;
}

void *
kp_arr_base(void *a)
{
    struct kparr *d = a;

    return d ? d->base : 0;
}

long
kp_arr_len(void *a)
{
    struct kparr *d = a;

    return d ? (long)d->len : 0;
}

void *
kp_arr_clone(void *a)
{
    struct kparr *d = a, *c;
    unsigned bytes;

    if (!d)
        return 0;
    c = kp_halloc(sizeof(struct kparr));
    if (!c)
        return 0;
    c->refcount = 1;
    c->kind = KP_ARR_KIND;
    c->len = d->len;
    c->elemsize = d->elemsize;
    c->cap = d->len;
    c->base = 0;
    bytes = (unsigned)d->len * d->elemsize;
    if (bytes) {
        c->base = kp_halloc(bytes);
        if (c->base)
            kp_bcopy(c->base, d->base, bytes);
    }
    return c;
}

/* ---- maps (map of V, keyed by an integer or a string) ---- */

/* A map is an open-addressing hash table with linear probing over the arena.
 * This tier carries scalar (and int64) values, no handle-field layout.  One
 * object serves both key kinds, discriminated by keykind; the string-key and
 * integer-key entry points differ only in how a key is stored, hashed, and
 * compared.  Each slot is [state:u16][key:keysize][value:valsize], the value
 * word-aligned; a string key is a retained handle (2 bytes), an integer key a
 * full int64 (8 bytes). */
struct kpmap {
    u16 refcount;
    u16 kind;
    u16 count;          /* live entries */
    u16 cap;            /* slot count, a power of two */
    u16 slotsize;       /* bytes per slot (even) */
    u16 keysize;        /* 2 (string handle) or 8 (int64) */
    u16 valsize;        /* value bytes (even) */
    u16 keykind;        /* 0 = integer, 1 = string */
    char *slots;
};

#define KP_MAP_KIND  4u
#define KP_MK_INT    0u
#define KP_MK_STR    1u

#define SLOT_STATE(m, i)  (*(u16 *)((m)->slots + (unsigned)(i) * (m)->slotsize))
#define SLOT_KEY(m, i)    ((m)->slots + (unsigned)(i) * (m)->slotsize + 2)
#define SLOT_VAL(m, i)    ((m)->slots + (unsigned)(i) * (m)->slotsize + 2 + (m)->keysize)
#define ST_EMPTY  0u
#define ST_USED   1u
#define ST_TOMB   2u

static unsigned
kp_hash_int(long long k)
{
    const u16 *w = (const u16 *)&k;    /* fold the four words, then a small mix */
    unsigned h = (unsigned)(w[0] ^ w[1] ^ w[2] ^ w[3]);
    return (h * 40503u) & 0xFFFFu;     /* 40503 = odd, a Fibonacci-ish spread */
}

static unsigned
kp_hash_str(void *s)
{
    struct kpstr *d = s;
    unsigned h = 0, i, n = d ? d->len : 0;

    for (i = 0; i < n; i++)
        h = h * 31u + (unsigned char)d->bytes[i];
    return h & 0xFFFFu;
}

static int
kp_key_eq_int(struct kpmap *m, unsigned i, long long k)
{
    return *(long long *)SLOT_KEY(m, i) == k;
}

static int
kp_key_eq_str(struct kpmap *m, unsigned i, void *k)
{
    return kp_str_cmp(*(void **)SLOT_KEY(m, i), k) == 0;
}

static struct kpmap *
kp_map_make(unsigned keykind, unsigned keysize, unsigned valsize, unsigned cap)
{
    struct kpmap *m = kp_halloc(sizeof(struct kpmap));
    unsigned vz = (valsize + 1) & ~1u;
    unsigned ss = 2 + keysize + vz;
    unsigned bytes = cap * ss, i;

    if (!m)
        return 0;
    m->refcount = 1;
    m->kind = KP_MAP_KIND;
    m->count = 0;
    m->cap = (u16)cap;
    m->slotsize = (u16)ss;
    m->keysize = (u16)keysize;
    m->valsize = (u16)vz;
    m->keykind = (u16)keykind;
    m->slots = kp_halloc(bytes);
    if (!m->slots)
        return 0;
    for (i = 0; i < cap; i++)
        SLOT_STATE(m, i) = ST_EMPTY;
    return m;
}

/* Find key's slot.  Returns the slot index of a match (found set 1), or the
 * first free slot to claim (found 0); -1 only when the table is full of used
 * and tombstone slots, which the load-factor grow prevents. */
static long
kp_map_find(struct kpmap *m, long long ikey, void *skey, int *found)
{
    unsigned mask = m->cap - 1u;
    unsigned h = m->keykind == KP_MK_STR ? kp_hash_str(skey) : kp_hash_int(ikey);
    unsigned i, probe;
    long first_free = -1;

    *found = 0;
    for (probe = 0; probe < m->cap; probe++) {
        i = (h + probe) & mask;
        if (SLOT_STATE(m, i) == ST_EMPTY) {
            if (first_free < 0)
                first_free = (long)i;
            return first_free;          /* key absent; claim the first free slot */
        }
        if (SLOT_STATE(m, i) == ST_TOMB) {
            if (first_free < 0)
                first_free = (long)i;
            continue;
        }
        if (m->keykind == KP_MK_STR ? kp_key_eq_str(m, i, skey)
                                    : kp_key_eq_int(m, i, ikey)) {
            *found = 1;
            return (long)i;
        }
    }
    return first_free;
}

static void
kp_map_grow(struct kpmap *m)
{
    unsigned oldcap = m->cap, i;
    char *olds = m->slots;
    unsigned newcap = oldcap ? oldcap * 2u : 8u;

    m->slots = kp_halloc(newcap * m->slotsize);
    if (!m->slots) {                    /* out of arena: keep the old table */
        m->slots = olds;
        return;
    }
    m->cap = (u16)newcap;
    m->count = 0;
    for (i = 0; i < newcap; i++)
        SLOT_STATE(m, i) = ST_EMPTY;
    for (i = 0; i < oldcap; i++) {
        char *os = olds + i * m->slotsize;
        if (*(u16 *)os != ST_USED)
            continue;
        long long ik = 0;
        void *sk = 0;
        long j;
        int fnd;
        if (m->keykind == KP_MK_STR)
            sk = *(void **)(os + 2);
        else
            ik = *(long long *)(os + 2);
        j = kp_map_find(m, ik, sk, &fnd);
        SLOT_STATE(m, (unsigned)j) = ST_USED;
        kp_bcopy(SLOT_KEY(m, (unsigned)j), os + 2, m->keysize);
        kp_bcopy(SLOT_VAL(m, (unsigned)j), os + 2 + m->keysize, m->valsize);
        m->count++;
    }
    kp_hfree(olds);
}

extern void kp_abort(void);

/* Ensure key is present (inserting a zero-filled slot if absent), creating the
 * map when nil, and return the owned map handle, the kp_arr_setlen discipline:
 * the front end stores it back over the designator and then calls kp_map_get for
 * the value slot.  A fresh string key is retained into the slot. */
static void *
kp_map_reserve_impl(void *m, long long ikey, void *skey, int keykind,
                    unsigned valsize)
{
    struct kpmap *d = m;
    long i;
    int found;

    if (!d) {
        d = kp_map_make((unsigned)keykind,
                        keykind == (int)KP_MK_STR ? 2u : 8u, valsize, 8u);
        if (!d)
            return 0;
    } else if (d->count * 4u >= d->cap * 3u) {
        kp_map_grow(d);
    }
    i = kp_map_find(d, ikey, skey, &found);
    if (!found) {
        SLOT_STATE(d, (unsigned)i) = ST_USED;
        if (keykind == (int)KP_MK_STR) {
            kp_retain(skey);
            *(void **)SLOT_KEY(d, (unsigned)i) = skey;
        } else {
            *(long long *)SLOT_KEY(d, (unsigned)i) = ikey;
        }
        kp_bzero(SLOT_VAL(d, (unsigned)i), d->valsize);
        d->count++;
    }
    if (m && d == m && d->refcount != KP_STR_STICKY)
        d->refcount++;              /* same id returned: retain for the caller */
    return d;
}

/* The value-slot address for a present key; an absent key is a runtime fault
 * (a read of m[k] with k not in m), as on the hosted tier. */
static void *
kp_map_get_impl(void *m, long long ikey, void *skey)
{
    struct kpmap *d = m;
    long i;
    int found;

    if (!d)
        kp_abort();
    i = kp_map_find(d, ikey, skey, &found);
    if (!found)
        kp_abort();
    return SLOT_VAL(d, (unsigned)i);
}

static int
kp_map_has_impl(void *m, long long ikey, void *skey)
{
    struct kpmap *d = m;
    long i;
    int found;

    if (!d)
        return 0;
    i = kp_map_find(d, ikey, skey, &found);
    return found;
}

/* Remove key, returning the owned map handle stored back by the caller. */
static void *
kp_map_del_impl(void *m, long long ikey, void *skey)
{
    struct kpmap *d = m;
    long i;
    int found;

    if (!d)
        return 0;
    i = kp_map_find(d, ikey, skey, &found);
    if (found) {
        if (d->keykind == KP_MK_STR)
            kp_release(*(void **)SLOT_KEY(d, (unsigned)i));
        SLOT_STATE(d, (unsigned)i) = ST_TOMB;
        d->count--;
    }
    if (d->refcount != KP_STR_STICKY)
        d->refcount++;              /* same id returned, stored back by the caller */
    return d;
}

/* The string-keyed (kp_map_*) and integer-keyed (kp_imap_*) entry points the
 * front end calls.  A string key is a handle; an integer key crosses as a full
 * int64 (the lowering widens it).  len and clone are shared across key kinds. */
void *kp_map_reserve(void *m, void *key, int elemsize, void *layout)
{ (void)layout; return kp_map_reserve_impl(m, 0, key, (int)KP_MK_STR, (unsigned)elemsize); }

void *kp_imap_reserve(void *m, long long key, int elemsize, void *layout)
{ (void)layout; return kp_map_reserve_impl(m, key, 0, (int)KP_MK_INT, (unsigned)elemsize); }

void *kp_map_get(void *m, void *key)   { return kp_map_get_impl(m, 0, key); }
void *kp_imap_get(void *m, long long key) { return kp_map_get_impl(m, key, 0); }

int kp_map_has(void *m, void *key)   { return kp_map_has_impl(m, 0, key); }
int kp_imap_has(void *m, long long key) { return kp_map_has_impl(m, key, 0); }

void *kp_map_del(void *m, void *key)   { return kp_map_del_impl(m, 0, key); }
void *kp_imap_del(void *m, long long key) { return kp_map_del_impl(m, key, 0); }

long
kp_map_len(void *m)
{
    struct kpmap *d = m;

    return d ? (long)d->count : 0;
}

void *
kp_map_clone(void *m)
{
    struct kpmap *d = m, *c;
    unsigned i;

    if (!d)
        return 0;
    c = kp_map_make(d->keykind, d->keysize, d->valsize, d->cap);
    if (!c)
        return 0;
    for (i = 0; i < d->cap; i++) {
        if (SLOT_STATE(d, i) != ST_USED)
            continue;
        SLOT_STATE(c, i) = ST_USED;
        kp_bcopy(SLOT_KEY(c, i), SLOT_KEY(d, i), d->slotsize - 2);  /* key + value */
        if (d->keykind == KP_MK_STR)
            kp_retain(*(void **)SLOT_KEY(c, i));
        c->count++;
    }
    return c;
}

/* ---- coroutines ----
 *
 * A coroutine (`process`) is a managed object whose private stack is an arena
 * block. The context switch is runtime/co_switch_tms9995.S, which saves the
 * callee-saved workspace registers on one stack and loads them from another;
 * this file seeds a fresh coroutine's stack so the first switch lands in the
 * trampoline. resume and yield are a bare save-switch-restore of the running
 * coroutine pointer, with no guard page and every trap fatal (the compact
 * tier's accepted trade). The transfer value is a Kobold integer, 32-bit, so
 * it crosses as a C long (int is 16-bit here). The no-argument body ABI matches
 * what the backend emits for a parameterless `start`; seeded arguments are a
 * later tier. */

#define KP_CORO_KIND 5u
#define CO_STACK_BYTES 256u         /* caller-overridable default, carved from the arena */

enum { CO_SUSPENDED = 0, CO_RUNNING = 1, CO_DONE = 2 };

/* co_switch reads and writes one 2-byte saved stack pointer at offset 0. */
struct co_ctx {
    void *sp;
};
extern void co_switch(struct co_ctx *from, struct co_ctx *to);

struct kpcoro {
    u16            refcount;
    u16            kind;            /* KP_CORO_KIND */
    struct co_ctx  ctx;             /* saved sp while suspended */
    struct co_ctx *resumer;         /* where to switch back on yield or completion */
    void          *stack;           /* the private stack block (owned) */
    long           xfer;            /* value carried across a switch, both ways */
    void          *entry;           /* body code address */
    u16            state;
    u16            cancelling;
};

/* The running coroutine, or 0 on the main stack. Single thread. */
static struct kpcoro *co_current;

/* The first thing a fresh coroutine runs: call the body, mark it done, and
 * switch back to the resumer. It never returns. */
static void
co_trampoline(void)
{
    struct kpcoro *co = co_current;

    ((void (*)(void))co->entry)();
    co->state = CO_DONE;
    co_switch(&co->ctx, co->resumer);
}

void *
kp_co_new_g(void *entry, void *argsp, int nargs)
{
    struct kpcoro *co = kp_halloc(sizeof(struct kpcoro));
    unsigned char *top;
    void **blk;
    int i;

    (void)argsp;
    (void)nargs;                    /* seeded arguments: a later tier */
    co->refcount = 1;
    co->kind = KP_CORO_KIND;
    co->resumer = 0;
    co->xfer = 0;
    co->entry = entry;
    co->state = CO_SUSPENDED;
    co->cancelling = 0;

    co->stack = kp_halloc(CO_STACK_BYTES);
    top = (unsigned char *)co->stack + CO_STACK_BYTES;
    top = (unsigned char *)((unsigned)top & ~1u);   /* word align */

    /* Seed the eight-word block co_switch restores: R3..R9 then R11 at offset
     * 14. Zero the callee-saved set and point the return link at the trampoline,
     * so the first switch returns straight into it with sp just above the block. */
    top -= 16;
    blk = (void **)top;
    for (i = 0; i < 7; i++)
        blk[i] = 0;
    blk[7] = (void *)co_trampoline;
    co->ctx.sp = top;
    return co;
}

long
kp_co_resume_g(void *handle, long value)
{
    struct kpcoro *co = handle;
    struct co_ctx resumer;
    struct kpcoro *prev;

    if (!co || co->kind != KP_CORO_KIND || co->state != CO_SUSPENDED)
        kp_abort();                 /* resumed a running, completed, or nil process */
    co->xfer = value;
    co->resumer = &resumer;
    co->state = CO_RUNNING;

    prev = co_current;
    co_current = co;
    co_switch(&resumer, &co->ctx);  /* returns on yield or completion */
    co_current = prev;

    return co->xfer;
}

long
kp_co_yield_g(long value)
{
    struct kpcoro *co = co_current;

    if (!co)
        kp_abort();                 /* yield with no process current */
    if (co->cancelling)
        return 0;
    co->xfer = value;
    co->state = CO_SUSPENDED;
    co_switch(&co->ctx, co->resumer);   /* back to the resumer */
    co->state = CO_RUNNING;             /* resumed; xfer holds the new value */
    return co->xfer;
}

int
kp_co_cancelling_g(void)
{
    return co_current ? (int)co_current->cancelling : 0;
}

/* ---- reference counting ---- */

void
kp_retain(void *s)
{
    struct kpstr *d = s;

    if (d && d->refcount != KP_STR_STICKY)
        d->refcount++;
}

void
kp_release(void *s)
{
    struct kpstr *d = s;

    if (!d || d->refcount == KP_STR_STICKY)
        return;                 /* nil or a static literal: nothing to free */
    if (--d->refcount == 0) {
        if (d->kind == KP_ARR_KIND) {
            struct kparr *ad = (struct kparr *)d;
            if (ad->base)
                kp_hfree(ad->base);         /* the storage block, then the descriptor */
        } else if (d->kind == KP_MAP_KIND) {
            struct kpmap *md = (struct kpmap *)d;
            unsigned i;
            if (md->keykind == KP_MK_STR)    /* drop the retained string keys */
                for (i = 0; i < md->cap; i++)
                    if (SLOT_STATE(md, i) == ST_USED)
                        kp_release(*(void **)SLOT_KEY(md, i));
            if (md->slots)
                kp_hfree(md->slots);         /* the bucket block, then the descriptor */
        } else if (d->kind == KP_CORO_KIND) {
            struct kpcoro *cd = (struct kpcoro *)d;
            if (cd->stack)
                kp_hfree(cd->stack);         /* the private stack, then the descriptor */
        }
        kp_hfree(d);
    }
}
