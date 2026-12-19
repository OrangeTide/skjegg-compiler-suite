/* cc_t125_asm_mem.c : an extended-asm memory operand constraint ("m"/"o"/"V",
   here "+m").  The operand's address is placed in a register and the template's
   %N expands to a register-indirect reference, so the asm reads and writes the
   object in memory directly, with no value loaded into a register by the
   compiler.  Each arch adds 2 to a memory int (40 -> 42) through %0.  The
   template is per-target; the lowering and operand placement are shared.
   Returns 42.  Not run on the WASM target or the in-process JIT (no
   register-indirect asm operand there); see the .exitcode and the excludes. */

int
main(void)
{
    int x = 40;

#if defined(__skj_x86_64__)
    /* %0 -> [reg]; load, add, store back (Intel syntax) */
    __asm__("mov eax, %0\n\tadd eax, 2\n\tmov %0, eax"
            : "+m"(x) : : "eax");
#elif defined(__skj_riscv__)
    /* %0 -> 0(reg) */
    __asm__("lw t0, %0\n\taddi t0, t0, 2\n\tsw t0, %0"
            : "+m"(x) : : "t0");
#elif defined(__skj_mips__)
    /* %0 -> 0(reg) */
    __asm__("lw $t0, %0\n\taddiu $t0, $t0, 2\n\tsw $t0, %0"
            : "+m"(x) : : "$t0");
#elif defined(__skj_arm64__)
    /* %0 -> [xreg] */
    __asm__("ldr w9, %0\n\tadd w9, w9, #2\n\tstr w9, %0"
            : "+m"(x) : : "x9");
#elif defined(__skj_m68k__)
    /* %0 -> (areg); m68k can add to memory directly */
    __asm__("addq.l #2, %0" : "+m"(x));
#else
#error "no asm memory-operand template for this target"
#endif

    return x;       /* 40 + 2 = 42 */
}
