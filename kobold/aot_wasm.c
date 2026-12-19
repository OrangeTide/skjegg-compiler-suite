/* aot_wasm.c : the start file and link-time runtime surface for skj-kpc-wasm
   output, the WebAssembly twin of aot_rt.c.

   An AOT-compiled Kobold program is a set of guest functions that call the
   Kobold runtime by symbol (the string, array, map, and ARC routines in
   str_core.c / dynarr.c / map.c / rt_wasm.c, and the console I/O in kp_io.c).
   This file supplies the rest the link needs under the names the guest calls:
   the process entry, the traps, the ParamCount/ParamStr surface, and the
   transcendentals.

   WebAssembly needs none of aot_rt.c's native machinery.  There is no separate
   low-memory execution stack to map and no stack-switch trampoline: the guest
   runs on the module's own call stack, so the entry just calls the renamed guest
   entry directly.  The WASI _start skj-ld-wasm synthesizes calls main, runs any
   exit finalizer, and proc_exits main's result. */

#include "obj.h"

#include <stdint.h>
#include <stddef.h>

/* The renamed guest entry (skj-kpc-wasm emits the program's entry under this
   name, as the native AOT path does). */
extern void kp_guest_entry(void);

/* The WASI seam skj-ld-wasm synthesizes. */
extern int write(int fd, const void *buf, int len);
extern void _exit(int code) __attribute__((noreturn));

static void wasm_trap(const char *what)
{
    static const char pfx[] = "skj-kp-wasm: runtime fault: ";
    const char *p;
    int n;

    (void)write(2, pfx, (int)(sizeof pfx - 1));
    for (p = what, n = 0; p[n]; n++)
        ;
    (void)write(2, what, n);
    (void)write(2, "\n", 1);
    _exit(70);
}

/****************************************************************
 * Traps (the guest calls these on a failed runtime check)
 ****************************************************************/

void kp_trap_div_zero(void) { wasm_trap("divide by zero"); }
void kp_trap_overflow(void) { wasm_trap("integer overflow"); }
void kp_trap_index(void)    { wasm_trap("array index out of bounds"); }

void kp_abort(void) { wasm_trap("aborted"); }
void kp_assert(uint32_t cond) { if (!cond) wasm_trap("assertion failed"); }

/****************************************************************
 * ParamCount / ParamStr
 *
 * A WASM module in the playground or under wasmtime carries no Kobold-visible
 * command line in v1, so ParamCount is 0 and ParamStr returns the empty string.
 * The symbols are the ones the guest-name remap (kp_aot.c) routes ParamCount and
 * ParamStr to.
 ****************************************************************/

void kp_io_set_args(int argc, char **argv) { (void)argc; (void)argv; }
int rt_param_count(void) { return 0; }

/* The empty managed string: a static descriptor the guest reads but never frees
   (refcount KP_RC_STATIC).  A 16-byte header {refcount, kind, len, cap} then the
   terminator, laid out as str_core.c expects. */
static const uint32_t kp_empty_str[5] = { KP_RC_STATIC, KP_OBJ_STRING, 0, 0, 0 };
kp_gptr rt_param_str(int32_t i) { (void)i; return (kp_gptr)(uintptr_t)&kp_empty_str; }

/****************************************************************
 * Coroutine teardown
 *
 * kp_handle_sweep finalizes any live handle at exit; on the native targets it
 * lives in co_shim.c.  Coroutines are out of the WASM v1, so there is nothing to
 * sweep.
 ****************************************************************/

void kp_handle_sweep(void) { }

/****************************************************************
 * Transcendentals
 *
 * The WASM libc carries no libm, matching the Pascal WASM tier, which skips its
 * real-number tests.  These keep the archive self-contained and give a clear
 * runtime message for a program that reaches a transcendental, rather than an
 * undefined-symbol link failure.  They are pulled only when referenced.
 ****************************************************************/

double h_sin(double x)    { (void)x; wasm_trap("sin is not supported on the WASM target"); return 0; }
double h_cos(double x)    { (void)x; wasm_trap("cos is not supported on the WASM target"); return 0; }
double h_exp(double x)    { (void)x; wasm_trap("exp is not supported on the WASM target"); return 0; }
double h_ln(double x)     { (void)x; wasm_trap("ln is not supported on the WASM target"); return 0; }
double h_arctan(double x) { (void)x; wasm_trap("arctan is not supported on the WASM target"); return 0; }

/****************************************************************
 * Process entry
 ****************************************************************/

int main(void)
{
    kp_guest_entry();
    kp_handle_sweep();
    return 0;
}
