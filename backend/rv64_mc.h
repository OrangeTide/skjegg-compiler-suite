/* rv64_mc.h : the RISC-V RV64 (LP64) machine-code sink interface.
 *
 * The rv32 sink (rv_mc.h) plus the operations an LP64 selector needs that an
 * ILP32 one does not:
 *   - doubleword load/store (ld/sd) for 64-bit values and pointers, and the
 *     unsigned word load (lwu);
 *   - the *W arithmetic family (addw/subw/mulw/divw/.../sllw/...) so a 32-bit
 *     `int` op produces a sign-extended-to-64 result, the RV64 convention that
 *     keeps i32 values valid for 64-bit compares and lets them serve as
 *     addresses in the low-memory runtime;
 *   - sext.w / zext.w helpers for the width-crossing fixups.
 *
 * The base mnemonics (add/sub/mul/sll/...) from rv_mc.h are already 64-bit on
 * RV64, so the selector uses them unchanged for i64 and address arithmetic.
 *
 * rv64_mc_text.c is the only sink for now (AOT text); an RV64 JIT would add a
 * byte sink implementing the same interface, as rv32 does.
 */

#ifndef RV64_MC_H
#define RV64_MC_H

#include "rv_mc.h"

/* 64-bit load/store and unsigned word load. */
void rv_mc_ld(struct rv_mc *m, int rd, int base, int off);
void rv_mc_sd(struct rv_mc *m, int rs, int base, int off);
void rv_mc_lwu(struct rv_mc *m, int rd, int base, int off);

/* 32-bit (*W) three-register arithmetic: rd = (int)(rs1 OP rs2), sign-extended. */
void rv_mc_addw(struct rv_mc *m, int rd, int rs1, int rs2);
void rv_mc_subw(struct rv_mc *m, int rd, int rs1, int rs2);
void rv_mc_mulw(struct rv_mc *m, int rd, int rs1, int rs2);
void rv_mc_divw(struct rv_mc *m, int rd, int rs1, int rs2);
void rv_mc_divuw(struct rv_mc *m, int rd, int rs1, int rs2);
void rv_mc_remw(struct rv_mc *m, int rd, int rs1, int rs2);
void rv_mc_remuw(struct rv_mc *m, int rd, int rs1, int rs2);
void rv_mc_sllw(struct rv_mc *m, int rd, int rs1, int rs2);
void rv_mc_srlw(struct rv_mc *m, int rd, int rs1, int rs2);
void rv_mc_sraw(struct rv_mc *m, int rd, int rs1, int rs2);

/* 32-bit (*W) immediate forms. */
void rv_mc_addiw(struct rv_mc *m, int rd, int rs, int imm);
void rv_mc_slliw(struct rv_mc *m, int rd, int rs, int shamt);
void rv_mc_srliw(struct rv_mc *m, int rd, int rs, int shamt);
void rv_mc_sraiw(struct rv_mc *m, int rd, int rs, int shamt);

/* 64-bit float <-> integer bit moves (the whole doubleword), for the LP64 call
   convention that carries a double in one integer register. */
void rv_mc_fmv_x_d(struct rv_mc *m, int rd, int fs);            /* int <- double bits */
void rv_mc_fmv_d_x(struct rv_mc *m, int fd, int rs);            /* double <- int bits */

/* 32-bit negate (negw), and the width-crossing extends. */
void rv_mc_negw(struct rv_mc *m, int rd, int rs);
void rv_mc_sextw(struct rv_mc *m, int rd, int rs);   /* sign-extend low 32 -> 64 */
void rv_mc_zextw(struct rv_mc *m, int rd, int rs);   /* zero-extend low 32 -> 64 */

#endif /* RV64_MC_H */
