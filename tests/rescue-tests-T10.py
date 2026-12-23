#!/usr/bin/env python3
"""T10: a directory larger than ADDRS_PER_INO (923) blocks must be walked completely.

Those entries can only be reached through the i_nid[] index nodes.  walk_dir used to iterate
only the direct i_addr[] array, so a directory of 110,000 files walked as 30,555.

Two behaviours are pinned, because both matter and either can regress on its own:

  default                 109,070 entries - the newest node generation is preferred, which is the
                                          f2fs precedence rule (the later/valid copy wins; never
                                          let old metadata silently overwrite newer data)
  --strict-node-copies     86,092 entries - only the copy the NAT names is walked

A failure of the i_nid[] traversal drops the strict count to ~30,555, so the strict floor catches
that.  A failure of the generation preference drops the default back to the strict number, so the
default floor catches that.  The remaining 930 (0.85%) is the documented per-slot residual.

The image is built once, in the guest, because populating it needs a mount:
  truncate -s 512M large-dir.img && mkfs.f2fs -f large-dir.img
  guest: mount, mkdir /big, create 110000 files named AAAA...<n> (41+ chars), unmount
`large-dir.img` is not part of the repository, so the test skips when it is absent.
"""
import os, subprocess, sys

fv, work = sys.argv[1], sys.argv[2]
IMG = os.environ.get("RESCUE_LARGE_DIR_IMAGE", "")
DIRECT_ONLY = 30555          # what the buggy walker produced, before i_nid[] was followed
TRUE_COUNT = 110000
STRICT_FLOOR = 80000         # catches an i_nid[] regression (which gives ~30,555)
DEFAULT_FLOOR = 105000       # catches a generation-preference regression (which gives 86,092)

if not IMG or not os.path.exists(IMG):
    print("   SKIP: set RESCUE_LARGE_DIR_IMAGE to a large-dir image"
          " (build it in the guest; see this file's docstring)")
    sys.exit(0)


def walk(tag, extra):
    tsv = os.path.join(work, "t10-%s.tsv" % tag)
    if os.path.exists(tsv):
        os.unlink(tsv)
    subprocess.run([fv, IMG] + extra + ["--tsv", tsv],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    kids = 0
    with open(tsv, encoding="utf-8", errors="surrogateescape") as f:
        for line in f:
            if line.startswith("/big/"):
                rest = line.split("\t")[0][len("/big/"):]
                if "/" not in rest:
                    kids += 1
    return kids


strict = walk("strict", ["--strict-node-copies"])
default = walk("default", [])

print("   /big children: default %d, --strict-node-copies %d   (direct-only ~%d, true %d)"
      % (default, strict, DIRECT_ONLY, TRUE_COUNT))

fail = []
if strict < STRICT_FLOOR:
    fail.append("%d strict is at or below the direct-only signature - indirect addressing is broken"
                % strict)
if default < DEFAULT_FLOOR:
    fail.append("%d default means the newest generation is NOT being preferred (strict gave %d)"
                % (default, strict))
for m in fail:
    print("   FAIL: " + m)
sys.exit(0 if not fail else 1)
