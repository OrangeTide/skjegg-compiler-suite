#!/bin/sh
# run-canvas-gfx.sh - verify the shared software framebuffer <skjgfx.h>
# (increment 3) end to end: compile a C program that draws with it and presents
# the result, link it against the C archive (so the linker must pull skjgfx from
# c.a), and check the presented pixels under deno.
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
OUTDIR="${OUTDIR:-$ROOT/build/canvas-gfx}"

if ! command -v deno >/dev/null 2>&1; then
    echo "run-canvas-gfx: deno not found, skipping"
    exit 0
fi

mkdir -p "$OUTDIR"
"$CC" -I"$ROOT/include" -o "$OUTDIR/gfx.o" "$HERE/canvas-gfx.c"
"$LD" -o "$OUTDIR/gfx.wasm" "$OUTDIR/gfx.o" "$CA"
deno run --allow-read "$HERE/canvas-gfx-check.js" "$ROOT" "$OUTDIR/gfx.wasm"
