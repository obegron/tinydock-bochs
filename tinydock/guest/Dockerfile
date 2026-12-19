FROM ubuntu:22.04
RUN apt-get update && apt-get install -y grub-pc-bin grub-common xorriso mtools
COPY kernel-tinydock.bin /iso/boot/bzImage
RUN mkdir -p /iso/boot/grub && printf '%s\n' 'set default=0' 'set timeout=0' "menuentry linux {" \
  "  linux /boot/bzImage loglevel=3 console=hvc0 root=wasi0 rootfstype=9p rootflags=trans=virtio,msize=8192 virtio_net.napi_tx=0 tsc=unstable ro" "}" > /iso/boot/grub/grub.cfg && \
  grub-mkrescue -o /boot.iso /iso
FROM scratch
COPY --from=0 /boot.iso /
