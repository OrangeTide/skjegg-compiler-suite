/* tms9995_emit.c : TMS9995 back-end, emits GAS-style assembly for the in-tree
 * skj-as-tms9995 assembler.
 *
 * The machine is 16-bit: an int and a pointer are one word (one register), a
 * long is two words and a long long four, so the base IR integer ops carry a
 * size of 1 or 2 (handled natively here) while the wider sizes and the *64 ops
 * lower to multi-word code or helper calls (grown in as the corpus does). One
 * IR op becomes a short burst of TMS9900 instructions.
 *
 * The skjegg TMS9995 C ABI (runtime/start_tms9995.S):
 *   R0        scratch: shift count, the implied MPYS/DIVS/MPY/DIV pair R0:R1
 *   R1        return value / first spill-reload scratch
 *   R2        second spill-reload scratch
 *   R3..R8    allocatable, callee-saved
 *   R9        frame pointer (FP)
 *   R10       stack pointer (SP), full descending
 *   R11       link register (BL)
 *   R12, R13  address / call scratch
 *
 * Frame, built by the prologue (the machine has no link/unlk, so it is done by
 * hand). The caller has pushed the arguments and done BL, so on entry R11 is
 * the return address and the arguments sit just above SP. The prologue pushes
 * the old FP and the link, sets FP = SP, lowers SP past the locals, spills and
 * the saved callee registers:
 *
 *      +4 + 2*i (fp)   incoming argument i (word each)
 *      +2       (fp)   saved old FP
 *       0       (fp)   saved link (R11)
 *      -...            locals, then int spill slots, then saved R3..R8
 *      sp ->           bottom of the frame
 */

#include "ir.h"
#include "util.h"

#include <stdio.h>
#include <string.h>

static const char *rN[16] = {
    "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
    "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15",
};

#define FP   "r9"
#define SP   "r10"
#define LINK "r11"

/* Lowest allocatable single-int register; must match regalloc_tms9995.c's
   INT_FIRST_REG. The register-pair indices (0..2) used for wide/f32 temps sit
   below it, so a temp_reg value below this is a pair, not a single register. */
#define INT_FIRST_REG 3

/* The two integer spill-reload scratch registers, indexed by `scratch`. */
static const char *scr[2] = { "r1", "r2" };

static int label_prefix;
static int shift_lbl;

/* GNU alias("target") list for the program being emitted (set in target_emit). */
static struct ir_alias *cur_aliases;

/* Emit the co-located labels of every alias whose target is `sym`, just before
   the target's own label, so both names resolve to one address (the in-tree
   assembler does not honour .set). */
static void
emit_aliases_for(FILE *out, const char *sym)
{
    struct ir_alias *al;
    for (al = cur_aliases; al; al = al->next) {
        if (strcmp(al->target, sym) != 0)
            continue;
        if (al->is_weak)
            fprintf(out, "\t.weak %s\n", al->name);
        else if (!al->is_local)
            fprintf(out, "\t.globl %s\n", al->name);
        fprintf(out, "%s:\n", al->name);
    }
}
static int cmp_serial;

/* Per-temp "is a 64-bit long long" map for the current function, filled by the
   shared marker in regalloc_tms9995.c.  A wide op consults it to pick four-word
   code (long long) over two-word code (long); see the dispatch in emit_insn. */
void tms9995_wide64_map(struct ir_func *fn, int *w64);
static int *g_w64;
static int *g_islong;

/* Per-temp constant tracking for the current function: a temp defined by a
   plain IR_LIC holds a compile-time constant.  A 64-bit shift by such a count
   is expanded inline (four-word word/bit moves) rather than calling the
   soft64.c __ashldi3 family, which itself shifts 64-bit values by constants and
   would otherwise recurse into itself. */
static unsigned char *g_isconst;
static int *g_constval;

static int
is64(int t)
{
    return t >= 0 && g_w64 && g_w64[t];
}

/* True for a two-word value: a 32-bit long or an f32, held in a register pair
   or a four-byte spill cell. A long long (four words) is is64, not islong. */
static int
islong(int t)
{
    return t >= 0 && g_islong && g_islong[t] && !is64(t);
}

/* The four registers a 64-bit (long long) value is returned in, most
   significant word first.  They are caller-scratch (R1, R2, R12, R13), so the
   epilogue's restore of the callee-saved R3..R8 never clobbers the result. */
static const char *const ret64_regs[4] = { "r1", "r2", "r12", "r13" };

/****************************************************************
 * Frame layout
 ****************************************************************/

static int
round2(int n)
{
    return (n + 1) & ~1;
}

static int
locals_size(struct ir_func *fn)
{
    int i, s = 0;
    for (i = fn->nparams; i < fn->nslots; i++)
        s += round2(fn->slot_size[i]);
    return s;
}

/* Byte offset of a slot from FP: params positive (above the saved link/FP),
   locals negative. */
static int
slot_offset(struct ir_func *fn, int slot)
{
    int i, off;
    if (slot < fn->nparams) {
        off = 4;
        for (i = 0; i < slot; i++)
            off += round2(fn->slot_size[i]);
        return off;
    }
    off = 0;
    for (i = fn->nparams; i <= slot; i++)
        off += round2(fn->slot_size[i]);
    return -off;
}

static int
spill_offset(struct ir_func *fn, int temp)
{
    return -locals_size(fn) - (fn->temp_spill[temp] + 2);
}

static int i64_hi_reg(int pair);
static int i64_lo_reg(int pair);

/* Which allocatable registers (R3..R8) the function actually uses; the
   prologue saves exactly these. A single int temp holds its physical register
   number (>= INT_FIRST_REG, i.e. 3..8) in temp_reg. A wide (long, 32-bit) or
   f32 temp instead holds a register-pair index 0..I64_NUM_PAIRS-1 (0..2), which
   maps to the pair (i64_hi_reg, i64_lo_reg) carved from the top of R3..R8. Since
   INT_FIRST_REG (3) is above the largest pair index (2), a non-negative
   temp_reg below INT_FIRST_REG is unambiguously a pair, and its two registers
   must be saved too, or a helper like __ashldi3 would clobber a caller's
   callee-saved register (e.g. R7/R8) without restoring it. */
static int
used_callee(struct ir_func *fn, int *regs)
{
    int seen[16], t, n = 0, r, p;
    for (r = 0; r < 16; r++)
        seen[r] = 0;
    for (t = 0; t < fn->ntemps; t++) {
        r = fn->temp_reg[t];
        if (r < 0)
            continue;
        if (r < INT_FIRST_REG) {
            p = r;                      /* register-pair index */
            seen[i64_hi_reg(p)] = 1;
            seen[i64_lo_reg(p)] = 1;
        } else if (r <= 8) {
            seen[r] = 1;
        }
    }
    for (r = 3; r <= 8; r++)
        if (seen[r])
            regs[n++] = r;
    return n;
}

/* Byte offset of a wide (long) spill cell from FP. The cells sit below the int
   spills; the high word is at the cell base, the low word at base + 2. */
static int
i64spill_offset(struct ir_func *fn, int temp)
{
    return -locals_size(fn) - fn->nspills * 2 - (fn->temp_spill[temp] + 4);
}

/* Byte offset of a 64-bit (long long) spill cell from FP.  These eight-byte
   cells sit below the 32-bit wide (long) spills.  The cell base is its most
   significant word (big-endian); word k (k = 0 high .. 3 low) is at base + 2*k. */
static int
i64_64spill_offset(struct ir_func *fn, int temp)
{
    return -locals_size(fn) - fn->nspills * 2 - fn->ni64spills * 4
           - (fn->temp_spill[temp] + 8);
}

static int
saved_reg_offset(struct ir_func *fn, int k)
{
    return -locals_size(fn) - fn->nspills * 2 - fn->ni64spills * 4
           - fn->ni64_64spills * 8 - 2 * (k + 1);
}

static int
frame_below_fp(struct ir_func *fn)
{
    int nsaved_regs[6], n = used_callee(fn, nsaved_regs);
    return locals_size(fn) + fn->nspills * 2 + fn->ni64spills * 4
           + fn->ni64_64spills * 8 + n * 2;
}

/* Register pair for a wide temp: pair 0 = (R7,R8), 1 = (R5,R6), 2 = (R3,R4);
   the high word is the lower-numbered register. */
static int i64_hi_reg(int pair) { return 7 - 2 * pair; }
static int i64_lo_reg(int pair) { return 8 - 2 * pair; }

/* FP-relative operand for word k (0 = high .. 3 = low) of a 64-bit (long long)
   temp, which always lives in its eight-byte spill cell (big-endian). */
static const char *
llw(struct ir_func *fn, int t, int k, char *buf)
{
    sprintf(buf, "@%d(%s)", i64_64spill_offset(fn, t) + 2 * k, FP);
    return buf;
}

/****************************************************************
 * Temp -> register materialisation
 ****************************************************************/

static const char *
rs(FILE *out, struct ir_func *fn, int t, int scratch)
{
    int r = fn->temp_reg[t];
    if (r >= 0)
        return rN[r];
    fprintf(out, "\tmov @%d(%s), %s\n", spill_offset(fn, t), FP, scr[scratch]);
    return scr[scratch];
}

static const char *
rd(struct ir_func *fn, int t, int scratch)
{
    int r = fn->temp_reg[t];
    return r >= 0 ? rN[r] : scr[scratch];
}

/* Materialise an address temp into a register that is safe to use after a
   helper call has left its result in R1:R2: an allocated temp sits in a
   callee-saved R3..R8 and survives the call, while a spilled one reloads into
   R12 (caller-scratch, but not part of a 32-bit result). The soft-float stores
   that narrow through a pointer need this, since the pointer is first read only
   after the conversion call. */
static const char *
addr_after_call(FILE *out, struct ir_func *fn, int t)
{
    int r = fn->temp_reg[t];
    if (r >= 0)
        return rN[r];
    fprintf(out, "\tmov @%d(%s), r12\n", spill_offset(fn, t), FP);
    return "r12";
}

static void
wd(FILE *out, struct ir_func *fn, int t, const char *reg)
{
    if (fn->temp_reg[t] >= 0)
        return;
    fprintf(out, "\tmov %s, @%d(%s)\n", reg, spill_offset(fn, t), FP);
}

/* Wide (long) temp materialisation. A pair-allocated temp returns its own two
   registers; a spilled one reloads into the scratch pair (hi=R1, lo=R2). The
   two scratch names double as the i64 reload pair, so a two-operand wide op
   must not reload both operands into the same scratch; the ops below read a
   pair fully into named registers before touching the second operand. */
static void
rs64(FILE *out, struct ir_func *fn, int t, const char **hi, const char **lo,
     const char *shi, const char *slo)
{
    int p = fn->temp_reg[t];
    if (p >= 0) {
        *hi = rN[i64_hi_reg(p)];
        *lo = rN[i64_lo_reg(p)];
        return;
    }
    fprintf(out, "\tmov @%d(%s), %s\n", i64spill_offset(fn, t), FP, shi);
    fprintf(out, "\tmov @%d(%s), %s\n", i64spill_offset(fn, t) + 2, FP, slo);
    *hi = shi;
    *lo = slo;
}

static void
rd64(struct ir_func *fn, int t, const char **hi, const char **lo,
     const char *shi, const char *slo)
{
    int p = fn->temp_reg[t];
    if (p >= 0) {
        *hi = rN[i64_hi_reg(p)];
        *lo = rN[i64_lo_reg(p)];
    } else {
        *hi = shi;
        *lo = slo;
    }
}

static void
wd64(FILE *out, struct ir_func *fn, int t, const char *hi, const char *lo)
{
    if (fn->temp_reg[t] >= 0)
        return;
    fprintf(out, "\tmov %s, @%d(%s)\n", hi, i64spill_offset(fn, t), FP);
    fprintf(out, "\tmov %s, @%d(%s)\n", lo, i64spill_offset(fn, t) + 2, FP);
}

/****************************************************************
 * Prologue / epilogue
 ****************************************************************/

static void
emit_prologue(FILE *out, struct ir_func *fn)
{
    int regs[6], n = used_callee(fn, regs), k, below;

    fprintf(out, "\tdect %s\n\tmov %s, *%s\n", SP, FP, SP);   /* push old FP */
    fprintf(out, "\tdect %s\n\tmov %s, *%s\n", SP, LINK, SP); /* push link */
    fprintf(out, "\tmov %s, %s\n", SP, FP);                   /* FP = SP */
    below = frame_below_fp(fn);
    if (below)
        fprintf(out, "\tai %s, -%d\n", SP, below);
    for (k = 0; k < n; k++)
        fprintf(out, "\tmov %s, @%d(%s)\n", rN[regs[k]],
                saved_reg_offset(fn, k), FP);
}

static void
emit_epilogue(FILE *out, struct ir_func *fn)
{
    int regs[6], n = used_callee(fn, regs), k;

    for (k = 0; k < n; k++)
        fprintf(out, "\tmov @%d(%s), %s\n", saved_reg_offset(fn, k), FP,
                rN[regs[k]]);
    fprintf(out, "\tmov %s, %s\n", FP, SP);                 /* SP = FP */
    fprintf(out, "\tmov *%s+, %s\n", SP, LINK);             /* pop link */
    fprintf(out, "\tmov *%s+, %s\n", SP, FP);               /* pop old FP */
    fprintf(out, "\tb *%s\n", LINK);
}

/****************************************************************
 * Operations
 ****************************************************************/

static void
emit_binop(FILE *out, struct ir_func *fn, struct ir_insn *i, const char *mn)
{
    const char *sa, *sb, *sd;

    sa = rs(out, fn, i->a, 0);
    sb = rs(out, fn, i->b, 1);
    sd = rd(fn, i->dst, 0);
    if (strcmp(sb, sd) == 0 && strcmp(sa, sd) != 0) {
        fprintf(out, "\tmov %s, r2\n", sb);
        sb = "r2";
    }
    if (strcmp(sa, sd) != 0)
        fprintf(out, "\tmov %s, %s\n", sa, sd);
    fprintf(out, "\t%s %s, %s\n", mn, sb, sd);
    wd(out, fn, i->dst, sd);
}

/* AND has no two-operand form; dst &= src is dst = dst & ~(~src), built with
   INV + SZC (set zeros corresponding: dst &= ~operand). */
static void
emit_and(FILE *out, struct ir_func *fn, struct ir_insn *i)
{
    const char *sa, *sb, *sd;

    sa = rs(out, fn, i->a, 0);
    sb = rs(out, fn, i->b, 1);
    sd = rd(fn, i->dst, 0);
    if (strcmp(sb, sd) == 0 && strcmp(sa, sd) != 0) {
        fprintf(out, "\tmov %s, r2\n", sb);
        sb = "r2";
    }
    if (strcmp(sa, sd) != 0)
        fprintf(out, "\tmov %s, %s\n", sa, sd);
    fprintf(out, "\tmov %s, r0\n\tinv r0\n\tszc r0, %s\n", sb, sd);
    wd(out, fn, i->dst, sd);
}

static void
emit_shift(FILE *out, struct ir_func *fn, struct ir_insn *i, const char *mn)
{
    const char *sa, *sb, *sd;

    sa = rs(out, fn, i->a, 0);
    sd = rd(fn, i->dst, 0);
    if (strcmp(sa, sd) != 0)
        fprintf(out, "\tmov %s, %s\n", sa, sd);
    if (g_isconst && i->b >= 0 && g_isconst[i->b]) {
        /* A constant count takes the immediate shift field directly.  The
           immediate 0 would mean "count from R0", so a shift by zero is a
           no-op (value already in sd), and a count of 16 or more overflows a
           16-bit word: a logical shift clears it, an arithmetic right shift
           fills it with the sign bit. */
        int c = g_constval[i->b];
        if (c <= 0) {
            /* value unchanged */
        } else if (c < 16) {
            fprintf(out, "\t%s %s, %d\n", mn, sd, c);
        } else if (strcmp(mn, "sra") == 0) {
            fprintf(out, "\tsra %s, 15\n", sd);
        } else {
            fprintf(out, "\tclr %s\n", sd);
        }
    } else {
        /* A variable count rides in R0's low nibble.  Guard the count-of-zero
           case, which the hardware would otherwise read as a shift by 16. */
        int id = shift_lbl++;
        sb = rs(out, fn, i->b, 1);
        fprintf(out, "\tmov %s, r0\n", sb);
        fprintf(out, "\tjeq .Lshz%d\n", id);
        fprintf(out, "\t%s %s, 0\n", mn, sd);
        fprintf(out, ".Lshz%d:\n", id);
    }
    wd(out, fn, i->dst, sd);
}

static void
emit_unop(FILE *out, struct ir_func *fn, struct ir_insn *i, const char *mn)
{
    const char *sa, *sd;

    sa = rs(out, fn, i->a, 0);
    sd = rd(fn, i->dst, 0);
    if (strcmp(sa, sd) != 0)
        fprintf(out, "\tmov %s, %s\n", sa, sd);
    fprintf(out, "\t%s %s\n", mn, sd);
    wd(out, fn, i->dst, sd);
}

static void
emit_mul(FILE *out, struct ir_func *fn, struct ir_insn *i)
{
    const char *sa, *sb, *sd;

    sa = rs(out, fn, i->a, 0);
    if (strcmp(sa, "r0") != 0)
        fprintf(out, "\tmov %s, r0\n", sa);
    sb = rs(out, fn, i->b, 1);        /* R2 or an allocated reg, never R0/R1 */
    fprintf(out, "\tmpy %s, r0\n", sb);   /* R0:R1 = R0 * sb (unsigned) */
    sd = rd(fn, i->dst, 0);
    fprintf(out, "\tmov r1, %s\n", sd);   /* low word of the product */
    wd(out, fn, i->dst, sd);
}

/* signed=1 uses DIVS (implied R0:R1), signed=0 uses DIV (R0 zero-extended).
   want_rem selects the remainder (R1) over the quotient (R0). */
static void
emit_divmod(FILE *out, struct ir_func *fn, struct ir_insn *i, int is_signed,
            int want_rem)
{
    const char *sa, *sb, *sd;

    sb = rs(out, fn, i->b, 1);        /* divisor: R2 or an allocated reg */
    sa = rs(out, fn, i->a, 0);
    if (strcmp(sa, "r1") != 0)
        fprintf(out, "\tmov %s, r1\n", sa);
    if (is_signed) {
        fprintf(out, "\tmov r1, r0\n\tsra r0, 15\n");   /* sign-extend to R0:R1 */
        fprintf(out, "\tdivs %s\n", sb);
    } else {
        fprintf(out, "\tclr r0\n");
        fprintf(out, "\tdiv %s, r0\n", sb);
    }
    sd = rd(fn, i->dst, 0);
    fprintf(out, "\tmov %s, %s\n", want_rem ? "r1" : "r0", sd);
    wd(out, fn, i->dst, sd);
}

/* dst = (a REL b). Compare with C (flags: a vs b), then set dst 0/1 by a jump.
   swap compares b vs a; true_on_jump picks whether the jump sets 1 or 0. */
static void
emit_cmp(FILE *out, struct ir_func *fn, struct ir_insn *i, const char *jmn,
         int swap, int true_on_jump)
{
    const char *sa, *sb, *sd, *x, *y;
    int n = ++cmp_serial;

    sa = rs(out, fn, i->a, 0);
    sb = rs(out, fn, i->b, 1);
    x = swap ? sb : sa;
    y = swap ? sa : sb;
    sd = rd(fn, i->dst, 0);
    /* The conditional jump must follow the compare with no flag-affecting
       instruction between them. CLR leaves the status register alone (unlike
       LI), so it is the safe default; the LI that sets 1 runs only after the
       branch decision is made. */
    fprintf(out, "\tc %s, %s\n", x, y);
    fprintf(out, "\tclr %s\n", sd);
    if (true_on_jump) {
        /* jump taken == condition true: set 1 on that path. */
        fprintf(out, "\t%s .Lcmp%d_t\n", jmn, n);
        fprintf(out, "\tjmp .Lcmp%d_e\n", n);
        fprintf(out, ".Lcmp%d_t:\n\tli %s, 1\n", n, sd);
        fprintf(out, ".Lcmp%d_e:\n", n);
    } else {
        /* jump taken == condition false: leave 0, else fall through to 1. */
        fprintf(out, "\t%s .Lcmp%d_e\n", jmn, n);
        fprintf(out, "\tli %s, 1\n", sd);
        fprintf(out, ".Lcmp%d_e:\n", n);
    }
    wd(out, fn, i->dst, sd);
}

static int wide_serial;

/* dst = a OP b, word at a time with carry (add) or borrow (sub). The scratch
   pairs (R1,R2) for a/dst and (R12,R13) for b never alias a pair-allocated
   operand, and dst reuses a's scratch safely since a is consumed first. */
static void
emit_addsub64(FILE *out, struct ir_func *fn, struct ir_insn *i, int isadd)
{
    const char *ah, *al, *bh, *bl, *dh, *dl;
    int n = ++wide_serial;

    rs64(out, fn, i->a, &ah, &al, "r1", "r2");
    rs64(out, fn, i->b, &bh, &bl, "r12", "r13");
    rd64(fn, i->dst, &dh, &dl, "r1", "r2");
    if (strcmp(ah, dh) != 0)
        fprintf(out, "\tmov %s, %s\n", ah, dh);
    if (strcmp(al, dl) != 0)
        fprintf(out, "\tmov %s, %s\n", al, dl);
    if (isadd) {
        fprintf(out, "\ta %s, %s\n", bl, dl);
        fprintf(out, "\tjnc .Lw%d\n\tinc %s\n.Lw%d:\n", n, dh, n);
        fprintf(out, "\ta %s, %s\n", bh, dh);
    } else {
        fprintf(out, "\ts %s, %s\n", bl, dl);
        fprintf(out, "\tjoc .Lw%d\n\tdec %s\n.Lw%d:\n", n, dh, n);
        fprintf(out, "\ts %s, %s\n", bh, dh);
    }
    wd64(out, fn, i->dst, dh, dl);
}

/* dst = a OP b per word. mn is the per-word mnemonic; IR_AND64 has no direct
   form and uses INV + SZC like the 16-bit AND. */
static void
emit_logic64(FILE *out, struct ir_func *fn, struct ir_insn *i, const char *mn,
             int is_and)
{
    const char *ah, *al, *bh, *bl, *dh, *dl;

    rs64(out, fn, i->a, &ah, &al, "r1", "r2");
    rs64(out, fn, i->b, &bh, &bl, "r12", "r13");
    rd64(fn, i->dst, &dh, &dl, "r1", "r2");
    if (strcmp(ah, dh) != 0)
        fprintf(out, "\tmov %s, %s\n", ah, dh);
    if (strcmp(al, dl) != 0)
        fprintf(out, "\tmov %s, %s\n", al, dl);
    if (is_and)
        fprintf(out, "\tinv %s\n\tszc %s, %s\n\tinv %s\n\tszc %s, %s\n",
                bh, bh, dh, bl, bl, dl);
    else
        fprintf(out, "\t%s %s, %s\n\t%s %s, %s\n", mn, bh, dh, mn, bl, dl);
    wd64(out, fn, i->dst, dh, dl);
}

/* dst = (a REL b), 32-bit. signed/orequal/swap select the relation; the body
   compares high words, then low words (unsigned) when the high words tie. */
static void
emit_cmp64(FILE *out, struct ir_func *fn, struct ir_insn *i, int kind)
{
    /* kind: 0 EQ, 1 NE, else a (signed<<2 | orequal<<1 | swap) GT/GE form */
    const char *ah, *al, *bh, *bl, *xh, *xl, *yh, *yl, *sd;
    int n = ++wide_serial;

    rs64(out, fn, i->a, &ah, &al, "r1", "r2");
    rs64(out, fn, i->b, &bh, &bl, "r12", "r13");
    sd = (fn->temp_reg[i->dst] >= 0) ? rN[fn->temp_reg[i->dst]] : "r2";
    if (kind == 0 || kind == 1) {
        fprintf(out, "\tc %s, %s\n\tjne %s%d\n", ah, bh, kind ? ".Lt" : ".Lf", n);
        fprintf(out, "\tc %s, %s\n\tjne %s%d\n", al, bl, kind ? ".Lt" : ".Lf", n);
        if (kind == 0) {
            fprintf(out, "\tli %s, 1\n\tjmp .Le%d\n.Lf%d:\n\tclr %s\n.Le%d:\n",
                    sd, n, n, sd, n);
        } else {
            fprintf(out, "\tclr %s\n\tjmp .Le%d\n.Lt%d:\n\tli %s, 1\n.Le%d:\n",
                    sd, n, n, sd, n);
        }
    } else {
        int sgn = (kind >> 2) & 1, orequal = (kind >> 1) & 1, swap = kind & 1;
        const char *hi = sgn ? "jgt" : "jh";
        const char *lo = orequal ? "jhe" : "jh";
        if (swap) { xh = bh; xl = bl; yh = ah; yl = al; }
        else      { xh = ah; xl = al; yh = bh; yl = bl; }
        fprintf(out, "\tc %s, %s\n\t%s .Lt%d\n\tjne .Lf%d\n", xh, yh, hi, n, n);
        fprintf(out, "\tc %s, %s\n\t%s .Lt%d\n", xl, yl, lo, n);
        fprintf(out, ".Lf%d:\n\tclr %s\n\tjmp .Le%d\n.Lt%d:\n\tli %s, 1\n.Le%d:\n",
                n, sd, n, n, sd, n);
    }
    if (fn->temp_reg[i->dst] < 0)
        fprintf(out, "\tmov r2, @%d(%s)\n", spill_offset(fn, i->dst), FP);
}

/* A wide op done by a runtime helper (mul, divide, shift): push the operands
   on the stack, call, read the result from R1:R2, pop. For a shift the second
   operand is a single-word count; otherwise it is a wide pair. Operands are
   pushed low word first so the high word lands at the lower address. */
static void
emit_wide_helper(FILE *out, struct ir_func *fn, struct ir_insn *i,
                 const char *name, int shift)
{
    const char *ah, *al, *bh, *bl, *dh, *dl;
    int bytes;

    if (shift) {
        const char *cnt = rs(out, fn, i->b, 0);
        fprintf(out, "\tdect %s\n\tmov %s, *%s\n", SP, cnt, SP);
        bytes = 2;
    } else {
        rs64(out, fn, i->b, &bh, &bl, "r12", "r13");
        fprintf(out, "\tdect %s\n\tmov %s, *%s\n", SP, bl, SP);
        fprintf(out, "\tdect %s\n\tmov %s, *%s\n", SP, bh, SP);
        bytes = 4;
    }
    rs64(out, fn, i->a, &ah, &al, "r1", "r2");
    fprintf(out, "\tdect %s\n\tmov %s, *%s\n", SP, al, SP);
    fprintf(out, "\tdect %s\n\tmov %s, *%s\n", SP, ah, SP);
    bytes += 4;
    fprintf(out, "\tbl @%s\n", name);
    fprintf(out, "\tai %s, %d\n", SP, bytes);
    rd64(fn, i->dst, &dh, &dl, "r1", "r2");
    if (strcmp(dh, "r1") != 0)
        fprintf(out, "\tmov r1, %s\n", dh);
    if (strcmp(dl, "r2") != 0)
        fprintf(out, "\tmov r2, %s\n", dl);
    wd64(out, fn, i->dst, dh, dl);
}

/* deferred call arguments; arg_words is the argument's width in machine words
   (1 = int / pointer, 2 = long, 4 = long long) */
#define MAX_ARGS 32
static int arg_temps[MAX_ARGS];
static int arg_words[MAX_ARGS];
static int narg;

static void
emit_call(FILE *out, struct ir_func *fn, struct ir_insn *i, int indirect)
{
    int k, arg_bytes = 0;
    char w[24];

    for (k = narg - 1; k >= 0; k--) {
        if (arg_words[k] == 4) {
            int j;
            for (j = 3; j >= 0; j--)
                fprintf(out, "\tmov %s, r0\n\tdect %s\n\tmov r0, *%s\n",
                        llw(fn, arg_temps[k], j, w), SP, SP);
            arg_bytes += 8;
        } else if (arg_words[k] == 2) {
            const char *ah, *al;
            rs64(out, fn, arg_temps[k], &ah, &al, "r1", "r2");
            fprintf(out, "\tdect %s\n\tmov %s, *%s\n", SP, al, SP);
            fprintf(out, "\tdect %s\n\tmov %s, *%s\n", SP, ah, SP);
            arg_bytes += 4;
        } else {
            const char *sa = rs(out, fn, arg_temps[k], 0);
            fprintf(out, "\tdect %s\n\tmov %s, *%s\n", SP, sa, SP);
            arg_bytes += 2;
        }
    }
    if (indirect) {
        const char *sa = rs(out, fn, i->a, 0);
        fprintf(out, "\tmov %s, r12\n\tbl *r12\n", sa);
    } else {
        fprintf(out, "\tbl @%s\n", i->sym);
    }
    if (arg_bytes)
        fprintf(out, "\tai %s, %d\n", SP, arg_bytes);
    narg = 0;
    /* A wide result (a 64-bit long long, or a soft-float single/double) comes
       back in R1:R2[:R12:R13]; a plain call returns one word in R1. */
    int wideret = i->op == IR_CALL64 || i->op == IR_CALLI64 ||
                  i->op == IR_FCALL || i->op == IR_FCALLI;
    if (i->dst >= 0) {
        if (wideret && is64(i->dst)) {
            /* 64-bit result in R1:R2:R12:R13, high word first */
            for (k = 0; k < 4; k++)
                fprintf(out, "\tmov %s, %s\n", ret64_regs[k], llw(fn, i->dst, k, w));
        } else if (wideret) {
            const char *dh, *dl;
            rd64(fn, i->dst, &dh, &dl, "r1", "r2");
            if (strcmp(dh, "r1") != 0)
                fprintf(out, "\tmov r1, %s\n", dh);
            if (strcmp(dl, "r2") != 0)
                fprintf(out, "\tmov r2, %s\n", dl);
            wd64(out, fn, i->dst, dh, dl);
        } else {
            const char *sd = rd(fn, i->dst, 0);
            if (strcmp(sd, "r1") != 0)
                fprintf(out, "\tmov r1, %s\n", sd);
            wd(out, fn, i->dst, sd);
        }
    }
}

/****************************************************************
 * 64-bit (long long) operations: four words, always memory-resident
 *
 * A long long temp is never given a register (the allocator spills it to an
 * eight-byte cell), so every operand and result is four words in the frame,
 * big-endian: word 0 is the most significant, at the lowest address.  The code
 * works a word at a time through the scratch registers R0/R1/R2, which a
 * long long never occupies.
 ****************************************************************/

static void
emit_lic64_ll(FILE *out, struct ir_func *fn, struct ir_insn *i)
{
    uint64_t v = (uint64_t)i->imm;
    char d[24];
    int k;
    for (k = 0; k < 4; k++) {
        int word = (int)((v >> (16 * (3 - k))) & 0xFFFF);
        fprintf(out, "\tli r0, %d\n\tmov r0, %s\n", word, llw(fn, i->dst, k, d));
    }
}

static void
emit_mov64_ll(FILE *out, struct ir_func *fn, int dst, int src)
{
    char s[24], d[24];
    int k;
    for (k = 0; k < 4; k++)
        fprintf(out, "\tmov %s, r0\n\tmov r0, %s\n",
                llw(fn, src, k, s), llw(fn, dst, k, d));
}

/* dst = a +/- b over four words, carry (add) or borrow (sub) rippling from the
   low word up.  R2 carries the running carry/borrow (0 or 1) between words. */
static void
emit_addsub64_ll(FILE *out, struct ir_func *fn, struct ir_insn *i, int isadd)
{
    char a[24], b[24], d[24];
    int k, n = ++wide_serial;
    for (k = 3; k >= 0; k--) {
        fprintf(out, "\tmov %s, r0\n", llw(fn, i->a, k, a));
        if (isadd) {
            fprintf(out, "\ta %s, r0\n\tli r1, 0\n\tjnc .Lc%d_%d\n\tli r1, 1\n.Lc%d_%d:\n",
                    llw(fn, i->b, k, b), n, k, n, k);
            if (k != 3) {
                fprintf(out, "\ta r2, r0\n\tjnc .Ld%d_%d\n\tinc r1\n.Ld%d_%d:\n",
                        n, k, n, k);
            }
        } else {
            fprintf(out, "\ts %s, r0\n\tli r1, 0\n\tjoc .Lc%d_%d\n\tli r1, 1\n.Lc%d_%d:\n",
                    llw(fn, i->b, k, b), n, k, n, k);
            if (k != 3) {
                fprintf(out, "\ts r2, r0\n\tjoc .Ld%d_%d\n\tinc r1\n.Ld%d_%d:\n",
                        n, k, n, k);
            }
        }
        fprintf(out, "\tmov r0, %s\n", llw(fn, i->dst, k, d));
        if (k != 0)
            fprintf(out, "\tmov r1, r2\n");    /* carry/borrow into next word */
    }
}

/* dst = a OP b over four words.  mn is the per-word mnemonic (soc / xor); AND
   has no two-operand form and uses INV + SZC as the 16-bit path does. */
static void
emit_logic64_ll(FILE *out, struct ir_func *fn, struct ir_insn *i,
                const char *mn, int is_and)
{
    char a[24], b[24], d[24];
    int k;
    for (k = 0; k < 4; k++) {
        fprintf(out, "\tmov %s, r0\n", llw(fn, i->a, k, a));
        if (is_and)
            fprintf(out, "\tmov %s, r1\n\tinv r1\n\tszc r1, r0\n",
                    llw(fn, i->b, k, b));
        else
            fprintf(out, "\t%s %s, r0\n", mn, llw(fn, i->b, k, b));
        fprintf(out, "\tmov r0, %s\n", llw(fn, i->dst, k, d));
    }
}

static void
emit_neg64_ll(FILE *out, struct ir_func *fn, struct ir_insn *i)
{
    char a[24], d[24];
    int k, n = ++wide_serial;
    for (k = 0; k < 4; k++)
        fprintf(out, "\tmov %s, r0\n\tinv r0\n\tmov r0, %s\n",
                llw(fn, i->a, k, a), llw(fn, i->dst, k, d));
    /* two's complement: add one to the low word, ripple the carry up, stopping
       at the first word that does not carry out */
    for (k = 3; k >= 1; k--)
        fprintf(out, "\tinc %s\n\tjnc .Ln%d\n", llw(fn, i->dst, k, d), n);
    fprintf(out, "\tinc %s\n.Ln%d:\n", llw(fn, i->dst, 0, d), n);
}

/* dst(int) = (a REL b) over four words.  kind mirrors emit_cmp64: 0 EQ, 1 NE,
   else (signed<<2 | orequal<<1 | swap).  The most significant word uses the
   signed/unsigned high test; the lower words compare unsigned. */
static void
emit_cmp64_ll(FILE *out, struct ir_func *fn, struct ir_insn *i, int kind)
{
    char xa[24], xb[24];
    const char *sd;
    int n = ++wide_serial, k;
    int xa_t, xb_t;

    sd = (fn->temp_reg[i->dst] >= 0) ? rN[fn->temp_reg[i->dst]] : "r2";

    if (kind == 0 || kind == 1) {
        for (k = 0; k < 4; k++)
            fprintf(out, "\tmov %s, r0\n\tc %s, r0\n\tjne %s%d\n",
                    llw(fn, i->a, k, xa), llw(fn, i->b, k, xb),
                    kind ? ".Lt" : ".Lf", n);
        if (kind == 0)
            fprintf(out, "\tli %s, 1\n\tjmp .Le%d\n.Lf%d:\n\tclr %s\n.Le%d:\n",
                    sd, n, n, sd, n);
        else
            fprintf(out, "\tclr %s\n\tjmp .Le%d\n.Lt%d:\n\tli %s, 1\n.Le%d:\n",
                    sd, n, n, sd, n);
    } else {
        int sgn = (kind >> 2) & 1, orequal = (kind >> 1) & 1, swap = kind & 1;
        const char *hi = sgn ? "jgt" : "jh";
        const char *lo = orequal ? "jhe" : "jh";
        xa_t = swap ? i->b : i->a;
        xb_t = swap ? i->a : i->b;
        /* most significant word: the signed/unsigned "greater" test decides
           true outright; "not equal but not greater" decides false; equal
           falls through to the next word.  C sets L>/A> for (source > dest),
           so put the second operand (xb) in r0 and compare xa against it, to
           test xa > xb -- matching emit_cmp64's operand order. */
        fprintf(out, "\tmov %s, r0\n\tc %s, r0\n\t%s .Lt%d\n\tjne .Lf%d\n",
                llw(fn, xb_t, 0, xb), llw(fn, xa_t, 0, xa), hi, n, n);
        for (k = 1; k < 4; k++) {
            const char *test = (k == 3) ? lo : "jh";
            fprintf(out, "\tmov %s, r0\n\tc %s, r0\n\t%s .Lt%d\n\tjne .Lf%d\n",
                    llw(fn, xb_t, k, xb), llw(fn, xa_t, k, xa), test, n, n);
        }
        /* all four words equal: true only for the >= / <= forms (orequal) */
        if (orequal)
            fprintf(out, "\tjmp .Lt%d\n", n);
        fprintf(out, ".Lf%d:\n\tclr %s\n\tjmp .Le%d\n.Lt%d:\n\tli %s, 1\n.Le%d:\n",
                n, sd, n, n, sd, n);
    }
    if (fn->temp_reg[i->dst] < 0)
        fprintf(out, "\tmov r2, @%d(%s)\n", spill_offset(fn, i->dst), FP);
}

/* A 64-bit op done by a soft64.c helper (mul, divide, modulo, variable shift).
   Push the operands right-to-left per the C ABI (so the first argument ends up
   at the lowest address, its high word first), call, read the eight-byte result
   from R1:R2:R3:R4, pop.  For a shift the second argument is a one-word int
   count; otherwise it is a second 64-bit value. */
static void
emit_wide_helper64(FILE *out, struct ir_func *fn, struct ir_insn *i,
                   const char *name, int shift)
{
    char w[24], d[24];
    int k, bytes;

    if (shift) {
        const char *cnt = rs(out, fn, i->b, 0);
        fprintf(out, "\tdect %s\n\tmov %s, *%s\n", SP, cnt, SP);
        bytes = 2;
    } else {
        for (k = 3; k >= 0; k--)
            fprintf(out, "\tmov %s, r0\n\tdect %s\n\tmov r0, *%s\n",
                    llw(fn, i->b, k, w), SP, SP);
        bytes = 8;
    }
    for (k = 3; k >= 0; k--)
        fprintf(out, "\tmov %s, r0\n\tdect %s\n\tmov r0, *%s\n",
                llw(fn, i->a, k, w), SP, SP);
    bytes += 8;
    fprintf(out, "\tbl @%s\n", name);
    fprintf(out, "\tai %s, %d\n", SP, bytes);
    /* result in R1:R2:R12:R13, high word first */
    for (k = 0; k < 4; k++)
        fprintf(out, "\tmov %s, %s\n", ret64_regs[k], llw(fn, i->dst, k, d));
}

/****************************************************************
 * Soft-float.  The 9995 has no FPU, so a float value is an integer bit
 * pattern and every float op is a call into runtime/softfloat.c: a single
 * (f32) is a two-word value carried like a long, a double (f64) four words
 * like a long long.  The helpers are built by this same compiler and preserve
 * R3..R8, so a call is safe mid-selection.  Arguments go on the stack high
 * word first (the C ABI); results come back in R1:R2[:R12:R13], or R1 for an
 * int-returning compare or conversion.
 ****************************************************************/

/* push a two-word operand (f32, or a 32-bit int), high word first */
static int
sf_push2(FILE *out, struct ir_func *fn, int t)
{
    const char *hi, *lo;
    rs64(out, fn, t, &hi, &lo, "r1", "r2");
    fprintf(out, "\tdect %s\n\tmov %s, *%s\n", SP, lo, SP);
    fprintf(out, "\tdect %s\n\tmov %s, *%s\n", SP, hi, SP);
    return 4;
}

/* push a four-word (f64) operand, high word first */
static int
sf_push4(FILE *out, struct ir_func *fn, int t)
{
    char w[24];
    int k;
    for (k = 3; k >= 0; k--)
        fprintf(out, "\tmov %s, r0\n\tdect %s\n\tmov r0, *%s\n",
                llw(fn, t, k, w), SP, SP);
    return 8;
}

/* read R1:R2 into a two-word (f32) destination */
static void
sf_ret2(FILE *out, struct ir_func *fn, int dst)
{
    const char *dh, *dl;
    rd64(fn, dst, &dh, &dl, "r1", "r2");
    if (strcmp(dh, "r1") != 0) fprintf(out, "\tmov r1, %s\n", dh);
    if (strcmp(dl, "r2") != 0) fprintf(out, "\tmov r2, %s\n", dl);
    wd64(out, fn, dst, dh, dl);
}

/* read R1:R2:R12:R13 into a four-word (f64) destination */
static void
sf_ret4(FILE *out, struct ir_func *fn, int dst)
{
    char w[24];
    int k;
    for (k = 0; k < 4; k++)
        fprintf(out, "\tmov %s, %s\n", ret64_regs[k], llw(fn, dst, k, w));
}

/* read the low word R2 of a 32-bit result into a one-word (int) destination */
static void
sf_ret_int(FILE *out, struct ir_func *fn, int dst)
{
    const char *sd = rd(fn, dst, 0);
    if (strcmp(sd, "r2") != 0) fprintf(out, "\tmov r2, %s\n", sd);
    wd(out, fn, dst, sd);
}

static void
sf_call(FILE *out, const char *name, int argbytes)
{
    fprintf(out, "\tbl @%s\n", name);
    if (argbytes)
        fprintf(out, "\tai %s, %d\n", SP, argbytes);
}

/* a float compare: push both operands, call, read the 0/1 int result from R1 */
static void
emit_fcmp(FILE *out, struct ir_func *fn, struct ir_insn *i,
          const char *dname, const char *fname)
{
    int f64 = i->imm != FWIDTH_F32, bytes;
    const char *sd;
    /* push b first then a, so a lands at the lower address (arg 0); keep the
       two pushes in separate statements -- the order of side effects across a
       '+' is unspecified in C */
    if (f64) {
        bytes = sf_push4(out, fn, i->b);
        bytes += sf_push4(out, fn, i->a);
    } else {
        bytes = sf_push2(out, fn, i->b);
        bytes += sf_push2(out, fn, i->a);
    }
    sf_call(out, f64 ? dname : fname, bytes);
    sd = rd(fn, i->dst, 0);                 /* int 0/1 in R1 */
    if (strcmp(sd, "r1") != 0) fprintf(out, "\tmov r1, %s\n", sd);
    wd(out, fn, i->dst, sd);
}

/* FNEG / FABS: flip or clear the sign bit (bit 15 of word 0, the most
   significant word in the big-endian layout); the other words copy through. */
static void
emit_fsign(FILE *out, struct ir_func *fn, struct ir_insn *i, int isneg)
{
    int nw = is64(i->dst) ? 4 : 2, k;
    char s[24], d[24];
    if (is64(i->dst)) {
        /* f64: four words in cells */
        fprintf(out, "\tmov %s, r0\n", llw(fn, i->a, 0, s));
        if (isneg)
            fprintf(out, "\tli r1, -32768\n\txor r1, r0\n");
        else
            fprintf(out, "\tandi r0, 32767\n");
        fprintf(out, "\tmov r0, %s\n", llw(fn, i->dst, 0, d));
        for (k = 1; k < 4; k++)
            fprintf(out, "\tmov %s, r0\n\tmov r0, %s\n",
                    llw(fn, i->a, k, s), llw(fn, i->dst, k, d));
        return;
    }
    /* f32: two words via the pair accessors */
    {
        const char *ah, *al, *dh, *dl;
        rs64(out, fn, i->a, &ah, &al, "r1", "r2");
        rd64(fn, i->dst, &dh, &dl, "r12", "r13");
        if (strcmp(dl, al) != 0) fprintf(out, "\tmov %s, %s\n", al, dl);
        if (strcmp(dh, ah) != 0) fprintf(out, "\tmov %s, %s\n", ah, dh);
        if (isneg)
            fprintf(out, "\tli r0, -32768\n\txor r0, %s\n", dh);
        else
            fprintf(out, "\tandi %s, 32767\n", dh);
        wd64(out, fn, i->dst, dh, dl);
    }
    (void)nw;
}

/* Load word `idx` of the 64-bit source temp `a` into `reg`, or the fill value
   (zero, or the sign word in R2 for an arithmetic right shift) when idx is out
   of the 0..3 range. */
static void
ll_load_word(FILE *out, struct ir_func *fn, int a, int idx, const char *reg,
             const char *sgn)
{
    char buf[24];
    if (idx >= 0 && idx <= 3)
        fprintf(out, "\tmov %s, %s\n", llw(fn, a, idx, buf), reg);
    else if (sgn)
        fprintf(out, "\tmov %s, %s\n", sgn, reg);
    else
        fprintf(out, "\tclr %s\n", reg);
}

/* dst = a shifted by the constant count c (0..63).  left selects direction;
   arith selects sign fill on a right shift.  Four-word big-endian value, built
   word by word so the soft64.c shift helpers (whose own shifts are by
   constants) never need to call themselves. */
static void
emit_shift64_const(FILE *out, struct ir_func *fn, struct ir_insn *i,
                   int left, int arith, int c)
{
    char d[24];
    const char *sgn = NULL;
    int ws, bs, j;

    c &= 63;
    ws = c / 16;
    bs = c % 16;
    if (!left && arith) {
        /* sign word (0x0000 or 0xffff) from the top of the source, into R2 */
        fprintf(out, "\tmov %s, r2\n\tsra r2, 15\n", llw(fn, i->a, 0, d));
        sgn = "r2";
    }
    for (j = 0; j < 4; j++) {
        int pidx = left ? j + ws : j - ws;         /* primary source word */
        int sidx = left ? pidx + 1 : pidx - 1;     /* secondary source word */
        ll_load_word(out, fn, i->a, pidx, "r0", sgn);
        if (bs != 0) {
            /* primary word: shift logically; a right shift's sign fill arrives
               through the secondary (sgn) term, so srl is right in both cases */
            fprintf(out, "\t%s r0, %d\n", left ? "sla" : "srl", bs);
            ll_load_word(out, fn, i->a, sidx, "r1", sgn);
            fprintf(out, "\t%s r1, %d\n", left ? "srl" : "sla", 16 - bs);
            fprintf(out, "\tsoc r1, r0\n");
        }
        fprintf(out, "\tmov r0, %s\n", llw(fn, i->dst, j, d));
    }
}

static void
emit_insn(FILE *out, struct ir_func *fn, struct ir_insn *i)
{
    switch (i->op) {
    case IR_NOP:
    case IR_FUNC:
    case IR_ENDF:
    case IR_LOC:
        break;

    case IR_ASM:
        if (i->asm_info)
            die("tms9995: extended asm not yet supported");
        fprintf(out, "%s\n", i->sym);
        break;

    case IR_LABEL:
        fprintf(out, ".L%d_%d:\n", label_prefix, i->label);
        break;

    case IR_LIC: {
        const char *sd = rd(fn, i->dst, 0);
        fprintf(out, "\tli %s, %d\n", sd, (int)(i->imm & 0xFFFF));
        wd(out, fn, i->dst, sd);
        break;
    }

    case IR_MOV: {
        const char *sa = rs(out, fn, i->a, 0);
        const char *sd = rd(fn, i->dst, 0);
        if (strcmp(sa, sd) != 0)
            fprintf(out, "\tmov %s, %s\n", sa, sd);
        wd(out, fn, i->dst, sd);
        break;
    }

    case IR_LEA: {
        const char *sd = rd(fn, i->dst, 0);
        fprintf(out, "\tli %s, %s\n", sd, i->sym);
        wd(out, fn, i->dst, sd);
        break;
    }

    case IR_LABADDR: {
        const char *sd = rd(fn, i->dst, 0);
        fprintf(out, "\tli %s, .L%d_%d\n", sd, label_prefix, i->label);
        wd(out, fn, i->dst, sd);
        break;
    }

    case IR_ADL: {
        const char *sd = rd(fn, i->dst, 0);
        int off = slot_offset(fn, i->slot);
        fprintf(out, "\tmov %s, %s\n", FP, sd);
        if (off)
            fprintf(out, "\tai %s, %d\n", sd, off);
        wd(out, fn, i->dst, sd);
        break;
    }

    case IR_ADD: emit_binop(out, fn, i, "a"); break;
    case IR_SUB: emit_binop(out, fn, i, "s"); break;
    case IR_OR:  emit_binop(out, fn, i, "soc"); break;
    case IR_XOR: emit_binop(out, fn, i, "xor"); break;
    case IR_AND: emit_and(out, fn, i); break;
    case IR_MUL: emit_mul(out, fn, i); break;

    case IR_SHL:  emit_shift(out, fn, i, "sla"); break;
    case IR_SHRS: emit_shift(out, fn, i, "sra"); break;
    case IR_SHRU: emit_shift(out, fn, i, "srl"); break;

    case IR_DIVS: emit_divmod(out, fn, i, 1, 0); break;
    case IR_DIVU: emit_divmod(out, fn, i, 0, 0); break;
    case IR_MODS: emit_divmod(out, fn, i, 1, 1); break;
    case IR_MODU: emit_divmod(out, fn, i, 0, 1); break;

    case IR_NEG: emit_unop(out, fn, i, "neg"); break;
    case IR_NOT: emit_unop(out, fn, i, "inv"); break;

    /* Register-to-register sub-word extension (scalar promotion). A half is
       already the full 16-bit register, so SEXTH/ZEXTH are plain moves; a byte
       lives in the low 8 bits and is extended by a shift pair or a mask. */
    case IR_SEXTB: case IR_ZEXTB:
    case IR_SEXTH: case IR_ZEXTH: {
        const char *sa = rs(out, fn, i->a, 0);
        const char *sd = rd(fn, i->dst, 0);
        if (strcmp(sa, sd) != 0)
            fprintf(out, "\tmov %s, %s\n", sa, sd);
        if (i->op == IR_SEXTB)
            fprintf(out, "\tsla %s, 8\n\tsra %s, 8\n", sd, sd);
        else if (i->op == IR_ZEXTB)
            fprintf(out, "\tandi %s, 255\n", sd);
        wd(out, fn, i->dst, sd);
        break;
    }

    case IR_CMPEQ:  emit_cmp(out, fn, i, "jeq", 0, 1); break;
    case IR_CMPNE:  emit_cmp(out, fn, i, "jne", 0, 1); break;
    case IR_CMPLTU: emit_cmp(out, fn, i, "jl",  0, 1); break;
    case IR_CMPGTU: emit_cmp(out, fn, i, "jh",  0, 1); break;
    case IR_CMPLEU: emit_cmp(out, fn, i, "jle", 0, 1); break;
    case IR_CMPGEU: emit_cmp(out, fn, i, "jhe", 0, 1); break;
    case IR_CMPGTS: emit_cmp(out, fn, i, "jgt", 0, 1); break;
    case IR_CMPLTS: emit_cmp(out, fn, i, "jgt", 1, 1); break;   /* b >s a */
    case IR_CMPGES: emit_cmp(out, fn, i, "jgt", 1, 0); break;   /* !(b >s a) */
    case IR_CMPLES: emit_cmp(out, fn, i, "jgt", 0, 0); break;   /* !(a >s b) */

    /* IR_LW/IR_SW are the natural-word load/store.  On this 16-bit machine the
       natural word is 16 bits, so they behave exactly like IR_LH/IR_SH.  The cc
       and Pascal front ends lower a 16-bit scalar to LH/SH; kpcom emits LW/SW for
       a pointer-width (2-byte) value, so the backend must accept both spellings. */
    case IR_LW:
    case IR_LH: case IR_LHS: {
        const char *sa = rs(out, fn, i->a, 0);
        const char *sd = rd(fn, i->dst, 0);
        fprintf(out, "\tmov *%s, %s\n", sa, sd);
        wd(out, fn, i->dst, sd);
        break;
    }
    case IR_LB: case IR_LBS: {
        const char *sa = rs(out, fn, i->a, 0);
        const char *sd = rd(fn, i->dst, 0);
        fprintf(out, "\tmovb *%s, %s\n", sa, sd);
        fprintf(out, "\t%s %s, 8\n", i->op == IR_LBS ? "sra" : "srl", sd);
        wd(out, fn, i->dst, sd);
        break;
    }
    case IR_SW:
    case IR_SH: {
        const char *sa = rs(out, fn, i->a, 0);   /* address */
        const char *sb = rs(out, fn, i->b, 1);   /* value */
        fprintf(out, "\tmov %s, *%s\n", sb, sa);
        break;
    }
    case IR_SB: {
        const char *sa = rs(out, fn, i->a, 0);   /* address */
        const char *sb = rs(out, fn, i->b, 1);   /* value */
        fprintf(out, "\tmov %s, r0\n\tswpb r0\n\tmovb r0, *%s\n", sb, sa);
        break;
    }

    case IR_LDL: {
        const char *sd = rd(fn, i->dst, 0);
        fprintf(out, "\tmov @%d(%s), %s\n", slot_offset(fn, i->slot), FP, sd);
        wd(out, fn, i->dst, sd);
        break;
    }
    case IR_STL: {
        const char *sa = rs(out, fn, i->a, 0);
        fprintf(out, "\tmov %s, @%d(%s)\n", sa, slot_offset(fn, i->slot), FP);
        break;
    }

    case IR_JMP:
        fprintf(out, "\tjmp .L%d_%d\n", label_prefix, i->label);
        break;
    case IR_IJMP: {
        const char *sa = rs(out, fn, i->a, 0);
        fprintf(out, "\tmov %s, r12\n\tb *r12\n", sa);
        break;
    }
    case IR_BZ:
    case IR_BNZ: {
        const char *jmp = i->op == IR_BZ ? "jeq" : "jne";
        if (is64(i->a)) {
            /* OR all four words; the final soc leaves EQ set iff the value is
               zero. */
            char w[4][24];
            fprintf(out, "\tmov %s, r0\n", llw(fn, i->a, 0, w[0]));
            fprintf(out, "\tsoc %s, r0\n", llw(fn, i->a, 1, w[1]));
            fprintf(out, "\tsoc %s, r0\n", llw(fn, i->a, 2, w[2]));
            fprintf(out, "\tsoc %s, r0\n", llw(fn, i->a, 3, w[3]));
        } else if (islong(i->a)) {
            const char *hi, *lo;
            rs64(out, fn, i->a, &hi, &lo, "r1", "r2");
            fprintf(out, "\tmov %s, r0\n\tsoc %s, r0\n", hi, lo);
        } else {
            const char *sa = rs(out, fn, i->a, 0);
            fprintf(out, "\tmov %s, %s\n", sa, sa);   /* sets EQ if zero */
        }
        fprintf(out, "\t%s .L%d_%d\n", jmp, label_prefix, i->label);
        break;
    }

    case IR_ARG:
        if (narg >= MAX_ARGS)
            die("tms9995: too many args");
        arg_words[narg] = 1;
        arg_temps[narg++] = i->a;
        break;
    case IR_ARG64:
        if (narg >= MAX_ARGS)
            die("tms9995: too many args");
        arg_words[narg] = is64(i->a) ? 4 : 2;
        arg_temps[narg++] = i->a;
        break;
    case IR_FARG:
        if (narg >= MAX_ARGS)
            die("tms9995: too many args");
        arg_words[narg] = is64(i->a) ? 4 : 2;   /* f64 four words, f32 two */
        arg_temps[narg++] = i->a;
        break;
    case IR_CALL:    emit_call(out, fn, i, 0); break;
    case IR_CALLI:   emit_call(out, fn, i, 1); break;
    case IR_CALL64:  emit_call(out, fn, i, 0); break;
    case IR_CALLI64: emit_call(out, fn, i, 1); break;
    case IR_FCALL:   emit_call(out, fn, i, 0); break;
    case IR_FCALLI:  emit_call(out, fn, i, 1); break;

    case IR_RET:
        emit_epilogue(out, fn);
        break;
    case IR_RETV: {
        const char *sa = rs(out, fn, i->a, 0);
        if (strcmp(sa, "r1") != 0)
            fprintf(out, "\tmov %s, r1\n", sa);
        emit_epilogue(out, fn);
        break;
    }
    case IR_FRETV:
    case IR_RETV64: {
        const char *ah, *al;
        if (is64(i->a)) {
            /* 64-bit (long long or f64) result in R1:R2:R12:R13, high first */
            char w[24];
            int k;
            for (k = 0; k < 4; k++)
                fprintf(out, "\tmov %s, %s\n", llw(fn, i->a, k, w), ret64_regs[k]);
            emit_epilogue(out, fn);
            break;
        }
        rs64(out, fn, i->a, &ah, &al, "r1", "r2");
        /* return in R1:R2; move low first in case the high move would clobber
           the source of the low (ah could be r2 only if al were r1, which the
           pair layout never produces, so plain order is safe) */
        if (strcmp(ah, "r1") != 0)
            fprintf(out, "\tmov %s, r1\n", ah);
        if (strcmp(al, "r2") != 0)
            fprintf(out, "\tmov %s, r2\n", al);
        emit_epilogue(out, fn);
        break;
    }

    case IR_VA_START: {
        /* Point the va_list's overflow_arg_area (field at byte 4 of the
           __va_list_tag) at the first unnamed argument.  Every argument is
           pushed on the caller's stack, so the varargs sit contiguously just
           past the named parameters: FP + 4 + sum(named param slot words).
           __va_arg reads only that field and advances it. */
        const char *sa = rs(out, fn, i->a, 0);
        int nb = 4, k;
        for (k = 0; k < fn->nparams; k++)
            nb += round2(fn->slot_size[k]);
        fprintf(out, "\tmov %s, r0\n", FP);
        fprintf(out, "\tai r0, %d\n", nb);
        fprintf(out, "\tmov r0, @4(%s)\n", sa);
        break;
    }

    /* ---- wide (long, 32-bit) operations ---- */
    case IR_LIC64: {
        const char *dh, *dl;
        if (is64(i->dst)) { emit_lic64_ll(out, fn, i); break; }
        rd64(fn, i->dst, &dh, &dl, "r1", "r2");
        fprintf(out, "\tli %s, %d\n", dh, (int)((i->imm >> 16) & 0xFFFF));
        fprintf(out, "\tli %s, %d\n", dl, (int)(i->imm & 0xFFFF));
        wd64(out, fn, i->dst, dh, dl);
        break;
    }
    case IR_MOV64: {
        const char *ah, *al, *dh, *dl;
        if (is64(i->dst)) { emit_mov64_ll(out, fn, i->dst, i->a); break; }
        rs64(out, fn, i->a, &ah, &al, "r1", "r2");
        rd64(fn, i->dst, &dh, &dl, "r1", "r2");
        if (strcmp(ah, dh) != 0)
            fprintf(out, "\tmov %s, %s\n", ah, dh);
        if (strcmp(al, dl) != 0)
            fprintf(out, "\tmov %s, %s\n", al, dl);
        wd64(out, fn, i->dst, dh, dl);
        break;
    }
    case IR_ADD64:
        if (is64(i->dst)) emit_addsub64_ll(out, fn, i, 1);
        else emit_addsub64(out, fn, i, 1);
        break;
    case IR_SUB64:
        if (is64(i->dst)) emit_addsub64_ll(out, fn, i, 0);
        else emit_addsub64(out, fn, i, 0);
        break;
    case IR_OR64:
        if (is64(i->dst)) emit_logic64_ll(out, fn, i, "soc", 0);
        else emit_logic64(out, fn, i, "soc", 0);
        break;
    case IR_XOR64:
        if (is64(i->dst)) emit_logic64_ll(out, fn, i, "xor", 0);
        else emit_logic64(out, fn, i, "xor", 0);
        break;
    case IR_AND64:
        if (is64(i->dst)) emit_logic64_ll(out, fn, i, NULL, 1);
        else emit_logic64(out, fn, i, NULL, 1);
        break;
    case IR_NEG64: {
        if (is64(i->dst)) { emit_neg64_ll(out, fn, i); break; }
        const char *ah, *al, *dh, *dl;
        int n = ++wide_serial;
        rs64(out, fn, i->a, &ah, &al, "r1", "r2");
        rd64(fn, i->dst, &dh, &dl, "r1", "r2");
        if (strcmp(ah, dh) != 0)
            fprintf(out, "\tmov %s, %s\n", ah, dh);
        if (strcmp(al, dl) != 0)
            fprintf(out, "\tmov %s, %s\n", al, dl);
        fprintf(out, "\tinv %s\n\tinv %s\n\tinc %s\n", dh, dl, dl);
        fprintf(out, "\tjnc .Lw%d\n\tinc %s\n.Lw%d:\n", n, dh, n);
        wd64(out, fn, i->dst, dh, dl);
        break;
    }

    case IR_MUL64:
        if (is64(i->dst)) emit_wide_helper64(out, fn, i, "__muldi3", 0);
        else emit_wide_helper(out, fn, i, "__mulsi3", 0);
        break;
    case IR_DIVS64:
        if (is64(i->dst)) emit_wide_helper64(out, fn, i, "__divdi3", 0);
        else emit_wide_helper(out, fn, i, "__divsi3", 0);
        break;
    case IR_DIVU64:
        if (is64(i->dst)) emit_wide_helper64(out, fn, i, "__udivdi3", 0);
        else emit_wide_helper(out, fn, i, "__udivsi3", 0);
        break;
    case IR_MODS64:
        if (is64(i->dst)) emit_wide_helper64(out, fn, i, "__moddi3", 0);
        else emit_wide_helper(out, fn, i, "__modsi3", 0);
        break;
    case IR_MODU64:
        if (is64(i->dst)) emit_wide_helper64(out, fn, i, "__umoddi3", 0);
        else emit_wide_helper(out, fn, i, "__umodsi3", 0);
        break;
    case IR_SHL64:
        if (!is64(i->dst)) emit_wide_helper(out, fn, i, "__ashlsi3", 1);
        else if (g_isconst && i->b >= 0 && g_isconst[i->b])
            emit_shift64_const(out, fn, i, 1, 0, g_constval[i->b]);
        else emit_wide_helper64(out, fn, i, "__ashldi3", 1);
        break;
    case IR_SHRS64:
        if (!is64(i->dst)) emit_wide_helper(out, fn, i, "__ashrsi3", 1);
        else if (g_isconst && i->b >= 0 && g_isconst[i->b])
            emit_shift64_const(out, fn, i, 0, 1, g_constval[i->b]);
        else emit_wide_helper64(out, fn, i, "__ashrdi3", 1);
        break;
    case IR_SHRU64:
        if (!is64(i->dst)) emit_wide_helper(out, fn, i, "__lshrsi3", 1);
        else if (g_isconst && i->b >= 0 && g_isconst[i->b])
            emit_shift64_const(out, fn, i, 0, 0, g_constval[i->b]);
        else emit_wide_helper64(out, fn, i, "__lshrdi3", 1);
        break;

/* kind for the ordered (GT/GE/LT/LE) forms carries a marker bit (REL) so it can
   never collide with EQ (0) or NE (1); the low bits stay signed<<2|orequal<<1|swap
   and both emitters mask the marker off when decoding. */
#define REL (1 << 3)
#define CMP64(k) do { if (is64(i->a) || is64(i->b)) emit_cmp64_ll(out, fn, i, (k)); \
                       else emit_cmp64(out, fn, i, (k)); } while (0)
    case IR_CMP64EQ:  CMP64(0); break;
    case IR_CMP64NE:  CMP64(1); break;
    case IR_CMP64GTS: CMP64(REL | (1 << 2) | (0 << 1) | 0); break;
    case IR_CMP64GES: CMP64(REL | (1 << 2) | (1 << 1) | 0); break;
    case IR_CMP64LTS: CMP64(REL | (1 << 2) | (0 << 1) | 1); break;
    case IR_CMP64LES: CMP64(REL | (1 << 2) | (1 << 1) | 1); break;
    case IR_CMP64GTU: CMP64(REL | (0 << 2) | (0 << 1) | 0); break;
    case IR_CMP64GEU: CMP64(REL | (0 << 2) | (1 << 1) | 0); break;
    case IR_CMP64LTU: CMP64(REL | (0 << 2) | (0 << 1) | 1); break;
    case IR_CMP64LEU: CMP64(REL | (0 << 2) | (1 << 1) | 1); break;
#undef CMP64
#undef REL

    case IR_SEXT64: case IR_ZEXT64: {
        const char *sa;
        const char *dh, *dl;
        char d[24];
        int sgn = i->op == IR_SEXT64;
        if (is64(i->dst)) {
            sa = rs(out, fn, i->a, 0);              /* int source */
            fprintf(out, "\tmov %s, %s\n", sa, llw(fn, i->dst, 3, d));
            if (sgn)
                fprintf(out, "\tmov %s, r0\n\tsra r0, 15\n", sa);
            else
                fprintf(out, "\tclr r0\n");
            fprintf(out, "\tmov r0, %s\n", llw(fn, i->dst, 2, d));
            fprintf(out, "\tmov r0, %s\n", llw(fn, i->dst, 1, d));
            fprintf(out, "\tmov r0, %s\n", llw(fn, i->dst, 0, d));
            break;
        }
        sa = rs(out, fn, i->a, 0);
        rd64(fn, i->dst, &dh, &dl, "r1", "r2");
        if (strcmp(sa, dl) != 0)
            fprintf(out, "\tmov %s, %s\n", sa, dl);
        if (sgn)
            fprintf(out, "\tmov %s, %s\n\tsra %s, 15\n", dl, dh, dh);
        else
            fprintf(out, "\tclr %s\n", dh);
        wd64(out, fn, i->dst, dh, dl);
        break;
    }
    case IR_TRUNC64: {
        const char *ah, *al, *sd;
        char a[24];
        if (is64(i->a)) {                           /* 64-bit source -> int */
            sd = rd(fn, i->dst, 0);
            fprintf(out, "\tmov %s, %s\n", llw(fn, i->a, 3, a), sd);
            wd(out, fn, i->dst, sd);
            break;
        }
        rs64(out, fn, i->a, &ah, &al, "r1", "r2");
        sd = rd(fn, i->dst, 0);
        if (strcmp(al, sd) != 0)
            fprintf(out, "\tmov %s, %s\n", al, sd);
        wd(out, fn, i->dst, sd);
        break;
    }
    /* long (32-bit pair) -> long long (64-bit): the two source words become the
       low half; the high half is the sign (SEXTW64) or zero (ZEXTW64). */
    case IR_SEXTW64: case IR_ZEXTW64: {
        const char *ah, *al;
        char d[24];
        rs64(out, fn, i->a, &ah, &al, "r1", "r2");
        fprintf(out, "\tmov %s, %s\n", al, llw(fn, i->dst, 3, d));
        fprintf(out, "\tmov %s, %s\n", ah, llw(fn, i->dst, 2, d));
        if (i->op == IR_SEXTW64)
            fprintf(out, "\tmov %s, r0\n\tsra r0, 15\n", ah);
        else
            fprintf(out, "\tclr r0\n");
        fprintf(out, "\tmov r0, %s\n", llw(fn, i->dst, 1, d));
        fprintf(out, "\tmov r0, %s\n", llw(fn, i->dst, 0, d));
        break;
    }
    /* long long (64-bit) -> long (32-bit pair): keep the low two words. */
    case IR_TRUNCW64: {
        const char *dh, *dl;
        char a[24];
        rd64(fn, i->dst, &dh, &dl, "r1", "r2");
        fprintf(out, "\tmov %s, %s\n", llw(fn, i->a, 2, a), dh);
        fprintf(out, "\tmov %s, %s\n", llw(fn, i->a, 3, a), dl);
        wd64(out, fn, i->dst, dh, dl);
        break;
    }

    case IR_LD64: {
        const char *sa;
        const char *dh, *dl;
        char d[24];
        int k;
        if (is64(i->dst)) {
            sa = rs(out, fn, i->a, 0);              /* address */
            for (k = 0; k < 4; k++)
                fprintf(out, "\tmov @%d(%s), r0\n\tmov r0, %s\n",
                        2 * k, sa, llw(fn, i->dst, k, d));
            break;
        }
        sa = rs(out, fn, i->a, 0);
        rd64(fn, i->dst, &dh, &dl, "r1", "r2");
        /* If the destination high word aliases the address register, load the
           low word first so the pointer survives for the second load. */
        if (strcmp(sa, dh) == 0)
            fprintf(out, "\tmov @2(%s), %s\n\tmov *%s, %s\n", sa, dl, sa, dh);
        else
            fprintf(out, "\tmov *%s, %s\n\tmov @2(%s), %s\n", sa, dh, sa, dl);
        wd64(out, fn, i->dst, dh, dl);
        break;
    }
    case IR_ST64: {
        const char *sa;
        const char *bh, *bl;
        char b[24];
        int k;
        if (is64(i->b)) {
            sa = rs(out, fn, i->a, 0);              /* address */
            for (k = 0; k < 4; k++)
                fprintf(out, "\tmov %s, r0\n\tmov r0, @%d(%s)\n",
                        llw(fn, i->b, k, b), 2 * k, sa);
            break;
        }
        sa = rs(out, fn, i->a, 0);                  /* address */
        rs64(out, fn, i->b, &bh, &bl, "r12", "r13");     /* value */
        fprintf(out, "\tmov %s, *%s\n\tmov %s, @2(%s)\n", bh, sa, bl, sa);
        break;
    }
    case IR_LDL64: {
        const char *dh, *dl;
        int off = slot_offset(fn, i->slot);
        char d[24];
        int k;
        if (is64(i->dst)) {
            for (k = 0; k < 4; k++)
                fprintf(out, "\tmov @%d(%s), r0\n\tmov r0, %s\n",
                        off + 2 * k, FP, llw(fn, i->dst, k, d));
            break;
        }
        rd64(fn, i->dst, &dh, &dl, "r1", "r2");
        fprintf(out, "\tmov @%d(%s), %s\n\tmov @%d(%s), %s\n",
                off, FP, dh, off + 2, FP, dl);
        wd64(out, fn, i->dst, dh, dl);
        break;
    }
    case IR_STL64: {
        const char *ah, *al;
        int off = slot_offset(fn, i->slot);
        char a[24];
        int k;
        if (is64(i->a)) {
            for (k = 0; k < 4; k++)
                fprintf(out, "\tmov %s, r0\n\tmov r0, @%d(%s)\n",
                        llw(fn, i->a, k, a), off + 2 * k, FP);
            break;
        }
        rs64(out, fn, i->a, &ah, &al, "r1", "r2");
        fprintf(out, "\tmov %s, @%d(%s)\n\tmov %s, @%d(%s)\n",
                ah, off, FP, al, off + 2, FP);
        break;
    }

    /* ---- soft-float: every op is a runtime/softfloat.c helper call ---- */
    case IR_FADD:
        if (i->imm == FWIDTH_F32) emit_wide_helper(out, fn, i, "__skj_fadd", 0);
        else emit_wide_helper64(out, fn, i, "__skj_dadd", 0);
        break;
    case IR_FSUB:
        if (i->imm == FWIDTH_F32) emit_wide_helper(out, fn, i, "__skj_fsub", 0);
        else emit_wide_helper64(out, fn, i, "__skj_dsub", 0);
        break;
    case IR_FMUL:
        if (i->imm == FWIDTH_F32) emit_wide_helper(out, fn, i, "__skj_fmul", 0);
        else emit_wide_helper64(out, fn, i, "__skj_dmul", 0);
        break;
    case IR_FDIV:
        if (i->imm == FWIDTH_F32) emit_wide_helper(out, fn, i, "__skj_fdiv", 0);
        else emit_wide_helper64(out, fn, i, "__skj_ddiv", 0);
        break;

    case IR_FNEG: emit_fsign(out, fn, i, 1); break;
    case IR_FABS: emit_fsign(out, fn, i, 0); break;

    case IR_FCMPEQ: emit_fcmp(out, fn, i, "__skj_dcmpeq", "__skj_fcmpeq"); break;
    case IR_FCMPLT: emit_fcmp(out, fn, i, "__skj_dcmplt", "__skj_fcmplt"); break;
    case IR_FCMPLE: emit_fcmp(out, fn, i, "__skj_dcmple", "__skj_fcmple"); break;

    case IR_ITOF: {
        /* a 16-bit int sign-extended to the 32-bit arg si2f/si2d expect */
        const char *sa = rs(out, fn, i->a, 0);
        fprintf(out, "\tmov %s, r2\n\tmov r2, r1\n\tsra r1, 15\n", sa);
        fprintf(out, "\tdect %s\n\tmov r2, *%s\n", SP, SP);   /* low word */
        fprintf(out, "\tdect %s\n\tmov r1, *%s\n", SP, SP);   /* high word */
        if (i->imm == FWIDTH_F32) {
            sf_call(out, "__skj_si2f", 4);
            sf_ret2(out, fn, i->dst);
        } else {
            sf_call(out, "__skj_si2d", 4);
            sf_ret4(out, fn, i->dst);
        }
        break;
    }

    case IR_FTOI: {
        /* f2si/d2si return a 32-bit int in R1:R2; the dst is a 16-bit int */
        int bytes = i->imm == FWIDTH_F32 ? sf_push2(out, fn, i->a)
                                         : sf_push4(out, fn, i->a);
        sf_call(out, i->imm == FWIDTH_F32 ? "__skj_f2si" : "__skj_d2si", bytes);
        sf_ret_int(out, fn, i->dst);
        break;
    }

    case IR_F32TOF64: {                     /* single -> double */
        int bytes = sf_push2(out, fn, i->a);
        sf_call(out, "__skj_extendsfdf2", bytes);
        sf_ret4(out, fn, i->dst);
        break;
    }
    case IR_F64TOF32: {                     /* double -> single */
        int bytes = sf_push4(out, fn, i->a);
        sf_call(out, "__skj_truncdfsf2", bytes);
        sf_ret2(out, fn, i->dst);
        break;
    }

    case IR_FLDL: {                         /* load float from a local slot */
        int off = slot_offset(fn, i->slot);
        char d[24];
        int k;
        if (is64(i->dst)) {
            for (k = 0; k < 4; k++)
                fprintf(out, "\tmov @%d(%s), r0\n\tmov r0, %s\n",
                        off + 2 * k, FP, llw(fn, i->dst, k, d));
        } else {
            const char *dh, *dl;
            rd64(fn, i->dst, &dh, &dl, "r1", "r2");
            fprintf(out, "\tmov @%d(%s), %s\n\tmov @%d(%s), %s\n",
                    off, FP, dh, off + 2, FP, dl);
            wd64(out, fn, i->dst, dh, dl);
        }
        break;
    }
    case IR_FSTL: {                         /* store float to a local slot */
        int off = slot_offset(fn, i->slot);
        char s[24];
        int k;
        if (is64(i->a)) {
            for (k = 0; k < 4; k++)
                fprintf(out, "\tmov %s, r0\n\tmov r0, @%d(%s)\n",
                        llw(fn, i->a, k, s), off + 2 * k, FP);
        } else {
            const char *ah, *al;
            rs64(out, fn, i->a, &ah, &al, "r1", "r2");
            fprintf(out, "\tmov %s, @%d(%s)\n\tmov %s, @%d(%s)\n",
                    ah, off, FP, al, off + 2, FP);
        }
        break;
    }

    case IR_FLD: {                          /* load float through a pointer */
        const char *sa = rs(out, fn, i->a, 0);
        char d[24];
        int k;
        if (is64(i->dst)) {
            for (k = 0; k < 4; k++)
                fprintf(out, "\tmov @%d(%s), r0\n\tmov r0, %s\n",
                        2 * k, sa, llw(fn, i->dst, k, d));
        } else {
            const char *dh, *dl;
            rd64(fn, i->dst, &dh, &dl, "r1", "r2");
            /* load the non-aliasing word first (see IR_LD64) */
            if (strcmp(sa, dh) == 0)
                fprintf(out, "\tmov @2(%s), %s\n\tmov *%s, %s\n", sa, dl, sa, dh);
            else
                fprintf(out, "\tmov *%s, %s\n\tmov @2(%s), %s\n", sa, dh, sa, dl);
            wd64(out, fn, i->dst, dh, dl);
        }
        break;
    }
    case IR_FSD: {                          /* store float through a pointer */
        const char *sa = rs(out, fn, i->a, 0);
        char s[24];
        int k;
        if (is64(i->b)) {
            for (k = 0; k < 4; k++)
                fprintf(out, "\tmov %s, r0\n\tmov r0, @%d(%s)\n",
                        llw(fn, i->b, k, s), 2 * k, sa);
        } else {
            const char *bh, *bl;
            rs64(out, fn, i->b, &bh, &bl, "r12", "r13");
            fprintf(out, "\tmov %s, *%s\n\tmov %s, @2(%s)\n", bh, sa, bl, sa);
        }
        break;
    }

    case IR_FLS: {                          /* load single from memory -> double */
        const char *sa = rs(out, fn, i->a, 0);
        fprintf(out, "\tmov @2(%s), r0\n\tdect %s\n\tmov r0, *%s\n", sa, SP, SP);
        fprintf(out, "\tmov *%s, r0\n\tdect %s\n\tmov r0, *%s\n", sa, SP, SP);
        sf_call(out, "__skj_extendsfdf2", 4);
        sf_ret4(out, fn, i->dst);
        break;
    }
    case IR_FSS: {                          /* double -> single, store */
        int bytes = sf_push4(out, fn, i->b);
        const char *sa;
        sf_call(out, "__skj_truncdfsf2", bytes);   /* f32 bits in R1:R2 */
        sa = addr_after_call(out, fn, i->a);        /* reload, not into R1:R2 */
        fprintf(out, "\tmov r1, *%s\n\tmov r2, @2(%s)\n", sa, sa);
        break;
    }

    case IR_FLH: {                          /* load half -> double */
        const char *sa = rs(out, fn, i->a, 0);
        fprintf(out, "\tmov *%s, r0\n\tdect %s\n\tmov r0, *%s\n", sa, SP, SP);
        sf_call(out, "__skj_extendhfsf", 2);        /* f32 bits in R1:R2 */
        fprintf(out, "\tdect %s\n\tmov r2, *%s\n", SP, SP);
        fprintf(out, "\tdect %s\n\tmov r1, *%s\n", SP, SP);
        sf_call(out, "__skj_extendsfdf2", 4);
        sf_ret4(out, fn, i->dst);
        break;
    }
    case IR_FSH: {                          /* double -> half, store */
        int bytes = sf_push4(out, fn, i->b);
        const char *sa;
        sf_call(out, "__skj_truncdfsf2", bytes);    /* f32 bits in R1:R2 */
        fprintf(out, "\tdect %s\n\tmov r2, *%s\n", SP, SP);
        fprintf(out, "\tdect %s\n\tmov r1, *%s\n", SP, SP);
        sf_call(out, "__skj_truncsfhf", 4);         /* half (16 bits) in R1 */
        sa = addr_after_call(out, fn, i->a);        /* reload, not into R1 */
        fprintf(out, "\tmov r1, *%s\n", sa);
        break;
    }

    default:
        die("tms9995: unhandled IR op %d", i->op);
    }
}

/****************************************************************
 * Functions and globals
 ****************************************************************/

static void
emit_function(FILE *out, struct ir_func *fn)
{
    struct ir_insn *i, *last = NULL;
    int *w64;

    narg = 0;
    label_prefix++;

    /* per-temp "is a 64-bit long long" map; wide ops consult it (via is64) to
       pick four-word code over two-word code */
    w64 = fn->ntemps > 0
          ? arena_zalloc(fn->arena, fn->ntemps * sizeof(int)) : NULL;
    if (w64)
        tms9995_wide64_map(fn, w64);
    g_w64 = w64;

    /* per-temp "is a two-word value (32-bit long or f32)" map, built the way
       the allocator splits the classes: any float or i64-family definition is a
       pair-class temp, minus the long long temps that w64 marks. BZ/BNZ consult
       it to OR every word of a multi-word operand before branching. */
    g_islong = fn->ntemps > 0
               ? arena_zalloc(fn->arena, fn->ntemps * sizeof(int)) : NULL;
    if (g_islong) {
        for (i = fn->head; i; i = i->next)
            if ((ir_op_is_float_def(i->op) || ir_op_is_i64_def(i->op)) &&
                i->dst >= 0 && i->dst < fn->ntemps)
                g_islong[i->dst] = 1;
    }

    /* constant map: temps defined by a plain IR_LIC, for the inline constant
       64-bit shift path */
    if (fn->ntemps > 0) {
        g_isconst = arena_zalloc(fn->arena, fn->ntemps * sizeof(unsigned char));
        g_constval = arena_zalloc(fn->arena, fn->ntemps * sizeof(int));
        for (i = fn->head; i; i = i->next)
            if (i->op == IR_LIC && i->dst >= 0 && i->dst < fn->ntemps) {
                g_isconst[i->dst] = 1;
                g_constval[i->dst] = (int)i->imm;
            }
    } else {
        g_isconst = NULL;
        g_constval = NULL;
    }

    fprintf(out, "\n\t.text\n");
    if (!fn->is_local)
        fprintf(out, "\t.globl %s\n", fn->name);
    emit_aliases_for(out, fn->name);
    fprintf(out, "%s:\n", fn->name);

    /* A naked function carries no compiler frame: no prologue, no epilogue, no
       implicit return.  Only its inline asm is emitted; the body does its own
       return (R1 holds the result, B *R11 returns). */
    if (fn->is_naked) {
        for (i = fn->head; i; i = i->next)
            if (i->op == IR_ASM)
                emit_insn(out, fn, i);
        return;
    }

    emit_prologue(out, fn);
    for (i = fn->head; i; i = i->next) {
        emit_insn(out, fn, i);
        if (i->op != IR_FUNC && i->op != IR_ENDF && i->op != IR_LABEL &&
            i->op != IR_LOC)
            last = i;
    }
    if (!last || (last->op != IR_RET && last->op != IR_RETV))
        emit_epilogue(out, fn);
}

static int
global_elsz(struct ir_global *g)
{
    switch (g->base_type) {
    case IR_I8:  return 1;
    case IR_I16: return 2;
    case IR_I32: return 4;
    case IR_I64: return 8;
    case IR_F32: return 4;
    case IR_F64: return 8;
    case IR_F80: return 16;             /* 80-bit extended in a 16-byte slot */
    default:     return 2;              /* pointer: 16-bit on this target */
    }
}

/* Emit an aggregate global's byte image (struct/union, or an array of one, and
   anything with a designated initializer). Each ir_init places a scalar at a
   byte offset; gaps are zero-filled. Values are big-endian, most significant
   word first, matching the machine and global_elsz's scalar path. */
static void
emit_init_image(FILE *out, struct ir_global *g)
{
    struct ir_init *it;
    int cur = 0, w;

    for (it = g->inits; it; it = it->next) {
        if (it->offset > cur) {
            fprintf(out, "\t.space %d\n", it->offset - cur);
            cur = it->offset;
        }
        if (it->sym) {
            /* a pointer-sized symbol reference (two bytes on this target) */
            if (it->ival)
                fprintf(out, "\t.word %s+%d\n", it->sym, (int)it->ival);
            else
                fprintf(out, "\t.word %s\n", it->sym);
        } else if (it->size == 1) {
            fprintf(out, "\t.byte %d\n", (int)(it->ival & 0xFF));
        } else {
            uint64_t v = (uint64_t)it->ival;
            for (w = it->size / 2 - 1; w >= 0; w--)
                fprintf(out, "\t.word %d\n", (int)((v >> (16 * w)) & 0xFFFF));
        }
        cur += it->size;
    }
    if (g->arr_size > cur)
        fprintf(out, "\t.space %d\n", g->arr_size - cur);
}

static void
emit_globals(FILE *out, struct ir_program *prog)
{
    struct ir_global *g;

    for (g = prog->globals; g; g = g->next) {
        int elsz = global_elsz(g);
        int count = g->arr_size > 0 ? g->arr_size : 1;
        int is_bss = (g->init_count == 0 && !g->init_string && !g->inits);
        int k;

        fprintf(out, "\n\t%s\n", is_bss ? ".bss" : ".data");
        /* Word-align every global.  The TMS9995 drops the low bit of a word
           address, so an odd-aligned initializer copied with word MOV reads
           the wrong bytes; an odd-length string before this label would
           otherwise leave it odd. */
        fprintf(out, "\t.even\n");
        if (!g->is_local)
            fprintf(out, "\t.globl %s\n", g->name);
        emit_aliases_for(out, g->name);
        fprintf(out, "%s:\n", g->name);

        if (is_bss) {
            fprintf(out, "\t.space %d\n", count * elsz);
            continue;
        }
        if (g->inits) {
            emit_init_image(out, g);
            continue;
        }
        if (g->base_type == IR_F80) {
            /* long double: 10 canonical little-endian payload bytes (mantissa
               in init_ivals[0], sign/exp in init_ivals[1]) then 6 zero bytes.
               Bytes, not .word, so the image stays little-endian on this
               big-endian target, matching how runtime/f80.c reads it. */
            unsigned long long mant = (unsigned long long)g->init_ivals[0];
            unsigned se = (unsigned)(g->init_ivals[1] & 0xffff);
            for (k = 0; k < 8; k++)
                fprintf(out, "\t.byte %d\n",
                        (int)((mant >> (8 * k)) & 0xff));
            fprintf(out, "\t.byte %d\n", (int)(se & 0xff));
            fprintf(out, "\t.byte %d\n", (int)((se >> 8) & 0xff));
            fprintf(out, "\t.space 6\n");
            continue;
        }
        if (g->is_strobj) {
            /* A static string object: the {refcount, kind, len, cap} header,
               each a 2-byte word big-endian (the scalar width here), then the
               text and a trailing NUL.  refcount is the static marker (0xffff
               at this width), cap == len (no spare capacity). */
            fprintf(out, "\t.word %d\n", 0xffff);           /* static refcount */
            fprintf(out, "\t.word 1\n");                    /* string kind */
            fprintf(out, "\t.word %d\n", g->init_strlen);   /* byte length */
            fprintf(out, "\t.word %d\n", g->init_strlen);   /* capacity */
            if (g->init_strlen > 0) {
                fprintf(out, "\t.ascii \"");
                for (k = 0; k < g->init_strlen; k++) {
                    unsigned char c = (unsigned char)g->init_string[k];
                    if (c == '\\' || c == '"')
                        fprintf(out, "\\%c", c);
                    else if (c == '\n')
                        fprintf(out, "\\n");
                    else if (c >= 0x20 && c < 0x7f)
                        fputc(c, out);
                    else
                        fprintf(out, "\\%03o", c);
                }
                fprintf(out, "\"\n");
            }
            fprintf(out, "\t.byte 0\n");                    /* trailing NUL */
            continue;
        }
        if (g->init_string) {
            fprintf(out, "\t.ascii \"");
            for (k = 0; k < g->init_strlen; k++) {
                unsigned char c = (unsigned char)g->init_string[k];
                if (c == '\\' || c == '"')
                    fprintf(out, "\\%c", c);
                else if (c == '\n')
                    fprintf(out, "\\n");
                else if (c >= 0x20 && c < 0x7f)
                    fputc(c, out);
                else
                    fprintf(out, "\\%03o", c);
            }
            fprintf(out, "\"\n");
            if (count * elsz > g->init_strlen)
                fprintf(out, "\t.space %d\n", count * elsz - g->init_strlen);
            continue;
        }
        for (k = 0; k < g->init_count; k++) {
            if (g->init_syms && g->init_syms[k]) {
                /* address constant: symbol plus a byte addend */
                if (g->init_ivals[k])
                    fprintf(out, "\t.word %s+%d\n", g->init_syms[k],
                            (int)g->init_ivals[k]);
                else
                    fprintf(out, "\t.word %s\n", g->init_syms[k]);
            } else if (elsz == 1) {
                fprintf(out, "\t.byte %d\n", (int)(g->init_ivals[k] & 0xFF));
            } else {
                /* a multi-word value is big-endian: the most significant word
                   at the lowest address.  One .word per 16 bits, high first. */
                uint64_t v = (uint64_t)g->init_ivals[k];
                int w;
                for (w = elsz / 2 - 1; w >= 0; w--)
                    fprintf(out, "\t.word %d\n",
                            (int)((v >> (16 * w)) & 0xFFFF));
            }
        }
        /* a partial array initializer zero-fills the rest */
        if (count > g->init_count)
            fprintf(out, "\t.space %d\n", (count - g->init_count) * elsz);
    }
}

void
target_emit(FILE *out, struct ir_program *prog)
{
    struct ir_func *fn;

    label_prefix = 0;
    cur_aliases = prog->aliases;
    for (fn = prog->funcs; fn; fn = fn->next)
        emit_function(out, fn);
    emit_globals(out, prog);
}
