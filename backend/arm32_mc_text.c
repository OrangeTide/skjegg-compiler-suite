/* arm32_mc_text.c : the GAS text sink (see arm32_mc_text.h) plus the ARM32 AOT
   driver (target_emit).

   One implementation of backend/arm32_mc.h that writes ARMv7-A (EABI, hard
   float VFPv3-D16) GAS assembly.  Each a32_mc_* call prints one instruction (or
   a short sequence synthesising a RISC-style operation ARM lacks, such as the
   set-on-compare idioms for slt/seqz or a large frame offset routed through
   ip).  The selector (backend/arm32_select.c) drives it the same way the RISC-V
   selector drives its sink, so the selection logic stays ISA-shaped while the
   instruction text is ARM.  Integer registers arrive as hardware numbers
   (r0..r15); float registers arrive as D-register numbers (0..15), the sink
   choosing the S-view (s%d = 2*D) for a single-precision op.

   ARM notes that shape the sink:
   - '@' begins a comment, so section/type flags use %progbits / %function, and
     annotations use '@'.
   - a data-processing immediate must be an 8-bit value rotated by an even
     amount; a constant that does not fit is materialised with movw/movt (ARMv7)
     and the register form is used.
   - ldr/str reach +-4095, the signed/halfword forms +-255, and vldr/vstr a
     multiple of 4 within +-1020; an out-of-range offset is computed into ip. */

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ir.h"
#include "arm32_mc.h"
#include "arm32_mc_text.h"
#include "arm32_select.h"

struct a32_mc {
    FILE *out;
    int serial;             /* per-function label namespace */
    int nlab;               /* next label id */
    int thumb;              /* 1 = emit Thumb-2 (T32), 0 = ARM (A32) */
    const char *errsym;     /* parity with a byte sink; never set here */
};

/* ---- named hardware registers (ARM AAPCS-ish, skjegg's own use of them) */
#define A32_IP 12          /* r12: the sink's scratch (big offsets, mul low half) */
#define A32_SP 13
#define A32_LR 14
#define A32_PC 15

static const char *
xn(int h)
{
    static const char *n[16] = {
        "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
        "r8", "r9", "r10", "r11", "ip", "sp", "lr", "pc",
    };
    return (h >= 0 && h < 16) ? n[h] : "r0";
}

/* Float register names from a D-register number: the double is d%d, the
   single-precision view is s(2*d) (low half); d0..d15 alias s0..s31.  A ring of
   buffers so several names can appear in one E() call (a three-operand vadd)
   without aliasing one static buffer. */
static const char *
fbuf(void)
{
    static char ring[6][8];
    static int i;
    i = (i + 1) % 6;
    return ring[i];
}
static const char *
dn(int d)
{
    char *b = (char *)fbuf();
    snprintf(b, 8, "d%d", d);
    return b;
}
static const char *
sn(int d)
{
    char *b = (char *)fbuf();
    snprintf(b, 8, "s%d", 2 * d);
    return b;
}
/* A dedicated scratch single (high half of d7, outside the allocatable d8..d15
   and the d0/d1 reload-scratch) for int<->float moves and conversions. */
#define A32_FSCRATCH "s15"

static void
E(struct a32_mc *m, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(m->out, fmt, ap);
    va_end(ap);
}

struct a32_mc *
a32t_new(FILE *out)
{
    struct a32_mc *m = calloc(1, sizeof *m);
    if (m) {
        m->out = out;
        m->thumb = target_thumb;
    }
    return m;
}

void a32t_free(struct a32_mc *m) { free(m); }

void
a32t_begin_func(struct a32_mc *m, int serial)
{
    m->serial = serial;
    m->nlab = 0;
}

const char *a32t_errsym(struct a32_mc *m) { return m->errsym; }

/* ---- immediate helpers ---------------------------------------------------- */

/* True when v is an ARM data-processing immediate: an 8-bit value rotated right
   by an even amount (0..30). */
static int
fits_imm(unsigned v)
{
    int r;
    for (r = 0; r < 32; r += 2) {
        unsigned rot = (v >> r) | (v << ((32 - r) & 31));
        if ((rot & ~0xffu) == 0)
            return 1;
    }
    return 0;
}

/* Materialise any 32-bit value into rd with movw/movt. */
static void
load_imm(struct a32_mc *m, int rd, unsigned v)
{
    E(m, "\tmovw %s, #%u\n", xn(rd), v & 0xffffu);
    if (v >> 16)
        E(m, "\tmovt %s, #%u\n", xn(rd), (v >> 16) & 0xffffu);
}

/* ---- base+offset memory access with out-of-range lowering ---------------- */

/* Emit "mnem reg, [base, #off]" when off is in range for this form, else
   compute base+off into ip and use "mnem reg, [ip]".  lim is the +-range of the
   offset immediate; mult4 requires a 4-aligned offset (the VFP forms). */
static void
memop(struct a32_mc *m, const char *mnem, const char *reg,
      int base, int off, int lim, int mult4)
{
    /* Thumb-2 ldr/str reach +4095 but only -255 (the T4 negative form), while
       the VFP forms keep their +-1020 range in both states. */
    int neg = (m->thumb && lim > 255 && !mult4) ? 255 : lim;

    if (off >= -neg && off <= lim && (!mult4 || (off % 4) == 0)) {
        if (off == 0)
            E(m, "\t%s %s, [%s]\n", mnem, reg, xn(base));
        else
            E(m, "\t%s %s, [%s, #%d]\n", mnem, reg, xn(base), off);
        return;
    }
    load_imm(m, A32_IP, (unsigned)off);
    E(m, "\tadd ip, %s, ip\n", xn(base));
    E(m, "\t%s %s, [ip]\n", mnem, reg);
}

/* ---- control flow --------------------------------------------------------- */

void a32_mc_loc(struct a32_mc *m, int line) { E(m, "\t.loc 1 %d\n", line); }

int a32_mc_new_label(struct a32_mc *m) { return m->nlab++; }
void a32_mc_label(struct a32_mc *m, int id) { E(m, ".L%d_%d:\n", m->serial, id); }
void a32_mc_j(struct a32_mc *m, int id) { E(m, "\tb .L%d_%d\n", m->serial, id); }
void a32_mc_beqz(struct a32_mc *m, int rs, int id)
{ E(m, "\tcmp %s, #0\n\tbeq .L%d_%d\n", xn(rs), m->serial, id); }
void a32_mc_bnez(struct a32_mc *m, int rs, int id)
{ E(m, "\tcmp %s, #0\n\tbne .L%d_%d\n", xn(rs), m->serial, id); }
void a32_mc_bne(struct a32_mc *m, int rs1, int rs2, int id)
{ E(m, "\tcmp %s, %s\n\tbne .L%d_%d\n", xn(rs1), xn(rs2), m->serial, id); }
void a32_mc_ret(struct a32_mc *m) { E(m, "\tbx lr\n"); }
void a32_mc_jr(struct a32_mc *m, int rs) { E(m, "\tbx %s\n", xn(rs)); }
void a32_mc_j_sym(struct a32_mc *m, const char *sym) { E(m, "\tb %s\n", sym); }
void a32_mc_call(struct a32_mc *m, const char *sym) { E(m, "\tbl %s\n", sym); }
void a32_mc_jalr(struct a32_mc *m, int rs) { E(m, "\tblx %s\n", xn(rs)); }
void a32_mc_lea_label(struct a32_mc *m, int rd, int id)
{
    E(m, "\tmovw %s, #:lower16:.L%d_%d\n", xn(rd), m->serial, id);
    E(m, "\tmovt %s, #:upper16:.L%d_%d\n", xn(rd), m->serial, id);
    /* A Thumb code pointer carries the Thumb bit; the bx that consumes it reads
       bit 0 as "stay in Thumb" and masks it off the branch target. */
    if (m->thumb)
        E(m, "\torr %s, %s, #1\n", xn(rd), xn(rd));
}

/* ---- moves, immediates, addresses ---------------------------------------- */

void a32_mc_li(struct a32_mc *m, int rd, long imm) { load_imm(m, rd, (unsigned)imm); }
void a32_mc_la(struct a32_mc *m, int rd, const char *sym)
{
    E(m, "\tmovw %s, #:lower16:%s\n", xn(rd), sym);
    E(m, "\tmovt %s, #:upper16:%s\n", xn(rd), sym);
}
void a32_mc_mv(struct a32_mc *m, int rd, int rs)
{ if (rd != rs) E(m, "\tmov %s, %s\n", xn(rd), xn(rs)); }

/* rd = base + imm (any immediate). */
void
a32_mc_addbig(struct a32_mc *m, int rd, int base, int imm)
{
    if (imm == 0) { a32_mc_mv(m, rd, base); return; }
    /* Thumb-2 has no "ADD SP, Rn, #imm" with Rn != SP (and no SP as the base
       of the register form); recover sp from the frame pointer with a move
       first, then add in place.  ARM keeps the single instruction. */
    if (m->thumb && rd == A32_SP && base != A32_SP) {
        a32_mc_mv(m, A32_SP, base);
        base = A32_SP;
    }
    if (fits_imm((unsigned)imm))
        E(m, "\tadd %s, %s, #%d\n", xn(rd), xn(base), imm);
    else if (fits_imm((unsigned)(-imm)))
        E(m, "\tsub %s, %s, #%d\n", xn(rd), xn(base), -imm);
    else {
        load_imm(m, A32_IP, (unsigned)imm);
        E(m, "\tadd %s, %s, ip\n", xn(rd), xn(base));
    }
}
void a32_mc_addi(struct a32_mc *m, int rd, int rs, int imm)
{ a32_mc_addbig(m, rd, rs, imm); }

void
a32_mc_andi(struct a32_mc *m, int rd, int rs, int imm)
{
    if (fits_imm((unsigned)imm))
        E(m, "\tand %s, %s, #%d\n", xn(rd), xn(rs), imm);
    else {
        load_imm(m, A32_IP, (unsigned)imm);
        E(m, "\tand %s, %s, ip\n", xn(rd), xn(rs));
    }
}
void
a32_mc_xori(struct a32_mc *m, int rd, int rs, int imm)
{
    if (fits_imm((unsigned)imm))
        E(m, "\teor %s, %s, #%d\n", xn(rd), xn(rs), imm);
    else {
        load_imm(m, A32_IP, (unsigned)imm);
        E(m, "\teor %s, %s, ip\n", xn(rd), xn(rs));
    }
}
void a32_mc_srai(struct a32_mc *m, int rd, int rs, int shamt)
{ if (shamt == 0) a32_mc_mv(m, rd, rs); else E(m, "\tasr %s, %s, #%d\n", xn(rd), xn(rs), shamt); }
void a32_mc_slli(struct a32_mc *m, int rd, int rs, int shamt)
{ if (shamt == 0) a32_mc_mv(m, rd, rs); else E(m, "\tlsl %s, %s, #%d\n", xn(rd), xn(rs), shamt); }
void a32_mc_srli(struct a32_mc *m, int rd, int rs, int shamt)
{ if (shamt == 0) a32_mc_mv(m, rd, rs); else E(m, "\tlsr %s, %s, #%d\n", xn(rd), xn(rs), shamt); }

/* ---- integer three-register ops ------------------------------------------ */

void a32_mc_add(struct a32_mc *m, int rd, int rs1, int rs2)
{ E(m, "\tadd %s, %s, %s\n", xn(rd), xn(rs1), xn(rs2)); }
void a32_mc_sub(struct a32_mc *m, int rd, int rs1, int rs2)
{ E(m, "\tsub %s, %s, %s\n", xn(rd), xn(rs1), xn(rs2)); }
void a32_mc_mul(struct a32_mc *m, int rd, int rs1, int rs2)
{ E(m, "\tmul %s, %s, %s\n", xn(rd), xn(rs1), xn(rs2)); }
/* signed high 32 bits of rs1*rs2: smull lo, hi -> hi in rd, lo thrown to ip */
void a32_mc_mulh(struct a32_mc *m, int rd, int rs1, int rs2)
{ E(m, "\tsmull ip, %s, %s, %s\n", xn(rd), xn(rs1), xn(rs2)); }
void a32_mc_and(struct a32_mc *m, int rd, int rs1, int rs2)
{ E(m, "\tand %s, %s, %s\n", xn(rd), xn(rs1), xn(rs2)); }
void a32_mc_or(struct a32_mc *m, int rd, int rs1, int rs2)
{ E(m, "\torr %s, %s, %s\n", xn(rd), xn(rs1), xn(rs2)); }
void a32_mc_xor(struct a32_mc *m, int rd, int rs1, int rs2)
{ E(m, "\teor %s, %s, %s\n", xn(rd), xn(rs1), xn(rs2)); }
void a32_mc_sll(struct a32_mc *m, int rd, int rs1, int rs2)
{ E(m, "\tlsl %s, %s, %s\n", xn(rd), xn(rs1), xn(rs2)); }
void a32_mc_sra(struct a32_mc *m, int rd, int rs1, int rs2)
{ E(m, "\tasr %s, %s, %s\n", xn(rd), xn(rs1), xn(rs2)); }
void a32_mc_srl(struct a32_mc *m, int rd, int rs1, int rs2)
{ E(m, "\tlsr %s, %s, %s\n", xn(rd), xn(rs1), xn(rs2)); }
void a32_mc_div(struct a32_mc *m, int rd, int rs1, int rs2)
{ E(m, "\tsdiv %s, %s, %s\n", xn(rd), xn(rs1), xn(rs2)); }
void a32_mc_divu(struct a32_mc *m, int rd, int rs1, int rs2)
{ E(m, "\tudiv %s, %s, %s\n", xn(rd), xn(rs1), xn(rs2)); }
/* remainder: q = a/b in ip, then r = a - q*b via mls */
void a32_mc_rem(struct a32_mc *m, int rd, int rs1, int rs2)
{ E(m, "\tsdiv ip, %s, %s\n\tmls %s, ip, %s, %s\n",
    xn(rs1), xn(rs2), xn(rd), xn(rs2), xn(rs1)); }
void a32_mc_remu(struct a32_mc *m, int rd, int rs1, int rs2)
{ E(m, "\tudiv ip, %s, %s\n\tmls %s, ip, %s, %s\n",
    xn(rs1), xn(rs2), xn(rd), xn(rs2), xn(rs1)); }
/* Write rd = 1 under ct, else 0, after the flags are set.  Thumb-2 needs an IT
   block to make the moves conditional; the ct/cf pair is mutually exclusive, so
   one if-then-else (ite) block guards both.  ARM predicates each move directly. */
static void
setcc2(struct a32_mc *m, int rd, const char *ct, const char *cf)
{
    if (m->thumb)
        E(m, "\tite %s\n", ct);
    E(m, "\tmov%s %s, #1\n\tmov%s %s, #0\n", ct, xn(rd), cf, xn(rd));
}

/* set-on-compare: cmp then a conditional pair, the result written after cmp so
   rd may alias an operand. */
void a32_mc_slt(struct a32_mc *m, int rd, int rs1, int rs2)
{ E(m, "\tcmp %s, %s\n", xn(rs1), xn(rs2)); setcc2(m, rd, "lt", "ge"); }
void a32_mc_sltu(struct a32_mc *m, int rd, int rs1, int rs2)
{ E(m, "\tcmp %s, %s\n", xn(rs1), xn(rs2)); setcc2(m, rd, "lo", "hs"); }

/* ---- integer two-register pseudos ---------------------------------------- */

void a32_mc_neg(struct a32_mc *m, int rd, int rs) { E(m, "\trsb %s, %s, #0\n", xn(rd), xn(rs)); }
void a32_mc_not(struct a32_mc *m, int rd, int rs) { E(m, "\tmvn %s, %s\n", xn(rd), xn(rs)); }
void a32_mc_seqz(struct a32_mc *m, int rd, int rs)
{ E(m, "\tcmp %s, #0\n", xn(rs)); setcc2(m, rd, "eq", "ne"); }
void a32_mc_snez(struct a32_mc *m, int rd, int rs)
{ E(m, "\tcmp %s, #0\n", xn(rs)); setcc2(m, rd, "ne", "eq"); }

/* ---- integer loads and stores -------------------------------------------- */

#define LIM_WORD  4095
#define LIM_SIGN  255        /* ldrsb/ldrsh/ldrh/strh */

void a32_mc_lb(struct a32_mc *m, int rd, int base, int off)  { memop(m, "ldrsb", xn(rd), base, off, LIM_SIGN, 0); }
void a32_mc_lh(struct a32_mc *m, int rd, int base, int off)  { memop(m, "ldrsh", xn(rd), base, off, LIM_SIGN, 0); }
void a32_mc_lw(struct a32_mc *m, int rd, int base, int off)  { memop(m, "ldr",   xn(rd), base, off, LIM_WORD, 0); }
void a32_mc_lbu(struct a32_mc *m, int rd, int base, int off) { memop(m, "ldrb",  xn(rd), base, off, LIM_WORD, 0); }
void a32_mc_lhu(struct a32_mc *m, int rd, int base, int off) { memop(m, "ldrh",  xn(rd), base, off, LIM_SIGN, 0); }
void a32_mc_sb(struct a32_mc *m, int rs, int base, int off)  { memop(m, "strb",  xn(rs), base, off, LIM_WORD, 0); }
void a32_mc_sh(struct a32_mc *m, int rs, int base, int off)  { memop(m, "strh",  xn(rs), base, off, LIM_SIGN, 0); }
void a32_mc_sw(struct a32_mc *m, int rs, int base, int off)  { memop(m, "str",   xn(rs), base, off, LIM_WORD, 0); }

/* ---- float loads and stores (VFP) ---------------------------------------- */

#define LIM_VFP 1020

void a32_mc_flw(struct a32_mc *m, int frd, int base, int off) { memop(m, "vldr", sn(frd), base, off, LIM_VFP, 1); }
void a32_mc_fld(struct a32_mc *m, int frd, int base, int off) { memop(m, "vldr", dn(frd), base, off, LIM_VFP, 1); }
void a32_mc_fsw(struct a32_mc *m, int frs, int base, int off) { memop(m, "vstr", sn(frs), base, off, LIM_VFP, 1); }
void a32_mc_fsd(struct a32_mc *m, int frs, int base, int off) { memop(m, "vstr", dn(frs), base, off, LIM_VFP, 1); }
/* half-word float load/store (_Float16): not wired yet. */
/* _Float16 is stored as a bare 16-bit binary16 in memory.  Load it through a
   GPR into the low half of an s-register (vmov zero-extends from the halfword
   load), where vcvtb.f32.f16 reads it; store it back by moving the low 16 bits
   out through a GPR and writing a halfword. */
void a32_mc_flh(struct a32_mc *m, int frd, int base, int off)
{
    memop(m, "ldrh", xn(A32_IP), base, off, LIM_SIGN, 0);
    E(m, "\tvmov %s, %s\n", sn(frd), xn(A32_IP));
}
void a32_mc_fsh(struct a32_mc *m, int frs, int base, int off)
{
    E(m, "\tvmov %s, %s\n", xn(A32_IP), sn(frs));
    memop(m, "strh", xn(A32_IP), base, off, LIM_SIGN, 0);
}

/* ---- float data processing (f32 selects the .f32 S-view, else .f64 D) ----- */

static const char *ff(int f32) { return f32 ? "f32" : "f64"; }
static const char *fr(int f32, int d) { return f32 ? sn(d) : dn(d); }

void a32_mc_fadd(struct a32_mc *m, int f32, int fd, int fs1, int fs2)
{ E(m, "\tvadd.%s %s, %s, %s\n", ff(f32), fr(f32, fd), fr(f32, fs1), fr(f32, fs2)); }
void a32_mc_fsub(struct a32_mc *m, int f32, int fd, int fs1, int fs2)
{ E(m, "\tvsub.%s %s, %s, %s\n", ff(f32), fr(f32, fd), fr(f32, fs1), fr(f32, fs2)); }
void a32_mc_fmul(struct a32_mc *m, int f32, int fd, int fs1, int fs2)
{ E(m, "\tvmul.%s %s, %s, %s\n", ff(f32), fr(f32, fd), fr(f32, fs1), fr(f32, fs2)); }
void a32_mc_fdiv(struct a32_mc *m, int f32, int fd, int fs1, int fs2)
{ E(m, "\tvdiv.%s %s, %s, %s\n", ff(f32), fr(f32, fd), fr(f32, fs1), fr(f32, fs2)); }
void a32_mc_fneg(struct a32_mc *m, int f32, int fd, int fs)
{ E(m, "\tvneg.%s %s, %s\n", ff(f32), fr(f32, fd), fr(f32, fs)); }
void a32_mc_fabs(struct a32_mc *m, int f32, int fd, int fs)
{ E(m, "\tvabs.%s %s, %s\n", ff(f32), fr(f32, fd), fr(f32, fs)); }
void a32_mc_fsqrt(struct a32_mc *m, int f32, int fd, int fs)
{ E(m, "\tvsqrt.%s %s, %s\n", ff(f32), fr(f32, fd), fr(f32, fs)); }

/* ordered float compares into an integer 0/1 (NaN -> 0): vcmp sets the VFP
   flags, vmrs copies them to APSR, and an ordered condition selects the result
   (mi for <, ls for <=, eq for ==). */
static void
fcmp(struct a32_mc *m, int f32, int rd, int fs1, int fs2, const char *cc)
{
    E(m, "\tmov %s, #0\n", xn(rd));
    E(m, "\tvcmp.%s %s, %s\n", ff(f32), fr(f32, fs1), fr(f32, fs2));
    E(m, "\tvmrs APSR_nzcv, fpscr\n");
    if (m->thumb)
        E(m, "\tit %s\n", cc);
    E(m, "\tmov%s %s, #1\n", cc, xn(rd));
}
void a32_mc_feq(struct a32_mc *m, int f32, int rd, int fs1, int fs2) { fcmp(m, f32, rd, fs1, fs2, "eq"); }
void a32_mc_flt(struct a32_mc *m, int f32, int rd, int fs1, int fs2) { fcmp(m, f32, rd, fs1, fs2, "mi"); }
void a32_mc_fle(struct a32_mc *m, int f32, int rd, int fs1, int fs2) { fcmp(m, f32, rd, fs1, fs2, "ls"); }

/* ---- float conversions and int<->float bit moves ------------------------- */

/* int -> float: move the integer bits into a scratch single, then vcvt. */
void a32_mc_fcvt_f_w(struct a32_mc *m, int f32, int fd, int rs)
{
    E(m, "\tvmov %s, %s\n", A32_FSCRATCH, xn(rs));
    E(m, "\tvcvt.%s.s32 %s, %s\n", ff(f32), fr(f32, fd), A32_FSCRATCH);
}
/* float -> int, round toward zero (vcvt truncates). */
void a32_mc_fcvt_w_f(struct a32_mc *m, int f32, int rd, int fs)
{
    E(m, "\tvcvt.s32.%s %s, %s\n", ff(f32), A32_FSCRATCH, fr(f32, fs));
    E(m, "\tvmov %s, %s\n", xn(rd), A32_FSCRATCH);
}
/* float -> int, round to nearest (vcvtr uses the FPSCR mode, default RN). */
void a32_mc_fround(struct a32_mc *m, int f32, int rd, int fs)
{
    E(m, "\tvcvtr.s32.%s %s, %s\n", ff(f32), A32_FSCRATCH, fr(f32, fs));
    E(m, "\tvmov %s, %s\n", xn(rd), A32_FSCRATCH);
}
void a32_mc_fcvt_d_s(struct a32_mc *m, int fd, int fs)
{ E(m, "\tvcvt.f64.f32 %s, %s\n", dn(fd), sn(fs)); }
void a32_mc_fcvt_s_d(struct a32_mc *m, int fd, int fs)
{ E(m, "\tvcvt.f32.f64 %s, %s\n", sn(fd), dn(fs)); }
/* half conversions (_Float16): not wired yet. */
/* binary16 <-> double, via the f32 half-precision VFP conversions and the s15
   scratch single.  ARM has no direct f16/f64 form, so each goes through f32. */
void a32_mc_fcvt_d_h(struct a32_mc *m, int fd, int fs)
{
    E(m, "\tvcvtb.f32.f16 %s, %s\n", A32_FSCRATCH, sn(fs));
    E(m, "\tvcvt.f64.f32 %s, %s\n", dn(fd), A32_FSCRATCH);
}
void a32_mc_fcvt_h_d(struct a32_mc *m, int fd, int fs)
{
    E(m, "\tvcvt.f32.f64 %s, %s\n", A32_FSCRATCH, dn(fs));
    E(m, "\tvcvtb.f16.f32 %s, %s\n", sn(fd), A32_FSCRATCH);
}
void a32_mc_fmv_x_w(struct a32_mc *m, int rd, int fs) { E(m, "\tvmov %s, %s\n", xn(rd), sn(fs)); }
void a32_mc_fmv_w_x(struct a32_mc *m, int fd, int rs) { E(m, "\tvmov %s, %s\n", sn(fd), xn(rs)); }

/* ---- inline assembly ------------------------------------------------------ */

void a32_mc_asm(struct a32_mc *m, const char *text) { E(m, "%s\n", text); }

/****************************************************************
 * Globals
 ****************************************************************/

static void
emit_string_bytes(FILE *out, const char *s, int n)
{
    int k;
    fputs("\t.ascii \"", out);
    for (k = 0; k < n; k++) {
        unsigned char c = (unsigned char)s[k];
        if (c == '\\') fputs("\\\\", out);
        else if (c == '"') fputs("\\\"", out);
        else if (c == '\n') fputs("\\n", out);
        else if (c == '\t') fputs("\\t", out);
        else if (c == '\r') fputs("\\r", out);
        else if (c >= 0x20 && c < 0x7f) fputc(c, out);
        else fprintf(out, "\\%03o", c);
    }
    fputs("\"\n", out);
}

static const char *
sym_ref(char *buf, size_t n, const char *sym, int64_t addend)
{
    if (addend > 0) snprintf(buf, n, "%s + %lld", sym, (long long)addend);
    else if (addend < 0) snprintf(buf, n, "%s - %lld", sym, (long long)-addend);
    else snprintf(buf, n, "%s", sym);
    return buf;
}

static void
emit_init_image(FILE *out, struct ir_global *g)
{
    struct ir_init *it;
    int cur = 0;
    for (it = g->inits; it; it = it->next) {
        if (it->offset > cur) {
            fprintf(out, "\t.space %d\n", it->offset - cur);
            cur = it->offset;
        }
        if (it->sym) {
            char ref[160];
            fprintf(out, "\t.word %s\n", sym_ref(ref, sizeof ref, it->sym, it->ival));
        } else if (it->size == 8) {
            uint64_t b = (uint64_t)it->ival;
            fprintf(out, "\t.word 0x%08x\n", (unsigned)(b & 0xFFFFFFFF));
            fprintf(out, "\t.word 0x%08x\n", (unsigned)(b >> 32));
        } else if (it->size == 2)
            fprintf(out, "\t.short 0x%04x\n", (unsigned)(it->ival & 0xFFFF));
        else if (it->size == 1)
            fprintf(out, "\t.byte 0x%02x\n", (unsigned)(it->ival & 0xFF));
        else
            fprintf(out, "\t.word 0x%08x\n", (unsigned)it->ival);
        cur += it->size;
    }
    if (g->arr_size > cur)
        fprintf(out, "\t.space %d\n", g->arr_size - cur);
}

static int
global_is_bss(struct ir_global *g)
{ return !g->inits && !g->init_string && g->init_count == 0; }

static int
global_elsz(struct ir_global *g)
{
    switch (g->base_type) {
    case IR_I8:  return 1;
    case IR_I16: return 2;
    case IR_I64: return 8;
    case IR_F64: return 8;
    case IR_F80: return 16;         /* 80-bit extended in a 16-byte slot */
    default:     return 4;
    }
}

/* Emit a long double's 16-byte image: 10 canonical little-endian payload bytes
   (mantissa in init_ivals[0], sign/exp in init_ivals[1]) then 6 zero bytes.
   Bytes keep the image little-endian on every target, matching runtime/f80.c. */
static void
emit_f80_image(FILE *out, struct ir_global *g)
{
    unsigned long long mant = (unsigned long long)g->init_ivals[0];
    unsigned se = (unsigned)(g->init_ivals[1] & 0xffff);
    int bi;

    for (bi = 0; bi < 8; bi++)
        fprintf(out, "\t.byte 0x%02x\n", (unsigned)((mant >> (8 * bi)) & 0xff));
    fprintf(out, "\t.byte 0x%02x\n", se & 0xff);
    fprintf(out, "\t.byte 0x%02x\n", (se >> 8) & 0xff);
    for (bi = 0; bi < 6; bi++)
        fprintf(out, "\t.byte 0x00\n");
}

static struct ir_alias *cur_aliases;

static void
emit_aliases_for(FILE *out, const char *sym)
{
    for (struct ir_alias *al = cur_aliases; al; al = al->next) {
        if (strcmp(al->target, sym) != 0)
            continue;
        if (al->is_weak) fprintf(out, "\t.weak %s\n", al->name);
        else if (!al->is_local) fprintf(out, "\t.globl %s\n", al->name);
        fprintf(out, "%s:\n", al->name);
    }
}

static void
emit_global_head(FILE *out, struct ir_global *g)
{
    int alb = g->base_type == IR_F64 ? 8 : 4, e = 0;
    if (g->align > alb) alb = g->align;
    while ((1 << e) < alb) e++;
    fprintf(out, "\t.align %d\n", e);
    emit_aliases_for(out, g->name);
    if (g->is_weak) fprintf(out, "\t.weak %s\n", g->name);
    else if (!g->is_local) fprintf(out, "\t.globl %s\n", g->name);
    fprintf(out, "%s:\n", g->name);
}

static void
emit_global_def(FILE *out, struct ir_global *g)
{
    int elsz = global_elsz(g);
    if (g->is_strobj) {
        fprintf(out, "\t.word 0x%08x\n", 0xffffffffu);  /* KP_RC_STATIC */
        fprintf(out, "\t.word 0x%08x\n", 1u);           /* KP_OBJ_STRING */
        fprintf(out, "\t.word %d\n", g->init_strlen);
        fprintf(out, "\t.word %d\n", g->init_strlen);
        if (g->init_strlen > 0)
            emit_string_bytes(out, g->init_string, g->init_strlen);
        fprintf(out, "\t.byte 0\n");
    } else if (g->inits) {
        emit_init_image(out, g);
    } else if (g->base_type == IR_F80) {
        emit_f80_image(out, g);
    } else if (g->init_string) {
        emit_string_bytes(out, g->init_string, g->init_strlen);
    } else {
        int k;
        for (k = 0; k < g->init_count; k++) {
            if (g->init_syms && g->init_syms[k]) {
                char ref[160];
                fprintf(out, "\t.word %s\n",
                    sym_ref(ref, sizeof ref, g->init_syms[k], g->init_ivals[k]));
            } else if (g->base_type == IR_I64 || g->base_type == IR_F64) {
                uint64_t bits = (uint64_t)g->init_ivals[k];
                fprintf(out, "\t.word 0x%08x\n", (unsigned)(bits & 0xFFFFFFFF));
                fprintf(out, "\t.word 0x%08x\n", (unsigned)(bits >> 32));
            } else if (elsz == 1)
                fprintf(out, "\t.byte %" PRId64 "\n", g->init_ivals[k]);
            else if (elsz == 2)
                fprintf(out, "\t.short %" PRId64 "\n", g->init_ivals[k]);
            else
                fprintf(out, "\t.word %" PRId64 "\n", g->init_ivals[k]);
        }
        if (g->arr_size > g->init_count)
            fprintf(out, "\t.space %d\n", (g->arr_size - g->init_count) * elsz);
    }
}

static void
emit_globals(FILE *out, struct ir_program *prog)
{
    struct ir_global *g;
    int any_bss = 0, any_ro = 0;

    for (g = prog->globals; g; g = g->next) {
        if (!g->section) continue;
        fprintf(out, "\n\t.section %s,\"%s\",%%progbits\n", g->section,
                g->is_rodata ? "a" : "aw");
        emit_global_head(out, g);
        if (global_is_bss(g)) {
            int elsz = global_elsz(g);
            fprintf(out, "\t.space %d\n", (g->arr_size > 0) ? g->arr_size * elsz : elsz);
        } else {
            emit_global_def(out, g);
        }
    }

    fputs("\n\t.data\n", out);
    for (g = prog->globals; g; g = g->next) {
        if (g->section) continue;
        if (global_is_bss(g)) { any_bss = 1; continue; }
        if (g->is_rodata) { any_ro = 1; continue; }
        emit_global_head(out, g);
        emit_global_def(out, g);
    }

    if (any_ro) {
        fputs("\n\t.section .rodata\n", out);
        for (g = prog->globals; g; g = g->next) {
            if (g->section || global_is_bss(g) || !g->is_rodata) continue;
            emit_global_head(out, g);
            emit_global_def(out, g);
        }
    }

    if (!any_bss) return;

    fputs("\n\t.bss\n", out);
    for (g = prog->globals; g; g = g->next) {
        int elsz = global_elsz(g), sz;
        if (g->section || !global_is_bss(g)) continue;
        emit_global_head(out, g);
        sz = (g->arr_size > 0) ? g->arr_size * elsz : elsz;
        fprintf(out, "\t.space %d\n", sz);
    }
}

/****************************************************************
 * Entry point
 ****************************************************************/

void
target_emit(FILE *out, struct ir_program *prog)
{
    struct ir_func *fn;
    struct a32_mc *m;
    int serial = 0;

    cur_aliases = prog->aliases;
    fputs("@ skjegg: generated ARMv7-A (EABI, hard-float) assembly\n", out);
    fputs("\t.syntax unified\n\t.arch armv7ve\n\t.fpu vfpv4-d16\n", out);
    if (target_thumb)
        fputs("\t.thumb\n", out);

    for (fn = prog->funcs; fn; fn = fn->next) {
        if (fn->src_file) {
            fprintf(out, "\t.file 1 \"%s\"\n", fn->src_file);
            break;
        }
    }

    m = a32t_new(out);
    if (!m) {
        fputs("arm32_mc_text: out of memory\n", stderr);
        exit(1);
    }
    for (fn = prog->funcs; fn; fn = fn->next) {
        char err[128];
        int fserial = ++serial;

        if (fn->section)
            fprintf(out, "\n\t.section\t%s,\"ax\",%%progbits\n\t.align 2\n", fn->section);
        else if (target_function_sections)
            fprintf(out, "\n\t.section\t.text.%s,\"ax\",%%progbits\n\t.align 2\n", fn->name);
        else
            fprintf(out, "\n\t.text\n\t.align 2\n");
        if (fn->is_weak)
            fprintf(out, "\t.weak %s\n", fn->name);
        else if (!fn->is_local)
            fprintf(out, "\t.globl %s\n", fn->name);
        fprintf(out, "\t.type %s, %%function\n", fn->name);
        if (target_thumb)
            fprintf(out, "\t.thumb_func\n");
        emit_aliases_for(out, fn->name);
        fprintf(out, "%s:\n", fn->name);

        a32t_begin_func(m, fserial);
        if (a32_select_func(m, fn,
                            target_aot_trap_guarded ? A32_TRAP_GUARDED
                                                    : A32_TRAP_HARDWARE,
                            err, sizeof err) != 0) {
            fprintf(stderr, "arm32_mc_text: %s\n", err);
            exit(1);
        }
        fprintf(out, ".Lfunc_end%d:\n", fserial);
        fprintf(out, "\t.size %s, .Lfunc_end%d-%s\n", fn->name, fserial, fn->name);
    }
    a32t_free(m);

    emit_globals(out, prog);
}
