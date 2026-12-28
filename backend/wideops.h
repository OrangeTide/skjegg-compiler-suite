/* wideops.h : one source of truth for the runtime helpers a backend calls when
 * an integer operation is wider than its ALU (SKJ_ALU_BYTES, see ir/target.h).
 *
 * A target does add, subtract, and the bitwise ops inline across a value's
 * parts, but multiply, divide, modulo, and a variable shift past the ALU width
 * go to a libgcc-compatible helper. The names follow libgcc's width-suffix
 * convention (hi = 2 bytes, si = 4, di = 8), so the 32-bit backends (ColdFire,
 * RISC-V, MIPS) share one naming rule instead of three copies of the same
 * ternary, and a future narrow-ALU backend (TMS9995, Z80: PLAN.md Phase D)
 * adds the si and hi rows here rather than inventing names of its own.
 *
 * This header names the symbol only. Each backend keeps its own call sequence,
 * because the argument ABI differs: ColdFire and the in-process JIT pass the
 * operands on the stack, RISC-V and MIPS in the a0-a3 register pairs. The
 * memory-resident register file a narrow-ALU target needs is a separate
 * concern, handed to that backend when it lands; it has no consumer yet, so it
 * is not modeled here.
 */

#ifndef SKJ_WIDEOPS_H
#define SKJ_WIDEOPS_H

#include "ir.h"

/* Width-neutral integer operations that lower to a helper past the ALU width. */
enum skj_wideop {
    SKJ_WIDEOP_MUL,
    SKJ_WIDEOP_DIVS,
    SKJ_WIDEOP_DIVU,
    SKJ_WIDEOP_MODS,
    SKJ_WIDEOP_MODU,
    SKJ_WIDEOP_SHL,
    SKJ_WIDEOP_SHRS,
    SKJ_WIDEOP_SHRU,
};

/* The libgcc-compatible helper symbol for op at width_bytes, or NULL for a
   width that has no helper defined yet. Only the 64-bit (di3) row exists today;
   width 4 (si3) and width 2 (hi3) are added by the first backend that needs
   them, following the same convention (e.g. SKJ_WIDEOP_MUL at width 4 is
   "__mulsi3"). */
static inline const char *
skj_wideop_name(enum skj_wideop op, int width_bytes)
{
    if (width_bytes == 8) {
        switch (op) {
        case SKJ_WIDEOP_MUL:  return "__muldi3";
        case SKJ_WIDEOP_DIVS: return "__divdi3";
        case SKJ_WIDEOP_DIVU: return "__udivdi3";
        case SKJ_WIDEOP_MODS: return "__moddi3";
        case SKJ_WIDEOP_MODU: return "__umoddi3";
        case SKJ_WIDEOP_SHL:  return "__ashldi3";
        case SKJ_WIDEOP_SHRS: return "__ashrdi3";
        case SKJ_WIDEOP_SHRU: return "__lshrdi3";
        }
    }
    return NULL;
}

/* Map a 64-bit IR opcode to its helper symbol, or NULL when ir_op is not one
   of the helper-lowered 64-bit ops. This is the current 32-bit backends' entry
   point, exactly the per-backend ternaries it replaces. */
static inline const char *
skj_wideop_helper64(int ir_op)
{
    switch (ir_op) {
    case IR_MUL64:  return skj_wideop_name(SKJ_WIDEOP_MUL, 8);
    case IR_DIVS64: return skj_wideop_name(SKJ_WIDEOP_DIVS, 8);
    case IR_DIVU64: return skj_wideop_name(SKJ_WIDEOP_DIVU, 8);
    case IR_MODS64: return skj_wideop_name(SKJ_WIDEOP_MODS, 8);
    case IR_MODU64: return skj_wideop_name(SKJ_WIDEOP_MODU, 8);
    case IR_SHL64:  return skj_wideop_name(SKJ_WIDEOP_SHL, 8);
    case IR_SHRS64: return skj_wideop_name(SKJ_WIDEOP_SHRS, 8);
    case IR_SHRU64: return skj_wideop_name(SKJ_WIDEOP_SHRU, 8);
    default:        return NULL;
    }
}

#endif /* SKJ_WIDEOPS_H */
