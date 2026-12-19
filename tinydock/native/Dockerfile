FROM ubuntu:22.04
RUN apt-get update && apt-get install -y build-essential
COPY kbase /Bochs
WORKDIR /Bochs/bochs
RUN ./configure --enable-x86-64 --with-nogui --enable-pci --disable-logging \
    --disable-large-ramfile --disable-show-ips --disable-stats \
    --enable-repeat-speedups --enable-fast-function-calls --disable-trace-linking --enable-handlers-chaining --enable-avx > /configure.log 2>&1 \
 && make -j$(nproc) bochs > /make.log 2>&1; grep -B2 -A6 -m5 "error" /make.log; ls -la bochs
