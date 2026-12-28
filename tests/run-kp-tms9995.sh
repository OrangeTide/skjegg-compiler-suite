#!/bin/sh
# run-kp-tms9995.sh - compile each tests/kp-tms9995/*.kp with skj-kpc-tms9995,
# assemble and link it into a flat image with skj-as-tms9995, run it on the
# TMS9995 interpreter, and diff stdout against the .expected file.
#
# Like run-pc-tms9995.sh, this is a tailored runner: the assembler is also the
# linker and the interpreter loads the flat image directly.  The Kobold runtime
# (kp_rt_tms9995.c) is C, compiled by skj-cc-tms9995; the shared crt
# (start_tms9995.S) supplies the reset vector, the _start that calls main, and
# the 32-bit integer helpers (__mulsi3/__divsi3/...) the integer pair ops call,
# and io_tms9995.S supplies the console write/exit.
#
# This is the minimal-proof Kobold tier (integers, strings, control flow,
# recursion): a Kobold `integer` is 32-bit, carried as a register pair on this
# 16-bit machine.  The managed heap (dynamic arrays, maps, coroutines) is not
# part of the tier yet.
#
# Environment (all have defaults):
#   KPCBIN  - skj-kpc-tms9995  (default build/skj-kpc-tms9995)
#   CCBIN   - skj-cc-tms9995   (default build/skj-cc-tms9995, for the C runtime)
#   ASM     - skj-as-tms9995   (default build/skj-as-tms9995)
#   START   - the crt source   (default runtime/start_tms9995.S)
#   IO      - console I/O       (default runtime/io_tms9995.S)
#   RT      - the Kobold runtime C source (default runtime/kp_rt_tms9995.c)
#   EMU     - the interpreter  (default build/tms9995)
#   OUTDIR  - scratch          (default build/kp-tms9995)

set -eu

HERE=$(dirname "$0")
ROOT=$(cd "$HERE/.." && pwd)
HERE="$HERE/kp-tms9995"

KPCBIN="${KPCBIN:-$ROOT/build/skj-kpc-tms9995}"
CCBIN="${CCBIN:-$ROOT/build/skj-cc-tms9995}"
ASM="${ASM:-$ROOT/build/skj-as-tms9995}"
START="${START:-$ROOT/runtime/start_tms9995.S}"
IO="${IO:-$ROOT/runtime/io_tms9995.S}"
RT="${RT:-$ROOT/runtime/kp_rt_tms9995.c}"
EMU="${EMU:-$ROOT/build/tms9995}"
OUTDIR="${OUTDIR:-$ROOT/build/kp-tms9995}"

mkdir -p "$OUTDIR"

# Compile the C runtime to assembly once.
RT_ASM="$OUTDIR/kp_rt_tms9995.s"
"$CCBIN" -o "$RT_ASM" "$RT"

# Compile the managed-string runtime (allocator + ARC + string ops) once.
HEAP="${HEAP:-$ROOT/runtime/kp_heap_tms9995.c}"
HEAP_ASM="$OUTDIR/kp_heap_tms9995.s"

# The coroutine context switch is hand-written assembly, assembled directly.
COSW="${COSW:-$ROOT/runtime/co_switch_tms9995.S}"
"$CCBIN" -o "$HEAP_ASM" "$HEAP"

# Compile soft64.c (the 64-bit integer helpers) once: the int64 corpus prints a
# full 64-bit value through io_write_int64, whose 64-bit divide/modulo call
# __udivdi3/__umoddi3.  Harmless (unreferenced) for the integer-only tests.
SOFT64="${SOFT64:-$ROOT/runtime/soft64.c}"
SOFT64_ASM="$OUTDIR/soft64.s"
"$CCBIN" -o "$SOFT64_ASM" "$SOFT64"

# Compile the soft-float library and the %g real formatter once, for the real
# corpus (io_write_real -> __fmt_greal -> the f64 helpers).  skj-as-tms9995
# dead-strips every unreferenced function, so a program that prints no real
# links none of this and keeps its tiny image.
SOFTFLOAT="${SOFTFLOAT:-$ROOT/runtime/softfloat.c}"
SOFTFLOAT_ASM="$OUTDIR/softfloat.s"
"$CCBIN" -o "$SOFTFLOAT_ASM" "$SOFTFLOAT"
NUMFMT="${NUMFMT:-$ROOT/libc/numfmt.c}"
NUMFMT_ASM="$OUTDIR/numfmt.s"
"$CCBIN" -Ilibc -o "$NUMFMT_ASM" "$NUMFMT"

fail=0
pass=0

for src in "$HERE"/*.kp; do
    [ -f "$src" ] || continue
    name=$(basename "$src" .kp)
    expected="$HERE/$name.expected"
    [ -f "$expected" ] || continue
    expect_rc=0
    [ -f "$HERE/$name.exitcode" ] && expect_rc=$(cat "$HERE/$name.exitcode")

    asm="$OUTDIR/$name.s"
    bin="$OUTDIR/$name.bin"
    got="$OUTDIR/$name.out"

    set +e
    "$KPCBIN" "$src" -o "$asm" 2>/dev/null
    if [ $? -ne 0 ]; then
        printf 'FAIL  %s (compile error)\n' "$name"
        fail=$((fail + 1)); set -e; continue
    fi
    "$ASM" -o "$bin" "$START" "$IO" "$RT_ASM" "$HEAP_ASM" "$COSW" "$SOFT64_ASM" \
        "$SOFTFLOAT_ASM" "$NUMFMT_ASM" "$asm" 2>/dev/null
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
