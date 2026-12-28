#!/bin/sh
# run-cc-tms9995.sh - compile each tests/cc_*.c with skj-cc-tms9995, assemble it
# together with the TMS9995 crt into a flat image, run it on the in-tree
# interpreter, and compare the exit code against the .exitcode fixture.
#
# The TMS9995 toolchain differs from the hosted targets: the assembler is also
# the linker (it reads the crt and the program and writes one flat image), and
# the interpreter loads that image directly, so this is a tailored runner rather
# than a configuration of run-cc-tests.sh.
#
#   CCBIN   - skj-cc-tms9995         (default build/skj-cc-tms9995)
#   ASM     - skj-as-tms9995         (default build/skj-as-tms9995)
#   START   - the crt source         (default runtime/start_tms9995.S)
#   RTC     - runtime C sources compiled and linked into every program
#             (default the 64-bit integer helpers soft64.c; space-separated)
#   FLOAT_RTC - runtime C sources linked only into a program that uses
#             soft-float, i.e. whose assembly calls a __skj_ helper (default
#             the soft-float library softfloat.c; space-separated).  Gating it
#             per program keeps the ~43 KiB library out of the integer tests,
#             which must fit below the 0xF000 on-chip region.
#   EMU     - the interpreter        (default build/tms9995)
#   OUTDIR  - scratch for .s/images  (default build/cc-tms9995)
#   EXCLUDE - space-separated test names to skip (the features not yet lowered:
#             long, long long, float, struct-by-value, varargs)

set -eu

HERE=$(dirname "$0")
ROOT=$(cd "$HERE/.." && pwd)
CCBIN="${CCBIN:-$ROOT/build/skj-cc-tms9995}"
ASM="${ASM:-$ROOT/build/skj-as-tms9995}"
START="${START:-$ROOT/runtime/start_tms9995.S}"
EMU="${EMU:-$ROOT/build/tms9995}"
OUTDIR="${OUTDIR:-$ROOT/build/cc-tms9995}"
EXCLUDE="${EXCLUDE:-}"
RTC="${RTC:-$ROOT/runtime/soft64.c}"
FLOAT_RTC="${FLOAT_RTC:-$ROOT/runtime/softfloat.c}"
VA_RTC="${VA_RTC:-$ROOT/runtime/va_tms9995.c}"
mkdir -p "$OUTDIR"

if [ ! -x "$CCBIN" ]; then
    echo "ERROR: $CCBIN not found"
    exit 1
fi

# Compile the runtime C helpers (64-bit integer, later soft-float) to assembly
# once; every program links against them.
compile_rt() {   # $1: space-separated .c list -> echoes the .s list
    out=""
    for rtc in $1; do
        [ -f "$rtc" ] || continue
        rtbase=$(basename "$rtc" .c)
        rtasm="$OUTDIR/rt_$rtbase.s"
        if ! "$CCBIN" -o "$rtasm" "$rtc" 2>"$OUTDIR/rt_$rtbase.err"; then
            echo "ERROR: compiling runtime $rtc failed:" >&2
            cat "$OUTDIR/rt_$rtbase.err" >&2
            exit 1
        fi
        out="$out $rtasm"
    done
    echo "$out"
}
RT_ASM=$(compile_rt "$RTC")
FLOAT_ASM=$(compile_rt "$FLOAT_RTC")
VA_ASM=$(compile_rt "$VA_RTC")

fail=0
pass=0

for src in "$HERE"/cc_*.c; do
    [ -f "$src" ] || continue
    name=$(basename "$src" .c)
    case " $EXCLUDE " in
        *" $name "*)
            printf 'SKIP  %s (excluded)\n' "$name"
            continue ;;
    esac
    # A .experror test is a compile-failure fixture; those are target-neutral
    # and already covered by the hosted lanes, so skip them here.
    [ -f "$HERE/$name.experror" ] && continue
    exitcode_file="$HERE/$name.exitcode"
    [ -f "$exitcode_file" ] || continue

    expect_rc=$(cat "$exitcode_file")
    asm="$OUTDIR/$name.s"
    bin="$OUTDIR/$name.bin"

    set +e
    "$CCBIN" -o "$asm" "$src" 2>/dev/null
    if [ $? -ne 0 ]; then
        printf 'FAIL  %s (compile error)\n' "$name"
        fail=$((fail + 1))
        set -e
        continue
    fi
    # Link the soft-float library only when this program actually calls into
    # it, so the integer tests stay small enough to fit below 0xF000.
    link_rt="$RT_ASM"
    if grep -q '__skj_' "$asm"; then
        link_rt="$RT_ASM $FLOAT_ASM"
    fi
    # Link the varargs helper only when the program calls into it.
    if grep -q '__va_arg' "$asm"; then
        link_rt="$link_rt $VA_ASM"
    fi
    "$ASM" -o "$bin" "$START" $link_rt "$asm" 2>/dev/null
    if [ $? -ne 0 ]; then
        printf 'FAIL  %s (assemble error)\n' "$name"
        fail=$((fail + 1))
        set -e
        continue
    fi
    "$EMU" "$bin" >/dev/null 2>&1
    rc=$?
    set -e

    if [ "$rc" -eq "$expect_rc" ]; then
        printf 'PASS  %s (exit %d)\n' "$name" "$rc"
        pass=$((pass + 1))
    else
        printf 'FAIL  %s (exit %d, want %d)\n' "$name" "$rc" "$expect_rc"
        fail=$((fail + 1))
    fi
done

printf '\n%d passed, %d failed\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
