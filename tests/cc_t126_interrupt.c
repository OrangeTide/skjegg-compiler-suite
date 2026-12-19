/* cc_t126_interrupt.c : __attribute__((interrupt)) marks an interrupt service
   routine.  The backend saves every caller-saved integer register the
   interrupted context owns (on top of the usual callee-saved frame) and returns
   with the architecture's interrupt-return instruction (IRETQ, MRET, ERET, RTE)
   instead of a normal return.

   The handler cannot be invoked from ordinary user code, so this test only
   checks that an ISR compiles, assembles (the interrupt-return encoding is
   accepted) and links: the ISR's address is stored in a global so it is not
   stripped, and main runs normally.  Correct execution of the ISR needs a
   privileged/bare-metal context that the user-mode test harness does not
   provide.  Not built for the WASM target or the in-process JIT, which have no
   interrupt frame.  Returns 42. */

volatile int ticks;

__attribute__((interrupt))
void
isr(void)
{
    ticks++;
}

/* keep isr in the link (its address escapes to a global) */
void (*const vector)(void) = isr;

int
main(void)
{
    return vector ? 42 : 0;
}
