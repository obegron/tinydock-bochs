FROM postgres:14-alpine AS guest
RUN apk add --no-cache jemalloc
RUN su-exec postgres initdb -D /var/lib/postgresql/data --auth=trust -U test >/dev/null
COPY probe.sql /probe.sql
COPY --chmod=755 qinit /qinit
FROM ubuntu:22.04 AS disk
RUN apt-get update && apt-get install -y e2fsprogs
COPY --from=guest / /rootfs
RUN mkdir -p /out && mke2fs -q -t ext4 -d /rootfs /out/rootfs.bin 1200M
FROM scratch
COPY --from=disk /out/rootfs.bin /
