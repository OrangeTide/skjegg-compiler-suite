#!/bin/sh
# run-kp-wasm-tests.sh - compile each tests/kp-wasm/*.kp with skj-kpc-wasm, link
# it against the Kobold WASM runtime with skj-ld-wasm, run it under wasmtime, and
# compare stdout against the .expected fixture and the exit code against
# .exitcode/.expect (stdin fed from a .input fixture when one exists).
#
# This is the WASM arm of the Kobold corpus: the Kobold front end (kpcom) composed
# with the shared WASM back end emits a relocatable object, and the linker ties it
# to the Kobold runtime (rt/kp.a, strings/arrays/maps/ARC/the guest heap over the
# WASI sbrk/write/read seam) plus the start object kp_start.o that carries main.
# It covers the core language the browser playground exercises; coroutines
# (start/bind/yield) and the libm transcendentals are out of the WASM v1, so the
# corpus here uses console I/O, integers, Int64, strings, records, maps, and
# dynamic arrays.
#
# Environment:
#   KPCBIN   - skj-kpc-wasm           (default build/skj-kpc-wasm)
#   LD       - skj-ld-wasm            (default build/skj-ld-wasm)
#   RT       - the Kobold runtime objects, linked after each test's object
#              (default build/wasm-selfhost/rt/kp_start.o build/wasm-selfhost/rt/kp.a)
#   WASMTIME - the wasm runtime       (default wasmtime)
#   OUTDIR   - where objects/.wasm land (default build/kp-wasm)
#   EXCLUDE  - space-separated test names to skip
#
# A missing wasmtime skips the whole suite cleanly (exit 0).

set -eu

HERE=$(dirname "$0")
ROOT=$(cd "$HERE/.." && pwd)
KPCBIN="${KPCBIN:-$ROOT/build/skj-kpc-wasm}"
LD="${LD:-$ROOT/build/skj-ld-wasm}"
RT="${RT:-$ROOT/build/wasm-selfhost/rt/kp_start.o $ROOT/build/wasm-selfhost/rt/kp.a}"
WASMTIME="${WASMTIME:-wasmtime}"
OUTDIR="${OUTDIR:-$ROOT/build/kp-wasm}"
EXCLUDE="${EXCLUDE:-}"
mkdir -p "$OUTDIR"

if [ ! -x "$KPCBIN" ]; then
    echo "ERROR: $KPCBIN not found"
    exit 1
fi
if ! command -v "$WASMTIME" >/dev/null 2>&1; then
    echo "run-kp-wasm-tests: wasmtime not found, skipping"
    exit 0
fi

fail=0
pass=0
skip=0

for src in "$HERE"/kp-wasm/*.kp; do
    [ -f "$src" ] || continue
    name=$(basename "$src" .kp)
    case " $EXCLUDE " in
        *" $name "*)
            printf 'SKIP  %s (excluded)\n' "$name"
            skip=$((skip + 1))
            continue ;;
    esac

    obj="$OUTDIR/$name.o"
    wasm="$OUTDIR/$name.wasm"
    out="$OUTDIR/$name.out"

    set +e
    "$KPCBIN" -o "$obj" "$src" 2>/dev/null
    if [ $? -ne 0 ]; then
        printf 'FAIL  %s (compile error)\n' "$name"
        fail=$((fail + 1)); set -e; continue
    fi
    # shellcheck disable=SC2086
    "$LD" -o "$wasm" "$obj" $RT 2>/dev/null
    if [ $? -ne 0 ]; then
        printf 'FAIL  %s (link error)\n' "$name"
        fail=$((fail + 1)); set -e; continue
    fi
    in=/dev/null
    [ -f "$HERE/kp-wasm/$name.input" ] && in="$HERE/kp-wasm/$name.input"
    "$WASMTIME" "$wasm" <"$in" >"$out" 2>/dev/null
    rc=$?
    set -e

    expect_rc=0
    [ -f "$HERE/kp-wasm/$name.exitcode" ] && expect_rc=$(cat "$HERE/kp-wasm/$name.exitcode")
    [ -f "$HERE/kp-wasm/$name.expect" ] && expect_rc=$(cat "$HERE/kp-wasm/$name.expect")
    if [ "$rc" -ne "$expect_rc" ]; then
        printf 'FAIL  %s (exit %d, want %d)\n' "$name" "$rc" "$expect_rc"
        fail=$((fail + 1))
        continue
    fi
    if [ -f "$HERE/kp-wasm/$name.expected" ] && ! diff -u "$HERE/kp-wasm/$name.expected" "$out"; then
        printf 'FAIL  %s (stdout mismatch)\n' "$name"
        fail=$((fail + 1))
        continue
    fi
    printf 'PASS  %s (exit %d)\n' "$name" "$rc"
    pass=$((pass + 1))
done

printf '\n%d passed, %d failed, %d skipped\n' "$pass" "$fail" "$skip"
[ "$fail" -eq 0 ]
