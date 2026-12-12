#!/bin/sh
# run-canvas-basic.sh - verify the BASIC `Canvas` module (increment 3) end to
# end: compile a BASIC program that imports it, link against the canvas module
# archive (pulling the C engine), and drive the requestAnimationFrame loop under
# deno, checking the presented pixels with the shared canvas2d checker.
#
# Guards the whole BASIC canvas chain: `IMPORT Canvas` resolving the module, the
# EXTERNAL routines reaching the C engine, a BASIC procedure value driving the
# frame loop, and the engine's skj_frame export surviving the link.
#
# Needs deno; skips cleanly without it.
#
# Env: BCBIN (skj-bc-wasm), CCBIN (skj-cc-wasm), LD (skj-ld-wasm),
#      CANVAS_A (the canvas module archive), OUTDIR.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
BCBIN="${BCBIN:-$ROOT/build/skj-bc-wasm}"
CCBIN="${CCBIN:-$ROOT/build/skj-cc-wasm}"
LD="${LD:-$ROOT/build/skj-ld-wasm}"
CANVAS_A="${CANVAS_A:-$ROOT/build/wasm-selfhost/basic-canvas.a}"
OUTDIR="${OUTDIR:-$ROOT/build/canvas-basic}"

if ! command -v deno >/dev/null 2>&1; then
    echo "run-canvas-basic: deno not found, skipping"
    exit 0
fi

mkdir -p "$OUTDIR"
# the module archive must sit beside the source (the import path includes ".")
# under the module's own name, so `IMPORT Canvas` resolves to Canvas.a
cp "$CANVAS_A" "$OUTDIR/Canvas.a"
cp "$HERE/canvas-basic.bas" "$OUTDIR/canvas-basic.bas"
"$CCBIN" -DSKJ_LIBC_FLOAT -c -o "$OUTDIR/basic_rt.o" "$ROOT/runtime/basic_rt.c"
"$CCBIN" -c -o "$OUTDIR/arena_wasm.o" "$ROOT/runtime/arena_wasm.c"
( cd "$OUTDIR" && "$BCBIN" -o cb.o canvas-basic.bas )
"$LD" --export-if-defined skj_frame -o "$OUTDIR/cb.wasm" "$OUTDIR/cb.o" \
      "$OUTDIR/Canvas.a" "$OUTDIR/basic_rt.o" "$OUTDIR/arena_wasm.o"
deno run --allow-read "$HERE/canvas2d-check.js" "$ROOT" "$OUTDIR/cb.wasm"
