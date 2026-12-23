#!/bin/bash
# Regression suite for the rescue toolchain.  Each case is a bug found by inspection or by a real
# mount, never by a test.  Usage: tests/rescue-tests.sh [workdir]
#
# Safety: this suite NEVER copies the production image.  An earlier version copied the 256 GiB image
# into the work directory to test template selection; on a tmpfs workdir (the default) that is a
# multi-GiB-to-RAM copy - a hazard, not a test.
T=$1
[ -n "$T" ] || T=/tmp/rescue-tests
IMG=$RESCUE_IMAGE
D=$(cd "$(dirname "$0")" && pwd)
BIN=${BIN:-$D/../bin}
FV=${FV:-$BIN/fsverdict}
FR=${FR:-$BIN/f2fsrescue}
pass=0; fail=0; skip=0
ok ()  { echo "   PASS  $1"; pass=$((pass+1)); }
bad () { echo "   FAIL  $1"; fail=$((fail+1)); }
skipped () { echo "   SKIP  $1"; skip=$((skip+1)); }
rm -rf "$T"; mkdir -p "$T"

echo "=== T1: a torn checkpoint copy is detected, repaired, and confirmed ==="
MK=${MKFS:-$(command -v mkfs.f2fs || true)}
[ -n "$MK" ] || MK=$D/../mkfs/mkfs.f2fs
[ -x "$MK" ] || MK=""
if [ -n "$MK" ]; then
  dd if=/dev/zero of="$T/small.img" bs=1M count=64 status=none
  "$MK" -f "$T/small.img" >/dev/null 2>&1
  dd if=/dev/zero of="$T/small.img" bs=4096 seek=517 count=1 conv=notrunc status=none
  dd if=/dev/zero of="$T/small.img" bs=4096 seek=1029 count=1 conv=notrunc status=none
  before=$("$FR" -l "$T/small.img" 2>&1 | grep -c "complete pack")
  "$FR" -c "$T/small.img" >/dev/null 2>&1
  after=$("$FR" -l "$T/small.img" 2>&1 | grep -oE "[0-9]+ complete pack")
  if [ "$before" = "0" ] && [ "$after" = "2 complete pack" ]; then ok "torn -> 0, repaired -> $after"
  else bad "torn -> '$before', after repair -> '$after'"; fi
else
  skipped "no mkfs.f2fs available"
fi

echo "=== T2: --only extraction creates parent directories (caught a total-write failure) ==="
if [ -n "$IMG" ]; then
  if [ -n "$RESCUE_TEST_PATHS" ] && [ -r "$RESCUE_TEST_PATHS" ]; then
    cp "$RESCUE_TEST_PATHS" "$T/five.txt"
  else
    "$FV" "$IMG" --tsv "$T/t2pick.tsv" --limit 5000 >/dev/null 2>&1
    python3 - "$T/t2pick.tsv" "$T/five.txt" <<'PY'
import sys
rows = [l.split('\t')[0] for l in open(sys.argv[1], encoding='utf-8',
        errors='surrogateescape') if l.startswith('/')]
if not rows:
    sys.exit(1)
best = max(rows, key=lambda p: p.count('/'))
chain = []
cur = ''
for c in [p for p in best.split('/') if p]:
    cur += '/' + c
    chain.append(cur)
    if len(chain) == 5:
        break
if len(chain) < 5:
    chain = rows[:5]
open(sys.argv[2], 'w', encoding='utf-8', errors='surrogateescape').write(
    '\n'.join(chain) + '\n')
PY
  fi
  "$FV" "$IMG" --extract "$T/x" --only "$T/five.txt" --limit 5000 >/dev/null 2> "$T/x.log"
  rc=$?
  w=$(grep -oE 'written=[0-9]+' "$T/x.log" | head -1 | cut -d= -f2)
  f=$(grep -oE 'failed=[0-9]+' "$T/x.log" | head -1 | cut -d= -f2)
  n=$(find "$T/x" -mindepth 1 ! -name extraction-report.tsv | wc -l)
  if [ "$rc" = "0" ] && [ "$w" = "5" ] && [ "$f" = "0" ] && [ "$n" = "5" ]; then ok "5 written, 0 failed, 5 on disk"
  else bad "rc=$rc written=$w failed=$f ondisk=$n"; fi
else
  skipped "no RESCUE_IMAGE"
fi

echo "=== T3: --dupcheck allocates its map AND wires the tsv path ==="
if [ -n "$IMG" ]; then
  out=$("$FV" "$IMG" --dupcheck --tsv "$T/t3.tsv" --limit 2000 2>&1)
  if echo "$out" | grep -q "map allocated"; then
    if echo "$out" | grep -q "tsv=$T/t3.tsv"; then
      ok "map allocated and tsv path wired"
    else
      bad "map allocated but tsv path NOT wired: the upgrade would silently not run"
    fi
  else
    bad "map absent: the pair listing would silently fall back to an 8-block sample"
  fi
else
  skipped "no RESCUE_IMAGE"
fi

echo "=== T4: a run that fails to write must not exit 0 (caught every-file-failed, EXIT=0) ==="
if [ -n "$IMG" ]; then
  if [ "$(id -u)" = "0" ]; then
    skipped "T4 needs a non-root user (root writes through mode 555)"
  else
    [ -f "$T/five.txt" ] || printf '/\n' > "$T/five.txt"
    mkdir -p "$T/ro"; touch "$T/ro/extraction-report.tsv"; chmod 555 "$T/ro"
    "$FV" "$IMG" --extract "$T/ro" --only "$T/five.txt" --limit 9000 >/dev/null 2> "$T/ro.log"
    rc=$?
    chmod 755 "$T/ro"
    if [ "$rc" != "0" ]; then ok "exit=$rc on an unwritable target"; else bad "exit=0 despite writes failing"; fi
  fi
else
  skipped "no RESCUE_IMAGE"
fi

echo "=== T5: a page with a broken CRC must never be chosen as the template (caught older-wins) ==="
if [ -f "$T/small.img" ]; then
  cp "$T/small.img" "$T/t5.img"
  printf '\x00' | dd of="$T/t5.img" bs=1 seek=$((512*4096+4092)) count=1 conv=notrunc status=none
  chosen=$("$FR" -A -n "$T/t5.img" 2>&1 | grep -E "template:" | head -1)
  case "$chosen" in
    *"blk 512"*) bad "chose blk 512, whose CRC was deliberately broken: $chosen" ;;
    *"CRC-valid page"*) ok "avoided the broken page and chose a CRC-valid one" ;;
    *) bad "unexpected template choice: $chosen" ;;
  esac
  rm -f "$T/t5.img"
else
  skipped "no small image to test template selection with"
fi

echo "=== T6: the SHARED_BLOCK post-pass must not alter a table with nothing to upgrade ==="
if [ -f "$T/small.img" ]; then
  "$FV" "$T/small.img" --tsv "$T/plain.tsv" >/dev/null 2>&1
  "$FV" "$T/small.img" --dupcheck --tsv "$T/upgraded.tsv" >/dev/null 2>&1
  n=$(diff "$T/plain.tsv" "$T/upgraded.tsv" | grep -c "^[<>]")
  if [ "$n" = "0" ]; then ok "table byte-preserved through the rewrite path"
  else bad "table changed on $n line(s)"; fi
else
  skipped "no small image to test the post-pass with"
fi

echo "=== T7: the SHARED_BLOCK rewrite must preserve the table (caught a row-splicing bug) ==="
T7IMG=$IMG
[ -n "$T7IMG" ] || { [ -f "$T/small.img" ] && T7IMG=$T/small.img; }
if [ -n "$T7IMG" ]; then
  if python3 "$D/rescue-tests-T7.py" "$FV" "$T7IMG" "$T"; then ok "table preserved through an actual upgrade"
  else bad "the rewrite damaged the table"; fi
else
  skipped "no image for T7"
fi

echo "=== T8: --diff-list must agree with an identical list and detect a perturbed one ==="
if [ -n "$IMG" ]; then
  # a discrimination test: it has to pass on an identical list AND fail on a perturbed one, or it
  # proves nothing
  "$FV" "$IMG" --tsv "$T/d8.tsv" --limit 5000 >/dev/null 2>&1
  awk -F'\t' '/^\// {print $1}' "$T/d8.tsv" | sort > "$T/d8.paths"
  n=$(wc -l < "$T/d8.paths")
  same=$("$FV" "$IMG" --diff-list "$T/d8.paths" --limit 5000 --tsv "$T/d8b.tsv" 2>&1 | grep -oE 'list-only=[0-9]+ table-only=[0-9]+' | head -1)
  tail -n +2 "$T/d8.paths" > "$T/d8p.paths"
  echo "/nonexistent/fake/path" >> "$T/d8p.paths"
  sort -o "$T/d8p.paths" "$T/d8p.paths"
  pert=$("$FV" "$IMG" --diff-list "$T/d8p.paths" --limit 5000 --tsv "$T/d8c.tsv" 2>&1 | grep -oE 'list-only=[0-9]+ table-only=[0-9]+' | head -1)
  if [ "$n" -gt 100 ] && [ "$same" = "list-only=0 table-only=0" ] && [ "$pert" = "list-only=1 table-only=1" ]; then
    ok "identical -> 0/0, perturbed -> 1/1 over $n paths"
  else
    bad "n=$n identical='$same' perturbed='$pert'"
  fi
else
  skipped "no RESCUE_IMAGE"
fi

echo "=== T9: --json must carry the same information as the TSV, field for field ==="
if [ -n "$IMG" ]; then
  if python3 "$D/rescue-tests-T9.py" "$FV" "$IMG" "$T"; then ok "JSON and TSV agree over the bounded run"
  else bad "JSON and TSV disagree"; fi
else
  skipped "no RESCUE_IMAGE"
fi

echo "=== T10: a directory larger than ADDRS_PER_INO must be walked through i_nid[] ==="
if python3 "$D/rescue-tests-T10.py" "$FV" "$T"; then ok "large-directory indirect addressing works"
else bad "large directories lose their indirect entries"; fi

echo

echo "=== T11: -I geometry invariants hold on the production image ==="
if [ -n "$IMG" ]; then
  out=$("$FR" -I "$IMG" 2>&1); rc=$?
  if [ "$rc" = "0" ] && echo "$out" | grep -q "all invariants hold"; then ok "-I: all invariants hold"
  else bad "-I rc=$rc: $(echo "$out" | tail -1)"; fi
else
  skipped "no RESCUE_IMAGE"
fi

echo "=== T12: -K replays the kernel summary rule (an orphan-present pack needs no slots) ==="
if [ -n "$IMG" ]; then
  out=$("$FR" -K "$IMG" 2>&1); rc=$?
  if [ "$rc" = "0" ] && echo "$out" | grep -q "verdict: OK"; then ok "-K: every summary block the kernel reads is inside its pack"
  else bad "-K rc=$rc on the production image"; fi
else
  skipped "no RESCUE_IMAGE"
fi

echo "=== T13/T14: -K on the -M clean pack, and on the pre-fix fixture ==="
if [ -x "$MK" ]; then
  dd if=/dev/zero of="$T/t13.img" bs=1M count=64 status=none
  "$MK" -f "$T/t13.img" >/dev/null 2>&1
  dd if=/dev/zero of="$T/t13.img" bs=4096 seek=517 count=1 conv=notrunc status=none
  dd if=/dev/zero of="$T/t13.img" bs=4096 seek=1029 count=1 conv=notrunc status=none
  "$FR" -A -M -y "$T/t13.img" >/dev/null 2>&1
  out=$("$FR" -K "$T/t13.img" 2>&1); rc=$?
  if [ "$rc" = "0" ] && echo "$out" | grep -q "verdict: OK"; then ok "-M pack: every summary block inside the pack"
  else bad "-M pack geometry: $(echo "$out" | tail -1)"; fi
  cp "$T/t13.img" "$T/t14.img"
  F2FSRESCUE_TEST_OLD_MC=1 "$FR" -A -M -y "$T/t14.img" >/dev/null 2>&1
  out=$("$FR" -K "$T/t14.img" 2>&1); rc=$?
  if [ "$rc" = "2" ] && echo "$out" | grep -q "OUTSIDE THE PACK"; then ok "-K detects summary slots outside the pack"
  else bad "-K missed the pre-fix geometry (rc=$rc)"; fi
else
  skipped "no mkfs.f2fs for the pack-geometry fixtures"
fi

echo "=== T15: -T finds node blocks in non-NODE segments (the drift class) ==="
if [ -n "$IMG" ]; then
  out=$("$FR" -T "$IMG" 2>&1); rc=$?
  n=$(echo "$out" | grep -oE "in DATA/other-typed: [0-9]+" | grep -oE "[0-9]+")
  if [ "$rc" = "0" ] && [ -n "$n" ]; then ok "-T: $n node blocks sit in non-NODE segments"
  else bad "-T rc=$rc reported '$n'"; fi
else
  skipped "no RESCUE_IMAGE"
fi

echo "=== T16: -n -j plans in JSON and writes nothing ==="
if [ -x "$MK" ]; then
  dd if=/dev/zero of="$T/t16.img" bs=1M count=64 status=none
  "$MK" -f "$T/t16.img" >/dev/null 2>&1
  dd if=/dev/zero of="$T/t16.img" bs=4096 seek=517 count=1 conv=notrunc status=none
  dd if=/dev/zero of="$T/t16.img" bs=4096 seek=1029 count=1 conv=notrunc status=none
  before=$(md5sum "$T/t16.img" | cut -d" " -f1)
  out=$("$FR" -n -j -A "$T/t16.img" 2>&1)
  after=$(md5sum "$T/t16.img" | cut -d" " -f1)
  if echo "$out" | grep -q '"op"' && [ "$before" = "$after" ]; then ok "JSON plan emitted and the image is byte-identical"
  else bad "-n -j: json=$(echo "$out" | grep -q '"op"' && echo yes || echo no) unchanged=$([ "$before" = "$after" ] && echo yes || echo no)"; fi
else
  skipped "no mkfs.f2fs for the dry-run fixture"
fi

echo "=== $pass passed, $fail failed, $skip skipped ==="
[ "$fail" = "0" ]
