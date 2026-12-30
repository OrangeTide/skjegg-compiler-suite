# The skjegg toolchain

Skjegg is a retargetable compiler toolkit. Several source languages share one
three-address intermediate representation (IR), and that IR is lowered to
several machine backends. A program written in any front end can therefore be
built for any backend with the same assembler, linker, runtime, and emulator.

This page is the map of the toolchain: the pipeline a source file travels, the
command-line tools that drive it, the targets they produce, and how to build
and run the result. The per-language references and the per-tool notes are
linked from the sections below and from the manual index.

## The pipeline

Every front end follows the same path, and the back half of that path is shared
by all of them:

```
source  ->  front end  ->  IR  ->  register allocation  ->  backend  ->  assembly
```

The front end parses the source language and lowers it to the IR. The IR is a
flat set of three-address instructions with no machine detail in it, so the
register allocator and the backend that follow are the same code for every
language. The backend emits GNU-assembler-syntax text for the chosen target.
From there an assembler produces a relocatable object and a linker produces an
executable.

Two independent choices meet in a build. The **front end** fixes the source
language. The **backend** fixes the target machine. They are orthogonal: the
same C or Pascal source compiles to ColdFire, RISC-V, x86-64, AArch64, or MIPS
by selecting a different compiler driver, with no change to the source.

The IR layer and the backend layer are described in `doc/internals/ir.md` and
`doc/internals/calling-convention.md`.

## Languages and their drivers

Each language has its own compiler, named for the language and suffixed for the
target. The ColdFire/m68k build carries the unsuffixed name; the other targets
add `-rv` (RISC-V RV32), `-x86-64`, `-arm64`, and `-mips` (with `-mips-sf` for
the soft-float PlayStation configuration where it applies).

| Language | Driver | Reference |
|----------|--------|-----------|
| C | `skj-cc` (and `-rv`, `-x86-64`, `-arm64`, `-mips`, `-mips-sf`) | `doc/languages/c.md` |
| Pascal | `skj-pc` | `doc/languages/pascal.md` |
| Kobold Pascal | `skj-kpc` (and per-target variants) | `doc/languages/kobold/` |
| TinScheme | `skj-sc` (and per-target variants) | `doc/languages/tinscheme.md` |
| MooScript | `skj-mooc` | front end under `moo/` |

C and Pascal have full language references in `doc/languages/`.
Kobold Pascal has its own manual set under `doc/languages/kobold/`, indexed from
the manual landing page. The remaining front ends are documented alongside their
sources for now.

The standalone C preprocessor is `skj-cpp`. It is also linked into `skj-cc` as a
library, so a C build preprocesses without a separate step. See the preprocessor
section of `doc/languages/c.md`.

### Compiling and linking a program

A compiler driver reads one source file and writes one assembly file:

```sh
skj-cc -o hello.s hello.c
```

There is also a single driver, `skjcc`, that runs the whole chain (preprocess,
compile, assemble, link against the freestanding libc) and writes an executable.
It links the libc archive pull-only, so an object is pulled from the archive only
when a symbol in it is referenced.

The driver dispatches on the source file extension: `.c` runs the C chain,
`.pas` runs the Pascal front end (`skj-pc`), and `.kp` runs the Kobold front end
(`skj-kpc`).

Pascal works on every general target that has a `skj-pc-<arch>`, which is
ColdFire, x86-64, arm64, and MIPS. The 64-bit targets carry no 64-bit divide
helpers in their crt, so the driver links `soft64.o` beside `pascal_rt.o` there;
ColdFire and MIPS get the divide family from the crt and the runtime. RISC-V has
no Pascal backend yet, so `skjcc -target riscv foo.pas` is refused cleanly.

Kobold works on the targets with a self-contained freestanding runtime:
ColdFire and RISC-V. There the driver links the Kobold crt (`kp_crt.o`, distinct
from the C crt0) and the no-libc runtime archive (`libkpaot-free.a`), with no
libc. The other general targets have no freestanding Kobold runtime, so a `.kp`
source is refused on them; the PlayStation (`-target ps1`) builds Kobold over the
PSX SDK runtime instead.

```sh
skjcc -target arm64 -o hello hello.pas      # Pascal, end to end
skjcc -target riscv -o prog prog.kp          # Kobold, end to end
skjcc -target x86-64 -o app app.c            # C, end to end
```

The other languages run the stages explicitly: compile to assembly with the
front end, assemble with `skj-as`, then link with `skj-ld`. The README's "Using
the Tools Directly" section shows the full sequence.

## Assembler, linker, and archiver

The toolkit ships an in-tree assembler for every target, so a build needs no
external assembler. Each reads the GNU-assembler-syntax text the backend emits
and writes a relocatable object:

- **`skj-as`** (ColdFire/m68k) writes big-endian ELF32.
- **`skj-as-rv`** (RISC-V RV32) writes little-endian ELF32.
- **`skj-as-mips`** (MIPS I) writes little-endian ELF32, and also the
  PlayStation PS-EXE executable format.
- **`skj-as-x86-64`** reads GNU `.intel_syntax noprefix` and writes
  little-endian ELF64. It replaced `nasm` in 0.26.0.
- **`skj-as-aarch64`** reads the native GNU AArch64 syntax and writes
  little-endian ELF64. It forms addresses through literal pools
  (`ldr Rt, =sym` with `.ltorg`) rather than `adrp`/`:lo12:`.

All five share a two-pass design: pass one lays out labels and sizes, pass two
emits bytes and resolves branches. x86-64 and AArch64 are the default assemblers
for their targets as of 0.26.0 (`X64_ASM` / `A64_AS`). ColdFire, RISC-V, and
MIPS default to their external cross-assemblers, with the in-tree assembler
validated byte-for-byte against the external one (`make check-as`,
`check-rvas`, `check-mipsas`) and usable in its place; for ColdFire that gives a
fully binutils-free path together with `skj-ld`.

Each assembler is a bounded subset that covers exactly what the backends and
runtime emit, not a general-purpose assembler. What each one supports, and the
notable instructions it does not, is inventoried per architecture:

- ColdFire: `as/INSTRUCTIONS.md`
- RISC-V: `as/INSTRUCTIONS-rv.md`
- MIPS: `as/INSTRUCTIONS-mips.md`
- x86-64: `as/INSTRUCTIONS-x86-64.md`
- AArch64: `as/INSTRUCTIONS-aarch64.md`

The toolkit ships an in-tree linker for every target. **`skj-ld`** (ColdFire),
**`skj-ld-rv`** (RISC-V), and **`skj-ld-mips`** (MIPS) read relocatable objects,
parse a subset of GNU linker-script syntax (`MEMORY`, `PHDRS`, `SECTIONS`,
symbol assignments, `/DISCARD/`), and write executable ELF32; the default
built-in script targets the emulator's user-mode layout. **`skj-ld-x86-64`**
and **`skj-ld-arm64`** are the 64-bit pair: they read the ELFCLASS64 objects the
in-tree assemblers emit, pull members from `ar` archives, and write an ELF64
`ET_EXEC`. The two share one ELF64 core over the same layout engine, script
parser and archive reader, differing only in the machine id and the relocation
set (x86-64 patches absolute and PC-relative byte fields, while AArch64 encodes
the bit-packed instruction relocations). Executable addresses stay in the low
4 GiB, so the 32-bit layout core is reused unchanged. With them, the whole
64-bit compile path (`skjcc -target x86-64` / `-target arm64`) runs on in-tree
tools, with no external assembler or linker. **`skj-ar`** is the archiver that
builds the `libc.a` and runtime archives.

### Dead-strip (`--gc-sections`)

The linker can drop functions nothing reaches. It is opt-in and off by default,
so an ordinary link is byte-for-byte unchanged. Two steps turn it on. First
compile with `-ffunction-sections` (accepted by `skj-cc` on every backend and by
`skj-pc`), which puts each function in its own `.section .text.<fn>` instead of
one shared `.text`. Then link with `--gc-sections`, which marks from the entry
point and every ordinary (non-split) section, follows each live section's
relocations to the sections they reference, and discards any per-function
section left unmarked. The dropped function's code, relocations and symbols all
fall out of the output.

All five ELF targets support it: ColdFire (`skj-ld`), RISC-V (`skj-ld-rv`), MIPS
(`skj-ld-mips`), x86-64 (`skj-ld-x86-64`) and AArch64 (`skj-ld-arm64`). On
AArch64 each function's literal pool lands in that function's own section, so it
is dropped with the function.

A plain `.text` from an object built without `-ffunction-sections` is never a
drop candidate, so mixing split and unsplit objects is safe: only the
split-out functions can be removed. The default linker script globs
`*(.text .text.*)` back into one output section, so the per-function pieces
coalesce with no script change whether or not the strip runs.

## Running and debugging

- **`skj-run`** is the emulator. It executes a linked guest, maps guest system
  calls to the host, and serves as the reference run environment for the
  RISC-V and ColdFire tiers. It also hosts the source-level debugger. See
  `doc/tools/emulator.md`.
- **`skj-dbg`** and **`skj-addr2line`** are the debugging front ends. The
  debugger speaks the GDB remote-serial protocol to a stub inside `skj-run`, so
  a stock `gdb` or the in-tree client both attach. Symbolization reads DWARF 4
  emitted into the output ELF. See `doc/tools/debugger.md`.
- The **JIT** drivers (`skj-jit`, `skj-jit-rv`, `skj-jit-arm64`, and the Kobold
  JIT) execute the IR in process instead of emitting an object.
  See `doc/tools/jit.md`.

qemu (`qemu-m68k`, `qemu-riscv32`, `qemu-x86_64`, `qemu-aarch64`,
`qemu-mipsel`) is the independent cross-check for every target and the default
run environment in the test suite.

## Targets and ABIs

Code generation covers five backends. Each external call uses that target's
platform ABI, so an object links against code built by the native toolchain.

| Target | Register model | Integer ABI | Float |
|--------|----------------|-------------|-------|
| ColdFire / m68k | big-endian, ILP32 | m68k C ABI | hardware FPU |
| RISC-V RV32 | little-endian, ILP32 | RISC-V ILP32 psABI | soft-float ABI, hardware FD+Zfh |
| MIPS I (o32) | configurable endian, ILP32 | MIPS o32 psABI | hardware FPU, or soft-float (`-mips-sf`) |
| x86-64 | little-endian, LP64 | SysV | SSE |
| AArch64 | little-endian, LP64 | SysV (AAPCS64) | hardware `d` registers |

The 32-bit targets are ILP32 (`int`, `long`, and pointer all 32 bits). The
64-bit targets are LP64 but run in a low-memory, 32-bit-address model, so a
pointer occupies eight bytes yet every address fits in 32 bits. The data model
is documented in `doc/internals/lp64.md`, and the per-call conventions in
`doc/internals/calling-convention.md`.

A **freestanding** tier (ColdFire and RISC-V) links against the in-tree runtime
and libc with no host operating system, which is what the ColdFire and RISC-V
virtual-machine hosts run. The x86-64, AArch64, and MIPS targets are hosted
development and test configurations. The freestanding runtime, its shared system
call seam, and the libc are described in `doc/tools/libc.md` and `doc/abi/`.

## Building

The top-level `Makefile` builds every tool and runs the test suites. The common
targets:

```sh
make                # build all tools: compilers, assembler, linker, backends
make check          # compile, assemble, link, and run the tests under qemu-m68k
make check-rv       # the same for RISC-V RV32 under qemu-riscv32
make check-x86-64   # the same for x86-64 under qemu-x86_64
make check-arm64    # the same for AArch64 under qemu-aarch64
make check-all      # every architecture's qemu suite plus the integration tests
make clean          # remove build/
```

Per-language and per-feature suites (`check-cc`, `check-cpp`, the
`test-fpu`/`test-i64`/`test-ops` integration tests, the Pascal
`check-pc-host` and `check-pc-kpcom` suites, and the Kobold suites) number in
the hundreds. `make help` prints the full catalog, generated from the Makefile
so it is always complete. Every binary is built through a Makefile target; the
test runner only runs a `build/<name>` that has a matching source or fixture, so
a stray build is skipped rather than reported.

The cross toolchain the build expects is `m68k-linux-gnu-gcc`,
`riscv64-linux-gnu-{as,ld}`, the `aarch64-linux-gnu` tools, a host `ld` (GNU
binutils), and the matching `qemu-*` runners. The x86-64 and AArch64 targets are
assembled and linked in-tree (`skj-as-x86-64` / `skj-as-aarch64` and
`skj-ld-x86-64` / `skj-ld-arm64`), so the `skjcc` driver needs no external
assembler or linker for them. The `check-cc-*` and `check-libc-*` test suites
still link those targets with the platform's own `ld` as an independent oracle,
so GNU binutils stays a test dependency even though the driver does not need it.
The ColdFire `m68k-linux-gnu-as` and `-ld` are optional, since `skj-as` and
`skj-ld` replace them.

## Vendoring and versioning

`vendor.sh` copies selected components into a consumer project. It generates
`skjegg.mk`, a standalone Makefile, and `update-skjegg.sh`, a re-vendoring
script with the component selection baked in. `skjegg.mk` is a template: the
config section at the top holds `@TOKEN@` placeholders (`SKJEGG`, `BUILD`,
`CC`, `CFLAGS`, and the cross tools for the selection) that you substitute for
your environment with `sed` or `envsubst`, then build with `make -f skjegg.mk`
(its default goal `skjegg` builds every tool). Each section is wrapped in a
named `# BEGIN skjegg: <name>` / `# END skjegg: <name>` fence so it can be
found or sliced with a regex. The preprocessor and assembler components split
into a library and a standalone `main.c` so other tools can reuse them, and the
C front end pulls in the preprocessor library automatically.

`version.mk` holds `SKJ_VERSION` and is the source of truth for the release
number. An in-tree build refines it from `git describe`; a vendored build uses
the version string baked in at vendoring time, never `git describe`, since git
in the consumer would report the consumer's own tags. Releasing is two steps:
bump `version.mk`, then tag the commit `v<version>`. `make release-check`
verifies the tag exists, sits at HEAD, and the tree is clean.

## Where to go next

- A language: `doc/languages/c.md`, `doc/languages/pascal.md`,
  `doc/languages/tinscheme.md`, or the Kobold Pascal set under
  `doc/languages/kobold/`.
- The tools: `doc/tools/emulator.md`, `doc/tools/debugger.md`,
  `doc/tools/jit.md`, `doc/tools/libc.md`, and `doc/tools/mips.md`.
- The internals: `doc/internals/ir.md`,
  `doc/internals/calling-convention.md`, `doc/internals/lp64.md`,
  `doc/internals/closures.md`, and `doc/internals/kobold-heap.md`.
