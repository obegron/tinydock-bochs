#!/bin/sh
# Finds calls that Clang for WebAssembly may turn into jumps although they pass
# a structure by value, which it gets wrong (see cpu/fpu/Makefile.in). Run it on
# a built tree, in the image of the Dockerfile:
#   docker run --rm -v TREE:/Bochs emscripten/emsdk:4.0.10 sh /Bochs/tinydock/tests/tail-calls.sh
# It prints FILE FUNCTION for each. cpu/fpu is compiled without such jumps.
cd "${1:-/Bochs/bochs}" || exit 1
top=$PWD
export top
find . -name '*.o' | sed 's#^\./##; s/\.o$//' | while read -r f; do
  for e in cc c; do [ -f "$f.$e" ] && echo "$f.$e"; done
done | grep -v '^cpu/fpu/' | xargs -P 8 -I{} sh -c '
  cc=em++; case {} in *.c) cc=emcc;; esac
  cd "$top/$(dirname {})" && { $cc -Os -w -fwasm-exceptions -sSUPPORT_LONGJMP=wasm -mtail-call -DEMSCRIPTEN -D__GNU__ \
    -DTD_ICACHE_ENTRIES=1048576 -DTD_ICACHE_POOL=2359296 -DTD_TRACE_STATS=0 -DTD_JIT=1 -D_FILE_OFFSET_BITS=64 \
    -I"$top" -I"$top/cpu" -I"$top/iodev" -I"$top/instrument/stubs" -S -emit-llvm "$(basename {})" -o - 2>/dev/null || echo FAILED; } |
  awk -v f={} "/^define/ { match(\$0, /@[^(]*/); name = substr(\$0, RSTART + 1, RLENGTH - 1) }
    was && /^ *(ret|br label)/ { print f, name } { was = / tail call .*byval\(/ } /^FAILED/ { print f, \"was not compiled\" }"'
