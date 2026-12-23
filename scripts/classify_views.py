#!/usr/bin/env python3
"""Classify objects held by two checkpoint views into the three measured classes.

  class 1  identical in both          -> safe, nothing to choose
  class 2  in one view only, disjoint -> safe, a set union of measured facts
  class 3  contradictory              -> interpretation required; LISTED, never resolved

Usage:
  classify_views.py NEW.tsv OLD.tsv [--claims-new BITMAP] [--blocks BLOCKS.tsv] [--out PREFIX]

Stage 1 (no bitmap, no blocks file) classifies on the identity tuple alone.
Stage 2 (--claims-new) additionally tests the one-view-only objects for block contention,
using the per-object block lists emitted by 'fsverdict --blocks'.
"""
import sys, os

def load(path):
    d = {}
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if not line.startswith("/"):
                continue
            fld = line.rstrip("\n").split("\t")
            if len(fld) < 6:
                continue
            dig = ""
            for x in reversed(fld):
                if x.startswith("d="):
                    dig = x[2:]
                    break
            try:
                ino = int(fld[1]); size = int(fld[3]); mtime = int(fld[4])
            except ValueError:
                continue
            d[fld[0]] = (ino, size, mtime, dig, fld[5], fld[7] if len(fld) > 7 else "0")
    return d

def bitmap_load(path, main_blk, seg_main, bps):
    with open(path, "rb") as f:
        hdr = f.read(20)
        magic = hdr[:4]
        if magic != b"FCBM":
            raise SystemExit("not a claims bitmap: " + path)
        body = f.read()
    return body

def main():
    args = [a for a in sys.argv[1:]]
    if len(args) < 2:
        raise SystemExit(__doc__)
    new_p, old_p = args[0], args[1]
    claims_new = blocks_f = prefix = None
    i = 2
    while i < len(args):
        if args[i] == "--claims-new" and i + 1 < len(args):
            claims_new = args[i+1]; i += 2
        elif args[i] == "--blocks" and i + 1 < len(args):
            blocks_f = args[i+1]; i += 2
        elif args[i] == "--out" and i + 1 < len(args):
            prefix = args[i+1]; i += 2
        else:
            i += 1
    if prefix is None:
        prefix = os.path.join(os.getcwd(), "view-classes")

    new = load(new_p); old = load(old_p)
    shared = [p for p in new if p in old]
    new_only = [p for p in new if p not in old]
    old_only = [p for p in old if p not in new]

    c1 = []; c3 = []
    for p in shared:
        a = new[p]; b = old[p]
        same = (a[0] == b[0] and a[1] == b[1] and a[2] == b[2] and a[3] == b[3] and a[3] != "")
        if same:
            c1.append(p)
        else:
            why = []
            if a[0] != b[0]: why.append("ino")
            if a[1] != b[1]: why.append("size")
            if a[2] != b[2]: why.append("mtime")
            if a[3] == "" or b[3] == "":
                why.append("no-digest")
            elif a[3] != b[3]:
                why.append("blocks")
            c3.append((p, "both-views:" + "+".join(why)))

    rows = []
    for p in c1:
        rows.append((p, "1_identical", new[p][0], new[p][1], ""))
    for p, why in c3:
        rows.append((p, "3_contradictory", new[p][0], new[p][1], why))
    for p in new_only:
        rows.append((p, "0_newest_only", new[p][0], new[p][1], "already in the live tree; nothing to merge"))
    st2 = None
    if blocks_f and claims_new and old_only:
        st2 = stage2(prefix, old_only, blocks_f, claims_new, rows)
    if st2 is None:
        for p in old_only:
            rows.append((p, "2_candidate", old[p][0], old[p][1], "pending disjointness test"))
    else:
        safe, contended, unknown, extra = st2
        rows.extend(extra)

    with open(prefix + ".tsv", "w") as f:
        f.write("path\tclass\tino\tsize\tdetail\n")
        for r in sorted(rows, key=lambda r: r[1]):
            f.write("%s\t%s\t%d\t%d\t%s\n" % r)

    with open(prefix + "-summary.txt", "w") as f:
        f.write("objects in the newest view : %d\n" % len(new))
        f.write("objects in the older view  : %d\n" % len(old))
        f.write("shared paths               : %d\n" % len(shared))
        f.write("  class 1 identical        : %d\n" % len(c1))
        f.write("  class 3 contradictory    : %d\n" % len(c3))
        n_sh1 = sum(1 for p in c1 if new[p][4] == "SHARED_BLOCK")
        n_sh2 = sum(1 for r in rows if r[1] == "2_disjoint" and r[4].find("SHARED") >= 0)
        f.write("  of these, SHARED_BLOCK   : %d (declarative identity only - a contended\n"
                "                             object can be identical in declaration and\n"
                "                             different in content)\n" % n_sh1)
        f.write("  class 2 carrying SHARED_BLOCK: %d\n" % n_sh2)
        f.write("newest-only (no action)    : %d\n" % len(new_only))
        f.write("older-only (class 2 cand.) : %d\n" % len(old_only))
        if blocks_f and claims_new:
            f.write("  class 2 disjoint (safe)  : %d\n" % safe)
            f.write("  class 3b contended       : %d\n" % contended)
            f.write("  no block list emitted    : %d\n" % unknown)
        if c3:
            from collections import Counter
            f.write("\nclass 3 reasons:\n")
            for k, v in Counter(w for _, w in c3).most_common(10):
                f.write("  %-40s %d\n" % (k, v))
    print("wrote %s.tsv and %s-summary.txt" % (prefix, prefix))
    print("  class 1 %d | class 3 %d | newest-only %d | older-only %d"
          % (len(c1), len(c3), len(new_only), len(old_only)))


def stage2(prefix, old_only, blocks_f, claims_new, rows):
    """Test each one-view-only object for block contention against the other view.

    Safe (class 2) iff none of its blocks is claimed by ANY object of the other view.
    This is the measurement-only inclusion rule; anything else is class 3b and is listed,
    never resolved.
    """
    import struct
    with open(claims_new, "rb") as f:
        hdr = f.read(20)
        magic, main_blk, bps, seg_main, ver = struct.unpack("<4sIIII", hdr)
        if magic != b"FCBM":
            raise SystemExit("not a claims bitmap: " + claims_new)
        body = f.read()
    nbits = len(body) * 8

    def claimed(blkno):
        rel = blkno - main_blk
        if rel < 0 or rel >= nbits:
            return False
        return bool(body[rel >> 3] & (1 << (rel & 7)))

    blocks = {}
    with open(blocks_f, encoding="utf-8", errors="replace") as f:
        for line in f:
            if not line.startswith("/"):
                continue
            fld = line.rstrip("\n").split("\t")
            if len(fld) < 5:
                continue
            try:
                bl = [int(x) for x in fld[4].split(",") if x not in ("", "0")]
            except ValueError:
                continue
            blocks[fld[0]] = bl

    safe = contended = unknown = 0
    extra = []
    for p in old_only:
        bl = blocks.get(p)
        if bl is None:
            unknown += 1
            extra.append((p, "2_unknown", 0, 0, "no block list emitted"))
            continue
        hit = sum(1 for b in bl if claimed(b))
        if hit == 0:
            safe += 1
            extra.append((p, "2_disjoint", 0, len(bl), "no block of its is claimed by the newest view"))
        else:
            contended += 1
            extra.append((p, "3b_contended", 0, len(bl), "%d of %d blocks claimed in the newest view" % (hit, len(bl))))
    return safe, contended, unknown, extra


main()
