# skjegg playground

A browser playground that compiles a source file to a WebAssembly executable and
runs it, with a console. It covers five languages: **C, TinScheme, Pascal,
BASIC, and MooScript**. Pick a language, press Compile, then Run. The editor
highlights each language's syntax.

## What makes it work

Every compiler that runs in the browser is skjegg compiling **itself**. Each
front end's own C sources (front end + shared IR + WASM backend + the WASI libc)
are compiled by `skj-cc-wasm` and linked by `skj-ld-wasm` into a single
`skj-<tool>.wasm`, with no external toolchain. The WASM linker is self-hosted the
same way into `skj-ld.wasm`.

The page loads a compiler module in a Web Worker and drives it through a small
WASI preview1 shim (`wasi-shim.js`) with an in-memory filesystem: it writes the
source into memfs, runs the compiler with `-o out.<ext> source.<ext>`, and reads
the produced bytes back.

- **TinScheme** emits a complete module directly, which a run worker executes.
- **C, Pascal, BASIC, MooScript** emit a relocatable WASM object. A link worker
  then runs `skj-ld.wasm` to link that object against the language's runtime
  objects (precompiled once and served as assets) into a complete module, which
  the run worker executes. C links against the full WASM libc, shipped as one
  gzipped `ar` archive (`rt/c.a.gz`) that the link worker fetches once and
  gunzips with the platform `DecompressionStream`, then hands whole to
  `skj-ld.wasm`, which reads the archive and pulls only the members the program
  references. So `printf` and friends reach the console, in one compressed
  download instead of ~25 object fetches, and the module carries only the libc
  actually used rather than every object.

So the pipeline is compile, then for the object+link languages link, then run,
all client side with skjegg's own tools.

**Run** executes the module in an in-page worker and shows its output in the
console. **Run in new tab** opens `run.html` in a separate tab that owns its own
run worker: the playground hands it the compiled bytes over a same-origin
`postMessage` handshake (the tab pings when ready, the opener replies with the
module). Closing the tab destroys its worker, so closing the tab stops the
program.

**Graphics.** A C program draws by filling an RGBA framebuffer and calling
`skj_present` from `<skjcanvas.h>`; the run worker posts the pixels as a frame
and the runner tab draws them on its canvas, so graphics programs want "Run in
new tab" (the in-page runner has no canvas and says so). A still image draws once
from `main` ("Canvas: Mandelbrot" sample). An animated program instead defines
and exports `int skj_frame(double t)`; the runner tab calls it once per frame
until it returns 0 or the tab closes, and the program reads keyboard and pointer
input with `skj_poll_event` and times frames with `skj_now_ms` ("Canvas:
bouncing box" sample, which walks a box and stops on a keypress). Rather than
set pixels by hand, a program can include `<skjgfx.h>`, the shared software
framebuffer (clear, lines, rectangles, circles, fill, blit) that the linker
pulls from the bundled libc only when drawing is used ("Canvas: shapes (skjgfx)"
sample), or `<canvas2d.h>`, a web-Canvas-2D-style context (fillStyle, fillRect,
a moveTo/lineTo/arc path with fill and stroke) with a requestAnimationFrame
animation loop ("Canvas: 2D context" sample). These are increments 1 to 3 of the
canvas host-import ABI, scoped in
[doc/internals/wasm-canvas-abi.md](../../doc/internals/wasm-canvas-abi.md).
Pascal reaches the same engine through the `canvas` unit (`uses canvas`, then
`FillRect`, `Arc`, `RequestFrame(@proc)`, ...): the page stages the unit's
archive for the in-browser compiler and linker, so a Pascal program draws and
animates the same way ("Canvas: 2D context" Pascal sample). The BASIC canvas
module is still to come.

## Files and local storage

Each language keeps a set of named source files in the browser's
`localStorage`, one open at a time. The **File** menu has New, Save, Save As,
Rename and Delete; edits autosave into the open file as you type. The keys are
`skjegg-pg-files:<lang>` (the file index), `skjegg-pg-doc:<lang>:<name>` (each
file's content), and `skjegg-pg-open:<lang>` (the open file). An older
single-buffer key, `skjegg-pg-<lang>`, is migrated into a `scratch` file on
first load. Nothing leaves the browser; clearing site data clears the files.

The **open** menu lists the language's saved files (editable) and, under a
`reference` group, any bundled files (read-only, see below). The **sample** menu
loads a sample program into the open file. The **help** menu opens the selected
language's reference manual (and the manual index) in a new tab; the links are
relative to the deployed manual, so they resolve on the Pages site where the
playground is staged beside `languages/`.

## Projects (compile the compiler)

The **project** menu builds a multi-file program in the browser. The one
built-in project, "Self-host: skj-cc", rebuilds the C compiler from its own
sources: the page fetches a gzipped source bundle (about 190 KB,
`bundle/selfhost-cc.json.gz`, the 41 `.c` units marked `unit:true` plus the
headers they include), the compiler worker compiles every unit against one
shared memfs and reports progress, the link worker links the objects into a
fresh `skj-cc.wasm`, and the page then self-tests the result by compiling a
snippet with it. **Download** saves the built module.

The bundle comes from the Makefile's `selfhost_cc_srcs` through
`gen-selfhost-bundle.sh`, so it tracks the real source list. The data path is
tested headlessly by `check-playground-project` (deno drives the same compile,
link, and self-test against the real wasms and the real shim), and the compiler
it produces is tested by `check-selfhost-cc-wasm` (wasmtime). The page
orchestration is covered by the DOM-shim harness.

## File bundles

A bundle is the general mechanism for shipping files alongside a language. It is
a JSON document of `{ path, content, editor }` entries (`gen-bundle.js` packs a
directory into one). Before a compile, the compiler worker seeds every bundle
file into its WASI memfs at `path`, so the compiler can open it. An `editor`
file can also be opened read-only in the editor from the `reference` group of
the **open** menu.

C ships the libc headers as its bundle: `#include <stdio.h>` resolves in the
browser the same way `-Iinclude` resolves it for the host self-host smoke. The
self-hosted `skj-cc.wasm` has no baked-in default include path, so without the
bundle `printf` would be implicitly declared non-variadic and miscompile.

## Syntax highlighting

`highlight.js` is a small, dependency-free tokenizer for the five languages. The
editor is a transparent textarea layered over a highlighted `<pre>`, so comment,
string, number, keyword and preprocessor tokens are colored while the caret and
selection stay native.

## Build and serve

```sh
make playground          # builds every compiler wasm + runtime objects into build/playground/
cd build/playground && node serve.js 8080
# open http://localhost:8080/
```

`make playground` runs `node` once to pack the C header bundle (`gen-bundle.js`);
override the binary with `make playground NODE=/path/to/node` if a directory
named `node` shadows it on `PATH`. Any static http server works; `serve.js` is a
dependency-free one. Serve over http, not `file://`: a page opened from the
filesystem cannot fetch the `.wasm` modules or spawn the workers.

`make check-playground-selfhost` drives the whole pipeline on the host (each
self-hosted compiler compiles a sample, `skj-ld.wasm` links it, the module runs
under `wasmtime`), the end-to-end proof that the browser path works.

## Files

- `index.html` - editor, console, language selector, and the worker orchestration.
- `compiler-worker.js` - runs a self-hosted compiler wasm over a memfs + argv;
  seeds bundle files; returns a complete module (TinScheme) or a relocatable
  object (the others).
- `link-worker.js` - runs `skj-ld.wasm` to link an object against runtime objects.
- `run-worker.js` - runs a produced program module and captures its stdout.
- `wasi-shim.js` - the shared, dependency-free WASI preview1 host.
- `highlight.js` - the dependency-free syntax highlighter.
- `gen-bundle.js` - build helper: packs a directory into a bundle JSON.
- `serve.js` - dependency-free static server for previewing the build.
- `skj-*.wasm`, `rt/*.o`, `rt/c.a.gz`, `bundle/*.json` - the self-hosted
  compilers, linker, runtime objects, the gzipped C runtime archive, and file
  bundles (build artifacts, not committed; produced by `make playground`).

## Limits

- The canvas has C and Pascal surfaces; the BASIC, MooScript, and TinScheme
  drawing surfaces are still to come (BASIC needs a procedure type first, for the
  frame callback).
- A TinScheme program that uses delimited continuations (`shift`/`reset`) emits
  WasmFX stack-switching instructions and needs a WasmFX-capable engine to *run*;
  it still compiles correctly everywhere.
