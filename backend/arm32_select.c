/* arm32_select.c : the ARMv7-A (ILP32 EABI, hard-float) instruction selector
   (see arm32_select.h).

   Lifted from backend/rv_select.c: the register model, frame geometry, ILP32
   parameter classification and call marshalling, prologue/epilogue, and the
   per-opcode switch, all re-expressed against the backend/arm32_mc.h sink.  The
   ILP32 width shape (register-pair i64, 4-byte words, a double moved through
   integer registers as two words) is shared with RISC-V RV32; the instruction
   text is ARM.

   The convention is skjegg's own ILP32 convention (r0-r3 in order, a two-word
   argument in the next two registers low word first, splitting
   low-word-in-register when only one is left, a double crossing through memory
   as two words, results in r0/r1).  Floats are computed in VFP but passed and
   returned through the integer registers, the same soft-float-ABI shape the
   RISC-V backend uses, so the two agree register-for-register at a call. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ir.h"
#include "arm32_mc.h"
#include "arm32_select.h"
#include "wideops.h"

/* Callee-saved integer registers saved in the prologue: the allocatable
   r4..r8, which is also INT_NUM_REGS in regalloc_arm32.c. */
#define NSAVED 5

/*
 * Allocator index -> ARM hardware register number.  Indices 0-1 are the scratch
 * slots (r9, r10, used as T0/T1 for spill reloads); indices 2-6 are the
 * allocatable callee-saved integer registers r4..r8, matching FIRST_REG=2,
 * NUM_REGS=5 in regalloc_arm32.c.  r11 is the frame pointer, r12 (ip) is the
 * sink's scratch, r0-r3 are argument/return/temporary.
 */
static const int reg[] = {
    9, 10,                      /* r9, r10 (scratch: T0, T1) */
    4, 5, 6, 7, 8,              /* r4..r8 (allocatable) */
};

/*
 * Float allocator index -> VFP D-register NUMBER.  Indices 0-1 are scratch
 * (d0, d1); indices 2-9 are the allocatable callee-saved d8..d15, matching
 * FP_FIRST_REG=2, FP_NUM_REGS=8 in regalloc_arm32.c.  The sink picks the S-view
 * (s = 2*D) for a single-precision op; a value's single/double form is the
 * instruction suffix.
 */
static const int freg[] = {
    0, 1,                       /* d0, d1 (scratch) */
    8, 9, 10, 11, 12, 13, 14, 15, /* d8..d15 (allocatable) */
};

/* allocatable float index range in freg[] (d8..d15) */
#define FP_ALLOC_FIRST 2
#define FP_ALLOC_LAST  9

/* Named hardware registers the selector and glue use directly. */
#define RA   14     /* lr, the link register */
#define SP   13
#define FP   11     /* r11, the frame pointer */
#define T0   9      /* r9  (spill-reload scratch 0) */
#define T1   10     /* r10 (spill-reload scratch 1) */
#define T2   2      /* r2  (overflow/div scratch; caller-saved, free mid-op) */
#define T6   3      /* r3  (overflow scratch) */
#define A0   0
#define A1   1

static const int argreg[] = { 0, 1, 2, 3 };
#define NARGREG 4

/* Per-temp width classification for the function being emitted: g_is_i64[t] is 1
   when temp t is an i64 (register pair), else it is an i32 (single register) or a
   float.  The temp readers consult this so a width-crossing access, where the IR
   reads a temp at a different width than it was defined (the coroutine seed path
   does: it stores an i32 into an 8-byte slot with ST64 and loads it back with
   LD64 then passes it with a plain i32 ARG), picks the right register.  On x86 and
   AArch64 this never arises because i32 and i64 share a register.  Set over each
   function in a32_select_func and cleared after. */
static const int *g_is_i64;
static int t_is_i64(int t) { return g_is_i64 && t >= 0 && g_is_i64[t]; }

/* Per-temp float storage format (1 = f32/single, 0 = f64).  The C front end keeps
   `float` as f32 in registers while Kobold keeps every float as f64, so a single
   value crossing a call is converted only when the temp's format differs from the
   f32 wire width.  Set per function in a32_select_func (see ir_classify_f32). */
static const unsigned char *g_f32;
static int src_is_f32(int t) { return g_f32 && t >= 0 && g_f32[t]; }

/* Divide-by-zero trap policy for this function (A32_TRAP_*).  Set per function in
   a32_select_func.  A32_TRAP_GUARDED makes a 32-bit div/mod guard its divisor and
   call kp_trap_div_zero, since RV32 divide does not fault by hardware. */
static int g_trap_policy;

/****************************************************************
 * The RISC-V ILP32 calling convention (pure computation, ported verbatim)
 ****************************************************************/

/* Where one argument or parameter lives. */
struct a32_ploc {
    int words;      /* 1 or 2 (a larger aggregate rides the stack whole) */
    int ireg;       /* first a-register index, -1 if none */
    int nreg;       /* registers used: 0, 1 (split low word), or words */
    int soff;       /* byte offset of the stack part within the block */
};

/*
 * Assign homes to a sequence of arguments given their widths in words.
 * Returns the size of the outgoing stack block.  Both the caller and the
 * callee run this over the same sequence, which is what makes the two
 * sides agree.
 *
 * first_vararg, when >= 0, is the index of the first unnamed argument of a
 * variadic call.  From there on every argument is placed on the stack
 * (registers are treated as exhausted), which is skjegg's self-consistent
 * variadic convention: unnamed arguments ride the stack so the callee's
 * va_list can walk them contiguously with no register save area.  A fixed
 * (named) argument assignment passes -1, the plain psABI placement.
 */
/*
 * atomic, when non-NULL, marks each 2-word item: 1 for an atomic 64-bit scalar
 * (i64 or double), which the stack path 8-aligns and the va_list walker expects
 * 8-aligned, and 0 for a struct, whose two words the caller emits as separate
 * one-word arguments.  A struct that lands wholly on the stack must therefore be
 * placed as two contiguous words, not 8-aligned, so the callee's per-parameter
 * view matches the caller's per-word stream.  NULL means every 2-word item is
 * atomic, which is the caller side's view (its only 2-word items are i64/double).
 */
static int
a32_abi_assign(const int *words, int n, struct a32_ploc *loc, int first_vararg,
               const int *atomic)
{
    int ix = 0, soff = 0, k;

    for (k = 0; k < n; k++) {
        int w = words[k];
        int atom = atomic ? atomic[k] : 1;

        if (first_vararg >= 0 && k >= first_vararg)
            ix = NARGREG;       /* unnamed args: stack only */

        loc[k].words = w;
        loc[k].ireg = -1;
        loc[k].nreg = 0;
        loc[k].soff = 0;

        if (w == 1) {
            if (ix < NARGREG) {
                loc[k].ireg = ix++;
                loc[k].nreg = 1;
            } else {
                loc[k].soff = soff;
                soff += 4;
            }
        } else if (w == 2) {
            if (ix + 1 < NARGREG) {
                loc[k].ireg = ix;
                loc[k].nreg = 2;
                ix += 2;
            } else if (ix < NARGREG) {
                /* split: the low word takes the last register, the high
                   word opens the stack block */
                loc[k].ireg = ix;
                loc[k].nreg = 1;
                ix = NARGREG;
                loc[k].soff = soff;
                soff += 4;
            } else {
                /* wholly on the stack: 8-align an atomic 64-bit scalar; place a
                   struct's two words contiguously to match the caller's stream */
                if (atom)
                    soff = (soff + 7) & ~7;
                loc[k].soff = soff;
                soff += 8;
            }
        } else {
            /* an aggregate wider than two words: stack, 8-aligned */
            ix = NARGREG;
            soff = (soff + 7) & ~7;
            loc[k].soff = soff;
            soff += w * 4;
        }
    }
    return soff;
}

/* Width in words of parameter `slot`, from its slot size. */
static int
a32_param_words(struct ir_func *fn, int slot)
{
    int sz = (fn->slot_size[slot] + 3) & ~3;

    /* A single-precision float is one ABI word even though its local slot is
       widened to 8 bytes; the caller passes it in one integer register, so
       the callee must count it the same way (see param_fw). */
    if (fn->param_fw && fn->param_fw[slot])
        return 1;
    return sz / 4 < 1 ? 1 : sz / 4;
}

/*
 * Whether parameter `slot` is an atomic 64-bit scalar for ABI placement: a
 * two-word item that must stay together and 8-align on the stack.  An i64 or a
 * double scalar is atomic (param_neb == 1 with a two-word slot); a by-value
 * struct is not (param_neb counts its words, and the caller streams those words
 * as separate one-word arguments).
 */
static int
a32_param_atomic(struct ir_func *fn, int slot)
{
    if (fn->param_neb && fn->param_neb[slot] > 1)
        return 0;                       /* a multi-word struct */
    return 1;
}

/*
 * Home of parameter `slot` on the callee side, plus the byte offset of its
 * home slot in the frame when it arrives in registers.
 */
static void
a32_param(struct ir_func *fn, int slot, struct a32_ploc *out, int *home)
{
    struct a32_ploc loc[64];
    int words[64] = { 0 };
    int atomic[64] = { 0 };
    int n = fn->nparams;
    int i, h = 0;

    if (n > 64)
        n = 64;
    for (i = 0; i < n; i++) {
        words[i] = a32_param_words(fn, i);
        atomic[i] = a32_param_atomic(fn, i);
    }
    a32_abi_assign(words, n, loc, -1, atomic);

    for (i = 0; i < n; i++) {
        int sz = words[i] * 4;
        if (loc[i].nreg == 0)
            continue;
        if (sz % 8 == 0)
            h = (h + 7) & ~7;
        h += sz;
        if (i == slot) {
            *out = loc[i];
            *home = -h;
            return;
        }
    }
    *out = loc[slot < n ? slot : 0];
    *home = 0;
}

/* Bytes reserved below s0 for register-parameter homes. */
static int
param_home(struct ir_func *fn)
{
    struct a32_ploc p;
    int i, h = 0, home;

    for (i = 0; i < fn->nparams; i++) {
        a32_param(fn, i, &p, &home);
        if (p.nreg == 0)
            continue;
        if (-home > h)
            h = -home;
    }
    return (h + 7) & ~7;
}

static int
frame_reserve(struct ir_func *fn)
{
    return param_home(fn);
}

/****************************************************************
 * Frame layout helpers (pure computation, ported verbatim)
 ****************************************************************/

static int
slot_bytes(struct ir_func *fn, int i)
{
    return (fn->slot_size[i] + 3) & ~3;
}

static int
locals_size(struct ir_func *fn)
{
    int i, x;

    x = 0;
    for (i = fn->nparams; i < fn->nslots; i++) {
        int sz = slot_bytes(fn, i);
        if (sz % 8 == 0)
            x = (x + 7) & ~7;
        x += sz;
    }
    return (x + 7) & ~7;
}

static int
slot_offset(struct ir_func *fn, int slot)
{
    int i, off;

    if (slot < fn->nparams) {
        struct a32_ploc p;
        int home;

        a32_param(fn, slot, &p, &home);
        if (p.nreg > 0)
            return home;
        return 8 + p.soff;
    }
    off = 0;
    for (i = fn->nparams; i <= slot; i++) {
        int sz = slot_bytes(fn, i);
        if (sz % 8 == 0)
            off = (off + 7) & ~7;
        off += sz;
    }
    return -frame_reserve(fn) - off;
}

static int
frame_size(struct ir_func *fn)
{
    return frame_reserve(fn) + locals_size(fn) + fn->nfspills * 8
           + fn->nspills * 4
           + fn->ni64spills * 8;
}

static int
fspill_byte_offset(struct ir_func *fn, int temp)
{
    return -frame_reserve(fn) - locals_size(fn) - (fn->temp_spill[temp] + 8);
}

static int
spill_byte_offset(struct ir_func *fn, int temp)
{
    return -frame_reserve(fn) - locals_size(fn) - fn->nfspills * 8
           - (fn->temp_spill[temp] + 4);
}

static int
i64spill_byte_offset(struct ir_func *fn, int temp)
{
    return -frame_reserve(fn) - locals_size(fn) - fn->nfspills * 8
           - fn->nspills * 4
           - (fn->temp_spill[temp] + 8);
}

/****************************************************************
 * Float temp -> register materialisation (returns hardware register numbers)
 ****************************************************************/

static int
frs_w(struct a32_mc *m, struct ir_func *fn, int t, int scratch, int f32)
{
    int r = fn->temp_reg[t];

    if (r >= 0)
        return freg[r];
    if (f32)
        a32_mc_flw(m, freg[scratch], FP, fspill_byte_offset(fn, t));
    else
        a32_mc_fld(m, freg[scratch], FP, fspill_byte_offset(fn, t));
    return freg[scratch];
}

static int
frd_w(struct ir_func *fn, int t, int scratch)
{
    int r = fn->temp_reg[t];

    return r >= 0 ? freg[r] : freg[scratch];
}

static void
fwd_f(struct a32_mc *m, struct ir_func *fn, int t, int r, int f32)
{
    if (fn->temp_reg[t] >= 0)
        return;
    if (f32)
        a32_mc_fsw(m, r, FP, fspill_byte_offset(fn, t));
    else
        a32_mc_fsd(m, r, FP, fspill_byte_offset(fn, t));
}

/****************************************************************
 * Integer temp -> register materialisation
 ****************************************************************/

static int i64_rs_lo(struct a32_mc *m, struct ir_func *fn, int t, int scratch);

/* Read temp t as an i32 (single register), the storage an i32-classed temp uses. */
static int
rs_i32(struct a32_mc *m, struct ir_func *fn, int t, int scratch)
{
    int r = fn->temp_reg[t];

    if (r >= 0)
        return reg[r];
    a32_mc_lw(m, reg[scratch], FP, spill_byte_offset(fn, t));
    return reg[scratch];
}

/* Read temp t as an i32 value.  An i64 temp is narrowed to its low word, which is
   where an i32 consumer (a plain ARG, an i32 op) expects the value. */
static int
rs(struct a32_mc *m, struct ir_func *fn, int t, int scratch)
{
    if (t_is_i64(t))
        return i64_rs_lo(m, fn, t, scratch);
    return rs_i32(m, fn, t, scratch);
}

static int
rd(struct ir_func *fn, int t, int scratch)
{
    int r = fn->temp_reg[t];

    return r >= 0 ? reg[r] : reg[scratch];
}

static void
wd(struct a32_mc *m, struct ir_func *fn, int t, int r)
{
    if (fn->temp_reg[t] >= 0)
        return;
    a32_mc_sw(m, r, FP, spill_byte_offset(fn, t));
}

/****************************************************************
 * I64 register-pair helpers
 ****************************************************************/

/* A pair index maps to two reg[] indices taken from the top of the allocatable
   integer range (INT_FIRST_REG=2 .. INT_FIRST_REG+INT_NUM_REGS-1=6 = r4..r8):
   pair 0 -> (5,6) = (r7,r8), pair 1 -> (3,4) = (r5,r6).  lo is the lower reg
   number (low word), hi the higher (high word).  Mirrors regalloc_arm32.c. */
static int i64_lo_idx(int pair) { return 5 - 2 * pair; }
static int i64_hi_idx(int pair) { return 6 - 2 * pair; }

static int
i64_rs_lo(struct a32_mc *m, struct ir_func *fn, int t, int scratch)
{
    int pair;
    /* An i32-classed temp read as an i64 (the coroutine seed store) supplies its
       single register as the low word. */
    if (!t_is_i64(t))
        return rs_i32(m, fn, t, scratch);
    pair = fn->temp_reg[t];
    if (pair >= 0)
        return reg[i64_lo_idx(pair)];
    a32_mc_lw(m, reg[scratch], FP, i64spill_byte_offset(fn, t));
    return reg[scratch];
}

static int
i64_rs_hi(struct a32_mc *m, struct ir_func *fn, int t, int scratch)
{
    int pair;
    /* The high word of an i32-classed temp read as an i64 is its sign extension. */
    if (!t_is_i64(t)) {
        int lo = rs_i32(m, fn, t, scratch);
        a32_mc_srai(m, reg[scratch], lo, 31);
        return reg[scratch];
    }
    pair = fn->temp_reg[t];
    if (pair >= 0)
        return reg[i64_hi_idx(pair)];
    a32_mc_lw(m, reg[scratch], FP, i64spill_byte_offset(fn, t) + 4);
    return reg[scratch];
}

static int
i64_rd_lo(struct ir_func *fn, int t, int scratch)
{
    int pair = fn->temp_reg[t];
    if (pair >= 0)
        return reg[i64_lo_idx(pair)];
    return reg[scratch];
}

static int
i64_rd_hi(struct ir_func *fn, int t, int scratch)
{
    int pair = fn->temp_reg[t];
    if (pair >= 0)
        return reg[i64_hi_idx(pair)];
    return reg[scratch];
}

static void
i64_wd_lo(struct a32_mc *m, struct ir_func *fn, int t, int r)
{
    if (fn->temp_reg[t] >= 0)
        return;
    a32_mc_sw(m, r, FP, i64spill_byte_offset(fn, t));
}

static void
i64_wd_hi(struct a32_mc *m, struct ir_func *fn, int t, int r)
{
    if (fn->temp_reg[t] >= 0)
        return;
    a32_mc_sw(m, r, FP, i64spill_byte_offset(fn, t) + 4);
}

/****************************************************************
 * Binary / unary / compare / load / store helpers
 ****************************************************************/

typedef void (*rrr_fn)(struct a32_mc *, int, int, int);
typedef void (*rr_fn)(struct a32_mc *, int, int);
typedef void (*ldst_fn)(struct a32_mc *, int, int, int);
typedef void (*frrr_fn)(struct a32_mc *, int, int, int, int);
typedef void (*frr_fn)(struct a32_mc *, int, int, int);

static void
emit_binop(struct a32_mc *m, struct ir_func *fn, struct ir_insn *i, rrr_fn op)
{
    int sa = rs(m, fn, i->a, 0);
    int sb = rs(m, fn, i->b, 1);
    int sd = rd(fn, i->dst, 0);
    op(m, sd, sa, sb);
    wd(m, fn, i->dst, sd);
}

/* 32-bit integer divide/remainder.  RV32 does not fault on a zero divisor (it
   returns -1 for div, the dividend for rem), so under A32_TRAP_GUARDED (Kobold)
   a zero divisor is tested and kp_trap_div_zero is called before the divide.
   The call sits on the divisor-is-zero path, which never returns, so it does
   not matter that it may clobber sa/sb: the divide is reached only on the
   fall-through where the divisor is nonzero and the operands are still live.
   For a signed op a second guard catches INT_MIN / -1 (and its modulo), whose
   mathematical result is unrepresentable: RV32 returns INT_MIN silently, so
   Kobold traps OVERFLOW instead.  T2 is named scratch outside the allocator's
   pool (as emit_overflow uses it), so the compares never disturb sa/sb/sd. */
static void
emit_div(struct a32_mc *m, struct ir_func *fn, struct ir_insn *i, rrr_fn op,
         int is_signed)
{
    int sa = rs(m, fn, i->a, 0);
    int sb = rs(m, fn, i->b, 1);
    int sd = rd(fn, i->dst, 0);
    if (g_trap_policy == A32_TRAP_GUARDED) {
        int ok = a32_mc_new_label(m);
        a32_mc_bnez(m, sb, ok);           /* divisor nonzero: skip the trap */
        a32_mc_call(m, "kp_trap_div_zero");
        a32_mc_label(m, ok);
        if (is_signed) {
            int ok2 = a32_mc_new_label(m);
            a32_mc_li(m, T2, -1);
            a32_mc_bne(m, sb, T2, ok2);   /* divisor != -1: cannot overflow */
            a32_mc_li(m, T2, -2147483647L - 1);   /* INT_MIN */
            a32_mc_bne(m, sa, T2, ok2);   /* dividend != INT_MIN: no overflow */
            a32_mc_call(m, "kp_trap_overflow");
            a32_mc_label(m, ok2);
        }
    }
    op(m, sd, sa, sb);
    wd(m, fn, i->dst, sd);
}

/* Overflow-checked 32-bit signed arithmetic (IR_ADDO/SUBO/MULO).  RV32 has no
   hardware overflow flag, so the result's validity is tested directly and a
   failure calls kp_trap_overflow.  For add/sub the sign bits decide it; for
   multiply the signed high half (mulh) must be the sign extension of the low
   half.  T2 and T6 are named scratch outside the allocator's register pool, so
   the source registers (sa, sb) are only ever read and the result (sd) is
   written last, which stays correct even when sd aliases sa or sb. */
static int il(struct a32_mc *m, int *lbl, int n);   /* defined below */

static void
emit_overflow(struct a32_mc *m, struct ir_func *fn, struct ir_insn *i, int *lbl)
{
    int sa = rs(m, fn, i->a, 0);
    int sb = rs(m, fn, i->b, 1);
    int sd = rd(fn, i->dst, 0);
    int flag;

    if (i->op == IR_MULO) {
        a32_mc_mulh(m, T2, sa, sb);       /* signed high 32 of the product */
        a32_mc_mul(m, sd, sa, sb);        /* low 32 = the result (sa, sb last read) */
        a32_mc_srai(m, T6, sd, 31);       /* the sign extension the high must equal */
        a32_mc_xor(m, T2, T2, T6);        /* 0 when they agree (no overflow) */
        flag = T2;
    } else if (i->op == IR_ADDO) {
        a32_mc_add(m, T2, sa, sb);        /* sum (scratch) */
        a32_mc_xor(m, T6, sa, T2);        /* a ^ sum */
        a32_mc_xor(m, T2, sb, T2);        /* b ^ sum */
        a32_mc_and(m, T6, T6, T2);        /* sign set iff the sum overflowed */
        a32_mc_srai(m, T6, T6, 31);       /* -1 on overflow, 0 otherwise */
        a32_mc_add(m, sd, sa, sb);        /* the result (sa, sb last read) */
        flag = T6;
    } else { /* IR_SUBO */
        a32_mc_sub(m, T2, sa, sb);        /* difference (scratch) */
        a32_mc_xor(m, T6, sa, sb);        /* a ^ b */
        a32_mc_xor(m, T2, sa, T2);        /* a ^ diff */
        a32_mc_and(m, T6, T6, T2);        /* sign set iff the subtraction overflowed */
        a32_mc_srai(m, T6, T6, 31);
        a32_mc_sub(m, sd, sa, sb);        /* the result (sa, sb last read) */
        flag = T6;
    }

    if (i->label >= 0) {
        /* explicit per-site trap target (a front end's cold trap
           trampoline): branch there on overflow. */
        a32_mc_bnez(m, flag, il(m, lbl, i->label));
    } else {
        /* label-less (Kobold): call the runtime overflow handler. */
        int ok = a32_mc_new_label(m);
        a32_mc_beqz(m, flag, ok);         /* no overflow: skip the trap */
        a32_mc_call(m, "kp_trap_overflow");
        a32_mc_label(m, ok);
    }
    wd(m, fn, i->dst, sd);
}

static void
emit_unop(struct a32_mc *m, struct ir_func *fn, struct ir_insn *i, rr_fn op)
{
    int sa = rs(m, fn, i->a, 0);
    int sd = rd(fn, i->dst, 0);
    op(m, sd, sa);
    wd(m, fn, i->dst, sd);
}

static void
emit_cmp(struct a32_mc *m, struct ir_func *fn, struct ir_insn *i, int op)
{
    int sa = rs(m, fn, i->a, 0);
    int sb = rs(m, fn, i->b, 1);
    int sd = rd(fn, i->dst, 0);

    switch (op) {
    case IR_CMPEQ:
        a32_mc_xor(m, sd, sa, sb);
        a32_mc_seqz(m, sd, sd);
        break;
    case IR_CMPNE:
        a32_mc_xor(m, sd, sa, sb);
        a32_mc_snez(m, sd, sd);
        break;
    case IR_CMPLTS:
        a32_mc_slt(m, sd, sa, sb);
        break;
    case IR_CMPLES:
        a32_mc_slt(m, sd, sb, sa);
        a32_mc_xori(m, sd, sd, 1);
        break;
    case IR_CMPGTS:
        a32_mc_slt(m, sd, sb, sa);
        break;
    case IR_CMPGES:
        a32_mc_slt(m, sd, sa, sb);
        a32_mc_xori(m, sd, sd, 1);
        break;
    case IR_CMPLTU:
        a32_mc_sltu(m, sd, sa, sb);
        break;
    case IR_CMPLEU:
        a32_mc_sltu(m, sd, sb, sa);
        a32_mc_xori(m, sd, sd, 1);
        break;
    case IR_CMPGTU:
        a32_mc_sltu(m, sd, sb, sa);
        break;
    case IR_CMPGEU:
        a32_mc_sltu(m, sd, sa, sb);
        a32_mc_xori(m, sd, sd, 1);
        break;
    }

    wd(m, fn, i->dst, sd);
}

static void
emit_fbinop(struct a32_mc *m, struct ir_func *fn, struct ir_insn *i, frrr_fn op)
{
    int f32 = i->imm == FWIDTH_F32;
    int sa = frs_w(m, fn, i->a, 0, f32);
    int sb = frs_w(m, fn, i->b, 1, f32);
    int sd = frd_w(fn, i->dst, 0);
    op(m, f32, sd, sa, sb);
    fwd_f(m, fn, i->dst, sd, f32);
}

static void
emit_funop(struct a32_mc *m, struct ir_func *fn, struct ir_insn *i, frr_fn op)
{
    int f32 = i->imm == FWIDTH_F32;
    int sa = frs_w(m, fn, i->a, 0, f32);
    int sd = frd_w(fn, i->dst, 0);
    op(m, f32, sd, sa);
    fwd_f(m, fn, i->dst, sd, f32);
}

static void
emit_load(struct a32_mc *m, struct ir_func *fn, struct ir_insn *i, ldst_fn op)
{
    int sa = rs(m, fn, i->a, 0);
    int sd = rd(fn, i->dst, 0);
    op(m, sd, sa, 0);
    wd(m, fn, i->dst, sd);
}

static void
emit_store(struct a32_mc *m, struct ir_func *fn, struct ir_insn *i, ldst_fn op)
{
    int sa = rs(m, fn, i->a, 0);
    int sb = rs(m, fn, i->b, 1);
    op(m, sb, sa, 0);
}

/****************************************************************
 * Call/argument bookkeeping and used-float discovery
 ****************************************************************/

#define RET_INT   0
#define RET_I64   1
#define RET_FLOAT 2
#define RET_FAIL  3     /* failable call: value in a0, error in a1 -> error slot */

#define A32_MAX_ARGS 32

static int arg_temps[A32_MAX_ARGS];
static int arg_is_i64[A32_MAX_ARGS];
static int arg_is_float[A32_MAX_ARGS];
static int arg_fw[A32_MAX_ARGS];   /* per-arg float width: 1 = F32, 0 = F64 */
static int arg_vararg[A32_MAX_ARGS]; /* 1 = unnamed arg of a variadic call */
static int narg;

static int used_fregs[12];
static int n_used_fregs;

static void
compute_used_fregs(struct ir_func *fn)
{
    struct ir_insn *i;
    int seen[14] = {0};
    int r;

    n_used_fregs = 0;
    for (i = fn->head; i; i = i->next) {
        if (ir_op_is_float_def(i->op) && i->dst >= 0 &&
            i->dst < fn->ntemps) {
            r = fn->temp_reg[i->dst];
            if (r >= FP_ALLOC_FIRST && r <= FP_ALLOC_LAST)
                seen[r] = 1;
        }
    }
    for (r = FP_ALLOC_FIRST; r <= FP_ALLOC_LAST; r++)
        if (seen[r])
            used_fregs[n_used_fregs++] = r;
}

/****************************************************************
 * Prologue / epilogue
 ****************************************************************/

/* The caller-saved registers an interrupt handler must preserve for the
   interrupted context (t0-t6 and a0-a7; ra and the s-registers are already
   saved by the standard frame).  Saved in an SP-relative block that wraps the
   standard frame, so the frame's FP-relative geometry is untouched. */
static const int a32_isr[] = {
    5, 6, 7, 28, 29, 30, 31,            /* t0-t6 */
    10, 11, 12, 13, 14, 15, 16, 17,     /* a0-a7 */
};
#define A32_NISR ((int)(sizeof a32_isr / sizeof a32_isr[0]))
#define A32_ISR_BYTES ((A32_NISR * 4 + 15) & ~15)

static void
emit_prologue(struct a32_mc *m, struct ir_func *fn)
{
    int frame = frame_size(fn);
    int fsaved = n_used_fregs * 8;
    int base = NSAVED * 4 + fsaved + frame;
    int total = (8 + base + 15) & ~15;
    int pad = total - (8 + base);
    int k;

    if (fn->is_interrupt) {
        a32_mc_addbig(m, SP, SP, -A32_ISR_BYTES);
        for (k = 0; k < A32_NISR; k++)
            a32_mc_sw(m, a32_isr[k], SP, k * 4);
    }
    a32_mc_addbig(m, SP, SP, -total);
    a32_mc_sw(m, RA, SP, total - 4);
    a32_mc_sw(m, FP, SP, total - 8);
    a32_mc_addbig(m, FP, SP, total - 8);
    for (k = 0; k < NSAVED; k++)
        a32_mc_sw(m, reg[k + 2], SP, pad + k * 4);
    for (k = 0; k < n_used_fregs; k++)
        a32_mc_fsd(m, freg[used_fregs[k]], SP, pad + NSAVED * 4 + k * 8);

    /* Spill the register parameters into their homes. */
    for (k = 0; k < fn->nparams; k++) {
        struct a32_ploc p;
        int home;

        a32_param(fn, k, &p, &home);
        if (p.nreg == 0)
            continue;
        a32_mc_sw(m, argreg[p.ireg], FP, home);
        if (p.nreg == 2)
            a32_mc_sw(m, argreg[p.ireg + 1], FP, home + 4);
        else if (p.words == 2) {
            a32_mc_lw(m, T0, FP, 8 + p.soff);
            a32_mc_sw(m, T0, FP, home + 4);
        }
    }
}

static void
emit_epilogue_no_ret(struct a32_mc *m, struct ir_func *fn)
{
    int frame = frame_size(fn);
    int fsaved = n_used_fregs * 8;
    int int_base = -(NSAVED * 4 + fsaved + frame);
    int fp_base = -(fsaved + frame);
    int k;

    for (k = 0; k < NSAVED; k++)
        a32_mc_lw(m, reg[k + 2], FP, int_base + k * 4);
    for (k = 0; k < n_used_fregs; k++)
        a32_mc_fld(m, freg[used_fregs[k]], FP, fp_base + k * 8);
    a32_mc_lw(m, RA, FP, 4);
    a32_mc_lw(m, T0, FP, 0);
    a32_mc_addi(m, SP, FP, 8);
    a32_mc_mv(m, FP, T0);
}

static void
emit_epilogue(struct a32_mc *m, struct ir_func *fn)
{
    emit_epilogue_no_ret(m, fn);
    if (fn->is_interrupt) {
        int k;
        /* SP is back at the ISR save block; restore the caller-saved registers
           (after no_ret, which used t0 as scratch) and return with MRET. */
        for (k = 0; k < A32_NISR; k++)
            a32_mc_lw(m, a32_isr[k], SP, k * 4);
        a32_mc_addbig(m, SP, SP, A32_ISR_BYTES);
        /* MRET (0x30200073); the in-tree assembler has no mnemonic for it */
        a32_mc_asm(m, "\t.word 0x30200073\t# mret");
        return;
    }
    a32_mc_ret(m);
}

/****************************************************************
 * Call marshalling
 ****************************************************************/

static void
emit_call_flush(struct a32_mc *m, struct ir_func *fn, struct ir_insn *i,
                int indirect, int retkind)
{
    struct a32_ploc loc[A32_MAX_ARGS];
    int words[A32_MAX_ARGS] = { 0 };
    int k, push_bytes, stack_bytes, stage, need_stage, first_vararg = -1;

    for (k = 0; k < narg; k++) {
        if (arg_is_i64[k])
            words[k] = 2;
        else if (arg_is_float[k])
            words[k] = arg_fw[k] ? 1 : 2;
        else
            words[k] = 1;
        if (first_vararg < 0 && arg_vararg[k])
            first_vararg = k;
    }
    stack_bytes = a32_abi_assign(words, narg, loc, first_vararg, NULL);

    need_stage = (retkind == RET_FLOAT && i->imm != FWIDTH_F32);
    for (k = 0; k < narg; k++)
        if (arg_is_float[k] && !arg_fw[k])
            need_stage = 1;

    stage = (stack_bytes + 7) & ~7;
    push_bytes = stage + (need_stage ? 8 : 0);
    push_bytes = (push_bytes + 15) & ~15;
    if (need_stage && push_bytes < stage + 8)
        push_bytes = stage + 16;

    if (push_bytes > 0)
        a32_mc_addbig(m, SP, SP, -push_bytes);

    for (k = 0; k < narg; k++) {
        struct a32_ploc *p = &loc[k];

        if (arg_is_float[k] && !arg_fw[k]) {
            /* double: park it, then move the halves as words */
            int sa = frs_w(m, fn, arg_temps[k], 0, 0);
            a32_mc_fsd(m, sa, SP, stage);
            if (p->nreg >= 1)
                a32_mc_lw(m, argreg[p->ireg], SP, stage);
            else {
                a32_mc_lw(m, T0, SP, stage);
                a32_mc_sw(m, T0, SP, p->soff);
            }
            if (p->nreg == 2)
                a32_mc_lw(m, argreg[p->ireg + 1], SP, stage + 4);
            else {
                a32_mc_lw(m, T0, SP, stage + 4);
                a32_mc_sw(m, T0, SP, p->soff + (p->nreg == 1 ? 0 : 4));
            }
        } else if (arg_is_float[k]) {
            /* single: move the f32 bits into an integer register.  An f64-format
               temp (Kobold) narrows to f32 (ft1) first; an already-f32 temp (C)
               supplies its bits directly. */
            int sbits;
            if (src_is_f32(arg_temps[k])) {
                sbits = frs_w(m, fn, arg_temps[k], 0, 1);
            } else {
                int sa = frs_w(m, fn, arg_temps[k], 0, 0);
                a32_mc_fcvt_s_d(m, 1, sa);
                sbits = 1;
            }
            if (p->nreg == 1) {
                a32_mc_fmv_x_w(m, argreg[p->ireg], sbits);
            } else {
                a32_mc_fmv_x_w(m, T0, sbits);
                a32_mc_sw(m, T0, SP, p->soff);
            }
        } else if (arg_is_i64[k]) {
            int lo = i64_rs_lo(m, fn, arg_temps[k], 0);
            if (p->nreg >= 1)
                a32_mc_mv(m, argreg[p->ireg], lo);
            else
                a32_mc_sw(m, lo, SP, p->soff);
            {
                int hi = i64_rs_hi(m, fn, arg_temps[k], 0);
                if (p->nreg == 2)
                    a32_mc_mv(m, argreg[p->ireg + 1], hi);
                else
                    a32_mc_sw(m, hi, SP, p->soff + (p->nreg == 1 ? 0 : 4));
            }
        } else {
            int sa = rs(m, fn, arg_temps[k], 0);
            if (p->nreg == 1)
                a32_mc_mv(m, argreg[p->ireg], sa);
            else
                a32_mc_sw(m, sa, SP, p->soff);
        }
    }

    if (indirect) {
        /* the target is read before the call, and a0-a7 are already loaded, so
           it goes through a scratch register */
        int sa = rs(m, fn, i->a, 0);
        if (sa != T0)
            a32_mc_mv(m, T0, sa);
        a32_mc_jalr(m, T0);
    } else {
        a32_mc_call(m, i->sym);
    }
    narg = 0;

    /* A failable call returns its error in the second integer register (a1),
       which the front end expects spilled to the call's error slot.  The value
       in a0 is then handled as a plain integer result below. */
    if (retkind == RET_FAIL)
        a32_mc_sw(m, A1, FP, slot_offset(fn, i->slot));

    if (i->dst >= 0) {
        if (retkind == RET_I64) {
            int dlo = i64_rd_lo(fn, i->dst, 0);
            int dhi = i64_rd_hi(fn, i->dst, 1);
            if (dlo != A0)
                a32_mc_mv(m, dlo, A0);
            if (dhi != A1)
                a32_mc_mv(m, dhi, A1);
            i64_wd_lo(m, fn, i->dst, dlo);
            i64_wd_hi(m, fn, i->dst, dhi);
        } else if (retkind == RET_FLOAT) {
            int sd = frd_w(fn, i->dst, 0);
            /* a single result arrives as f32 bits in a0.  Widen it to f64 when the
               destination temp holds f64 format (Kobold); keep it f32 when the temp
               stays single (C).  A double arrives as its two words in a0:a1. */
            if (i->imm == FWIDTH_F32) {
                a32_mc_fmv_w_x(m, sd, A0);
                if (!src_is_f32(i->dst)) {
                    a32_mc_fcvt_d_s(m, sd, sd);
                    fwd_f(m, fn, i->dst, sd, 0);
                } else {
                    fwd_f(m, fn, i->dst, sd, 1);
                }
            } else {
                a32_mc_sw(m, A0, SP, stage);
                a32_mc_sw(m, A1, SP, stage + 4);
                a32_mc_fld(m, sd, SP, stage);
                fwd_f(m, fn, i->dst, sd, 0);
            }
        } else {
            int sd = rd(fn, i->dst, 0);
            if (sd != A0)
                a32_mc_mv(m, sd, A0);
            wd(m, fn, i->dst, sd);
        }
    }

    if (push_bytes > 0)
        a32_mc_addbig(m, SP, SP, push_bytes);
}

static void
emit_tailcall_flush(struct a32_mc *m, struct ir_func *fn, struct ir_insn *i,
                    int indirect)
{
    struct a32_ploc loc[A32_MAX_ARGS];
    int words[A32_MAX_ARGS] = { 0 };
    int k, stack_bytes, first_vararg = -1;

    for (k = 0; k < narg; k++) {
        if (arg_is_i64[k])
            words[k] = 2;
        else if (arg_is_float[k])
            words[k] = arg_fw[k] ? 1 : 2;
        else
            words[k] = 1;
        if (first_vararg < 0 && arg_vararg[k])
            first_vararg = k;
    }
    stack_bytes = a32_abi_assign(words, narg, loc, first_vararg, NULL);

    if (stack_bytes > 0) {
        struct ir_insn call = *i;
        call.dst = -1;
        emit_call_flush(m, fn, &call, indirect, RET_INT);
        emit_epilogue(m, fn);
        return;
    }

    for (k = 0; k < narg; k++) {
        struct a32_ploc *p = &loc[k];

        if (arg_is_float[k] && !arg_fw[k]) {
            int sa = frs_w(m, fn, arg_temps[k], 0, 0);
            a32_mc_addi(m, SP, SP, -8);
            a32_mc_fsd(m, sa, SP, 0);
            a32_mc_lw(m, argreg[p->ireg], SP, 0);
            a32_mc_lw(m, argreg[p->ireg + 1], SP, 4);
            a32_mc_addi(m, SP, SP, 8);
        } else if (arg_is_float[k]) {
            int sa = frs_w(m, fn, arg_temps[k], 0, 1);
            a32_mc_fmv_x_w(m, argreg[p->ireg], sa);
        } else if (arg_is_i64[k]) {
            int lo = i64_rs_lo(m, fn, arg_temps[k], 0);
            a32_mc_mv(m, argreg[p->ireg], lo);
            a32_mc_mv(m, argreg[p->ireg + 1], i64_rs_hi(m, fn, arg_temps[k], 0));
        } else {
            int sa = rs(m, fn, arg_temps[k], 0);
            a32_mc_mv(m, argreg[p->ireg], sa);
        }
    }
    if (indirect) {
        int sa = rs(m, fn, i->a, 0);
        a32_mc_mv(m, T2, sa);
    }
    narg = 0;
    emit_epilogue_no_ret(m, fn);
    if (indirect)
        a32_mc_jr(m, T2);
    else
        a32_mc_j_sym(m, i->sym);
}

/****************************************************************
 * Per-instruction selection
 ****************************************************************/

static int
il(struct a32_mc *m, int *lbl, int n)
{
    if (lbl[n] < 0)
        lbl[n] = a32_mc_new_label(m);
    return lbl[n];
}

/* RISC-V ABI register names, indexed by hardware number (x0..x31). */
static const char *a32_abi_name[32] = {
    "zero", "ra", "sp", "gp", "tp", "t0", "t1", "t2",
    "s0", "s1", "a0", "a1", "a2", "a3", "a4", "a5",
    "a6", "a7", "s2", "s3", "s4", "s5", "s6", "s7",
    "s8", "s9", "s10", "s11", "t3", "t4", "t5", "t6",
};

/* name -> hardware number, or -1 (accepts "fp" as an alias for s0). */
static int
a32_reg_num(const char *name)
{
    int h;
    if (strcmp(name, "fp") == 0)
        return 8;
    for (h = 0; h < 32; h++)
        if (strcmp(a32_abi_name[h], name) == 0)
            return h;
    return -1;
}


static int
asm_reg_clobbered(struct ir_asm_info *ai, const char *name)
{
    int k;
    for (k = 0; k < ai->nclobbers; k++)
        if (strcmp(ai->clobbers[k], name) == 0)
            return 1;
    return 0;
}

/* The allocator index (temp_reg value) of hardware register `h`, or -1 if `h`
   is not an allocatable register. */
static int
a32_hw_to_index(int h)
{
    int k;
    for (k = 2; k < (int)(sizeof reg / sizeof reg[0]); k++)
        if (reg[k] == h)
            return k;
    return -1;
}

/* Fill out[] (capacity max) with the allocator indices of the allocatable
   registers any extended asm in fn pins or clobbers, deduplicated. */
int
a32_asm_reserved_regs(struct ir_func *fn, int *out, int max)
{
    struct ir_insn *i;
    int n = 0, k, j;

    for (i = fn->head; i; i = i->next) {
        struct ir_asm_info *ai = i->asm_info;
        if (i->op != IR_ASM || !ai)
            continue;
        for (k = 0; k < ai->noutputs + ai->ninputs; k++) {
            int h, idx;
            if (!ai->ops[k].pin_reg)
                continue;
            h = a32_reg_num(ai->ops[k].pin_reg);
            idx = h < 0 ? -1 : a32_hw_to_index(h);
            if (idx < 0)
                continue;
            for (j = 0; j < n && out[j] != idx; j++)
                ;
            if (j == n && n < max)
                out[n++] = idx;
        }
        for (k = 0; k < ai->nclobbers; k++) {
            int h = a32_reg_num(ai->clobbers[k]);
            int idx = h < 0 ? -1 : a32_hw_to_index(h);
            if (idx < 0)
                continue;
            for (j = 0; j < n && out[j] != idx; j++)
                ;
            if (j == n && n < max)
                out[n++] = idx;
        }
    }
    return n;
}

static int
asm_reg_pinned(struct ir_asm_info *ai, const char *name)
{
    int k, n = ai->noutputs + ai->ninputs;
    for (k = 0; k < n; k++)
        if (ai->ops[k].pin_reg && strcmp(ai->ops[k].pin_reg, name) == 0)
            return 1;
    return 0;
}

/* Extended inline asm.  A generic "r" operand goes in its allocated s-register
 * or a t-register materialised from the spill slot; a pinned operand goes in
 * the named physical register (its value moved in from the operand temp's home
 * and, for an output, back out).  The template's %N are substituted with the
 * register's ABI name and emitted as one text blob through a32_mc_asm; the
 * surrounding loads and stores go through the ordinary sink.  This is the
 * syscall case: a7/a0..a5 are not allocatable, so a pin to them is free. */
static void
emit_asm_ext(struct a32_mc *m, struct ir_func *fn, struct ir_insn *i)
{
    struct ir_asm_info *ai = i->asm_info;
    int n = ai->noutputs + ai->ninputs;
    static const int pool[] = { 5, 6, 7, 28, 29, 30 };  /* t0,t1,t2,t3,t4,t5 */
    int npool = (int)(sizeof pool / sizeof pool[0]);
    int ophw[32];               /* each operand's hardware register number */
    int next = 0, k;
    const char *s;
    char buf[1024];
    size_t bp = 0;

    if (n > 32)
        die("rv: too many asm operands");

    /* 1. name each operand's register */
    for (k = 0; k < n; k++) {
        struct ir_asm_op *op = &ai->ops[k];

        if (t_is_i64(op->temp))
            die("rv: 64-bit asm operand not supported yet");
        if (op->pin_reg) {
            int j, h = a32_reg_num(op->pin_reg);
            if (h < 0)
                die("rv: unknown asm register %s", op->pin_reg);
            /* an allocatable pin is fine: the allocator reserved it (see
               a32_asm_reserved_regs), so no temp lives there across the asm */
            for (j = 0; j < k; j++)
                if (ai->ops[j].pin_reg &&
                    strcmp(ai->ops[j].pin_reg, op->pin_reg) == 0)
                    die("rv: two asm operands pinned to %s", op->pin_reg);
            ophw[k] = h;
        } else if (fn->temp_reg[op->temp] >= 0) {
            ophw[k] = reg[fn->temp_reg[op->temp]];
        } else {
            ophw[k] = -1;       /* a pool reg, assigned next */
        }
    }
    /* 2. hand spilled generic operands a pool register each */
    for (k = 0; k < n; k++) {
        if (ophw[k] >= 0)
            continue;
        while (next < npool && (asm_reg_clobbered(ai, a32_abi_name[pool[next]]) ||
                                asm_reg_pinned(ai, a32_abi_name[pool[next]])))
            next++;
        if (next >= npool)
            die("rv: too many spilled asm operands");
        ophw[k] = pool[next++];
    }

    /* 3. materialise input values into their operand registers.  A memory
       operand's register holds the operand's ADDRESS, loaded even for an
       output. */
    for (k = 0; k < n; k++) {
        struct ir_asm_op *op = &ai->ops[k];
        int home = fn->temp_reg[op->temp];

        if (op->is_output && !op->is_inout && !op->is_mem)
            continue;
        if (op->pin_reg) {
            if (home >= 0)
                a32_mc_mv(m, ophw[k], reg[home]);
            else
                a32_mc_lw(m, ophw[k], FP, spill_byte_offset(fn, op->temp));
        } else if (home < 0) {
            a32_mc_lw(m, ophw[k], FP, spill_byte_offset(fn, op->temp));
        }
    }

    /* 4. build the template with %N substituted, then emit it as one blob */
    for (s = i->sym; *s && bp + 1 < sizeof buf; s++) {
        if (*s != '%') {
            buf[bp++] = *s;
            continue;
        }
        s++;
        if (*s == '%') {
            buf[bp++] = '%';
        } else if (*s >= '0' && *s <= '9') {
            int idx = 0;
            const char *nm;
            while (*s >= '0' && *s <= '9')
                idx = idx * 10 + (*s++ - '0');
            s--;
            if (idx >= n)
                die("rv: asm operand %%%d out of range", idx);
            nm = a32_abi_name[ophw[idx]];
            if (ai->ops[idx].is_mem) {
                /* a memory operand: the register holds the address, so %N is a
                   zero-displacement base reference 0(reg) for a load/store */
                if (bp + 1 < sizeof buf)
                    buf[bp++] = '0';
                if (bp + 1 < sizeof buf)
                    buf[bp++] = '(';
                while (*nm && bp + 1 < sizeof buf)
                    buf[bp++] = *nm++;
                if (bp + 1 < sizeof buf)
                    buf[bp++] = ')';
            } else {
                while (*nm && bp + 1 < sizeof buf)
                    buf[bp++] = *nm++;
            }
        } else {
            buf[bp++] = '%';
            if (bp + 1 < sizeof buf)
                buf[bp++] = *s;
        }
    }
    buf[bp] = '\0';
    a32_mc_asm(m, buf);

    /* 5. store outputs back from their operand registers */
    for (k = 0; k < ai->noutputs; k++) {
        struct ir_asm_op *op = &ai->ops[k];
        int home = fn->temp_reg[op->temp];

        if (op->is_mem)         /* written in place through its address */
            continue;
        if (op->pin_reg) {
            if (home >= 0)
                a32_mc_mv(m, reg[home], ophw[k]);
            else
                a32_mc_sw(m, ophw[k], FP, spill_byte_offset(fn, op->temp));
        } else {
            wd(m, fn, op->temp, ophw[k]);
        }
    }
}

static int
emit_insn(struct a32_mc *m, struct ir_func *fn, struct ir_insn *i, int *lbl,
          char *err, size_t errlen)
{
    switch (i->op) {
    case IR_NOP:
        break;

    case IR_ASM:
        if (i->asm_info) {
            emit_asm_ext(m, fn, i);
            break;
        }
        a32_mc_asm(m, i->sym);
        break;

    case IR_LIC: {
        int sd = rd(fn, i->dst, 0);
        a32_mc_li(m, sd, i->imm);
        wd(m, fn, i->dst, sd);
        break;
    }

    case IR_LEA: {
        int sd = rd(fn, i->dst, 0);
        a32_mc_la(m, sd, i->sym);
        wd(m, fn, i->dst, sd);
        break;
    }

    case IR_LABADDR: {
        int sd = rd(fn, i->dst, 0);
        a32_mc_lea_label(m, sd, il(m, lbl, i->label));
        wd(m, fn, i->dst, sd);
        break;
    }

    case IR_ADL: {
        int sd = rd(fn, i->dst, 0);
        a32_mc_addbig(m, sd, FP, slot_offset(fn, i->slot));
        wd(m, fn, i->dst, sd);
        break;
    }

    case IR_MOV: {
        int sa = rs(m, fn, i->a, 0);
        int sd = rd(fn, i->dst, 0);
        if (sa != sd)
            a32_mc_mv(m, sd, sa);
        wd(m, fn, i->dst, sd);
        break;
    }

    case IR_ADD:  emit_binop(m, fn, i, a32_mc_add);  break;
    case IR_SUB:  emit_binop(m, fn, i, a32_mc_sub);  break;
    case IR_MUL:  emit_binop(m, fn, i, a32_mc_mul);  break;
    case IR_ADDO: case IR_SUBO: case IR_MULO: emit_overflow(m, fn, i, lbl); break;
    case IR_AND:  emit_binop(m, fn, i, a32_mc_and);  break;
    case IR_OR:   emit_binop(m, fn, i, a32_mc_or);   break;
    case IR_XOR:  emit_binop(m, fn, i, a32_mc_xor);  break;
    case IR_SHL:  emit_binop(m, fn, i, a32_mc_sll);  break;
    case IR_SHRS: emit_binop(m, fn, i, a32_mc_sra);  break;
    case IR_SHRU: emit_binop(m, fn, i, a32_mc_srl);  break;
    case IR_DIVS: emit_div(m, fn, i, a32_mc_div,  1); break;
    case IR_DIVU: emit_div(m, fn, i, a32_mc_divu, 0); break;
    case IR_MODS: emit_div(m, fn, i, a32_mc_rem,  1); break;
    case IR_MODU: emit_div(m, fn, i, a32_mc_remu, 0); break;

    case IR_NEG: emit_unop(m, fn, i, a32_mc_neg); break;
    case IR_NOT: emit_unop(m, fn, i, a32_mc_not); break;

    case IR_SEXTB: case IR_ZEXTB:
    case IR_SEXTH: case IR_ZEXTH: {
        /* RV32 has no sub-word register extend, so synthesize it: a signed
           extension is a left shift that drops the high bits then an arithmetic
           right shift that fills them, and a zero extension masks or shifts in
           zeros (0xFFFF exceeds a 12-bit andi, so a logical shift pair). */
        int sa = rs(m, fn, i->a, 0);
        int sd = rd(fn, i->dst, 0);
        switch (i->op) {
        case IR_SEXTB: a32_mc_slli(m, sd, sa, 24); a32_mc_srai(m, sd, sd, 24); break;
        case IR_ZEXTB: a32_mc_andi(m, sd, sa, 0xFF); break;
        case IR_SEXTH: a32_mc_slli(m, sd, sa, 16); a32_mc_srai(m, sd, sd, 16); break;
        case IR_ZEXTH: a32_mc_slli(m, sd, sa, 16); a32_mc_srli(m, sd, sd, 16); break;
        }
        wd(m, fn, i->dst, sd);
        break;
    }

    case IR_LB:  emit_load(m, fn, i, a32_mc_lbu); break;
    case IR_LBS: emit_load(m, fn, i, a32_mc_lb);  break;
    case IR_LH:  emit_load(m, fn, i, a32_mc_lhu); break;
    case IR_LHS: emit_load(m, fn, i, a32_mc_lh);  break;
    case IR_LW:  emit_load(m, fn, i, a32_mc_lw);  break;

    case IR_SB: emit_store(m, fn, i, a32_mc_sb); break;
    case IR_SH: emit_store(m, fn, i, a32_mc_sh); break;
    case IR_SW: emit_store(m, fn, i, a32_mc_sw); break;

    case IR_LDL: {
        int sd = rd(fn, i->dst, 0);
        a32_mc_lw(m, sd, FP, slot_offset(fn, i->slot));
        wd(m, fn, i->dst, sd);
        break;
    }

    case IR_STL: {
        int sa = rs(m, fn, i->a, 0);
        a32_mc_sw(m, sa, FP, slot_offset(fn, i->slot));
        break;
    }

    case IR_ALLOCA: {
        int sa = rs(m, fn, i->a, 0);
        int sd = rd(fn, i->dst, 0);
        if (sa != T0)
            a32_mc_mv(m, T0, sa);
        a32_mc_addi(m, T0, T0, 3);
        a32_mc_andi(m, T0, T0, -4);
        a32_mc_sub(m, SP, SP, T0);
        a32_mc_mv(m, sd, SP);
        wd(m, fn, i->dst, sd);
        break;
    }

    case IR_CMPEQ:
    case IR_CMPNE:
    case IR_CMPLTS: case IR_CMPLES: case IR_CMPGTS: case IR_CMPGES:
    case IR_CMPLTU: case IR_CMPLEU: case IR_CMPGTU: case IR_CMPGEU:
        emit_cmp(m, fn, i, i->op);
        break;

    case IR_JMP:
        a32_mc_j(m, il(m, lbl, i->label));
        break;
    case IR_IJMP: {
        int sa = rs(m, fn, i->a, 0);
        a32_mc_jr(m, sa);
        break;
    }
    case IR_BZ: {
        int sa = rs(m, fn, i->a, 0);
        a32_mc_beqz(m, sa, il(m, lbl, i->label));
        break;
    }
    case IR_BNZ: {
        int sa = rs(m, fn, i->a, 0);
        a32_mc_bnez(m, sa, il(m, lbl, i->label));
        break;
    }
    case IR_LABEL:
        a32_mc_label(m, il(m, lbl, i->label));
        break;

    case IR_ARG:
        if (narg >= A32_MAX_ARGS) {
            snprintf(err, errlen, "a32_select: too many args");
            return -1;
        }
        arg_is_i64[narg] = 0;
        arg_is_float[narg] = 0;
        arg_vararg[narg] = i->vararg;
        arg_temps[narg++] = i->a;
        break;
    case IR_ARG64:
        if (narg >= A32_MAX_ARGS) {
            snprintf(err, errlen, "a32_select: too many args");
            return -1;
        }
        arg_is_i64[narg] = 1;
        arg_is_float[narg] = 0;
        arg_vararg[narg] = i->vararg;
        arg_temps[narg++] = i->a;
        break;
    case IR_CALL:
        emit_call_flush(m, fn, i, 0, RET_INT);
        break;
    case IR_CALLI:
        emit_call_flush(m, fn, i, 1, RET_INT);
        break;
    case IR_CALL2:
        emit_call_flush(m, fn, i, 0, RET_FAIL);
        break;
    case IR_CALLI2:
        emit_call_flush(m, fn, i, 1, RET_FAIL);
        break;
    case IR_CALL_AGG:
    case IR_CALLI_AGG: {
        /* a call returning a <=8-byte struct in a0 (and a1): make the call
           (i->dst is -1, so emit_call_flush leaves a0/a1 untouched), then store
           the returned words into the hidden result slot.  imm bits 0-2 hold
           the word count (every slot integer under ilp32). */
        int rneb = (int)(i->imm & 7);
        int off;
        emit_call_flush(m, fn, i, i->op == IR_CALLI_AGG, RET_INT);
        off = slot_offset(fn, i->slot);
        a32_mc_sw(m, A0, FP, off);
        if (rneb == 2)
            a32_mc_sw(m, A1, FP, off + 4);
        break;
    }
    case IR_TAILCALL:
        emit_tailcall_flush(m, fn, i, 0);
        break;
    case IR_TAILCALLI:
        emit_tailcall_flush(m, fn, i, 1);
        break;

    case IR_RET:
        emit_epilogue(m, fn);
        break;
    case IR_RETV: {
        int sa = rs(m, fn, i->a, 0);
        if (sa != A0)
            a32_mc_mv(m, A0, sa);
        emit_epilogue(m, fn);
        break;
    }
    case IR_RETV2: {
        /* failable return: value in a0, error in a1.  Materialise through
           distinct scratch slots so the second load cannot clobber the first;
           neither reg[] slot is a0/a1, so the moves are independent. */
        int sa = rs(m, fn, i->a, 0);
        int sb = rs(m, fn, i->b, 1);
        if (sa != A0)
            a32_mc_mv(m, A0, sa);
        if (sb != A1)
            a32_mc_mv(m, A1, sb);
        emit_epilogue(m, fn);
        break;
    }
    case IR_RETV_AGG: {
        /* return a <=8-byte struct in a0 (and a1): load each 4-byte word from
           the struct's address (i->a) into the return registers.  Every slot
           is integer under the ilp32 soft-float ABI, so ret_cls is unused.
           The struct address is never a0/a1 (not an allocatable register), so
           loading a0 then a1 cannot clobber the base. */
        int ab = rs(m, fn, i->a, 0);
        int j;
        for (j = 0; j < fn->ret_neb; j++)
            a32_mc_lw(m, argreg[j], ab, 4 * j);
        emit_epilogue(m, fn);
        break;
    }

    case IR_MARK: {
        int sd = rd(fn, i->dst, 0);
        int off = slot_offset(fn, i->slot);
        int reentry = a32_mc_new_label(m);

        a32_mc_sw(m, FP, FP, off);
        a32_mc_sw(m, SP, FP, off + 4);
        a32_mc_lea_label(m, T0, reentry);
        a32_mc_sw(m, T0, FP, off + 8);
        a32_mc_addbig(m, T0, FP, off);
        a32_mc_la(m, T1, "__cont_mark_sp");
        a32_mc_sw(m, T0, T1, 0);
        /* stash the continuation-arena high-water mark (first entry only,
           before the re-entry label) for IR_CONT_UNWIND to restore */
        a32_mc_la(m, T0, "__cont_arena_ptr");
        a32_mc_lw(m, T1, T0, 0);
        a32_mc_sw(m, T1, FP, off + 12);
        a32_mc_li(m, A0, 0);
        a32_mc_label(m, reentry);
        if (sd != A0)
            a32_mc_mv(m, sd, A0);
        wd(m, fn, i->dst, sd);
        break;
    }

    case IR_CAPTURE: {
        int sd = rd(fn, i->dst, 0);
        int k;

        for (k = 0; k < NSAVED; k++) {
            a32_mc_addi(m, SP, SP, -4);
            a32_mc_sw(m, reg[k + 2], SP, 0);
        }
        a32_mc_call(m, "__cont_capture");
        for (k = NSAVED - 1; k >= 0; k--) {
            a32_mc_lw(m, reg[k + 2], SP, 0);
            a32_mc_addi(m, SP, SP, 4);
        }
        if (sd != A0)
            a32_mc_mv(m, sd, A0);
        wd(m, fn, i->dst, sd);
        break;
    }

    case IR_CONT_UNWIND: {
        int off = slot_offset(fn, i->slot);
        a32_mc_lw(m, T0, FP, off + 12);
        a32_mc_la(m, T1, "__cont_arena_ptr");
        a32_mc_sw(m, T0, T1, 0);
        break;
    }

    case IR_RESUME: {
        int sa = rs(m, fn, i->a, 0);
        int sb = rs(m, fn, i->b, 1);

        a32_mc_addi(m, SP, SP, -8);
        a32_mc_sw(m, sa, SP, 0);
        a32_mc_sw(m, sb, SP, 4);
        a32_mc_call(m, "__cont_resume");
        break;
    }

    /* ---- Floating point (IEEE 754, hardware RV32FD + Zfh) ---- */

    case IR_FADD: emit_fbinop(m, fn, i, a32_mc_fadd); break;
    case IR_FSUB: emit_fbinop(m, fn, i, a32_mc_fsub); break;
    case IR_FMUL: emit_fbinop(m, fn, i, a32_mc_fmul); break;
    case IR_FDIV: emit_fbinop(m, fn, i, a32_mc_fdiv); break;
    case IR_FNEG: emit_funop(m, fn, i, a32_mc_fneg); break;
    case IR_FABS: emit_funop(m, fn, i, a32_mc_fabs); break;
    case IR_FSQRT: emit_funop(m, fn, i, a32_mc_fsqrt); break;

    case IR_FCMPEQ: case IR_FCMPLT: case IR_FCMPLE: {
        int f32 = i->imm == FWIDTH_F32;
        int fa = frs_w(m, fn, i->a, 0, f32);
        int fb = frs_w(m, fn, i->b, 1, f32);
        int sd = rd(fn, i->dst, 0);
        if (i->op == IR_FCMPEQ)
            a32_mc_feq(m, f32, sd, fa, fb);
        else if (i->op == IR_FCMPLT)
            a32_mc_flt(m, f32, sd, fa, fb);
        else
            a32_mc_fle(m, f32, sd, fa, fb);
        wd(m, fn, i->dst, sd);
        break;
    }

    case IR_ITOF: {
        int f32 = i->imm == FWIDTH_F32;
        int sa = rs(m, fn, i->a, 0);
        int sd = frd_w(fn, i->dst, 0);
        a32_mc_fcvt_f_w(m, f32, sd, sa);
        fwd_f(m, fn, i->dst, sd, f32);
        break;
    }

    case IR_FTOI: {
        int f32 = i->imm == FWIDTH_F32;
        int sa = frs_w(m, fn, i->a, 0, f32);
        int sd = rd(fn, i->dst, 0);
        a32_mc_fcvt_w_f(m, f32, sd, sa);
        wd(m, fn, i->dst, sd);
        break;
    }

    case IR_FROUND: {       /* float -> i32, round to nearest */
        int f32 = i->imm == FWIDTH_F32;
        int sa = frs_w(m, fn, i->a, 0, f32);
        int sd = rd(fn, i->dst, 0);
        a32_mc_fround(m, f32, sd, sa);
        wd(m, fn, i->dst, sd);
        break;
    }

    case IR_F32TOF64: {
        int sa = frs_w(m, fn, i->a, 0, 1);
        int sd = frd_w(fn, i->dst, 0);
        a32_mc_fcvt_d_s(m, sd, sa);
        fwd_f(m, fn, i->dst, sd, 0);
        break;
    }

    case IR_F64TOF32: {
        int sa = frs_w(m, fn, i->a, 0, 0);
        int sd = frd_w(fn, i->dst, 0);
        a32_mc_fcvt_s_d(m, sd, sa);
        fwd_f(m, fn, i->dst, sd, 1);
        break;
    }

    case IR_FLDL: {
        int f32 = i->imm == FWIDTH_F32;
        int sd = frd_w(fn, i->dst, 0);
        if (f32)
            a32_mc_flw(m, sd, FP, slot_offset(fn, i->slot));
        else
            a32_mc_fld(m, sd, FP, slot_offset(fn, i->slot));
        fwd_f(m, fn, i->dst, sd, f32);
        break;
    }

    case IR_FSTL: {
        int f32 = i->imm == FWIDTH_F32;
        int sa = frs_w(m, fn, i->a, 0, f32);
        if (f32)
            a32_mc_fsw(m, sa, FP, slot_offset(fn, i->slot));
        else
            a32_mc_fsd(m, sa, FP, slot_offset(fn, i->slot));
        break;
    }

    case IR_FLD: {
        int f32 = i->imm == FWIDTH_F32;
        int sa = rs(m, fn, i->a, 0);
        int sd = frd_w(fn, i->dst, 0);
        if (f32)
            a32_mc_flw(m, sd, sa, 0);
        else
            a32_mc_fld(m, sd, sa, 0);
        fwd_f(m, fn, i->dst, sd, f32);
        break;
    }

    case IR_FSD: {
        int f32 = i->imm == FWIDTH_F32;
        int sa = rs(m, fn, i->a, 0);
        int sb = frs_w(m, fn, i->b, 0, f32);
        if (f32)
            a32_mc_fsw(m, sb, sa, 0);
        else
            a32_mc_fsd(m, sb, sa, 0);
        break;
    }

    case IR_FLS: {                                   /* load single -> double */
        int sa = rs(m, fn, i->a, 0);
        int sd = frd_w(fn, i->dst, 0);
        a32_mc_flw(m, 0, sa, 0);                       /* ft0 */
        a32_mc_fcvt_d_s(m, sd, 0);
        fwd_f(m, fn, i->dst, sd, 0);
        break;
    }

    case IR_FSS: {                                   /* double -> single, store */
        int sa = rs(m, fn, i->a, 0);
        int sb = frs_w(m, fn, i->b, 0, 0);
        a32_mc_fcvt_s_d(m, 0, sb);                     /* ft0 */
        a32_mc_fsw(m, 0, sa, 0);
        break;
    }

    case IR_FLH: {                                   /* load half -> double */
        int sa = rs(m, fn, i->a, 0);
        int sd = frd_w(fn, i->dst, 0);
        a32_mc_flh(m, 0, sa, 0);                       /* ft0, Zfh */
        a32_mc_fcvt_d_h(m, sd, 0);
        fwd_f(m, fn, i->dst, sd, 0);
        break;
    }

    case IR_FSH: {                                   /* double -> half, store */
        int sa = rs(m, fn, i->a, 0);
        int sb = frs_w(m, fn, i->b, 0, 0);
        a32_mc_fcvt_h_d(m, 0, sb);                     /* ft0 */
        a32_mc_fsh(m, 0, sa, 0);
        break;
    }

    case IR_FRETV: {
        /* a single result returns its f32 bits in a0: narrowed from an f64-format
           temp (Kobold), or taken directly from an f32 temp (C).  A double returns
           as its two words in a0:a1. */
        if (i->imm == FWIDTH_F32) {
            int sbits;
            if (src_is_f32(i->a)) {
                sbits = frs_w(m, fn, i->a, 0, 1);
            } else {
                int sa = frs_w(m, fn, i->a, 0, 0);
                a32_mc_fcvt_s_d(m, 1, sa);
                sbits = 1;
            }
            a32_mc_fmv_x_w(m, A0, sbits);
        } else {
            int sa = frs_w(m, fn, i->a, 0, 0);
            a32_mc_addi(m, SP, SP, -8);
            a32_mc_fsd(m, sa, SP, 0);
            a32_mc_lw(m, A0, SP, 0);
            a32_mc_lw(m, A1, SP, 4);
            a32_mc_addi(m, SP, SP, 8);
        }
        emit_epilogue(m, fn);
        break;
    }

    case IR_FARG:
        if (narg >= A32_MAX_ARGS) {
            snprintf(err, errlen, "a32_select: too many args");
            return -1;
        }
        arg_is_i64[narg] = 0;
        arg_is_float[narg] = 1;
        arg_fw[narg] = i->imm == FWIDTH_F32;
        arg_vararg[narg] = i->vararg;
        arg_temps[narg++] = i->a;
        break;

    case IR_FCALL:
        emit_call_flush(m, fn, i, 0, RET_FLOAT);
        break;
    case IR_FCALLI:
        emit_call_flush(m, fn, i, 1, RET_FLOAT);
        break;

    /* ---- I64 opcodes ---- */

    case IR_LIC64: {
        uint64_t val = (uint64_t)i->imm;
        int dlo = i64_rd_lo(fn, i->dst, 0);
        int dhi = i64_rd_hi(fn, i->dst, 1);
        a32_mc_li(m, dlo, (int)(uint32_t)val);
        a32_mc_li(m, dhi, (int)(uint32_t)(val >> 32));
        i64_wd_lo(m, fn, i->dst, dlo);
        i64_wd_hi(m, fn, i->dst, dhi);
        break;
    }

    case IR_ADD64: {
        int alo = i64_rs_lo(m, fn, i->a, 0);
        int blo = i64_rs_lo(m, fn, i->b, 1);
        int dlo = i64_rd_lo(fn, i->dst, 0);
        int ahi, dhi, bhi;
        /* The carry rides T2 (r2), not T0: a spilled i64 result makes dlo = the
           scratch reg[0] = T0, so a carry in T0 would clobber the low word. */
        a32_mc_add(m, dlo, alo, blo);
        a32_mc_sltu(m, T2, dlo, blo);
        i64_wd_lo(m, fn, i->dst, dlo);
        ahi = i64_rs_hi(m, fn, i->a, 1);
        dhi = i64_rd_hi(fn, i->dst, 1);
        a32_mc_add(m, dhi, ahi, T2);
        bhi = i64_rs_hi(m, fn, i->b, 0);
        a32_mc_add(m, dhi, dhi, bhi);
        i64_wd_hi(m, fn, i->dst, dhi);
        break;
    }

    case IR_SUB64: {
        int alo = i64_rs_lo(m, fn, i->a, 0);
        int blo = i64_rs_lo(m, fn, i->b, 1);
        int dlo = i64_rd_lo(fn, i->dst, 0);
        int ahi, dhi, bhi;
        /* The borrow rides T2, not T0 (see IR_ADD64). */
        a32_mc_sltu(m, T2, alo, blo);
        a32_mc_sub(m, dlo, alo, blo);
        i64_wd_lo(m, fn, i->dst, dlo);
        ahi = i64_rs_hi(m, fn, i->a, 1);
        dhi = i64_rd_hi(fn, i->dst, 1);
        a32_mc_sub(m, dhi, ahi, T2);
        bhi = i64_rs_hi(m, fn, i->b, 0);
        a32_mc_sub(m, dhi, dhi, bhi);
        i64_wd_hi(m, fn, i->dst, dhi);
        break;
    }

    case IR_MUL64: {
        int alo = i64_rs_lo(m, fn, i->a, 0);
        int blo, dlo, dhi;
        a32_mc_addi(m, SP, SP, -8);
        a32_mc_sw(m, alo, SP, 0);
        a32_mc_sw(m, i64_rs_hi(m, fn, i->a, 0), SP, 4);
        blo = i64_rs_lo(m, fn, i->b, 1);
        a32_mc_addi(m, SP, SP, -8);
        a32_mc_sw(m, blo, SP, 0);
        a32_mc_sw(m, i64_rs_hi(m, fn, i->b, 1), SP, 4);
        a32_mc_call(m, skj_wideop_helper64(i->op));
        a32_mc_addi(m, SP, SP, 16);
        dlo = i64_rd_lo(fn, i->dst, 0);
        dhi = i64_rd_hi(fn, i->dst, 1);
        if (dlo != A0)
            a32_mc_mv(m, dlo, A0);
        if (dhi != A1)
            a32_mc_mv(m, dhi, A1);
        i64_wd_lo(m, fn, i->dst, dlo);
        i64_wd_hi(m, fn, i->dst, dhi);
        break;
    }

    case IR_DIVS64: case IR_DIVU64: case IR_MODS64: case IR_MODU64: {
        /* RV32 has no 64-bit divide; call the register-ABI helper (a and b in the
           a0:a1 and a2:a3 pairs, the result in a0:a1), the same helpers the host
           binds for the JIT.  Sources are callee-saved or scratch, never a0-a3, so
           the argument pairs load without clobbering one another. */
        const char *sym = skj_wideop_helper64(i->op);
        int alo = i64_rs_lo(m, fn, i->a, 0);
        int ahi = i64_rs_hi(m, fn, i->a, 1);
        int blo, bhi, dlo, dhi;
        a32_mc_mv(m, A0, alo);
        a32_mc_mv(m, A1, ahi);
        blo = i64_rs_lo(m, fn, i->b, 0);
        bhi = i64_rs_hi(m, fn, i->b, 1);
        a32_mc_mv(m, argreg[2], blo);     /* a2 */
        a32_mc_mv(m, argreg[3], bhi);     /* a3 */
        a32_mc_call(m, sym);
        dlo = i64_rd_lo(fn, i->dst, 0);
        dhi = i64_rd_hi(fn, i->dst, 1);
        if (dlo != A0)
            a32_mc_mv(m, dlo, A0);
        if (dhi != A1)
            a32_mc_mv(m, dhi, A1);
        i64_wd_lo(m, fn, i->dst, dlo);
        i64_wd_hi(m, fn, i->dst, dhi);
        break;
    }

    case IR_AND64: {
        int alo = i64_rs_lo(m, fn, i->a, 0);
        int blo = i64_rs_lo(m, fn, i->b, 1);
        int dlo = i64_rd_lo(fn, i->dst, 0);
        int ahi, bhi, dhi;
        a32_mc_and(m, dlo, alo, blo);
        i64_wd_lo(m, fn, i->dst, dlo);
        ahi = i64_rs_hi(m, fn, i->a, 0);
        bhi = i64_rs_hi(m, fn, i->b, 1);
        dhi = i64_rd_hi(fn, i->dst, 0);
        a32_mc_and(m, dhi, ahi, bhi);
        i64_wd_hi(m, fn, i->dst, dhi);
        break;
    }

    case IR_OR64: {
        int alo = i64_rs_lo(m, fn, i->a, 0);
        int blo = i64_rs_lo(m, fn, i->b, 1);
        int dlo = i64_rd_lo(fn, i->dst, 0);
        int ahi, bhi, dhi;
        a32_mc_or(m, dlo, alo, blo);
        i64_wd_lo(m, fn, i->dst, dlo);
        ahi = i64_rs_hi(m, fn, i->a, 0);
        bhi = i64_rs_hi(m, fn, i->b, 1);
        dhi = i64_rd_hi(fn, i->dst, 0);
        a32_mc_or(m, dhi, ahi, bhi);
        i64_wd_hi(m, fn, i->dst, dhi);
        break;
    }

    case IR_XOR64: {
        int alo = i64_rs_lo(m, fn, i->a, 0);
        int blo = i64_rs_lo(m, fn, i->b, 1);
        int dlo = i64_rd_lo(fn, i->dst, 0);
        int ahi, bhi, dhi;
        a32_mc_xor(m, dlo, alo, blo);
        i64_wd_lo(m, fn, i->dst, dlo);
        ahi = i64_rs_hi(m, fn, i->a, 0);
        bhi = i64_rs_hi(m, fn, i->b, 1);
        dhi = i64_rd_hi(fn, i->dst, 0);
        a32_mc_xor(m, dhi, ahi, bhi);
        i64_wd_hi(m, fn, i->dst, dhi);
        break;
    }

    case IR_MOV64: {
        /* Register-pair copy (a promoted i64 local on ILP32).  The pair model
           gives a source and destination either the same pair or fully disjoint
           registers, so lo-then-hi with a self-move guard is safe. */
        int alo = i64_rs_lo(m, fn, i->a, 0);
        int dlo = i64_rd_lo(fn, i->dst, 0);
        if (alo != dlo)
            a32_mc_mv(m, dlo, alo);
        i64_wd_lo(m, fn, i->dst, dlo);
        {
            int ahi = i64_rs_hi(m, fn, i->a, 0);
            int dhi = i64_rd_hi(fn, i->dst, 0);
            if (ahi != dhi)
                a32_mc_mv(m, dhi, ahi);
            i64_wd_hi(m, fn, i->dst, dhi);
        }
        break;
    }

    case IR_NEG64: {
        int alo = i64_rs_lo(m, fn, i->a, 0);
        int ahi = i64_rs_hi(m, fn, i->a, 1);
        int dlo = i64_rd_lo(fn, i->dst, 0);
        int dhi = i64_rd_hi(fn, i->dst, 1);
        /* snez into T2 first, before dlo (which may alias alo under spilling)
           is overwritten; the borrow in T2 (r2) survives the two negations. */
        a32_mc_snez(m, T2, alo);
        a32_mc_neg(m, dlo, alo);
        a32_mc_neg(m, dhi, ahi);
        a32_mc_sub(m, dhi, dhi, T2);
        i64_wd_lo(m, fn, i->dst, dlo);
        i64_wd_hi(m, fn, i->dst, dhi);
        break;
    }

    case IR_SHL64: {
        int alo = i64_rs_lo(m, fn, i->a, 0);
        int ahi = i64_rs_hi(m, fn, i->a, 1);
        int sb = rs(m, fn, i->b, 0);
        int dlo, dhi;
        a32_mc_addi(m, SP, SP, -8);
        a32_mc_sw(m, alo, SP, 0);
        a32_mc_sw(m, ahi, SP, 4);
        a32_mc_addi(m, SP, SP, -4);
        a32_mc_sw(m, sb, SP, 0);
        a32_mc_call(m, skj_wideop_helper64(i->op));
        a32_mc_addi(m, SP, SP, 12);
        dlo = i64_rd_lo(fn, i->dst, 0);
        dhi = i64_rd_hi(fn, i->dst, 1);
        if (dlo != A0)
            a32_mc_mv(m, dlo, A0);
        if (dhi != A1)
            a32_mc_mv(m, dhi, A1);
        i64_wd_lo(m, fn, i->dst, dlo);
        i64_wd_hi(m, fn, i->dst, dhi);
        break;
    }

    case IR_SHRS64: {
        int alo = i64_rs_lo(m, fn, i->a, 0);
        int ahi = i64_rs_hi(m, fn, i->a, 1);
        int sb = rs(m, fn, i->b, 0);
        int dlo, dhi;
        a32_mc_addi(m, SP, SP, -8);
        a32_mc_sw(m, alo, SP, 0);
        a32_mc_sw(m, ahi, SP, 4);
        a32_mc_addi(m, SP, SP, -4);
        a32_mc_sw(m, sb, SP, 0);
        a32_mc_call(m, skj_wideop_helper64(i->op));
        a32_mc_addi(m, SP, SP, 12);
        dlo = i64_rd_lo(fn, i->dst, 0);
        dhi = i64_rd_hi(fn, i->dst, 1);
        if (dlo != A0)
            a32_mc_mv(m, dlo, A0);
        if (dhi != A1)
            a32_mc_mv(m, dhi, A1);
        i64_wd_lo(m, fn, i->dst, dlo);
        i64_wd_hi(m, fn, i->dst, dhi);
        break;
    }

    case IR_SHRU64: {
        int alo = i64_rs_lo(m, fn, i->a, 0);
        int ahi = i64_rs_hi(m, fn, i->a, 1);
        int sb = rs(m, fn, i->b, 0);
        int dlo, dhi;
        a32_mc_addi(m, SP, SP, -8);
        a32_mc_sw(m, alo, SP, 0);
        a32_mc_sw(m, ahi, SP, 4);
        a32_mc_addi(m, SP, SP, -4);
        a32_mc_sw(m, sb, SP, 0);
        a32_mc_call(m, skj_wideop_helper64(i->op));
        a32_mc_addi(m, SP, SP, 12);
        dlo = i64_rd_lo(fn, i->dst, 0);
        dhi = i64_rd_hi(fn, i->dst, 1);
        if (dlo != A0)
            a32_mc_mv(m, dlo, A0);
        if (dhi != A1)
            a32_mc_mv(m, dhi, A1);
        i64_wd_lo(m, fn, i->dst, dlo);
        i64_wd_hi(m, fn, i->dst, dhi);
        break;
    }

    case IR_CMP64EQ: case IR_CMP64NE: {
        int alo = i64_rs_lo(m, fn, i->a, 0);
        int blo = i64_rs_lo(m, fn, i->b, 1);
        int sd = rd(fn, i->dst, 0);
        int ahi, bhi;
        /* Accumulate the word XORs in T2/T6 (r2/r3), not T0/T1: the hi-word
           reloads reuse the scratch registers T0/T1 are, so a result parked
           there would be clobbered. */
        a32_mc_xor(m, T2, alo, blo);
        ahi = i64_rs_hi(m, fn, i->a, 0);
        bhi = i64_rs_hi(m, fn, i->b, 1);
        a32_mc_xor(m, T6, ahi, bhi);
        a32_mc_or(m, T2, T2, T6);
        if (i->op == IR_CMP64EQ)
            a32_mc_seqz(m, sd, T2);
        else
            a32_mc_snez(m, sd, T2);
        wd(m, fn, i->dst, sd);
        break;
    }

    case IR_CMP64LTS: case IR_CMP64LES:
    case IR_CMP64GTS: case IR_CMP64GES:
    case IR_CMP64LTU: case IR_CMP64LEU:
    case IR_CMP64GTU: case IR_CMP64GEU: {
        int done = a32_mc_new_label(m);
        int ahi = i64_rs_hi(m, fn, i->a, 0);
        int bhi = i64_rs_hi(m, fn, i->b, 1);
        int sd = rd(fn, i->dst, 0);
        int hi_signed;         /* 1 = slt, 0 = sltu for the high word */
        int swap_ab = 0;
        int alo, blo;

        switch (i->op) {
        case IR_CMP64LTS: hi_signed = 1; break;
        case IR_CMP64GTS: hi_signed = 1; swap_ab = 1; break;
        case IR_CMP64LTU: hi_signed = 0; break;
        case IR_CMP64GTU: hi_signed = 0; swap_ab = 1; break;
        case IR_CMP64LES: hi_signed = 1; swap_ab = 1; break;
        case IR_CMP64GES: hi_signed = 1; break;
        case IR_CMP64LEU: hi_signed = 0; swap_ab = 1; break;
        case IR_CMP64GEU: hi_signed = 0; break;
        default: hi_signed = 0; break;
        }

        if (swap_ab) {
            int tmp = ahi; ahi = bhi; bhi = tmp;
        }

        /* Accumulate the result in T2 (r2), never in sd: sd may alias ahi (both
           the scratch reg[0] under spilling), and writing it would clobber ahi
           before the bne reads it.  Move T2 into sd at the end. */
        if (hi_signed)
            a32_mc_slt(m, T2, ahi, bhi);
        else
            a32_mc_sltu(m, T2, ahi, bhi);
        a32_mc_bne(m, ahi, bhi, done);

        alo = i64_rs_lo(m, fn, swap_ab ? i->b : i->a, 0);
        blo = i64_rs_lo(m, fn, swap_ab ? i->a : i->b, 1);
        a32_mc_sltu(m, T2, alo, blo);
        a32_mc_label(m, done);

        switch (i->op) {
        case IR_CMP64LES: case IR_CMP64GES:
        case IR_CMP64LEU: case IR_CMP64GEU:
            a32_mc_xori(m, T2, T2, 1);
            break;
        default:
            break;
        }

        a32_mc_mv(m, sd, T2);
        wd(m, fn, i->dst, sd);
        break;
    }

    case IR_LD64: {
        int sa = rs(m, fn, i->a, 0);
        int dlo = i64_rd_lo(fn, i->dst, 0);
        int dhi = i64_rd_hi(fn, i->dst, 1);
        a32_mc_lw(m, dlo, sa, 0);
        a32_mc_lw(m, dhi, sa, 4);
        i64_wd_lo(m, fn, i->dst, dlo);
        i64_wd_hi(m, fn, i->dst, dhi);
        break;
    }

    case IR_ST64: {
        int sa = rs(m, fn, i->a, 0);
        int blo = i64_rs_lo(m, fn, i->b, 1);
        int bhi;
        a32_mc_sw(m, blo, sa, 0);
        bhi = i64_rs_hi(m, fn, i->b, 1);
        a32_mc_sw(m, bhi, sa, 4);
        break;
    }

    case IR_LDL64: {
        int off = slot_offset(fn, i->slot);
        int dlo = i64_rd_lo(fn, i->dst, 0);
        int dhi = i64_rd_hi(fn, i->dst, 1);
        a32_mc_lw(m, dlo, FP, off);
        a32_mc_lw(m, dhi, FP, off + 4);
        i64_wd_lo(m, fn, i->dst, dlo);
        i64_wd_hi(m, fn, i->dst, dhi);
        break;
    }

    case IR_STL64: {
        int off = slot_offset(fn, i->slot);
        int alo = i64_rs_lo(m, fn, i->a, 0);
        int ahi;
        a32_mc_sw(m, alo, FP, off);
        ahi = i64_rs_hi(m, fn, i->a, 1);
        a32_mc_sw(m, ahi, FP, off + 4);
        break;
    }

    case IR_SEXT64: {
        int sa = rs(m, fn, i->a, 0);
        int dlo = i64_rd_lo(fn, i->dst, 0);
        int dhi = i64_rd_hi(fn, i->dst, 1);
        if (dlo != sa)
            a32_mc_mv(m, dlo, sa);
        a32_mc_srai(m, dhi, dlo, 31);
        i64_wd_lo(m, fn, i->dst, dlo);
        i64_wd_hi(m, fn, i->dst, dhi);
        break;
    }

    case IR_ZEXT64: {
        int sa = rs(m, fn, i->a, 0);
        int dlo = i64_rd_lo(fn, i->dst, 0);
        int dhi = i64_rd_hi(fn, i->dst, 1);
        if (dlo != sa)
            a32_mc_mv(m, dlo, sa);
        a32_mc_li(m, dhi, 0);
        i64_wd_lo(m, fn, i->dst, dlo);
        i64_wd_hi(m, fn, i->dst, dhi);
        break;
    }

    case IR_TRUNC64: {
        int alo = i64_rs_lo(m, fn, i->a, 0);
        int sd = rd(fn, i->dst, 0);
        if (sd != alo)
            a32_mc_mv(m, sd, alo);
        wd(m, fn, i->dst, sd);
        break;
    }

    case IR_CALL64:
        emit_call_flush(m, fn, i, 0, RET_I64);
        break;
    case IR_CALLI64:
        emit_call_flush(m, fn, i, 1, RET_I64);
        break;

    case IR_RETV64: {
        int alo = i64_rs_lo(m, fn, i->a, 0);
        int ahi = i64_rs_hi(m, fn, i->a, 1);
        if (alo != A0)
            a32_mc_mv(m, A0, alo);
        if (ahi != A1)
            a32_mc_mv(m, A1, ahi);
        emit_epilogue(m, fn);
        break;
    }

    case IR_VA_START: {
        /* Initialize the va_list at [temp a].  skjegg's variadic convention
           routes every unnamed argument onto the caller's outgoing stack
           block (see a32_abi_assign's first_vararg), so the unnamed arguments
           sit contiguously just past the named stack arguments at fp+8.  The
           named arguments consume their psABI homes first; compute the byte
           offset past them (8 for the saved fp/ra, plus the named stack
           bytes, which is 0 for the common fmt-in-a0 case), point
           overflow_arg_area (field @8 of the SysV __va_list_tag) there, and
           zero the unused register-area fields.  runtime/va_rv.c reads only
           overflow_arg_area, 8-aligning it for a 64-bit slot. */
        struct a32_ploc loc[64];
        int words[64] = { 0 };
        int atomic[64] = { 0 };
        int n = fn->nparams, k, off, sa;

        if (n > 64)
            n = 64;
        for (k = 0; k < n; k++) {
            words[k] = a32_param_words(fn, k);
            atomic[k] = a32_param_atomic(fn, k);
        }
        off = 8 + a32_abi_assign(words, n, loc, -1, atomic);
        sa = rs(m, fn, i->a, 1);        /* va_list struct address (t1 scratch) */
        a32_mc_addbig(m, T0, FP, off);   /* overflow_arg_area = fp + off */
        a32_mc_sw(m, T0, sa, 8);
        a32_mc_sw(m, 0, sa, 0);          /* gp_offset     = 0 */
        a32_mc_sw(m, 0, sa, 4);          /* fp_offset     = 0 */
        a32_mc_sw(m, 0, sa, 12);         /* reg_save_area = 0 */
        break;
    }

    case IR_FUNC:
    case IR_ENDF:
        break;

    case IR_LOC:
        a32_mc_loc(m, (int)i->imm);      /* debug-info line marker (-g) */
        break;

    default:
        snprintf(err, errlen, "a32_select: unhandled op %d", i->op);
        return -1;
    }
    return 0;
}

/****************************************************************
 * Per-function driver
 ****************************************************************/

int
a32_select_func(struct a32_mc *m, struct ir_func *fn, int tp,
               char *err, size_t errlen)
{
    struct ir_insn *i;
    struct ir_insn *last = NULL;
    int *lbl;
    int *is_i64;
    unsigned char *f32fmt;
    int k;

    g_trap_policy = tp;
    narg = 0;
    compute_used_fregs(fn);

    lbl = malloc((size_t)(fn->nlabels > 0 ? fn->nlabels : 1) * sizeof(int));
    if (!lbl) {
        snprintf(err, errlen, "a32_select: out of memory");
        return -1;
    }
    for (k = 0; k < fn->nlabels; k++)
        lbl[k] = -1;

    /* Classify each temp's storage width (i64 pair vs single register), matching
       regalloc_rv, so the temp readers resolve a width-crossing access correctly. */
    is_i64 = calloc((size_t)(fn->ntemps > 0 ? fn->ntemps : 1), sizeof(int));
    if (!is_i64) {
        free(lbl);
        snprintf(err, errlen, "a32_select: out of memory");
        return -1;
    }
    for (i = fn->head; i; i = i->next)
        if (i->dst >= 0 && i->dst < fn->ntemps && ir_op_is_i64_def(i->op))
            is_i64[i->dst] = 1;
    g_is_i64 = is_i64;

    /* Classify each float temp's register format (single vs double), so a single
       value crossing a call is converted only when the temp format differs. */
    f32fmt = calloc((size_t)(fn->ntemps > 0 ? fn->ntemps : 1), 1);
    if (!f32fmt) {
        g_is_i64 = NULL;
        free(is_i64);
        free(lbl);
        snprintf(err, errlen, "a32_select: out of memory");
        return -1;
    }
    ir_classify_f32(fn, f32fmt);
    g_f32 = f32fmt;

    /* A naked function carries no compiler frame: no prologue, no epilogue, no
       implicit return.  Only its inline asm is emitted; the body is expected to
       be entirely asm and to do its own return. */
    if (!fn->is_naked)
        emit_prologue(m, fn);

    for (i = fn->head; i; i = i->next) {
        if (fn->is_naked && i->op != IR_ASM)
            continue;
        if (emit_insn(m, fn, i, lbl, err, errlen) != 0) {
            g_is_i64 = NULL;
            g_f32 = NULL;
            free(f32fmt);
            free(is_i64);
            free(lbl);
            return -1;
        }
        if (i->op != IR_FUNC && i->op != IR_ENDF && i->op != IR_LABEL)
            last = i;
    }

    if (!fn->is_naked &&
        (!last || (last->op != IR_RET && last->op != IR_RETV &&
        last->op != IR_RETV64 &&
        last->op != IR_TAILCALL && last->op != IR_TAILCALLI)))
        emit_epilogue(m, fn);

    g_is_i64 = NULL;
    g_f32 = NULL;
    free(f32fmt);
    free(is_i64);
    free(lbl);
    return 0;
}
