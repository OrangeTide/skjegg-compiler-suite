/* a32_select.h : the shared RISC-V RV32 (ILP32 psABI) instruction selector.

   One selector drives both the AOT text sink (backend/a32_mc_text.c) and the JIT
   byte sink (jit/jit_rv.c) through backend/rv_mc.h.  The caller sets up the sink,
   then calls a32_select_func for each function.  This is the RISC-V parallel of
   backend/x86_select.h and backend/arm64_select.h.

   The RISC-V backend emits one convention (the platform ILP32 psABI; the
   toolkit's old stack convention was retired).  RV32's integer divide does not
   fault on a zero divisor by hardware (it returns -1 / the dividend), so a
   front end that wants a trap passes A32_TRAP_GUARDED and the selector
   synthesises a divisor guard calling kp_trap_div_zero, like arm64/x86.
   A32_TRAP_HARDWARE emits the bare divide (C's undefined behaviour, and
   Excelsior, which checks a fallible divisor in its own lowering). */

#ifndef A32_SELECT_H
#define A32_SELECT_H

#include <stddef.h>

struct a32_mc;
struct ir_func;

enum {
    A32_TRAP_HARDWARE = 0,   /* bare divide, no divisor guard (cc, Excelsior) */
    A32_TRAP_GUARDED = 1,    /* guard the divisor, call kp_trap_div_zero (Kobold) */
};

/* Select machine code for one function, emitting through the sink m.  tp is the
   divide-by-zero trap policy (A32_TRAP_*).  Returns 0 on success; on an
   unsupported opcode fills err and returns -1.  A symbol the sink could not
   resolve is reported by the sink through its own error channel, which the
   caller checks after this returns. */
int a32_select_func(struct a32_mc *m, struct ir_func *fn, int tp,
                   char *err, size_t errlen);

#endif /* A32_SELECT_H */
