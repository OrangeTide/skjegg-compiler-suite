#!/bin/sh
# run-canvas2d.sh - verify the Canvas-2D engine <canvas2d.h> (increment 3) end
# to end: compile a C program that draws and animates with it, link it against
# the C archive with --export-if-defined skj_frame (the engine owns that
# export), and drive the requestAnimationFrame loop under deno, checking the
# presented pixels.
#
# Needs deno; skips cleanly without it.
#
# Env: CC (skj-cc-wasm), LD (skj-ld-wasm), CA (wasm libc archive), OUTDIR.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
CC="${CC:-$ROOT/build/skj-cc-wasm}"
LD="${LD:-$ROOT/build/skj-ld-wasm}"
CA="${CA:-$ROOT/build/wasm-selfhost/rt/c.a}"
OUTDIR="${OUTDIR:-$ROOT/build/canvas2d}"

if ! command -v deno >/dev/null 2>&1; then
    echo "run-canvas2d: deno not found, skipping"
    exit 0
fi

mkdir -p "$OUTDIR"
"$CC" -I"$ROOT/include" -o "$OUTDIR/c2d.o" "$HERE/canvas2d.c"
"$LD" --export-if-defined skj_frame -o "$OUTDIR/c2d.wasm" "$OUTDIR/c2d.o" "$CA"
deno run --allow-read "$HERE/canvas2d-check.js" "$ROOT" "$OUTDIR/c2d.wasm"
