#!/bin/sh
# run-canvas-present.sh - verify the canvas present-only path end to end: compile
# a C program that uses <skjcanvas.h>, link it, and run it under deno with a
# present stub that checks the framebuffer the host received.
#
# Guards the backend's __skj_canvas_ import prefix, the linker carrying the
# skj_canvas import through, and the shim/worker reading of guest memory.  Needs
# deno; skips cleanly without it.
#
# Env: CC (skj-cc-wasm), LD (skj-ld-wasm), CA (wasm libc archive), OUTDIR.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
CC="${CC:-$ROOT/build/skj-cc-wasm}"
LD="${LD:-$ROOT/build/skj-ld-wasm}"
CA="${CA:-$ROOT/build/wasm-selfhost/rt/c.a}"
OUTDIR="${OUTDIR:-$ROOT/build/canvas-present}"

if ! command -v deno >/dev/null 2>&1; then
    echo "run-canvas-present: deno not found, skipping"
    exit 0
fi

mkdir -p "$OUTDIR"
"$CC" -I"$ROOT/include" -o "$OUTDIR/canvas.o" "$HERE/canvas-present.c"
"$LD" -o "$OUTDIR/canvas.wasm" "$OUTDIR/canvas.o" "$CA"
deno run --allow-read "$HERE/canvas-present-check.js" "$ROOT" "$OUTDIR/canvas.wasm"
