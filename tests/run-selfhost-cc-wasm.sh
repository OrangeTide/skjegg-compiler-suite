#!/bin/sh
# run-selfhost-cc-wasm.sh - build the C compiler itself with the browser
# toolchain, then use the result to compile and run a program.
#
# This is the headless proof of the playground's "compile the compiler" path: a
# multi-file build where the self-hosted skj-cc.wasm compiles every one of its
# own translation units to a WASM object and skj-ld.wasm links them into a fresh
# skj-cc.wasm, all under wasmtime instead of in a Web Worker.  The fresh compiler
# then compiles a small C program, which is linked and run, so the test proves
# the browser-built compiler is not just produced but correct.
#
# The same wasms, argv, and memfs hand-off run in the browser, so a pass here
# means the browser can do it too (subject to the browser's time and memory).
#
# Env:
#   SELFHOST_DIR - build/wasm-selfhost (holds skj-cc.wasm, skj-ld.wasm, rt/c.a)
#   WASMTIME     - the wasm runtime (default wasmtime)
#   OUTDIR       - scratch dir (default build/selfhost-cc-wasm)
#   SRCS         - the compiler's own source list (from the Makefile, so the
#                  test tracks selfhost_cc_srcs without a second copy)
#   CFLAGS       - the compile flags (the Makefile's selfhost flags plus -Icc -Icpp)
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
SELFHOST_DIR="${SELFHOST_DIR:-$ROOT/build/wasm-selfhost}"
WASMTIME="${WASMTIME:-wasmtime}"
OUTDIR="${OUTDIR:-$ROOT/build/selfhost-cc-wasm}"
SRCS="${SRCS:?set SRCS to the compiler source list}"
CFLAGS="${CFLAGS:-}"

if ! command -v "$WASMTIME" >/dev/null 2>&1; then
    echo "run-selfhost-cc-wasm: wasmtime not found, skipping"
    exit 0
fi

rm -rf "$OUTDIR"
mkdir -p "$OUTDIR/obj" "$OUTDIR/build"
cp "$SELFHOST_DIR/skj-cc.wasm" "$SELFHOST_DIR/skj-ld.wasm" "$SELFHOST_DIR/rt/c.a" "$OUTDIR/"
cp "$ROOT/build/version.h" "$OUTDIR/build/"
# stage the source trees the build reads (wasmtime mounts OUTDIR as the guest's /)
for d in cc cpp ir backend wasm libc runtime include; do
    cp -R "$ROOT/$d" "$OUTDIR/"
done

echo "building skj-cc.wasm from $(echo "$SRCS" | wc -w) translation units under wasmtime..."
start=$(date +%s)
n=0
for s in $SRCS; do
    o="obj/$(echo "$s" | tr / _ | sed 's/\.c$/.o/')"
    if ! ( cd "$OUTDIR" && "$WASMTIME" run --dir=.::. skj-cc.wasm \
             $CFLAGS -o "$o" "$s" ) 2>"$OUTDIR/compile.err"; then
        echo "FAIL  compile $s: $(head -1 "$OUTDIR/compile.err")"
        exit 1
    fi
    n=$((n + 1))
done
if ! ( cd "$OUTDIR" && "$WASMTIME" run --dir=.::. skj-ld.wasm \
         -o skj-cc-built.wasm obj/*.o ) 2>"$OUTDIR/link.err"; then
    echo "FAIL  link: $(head -1 "$OUTDIR/link.err")"
    exit 1
fi
end=$(date +%s)
size=$(wc -c < "$OUTDIR/skj-cc-built.wasm")
echo "built skj-cc-built.wasm ($size bytes) from $n TUs in $((end - start))s"

# The real test: the freshly built compiler compiles and runs a program.
cat > "$OUTDIR/hello.c" <<'EOF'
#include <stdio.h>
int main(void) { printf("self-built cc works\n"); return 0; }
EOF
if ! ( cd "$OUTDIR" && "$WASMTIME" run --dir=.::. skj-cc-built.wasm \
         -Iinclude -o hello.o hello.c ) 2>"$OUTDIR/h.err"; then
    echo "FAIL  the built compiler could not compile hello.c: $(head -1 "$OUTDIR/h.err")"
    exit 1
fi
if ! ( cd "$OUTDIR" && "$WASMTIME" run --dir=.::. skj-ld.wasm \
         -o hello.wasm hello.o c.a ) 2>"$OUTDIR/hl.err"; then
    echo "FAIL  linking hello.o: $(head -1 "$OUTDIR/hl.err")"
    exit 1
fi
out=$( cd "$OUTDIR" && "$WASMTIME" run hello.wasm 2>/dev/null )
if [ "$out" != "self-built cc works" ]; then
    echo "FAIL  the built compiler's program printed: $out"
    exit 1
fi
echo "PASS  self-hosted cc built in-toolchain compiles and runs a program"
