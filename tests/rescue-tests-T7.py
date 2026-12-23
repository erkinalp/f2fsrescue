#!/usr/bin/env python3
"""T7: verify the SHARED_BLOCK rewrite preserves the verdict table.

T6 only exercises the nothing-to-upgrade path, so it passed while the rewrite was splicing rows
together and dropping one.  This builds a synthetic table with varied verdict lengths, runs the
tool's --selftest-rewrite on it, and checks the table survived.
"""
import os, subprocess, sys

fv, img, work = sys.argv[1], sys.argv[2], sys.argv[3]
path = os.path.join(work, "t7.tsv")
verdicts = ["OK", "INLINE", "PARTIAL_INDEX", "META_RECYCLED", "BAD_INO", "STALE_NAT"]
rows = []
for i in range(1, 201):
    rows.append("/p/dir/file_%d\t%d\t100644\t%d\t1600000000\t%s\t0\t%d\t%d\td=%016x"
                % (i, i * 3 + 1, i * 97, verdicts[i % 6], i % 5, i * 11, i))
open(path, "w").write("\n".join(rows) + "\n")

subprocess.run([fv, img, "--selftest-rewrite", path],
               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

out = open(path, encoding="utf-8", errors="replace").read().splitlines()
mal = sum(1 for l in out if len(l.split("\t")) != 10)
tails = sum(1 for l in out if l.split("\t")[-1].startswith("d=") and len(l.split("\t")[-1]) == 18)
shared = sum(1 for l in out if len(l.split("\t")) > 5 and "SHARED_BLOCK" in l.split("\t")[5])
good = (len(out) == len(rows)) and mal == 0 and tails == len(rows) and shared > 0
print("   rows %d -> %d, malformed %d, intact digests %d, re-labelled %d"
      % (len(rows), len(out), mal, tails, shared))
sys.exit(0 if good else 1)
