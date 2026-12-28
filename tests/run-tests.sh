#!/bin/sh
# run-tests.sh - run each build/<name> under qemu and check the exit
# status against the expected value encoded in tests/<name>.exitcode
# (one integer per file). Tests without an .exitcode file are run for
# their side effects (stdout) and only required to exit 0.
#
# A build/<name> binary is only run when a matching tests/<name>.* exists
# (a source file or a fixture); a binary with no fixture is a stray build
# (e.g. a one-off) and is skipped, not reported as a failing test. This
# script only runs binaries; building them is the Makefile's job.
#
# Usage: run-tests.sh [qemu-binary] [build-dir]

set -eu

# An explicitly empty first argument means "run the binary natively" (the target
# ELF is a host binary); only a missing argument falls back to qemu-m68k.  The
# run lines below expand an empty $QEMU to nothing, so the binary runs directly.
QEMU=${1-qemu-m68k}
HERE=$(dirname "$0")
ROOT=$(cd "$HERE/.." && pwd)
BUILDDIR=${2:-build}

fail=0
pass=0

for bin in "$ROOT"/"$BUILDDIR"/*; do
    [ -f "$bin" ] && [ -x "$bin" ] || continue
    name=$(basename "$bin")
    # test_* and *_test are host self-checking binaries (fpu/i64/ops/rng) that
    # run via their own make test-* targets, not cross binaries for this qemu.
    case $name in
        *.o|*.out|start*|skj-*|test_*|*_test) continue ;;
    esac
    # only a binary with a matching tests/<name>.* (source or fixture) is a
    # real test; skip a stray build so it is not a phantom failure
    has_fixture=0
    for f in "$HERE/$name".*; do
        [ -e "$f" ] && { has_fixture=1; break; }
    done
    [ "$has_fixture" -eq 1 ] || continue
    expect_file="$HERE/$name.exitcode"
    input_file="$HERE/$name.input"
    set +e
    if [ -f "$input_file" ]; then
        $QEMU "$bin" <"$input_file" >"$ROOT/$BUILDDIR/$name.out" 2>&1
    else
        # No input fixture: feed EOF so a guest that reads stdin (e.g.
        # coop_echo, driven for real by run-coop-read.sh) returns at once
        # instead of blocking on the runner's inherited stdin.
        $QEMU "$bin" </dev/null >"$ROOT/$BUILDDIR/$name.out" 2>&1
    fi
    rc=$?
    set -e
    if [ -f "$expect_file" ]; then
        want=$(cat "$expect_file")
    else
        want=0
    fi
    expected_file="$HERE/$name.expected"
    ok=1
    if [ "$rc" -ne "$want" ]; then
        ok=0
    fi
    if [ -f "$expected_file" ] && ! diff -q "$expected_file" "$ROOT/$BUILDDIR/$name.out" >/dev/null 2>&1; then
        ok=0
    fi
    if [ "$ok" -eq 1 ]; then
        printf 'PASS  %s\n' "$name"
        pass=$((pass + 1))
    else
        printf 'FAIL  %s (rc=%d, want %s)\n' "$name" "$rc" "$want"
        if [ -f "$expected_file" ]; then
            diff -u "$expected_file" "$ROOT/$BUILDDIR/$name.out" || true
        fi
        fail=$((fail + 1))
    fi
done

printf '\n%d passed, %d failed\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
