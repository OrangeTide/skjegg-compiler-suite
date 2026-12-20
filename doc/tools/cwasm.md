# cwasm: a compact WASM interpreter for differential testing

`cwasm` runs a WebAssembly module on a small interpreter built into this
tree. It reads a WASM 1.0 binary, validates it as it decodes, and runs an
exported function or the WASI `_start` entry point. It exists as a second,
independent runtime for the WebAssembly the toolkit emits, so the output
of `skj-cc-wasm` and the other WASM front ends can be checked against more
than one implementation.

```sh
cwasm module.wasm [args...]     # run _start, pass args as the command line
cwasm -e add module.wasm 2 3    # call the export `add` with scalar args
cwasm -l module.wasm            # list imports and exports, then exit
cwasm -v module.wasm            # one line of module statistics on stderr
```

The exit status is the module's own: the status it passed to `proc_exit`,
or a failure status when a trap stops it. When the called export returns a
value, `cwasm` prints it to stdout.

## What it covers

`cwasm` implements the WASM 1.0 core: the integer and floating-point
instructions, control flow, calls and `call_indirect`, linear memory, and
globals. It validates every function body as it loads, so an ill-typed or
hostile module is rejected rather than misexecuted.

The WASI binding is a stdio subset: `args_get` and the environment, the
clocks, `random_get`, `sched_yield`, `proc_exit`, and read and write on
the standard file descriptors. It does not open files: `path_open` and the
directory calls report that the capability is absent. Post-1.0 features
are out of scope, so a module that uses the WasmFX stack-switching
proposal (the lowering TinScheme's delimited continuations take) does not
run here.

That subset is enough for the whole C corpus, which is pure computation
with stdio and `proc_exit`, and for the BASIC, Kobold, and MooScript
program corpora. The Pascal named-file tests and the TinScheme
continuation tests stay on wasmtime.

## Differential testing

`make check-cwasm` compiles the C compiler's WASM corpus and runs each
module under both `cwasm` and wasmtime. It checks two things:

- the differential: `cwasm` must agree with wasmtime on the exit code and
  on stdout;
- the oracle: the result the two runtimes agree on must match the test's
  fixture.

A differential mismatch means either a bug in `cwasm` or a module whose
behaviour the compiler left to the runtime, which is a compiler bug
wasmtime happened to tolerate. An oracle mismatch where both runtimes
agree with each other but not with the fixture means the compiler produced
a module both runtimes run the same way, but not the way the test expects.
Either one fails the lane and names the test.

The lane is not part of the default gate. `cwasm` is a prototype, and the
lane needs both wasmtime and `build/cwasm`; it skips cleanly when either
is missing.

### Fuzzing random modules

`make check-cwasm-fuzz` goes past the fixed corpus. Each iteration turns random
bytes into a valid module with `wasm-tools smith`, then runs every exported
function under both cwasm and wasmtime and compares the outcome. smith is held
to cwasm's scope: WASM 1.0 core plus the two proposals cwasm implements, the
sign-extension ops and the saturating float-to-int conversions, with every
other post-MVP proposal disabled and no imports. A generated memory is capped
at cwasm's 1024-page limit, so `memory.grow` cannot ask for more than cwasm
allows: past that cwasm fails the grow while wasmtime honors the module's larger
maximum, a spec-allowed resource difference that is only noise here. Floating
point is included, with smith canonicalizing NaNs so a NaN
result is the same on both runtimes. The two runtimes format floats
differently, so a float result is compared on its bits by a small `floatcmp`
helper rather than as text, and any NaN counts as equal to any NaN. The values
an integer or float MVP module computes are otherwise deterministic, so a
difference in a returned value is a real bug.

Each export is classified:

- the two return the same value, or both trap: they agree;
- the two return different values: a bug, always real;
- wasmtime traps but cwasm returns a value: a bug, cwasm missed a trap;
- cwasm traps but wasmtime returns a value: a warning, usually cwasm reaching
  its lower call-depth or control-stack limit, which the spec allows to differ.

A run fails on any bug; a warning is reported but does not fail it. Either way
the generating seed and the module are saved under `build/cwasm-fuzz`, so a
finding replays by feeding the saved `.seed` back through the same smith flags.
A generated module can loop forever, so each call is bounded by a timeout; a
call that times out is inconclusive and skipped.

```sh
make check-cwasm-fuzz              # 500 random modules (the default)
make check-cwasm-fuzz COUNT=5000   # a longer hunt
```

The runner `tests/run-cwasm-fuzz.sh` also replays a saved corpus: point `SEEDS`
at a directory of `.seed` files to rerun exactly those, which turns a batch of
past findings into a regression set.

### Running an existing lane under cwasm

Every WASM test lane takes a `WASMTIME` override. `tests/cwasm-run.sh`
translates a wasmtime-style command line into a `cwasm` invocation, so a
lane can run under `cwasm` with no change to the lane itself:

```sh
make check-cc-wasm   WASMTIME="$(pwd)/tests/cwasm-run.sh"
make check-bc-wasm   WASMTIME="$(pwd)/tests/cwasm-run.sh"
make check-kp-wasm   WASMTIME="$(pwd)/tests/cwasm-run.sh"
make check-mooc-wasm WASMTIME="$(pwd)/tests/cwasm-run.sh"
```

This checks `cwasm` against the same fixtures wasmtime is checked against,
across four languages. The file-I/O and continuation lanes are outside
`cwasm`'s scope and stay on wasmtime.
