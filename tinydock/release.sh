#!/bin/sh
# Build and package a release: tinydock/release.sh VERSION
# Writes tinydock/release/tinydock-bochs-VERSION.tar.zst and its .sha256.
# Builds from a clean checkout of HEAD so the archive matches the tag.
set -eu
version=${1:?usage: tinydock/release.sh VERSION}
top=$(cd "$(dirname "$0")/.." && pwd)
cd "$top"
[ -z "$(git status --porcelain)" ] || { echo "working tree not clean"; exit 1; }
commit=$(git rev-parse HEAD)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
git archive HEAD | tar -x -C "$work"
docker build -q -f "$work/tinydock/Dockerfile" -o "$work/out" "$work" >/dev/null
pkg="$work/pkg/tinydock-bochs"
mkdir -p "$pkg"
cp "$work/out/bochs.js" "$work/out/bochs.wasm" "$work/out/BIOS-bochs-latest" \
   "$work/out/VGABIOS-lgpl-latest" "$work/out/tdboot.img" "$pkg/"
cp -r "$work/out/jit" "$pkg/"
cp bochs/COPYING "$pkg/COPYING.LGPL"
cp bochs/tinyemu/MIT-LICENSE.txt "$pkg/TINYEMU-MIT-LICENSE.txt"
cat > "$pkg/NOTICE" <<NOTE
tinydock-bochs $version

Bochs x86 PC emulator built to WebAssembly for Node.js, for tinydock
(https://github.com/obegron/tinydock). Licensed under the GNU LGPL 2.1
(COPYING.LGPL), including the Bochs BIOS and the LGPL VGA BIOS. The VirtIO
and network 9p code comes from TinyEMU (MIT, TINYEMU-MIT-LICENSE.txt).

Source: https://github.com/obegron/tinydock-bochs, tag v$version,
commit $commit. Build: docker build -f tinydock/Dockerfile -o tinydock/out .
NOTE
mkdir -p tinydock/release
out="tinydock/release/tinydock-bochs-$version.tar.zst"
(cd "$work/pkg" && tar --format=ustar --owner=0 --group=0 --numeric-owner --sort=name \
   --mtime=@0 -cf - tinydock-bochs) | zstd -q -19 -f -o "$out"
(cd tinydock/release && sha256sum "tinydock-bochs-$version.tar.zst" > "tinydock-bochs-$version.tar.zst.sha256")
cat "$out.sha256"
