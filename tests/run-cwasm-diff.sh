#!/bin/sh
# run-cwasm-diff.sh - differential test of the in-tree cwasm interpreter against
# wasmtime, over the C compiler's own WASM output.
#
# For each tests/cc_*.c the WASM pipeline can build (skj-cc-wasm -c, then
# skj-ld-wasm against the varargs helper), the module runs under BOTH wasmtime
# and cwasm.  Each run is checked two ways:
#   - the differential: cwasm must agree with wasmtime on exit code and stdout;
#   - the oracle: each runtime must match the .exitcode fixture, and the
#     .expected stdout fixture when one exists.
#
# A differential mismatch (DIFF) means either a cwasm bug or a module whose
# behaviour our compiler left to the runtime, which is a compiler bug wasmtime
# happened to tolerate.  An oracle mismatch where both runtimes agree with each
# other but not with the fixture (ORACLE) means the compiler produced a module
# both runtimes run the same way, but not the way the test expects.  Either one
# fails the run.
#
# This lane is the cc corpus only: it is pure compute plus WASI stdio and
# proc_exit, which is what cwasm implements.  File I/O (Pascal named-file tests)
# and WasmFX stack switching (TinScheme continuations) are outside cwasm's WASM
# 1.0 scope and are left to the wasmtime lanes.
#
# Environment:
#   CCBIN    - skj-cc-wasm            (default build/skj-cc-wasm)
#   LD       - skj-ld-wasm            (default build/skj-ld-wasm)
#   WASMTIME - the reference runtime  (default wasmtime)
#   CWASM    - the interpreter        (default build/cwasm)
#   OUTDIR   - where objects/.wasm land (default build/cwasm-diff)
#   EXCLUDE  - space-separated test names to skip
#
# A missing wasmtime or cwasm skips the whole suite cleanly (exit 0), matching
# the other WASM lanes.

set -eu

HERE=$(dirname "$0")
ROOT=$(cd "$HERE/.." && pwd)
CCBIN="${CCBIN:-$ROOT/build/skj-cc-wasm}"
LD="${LD:-$ROOT/build/skj-ld-wasm}"
WASMTIME="${WASMTIME:-wasmtime}"
CWASM="${CWASM:-$ROOT/build/cwasm}"
OUTDIR="${OUTDIR:-$ROOT/build/cwasm-diff}"
EXCLUDE="${EXCLUDE:-}"
mkdir -p "$OUTDIR"

if [ ! -x "$CCBIN" ]; then
    echo "ERROR: $CCBIN not found"
    exit 1
fi
if ! command -v "$WASMTIME" >/dev/null 2>&1; then
    echo "run-cwasm-diff: wasmtime not found, skipping"
    exit 0
fi
if [ ! -x "$CWASM" ]; then
    echo "run-cwasm-diff: $CWASM not found, skipping"
    exit 0
fi

va="$OUTDIR/va_wasm.o"
"$CCBIN" -DSKJ_LIBC_FLOAT -c -o "$va" "$ROOT/runtime/va_wasm.c"

pass=0
diffs=0
oracle=0
buildfail=0
skip=0

for src in "$HERE"/cc_*.c; do
    [ -f "$src" ] || continue
    name=$(basename "$src" .c)
    case " $EXCLUDE " in
        *" $name "*)
            printf 'SKIP  %s (excluded)\n' "$name"
            skip=$((skip + 1))
            continue ;;
    esac
    [ -f "$HERE/$name.experror" ] && continue
    exitcode_file="$HERE/$name.exitcode"
    if [ ! -f "$exitcode_file" ]; then
        skip=$((skip + 1))
        continue
    fi
    expect_rc=$(cat "$exitcode_file")
    obj="$OUTDIR/$name.o"
    wasm="$OUTDIR/$name.wasm"

    set +e
    "$CCBIN" -DSKJ_LIBC_FLOAT -c -o "$obj" "$src" 2>/dev/null
    if [ $? -ne 0 ]; then
        printf 'BUILD %s (compile error)\n' "$name"
        buildfail=$((buildfail + 1)); set -e; continue
    fi
    "$LD" -o "$wasm" "$obj" "$va" 2>/dev/null
    if [ $? -ne 0 ]; then
        printf 'BUILD %s (link error)\n' "$name"
        buildfail=$((buildfail + 1)); set -e; continue
    fi

    "$WASMTIME" run "$wasm" </dev/null >"$OUTDIR/$name.wt" 2>/dev/null
    wt_rc=$?
    "$CWASM" "$wasm" </dev/null >"$OUTDIR/$name.cw" 2>/dev/null
    cw_rc=$?
    set -e

    if [ "$wt_rc" -ne "$cw_rc" ] || ! diff -q "$OUTDIR/$name.wt" "$OUTDIR/$name.cw" >/dev/null; then
        printf 'DIFF  %s (wasmtime exit %d, cwasm exit %d)\n' "$name" "$wt_rc" "$cw_rc"
        diff -u "$OUTDIR/$name.wt" "$OUTDIR/$name.cw" | sed 's/^/        /' || true
        diffs=$((diffs + 1))
        continue
    fi

    # The two runtimes agree; now hold that agreed result against the fixture.
    if [ "$wt_rc" -ne "$expect_rc" ]; then
        printf 'ORACLE %s (both exit %d, fixture wants %d)\n' "$name" "$wt_rc" "$expect_rc"
        oracle=$((oracle + 1))
        continue
    fi
    if [ -f "$HERE/$name.expected" ] && ! diff -u "$HERE/$name.expected" "$OUTDIR/$name.wt" >/dev/null; then
        printf 'ORACLE %s (stdout matches between runtimes but not the fixture)\n' "$name"
        oracle=$((oracle + 1))
        continue
    fi

    printf 'PASS  %s (exit %d)\n' "$name" "$wt_rc"
    pass=$((pass + 1))
done

printf '\n%d passed, %d diffs, %d oracle mismatches, %d build failures, %d skipped\n' \
    "$pass" "$diffs" "$oracle" "$buildfail" "$skip"
[ $((diffs + oracle + buildfail)) -eq 0 ]
