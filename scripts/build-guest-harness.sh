#!/bin/bash
# Rebuild a guest mount-test harness (kernel + busybox initramfs) from local
# linux-image/linux-modules .deb packages.
#
# Why it is built this way:
#   * the host kernels in /boot are mode 600, unreadable without root, but the matching
#     linux-image and linux-modules debs are in the apt cache and ARE readable;
#   * /usr/bin/busybox is statically linked, so no libraries are needed in the initramfs;
#   * f2fs is a module whose only dependencies are lz4_compress and lz4hc_compress.
set -e
H=${HARNESS_DIR:?set HARNESS_DIR to the output directory (e.g. ~/.rescue-harness)}
KV=${KERNEL_VERSION:?set KERNEL_VERSION, e.g. 7.0.0-38-generic}
IMGDEB=${KERNEL_DEB:?set KERNEL_DEB to a linux-image-<version>.deb}
MODDEB=${MODULES_DEB:?set MODULES_DEB to a linux-modules-<version>.deb}
[ -r "$IMGDEB" ] || { echo "kernel deb not readable: $IMGDEB"; exit 1; }
[ -r "$MODDEB" ] || { echo "modules deb not readable: $MODDEB"; exit 1; }
rm -rf "$H/wi"; mkdir -p "$H/wi" "$H/initramfs"
cd "$H/wi"
ar x "$IMGDEB"; zstd -d -f data.tar.zst -o k.tar; tar -xf k.tar ./boot/vmlinuz-$KV
cp ./boot/vmlinuz-$KV "$H/vmlinuz"
ar x "$MODDEB"                       # this deb ships an uncompressed data.tar
tar -tf data.tar | grep -E "(fs/f2fs/|lib/lz4/).*\.ko" > list
cd "$H/initramfs"; mkdir -p bin proc sys dev mnt
tar -xf "$H/wi/data.tar" -T "$H/wi/list"
find . -name '*.ko.zst' -exec zstd -d -f {} \;
find . -name '*.ko.zst' -delete
find . -name '*.ko' -exec cp {} . \;
cp /usr/bin/busybox bin/busybox
find . -name '*.ko' -maxdepth 1 | sed 's/^/staged: /'
echo "kernel: $(ls -la $H/vmlinuz | awk '{print $5}') bytes"
