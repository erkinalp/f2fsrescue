#!/usr/bin/env python3
"""T9: --json must carry exactly the same information as the TSV.

Compares a bounded TSV run with a bounded JSON run field by field.  JSON also escapes tabs, which is
why it exists: a dentry name may contain a tab, and a TSV row cannot represent that unambiguously.
"""
import json, subprocess, sys

fv, img, work = sys.argv[1], sys.argv[2], sys.argv[3]
LIMIT = "2000"
tsv = work + "/t9.tsv"
js = work + "/t9.json"

subprocess.run([fv, img, "--tsv", tsv, "--limit", LIMIT],
               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
subprocess.run([fv, img, "--json", "--tsv", js, "--limit", LIMIT],
               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

trows = []
for line in open(tsv, encoding="utf-8", errors="surrogateescape"):
    if line.startswith("/"):
        trows.append(line.rstrip("\n").split("\t"))

jrows = []
bad = 0
for line in open(js, encoding="utf-8", errors="surrogateescape"):
    if not line.startswith("{"):
        continue
    try:
        jrows.append(json.loads(line))
    except Exception:
        bad += 1

print("   tsv rows %d, json rows %d, unparseable json lines %d" % (len(trows), len(jrows), bad))

mismatch = 0
for t, j in zip(trows, jrows):
    if (t[0] != j.get("path") or int(t[1]) != j.get("ino") or int(t[3]) != j.get("size")
            or int(t[4]) != j.get("mtime") or t[5] != j.get("verdict")
            or int(t[7]) != j.get("total_blocks") or int(t[8]) != j.get("node_blk")):
        mismatch += 1
        if mismatch <= 3:
            print("      mismatch: %s vs %s" % (t[:6], j))
    d = [x for x in t if x.startswith("d=")]
    if d and d[0][2:] != j.get("digest"):
        mismatch += 1

ok = bad == 0 and len(trows) > 100 and len(trows) == len(jrows) and mismatch == 0
if not ok:
    print("   FAIL: bad=%d tsv=%d json=%d mismatch=%d" % (bad, len(trows), len(jrows), mismatch))
sys.exit(0 if ok else 1)
