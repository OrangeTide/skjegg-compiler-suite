/* cc_t120_naked.c : __attribute__((naked)) emits the function body with no
   compiler prologue, epilogue, or implicit return.  The body is entirely inline
   asm and does its own return, loading the result register for the target ABI
   (d0 on m68k, a0 on RISC-V, $v0 on MIPS, w0 on AArch64, eax on x86-64).  A
   non-naked main calls it the ordinary way.  Excluded on WASM, which has no
   inline asm and no register-level return.  Returns 42. */

__attribute__((naked)) static int
ret42(void)
{
#if defined(__skj_m68k__)
    asm("moveq #42, %d0");
    asm("rts");
#elif defined(__skj_riscv__)
    asm("li a0, 42");
    asm("ret");
#elif defined(__skj_mips__)
    asm("li $2, 42");
    asm("jr $ra");
    asm("nop");
#elif defined(__skj_arm64__)
    asm("mov w0, #42");
    asm("ret");
#elif defined(__skj_x86_64__)
    asm("mov eax, 42");
    asm("ret");
#elif defined(__skj_tms9995__)
    asm("li r1, 42");
    asm("b *r11");
#else
#error "cc_t120_naked: no naked-return asm for this target"
#endif
}

int
main(void)
{
    return ret42();
}
