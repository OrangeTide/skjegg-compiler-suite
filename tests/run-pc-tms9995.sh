#!/bin/sh
# run-pc-tms9995.sh - compile each tests/pascal_*.pas with skj-pc-tms9995,
# assemble it together with the TMS9995 crt, console I/O and the Pascal runtime
# into a flat image, run it on the in-tree interpreter, and compare stdout
# (.expected) and the exit code (.exitcode or .expect, default 0) against the
# fixtures.  A .input file is fed on stdin.
#
# Like run-cc-tms9995.sh, this is a tailored runner: the assembler is also the
# linker and the interpreter loads the flat image directly.  The Pascal runtime
# (pascal_rt.c) and the 64-bit integer helpers (soft64.c) are C, compiled by
# skj-cc-tms9995; the soft-float library is linked only when a program uses it.
#
#   PCBIN   - skj-pc-tms9995   (default build/skj-pc-tms9995)
#   CCBIN   - skj-cc-tms9995   (default build/skj-cc-tms9995, for the C runtime)
#   ASM     - skj-as-tms9995   (default build/skj-as-tms9995)
#   START   - the crt source   (default runtime/start_tms9995.S)
#   IO      - console I/O       (default runtime/io_tms9995.S)
#   PRT     - the Pascal runtime C source (default runtime/pascal_rt.c)
#   RTC     - the 64-bit integer helpers (default runtime/soft64.c)
#   FLOAT_RTC - the soft-float library, linked only when used (softfloat.c)
#   EMU     - the interpreter  (default build/tms9995)
#   OUTDIR  - scratch          (default build/pc-tms9995)
#   EXCLUDE - space-separated test names to skip

set -eu

HERE=$(dirname "$0")
ROOT=$(cd "$HERE/.." && pwd)
PCBIN="${PCBIN:-$ROOT/build/skj-pc-tms9995}"
CCBIN="${CCBIN:-$ROOT/build/skj-cc-tms9995}"
ASM="${ASM:-$ROOT/build/skj-as-tms9995}"
START="${START:-$ROOT/runtime/start_tms9995.S}"
IO="${IO:-$ROOT/runtime/io_tms9995.S}"
PRT="${PRT:-$ROOT/runtime/pascal_rt.c}"
RTC="${RTC:-$ROOT/runtime/soft64.c}"
FLOAT_RTC="${FLOAT_RTC:-$ROOT/runtime/softfloat.c}"
EMU="${EMU:-$ROOT/build/tms9995}"
OUTDIR="${OUTDIR:-$ROOT/build/pc-tms9995}"
EXCLUDE="${EXCLUDE:-}"
mkdir -p "$OUTDIR"

if [ ! -x "$PCBIN" ]; then
    echo "ERROR: $PCBIN not found"
    exit 1
fi

# Compile a C runtime source to assembly with skj-cc-tms9995.
compile_c() {   # $1: .c path -> echoes the .s path
    rtbase=$(basename "$1" .c)
    rtasm="$OUTDIR/rt_$rtbase.s"
    if ! "$CCBIN" -o "$rtasm" "$1" 2>"$OUTDIR/rt_$rtbase.err"; then
        echo "ERROR: compiling runtime $1 failed:" >&2
        cat "$OUTDIR/rt_$rtbase.err" >&2
        exit 1
    fi
    echo "$rtasm"
}
PRT_ASM=$(compile_c "$PRT")
RT_ASM=$(compile_c "$RTC")
FLOAT_ASM=$(compile_c "$FLOAT_RTC")

fail=0
pass=0

for src in "$HERE"/pascal_*.pas; do
    [ -f "$src" ] || continue
    name=$(basename "$src" .pas)
    case " $EXCLUDE " in
        *" $name "*)
            printf 'SKIP  %s (excluded)\n' "$name"
            continue ;;
    esac

    expected="$HERE/$name.expected"
    [ -f "$expected" ] || continue          # a corpus program with a checked stdout
    expect_rc=0
    [ -f "$HERE/$name.exitcode" ] && expect_rc=$(cat "$HERE/$name.exitcode")
    [ -f "$HERE/$name.expect" ]   && expect_rc=$(cat "$HERE/$name.expect")

    asm="$OUTDIR/$name.s"
    bin="$OUTDIR/$name.bin"
    got="$OUTDIR/$name.out"

    set +e
    "$PCBIN" -o "$asm" "$src" 2>/dev/null
    if [ $? -ne 0 ]; then
        printf 'FAIL  %s (compile error)\n' "$name"
        fail=$((fail + 1)); set -e; continue
    fi
    link_rt="$RT_ASM"
    if grep -q '__skj_' "$asm" "$PRT_ASM"; then
        link_rt="$RT_ASM $FLOAT_ASM"
    fi
    "$ASM" -o "$bin" "$START" "$IO" "$PRT_ASM" $link_rt "$asm" 2>/dev/null
    if [ $? -ne 0 ]; then
        printf 'FAIL  %s (assemble error)\n' "$name"
        fail=$((fail + 1)); set -e; continue
    fi
    if [ -f "$HERE/$name.input" ]; then
        "$EMU" "$bin" <"$HERE/$name.input" >"$got" 2>/dev/null
    else
        "$EMU" "$bin" </dev/null >"$got" 2>/dev/null
    fi
    rc=$?
    set -e

    if [ "$rc" -eq "$expect_rc" ] && diff -q "$expected" "$got" >/dev/null 2>&1; then
        printf 'PASS  %s\n' "$name"
        pass=$((pass + 1))
    else
        printf 'FAIL  %s (exit %d, want %d; stdout diff)\n' "$name" "$rc" "$expect_rc"
        fail=$((fail + 1))
    fi
done

printf '\n%d passed, %d failed\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
