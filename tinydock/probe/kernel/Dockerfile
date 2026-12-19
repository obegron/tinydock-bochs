FROM ubuntu:22.04 AS kernel-dev
RUN apt-get update && apt-get install -y gcc-x86-64-linux-gnu linux-libc-dev-amd64-cross git make gperf flex bison bc libelf-dev
RUN git clone -b v6.1 --depth 1 https://github.com/torvalds/linux /linux
WORKDIR /linux
COPY linux_x86_config .config
RUN for o in ATA ATA_SFF ATA_BMDMA ATA_PIIX SCSI BLK_DEV_SD BLK_DEV_SR PCI VIRTIO_MENU VIRTIO VIRTIO_PCI VIRTIO_CONSOLE HVC_DRIVER TTY SERIAL_8250 SERIAL_8250_CONSOLE; do ./scripts/config -e $o; done && \
    make ARCH=x86 CROSS_COMPILE=x86_64-linux-gnu- olddefconfig && \
    for o in ATA_PIIX BLK_DEV_SD VIRTIO_PCI VIRTIO_CONSOLE SERIAL_8250_CONSOLE SYSVIPC; do grep "CONFIG_$o=y" .config || { echo "missing $o"; exit 1; }; done && \
    make ARCH=x86 CROSS_COMPILE=x86_64-linux-gnu- -j$(nproc) bzImage && mkdir /out && cp arch/x86/boot/bzImage /out/

FROM ubuntu:22.04 AS iso
RUN apt-get update && apt-get install -y grub-pc-bin grub-common xorriso mtools
COPY --from=kernel-dev /out/bzImage /iso/boot/bzImage
RUN mkdir -p /iso/boot/grub && printf '%s\n' 'set default=0' 'set timeout=0' "menuentry linux {" \
  "  linux /boot/bzImage console=ttyS0 console=hvc0 root=/dev/sda rootwait rw init=/qinit loglevel=3 mitigations=off" "}" > /iso/boot/grub/grub.cfg && \
  mkdir /out && grub-mkrescue -o /out/boot.iso /iso

FROM scratch
COPY --from=iso /out/boot.iso /
