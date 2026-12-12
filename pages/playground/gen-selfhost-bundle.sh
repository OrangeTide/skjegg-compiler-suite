#!/bin/sh
# gen-selfhost-bundle.sh - pack a compiler's own sources into a playground
# project bundle.  The bundle is the same JSON shape as a file bundle,
# { "files": [ { "path", "content", "unit"? } ] }, where a "unit": true entry is
# a translation unit the playground compiles and the rest are headers it reads.
# The playground fetches this gzipped, seeds every file into one memfs, compiles
# each unit, and links the objects.
#
# Usage: gen-selfhost-bundle.sh <out.json> "<unit .c list>" "<header list>"
# The lists are space separated, repo-relative paths; the path is also the memfs
# key, so it must match how the compiler opens the file (e.g. cc/lex.c, ir/ir.h).
set -eu

out=$1
units=$2
headers=$3

{
    for f in $units; do
        jq -Rs --arg p "$f" '{path:$p, content:., unit:true}' < "$f"
    done
    for f in $headers; do
        [ -f "$f" ] || continue
        jq -Rs --arg p "$f" '{path:$p, content:.}' < "$f"
    done
} | jq -s '{files: .}' > "$out"
