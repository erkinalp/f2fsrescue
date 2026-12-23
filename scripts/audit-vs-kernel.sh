#!/bin/bash
# Export the kernel's own path list from a COPY (inside QEMU, as this user) so the walker's path
# column can be compared with ground truth.  Needs no root and never mounts anything on the host.
#
# Usage: scripts/audit-vs-kernel.sh <image> <workdir>
# Then:  bin/fsverdict <image> --diff-list <workdir>/kernel-paths.txt --tsv <workdir>/table.tsv
#
# Needs RESCUE_HARNESS pointing at a directory with vmlinuz and initramfs/ (a
# busybox initramfs template with bin/busybox).  The workdir must be on a
# reflink-capable, non-tmpfs filesystem.
set -u
IMG=$1
W=$2
H=${RESCUE_HARNESS:?set RESCUE_HARNESS to the directory holding vmlinuz and initramfs/}
D=$(cd "$(dirname "$0")/.." && pwd)
RESCUE=${RESCUE:-$D/bin/f2fsrescue}
mkdir -p "$W"

echo "--- staging a copy ---"
# A full copy of this image is 256 GiB.  On tmpfs the reflink below fails and the old fallback
# would have written 256 GiB into RAM - which is a machine-killer, not a fallback.  Refuse both
# cases explicitly instead.  /tmp on this host IS tmpfs, so the default-looking workdir is the
# dangerous one.
SIZE=$(stat -c %s "$IMG" 2>/dev/null || echo unknown)
FSTYPE=$(stat -f -c %T "$W" 2>/dev/null || echo unknown)
case "$FSTYPE" in
  tmpfs|ramfs)
    echo "REFUSING: workdir $W is $FSTYPE, i.e. RAM, and the image is $SIZE bytes."
    echo "          Use a workdir on a disk filesystem, e.g. /path/to/audit-work"
    exit 2 ;;
esac
if ! cp --reflink=always "$IMG" "$W/probe.img" 2>/dev/null; then
  echo "REFUSING: $W cannot reflink $IMG ($SIZE bytes); a real copy is not an acceptable fallback."
  echo "          Use a reflink-capable filesystem (this volume is btrfs)."
  exit 2
fi

cat > "$H/init-audit" <<'INITEOF'
#!/bin/busybox sh
/bin/busybox --install -s
mount -t proc none /proc
mount -t sysfs none /sys
mount -t devtmpfs none /dev
for m in lz4_compress lz4hc_compress f2fs; do insmod /$m.ko 2>/dev/null; done
mkdir -p /mnt /tmp
if mount -t f2fs /dev/vda /mnt; then
  echo "MOUNT OK"
  find /mnt -mindepth 1 2>/tmp/err.txt | sed 's|^/mnt||' | sort > /tmp/gt.txt
  echo "GT_COUNT $(wc -l < /tmp/gt.txt)"
  echo "GT_ERRORS $(wc -l < /tmp/err.txt)"
  echo "#END $(wc -l < /tmp/gt.txt) $(md5sum < /tmp/gt.txt | cut -d' ' -f1)" >> /tmp/gt.txt
  dd if=/tmp/gt.txt of=/dev/vdb bs=4096 2>/dev/null
  echo "GT_END_WRITTEN $(wc -c < /tmp/gt.txt)"
  umount /mnt || echo "umount failed"
else
  echo "MOUNT FAILED"
fi
echo "PROBE COMPLETE"
poweroff -f
INITEOF
cp "$H/init-audit" "$H/initramfs/init"
chmod +x "$H/initramfs/init"
( cd "$H/initramfs" && rm -f "$H/initrd.cpio.gz" && find . | cpio -o -H newc 2>/dev/null | gzip -9 > "$H/initrd.cpio.gz" )

rm -f "$W/gt.raw"
truncate -s 128M "$W/gt.raw"
"$RESCUE" -A "$W/probe.img" >/dev/null 2>&1

echo "--- booting the guest to read the tree as the kernel does (no root needed) ---"
timeout 3600 qemu-system-x86_64 -enable-kvm -M pc -m 1536 -smp 2 \
  -kernel "$H/vmlinuz" -initrd "$H/initrd.cpio.gz" \
  -append "console=ttyS0 rdinit=/init panic=-1 loglevel=4" \
  -drive file="$W/probe.img",format=raw,if=virtio,cache=none \
  -drive file="$W/gt.raw",format=raw,if=virtio,cache=none \
  -nographic -no-reboot > "$W/audit.log" 2>&1

grep -E "MOUNT|GT_COUNT|GT_ERRORS|GT_END_WRITTEN|PROBE" "$W/audit.log" | sed 's/\r$//' | sed 's/^/   /'
END=$(grep -oE "GT_END_WRITTEN [0-9]+" "$W/audit.log" | awk '{print $2}')
if [ -z "$END" ]; then echo "   no byte count in the log - the dump is not trustworthy"; exit 1; fi
head -c "$END" "$W/gt.raw" > "$W/kernel-paths.txt"
echo "   trailer: $(tail -1 "$W/kernel-paths.txt")"
grep -v '^#' "$W/kernel-paths.txt" > "$W/kernel-paths.clean"
mv "$W/kernel-paths.clean" "$W/kernel-paths.txt"
echo "   exported $(wc -l < "$W/kernel-paths.txt") kernel paths to $W/kernel-paths.txt"
