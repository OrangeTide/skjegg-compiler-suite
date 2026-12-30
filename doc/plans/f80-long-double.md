# 80-bit long double (x87 extended precision)

Status: planned, in progress. This is the durable plan for adding an 80-bit
extended-precision float type to the IR, both value front ends (C and Pascal),
the x86-64 backend (native x87), and every other backend (software emulation).

## Goal and decisions

Add a real 80-bit extended-precision floating type:

- **C**: `long double` becomes a working value type (today `TY_LDOUBLE` is a
  sizeof-only placeholder that `reject_ldouble()` refuses the moment a value
  crosses the ABI or is computed).
- **Pascal**: `extended` becomes the 80-bit type. `real`, `double` and `float`
  stay 64-bit; `single`/`shortreal` stay 32-bit. Only the `extended` alias
  changes meaning.
- **x86-64**: codegen native x87 instructions for long double. This is the
  primary target. 32-bit and 16-bit x86 come later.
- **Every other target** (ColdFire, RISC-V, AArch64, MIPS, WASM, TMS9995):
  software 80-bit float. Results are true 80-bit everywhere, computed by a
  portable soft-float library, not aliased to `double`.

Settled design choices (from the requester):

1. Off-x87 targets get a **software 80-bit float** library, not a double alias.
2. Pascal: **`extended` = 80-bit**, `real`/`double` stay 64-bit.
3. x86-64 x87 values are **memory-resident**: each long double temp lives in a
   stack slot; operands are loaded to the x87 stack, computed, and the result
   stored back (`fld`/`fstp` around each op). This matches the project's
   "SSA within, memory between", no-optimization-passes design and the register
   allocator's existing spill-everything path. A first step toward keeping values
   on the x87 register stack has landed: a single-use result stays on `st(0)`
   instead of being stored and immediately reloaded (option B in
   `f80-x87-stack.md`, a 29% cut in the `tbyte` traffic on `tests/ldouble.c`).
   Reaching across intervening operations remains future work.

## Representation

The value is the x86 80-bit extended format: sign (1) + exponent (15) +
mantissa with explicit integer bit (64) = 80 bits = 10 bytes of payload. The
software library uses the identical bit layout on every target, so a long
double is bit-for-bit the same value everywhere.

Storage / ABI slot size (payload + padding):

- x86-64 and the other LP64 targets: **16 bytes, 16-aligned** (matches the
  x86-64 SysV `long double`).
- 32-bit targets: **12 bytes, 4-aligned** (matches the ia32 `long double`;
  used once x86-32 lands, and adopted by the other 32-bit targets for a
  uniform front-end layout).
- m68k keeps its existing `TY_LDOUBLE` size (12 bytes, see `cc/type.c`); its
  68881 80-in-96 format is out of scope here and stays rejected for now.

`cc/type.c` already sizes `TY_LDOUBLE` at 16 (non-m68k); that stays.

## IR changes (`ir/`)

- New base type `IR_F80` (for slots, globals and the float classifier).
- New width tag `FWIDTH_F80` (a third value alongside the implicit double 0 and
  `FWIDTH_F32`), carried in a float op's `imm` exactly as `FWIDTH_F32` is.
- `ir_op_is_float_def` / `ir_classify_f32` learn F80: an F80 temp is a float
  def but in its own storage class (10/16-byte, never the SSE/xmm class).
- Conversion opcodes to and from F80: `IR_F64TOF80` / `IR_F80TOF64`,
  `IR_F32TOF80` / `IR_F80TOF32` (mirroring `IR_F32TOF64` / `IR_F64TOF32`).
  `IR_ITOF` / `IR_FTOI` carry `imm = FWIDTH_F80` for the i<->f80 paths.
- New `ir_func` field `nldspills` (10/16-byte extended spill slots), the F80
  analog of `nfspills`, following the `ni64_64spills` precedent.
- Arithmetic reuses the existing float opcodes tagged `FWIDTH_F80`:
  `IR_FADD/FSUB/FMUL/FDIV/FNEG/FABS`, `IR_FCMPEQ/FCMPLT/FCMPLE`, the F-loads /
  F-stores / F-slots (`IR_FLD/FSD/FLDL/FSTL`), `IR_FARG`, `IR_FRETV`,
  `IR_FCALL`. The front ends stay uniform; only backends diverge.

The front ends emit one uniform IR for long double regardless of target. The
hardware/software split is made **in the backend**, so no target knowledge
leaks into the front ends.

## Software float library (`runtime/f80.c`)

A portable, host-and-target C implementation operating on the 10-byte payload.
Dual use, exactly like `cc`'s existing `double_to_half`:

- **Target runtime**: linked into programs built for soft targets, like
  `half.o` / `soft64.o` / `va.o` (wired through the test runner's `HALF=` env
  and the `LIBC_ENV_*` lists; see the `libc_source_lists` convention).
- **Host (compiler)**: linked into `skj-cc` / `skj-pc` to bake long double
  literals and global initializers into their 80-bit byte image.

Entry points (pointer-ABI; see "soft lowering" for why pointers):

```
void    __skj_f80_add(f80 *out, const f80 *a, const f80 *b);   /* sub mul div */
void    __skj_f80_neg(f80 *out, const f80 *a);                 /* abs */
int     __skj_f80_cmp(const f80 *a, const f80 *b);   /* -1/0/1, 2 = unordered */
void    __skj_i32_to_f80(f80 *out, int32_t);         /* u32 i64 u64 variants */
int32_t __skj_f80_to_i32(const f80 *a);              /* u32 i64 u64 variants */
void    __skj_f64_to_f80(f80 *out, double);          /* f32 variant */
double  __skj_f80_to_f64(const f80 *a);              /* f32 variant */
```

Plus two host-only helpers the compilers call directly (not through the IR):
`skj_f80_from_double(f80 *out, double)` to bake a literal, and (best effort,
later) a decimal-string parser for full literal precision. Correctness target:
IEEE round-to-nearest-ties-to-even, with normal / subnormal / inf / NaN
handled; trap/exception flags and the directed rounding modes are out of scope.

Unit-tested host-side on its own, like `test-gc` (a new `make test-f80`), and
checked against the host's native `long double` where that is 80-bit (x86
hosts) as an oracle. This library is the foundation everything else depends on,
so it is built and tested first.

## x86-64 native x87 backend

Two parts, both required for an end-to-end `make check-cc-x86-64` long double:

### Assembler: x87 in `skj-as-x86-64`

The default x86-64 assembler (`build/skj-as-x86-64`) does not encode x87 today
(`as/INSTRUCTIONS-x86-64.md` lists it unsupported). Add:

- `as/x86_64_parse.c`: a `tword` size keyword (10 bytes) and `st` / `st(0..7)`
  register operands.
- `as/x86_64_encode.c`: the x87 opcodes the backend emits:
  `fld`/`fstp` with a `tword` memory operand (D9 /0, DB /7), `fild`/`fistp`
  (DB/DF), `faddp`/`fsubrp`/`fmulp`/`fdivrp st(1),st` (DE), `fchs`/`fabs`
  (D9 E0 / D9 E1), `fucomip`/`fcomip st(i)` (DF/DB), `fld`/`fstp st(i)`,
  `fxch`, `fldz`/`fld1`. x87 encoding is mostly a single opcode byte plus a
  modrm for the memory forms, or a fixed two-byte form for the register forms.
- Document the new mnemonics in `INSTRUCTIONS-x86-64.md`; add an assembler
  round-trip test alongside the existing x86 asm tests.

### Emitter: `backend/x86_emit.c` (X86_BITS == 64 only)

- Classify F80 temps into a spill-only class (the allocator's `num_regs == 0`
  path already assigns every such temp a 16-byte slot); count them into
  `nldspills` and lay the slots into the frame.
- Each F80 op is memory-form x87: `fld tword [slot_a]` (and `[slot_b]`),
  the arithmetic (`faddp` etc.), `fstp tword [slot_dst]`. Compare via
  `fld`/`fld`/`fucomip`/`fstp` into the integer flag machinery.
- Conversions: `fild`/`fistp` for i<->f80; `fld`/`fstp` through a temp with the
  control word, or `fld`/`fstp` of the narrower size, for f32/f64<->f80.
- SysV AMD64 ABI for `long double` (X87 class): arguments passed in memory on
  the stack (16-aligned), return value in `st0`. Wire `IR_FARG`/`IR_FRETV`/
  `IR_FCALL` with `FWIDTH_F80` to that convention.

The 32-bit x86 path (`X86_BITS == 32`) keeps rejecting F80 for now (future
work); the shared backend `#if`-guards the x87 to the 64-bit build.

## Software lowering for the other backends

To avoid writing per-backend F80 arithmetic and a bespoke by-value ABI in each
of ~six emitters, lower F80 to helper calls **once**, as a shared IR pass run
before register allocation on every soft target:

- `ir_soften_f80(struct ir_func *fn)` in a new `ir/soften_f80.c`, called from
  each soft backend's driver (not x86-64's) between lowering and `regalloc`.
- It rewrites every `FWIDTH_F80` float op into an ordinary pointer-ABI call:
  because F80 values are memory-resident, each already has a slot/address, so
  the helper takes `(out_ptr, a_ptr, b_ptr)`. That is three ordinary pointer
  arguments and a `void`/`int`/`double` return, which every backend already
  handles with no new ABI code. After the pass there are **no F80 temps left**,
  so those backends' register allocators never see F80.
- Globals and literals: baked to the 80-bit byte image via `skj_f80_from_double`
  (host side), emitted through the existing `ir_init` chunked byte-image
  mechanism (an 8-byte chunk + a 2-byte chunk, padded to the slot size).
- Cross-build `runtime/f80.c` per soft target and add it to the `HALF=` /
  `LIBC_ENV_*` lists and the relevant freestanding archives.

x86-64 does **not** run this pass; it keeps the F80 ops and emits x87.

## Front ends

### C (`cc/`)

Replace the `reject_ldouble()` choke points (they are already the single source
of truth for "uses long double") with real lowering:

- `type_to_ir(TY_LDOUBLE)` returns `IR_F80` instead of calling `hit_ldouble`.
- `fwidth(TY_LDOUBLE)` returns `FWIDTH_F80`; `is_float_type` / `is_double_type`
  / the float-class helpers learn F80.
- Loads, stores, casts, the usual arithmetic conversions, parameters, returns,
  arguments, locals, globals and literals handle F80 like float/double but at
  the new width, routing conversions through the new F80 conversion opcodes.
- Literals: fold a `long double` constant to its 80-bit image with
  `skj_f80_from_double` and emit it as an `IR_F80` rodata global, mirroring the
  existing `_Float16` literal path (`double_to_half`).
- Keep `hit_ldouble`/`reject_ldouble` only for the still-unsupported targets
  (m68k, x86-32) so those keep their clear diagnostic; drop the longjmp-drop of
  inlines on targets where F80 now works.

### Pascal (`pascal/`)

- `float_fw_of_name`: `extended` returns the new `FWIDTH_F80` instead of 0
  (double). `real`/`double`/`float` stay 0; `single`/`shortreal` stay
  `FWIDTH_F32`.
- The per-temp float kind (`temp_fkind`) gains an F80 kind; `mark_float`,
  `to_float`, `float_fw`, the slot/global sizing (`extended` is 16/12, not 8)
  and the argument/return width tags follow.

## Docs and tests

- `doc/languages/c.md`: long double now supported, with the per-target precision
  note (native x87 on x86-64, software 80-bit elsewhere).
- `doc/languages/pascal.md`: `extended` is 80-bit; `real`/`double` are 64-bit.
- `as/INSTRUCTIONS-x86-64.md`: the new x87 mnemonics.
- `CHANGELOG.md` `## Unreleased`: the user-visible additions.
- Tests: new `cc_t*` long double cases (arithmetic, conversions, args/returns,
  globals, printf of a long double); a Pascal `extended` test; the f80 host unit
  test; run across `check-cc`, `check-cc-x86-64`, `check-cc-rv`, `check-cc-arm64`.
- Memory: record the design once it lands.

## Phasing (dependency order)

0. IR scaffolding: `IR_F80`, `FWIDTH_F80`, conversion opcodes, classifiers,
   `nldspills`, slot/global sizing. No behavior change yet.
1. `runtime/f80.c` + `skj_f80_from_double` + `make test-f80`. Build and verify
   the soft-float library in isolation first; everything depends on it.
2. cc front end: real F80 lowering, uniform IR, literals and globals.
3. x86-64 native x87: assembler encoding, then backend emit and SysV ABI.
   Delivers the primary ask (`make check-cc-x86-64`).
4. `ir_soften_f80` pass + wire the soft backends + cross-build `f80.c` per
   target + extend the test runners. Delivers best-effort everywhere.
5. Pascal front end: `extended` = 80-bit.
6. Docs, CHANGELOG, cross-target tests, memory.

Each phase is committed on its own (per the commit-after-each-change
convention), building green at every step.

## Phase 7: value arguments, soft-target returns, and printf %Lf

The initial landing (phases 0-6) left three gaps: a `long double` could not be
passed by value, could only be returned on x86-64 (native st0), and `%Lf` was
unimplemented. Phase 7 closes them. Status: done, for both C and Pascal, on
every f80 target.

### ABI model at the boundary

A `long double` value is 16 bytes. Rather than wire a distinct 16-byte
value-argument convention into every backend, the boundary reuses machinery
every backend already has:

- **Arguments (all f80 targets, native and soft):** passed by a pointer to a
  caller-materialized 16-byte copy. The caller stores the value into a hidden
  local slot and passes that slot's address as an ordinary pointer argument; the
  callee copies the 16 bytes into its own local on entry. This is the same
  "pointer to a caller copy" path the register-ABI targets already use for a
  large by-value struct parameter (`mem_ptr`), here forced on for `long double`
  on every target. No backend argument-marshaller changes, and `va_arg(long
  double)` needs no runtime change: the variadic value is just a pointer in the
  ordinary integer sequence, fetched with the existing gp path and then
  dereferenced with an f80 load.
- **Returns on x86-64 (native):** unchanged, returned on the x87 stack in st0
  (`CC_F80_RET`).
- **Returns on the soft targets:** through the hidden result pointer, exactly
  like a memory-class struct return (`ret_uses_hidden_ptr`). The caller allocates
  a 16-byte result slot, passes its address as the leading argument, and reads
  the result back with an f80 load; the callee stores the value through the
  pointer and returns it. The `ir_soften_f80` pass never sees an f80 argument or
  return: the front end has already reduced both to pointer moves plus the
  existing f80 value loads/stores it already rewrites.

This is self-consistent (skjegg compiles both sides of every f80-by-value
boundary; the only external f80 code, `runtime/f80.c`, is pointer-only), so the
non-SysV argument convention on x86-64 is immaterial.

### Front-end changes (`cc/`)

- `reject_ldouble_arg` / `reject_ldouble_ret` are relaxed to fire only on a
  target without f80 at all (`!CC_HAS_F80`, i.e. m68k), which keeps the clear
  "use double" diagnostic there.
- A `long double` argument is materialized into a 16-byte slot and passed as a
  pointer; a `long double` parameter is received through `mem_ptr` on every
  target and copied into its local.
- A `long double` return uses st0 where `CC_F80_RET`, else the hidden result
  pointer.
- `va_arg(ap, long double)` fetches a pointer from the ordinary integer sequence
  and loads the f80 value from it.
- `cc/main.c` predefines `__skj_f80__` (and `__skj_f80_native__` on x86-64) so
  the libc can gate its `%Lf` formatter.

### Pascal (`pascal/`)

`extended` value and `const` parameters and `extended` function results are
enabled on the f80 targets with the same model (pointer-to-copy argument, st0 or
hidden-pointer result), replacing the two `die()`s that refused them. The
software-return path (every target but x86-64, where the result rides st0) is
exercised by the AArch64 host lane of `tests/pascal_t263_extended_params_real.pas`.

### libc `%Lf`

`libc/printf.c` learns the `L` length modifier and formats `long double` with the
f80 build, mirroring the existing double formatter in `long double` arithmetic
(so the extended range and precision carry through). Gated on `__skj_f80__`;
targets without f80 cannot produce a `long double` to print.
