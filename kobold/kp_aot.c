/* kp_aot.c : the Kobold ahead-of-time emit pipeline (see kp_aot.h).

   Everything between a parsed module and the assembly text lives here, so
   skj-kp and the single-step skj-kpc share one copy.  The emitted object calls
   the Kobold runtime by symbol (io_write_str, kp_str_concat, and so on), which
   the final link resolves against the runtime library plus a small C start file
   (kobold/aot_crt.c): that file owns the process entry, sets up the low-memory
   guest heap and stack, and calls the guest program through kp_call_guest.  So
   the program's own entry is renamed here to a fixed symbol the start file
   calls, leaving `main` to the C runtime. */

#include "kp_aot.h"
#include "ir.h"

#include <string.h>

/* The symbol the C start file (aot_crt.c) calls to enter the guest program. */
#define KP_GUEST_ENTRY "kp_guest_entry"

/* The JIT binds a few guest-facing runtime names to differently named host
   implementations (kp_install_runtime does the remapping in its table).  AOT
   resolves calls by linker symbol instead, so the same map is applied here to the
   call targets; this table mirrors that one.  What needs remapping:

     - The coroutine operators: the guest calls kp_co_new and friends, whose real
       implementations are the vm-less shims kp_co_new_g (co.c owns the bare names
       with a different, vm-taking signature).
     - ParamCount / ParamStr / heapLive, which the runtime provides under C names.
     - The transcendentals (kp_sin and friends), which wrap the C library.
     - On rv32 only: the real-valued I/O and Val, which cross the call in an integer
       register pair (the soft-float ilp32 ABI the backend emits) and so go through
       the bits bridge in kp_host.c; and the stack-ABI 64-bit multiply and shifts
       (the backend's rv lowering), which carry skj_jit_* names so they do not
       collide with the runtime's own register-ABI libgcc helpers.  The __divdi3
       family uses the register ABI on both sides, so it resolves to libgcc with no
       remap.

   Every other runtime name the guest emits is provided under that exact name by
   the AOT runtime, so it is absent here and resolves directly at link. */
static const char *
remap_sym(const char *s)
{
    static const struct { const char *from, *to; } tab[] = {
        { "kp_co_new",        "kp_co_new_g" },
        { "kp_co_resume",     "kp_co_resume_g" },
        { "kp_co_yield",      "kp_co_yield_g" },
        { "kp_co_self",       "kp_co_self_g" },
        { "kp_co_cancelling", "kp_co_cancelling_g" },

        { "ParamCount",       "rt_param_count" },
        { "ParamStr",         "rt_param_str" },
        { "heapLive",         "kp_gheap_live" },

#if defined(KP_AOT_RV)
        /* rv32: the real ABI crosses the call as integer-register bits, so the
           guest's real I/O, Val, and transcendentals go through the bits bridge. */
        { "io_write_real",    "brv_write_real" },
        { "io_read_real",     "brv_read_real" },
        { "kp_str_val_real",  "brv_val_real" },
        { "kp_str_from_real", "brv_str_from_real" },
        { "kp_sin",           "brv_sin" },
        { "kp_cos",           "brv_cos" },
        { "kp_exp",           "brv_exp" },
        { "kp_ln",            "brv_ln" },
        { "kp_arctan",        "brv_arctan" },
        /* The stack-ABI 64-bit multiply and shift helpers the backend emits are not
           call-instruction symbols (the rv selector writes the names directly), so
           they cannot be remapped here; libkpaot-rv.a aliases those names to its
           skj_jit_* routines at link instead (kobold/rv_i64_aot_alias.S). */
#else
        /* Other targets pass a real in the native float register, matching the
           runtime directly; only the transcendental names need the C-symbol remap. */
        { "kp_sin",           "h_sin" },
        { "kp_cos",           "h_cos" },
        { "kp_exp",           "h_exp" },
        { "kp_ln",            "h_ln" },
        { "kp_arctan",        "h_arctan" },
#endif
    };
    size_t i;

    for (i = 0; i < sizeof tab / sizeof tab[0]; i++)
        if (strcmp(s, tab[i].from) == 0)
            return tab[i].to;
    return NULL;
}

/* Is `sym` an imported function or helper the module declares `-> void`?  The KPM
   text records a call target's signature on its `.import` line, not on the CALL
   instruction, so a direct call to a void import carries no void-ness of its own.
   The WASM backend needs it: a call it believes returns a value, linked against a
   void runtime definition across the object boundary, leaves an empty-stack drop
   and fails validation.  kp_aot_emit reconstructs the flag here from the import
   table.  The native backends ignore call_void, so this is correct everywhere; a
   call to a defined void function needs no flag, since the WASM backend reads that
   function's own computed result type at the call site. */
static int
import_is_void(const struct kpm_module *m, const char *sym)
{
    int i;

    if (!sym)
        return 0;
    for (i = 0; i < m->nimports; i++) {
        const struct kp_import *imp = &m->imports[i];
        if ((imp->kind == KP_IMPORT_FUNC || imp->kind == KP_IMPORT_HELPER)
            && imp->name && strcmp(imp->name, sym) == 0)
            return imp->ret_cls && strcmp(imp->ret_cls, "void") == 0;
    }
    return 0;
}

#if defined(CC_WASM)
/* Coroutines (start / bind / yield) are out of the WASM v1: a context switch
   needs the WasmFX stack-switching proposal (the planned follow-on), which the
   runtime does not yet carry.  A coroutine lowers to a kp_co_* call, so refuse
   the module with a clear message when one appears, rather than letting the link
   fail later on an undefined kp_co_new_g.  Mirrors how a native-backed unit is
   refused under the JIT.  Returns 1 if a coroutine op was found. */
static int
wasm_uses_coroutine(struct kpm_module *m)
{
    static const char *const co[] = {
        "kp_co_new", "kp_co_resume", "kp_co_yield", "kp_co_self", "kp_co_cancelling",
    };
    struct ir_func *fn;

    for (fn = m->prog.funcs; fn; fn = fn->next) {
        struct ir_insn *in;
        for (in = fn->head; in; in = in->next) {
            size_t i;
            if (!in->sym)
                continue;
            for (i = 0; i < sizeof co / sizeof co[0]; i++)
                if (strcmp(in->sym, co[i]) == 0)
                    return 1;
        }
    }
    return 0;
}
#endif

int
kp_aot_emit(struct kpm_module *m, FILE *out)
{
    struct ir_func *fn;

#if defined(CC_WASM)
    if (wasm_uses_coroutine(m)) {
        fprintf(stderr, "skj-kpc-wasm: coroutines (start/bind/yield) are not "
                        "supported on the WASM target yet\n");
        return 1;
    }
#endif

    /* Rename the program's entry so the C start file keeps the process `main`.
       A module without an explicit `.entry` runs its `main`, the same fallback the
       JIT driver uses. */
    {
        const char *entry = m->entry ? m->entry : "main";
        for (fn = m->prog.funcs; fn; fn = fn->next)
            if (fn->name && strcmp(fn->name, entry) == 0) {
                fn->name = KP_GUEST_ENTRY;
                fn->is_local = 0;   /* must be global for the start file to call it */
                break;
            }
    }

    /* Give every exported routine or global external linkage so the system linker
       resolves a cross-unit reference to it.  The module lists its exports by name;
       the function and global definitions themselves are emitted local by default
       (the JIT's loader resolves cross-module names through its own export table, not
       ELF visibility).  A private symbol a unit does not export stays local, so two
       units' same-named private globals do not collide at link. */
    {
        int e;
        for (e = 0; e < m->nexports; e++) {
            struct ir_global *g;
            for (fn = m->prog.funcs; fn; fn = fn->next)
                if (fn->name && strcmp(fn->name, m->exports[e]) == 0)
                    fn->is_local = 0;
            for (g = m->prog.globals; g; g = g->next)
                if (g->name && strcmp(g->name, m->exports[e]) == 0)
                    g->is_local = 0;
        }
    }

    /* Mark a direct call to a void import (before any remap, since the import
       table keys on the guest-emitted name), then apply the guest-name ->
       runtime-symbol remapping to every call target. */
    for (fn = m->prog.funcs; fn; fn = fn->next) {
        struct ir_insn *in;
        for (in = fn->head; in; in = in->next) {
            if ((in->op == IR_CALL || in->op == IR_CALLI)
                && import_is_void(m, in->sym))
                in->call_void = 1;
            if (in->sym) {
                const char *to = remap_sym(in->sym);
                if (to)
                    in->sym = (char *)to;
            }
        }
    }

    for (fn = m->prog.funcs; fn; fn = fn->next)
        regalloc(fn);

    /* Kobold traps on integer overflow, so the AOT compiles the checked arithmetic
       ops to the trap helper, as its JIT does, rather than letting them wrap under
       the hardware policy the C compiler shares.  rv always guards and ignores this;
       x86-64 and arm64 read it. */
    target_aot_trap_guarded = 1;
    target_emit(out, &m->prog);
    return 0;
}
