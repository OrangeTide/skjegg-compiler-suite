#!/bin/sh
# run-canvas-frame.sh - verify the canvas animation loop (increment 2) end to
# end: compile a C program that defines skj_frame and uses the now_ms/poll_event
# imports, link it with --export-if-defined so the host can call skj_frame, and
# drive the frame loop under deno, feeding input and checking the presented
# frame.
#
# Guards the now_ms/poll_event import prefix, the linker's optional-export flag,
# and the host-driven frame protocol.  Needs deno; skips cleanly without it.
#
# Env: CC (skj-cc-wasm), LD (skj-ld-wasm), CA (wasm libc archive), OUTDIR.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
CC="${CC:-$ROOT/build/skj-cc-wasm}"
LD="${LD:-$ROOT/build/skj-ld-wasm}"
CA="${CA:-$ROOT/build/wasm-selfhost/rt/c.a}"
OUTDIR="${OUTDIR:-$ROOT/build/canvas-frame}"

if ! command -v deno >/dev/null 2>&1; then
    echo "run-canvas-frame: deno not found, skipping"
    exit 0
fi

mkdir -p "$OUTDIR"
"$CC" -I"$ROOT/include" -o "$OUTDIR/frame.o" "$HERE/canvas-frame.c"
"$LD" --export-if-defined skj_frame -o "$OUTDIR/frame.wasm" "$OUTDIR/frame.o" "$CA"
deno run --allow-read "$HERE/canvas-frame-check.js" "$ROOT" "$OUTDIR/frame.wasm"
