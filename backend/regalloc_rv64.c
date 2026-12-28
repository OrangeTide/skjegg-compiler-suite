/* regalloc_rv64.c : linear-scan register allocator for RISC-V RV64 (LP64).
 *
 * The RV64 twin of regalloc_rv.c, simpler because LP64 collapses the i64 class.
 * On RV32 a long long is a register pair with its own allocation class; on RV64
 * an i64 is a single 64-bit register, so int, long long, and pointer temps all
 * share ONE integer class (s1..s11). Float temps keep their own class
 * (fs0..fs11), disjoint from the integer file.
 *
 * Poletto & Sarkar (1999) linear scan, same engine as the other backends.
 *
 * Integer allocatable (callee-save): s1..s11 -> 11 regs, first index = 2
 * Float allocatable (callee-save):   fs0..fs11 -> 12 regs, first index = 2
 *
 * Reserved: t0/t1 (spill reload scratch), a0/a1 (return/scratch), s0 (fp),
 * sp, ra. The emitter inspects fn->temp_reg[t]: >= 0 is an allocator index
 * (mapped to a hardware register by reg[]/freg[] in rv64_select.c), -1 is
 * spilled with fn->temp_spill[t] the byte offset in the spill area.
 *
 * Every spill slot is 8 bytes: an i32 temp lives sign-extended in a 64-bit
 * register, so storing and reloading it as a doubleword preserves it. One slot
 * size keeps the frame math uniform.
 *
 * fn->nspills  = integer spill slots (8 bytes each)
 * fn->nfspills = float spill slots (8 bytes each)
 * fn->ni64spills = 0 (no separate i64 class on LP64)
 */

#include "ir.h"
#include "liveness.h"
#include "promote.h"

#include <stdlib.h>  /* qsort */

/* rv64_select.c: the allocator index of each integer register an extended asm
   pins or clobbers; the allocator reserves them. */
int rv_asm_reserved_regs(struct ir_func *fn, int *out, int max);

#define INT_NUM_REGS  11
#define INT_FIRST_REG 2

#define FP_NUM_REGS   12
#define FP_FIRST_REG  2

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
        const int *reserved)
{
    struct interval *ivs;
    struct interval **active;
    struct arena_mark m;
    int ntemps = fn->ntemps;
    int niv;
    int nactive;
    int nspills;
    int t, k, p, r, w;

    m = arena_save(fn->arena);
    ivs = arena_alloc(fn->arena, ntemps * sizeof(*ivs));
    niv = 0;
    for (t = 0; t < ntemps; t++) {
        if (!is_class[t] || first_def[t] < 0)
            continue;
        ivs[niv].temp = t;
        ivs[niv].start = first_def[t];
        ivs[niv].end = last_use[t] >= first_def[t]
                       ? last_use[t] : first_def[t];
        ivs[niv].reg = -1;
        ivs[niv].spill = -1;
        niv++;
    }

    if (niv == 0) {
        arena_release(fn->arena, m);
        return 0;
    }

    qsort(ivs, niv, sizeof(*ivs), sort_by_start);

    /* A fixed array, not int pool[num_regs]: skj-cc compiles this file for the
       self-host build and has no VLAs. num_regs is at most FP_NUM_REGS. */
    int pool[FP_NUM_REGS];
    for (k = 0; k < num_regs; k++)
        pool[k] = (reserved && reserved[k]) ? 0 : 1;

    active = arena_alloc(fn->arena, (num_regs + 1) * sizeof(*active));
    nactive = 0;
    nspills = 0;

    for (p = 0; p < niv; p++) {
        struct interval *iv = &ivs[p];
        int got, ins_at;

        w = 0;
        for (r = 0; r < nactive; r++) {
            if (active[r]->end < iv->start) {
                pool[active[r]->reg - first_reg] = 1;
            } else {
                active[w++] = active[r];
            }
        }
        nactive = w;

        got = -1;
        for (k = 0; k < num_regs; k++) {
            if (pool[k]) {
                got = k + first_reg;
                pool[k] = 0;
                break;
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
    int *first_def;
    int *last_use;
    int *is_float;
    int *is_int;
    int ntemps;
    int pos;
    int t;

    ir_promote_slots(fn, 1);                      /* may add temps: before ntemps read */

    ntemps = fn->ntemps;
    fn->temp_reg = arena_alloc(fn->arena,
                               ntemps > 0 ? ntemps * sizeof(int) : 1);
    fn->temp_spill = arena_alloc(fn->arena,
                                 ntemps > 0 ? ntemps * sizeof(int) : 1);
    for (t = 0; t < ntemps; t++) {
        fn->temp_reg[t] = -1;
        fn->temp_spill[t] = -1;
    }
    if (ntemps == 0) {
        fn->nspills = 0;
        fn->nfspills = 0;
        fn->ni64spills = 0;
        return;
    }

    m = arena_save(fn->arena);
    first_def = arena_alloc(fn->arena, ntemps * sizeof(int));
    last_use = arena_alloc(fn->arena, ntemps * sizeof(int));
    is_float = arena_zalloc(fn->arena, ntemps * sizeof(int));
    is_int = arena_alloc(fn->arena, ntemps * sizeof(int));

    ir_live_intervals(fn, first_def, last_use);

    /* An IR_ARG operand is consumed at the following call, not at the ARG; extend
       each pending arg temp's live range to the call so a temp defined between
       the ARG and the call cannot reuse the argument's register. Mirrors rv32. */
    int pending[16];
    int npending = 0;

    pos = 0;
    for (i = fn->head; i; i = i->next, pos++) {
        if (i->dst >= 0 && i->dst < ntemps) {
            if (ir_op_is_float_def(i->op))
                is_float[i->dst] = 1;
        }

        if (i->op == IR_ARG || i->op == IR_ARG64 || i->op == IR_FARG) {
            if (npending < 16)
                pending[npending++] = i->a;
        } else if (i->op == IR_CALL || i->op == IR_CALLI ||
                   i->op == IR_CALL2 || i->op == IR_CALLI2 ||
                   i->op == IR_CALL64 || i->op == IR_CALLI64 ||
                   i->op == IR_FCALL || i->op == IR_FCALLI ||
                   i->op == IR_TAILCALL || i->op == IR_TAILCALLI) {
            int k;
            for (k = 0; k < npending; k++)
                if (pending[k] >= 0 && pending[k] < ntemps &&
                    last_use[pending[k]] < pos)
                    last_use[pending[k]] = pos;
            npending = 0;
        }
    }

    /* LP64: int, long long, and pointer temps are one integer class. */
    for (t = 0; t < ntemps; t++)
        is_int[t] = !is_float[t];

    /* Reserve any integer register an extended asm pins or clobbers. */
    int reserved[INT_NUM_REGS];
    int pinned[INT_NUM_REGS], npinned, pk, rk;
    for (rk = 0; rk < INT_NUM_REGS; rk++)
        reserved[rk] = 0;
    npinned = rv_asm_reserved_regs(fn, pinned, INT_NUM_REGS);
    for (pk = 0; pk < npinned; pk++) {
        int slot = pinned[pk] - INT_FIRST_REG;
        if (slot >= 0 && slot < INT_NUM_REGS)
            reserved[slot] = 1;
    }

    fn->ni64spills = 0;
    fn->nspills = linscan(fn, first_def, last_use,
                  is_int, INT_NUM_REGS, INT_FIRST_REG, 8, reserved);
    fn->nfspills = linscan(fn, first_def, last_use,
                   is_float, FP_NUM_REGS, FP_FIRST_REG, 8, NULL);

    arena_release(fn->arena, m);
}
