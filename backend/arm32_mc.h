/* rv_mc.h : the RISC-V RV32 machine-code sink, the output abstraction shared by
   the RISC-V instruction selector (backend/rv_select.c).

   One selector drives two sinks.  The text sink (backend/a32_mc_text.c) writes
   GAS assembly, the form the AOT compiler emits.  The byte sink (jit/jit_rv.c)
   writes machine code into a growable buffer, the form the in-process JIT runs.
   Both implement the operations declared here, so the selection logic is written
   once against hardware register numbers and calls a32_mc_* without knowing which
   sink it drives.  This is the RISC-V parallel of backend/mc.h (x86-64) and
   backend/arm64_mc.h (AArch64).

   Registers are hardware numbers 0..31 (x0..x31 for integer, f0..f31 for float).
   RV32 has no separate 32-bit register view, so no width flag rides an integer
   op; a float op carries an f32 flag selecting the .s / .d instruction suffix.
   Control flow is by label id; a call is by symbol (a module function or a
   runtime/host binding) or through a register.  The "smart" operations a32_mc_li,
   a32_mc_la, and the load/store family hide the forms that differ per sink: the
   text sink leans on the assembler (the li / la pseudo-instructions, in-range
   offsets); the byte sink materialises them (lui/addi, auipc/addi with a
   relocation, an out-of-range offset routed through a scratch base). */

#ifndef ARM32_MC_H
#define ARM32_MC_H

#include <stddef.h>

/* The sink is opaque here; each implementation defines its own struct a32_mc. */
struct a32_mc;

/* ---- Control flow by label id (forward references allowed). */
/* Debug info (-g): a source-line marker.  The text sink records it as a
   comment; the JIT byte sink records the current code offset against the line
   for the address-to-line table. */
void a32_mc_loc(struct a32_mc *m, int line);

int a32_mc_new_label(struct a32_mc *m);
void a32_mc_label(struct a32_mc *m, int id);
void a32_mc_j(struct a32_mc *m, int id);
void a32_mc_beqz(struct a32_mc *m, int rs, int id);
void a32_mc_bnez(struct a32_mc *m, int rs, int id);
void a32_mc_bne(struct a32_mc *m, int rs1, int rs2, int id);
void a32_mc_ret(struct a32_mc *m);
void a32_mc_jr(struct a32_mc *m, int rs);              /* jr rs (tail, indirect) */
void a32_mc_j_sym(struct a32_mc *m, const char *sym);  /* j sym (tail, direct) */
void a32_mc_call(struct a32_mc *m, const char *sym);   /* jal ra, sym */
void a32_mc_jalr(struct a32_mc *m, int rs);            /* jalr ra, rs, 0 (call) */
void a32_mc_lea_label(struct a32_mc *m, int rd, int id); /* la rd, .Lid (a code addr) */

/* ---- Moves, immediates, addresses. */
void a32_mc_li(struct a32_mc *m, int rd, long imm);    /* li rd, imm (any 32-bit) */
void a32_mc_la(struct a32_mc *m, int rd, const char *sym); /* la rd, sym (a data/func addr) */
void a32_mc_mv(struct a32_mc *m, int rd, int rs);
void a32_mc_addbig(struct a32_mc *m, int rd, int base, int imm); /* addi + big fallback */
void a32_mc_addi(struct a32_mc *m, int rd, int rs, int imm);     /* plain addi (in range) */
void a32_mc_andi(struct a32_mc *m, int rd, int rs, int imm);
void a32_mc_xori(struct a32_mc *m, int rd, int rs, int imm);
void a32_mc_srai(struct a32_mc *m, int rd, int rs, int shamt);
void a32_mc_slli(struct a32_mc *m, int rd, int rs, int shamt);
void a32_mc_srli(struct a32_mc *m, int rd, int rs, int shamt);

/* ---- Integer three-register ops, rd = rs1 OP rs2. */
void a32_mc_add(struct a32_mc *m, int rd, int rs1, int rs2);
void a32_mc_sub(struct a32_mc *m, int rd, int rs1, int rs2);
void a32_mc_mul(struct a32_mc *m, int rd, int rs1, int rs2);
void a32_mc_mulh(struct a32_mc *m, int rd, int rs1, int rs2);   /* signed high 32 of the product */
void a32_mc_and(struct a32_mc *m, int rd, int rs1, int rs2);
void a32_mc_or(struct a32_mc *m, int rd, int rs1, int rs2);
void a32_mc_xor(struct a32_mc *m, int rd, int rs1, int rs2);
void a32_mc_sll(struct a32_mc *m, int rd, int rs1, int rs2);
void a32_mc_sra(struct a32_mc *m, int rd, int rs1, int rs2);
void a32_mc_srl(struct a32_mc *m, int rd, int rs1, int rs2);
void a32_mc_div(struct a32_mc *m, int rd, int rs1, int rs2);
void a32_mc_divu(struct a32_mc *m, int rd, int rs1, int rs2);
void a32_mc_rem(struct a32_mc *m, int rd, int rs1, int rs2);
void a32_mc_remu(struct a32_mc *m, int rd, int rs1, int rs2);
void a32_mc_slt(struct a32_mc *m, int rd, int rs1, int rs2);
void a32_mc_sltu(struct a32_mc *m, int rd, int rs1, int rs2);

/* ---- Integer two-register pseudos. */
void a32_mc_neg(struct a32_mc *m, int rd, int rs);
void a32_mc_not(struct a32_mc *m, int rd, int rs);
void a32_mc_seqz(struct a32_mc *m, int rd, int rs);
void a32_mc_snez(struct a32_mc *m, int rd, int rs);

/* ---- Integer loads and stores, reg and base+off.  The sink selects a valid
   offset encoding, materialising a large offset through a scratch base. */
void a32_mc_lb(struct a32_mc *m, int rd, int base, int off);
void a32_mc_lh(struct a32_mc *m, int rd, int base, int off);
void a32_mc_lw(struct a32_mc *m, int rd, int base, int off);
void a32_mc_lbu(struct a32_mc *m, int rd, int base, int off);
void a32_mc_lhu(struct a32_mc *m, int rd, int base, int off);
void a32_mc_sb(struct a32_mc *m, int rs, int base, int off);
void a32_mc_sh(struct a32_mc *m, int rs, int base, int off);
void a32_mc_sw(struct a32_mc *m, int rs, int base, int off);

/* ---- Float loads and stores (float reg, base+off).  f32 picks flw/fsw vs
   fld/fsd; a32_mc_flh/fsh are the half-word forms (Zfh). */
void a32_mc_flw(struct a32_mc *m, int frd, int base, int off);
void a32_mc_fld(struct a32_mc *m, int frd, int base, int off);
void a32_mc_flh(struct a32_mc *m, int frd, int base, int off);
void a32_mc_fsw(struct a32_mc *m, int frs, int base, int off);
void a32_mc_fsd(struct a32_mc *m, int frs, int base, int off);
void a32_mc_fsh(struct a32_mc *m, int frs, int base, int off);

/* ---- Float data processing.  f32 selects .s (1) vs .d (0). */
void a32_mc_fadd(struct a32_mc *m, int f32, int fd, int fs1, int fs2);
void a32_mc_fsub(struct a32_mc *m, int f32, int fd, int fs1, int fs2);
void a32_mc_fmul(struct a32_mc *m, int f32, int fd, int fs1, int fs2);
void a32_mc_fdiv(struct a32_mc *m, int f32, int fd, int fs1, int fs2);
void a32_mc_fneg(struct a32_mc *m, int f32, int fd, int fs);
void a32_mc_fabs(struct a32_mc *m, int f32, int fd, int fs);
void a32_mc_fsqrt(struct a32_mc *m, int f32, int fd, int fs);
void a32_mc_feq(struct a32_mc *m, int f32, int rd, int fs1, int fs2);
void a32_mc_flt(struct a32_mc *m, int f32, int rd, int fs1, int fs2);
void a32_mc_fle(struct a32_mc *m, int f32, int rd, int fs1, int fs2);

/* ---- Float conversions and integer<->float bit moves. */
void a32_mc_fcvt_f_w(struct a32_mc *m, int f32, int fd, int rs);  /* fcvt.{s,d}.w (int->float) */
void a32_mc_fcvt_w_f(struct a32_mc *m, int f32, int rd, int fs);  /* fcvt.w.{s,d} rtz (float->int) */
void a32_mc_fround(struct a32_mc *m, int f32, int rd, int fs);    /* fcvt.w.{s,d} rne (float->int, round to nearest) */
void a32_mc_fcvt_d_s(struct a32_mc *m, int fd, int fs);           /* single -> double */
void a32_mc_fcvt_s_d(struct a32_mc *m, int fd, int fs);           /* double -> single */
void a32_mc_fcvt_d_h(struct a32_mc *m, int fd, int fs);           /* half -> double */
void a32_mc_fcvt_h_d(struct a32_mc *m, int fd, int fs);           /* double -> half */
void a32_mc_fmv_x_w(struct a32_mc *m, int rd, int fs);            /* int <- float bits */
void a32_mc_fmv_w_x(struct a32_mc *m, int fd, int rs);            /* float <- int bits */

/* ---- Inline assembly: emit a verbatim assembly string (text sink only; the
   byte sink reports it unsupported through its error channel). */
void a32_mc_asm(struct a32_mc *m, const char *text);

#endif /* ARM32_MC_H */
