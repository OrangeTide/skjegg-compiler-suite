/* soften_f80.c : rewrite 80-bit extended (IR_F80) operations into software
   helper calls, for every target without hardware x87.
 *
 * x86-64 emits native x87 for the f80 ops, so its backend handles them
 * directly.  Every other target runs this pass between lowering and register
 * allocation: it turns each f80 operation into an ordinary call into the
 * software library (runtime/f80.c), so no backend needs f80-specific code and
 * no backend's register allocator ever sees an f80 temp.
 *
 * The model is memory-resident.  Each f80 temp is given a 16-byte local slot;
 * an operation passes the ADDRESSES of its operand and result slots to a helper
 * (void __skj_f80_add(out, a, b), and so on), so every call is a plain
 * pointer-argument call the existing marshaller already handles.  A comparison
 * returns an int, a narrowing conversion returns a double/float, and a widening
 * conversion takes one.  Loads, stores and the local/field forms become a
 * 16-byte copy through __skj_f80_copy.
 *
 * f80 function parameters and returns are rejected in the front end on these
 * targets (cc.h CC_F80_RET / reject_ldouble_arg), so they never reach here; the
 * pass only sees value operations.
 */

#include "ir.h"
#include "target.h"

#include <stdlib.h>

/* A pointer argument / value is the target's pointer width. */
#if SKJ_LP64
#  define PTR_ARG  IR_ARG64
#  define PTR_ADL  IR_ADL64
#else
#  define PTR_ARG  IR_ARG
#  define PTR_ADL  IR_ADL
#endif

/* The rebuild appends to fn via ir_emit (which links onto fn->tail); the old
   list is detached first so the function is reconstructed in order. */

static int
add_slot(struct ir_func *fn, int size, int align)
{
    int n = fn->nslots, i;
    int *ns = arena_alloc(fn->arena, (n + 1) * sizeof(int));
    int *na = arena_alloc(fn->arena, (n + 1) * sizeof(int));

    for (i = 0; i < n; i++) {
        ns[i] = fn->slot_size ? fn->slot_size[i] : 4;
        na[i] = fn->slot_align ? fn->slot_align[i] : 0;
    }
    ns[n] = size;
    na[n] = align;
    fn->slot_size = ns;
    fn->slot_align = na;
    fn->nslots = n + 1;
    return n;
}

/* Materialize the address of local slot `slot` into a fresh temp. */
static int
slot_addr(struct ir_func *fn, int slot)
{
    struct ir_insn *i = ir_emit(fn, PTR_ADL);
    i->dst = ir_new_temp(fn);
    i->slot = slot;
    return i->dst;
}

/* Re-link an existing (non-f80) instruction onto the function being rebuilt. */
static void
keep(struct ir_func *fn, struct ir_insn *in)
{
    in->next = NULL;
    if (!fn->head)
        fn->head = in;
    else
        fn->tail->next = in;
    fn->tail = in;
}

/* Emit a pointer argument. */
static void
arg_ptr(struct ir_func *fn, int ptr, int idx)
{
    struct ir_insn *i = ir_emit(fn, PTR_ARG);
    i->a = ptr;
    i->imm = idx;
}

/* Emit a void call to `sym` with nargs already-emitted arguments. */
static void
call_void(struct ir_func *fn, const char *sym, int nargs)
{
    struct ir_insn *i = ir_emit(fn, IR_CALL);
    i->sym = arena_strdup(fn->arena, sym);
    i->nargs = nargs;
    i->call_void = 1;
}

/* Emit an int-returning call; returns the result temp. */
static int
call_int(struct ir_func *fn, const char *sym, int nargs)
{
    struct ir_insn *i = ir_emit(fn, IR_CALL);
    i->sym = arena_strdup(fn->arena, sym);
    i->nargs = nargs;
    i->dst = ir_new_temp(fn);
    return i->dst;
}

/* A 16-byte copy from address `src` to address `dst` via the runtime helper. */
static void
copy_f80(struct ir_func *fn, int dst, int src)
{
    arg_ptr(fn, dst, 0);
    arg_ptr(fn, src, 1);
    call_void(fn, "__skj_f80_copy", 2);
}

/* op names for the four binary ops, indexed to match IR_FADD..IR_FDIV order. */
static const char *
binop_sym(int op)
{
    switch (op) {
    case IR_FADD: return "__skj_f80_add";
    case IR_FSUB: return "__skj_f80_sub";
    case IR_FMUL: return "__skj_f80_mul";
    case IR_FDIV: return "__skj_f80_div";
    default:      return NULL;
    }
}

/* Is `in` an f80 operation this pass must rewrite? */
static int
is_f80_op(struct ir_insn *in)
{
    switch (in->op) {
    case IR_F64TOF80: case IR_F80TOF64:
    case IR_F32TOF80: case IR_F80TOF32:
        return 1;
    case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV:
    case IR_FNEG: case IR_FABS:
    case IR_FCMPEQ: case IR_FCMPLT: case IR_FCMPLE:
    case IR_FLD: case IR_FSD: case IR_FLDL: case IR_FSTL:
    case IR_ITOF: case IR_FTOI:
        return in->imm == FWIDTH_F80;
    default:
        return 0;
    }
}

void
ir_soften_f80(struct ir_func *fn)
{
    unsigned char *f80;
    int *tslot;
    int ntemps = fn->ntemps;
    int t, any = 0;
    struct ir_insn *old, *in, *next;

    if (ntemps == 0)
        return;

    f80 = calloc((size_t)ntemps, 1);
    ir_classify_f80(fn, f80);
    for (t = 0; t < ntemps; t++)
        if (f80[t]) { any = 1; break; }
    if (!any) {
        free(f80);
        return;
    }

    /* one 16-byte slot per f80 temp (sized to match long double's ABI slot) */
    tslot = malloc((size_t)ntemps * sizeof(int));
    for (t = 0; t < ntemps; t++)
        tslot[t] = f80[t] ? add_slot(fn, 16, 16) : -1;

    /* detach the body and rebuild it */
    old = fn->head;
    fn->head = fn->tail = NULL;

    for (in = old; in; in = next) {
        next = in->next;
        in->next = NULL;

        if (!is_f80_op(in)) {
            keep(fn, in);
            continue;
        }

        switch (in->op) {
        case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV: {
            int pd = slot_addr(fn, tslot[in->dst]);
            int pa = slot_addr(fn, tslot[in->a]);
            int pb = slot_addr(fn, tslot[in->b]);
            arg_ptr(fn, pd, 0);
            arg_ptr(fn, pa, 1);
            arg_ptr(fn, pb, 2);
            call_void(fn, binop_sym(in->op), 3);
            break;
        }
        case IR_FNEG: case IR_FABS: {
            int pd = slot_addr(fn, tslot[in->dst]);
            int pa = slot_addr(fn, tslot[in->a]);
            arg_ptr(fn, pd, 0);
            arg_ptr(fn, pa, 1);
            call_void(fn, in->op == IR_FNEG ? "__skj_f80_neg"
                                            : "__skj_f80_abs", 2);
            break;
        }
        case IR_FCMPEQ: case IR_FCMPLT: case IR_FCMPLE: {
            int pa = slot_addr(fn, tslot[in->a]);
            int pb = slot_addr(fn, tslot[in->b]);
            int cmp, zero, cmpop;
            struct ir_insn *z, *c;
            arg_ptr(fn, pa, 0);
            arg_ptr(fn, pb, 1);
            cmp = call_int(fn, "__skj_f80_cmp", 2);
            /* the helper returns -1/0/1 (2 = unordered); the boolean is the
               sign/zero relation of that result against 0 */
            z = ir_emit(fn, IR_LIC);
            z->dst = ir_new_temp(fn);
            z->imm = 0;
            zero = z->dst;
            cmpop = in->op == IR_FCMPEQ ? IR_CMPEQ
                  : in->op == IR_FCMPLT ? IR_CMPLTS : IR_CMPLES;
            c = ir_emit(fn, cmpop);
            c->dst = in->dst;
            c->a = cmp;
            c->b = zero;
            break;
        }
        case IR_FLD: {          /* dst slot <- [address in a] */
            int pd = slot_addr(fn, tslot[in->dst]);
            copy_f80(fn, pd, in->a);
            break;
        }
        case IR_FSD: {          /* [address in a] <- value slot b */
            int pb = slot_addr(fn, tslot[in->b]);
            copy_f80(fn, in->a, pb);
            break;
        }
        case IR_FLDL: {         /* dst slot <- local slot */
            int pd = slot_addr(fn, tslot[in->dst]);
            int ps = slot_addr(fn, in->slot);
            copy_f80(fn, pd, ps);
            break;
        }
        case IR_FSTL: {         /* local slot <- value slot a */
            int ps = slot_addr(fn, in->slot);
            int pa = slot_addr(fn, tslot[in->a]);
            copy_f80(fn, ps, pa);
            break;
        }
        case IR_ITOF: {         /* dst f80 <- int a (signed 32-bit) */
            int pd = slot_addr(fn, tslot[in->dst]);
            struct ir_insn *ag;
            arg_ptr(fn, pd, 0);
            ag = ir_emit(fn, IR_ARG);
            ag->a = in->a;
            ag->imm = 1;
            call_void(fn, "__skj_i32_to_f80", 2);
            break;
        }
        case IR_FTOI: {         /* dst int <- f80 a (truncate toward zero) */
            int pa = slot_addr(fn, tslot[in->a]);
            struct ir_insn *c;
            arg_ptr(fn, pa, 0);
            c = ir_emit(fn, IR_CALL);          /* result straight into dst */
            c->sym = arena_strdup(fn->arena, "__skj_f80_to_i32");
            c->nargs = 1;
            c->dst = in->dst;
            break;
        }
        case IR_F64TOF80: case IR_F32TOF80: {
            int src = in->a;
            int pd;
            struct ir_insn *fa;
            /* Widen a single to double first (lossless: every F32 value is
               exact in F64), then go through the one f64 helper.  That keeps a
               single-precision float out of the C argument ABI, where the O32
               MIPS convention passes a float following a pointer in a GP
               register that skj's uniform 8-byte float slot would miss. */
            if (in->op == IR_F32TOF80) {
                struct ir_insn *w = ir_emit(fn, IR_F32TOF64);
                w->dst = ir_new_temp(fn);
                w->a = in->a;
                w->imm = 0;
                src = w->dst;
            }
            pd = slot_addr(fn, tslot[in->dst]);
            arg_ptr(fn, pd, 0);
            fa = ir_emit(fn, IR_FARG);
            fa->a = src;
            fa->imm = 0;                       /* always a double now */
            call_void(fn, "__skj_f64_to_f80", 2);
            break;
        }
        case IR_F80TOF64: case IR_F80TOF32: {
            int pa = slot_addr(fn, tslot[in->a]);
            int f32 = in->op == IR_F80TOF32;
            struct ir_insn *c;
            arg_ptr(fn, pa, 0);
            c = ir_emit(fn, IR_FCALL);         /* f64/f32 result into dst */
            c->sym = arena_strdup(fn->arena,
                                  f32 ? "__skj_f80_to_f32" : "__skj_f80_to_f64");
            c->nargs = 1;
            c->imm = f32 ? FWIDTH_F32 : 0;
            c->dst = in->dst;
            break;
        }
        default:
            keep(fn, in);
            break;
        }
    }

    free(tslot);
    free(f80);
}
