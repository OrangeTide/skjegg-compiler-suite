/* cc_t127_interrupt_param.c : an __attribute__((interrupt)) handler must take
   no parameters.  GCC passes an implicit interrupt-frame pointer (and an error
   code for some vectors), which this compiler does not model, so a declared
   parameter would read a register the hardware did not set.  The compiler
   rejects it instead of miscompiling.  This is a .experror test: it must fail
   to compile. */

__attribute__((interrupt))
void
isr(void *frame)
{
    (void)frame;
}
