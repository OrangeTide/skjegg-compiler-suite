/* fuzz_tms9900.c : differential tester and golden-corpus tool.
 * SPDX-License-Identifier: 0BSD OR CC0-1.0
 *
 * The TMS9900 has no public per-instruction test corpus, so this builds
 * one by differential testing. A second, independent reference core
 * (ref_*) executes alongside the library core. The reference derives its
 * flags straight from native C signed and unsigned arithmetic, a
 * different derivation than the library's bit-level formulas, so when the
 * two agree across millions of random states it is real evidence rather
 * than a core checked against itself.
 *
 * Each case is a pure function of a 32-bit seed: the seed fills memory,
 * picks the workspace, program counter, status and a random valid
 * instruction. That keeps a frozen corpus tiny: a line stores only the
 * seed and the agreed final state (WP, PC, ST and a hash of memory and
 * CRU), which `check` later replays against the library core alone.
 *
 * Modes:
 *   fuzz  <count> [start_seed]   differential-test count cases, fail loud
 *   gen   <count> <file>         write a corpus of agreed cases
 *   check <file>                 replay a corpus against the library core
 */

#define TMS9900_IMPLEMENTATION
#include "tms9900.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/****************************************************************
 * Deterministic PRNG (xorshift32), independent of libc rand.
 ****************************************************************/

static uint32_t
xorshift(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

/****************************************************************
 * Independent reference core. Operates directly on a flat 64K
 * big-endian memory and a 4096-bit CRU space.
 ****************************************************************/

#define ST_LGT 0x8000u
#define ST_AGT 0x4000u
#define ST_EQ  0x2000u
#define ST_C   0x1000u
#define ST_OV  0x0800u
#define ST_OP  0x0400u
#define ST_X   0x0200u
#define ST_MK  0x000Fu

struct refm {
    uint8_t *mem;
    uint8_t *cru;
    uint16_t wp, pc, st;
    uint8_t  mid_flag;
};

#define ST_RSVD 0x01F0u          /* ST7-ST11 */
#define VEC_MID 0x0008u
#define CRU_MID 0x0FEDu

/* Illegal (MID) opcodes, TMS9995 data manual Section 4.5.15. */
static int
ref_is_mid(uint16_t ir)
{
    if (ir >= 0x1000)                   return 0;
    if (ir <= 0x007F)                   return 1;
    if (ir >= 0x00A0 && ir <= 0x017F)   return 1;
    if (ir >= 0x0210 && ir <= 0x021F)   return 1;
    if (ir >= 0x0230 && ir <= 0x023F)   return 1;
    if (ir >= 0x0250 && ir <= 0x025F)   return 1;
    if (ir >= 0x0270 && ir <= 0x027F)   return 1;
    if (ir >= 0x0290 && ir <= 0x029F)   return 1;
    if (ir >= 0x02B0 && ir <= 0x02BF)   return 1;
    if (ir >= 0x02D0 && ir <= 0x02DF)   return 1;
    if (ir >= 0x02E1 && ir <= 0x02FF)   return 1;
    if (ir >= 0x0301 && ir <= 0x033F)   return 1;
    if (ir >= 0x0341 && ir <= 0x035F)   return 1;
    if (ir >= 0x0361 && ir <= 0x037F)   return 1;
    if (ir >= 0x0381 && ir <= 0x039F)   return 1;
    if (ir >= 0x03A1 && ir <= 0x03BF)   return 1;
    if (ir >= 0x03C1 && ir <= 0x03DF)   return 1;
    if (ir >= 0x03E1 && ir <= 0x03FF)   return 1;
    if (ir >= 0x0780 && ir <= 0x07FF)   return 1;
    if (ir >= 0x0C00 && ir <= 0x0FFF)   return 1;
    return 0;
}

static uint16_t
ref_rd(struct refm *m, uint16_t a)
{
    a &= 0xFFFE;
    return (uint16_t)((m->mem[a] << 8) | m->mem[(a + 1) & 0xFFFF]);
}

static void
ref_wr(struct refm *m, uint16_t a, uint16_t v)
{
    a &= 0xFFFE;
    m->mem[a] = (uint8_t)(v >> 8);
    m->mem[(a + 1) & 0xFFFF] = (uint8_t)(v & 0xFF);
}

static uint8_t
ref_rdb(struct refm *m, uint16_t a)
{
    uint16_t w = ref_rd(m, a);
    return (a & 1) ? (uint8_t)(w & 0xFF) : (uint8_t)(w >> 8);
}

static void
ref_wrb(struct refm *m, uint16_t a, uint8_t b)
{
    uint16_t w = ref_rd(m, a);
    if (a & 1)
        w = (uint16_t)((w & 0xFF00) | b);
    else
        w = (uint16_t)((w & 0x00FF) | ((uint16_t)b << 8));
    ref_wr(m, a, w);
}

static uint16_t ref_rr(struct refm *m, int n)
{ return ref_rd(m, (uint16_t)(m->wp + 2 * n)); }
static void ref_wrr(struct refm *m, int n, uint16_t v)
{ ref_wr(m, (uint16_t)(m->wp + 2 * n), v); }

static uint16_t
ref_fetch(struct refm *m)
{
    uint16_t w = ref_rd(m, m->pc);
    m->pc = (uint16_t)(m->pc + 2);
    return w;
}

static void
ref_setbit(struct refm *m, uint16_t bit, int on)
{
    if (on) m->st |= bit; else m->st &= (uint16_t)~bit;
}

/* Flags from native C comparisons (independent derivation). */
static void
ref_cmp(struct refm *m, uint16_t a, uint16_t b, int byte)
{
    if (byte) {
        uint8_t ua = (uint8_t)a, ub = (uint8_t)b;
        ref_setbit(m, ST_EQ, ua == ub);
        ref_setbit(m, ST_LGT, ua > ub);
        ref_setbit(m, ST_AGT, (int8_t)ua > (int8_t)ub);
    } else {
        ref_setbit(m, ST_EQ, a == b);
        ref_setbit(m, ST_LGT, a > b);
        ref_setbit(m, ST_AGT, (int16_t)a > (int16_t)b);
    }
}

static int
ref_parity(uint8_t v)
{
    int c = 0;
    while (v) { c ^= 1; v = (uint8_t)(v & (v - 1)); }
    return c;
}

static uint16_t
ref_add(struct refm *m, uint16_t a, uint16_t b, int byte)
{
    if (byte) {
        unsigned u = (unsigned)(a & 0xFF) + (unsigned)(b & 0xFF);
        int s = (int)(int8_t)a + (int)(int8_t)b;
        ref_setbit(m, ST_C, u > 0xFF);
        ref_setbit(m, ST_OV, s < -128 || s > 127);
        return (uint16_t)(u & 0xFF);
    } else {
        uint32_t u = (uint32_t)a + (uint32_t)b;
        int32_t s = (int32_t)(int16_t)a + (int32_t)(int16_t)b;
        ref_setbit(m, ST_C, u > 0xFFFF);
        ref_setbit(m, ST_OV, s < -32768 || s > 32767);
        return (uint16_t)(u & 0xFFFF);
    }
}

static uint16_t
ref_sub(struct refm *m, uint16_t a, uint16_t b, int byte)
{
    if (byte) {
        uint8_t ua = (uint8_t)a, ub = (uint8_t)b;
        int s = (int)(int8_t)ua - (int)(int8_t)ub;
        ref_setbit(m, ST_C, ua >= ub);
        ref_setbit(m, ST_OV, s < -128 || s > 127);
        return (uint16_t)((ua - ub) & 0xFF);
    } else {
        int32_t s = (int32_t)(int16_t)a - (int32_t)(int16_t)b;
        ref_setbit(m, ST_C, a >= b);
        ref_setbit(m, ST_OV, s < -32768 || s > 32767);
        return (uint16_t)((a - b) & 0xFFFF);
    }
}

static uint16_t
ref_ea(struct refm *m, int mode, int reg, int byte)
{
    uint16_t a;
    switch (mode) {
    case 0: return (uint16_t)(m->wp + 2 * reg);
    case 1: return ref_rr(m, reg);
    case 2:
        a = ref_fetch(m);
        if (reg) a = (uint16_t)(a + ref_rr(m, reg));
        return a;
    default:
        a = ref_rr(m, reg);
        ref_wrr(m, reg, (uint16_t)(a + (byte ? 1 : 2)));
        return a;
    }
}

static void
ref_context(struct refm *m, uint16_t nwp, uint16_t npc)
{
    uint16_t owp = m->wp, opc = m->pc, ost = m->st;
    m->wp = nwp;
    ref_wrr(m, 13, owp);
    ref_wrr(m, 14, opc);
    ref_wrr(m, 15, ost);
    m->pc = npc;
}

static void ref_step(struct refm *m);

static void
ref_mid(struct refm *m, uint16_t ir)
{
    uint16_t nwp = ref_rd(m, VEC_MID);
    uint16_t npc = ref_rd(m, (uint16_t)(VEC_MID + 2));
    (void)ir;
    m->mid_flag = 1;
    ref_context(m, nwp, npc);
    m->st &= (uint16_t)~(ST_RSVD | ST_MK);
    m->st |= 0x0001;
}

static void
ref_exec(struct refm *m, uint16_t ir)
{
    int top = (ir >> 12) & 0xF;

    if (ref_is_mid(ir)) {                /* illegal opcode -> MID trap */
        ref_mid(m, ir);
        return;
    }

    if (top >= 0x4) {                    /* format I */
        int op = top, byte = top & 1;
        int td = (ir >> 10) & 3, d = (ir >> 6) & 0xF;
        int ts = (ir >> 4) & 3, s = ir & 0xF;
        uint16_t sa = ref_ea(m, ts, s, byte);
        uint16_t sv = byte ? ref_rdb(m, sa) : ref_rd(m, sa);
        uint16_t da = ref_ea(m, td, d, byte);
        uint16_t dv, r;
        if (op == 0xC || op == 0xD) {    /* MOV / MOVB */
            r = sv;
            if (byte) { ref_wrb(m, da, (uint8_t)r);
                        ref_setbit(m, ST_OP, ref_parity((uint8_t)r)); }
            else ref_wr(m, da, r);
            ref_cmp(m, r, 0, byte);
            return;
        }
        dv = byte ? ref_rdb(m, da) : ref_rd(m, da);
        switch (op) {
        case 0x8: case 0x9:              /* C / CB */
            ref_cmp(m, sv, dv, byte);
            if (byte) ref_setbit(m, ST_OP, ref_parity((uint8_t)sv));
            return;
        case 0xA: case 0xB: r = ref_add(m, dv, sv, byte); break;
        case 0x6: case 0x7: r = ref_sub(m, dv, sv, byte); break;
        case 0xE: case 0xF: r = (uint16_t)(dv | sv); break;
        case 0x4: case 0x5: r = (uint16_t)(dv & ~sv); break;
        default: r = sv; break;
        }
        if (byte) { ref_wrb(m, da, (uint8_t)r);
                    ref_setbit(m, ST_OP, ref_parity((uint8_t)r)); }
        else ref_wr(m, da, r);
        ref_cmp(m, r, 0, byte);
        return;
    }

    if (ir >= 0x3000) {
        int op = (ir >> 10) & 0x3F;
        int d = (ir >> 6) & 0xF, ts = (ir >> 4) & 3, s = ir & 0xF;
        if (op == 0x0C || op == 0x0D) {  /* LDCR / STCR */
            int c = (ir >> 6) & 0xF, count = c ? c : 16;
            int byte = count <= 8, i;
            uint16_t base = (uint16_t)((ref_rr(m, 12) >> 1) & 0xFFF);
            uint16_t sa = ref_ea(m, ts, s, byte);
            if (op == 0x0C) {
                uint16_t v = byte ? ref_rdb(m, sa) : ref_rd(m, sa);
                for (i = 0; i < count; i++)
                    m->cru[(base + i) & 0xFFF] = (v >> i) & 1;
                ref_cmp(m, v, 0, byte);
                if (byte) ref_setbit(m, ST_OP, ref_parity((uint8_t)v));
            } else {
                uint16_t v = 0;
                for (i = 0; i < count; i++)
                    if (m->cru[(base + i) & 0xFFF] & 1)
                        v |= (uint16_t)(1u << i);
                if (byte) ref_wrb(m, sa, (uint8_t)v); else ref_wr(m, sa, v);
                ref_cmp(m, v, 0, byte);
                if (byte) ref_setbit(m, ST_OP, ref_parity((uint8_t)v));
            }
            return;
        }
        /* MPY / DIV */
        {
            uint16_t sa = ref_ea(m, ts, s, 0);
            uint16_t sv = ref_rd(m, sa);
            if (op == 0x0E) {
                uint32_t p = (uint32_t)sv * (uint32_t)ref_rr(m, d);
                ref_wrr(m, d, (uint16_t)(p >> 16));
                ref_wrr(m, (d + 1) & 0xF, (uint16_t)(p & 0xFFFF));
            } else {
                uint16_t hi = ref_rr(m, d);
                uint16_t lo = ref_rr(m, (d + 1) & 0xF);
                if (sv <= hi) {
                    m->st |= ST_OV;
                } else {
                    uint32_t dd = ((uint32_t)hi << 16) | lo;
                    m->st &= (uint16_t)~ST_OV;
                    ref_wrr(m, d, (uint16_t)(dd / sv));
                    ref_wrr(m, (d + 1) & 0xF, (uint16_t)(dd % sv));
                }
            }
            return;
        }
    }

    if (ir >= 0x2000) {                  /* COC / CZC / XOR / XOP */
        int op = (ir >> 10) & 0x3F;
        int d = (ir >> 6) & 0xF, ts = (ir >> 4) & 3, s = ir & 0xF;
        if (op == 0x0B) {                /* XOP */
            uint16_t sea = ref_ea(m, ts, s, 0);
            uint16_t vec = (uint16_t)(0x0040 + 4 * d);
            uint16_t nwp = ref_rd(m, vec);
            uint16_t npc = ref_rd(m, (uint16_t)(vec + 2));
            ref_context(m, nwp, npc);
            ref_wrr(m, 11, sea);
            m->st &= (uint16_t)~ST_RSVD;  /* XOP clears ST7-ST11 */
            m->st |= ST_X;
            return;
        }
        {
            uint16_t sa = ref_ea(m, ts, s, 0);
            uint16_t sv = ref_rd(m, sa);
            uint16_t dv = ref_rr(m, d);
            if (op == 0x08) ref_setbit(m, ST_EQ, (sv & dv) == sv);
            else if (op == 0x09) ref_setbit(m, ST_EQ, (sv & ~dv) == sv);
            else { uint16_t r = (uint16_t)(sv ^ dv);
                   ref_wrr(m, d, r); ref_cmp(m, r, 0, 0); }
            return;
        }
    }

    if (ir >= 0x1000) {                  /* jumps + single-bit CRU */
        int op = (ir >> 8) & 0xFF;
        int8_t disp = (int8_t)(ir & 0xFF);
        uint16_t target = (uint16_t)(m->pc + 2 * disp);
        uint16_t st = m->st;
        int take = 0;
        switch (op) {
        case 0x10: take = 1; break;
        case 0x11: take = !(st & (ST_AGT | ST_EQ)); break;
        case 0x12: take = !(st & ST_LGT) || (st & ST_EQ); break;
        case 0x13: take = (st & ST_EQ) != 0; break;
        case 0x14: take = (st & ST_LGT) || (st & ST_EQ); break;
        case 0x15: take = (st & ST_AGT) != 0; break;
        case 0x16: take = !(st & ST_EQ); break;
        case 0x17: take = !(st & ST_C); break;
        case 0x18: take = (st & ST_C) != 0; break;
        case 0x19: take = !(st & ST_OV); break;
        case 0x1A: take = !(st & ST_LGT) && !(st & ST_EQ); break;
        case 0x1B: take = (st & ST_LGT) && !(st & ST_EQ); break;
        case 0x1C: take = (st & ST_OP) != 0; break;
        case 0x1D: case 0x1E: case 0x1F:
        {
            uint16_t base = (uint16_t)((ref_rr(m, 12) >> 1) & 0xFFF);
            uint16_t ba = (uint16_t)((base + disp) & 0xFFF);
            if (ba == CRU_MID) {         /* on-chip MID flag */
                if (op == 0x1D) m->mid_flag = 1;
                else if (op == 0x1E) m->mid_flag = 0;
                else ref_setbit(m, ST_EQ, m->mid_flag);
                return;
            }
            if (op == 0x1D) m->cru[ba] = 1;
            else if (op == 0x1E) m->cru[ba] = 0;
            else ref_setbit(m, ST_EQ, m->cru[ba] & 1);
            return;
        }
        default: break;
        }
        if (take) m->pc = target;
        return;
    }

    if (ir >= 0x0800) {                  /* shifts */
        int op = (ir >> 8) & 0xFF;
        int cnt = (ir >> 4) & 0xF, w = ir & 0xF;
        uint16_t v = ref_rr(m, w);
        int carry = 0, overflow = 0, i;
        if (cnt == 0) { cnt = ref_rr(m, 0) & 0xF; if (cnt == 0) cnt = 16; }
        for (i = 0; i < cnt; i++) {
            switch (op) {
            case 0x08: carry = v & 1; v = (uint16_t)((v >> 1) | (v & 0x8000));
                       break;
            case 0x09: carry = v & 1; v = (uint16_t)(v >> 1); break;
            case 0x0A:
                carry = (v >> 15) & 1;
                v = (uint16_t)(v << 1);
                if (((v >> 15) & 1) != carry)
                    overflow = 1;
                break;
            case 0x0B: carry = v & 1;
                       v = (uint16_t)((v >> 1) | (carry << 15)); break;
            default: break;
            }
        }
        ref_wrr(m, w, v);
        ref_cmp(m, v, 0, 0);
        ref_setbit(m, ST_C, carry);
        if (op == 0x0A) ref_setbit(m, ST_OV, overflow);
        return;
    }

    if (ir >= 0x0400) {                  /* single operand */
        int op = (ir >> 6) & 0x3FF;
        int ts = (ir >> 4) & 3, s = ir & 0xF;
        uint16_t sa, v, r;
        switch (op) {
        case 0x10: { uint16_t nwp, npc;
            sa = ref_ea(m, ts, s, 0);
            nwp = ref_rd(m, sa); npc = ref_rd(m, (uint16_t)(sa + 2));
            ref_context(m, nwp, npc); return; }
        case 0x11: m->pc = ref_ea(m, ts, s, 0); return;
        case 0x12: sa = ref_ea(m, ts, s, 0); ref_exec(m, ref_rd(m, sa));
                   return;
        case 0x13: sa = ref_ea(m, ts, s, 0); ref_wr(m, sa, 0); return;
        case 0x14: sa = ref_ea(m, ts, s, 0); v = ref_rd(m, sa);
                   r = ref_sub(m, 0, v, 0); ref_wr(m, sa, r);
                   ref_cmp(m, r, 0, 0); return;
        case 0x15: sa = ref_ea(m, ts, s, 0); v = ref_rd(m, sa);
                   r = (uint16_t)~v; ref_wr(m, sa, r);
                   ref_cmp(m, r, 0, 0); return;
        case 0x16: sa = ref_ea(m, ts, s, 0); v = ref_rd(m, sa);
                   r = ref_add(m, v, 1, 0); ref_wr(m, sa, r);
                   ref_cmp(m, r, 0, 0); return;
        case 0x17: sa = ref_ea(m, ts, s, 0); v = ref_rd(m, sa);
                   r = ref_add(m, v, 2, 0); ref_wr(m, sa, r);
                   ref_cmp(m, r, 0, 0); return;
        case 0x18: sa = ref_ea(m, ts, s, 0); v = ref_rd(m, sa);
                   r = ref_sub(m, v, 1, 0); ref_wr(m, sa, r);
                   ref_cmp(m, r, 0, 0); return;
        case 0x19: sa = ref_ea(m, ts, s, 0); v = ref_rd(m, sa);
                   r = ref_sub(m, v, 2, 0); ref_wr(m, sa, r);
                   ref_cmp(m, r, 0, 0); return;
        case 0x1A: sa = ref_ea(m, ts, s, 0); ref_wrr(m, 11, m->pc);
                   m->pc = sa; return;
        case 0x1B: sa = ref_ea(m, ts, s, 0); v = ref_rd(m, sa);
                   ref_wr(m, sa, (uint16_t)((v >> 8) | (v << 8))); return;
        case 0x1C: sa = ref_ea(m, ts, s, 0); ref_wr(m, sa, 0xFFFF); return;
        case 0x1D: sa = ref_ea(m, ts, s, 0); v = ref_rd(m, sa);
                   ref_cmp(m, v, 0, 0);
                   ref_setbit(m, ST_OV, v == 0x8000);
                   ref_setbit(m, ST_C, 0);
                   if (v & 0x8000) ref_wr(m, sa, (uint16_t)(0u - v));
                   return;
        default: return;
        }
    }

    if (ir >= 0x0340) {                  /* control */
        int op = (ir >> 5) & 0x7FF;
        if (op == 0x01B) m->st &= (uint16_t)~ST_MK;        /* RSET */
        else if (op == 0x01C) {                            /* RTWP */
            uint16_t nwp = ref_rr(m, 13), npc = ref_rr(m, 14),
                     nst = ref_rr(m, 15);
            m->wp = nwp; m->pc = npc; m->st = nst;
        }
        /* IDLE/CKON/CKOF/LREX have no architectural state change here. */
        return;
    }

    if (ir >= 0x0200) {                  /* immediate / internal reg */
        int op = (ir >> 4) & 0xFFF, w = ir & 0xF;
        uint16_t imm, v, r;
        switch (op) {
        case 0x020: imm = ref_fetch(m); ref_wrr(m, w, imm);
                    ref_cmp(m, imm, 0, 0); return;
        case 0x022: imm = ref_fetch(m); v = ref_rr(m, w);
                    r = ref_add(m, v, imm, 0); ref_wrr(m, w, r);
                    ref_cmp(m, r, 0, 0); return;
        case 0x024: imm = ref_fetch(m); v = ref_rr(m, w);
                    r = (uint16_t)(v & imm); ref_wrr(m, w, r);
                    ref_cmp(m, r, 0, 0); return;
        case 0x026: imm = ref_fetch(m); v = ref_rr(m, w);
                    r = (uint16_t)(v | imm); ref_wrr(m, w, r);
                    ref_cmp(m, r, 0, 0); return;
        case 0x028: imm = ref_fetch(m); v = ref_rr(m, w);
                    ref_cmp(m, v, imm, 0); return;
        case 0x02A: ref_wrr(m, w, m->wp); return;
        case 0x02C: ref_wrr(m, w, m->st); return;
        case 0x02E: imm = ref_fetch(m); m->wp = imm; return;
        case 0x030: imm = ref_fetch(m);
                    m->st = (uint16_t)((m->st & ~ST_MK) | (imm & ST_MK));
                    return;
        default: return;
        }
    }

    if (ir >= 0x0180) {                  /* MPYS / DIVS (signed) */
        int op = (ir >> 6) & 0x3FF, ts = (ir >> 4) & 3, s = ir & 0xF;
        if (op == 0x07) {                /* MPYS */
            int16_t src = (int16_t)ref_rd(m, ref_ea(m, ts, s, 0));
            int16_t mul = (int16_t)ref_rr(m, 0);
            int32_t prod = (int32_t)src * (int32_t)mul;
            uint32_t u = (uint32_t)prod;
            ref_wrr(m, 0, (uint16_t)(u >> 16));
            ref_wrr(m, 1, (uint16_t)(u & 0xFFFF));
            ref_setbit(m, ST_EQ, prod == 0);
            ref_setbit(m, ST_LGT, u != 0);
            ref_setbit(m, ST_AGT, prod > 0);
        } else if (op == 0x06) {         /* DIVS */
            int16_t divisor = (int16_t)ref_rd(m, ref_ea(m, ts, s, 0));
            int32_t dividend = (int32_t)(((uint32_t)ref_rr(m, 0) << 16) |
                                         ref_rr(m, 1));
            if (divisor == 0 ||
                (divisor == -1 && dividend == (-2147483647 - 1))) {
                m->st |= ST_OV;
            } else {
                int32_t quot = dividend / divisor;
                if (quot < -32768 || quot > 32767) {
                    m->st |= ST_OV;
                } else {
                    m->st &= (uint16_t)~ST_OV;
                    ref_wrr(m, 0, (uint16_t)quot);
                    ref_wrr(m, 1, (uint16_t)(dividend % divisor));
                    ref_cmp(m, (uint16_t)quot, 0, 0);
                }
            }
        }
        return;
    }

    if ((ir & 0xFFE0) == 0x0080) {       /* LST / LWP (TMS9995) */
        int w = ir & 0xF;
        if (ir & 0x0010) m->wp = ref_rr(m, w);   /* LWP */
        else             m->st = ref_rr(m, w);   /* LST */
        return;
    }
    /* Undefined opcode: no state change in the reference. */
}

static void
ref_step(struct refm *m)
{
    ref_exec(m, ref_fetch(m));
}

/****************************************************************
 * Library core host: a flat 64K memory and CRU space.
 ****************************************************************/

static uint8_t g_mem[0x10000];
static uint8_t g_cru[4096];

static uint16_t host_rd(void *u, uint16_t a)
{ (void)u; return (uint16_t)((g_mem[a] << 8) | g_mem[(a + 1) & 0xFFFF]); }
static void host_wr(void *u, uint16_t a, uint16_t v)
{ (void)u; g_mem[a] = (uint8_t)(v >> 8);
  g_mem[(a + 1) & 0xFFFF] = (uint8_t)(v & 0xFF); }
static uint8_t host_cru_rd(void *u, uint16_t a)
{ (void)u; return g_cru[a & 0xFFF]; }
static void host_cru_wr(void *u, uint16_t a, uint8_t b)
{ (void)u; g_cru[a & 0xFFF] = b & 1; }

static const struct tms9900_hooks hooks = {
    host_rd, host_wr, host_cru_rd, host_cru_wr, NULL, NULL, NULL,
};

/****************************************************************
 * Case generation. A case is a pure function of its seed.
 ****************************************************************/

/* Build a random valid instruction word. X (execute) and the no-op
 * control instructions are excluded: X can chain through random memory,
 * and the controls touch only external pins. Everything else is fair
 * game. */
static uint16_t
gen_instruction(uint32_t *rng)
{
    uint32_t r = xorshift(rng);
    int kind = r % 9;
    int td = (xorshift(rng) >> 3) & 3;
    int d  = (xorshift(rng) >> 3) & 0xF;
    int ts = (xorshift(rng) >> 3) & 3;
    int s  = (xorshift(rng) >> 3) & 0xF;

    switch (kind) {
    case 0: { /* format I */
        static const int ops[] = {4,5,6,7,8,9,10,11,12,13,14,15};
        int op = ops[(xorshift(rng) >> 3) % 12];
        return (uint16_t)((op << 12) | (td << 10) | (d << 6) |
                          (ts << 4) | s);
    }
    case 1: { /* jumps and single-bit CRU */
        static const int ops[] = {0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
                                  0x18,0x19,0x1A,0x1B,0x1C,0x1D,0x1E,0x1F};
        int op = ops[(xorshift(rng) >> 3) % 16];
        int disp = (xorshift(rng) >> 3) & 0xFF;
        return (uint16_t)((op << 8) | disp);
    }
    case 2: { /* COC/CZC/XOR/XOP/MPY/DIV */
        static const int ops[] = {0x08,0x09,0x0A,0x0B,0x0E,0x0F};
        int op = ops[(xorshift(rng) >> 3) % 6];
        return (uint16_t)((op << 10) | (d << 6) | (ts << 4) | s);
    }
    case 3: { /* LDCR/STCR */
        int op = (xorshift(rng) & 1) ? 0x0D : 0x0C;
        int c = (xorshift(rng) >> 3) & 0xF;
        return (uint16_t)((op << 10) | (c << 6) | (ts << 4) | s);
    }
    case 4: { /* shifts */
        static const int ops[] = {0x08,0x09,0x0A,0x0B};
        int op = ops[(xorshift(rng) >> 3) % 4];
        int cnt = (xorshift(rng) >> 3) & 0xF;
        return (uint16_t)((op << 8) | (cnt << 4) | s);
    }
    case 5: { /* single operand, minus X */
        static const int ops[] = {0x10,0x11,0x13,0x14,0x15,0x16,0x17,0x18,
                                  0x19,0x1A,0x1B,0x1C,0x1D};
        int op = ops[(xorshift(rng) >> 3) % 13];
        return (uint16_t)((op << 6) | (ts << 4) | s);
    }
    case 6: { /* immediate / internal register */
        static const int ops[] = {0x008,0x009,0x020,0x022,0x024,0x026,
                                  0x028,0x02A,0x02C,0x02E,0x030};
        int op = ops[(xorshift(rng) >> 3) % 11];
        return (uint16_t)((op << 4) | s);
    }
    case 7: { /* MPYS / DIVS (signed) */
        int op = (xorshift(rng) & 1) ? 0x07 : 0x06;
        return (uint16_t)((op << 6) | (ts << 4) | s);
    }
    case 8: /* low opcode space: dense in MID (illegal) encodings */
        return (uint16_t)(xorshift(rng) & 0x0FFF);
    default: { /* another format I for weight */
        static const int ops[] = {4,5,6,7,8,9,10,11,12,13,14,15};
        int op = ops[(xorshift(rng) >> 3) % 12];
        return (uint16_t)((op << 12) | (td << 10) | (d << 6) |
                          (ts << 4) | s);
    }
    }
}

/* Fill the shared template buffers from a seed and return the chosen
 * WP, PC and ST. */
static void
build_case(uint32_t seed, uint8_t *mem, uint8_t *cru,
           uint16_t *wp, uint16_t *pc, uint16_t *st)
{
    uint32_t rng = seed ? seed : 0xA5A5A5A5u;
    int i;
    uint16_t ir, w, p;

    /* Memory starts cleared. Randomness is scattered only where an
     * instruction can draw rich operand values: the 16 workspace
     * registers and the bytes that follow the program counter (used as
     * extension words by symbolic and indexed modes). Operands that
     * resolve elsewhere read the zeroed background deterministically.
     * This keeps each case cheap to build while leaving the whole 64K
     * open to writes, which the full-memory compare still catches. */
    memset(mem, 0, 0x10000);
    for (i = 0; i < 4096; i += 32) {        /* 32 CRU bits per draw */
        uint32_t bits = xorshift(&rng);
        int j;
        for (j = 0; j < 32; j++)
            cru[i + j] = (bits >> j) & 1;
    }

    w = (uint16_t)(0x1000 + ((xorshift(&rng) >> 3) & 0x0FFE));
    p = (uint16_t)(0x2000 + ((xorshift(&rng) >> 3) & 0x0FFE));
    *wp = w;
    *pc = p;
    *st = (uint16_t)(xorshift(&rng) & 0xFFFF);

    for (i = 0; i < 32; i++)                 /* R0-R15 */
        mem[(uint16_t)(w + i)] = (uint8_t)(xorshift(&rng) >> 7);
    for (i = 2; i < 12; i++)                 /* extension words after PC */
        mem[(uint16_t)(p + i)] = (uint8_t)(xorshift(&rng) >> 7);

    ir = gen_instruction(&rng);
    mem[p] = (uint8_t)(ir >> 8);
    mem[p + 1] = (uint8_t)(ir & 0xFF);
}

/* FNV-1a over memory and CRU: the compact fingerprint of machine state. */
static uint64_t
state_hash(const uint8_t *mem, const uint8_t *cru)
{
    uint64_t h = 1469598103934665603ULL;
    int i;
    for (i = 0; i < 0x10000; i++) { h ^= mem[i]; h *= 1099511628211ULL; }
    for (i = 0; i < 4096; i++) { h ^= cru[i]; h *= 1099511628211ULL; }
    return h;
}

/****************************************************************
 * Modes.
 ****************************************************************/

static uint8_t g_rmem[0x10000];
static uint8_t g_rcru[4096];
static struct tms9900 cpu;

/* Run one seeded case on both cores. Fills out the library core's final
 * state. Returns 0 if the two cores agree, non-zero on divergence. */
static int
run_case(uint32_t seed, uint16_t *fwp, uint16_t *fpc, uint16_t *fst,
         uint64_t *fhash, int want_hash, int verbose)
{
    struct refm rm;
    uint16_t wp, pc, st;

    build_case(seed, g_mem, g_cru, &wp, &pc, &st);
    memcpy(g_rmem, g_mem, sizeof g_mem);
    memcpy(g_rcru, g_cru, sizeof g_cru);

    /* Library core. */
    cpu.wp = wp; cpu.pc = pc; cpu.st = st;
    cpu.idle = 0; cpu.irq = 0; cpu.onchip = 0;
    cpu.load_pending = 0; cpu.cycles = 0; cpu.mid_flag = 0;
    cpu.irq_defer = 0;
    tms9900_step(&cpu);

    /* Reference core. */
    rm.mem = g_rmem; rm.cru = g_rcru; rm.wp = wp; rm.pc = pc; rm.st = st;
    rm.mid_flag = 0;
    ref_step(&rm);

    *fwp = cpu.wp; *fpc = cpu.pc; *fst = cpu.st;
    *fhash = want_hash ? state_hash(g_mem, g_cru) : 0;

    if (cpu.wp != rm.wp || cpu.pc != rm.pc || cpu.st != rm.st ||
        memcmp(g_mem, g_rmem, sizeof g_mem) != 0 ||
        memcmp(g_cru, g_rcru, sizeof g_cru) != 0) {
        if (verbose) {
            uint16_t ir = (uint16_t)((g_mem[pc] << 8) | g_mem[pc + 1]);
            int i;
            printf("DIVERGE seed=%08X ir=%04X wp=%04X pc=%04X st=%04X\n",
                   seed, ir, wp, pc, st);
            printf("  core: wp=%04X pc=%04X st=%04X\n",
                   cpu.wp, cpu.pc, cpu.st);
            printf("  ref : wp=%04X pc=%04X st=%04X\n",
                   rm.wp, rm.pc, rm.st);
            for (i = 0; i < 0x10000; i++)
                if (g_mem[i] != g_rmem[i])
                    printf("  mem[%04X] core=%02X ref=%02X\n",
                           i, g_mem[i], g_rmem[i]);
        }
        return 1;
    }
    return 0;
}

static int
mode_fuzz(uint32_t count, uint32_t start)
{
    uint32_t i;
    uint16_t fwp, fpc, fst;
    uint64_t fhash;
    int diverged = 0;

    for (i = 0; i < count; i++) {
        if (run_case(start + i, &fwp, &fpc, &fst, &fhash, 0, 1)) {
            diverged++;
            if (diverged >= 20) {
                printf("... stopping after 20 divergences\n");
                break;
            }
        }
    }
    printf("fuzzed %u cases, %d divergences\n", count, diverged);
    return diverged ? 1 : 0;
}

static int
mode_gen(uint32_t count, const char *path)
{
    FILE *f = fopen(path, "w");
    uint32_t i, written = 0;
    uint16_t fwp, fpc, fst;
    uint64_t fhash;

    if (!f) { perror(path); return 1; }
    fprintf(f, "# tms9900 golden corpus: seed fwp fpc fst fhash\n");
    for (i = 0; i < count; i++) {
        uint32_t seed = 0x1000 + i;
        if (run_case(seed, &fwp, &fpc, &fst, &fhash, 1, 1)) {
            printf("gen aborted: core and reference diverge at seed %08X\n",
                   seed);
            fclose(f);
            return 1;
        }
        fprintf(f, "%08X %04X %04X %04X %016llX\n",
                seed, fwp, fpc, fst, (unsigned long long)fhash);
        written++;
    }
    fclose(f);
    printf("wrote %u corpus entries to %s\n", written, path);
    return 0;
}

static int
mode_check(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[256];
    uint32_t pass = 0, fail = 0;

    if (!f) { perror(path); return 1; }
    while (fgets(line, sizeof line, f)) {
        uint32_t seed;
        unsigned ewp, epc, est;
        unsigned long long ehash;
        uint16_t fwp, fpc, fst;
        uint64_t fhash;

        if (line[0] == '#' || line[0] == '\n')
            continue;
        if (sscanf(line, "%x %x %x %x %llx",
                   &seed, &ewp, &epc, &est, &ehash) != 5)
            continue;

        run_case(seed, &fwp, &fpc, &fst, &fhash, 1, 0);
        if (fwp == ewp && fpc == epc && fst == est && fhash == ehash) {
            pass++;
        } else {
            fail++;
            printf("MISMATCH seed=%08X\n", seed);
            printf("  got : wp=%04X pc=%04X st=%04X hash=%016llX\n",
                   fwp, fpc, fst, (unsigned long long)fhash);
            printf("  want: wp=%04X pc=%04X st=%04X hash=%016llX\n",
                   ewp, epc, est, ehash);
        }
    }
    fclose(f);
    printf("corpus check: %u passed, %u failed\n", pass, fail);
    return fail ? 1 : 0;
}

int
main(int argc, char **argv)
{
    tms9900_init(&cpu, &hooks);

    if (argc >= 3 && strcmp(argv[1], "fuzz") == 0) {
        uint32_t count = (uint32_t)strtoul(argv[2], NULL, 0);
        uint32_t start = argc >= 4 ? (uint32_t)strtoul(argv[3], NULL, 0) : 1;
        return mode_fuzz(count, start);
    }
    if (argc >= 4 && strcmp(argv[1], "gen") == 0) {
        uint32_t count = (uint32_t)strtoul(argv[2], NULL, 0);
        return mode_gen(count, argv[3]);
    }
    if (argc >= 3 && strcmp(argv[1], "check") == 0)
        return mode_check(argv[2]);

    fprintf(stderr,
            "usage: %s fuzz <count> [start_seed]\n"
            "       %s gen <count> <file>\n"
            "       %s check <file>\n",
            argv[0], argv[0], argv[0]);
    return 2;
}
