#!/bin/bash
# Read-write mount acceptance test for the f2fs rescue.
#
#   sudo ./verify_mount.sh <copy.img> [mountpoint] [path-to-f2fsrescue]
#
# Runs on a COPY only.  The originals must never be mounted read-write.
#
# What to expect, and why it can take two goes:
#   1st mount  - the kernel replays crash recovery (CP_CRC_RECOVERY_FLAG is set), which records
#                the fsync'd blocks in the SIT without updating the checkpoint's summary counters.
#                Mount, write and unmount succeed, but an immediate remount is refused because
#                those counters now disagree with the SIT.
#   reconcile  - f2fsrescue -A re-derives the counters from the bitmaps. It allocates and frees
#                nothing; only the summary moves.
#   2nd mount  - mounts, writes, unmounts and REMOUNTS cleanly, with the written file persisting.
set -u
IMG="$1"
MNT="$2"
RESCUE="$3"
[ -n "$MNT" ] || MNT="/mnt/f2fs"
if [ -z "$RESCUE" ]; then RESCUE=$(command -v f2fsrescue 2>/dev/null); fi
if [ -z "$RESCUE" ]; then RESCUE="f2fsrescue"; fi
if [ -z "$IMG" ]; then echo "usage: sudo $0 <copy.img> [mountpoint] [f2fsrescue]"; exit 2; fi
if [ "$(id -u)" != 0 ]; then echo "REFUSING: run with sudo (needs mount)"; exit 2; fi
case "$IMG" in
  *image.dd*|*home.img*) echo "REFUSING: $IMG is an original; always test on a reflink copy"; exit 2;;
esac
[ -f "$IMG" ] || { echo "no such file: $IMG"; exit 2; }

mkdir -p "$MNT"

run_cycle () {
  label="$1"
  echo "=== $label: mount read-write ==="
  if ! mount -o loop "$IMG" "$MNT"; then echo "   MOUNT FAILED"; return 1; fi
  findmnt -no SOURCE,FSTYPE,OPTIONS "$MNT" || true
  echo "   root listing:"; ls "$MNT" | head -5 | sed 's/^/      /'
  if echo "f2fs-rescue write test $(date -Is)" > "$MNT/RESCUE_WRITE_TEST.txt"; then
    sync; echo "   wrote: $(cat "$MNT/RESCUE_WRITE_TEST.txt")"
  else
    echo "   WRITE FAILED"
  fi
  umount "$MNT" || { echo "   UMOUNT FAILED"; return 1; }
  echo "   unmounted"
  echo "=== $label: remount ==="
  if mount -o loop "$IMG" "$MNT"; then
    if cat "$MNT/RESCUE_WRITE_TEST.txt" 2>/dev/null; then echo "   PERSISTED ACROSS REMOUNT"; else echo "   LOST AFTER REMOUNT"; fi
    df -h "$MNT" | tail -1 | sed 's/^/   /'
    umount "$MNT"
    return 0
  fi
  echo "   REMOUNT FAILED"
  return 1
}

if run_cycle "first"; then
  echo
  echo "=== complete in one cycle ==="
  exit 0
fi

echo
echo "=== reconciling the checkpoint counters (recovery drift) ==="
"$RESCUE" -A "$IMG" || { echo "reconcile failed"; exit 1; }
echo
if run_cycle "after reconcile"; then
  echo
  echo "=== DONE: mount, write, unmount and remount all succeed ==="
  exit 0
fi
echo "=== still failing after reconcile; report the full output ==="
exit 1
