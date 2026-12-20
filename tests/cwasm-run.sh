#!/bin/sh
# cwasm-run.sh - run the in-tree cwasm interpreter with a wasmtime-style command
# line, so any test lane that invokes "$WASMTIME run [--invoke FN] module.wasm
# [args...]" can run under cwasm instead:
#
#   make check-cc-wasm WASMTIME="$(pwd)/tests/cwasm-run.sh"
#
# It drops a leading `run`, maps wasmtime's --invoke FN to cwasm's -e FN,
# ignores other wasmtime flags, and passes the module and its arguments through.
# cwasm is a WASM 1.0 interpreter with a stdio-only WASI subset, so lanes that
# need file I/O (--dir preopens) or WasmFX stack switching will not run under it;
# that is expected, and those lanes stay on wasmtime.
#
#   CWASM - the interpreter (default build/cwasm, relative to this script)

HERE=$(dirname "$0")
ROOT=$(cd "$HERE/.." && pwd)
CWASM="${CWASM:-$ROOT/build/cwasm}"

[ "${1:-}" = run ] && shift

invoke=
while [ $# -gt 0 ]; do
    case "$1" in
        --invoke)   invoke="-e $2"; shift 2 ;;
        --invoke=*) invoke="-e ${1#--invoke=}"; shift ;;
        --dir|--dir=*|-W|-W=*|-S|-S=*|-O|-O=*)
                    # wasmtime tuning and preopen flags cwasm does not take
                    case "$1" in *=*) shift ;; *) shift 2 ;; esac ;;
        --)         shift; break ;;
        -*)         shift ;;
        *)          break ;;
    esac
done

# shellcheck disable=SC2086
exec "$CWASM" $invoke "$@"
