/* cwasm.h : compact WASM 1.0 interpreter - public API */
/*
 * MIT No Attribution
 *
 * Copyright 2026 Jon Mayo <jon@rm-f.net>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this
 * software and associated documentation files (the "Software"), to deal in the Software
 * without restriction, including without limitation the rights to use, copy, modify,
 * merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
 * INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A
 * PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
 * HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
 * OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
*/
#ifndef CWASM_H_
#define CWASM_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/****************************************************************
 * Types
 ****************************************************************/

/** One WASM value. The union members alias, so only the member matching
 * the static type of the value is meaningful; the upper bits of a 32-bit
 * value are not cleared.
 */
typedef union cwasm_val {
	int32_t i32;
	uint32_t u32;
	int64_t i64;
	uint64_t u64;
	float f32;
	double f64;
} cwasm_val;

/* WASM value type encodings, as they appear in the binary format. */
enum cwasm_type {
	CWASM_VOID = 0x40,
	CWASM_F64 = 0x7c,
	CWASM_F32 = 0x7d,
	CWASM_I64 = 0x7e,
	CWASM_I32 = 0x7f,
};

/* All interpreter state lives in this struct: the library keeps no
 * globals, so independent instances may be used from separate threads.
 * A single instance is not internally locked.
 */
struct cwasm;

/** A host function, callable from WASM as an import.
 *
 * args points at the arguments on the interpreter's value stack and is
 * valid only for the duration of the call. A single result, if the
 * import's signature declares one, is stored through ret.
 *
 * Return CWASM_OK, or a negative status to trap out of the call. A host
 * function must not call back into the same instance: one instance has
 * one value stack, and cwasm_call() resets it.
 */
typedef int (*cwasm_hostfn)(struct cwasm *vm, const cwasm_val *args,
                            cwasm_val *ret, void *udata);

/* Status codes. All failures are negative so that OK is the only
 * non-error value; cwasm_errstr() renders any of them as text.
 */
enum cwasm_status {
	CWASM_OK = 0,
	CWASM_EMAGIC = -1,	/* not a WASM module */
	CWASM_EVERSION = -2,	/* unsupported binary version */
	CWASM_ETRUNC = -3,	/* binary ends mid-structure */
	CWASM_EFORMAT = -4,	/* malformed section or encoding */
	CWASM_ENOMEM = -5,	/* host allocation failed */
	CWASM_ELIMIT = -6,	/* exceeds a compile-time limit */
	CWASM_EIMPORT = -7,	/* import not bound to a host function */
	CWASM_EEXPORT = -8,	/* no such export */
	CWASM_EARGS = -9,	/* wrong argument count for the callee */
	CWASM_EUNSUP = -10,	/* valid post-MVP feature, not implemented */
	CWASM_TRAP = -11,	/* unreachable executed */
	CWASM_TRAP_DIV0 = -12,	/* integer divide by zero */
	CWASM_TRAP_OVER = -13,	/* integer overflow */
	CWASM_TRAP_CONV = -14,	/* float conversion out of range */
	CWASM_TRAP_MEM = -15,	/* memory access out of bounds */
	CWASM_TRAP_TABLE = -16,	/* table index out of bounds */
	CWASM_TRAP_SIG = -17,	/* call_indirect signature mismatch */
	CWASM_TRAP_DEPTH = -18,	/* value or call stack exhausted */
	CWASM_EINVALID = -19,	/* module is well formed but ill typed */
	CWASM_EXIT = -20,	/* proc_exit was called; see cwasm_exit_code() */
};

/****************************************************************
 * Module lifecycle
 ****************************************************************/

/** Parse and instantiate a module.
 *
 * bytes must remain valid and unmodified for the lifetime of the
 * returned instance: types, names, code and data segments are read in
 * place rather than copied. On failure NULL is returned and, if err is
 * non-NULL, the reason is stored there.
 *
 * The module is validated as it is decoded: every function body is type
 * checked, and every index, alignment and limit is checked against what
 * the module declares. A module that loads cannot underflow or overrun
 * the interpreter's stacks, so an ill-formed or hostile module is
 * rejected with CWASM_EINVALID rather than misexecuted.
 *
 * Imports are left unbound; call cwasm_bind() (or cwasm_wasi_bind())
 * before cwasm_start() or cwasm_call().
 */
struct cwasm *cwasm_load(const void *bytes, size_t len, int *err);

/** Release an instance and everything it allocated. */
void cwasm_free(struct cwasm *vm);

/** Bind an imported function to a host implementation.
 *
 * Returns CWASM_OK if the module imports module.name, CWASM_EIMPORT if
 * it does not. Binding an import the module does not use is harmless.
 */
int cwasm_bind(struct cwasm *vm, const char *module, const char *name,
               cwasm_hostfn fn, void *udata);

/** Run the module's start function, if the start section declares one. */
int cwasm_start(struct cwasm *vm);

/** Call an exported function by name.
 *
 * nargs must match the export's parameter count. The result, if the
 * signature declares one, is stored through ret when ret is non-NULL.
 */
int cwasm_call(struct cwasm *vm, const char *name, const cwasm_val *args,
               int nargs, cwasm_val *ret);

/** Look up the signature of an exported function.
 *
 * Writes the parameter types followed by the result types into types[],
 * storing the count of each through nparams and nresults. Fails with
 * CWASM_ELIMIT if the signature does not fit in maxtypes entries.
 */
int cwasm_signature(struct cwasm *vm, const char *name, uint8_t *types,
                    int maxtypes, int *nparams, int *nresults);

/****************************************************************
 * Host access to instance state
 ****************************************************************/

/** The instance's linear memory, or NULL if it declares none.
 *
 * The size in bytes is stored through size when size is non-NULL. The
 * pointer is invalidated by memory.grow, so host functions must fetch it
 * again after any call back into WASM.
 */
uint8_t *cwasm_memory(struct cwasm *vm, size_t *size);

/** Bounds-checked pointer to len bytes of linear memory at addr.
 *
 * Returns NULL if the range falls outside memory. This is the safe way
 * for a host function to read or write a WASM pointer argument.
 */
void *cwasm_addr(struct cwasm *vm, uint32_t addr, uint32_t len);

/** The status passed to proc_exit, or 0 if the module never called it. */
int cwasm_exit_code(struct cwasm *vm);

/** A short description of a status code. Never NULL. */
const char *cwasm_errstr(int err);

/****************************************************************
 * WASI preview 1
 ****************************************************************/

/** Bind the supported WASI preview 1 imports.
 *
 * argv is exposed to the module as its command line and must remain
 * valid while the module runs; envp is a NULL-terminated environment in
 * "NAME=value" form, or NULL to expose none. Imports from a WASI module
 * name that cwasm does not implement are bound to a stub reporting
 * ENOSYS, so that loading an unsupported module still succeeds.
 */
int cwasm_wasi_bind(struct cwasm *vm, int argc, char **argv, char **envp);

#ifdef __cplusplus
}
#endif

#endif /* CWASM_H_ */
