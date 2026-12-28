/* test_tms9900.c : unit tests for the TMS9900 CPU core.
 * SPDX-License-Identifier: 0BSD OR CC0-1.0
 *
 * Hand-written tests covering every instruction, addressing mode and
 * status-flag edge of the CPU core.
 */

#define TMS9900_IMPLEMENTATION
#include "tms9900.h"

#include <stdio.h>
#include <string.h>
#include <stdint.h>

/****************************************************************
 * Flat test machine: 64K of big-endian word memory and a 4096-bit
 * CRU space. The TMS9900 stores the high byte at the even address.
 ****************************************************************/

static uint8_t g_mem[0x10000];
static uint8_t g_cru[4096];

static uint16_t
host_rd(void *user, uint16_t addr)
{
    (void)user;
    return (uint16_t)((g_mem[addr] << 8) | g_mem[(addr + 1) & 0xFFFF]);
}

static void
host_wr(void *user, uint16_t addr, uint16_t v)
{
    (void)user;
    g_mem[addr] = (uint8_t)(v >> 8);
    g_mem[(addr + 1) & 0xFFFF] = (uint8_t)(v & 0xFF);
}

static uint8_t
host_cru_rd(void *user, uint16_t a)
{
    (void)user;
    return g_cru[a & 0xFFF];
}

static void
host_cru_wr(void *user, uint16_t a, uint8_t bit)
{
    (void)user;
    g_cru[a & 0xFFF] = bit & 1;
}

static struct tms9900 cpu;

static const struct tms9900_hooks hooks = {
    host_rd, host_wr, host_cru_rd, host_cru_wr, NULL, NULL, NULL,
};

/****************************************************************
 * Test scaffolding.
 ****************************************************************/

static int g_tests;
static int g_fails;

#define CHECK(cond) do {                                            \
        g_tests++;                                                  \
        if (!(cond)) {                                              \
            g_fails++;                                              \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        }                                                           \
    } while (0)

#define CHECK_EQ(a, b) do {                                         \
        unsigned long _a = (unsigned long)(a);                      \
        unsigned long _b = (unsigned long)(b);                      \
        g_tests++;                                                  \
        if (_a != _b) {                                             \
            g_fails++;                                               \
            printf("FAIL %s:%d: %s = 0x%lX, expected 0x%lX\n",      \
                   __FILE__, __LINE__, #a, _a, _b);                 \
        }                                                           \
    } while (0)

#define WP 0x0300u
#define PC 0x1000u

static void
poke(uint16_t a, uint16_t v)
{
    g_mem[a] = (uint8_t)(v >> 8);
    g_mem[a + 1] = (uint8_t)(v & 0xFF);
}

static uint16_t
peek(uint16_t a)
{
    return (uint16_t)((g_mem[a] << 8) | g_mem[a + 1]);
}

/* Reset the machine to a known state before each test. */
static void
prep(void)
{
    memset(g_mem, 0, sizeof g_mem);
    memset(g_cru, 0, sizeof g_cru);
    cpu.wp = WP;
    cpu.pc = PC;
    cpu.st = 0;
    cpu.idle = 0;
    cpu.irq = 0;
    cpu.load_pending = 0;
    cpu.irq_defer = 0;
    cpu.cycles = 0;
    cpu.mid_flag = 0;
    cpu.onchip = 0;
    cpu.int1_line = 0;
    cpu.int4_line = 0;
    cpu.flags = 0;
    cpu.dec_start = 0;
    cpu.dec_count = 0;
    cpu.dec_prescale = 0;
}

static void
setreg(int n, uint16_t v)
{
    poke((uint16_t)(WP + 2 * n), v);
}

static uint16_t
getreg(int n)
{
    return peek((uint16_t)(WP + 2 * n));
}

/* Instruction word encoders, by format. */
static uint16_t f1(int op4, int td, int d, int ts, int s)
{ return (uint16_t)((op4 << 12) | (td << 10) | (d << 6) | (ts << 4) | s); }
static uint16_t f2(int op8, int disp)
{ return (uint16_t)((op8 << 8) | (disp & 0xFF)); }
static uint16_t f3(int op6, int d, int ts, int s)
{ return (uint16_t)((op6 << 10) | (d << 6) | (ts << 4) | s); }
static uint16_t f4(int op6, int c, int ts, int s)
{ return (uint16_t)((op6 << 10) | (c << 6) | (ts << 4) | s); }
static uint16_t f5(int op8, int cnt, int w)
{ return (uint16_t)((op8 << 8) | (cnt << 4) | w); }
static uint16_t f6(int op10, int ts, int s)
{ return (uint16_t)((op10 << 6) | (ts << 4) | s); }
static uint16_t f7(int op11)
{ return (uint16_t)(op11 << 5); }
static uint16_t f8(int op12, int w)
{ return (uint16_t)((op12 << 4) | w); }

/* Status flag query shortcuts. */
static int lgt(void) { return (cpu.st & TMS9900_ST_LGT) != 0; }
static int agt(void) { return (cpu.st & TMS9900_ST_AGT) != 0; }
static int eq(void)  { return (cpu.st & TMS9900_ST_EQ) != 0; }
static int cf(void)  { return (cpu.st & TMS9900_ST_C) != 0; }
static int ov(void)  { return (cpu.st & TMS9900_ST_OV) != 0; }
static int op(void)  { return (cpu.st & TMS9900_ST_OP) != 0; }

/****************************************************************
 * Tests.
 ****************************************************************/

static void
test_li_mov(void)
{
    prep();
    poke(PC, f8(0x020, 3));      /* LI R3, 0x1234 */
    poke(PC + 2, 0x1234);
    tms9900_step(&cpu);
    CHECK_EQ(getreg(3), 0x1234);
    CHECK(lgt() && agt() && !eq());

    prep();
    poke(PC, f8(0x020, 1));      /* LI R1, 0 */
    poke(PC + 2, 0x0000);
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0);
    CHECK(!lgt() && !agt() && eq());

    prep();
    poke(PC, f8(0x020, 1));      /* LI R1, 0x8000 (negative) */
    poke(PC + 2, 0x8000);
    tms9900_step(&cpu);
    CHECK(lgt() && !agt() && !eq());

    prep();
    setreg(5, 0xABCD);
    poke(PC, f1(0xC, 0, 6, 0, 5)); /* MOV R5, R6 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(6), 0xABCD);
    CHECK(lgt() && !agt() && !eq());
}

static void
test_add_sub_flags(void)
{
    /* A: plain add. */
    prep();
    setreg(1, 0x0002);
    setreg(2, 0x0003);
    poke(PC, f1(0xA, 0, 2, 0, 1)); /* A R1, R2 -> R2 = R2 + R1 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 5);
    CHECK(!cf() && !ov());

    /* A: carry out, no signed overflow. */
    prep();
    setreg(1, 0x0001);
    setreg(2, 0xFFFF);
    poke(PC, f1(0xA, 0, 2, 0, 1));
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 0);
    CHECK(cf() && !ov() && eq());

    /* A: signed overflow 0x7FFF + 1. */
    prep();
    setreg(1, 0x0001);
    setreg(2, 0x7FFF);
    poke(PC, f1(0xA, 0, 2, 0, 1));
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 0x8000);
    CHECK(!cf() && ov());

    /* S: subtract, no borrow -> carry set. */
    prep();
    setreg(1, 0x0003);
    setreg(2, 0x0005);
    poke(PC, f1(0x6, 0, 2, 0, 1)); /* S R1, R2 -> R2 = R2 - R1 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 2);
    CHECK(cf() && !ov());
    CHECK(lgt() && agt() && !eq());

    /* S: borrow -> carry clear. */
    prep();
    setreg(1, 0x0005);
    setreg(2, 0x0003);
    poke(PC, f1(0x6, 0, 2, 0, 1));
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 0xFFFE);
    CHECK(!cf());

    /* S: equal -> carry set (no borrow), EQ set. */
    prep();
    setreg(1, 0x1234);
    setreg(2, 0x1234);
    poke(PC, f1(0x6, 0, 2, 0, 1));
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 0);
    CHECK(cf() && eq() && !lgt() && !agt());

    /* S: signed overflow (0x8000 - 1). */
    prep();
    setreg(1, 0x0001);
    setreg(2, 0x8000);
    poke(PC, f1(0x6, 0, 2, 0, 1));
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 0x7FFF);
    CHECK(ov());
}

static void
test_immediate(void)
{
    prep();
    setreg(4, 0x0010);
    poke(PC, f8(0x022, 4));       /* AI R4, 0x0005 */
    poke(PC + 2, 0x0005);
    tms9900_step(&cpu);
    CHECK_EQ(getreg(4), 0x0015);

    prep();
    setreg(4, 0xFF0F);
    poke(PC, f8(0x024, 4));       /* ANDI R4, 0x0FF0 */
    poke(PC + 2, 0x0FF0);
    tms9900_step(&cpu);
    CHECK_EQ(getreg(4), 0x0F00);

    prep();
    setreg(4, 0x00F0);
    poke(PC, f8(0x026, 4));       /* ORI R4, 0x0F0F */
    poke(PC + 2, 0x0F0F);
    tms9900_step(&cpu);
    CHECK_EQ(getreg(4), 0x0FFF);

    prep();
    setreg(4, 0x1234);
    poke(PC, f8(0x028, 4));       /* CI R4, 0x1234 */
    poke(PC + 2, 0x1234);
    tms9900_step(&cpu);
    CHECK(eq());
}

static void
test_byte_ops(void)
{
    /* MOVB high byte of R1 to high byte of R2, parity of 0x03 is even. */
    prep();
    setreg(1, 0x0300);
    setreg(2, 0x0000);
    poke(PC, f1(0xD, 0, 2, 0, 1)); /* MOVB R1, R2 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 0x0300);
    CHECK(!op());                  /* 0x03 -> two bits -> even */

    /* MOVB a byte with odd parity (0x07 -> three bits). */
    prep();
    setreg(1, 0x0700);
    poke(PC, f1(0xD, 0, 2, 0, 1));
    tms9900_step(&cpu);
    CHECK(op());

    /* AB on high bytes. */
    prep();
    setreg(1, 0x1000);
    setreg(2, 0x2000);
    poke(PC, f1(0xB, 0, 2, 0, 1)); /* AB R1, R2 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 0x3000);

    /* Byte auto-increment advances the pointer by one. */
    prep();
    setreg(1, 0x2000);
    g_mem[0x2000] = 0x41;
    poke(PC, f1(0xD, 0, 2, 3, 1)); /* MOVB *R1+, R2 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x2001);
    CHECK_EQ(getreg(2) >> 8, 0x41);
}

static void
test_compare(void)
{
    prep();
    setreg(1, 0x0005);
    setreg(2, 0x0003);
    poke(PC, f1(0x8, 0, 2, 0, 1)); /* C R1, R2 : compares R1 vs R2 */
    tms9900_step(&cpu);
    CHECK(lgt() && agt() && !eq());

    /* Signed: 0xFFFF (-1) vs 0x0001: unsigned greater but signed less. */
    prep();
    setreg(1, 0xFFFF);
    setreg(2, 0x0001);
    poke(PC, f1(0x8, 0, 2, 0, 1));
    tms9900_step(&cpu);
    CHECK(lgt() && !agt() && !eq());
}

static void
test_logic(void)
{
    /* SOC = OR into destination. */
    prep();
    setreg(1, 0x0F0F);
    setreg(2, 0xF0F0);
    poke(PC, f1(0xE, 0, 2, 0, 1)); /* SOC R1, R2 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 0xFFFF);

    /* SZC = clear the bits set in source. */
    prep();
    setreg(1, 0x0F0F);
    setreg(2, 0xFFFF);
    poke(PC, f1(0x4, 0, 2, 0, 1)); /* SZC R1, R2 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 0xF0F0);

    /* XOR into register. */
    prep();
    setreg(1, 0x0FF0);
    setreg(2, 0x00FF);
    poke(PC, f3(0x0A, 2, 0, 1));   /* XOR R1, R2 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 0x0F0F);

    /* COC: all source ones present in R2? */
    prep();
    setreg(1, 0x0F00);
    setreg(2, 0x0FF0);
    poke(PC, f3(0x08, 2, 0, 1));   /* COC R1, R2 */
    tms9900_step(&cpu);
    CHECK(eq());

    /* CZC: all source ones zero in R2? */
    prep();
    setreg(1, 0x0F00);
    setreg(2, 0xF0F0);
    poke(PC, f3(0x09, 2, 0, 1));   /* CZC R1, R2 */
    tms9900_step(&cpu);
    CHECK(eq());
}

static void
test_single_operand(void)
{
    prep();
    setreg(1, 0xABCD);
    poke(PC, f6(0x13, 0, 1));       /* CLR R1 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0);

    prep();
    poke(PC, f6(0x1C, 0, 1));       /* SETO R1 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0xFFFF);

    prep();
    setreg(1, 0x0001);
    poke(PC, f6(0x14, 0, 1));       /* NEG R1 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0xFFFF);
    CHECK(lgt() && !agt());

    prep();
    setreg(1, 0x8000);
    poke(PC, f6(0x14, 0, 1));       /* NEG R1 : overflow */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x8000);
    CHECK(ov());

    prep();
    setreg(1, 0x0F0F);
    poke(PC, f6(0x15, 0, 1));       /* INV R1 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0xF0F0);

    prep();
    setreg(1, 0x1000);
    poke(PC, f6(0x16, 0, 1));       /* INC R1 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x1001);

    prep();
    setreg(1, 0x1000);
    poke(PC, f6(0x17, 0, 1));       /* INCT R1 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x1002);

    prep();
    setreg(1, 0x1000);
    poke(PC, f6(0x18, 0, 1));       /* DEC R1 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x0FFF);

    prep();
    setreg(1, 0x1000);
    poke(PC, f6(0x19, 0, 1));       /* DECT R1 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x0FFE);

    prep();
    setreg(1, 0x1234);
    poke(PC, f6(0x1B, 0, 1));       /* SWPB R1 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x3412);

    /* ABS on a negative value sets flags from the original then negates. */
    prep();
    setreg(1, 0xFFFE);              /* -2 */
    poke(PC, f6(0x1D, 0, 1));       /* ABS R1 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x0002);
    CHECK(lgt() && !agt() && !ov());

    /* ABS on 0x8000 sets overflow and leaves 0x8000. */
    prep();
    setreg(1, 0x8000);
    poke(PC, f6(0x1D, 0, 1));
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x8000);
    CHECK(ov());
}

static void
test_shifts(void)
{
    prep();
    setreg(1, 0x8000);
    poke(PC, f5(0x08, 1, 1));        /* SRA R1, 1 : arithmetic */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0xC000);
    CHECK(!cf());

    prep();
    setreg(1, 0x0001);
    poke(PC, f5(0x09, 1, 1));        /* SRL R1, 1 : carry out */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x0000);
    CHECK(cf());

    prep();
    setreg(1, 0x4000);
    poke(PC, f5(0x0A, 1, 1));        /* SLA R1, 1 : overflow (sign change) */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x8000);
    CHECK(ov());

    prep();
    setreg(1, 0x0001);
    poke(PC, f5(0x0B, 1, 1));        /* SRC R1, 1 : rotate right */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x8000);
    CHECK(cf());

    /* Shift count 0 takes the count from R0 low nibble. */
    prep();
    setreg(0, 4);
    setreg(1, 0x00F0);
    poke(PC, f5(0x09, 0, 1));        /* SRL R1, R0(=4) */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x000F);

    /* Count field 0 with R0 low nibble 0 means 16. */
    prep();
    setreg(0, 0);
    setreg(1, 0xFFFF);
    poke(PC, f5(0x09, 0, 1));        /* SRL R1, 16 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x0000);
}

static void
test_mpy_div(void)
{
    prep();
    setreg(2, 0x0003);
    setreg(1, 0x0004);              /* dest register pair: R1 (hi), R2 (lo) */
    poke(PC, f3(0x0E, 1, 0, 2));    /* MPY R2, R1 : R1 = R2 * R1 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x0000);
    CHECK_EQ(getreg(2), 0x000C);

    /* Large product fills both halves. */
    prep();
    setreg(1, 0x1000);
    setreg(2, 0x0010);             /* source */
    poke(PC, f3(0x0E, 1, 0, 2));   /* MPY R2, R1 : 0x1000 * 0x0010 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x0001);
    CHECK_EQ(getreg(2), 0x0000);

    /* Simple divide. */
    prep();
    setreg(1, 0x0000);             /* dividend high */
    setreg(2, 0x0064);             /* dividend low = 100 */
    setreg(3, 0x0007);             /* divisor = 7 */
    poke(PC, f3(0x0F, 1, 0, 3));   /* DIV R3, R1 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 14);       /* quotient */
    CHECK_EQ(getreg(2), 2);        /* remainder */
    CHECK(!ov());

    /* Divide overflow: divisor <= high word leaves registers untouched. */
    prep();
    setreg(1, 0x0008);             /* dividend high */
    setreg(2, 0x0000);
    setreg(3, 0x0008);             /* divisor == high word -> overflow */
    poke(PC, f3(0x0F, 1, 0, 3));
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x0008);
    CHECK_EQ(getreg(2), 0x0000);
    CHECK(ov());
}

static void
test_mpys_divs(void)
{
    /* MPYS: positive times negative gives a negative 32-bit product. */
    prep();
    setreg(0, 0x0003);              /* multiplier in R0 */
    setreg(2, 0xFFFC);              /* source = -4 */
    poke(PC, f6(0x07, 0, 2));       /* MPYS R2 : R0:R1 = R0 * (-4) */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(0), 0xFFFF);    /* -12 high word */
    CHECK_EQ(getreg(1), 0xFFF4);    /* -12 low word */
    CHECK(!eq());
    CHECK(lgt());                   /* nonzero is logically greater */
    CHECK(!agt());                  /* but arithmetically less than zero */

    /* MPYS by zero clears the pair and sets EQ. */
    prep();
    setreg(0, 0x1234);
    setreg(2, 0x0000);
    poke(PC, f6(0x07, 0, 2));
    tms9900_step(&cpu);
    CHECK_EQ(getreg(0), 0x0000);
    CHECK_EQ(getreg(1), 0x0000);
    CHECK(eq());
    CHECK(!lgt());
    CHECK(!agt());

    /* MPYS of two negatives yields a positive product. */
    prep();
    setreg(0, 0xFFFF);              /* -1 */
    setreg(2, 0x8000);             /* -32768 */
    poke(PC, f6(0x07, 0, 2));
    tms9900_step(&cpu);
    CHECK_EQ(getreg(0), 0x0000);
    CHECK_EQ(getreg(1), 0x8000);    /* +32768 */
    CHECK(agt());

    /* DIVS: signed dividend -100 / 7 = -14 remainder -2. */
    prep();
    setreg(0, 0xFFFF);              /* dividend high */
    setreg(1, 0xFF9C);             /* dividend low : -100 overall */
    setreg(3, 0x0007);             /* divisor = 7 */
    poke(PC, f6(0x06, 0, 3));       /* DIVS R3 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(0), 0xFFF2);    /* quotient -14 */
    CHECK_EQ(getreg(1), 0xFFFE);    /* remainder -2 (dividend's sign) */
    CHECK(!ov());
    CHECK(!agt());
    CHECK(lgt());                   /* -14 as unsigned is nonzero, large */

    /* DIVS with a negative divisor. 100 / -7 = -14 remainder 2. */
    prep();
    setreg(0, 0x0000);
    setreg(1, 0x0064);             /* dividend = 100 */
    setreg(3, 0xFFF9);             /* divisor = -7 */
    poke(PC, f6(0x06, 0, 3));
    tms9900_step(&cpu);
    CHECK_EQ(getreg(0), 0xFFF2);    /* quotient -14 */
    CHECK_EQ(getreg(1), 0x0002);    /* remainder 2 */
    CHECK(!ov());

    /* DIVS by zero overflows and leaves the registers untouched. */
    prep();
    setreg(0, 0x0000);
    setreg(1, 0x0064);
    setreg(3, 0x0000);             /* divisor = 0 */
    poke(PC, f6(0x06, 0, 3));
    tms9900_step(&cpu);
    CHECK_EQ(getreg(0), 0x0000);
    CHECK_EQ(getreg(1), 0x0064);
    CHECK(ov());

    /* DIVS where the quotient will not fit a signed 16-bit word. */
    prep();
    setreg(0, 0x0100);             /* dividend high : 0x01000000 */
    setreg(1, 0x0000);
    setreg(3, 0x0002);             /* /2 -> 0x00800000, far past 32767 */
    poke(PC, f6(0x06, 0, 3));
    tms9900_step(&cpu);
    CHECK_EQ(getreg(0), 0x0100);    /* untouched */
    CHECK_EQ(getreg(1), 0x0000);
    CHECK(ov());
}

static void
test_lst_lwp(void)
{
    /* LST: load the whole status register from a workspace register. */
    prep();
    cpu.st = 0x0000;
    setreg(5, 0xD80F);             /* L>,A>,EQ,C,OV set; mask = F */
    poke(PC, f8(0x008, 5));        /* LST R5 */
    tms9900_step(&cpu);
    CHECK_EQ(cpu.st, 0xD80F);

    /* LST replaces every bit, it does not merge. */
    prep();
    cpu.st = 0xFFFF;
    setreg(2, 0x0000);
    poke(PC, f8(0x008, 2));        /* LST R2 */
    tms9900_step(&cpu);
    CHECK_EQ(cpu.st, 0x0000);

    /* LWP: load the workspace pointer from a register, moving the file.
     * 0x0500 is distinct from the test workspace at WP (0x0300). */
    prep();
    setreg(3, 0x0500);             /* new workspace address */
    poke(PC, f8(0x009, 3));        /* LWP R3 */
    tms9900_step(&cpu);
    CHECK_EQ(cpu.wp, 0x0500);

    /* After LWP, register references use the new workspace. INC R1 must
     * land in the relocated file at 0x0500, not the original workspace. */
    prep();
    setreg(4, 0x0500);             /* R4 (old workspace) holds new WP */
    poke(0x0500 + 2 * 1, 0x0010);  /* R1 of the workspace at 0x0500 */
    poke(PC, f8(0x009, 4));         /* LWP R4 */
    poke((uint16_t)(PC + 2), f6(0x16, 0, 1)); /* INC R1 */
    tms9900_step(&cpu);            /* LWP */
    tms9900_step(&cpu);            /* INC R1 in the new workspace */
    CHECK_EQ(peek(0x0500 + 2 * 1), 0x0011);
    CHECK_EQ(getreg(1), 0x0000);   /* original workspace untouched */
}

static void
test_mid(void)
{
    /* An illegal opcode traps through the MID vector at 0x0008 and sets the
     * MID flag; the opcode is not executed. 0x0341 is the telling case: a
     * plain 9900 decoder reads it as IDLE (low bits don't care), but the
     * 9995 treats it as illegal. */
    prep();
    cpu.st = TMS9900_ST_RSVD | TMS9900_ST_EQ;
    poke(0x0008, 0x0400);          /* MID handler WP */
    poke(0x000A, 0x2000);          /* MID handler PC */
    poke(PC, 0x0341);              /* illegal (IDLE with nonzero low bits) */
    tms9900_step(&cpu);
    CHECK_EQ(cpu.wp, 0x0400);
    CHECK_EQ(cpu.pc, 0x2000);
    CHECK_EQ(cpu.mid_flag, 1);
    CHECK_EQ(cpu.idle, 0);                        /* IDLE did not run */
    CHECK_EQ(cpu.st & TMS9900_ST_MASK, 0x0001);  /* mask after taking = 1 */
    CHECK_EQ(cpu.st & TMS9900_ST_RSVD, 0);       /* ST7-11 cleared */
    CHECK(eq());                                 /* ST_EQ survived */
    CHECK_EQ(peek(0x0400 + 2 * 13), WP);         /* saved WP */
    CHECK_EQ(peek(0x0400 + 2 * 14), (uint16_t)(PC + 2)); /* saved PC */
    CHECK_EQ(peek(0x0400 + 2 * 15),
             (uint16_t)(TMS9900_ST_RSVD | TMS9900_ST_EQ));  /* saved ST */

    /* The matching base opcode 0x0340 is valid IDLE, not a MID trap. */
    prep();
    poke(0x0008, 0x0400);
    poke(0x000A, 0x2000);
    poke(PC, 0x0340);              /* IDLE */
    tms9900_step(&cpu);
    CHECK_EQ(cpu.idle, 1);
    CHECK_EQ(cpu.mid_flag, 0);
    CHECK_EQ(cpu.wp, WP);          /* no context switch */

    /* A handler reads the MID flag through the internal CRU at 0x1FDA. */
    prep();
    cpu.mid_flag = 1;
    setreg(12, 0x1FDA);            /* CRU software base of the MID flag */
    poke(PC, f2(0x1F, 0));         /* TB 0 */
    tms9900_step(&cpu);
    CHECK(eq());                   /* ST_EQ reflects the MID flag */

    /* and clears it with SBZ. */
    prep();
    cpu.mid_flag = 1;
    setreg(12, 0x1FDA);
    poke(PC, f2(0x1E, 0));         /* SBZ 0 */
    tms9900_step(&cpu);
    CHECK_EQ(cpu.mid_flag, 0);
}

static void
test_onchip(void)
{
    /* With on-chip RAM off (default), a store to 0xF000 reaches host memory. */
    prep();
    setreg(1, 0xCAFE);
    poke(PC, f1(0xC, 2, 0, 0, 1));   /* MOV R1, @>F000 */
    poke(PC + 2, 0xF000);
    tms9900_step(&cpu);
    CHECK_EQ(peek(0xF000), 0xCAFE);

    /* With it on, the same store lands in internal RAM, not host memory. */
    prep();
    cpu.onchip = 1;
    g_mem[0xF000] = 0x11; g_mem[0xF001] = 0x22;   /* host sentinel */
    setreg(1, 0xCAFE);
    poke(PC, f1(0xC, 2, 0, 0, 1));   /* MOV R1, @>F000 */
    poke(PC + 2, 0xF000);
    tms9900_step(&cpu);
    CHECK_EQ(peek(0xF000), 0x1122);  /* host memory untouched */
    CHECK_EQ(cpu.iram[0], 0xCA);
    CHECK_EQ(cpu.iram[1], 0xFE);

    /* A load reads it back from internal RAM. */
    prep();
    cpu.onchip = 1;
    cpu.iram[0] = 0xBE; cpu.iram[1] = 0xEF;
    poke(PC, f1(0xC, 0, 2, 2, 0));   /* MOV @>F000, R2 */
    poke(PC + 2, 0xF000);
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 0xBEEF);

    /* The region ends at 0xF0FB: 0xF0FA is internal, 0xF0FC is external. */
    prep();
    cpu.onchip = 1;
    setreg(1, 0x1234);
    poke(PC, f1(0xC, 2, 0, 0, 1));   /* MOV R1, @>F0FC */
    poke(PC + 2, 0xF0FC);
    tms9900_step(&cpu);
    CHECK_EQ(peek(0xF0FC), 0x1234);  /* external: reached host memory */
    CHECK_EQ(cpu.iram[252], 0x00);   /* did not spill into internal RAM */

    /* The NMI/LOAD vector lives in on-chip RAM at 0xFFFC-0xFFFF. */
    prep();
    cpu.onchip = 1;
    cpu.iram[252] = 0x04; cpu.iram[253] = 0x00;   /* WP = 0x0400 */
    cpu.iram[254] = 0xD0; cpu.iram[255] = 0x00;   /* PC = 0xD000 */
    poke(0xFFFC, 0xBAD0);            /* host memory the CPU must ignore */
    poke(0xFFFE, 0xBAD2);
    tms9900_set_load(&cpu, 1);
    tms9900_step(&cpu);
    CHECK_EQ(cpu.wp, 0x0400);        /* vector came from internal RAM */
    CHECK_EQ(cpu.pc, 0xD000);
}

static void
test_decrementer(void)
{
    uint16_t dec_bit = (uint16_t)(1u << TMS9900_INT_DECR);

    /* Timer mode: the decrementer ticks once every fourth CLKOUT. Each 9995
     * idle step is a two-clock loop, so two idle steps make one timer tick.
     * A start count of 3 raises level 3 on the third tick and reloads. */
    prep();
    cpu.onchip = 1;
    cpu.flags = TMS9900_FLAG_EN;   /* timer mode (FLAG0 = 0), enabled */
    cpu.dec_start = 3; cpu.dec_count = 3;
    cpu.idle = 1;
    tms9900_step(&cpu); tms9900_step(&cpu);
    CHECK_EQ(cpu.dec_count, 2);
    CHECK(!(cpu.irq & dec_bit));
    tms9900_step(&cpu); tms9900_step(&cpu);
    CHECK_EQ(cpu.dec_count, 1);
    tms9900_step(&cpu); tms9900_step(&cpu);
    CHECK_EQ(cpu.dec_count, 3);     /* reloaded from the start count */
    CHECK(cpu.irq & dec_bit);       /* level-3 request raised */

    /* The level-3 latch clears when its interrupt is serviced. The timer is
     * left disabled here so the context-switch clocks do not re-raise it. */
    prep();
    cpu.onchip = 1;
    cpu.irq = (uint8_t)(1u << TMS9900_INT_DECR);
    cpu.st = 0x0003;               /* mask = 3 allows level 3 */
    poke(0x000C, 0x0400);          /* level-3 vector */
    poke(0x000E, 0xE000);
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, 0xE000);
    CHECK(!(cpu.irq & dec_bit));    /* latch reset by the context switch */
    CHECK_EQ(cpu.st & TMS9900_ST_MASK, 2);  /* mask -> level-1 */

    /* A start count of 0 leaves the decrementer disabled. */
    prep();
    cpu.onchip = 1;
    cpu.flags = TMS9900_FLAG_EN;
    cpu.idle = 1;
    tms9900_step(&cpu);
    CHECK(!(cpu.irq & dec_bit));

    /* The memory-mapped register at 0xFFFA: a write loads start and live
     * count, a read returns the live count. */
    prep();
    cpu.onchip = 1;
    setreg(1, 0x0005);
    poke(PC, f1(0xC, 2, 0, 0, 1));   /* MOV R1, @>FFFA */
    poke(PC + 2, 0xFFFA);
    tms9900_step(&cpu);
    CHECK_EQ(cpu.dec_start, 5);
    CHECK_EQ(cpu.dec_count, 5);
    prep();
    cpu.onchip = 1;
    cpu.dec_count = 0xBEEF;
    poke(PC, f1(0xC, 0, 2, 2, 0));   /* MOV @>FFFA, R2 */
    poke(PC + 2, 0xFFFA);
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 0xBEEF);

    /* Event-counter mode (FLAG0 = 1): INT4/EC edges drive the count and
     * raise no level-4 interrupt. */
    prep();
    cpu.onchip = 1;
    cpu.flags = TMS9900_FLAG_MODE | TMS9900_FLAG_EN;
    cpu.dec_start = 2; cpu.dec_count = 2;
    tms9900_set_int(&cpu, 1, 4);   /* rising edge: 2 -> 1 */
    CHECK_EQ(cpu.dec_count, 1);
    CHECK(!(cpu.irq & (1u << TMS9900_INT_INT4)));
    tms9900_set_int(&cpu, 0, 4);   /* falling edge: no count */
    CHECK_EQ(cpu.dec_count, 1);
    tms9900_set_int(&cpu, 1, 4);   /* rising edge: 1 -> 0, reload, request */
    CHECK_EQ(cpu.dec_count, 2);
    CHECK(cpu.irq & dec_bit);

    /* The flag register is reachable through the CRU at software base
     * 0x1EE0 (FLAG0). SBO/TB/SBZ set, test, and clear FLAG1. */
    prep();
    cpu.onchip = 1;
    setreg(12, 0x1EE0);
    poke(PC, f2(0x1D, 1));          /* SBO 1 : set FLAG1 */
    tms9900_step(&cpu);
    CHECK(cpu.flags & TMS9900_FLAG_EN);
    poke(cpu.pc, f2(0x1F, 1));      /* TB 1 */
    tms9900_step(&cpu);
    CHECK(eq());
    poke(cpu.pc, f2(0x1E, 1));      /* SBZ 1 : clear FLAG1 */
    tms9900_step(&cpu);
    CHECK(!(cpu.flags & TMS9900_FLAG_EN));

    /* FLAG2 and FLAG4 read the INT1 and INT4 request latches. */
    prep();
    cpu.onchip = 1;
    setreg(12, 0x1EE0);
    tms9900_set_int(&cpu, 1, 1);    /* assert INT1 */
    poke(PC, f2(0x1F, 2));          /* TB 2 : read FLAG2 */
    tms9900_step(&cpu);
    CHECK(eq());                    /* INT1 latch reads 1 */

    prep();
    cpu.onchip = 1;
    setreg(12, 0x1EE0);
    poke(PC, f2(0x1F, 2));          /* TB 2 with no INT1 pending */
    tms9900_step(&cpu);
    CHECK(!eq());

    prep();
    cpu.onchip = 1;
    setreg(12, 0x1EE0);
    tms9900_set_int(&cpu, 1, 4);    /* assert INT4 */
    poke(PC, f2(0x1F, 4));          /* TB 4 : read FLAG4 */
    tms9900_step(&cpu);
    CHECK(eq());

    /* Writing FLAG2 is ignored: the latch is not CRU-writable. */
    prep();
    cpu.onchip = 1;
    setreg(12, 0x1EE0);
    poke(PC, f2(0x1D, 2));          /* SBO 2 */
    tms9900_step(&cpu);
    CHECK(!(cpu.irq & (1u << TMS9900_INT_INT1)));
}

/****************************************************************
 * Cycle-accurate timing (9995 personality: on-chip RAM enabled).
 ****************************************************************/

/* Place a word in on-chip RAM, addressed in CPU space (0xF000-0xF0FA). */
static void
ipoke(uint16_t a, uint16_t v)
{
    uint16_t i = (uint16_t)(a - 0xF000);
    cpu.iram[i] = (uint8_t)(v >> 8);
    cpu.iram[i + 1] = (uint8_t)(v & 0xFF);
}

/* Enter the 9995 personality with a clean machine and the given wait states. */
static void
tprep(int ws)
{
    prep();
    memset(cpu.iram, 0, sizeof cpu.iram);
    cpu.onchip = 1;
    cpu.wait_states = (uint8_t)ws;
    cpu.cru_wait_states = 0;
}

/* Run one step from a zeroed cycle count and report the clocks it took. */
static uint64_t
timed(void)
{
    cpu.cycles = 0;
    tms9900_step(&cpu);
    return cpu.cycles;
}

static void
test_timing(void)
{
    /* The six MOV variants of the data manual's Table 11, each in the three
     * tabulated placements, must reproduce the published clock totals. */

    /* All on chip: workspace, code and operands in internal RAM. */
    cpu.wp = 0xF020;
    {
        /* R2 points at an on-chip target; the symbolic labels are on chip. */
        uint16_t PT = 0xF080;

        tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
        ipoke(0xF022, 0x1111); ipoke(0xF024, PT);   /* R1, R2 */
        ipoke(0xF000, f1(0xC, 0, 2, 0, 1));          /* MOV R1, R2 */
        CHECK_EQ(timed(), 3);

        tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
        ipoke(0xF024, PT);
        ipoke(0xF000, f1(0xC, 1, 2, 0, 1));          /* MOV R1, *R2 */
        CHECK_EQ(timed(), 4);

        tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
        ipoke(0xF024, PT);
        ipoke(0xF000, f1(0xC, 3, 2, 0, 1));          /* MOV R1, *R2+ */
        CHECK_EQ(timed(), 6);

        tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
        ipoke(0xF024, PT);
        ipoke(0xF000, f1(0xC, 2, 2, 0, 1));          /* MOV R1, @0(R2) */
        ipoke(0xF002, 0x0000);
        CHECK_EQ(timed(), 6);

        tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
        ipoke(0xF024, PT);
        ipoke(0xF000, f1(0xC, 2, 0, 3, 2));          /* MOV *R2+, @LABEL */
        ipoke(0xF002, 0xF082);
        CHECK_EQ(timed(), 7);

        tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
        ipoke(0xF000, f1(0xC, 2, 0, 2, 0));          /* MOV @L1, @L2 */
        ipoke(0xF002, 0xF082);
        ipoke(0xF004, 0xF084);
        CHECK_EQ(timed(), 5);
    }

    /* Opcode and extension words off chip; workspace and operands on chip.
     * Tested at zero and one wait state. */
    {
        uint16_t PT = 0xF080;
        int totals0[6] = { 4, 5, 7, 8, 9, 8 };
        int totals1[6] = { 6, 7, 9, 12, 13, 14 };
        int k;
        for (k = 0; k < 2; k++) {
            int ws = k;
            int *exp = k ? totals1 : totals0;

            tprep(ws); cpu.wp = 0xF020; cpu.pc = 0x1000;
            ipoke(0xF024, PT);
            poke(0x1000, f1(0xC, 0, 2, 0, 1));       /* MOV R1, R2 */
            CHECK_EQ(timed(), exp[0]);

            tprep(ws); cpu.wp = 0xF020; cpu.pc = 0x1000;
            ipoke(0xF024, PT);
            poke(0x1000, f1(0xC, 1, 2, 0, 1));       /* MOV R1, *R2 */
            CHECK_EQ(timed(), exp[1]);

            tprep(ws); cpu.wp = 0xF020; cpu.pc = 0x1000;
            ipoke(0xF024, PT);
            poke(0x1000, f1(0xC, 3, 2, 0, 1));       /* MOV R1, *R2+ */
            CHECK_EQ(timed(), exp[2]);

            tprep(ws); cpu.wp = 0xF020; cpu.pc = 0x1000;
            ipoke(0xF024, PT);
            poke(0x1000, f1(0xC, 2, 2, 0, 1));       /* MOV R1, @0(R2) */
            poke(0x1002, 0x0000);
            CHECK_EQ(timed(), exp[3]);

            tprep(ws); cpu.wp = 0xF020; cpu.pc = 0x1000;
            ipoke(0xF024, PT);
            poke(0x1000, f1(0xC, 2, 0, 3, 2));       /* MOV *R2+, @LABEL */
            poke(0x1002, 0xF082);
            CHECK_EQ(timed(), exp[4]);

            tprep(ws); cpu.wp = 0xF020; cpu.pc = 0x1000;
            poke(0x1000, f1(0xC, 2, 0, 2, 0));       /* MOV @L1, @L2 */
            poke(0x1002, 0xF082);
            poke(0x1004, 0xF084);
            CHECK_EQ(timed(), exp[5]);
        }
    }

    /* All off chip, at zero and one wait state. */
    {
        uint16_t PT = 0x2000;
        int totals0[6] = { 6, 8, 11, 11, 13, 10 };
        int totals1[6] = { 12, 16, 21, 21, 25, 20 };
        int k;
        for (k = 0; k < 2; k++) {
            int ws = k;
            int *exp = k ? totals1 : totals0;

            tprep(ws); cpu.wp = 0x0300; cpu.pc = 0x1000;
            poke(0x0304, PT);                        /* R2 */
            poke(0x1000, f1(0xC, 0, 2, 0, 1));       /* MOV R1, R2 */
            CHECK_EQ(timed(), exp[0]);

            tprep(ws); cpu.wp = 0x0300; cpu.pc = 0x1000;
            poke(0x0304, PT);
            poke(0x1000, f1(0xC, 1, 2, 0, 1));       /* MOV R1, *R2 */
            CHECK_EQ(timed(), exp[1]);

            tprep(ws); cpu.wp = 0x0300; cpu.pc = 0x1000;
            poke(0x0304, PT);
            poke(0x1000, f1(0xC, 3, 2, 0, 1));       /* MOV R1, *R2+ */
            CHECK_EQ(timed(), exp[2]);

            tprep(ws); cpu.wp = 0x0300; cpu.pc = 0x1000;
            poke(0x0304, PT);
            poke(0x1000, f1(0xC, 2, 2, 0, 1));       /* MOV R1, @0(R2) */
            poke(0x1002, 0x0000);
            CHECK_EQ(timed(), exp[3]);

            tprep(ws); cpu.wp = 0x0300; cpu.pc = 0x1000;
            poke(0x0304, PT);
            poke(0x1000, f1(0xC, 2, 0, 3, 2));       /* MOV *R2+, @LABEL */
            poke(0x1002, 0x2002);
            CHECK_EQ(timed(), exp[4]);

            tprep(ws); cpu.wp = 0x0300; cpu.pc = 0x1000;
            poke(0x1000, f1(0xC, 2, 0, 2, 0));       /* MOV @L1, @L2 */
            poke(0x1002, 0x2002);
            poke(0x1004, 0x2004);
            CHECK_EQ(timed(), exp[5]);
        }
    }

    /* Spot checks of other instruction classes, all on chip (Table 9). */
    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    ipoke(0xF000, f1(0xA, 0, 2, 0, 1));              /* A R1, R2 */
    CHECK_EQ(timed(), 4);

    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    ipoke(0xF000, f1(0x8, 0, 2, 0, 1));              /* C R1, R2 (no write) */
    CHECK_EQ(timed(), 4);

    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    ipoke(0xF000, f8(0x020, 1));                     /* LI R1, imm */
    ipoke(0xF002, 0x1234);
    CHECK_EQ(timed(), 3);

    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    ipoke(0xF024, 0x0007);                           /* R2 */
    ipoke(0xF000, f3(0x0E, 0, 0, 2));                /* MPY R2, R0 */
    CHECK_EQ(timed(), 23);

    /* DIV/DIVS time with the quotient: the restoring loop charges one state
     * per zero quotient bit, so a quotient of all ones is fastest and a zero
     * quotient is the Table 9 worst case. */
    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    ipoke(0xF020, 0x0000); ipoke(0xF022, 0x0001);    /* R0:R1 = 1 */
    ipoke(0xF024, 0x0002);                           /* R2 = divisor */
    ipoke(0xF000, f3(0x0F, 0, 0, 2));                /* DIV R2, R0 -> quot 0 */
    CHECK_EQ(timed(), 28);                           /* 22 + 6 (worst case) */

    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    ipoke(0xF020, 0x0001); ipoke(0xF022, 0xFFFE);    /* R0:R1 = 0x1FFFE */
    ipoke(0xF024, 0x0002);                           /* R2 = divisor */
    ipoke(0xF000, f3(0x0F, 0, 0, 2));                /* DIV -> quot 0xFFFF */
    CHECK_EQ(timed(), 12);                           /* 6 + 6 (all ones) */

    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    ipoke(0xF020, 0x0000); ipoke(0xF022, 0x0001);    /* R0:R1 = 1 */
    ipoke(0xF024, 0x0002);                           /* R2 = divisor */
    ipoke(0xF000, f6(0x06, 0, 2));                   /* DIVS R2 -> quot 0 */
    CHECK_EQ(timed(), 33);                           /* 27 + 6 (worst case) */

    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    ipoke(0xF020, 0x0000); ipoke(0xF022, 0xFFFE);    /* R0:R1 = 0xFFFE */
    ipoke(0xF024, 0x0002);                           /* R2 = divisor */
    ipoke(0xF000, f6(0x06, 0, 2));                   /* DIVS -> quot 32767 */
    CHECK_EQ(timed(), 18);                           /* 12 + 6 (15 one bits) */

    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    ipoke(0xF026, 0xF040);                           /* R3 = new WP */
    ipoke(0xF028, 0xF000);                           /* R4 = new PC */
    ipoke(0xF000, f6(0x10, 0, 3));                   /* BLWP R3 */
    CHECK_EQ(timed(), 11);

    /* A jump is purely internal; a single-bit CRU op is longer. */
    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    ipoke(0xF000, f2(0x10, 0));                      /* JMP $+2 */
    CHECK_EQ(timed(), 3);

    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    ipoke(0xF000, f2(0x1D, 0));                      /* SBO 0 */
    CHECK_EQ(timed(), 8);

    /* Multi-bit CRU transfers scale with the bit count (Table 9). */
    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    ipoke(0xF000, f4(0x0C, 3, 0, 1));                /* LDCR R1, 3 */
    CHECK_EQ(timed(), 15);                           /* 9 + 2*3 */

    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    ipoke(0xF000, f4(0x0D, 3, 0, 1));                /* STCR R1, 3 */
    CHECK_EQ(timed(), 22);                           /* 19 + 3 */

    /* READY wait states on the external CRU bus add one state per bit cycle:
     * one for a single-bit op, count for a multi-bit transfer. Memory wait
     * states (the automatic first wait state) do not touch the CRU, so these
     * are driven by tms9900_set_cru_wait_states alone. */
    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    tms9900_set_cru_wait_states(&cpu, 2);
    ipoke(0xF000, f2(0x1D, 0));                      /* SBO 0 */
    CHECK_EQ(timed(), 10);                           /* 8 + 1*2 */

    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    tms9900_set_cru_wait_states(&cpu, 2);
    ipoke(0xF000, f4(0x0C, 3, 0, 1));                /* LDCR R1, 3 */
    CHECK_EQ(timed(), 21);                           /* 15 + 3*2 */

    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    tms9900_set_cru_wait_states(&cpu, 2);
    ipoke(0xF000, f4(0x0D, 3, 0, 1));                /* STCR R1, 3 */
    CHECK_EQ(timed(), 28);                           /* 22 + 3*2 */

    /* A memory wait state does not reach the CRU: an external single-bit op
     * costs the same at ws 1 as at ws 0 when the CRU bus has no wait states. */
    tprep(1); cpu.wp = 0xF020; cpu.pc = 0xF000;
    ipoke(0xF000, f2(0x1D, 0));                      /* SBO 0 */
    CHECK_EQ(timed(), 8);

    /* An internal CRU bit (the flag register) ignores READY entirely. R12 =
     * 0x1EE0 puts the base at FLAG0, so SBO 1 addresses FLAG1 on chip. */
    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    tms9900_set_cru_wait_states(&cpu, 2);
    ipoke(0xF038, 0x1EE0);                           /* R12 = flag-register base */
    ipoke(0xF000, f2(0x1D, 1));                      /* SBO 1 : set FLAG1 */
    CHECK_EQ(timed(), 8);                            /* no CRU wait state */

    /* Shifts: a count in the instruction, and a count taken from R0. */
    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    ipoke(0xF000, f5(0x09, 4, 1));                   /* SRL R1, 4 */
    CHECK_EQ(timed(), 9);                            /* 5 + 4 */

    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    ipoke(0xF020, 0x0005);                           /* R0 = 5 (shift count) */
    ipoke(0xF000, f5(0x0A, 0, 1));                   /* SLA R1, R0 */
    CHECK_EQ(timed(), 12);                           /* 7 + 5 */

    /* IDLE: the instruction itself is 7 clocks on chip, then each wait loop
     * adds the 2I unit of Table 9's 7+2I figure until an interrupt arrives. */
    tprep(0); cpu.wp = 0xF020; cpu.pc = 0xF000;
    cpu.st = 0;                                      /* all levels masked */
    ipoke(0xF000, f7(0x01A));                        /* IDLE */
    CHECK_EQ(timed(), 7);                            /* the IDLE itself */
    CHECK(cpu.idle);
    CHECK_EQ(timed(), 2);                            /* one 2-clock wait loop */
    CHECK_EQ(timed(), 2);

    /* NMI/LOAD context switch: vector in on-chip RAM, new workspace on chip,
     * reproduces the 14-clock context switch of Table 9. */
    tprep(0); cpu.wp = 0xF020;
    ipoke(0xF022, 0);                                /* fresh workspace region */
    cpu.iram[252] = 0xF0; cpu.iram[253] = 0x40;      /* 0xFFFC: WP = 0xF040 */
    cpu.iram[254] = 0xF0; cpu.iram[255] = 0x00;      /* 0xFFFE: PC = 0xF000 */
    tms9900_set_load(&cpu, 1);
    CHECK_EQ(timed(), 14);

    /* A numbered interrupt whose vector is off chip costs more: the two
     * vector words are off-chip reads, the new workspace is on chip. */
    tprep(0); cpu.wp = 0xF020;
    cpu.st = 0x000F;                                 /* mask allows level 1 */
    cpu.irq = (uint8_t)(1u << TMS9900_INT_INT1);
    poke(0x0004, 0xF040);                            /* level-1 WP (off chip) */
    poke(0x0006, 0xF000);                            /* level-1 PC (off chip) */
    CHECK_EQ(timed(), 16);
}

static void
test_edge_latch(void)
{
    uint16_t int1 = (uint16_t)(1u << TMS9900_INT_INT1);
    uint16_t int4 = (uint16_t)(1u << TMS9900_INT_INT4);

    /* 9995: a pulse on INT1 is captured and held. Asserting then releasing
     * the line leaves the request latched, and the context switch clears it. */
    prep();
    cpu.onchip = 1;
    tms9900_set_int(&cpu, 1, 1);
    CHECK(cpu.irq & int1);
    tms9900_set_int(&cpu, 0, 1);
    CHECK(cpu.irq & int1);            /* pulse captured and held */
    cpu.st = 0x000F;                  /* mask allows level 1 */
    poke(0x0004, 0x0400);             /* level-1 vector */
    poke(0x0006, 0xE000);
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, 0xE000);
    CHECK(!(cpu.irq & int1));         /* context switch cleared the latch */

    /* 9995: a line left asserted does not re-latch without a fresh edge. */
    prep();
    cpu.onchip = 1;
    cpu.st = 0x000F;
    poke(0x0004, 0x0400);
    poke(0x0006, 0xE000);
    tms9900_set_int(&cpu, 1, 1);      /* high-to-low: latches */
    tms9900_step(&cpu);               /* serviced, latch cleared */
    CHECK_EQ(cpu.pc, 0xE000);
    CHECK(!(cpu.irq & int1));
    tms9900_set_int(&cpu, 1, 1);      /* still asserted: no new edge */
    CHECK(!(cpu.irq & int1));
    tms9900_set_int(&cpu, 0, 1);      /* release ... */
    tms9900_set_int(&cpu, 1, 1);      /* ... then a fresh transition */
    CHECK(cpu.irq & int1);            /* latches again */

    /* 9995: INT4 in interrupt mode latches the same way. */
    prep();
    cpu.onchip = 1;
    tms9900_set_int(&cpu, 1, 4);
    CHECK(cpu.irq & int4);
    tms9900_set_int(&cpu, 0, 4);
    CHECK(cpu.irq & int4);            /* held */

    /* Plain 9900: the external line is level-sensitive. It follows the line,
     * and the context switch does not clear it. */
    prep();                           /* onchip = 0 */
    tms9900_set_int(&cpu, 1, 1);
    CHECK(cpu.irq & int1);
    tms9900_set_int(&cpu, 0, 1);
    CHECK(!(cpu.irq & int1));         /* follows the line down */
    tms9900_set_int(&cpu, 1, 1);
    cpu.st = 0x000F;
    poke(0x0004, 0x0400);
    poke(0x0006, 0xE000);
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, 0xE000);
    CHECK(cpu.irq & int1);            /* still driven after the context switch */
}

static void
test_int_defer(void)
{
    /* After a numbered interrupt, the handler's first instruction runs before
     * any further interrupt is honored, including a non-maskable LOAD. */
    prep();
    cpu.st = 0x000F;
    poke(0x0004, 0x0400); poke(0x0006, 0x9000);   /* INT1 vector */
    poke(0xFFFC, 0x0500); poke(0xFFFE, 0xC000);   /* LOAD/NMI vector */
    poke(0x9000, f8(0x020, 5));                    /* handler: LI R5, >1234 */
    poke(0x9002, 0x1234);
    tms9900_set_int(&cpu, 1, 1);
    tms9900_step(&cpu);                            /* take INT1 */
    CHECK_EQ(cpu.pc, 0x9000);
    tms9900_set_load(&cpu, 1);                     /* NMI now pending */
    tms9900_step(&cpu);                            /* must run the handler LI */
    CHECK_EQ(cpu.pc, 0x9004);                      /* ran the LI, not the NMI */
    CHECK_EQ(cpu.wp, 0x0400);                      /* still in the INT1 frame */
    tms9900_step(&cpu);                            /* now the NMI is taken */
    CHECK_EQ(cpu.pc, 0xC000);
    CHECK_EQ(cpu.wp, 0x0500);

    /* An MID trap defers the same way, except a pending LOAD is granted before
     * the MID handler's first instruction, to support single-step. */
    prep();
    cpu.st = 0x000F;
    poke(0x0008, 0x0400); poke(0x000A, 0xB000);   /* MID / level-2 vector */
    poke(0xFFFC, 0x0500); poke(0xFFFE, 0xC000);   /* LOAD/NMI vector */
    poke(PC, 0x0C00);                              /* an MID opcode */
    tms9900_step(&cpu);                            /* MID trap */
    CHECK_EQ(cpu.pc, 0xB000);
    CHECK(cpu.mid_flag);
    tms9900_set_load(&cpu, 1);                     /* NMI pending in the window */
    tms9900_step(&cpu);                            /* NMI granted before handler */
    CHECK_EQ(cpu.pc, 0xC000);
    CHECK_EQ(cpu.wp, 0x0500);
}

static void
test_jumps(void)
{
    /* JMP always. */
    prep();
    poke(PC, f2(0x10, 2));          /* JMP +2 words */
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, PC + 2 + 4);

    /* JEQ taken when EQ set. */
    prep();
    cpu.st = TMS9900_ST_EQ;
    poke(PC, f2(0x13, -1));         /* JEQ -1 word */
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, PC + 2 - 2);

    /* JEQ not taken when EQ clear. */
    prep();
    cpu.st = 0;
    poke(PC, f2(0x13, -1));
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, PC + 2);

    /* JGT uses arithmetic greater. */
    prep();
    cpu.st = TMS9900_ST_AGT;
    poke(PC, f2(0x15, 3));
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, PC + 2 + 6);

    /* JNC taken when carry clear. */
    prep();
    cpu.st = 0;
    poke(PC, f2(0x17, 1));
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, PC + 2 + 2);
}

static void
test_addressing(void)
{
    /* Indirect source. */
    prep();
    setreg(1, 0x2000);
    poke(0x2000, 0xBEEF);
    poke(PC, f1(0xC, 0, 2, 1, 1));  /* MOV *R1, R2 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 0xBEEF);

    /* Auto-increment advances by two for words. */
    prep();
    setreg(1, 0x2000);
    poke(0x2000, 0x1111);
    poke(PC, f1(0xC, 0, 2, 3, 1));  /* MOV *R1+, R2 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 0x1111);
    CHECK_EQ(getreg(1), 0x2002);

    /* Symbolic @addr (register field zero). */
    prep();
    poke(0x3000, 0x2222);
    poke(PC, f1(0xC, 0, 2, 2, 0));  /* MOV @0x3000, R2 */
    poke(PC + 2, 0x3000);
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 0x2222);

    /* Indexed @addr(Rn). */
    prep();
    setreg(3, 0x0010);
    poke(0x3010, 0x3333);
    poke(PC, f1(0xC, 0, 2, 2, 3));  /* MOV @0x3000(R3), R2 */
    poke(PC + 2, 0x3000);
    tms9900_step(&cpu);
    CHECK_EQ(getreg(2), 0x3333);

    /* Symbolic destination. */
    prep();
    setreg(1, 0x4444);
    poke(PC, f1(0xC, 2, 0, 0, 1));  /* MOV R1, @0x3500 */
    poke(PC + 2, 0x3500);
    tms9900_step(&cpu);
    CHECK_EQ(peek(0x3500), 0x4444);
}

static void
test_cru(void)
{
    /* R12 holds the base as a bit address times two. */
    prep();
    setreg(12, 0x0040);             /* CRU base bit address 0x20 */
    poke(PC, f2(0x1D, 0));          /* SBO 0 */
    tms9900_step(&cpu);
    CHECK_EQ(g_cru[0x20], 1);

    prep();
    setreg(12, 0x0040);
    g_cru[0x22] = 1;
    poke(PC, f2(0x1E, 2));          /* SBZ 2 */
    tms9900_step(&cpu);
    CHECK_EQ(g_cru[0x22], 0);

    prep();
    setreg(12, 0x0040);
    g_cru[0x21] = 1;
    poke(PC, f2(0x1F, 1));          /* TB 1 */
    tms9900_step(&cpu);
    CHECK(eq());

    /* LDCR: move 8 bits from a register to CRU. */
    prep();
    setreg(12, 0x0000);
    setreg(1, 0x00A5);             /* bits 10100101 from the low byte? */
    poke(PC, f4(0x0C, 8, 0, 1));   /* LDCR R1, 8 : transfers high byte */
    tms9900_step(&cpu);
    /* Count <= 8 is a byte transfer taken from the high byte of R1. R1
     * high byte is 0x00, so all CRU bits are zero. */
    CHECK_EQ(g_cru[0], 0);

    /* LDCR from a high byte with a known pattern. */
    prep();
    setreg(12, 0x0000);
    setreg(1, 0xA500);             /* high byte 0xA5 = 1010 0101 */
    poke(PC, f4(0x0C, 8, 0, 1));   /* LDCR R1, 8 */
    tms9900_step(&cpu);
    CHECK_EQ(g_cru[0], 1);         /* bit 0 = LSB of 0xA5 = 1 */
    CHECK_EQ(g_cru[1], 0);
    CHECK_EQ(g_cru[2], 1);
    CHECK_EQ(g_cru[7], 1);         /* MSB of 0xA5 */

    /* STCR: read 8 CRU bits back into a register's high byte. */
    prep();
    setreg(12, 0x0000);
    g_cru[0] = 1; g_cru[2] = 1; g_cru[5] = 1;   /* 0010 0101 = 0x25 */
    setreg(1, 0x0000);
    poke(PC, f4(0x0D, 8, 0, 1));   /* STCR R1, 8 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1) >> 8, 0x25);

    /* LDCR 16-bit transfer. */
    prep();
    setreg(12, 0x0000);
    setreg(1, 0x0003);             /* bits 0 and 1 set */
    poke(PC, f4(0x0C, 0, 0, 1));   /* count 0 means 16 */
    tms9900_step(&cpu);
    CHECK_EQ(g_cru[0], 1);
    CHECK_EQ(g_cru[1], 1);
    CHECK_EQ(g_cru[2], 0);
}

static void
test_branch_link(void)
{
    /* B : branch to effective address. */
    prep();
    setreg(1, 0x5000);
    poke(PC, f6(0x11, 1, 1));        /* B *R1 */
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, 0x5000);

    /* BL : save return in R11. */
    prep();
    poke(PC, f6(0x1A, 2, 0));        /* BL @0x6000 */
    poke(PC + 2, 0x6000);
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, 0x6000);
    CHECK_EQ(getreg(11), PC + 4);    /* return past the operand word */

    /* BLWP : vectored context switch. */
    prep();
    poke(0x7000, 0x0400);           /* new WP */
    poke(0x7002, 0x8000);           /* new PC */
    poke(PC, f6(0x10, 2, 0));        /* BLWP @0x7000 */
    poke(PC + 2, 0x7000);
    tms9900_step(&cpu);
    CHECK_EQ(cpu.wp, 0x0400);
    CHECK_EQ(cpu.pc, 0x8000);
    CHECK_EQ(peek(0x0400 + 2 * 13), WP);     /* old WP in new R13 */
    CHECK_EQ(peek(0x0400 + 2 * 14), PC + 4); /* old PC in new R14 */

    /* RTWP : restore from R13/R14/R15. */
    prep();
    cpu.wp = 0x0400;
    poke(0x0400 + 2 * 13, 0x0300);  /* saved WP */
    poke(0x0400 + 2 * 14, 0x1234);  /* saved PC */
    poke(0x0400 + 2 * 15, 0x2000);  /* saved ST */
    poke(PC, f7(0x01C));            /* RTWP */
    tms9900_step(&cpu);
    CHECK_EQ(cpu.wp, 0x0300);
    CHECK_EQ(cpu.pc, 0x1234);
    CHECK_EQ(cpu.st, 0x2000);
}

static void
test_xop(void)
{
    prep();
    /* XOP vector 2 lives at 0x0040 + 4*2 = 0x0048. */
    poke(0x0048, 0x0400);           /* new WP */
    poke(0x004A, 0x9000);           /* new PC */
    setreg(5, 0x1234);
    cpu.st = TMS9900_ST_RSVD;       /* ST7-11 set going in */
    poke(PC, f3(0x0B, 2, 0, 5));    /* XOP R5, 2 */
    tms9900_step(&cpu);
    CHECK_EQ(cpu.wp, 0x0400);
    CHECK_EQ(cpu.pc, 0x9000);
    CHECK_EQ(peek(0x0400 + 2 * 11), WP + 2 * 5);  /* source EA in R11 */
    CHECK(cpu.st & TMS9900_ST_X);
    CHECK_EQ(cpu.st & TMS9900_ST_RSVD, 0);        /* ST7-11 cleared */
}

static void
test_execute(void)
{
    /* X executes the instruction found at the operand. */
    prep();
    setreg(1, 0x2000);
    setreg(3, 0x0000);
    poke(0x2000, f8(0x020, 3));     /* the instruction: LI R3, ... */
    poke(PC, f6(0x12, 1, 1));       /* X *R1 */
    poke(PC + 2, 0x4321);           /* immediate consumed by the LI */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(3), 0x4321);
}

static void
test_control(void)
{
    /* LWPI changes the workspace pointer. */
    prep();
    poke(PC, f8(0x02E, 0));         /* LWPI 0x0500 */
    poke(PC + 2, 0x0500);
    tms9900_step(&cpu);
    CHECK_EQ(cpu.wp, 0x0500);

    /* LIMI sets the interrupt mask only. */
    prep();
    cpu.st = 0xF000;
    poke(PC, f8(0x030, 0));         /* LIMI 0x0007 */
    poke(PC + 2, 0x0007);
    tms9900_step(&cpu);
    CHECK_EQ(cpu.st & TMS9900_ST_MASK, 7);
    CHECK_EQ(cpu.st & 0xF000, 0xF000);

    /* STWP / STST. */
    prep();
    cpu.st = 0x1234;
    poke(PC, f8(0x02A, 1));         /* STWP R1 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), WP);

    prep();
    cpu.st = 0x4321;
    poke(PC, f8(0x02C, 1));         /* STST R1 */
    tms9900_step(&cpu);
    CHECK_EQ(getreg(1), 0x4321);
}

static void
test_interrupts(void)
{
    /* INT1 (level 1, vector 0x0004) is blocked while the mask is 0. */
    prep();
    cpu.st = 0x0000;
    poke(0x0004, 0x0400);
    poke(0x0006, 0x9000);
    tms9900_set_int(&cpu, 1, 1);
    poke(PC, f8(0x020, 0));         /* a harmless LI R0, 0 */
    poke(PC + 2, 0);
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, PC + 4);       /* no interrupt: ran the LI */

    /* Raise the mask to 1 and INT1 is taken; it leaves the mask at 0. */
    prep();
    cpu.st = TMS9900_ST_RSVD | 0x0001;  /* mask = 1, ST7-11 set */
    poke(0x0004, 0x0400);
    poke(0x0006, 0x9000);
    tms9900_set_int(&cpu, 1, 1);
    tms9900_step(&cpu);
    CHECK_EQ(cpu.wp, 0x0400);
    CHECK_EQ(cpu.pc, 0x9000);
    CHECK_EQ(cpu.st & TMS9900_ST_MASK, 0);        /* mask lowered to level-1 */
    CHECK_EQ(cpu.st & TMS9900_ST_RSVD, 0);        /* ST7-11 cleared */
    CHECK_EQ(peek(0x0400 + 2 * 14), PC);          /* return PC saved */
    CHECK_EQ(peek(0x0400 + 2 * 15),
             (uint16_t)(TMS9900_ST_RSVD | 0x0001)); /* saved ST */

    /* INT4 (level 4, vector 0x0010) needs the mask at 4 or above. */
    prep();
    cpu.st = 0x0003;                /* mask = 3, blocks level 4 */
    poke(0x0010, 0x0400);
    poke(0x0012, 0xA000);
    tms9900_set_int(&cpu, 1, 4);
    poke(PC, f8(0x020, 0));
    poke(PC + 2, 0);
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, PC + 4);       /* masked: ran the LI */
    cpu.st = 0x0004;                /* now allow level 4 */
    cpu.pc = PC;
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, 0xA000);
    CHECK_EQ(cpu.st & TMS9900_ST_MASK, 3);        /* mask -> level-1 */

    /* Priority: INT1 and INT4 pending together, INT1 wins. */
    prep();
    cpu.st = 0x000F;                /* mask = F, both enabled */
    poke(0x0004, 0x0400); poke(0x0006, 0x9000);   /* level 1 */
    poke(0x0010, 0x0500); poke(0x0012, 0xA000);   /* level 4 */
    tms9900_set_int(&cpu, 1, 1);
    tms9900_set_int(&cpu, 1, 4);
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, 0x9000);       /* level 1 taken first */

    /* Level 2 (overflow) is gated by ST10, not just the mask. */
    prep();
    cpu.st = 0x0004;                /* mask = 4, but ST10 = 0 */
    poke(0x0008, 0x0400); poke(0x000A, 0xB000);
    tms9900_set_int(&cpu, 1, 2);
    poke(PC, f8(0x020, 0)); poke(PC + 2, 0);
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, PC + 4);       /* overflow disabled: not taken */
    prep();
    cpu.st = TMS9900_ST_OVEN | 0x0004;  /* enable overflow interrupt */
    poke(0x0008, 0x0400); poke(0x000A, 0xB000);
    tms9900_set_int(&cpu, 1, 2);
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, 0xB000);       /* now serviced */
    CHECK_EQ(cpu.st & TMS9900_ST_MASK, 1);        /* mask -> level-1 */

    /* LOAD/NMI is non-maskable, outranks the numbered levels, and vectors
     * through 0xFFFC while clearing the mask and ST7-11. */
    prep();
    cpu.st = TMS9900_ST_RSVD;       /* mask 0 would block any numbered level */
    poke(0xFFFC, 0x0400);
    poke(0xFFFE, 0xC000);
    poke(0x0004, 0x0500); poke(0x0006, 0x9000);   /* a pending INT1 too */
    tms9900_set_int(&cpu, 1, 1);
    tms9900_set_load(&cpu, 1);
    tms9900_step(&cpu);
    CHECK_EQ(cpu.wp, 0x0400);
    CHECK_EQ(cpu.pc, 0xC000);       /* NMI, not INT1 */
    CHECK_EQ(cpu.st & TMS9900_ST_MASK, 0);
    CHECK_EQ(cpu.st & TMS9900_ST_RSVD, 0);
}

static void
test_idle(void)
{
    prep();
    cpu.st = 0x000F;
    poke(PC, f7(0x01A));            /* IDLE */
    tms9900_step(&cpu);
    CHECK(cpu.idle);

    /* While idle the PC does not advance. */
    uint16_t pc_before = cpu.pc;
    tms9900_step(&cpu);
    CHECK_EQ(cpu.pc, pc_before);

    /* An interrupt wakes the CPU and clears idle. */
    poke(0x0004, 0x0400);          /* level 1 vector */
    poke(0x0006, 0xC000);
    tms9900_set_int(&cpu, 1, 1);
    tms9900_step(&cpu);
    CHECK(!cpu.idle);
    CHECK_EQ(cpu.pc, 0xC000);
}

int
main(void)
{
    tms9900_init(&cpu, &hooks);

    test_li_mov();
    test_add_sub_flags();
    test_immediate();
    test_byte_ops();
    test_compare();
    test_logic();
    test_single_operand();
    test_shifts();
    test_mpy_div();
    test_mpys_divs();
    test_lst_lwp();
    test_mid();
    test_onchip();
    test_decrementer();
    test_timing();
    test_edge_latch();
    test_int_defer();
    test_jumps();
    test_addressing();
    test_cru();
    test_branch_link();
    test_xop();
    test_execute();
    test_control();
    test_interrupts();
    test_idle();

    printf("\n%d checks, %d failures\n", g_tests, g_fails);
    return g_fails ? 1 : 0;
}
