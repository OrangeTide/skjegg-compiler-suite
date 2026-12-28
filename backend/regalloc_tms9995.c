/* regalloc_tms9995.c : linear-scan register allocator for the TMS9995.
 *
 * Poletto & Sarkar (1999) linear scan, the same engine the other backends
 * use. The TMS9995 register file is the 16-word workspace; the skjegg C ABI
 * (runtime/start_tms9995.S) carves it up as:
 *
 *   R0        scratch: shift count and the implied MPYS/DIVS pair R0:R1
 *   R1        return value / first spill-reload scratch
 *   R2        second spill-reload scratch
 *   R3..R8    allocatable, callee-saved  -> 6 registers, first = 3
 *   R9        frame pointer
 *   R10       stack pointer (descending)
 *   R11       link register (BL)
 *   R12, R13  address / call-lowering scratch
 *   R14, R15  reserved for wide-integer work
 *
 * An int (and a pointer, both 16-bit) lives in one register. A long (32-bit)
 * and a long long (64-bit) are wider than the register and lower to multi-word
 * code or helper calls; their temps are not given registers yet (num_regs 0
 * for those classes spills them), and the emitter handles the wide ops. The
 * emitter reads fn->temp_reg[t]: >= 0 is a physical register, -1 is spilled at
 * fn->temp_spill[t].
 */

#include "ir.h"
#include "liveness.h"
#include "promote.h"

#include <stdlib.h>

#define INT_NUM_REGS  6
#define INT_FIRST_REG 3

/* A wide (long, 32-bit) temp lives in a register pair carved from the top of
   R3..R8: pair 0 = (R7,R8), pair 1 = (R5,R6), pair 2 = (R3,R4), matching the
   ColdFire allocator's "pairs from the top, singles from the bottom" split. */
#define I64_NUM_PAIRS 3

/* Mark, in w64[], every temp that holds a 64-bit (long long) value: the
   four-word class.  A `long` (32-bit) rides the same *64 opcodes but is only a
   two-word pair, so the two are told apart by ir_insn.wide_bits (64 vs 32/0),
   stamped by cc, except for the three wide-to-wide conversions whose opcode
   alone fixes which side is 64-bit.  Only the 64-bit slot(s) of each op are
   marked: a shift count, a narrow extend source, or a truncate's narrow result
   are not 64-bit and must not be marked.  Shared with the emitter
   (tms9995_emit.c), which needs the same per-temp map to pick two-word vs
   four-word code, so it has external linkage. */
void
tms9995_wide64_map(struct ir_func *fn, int *w64)
{
    struct ir_insn *i;
    int nt = fn->ntemps;

#define MK(t) do { if ((t) >= 0 && (t) < nt) w64[t] = 1; } while (0)
    for (i = fn->head; i; i = i->next) {
        if (i->op == IR_SEXTW64 || i->op == IR_ZEXTW64) {
            MK(i->dst);                     /* 32-bit source -> 64-bit dst */
            continue;
        }
        if (i->op == IR_TRUNCW64) {
            MK(i->a);                       /* 64-bit source -> 32-bit dst */
            continue;
        }
        /* Soft-float: a double (f64) is a four-word value, carried like a
           64-bit long long; a single (f32) is two words, carried like a long
           (handled by the is_i64 pair pool, not marked here).  Each float op's
           f64 temps are marked so the emitter and allocator treat them as the
           wide-64 class.  Width: F32TOF64/FLS/FLH always yield a double,
           F64TOF32 always consumes one, the rest take it from imm. */
        switch (i->op) {
        case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV:
        case IR_FNEG: case IR_FABS:
            if (i->imm != FWIDTH_F32) { MK(i->dst); MK(i->a); MK(i->b); }
            continue;
        case IR_FCMPEQ: case IR_FCMPLT: case IR_FCMPLE:
            if (i->imm != FWIDTH_F32) { MK(i->a); MK(i->b); }  /* dst is int */
            continue;
        case IR_ITOF:                       /* int source -> float dst */
            if (i->imm != FWIDTH_F32) MK(i->dst);
            continue;
        case IR_FTOI:                       /* float source -> int dst */
            if (i->imm != FWIDTH_F32) MK(i->a);
            continue;
        case IR_F32TOF64:                   /* single -> double */
            MK(i->dst);
            continue;
        case IR_F64TOF32:                   /* double -> single */
            MK(i->a);
            continue;
        case IR_FLS:                        /* load single -> double */
        case IR_FLH:                        /* load half -> double */
            MK(i->dst);                     /* a is the address */
            continue;
        case IR_FSS:                        /* double -> single, store */
        case IR_FSH:                        /* double -> half, store */
            MK(i->b);                       /* a is the address */
            continue;
        case IR_FLDL: case IR_FLD: case IR_FCALL: case IR_FCALLI:
            if (i->imm != FWIDTH_F32) MK(i->dst);
            continue;
        case IR_FSTL: case IR_FARG: case IR_FRETV:
            if (i->imm != FWIDTH_F32) MK(i->a);
            continue;
        case IR_FSD:
            if (i->imm != FWIDTH_F32) MK(i->b);  /* a is the address */
            continue;
        default:
            break;
        }
        if (i->wide_bits < 64)
            continue;
        switch (i->op) {
        case IR_ADD64: case IR_SUB64: case IR_MUL64:
        case IR_DIVS64: case IR_DIVU64: case IR_MODS64: case IR_MODU64:
        case IR_AND64: case IR_OR64: case IR_XOR64:
            MK(i->dst); MK(i->a); MK(i->b);
            break;
        case IR_SHL64: case IR_SHRS64: case IR_SHRU64:
            MK(i->dst); MK(i->a);           /* b is a narrow shift count */
            break;
        case IR_NEG64: case IR_MOV64:
            MK(i->dst); MK(i->a);
            break;
        case IR_LIC64: case IR_LD64: case IR_LDL64:
        case IR_CALL64: case IR_CALLI64:
            MK(i->dst);
            break;
        case IR_SEXT64: case IR_ZEXT64:     /* narrow int source -> 64-bit dst */
            MK(i->dst);
            break;
        case IR_TRUNC64:                    /* 64-bit source -> narrow int dst */
            MK(i->a);
            break;
        case IR_CMP64EQ: case IR_CMP64NE:
        case IR_CMP64LTS: case IR_CMP64LES: case IR_CMP64GTS: case IR_CMP64GES:
        case IR_CMP64LTU: case IR_CMP64LEU: case IR_CMP64GTU: case IR_CMP64GEU:
            MK(i->a); MK(i->b);             /* operands wide, dst is an int */
            break;
        case IR_ST64:
            MK(i->b);                       /* a is the address */
            break;
        case IR_STL64: case IR_ARG64: case IR_RETV64:
            MK(i->a);
            break;
        default:
            break;
        }
    }
#undef MK
}

struct interval {
    int temp;
    int start;
    int end;
    int reg;
    int spill;
};

static int
sort_by_start(const void *pa, const void *pb)
{
    const struct interval *a = pa;
    const struct interval *b = pb;

    if (a->start != b->start)
        return a->start - b->start;
    return a->end - b->end;
}

static int
linscan(struct ir_func *fn, int *first_def, int *last_use,
        int *is_class, int num_regs, int first_reg, int spill_size,
        const int *hint)
{
    struct interval *ivs;
    struct interval **active;
    struct arena_mark m;
    int ntemps = fn->ntemps;
    int niv, nactive, nspills;
    int t, k, p, r, w;
    int pool[INT_NUM_REGS];

    m = arena_save(fn->arena);
    ivs = arena_alloc(fn->arena, ntemps * sizeof(*ivs));
    niv = 0;
    for (t = 0; t < ntemps; t++) {
        if (!is_class[t] || first_def[t] < 0)
            continue;
        ivs[niv].temp = t;
        ivs[niv].start = first_def[t];
        ivs[niv].end = last_use[t] >= first_def[t] ? last_use[t] : first_def[t];
        ivs[niv].reg = -1;
        ivs[niv].spill = -1;
        niv++;
    }
    if (niv == 0) {
        arena_release(fn->arena, m);
        return 0;
    }
    if (num_regs == 0) {
        for (p = 0; p < niv; p++) {
            fn->temp_reg[ivs[p].temp] = -1;
            fn->temp_spill[ivs[p].temp] = p * spill_size;
        }
        arena_release(fn->arena, m);
        return niv;
    }

    qsort(ivs, niv, sizeof(*ivs), sort_by_start);
    for (k = 0; k < num_regs; k++)
        pool[k] = 1;
    active = arena_alloc(fn->arena, (num_regs + 1) * sizeof(*active));
    nactive = 0;
    nspills = 0;

    for (p = 0; p < niv; p++) {
        struct interval *iv = &ivs[p];
        int got, ins_at;

        w = 0;
        for (r = 0; r < nactive; r++) {
            if (active[r]->end < iv->start)
                pool[active[r]->reg - first_reg] = 1;
            else
                active[w++] = active[r];
        }
        nactive = w;
        got = -1;

        if (hint && hint[iv->temp] >= 0) {
            for (r = 0; r < nactive; r++) {
                if (active[r]->temp == hint[iv->temp] &&
                    active[r]->end == iv->start && active[r]->reg >= 0) {
                    got = active[r]->reg;
                    for (w = r; w + 1 < nactive; w++)
                        active[w] = active[w + 1];
                    nactive--;
                    break;
                }
            }
        }
        if (got < 0) {
            for (k = 0; k < num_regs; k++) {
                if (pool[k]) {
                    got = k + first_reg;
                    pool[k] = 0;
                    break;
                }
            }
        }
        if (got >= 0) {
            iv->reg = got;
            ins_at = nactive;
            for (r = 0; r < nactive; r++) {
                if (active[r]->end > iv->end) {
                    ins_at = r;
                    break;
                }
            }
            for (r = nactive; r > ins_at; r--)
                active[r] = active[r - 1];
            active[ins_at] = iv;
            nactive++;
        } else {
            struct interval *sp = active[nactive - 1];
            if (sp->end > iv->end) {
                iv->reg = sp->reg;
                sp->reg = -1;
                sp->spill = nspills++ * spill_size;
                nactive--;
                ins_at = nactive;
                for (r = 0; r < nactive; r++) {
                    if (active[r]->end > iv->end) {
                        ins_at = r;
                        break;
                    }
                }
                for (r = nactive; r > ins_at; r--)
                    active[r] = active[r - 1];
                active[ins_at] = iv;
                nactive++;
            } else {
                iv->spill = nspills++ * spill_size;
            }
        }
    }

    for (p = 0; p < niv; p++) {
        fn->temp_reg[ivs[p].temp] = ivs[p].reg;
        fn->temp_spill[ivs[p].temp] = ivs[p].spill;
    }
    arena_release(fn->arena, m);
    return nspills;
}

void
regalloc(struct ir_func *fn)
{
    struct ir_insn *i;
    struct arena_mark m;
    int *first_def, *last_use, *is_float, *is_i64, *is_int, *is_wide64, *hint;
    int ntemps, pos, t;

    ir_promote_slots(fn, 1);

    ntemps = fn->ntemps;
    fn->temp_reg = arena_alloc(fn->arena, ntemps > 0 ? ntemps * sizeof(int) : 1);
    fn->temp_spill = arena_alloc(fn->arena, ntemps > 0 ? ntemps * sizeof(int) : 1);
    for (t = 0; t < ntemps; t++) {
        fn->temp_reg[t] = -1;
        fn->temp_spill[t] = -1;
    }
    if (ntemps == 0) {
        fn->nspills = fn->nfspills = fn->ni64spills = fn->ni64_64spills = 0;
        return;
    }

    m = arena_save(fn->arena);
    first_def = arena_alloc(fn->arena, ntemps * sizeof(int));
    last_use = arena_alloc(fn->arena, ntemps * sizeof(int));
    is_float = arena_zalloc(fn->arena, ntemps * sizeof(int));
    is_i64 = arena_zalloc(fn->arena, ntemps * sizeof(int));
    is_wide64 = arena_zalloc(fn->arena, ntemps * sizeof(int));
    is_int = arena_alloc(fn->arena, ntemps * sizeof(int));
    hint = arena_alloc(fn->arena, ntemps * sizeof(int));
    for (t = 0; t < ntemps; t++)
        hint[t] = -1;

    ir_live_intervals(fn, first_def, last_use);

    /* An IR_ARG operand is live until the consuming call (the emitter defers
       the push), so extend each pending argument's range to its call. */
    enum { RA_MAX_ARGS = 32 };
    int pending[RA_MAX_ARGS];
    int npending = 0;

    pos = 0;
    for (i = fn->head; i; i = i->next, pos++) {
        if (i->dst >= 0 && i->dst < ntemps) {
            /* Soft-float: a float temp has no register class of its own.  It is
               an integer bit pattern carried in the wide classes -- a single
               (f32) like a 32-bit long (the pair pool), a double (f64) like a
               64-bit long long.  Mark it wide here; tms9995_wide64_map below
               promotes the f64 ones to the wide-64 class. */
            if (ir_op_is_float_def(i->op) || ir_op_is_i64_def(i->op))
                is_i64[i->dst] = 1;
        }
        if (i->dst >= 0 && i->dst < ntemps && i->a >= 0 && i->a < ntemps) {
            switch (i->op) {
            case IR_MOV:
            case IR_ADD: case IR_SUB: case IR_MUL:
            case IR_AND: case IR_OR: case IR_XOR:
                hint[i->dst] = i->a;
                break;
            default:
                break;
            }
        }
        if (i->op == IR_ARG || i->op == IR_FARG || i->op == IR_ARG64) {
            if (npending < RA_MAX_ARGS)
                pending[npending++] = i->a;
        } else if (i->op == IR_CALL || i->op == IR_CALLI ||
                   i->op == IR_FCALL || i->op == IR_FCALLI ||
                   i->op == IR_TAILCALL || i->op == IR_TAILCALLI ||
                   i->op == IR_CALL64 || i->op == IR_CALLI64) {
            int k;
            for (k = 0; k < npending; k++)
                if (pending[k] >= 0 && pending[k] < ntemps &&
                    last_use[pending[k]] < pos)
                    last_use[pending[k]] = pos;
            npending = 0;
        }
    }

    /* Split the wide class: a 64-bit long long (is_wide64) is a four-word value
       that does not fit a register pair, so it stays in memory (no registers,
       an eight-byte spill cell), apart from the 32-bit long pairs. */
    tms9995_wide64_map(fn, is_wide64);
    for (t = 0; t < ntemps; t++)
        if (is_wide64[t])
            is_i64[t] = 0;

    for (t = 0; t < ntemps; t++)
        is_int[t] = !is_float[t] && !is_i64[t] && !is_wide64[t];

    /* 64-bit long long temps: no registers, eight-byte spill cells. */
    fn->ni64_64spills = linscan(fn, first_def, last_use, is_wide64, 0, 0, 8, hint);

    /* Wide (long) pairs first, from the top of R3..R8; the int pool is what
       remains from the bottom, so the two never overlap. A wide spill cell is
       two words (4 bytes). Float has no registers (no FPU). */
    fn->ni64spills = linscan(fn, first_def, last_use, is_i64,
                             I64_NUM_PAIRS, 0, 4, hint);
    int max_pair = -1;
    for (t = 0; t < ntemps; t++)
        if (is_i64[t] && fn->temp_reg[t] > max_pair)
            max_pair = fn->temp_reg[t];
    int int_num_regs = INT_NUM_REGS - 2 * (max_pair + 1);
    if (int_num_regs < 0)
        int_num_regs = 0;

    fn->nspills = linscan(fn, first_def, last_use, is_int,
                          int_num_regs, INT_FIRST_REG, 2, hint);
    fn->nfspills = linscan(fn, first_def, last_use, is_float, 0, 0, 8, hint);

    arena_release(fn->arena, m);
}
