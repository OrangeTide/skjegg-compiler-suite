/* tms9900.h : single-header TMS9900 CPU emulator library.
 * SPDX-License-Identifier: 0BSD OR CC0-1.0
 *
 * Emulates the TMS9900 CPU of the TI-99/4A: the WP, PC and ST registers,
 * the memory-resident workspace file, the full instruction set, the CRU,
 * and the prioritized interrupt system.
 */

/*
 * Usage: in exactly one translation unit, define TMS9900_IMPLEMENTATION
 * before including this header. Everywhere else just include it.
 *
 *     #define TMS9900_IMPLEMENTATION
 *     #include "tms9900.h"
 *
 * The core models the 16-bit TMS9900 as used in the TI-99/4A: the three
 * hardware registers (WP, PC, ST), the memory-resident workspace register
 * file (R0-R15 live at WP+0..WP+30), the full 69-instruction set, the
 * bit-serial CRU interface, and the 16-level prioritized interrupt system
 * including the LOAD (non-maskable) line, XOP software traps, and reset.
 *
 * Two independent buses reach the host through callbacks:
 *
 *   - The 16-bit memory bus. Reads and writes are word wide and word
 *     aligned (bit 0 of the address is ignored). Byte instructions are
 *     resolved inside the core: a byte read fetches the containing word
 *     and selects a half, and a byte write performs the hardware
 *     read-modify-write of the whole word. Even addresses map to the high
 *     byte, odd addresses to the low byte.
 *
 *   - The CRU (Communications Register Unit), a bit-serial bus addressed
 *     by a 12-bit CRU bit address. SBO/SBZ/TB move one bit; LDCR/STCR
 *     move 1 to 16 bits. The host supplies one bit per callback.
 *
 * Peripherals are not part of this header. The host wires devices (the
 * TMS9901, GROMs, a VDP, a sound chip, expansion RAM) into the memory and
 * CRU callbacks, exactly as a board would decode the bus.
 *
 * Two timing models share the code. A plain TMS9900 (on-chip RAM off, the
 * default) uses nominal instruction cycle counts, enough to pace interrupts
 * and video frames. The TMS9995 personality (on-chip RAM on) instead counts
 * cycles the way the data manual's execution model does: a fixed internal
 * cost per instruction plus the real bus traffic. On-chip RAM and the
 * internal memory-mapped registers move a word per state with no wait states;
 * the external 8-bit bus needs one state per byte, so a word is two, and
 * tms9900_set_wait_states stretches each external byte cycle. The result
 * matches the manual's T = tc2 * [C1 + C2 + W * (XM1 + XM2)], with cpu->cycles
 * accumulating C1 + C2 + W * (XM1 + XM2). Prefetch is folded into the counts,
 * as the manual's tables are: each instruction is charged one opcode fetch.
 * External CRU bit cycles are stretched separately by
 * tms9900_set_cru_wait_states, since the Automatic First Wait State feature
 * does not reach the CRU bus.
 */

#ifndef TMS9900_H
#define TMS9900_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Status register bits. TI numbers bits from the most significant end
 * (ST0 is the sign bit), so the masks below are expressed against a
 * normal uint16 where bit 15 is the MSB.
 */
#define TMS9900_ST_LGT  0x8000   /* ST0: logical (unsigned) greater than */
#define TMS9900_ST_AGT  0x4000   /* ST1: arithmetic (signed) greater than */
#define TMS9900_ST_EQ   0x2000   /* ST2: equal */
#define TMS9900_ST_C    0x1000   /* ST3: carry */
#define TMS9900_ST_OV   0x0800   /* ST4: overflow */
#define TMS9900_ST_OP   0x0400   /* ST5: odd parity (byte instructions) */
#define TMS9900_ST_X    0x0200   /* ST6: XOP in progress */
#define TMS9900_ST_RSVD 0x01F0   /* ST7-ST11: cleared by interrupts (9995) */
#define TMS9900_ST_OVEN 0x0020   /* ST10: arithmetic overflow interrupt enable */
#define TMS9900_ST_MASK 0x000F   /* ST12-ST15: interrupt mask */

/* TMS9995 interrupt levels. Each prioritized level N takes its vector from
 * word address N*4 and leaves the mask at N-1. Priority runs highest first:
 * RESET, then MID and NMI (handled apart), then these numbered levels.
 * Levels 2 and 3 are internal (arithmetic overflow and the decrementer);
 * levels 1 and 4 are the external INT1 and INT4/EC lines. */
#define TMS9900_INT_INT1  1   /* external INT1 */
#define TMS9900_INT_OVFL  2   /* internal arithmetic overflow (gated by ST10) */
#define TMS9900_INT_DECR  3   /* internal decrementer */
#define TMS9900_INT_INT4  4   /* external INT4 / event counter */

/* Interrupt vector locations (word addresses of WP; PC follows at +2). */
#define TMS9900_VEC_RESET 0x0000   /* level 0, highest priority */
#define TMS9900_VEC_MID   0x0008   /* MID / level 2, shared (TMS9995) */
#define TMS9900_VEC_XOP   0x0040   /* XOP n uses 0x0040 + 4*n */
#define TMS9900_VEC_LOAD  0xFFFC   /* LOAD / non-maskable interrupt */

/* Internal CRU bit (hardware bit address) of the MID flag, software base
 * address 0x1FDA. A handler tests it with TB and clears it with SBZ. */
#define TMS9900_CRU_MID   0x0FED

/* The internal flag register: 16 bits FLAG0-FLAGF at hardware CRU bit
 * addresses 0x0F70-0x0F7F (software base 0x1EE0-0x1EFE). FLAG0 and FLAG1
 * control the decrementer; the rest are general-purpose. */
#define TMS9900_CRU_FLAG0 0x0F70
#define TMS9900_FLAG_MODE 0x0001   /* FLAG0: 0 = timer, 1 = event counter */
#define TMS9900_FLAG_EN   0x0002   /* FLAG1: 1 = decrementer enabled */

/* The decrementer's memory-mapped register (word). Writing loads the start
 * count and the live count; reading returns the live count. */
#define TMS9900_ADDR_DEC  0xFFFA

struct tms9900;

/* Host callbacks. Each receives the opaque user pointer from tms9900_init. */

/* Memory is 16-bit; addr has bit 0 clear (the core masks it). */
typedef uint16_t (*tms9900_rd_fn)(void *user, uint16_t addr);
typedef void     (*tms9900_wr_fn)(void *user, uint16_t addr, uint16_t value);

/* CRU bit transfers. cru_addr is a 12-bit CRU bit address. */
typedef uint8_t  (*tms9900_cru_rd_fn)(void *user, uint16_t cru_addr);
typedef void     (*tms9900_cru_wr_fn)(void *user, uint16_t cru_addr,
                                      uint8_t bit);

/* Called when the decoder meets an undefined opcode. May be NULL. */
typedef void     (*tms9900_trap_fn)(void *user, uint16_t pc, uint16_t opcode);

/*
 * Called for the external control instructions that drive dedicated
 * pins: IDLE, RSET, CKON, CKOF, LREX. The core pulses the matching CRU-
 * like control line through this hook (op is the TMS9900_EXT_* value).
 * May be NULL.
 */
typedef void     (*tms9900_ext_fn)(void *user, int op);

#define TMS9900_EXT_IDLE 0
#define TMS9900_EXT_RSET 1
#define TMS9900_EXT_CKON 2
#define TMS9900_EXT_CKOF 3
#define TMS9900_EXT_LREX 4

struct tms9900_hooks {
    tms9900_rd_fn     rd;
    tms9900_wr_fn     wr;
    tms9900_cru_rd_fn cru_rd;
    tms9900_cru_wr_fn cru_wr;
    tms9900_trap_fn   trap;    /* may be NULL */
    tms9900_ext_fn    ext;     /* may be NULL */
    void             *user;
};

struct tms9900 {
    uint16_t wp;    /* workspace pointer (base of R0-R15 in memory) */
    uint16_t pc;    /* program counter */
    uint16_t st;    /* status register */

    uint8_t  idle;         /* set by IDLE, cleared by an interrupt/reset */
    uint8_t  load_pending; /* LOAD / NMI line asserted */
    uint8_t  irq;          /* bitmask of asserted levels: bit N = level N (1-4) */
    uint8_t  irq_defer;    /* after a trap, hold off interrupts for one
                            * instruction: 0 none, 1 all, 2 all but NMI (MID) */
    uint8_t  mid_flag;     /* MID flag: set by an illegal opcode (TMS9995) */
    uint8_t  onchip;       /* 1 = emulate 9995 on-chip RAM (0 = plain 9900) */
    uint8_t  int1_line;    /* last INT1 asserted state (edge detection) */
    uint8_t  int4_line;    /* last INT4/EC asserted state (edge detection) */
    uint8_t  wait_states;  /* 9995: READY wait states per external byte cycle */
    uint8_t  cru_wait_states; /* 9995: READY wait states per external CRU cycle */

    uint16_t flags;        /* flag register FLAG0-FLAGF (bit n = FLAGn) */
    uint16_t dec_start;    /* decrementer start count (reload value) */
    uint16_t dec_count;    /* decrementer live count */
    uint16_t dec_prescale; /* CLKOUT accumulator for the timer's /4 divide */

    uint64_t cycles;       /* nominal clocks executed since reset */

    /* 9995 on-chip RAM, used only when onchip is set: 256 bytes mapped at
     * 0xF000-0xF0FB and (the NMI/LOAD vector) 0xFFFC-0xFFFF. These shadow the
     * external bus and answer with no wait states. */
    uint8_t  iram[256];

    struct tms9900_hooks hooks;
};

/* Set up the CPU with its host hooks and perform a reset. */
void tms9900_init(struct tms9900 *cpu, const struct tms9900_hooks *hooks);

/* Reset: load WP and PC from the reset vector and clear the mask. */
void tms9900_reset(struct tms9900 *cpu);

/* Execute one instruction (or service a pending interrupt). Returns the
 * nominal number of clocks consumed. */
int tms9900_step(struct tms9900 *cpu);

/* Run until at least n_cycles clocks have been consumed. Returns the
 * actual number of clocks run. */
uint64_t tms9900_run(struct tms9900 *cpu, uint64_t n_cycles);

/* Present or withdraw an interrupt request at the given level (1-4). Assert
 * with asserted != 0; withdraw with asserted == 0. Level 1 is INT1 and level
 * 4 is INT4/EC (the external lines); levels 2 and 3 are the internal overflow
 * and decrementer sources. A request is taken at an instruction boundary once
 * it is the highest-priority pending level and the mask allows it (level <=
 * mask).
 *
 * The external lines INT1 and INT4 behave differently by personality. On a
 * plain TMS9900 (on-chip RAM off) they are level-sensitive: a request stays
 * pending until withdrawn. On the TMS9995 (on-chip RAM on) they are edge-
 * latched: a high-to-low transition (asserted going from 0 to 1 here) sets a
 * request latch that holds until the matching context switch clears it, so a
 * pulse is captured and deasserting the line does not clear a pending request.
 * The latch state is visible on the CRU through FLAG2 (INT1) and FLAG4 (INT4).
 * The internal levels 2 and 3 always clear when their interrupt is serviced. */
void tms9900_set_int(struct tms9900 *cpu, int asserted, int level);

/* Assert the LOAD (non-maskable) line. Serviced at the next boundary. */
void tms9900_set_load(struct tms9900 *cpu, int asserted);

/* Enable or disable the 9995 on-chip RAM. When enabled, accesses to
 * 0xF000-0xF0FB and 0xFFFC-0xFFFF are served from internal RAM and never
 * reach the host bus. A plain TMS9900 board leaves this off (the default).
 * The RAM keeps its contents; only tms9900_init clears it. */
void tms9900_set_onchip(struct tms9900 *cpu, int enabled);

/* Set the number of READY wait states inserted on each external byte cycle
 * (memory off on-chip RAM). This models the board's memory speed and the
 * 9995 Automatic First Wait State. It affects timing only in the 9995
 * personality (on-chip RAM enabled); the default is zero. */
void tms9900_set_wait_states(struct tms9900 *cpu, int wait_states);
void tms9900_set_cru_wait_states(struct tms9900 *cpu, int wait_states);

/* Convenience accessors for the memory-resident workspace registers. */
uint16_t tms9900_get_reg(struct tms9900 *cpu, int n);
void     tms9900_set_reg(struct tms9900 *cpu, int n, uint16_t v);

#ifdef __cplusplus
}
#endif

#endif /* TMS9900_H */

/****************************************************************
 * Implementation
 ****************************************************************/

#ifdef TMS9900_IMPLEMENTATION

/* Bus helpers. Memory is always accessed as aligned 16-bit words. */

/* When on-chip RAM is enabled and the (even) word address lands in it,
 * return a pointer to the word's high byte; otherwise NULL. The 256 bytes
 * map as 0xF000-0xF0FB -> iram[0..251] and 0xFFFC-0xFFFF -> iram[252..255].
 * Word addresses are even, so no word straddles a region boundary. */
static uint8_t *
tms9900_iram(struct tms9900 *cpu, uint16_t addr)
{
    if (!cpu->onchip)
        return NULL;
    if (addr >= 0xF000 && addr <= 0xF0FA)
        return &cpu->iram[addr - 0xF000];
    if (addr >= 0xFFFC)                     /* 0xFFFC or 0xFFFE */
        return &cpu->iram[252 + (addr - 0xFFFC)];
    return NULL;
}

/* The raw word bus, with no cycle accounting: on-chip RAM, the decrementer's
 * internal register, then the host callback. */

static uint16_t
tms9900_raw_rd(struct tms9900 *cpu, uint16_t addr)
{
    uint16_t a = (uint16_t)(addr & 0xFFFE);
    const uint8_t *p = tms9900_iram(cpu, a);
    if (p)
        return (uint16_t)((p[0] << 8) | p[1]);
    if (cpu->onchip && a == TMS9900_ADDR_DEC)
        return cpu->dec_count;
    return cpu->hooks.rd(cpu->hooks.user, a);
}

static void
tms9900_raw_wr(struct tms9900 *cpu, uint16_t addr, uint16_t v)
{
    uint16_t a = (uint16_t)(addr & 0xFFFE);
    uint8_t *p = tms9900_iram(cpu, a);
    if (p) {
        p[0] = (uint8_t)(v >> 8);
        p[1] = (uint8_t)(v & 0xFF);
        return;
    }
    if (cpu->onchip && a == TMS9900_ADDR_DEC) {
        /* A write loads both the start-count register and the live count;
         * a count of 0 leaves the decrementer disabled. */
        cpu->dec_start = v;
        cpu->dec_count = v;
        cpu->dec_prescale = 0;
        return;
    }
    cpu->hooks.wr(cpu->hooks.user, a, v);
}

/* Charge the cycles of one memory access under the 9995 bus model. On-chip
 * RAM and the internal memory-mapped registers answer in one state with no
 * wait states; off-chip the 8-bit bus spends one byte cycle per byte (two for
 * a word), each stretched by the configured wait states. Nothing is charged
 * in the plain-9900 personality: there the format handlers add nominal counts
 * and the bus is free. */
static void
tms9900_bus(struct tms9900 *cpu, uint16_t addr, int word)
{
    uint16_t a;
    if (!cpu->onchip)
        return;
    a = (uint16_t)(addr & 0xFFFE);
    if (tms9900_iram(cpu, a) || a == TMS9900_ADDR_DEC)
        cpu->cycles += 1;
    else
        cpu->cycles += (uint64_t)(word ? 2 : 1) * (1u + cpu->wait_states);
}

static uint16_t
tms9900_rd(struct tms9900 *cpu, uint16_t addr)
{
    tms9900_bus(cpu, addr, 1);
    return tms9900_raw_rd(cpu, addr);
}

static void
tms9900_wr(struct tms9900 *cpu, uint16_t addr, uint16_t v)
{
    tms9900_bus(cpu, addr, 1);
    tms9900_raw_wr(cpu, addr, v);
}

/* Byte access. Even address -> high byte, odd address -> low byte. A byte
 * write preserves the other half by a read-modify-write of the whole word;
 * on the 8-bit bus that is one byte cycle, so only the byte access is
 * charged, not the internal word read. */

static uint8_t
tms9900_rdb(struct tms9900 *cpu, uint16_t addr)
{
    uint16_t w;
    tms9900_bus(cpu, addr, 0);
    w = tms9900_raw_rd(cpu, addr);
    return (addr & 1) ? (uint8_t)(w & 0xFF) : (uint8_t)(w >> 8);
}

static void
tms9900_wrb(struct tms9900 *cpu, uint16_t addr, uint8_t b)
{
    uint16_t w;
    tms9900_bus(cpu, addr, 0);
    w = tms9900_raw_rd(cpu, addr);
    if (addr & 1)
        w = (uint16_t)((w & 0xFF00) | b);
    else
        w = (uint16_t)((w & 0x00FF) | ((uint16_t)b << 8));
    tms9900_raw_wr(cpu, addr, w);
}

/* Workspace register access (R0-R15 live at WP + 2*n in memory). */

static uint16_t
tms9900_reg_rd(struct tms9900 *cpu, int n)
{
    return tms9900_rd(cpu, (uint16_t)(cpu->wp + 2 * n));
}

static void
tms9900_reg_wr(struct tms9900 *cpu, int n, uint16_t v)
{
    tms9900_wr(cpu, (uint16_t)(cpu->wp + 2 * n), v);
}

uint16_t
tms9900_get_reg(struct tms9900 *cpu, int n)
{
    return tms9900_reg_rd(cpu, n & 0xF);
}

void
tms9900_set_reg(struct tms9900 *cpu, int n, uint16_t v)
{
    tms9900_reg_wr(cpu, n & 0xF, v);
}

/* Instruction and operand word fetch from the program counter. */

static uint16_t
tms9900_fetch(struct tms9900 *cpu)
{
    uint16_t w = tms9900_rd(cpu, cpu->pc);
    cpu->pc = (uint16_t)(cpu->pc + 2);
    return w;
}

/****************************************************************
 * Status flag helpers
 ****************************************************************/

static void
tms9900_setf(struct tms9900 *cpu, uint16_t bit, int on)
{
    if (on)
        cpu->st |= bit;
    else
        cpu->st &= (uint16_t)~bit;
}

/* Set L>, A>, EQ by comparing a against b. When byte != 0 the operands
 * are 8-bit and the sign bit is 0x80. A result-vs-zero comparison passes
 * b == 0, which naturally yields L> = (a != 0), A> = signed a > 0. */
static void
tms9900_set_cmp(struct tms9900 *cpu, uint16_t a, uint16_t b, int byte)
{
    uint16_t sign = byte ? 0x80 : 0x8000;
    if (byte) {
        a &= 0xFF;
        b &= 0xFF;
    }
    tms9900_setf(cpu, TMS9900_ST_EQ, a == b);
    tms9900_setf(cpu, TMS9900_ST_LGT, a != b && a > b);
    /* Signed compare: flip the sign bit so an unsigned compare orders
     * the values as two's-complement signed. */
    {
        uint16_t sa = (uint16_t)(a ^ sign);
        uint16_t sb = (uint16_t)(b ^ sign);
        tms9900_setf(cpu, TMS9900_ST_AGT, sa > sb);
    }
}

static int
tms9900_parity(uint8_t v)
{
    v ^= v >> 4;
    v ^= v >> 2;
    v ^= v >> 1;
    return v & 1;
}

/* Byte instructions set odd parity from the result byte. */
static void
tms9900_set_parity(struct tms9900 *cpu, uint8_t v)
{
    tms9900_setf(cpu, TMS9900_ST_OP, tms9900_parity(v));
}

/****************************************************************
 * Arithmetic primitives. Width is 16 (word) or 8 (byte). Each returns
 * the masked result and updates C and OV in the status register.
 ****************************************************************/

static uint16_t
tms9900_add(struct tms9900 *cpu, uint16_t a, uint16_t b, int byte)
{
    uint16_t sign = byte ? 0x80 : 0x8000;
    uint16_t mask = byte ? 0xFF : 0xFFFF;
    uint32_t sum = (uint32_t)(a & mask) + (uint32_t)(b & mask);
    uint16_t r = (uint16_t)(sum & mask);
    tms9900_setf(cpu, TMS9900_ST_C, (sum & (mask + 1)) != 0);
    /* Signed overflow: inputs share a sign that differs from the result. */
    tms9900_setf(cpu, TMS9900_ST_OV,
                 (~(a ^ b) & (a ^ r) & sign) != 0);
    return r;
}

static uint16_t
tms9900_sub(struct tms9900 *cpu, uint16_t a, uint16_t b, int byte)
{
    uint16_t sign = byte ? 0x80 : 0x8000;
    uint16_t mask = byte ? 0xFF : 0xFFFF;
    uint16_t bn = (uint16_t)((~b) & mask);
    uint32_t sum = (uint32_t)(a & mask) + (uint32_t)bn + 1u;
    uint16_t r = (uint16_t)(sum & mask);
    /* Carry set means no borrow, i.e. a >= b unsigned. */
    tms9900_setf(cpu, TMS9900_ST_C, (sum & (mask + 1)) != 0);
    tms9900_setf(cpu, TMS9900_ST_OV,
                 ((a ^ b) & (a ^ r) & sign) != 0);
    return r;
}

/****************************************************************
 * Effective address resolution.
 *
 * mode is the 2-bit Ts/Td field, reg the 4-bit register number. Byte
 * mode only changes the auto-increment step. Symbolic and indexed modes
 * fetch an extension word from the instruction stream, so source operands
 * must be fully resolved before destination operands.
 ****************************************************************/

static uint16_t
tms9900_ea(struct tms9900 *cpu, int mode, int reg, int byte)
{
    uint16_t a;
    switch (mode) {
    case 0: /* Rn : the register itself, in memory at WP + 2*reg */
        return (uint16_t)(cpu->wp + 2 * reg);
    case 1: /* *Rn : indirect */
        return tms9900_reg_rd(cpu, reg);
    case 2: /* @addr (reg 0) or @addr(Rn) indexed */
        a = tms9900_fetch(cpu);
        if (reg != 0) {
            a = (uint16_t)(a + tms9900_reg_rd(cpu, reg));
            if (cpu->onchip)
                cpu->cycles += 1;   /* index add (Table 10) */
        }
        return a;
    case 3: /* *Rn+ : indirect auto-increment */
    default:
        a = tms9900_reg_rd(cpu, reg);
        tms9900_reg_wr(cpu, reg, (uint16_t)(a + (byte ? 1 : 2)));
        if (cpu->onchip)
            cpu->cycles += 1;       /* auto-increment add (Table 10) */
        return a;
    }
}

/* Nominal extra clocks for an addressing mode (rough, from the manual). */
static int
tms9900_ea_cycles(int mode, int reg)
{
    switch (mode) {
    case 0: return 0;
    case 1: return 4;
    case 2: return reg != 0 ? 8 : 8;
    case 3: return 6;
    default: return 0;
    }
}

/****************************************************************
 * Context switch (shared by BLWP, XOP, interrupts and reset).
 *
 * The new workspace receives the old WP, PC and ST in R13, R14 and R15,
 * then execution continues at new_pc in the new workspace.
 ****************************************************************/

static void
tms9900_context(struct tms9900 *cpu, uint16_t new_wp, uint16_t new_pc)
{
    uint16_t old_wp = cpu->wp;
    uint16_t old_pc = cpu->pc;
    uint16_t old_st = cpu->st;
    cpu->wp = new_wp;
    tms9900_reg_wr(cpu, 13, old_wp);
    tms9900_reg_wr(cpu, 14, old_pc);
    tms9900_reg_wr(cpu, 15, old_st);
    cpu->pc = new_pc;
}

/* Vector a prioritized interrupt at the given level. The new mask is set
 * one below the serviced level so equal and lower priorities are masked.
 * Like every 9995 interrupt this clears ST7-ST11 (the overflow-enable bit
 * ST10 among them). */
static void
tms9900_do_interrupt(struct tms9900 *cpu, int level)
{
    uint16_t vec = (uint16_t)(level * 4);
    uint16_t new_wp = tms9900_rd(cpu, vec);
    uint16_t new_pc = tms9900_rd(cpu, (uint16_t)(vec + 2));
    tms9900_context(cpu, new_wp, new_pc);
    cpu->st &= (uint16_t)~(TMS9900_ST_RSVD | TMS9900_ST_MASK);
    if (level > 0)
        cpu->st |= (uint16_t)((level - 1) & TMS9900_ST_MASK);
    /* The internal request latches (overflow and decrementer) reset when
     * their context switch is taken, and so do the 9995 edge-latched external
     * lines. On a plain TMS9900 the external lines are level-sensitive and
     * stay as driven. */
    if (cpu->onchip || level == TMS9900_INT_OVFL || level == TMS9900_INT_DECR)
        cpu->irq &= (uint8_t)~(1u << level);
    cpu->idle = 0;
    /* The first instruction of the handler always runs before the next
     * interrupt is honored (p.15). */
    cpu->irq_defer = 1;
}

static void
tms9900_do_load(struct tms9900 *cpu)
{
    uint16_t new_wp = tms9900_rd(cpu, TMS9900_VEC_LOAD);
    uint16_t new_pc = tms9900_rd(cpu, (uint16_t)(TMS9900_VEC_LOAD + 2));
    tms9900_context(cpu, new_wp, new_pc);
    cpu->st &= (uint16_t)~(TMS9900_ST_RSVD | TMS9900_ST_MASK);
    cpu->idle = 0;
    cpu->irq_defer = 1;
}

/* True for the opcodes the TMS9995 treats as illegal (Macro Instruction
 * Detection). The ranges are exactly the undefined encodings in the
 * 0x0000-0x0FFF opcode space; everything at or above 0x1000 is defined.
 * Transcribed from the data manual, Section 4.5.15. */
static int
tms9900_is_mid(uint16_t ir)
{
    if (ir >= 0x1000)
        return 0;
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

/* Macro Instruction Detection trap. Fetching an illegal opcode sets the MID
 * flag and traps through the shared level-2 vector at 0x0008 instead of
 * executing the opcode. Like any 9995 interrupt, this clears ST7-ST11 and
 * loads the interrupt mask; the mask after taking MID is 1. The optional trap
 * hook is called first so a host can observe the illegal opcode. */
static void
tms9900_mid(struct tms9900 *cpu, uint16_t ir)
{
    uint16_t new_wp = tms9900_rd(cpu, TMS9900_VEC_MID);
    uint16_t new_pc = tms9900_rd(cpu, (uint16_t)(TMS9900_VEC_MID + 2));
    if (cpu->hooks.trap)
        cpu->hooks.trap(cpu->hooks.user, cpu->pc, ir);
    cpu->mid_flag = 1;
    tms9900_context(cpu, new_wp, new_pc);
    cpu->st &= (uint16_t)~(TMS9900_ST_RSVD | TMS9900_ST_MASK);
    cpu->st |= 0x0001;
    cpu->idle = 0;
    /* The MID handler's first instruction runs before the next interrupt,
     * except a pending NMI, which is granted first so a debugger can single-
     * step through MID (p.15). */
    cpu->irq_defer = 2;
    cpu->cycles += cpu->onchip ? 9 : 14;
}

/****************************************************************
 * Instruction execution.
 ****************************************************************/

static void tms9900_execute(struct tms9900 *cpu, uint16_t ir);
static void tms9900_dec_step(struct tms9900 *cpu);

/* Format I: two general operands. */
static void
tms9900_fmt1(struct tms9900 *cpu, uint16_t ir)
{
    int op = (ir >> 12) & 0xF;
    int byte = (ir >> 12) & 1;
    int td = (ir >> 10) & 3;
    int d  = (ir >> 6) & 0xF;
    int ts = (ir >> 4) & 3;
    int s  = ir & 0xF;
    uint16_t sa, da, sv, dv, r;

    if (cpu->onchip)
        /* C and CB read both operands but write none: one internal state. */
        cpu->cycles += (op == 0x8 || op == 0x9) ? 1 : 0;
    else
        cpu->cycles += 14 + tms9900_ea_cycles(ts, s) +
                       tms9900_ea_cycles(td, d);

    sa = tms9900_ea(cpu, ts, s, byte);
    sv = byte ? tms9900_rdb(cpu, sa) : tms9900_rd(cpu, sa);
    da = tms9900_ea(cpu, td, d, byte);

    /* MOV/MOVB do not read the destination before writing. */
    if (op == 0xC || op == 0xD) {
        r = sv;
        if (byte) {
            tms9900_wrb(cpu, da, (uint8_t)r);
            tms9900_set_parity(cpu, (uint8_t)r);
        } else {
            tms9900_wr(cpu, da, r);
        }
        tms9900_set_cmp(cpu, r, 0, byte);
        return;
    }

    dv = byte ? tms9900_rdb(cpu, da) : tms9900_rd(cpu, da);

    switch (op) {
    case 0x8: /* C : compare, no write */
    case 0x9: /* CB */
        tms9900_set_cmp(cpu, sv, dv, byte);
        if (byte)
            tms9900_set_parity(cpu, (uint8_t)sv);
        return;
    case 0xA: /* A */
    case 0xB: /* AB */
        r = tms9900_add(cpu, dv, sv, byte);
        break;
    case 0x6: /* S */
    case 0x7: /* SB */
        r = tms9900_sub(cpu, dv, sv, byte);
        break;
    case 0xE: /* SOC : set ones corresponding (OR) */
    case 0xF: /* SOCB */
        r = (uint16_t)(dv | sv);
        break;
    case 0x4: /* SZC : set zeros corresponding (AND with complement) */
    case 0x5: /* SZCB */
        r = (uint16_t)(dv & ~sv);
        break;
    default:
        r = sv;
        break;
    }

    if (byte) {
        tms9900_wrb(cpu, da, (uint8_t)r);
        tms9900_set_parity(cpu, (uint8_t)r);
    } else {
        tms9900_wr(cpu, da, r);
    }
    tms9900_set_cmp(cpu, r, 0, byte);
}

/* Format II: conditional jumps and single-bit CRU operations. */
static void
tms9900_fmt2(struct tms9900 *cpu, uint16_t ir)
{
    int op = (ir >> 8) & 0xFF;
    int8_t disp = (int8_t)(ir & 0xFF);
    uint16_t target = (uint16_t)(cpu->pc + 2 * disp);
    int take = 0;
    uint16_t st = cpu->st;

    if (cpu->onchip)
        /* Jumps are internal; a single-bit CRU op (SBO/SBZ/TB) is longer and
         * also reads R12 for the CRU base, charged as a bus access below. */
        cpu->cycles += (op >= 0x1D) ? 6 : 2;
    else
        cpu->cycles += 8;

    switch (op) {
    case 0x10: take = 1; break;                             /* JMP */
    case 0x11: take = !(st & (TMS9900_ST_AGT | TMS9900_ST_EQ)); break; /* JLT */
    case 0x12: take = !(st & TMS9900_ST_LGT) || (st & TMS9900_ST_EQ); break; /* JLE */
    case 0x13: take = (st & TMS9900_ST_EQ) != 0; break;     /* JEQ */
    case 0x14: take = (st & TMS9900_ST_LGT) || (st & TMS9900_ST_EQ); break; /* JHE */
    case 0x15: take = (st & TMS9900_ST_AGT) != 0; break;    /* JGT */
    case 0x16: take = !(st & TMS9900_ST_EQ); break;         /* JNE */
    case 0x17: take = !(st & TMS9900_ST_C); break;          /* JNC */
    case 0x18: take = (st & TMS9900_ST_C) != 0; break;      /* JOC */
    case 0x19: take = !(st & TMS9900_ST_OV); break;         /* JNO */
    case 0x1A: take = !(st & TMS9900_ST_LGT) && !(st & TMS9900_ST_EQ); break; /* JL */
    case 0x1B: take = (st & TMS9900_ST_LGT) && !(st & TMS9900_ST_EQ); break;  /* JH */
    case 0x1C: take = (st & TMS9900_ST_OP) != 0; break;     /* JOP */
    case 0x1D: /* SBO : set CRU bit to one */
    case 0x1E: /* SBZ : set CRU bit to zero */
    case 0x1F: /* TB  : test CRU bit */
    {
        uint16_t base = (uint16_t)((tms9900_reg_rd(cpu, 12) >> 1) & 0xFFF);
        uint16_t bitaddr = (uint16_t)((base + disp) & 0xFFF);
        if (bitaddr == TMS9900_CRU_MID) {
            /* The MID flag is an on-chip CRU bit; it is not driven off-chip. */
            if (op == 0x1D)
                cpu->mid_flag = 1;
            else if (op == 0x1E)
                cpu->mid_flag = 0;
            else
                tms9900_setf(cpu, TMS9900_ST_EQ, cpu->mid_flag);
            return;
        }
        if (cpu->onchip && bitaddr >= TMS9900_CRU_FLAG0 &&
            bitaddr <= TMS9900_CRU_FLAG0 + 0xF) {
            /* The on-chip flag register (FLAG0-FLAGF). FLAG0 and FLAG1 steer
             * the decrementer; FLAG2 and FLAG4 are read-only views of the
             * INT1 and INT4 request latches; the rest are general-purpose. */
            int fbit = bitaddr - TMS9900_CRU_FLAG0;
            uint16_t m = (uint16_t)(1u << fbit);
            if (fbit == 2 || fbit == 4) {
                /* The latch is driven by the pin and cleared by its context
                 * switch, so CRU writes to these bits are ignored. */
                int level = (fbit == 2) ? TMS9900_INT_INT1 : TMS9900_INT_INT4;
                if (op == 0x1F)
                    tms9900_setf(cpu, TMS9900_ST_EQ,
                                 (cpu->irq >> level) & 1);
                return;
            }
            if (op == 0x1D)
                cpu->flags |= m;
            else if (op == 0x1E)
                cpu->flags &= (uint16_t)~m;
            else
                tms9900_setf(cpu, TMS9900_ST_EQ, (cpu->flags & m) != 0);
            return;
        }
        /* An external single-bit CRU cycle; READY can stretch it. */
        if (cpu->onchip)
            cpu->cycles += cpu->cru_wait_states;
        if (op == 0x1D)
            cpu->hooks.cru_wr(cpu->hooks.user, bitaddr, 1);
        else if (op == 0x1E)
            cpu->hooks.cru_wr(cpu->hooks.user, bitaddr, 0);
        else
            tms9900_setf(cpu, TMS9900_ST_EQ,
                         cpu->hooks.cru_rd(cpu->hooks.user, bitaddr) & 1);
        return;
    }
    default:
        break;
    }
    if (take)
        cpu->pc = target;
}

/* Population count of a 16-bit value. DIV and DIVS develop the quotient one
 * bit per step in a restoring shift-subtract loop; a step that must restore
 * (a zero quotient bit) costs one extra state, so the loop takes
 * base + (16 - popcount(quotient)) states. The all-restore case (a quotient
 * with no one bits) is the worst case tabulated in Table 9. */
static int
tms9900_popcount16(uint16_t v)
{
    int n = 0;
    while (v) {
        v &= (uint16_t)(v - 1);
        n++;
    }
    return n;
}

/* Format III/IX: COC, CZC, XOR, XOP, MPY, DIV (dest is a register). */
static void
tms9900_fmt3(struct tms9900 *cpu, uint16_t ir)
{
    int op = (ir >> 10) & 0x3F;
    int d  = (ir >> 6) & 0xF;
    int ts = (ir >> 4) & 3;
    int s  = ir & 0xF;
    uint16_t sa, sv, dv, r;

    if (cpu->onchip) {
        switch (op) {
        case 0x08: case 0x09: cpu->cycles += 1; break; /* COC, CZC: no write */
        case 0x0B: cpu->cycles += 8; break;            /* XOP */
        default: break;             /* XOR, MPY, DIV add their own internals */
        }
    } else {
        cpu->cycles += 14 + tms9900_ea_cycles(ts, s);
    }

    switch (op) {
    case 0x08: /* COC : compare ones corresponding */
        sa = tms9900_ea(cpu, ts, s, 0);
        sv = tms9900_rd(cpu, sa);
        dv = tms9900_reg_rd(cpu, d);
        tms9900_setf(cpu, TMS9900_ST_EQ, (sv & dv) == sv);
        return;
    case 0x09: /* CZC : compare zeros corresponding */
        sa = tms9900_ea(cpu, ts, s, 0);
        sv = tms9900_rd(cpu, sa);
        dv = tms9900_reg_rd(cpu, d);
        tms9900_setf(cpu, TMS9900_ST_EQ, (sv & ~dv) == sv);
        return;
    case 0x0A: /* XOR */
        sa = tms9900_ea(cpu, ts, s, 0);
        sv = tms9900_rd(cpu, sa);
        dv = tms9900_reg_rd(cpu, d);
        r = (uint16_t)(sv ^ dv);
        tms9900_reg_wr(cpu, d, r);
        tms9900_set_cmp(cpu, r, 0, 0);
        return;
    case 0x0B: /* XOP : software trap */
    {
        uint16_t sea = tms9900_ea(cpu, ts, s, 0);
        uint16_t vec = (uint16_t)(TMS9900_VEC_XOP + 4 * d);
        uint16_t new_wp = tms9900_rd(cpu, vec);
        uint16_t new_pc = tms9900_rd(cpu, (uint16_t)(vec + 2));
        tms9900_context(cpu, new_wp, new_pc);
        tms9900_reg_wr(cpu, 11, sea);
        /* XOP sets ST6 and, like an interrupt, clears ST7-ST11. */
        cpu->st &= (uint16_t)~TMS9900_ST_RSVD;
        cpu->st |= TMS9900_ST_X;
        if (!cpu->onchip)
            cpu->cycles += 22;
        return;
    }
    case 0x0E: /* MPY : unsigned 16x16 -> 32, into Rd:Rd+1 */
    {
        uint32_t prod;
        sa = tms9900_ea(cpu, ts, s, 0);
        sv = tms9900_rd(cpu, sa);
        dv = tms9900_reg_rd(cpu, d);
        prod = (uint32_t)sv * (uint32_t)dv;
        tms9900_reg_wr(cpu, d, (uint16_t)(prod >> 16));
        tms9900_reg_wr(cpu, (d + 1) & 0xF, (uint16_t)(prod & 0xFFFF));
        cpu->cycles += cpu->onchip ? 18 : 38;
        return;
    }
    case 0x0F: /* DIV : 32/16 -> quotient Rd, remainder Rd+1 */
    {
        uint32_t dividend;
        uint16_t hi, lo;
        sa = tms9900_ea(cpu, ts, s, 0);
        sv = tms9900_rd(cpu, sa);
        hi = tms9900_reg_rd(cpu, d);
        lo = tms9900_reg_rd(cpu, (d + 1) & 0xF);
        /* Overflow: the divisor must exceed the high word of the
         * dividend, otherwise the quotient would not fit 16 bits. The
         * operation is abandoned and the registers are left untouched. */
        if (sv <= hi) {
            cpu->st |= TMS9900_ST_OV;
            cpu->cycles += cpu->onchip ? 3 : 16;
            return;
        }
        cpu->st &= (uint16_t)~TMS9900_ST_OV;
        dividend = ((uint32_t)hi << 16) | lo;
        {
            uint16_t quot = (uint16_t)(dividend / sv);
            int restores = 16 - tms9900_popcount16(quot);
            tms9900_reg_wr(cpu, d, quot);
            tms9900_reg_wr(cpu, (d + 1) & 0xF, (uint16_t)(dividend % sv));
            /* On chip the loop is 6 + restores (6..22, Table 9 worst case 22).
             * The nominal 9900 reproduces its data manual's 92-124 range as
             * 92 + 2 per restoring step. */
            cpu->cycles += cpu->onchip ? (uint64_t)(6 + restores)
                                       : (uint64_t)(92 + 2 * restores);
        }
        return;
    }
    default:
        if (cpu->hooks.trap)
            cpu->hooks.trap(cpu->hooks.user, cpu->pc, ir);
        return;
    }
}

/* Signed multiply and divide (TMS9995). Both take a single source general
 * operand and an implied destination register pair R0:R1. They are decoded
 * from the single-operand opcode space just below the immediate group. */
static void
tms9900_fmt9s(struct tms9900 *cpu, uint16_t ir)
{
    int op = (ir >> 6) & 0x3FF;
    int ts = (ir >> 4) & 3;
    int s  = ir & 0xF;
    uint16_t sa;

    if (!cpu->onchip)
        cpu->cycles += 10 + tms9900_ea_cycles(ts, s);

    switch (op) {
    case 0x06: /* DIVS : signed 32/16 -> quotient R0, remainder R1 */
    {
        int16_t divisor;
        int32_t dividend, quot, rem;
        sa = tms9900_ea(cpu, ts, s, 0);
        divisor = (int16_t)tms9900_rd(cpu, sa);
        dividend = (int32_t)(((uint32_t)tms9900_reg_rd(cpu, 0) << 16) |
                             tms9900_reg_rd(cpu, 1));
        /* Division by zero, or a quotient that will not fit a signed 16-bit
         * word, sets overflow and leaves the registers untouched. The lone
         * divisor that overflows every nonzero numerator is handled by the
         * range test below. */
        if (divisor == 0 ||
            (divisor == -1 && dividend == (-2147483647 - 1))) {
            /* Divide by zero, and the lone case whose true quotient
             * (2^31) overflows a signed 32-bit word, both overflow. */
            cpu->st |= TMS9900_ST_OV;
            cpu->cycles += cpu->onchip ? 6 : 10;
            return;
        }
        quot = dividend / divisor;
        if (quot < -32768 || quot > 32767) {
            cpu->st |= TMS9900_ST_OV;
            cpu->cycles += cpu->onchip ? 6 : 10;
            return;
        }
        rem = dividend % divisor; /* remainder takes the dividend's sign */
        cpu->st &= (uint16_t)~TMS9900_ST_OV;
        tms9900_reg_wr(cpu, 0, (uint16_t)quot);
        tms9900_reg_wr(cpu, 1, (uint16_t)rem);
        tms9900_set_cmp(cpu, (uint16_t)quot, 0, 0);
        {
            /* The loop develops the quotient magnitude, so restores track its
             * one bits. On chip: 11 + restores (11..27, Table 9 worst 27). */
            uint16_t qmag = (uint16_t)(quot < 0 ? -quot : quot);
            int restores = 16 - tms9900_popcount16(qmag);
            cpu->cycles += cpu->onchip ? (uint64_t)(11 + restores) : 92;
        }
        return;
    }
    case 0x07: /* MPYS : signed 16x16 -> 32, into R0:R1 */
    {
        int16_t src = (int16_t)tms9900_rd(cpu, tms9900_ea(cpu, ts, s, 0));
        int16_t mul = (int16_t)tms9900_reg_rd(cpu, 0);
        int32_t prod = (int32_t)src * (int32_t)mul;
        uint32_t u = (uint32_t)prod;
        tms9900_reg_wr(cpu, 0, (uint16_t)(u >> 16));
        tms9900_reg_wr(cpu, 1, (uint16_t)(u & 0xFFFF));
        /* L>, A>, EQ reflect the full 32-bit signed product against zero. */
        tms9900_setf(cpu, TMS9900_ST_EQ, prod == 0);
        tms9900_setf(cpu, TMS9900_ST_LGT, u != 0);
        tms9900_setf(cpu, TMS9900_ST_AGT, prod > 0);
        cpu->cycles += cpu->onchip ? 20 : 38;
        return;
    }
    default:
        if (cpu->hooks.trap)
            cpu->hooks.trap(cpu->hooks.user, cpu->pc, ir);
        return;
    }
}

/* Format IV: LDCR / STCR (multi-bit CRU transfer). */
static void
tms9900_fmt4(struct tms9900 *cpu, uint16_t ir)
{
    int op = (ir >> 10) & 0x3F;
    int c  = (ir >> 6) & 0xF;   /* count, 0 means 16 */
    int ts = (ir >> 4) & 3;
    int s  = ir & 0xF;
    int count = c ? c : 16;
    int byte = count <= 8;
    uint16_t base = (uint16_t)((tms9900_reg_rd(cpu, 12) >> 1) & 0xFFF);
    uint16_t sa;
    int i;

    if (cpu->onchip) {
        /* R12 (the CRU base) and the operand are charged as bus accesses.
         * Each of the count CRU bit cycles is external here (the flag register
         * is reached through single-bit ops), so READY stretches all of them. */
        if (op == 0x0C)
            cpu->cycles += 6 + 2 * count;                 /* LDCR */
        else
            cpu->cycles += (count <= 8 ? 16 : 24) + count; /* STCR */
        cpu->cycles += (uint64_t)count * cpu->cru_wait_states;
    } else {
        cpu->cycles += 20 + 2 * count + tms9900_ea_cycles(ts, s);
    }

    sa = tms9900_ea(cpu, ts, s, byte);

    if (op == 0x0C) { /* LDCR : memory -> CRU */
        uint16_t v = byte ? tms9900_rdb(cpu, sa) : tms9900_rd(cpu, sa);
        for (i = 0; i < count; i++)
            cpu->hooks.cru_wr(cpu->hooks.user,
                              (uint16_t)((base + i) & 0xFFF),
                              (v >> i) & 1);
        tms9900_set_cmp(cpu, v, 0, byte);
        if (byte)
            tms9900_set_parity(cpu, (uint8_t)v);
    } else {          /* STCR : CRU -> memory */
        uint16_t v = 0;
        for (i = 0; i < count; i++) {
            if (cpu->hooks.cru_rd(cpu->hooks.user,
                                  (uint16_t)((base + i) & 0xFFF)) & 1)
                v |= (uint16_t)(1u << i);
        }
        if (byte)
            tms9900_wrb(cpu, sa, (uint8_t)v);
        else
            tms9900_wr(cpu, sa, v);
        tms9900_set_cmp(cpu, v, 0, byte);
        if (byte)
            tms9900_set_parity(cpu, (uint8_t)v);
    }
}

/* Format V: shift instructions. */
static void
tms9900_fmt5(struct tms9900 *cpu, uint16_t ir)
{
    int op = (ir >> 8) & 0xFF;
    int cnt = (ir >> 4) & 0xF;
    int from_r0 = cnt == 0;
    int w = ir & 0xF;
    uint16_t v = tms9900_reg_rd(cpu, w);
    int carry = 0, overflow = 0;
    int i;

    if (from_r0) {
        cnt = tms9900_reg_rd(cpu, 0) & 0xF;
        if (cnt == 0)
            cnt = 16;
    }
    if (cpu->onchip) {
        /* A count in the instruction costs 2+count; a count taken from R0
         * costs more, and a full 16-bit shift (R0 nibble 0) more still. */
        if (!from_r0)
            cpu->cycles += 2 + cnt;
        else if (cnt == 16)
            cpu->cycles += 19;
        else
            cpu->cycles += 3 + cnt;
    } else {
        cpu->cycles += 12 + 2 * cnt;
    }

    switch (op) {
    case 0x08: /* SRA : shift right arithmetic */
        for (i = 0; i < cnt; i++) {
            carry = v & 1;
            v = (uint16_t)((v >> 1) | (v & 0x8000));
        }
        break;
    case 0x09: /* SRL : shift right logical */
        for (i = 0; i < cnt; i++) {
            carry = v & 1;
            v = (uint16_t)(v >> 1);
        }
        break;
    case 0x0A: /* SLA : shift left arithmetic */
        for (i = 0; i < cnt; i++) {
            carry = (v >> 15) & 1;
            v = (uint16_t)(v << 1);
            if (((v >> 15) & 1) != carry)
                overflow = 1;
        }
        break;
    case 0x0B: /* SRC : shift right circular */
        for (i = 0; i < cnt; i++) {
            carry = v & 1;
            v = (uint16_t)((v >> 1) | (carry << 15));
        }
        break;
    default:
        break;
    }

    tms9900_reg_wr(cpu, w, v);
    tms9900_set_cmp(cpu, v, 0, 0);
    tms9900_setf(cpu, TMS9900_ST_C, carry);
    if (op == 0x0A)
        tms9900_setf(cpu, TMS9900_ST_OV, overflow);
}

/* Format VI: single-operand instructions. */
static void
tms9900_fmt6(struct tms9900 *cpu, uint16_t ir)
{
    int op = (ir >> 6) & 0x3FF;
    int ts = (ir >> 4) & 3;
    int s  = ir & 0xF;
    uint16_t sa, v, r;

    if (cpu->onchip) {
        switch (op) {
        case 0x10: cpu->cycles += 5; break;  /* BLWP (plus its context switch) */
        case 0x11: cpu->cycles += 2; break;  /* B */
        case 0x13: cpu->cycles += 1; break;  /* CLR */
        case 0x1C: cpu->cycles += 1; break;  /* SETO */
        case 0x1A: cpu->cycles += 3; break;  /* BL */
        case 0x1B: cpu->cycles += 10; break; /* SWPB */
        default: break;    /* X, NEG, INV, INC, INCT, DEC, DECT, ABS: 0 */
        }
    } else {
        cpu->cycles += 10 + tms9900_ea_cycles(ts, s);
    }

    switch (op) {
    case 0x10: /* BLWP : branch and new workspace */
    {
        uint16_t new_wp, new_pc;
        sa = tms9900_ea(cpu, ts, s, 0);
        new_wp = tms9900_rd(cpu, sa);
        new_pc = tms9900_rd(cpu, (uint16_t)(sa + 2));
        tms9900_context(cpu, new_wp, new_pc);
        if (!cpu->onchip)
            cpu->cycles += 16;
        return;
    }
    case 0x11: /* B : branch */
        sa = tms9900_ea(cpu, ts, s, 0);
        cpu->pc = sa;
        return;
    case 0x12: /* X : execute operand as an instruction */
        sa = tms9900_ea(cpu, ts, s, 0);
        v = tms9900_rd(cpu, sa);
        tms9900_execute(cpu, v);
        return;
    case 0x13: /* CLR */
        sa = tms9900_ea(cpu, ts, s, 0);
        tms9900_wr(cpu, sa, 0);
        return;
    case 0x14: /* NEG : two's complement */
        sa = tms9900_ea(cpu, ts, s, 0);
        v = tms9900_rd(cpu, sa);
        r = tms9900_sub(cpu, 0, v, 0);
        tms9900_wr(cpu, sa, r);
        tms9900_set_cmp(cpu, r, 0, 0);
        return;
    case 0x15: /* INV : one's complement */
        sa = tms9900_ea(cpu, ts, s, 0);
        v = tms9900_rd(cpu, sa);
        r = (uint16_t)~v;
        tms9900_wr(cpu, sa, r);
        tms9900_set_cmp(cpu, r, 0, 0);
        return;
    case 0x16: /* INC */
        sa = tms9900_ea(cpu, ts, s, 0);
        v = tms9900_rd(cpu, sa);
        r = tms9900_add(cpu, v, 1, 0);
        tms9900_wr(cpu, sa, r);
        tms9900_set_cmp(cpu, r, 0, 0);
        return;
    case 0x17: /* INCT : increment by two */
        sa = tms9900_ea(cpu, ts, s, 0);
        v = tms9900_rd(cpu, sa);
        r = tms9900_add(cpu, v, 2, 0);
        tms9900_wr(cpu, sa, r);
        tms9900_set_cmp(cpu, r, 0, 0);
        return;
    case 0x18: /* DEC */
        sa = tms9900_ea(cpu, ts, s, 0);
        v = tms9900_rd(cpu, sa);
        r = tms9900_sub(cpu, v, 1, 0);
        tms9900_wr(cpu, sa, r);
        tms9900_set_cmp(cpu, r, 0, 0);
        return;
    case 0x19: /* DECT : decrement by two */
        sa = tms9900_ea(cpu, ts, s, 0);
        v = tms9900_rd(cpu, sa);
        r = tms9900_sub(cpu, v, 2, 0);
        tms9900_wr(cpu, sa, r);
        tms9900_set_cmp(cpu, r, 0, 0);
        return;
    case 0x1A: /* BL : branch and link (save PC in R11) */
        sa = tms9900_ea(cpu, ts, s, 0);
        tms9900_reg_wr(cpu, 11, cpu->pc);
        cpu->pc = sa;
        return;
    case 0x1B: /* SWPB : swap bytes */
        sa = tms9900_ea(cpu, ts, s, 0);
        v = tms9900_rd(cpu, sa);
        tms9900_wr(cpu, sa, (uint16_t)((v >> 8) | (v << 8)));
        return;
    case 0x1C: /* SETO : set to ones */
        sa = tms9900_ea(cpu, ts, s, 0);
        tms9900_wr(cpu, sa, 0xFFFF);
        return;
    case 0x1D: /* ABS : absolute value (flags reflect the original) */
        sa = tms9900_ea(cpu, ts, s, 0);
        v = tms9900_rd(cpu, sa);
        tms9900_set_cmp(cpu, v, 0, 0);
        tms9900_setf(cpu, TMS9900_ST_OV, v == 0x8000);
        tms9900_setf(cpu, TMS9900_ST_C, 0);
        /* ABS always performs the write-back cycle, as the silicon does;
         * for a non-negative operand the stored value is unchanged. */
        tms9900_wr(cpu, sa, (v & 0x8000) ? (uint16_t)(0u - v) : v);
        return;
    default:
        if (cpu->hooks.trap)
            cpu->hooks.trap(cpu->hooks.user, cpu->pc, ir);
        return;
    }
}

/* Format VIII immediate group and internal-register loads/stores. */
static void
tms9900_fmt8(struct tms9900 *cpu, uint16_t ir)
{
    int op = (ir >> 4) & 0xFFF;
    int w = ir & 0xF;
    uint16_t imm, v, r;

    if (cpu->onchip) {
        switch (op) {
        case 0x008: cpu->cycles += 3; break;  /* LST */
        case 0x009: cpu->cycles += 2; break;  /* LWP */
        case 0x028: cpu->cycles += 1; break;  /* CI: read, no write */
        case 0x02A: cpu->cycles += 1; break;  /* STWP */
        case 0x02C: cpu->cycles += 1; break;  /* STST */
        case 0x02E: cpu->cycles += 2; break;  /* LWPI */
        case 0x030: cpu->cycles += 3; break;  /* LIMI */
        default: break;              /* LI, AI, ANDI, ORI: 0 */
        }
    } else {
        cpu->cycles += 12;
    }

    switch (op) {
    case 0x008: /* LST : load status register from a register (TMS9995) */
        cpu->st = tms9900_reg_rd(cpu, w);
        return;
    case 0x009: /* LWP : load workspace pointer from a register (TMS9995) */
        cpu->wp = tms9900_reg_rd(cpu, w);
        return;
    case 0x020: /* LI */
        imm = tms9900_fetch(cpu);
        tms9900_reg_wr(cpu, w, imm);
        tms9900_set_cmp(cpu, imm, 0, 0);
        return;
    case 0x022: /* AI */
        imm = tms9900_fetch(cpu);
        v = tms9900_reg_rd(cpu, w);
        r = tms9900_add(cpu, v, imm, 0);
        tms9900_reg_wr(cpu, w, r);
        tms9900_set_cmp(cpu, r, 0, 0);
        return;
    case 0x024: /* ANDI */
        imm = tms9900_fetch(cpu);
        v = tms9900_reg_rd(cpu, w);
        r = (uint16_t)(v & imm);
        tms9900_reg_wr(cpu, w, r);
        tms9900_set_cmp(cpu, r, 0, 0);
        return;
    case 0x026: /* ORI */
        imm = tms9900_fetch(cpu);
        v = tms9900_reg_rd(cpu, w);
        r = (uint16_t)(v | imm);
        tms9900_reg_wr(cpu, w, r);
        tms9900_set_cmp(cpu, r, 0, 0);
        return;
    case 0x028: /* CI */
        imm = tms9900_fetch(cpu);
        v = tms9900_reg_rd(cpu, w);
        tms9900_set_cmp(cpu, v, imm, 0);
        return;
    case 0x02A: /* STWP : store workspace pointer */
        tms9900_reg_wr(cpu, w, cpu->wp);
        return;
    case 0x02C: /* STST : store status register */
        tms9900_reg_wr(cpu, w, cpu->st);
        return;
    case 0x02E: /* LWPI : load workspace pointer immediate */
        imm = tms9900_fetch(cpu);
        cpu->wp = imm;
        return;
    case 0x030: /* LIMI : load interrupt mask immediate */
        imm = tms9900_fetch(cpu);
        cpu->st = (uint16_t)((cpu->st & ~TMS9900_ST_MASK) |
                             (imm & TMS9900_ST_MASK));
        return;
    default:
        if (cpu->hooks.trap)
            cpu->hooks.trap(cpu->hooks.user, cpu->pc, ir);
        return;
    }
}

/* Format VII: control instructions with no operand. */
static void
tms9900_fmt7(struct tms9900 *cpu, uint16_t ir)
{
    int op = (ir >> 5) & 0x7FF;

    if (cpu->onchip)
        /* RTWP restores three registers; the rest are flat control ops. */
        cpu->cycles += (op == 0x01C) ? 2 : 6;
    else
        cpu->cycles += 12;

    switch (op) {
    case 0x01A: /* IDLE */
        cpu->idle = 1;
        if (cpu->hooks.ext)
            cpu->hooks.ext(cpu->hooks.user, TMS9900_EXT_IDLE);
        return;
    case 0x01B: /* RSET */
        cpu->st &= (uint16_t)~TMS9900_ST_MASK;
        if (cpu->hooks.ext)
            cpu->hooks.ext(cpu->hooks.user, TMS9900_EXT_RSET);
        return;
    case 0x01C: /* RTWP : return from context, restore WP/PC/ST */
    {
        uint16_t nwp = tms9900_reg_rd(cpu, 13);
        uint16_t npc = tms9900_reg_rd(cpu, 14);
        uint16_t nst = tms9900_reg_rd(cpu, 15);
        cpu->wp = nwp;
        cpu->pc = npc;
        cpu->st = nst;
        return;
    }
    case 0x01D: /* CKON */
        if (cpu->hooks.ext)
            cpu->hooks.ext(cpu->hooks.user, TMS9900_EXT_CKON);
        return;
    case 0x01E: /* CKOF */
        if (cpu->hooks.ext)
            cpu->hooks.ext(cpu->hooks.user, TMS9900_EXT_CKOF);
        return;
    case 0x01F: /* LREX */
        if (cpu->hooks.ext)
            cpu->hooks.ext(cpu->hooks.user, TMS9900_EXT_LREX);
        return;
    default:
        if (cpu->hooks.trap)
            cpu->hooks.trap(cpu->hooks.user, cpu->pc, ir);
        return;
    }
}

/* Decode and execute a single already-fetched instruction word. */
static void
tms9900_execute(struct tms9900 *cpu, uint16_t ir)
{
    if (tms9900_is_mid(ir)) {
        tms9900_mid(cpu, ir);
    } else if (((ir >> 12) & 0xF) >= 0x4) {
        tms9900_fmt1(cpu, ir);
    } else if (ir >= 0x3000) {
        int op = (ir >> 10) & 0x3F;
        if (op == 0x0C || op == 0x0D)
            tms9900_fmt4(cpu, ir);     /* LDCR / STCR */
        else
            tms9900_fmt3(cpu, ir);     /* MPY / DIV */
    } else if (ir >= 0x2000) {
        tms9900_fmt3(cpu, ir);         /* COC / CZC / XOR / XOP */
    } else if (ir >= 0x1000) {
        tms9900_fmt2(cpu, ir);         /* jumps and single-bit CRU */
    } else if (ir >= 0x0800) {
        tms9900_fmt5(cpu, ir);         /* shifts */
    } else if (ir >= 0x0400) {
        tms9900_fmt6(cpu, ir);         /* single operand */
    } else if (ir >= 0x0340) {
        tms9900_fmt7(cpu, ir);         /* control (no operand) */
    } else if (ir >= 0x0200) {
        tms9900_fmt8(cpu, ir);         /* immediate / internal register */
    } else if (ir >= 0x0180) {
        tms9900_fmt9s(cpu, ir);        /* MPYS / DIVS (signed) */
    } else if ((ir & 0xFFE0) == 0x0080) {
        tms9900_fmt8(cpu, ir);         /* LST / LWP (TMS9995) */
    } else {
        if (cpu->hooks.trap)
            cpu->hooks.trap(cpu->hooks.user, cpu->pc, ir);
    }
}

/****************************************************************
 * Public entry points.
 ****************************************************************/

void
tms9900_reset(struct tms9900 *cpu)
{
    cpu->wp = tms9900_rd(cpu, TMS9900_VEC_RESET);
    cpu->pc = tms9900_rd(cpu, TMS9900_VEC_RESET + 2);
    cpu->st &= (uint16_t)~TMS9900_ST_MASK;
    cpu->idle = 0;
    cpu->load_pending = 0;
    cpu->irq = 0;
    cpu->irq_defer = 0;
    cpu->mid_flag = 0;
    cpu->int1_line = 0;
    cpu->int4_line = 0;
    /* Reset clears the flag register (FLAG0 and FLAG1 among them) and the
     * decrementer's prescale, so the timer powers up disabled. */
    cpu->flags = 0;
    cpu->dec_prescale = 0;
}

void
tms9900_init(struct tms9900 *cpu, const struct tms9900_hooks *hooks)
{
    size_t i;
    cpu->hooks = *hooks;
    cpu->wp = 0;
    cpu->pc = 0;
    cpu->st = 0;
    cpu->cycles = 0;
    cpu->onchip = 0;
    cpu->wait_states = 0;
    cpu->cru_wait_states = 0;
    cpu->dec_start = 0;
    cpu->dec_count = 0;
    for (i = 0; i < sizeof cpu->iram; i++)
        cpu->iram[i] = 0;
    tms9900_reset(cpu);
}

void
tms9900_set_onchip(struct tms9900 *cpu, int enabled)
{
    cpu->onchip = enabled ? 1 : 0;
}

void
tms9900_set_wait_states(struct tms9900 *cpu, int wait_states)
{
    if (wait_states < 0)
        wait_states = 0;
    cpu->wait_states = (uint8_t)wait_states;
}

/* READY wait states added to each external CRU bit cycle. The 9995 Automatic
 * First Wait State feature does not reach the CRU bus [p.13], so this is kept
 * separate from tms9900_set_wait_states; a board that only arms the automatic
 * wait state leaves this at zero. Internal CRU bits (the flag register and the
 * MID flag) ignore READY and take no wait states. */
void
tms9900_set_cru_wait_states(struct tms9900 *cpu, int wait_states)
{
    if (wait_states < 0)
        wait_states = 0;
    cpu->cru_wait_states = (uint8_t)wait_states;
}

void
tms9900_set_int(struct tms9900 *cpu, int asserted, int level)
{
    int rising;

    if (level < 1 || level > 4)
        return;

    if (level == TMS9900_INT_INT4) {
        rising = asserted && !cpu->int4_line;
        cpu->int4_line = asserted ? 1 : 0;
        if (cpu->onchip && (cpu->flags & TMS9900_FLAG_MODE)) {
            /* Event-counter mode: a high-to-low edge on INT4/EC counts the
             * decrementer and raises no level-4 interrupt. */
            if (rising && (cpu->flags & TMS9900_FLAG_EN))
                tms9900_dec_step(cpu);
            return;
        }
    } else if (level == TMS9900_INT_INT1) {
        rising = asserted && !cpu->int1_line;
        cpu->int1_line = asserted ? 1 : 0;
    } else {
        rising = asserted;      /* internal levels: no edge detector */
    }

    if (cpu->onchip &&
        (level == TMS9900_INT_INT1 || level == TMS9900_INT_INT4)) {
        /* The 9995 external lines are edge-latched: a high-to-low transition
         * sets the request latch, which holds until the context switch clears
         * it. Deasserting the line leaves a pending request in place. */
        if (rising)
            cpu->irq |= (uint8_t)(1u << level);
        return;
    }

    /* Plain-9900 level-sensitive lines, and the internal levels. */
    if (asserted)
        cpu->irq |= (uint8_t)(1u << level);
    else
        cpu->irq &= (uint8_t)~(1u << level);
}

void
tms9900_set_load(struct tms9900 *cpu, int asserted)
{
    cpu->load_pending = asserted ? 1 : 0;
}

/* One decrementer step. On reaching zero it requests the level-3 interrupt
 * and reloads the live count from the start count. A start count of zero
 * leaves the decrementer disabled. */
static void
tms9900_dec_step(struct tms9900 *cpu)
{
    if (cpu->dec_start == 0)
        return;
    if (--cpu->dec_count == 0) {
        cpu->irq |= (uint8_t)(1u << TMS9900_INT_DECR);
        cpu->dec_count = cpu->dec_start;
    }
}

/* Advance the decrementer in timer mode by the clocks a step consumed. The
 * timer decrements once every fourth CLKOUT cycle while enabled (FLAG1) and
 * in timer mode (FLAG0 clear). Event-counter mode is driven from INT4/EC in
 * tms9900_set_int instead. */
static void
tms9900_dec_tick(struct tms9900 *cpu, int clocks)
{
    if (!cpu->onchip)
        return;
    if ((cpu->flags & (TMS9900_FLAG_EN | TMS9900_FLAG_MODE)) != TMS9900_FLAG_EN)
        return;
    cpu->dec_prescale = (uint16_t)(cpu->dec_prescale + clocks);
    while (cpu->dec_prescale >= 4) {
        cpu->dec_prescale -= 4;
        tms9900_dec_step(cpu);
    }
}

/* Service any pending LOAD or prioritized interrupt. Returns non-zero if
 * a context switch was taken. */
static int
tms9900_service_interrupts(struct tms9900 *cpu)
{
    int mask, level;

    /* The first instruction after a trap runs before the next interrupt is
     * honored (p.15). While that is pending nothing is taken, except that a
     * pending NMI is still granted immediately after an MID trap (defer == 2)
     * so a debugger can single-step. */
    if (cpu->irq_defer) {
        if (cpu->irq_defer == 2 && cpu->load_pending) {
            cpu->load_pending = 0;
            tms9900_do_load(cpu);
            cpu->cycles += cpu->onchip ? 9 : 22;
            return 1;
        }
        return 0;
    }

    /* NMI (LOAD) is non-maskable and outranks every numbered level. */
    if (cpu->load_pending) {
        cpu->load_pending = 0;
        tms9900_do_load(cpu);
        cpu->cycles += cpu->onchip ? 9 : 22;
        return 1;
    }
    /* Prioritize the numbered levels, highest priority (lowest number)
     * first. Level 2 (arithmetic overflow) is also gated by ST10. The first
     * real request found decides it: if the mask allows it the interrupt is
     * taken, otherwise every lower priority is masked too, so none is. */
    mask = cpu->st & TMS9900_ST_MASK;
    for (level = 1; level <= 4; level++) {
        if (!(cpu->irq & (1u << level)))
            continue;
        if (level == TMS9900_INT_OVFL && !(cpu->st & TMS9900_ST_OVEN))
            continue;
        if (level == TMS9900_INT_INT4 && cpu->onchip &&
            (cpu->flags & TMS9900_FLAG_MODE))
            continue;   /* INT4/EC feeds the event counter, not the CPU */
        if (level <= mask) {
            tms9900_do_interrupt(cpu, level);
            cpu->cycles += cpu->onchip ? 9 : 22;
            return 1;
        }
        break;
    }
    return 0;
}

int
tms9900_step(struct tms9900 *cpu)
{
    uint64_t before = cpu->cycles;
    uint16_t ir;

    if (tms9900_service_interrupts(cpu)) {
        /* serviced an interrupt (or held off by the one-instruction defer) */
    } else if (cpu->idle) {
        /* Idle burns clocks until an interrupt or LOAD wakes the CPU. The
         * 9995 idle wait is a two-clock internal loop, so each step adds the
         * 2I unit of Table 9's 7+2I IDLE figure; the nominal 9900 keeps its
         * flat four-clock spin. */
        cpu->cycles += cpu->onchip ? 2 : 4;
    } else {
        /* This instruction satisfies any pending one-instruction defer; clear
         * it first so a trap raised by this instruction can re-arm it. */
        cpu->irq_defer = 0;
        ir = tms9900_fetch(cpu);
        tms9900_execute(cpu, ir);
    }

    tms9900_dec_tick(cpu, (int)(cpu->cycles - before));
    return (int)(cpu->cycles - before);
}

uint64_t
tms9900_run(struct tms9900 *cpu, uint64_t n_cycles)
{
    uint64_t start = cpu->cycles;
    while (cpu->cycles - start < n_cycles)
        tms9900_step(cpu);
    return cpu->cycles - start;
}

#endif /* TMS9900_IMPLEMENTATION */
