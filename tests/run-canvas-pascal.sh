#!/bin/sh
# run-canvas-pascal.sh - verify the Pascal `canvas` unit (increment 3) end to
# end: compile a Pascal program that uses it, link against the canvas unit
# archive (pulling the C engine), and drive the requestAnimationFrame loop under
# deno, checking the presented pixels with the shared canvas2d checker.
#
# Guards the whole Pascal canvas chain: `uses canvas` resolving the unit, the
# wrappers reaching the C engine, a Pascal procedure value driving the frame
# loop, and the engine's skj_frame export surviving the link.
#
# Needs deno; skips cleanly without it.
#
# Env: PCBIN (skj-pc-wasm), LD (skj-ld-wasm), CANVAS_A (the canvas unit archive),
#      PRT (pascal_rt.o), WASIO (wasi_file.o), OUTDIR.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
PCBIN="${PCBIN:-$ROOT/build/skj-pc-wasm}"
LD="${LD:-$ROOT/build/skj-ld-wasm}"
CANVAS_A="${CANVAS_A:-$ROOT/build/wasm-selfhost/canvas.a}"
PRT="${PRT:-$ROOT/build/wasm-selfhost/rt/pascal_rt.o}"
WASIO="${WASIO:-$ROOT/build/wasm-selfhost/rt/wasi_file.o}"
OUTDIR="${OUTDIR:-$ROOT/build/canvas-pascal}"

if ! command -v deno >/dev/null 2>&1; then
    echo "run-canvas-pascal: deno not found, skipping"
    exit 0
fi

mkdir -p "$OUTDIR"
# the unit archive must sit beside the source (or on -U) so `uses canvas` resolves
cp "$CANVAS_A" "$OUTDIR/canvas.a"
cp "$HERE/canvas-pascal.pas" "$OUTDIR/canvas-pascal.pas"
( cd "$OUTDIR" && "$PCBIN" -o cp.o canvas-pascal.pas )
"$LD" --export-if-defined skj_frame -o "$OUTDIR/cp.wasm" "$OUTDIR/cp.o" \
      "$OUTDIR/canvas.a" "$PRT" "$WASIO"
deno run --allow-read "$HERE/canvas2d-check.js" "$ROOT" "$OUTDIR/cp.wasm"
