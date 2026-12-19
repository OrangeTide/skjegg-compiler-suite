/* rt_wasm.c : the platform layer that lets the Kobold guest-owned object
   runtimes (str_core.c, dynarr.c, map.c) run on the WebAssembly target.

   It is the re-bottoming of rt_host.c for WASM.  The guest heap grows from the
   WASI libc break (__libc_sbrk, synthesized by skj-ld-wasm) in place of the
   native mmap region; the reference counter, the finalizer registry, the weak
   references, and the trap are the same as the hosted JIT and the native AOT
   runtime.  A guest address is a 32-bit WASM linear-memory offset (wasm32 is
   ILP32), which a gheap block address already is, so the identity addressing
   rt_host.c relies on holds here too (RT_PTR(a) == (void *)(uintptr_t)a).

   Coroutines are out of the WASM v1: a coroutine value is a handle-table id
   (co_shim.c), which is not linked here, so the table operators route to a trap
   with a clear message.  A program that creates no coroutine never reaches them;
   the guest's start/bind/yield are rejected at compile time on this target. */

#include "obj.h"

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* The WASI seam skj-ld-wasm synthesizes: the malloc break and the fatal exit. */
extern void *__libc_sbrk(int incr);
extern int write(int fd, const void *buf, int len);
extern void _exit(int code) __attribute__((noreturn));

static void rt_oom(const char *what)
{
    static const char pfx[] = "skj-kp-wasm: runtime: ";
    const char *p;
    size_t n;

    (void)write(2, pfx, (int)(sizeof pfx - 1));
    for (p = what, n = 0; p[n]; n++)
        ;
    (void)write(2, what, (int)n);
    (void)write(2, "\n", 1);
    _exit(70);
}

/****************************************************************
 * The guest heap
 *
 * The allocator itself is gheap_core.h, shared with rt_host.c and the
 * freestanding rt_free.c; only the memory source differs.  On WASM the source is
 * the one contiguous break __libc_sbrk owns.  __libc_sbrk already returns the old
 * break (or (void *)-1 on failure) and grows linear memory with memory.grow, so
 * it is the GH_SBRK contract directly; the one addition is to round the first
 * break up to GH_ALIGN so every block payload stays 16-aligned (the native
 * mmap region is page-aligned, so rt_host.c needs no such step).
 ****************************************************************/

static int gh_aligned;

static uint8_t *
gh_sbrk(long incr)
{
    void *p;

    if (!gh_aligned) {
        uintptr_t cur = (uintptr_t)__libc_sbrk(0);
        uintptr_t pad = (0u - cur) & 15u;       /* bytes to the next 16 boundary */
        if (pad)
            (void)__libc_sbrk((int)pad);
        gh_aligned = 1;
    }
    p = __libc_sbrk((int)incr);
    return (uint8_t *)p;                         /* already (uint8_t *)-1 on failure */
}

#define GH_SBRK(incr) gh_sbrk((long)(incr))
#include "gheap_core.h"

/* The guest-address wrappers rt_glue.h declares: on wasm32 a guest address is
   already pointer width, so the conversion is the identity it is on every
   target, and exhaustion becomes exit 70. */
kp_gptr gheap_alloc(uint32_t nbytes)
{
    void *p = gh_alloc(nbytes);

    if (p == NULL && nbytes != 0)
        rt_oom("guest heap exhausted");
    return (kp_gptr)(uintptr_t)p;
}

void gheap_free(kp_gptr addr)
{
    gh_free((void *)(uintptr_t)addr);
}

kp_gptr gheap_realloc(kp_gptr addr, uint32_t nbytes)
{
    void *p = gh_realloc((void *)(uintptr_t)addr, nbytes);

    if (p == NULL && nbytes != 0)
        rt_oom("guest heap exhausted");
    return (kp_gptr)(uintptr_t)p;
}

uint32_t kp_gheap_live(void)
{
    return gh_live();
}

/****************************************************************
 * Reference counting and finalizers
 ****************************************************************/

static void (*g_final[KP_OBJ_NKINDS])(kp_gptr addr);

void rt_register_final(uint32_t kind, void (*fn)(kp_gptr addr))
{
    if (kind < KP_OBJ_NKINDS)
        g_final[kind] = fn;
}

/* A coroutine value is a handle-table id (co_shim.c), which the WASM v1 does not
   link.  These keep the archive self-contained: a value with the table low bit
   set never arises in a coroutine-free program, so reaching one is a fault. */
void co_table_retain(kp_gptr id)                    { (void)id; rt_oom("coroutines are not supported on the WASM target"); }
void co_table_release(kp_gptr id)                   { (void)id; rt_oom("coroutines are not supported on the WASM target"); }
uint32_t co_table_generation(kp_gptr id)            { (void)id; rt_oom("coroutines are not supported on the WASM target"); return 0; }
kp_gptr co_table_weak_get(kp_gptr id, uint32_t gen) { (void)id; (void)gen; rt_oom("coroutines are not supported on the WASM target"); return 0; }

void kp_retain(kp_gptr v)
{
    struct kp_obj_hdr *h;

    if (v == 0)
        return;
    if (KP_VAL_IS_TABLE(v)) {
        co_table_retain(v);
        return;
    }
    h = (struct kp_obj_hdr *)(uintptr_t)v;
    if (h->refcount > 0 && h->refcount != KP_RC_STATIC)
        h->refcount++;
}

void kp_release(kp_gptr v)
{
    struct kp_obj_hdr *h;
    void (*fin)(kp_gptr);

    if (v == 0)
        return;
    if (KP_VAL_IS_TABLE(v)) {
        co_table_release(v);
        return;
    }
    h = (struct kp_obj_hdr *)(uintptr_t)v;
    if (h->refcount == 0 || h->refcount == KP_RC_STATIC)
        return;
    if (--h->refcount > 0)
        return;
    fin = (h->kind < KP_OBJ_NKINDS) ? g_final[h->kind] : NULL;
    if (fin)
        fin(v);                 /* the reclaimer frees the block and any storage it owns */
}

/****************************************************************
 * Weak references (same packing as rt_host.c)
 ****************************************************************/

#if SKJ_LP64
#define WEAK_GEN_SHIFT 32
#define WEAK_ID_MASK   0xFFFFFFFFu
#else
#define WEAK_GEN_SHIFT 16
#define WEAK_ID_MASK   0xFFFFu
#endif

kp_gptr kp_weak_set(kp_gptr id)
{
    uint32_t gen;

    if (id == 0 || !KP_VAL_IS_TABLE(id))
        return id;
    gen = co_table_generation(id);
    return (kp_gptr)(id & WEAK_ID_MASK)
         | ((kp_gptr)gen << WEAK_GEN_SHIFT);
}

kp_gptr kp_weak_get(kp_gptr weakval)
{
    kp_gptr id;
    uint32_t gen;

    if (weakval == 0)
        return 0;
    id = weakval & WEAK_ID_MASK;
    gen = (uint32_t)(weakval >> WEAK_GEN_SHIFT);
    if (!KP_VAL_IS_TABLE(id))
        return 0;
    return co_table_weak_get(id, gen);
}

/****************************************************************
 * Misc primitives rt_glue.h routes through the platform
 ****************************************************************/

int rt_memcmp(const void *a, const void *b, size_t n)
{
    return memcmp(a, b, (size_t)n);
}

void rt_trap(uint32_t kind)
{
    (void)kind;
    rt_oom("runtime trap (index out of bounds)");
}
