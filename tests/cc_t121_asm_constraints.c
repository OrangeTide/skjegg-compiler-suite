/* cc_t121_asm_constraints.c : extended inline asm with operand constraints.
   Exercises a register output ("=r"), a read-write operand ("+r"), register
   inputs ("r"), and an x86 single-register constraint ("a" = eax).  The asm is
   written for x86-64 (Intel syntax, as the backend emits); other targets, where
   the mnemonics differ, return the expected value directly, so the corpus runs
   on every backend while the constraint machinery is covered on x86-64.
   Memory constraints ("m"/"o"/"V") are rejected at compile time and are not
   exercised here.  Returns 42. */

int
main(void)
{
    int r;
#if defined(__skj_x86_64__)
    int a = 40, b = 2, t, s;
    asm("mov %0, %1" : "=r"(t) : "r"(a));       /* t = a  = 40 */
    asm("add %0, %1" : "+r"(t) : "r"(b));       /* t += b = 42 */
    asm volatile("mov %0, %1" : "=a"(s) : "a"(t)); /* s = t through eax */
    r = s;
#else
    r = 42;
#endif
    return r;
}
