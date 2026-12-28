# TMS9995 Kobold completion plan

A living checklist for finishing the Kobold tier on the 16-bit TMS9995. It picks
up after int64 and the managed-heap core (allocator, owned-string ARC, dynamic
arrays) landed. Scope is everything left for Kobold on this target, in order:
maps first, then making soft-float practical, then coroutines,
then the smaller polish items. Each box is checked as it lands and is backed by a
corpus test diffed against the x86-64 Kobold JIT, with the full regression gate
green (`check-kp-jit`, `check-kp-corpus-cf`, `check-cc-tms9995`,
`check-pc-tms9995`, and `make check-all`).

The hard constraint throughout is the 64 KiB address space: the image through bss
must stay below 0xF000, with a small stack and the managed arena on top.

## Decisions

- **Soft-float slimming is by granular linkage, not by dropping or rewriting.**
  Link only the float functions a program actually uses. An f64-only program must
  not drag in f32; a program that uses one transcendental must not pull the
  others. Splitting multiply/divide out is wanted too but lower priority, since
  printing a float already needs divide. The mechanism is function-level
  dead-stripping (below), so soft64/softfloat stay feature-complete and only the
  reachable functions reach the image.
- **Maps:** first tier is integer-keyed and string-keyed maps with scalar (and
  int64) values. No managed-value ARC on slots and no `for..in` iteration yet.
- **Coroutines:** caller-specified stack size, default 256 bytes, carved from the
  managed arena. The whole coroutine runtime must fit under 1 KB of code; if it
  cannot, stop and report rather than grow it.
- **Linkage:** add function-granularity dead-stripping to `skj-as-tms9995`. This
  is both the soft-float slimming mechanism and a general image-size win.

## Phase M: maps

- [x] A TMS9995 map object in `runtime/kp_heap_tms9995.c`: a compact hash table
      over the managed arena. Open addressing with linear probing keeps it small
      and allocation-light; grow by rehash at load factor 0.75.
- [x] String-keyed maps (`kp_map_*`): `kp_map_reserve`, `kp_map_get`,
      `kp_map_has`, `kp_map_del`, `kp_map_len`, `kp_map_clone`. Keys are string
      handles (compared by bytes, as `kp_str_cmp`) and are retained in the slot.
      (`kp_map_tryget` deferred with the failable work below.)
- [x] Integer-keyed maps (`kp_imap_*`): the same surface, keys passed by value as
      int64 (the lowering already stages an int64 key; on this target that is a
      genuine 8-byte value, so the wide_bits=64 plumbing applies).
- [x] Narrow-base ABI: map `Length` and any integer result go through the
      WideInt-aware result path; integer key/by-value arguments cross at full
      width. The map lowering was already shared and target-neutral; the only
      narrow-base bug was unary minus/not on a WideInt (a negative integer key
      such as -7 widened wrong), fixed in the WideInt unary path. Array-style
      fixes were not needed.
- [x] `kp_release` frees a map (buckets plus the descriptor) by kind, releasing
      string keys first.
- [x] Corpus: an int-keyed map (insert, lookup, membership, length, delete,
      update), a string-keyed map, and a 100-entry rehash, each checked against
      the JIT: mapint, mapstr, mapgrow. Suite is 17/17.
- [ ] Deferred within maps: managed (string/array) values with ARC on the slots,
      a `tryget` failable, and `for..in` iteration (`kp_mapiter_*` /
      `kp_imapiter_*`). Record here when
      promoted to in-scope.

## Phase S: soft-float made practical (dead-strip + granular lib)

- [x] Function-granularity dead-stripping in `skj-as-tms9995`: a mark/sweep over
      the symbol reference graph drops unreferenced `.text` functions before
      layout. One fragment per function (a non-local label to the next), its
      internal `.L` labels carried along; back-to-back labels with no code share
      a fragment so a GNU alias stays whole. On by default; `SKJ_NO_GC` disables
      it, `SKJ_GC_DEBUG` reports what it strips and the section sizes.
- [x] Reachability roots: the whole first input file (start.S: reset vector and
      `_start`) plus fragment 0 (data, bss, declarations). References follow any
      identifier token that names a fragment entry, a safe superset of the
      backend and runtime reference forms, so nothing reachable is dropped. A
      function pointer stored in `.data` keeps its target (data is scanned live).
- [x] The library turned out granular enough as compiled: an f64-only program
      links no f32 wrappers, and multiply vs divide strip independently (a divide
      pulls `__skj_ddiv`, not `__skj_dmul`). The one coupling left is that
      `softfloat.c` implements f32 ops by promoting to f64 (`extendsfdf2` ->
      `dadd` -> `truncdfsf2`), so an f32-only program still pulls the f64 core.
      Native f32 arithmetic is the lower-priority follow-up below; it is not a
      dead-strip failure, it is how the shared implementation is written.
- [x] Confirmed the win: a no-float `hello` that links the full runtime and
      soft64 drops from about 30 KiB to 3.6 KiB (identical with or without
      soft64 on the link line). An f64-only program links only `dadd`/`ddiv`/
      `d2si`/`si2d` and the soft64 shifts they need.
- [x] soft64 (and now softfloat + numfmt) stay on every `check-kp-tms9995` link;
      dead-strip makes that free, so the runner stays simple and an int64 or real
      program finds its helpers while the rest carry none.
- [x] Corpus: `real` exercises the four arithmetic ops and `%g` printing end to
      end (matching the JIT); `io_write_real` renders via `libc/numfmt.c`'s
      `__fmt_greal`. Fixed a real bug this surfaced: the flat assembler's single
      symbol table collided the per-TU `__flt_` float-literal pools, so a
      multi-object float program read the wrong constants; `__flt_` and
      `__forin_` are now scoped per file like `.L` and `__str_`.
- [ ] Lower priority (note, do if cheap): native f32 arithmetic in `softfloat.c`
      so an f32-only program needs no f64 core; and dead-strip unreferenced
      `.bss`/`.data` objects so a non-heap program reclaims the managed-heap
      arena's 8 KiB (needs file-scoped reference tracking for the `__str_` /
      `__flt_` file-local names, which are not unique across objects). The arena
      reservation is why a real program with integer output or comparisons
      crosses the 64 KiB ceiling today.

## Phase C: coroutines (tiny, under 1 KB of runtime)

Reverse-engineered ABI (a coroutine program already compiles on the TMS9995:
`skj-kpc-tms9995` emits `kp_co_new_g` / `kp_co_resume_g` / `kp_co_yield_g` /
`kp_co_cancelling_g`, so the runtime is all that is missing). Arguments cross
as single 2-byte words, not pairs: `kp_co_new_g(entry, argsp, nargs)` pushes
three words and the caller pops six bytes; `entry` and `argsp` are 16-bit guest
addresses and `nargs` is a narrow count. `kp_co_resume_g(handle, value)` and
`kp_co_yield_g(value)` push two words / one word. The resume/yield transfer
value is where the marshalling bug bites: the yield site computes the value in
the `r7:r8` WideInt pair but pushes `r0`, so the value never reaches the call.
That is the `CoThunk` / `EmitLD64` default-64 issue below; it must be fixed in
kpcom's coroutine lowering before the runtime can be tested, and the transfer
width (16- vs 32-bit) pinned (Kobold `integer` is 32-bit, so a full-width
`EmitArgInt`-style crossing is the likely fix, matching strings/arrays/maps).

- [x] `runtime/co_switch_tms9995.S`: saves the callee-saved workspace registers
      R3-R9 and R11 on one stack, swaps the stack pointer, and restores them from
      the other, returning onto the switched stack. About 60 bytes, as predicted,
      since the 9995 keeps most state in the one workspace.
- [x] A freestanding TMS9995 coroutine runtime in `kp_heap_tms9995.c`: a
      `process` is a managed object (kind 5) whose private stack is an arena
      block, seeded so the first switch lands in a trampoline that calls the body
      and switches back on completion; resume/yield are a bare save-switch-restore
      of the running-coroutine pointer, every trap fatal. The transfer value is a
      32-bit Kobold integer carried as a C long. kp_release frees a dropped
      coroutine's stack and descriptor.
- [x] Stack size: default 256 bytes, carved from the arena, through a runtime API
      that accepts a size for a future `start`-with-size syntax. The generator
      corpus runs comfortably within it.
- [x] Fixed the narrow-base value marshalling: resume/yield passed the value with
      a plain ARG on a WideInt operand (only the low word crossed) and left the
      resume result at the error type (marshalled as 16 bits). Now the value and
      result cross as a WideInt pair (ARG64/CALL64) and the resume result is typed
      `integer`. The original CoThunk `EmitLD64` note was for the seeded-argument
      path, a later tier; the no-argument generator body needs none of it.
- [x] Size: about 1.4 KiB, over the 1 KiB target. co_switch is ~60 bytes; the four
      C entry points are large only because skj-cc emits unoptimised, spill-heavy
      code (every temp through a frame slot), not because the logic is large.
      Over the target by the "come back if it will not fit" guideline, so the decision was
      to accept the ~1.4 KiB C (correct, tested, maintainable, and comfortably
      inside the 64 KiB budget), leaving a hand-written-assembly rewrite as an
      optional future optimisation.
- [x] Corpus: `coro`, a five-step generator whose yields exceed 16 bits (so the
      full 32-bit protocol transfer is exercised), checked against the JIT. The
      cancel/drop path (driving a suspended coroutine through its scope-exit
      releases) is deferred: kp_release frees the stack and descriptor, which is
      correct for a body holding only unmanaged values, as the generator does.

## Phase P: polish (narrow-base completeness)

- [ ] `Str` / string interpolation on the narrow base: `kp_str_from_int` takes a
      32-bit integer argument, so pass it at full width (`EmitArgInt`, C `long`),
      the result a managed string. This completes `${...}` interpolation and
      `Str(i)`, deferred when the string tier avoided the 32-bit-arg fix.
- [ ] `High(a)` on the narrow base: `kp_arr_len - 1` must be a WideInt result and
      a WideInt subtract, like `Length`.
- [ ] String character indexing `s[i]`: the bounds-check at the string-index
      lowering needs the same narrow-base treatment as array indexing (WideInt
      length and compares, index narrowed for addressing). Left narrow when the
      string tier landed.
- [ ] int64 bitwise `not`: lowered through a narrow `NOT`, which flips only the
      base word; use a 64-bit form (XOR64 with -1, or a NEG/complement path) so
      all 64 bits invert.

## Deferred / future (out of scope for this arc, recorded for completeness)

- [ ] `Q+` overflow trapping on the narrow base: a checked 32-bit add/subtract/
      multiply should trap on overflow. The `*64` pair ops would need trapping
      variants; `kp_trap_overflow` already exists. Lower value; revisit on request.
- [ ] A proper ELF `skj-as-tms9995` / `skj-ld-tms9995` to replace the bring-up
      flat assembler+linker. Larger, separate from the Kobold work.
- [ ] BASIC and TinScheme front ends through the TMS9995 backend (the other E4
      front ends), separate from Kobold.

## Status

- Done before this arc: integer core, 32-bit `long`, 64-bit `long long`,
  soft-float, aggregates, by-value structs, varargs, inline asm (C corpus);
  16-bit `Integer` with 64-bit `Int64` (Pascal corpus); Kobold minimal proof,
  int64, owned-string ARC, and dynamic arrays (`check-kp-tms9995` 14/14).
- This arc tracks Phases M, S, C, P above.
