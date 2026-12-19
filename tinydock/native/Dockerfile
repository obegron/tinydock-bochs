FROM ubuntu:22.04
RUN apt-get update && apt-get install -y build-essential git
# Native reference: upstream Bochs at the commit our branch is based on (our
# main.cc only builds for wasm). Build: docker build -t bochs-native tinydock/native
ARG REF=24f988cf5
RUN git clone https://github.com/bochs-emu/Bochs /Bochs && git -C /Bochs checkout $REF
WORKDIR /Bochs/bochs
RUN ./configure --enable-x86-64 --with-nogui --enable-pci --disable-logging \
    --disable-large-ramfile --disable-show-ips --disable-stats \
    --enable-repeat-speedups --enable-fast-function-calls --disable-trace-linking --enable-handlers-chaining --enable-avx > /configure.log 2>&1 \
 && make -j$(nproc) bochs > /make.log 2>&1; grep -B2 -A6 -m5 "error" /make.log; ls -la bochs
