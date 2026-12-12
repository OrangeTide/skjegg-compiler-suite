# WASM canvas host-import ABI (design scope)

Status: increments 1 (present-only) and 2 (the frame loop and input) are built.
The backend maps a `__skj_canvas_<field>` external to the `skj_canvas` import
module. Increment 1 added `present`, the runner-tab draw, `<skjcanvas.h>`, and
`check-canvas-present`. Increment 2 added `now_ms`, `poll_event`, and the
host-driven `skj_frame` loop: a program that exports `skj_frame` is animated,
the linker keeps that export with `--export-if-defined skj_frame`, the runner
tab drives it and forwards keyboard and pointer input, and C gains the
`skj_now_ms`/`skj_poll_event` helpers. `check-canvas-frame` and the
"Canvas: bouncing box" C sample guard it. Increment 3 is in progress: the shared
software framebuffer library is built (`runtime/skjgfx.c`, `<skjgfx.h>`: clear,
pset/pget, lines, rect/fill, circle/fill, blit, pure pixel math with no host
import so it links on every target), the C surface uses it (the "Canvas: shapes
(skjgfx)" sample, guarded by `check-canvas-gfx`), and the linker pulls it from
the C archive only when a program draws. Over it sits a web-Canvas-2D-style
engine (`runtime/canvas2d.c`, `<canvas2d.h>`): a retained context with
fillStyle/strokeStyle, fillRect/strokeRect/clearRect, a moveTo/lineTo/arc path
with fill (scanline) and stroke, and an animation loop in the
requestAnimationFrame spirit. The engine owns the single context and the
exported `skj_frame`, dispatching each frame to a registered callback and
auto-presenting, so the "how does a non-C program designate skj_frame" question
is answered by the library owning the export. The C surface and the
"Canvas: 2D context" sample use it, guarded by `check-canvas2d`. The Pascal
surface is built too: the `canvas` unit (`pages/playground/canvas.pas`) wraps
the engine behind web-Canvas names, `RequestFrame(@proc)` registers the frame
callback, and the playground stages the unit archive for the in-browser compiler
and linker; `check-canvas-pascal` guards it. The BASIC surface is built too: the
`Canvas` module (`pages/playground/canvas.bas`) binds the same engine entry
points as `EXTERNAL` routines, `RequestFrame(@Draw)` registers the frame callback
through a BASIC procedure value, and the playground stages its module archive the
same way; `check-canvas-basic` guards it. The WasmFX loop (increment 4) is still
design scope below.

This is a scoping document. It fixes the boundary between
a guest program compiled in the browser playground and a host that draws to a
canvas, so the pieces can be built in increments without repainting the boundary
later. The playground's runner tab (`pages/playground/run.html`) already carries
a hidden canvas pane as the seam for this work.

## Goals

- Let a program drawn in any of the playground languages put pixels on a canvas.
- Keep the host boundary small, language neutral, and sandbox safe, the way the
  WASI shim already is.
- Reuse the mechanisms skjegg already has: the WASM import seam, the self-hosted
  linker's pass-through of host imports, and the runner tab that owns its own
  worker.
- Start with something that runs today under the plain run-to-completion model,
  and leave room for animation and input without a boundary change.

## Non-goals (for the first increments)

- A full 2D drawing API in the host. The host stays a thin display; the guest
  does the drawing into its own memory. Host-side primitives (lines, text) are a
  later option, not the baseline.
- Audio, networking, file dialogs, or any other device. Those are separate
  seams, named the same way if they are ever added.
- 3D or WebGL. A later, separate seam.

## Constraints that shape the design

- **The worker runs a guest to completion.** The run worker instantiates the
  module and calls `_start`, which runs `main` and exits through `proc_exit`.
  A synchronous call into WASM cannot yield back to the browser to paint or to
  receive input partway through.
- **No SharedArrayBuffer on GitHub Pages.** Blocking a `present` call on
  `Atomics.wait` would need cross-origin isolation (COOP and COEP response
  headers). Pages does not let us set those headers, so a blocking,
  guest-owned loop is not available on the deployed playground. It stays
  possible on a self-hosted server that sets the headers.
- **OffscreenCanvas works in a worker.** A canvas transferred into the run
  worker lets the worker draw without hopping to the main thread. The worker
  still has to return to its event loop for a frame to be composited, so a tight
  synchronous loop in the guest shows only its final frame.
- **Same trust model as the WASI shim.** The host reads only the guest's own
  linear memory, bounds checked, and hands back only data the guest asked for.

## How a host import reaches the guest today

The backend turns an undefined external into a WASM import. The module name
follows a prefix convention (`backend/wasm_emit.c`, `ext_import_module`): an
external named `__wasi_<field>` imports `wasi_snapshot_preview1.<field>`, and
every other external imports `env.<name>`. The linker
(`wasm/wlink.c`, `func_outidx` and the `owasi` table) carries any import whose
module is not `env` straight through to the output Import section, deduped by
(module, field). An `env` import must instead resolve to a function defined in
the link, or to a known libc seam.

Two consequences:

- The linker already passes an arbitrary host module through untouched. A guest
  that imports `skj_canvas.present` needs **no linker change**. The host just has
  to supply that import when it instantiates the module.
- To name imports in a `skj_canvas` module, the backend needs one small
  addition: recognize a `__skj_canvas_<field>` prefix and map it to module
  `skj_canvas`, field `<field>`, mirroring the existing `__wasi_` case. This is
  the only compiler or linker change the ABI requires.

An alternative that needs no toolchain change at all is to name the externs
`__wasi_canvas_<field>`, so they ride the existing `wasi_snapshot_preview1`
module. It works, but it overloads the WASI namespace with non-standard
functions, so the dedicated `skj_canvas` module is the recommended shape.

## The import surface

All functions live in the import module `skj_canvas`. Types are core WASM
(`i32`, `f64`); a pointer is an `i32` offset into the guest's linear memory.

### Drawing

```
present(ptr: i32, w: i32, h: i32)
```

Blit a framebuffer from guest memory to the display. The framebuffer is `w` by
`h` pixels, row major, top-left origin, four bytes per pixel in byte order
red, green, blue, alpha, with stride `w * 4`. The host copies `w * h * 4` bytes
starting at `ptr`. On a little-endian guest a 32-bit store of value
`0xAABBGGRR` lays those bytes down as red, green, blue, alpha in order.

The host bounds checks `[ptr, ptr + w*h*4)` against the current memory size and
ignores the call if it falls outside, so a bad pointer cannot read host memory
or crash the display.

```
configure(w: i32, h: i32)     (optional, may land with input)
```

Declare the logical pixel size, so the host can scale the display and map
pointer coordinates back to guest pixels. Without it, the size of the most
recent `present` is the logical size.

### Timing and input (lands with the animation increment)

```
now_ms() -> f64
```

A monotonic clock in milliseconds (`performance.now()`), for frame timing.

```
poll_event(ptr: i32) -> i32
```

Dequeue one input event into a 16-byte record at `ptr` and return 1, or return 0
when the queue is empty. The record is four `i32` fields:

| offset | field | meaning |
| ------ | ----- | ------- |
| 0 | type | 1 key down, 2 key up, 3 pointer move, 4 pointer down, 5 pointer up |
| 4 | code | key code for key events, button index for pointer buttons |
| 8 | x | pointer x in logical pixels |
| 12 | y | pointer y in logical pixels |

The host captures keyboard and pointer events on the canvas, maps coordinates
into logical pixels, and queues them. The guest drains the queue each frame.

## Execution models

The hard question is who owns the loop. Four options, in the order they become
available under the constraints above.

1. **Present only (the baseline).** The guest draws into its framebuffer and
   calls `present`. The host shows the latest framebuffer. This runs under the
   plain run-to-completion model with no new entry contract: a program draws a
   picture and sees it when it exits. Because the worker never yields during a
   synchronous guest loop, this shows a single final frame, which is enough for
   a plot, a chart, a fractal, or a static scene. It needs only the one backend
   prefix, `present`, and the OffscreenCanvas plumbing.

2. **Host-driven frame callback (the recommended path for animation).** The
   module exports `skj_frame(t_ms: f64) -> i32`. The host runs an init that
   returns without exiting, then calls `skj_frame` once per `requestAnimationFrame`
   until it returns 0 or the tab closes. The guest draws and calls `present`
   inside each frame, and drains input with `poll_event`. This yields to the
   browser between frames, so it animates and takes input without a
   SharedArrayBuffer. The cost is an entry contract different from the WASI
   command model (init that does not call `proc_exit`, plus an exported frame
   function), and a per-language way to designate that export. See the language
   surface below.

3. **Guest-owned loop by continuation (opportunistic).** skjegg already emits
   WasmFX stack switching for delimited continuations
   (`doc/internals/wasm-continuations.md`). A `present` that suspends the guest's
   continuation back to the host event loop, resumed on the next frame, would let
   the guest write a normal `loop { draw; present }` and still yield. This is
   elegant and uniquely available to skjegg, but it depends on WasmFX engine
   support, which is not universal. The run worker already warns when a module
   needs WasmFX and the engine lacks it. Treat this as a path for capable
   engines, not the baseline.

4. **Blocking present on SharedArrayBuffer (ruled out on Pages).** A `present`
   that blocks on `Atomics.wait` until the host signals the next frame would also
   let the guest own the loop, but it needs cross-origin isolation that Pages
   cannot provide. Keep it in mind only for a self-hosted deployment that sets
   COOP and COEP.

Recommendation: ship increment 1 (present only) first, then increment 2 (the
exported frame callback) for animation and input. Offer the continuation path
where WasmFX is available.

## Host plumbing

- **Rendering in the runner tab.** `run.html` calls `transferControlToOffscreen`
  on its canvas and passes the `OffscreenCanvas` to the run worker. The worker
  takes a 2D context and, on each `present`, builds an `ImageData` from a view
  over the guest memory (`new Uint8ClampedArray(memory.buffer, ptr, w*h*4)`) and
  calls `putImageData`. Keeping this in the worker avoids a per-frame hop to the
  main thread.
- **Instantiation imports.** The run worker instantiates with a `skj_canvas`
  import object next to `wasi_snapshot_preview1`. A graphics program imports
  `skj_canvas.present` and friends; the worker must supply them or instantiation
  fails.
- **The in-page run worker provides stubs.** The in-page console runner has no
  canvas. It still supplies a `skj_canvas` import object whose `present` drops
  the frame, `poll_event` returns 0, and `now_ms` reads the clock, so a graphics
  program instantiates and runs there without drawing. The playground nudges
  graphics programs to "Run in new tab".
- **Input forwarding.** In the tab, the main thread listens for keyboard and
  pointer events on the canvas element, maps them to logical pixels, and posts
  them to the worker, which enqueues them for `poll_event`.
- **Lifetime.** The worker lives in the tab, so closing the tab tears down the
  program, which is already how the runner tab works.

## Language surface (a separate layer, built per language)

The import surface above is the host boundary. How a program in each language
reaches it is a second layer, built once per language, and is not part of this
ABI.

- **C.** `<skjcanvas.h>` declares the `__skj_canvas_*` externs and the present
  and input helpers; `<skjgfx.h>` adds the shared drawing library over a
  caller-owned buffer; `<canvas2d.h>` adds the web-Canvas-2D engine and the
  requestAnimationFrame loop. A C program can draw by hand with `skj_gfx_*` and
  `skj_present`, or use the retained `c2d_*` context and `c2d_request_frame`.
  The most direct fit, built.
- **BASIC.** The `Canvas` module (`pages/playground/canvas.bas`; BASIC modules
  are `FROM M IMPORT` / `IMPORT M` over a `.a` of `.o` plus a `.bmi` interface)
  whose `EXPORT DECLARE PROC ... EXTERNAL` bindings reach the `c2d_*` engine,
  named in the web-Canvas spirit. BASIC now has a procedure type (`PROC(...)` +
  `@name`, see `doc/languages/basic.md`), so `RequestFrame(@Draw)` passes a real
  code pointer and the requestAnimationFrame loop works as in C and Pascal.
  Built.
- **Pascal.** The `canvas` unit (`pages/playground/canvas.pas`) wraps the engine
  behind web-Canvas names (Screen, FillStyle, FillRect, BeginPath, Arc, Fill,
  RequestFrame, ...). Its implementation imports the engine's `c2d_*` entry
  points as `external cdecl` routines. Pascal has procedural types and
  `@routine`, so `RequestFrame(@Draw)` passes a real code pointer the engine
  calls each frame, matching requestAnimationFrame. The unit archive also holds
  the engine objects (canvas2d, skjgfx), so the linker pulls the engine when a
  program draws. Built.
- **MooScript, TinScheme.** A unit, builtins, or runtime functions in the same
  spirit, if these languages grow a canvas surface.

A single software framebuffer library written in C and reused by each language's
runtime avoids writing the drawing code five times. Only the surface syntax
differs per language; the host still sees nothing but `present`. This library is
built: `runtime/skjgfx.c` with `<skjgfx.h>`, drawing on a caller-owned
`SkjGfx` (an RGBA8888 buffer plus its width and height). It covers clear,
set/get pixel, horizontal/vertical/Bresenham lines, rectangle outline and fill,
circle outline and fill, and an opaque blit. It has no host import, so it links
on every target, not only wasm; the program shows the result by handing the same
buffer to `present`. Text is not in it yet (it needs a bitmap font table, a
later addition). C, Pascal, and BASIC all use it today through their canvas
surfaces.

## Security and sandbox

The canvas seam is more imports under the same trust model as the WASI shim. The
host reads only the guest's own linear memory, bounds checked on every
`present`. It never exposes host memory to the guest. Input is plain data the
guest reads from its own memory through `poll_event`. There is no file,
network, or clipboard access on this seam.

## Open questions

- RESOLVED (increment 2): the entry contract is the presence of an exported
  `skj_frame`. `main` runs first and returns without `proc_exit`; if the module
  exports `skj_frame`, the host drives it per frame. No separate `skj_init`.
- Per-language export of the frame callback: largely resolved by the canvas2d
  engine owning the exported `skj_frame` and dispatching to a registered
  requestAnimationFrame callback, so a program never defines the export itself.
  C, Pascal, and BASIC register the callback through a function pointer,
  `@routine`, or `@name` respectively, each a bare code pointer.
- Whether `configure` is needed in increment 1 or only arrives with input, since
  `present` already carries a size.
- A text and simple-shapes helper: ship it as guest-side C (portable, no host
  change) or add a few host primitives (less guest code, bigger boundary). The
  guest-side library is the better first answer.

## Increment plan

1. Backend prefix for the `skj_canvas` module. `present`. A C `skjcanvas.h` and
   one sample that draws a still image. The smallest end-to-end slice, fitting
   the current run model. DONE: the run worker reads the presented framebuffer
   and posts it as a frame; the runner tab draws it (the in-page runner points
   the user to the tab). Frames cross `postMessage` rather than an
   OffscreenCanvas for now, which keeps a fresh worker per run simple; the
   OffscreenCanvas path is an animation-time change. `check-canvas-present` and
   the "Canvas: Mandelbrot" C sample cover it.
2. `now_ms`, `poll_event`, and the exported `skj_frame` loop, with input
   forwarding from the tab. A per-language way to name the frame callback,
   starting with C. An animated, interactive sample. DONE: the module exports
   `skj_frame`; the run worker instantiates, runs `_start` (main, which returns
   without proc_exit for a frame program), and if `skj_frame` is exported drives
   it on a `setTimeout(16)` tick (a worker has no `requestAnimationFrame`),
   stopping when it returns 0 or the tab closes. The presence of the `skj_frame`
   export is itself the "I animate, do not run to exit" signal, so no separate
   `skj_init` is needed; the self-hosted linker keeps the export with
   `--export-if-defined skj_frame`, which the playground passes for a single-file
   link. The in-page runner, having no canvas, reports that a frame program needs
   the tab. `check-canvas-frame` and the "Canvas: bouncing box" C sample cover
   it.
3. The shared software framebuffer library, and the BASIC and Pascal surfaces
   over it. IN PROGRESS: the library (`runtime/skjgfx.c`, `<skjgfx.h>`) and the
   web-Canvas-2D engine over it (`runtime/canvas2d.c`, `<canvas2d.h>`) are built
   and archived with the C runtime; the C surface and the "Canvas: shapes
   (skjgfx)" and "Canvas: 2D context" samples use them, guarded by
   `check-canvas-gfx` and `check-canvas2d`. The Pascal `canvas` unit is built
   too (`pages/playground/canvas.pas`, `check-canvas-pascal`): the page gunzips
   its archive and stages it so the in-browser compiler resolves `uses canvas`
   and the linker pulls the engine (which it does only when a program draws, so a
   non-canvas Pascal program is unaffected). The BASIC `Canvas` module is built
   the same way (`pages/playground/canvas.bas`, `check-canvas-basic`): a BASIC
   procedure value (`@Draw`) drives the requestAnimationFrame callback, and the
   `PROC(...)` parameter crosses the module boundary as the `.bmi` `proc` value
   class. Remaining: a bitmap-font text helper (`fill_text` is a stub), and a
   WASM-backend fix to emit a zero-initialized static as reserved memory rather
   than a stored zero data segment (today the engine's framebuffer is capped at
   480x360 so a canvas module stays a couple of MB rather than 4+).
4. Optional: the WasmFX continuation path for a guest-owned loop on capable
   engines, and host-side drawing primitives if they prove worth the larger
   boundary.
