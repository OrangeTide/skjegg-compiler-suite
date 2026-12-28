/* tms9995.c : freestanding TMS9995 program runner for the skjegg test suite.
 *
 * The toolkit's TMS9995 backend emits code that no host emulator runs the way
 * qemu-user runs the hosted targets, so this runner stands in for qemu: it
 * wraps the vendored TMS9900/TMS9995 CPU core (emu/tms9900.h), gives it 64 KiB
 * of RAM, loads a flat program image, and runs it to completion. It is the
 * TMS9995 analog of the cwasm interpreter.
 *
 * Machine model and ABI contract (shared with runtime/start_tms9995.S):
 *
 *   - 64 KiB flat word-addressed RAM, big-endian. The 9995 on-chip RAM is
 *     enabled (0xF000-0xF0FB and the NMI/LOAD vector 0xFFFC-0xFFFF), so a
 *     program must not place ordinary data there.
 *
 *   - The image is a flat binary loaded at address 0. It carries its own
 *     reset vector: word 0 is the initial workspace pointer (WP), word 2 is
 *     the initial program counter (PC). Reset loads WP and PC from them.
 *
 *   - Halt. Executing IDLE stops the machine. The process exit status is the
 *     low byte of R0, matching a Linux 8-bit exit code (so the cc corpus's
 *     .exitcode checks work unchanged).
 *
 *   - Console output. A word store to 0xF0FC writes that word's low byte to
 *     stdout. A word port, not a byte port, so the runtime stores whole words
 *     and never triggers the core's byte read-modify-write.
 *
 *   - Console input. A word load from 0xF0FE returns the next stdin byte in
 *     the low byte, or 0xFFFF at end of file.
 *
 *   The I/O ports sit at 0xF0FC-0xF0FF, just above the 9995's 256-byte on-chip
 *   RAM (0xF000-0xF0FB) and below the memory-mapped decrementer (0xFFFA) and
 *   vectors (0xFFFC-0xFFFF), all of which the core serves internally. The core
 *   passes 0xF0FC-0xF0FF through to the host bus, so the ports are reachable
 *   there and, being above 0xF000, sit clear of the whole 0x0000-0xEFFF region
 *   the loaded image and its descending stack use. An earlier placement at
 *   0xE000 fell inside that region, so a soft-float program whose stack grew
 *   down through 0xE000 scribbled on the port and corrupted itself.
 *
 *   - An undefined opcode (the core's trap/MID path) is a fatal error, so a
 *     codegen bug surfaces as a failure rather than wrong output.
 *
 * A step budget guards against a runaway program that never reaches IDLE.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define TMS9900_IMPLEMENTATION
#include "tms9900.h"

#define MEM_BYTES     65536
#define PORT_CONOUT   0xF0FC   /* word store: low byte to stdout */
#define PORT_CONIN    0xF0FE   /* word load: next stdin byte, 0xFFFF at EOF */
#define STEP_BUDGET   200000000ULL

struct machine {
    uint8_t  mem[MEM_BYTES];
    int      halted;
    int      bad_opcode;
    uint16_t bad_pc;
    uint16_t bad_op;
};

/* Big-endian word bus. The core masks bit 0 of the address itself. */
static uint16_t
mem_rd(void *user, uint16_t addr)
{
    struct machine *m = user;

    if (addr == PORT_CONIN) {
        int c = getchar();
        return c == EOF ? 0xFFFF : (uint16_t)(c & 0xFF);
    }
    return (uint16_t)((m->mem[addr] << 8) | m->mem[(uint16_t)(addr + 1)]);
}

static void
mem_wr(void *user, uint16_t addr, uint16_t value)
{
    struct machine *m = user;

    if (addr == PORT_CONOUT) {
        putchar(value & 0xFF);
        return;
    }
    m->mem[addr] = (uint8_t)(value >> 8);
    m->mem[(uint16_t)(addr + 1)] = (uint8_t)value;
}

static uint8_t
cru_rd(void *user, uint16_t cru_addr)
{
    (void)user;
    (void)cru_addr;
    return 0;
}

static void
cru_wr(void *user, uint16_t cru_addr, uint8_t bit)
{
    (void)user;
    (void)cru_addr;
    (void)bit;
}

static void
on_trap(void *user, uint16_t pc, uint16_t opcode)
{
    struct machine *m = user;

    m->bad_opcode = 1;
    m->bad_pc = pc;
    m->bad_op = opcode;
    m->halted = 1;
}

static void
on_ext(void *user, int op)
{
    struct machine *m = user;

    if (op == TMS9900_EXT_IDLE)
        m->halted = 1;
}

int
main(int argc, char **argv)
{
    struct machine *m;
    struct tms9900 cpu;
    struct tms9900_hooks hooks;
    FILE *f;
    size_t n;
    uint64_t steps = 0;

    if (argc != 2) {
        fprintf(stderr, "usage: %s image\n", argv[0]);
        return 2;
    }

    f = fopen(argv[1], "rb");
    if (!f) {
        fprintf(stderr, "tms9995: cannot open %s\n", argv[1]);
        return 2;
    }

    m = calloc(1, sizeof *m);
    if (!m) {
        fprintf(stderr, "tms9995: out of memory\n");
        fclose(f);
        return 2;
    }

    n = fread(m->mem, 1, MEM_BYTES, f);
    if (ferror(f)) {
        fprintf(stderr, "tms9995: read error on %s\n", argv[1]);
        fclose(f);
        free(m);
        return 2;
    }
    fclose(f);
    if (n == 0) {
        fprintf(stderr, "tms9995: empty image %s\n", argv[1]);
        free(m);
        return 2;
    }

    memset(&hooks, 0, sizeof hooks);
    hooks.rd = mem_rd;
    hooks.wr = mem_wr;
    hooks.cru_rd = cru_rd;
    hooks.cru_wr = cru_wr;
    hooks.trap = on_trap;
    hooks.ext = on_ext;
    hooks.user = m;

    tms9900_init(&cpu, &hooks);
    tms9900_set_onchip(&cpu, 1);
    tms9900_reset(&cpu);

    while (!m->halted) {
        tms9900_step(&cpu);
        if (++steps >= STEP_BUDGET) {
            fprintf(stderr, "tms9995: step budget exhausted (runaway?)\n");
            free(m);
            return 124;
        }
    }

    if (m->bad_opcode) {
        fprintf(stderr, "tms9995: undefined opcode 0x%04X at pc 0x%04X\n",
                m->bad_op, m->bad_pc);
        free(m);
        return 132;
    }

    int code = tms9900_get_reg(&cpu, 0) & 0xFF;
    fflush(stdout);
    free(m);
    return code;
}
