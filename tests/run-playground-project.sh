#!/bin/sh
# run-playground-project.sh - verify the playground's multi-file "Build project"
# data path against the real wasms and the real wasi-shim.
#
# It packs the compiler's own sources into a project bundle (the same gzipped
# JSON the browser fetches), then drives the exact worker logic under deno:
# parse the bundle, compile every unit with skj-cc.wasm, link the objects with
# skj-ld.wasm, and self-test by compiling a snippet with the freshly built
# compiler.  This is the browser "compile the compiler" path minus the
# postMessage plumbing, so it guards the bundle format and the shim's path
# handling, which the wasmtime-based check-selfhost-cc-wasm (a real filesystem)
# does not exercise.
#
# Needs deno (the only JS engine on hand that runs the shim and WebAssembly) and
# the self-hosted wasms; it skips cleanly when deno is absent.
#
# Env: SELFHOST_DIR, OUTDIR, SRCS (unit .c list), HDRS (header list).
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
SELFHOST_DIR="${SELFHOST_DIR:-$ROOT/build/wasm-selfhost}"
OUTDIR="${OUTDIR:-$ROOT/build/playground-project}"
SRCS="${SRCS:?set SRCS to the compiler source list}"
HDRS="${HDRS:?set HDRS to the header list}"

if ! command -v deno >/dev/null 2>&1; then
    echo "run-playground-project: deno not found, skipping"
    exit 0
fi

mkdir -p "$OUTDIR"
sh "$ROOT/pages/playground/gen-selfhost-bundle.sh" \
    "$OUTDIR/selfhost-cc.json" "$SRCS" "$HDRS"
deno run --allow-read "$HERE/playground-project-check.js" \
    "$ROOT" "$OUTDIR/selfhost-cc.json"
