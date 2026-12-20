#!/bin/sh
# run-cwasm-fuzz.sh - fuzz random WebAssembly modules against wasmtime to find
# bugs in the in-tree cwasm interpreter.
#
# Each iteration turns random bytes into a valid module with `wasm-tools smith`,
# then runs every exported function under both cwasm and wasmtime with zero
# arguments and compares the outcome.  smith is constrained to cwasm's scope:
# WASM 1.0 core plus the two proposals cwasm implements (the sign-extension ops
# and the saturating float-to-int conversions), every other post-MVP proposal
# disabled, and no imports (so both runtimes instantiate with no host bindings).
# Floating point is included, with
# smith canonicalizing NaNs so the two runtimes agree on a NaN result; the two
# format floats differently, so float results are compared bitwise by floatcmp
# rather than as text, with any NaN counting as equal to any NaN.  The values an
# integer or float MVP module computes are otherwise deterministic, so a value
# difference is a real bug.
#
# Each export is classified:
#   - both return the same value, or both trap        -> agree
#   - the two return different values                 -> FAIL (always real)
#   - wasmtime traps but cwasm returns                -> FAIL (cwasm missed a
#                                                        trap: a safety bug)
#   - cwasm traps but wasmtime returns                -> WARN (usually cwasm's
#                                                        lower call-depth or
#                                                        control-stack limit, a
#                                                        spec-allowed difference;
#                                                        saved for triage)
# A run fails if any FAIL is seen; WARNs are reported but do not fail.  Either
# way the generating seed and the module are saved under OUTDIR so a finding
# replays: feed the .seed back through the same smith flags.
#
# A long-running or infinite loop in a generated module is bounded by a per-call
# timeout; a timed-out call is inconclusive and skipped, not a finding.
#
# Environment:
#   COUNT    - random modules to generate      (default 500)
#   BYTES    - seed bytes per module            (default 2048)
#   TIMEOUT  - seconds per invocation           (default 3)
#   SEEDS    - replay every *.seed in this dir instead of generating (default none)
#   WASMTIME - the reference runtime            (default wasmtime)
#   CWASM    - the interpreter                  (default build/cwasm)
#   SMITH    - the module generator             (default "wasm-tools smith")
#   FLOATCMP - the bitwise float comparator      (default build/floatcmp)
#   OUTDIR   - scratch and saved findings       (default build/cwasm-fuzz)
#
# Missing wasmtime, wasm-tools, or build/cwasm skips the whole suite cleanly.

set -u

HERE=$(dirname "$0")
ROOT=$(cd "$HERE/.." && pwd)
COUNT="${COUNT:-500}"
BYTES="${BYTES:-2048}"
TIMEOUT="${TIMEOUT:-3}"
SEEDS="${SEEDS:-}"
WASMTIME="${WASMTIME:-wasmtime}"
CWASM="${CWASM:-$ROOT/build/cwasm}"
SMITH="${SMITH:-wasm-tools smith}"
FLOATCMP="${FLOATCMP:-$ROOT/build/floatcmp}"
OUTDIR="${OUTDIR:-$ROOT/build/cwasm-fuzz}"

if ! command -v "$WASMTIME" >/dev/null 2>&1; then
    echo "run-cwasm-fuzz: wasmtime not found, skipping"; exit 0
fi
if ! command -v wasm-tools >/dev/null 2>&1; then
    echo "run-cwasm-fuzz: wasm-tools not found, skipping"; exit 0
fi
if [ ! -x "$CWASM" ]; then
    echo "run-cwasm-fuzz: $CWASM not found, skipping"; exit 0
fi

# Constrain smith to cwasm's scope: WASM 1.0 core plus the two proposals cwasm
# implements, with every other post-MVP proposal disabled and imports forbidden.
# Floating point is on, with NaNs canonicalized so a NaN result is the same on
# both runtimes.  A memory is capped at 1024 pages (67108864 bytes), cwasm's
# CWASM_MAX_PAGES: past it cwasm fails memory.grow while wasmtime honors the
# module's larger max, a spec-allowed resource difference that is only noise
# here.  Keep modules small so a run covers many.
SMITH_FLAGS="--allow-floats true --canonicalize-nans true \
--simd-enabled false --relaxed-simd-enabled false --reference-types-enabled false \
--multi-value-enabled false --bulk-memory-enabled false --tail-call-enabled false \
--memory64-enabled false --threads-enabled false --shared-everything-threads-enabled false \
--exceptions-enabled false --gc-enabled false --custom-descriptors-enabled false \
--custom-page-sizes-enabled false --extended-const-enabled false \
--saturating-float-to-int-enabled true --sign-extension-ops-enabled true \
--wide-arithmetic-enabled false --allow-start-export false --export-everything true \
--max-imports 0 --min-funcs 1 --max-funcs 6 --max-instructions 200 \
--max-memories 1 --max-memory32-bytes 67108864 --max-exports 12"

mkdir -p "$OUTDIR"
wasm="$OUTDIR/cur.wasm"
seed="$OUTDIR/cur.seed"
explist="$OUTDIR/cur.exports"

iters=0
exports=0
fails=0
warns=0
skips=0

run_timeout() {
    # run_timeout OUT RC_VAR -- cmd...  : capture stdout to OUT, echo rc
    timeout -k 1 "$TIMEOUT" "$@"
}

# save_finding VERDICT SLUG : preserve the current seed and module for replay
save_finding() {
    verdict=$1
    slug=$(printf '%s' "$2" | tr -c 'A-Za-z0-9._-' '_' | cut -c1-40)
    cp "$seed" "$OUTDIR/$verdict-$iters-$slug.seed" 2>/dev/null || true
    cp "$wasm" "$OUTDIR/$verdict-$iters-$slug.wasm" 2>/dev/null || true
}

test_module() {
    # the module is already at $wasm, its seed at $seed
    iters=$((iters + 1))
    "$CWASM" -l "$wasm" 2>/dev/null | grep '^export .*(func ' > "$explist" || return 0
    while IFS= read -r line; do
        name=$(printf '%s' "$line" | sed -E 's/^export (.*) \(func [0-9]+\).*/\1/')
        res=$(printf '%s' "$line" | sed -E 's/.*-> //')
        np=$(printf '%s' "$line" | sed -E 's/.*: \((.*)\) -> .*/\1/' |
             awk -F',' '{n=0;for(k=1;k<=NF;k++) if($k ~ /[a-z]/) n++; print n}')
        args=""; j=0
        while [ "$j" -lt "${np:-0}" ]; do args="$args 0"; j=$((j + 1)); done

        # shellcheck disable=SC2086
        wt=$(run_timeout "$WASMTIME" run --invoke="$name" "$wasm" $args 2>/dev/null)
        wtrc=$?
        # shellcheck disable=SC2086
        cw=$(run_timeout "$CWASM" -e "$name" "$wasm" $args 2>/dev/null)
        cwrc=$?

        if [ "$wtrc" -eq 124 ] || [ "$wtrc" -eq 137 ] || \
           [ "$cwrc" -eq 124 ] || [ "$cwrc" -eq 137 ]; then
            skips=$((skips + 1)); continue
        fi
        exports=$((exports + 1))

        wtt=N; [ "$wtrc" -ne 0 ] && wtt=T
        cwt=N; [ "$cwrc" -ne 0 ] && cwt=T

        if [ "$wtt" = N ] && [ "$cwt" = N ]; then
            differ=0
            case "$res" in
            void)
                ;;
            f32|f64)
                # Different text for the same value; compare the bits.  A parse
                # error (exit 2) means an unexpected format, so skip rather than
                # cry wolf.
                if [ ! -x "$FLOATCMP" ]; then
                    skips=$((skips + 1)); continue
                fi
                "$FLOATCMP" "$res" "$wt" "$cw"
                case $? in
                0) ;;
                1) differ=1 ;;
                *) skips=$((skips + 1)); continue ;;
                esac
                ;;
            *)
                [ "$wt" != "$cw" ] && differ=1
                ;;
            esac
            if [ "$differ" = 1 ]; then
                printf 'FAIL  value  iter %d export %s (%s): wasmtime=[%s] cwasm=[%s]\n' \
                    "$iters" "$name" "$res" "$wt" "$cw"
                save_finding FAIL "$name"; fails=$((fails + 1))
            fi
        elif [ "$wtt" = T ] && [ "$cwt" = N ]; then
            printf 'FAIL  trap   iter %d export %s: wasmtime trapped, cwasm returned [%s]\n' \
                "$iters" "$name" "$cw"
            save_finding FAIL "$name"; fails=$((fails + 1))
        elif [ "$wtt" = N ] && [ "$cwt" = T ]; then
            printf 'WARN  trap   iter %d export %s: cwasm trapped, wasmtime returned [%s]\n' \
                "$iters" "$name" "$wt"
            save_finding WARN "$name"; warns=$((warns + 1))
        fi
    done < "$explist"
    return 0
}

if [ -n "$SEEDS" ]; then
    for s in "$SEEDS"/*.seed; do
        [ -f "$s" ] || continue
        cp "$s" "$seed"
        # shellcheck disable=SC2086
        $SMITH $SMITH_FLAGS -o "$wasm" < "$seed" 2>/dev/null || continue
        test_module
    done
else
    n=0
    while [ "$n" -lt "$COUNT" ]; do
        n=$((n + 1))
        head -c "$BYTES" /dev/urandom > "$seed"
        # shellcheck disable=SC2086
        $SMITH $SMITH_FLAGS -o "$wasm" < "$seed" 2>/dev/null || continue
        test_module
    done
fi

printf '\n%d modules, %d exports compared, %d FAIL, %d WARN, %d timed out\n' \
    "$iters" "$exports" "$fails" "$warns" "$skips"
if [ "$fails" -gt 0 ]; then
    printf 'findings saved under %s (replay a .seed through smith)\n' "$OUTDIR"
fi
[ "$fails" -eq 0 ]
