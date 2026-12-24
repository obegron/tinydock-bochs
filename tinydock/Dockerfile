# Build Bochs for Node.js (emscripten). Context: the repository root.
#   docker build -f tinydock/Dockerfile -o tinydock/out .
FROM alpine:3 AS boot
RUN apk add --no-cache nasm
COPY tinydock/boot/boot.asm /
# A 1.44 MB floppy whose boot sector loads the kernel (see boot.asm).
RUN nasm -f bin -o /boot.bin /boot.asm && \
    dd if=/dev/zero of=/tdboot.img bs=512 count=2880 2>/dev/null && \
    dd if=/boot.bin of=/tdboot.img conv=notrunc 2>/dev/null

FROM emscripten/emsdk:4.0.10 AS build
COPY . /Bochs
WORKDIR /Bochs/bochs
# -Os: smaller hot code fits the instruction cache better (measured ~4%
# faster than -O2). Wasm exceptions make setjmp/longjmp native instead of
# routing calls through JS invoke_ wrappers (~25%). No Asyncify (~9%).
ARG OPT="-Os -fwasm-exceptions -sSUPPORT_LONGJMP=wasm -mtail-call"
# Linked dispatch requires -mtail-call and the musttail annotations in cpu.h.
ARG TRACE_LINKING=yes
ARG ICACHE_ENTRIES=1048576
ARG ICACHE_POOL=2359296
ARG TRACE_STATS=0
# The translator to WebAssembly (tinydock/jit). It only runs when the launcher starts it.
ARG JIT=1
RUN CFLAGS="$OPT -DEMSCRIPTEN -sALLOW_MEMORY_GROWTH=1 -sMAXIMUM_MEMORY=4GB -sTOTAL_MEMORY=134217728 -sNO_EXIT_RUNTIME=1 -sFORCE_FILESYSTEM=1 -D__GNU__" \
    CXXFLAGS="$CFLAGS -DTD_ICACHE_ENTRIES=$ICACHE_ENTRIES -DTD_ICACHE_POOL=$ICACHE_POOL -DTD_TRACE_STATS=$TRACE_STATS -DTD_JIT=$JIT" \
    LDFLAGS="$OPT -lnodefs.js --js-library=/Bochs/tinydock/td_lib.js -sALLOW_TABLE_GROWTH=1 -sEXPORTED_RUNTIME_METHODS=FS,ccall,cwrap,HEAPU8,getWasmTableEntry,wasmTable,wasmMemory -sEXPORTED_FUNCTIONS=_main,_malloc,_free,_emscripten_stack_get_current,__emscripten_stack_restore" \
    emconfigure ./configure --host wasm32-unknown-emscripten --enable-x86-64 --with-nogui \
    --disable-large-ramfile --disable-show-ips --disable-stats --disable-logging \
    --enable-repeat-speedups --enable-fast-function-calls --enable-trace-linking="$TRACE_LINKING" --enable-handlers-chaining --enable-avx > /configure.log 2>&1 \
 || { tail -30 /configure.log; exit 1; }
# Use the SDK's regular allocator with its free-region visitor enabled.
RUN emcc $OPT -DNDEBUG -DMALLOC_INSPECT_ALL=1 -c /emsdk/upstream/emscripten/system/lib/dlmalloc.c -o /tmp/alloc.o && \
    emcc $OPT -DNDEBUG -c /emsdk/upstream/emscripten/system/lib/libc/sbrk.c -o /tmp/sbrk.o && \
    emcc $OPT -c ../tinydock/snapshot.c -o /tmp/snapshot.o && \
    echo 'LDFLAGS += -sMALLOC=none /tmp/alloc.o /tmp/sbrk.o /tmp/snapshot.o' >> Makefile
RUN emmake make -j$(nproc) bochs > /make.log 2>&1 \
 || { grep -m5 -A5 " error" /make.log; exit 1; }
RUN mkdir /out && cp bochs /out/bochs.js && cp bochs.wasm /out/ && cp bios/BIOS-bochs-latest bios/VGABIOS-lgpl-latest /out/
FROM scratch
COPY --from=build /out/ /
COPY tinydock/jit/ /jit/
COPY --from=boot /tdboot.img /
