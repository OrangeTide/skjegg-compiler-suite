# Research: keeping long double values on the x87 register stack

This note researches the "future" item flagged in `f80-long-double.md` item 3:
moving the x86-64 `long double` path off its memory-resident model and onto the
x87 register stack. It states the problem, measures the current cost, explains
why the x87 stack resists an ordinary register allocator, surveys how GCC and
LLVM solve it, and lays out the options for skjegg with a recommendation. It
does not implement anything.

## The current model

On x86-64, `long double` (`IR_F80`) is native x87, but every f80 temp lives in a
16-byte stack slot. The instruction selector (`backend/x86_select.c`) emits each
f80 operation as a self-contained load, compute, store: push the operands from
their slots onto the x87 stack with `fld tbyte`, run the `p`-form arithmetic that
pops its inputs and pushes the result, then `fstp tbyte` the result back to the
destination slot. A value never stays on the stack from one IR instruction to
the next. The `IR_FLDL` / `IR_FSTL` local-to-temp copies are themselves emitted
as an `fld` / `fstp` pair, so a slot store is routinely followed by an immediate
reload of the same slot.

The design is deliberate. It matches the IR's "SSA within, memory between" rule
and the no-optimization-passes philosophy: with each op standing alone, the
selector needs no model of the stack's contents and no allocator ever sees an
f80 temp. The `ir_soften_f80` pass that other targets use does not run here,
because x87 is native; the memory traffic is the whole cost.

## The cost, measured

Compiling `tests/ldouble.c` with `skj-cc-x86-64`:

| quantity | count |
|----------|-------|
| `fld tbyte` (loads)  | 189 |
| `fstp tbyte` (stores) | 144 |
| f80 arithmetic (`faddp`/`fsubp`/`fmulp`/`fdivp`) | 25 |
| total x87 `tbyte` memory ops | 333 |
| `fstp [X]` immediately followed by `fld [X]` (same slot) | 61 |

That is roughly thirteen `tbyte` memory operations for every real arithmetic
operation. A representative stretch:

```
    fld  tbyte ptr [rbp-72]     ; FLDL: local -> stack
    fstp tbyte ptr [rbp-104]    ;       stack -> temp slot
    fld  tbyte ptr [rbp-88]
    fstp tbyte ptr [rbp-120]
    fld  tbyte ptr [rbp-104]    ; reload the temp just stored
    fld  tbyte ptr [rbp-120]    ; reload the other temp
    faddp st(1), st             ; the one real instruction
    fstp tbyte ptr [rbp-136]    ; store the result
    fld  tbyte ptr [rbp-136]    ; reload it again
```

Each `tbyte` access moves 10 bytes through the data cache. The arithmetic itself
is not the bottleneck; the staging is.

A caveat on priorities: `long double` exists here for extended precision, not for
hot loops. The traffic is real, but it sits on a path that is rarely the inner
loop of anything. The measurement argues the win is large in relative terms; it
does not argue the work is urgent.

## Why the x87 stack is hard to allocate

The 387 register file is not flat. The eight physical registers are addressed
only by their depth below the current top, `st(0)` through `st(7)`. A push
(`fld`) shifts every live value down by one name; a pop (an arithmetic `p`-form,
or `fstp`) shifts them up. To use a value that is not already at the top or at a
fixed offset, code must first bring it to the top with `fxch`. So a register's
"name" depends on the dynamic stack depth at that point, which depends on the
path taken to reach it.

skjegg's shared allocator is Poletto-Sarkar linear scan over the single
`[first_def, last_use]` intervals that `ir/liveness.c` computes. It assigns each
temp a position-independent register for its whole interval. That model cannot
describe an x87 register, whose name changes with every intervening push or pop.
This is exactly why the SSE float temps (`xmm`) go through linear scan and the
f80 temps are excluded from the pool: linear scan and a stack are a type
mismatch. Plugging f80 into the existing allocator is not an option without a
second step that translates flat assignments into stack positions.

## How GCC and LLVM solve it

Both compilers decline to allocate directly onto the stack. They generate code
against a flat, eight-register model and then run a dedicated late pass that
"stackifies" it: it walks each block tracking the modeled stack contents,
rewrites each flat register reference into the `st(i)` that currently holds it,
and inserts `fxch` to bring an operand to the top when it is not already there.
The hard part is the block boundaries: the pass must reconcile the stack layout
each predecessor leaves with the layout each successor expects, and pop any
value that is live-in to a block but unused on that path.

- GCC does this in `reg-stack.c` (now `reg-stack.cc`). Virtual and hard register
  numbers overlap until the pass runs; afterward a hard register number is the
  distance from the top of stack. The GCC internals manual scopes the pass
  explicitly to "the floating point registers of the Intel 80387 coprocessor."
  ([GCC internals: Passes](https://gcc.gnu.org/onlinedocs/gcc-3.4.6/gccint/Passes.html),
  [reg-stack.cc source](https://codebrowser.dev/gcc/gcc/reg-stack.cc.html))
- LLVM does this in `X86FloatingPoint.cpp`, a machine-function pass that runs
  after register allocation. It tracks the stack per block, sets the entry
  layout from the block's live-in list, frees killed slots, and counts the
  `fxch` instructions it inserts as a statistic. Getting the block-entry layout
  right is still being refined.
  ([X86FloatingPoint.cpp source](https://llvm.org/doxygen/X86FloatingPoint_8cpp_source.html),
  [block live-in handling PR](https://github.com/llvm/llvm-project/pull/256527))

The lesson for skjegg is structural: stack residency is not a change to the
allocator, it is a separate translation step that sits between flat code and the
stack ISA. Any version skjegg adopts, however small, is a scaled-down instance of
that same idea.

## Options for skjegg

### A. A full stackifier pass

Give f80 temps a pool of eight flat "registers" in the shared linear scan, spill
the ninth-and-beyond live value to memory, then add a stackifier that converts
flat references to `st(i)`, inserts `fxch`, and reconciles stack state across
block edges.

- Upside: the general, correct answer; matches what production compilers ship.
- Downside: it is a genuine optimization pass with cross-block dataflow, the one
  shape the project has so far avoided. The block-boundary reconciliation is the
  bulk of the code and the bulk of the risk. New MC primitives are needed
  (`fxch`, register-form `fadd st, st(i)`, `fld st(i)`, `ffree`). It is the most
  code and the most ways to be subtly wrong, for a feature that is not on a hot
  path.

### B. A peephole on the emitted f80 stream (done)

Leave selection as it is and keep a single-use result on the stack: when an f80
op's result temp is read by exactly the next instruction, the producer skips its
`fstp` (the result stays on `st(0)`) and that next instruction skips its matching
leading `fld`. This removes both the store and the reload. The producer only
fuses when its single reader is literally the next IR node, so the two are
adjacent within one basic block and nothing disturbs the stack between them;
reset at every other boundary falls out for free, since a producer whose next
node is not a recognized f80 consumer does not fuse.

A subtlety settled the exact form. There is no `fst` to an 80-bit (tbyte) memory
operand, only `fstp`, so "`fstp [X]; fld [X]` becomes `fst [X]`" is not available.
Keeping the value live on `st(0)` with no store at all is both simpler and a
larger win, and it is sound precisely when X is single-use: the one reader takes
it from the stack, so no memory copy is ever needed. A multi-use result still
stores and reloads as before.

Implemented in `backend/x86_select.c` (`f80_producer_dst`, `f80_consumer_first`,
`fp_result`, `fp_operand`, and a per-temp use count). No new MC primitive. On
`tests/ldouble.c` it cuts the `tbyte` memory traffic from 333 to 237, a 29%
reduction (48 pairs fused), with the arithmetic count unchanged and every test
green, including order-sensitive subtract and divide chains and comparisons fed
by arithmetic.

- Upside: small, local, inside the "memory between blocks" rule, no new MC
  primitive, and it removes both halves of each fused pair rather than one.
- Downside: it only fuses a producer with the immediately following consumer. A
  chain whose next IR node is an independent operand load, as in `a - b - c`
  (the load of `c` sits between the two subtractions), is left alone. Reaching
  past a stack-neutral intervening op is option C.

### C. A within-block stack tracker at selection time

Make the f80 selector stateful inside a basic block. Model the top one or two
`st` slots, and before emitting an op check whether an operand's temp is already
on top from the previous op; if so, skip its reload and use the register-form
arithmetic. Flush everything to slots at each label, branch, and call, and
whenever the small modeled stack would overflow or a value is needed out of the
order the stack holds it in.

- Upside: captures the common case the peephole misses, namely a result feeding
  straight into the next operation, without a separate cross-block pass. The
  "SSA within a block, memory between" invariant is exactly what makes a
  within-block tracker tractable: each temp has one definition, and its uses in
  the block are known, so the tracker never has to reason about a value that
  changed under it. Register-form MC primitives are needed but no block-boundary
  reconciliation.
- Downside: the selector gains state and becomes harder to read and to trust than
  the current stateless one-op-at-a-time code. Modeling more than one or two deep
  starts to approach option A's bookkeeping without its generality.

## Recommendation

B is done (see above): a single-use result stays on `st(0)`, cutting the `tbyte`
traffic on `tests/ldouble.c` by 29% with no new MC primitive and no cross-block
reasoning. It is the floor.

Consider C only if a real workload later shows f80 arithmetic on a path that
matters; it is the right next step because it keeps the work block-local and out
of the allocator. Reserve A for the case where skjegg grows a general cross-block
optimization tier for other reasons, at which point the x87 stackifier is one
more client of that machinery rather than a lone exception to the no-passes rule.
Jeff Law's observation that GCC's existing `reg-stack` code generalizes applies
in reverse here: until there is a reason to build the general thing, the stack
ISA does not justify it by itself.

Whichever is chosen, it touches only `backend/x86_select.c`, `backend/mc.h`, and
`backend/mc_text.c` (and the matching encoder if the 32-bit x86 path is ever
enabled for f80). It changes no IR, no front end, and no other backend, because
x87 residency is purely a code-generation concern on one target.
