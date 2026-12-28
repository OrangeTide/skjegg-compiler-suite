/* arm32_mc_text.h : the GAS text sink for the ARM32 selector
   (backend/arm32_mc_text.c).

   Constructs a struct a32_mc that writes ARMv7-A (EABI, hard-float VFP) GAS
   assembly, the form the AOT compiler emits.  The driver (target_emit, defined
   in the same file) creates one, begins each function's label namespace, and
   runs a32_select_func against it.  The ARM32 parallel of
   backend/rv_mc_text.h. */

#ifndef ARM32_MC_TEXT_H
#define ARM32_MC_TEXT_H

#include <stdio.h>

struct a32_mc;

struct a32_mc *a32t_new(FILE *out);
void a32t_free(struct a32_mc *m);
void a32t_begin_func(struct a32_mc *m, int serial);
const char *a32t_errsym(struct a32_mc *m);   /* parity with a byte sink */

#endif /* ARM32_MC_TEXT_H */
