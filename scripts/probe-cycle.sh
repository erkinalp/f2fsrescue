#!/bin/bash
# probe-cycle.sh -- instrument the f2fs SIT release path inside a throwaway VM.
#
# Answers "what does the kernel actually do during one mount cycle?" with
# kprobes, because the source tells you what CAN happen, not what DID.
# Instrumented functions and their exact argument registers (x86-64):
#
#   update_sit_entry(sbi, blkaddr, del)                 RDI, RSI, RDX
#   f2fs_invalidate_blocks(sbi, addr, len)              RDI, RSI, RDX
#   update_sit_entry_for_release(sbi, se, segno,
#                                blkaddr, offset, del)  RDI,RSI,RDX,RCX,R8,R9
#
# TWO SYMBOL-SELECTION LANDMINES, each of which cost a run to find:
#   1. grep -E ' (update_sit_entry)' | head -1 matches
#      update_sit_entry_for_release -- a SUBSTRING that sorts first -- so you
#      instrument a five-argument function and read its 'se' pointer as a block
#      address.  Match the exact third field: awk '$3=="name"'.
#   2. A '$'-anchored pattern never matches a module symbol, because kallsyms
#      prints the module tag last:
#          ffffffffc0672450 t update_sit_entry [f2fs]
#
# Usage: scripts/probe-cycle.sh <copy.img> [kernel] [workdir]
#   <copy.img> must be a COPY.  The production image is refused on purpose.
#   Set RESCUE_KERNEL and RESCUE_INITRAMFS (or pass <kernel> and TEMPLATE=)
#   to point at a kernel and a busybox initramfs template.
set -u
IMG=${1:?usage: probe-cycle.sh <copy.img> [kernel] [workdir]}
case "$IMG" in
  *image.dd) echo "refusing to instrument the production image ($IMG)" >&2; exit 2 ;;
esac
KERNEL=${2:-${RESCUE_KERNEL:-}}
W=${3:-/tmp/probe-cycle}
[ -n "$KERNEL" ] && [ -r "$KERNEL" ] || { echo "kernel not readable: set RESCUE_KERNEL or pass it as arg 2" >&2; exit 2; }
command -v qemu-system-x86_64 >/dev/null || { echo "qemu-system-x86_64 not found" >&2; exit 2; }
rm -rf "$W"; mkdir -p "$W/initramfs"
TEMPLATE=${TEMPLATE:-${RESCUE_INITRAMFS:-}}
[ -n "$TEMPLATE" ] && [ -d "$TEMPLATE/bin" ] || { echo "need a template initramfs with bin/busybox (set TEMPLATE= or RESCUE_INITRAMFS=)" >&2; exit 2; }
cp -a "$TEMPLATE/." "$W/initramfs/"

cat > "$W/init" <<'INIT'
#!/bin/busybox sh
export PATH=/sbin:/bin:/usr/sbin:/usr/bin
/bin/busybox --install -s /bin 2>/dev/null
mount -t proc none /proc 2>/dev/null
mount -t sysfs none /sys 2>/dev/null
mount -t devtmpfs none /dev 2>/dev/null
[ -f /f2fs.ko ] && { insmod /lz4_compress.ko 2>/dev/null; insmod /lz4hc_compress.ko 2>/dev/null; insmod /f2fs.ko 2>/dev/null; }
mount -t tracefs none /sys/kernel/tracing 2>/dev/null || mount -t debugfs none /sys/kernel/debug 2>/dev/null
TR=/sys/kernel/tracing
[ -d "$TR/events" ] || TR=/sys/kernel/debug/tracing
echo "== probe-cycle: tracefs at $TR =="
if [ ! -d "$TR/events" ]; then echo "TRACEFS MISSING"; exec sh; fi
echo 0 > "$TR/tracing_on"
: > "$TR/kprobe_events"
pick() { awk -v n="$1" '$3==n { print $3; exit }' /proc/kallsyms; }
U=$(pick update_sit_entry); UR=$(pick update_sit_entry_for_release); I=$(pick f2fs_invalidate_blocks)
[ -n "$U" ]  && { echo "p:usit $U sbi=%di:x64 blkaddr=%si:u32 del=%dx:s32"   >> "$TR/kprobe_events" && echo "KPROBE usit OK"  || echo "KPROBE usit FAILED"; }
[ -n "$I" ]  && { echo "p:inv $I addr=%si:u32 len=%dx:u32"                   >> "$TR/kprobe_events" && echo "KPROBE inv OK"   || echo "KPROBE inv FAILED"; }
[ -n "$UR" ] && { echo "p:usr $UR segno=%dx:u32 blkaddr=%cx:u32 del=%r9:s32" >> "$TR/kprobe_events" && echo "KPROBE usr OK"  || echo "KPROBE usr FAILED"; }
for e in usit inv usr; do [ -e "$TR/events/kprobes/$e/enable" ] && echo 1 > "$TR/events/kprobes/$e/enable"; done
echo 1 > "$TR/tracing_on"
mkdir -p /mnt
mount -t f2fs -o rw /dev/vda /mnt && echo "MOUNT RW OK" || echo "MOUNT RW FAILED"
sync
umount /mnt 2>/dev/null && echo "UMOUNT OK" || echo "UMOUNT FAILED"
echo 0 > "$TR/tracing_on"
awk '/usit:/ { c++; d=0; for(i=1;i<=NF;i++) if(index($i,"del=")==1) d=substr($i,5)+0; s += (d<0?-d:d); if (d<0) rel++ } END { printf "usit calls=%d releases=%d SUM_ABS_DEL=%d\n", c, rel, s }' "$TR/trace"
awk '/inv:/ { c++ } END { printf "inv calls=%d\n", c }' "$TR/trace"
grep 'usr:' "$TR/trace" | awk '{ s=-1; d=0; for(i=1;i<=NF;i++){ if(index($i,"segno=")==1) s=substr($i,7)+0; if(index($i,"del=")==1) d=substr($i,5)+0 } if(s>=0){ c[s]++; t[s]+= (d<0?-d:d) } } END { for(x in c) printf "SEG %s calls=%d sum_abs_del=%d\n", x, c[x], t[x] }'
mount -t f2fs -o ro /dev/vda /mnt && { echo "REMOUNT OK"; umount /mnt; } || echo "REMOUNT FAILED"
echo "PROBE COMPLETE"
exec sh
INIT
chmod +x "$W/init"
( cd "$W/initramfs" && cp "$W/init" init && find . | cpio -o -H newc 2>/dev/null | gzip > "$W/initrd.cpio.gz" )
KVM=""; [ -w /dev/kvm ] && KVM="-enable-kvm"
echo "== qemu on $IMG =="
timeout 420 qemu-system-x86_64 $KVM -M pc -m 2048 -smp 2 -kernel "$KERNEL" \
  -initrd "$W/initrd.cpio.gz" \
  -append 'console=ttyS0 rdinit=/init panic=-1 loglevel=4' \
  -drive "file=$IMG,format=raw,if=virtio" -nographic -no-reboot 2>&1 | tee "$W/cycle.log" |
  grep -aE 'KPROBE|MOUNT RW|UMOUNT|usit calls|inv calls|SEG [0-9]|REMOUNT|PROBE COMPLETE|TRACEFS MISSING|probe-cycle: tracefs'
echo "full log: $W/cycle.log"
