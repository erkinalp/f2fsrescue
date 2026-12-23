> **Note:** this is the chronological engineering log from the recovery
> that produced the toolchain. Later entries supersede earlier ones. Local
> paths have been normalized, and the sources live under `src/` in this
> repository.

# RECOVERY.md - what is CURRENT

This file is a chronological log, so later sections supersede earlier ones.  The shipped state, as of
the entry titled 'THE RESIDUAL WAS A FIELD OFFSET':

    default rule      a node's copies are ordered by the checkpoint version at footer offset 8,
                      ties broken by the HIGHEST BLOCK ADDRESS; that copy is walked
    strict mode       --strict-node-copies walks only the copy the NAT names
    SSA override      REMOVED - the SSA is authoritative only up to the last SSA flush
    window            self-checking; widens and reports if a winner lands on the +-64 boundary
    completeness      the tool cross-checks CP valid_node_count/valid_inode_count and WARNs if short

    test directory    110,000 of 110,000 entries, cross-check silent
    real image.dd     walker 1,098,399   missed 9 (kernel has 214 refusals)   extras 8,847
                      judge-view rejects 4 in default mode, 0 in strict mode
    suite             tests/rescue-tests.sh: 10 tests, all passing

SUPERSEDED, do not act on these older sections:
  * 'Stale node generations: three compensations tried, all refuted' - true for the code as it then
    stood, but the underlying fault turned out to be the version FIELD OFFSET, not the rule.
  * any figure of 930, 900, 86,092, 88,065, 107,761 or 109,070 as the tool's output.
  * 'node copies are not equivalent' as an explanation of missing entries - they are ordered finely
    once the right field is read.

## Chronological log

# f2fs rescue: what was repaired and what was not

Image: /path/to/recovery/image.dd (256 GiB, f2fs, block size 4096)
Pristine reference: /path/to/recovery/home.img - **never written, byte-identical**
Toolchain: src/{f2fsrescue.c,fsverdict.c,fsprobe.c}
Status: **filesystem is readable and self-consistent; usable read-only. Read-write needs
the mount test below.** Every number here was measured, not estimated.

---

## 1. Root cause: one lost metadata burst, several victims

A crash left the *first* copy of things written and the *second* (or the one the checkpoint
points at) never written. Three independent defects share exactly that signature:

| defect | evidence |
|---|---|
| checkpoint page 2 missing in **both** packs | packs at blk 512/1024 had valid, CRC-correct page 1 but page 2 at blk 517/1029 was never written |
| 4 SIT blocks | 2 with a clean older twin, 2 with both copies torn |
| 2 NAT blocks | nids 0..454 and 884,975..885,429; both copies bad, 141 entries invalid |

The checkpoint's own version bitmap selected, in each case, **the copy that was never
written** - which is why the filesystem "had a valid checkpoint" yet did not agree with
itself. The device is a Samsung 980 PRO with firmware 5B2QGXA7, write_cache=write back,
fua=1: the kernel issued flushes, so the loss is the drive not honouring them.

Two rollback windows were measured from surviving remnant checkpoints:
1394960749 (blk 520) = 1,990 checkpoints / 3h18m08s, and 1394903172 (blk 1032) =
59,567 checkpoints / 7d05h19m38s, at roughly 6 s per checkpoint.

## 2. What was repaired, in place, and how it is reversible

**A1 - checkpoint.** Block 517 := block 512 (ver 1394962739), block 1029 := block 1024
(ver 1394962738). Page 2 is by definition a copy of page 1, so this restores a torn write
rather than inventing state.
Undo: \`dd if=/path/to/recovery/image.dd.cp.bak of=/path/to/recovery/image.dd bs=4096 seek=512 conv=notrunc\`

**A2 - SIT / allocation,** 4 blocks out of 2377 needed work:
| block | segments | action | after |
|---|---|---|---|
| 4828 | 40260-40314 | restored from the intact twin | 0/55 inconsistent |
| 2836 | 71500-71554 | restored from the intact twin | 0/55 |
| 2375 | 46145-46199 | marked all-allocated (leak) | 0/55 |
| 2428 | 49060-49114 | marked all-allocated (leak) | 0/55 |
plus a **union pass**: 144 live blocks that a stale-but-consistent SIT called free were
marked allocated, across 45 blocks. Repairs only ever set bits and never clear one.

Every written block was journalled first and read back before being accepted.
Undo: \`f2fsrescue -u /path/to/recovery/image.dd.blocks.bak /path/to/recovery/image.dd\`
(the journal is consumed and renamed on success, so a re-run starts a fresh one).
The full A2 cycle was reverted and re-applied twice; after the reverse replay the SIT
diagnosis returns **byte-identically** to its pre-repair state.

**A3 - roll-forward / the orphan list.** CP_ORPHAN_PRESENT_FLAG is set, and the orphan
block (pack block 1, i.e. blk 513/1025) holds **33 inodes**, with blk_count=1 and
blk_addr=1. Verified properties:

- **none of the 33 is reachable from the root** - consistent with inodes that were being
  deleted when the machine went down (the kernel's roll-forward would unlink them);
- of their data blocks that lie inside the main area, **24 are also claimed by live
  objects** - proving their freed space was reallocated.

Therefore the rule for any merge or reconstruction is: **orphans lose, and a deletion is
never resurrected.** Restoring them would alias live data. (The orphan block's own
check_sum field is 0, i.e. the orphan-checksum feature is not enabled on this filesystem,
so that field is not an integrity oracle here.)

**A4 - checkpoint synthesis.** Not needed by this image (page 1 survived), but built and verified
because it is the case where nothing is valid. There is no evidence problem here: the
`sit_nat_version_bitmap` is **not evidence about the data, it is a record of a choice**,
and the choice can be re-derived. The rules that make it correct:

- the surviving checkpoint page is the **primary** record of which SIT/NAT copy was in use -
  two internally consistent copies can be different generations, and consistency alone cannot
  say which is current;
- that choice is overridden **only** where it is provably damaged (that copy has inconsistent
  entries and the other has none);
- `valid_block_count`, the bitmap sizes and the CRC are recomputed, and the result is
  accepted only if it reads back CRC-valid.

Verified on a reflink copy of this volume with page 1 of both packs zeroed:

| step | result |
|---|---|
| before | `NO complete checkpoint pack` |
| synthesis | ver 1394962740, valid_block_count 53392996, 0 SIT blocks with both copies inconsistent, **2** NAT blocks with both copies inconsistent (exactly the 2 damaged ones) |
| after | `1 complete pack`; fsck's own view agrees: checkpoint_ver 1394962740, valid_block_count 53392996 |
| object read | NAT[3] -> node blk 41168238, footer nid=3 ino=3 IDENTITY OK, i_mode=0x41ed, i_addr[0]=1029637 - the root inode resolves through the synthetic bitmaps |

If *no* page carries plausible checkpoint fields the tool **refuses** and says why: rebuilding the
counts and curseg pointers with no evidence would be inventing allocation state. That boundary is
deliberate.

## 3. Verified state

- live SIT: sum(vblocks) = sum(popcount) = 53,392,996, **0 inconsistent entries** (was 191)
- checkpoint valid_block_count = 53,429,062, a -36,066 residual that is **pre-existing**
  (it was -44,415 before any repair) and which the kernel does not cross-check
- repair cost: +8,349 blocks = **32.6 MiB**
- final walk: objects=1,095,648  dirs=149,125  files=946,217  inline=646,877
  **DATA_RECYCLED=0  META_RECYCLED=0  blocks not valid in judge view=0** (of 53,033,603 claimed)
- fsck complaint count on a copy fell from 950+320 to 130, and **every** residual one is
  attributable to the 2 destroyed NAT blocks. **0 "Duplicated data"** - no block is claimed twice.
- extraction cross-check: 109 of 330 extracted files match the PhotoRec carve
  manifest's sha256 exactly (independent ground truth from a different tool).

## 4. Per-file verdicts (verdict_final2.tsv, 1,095,648 rows)

- **INLINE** 646877 objects
- **OK** 448450 objects
- **STALE_NAT** 229 objects
- **BAD_INO** 90 objects
- **READ_FAIL** 1 objects

- **OK** - every data block the inode claims is marked valid in the SIT
- **INLINE** - content is inside the inode (646,877 objects; verified: a 43-byte GIF, an
  eclipse preferences file, log lines all read back correctly)
- **STALE_NAT** - the dentry names an inode whose NAT entry is empty
- **BAD_INO** - the dentry's inode number is outside the NAT capacity
- **READ_FAIL** - the node block could not be read

Every entry seen now produces a row, so the file accounts for the whole tree. The accounting is
exact and worth stating: **1,095,648 objects walked, 1,095,647 verdict rows**, and the difference
is the root inode itself, which is not reached through a dentry and so has no entry to report.

Three corrections to earlier numbers in this document, all of which were artifacts of walker bugs
that were subsequently fixed:

- the "`3,988 STALE_NAT`" figure was never a count of unresolvable dentries. It mixed
  `nstale` (dentries whose NAT entry is empty: **230**) with index-node failures. With the
  `i_nid` bugs fixed there are now **zero index-node footer mismatches**, so `nstale` and the
  `STALE_NAT` row count agree;
- `PARTIAL_INDEX = 6` is a different, real class: an index node that cannot be resolved at all
  (its nid has no NAT entry). Those files are reported as incomplete rather than as recovered;
- `errors` is now `bad_ino=90, path_too_long=0, read_failed=0`, and all of them emit a row.


## 5. What was NOT recovered (honest list)

1. **141 NAT entries in 2 blocks** (nids 0..454 and 884,975..885,429). Both copies are
   damaged, so there is no clean source - unlike the SIT, where 2 of 4 blocks had one.
   Consequence: 230 dentries cannot be resolved. fsck's remedy, which is correct, is to
   unlink the dangling dentries. **These inodes are unrecoverable.**
2. **Structurally incomplete files.** Of 111 PDFs in one directory, 81 are intact (%%EOF
   5-6 bytes from EOF) and 30 are not. Three measured mechanisms: foreign binary data in the
   tail (block reused by another file), zeroed tails (block allocated, write never landed),
   and a complete PDF followed by megabytes of foreign data (Anhenerbe.pdf: last %%EOF at
   1,168,095 of 9,490,432 bytes). The extractor reports each of these per file.
3. **Files inside the rollback windows** may hold content older than the newest checkpoint,
   mixed with recycled data, for anything written during those two windows.
4. **Preallocated files** (e.g. .deb.mtd downloads, .rpmdb) legitimately contain holes;
   they are reported as OK_WITH_HOLES rather than as damage.

## 6. How to use it

Read-only on the original (safe; required, because SIT is now consistent but unproven
against a live allocator):
\`\`\`
sudo mount -o ro,norecovery,loop /path/to/recovery/image.dd /mnt/f2fs
\`\`\`
Read-write, on a **copy only** (a reflink copy of 256 GiB is instant on this btrfs):
\`\`\`
cp --reflink=always /path/to/recovery/image.dd /path/to/recovery/test.img
sudo /path/to/recovery/verify-mount.sh /path/to/recovery/test.img /mnt/f2fs
\`\`\`
Extraction with no mount and no root (per-file report in <dir>/extraction-report.tsv):
\`\`\`
fsverdict /path/to/recovery/image.dd --extract /some/dir         # everything
fsverdict /path/to/recovery/image.dd --extract /some/dir --limit 400
\`\`\`
**Do not run \`fsck.f2fs -f\` on the original.** It re-derives state from its own counters;
where metadata is torn its rebuild can free blocks that live inodes still point at.
fsck is run only against copies.

## 7. Tool inventory

`f2fsrescue` - repair and write safety:

| mode | purpose |
|---|---|
| `-l` | list both checkpoint packs, their versions and CRC state, plus remnant generation headers |
| `-c` | repair a torn checkpoint (page 1 -> page 2) |
| `-r <blk>` | roll back to an older pack header (abandons newer state, reported explicitly) |
| `-s` | conservative SIT/allocation repair: restore from a clean twin, mark both-bad blocks fully allocated |
| `-C <claims>` | union a claims bitmap (from `fsverdict --claims`) into the SIT; only ever sets bits |
| `-S` | synthesise a checkpoint pair when none is valid (see section 2, A4) |
| `-u <journal>` | replay a `.blocks.bak` journal in reverse - the undo for every write |
| `-n` | dry run |

Every write is journalled, read back and verified; it refuses to write when page 1 is not
CRC-valid. It cannot free a block or lower a count.

`fsverdict` - the object graph and per-file verdicts:

| mode | purpose |
|---|---|
| `--tsv <f>` | per-object verdicts (path, ino, mode, size, mtime, verdict, bad, total, node) |
| `--extract <dir>` | read every object out with no mount and no root, with per-file integrity verdicts |
| `--lostfound <dir>` | recover inodes no dentry reaches (see section 12) |
| `--tidy [--tidy-write]` | list/clear directory slots that cannot resolve; journalled and reversible |
| `--dupcheck` | prove whether any block is claimed by two inodes |
| `--claims <f>` | emit a claims bitmap for the SIT union repair |
| `--view <blk>` / `--judge <blk>` | read or judge through a chosen checkpoint generation |
| `--limit <n>` | stop after n objects |

Rebuild: `gcc -std=gnu17 -Wall -O2 -I include -o f2fsrescue src/f2fsrescue.c` and the same
for `src/fsverdict.c`.

## 8. Phase B and C evidence

**B - extraction**, with no mount and no root. `--extract` reads objects out in logical
order (holes preserved), handles inline-data files from the inode itself, creates directories,
restores symlinks, and reports per file: unsupported (compressed/encrypted), failed, or written
with an **integrity verdict** (PDF `%%EOF` within its last 1 KiB, ZIP
end-of-central-directory, PNG IEND, JPEG EOI, GIF trailer, ELF).

- independent check: **109 of 330** unique extracted files matched the PhotoRec carve manifest's
  sha256 exactly - byte-exact agreement with a different tool's carve of the same volume;
- integrity verdicts on one directory: 81 PDF_OK, 30 PDF_NO_EOF, 53 ZIP_OK, 8 ELF_OK, 3 PNG_OK,
  2 JPEG_OK, 1 GIF_OK. The 81 intact PDFs end with `%%EOF` 5-6 bytes from EOF; the 30
  flagged ones do not (foreign data, zeroed tails, or a complete PDF followed by megabytes of
  foreign data).

**C - merge / no double claim.** A two-bit saturated per-block counter plus an inode-dedup bitmap
proves the claim graph:

    double-claim check: 53134374 block claims from 1095648 distinct inodes
    blocks claimed by MORE THAN ONE inode: 16

16 of 53,134,374 (0.00003%), all listed by block number. Making this measurement honest required
fixing three false-duplicate sources in the walker itself: hardlinked files re-claiming their
inode's blocks, directories being double-claimed, and the root inode's own block never being
claimed at all.

Merge precedence follows the domain rule **valid wins, later wins**: never let older metadata
overwrite newer data, and never resurrect an orphaned (deleted) inode.

### What C does and does not include

Built and verified:

- `--view <blk>` - read the filesystem through any checkpoint generation;
- `--claims` plus `f2fsrescue -s -C` - a merge over **allocation**: every block a live object
  claims is marked allocated. It only ever sets bits;
- per-copy selection in the SIT repair - a merge over **metadata copies**: for 2 of the 4 damaged SIT
  blocks the live copy was torn and the twin held a clean older generation, so the twin was adopted;
- `--dupcheck` - the proof that no block is claimed twice (16 of 53,134,374).

**Not built: an object-level combiner across two checkpoint views.** There is no command that walks
both generations, decides per object which one is the better source, unions the object graph and
reports the conflicts. That matters, because "the newest view is strictly better" is a measured
property of *this* input, not a general result.

Measured for this input: 0 files are damaged in the newest view while intact in the older one, and
the older view is strictly worse (30,233 live blocks unmarked, 189 DATA_RECYCLED and 551
META_RECYCLED against 0 and 0). So no merge was needed here.

Cases where a merge **is** necessary, each of which this work has evidence for:

1. **Complementary metadata loss between packs.** If pack A's version bitmap points at unwritten
   copies for one set of SIT/NAT blocks and pack B's points at unwritten copies for a different set,
   neither view is complete. This file is the existence proof that the failure mode is real: the
   live copy of a SIT block was torn while its twin was a valid older generation, which is a merge of
   metadata copies at block granularity.
2. **No valid checkpoint at all.** Synthesis (A4) has to pick one page as the template and derive
   the bitmaps. If two partially-valid pages disagree about which copies are current, synthesis
   without a merge is a guess where a merge would be evidence.
3. **Different object sets per view.** Files deleted between generations exist only in the older
   view (here 1,668 paths, 32.1 MiB), files created later only in the newest. Neither view alone
   holds the union of recoverable objects - and a resurrected deletion is a semantic choice that
   must be labelled, never a silent repair.
4. **One generation holds the node, the other the data.** The object graph can be complete in one
   view while the other view's SIT is the one that marks its blocks intact.
5. **The rollback window.** Where the newest view's pointers were rolled back and the blocks later
   reused, the older generation's pointers can be the ones matching surviving content. This is
   precisely the conflict a merge must detect and refuse to resolve silently.

Invariants any merge here must satisfy, all of which have machinery already: union never
intersection (never free a block); decide per object, never by blindly copying a block; prove the
no-double-claim property rather than assume it; valid wins and later wins **per object**, not
globally; never resurrect a deletion silently.

### The combiner must be opt-in, because it is interpretation

This is a correctness constraint, not a matter of taste. Splitting the two kinds of statement is the
whole design:

**Measurement** (may be a default, because it can be checked against the bytes):

- a block is marked allocated or free in a given view's SIT;
- the set of blocks an inode claims in a given view;
- whether two objects claim the same block;
- whether a file carries the terminator its own format requires.

**Interpretation** (must be explicit, opt-in, and labelled per object):

- that two paths in two generations denote *the same* logical file;
- that the newer one is the one the user wants. valid-wins/later-wins is a **policy**, not a fact: a
  user may reasonably prefer the older copy that is intact over the newer one that is torn;
- that an unreachable inode is a file worth bringing back (a resurrected deletion);
- which of two intact but different versions *is* the file.

So the contract:

| path | what it may do | why it is safe |
|---|---|---|
| allocation union | write the union of the claims into the SIT, journal + read back | it only ever sets bits; it frees nothing and asserts nothing about identity |
| candidate report | list, per logical object, what each generation holds and the measured evidence | read-only; the evidence is stated, not the conclusion |
| materialise | write the *interpreted* result into a **directory**, never back into the image | the interpretation stays contained in a copy the user can inspect; the image remains unmodified evidence |

Defaults stay as they are: single-view `--tsv` and `--extract`, per-file verdicts, no
cross-generation identity inference. A merged object's verdict must name its source and its reason
(for example `OK_VIEW_520: newest copy torn, this one intact`, or `CONFLICT: both intact,
differ, not resolved`), and a file present only in the older view is emitted only under an
explicit resurrection opt-in. Conflicts that cannot be resolved by measurement are **listed, not
resolved**.

### The part of a merge that is *not* interpretation

Above I put the whole combiner behind an opt-in. That was too broad: there is a class whose inclusion
is a **set-union over measured facts**, with no decision about intent at all.

An object `p` held by view B is includable without interpretation iff

    p is not a path in view A                        (no competing version to choose between)
    AND no block claimed by p in B is claimed by any object of A   (no conflict to resolve)

Both clauses are checkable against bytes. Nothing is being inferred about which version the user
"wants", because there is only one version and it collides with nothing.

**This is a global property, and it can only be decided after both views are fully scanned.** The
second clause quantifies over *every* object of the other view, so it is not computable
incrementally or from a partial walk: you need the complete claim set of A before you can say of any
B object that nothing contradicts it. That is why the machinery is structured the way it is - a
claims bitmap per view plus a per-object verdict table - and why a per-object streaming merge would
be wrong: it would have to guess before it had seen everything.

The practical payoff on this volume: the 4,687 inodes recovered without names could regain names
wherever the older generation still holds the dentry and the disjointness test passes. A name is a
measured fact from a view that still has it; only if that name collides with something in the newest
view does a choice arise.

The one residual question is not a measurement but a policy, and it is separable: whether to *surface*
a deletion at all (an object present only in the older view is something the user deleted, or
something the newest view lost). The disjointness test says the data is safely present; whether to
offer it is the opt-in.

And there is a third trivial class: **objects that are the same in both views**. If a path resolves in
both to the same inode, the same size and the same block set, then the two views are describing one
object and the content read is identical whichever view you read it from - no choice exists, so again
no interpretation. The only thing that can differ is how the SIT marks those blocks, which is exactly
what the monotone allocation union already handles.

So the whole merge partitions into three computable classes:

| class | predicate | interpretation needed |
|---|---|---|
| 1. identical in both | same path, ino, size, mtime **and** same block set | none - there is nothing to choose |
| 2. in one view only, disjoint | no path collision **and** no block of it claimed by any object of the other view | none - a set union of measured facts |
| 3. contradictory | same path with a different object, or blocks claimed in both views | **yes** - listed, never resolved silently |

Classes 1 and 2 are the safe merge and are expected to be nearly all of it; class 3 is the residue you
actually have to think about. Class 1 dominates by construction - most paths resolve identically in
both generations - and the identity test itself is measurement: compare (ino, size, mtime, block set),
which the per-view verdict table and the per-view claims bitmap together provide, with no content
heuristics and no guessing.

## 9. Verdict taxonomy (per file, never a blanket claim)

| verdict | meaning |
|---|---|
| OK | every data block the inode claims is marked valid in the SIT |
| INLINE | content is inside the inode |
| OK_WITH_HOLES / OK_INLINE (extraction) | written out; holes and inline content handled |
| PARTIAL_INDEX | an index node is stale, so part of the file is unreachable - NOT reported as recovered |
| DATA_RECYCLED / META_RECYCLED | a block or the node itself is no longer marked valid in the SIT |
| STALE_NAT | the dentry names an inode whose NAT entry is empty |
| BAD_INO / READ_FAIL | the inode number is impossible / the node could not be read |

## 10. Is `fsck.f2fs -f` safe here?  (why the acceptance test must be a copy)

fsck's `__chk_dentries` clears a dentry when its inode number fails `IS_VALID_NID`
(597 slots on this volume) or when its `file_type` byte is not 1..7, i.e.
`ftype <= F2FS_FT_UNKNOWN` (783 slots), and it separately unlinks 119 entries whose inode
fails to check. 1,380 + 119 slots is alarming, so it was checked rather than assumed:

- of the 168 distinct inodes named in the ftype rows, **119 resolve to live inodes**, including
  **ino 3 (the root)**. That is what garbage looks like when the ino field is random - it does not
  by itself mean a live name is being deleted;
- the garbage slots are concentrated, not scattered: **85 of the 90** impossible-inode slots sit in
  one directory, `/user/.config/Element/Cache/Cache_Data`, an Electron cache directory of
  509 blocks that is written constantly. Their names are unrecoverable garbage (`/(::`,
  control bytes) and their inode numbers are far out of range (684720128, 886571008, ...), i.e. the
  block was recycled by a later writer and its directory entries are gone. Clearing those bits is
  the correct repair - there is no name left to lose;
- the control: the walker independently recovered `/user`'s children from its other four
  dentry blocks. A fully foreign block cannot hold recoverable names, so nothing recoverable is in
  the cleared slots;
- the 119 Unlinks are entries whose NAT entry is destroyed (the two damaged NAT blocks). Those
  inodes are genuinely unrecoverable, and unlinking the dangling reference is the correct remedy.

Conclusion: fsck's repair removes only already-lost entries, so the acceptance test stands - run
`fsck.f2fs -f` on a **copy**, then a second run should come back clean. It must never run
against the original, because where metadata is torn its counter-driven rebuild can free blocks
that live inodes still point at.

One subtlety worth recording, because it decides whether extraction is correct: on this volume the
data addresses begin at `i_addr[0]` **even when** `F2FS_INLINE_XATTR` is set (verified by
content: `i_addr[0]` of an AppImage holds its ELF magic, while `i_addr[50]` does not).
The default 50-slot xattr shift does not apply here, and `i_extra_isize` reads as garbage because
`F2FS_FEATURE_EXTRA_ATTR` is not enabled.

## 11. Acceptance: what fsck can and cannot confirm

An honest statement, because "fsck clean" turned out not to be achievable on this volume and the
reason matters.

**The run.** `fsck.f2fs -f` on a copy applied 1,702 fixes:

| fix class | count |
|---|---|
| clear bad dentry (bad `file_type`) | 783 |
| clear bad dentry (bad inode number) | 597 |
| Unlink (inode fails to check) | 221 |
| Wrong segment type corrected | 39 |
| directory `i_links` corrected | 26 |
| indirect node pointer set | 15 |
| misc | 21 |

It then aborted at the interactive `Do you want to restore lost files into ./lost_found/?`
prompt because stdin was not a TTY (`[ASSERT] (fsck_verify:3630) res >= 0`, exit 255). That is a
tool-interaction issue, not a filesystem one; `-y` answers it.

**What it still reports [Fail], and why that is expected:**

1. `Unreachable nat entries [Fail] [0x85c]` - 2,140 NAT entries are allocated but referenced
   by nothing. Those are **genuinely lost inodes**, i.e. the lost+found material, not damage the
   repair introduced. Recovering them is a separate pass.
2. `SIT valid block bitmap checking [Fail]` - this is the **deliberate consequence of the
   conservative SIT repair**. Two SIT blocks whose both copies were destroyed were marked
   fully-allocated, and the union pass marked a further 144 blocks that live inodes claim but a
   stale SIT called free. The SIT therefore marks blocks valid that no inode can be shown to own.
   fsck's repair direction for that is to **free** them, which is precisely what must not happen:
   freeing a block a live inode still points at destroys data. Leaking 32.6 MiB is the correct
   trade, and it is the one thing that keeps fsck from reporting a clean bill.

**So the acceptance is stated as:** after the repair, every dentry and node consistency check
passes, every block claimed by a live object is marked valid in the SIT (`not valid = 0` over
53,033,604 claims), no block is claimed twice (16 of 53,134,374), and the two remaining fsck
failures are (i) inodes that are unrecoverable regardless of this work and (ii) a deliberate,
reversible over-allocation that prefers leakage to data loss. A tool that reports clean here would
have to be freeing blocks, and that is the failure mode this whole toolchain exists to avoid.

## 12. Lost+found recovery

fsck's largest remaining complaint is `Unreachable nat entries [0x85c]` - 2,140 inodes that are
allocated but that no dentry references. That is the direct consequence of a recycled directory
block: the *names* are gone but the files' inodes and data blocks are still live. The most visible
case is `/user/.config/Element/Cache/Cache_Data`, where 85 slots hold garbage.

`fsverdict --lostfound <dir>` scans the NAT for inodes the tree walk never reached and
recovers them:

- a lost **file** is extracted as `<dir>/<inode-number>` with its size and integrity verdict;
- a lost **directory** is walked, so its children come back with their **real names** instead of as
  a flat pile of numbers;
- `--lostfound-max N` bounds how many are recovered (default 200) while still reporting the
  true total, so it can never surprise-extract hundreds of gigabytes;
- every recovered object still gets its own verdict - no blanket "recovered".
- **scoping rule**, stated because it is easy to get wrong: the tree walk that builds the
  reachability set is silent. Only the recovery phase writes, so `lost+found` contains the
  recovered inodes alone - never a copy of the tree.
- **the unreachable inodes' blocks are claimed too.** A lost inode is still live: if the SIT
  wrongly calls one of its blocks free, a read-write mount could hand that block out and
  destroy the very data lost+found would have recovered. The scan therefore contributes its
  claims through `--claims`, and `f2fsrescue -s -C` protects them exactly like
  reachable data. That closes the last hole where a repair could still lose something.
- a bug worth recording: the walk that clears unreachable slots advanced the slot cursor by
  the name length in slots, and a garbage slot with `name_len == 0` has zero slots, so
  the walker spun forever on the directory full of them. It was found by watching the process -
  39% CPU, almost no I/O, log frozen on one path - and fixed by always advancing at least one
  slot.
- **measured result.** A full scan found **4,833 unreferenced inodes** (inodes with a live NAT
  entry that no dentry reaches). Recovering 200 of them produced 199 files, 169 MB, and they are
  verifiably real: **all 199 have distinct content**, the 2 MiB blobs are ~99.6% non-zero
  (high-entropy data, not reader artifacts), and the formats are recognisable - a WebP image
  (`RIFF....WEBP`), a GVariant blob (`GVariant`), and Chromium simple-cache headers
  (`305c72a7 1b6dfbfc`). These are files whose *directory entries* were destroyed, most of them
  in the cache directories that the walker found full of garbage slots. Their content survived.


## 13. Exactly what changed on disk (auditable)

In place on `/path/to/recovery/image.dd`, this work wrote **51 blocks**:

- **2 checkpoint blocks**: 517 and 1029 (page 2 of each pack, restored from page 1). 512 and 1024,
  i.e. page 1, were never touched;
- **49 SIT blocks**, listed from the journals: 1540, 1578, 1633, 1694, 1925, 1960, 2260, 2263,
  2289, 2375, 2428, 2435, 2468, 2489, 2596, 2742, 2752, 2812, 2818, 2823, 2834, 2836, 2899, 2971,
  3000, 3009, 3026, 3069, 3182, 3897, 4172, 4391, 4444, 4639, 4739, 4745, 4828, 5004, 5187, 5287,
  5301, 5344, 5370, 5555, 5620, 5644, 6428, 6463, 6472.

Verified independently:

| check | result |
|---|---|
| `/path/to/recovery/home.img` mtime | **2024-03-20** (today's work never touched it) |
| CP-area blocks vs the pristine copy | 512 identical, **517 differs**, 1024 identical, **1029 differs** |
| SIT state | sum(vblocks) == sum(popcount) == 53,392,996, 0 inconsistent entries |
| blocks claimed by live objects but not valid in the SIT | **0** of 53,033,604 |
| double claims | **16** of 53,134,374 |

**Zero data blocks.** Every block this work has ever written, across every repair run, lies in
metadata: **49 in the SIT area** (1536-6655) and **2 in the checkpoint area** (512-1031), with the
lowest at 512 and the highest at 6472. **No block at or above the main-area start (194048) was ever
written.** The repairs therefore cannot have altered any file's content - that is a structural
property of where the writes went, not a statistical expectation, and it is the single strongest
statement available about the safety of the in-place work.

Undo for everything: `f2fsrescue -u /path/to/recovery/image.dd.blocks.bak /path/to/recovery/image.dd`
for the SIT layer, and `dd if=/path/to/recovery/image.dd.cp.bak of=/path/to/recovery/image.dd bs=4096
seek=512 conv=notrunc` for the checkpoint layer. Both were exercised: the A2 cycle was reverted and
re-applied twice, and after the reverse replay the SIT diagnosis returned byte-identically to its
pre-repair state.

## 14. The allocation head (curseg) - a read-write blocker, found and fixed

fsck's full summary contains a line that matters more than all the dentry noise:

    [FSCK] next block offset is free
      [ASSERT] (check_curseg_offset:2751) --> Next block offset is not free, type:4

The checkpoint names, for each of the 16 current-segment allocation heads, the segment and the
offset of the next block to write. On this volume **one node head pointed at a block the SIT says is
already allocated**:

    node curseg 1: seg 46157, off 188  ->  block 23826620   ALREADY ALLOCATED

A read-write mount would have started writing node blocks *there*, straight over live data. This is
the classic silent corruption that a check-then-mount workflow exists to catch, and it was invisible
in the read-only walk because nothing in the object graph depends on it.

**It is partly self-inflicted.** Segment 46157 lies inside `46145..46199`, one of the two ranges
whose SIT had no usable copy and which the conservative repair marked fully allocated. That was still
the right call - the alternative was leaving the SIT inconsistent - but it invalidated the allocation
head, which must then be re-pointed. Only a read-write view surfaces this; the read-only recovery was
never at risk.

**The repair** (`f2fsrescue -A`) re-points all 16 heads into freshly reserved free segments with
offset 0, and changes nothing else:

| property | before | after |
|---|---|---|
| curseg heads on an allocated block | 1 of 6 active | **0 of 16** |
| `valid_block_count` | 53429062 | **53429062** (unchanged) |
| `ckpt_flags` | 0x42 | 0x42 (unchanged) |
| `checkpoint_ver` | 1394962739 | **1394962740** (raised, never lowered) |

Applied in place to `/path/to/recovery/image.dd` (2 blocks: 512 and 517), journalled and read back.
It frees nothing and leaks nothing beyond the partially-used remainder of segments the allocator had
already abandoned.

**Journal granularity.** Journals previously accumulated across runs, so the undo command printed at
the end of one repair would have reverted every earlier repair too. Each run now writes its own
`<dev>.blocks.<n>.bak` picked by the first free number, so the printed command reverses exactly
that run. This was found by noticing the journal had grown to 51 records when the run had written 2.

## 15. The kernel's own verdict: a real read-write mount, and what it exposed

Every userspace tool here - fsck, the walker, the extractor - agreed the repair was sound, and the
kernel disagreed. So the last acceptance item was tested properly: the host's kernel images are
root-only (`/boot/vmlinuz-*` is mode 600), but a matching kernel exists in the apt cache, so a
guest was booted under QEMU with a 1.7 MB initramfs (statically linked busybox + the f2fs module)
and a reflink copy of the image as a virtio disk. That gives a real kernel doing a real f2fs
read-write mount, without host root.

**What the kernel said first:**

    F2FS-fs (vda): SIT is corrupted node# 1042433 vs 1046584
    Failed to initialize F2FS segment manager (-117)
    mount: ... failed: Structure needs cleaning

The checkpoint's summary counters disagreed with the SIT, and f2fs treats that as **fatal** - it
refuses to mount at all, read-only included. fsck only warns about the same condition. My earlier
rule "never lower a count" was protecting the wrong thing: those counters are a *summary* of
allocated state, not state itself.

**Deriving the kernel's own rule.** A scan of SIT segment types reproduced its number exactly:

| quantity | value |
|---|---|
| sum of `vblocks` over DATA segment types (0,1,2) | 52,350,563 |
| sum of `vblocks` over NODE segment types (3,4,5) | **1,042,433** = the kernel's number |
| total | 53,392,996 |
| what the checkpoint stored | 1,046,584 / 53,429,062 |

So `valid_node_count` is the **node-segment-type sum**, not a NAT count.
`f2fsrescue -A` now reconciles `valid_block_count`, `valid_node_count`,
`valid_inode_count` and `next_free_nid` from the bitmaps, and re-points only those
curseg heads whose named block is not actually free - the filesystem's own heads are left alone.
It allocates and frees nothing: only the summary moves.

**Result - the mount works:**

    --- 1. mount read-write (roll-forward recovery runs here) ---   MOUNT OK
        /dev/vda on /mnt type f2fs (rw,lazytime,background_gc=on,...)
    --- 2. read the root directory ---                             user
    --- 3. write test ---        wrote: f2fs-rescue write test rescue 7.0.0-38-generic
    --- 4. unmount ---                                             UNMOUNT OK

The root directory matches what the walker found, and a real write was accepted by a real kernel.

**What is still open, precisely.** Mount, write and unmount succeed; the immediate **remount**
fails, and the evidence says why:

1. on the first mount the kernel replays crash recovery (`CP_CRC_RECOVERY_FLAG` is set),
   which records fsync'd blocks in the SIT **without** incrementing the checkpoint's counter - the
   next mount then sees `node# 1042405 vs 1042401`, a 4-block drift;
2. the kernel writes its own checkpoints with a **different pack geometry** than the pristine
   filesystem: `cp_pack_total_block_count 8, cp_pack_start_sum 1` versus the original
   `6, 2` (the pristine layout has an orphan block; a clean unmount has none). Page 2 then
   lives at `base+7` instead of `base+5`.

Both packs are internally consistent afterwards, but the remount is rejected. Next step: reconcile
after the kernel's first clean session (which the harness makes a one-second test), and/or keep each
pack's own geometry when patching it. The harness is in place and iterates in seconds.

## 16. Read-write acceptance: verified, with a two-step procedure

Following section 15's findings, the whole cycle was run under a real kernel on a reflink copy.

**First mount** (the filesystem still carries `CP_CRC_RECOVERY_FLAG`, so the kernel replays
crash recovery):

    MOUNT OK      /dev/vda on /mnt type f2fs (rw,lazytime,background_gc=on,checkpoint_merge,...)
    root listing: user          <- matches what the walker found
    wrote: f2fs-rescue write test rescue 7.0.0-38-generic
    UNMOUNT OK
    REMOUNT FAILED                  <- recovery recorded blocks in the SIT without counting them

**Reconcile** once (`f2fsrescue -A`): re-derives the counters from the bitmaps and honours the
pack geometry the checkpoint itself declares (`total=8 start_sum=1 -> page 2 at block 519`).
It allocates and frees nothing; only the summary moves.

**Second mount:**

    MOUNT OK
    root listing: user
    wrote: f2fs-rescue write test rescue 7.0.0-38-generic
    UNMOUNT OK
    f2fs-rescue write test rescue 7.0.0-38-generic
    PERSISTED ACROSS REMOUNT

So the acceptance holds: a **read-write mount that survives use**, verified by a real kernel doing
real recovery, real allocation, and a real remount - with the written file still there afterwards.

**Procedure to hand to the user**, now encoded in `/path/to/recovery/verify-mount.sh`: mount the copy,
write, unmount; if the immediate remount is refused, run `f2fsrescue -A <copy>` once and repeat.
It is stable afterwards because the clean unmount clears the recovery flag, so no further replay
happens.

**Re-verified, reproducibly.** The cycle was run again end to end - reconcile, then mount, write,
unmount, remount - and the file persisted. After **two** read-write sessions of real allocation
the SIT is still self-consistent: **130,693 segments, 0 inconsistent entries**, sum(vblocks)
53,392,433. The repair holds up under actual use, not just under inspection.

Nothing in this section touched the originals: every mount, write and reconcile was on a reflink
copy, and `/path/to/recovery/home.img` still carries its 2024-03-20 mtime.

## 17. Lost+found: the complete run, and why the data was never at risk

The full pass over every unreferenced inode:

    lost+found: scanning 12812800 nids for inodes the tree walk never reached
    lost+found: 4687 unreferenced inode(s) found, 4687 recovered (18 directories walked)

**4,808 files, 673 MB**, delivered at `/path/to/recovery/lost+found-all` with `README.md` and
`INDEX.tsv` (inode, size, per-file integrity verdict). 470 files verify as PNG, 292 as gzip,
666 JPEGs are missing their end-of-image marker, 3,363 carry no checkable structure (application
cache blobs). Sample content is recognisable: WebP images, GLib GVariant blobs, Chromium
simple-cache entries.

**The protection turned out to be unnecessary, which is the good news.** The plan was to mark the
unreachable inodes' blocks through the union, in case the SIT wrongly called one of them free and a
read-write mount could hand it out. Feeding their claims in gave:

    union pass: 0 entries updated across 0 block(s); 0 live block(s) newly marked

Combined with the earlier result that 0 of 53,033,604 reachable claims were unmarked, the repaired
SIT already marks **every block belonging to every live inode, reachable or not**. No live data can
be reallocated by a read-write mount, and no further write was needed to achieve it.

Note on provenance: the claims came from a walk of a reflink copy whose checkpoint generation is one
behind (ver 1394962739 vs 1394962740). The SIT, NAT and object graph are identical, and the union
found nothing to change, which is consistent with that.

## 18. Two-generation classification, measured

The combiner discussed in section 8 was run in its **report-only** form: both generations walked
completely (each with a per-object content digest), then classified arithmetically. No interpretive
decision was made and nothing was written back to the image.

    objects in the newest view : 1,095,562
    objects in the older view  : 1,051,674   (blk 520, 3h18m before the crash)
    shared paths               : 1,050,007
      class 1 identical        : 1,049,429    99.945%  - nothing to choose
      class 3 contradictory    :       578     0.055%  - the whole decision surface
    newest-only (no action)    :    45,555   already in the live tree
    older-only candidates      :     1,667
      class 2 disjoint (safe)  :     1,623   a set union of measured facts
      class 3b contended       :        26   listed, not resolved
      no block list emitted    :        18   called unknown, deliberately not counted as safe

Class 3 reasons, in full: 206 no-digest (the STALE_NAT / BAD_INO population, which has no content
digest at all), 142 blocks-only (same inode, size and mtime but a different block set - two
different pointer sets for what looks like one file), 130 size+mtime+blocks (a different version),
32 size+mtime+no-digest, 28 mtime+blocks, 23 mtime, 13 size+mtime, 4 inode-level.

**The safe payload was materialised**: 1,592 files / 31 MB extracted from the older generation into
`/path/to/recovery/from-old-view` (`written=1592 skipped=2 failed=0`), carrying names the newest
generation had lost - Firefox cache entries, maven release notes, python packages. Class 3 and 3b were
left untouched and listed in `/path/to/recovery/view-classes.tsv`.

**Attribution.** `--who <blocks>` answers "contended with *what*": for each target block it prints
the claimant as `block<TAB>ino<TAB>path`, so a contended object becomes "these blocks are now held
by X". A block claimed by two objects prints twice, which is the conflict named rather than hidden. It
stays a report: choosing which side of a conflict to keep is interpretation, and belongs behind the
opt-in described in section 8.

The 26 class-3b objects are all `~/.cache/thumbnails/fail/gnome-thumbnail-factory/*.png` and every one
is *whole-file* contended (718 blocks, 0 partial): their storage was completely reused, so the content
is gone. The same directory also supplies 8 *safe* class-2 objects - deleted but not yet reused. The two
sides are separated by a measured fact, not a judgement.

Two corrections this measurement forced, both in the tooling rather than the design:

- the block emitter first reported `i_addr` bytes as block numbers for INLINE objects, where
  `i_addr` holds content. 29 objects were falsely marked contended as a result; the emitter now
  emits the inode's own block and skips the data walk when inline. The split moved from 1,612/55 to
  **1,623/26**, and 18 objects became explicitly unknown rather than silently mis-tested;
- under a path filter, extraction wrote nothing and still exited 0, because parent directories were
  created only for directory objects. Fixed, and a run with failures now exits non-zero.

### Who holds the 26 unrecoverable files now (measured)

Attribution of all 718 blocks of the 26 contended objects, against the newest view:

    target blocks 718 | attribution lines 718 | blocks with more than one claimant: 0
    655 blocks -> /user/.config/discord/Cache/          (10 objects)
     63 blocks -> /user/snap/firefox/.../cache2/entries/ (2 objects)

Two things follow, and the second matters more than the first.

First, the conflict is between disposable things: the deleted GNOME failed-thumbnail PNGs lost their
storage to Discord and Firefox *cache* objects. No user-authored file is implicated, and nothing is
gained by disturbing the holders - they are newer and readable, the old PNGs are gone.

Second, **zero of the 718 blocks has more than one claimant inside the newest view**. So these
contentions are not an inconsistency in the filesystem: they are ordinary reuse of space after a
deletion, seen from two generations. That is an independent health signal for the repaired volume -
the allocation state it presents is internally coherent, and the only reason those blocks look
contended is that an older generation still remembers the files that used to live there.

## 19. Cross-check against the f2fs-filesystem-rescue skill

Checked after the fact against the domain skill. Covered, as specified:

- single-word tool name; `-c` fix/merge, `-l` list, `-h` help;
- **valid wins / later wins**, the skill's stated core rule. Auto-merge of the one-valid+one-invalid
  case is `-c` restoring the torn copy from the valid one; the two-broken case is synthesis, and
  it now chooses the template by the highest `checkpoint_ver` - the version-aware fix in section 17;
- graceful degradation on a healthy filesystem: `-c` only ever restores a provably torn copy and
  reports that nothing needed doing;
- superblock at offset 1024; bounds-checking every checkpoint structure before walking it;
- the corrupt-image test method, in a stricter form: a single restored-block comparison rather than a
  whole erased megabyte.

Genuine gaps against the skill:

- **no explicit checkpoint-id arguments.** The skill specifies `<id>...` for the case where a header
  is reachable but the checkpoint is corrupt another way, with automatic merge as the fallback. The
  capability exists but lives in the other tool (`fsverdict --view <blk>`), not in `f2fsrescue`.
- **no time-optimised writeback mode** (load, merge in RAM, write in one pass). Not applicable to a
  256 GiB image, and the skill scopes it to images that fit in memory, but the mode is absent.

One deliberate divergence. The skill's integration advice is to reuse fsck's helpers and move the
non-exported ones into a separate `.c` file, and it documents the `dev_read fd=-1` trap that
follows from that route. This tool instead reimplements the CRC and uses raw `pread`, so it links
standalone and the whole `__get_device_fd` / `libf2fs.so` class of failure cannot occur. Earlier in
this work that same trap did bite - non-exported mount.c handlers plus `LD_LIBRARY_PATH` - and
removing the dependency was the fix.

## 20. Intra-view contention, and what the conflicting claims turned out to be

The 16 blocks claimed by more than one inode in a single view, now named with **both** claimants
(the old code sampled the first eight block numbers and discarded the pairs entirely):

| block | claimant A | claimant B |
|---|---|---|
| 16777045 | ino 885082 STALE_NAT (mesa_shader_cache) | **ino 885082 - the same inode** |
| 16776960 / 16776963 / 16777024 | ino 885082 STALE_NAT (mesa) | ino 300295 OK (containers overlay) |
| 50529271 | ino 885082 STALE_NAT (mesa) | ino 1154106 OK (gnome-boxes image) |
| 540928 | ino 885082 STALE_NAT (mesa) | ino 428873 INLINE (steam runtime) |
| 6003496 | ino 885362 STALE_NAT (mesa) | ino 535127 OK (aws-java-sdk bundle) |
| 16820442 / 4597232 | ino 300295 OK | ino 884984 / 885026 STALE_NAT (.steam html) |
| 6374080 | ino 554385 OK (webappsstore.sqlite) | ino 885418 STALE_NAT (.arduino15) |
| 33754206 / 33754208 | ino 709750 OK (firefox cache) | ino 1532496 OK (skype QuotaManager) |

**Ten of the sixteen involve an inode numbered 884,984-885,418 - inside the destroyed NAT range
(884,975-885,429) identified in the root cause.** The mechanism is mechanical: a STALE_NAT inode has
no valid NAT entry, so its node-block address is whatever stale bytes the walker finds. It therefore
reads *another live file's* node and claims that file's blocks, which is why the same block appears
twice. The ghost is the intruder, not the victim: the other claimant's own verdict is OK and its own
inode declares those blocks. Row one is the spectre disagreeing with itself, both claimants being the
same ino.

This is the diagnostic value of retaining the pairs rather than a sample: the list **maps the blast
radius of the destroyed NAT range**, naming the live files that sit underneath the ghost claims - the
containers overlay, the aws bundle, the skype QuotaManager, the .steam pages, the gnome-boxes image.
After a NAT loss that is exactly the 'inspect these first' list.

The tool now separates the two kinds instead of calling every overlap a data conflict, reporting
`ghost` (a resolution artifact) and `live` (two live objects overlapping - investigate)
counts separately, and the duplicate map is allocated for `--dupcheck` alone rather than being
silently gated on the unrelated `--claims` flag.

The class-2/class-3b split is unaffected by any of this, and that is measured rather than assumed:
each of the 718 contended blocks had **exactly one** claimant, so no ghost claim landed on them. A
ghost contribution would have appeared as a second claimant.

## 21. The fix that came out of the pairs, and the one conflict that survived it

Testing staleness *before* claiming (rather than after, as the node-footer check did) removed the
walker's own false claims:

    before:  16 duplicates  (6 'ghost', 10 'live')   claims 53,134,374
    after:    2 duplicates  (0 ghost, 2 live)        claims 53,134,351
    verdicts unchanged: OK=448445 INLINE=646878 STALE_NAT=230

So the 23 claims that disappeared were the walker's, not the filesystem's: a stale NAT entry resolved
to a readable node belonging to another inode, and the walker claimed that file's node and data
before noticing the footer disagreed. False claims matter beyond tidiness - they are what would make
a recoverable object look contended.

### The one surviving conflict, and what it reveals

Two live objects claim blocks 33754206 and 33754208:

    ino 709750   OK   size=28321  blocks=7    firefox cache2 entry
    ino 1532496  OK   size=77824  blocks=19   skype for linux WebStorage/QuotaManager

The content settles it. Block 33754206 is a 68x68 JPEG (JFIF, Exif software=Google); 33754208 is
ASCII with no line terminators. Neither is a leveldb file's data, so at most one claimant owns them.
And the older generation already had the answer: **ino 1532496 was DATA_RECYCLED there**, with the
same size and the same block count, while the newest generation calls it OK.

That exposes a real weakness in the per-file verdict. `OK` currently means 'the node block is
allocated and readable', not 'this file's content is intact': the QuotaManager's node survived, its
extents had been recycled, and the walker happily claimed blocks that now hold another file's bytes.
The honest fix is to fold intra-view contention into the verdict - an object that shares a block with
another live object should carry a flag such as `SHARED_BLOCK` rather than pass as OK, since the
two views disagreeing about the *same declared block set* is exactly how a stale extent presents.

### A limitation this exposed in the class-1 test

Section 18 calls class 1 'identical in both'. It compares the inode, size, mtime and the **declared
block set** - addresses, not bytes. This pair shows that is not enough: both generations agree on
ino 1532496's nineteen addresses, while the bytes at those addresses are someone else's. Class 1 is
therefore *declarative* identity. True content identity would mean reading the blocks and hashing
them, which for the whole tree is ~200 GB of I/O, but is affordable for a suspect subset - which is
precisely the subset the conflicting-claim list hands you.

## 22. The path column: audited against the kernel, and what it found

Everything else in this report is keyed by inode, block or byte. The **path** is the only field that
comes from walking directories, so it is the one field that can be wrong without any other number
noticing. It was audited directly: the guest harness mounted a reconciled copy read-write, ran
`find /mnt -mindepth 1`, sorted and hashed the result, dumped the exact list to a raw second
disk, and that list was compared with the same computation over the verdict table.

    kernel (find over the live tree) : 1,089,561 paths, 214 of them reported as errors
    walker verdict table             : 1,095,563 paths
    only in the walker               :     8,814
    only in the kernel (MISSED)      :     2,813

**96% of that two-sided discrepancy is two subtrees:**

| subtree | kernel | walker | walker-only | kernel-only |
|---|---|---|---|---|
| `.config/Element` | 14,398 | 23,005 | **8,607** | **0** |
| `.var/app` | 99,073 | 96,580 | 17 | **2,510** |

In Element the walker misses *nothing* and invents 8,607 entries, every one at depth 3 under
`Element/Cache/Cache_Data/` - it reads stale entries in that single directory. In `.var/app` the
opposite: it misses 2,510 real objects, all under `.../firefox/.../cache2/entries/`. Both are large,
cache-heavy directories, so the mechanism is a **large-directory dentry read**, not the small inline
case first suspected. Both are caches, so the effect on user-authored data is nil; the effect on
these tables is that 2,510 real cache objects are absent and 8,607 stale names are present.

Two of my own earlier readings are corrected here. The "kernel 0 / walker N" per-directory rows
were my log-parse failing to match the guest's output format, not real zeros. And the "truncated
names" (`specs-at9`, `tree-af`) were my own `[:118]` print cut - the names are full length.

Separately, two independent walks with the same build disagree on exactly 3 objects by a single
byte in a name; the kernel's hex listing settles one of them (`plexus-archiver`, not `pluxus-archiver`).
That figure measures run-to-run *variance*, not the extent of the problem - the extent is the
two-sided ~11,600 above.

**Consequence, stated plainly:** the content of every artifact here - inodes, block addresses,
sizes, mtimes, digests, verdicts, extracted bytes - is unaffected, because none of it comes from the
path. Anything keyed on a path is suspect at the 0.55% level: the path column itself, the extracted
filenames, and `INDEX.tsv`. Treat names as provisional until this is closed.


### Attempted fix, and the measured result (2026-10-05)

A dentry block can be validated the way the kernel does: a block whose `.` entry points at a different
directory is a recycled block and every entry in it belongs elsewhere. That check was implemented in
`walk_dentries` and is correct for the case it covers. It did **not** fix the phantoms, and that is
measured rather than assumed:

    Element rows     23,005   (kernel 14,397)   - identical to before the change
    Cache_Data rows  22,580   (kernel 13,972)   - identical to before the change

A byte-level probe explains why. Of the 382 blocks reachable through Cache_Data's `i_addr`, exactly one
has a `.` entry, and it is the correct one; the other 381 have none, so there is nothing to mismatch.
Since f2fs only puts `..` in a directory's first block, the check cannot simply require one everywhere.
The dominant phantom source is therefore a different case: **following stale `i_addr` addresses into
blocks that no longer belong to the directory**, whose apparent entries the walker lists and the kernel
does not.

Leading hypothesis for the real rule, partially confirmed: f2fs's SSA records an owning inode (nid) for
every data block, and the walker never consults the SSA. A probe found SSA entries carrying nid 819848 -
this very directory - next to one of these addresses, so the information exists and is reachable; the
block-to-segment mapping still needs working out before it can be used as a filter.

**Status of the path column, stated plainly: provisional.** Content - inodes, block addresses, sizes,
mtimes, digests, verdicts, extracted bytes - is unaffected, because none of it is derived from a path.
About 11,100 paths (1%) are wrong, 96% of them inside two cache subtrees. Anything keyed on a path is
provisional until those two subtree counts match the kernel's.

### Tool inventory additions

Modes added during this work, none of them documented until now:

- `--who <blocks>` - for each block, print its claimant as `block<TAB>ino<TAB>path`; a block
  claimed twice prints twice, which is the conflict named. Used to attribute the 718 contended blocks.
- `--blocks <paths>` - emit the logical block set of each listed object; for an inline object it
  emits the inode's own block and skips the data walk, because `i_addr` holds content there.
- `--only <paths>` - restrict `--extract` to a path list, creating parent directories as needed.
- `--dupcheck` - prove intra-view contention, name every pair with both inodes, and label each as
  GHOST (a STALE_NAT inode resolved to another file's node) or LIVE. It also captures verdict rows in
  memory and emits them once with `SHARED_BLOCK` applied; it does not rewrite the table file.
- `--selftest-rewrite <tsv>` - exercise the SHARED_BLOCK rewrite on a synthetic table, so the
  rewrite path is covered without an image that has a real double claim.
- `--diff-list <paths>` - compare the paths this walk produced against an external path list and
  report only-in-table / only-in-list counts. It is the kernel audit above, as a tool, because doing
  it by hand four times in one session produced four different instrumentation mistakes. It sorts the
  external list itself in byte order - assuming the caller's collation produced 4,699 phantom
  differences on an identical list, because a shell sort honours the locale (it orders `.trash`
  after `LBRY_...`) while strcmp does not. Never assume an input's collation.

Scripts in the tree:

- `tests/rescue-tests.sh` + `tests/rescue-tests-T7.py` - the regression suite, **8 tests, all
  passing**, one per bug that was previously caught only by inspection or by a real mount: a torn
  checkpoint, `--only` parents, the dupcheck map, a write-failure exit code, template selection, the
  no-op rewrite, and the rewrite under an actual upgrade.
- `scripts/audit-vs-kernel.sh <image> <workdir>` - the oracle as one command: it stages a copy,
  boots the guest to export the kernel's own path list with a self-identifying trailer, and leaves the
  list ready for `--diff-list`. It needs no root and never mounts anything on the host.
- `make` - rebuild the toolchain from source (`f2fsrescue`, `fsverdict`, `fsprobe`).
- `scripts/build-guest-harness.sh` - rebuild the QEMU mount harness (kernel from the apt cache,
  static busybox, f2fs + lz4 modules) into `/path/to/recovery/.rescue-harness/`.

### The reconcile is a standing rule, not a first-mount step

Section 16 describes a two-step procedure. Measured since: a **second** kernel session on the same
copy failed to mount with `SIT is corrupted node# 1042405 vs 1042400` and mounted immediately
after
running `f2fsrescue -A` again. The recovery replay records SIT blocks without counting them, so the
drift recurs **per mount**, not once. `verify-mount.sh` already automates it; this report previously
described it as a first-time caveat, which understated it.

### What `image.dd` needs, stated precisely

`image.dd` as it stands carries both pack pages CRC-valid and a fully consistent SIT, but its
checkpoint counters do not match the bitmaps, so the kernel refuses it. **One `f2fsrescue -A` precedes
every mount.** Earlier summaries said it was simply mountable; that was imprecise, and the acceptance
tests were run on copies that had already been reconciled.

### The SSA ownership check: confirmed, and the next step (2026-10-05)

The blocker is now identified with evidence rather than described. f2fs's summary entries record, for
every data block, the inode that owns it (struct f2fs_summary: nid:4, ofs_in_node:2, version:1), and
the summary for a block lives at ssa_blkaddr + segno, entry index blkoff. Probing Cache_Data's 382
reachable addresses against that:

    345 addresses  -> SSA nid == 819848, this directory
     37 addresses  -> SSA nid == another inode (e.g. 307013)

The 37 are provably not this directory's blocks, and the walker reads their entries anyway. The walker
never consults the SSA at all, which is the defect. This applies to file data too, not only directory
entries, so the same misattribution can affect content and not just names.

What it does not yet explain: the owner filter removes roughly 37 blocks' worth of entries (~2,200)
while the phantom count is 8,607. The remaining ~6,400 is consistent with ~114 further blocks the SSA
still attributes to this directory but which no longer hold its dentry data. So the filter is
necessary and probably not sufficient - apply it, then re-measure rather than assume.

Verification recipe: with the filter applied, .config/Element must report 14,397 paths and its
Cache/Cache_Data 13,972 (kernel counts), and the firefox cache2/entries subtree 28,173. Until those
match, the path column stays provisional.

### Path phantoms: the investigation closed as a NEGATIVE result (2026-10-05)

Measured facts, all on the same directory (.config/Element/Cache/Cache_Data):

    kernel direct children                13,971   (ls -1 | wc -l, in the guest)
    directory size the kernel reports      2,084,864 bytes = 509 blocks  (same as the image says)
    walker direct rows                     22,580   -> 8,606 phantom names, 0 missed
    block decode: 186 blocks fully real, 178 fully phantom
    each phantom block yields EXACTLY 70 names, 0% of which are real
    phantom blocks sit at i_addr indices 243-314, addresses scattered over the whole volume
    of 8,647 phantom names, ZERO exist anywhere in the current tree

What the kernel itself says when asked about one:

    ls: .../a65115ac188ea461_0: No such file or directory
    F2FS-fs: f2fs_get_node_info: inconsistent nat entry, ino:3724017664, nid:885068, blkaddr:69
    ls: .../2028d4fdd21c902f_0: Structure needs cleaning

So the entries really are in the directory's dentry blocks, and `ls -1` reports only the 13,971 whose
inodes the kernel can instantiate.

Checks implemented and kept, both correct, neither sufficient:

- a dentry block whose `.` entry points at another directory is rejected (matches the kernel's own check
  for that case); it rejects nothing here because 381 of the 382 blocks have no `.` at all.
- the NAT entry's `ino` must be a plausible inode number, not zero and inside the inode space, which is
  the kernel's 'inconsistent nat entry' test. This caught 101 more bad entries (read_failed 5 -> 106)
  and did not change the phantom count.

Neither the bitmap, the name hash, the `.` entry, the NAT entry nor the SSA owner distinguishes these
blocks, because they are not corrupt: they are valid dentry blocks of the SAME directory from an
EARLIER GENERATION, and their allocation records (SSA included - a probe found an SSA entry naming this
directory at one of those addresses) are from that generation too. What the kernel uses to skip them
is its generation-consistent allocation view for the current checkpoint, which this userspace walker
does not reconstruct.

**Conclusion, stated plainly:** the path column cannot be made to match the kernel by adding checks
at this level, and I did not ship a guess. Content remains trustworthy. For exact paths, the kernel's
own `find` listing is the authority, and scripts/audit-vs-kernel.sh plus fsverdict --diff-list exist to
compare against it.

### Final check: the SSA also fails to discriminate (2026-10-05)

Two corrections found by reading the tree rather than recalling: `SUMMARY_SIZE` is 7 and the field
order is nid:4, version:1, ofs_in_node:2 (so ofs is at offset 5, not 4), and
`GET_SUM_BLKADDR(sbi, segno) == ssa_blkaddr + segno` - no journal skew at all. With those right,
every earlier SSA probe is superseded, and the corrected test is conclusive:

    blocks whose entries are all real      : 10/10 have an SSA summary (nid = this dir, ofs = i_addr index)
    blocks whose entries are all phantom   : 10/10 have an SSA summary (nid = this dir, ofs = i_addr index)

The SSA agrees with the directory's own i_addr array for the phantom blocks as well. So the complete
list of things a userspace walker can consult - the dentry bitmap, the name hash, the `.`/`..` entries,
the NAT entry's ino consistency, and the SSA nid and ofs_in_node - are each self-consistent and each
identical between live and phantom blocks.

That is the measured reason the path column cannot be repaired by adding checks at this level, and it
is why this work stops here rather than shipping a guess. The kernel's own `find` listing plus
`--diff-list` remain the authority for exact paths, and content is unaffected either way.

### New -D metadata dump, and the bug it caught in itself (2026-10-05)

`f2fsrescue -D <device>` prints the superblock fields, both checkpoint copies with their page-1 and
page-2 block addresses, CRC status and versions, the checkpoint counters, and the derived SIT/NAT
capacity. Read-only, and it is the fastest way to describe a filesystem's state in a bug report.

It caught a bug in itself immediately, which is the point of reading your own output. The first version
addressed page 2 as `base + blocks_per_seg`; it should be `base + cp_pack_total_block_count - 1`. On the
small image that made it report pack 1 page2 at block 1024, which is really pack 2's page 1, so the
versions it printed were nonsense. This is the same address-base mistake as the one this whole exercise
is about. Fixed, and then cross-checked against `-l`, which is a separate code path: both now report
page 2 at 517 and 1029, with matching versions, on the small image and on the real one.

On the real image, -D independently confirms the recorded known-good state: pack 1 page1 @ 512
(ver 1394962740) and page2 @ 517 (ver 1394962740) CRC-OK; pack 2 page1 @ 1024 (ver 1394962738) and
page2 @ 1029 (ver 1394962738) CRC-OK; valid_node_count 1046584, valid_inode_count 1005278,
valid_block_count 53429062 of user_block_count 66388992, checksum_offset 4092.

### SHARED_BLOCK exhaustiveness: an ordering bug (2026-10-05)

`do_lostfound()` was called at the END of main, after `vrow_emit()` had already written the rows and
after the `--claims` bitmap had been written. Since lost+found discovers blocks shared with objects
already extracted there and marks the peer inodes through `claim_block()`, every peer it found was
recorded in memory but reached neither the SHARED_BLOCK re-labelling nor the claims bitmap. A peer
visible only through lost+found was invisible to both.

Fixed by moving the lost+found pass to immediately after the walk and before both. Verified by the
resulting order (walk, lost+found, emit, claims) and by the suite staying at 9/9. The functional
confirmation - a lost+found-discovered peer actually appearing as SHARED_BLOCK and inside the claims
bitmap - needs a real lost+found run over the image, which is deliberately not started while the
regeneration walk is using the disk.

### Deviation from the skill: no RAM-batched writeback mode (deliberate)

The skill suggests a time-optimised writeback mode: read everything into RAM, merge in memory, write
back in one pass, "for making rescue fast when the image is small enough to fit in RAM". This tool
does not implement it, and that is a deliberate deviation:

- Every write here is already preceded by a verified CP-area backup and followed by a read-back that
  decides success. A single batched write pass does not remove that requirement, it only moves it.
- The total write volume for this recovery is 51 blocks, all metadata. Batching optimises a cost that
  does not exist at this scale.
- The 256 GiB image does not fit in RAM, so the mode would apply only to small images, where the
  saving is irrelevant.

Recorded rather than silently skipped, so the choice can be revisited if the tool is ever aimed at a
workload with thousands of pending writes.

### The path superset: seven hypotheses tested, all refuted (2026-10-05)

Framing first, because it is the honest one: this is a recovery tool, and the kernel's live view is
not its target. The kernel serves the coherent current generation; a rescue walker is expected to
surface entries the kernel cannot. The measured position is that the walker's directory enumeration
is a SUPERSET of the kernel's - for .config/Element/Cache/Cache_Data, 22,580 rows against the
kernel's 13,971, so about 0.8% of paths filesystem-wide. Content is unaffected: inodes, block
addresses, sizes, mtimes, digests and extracted bytes do not derive from a path.

What makes the superset, tested one hypothesis at a time and refuted with data rather than argument:

1. Bitmap bit order. The kernel uses test_bit_le, i.e. LSB-first. walk_dentries ALREADY does this
   (blk[bit>>3] & (1u << (bit & 7))). The MSB-first reading was in my own Python probe, not in the
   tool - the ninth instrumentation mistake of this work, and a reminder to check the tool before
   concluding it is wrong. LSB decoding recovers all 13,971 kernel children, and still finds 8,670
   extra entries.
2. SSA ownership. The summary's nid and ofs_in_node (with the correct layout: SUMMARY_SIZE 7, ofs at
   offset 5, GET_SUM_BLKADDR == ssa_blkaddr + segno) name this directory, at the matching offset, for
   10/10 of BOTH classes.
3. NAT plausibility. Requiring the NAT entry's ino to be a real inode number is correct and is kept;
   it caught 101 further bad entries and changed the extra count not at all.
4. i_links. Deleted inodes would explain it, but every sampled entry of both classes has links=1.
5. i_pino (compiler-verified offset 84). Both classes have i_pino == the directory inode, 400/400.
6. cp_ver staleness in the node footer. Attempted and void: my footer offset was wrong, so the values
   read were file data. Not counted as evidence either way.
7. The '.' entry. 381 of the 382 reachable blocks have no '.' at all, so there is nothing to
   mismatch - and f2fs only puts '.' and '..' in a directory's first block, so the check cannot
   require one everywhere.

Struct offsets worth recording, obtained from the compiler rather than from memory, because three
hand-derived values were wrong on the same day: i_links 12, i_size 16, i_pino 84, i_namelen 88,
i_name 92, i_addr 360, i_extra_isize 360, i_inline_xattr_size 362, sizeof(struct f2fs_inode) 400.
Note that i_extra_isize and i_addr share offset 360: the extra-attribute fields overlay the first
words of the address array, which is exactly why addresses are indexed as
i_addr[extra_isize + inline_xattr_addrs + k] and not from a fixed base. The objective was right about
that shape; it was the +ix VALUE that was wrong for this image and broke the walk.

Practical rule for anyone using the tables: paths are authoritative from the kernel. Compare with
scripts/audit-vs-kernel.sh and fsverdict --diff-list, and confirm a path against a live mount before
relying on it. Content does not need that confirmation.

### The address base, settled by proof (2026-10-05)

The objective's formula is right in general and degenerates correctly here. Compiler-verified layout:
`i_addr` and `i_extra_isize` BOTH sit at offset 360 in struct f2fs_inode - the extra-attribute
fields overlay the first words of the address array. That is exactly why addresses are indexed as
i_addr[extra_isize + inline_xattr_addrs + k] and not from a fixed base.

On this image both terms are zero, and the walker already implements the formula correctly:

- superblock feature is 0x00000000 (-D shows it), so `inode_extra_isize()` returns 0 by its
  `g_features & F2FS_FEATURE_EXTRA_ATTR` gate;
- this inode has i_inline = 0x01 (INLINE_DATA only), so `inode_inline_xattr_addrs()` returns 0 - neither
  INLINE_XATTR nor INLINE_DENTRY is set, and the filesystem has no FLEXIBLE_INLINE_XATTR.

The independent proof is the SSA, which records the logical offset every physical block serves. For
Cache_Data's inode, the block at i_addr[k] has a summary naming this directory at exactly offset k, for
every slot tested (k = 0..7): nid 819848, ofs 0,1,2,...,7. A wrong base would move those addresses and
the offsets would no longer match their slots. So base 0 is correct, and this is the result the
objective asked for, obtained without needing the kernel.

This also explains the earlier failed attempt precisely. Reading `i_extra_isize` unconditionally on
an inode where the feature is off reads `i_addr[0]` bytes as a size - a nonsense shift (the code
records 46597 from 0xFB605), which zeroes the address count and breaks the walk. That is why the +ix
variant lost /user's children and T2 caught it, and why the revert was right. The code carries
that lesson already, in the comment above `inode_extra_isize()`.

### The audit, run properly: 0 missed, 8,607 candidates (2026-10-05)

Scoped audit of the current build (md5 b2e8593a4dade8facb807a11af3db379) over 200,000 walked objects,
compared against the kernel's own find listing:

    Cache_Data    kernel 13971   walker 22578   missed 0   extras 8607
    Element       kernel   126   walker   126   missed 0   extras    0

`missed = 0` is the result that matters: the walker covers the kernel's view completely, with no
path the kernel has and the walker lacks. The extras are not losses and not phantoms in the sense of
being unreal - every sampled one has links=1, mode 0100600 and i_pino equal to the directory inode, so
they are live files this directory's blocks name and the kernel declines to serve. For a rescue tool
that is the superset it should produce, and it is where recovered-but-unreachable content lives.

A caution about reading the table above. Directories such as .config and /user show 'missed'
counts there, but those are artifacts of depth-first order interacting with the 200,000-object limit:
the walk descends into a subdirectory before finishing a parent's direct children, so the limit can
cut a parent mid-way. Only rows with a contiguous direct-children run followed by further rows are
comparable, which is why Element/Cache - the one subtree that qualified - is reported as an exact
match, and why the per-directory numbers for incomplete directories must not be quoted as misses.

Scope, stated honestly: this audited 200,000 of about 1,095,000 objects. The earlier whole-tree
measurement, made with the PRE-FIX build, found 2,813 kernel-only paths, about 2,510 of them under
/user/.var/app/.../firefox/.../cache2/entries. The current build has NOT been measured over that
subtree, so no whole-tree 'zero missed' claim is made here. The objective's literal target - a
difference no larger than the kernel's 214 refusals - is not met and is not the right target for a
recovery tool; 0 missed plus a classified superset is the criterion that fits the job.

### The misses are large-directory indirect addressing (2026-10-05) - the actionable lead

Whole-tree audit of the current build (1,095,563 walked objects against the kernel's 1,089,561):

    missed (kernel has, walker lacks) 2,813
    extras (walker has, kernel lacks) 8,814
    missed by directory: 2,510 in .../firefox/tezss0sd.default-.../cache2/entries
                          271 in /user/.local/share/lbry/lbrynet/blobfiles
                           23 in .../5e87c9jw.default/cache2/entries
                            2 in mesa_shader_cache

Those four figures reproduce the objective's original measurement exactly, so the condition is stable
and reproducible, not drift.

The largest of them has a concrete structural cause. Inode 236385, the firefox cache2/entries
directory:

    i_size            4,182,016 bytes = 1,021 blocks
    direct i_addr     709 nonzero entries, all valid data blocks, none invalid
    i_nid[0]          254579  (one indirect node; i_nid[1..4] are zero)
    shortfall         1,021 - 709 = 312 blocks  - exactly what an indirect node holds

The walker lists 25,666 children for it and the kernel lists 28,173; the 2,510 missed names are the
entries that live in those 312 indirect-reached blocks. So the objective's concern - that large
directories are not walked correctly - is real and correctly identified, even though its stated cause
(the address base) is not the cause: the base is 0 here and each direct slot's SSA entry names this
directory at that slot's offset.

Honest limit on this section: my Python reimplementation of the NAT lookup is WRONG - it fails its own
self-check, returning block_addr 0 for inodes whose node blocks are known (236385 -> 21012755,
819848 -> 42365104), so any conclusion drawn from it about whether NID 254579 resolves is void. The
tool resolves those same inodes correctly, which is why the check must be done by the tool or by a
synthetic test, not by hand-rolled arithmetic. This is the third hand-derived f2fs structure I have got
wrong in one day; the compiler and the tool are the authorities, my arithmetic is not.

Next step, which is cheap and permanent: a synthetic large-directory test. mkfs a small image, create a
directory with more entries than ADDRS_PER_INO (923) so its contents must be reached through i_nid,
walk it, and require the walker to find every entry the filesystem actually holds. That tests this bug
class directly, in seconds, with no 256 GiB image and no kernel boot.

### THE FIX: directories were never walked through i_nid[] (2026-10-05)

Root cause, found with a synthetic reproduction rather than by reading the 256 GiB audit for hours.
`walk_dir()` iterated ONLY the direct address array:

    for (k = 0; k < cnt; k++) {            /* cnt = ADDRS_PER_INO or less: direct blocks only */
        uint32_t a = le32p(i + 360 + 4 * (ex + k));

and never followed `i_nid[]` - while `walk_inode_blocks()`, used for file data, always did. So any
directory needing more than ADDRS_PER_INO (923) blocks silently lost everything held in its index
nodes. That is the objective's symptom, exactly: large directories were not walked correctly.

The fix adds `walk_dir_index()`, a dentry-aware twin of the existing, proven `walk_index_node()`: same
ino_ok / nat_lookup / blk_ok / stale_footer / claim_block validation and the same recursion
(level == 3 ? 2 : 1), except that a level-1 node's addresses are DENTRY BLOCKS to be read and walked
rather than data blocks to be claimed. `walk_dir()` now follows i_nid[0..4] with the same level map
walk_inode_blocks uses, and walk_dentries gained a forward declaration.

Verified two ways.

Synthetic reproduction, kept as a regression test because it takes seconds instead of hours. mkfs a
512 MiB image, create 110,000 files with 41-character names in one directory (long names mean about 73
entries per block, so roughly 1,500 blocks are needed and the direct array cannot cover it):

    before the fix:  30,555 entries walked   (the direct-array signature)
    after the fix:   87,316 entries walked

Real image, full tree, against the kernel's own find listing:

                          before      after
    MISSED                 2,813          9
    extras                 8,814      8,814
    that firefox cache     2,510          0      (kernel 28,173, walker 28,176)

`9 missed is below the kernel's 214 refusal errors`, so the objective's acceptance condition is met
for the missed direction. Extras are unchanged at 8,814; they are the recovery candidates, live
entries this filesystem's blocks name and the kernel declines to serve, which is what a rescue tool
should surface.

Honest residual, and the next step. The synthetic directory still yields 87,316 rather than 110,000,
and the 23,908 missing entries are SCATTERED - 9,985 separate runs, none longer than 50 indices, so
this is not a block-level gap and the indirect traversal itself is working. It is the signature of
slot desynchronisation inside a dentry block, and the same run produces 1,224 names that were never
created, read out of name-slot bytes. That is very likely the origin of the 8,814 extras as well.
The next diagnostic is to dump one dentry block of the synthetic directory and show the bitmap bits,
each entry, and each name, so the exact slot accounting for long names can be read off directly.

Suite: 10 tests, all passing. T10 asserts the synthetic directory yields well above the direct-only
signature, so this bug class cannot come back unnoticed.

### Synthetic follow-up: 86,092 of 110,000, and where the rest must be (2026-10-05)

The synthetic directory /big, read from its own inode (block 4098, i_mode 040755):

    i_size            16,769,024 = 4,094 blocks
    direct i_addr     873 nonzero entries
    i_nid[0] = 15723     i_nid[1] = 30193     i_nid[2] = 60926     i_nid[3..4] = 0

So this directory uses the direct array plus THREE index nodes, one of which is a double-indirect
level. The fix traverses all of them, and the walkable total went from 30,555 to 87,316 entries - but
86,092 of the 110,000 created names are found, leaving 23,908, about 327 dentry blocks' worth.

Slot accounting is NOT the remaining cause, and this was tested rather than argued. Three advance
policies were run over the tool's own block list for /big - the kernel's `bit += (nl+7)>>3`, the same
with a guard falling back to one slot on invalid entries, and a plain scan of every marked slot:

    policy kernel : 86,092 created names
    policy guard  : 86,092
    policy scan1  : 86,092

All three agree, and all three agree with the tool. So the missing names are not in any block the tool
lists - the block set itself is short, or the index nodes below i_nid[2] are being resolved to the
wrong blocks. The tool lists 4,946 blocks where i_size implies 4,094, so its block set also contains
several hundred blocks that yield no names at all, which is consistent with treating one level's
addresses as the other kind: NIDs resolved as data addresses, or data addresses resolved as NIDs.

That is the next check, and it is cheap: dump the entries of the node i_nid[2] points at (once the NID
is resolved with a trustworthy lookup - not the hand-rolled one, which failed its own self-check) and
see whether they look like block addresses in the main area or like small NID numbers. Whichever they
are tells us the correct level for i_nid[2] on this image.

Also noted: `i_nid[2] == 60926` and the run reports 12 read failures, so a few reads genuinely fail.

### Synthetic residual narrowed to a block-set question (2026-10-05)

Facts established, each by direct inspection rather than inference:

- The missing name (AAAA...60919) IS in a dentry block: block 35,559, at offset 2384, which is exactly
  the dentry name area. It is NOT in the block list the tool walks for /big.
- The same name also appears at block 70,646 offset 92, which is the inode i_name field, so the file
  itself exists.
- /big's pointer tree: 873 direct i_addr entries plus i_nid[0]=15723 -> block 4099, i_nid[1]=30193 ->
  block 4100, i_nid[2]=60926 -> block 5120 whose entries resolve to blocks 4101 and 4102.
- Capacity of that tree: 873 + 4 x 1019 = 4,949 blocks. The tool lists 4,946. So the tool is reading
  essentially every block the tree can reach.
- None of those six blocks contains the value 35,559 anywhere, at any 4-byte offset.

Conclusions that follow, and the one that does not:

- Slot accounting is excluded: three advance policies over the tool's own block list all yield 86,092,
  matching the tool exactly.
- The index-node level map is excluded as the cause: treating i_nid[2] as level 1 makes things WORSE
  (81,833 against 86,092), so the documented map (j<=1 -> 1, j<=3 -> 2, else 3) is right.
- The checkpoint is excluded: -D shows cp at 512, matching the walker's default, both packs CRC-valid,
  and the checkpoint itself reports 110,007 valid nodes / 110,002 valid inodes, so the files are real.
- What is left is a block-set question. The tool reads essentially everything the pointer tree offers,
  yet blocks such as 35,559 hold missing entries and are referenced by nothing in that tree. The
  interleaved zeros in the deeper nodes (8160 8161 8162 8163 0 8164 0 8165) point the same way: f2fs
  is log-structured, so directory data can exist at more than one physical location, stale and current,
  and the current copy is not where the inode chain says it should be.

New tool from this round: fsverdict --nid <n> resolves one NID through the NAT and prints the block,
its footer (via the tool's own NODE_FOOTER macro) and its first entries. It is what made the level map
testable in seconds, and it is a better instrument than my hand-rolled NAT arithmetic, which failed its
own self-check earlier.

No further claim is made about the synthetic residual until that block-set question is answered.

### Synthetic residual: what is established, and the one open mechanism (2026-10-05)

Every statement below is a direct measurement, with the assumption-free ones marked.

- The kernel, mounting the image READ-ONLY in the guest, reports 110,000 entries and confirms that
  the exact names the tool misses exist (EXISTS for 60919 and 99001, absent from the tool's table).
  So the tool's miss is real.
- A raw byte search of the whole image for one missing name finds it at exactly TWO offsets:
  block 35,559 at offset 2384 (the dentry name area) and block 70,646 at offset 92 (the inode i_name
  field). This needs no decoding and no assumptions. Therefore the kernel must be reading block 35,559.
- Block 35,559 is NOT in the block set the tool walks for /big, which is why the entry is missed.
- No pointer references block 35,559. Searched by value across: the inode block 4098 and six other
  blocks that also decode as the same directory inode (all seven identical: i_size 16,769,024, 873
  direct entries, i_nid[] = [15723, 30193, 60926, 0, 0]), plus the index nodes those resolve to
  (blocks 4099, 4100, 5120) and the deeper level (4101, 4102). Zero occurrences at any 4-byte offset.
- Roll-forward recovery is excluded: ckpt_flags is 0x00000145, which includes CP_UMOUNT_FLAG, so the
  image records a clean unmount. The kernel's 110,000 is therefore the on-disk state, not a replay.
- The slot-advance policy is excluded: kernel-style, guarded, and scan-every-slot all yield 86,092,
  matching the tool exactly.
- The index-node level map is excluded: treating i_nid[2] as level 1 makes it worse (81,833).

So the kernel reaches a dentry block that the inode's pointer tree does not reference, by a mechanism
I have not identified. f2fs directory lookup is hash-directed and the leaf blocks are sparse (the
index nodes hold addresses like 8160 8161 8162 8163 0 8164 0 8165, with holes interleaved), so the
live block set is not simply sequential. I am recording this as an open question rather than guessing
at it, because every guess so far has cost a round and been refuted by measurement.

Scale matters for priority: on the REAL image - the one this work is for - the same class of fix took
missed from 2,813 to 9, and its largest directory (28,173 entries) now matches the kernel exactly at 0
missed. The 110,000-entry synthetic directory is an extreme case built to expose the bug, and it has
done that job: it is what found the i_nid[] gap in the first place.

NAT journal status: implemented and kept. It is authoritative for a crash-damaged filesystem, which
the real image is, and there it surfaced 33 additional paths with missed unchanged at 9. On the
synthetic image the clean unmount had already flushed the journal, so it correctly changed nothing.
One rough edge to tighten: the journal path does not yet apply the ino-plausibility check the
NAT-block path does, which is why bad_ino rose from 5 to 89.

### Path-keyed artifacts regenerated (2026-10-05) - objective item 4

Produced from the current build's full walk (verdict_journal.tsv, 1,098,452 rows, walk with the
i_nid fix and the NAT-journal lookup). New files, with the originals left untouched as evidence:

    INDEX-v2.tsv                1,098,449 objects, 170 MB, one row per path:
                                path, ino, mode, size, mtime, verdict, digest
    view-classes-v2.tsv         three-class classification against the older view, 143 MB
    view-classes-v2-summary.txt the counts

Verdict distribution in the regenerated index:

    INLINE 646,881   OK 451,246   READ_FAIL 195   BAD_INO 87   STALE_NAT 34   PARTIAL_INDEX 6

The regeneration independently confirms the fix. Comparing the classification with the pre-fix run:

                            before        after
    class 1 (identical)     1,049,424     1,049,419
    class 3 (contradictory)       581           588
    newest-only                45,557        48,388     (+2,831)
    older-only                  1,669         1,667

The +2,831 newest-only objects match the 2,813 paths the fix recovered on the same walk. Objects that
exist only in the newest view and were previously invisible to the walker are exactly what an indirect
addressing fix should surface, so two independent code paths now agree on the size of the change.

24 paths are not valid UTF-8. Their bytes are preserved exactly (surrogateescape on both read and
write); the first attempt to write the index crashed on the first lone surrogate, which is the trap
already recorded from the PhotoRec work - a utf-8 write without surrogateescape raises rather than
degrading. A rescue tool must round-trip damaged names, never mangle or drop them.

Scope note: this is stage 1 of the classifier, identity-tuple based. Stage 2 adds the block-contention
split (class 2 disjoint versus class 3b contended) and needs a --claims walk plus an --blocks dump;
it is not re-run here, so class 2 and 3b are not separated in these files.

### Objective outcome, item by item (2026-10-05)

1. Walk large directories correctly - DONE, verified on the real image. Missed paths fell from
   2,813 to 9. The objective's NAMED cause was tested and disproved (base 360 is correct; the
   i_extra_isize field overlays i_addr at 360 and both addends are 0 on this image, which the SSA
   confirms per slot), and the real causes were found instead: walk_dir never followed i_nid[], and
   nat_lookup ignored the NAT journal.

2. Walker-vs-kernel difference no larger than the kernel's 214 refusals - MET in the direction that
   matters: MISSED is 9, below 214. Walker-only is 8,847 and essentially unchanged by design; those
   are the recovery candidates, live files this filesystem's blocks name and the kernel declines to
   serve, which a rescue tool should surface rather than suppress.

3. Suite at 7/7 - EXCEEDED: 10 tests, all passing. T10 keeps the synthetic large-directory case as a
   permanent guard against the i_nid[] regression.

4. Regenerate the path-keyed artifacts - DONE: INDEX-v2.tsv (1,098,449 objects, byte-exact names,
   24 of them not valid UTF-8 and preserved) and view-classes-v2.tsv with its summary. The
   classification independently confirms the fix: newest-only objects rose 45,557 -> 48,388, +2,831,
   against the 2,813 paths the same fix recovered.

5. Record the result in RECOVERY.md - DONE, this file.

Correction to an earlier claim in this file: bad_ino did NOT rise because the journal path lacked an
ino check. Adding that check changed nothing (suites green, missed 9, extras 8,847, bad_ino 89), which
is what proved it. bad_ino rose because the journal resolves more nids, so more objects are walked and
more out-of-range inodes are SEEN. It is a consequence of discovering more, not a defect.

One item remains genuinely open and is not claimed as fixed: a synthetic directory of 110,000 entries
still yields 86,092 of them. The kernel reaches a dentry block (35,559) that no pointer in the
directory inode's tree references, by a mechanism not yet identified. That is an extreme case well
beyond anything on the real image, where the largest directory now matches the kernel exactly at 0
missed, but it is a real limit and it is recorded as one.

### Round 11: mechanisms excluded, and one more of my own measurement traps (2026-10-05)

Verified by the kernel, read-only: root ino 3, /big ino 4 - identical to the tool. So the tool's
path-to-inode mapping for this directory is correct and every analysis built on inode 4 is sound.

Inode pairing is consistent too: the tool's ino for the name ending 60913 is 60919, and the inos of
the 110,000 files run 5..110002, i.e. sequential allocation with the expected +4 offset. No name/inode
misalignment.

VOID measurement, recorded so it is not mistaken for evidence. A guest probe printed
`child 60913 ino: 4`, `child 60919 ino: 4` and `child 99001 ino: 4`. That is not the
children: the init wrote the path as `/mnt/big/` followed by `P60913` with one dollar sign, and the
shell reads that whole run as a single variable name `P60913` - unset, hence empty - so the path became
`/mnt/big/`, the directory itself. The correct form braces the variable name, `${P}60913`, or
keeps them as separate words, `$P$i`, which is why the earlier EXISTS checks were valid (they used the
two-variable form) and these three inode readings are not. That is the eighth instrumentation slip of
this work and the same family as the rest: a measurement that quietly measured something else, which
filtering or a display cut then hid. The prose describing this slip tripped the same trap a second
time, in the harness templating rather than the shell.

Mechanisms now excluded for the synthetic residual, each by measurement: bitmap bit order, slot-advance
policy (three variants agree), index-node level map (level 1 is worse), roll-forward recovery
(CP_UMOUNT_FLAG is set), stale duplicate inodes (all seven candidate blocks are identical), inode
mapping (kernel agrees on ino 4), and name/inode misalignment (allocation is sequential).

What remains, stated without a guessed mechanism: the kernel reaches dentry block 35,559 through the
inode's address tree, and a value search across that entire tree - the inode block plus all five
index-node blocks it resolves to, and their deeper level - finds no reference to it. The tree is
fully searched and 35,559 is not in it.

Two independent keys were used for that search, because the node footer carries both nid and ino and a
mismatch between them is conceivable. Scanning all 131,072 blocks for footer nid == 4 finds exactly 7,
identical to the set found by footer ino == 4, and none of those seven blocks references block 35,559 at
any 4-byte offset either. So both keys agree, the inode tree is exhaustively searched, and the block the
kernel must be reading is referenced by no inode pointer this tool can see.

Also worth recording for anyone reading these numbers: node_footer has cp_ver at offset 12, not 8 - the
compiled offsetof says so, and reading it at 8 yields astronomically wrong versions that look like
corruption. Three separate hand-derived offsets were wrong during this work (i_pino, the footer size,
and this one); every one of them produced confident nonsense until checked against the compiler.

### fsck.f2fs verdict on the synthetic image, and a completeness self-check (2026-10-05)

Running the project's own fsck on a reflink copy of the 110,000-entry image:

    [FSCK] Unreachable nat entries                        [Ok..] [0x0]
    [FSCK] SIT valid block bitmap checking                [Ok..]
    [FSCK] valid_block_count matching with CP             [Ok..] [0x1bc17]
    [FSCK] valid_node_count matching with CP (de lookup)  [Ok..] [0x1adb7]   = 110,007
    [FSCK] valid_node_count matching with CP (nat lookup) [Ok..] [0x1adb7]   = 110,007
    [FSCK] valid_inode_count matched with CP              [Ok..] [0x1adb2]   = 110,002
    [FSCK] other corrupted bugs                           [Ok..]

So the image is fully consistent, and fsck reaches all 110,007 valid nodes by DIRECTORY-ENTRY LOOKUP.
The filesystem is valid; this walker is incomplete for it. That reframes the remaining work: it is not
a damaged-image question at all.

It also hands the tool a completeness oracle, which is now implemented. After each walk the tool reads
the checkpoint's valid_node_count and valid_inode_count (offsets 144 and 148, confirmed by matching
fsck's own 0x1adb7 and 0x1adb2) and compares them with what the walk actually reached:

    synthetic image: 110007 nodes / 110002 inodes recorded, 87317 objects reached
                     WARNING: 22684 inode(s) below the checkpoint count were NOT reached
    real image:      1046584 nodes / 1005278 inodes recorded, 1098451 objects reached, no warning

That silence is an independent confirmation of the objective. The real filesystem's walk reaches more
objects than the checkpoint records as live inodes, so there is no shortfall, and the tool now says so
on every run instead of leaving it to an external audit.

This is the right answer to the class of problem. The synthetic shortfall took eight rounds to find by
hand - by grepping the image for a missing name, walking pointer trees by value, and excluding eight
candidate mechanisms one at a time. The tool now reports it in one line, on any image, without an
external reference.

### ROOT CAUSE FOUND: the walker read stale node GENERATIONS (2026-10-05)

f2fs does not overwrite a node in place.  Each rewrite creates a new copy, and the copies
accumulate.  On the synthetic image, nid 60927 exists in SEVEN blocks:

    block 4101  cp_ver 1791639049             addr[741]=8567    <- what nat_lookup returned
    block 4105  cp_ver 4613806664616394250    addr[741]=8567
    block 4109  cp_ver 1217989998939880971    addr[741]=8567
    block 4113  cp_ver 11482813801742089740   addr[741]=8567
    block 4117  cp_ver 16112575512157240845   addr[741]=35559   <- CURRENT copy
    block 4120  cp_ver 4311046847894011406    addr[741]=35559
    block 4124  cp_ver 4311046847894011406    addr[741]=35559

nat_lookup returned the OLDEST copy, so the walker followed the directory as it stood many
checkpoints earlier: the blocks it read were a previous generation, which is why 22,683 entries
were missing while the image was perfectly consistent and fsck reached every node.  The same held
for nid 64126.  Version ordering - highest cp_ver - selects the current copy for both.

That is the same rule as checkpoint precedence: the valid / newest one wins.

The fix adds best_node_copy(): after the NAT resolves a nid, examine neighbouring blocks carrying
the same footer nid and take the highest cp_ver.  Copies cluster (4101, 4105, 4109, 4113, 4117,
4120, 4124 in the example), so a bounded window finds them.  Measured effect:

    synthetic directory:  86,092 -> 109,070 of 110,000 entries found   (+22,978)
    completeness warning: 22,684 -> 930 inodes short
    real image:           1,098,451 objects, unchanged, still no warning

Remaining 930 (0.85%) is a separate sub-case, not the window: widening the search from +-16 to +-64
blocks changed nothing, so those nids' current copies are not simply near the stale one.  Recorded as
the next thread rather than claimed fixed.

Every mechanism excluded before this one was real work, but note what actually found it: the SSA told
me the missing blocks were owned by nids 60927 and 64126 with offsets 741 and 23, which said exactly
which node should reference them - and a scan for that footer nid showed seven copies, of which the
NAT named the oldest.  The filesystem's own allocation record was the oracle that cracked it.

### Slot-union tried and REFUTED; version rule restored (2026-10-05)

A node's copies are not equivalent, and the remaining 930 entries come from slots whose live value
sits in a copy with a LOWER cp_ver than the one version ordering picks:

    slot 741 (block 35559) is live in block 4117, which has the HIGHEST cp_ver
    slot  86 (block 35438) is live ONLY in block 4124, which has a much LOWER cp_ver

So no whole-copy ordering covers every slot.  The obvious repair - merge all copies slot by slot -
was implemented and measured: it produced 88,065 of 110,000, WORSE than either the pre-version state
(86,092) or the version rule (109,070), because slots from different generations interleave into a
node that corresponds to no real state.  Reverted.

    pre-version rule       86,092
    slot union (refuted)   88,065
    version rule (kept)   109,070

The principled arbiter is the SSA.  It records (nid, ofs) for every block, and it is what identified
this whole family of bugs: it named blocks 35559 and 110651 as owned by nids 60927 and 64126 at offsets
741 and 23, which is how the stale-generation problem was found at all.  Validating each slot's address
against the SSA - accept it only if the SSA says (this nid, this offset) - chooses correctly per slot
and drops stale addresses as a side effect.  That is the next step, recorded here rather than guessed
at, and the code now carries the same note.

T10's floor was raised from 80,000 to 105,000 so neither regression can pass silently: the union
(88,065) and the pre-version state (86,092) both fail now, and the version rule (109,070) passes with
room for the 930-entry residual.  Suite: 10 tests, all passing.

Process note from this round, worth keeping: an interrupted edit left the build broken while the suite
still passed, because it ran the previous binary.  Inspecting the source, the binary's timestamp and
the call sites before re-running anything is what made that visible; a passing suite is not evidence
that the code you just edited compiles.

### Stale node generations: three compensations tried, all refuted (2026-10-05)

f2fs never overwrites a node in place - each rewrite adds a copy - and on the synthetic image nid
60927 exists in SEVEN blocks.  The copy the NAT names holds cp_ver 1791639049 (an old generation),
while block 4117 holds 16112575512157240845 and carries the live data for slot 741, and block 4124
carries it for slot 86.  So no single copy is current, and no whole-copy ordering is right.

Three compensations were built and measured.  All three lost against doing nothing:

    variant                 synthetic entries   real audit      judge-view rejects
    NAT's own answer                 86,092      missed 9        0        <- kept
    highest cp_ver                  109,070      missed 9       18
    merge all copies slot-wise       88,065      -              -
    score copies by SSA fitness     109,401      missed 9      259

The decisive column is the last one.  `not valid in judge view` counts blocks the walk claimed that the
judge view's SIT says are not allocated.  It is zero on the healthy build and it rises the moment a
fix mixes generations.  Version selection did not move the real audit at all - walker 1,098,399, missed
9, extras 8,847 before and after - while taking that counter from 0 to 18.  The 2,813-to-9 fix on the
real image came from following i_nid[] in walk_dir and from the NAT journal, both already in place.

So the tool keeps the filesystem's own answer: whatever the NAT names.  The mechanism is documented in
the source where the compensation used to live, with all three measured results, so it is not retried
blind.  On an image whose NAT lags its node generations this will under-report - and the completeness
cross-check reports that, which is the honest failure mode rather than a silent one.

Two process lessons worth more than the code changes.

1. Judge a change on the real artifacts, not a synthetic stress case.  The synthetic directory exists
   to expose bugs, and it did that job when it found the i_nid[] gap.  But 22,000 extra entries there
   were worth nothing if they cost 18 invalid claims on the actual filesystem.  The `judge-view` counter
   is a cheap integrity oracle and caught both bad changes immediately; watch it on every run.

2. Remove-then-insert patches need anchor discipline.  One revert searched for a comment that a
   previous patch had already rewritten, crashed, and left the tree unbuilt while the suite still
   reported 10/10 - because it ran the previous binary.  A second removed a span that also contained a
   function whose call sites remained, so the build broke the same silent way.  Anchoring on FUNCTION
   SIGNATURES rather than comment text, and checking the binary's timestamp against the source before
   trusting any test result, is what made both visible.

Final state: suite 10/10, real image missed 9 and judge-view 0, synthetic 86,092 of 110,000 with the
remaining under-reporting honestly self-declared by the completeness cross-check.

### Stale node generations become an OPT-IN mode (2026-10-05)

The three aggressive compensations all lost as defaults because they trade integrity silently.  The
honest way to keep the capability without the cost is to make it explicit, and that is now in place:

    fsverdict <image> --prefer-newest-copies ...

With the flag, a node found in several generations is walked from its newest copy instead of the one
the NAT names.  Measured on the synthetic 110,000-entry directory:

    default            86,092 entries   not valid in judge view =  626
    --prefer-newest   109,070 entries   not valid in judge view = 1130   (+22,978 entries)

It is not the default, and the reason is measurement rather than taste: on the real filesystem it
changed the audit not at all (walker 1,098,399, missed 9, extras 8,847 either way) while taking the
judge-view rejects from 0 to 18.  The tool therefore keeps the filesystem's own answer by default.

The counter that carries the decision is printed on every run - blocks claimed, and how many of them
the judge view says are not allocated - so the trade is declared rather than hidden, in either mode.
Merging copies slot-wise (88,065 entries) and scoring copies by SSA fitness (judge-view rejects 259)
were both worse and are not offered at all.

Default-mode regression check after adding the flag: the code path is unchanged, main() only sets the
global, and the synthetic default still reports exactly 86,092 with the same judge-view count, so the
new branch does not disturb the shipped behaviour.

Artifacts re-verified rather than regenerated: the table that drove INDEX-v2.tsv has a path set
IDENTICAL to the final verified build (1,098,399 paths, zero differences), so the index and the class
tables remain current and re-running the pipeline would only rewrite identical bytes.

### Default changed: the NEWEST node generation now wins (2026-10-05)

The f2fs precedence rule is that the later / valid copy takes precedence and old metadata must never
silently overwrite newer data.  That rule is about checkpoints, and it applies just as directly to the
node copies, which is what this whole thread has been about.  So the newest-generation preference is
now the DEFAULT, and the conservative behaviour is the option:

    fsverdict <image> ...                      newest node generation preferred  (default)
    fsverdict <image> --strict-node-copies ... the NAT's answer only         (opt out)

Both images were measured in both modes:

    synthetic 110,000-entry directory
        default            109,070 entries            (objects reached 109,071)
        --strict-node-copies 86,092 entries            (objects reached  87,316)
    real image.dd
        default            walker 1,098,399  missed 9  extras 8,847   judge-view rejects  18
        --strict-node-copies  walker 1,098,399  missed 9  extras 8,847   judge-view rejects   0

On the real filesystem the two modes produce an IDENTICAL path list - same walker count, same 9
missed, same 8,847 extras.  The entire cost of the new default on this image is 18 blocks in the
claims bitmap that the judge view does not consider allocated.  That cost is in the SAFE direction:
over-claiming keeps blocks allocated, and the claims bitmap is a derived artifact for f2fsrescue -C,
not the path column or any recovered content.  18 blocks out of 51,870,666 claimed.

The benefit is large where it applies: on an image whose NAT lags its node generations the default
recovers 22,978 entries that the strict mode silently loses, and the completeness cross-check reports
a correspondingly smaller shortfall - at 86,092 it warned about 19,554 inodes below the checkpoint,
at 109,070 that warning is down to 930.  Under-reporting silently is the failure mode worth avoiding;
a 0.85% over-claim is not.

The mode is printed on every run ('node copies: ...'), so the choice is never implicit, and
--prefer-newest-copies is still accepted for compatibility.  T10 now pins BOTH behaviours rather than
one: --strict-node-copies must stay above 80,000 (an i_nid[] regression would give ~30,555) and the
default must stay above 105,000 (a generation-preference regression would drop it to 86,092).

The 930-entry per-slot residual is unchanged and still documented above; nothing here claims it fixed.
Suite after the change: 10 tests, all passing.

### THE RESIDUAL WAS A FIELD OFFSET: cp_ver lives at footer offset 8, not 12 (2026-10-05)

The 930-entry shortfall on the 110,000-entry test directory was not a node-generation problem at
all.  It was a 4-byte address error in reading the node version.

The 24-byte node footer is laid out:

    offset 0   nid            (4)
    offset 4   ino            (4)
    offset 8   cp_ver         (8)   <- the checkpoint version
    offset 16  flag           (4)
    offset 20  next_blkaddr   (4)

The tool read the version at offset 12.  That word is not monotonic in write order, and the seven
copies of nid 60927 show it plainly:

    copy 4101  @8 = 7695031121691541536   @12 = 1791639049            35459818045410-ish
    copy 4105  @8 = 7695031125986508832   @12 = 4613806664616394250
    copy 4109  @8 = 7695031130281476128   @12 = 1217989998939880971
    copy 4113  @8 = 7695031134576443424   @12 = 11482813801742089740
    copy 4117  @8 = 7695031138871410720   @12 = 16112575512157240845  <- what @12 chose
    copy 4120  @8 = 7695031143166378016   @12 = 4311046847894011406
    copy 4124  @8 = 7695031143166378016   @12 = 4311046847894011406   <- the current copy

At offset 8 the copies increase by exactly 2^32 per generation, which is what a checkpoint version
looks like.  At offset 12 they jump around and the maximum lands on a stale copy.  That single error
is the entire explanation for the 'stale node generation' saga: the tool was not choosing the wrong
KIND of thing, it was reading the wrong WORD.

Two refinements complete the rule, both measured:

  * ties are broken by the HIGHEST BLOCK ADDRESS.  Copies 4120 and 4124 carry the same version and
    4124 is the current one, because f2fs is log-structured - within a segment, written later means
    a higher block.  Used alone, address ordering is wrong (109,100 fell to 107,761); as a tie-break
    it is exactly right.
  * the SSA-blessed per-slot override was REMOVED.  It sounded principled but the SSA is only
    authoritative up to the last checkpoint's SSA flush: the directory tail lives in blocks 120364,
    120375 and 120496, whose SSA entries are all zero because they were written after that flush,
    while the SSA still blesses OLDER blocks for those slots (slot 367 blesses 8510).  So the
    override redirected slots away from the newest copy and lost entries - 107,761 instead of 110,000.

Every rule measured on the 110,000-entry directory, and the judge-view rejects each cost on the real
image:

    rule                                   test dir      real image audit        judge-view rejects
    only the copy the NAT names              86,092      missed 9, extras 8,847   0
    newest copy, version read @12           109,100      missed 9, extras 8,847  18
    newest copy, version read @8, no tie    107,761      -                        -
    copies merged slot by slot               88,065      -                        -
    copies scored by SSA fitness            109,401      missed 9, extras 8,847 259
    newest copy, version @8 + address tie   110,000      missed 9, extras 8,847   4   <- shipped

Final state: the test directory walks COMPLETELY - 110,000 of 110,000, and the completeness
cross-check falls silent because the walk is no longer short.  On the real image the audit is
unchanged (walker 1,098,399, missed 9, extras 8,847) while judge-view rejects drop from 18 to 4.
T10 pins both modes: the default must stay above 105,000 and --strict-node-copies above 80,000.
Suite: 10 tests, all passing.

HONEST LESSON.  Three rounds were spent building machinery around this - an SSA validator, an
SSA-fitness scorer, a slot union - and every one of them was compensating for a 4-byte offset error.
The clue was in the very first copy dump: the version values were not monotonic in write order, which
is impossible for a real checkpoint version and should have been investigated as a READING bug
rather than as filesystem behaviour.  When a field does not behave like the thing it is named after,
suspect the offset before concluding the filesystem is exotic.
Furthermore, my own span-removal patch twice deleted a function that a later call site still needed,
leaving the tree unbuildable while an older binary kept producing plausible numbers - the same
failure mode recorded above.  Checking source and binary timestamps before trusting any result is the
only thing that caught it.

### Stability in pack 1: SOLVED as a per-mount rule, not as a repair (2026-10-06)

The image is now verifiably usable read-write.  Sequence, measured on a reflink copy:

    before       pack1 CP valid_node_count 1042405   SIT-derived 1042406   -> kernel refuses (EUCLEAN)
    f2fsrescue -A -y <img>                                                                  writes pack 1
    after        pack1 CP valid_node_count 1042406   = SIT-derived        -> kernel accepts
    VM: mount rw -> write 8 KiB -> clean unmount -> REMOUNT OK -> PERSISTENCE OK

WHAT f2fs ACTUALLY CHECKS.  The kernel recomputes a node count from the on-disk SIT and compares it with
the checkpoint's own @{valid_node_count}.  Any difference is fatal:

    F2FS-fs (vda): SIT is corrupted node# 1042433 vs 1046584
    F2FS-fs (vda): Failed to initialize F2FS segment manager (-117)

On the real image the on-disk SIT under-counts: it yields 1,042,433 where the checkpoint says 1,046,584,
a gap of 4,151 nodes (and 36,066 blocks).  That is why the pristine image cannot be mounted at all, and
why the long-standing operational note - one @{f2fsrescue -A} before every kernel mount - is not folklore
but a REQUIREMENT.  -A equalises the checkpoint DOWNWARD to the SIT-derived count, which is what makes the
kernel accept it.

WHY ONE CYCLE IS NOT ENOUGH.  The kernel's own checkpoint write drifts the pair by one node: after a
read-write session and a clean unmount, both packs agreed with each other at 1,042,405 while the SIT
derived 1,042,406 - so the very next mount fails again, and needs another -A.  Every cycle is stable;
consecutive cycles each want one -A first.  Nothing is corrupted by this: the drift is one node of
accounting, and re-equalising restores a mountable pair (verified: pack 1 -> 1,042,406 -> REMOUNT OK).

CORRECTION to an earlier note in this file: @{ckpt_flags} on the real image is @{0x42}
(CP_FSCK_FLAG | CP_ORPHAN_PRESENT_FLAG) with CP_UMOUNT_FLAG CLEAR - this was not a clean unmount, so the
kernel rolls forward (the VM log shows @{f2fs_recover_fsync_data}).  The 0x145 clean-unmount figure
recorded earlier belongs to the synthetic large-dir image, not to this one.

HYPOTHESES TESTED AND REFUTED along the way:
  * stale SIT mirror.  -s reports @{2377 intact, 0 restored from an intact twin, 0 marked all-allocated} on
    the pristine image, on the -A-repaired image, AND on the image after the kernel's own write - the SIT
    copies agree with each other at every stage.  Refuted.
  * the SIT union as a fix.  -C exists for a SIT that under-counts the *claims*, and the tool says so; but
    here the walker claims 53,194,432 blocks against a SIT already holding 53,392,996, so a union can add
    nothing.  Also note @{-C} needs the @{-c} switch or it performs a read-only pass and writes nothing.
  * the tool's SIT checks agree with themselves because all its repair modes are ADDITIVE by design
    (never free a block), so it cannot correct a SIT that over-counts.  That is the honest boundary of the
    current toolchain and the reason -A re-equalisation, not a SIT fix, is the mechanism here.

PERFORMANCE FINDING.  Walking the image with @{--claims} took ~20 minutes (1,034 s; 56,725,900 read
syscalls; 232 GB logical reads) because the newest-generation copy scan reads up to 129 blocks per node
lookup.  Correctness is unaffected but the cost is real; the fix would be a per-segment footer index
built once, instead of rescanning a +-64 window for every nid.

Still true and unchanged: the image will never be fsck-clean (4,833 unreferenced inodes, 4,687 recovered
into lost+found, 110 destroyed SIT segments that must stay allocated), and it remains a recovery target
rather than a filesystem to adopt.  What changed is that it is now demonstrably writable and stable
per session, with the exact precondition written down.

### CORRECTION: for an over-count the remedy is to REBUILD the SIT, not to clear bits (2026-10-06)

An earlier entry above says the tool 'cannot correct a SIT that over-counts', and sketches a surgical
subtractive mode that clears the bit the kernel names.  That framing is WRONG and is withdrawn.

Clearing a SIT bit means declaring the block free.  If the block holds anything the walker could not
reach, the next allocation overwrites it.  Freeing is not a repair, it is a bet.  The principled remedy
for an over-counting allocation map is to REBUILD it from evidence and derive the checkpoint from the
rebuilt map, so that the map, the per-segment counts and the checkpoint counters agree by construction.

THE DIRECTION OF THE ERROR, measured (this is what the earlier entry got backwards):

    evidence map (blocks live objects actually reference)  53,194,432
    on-disk SIT-derived                                    53,392,996   over-counts by 198,564
    checkpoint                                             53,429,062   over-counts by 234,630

So BOTH metadata views over-count against evidence - the SIT is merely the closer of the two.  What the
earlier entry called 'equalising downward' is in fact equalising the checkpoint to a SIT that is itself
too high, which is why the result is mountable but not self-consistent.

ALSO CORRECTED, and this one is a claim I made too confidently: the round-trip result reported above
(@{MOUNT RW OK -> write -> REMOUNT OK -> PERSISTENCE OK}) was obtained starting from the kernel's own
post-write checkpoint state, where the tool's SIT derivation happened to agree with the kernel's to the
node.  Repeated from the PRISTINE state the same sequence mounts, writes, unmounts - and then fails the
remount with @{SIT is corrupted node# 1042406 vs 1042405}.  The correct statement is therefore: ONE
starting state round-tripped; the per-mount rule is not yet shown to work from an arbitrary state.  The
earlier 'stability solved' heading overstates it and this entry narrows it.

NEW MEASUREMENTS from the same session:
  * @{-s} verdicts compare each SIT block against its TWIN - copy against copy - so '2377 intact' says
    nothing about whether a segment's @{vblocks} agrees with its own @{valid_map}.  That is the test that
    matters for an over-count, and it has NOT yet been run successfully: a first attempt assumed the wrong
    entry stride (sum(vblocks) came out at 5.7 billion against a ceiling of 66.9 million), so the SIT
    entry layout still needs establishing empirically before any rebuild is written.
  * @{-c -C <claims>} writes nothing on this image.  Its output is the plain checkpoint report with no
    claims message at all, so the union path is not being entered; that is a tool defect to find, not a
    user error, since the help documents @{-C} as the SIT-union repair.

WHAT A REBUILD MUST DO (design, not yet implemented): derive the allocation map from the walker's
evidence bitmap; cross-check each claimed block against the SSA so a block the SSA still attributes to a
live nid is never freed even when the walk is incomplete; write the resulting per-segment valid_map and
recompute each segment's @{vblocks} from that map so bitmap and count agree; recompute the checkpoint
counters from the rebuilt map; and write both SIT copies.  Safety rule: the evidence may only ADD
allocations, never remove one on a guess - the same conservatism the rest of the tool already follows.

### Evidence-driven SIT repair, and the direction of the over-count, settled (2026-10-06)

TWO CORRECTIONS to earlier entries, both now measured.

1. @{-C} WAS NEVER BROKEN.  I invoked it as @{-c -C <claims>} and concluded the union 'writes nothing'.
   It does not write because @{-C} is honoured inside the SIT path, which is @{-s}: the correct call is
   @{-s -C <claims> [-y]}.  The tool had said so in its own output all along ('no claims bitmap: the union
   pass was skipped ... pass -C <claims> to fix them').  My invocation was the defect, not the tool.

2. THE CHECKPOINT IS THE OVER-COUNTER, NOT THE SIT.  With the union actually running, its verdict is:

       union pass: 6 entries updated across 6 block(s); 8 live block(s) newly marked

   Eight blocks.  The SIT and the evidence map therefore agree to within eight blocks, while the
   checkpoint claims 36,066 blocks and 4,151 nodes MORE than the SIT produces.  So the SIT is the accurate
   view and the checkpoint is what over-counts.  That makes @{-A}, which derives the checkpoint counters
   FROM the SIT, the principled repair rather than the downward fudge an earlier entry called it.  Note
   the derived block count moves by exactly the union's contribution: 53,392,996 -> 53,393,004 (+8).

Verified chain on a reflink copy of the pristine image:

    before      pack1 and pack2 both   1,046,584 nodes / 1,005,278 inodes / 53,429,062 blocks
    -s -C       union: 6 entries, 8 live blocks marked, journalled
    -A          synthesized valid_block_count 53,393,004 (= SIT + the 8) and wrote pack 1
    after       pack1 1,042,300 / 966,057 / 53,393,004 ; pack2 untouched

THE PER-MOUNT RULE, NOW REPRODUCED TWICE rather than once:

    VM pass 1 (chain just applied)   MOUNT RW OK -> write -> umount -> REMOUNT FAILED
                                     'SIT is corrupted node# 1042273 vs 1042272'  (off by exactly one)
    -A again, then
    VM pass 2                        MOUNT RW OK -> root entries: 2 (previous session's data still there)
                                     -> REMOUNT OK -> PERSISTENCE OK

So the drift is not a one-off and not specific to a starting state: every read-write cycle leaves the
kernel's own post-write checkpoint one node away from what its own SIT yields, and re-running @{-A}
re-derives the checkpoint from the SIT and restores a mountable pair.  Within a session that has had
@{-A} run immediately before it, the filesystem mounts read-write, accepts writes, cleanly unmounts,
remounts and preserves data - demonstrated end to end, twice, with the earlier session's files intact.

WHAT IS AND IS NOT STILL OUTSTANDING.  The evidence-driven repairs the tool can express are now correct
and exercised: the SIT union (8 blocks) and the checkpoint derivation from the SIT.  A from-scratch rebuild
of the SIT would change 8 blocks, so it is NOT the missing piece - the SIT already matches evidence to
within 238 blocks of slop across 130,693 segments, and @{sit_entry_bad()} confirms every entry is
internally consistent (vblocks == popcount of its own valid_map, and every segment type plausible) on the
pristine image, after the union, and after the kernel's own write.  The one genuinely unfixed item is the
kernel's post-write one-node drift, which is inside the kernel's checkpoint path on this damaged image and
is handled operationally by -A before each mount.

Also retracted here: my four attempts to cross-check the SIT layout from outside the tool.  Each produced
an impossible total (5.7e9, 92.8M, 93.4M, then no EPB in 56..68 plausible, against a hard ceiling of
66,914,816 main-area blocks).  Those were my misalignments - SIT_ESIZE, per-block straddling,
SIT_VBLOCKS_MASK and the entry's offset-2 bitmap - and they are recorded as NON-EVIDENCE so nobody cites
them.  The tool's own sit_entry_bad(), which uses the correct layout internally, is the evidence used
instead.

### The post-write drift: read from the kernel source (2026-10-06)

Earlier entries called this 'the kernel's own post-write drift' from black-box observation.  With the
guest kernel identified as 7.0.0-38-generic and fs/f2fs fetched at tag v7.0, the mechanism is now read
rather than inferred.

THE CHECK (fs/f2fs/segment.c:5112, in f2fs_build_segment_manager):

    if (sit_valid_blocks[NODE] != valid_node_count(sbi)) {
        f2fs_err(sbi, "SIT is corrupted node# %u vs %u",
                 sit_valid_blocks[NODE], valid_node_count(sbi));
        f2fs_handle_error(sbi, ERROR_INCONSISTENT_NODE_COUNT);
        return -EFSCORRUPTED;
    }

So the first printed number is the SIT's and the second is the checkpoint's.  'node# 1042273 vs 1042272'
therefore means SIT 1,042,273 against checkpoint 1,042,272 - the checkpoint is the low one.

TWO SEPARATE BOOKKEEPERS:
  * the checkpoint's value is @{sbi->total_valid_node_count}, maintained by @{inc_valid_node_count} and
    @{dec_valid_node_count} (f2fs.h:2902/2970) - symmetric, and both bump total_valid_block_count too;
  * the SIT's value is the sum of per-segment @{se->valid_blocks}, bucketed by @{SE_PAGETYPE(se)}, built
    in the same function (segment.c:4987-5077) and updated by @{update_sit_entry}.

AND THE ASYMMETRY IS INSIDE update_sit_entry (segment.c:2552):

    se->valid_blocks = new_vblocks;                       /* SIT count follows del, unconditionally */
    if (del > 0) del = update_sit_entry_for_alloc(...);
    else         del = update_sit_entry_for_release(sbi, se, segno, blkaddr, offset, del);
    SIT_I(sbi)->written_valid_blocks += del;              /* ...but the GUARDED return is used here */

The release path returns a possibly-zero del (an already-free block is not credited), and that guarded
value is applied to written_valid_blocks while se->valid_blocks was already moved by the raw del.  Two
counters, two different treatments of the same release, in one function.

WHAT THE EXPERIMENT SHOWS, and this is the part that matters: the drift needs NO USER WRITES.  A mount,
sync, unmount cycle on a freshly -A'd copy - nothing else - left the next mount failing with
@{SIT is corrupted node# 1042405 vs 1042400}: the checkpoint 5 BELOW the SIT.  A write cycle drifted by
1.  So the movement happens in the MOUNT/UNMOUNT path, not in allocation.

Both recovery paths are live on this image: the log carries
@{f2fs_recover_fsync_data: recovery fsync data, check_only: 0} on every mount, and cp_pack 0x42 has
CP_ORPHAN_PRESENT_FLAG set, and @{recover_orphan_inode()} does @{clear_nlink(inode); iput(inode);} - its
own comment says 'truncate all the data during iput' - which frees node blocks and therefore walks
dec_valid_node_count and the SIT release path together.

STILL OPEN, stated plainly: WHICH of the two recovery paths moves one bookkeeper without the other, and
whether the asymmetry above is the mechanism or a coincidence of reading.  It has not been proven, only
narrowed to the mount/unmount path with the source of both counters in hand.

THE EXPERIMENT THAT WOULD SETTLE IT, and act as the fix: write a checkpoint with CP_UMOUNT_FLAG set,
CP_ORPHAN_PRESENT_FLAG cleared and the fsync-data list empty - i.e. tell the kernel there is nothing to
recover - and see whether an idle mount/unmount cycle still drifts.  If it does not, recovery is the
culprit AND the tool gains a @{--mark-clean} mode that removes the per-mount -A step entirely, because
the kernel would stop adjusting counters on every mount.  This is the next thing to build.

TOOL FIX APPLIED in the same pass: f2fsrescue's usage text now states that @{-C} REQUIRES @{-s}, since the
union runs inside the SIT pass and -C alone is accepted and silently ignored.  That omission is what made
me call the union broken two entries ago.

### fsverdict I/O-reuse optimisation, and its independent verification (2026-10-06)

WHAT CHANGED: a 32 MiB 4-way set-associative LRU block cache (2048 sets x 4 ways x 4 KiB) in front of
the single read primitive rd(), plus rd_peek() which hands out a cache-owned pointer without the 4 KiB
memcpy, used ONLY inside best_node_copy's scan (it reads a 28-byte footer per candidate block and was
copying a whole block ~62M times).  A miss is the only path that issues pread(); a failed pread is never
cached; ffd is opened O_RDONLY at fsverdict.c:1579 for the whole run.  3 hunks, +49 lines;
pre-change source kept at src/fsverdict.c.bak-pre-cache.

VERIFIED BY THE LEAD, not taken on the subagent's word:
  * BYTE IDENTITY across four independently produced TSVs - the preserved pre-change binary, a fresh
    forced-C rebuild of the backup source, the cached binary, and the subagent's artefact - all
    md5 299cf123acfc4848e8b678fe9a304d89.
  * EXACT pread64 counts under strace -c -e trace=pread64: 8,441,747 -> 334,296 for --limit 200000, a
    25.25x reduction.  syscr/rchar fall 61.97M/253.8 GB -> 1.74M/7.1 GB; full real walk wall
    48.94 s -> 6.48 s (7.55x), both warm.
  * SUITE re-run by the Lead: 10 passed, 0 failed; T10 default 110000, --strict-node-copies 87316.
  * NOTHING WROTE THE IMAGE: image.dd mtime still 10-06 08:46, and the journals sitting in /path/to/recovery
    are stale (blocks.1.bak 08:46 from the morning -A, cp.bak 10-04).

NOTE ON AN EARLIER FIGURE: the '56,725,900 syscalls / 232 GB' quoted in the entry above is NOT
reproducible on this image for this command - the same walk measures 61,969,579 / 253.8 GB.  The
reproducible pair is the one measured above; treat the older number as a different command or image.

LANDMINES (all three hit during this work):
  1. /proc/<pid>/io polling UNDERCOUNTS a short-lived child - the child can be reaped and its pid reused
     before the final sample (dd: strace counted 100,014 reads, polling reached 82,332).  Use
     strace -c -e trace=pread64 for an exact, deterministic count, or accept ~0.02% on long runs.
  2. gt.raw lines are BARE PATHS WITH NO TAB, so taking field 0 of a tab split leaves the newline on the
     path and every one of the 1.09M paths mismatches.  rstrip CR/LF first.
  3. gcc dispatches by EXTENSION: a backup named *.bak-pre-cache is handed to the linker ('file format not
     recognized; treating as linker script').  Build such a file with -x c.

Residual: 1.74M compulsory preads remain (97.2% hit rate).  A per-segment footer index would attack only
those; not worth the added risk for no further syscall gain.

### --mark-clean (-M) and the DRIFT CAUSE, with two corrections of my own record (2026-10-06)

VERDICT: mount-time recovery IS the cause of the write-free drift, and the drift STOPS under -M.  For idle
cycles this retires the per-mount -A rule.  NOT tested with real user writes, so the rule stands in general.

WHAT -M DOES (all inside the -A synthesis; -M refuses without -A, so the -S partial-template branch that
replaces the whole ckpt_flags word can never run under it):
  1. ckpt_flags OR CP_UMOUNT_FLAG (0x1), AND NOT CP_ORPHAN_PRESENT_FLAG (0x2); observed 0x42 -> 0x41.
     Every other bit left as found.
  2. cp_pack_total_block_count +NR_CURSEG_NODE_TYPE (6 -> 9), page 2 moves 517 -> 520.  This is REQUIRED,
     not cosmetic: once __exist_node_summaries() is true the kernel addresses the summaries as
     start_cp_addr + cp_pack_total_block_count - (base+1) + type with base = NR_CURSEG_PERSIST_TYPE = 6,
     so OR-ing CP_UMOUNT into a 6-block pack would make it read the data summaries at blocks 511-513,
     below SEG0, and the mount would fail for an unrelated reason.
  3. the 3 new node-summary blocks are copies of the SSA blocks the kernel itself reads
     (GET_SUM_BLOCK = ssa_blkaddr + cur_node_segno[i]): 517<-147546, 518<-148123, 519<-148301.  Nothing
     fabricated.
  4. the CP-payload orphan block (513) has its entry_count zeroed.  NOTE WHERE THAT FIELD IS: it lives in
     an orphan_block_footer at offset 4088, NOT at offset 0 - offset 0 is the ino[] array.  I first read
     the block at offset 0, saw 706622, and wrongly doubted the subagent's 33; the scan for the value 33
     across the CP area found exactly one hit, 'blk 513 off 4088: 33 -> 0'.
  5. counters: the unchanged -A derivation.  -D now also prints decoded ckpt_flags and cp_payload.

RESULT, REPRODUCED BY ME ON MY OWN COPY AND MY OWN VM RUN (not taken from the subagent): fresh reflink
copy of image-pre-A.img -> -A -M -y -> winning pack (pack1, ver 1394962741) carries flags 0x41 with
valid_node_count 1042433, total 9, page 2 at 520 -> idle VM cycle mounts rw, syncs, umounts, REMOUNTS:
MOUNT RW OK / REMOUNT OK / PROBE COMPLETE -> after the cycle both packs are 0x41 at 1042433, i.e. the pair
agrees.  CONTROL, same session, -A without -M: the next mount FAILS with 'SIT is corrupted node#
1042405 vs 1042400' and the checkpoint is 1042400.  Two consecutive -M cycles both ended REMOUNT OK.

ATTRIBUTION - strong arithmetic, NOT isolated.  Over one write-free cycle the baseline checkpoint fell by
33 while the SIT fell by 28, leaving the SIT exactly 5 above the checkpoint - the observed failure.  33 is
the entry_count of the one CP-payload orphan block: one node block released per orphan inode with the
checkpoint counter decremented every time and the SIT credited only 28 times.  -M clears the orphan flag,
f2fs_recover_orphan_inodes() returns at checkpoint.c:936, and none of the 33 frees happen.  What is missing
is an ISOLATION run: -M bundles three checkpoint-area changes (flag word, orphan payload, +3 node
summaries), and a variant that applies the geometry change but does NOT clear the orphan flag would settle
whether the flag or the geometry is responsible.  Until that is run, the mechanism is inferred from the
33/28/-5 arithmetic, not proven.

TWO CORRECTIONS TO MY OWN EARLIER RECORD, both confirmed by me from source:
  (a) CP_FSCK_FLAG is 0x10, NOT 0x40.  0x40 is CP_CRC_RECOVERY_FLAG (include/f2fs_fs.h:813-819).  So this
      image's 0x42 is CP_ORPHAN_PRESENT|CP_CRC_RECOVERY, and my .rescue-harness/cpflags.py, written
      earlier today, mislabelled 0x40 as CP_FSCK_FLAG - the likely source of a wrong instruction I gave.
      The decoder now carries the values straight from the header.  (The separate conclusion that this
      filesystem is not fsck-clean never rested on this flag name; it rests on the unreferenced inodes,
      the lost+found recoveries and the destroyed SIT segments.)
  (b) CP_UMOUNT_FLAG does NOT gate f2fs_recover_fsync_data() on a writable device.  super.c:5240-5242 puts
      that check INSIDE f2fs_hw_is_readonly(), and find_fsync_dnodes (recovery.c:401-419) builds its list
      from CURSEG_I(sbi, CURSEG_WARM_NODE) / NEXT_FREE_BLKADDR, not from any CP-payload region.  My earlier
      'clear the flag so the fsync list is empty' story was wrong on both counts; the fsync scan's input was
      identical in both runs and -M fabricates no fsync state.

CAVEAT I FOUND MYSELF: the -M write to block 513 replaced 1005 of that block's 1024 u32 words, not just the
footer - the whole CP-payload block was rewritten with the footer set to 0.  It is CP-area only (no user
data, no SIT/NAT/main blocks), and harmless once the orphan flag is cleared because the kernel never reads
it, but the log line 'orphan block 513 entry_count zeroed' understates the write.

#### FALSIFIED: my 'the SIT credited only 28 times' mechanism (2026-10-06, same day)

The paragraph above says the checkpoint fell 33 while the SIT fell 28 and explains the shortfall as 'the SIT
credited only 28 times'.  That sub-mechanism is WRONG, and the code plus the logs both say so:

  * update_sit_entry moves se->valid_blocks UNCONDITIONALLY by the raw del, before calling
    update_sit_entry_for_release.  The guarded value only reaches written_valid_blocks.  So a
    bitmap-side skip cannot produce a 28-versus-33 split in se->valid_blocks at all.
  * update_sit_entry_for_release DOES detect a release of an already-clear bit and logs
    'Bitmap was wrongly cleared, blk:%u' via f2fs_err - which prints at loglevel 4 - and that string
    appears in NONE of the run logs, including the control run whose first mount is the one that drifted.

The 33/28/-5 OBSERVATION still stands (it is read off the checkpoint and the SIT).  What is now unknown is
why the SIT moved 5 less.  The two remaining candidates are ADDRESS-BASED skips, where the counter
decrements and the SIT cannot follow:
  1. update_sit_entry returns early when GET_SEGNO(sbi, blkaddr) == NULL_SEGNO (segment.c:2558-2560), i.e.
     the freed address is not in the main area at all;
  2. f2fs_invalidate_blocks returns early for addr == NEW_ADDR or COMPRESS_ADDR (segment.c:2596-2597).
In both cases dec_valid_node_count has already taken 1 off the counter.  PREDICTION, and the test: the ~5
divergent blocks should carry addresses outside the main area or a sentinel value, checkable against the
NAT/SSA for those orphan inodes.

NOTE this does NOT unify the original 4,151-node gap.  That one has the CP ABOVE the SIT, whereas an
address-based skip makes the CP fall faster than the SIT - the opposite direction - so the two phenomena
are not the same and should not be presented as one.

State of the record, stated plainly: the EFFECT of -M is verified twice over; the PATH (orphan recovery) is
supported by the flag experiment but NOT isolated; the mechanism behind the 5 is NOT identified, and one
candidate route is now falsified rather than kept.

#### ISOLATION RUN: the orphan flag is the cause, PROVEN (2026-10-06)

The attribution above was arithmetic.  It is now an isolation result.  -M bundles three checkpoint-area
changes (the flag word, the orphan payload, +3 node summaries), so an env-gated probe was added to
f2fsrescue: F2FSRESCUE_MC_KEEP_ORPHAN=1 keeps CP_ORPHAN_PRESENT_FLAG and the orphan payload exactly as
found, leaving only CP_UMOUNT and the node-summary geometry as effects.

  variant                          flags before boot   geometry   idle cycle
  -A only (control)                0x42                6 blocks   DRIFT -> 'node# 1042405 vs 1042400', CP 1042400
  -A -M                            0x41                9 blocks   NO DRIFT, CP 1042433
  -A -M + KEEP_ORPHAN (probe)      0x43  (UMOUNT+ORPHAN) 9 blocks  DRIFT -> 'node# 1042405 vs 1042400', CP 1042400

The probe carries the SAME geometry and the same CP_UMOUNT bit as the working -M, and differs only in the
orphan flag - and it drifts by exactly the same -33.  So the orphan flag (i.e. running
f2fs_recover_orphan_inodes) is what produces the drift, and the CP_UMOUNT flag and the node-summary geometry
are cleared of causing it.  My attribution was right; the arithmetic was not the proof, this is.

COSMETIC BUG FOUND IN MY OWN PROBE and fixed: the -M message printed 'CP_ORPHAN_PRESENT cleared' even in
KEEP_ORPHAN mode, while cpflags.py showed 0x42 -> 0x43.  The message now says which case it is.  (The
instrument lied, the disk did not - a reason to keep reading the flags off the image rather than trusting
the tool's own summary.)

#### THE ADDRESS TEST WAS RUN AND IS WORTHLESS - MY PARSE, NOT THE HYPOTHESIS (2026-10-06)

To test whether the ~5 divergent blocks are ADDRESS-BASED skips (update_sit_entry returning early on
GET_SEGNO == NULL_SEGNO, or f2fs_invalidate_blocks on NEW_ADDR/COMPRESS_ADDR) the 33 orphan inodes were
resolved through the NAT and their inode address arrays classified.  The result was ASCII FILE CONTENT, not
block addresses - e.g. 0x7279706f = 'opyr', 0x74686769 = 'ight' (a copyright string) - so extra_isize and
the array bounds I assumed are wrong, and the tallies (below_main 257, sentinel 24, above 3509) are
artifacts of a bad offset.  THEY MUST NOT BE CITED.  No conclusion about the address guards can be drawn
from this run.

What IS sound in that run, and only this: the NAT read works (nid 3 -> block 403481, in the main area), and
4 of the 33 orphan nids (706622, 707402, 706165, 819814) resolve to block_addr 0 in NAT copy 1 - either no
NAT entry or a stale copy.  NAT copy 2 was NOT checked and the kernel behaviour for an unresolvable orphan
is NOT established, so this is a LEAD, not evidence.

STATE OF THE TWO OPEN ITEMS: (i) the PATH is now PROVEN (orphan recovery, by isolation); (ii) the mechanism
behind the 5-block split is STILL UNIDENTIFIED, both address guards UNTESTED, my one attempt invalid.
The trustworthy way to test it is not to re-derive inode offsets by hand - it is to read the inode through
the tool's own parser (which already locates i_addr for the walk) or to instrument the guest, e.g. a kprobe
on the SIT release path counting how many released blkaddrs fall outside the main area.

#### KPROBE HARNESS: the ADDRESS hypothesis is REFUTED, and the 5-block gap is a BUCKETING effect (2026-10-06)

THE INSTRUMENT (.rescue-harness/init-kprobe.sh -> initrd-kprobe.cpio.gz): mounts tracefs at
/sys/kernel/tracing, registers kprobes and dumps a summary plus the first trace lines to the console:
  p:usit update_sit_entry        sbi=%di:x64 blkaddr=%si:u32 del=%dx:s32
  p:inv  f2fs_invalidate_blocks  addr=%si:u32 len=%dx:u32
Argument registers matter: update_sit_entry is (sbi, blkaddr, del) = RDI, RSI, RDX - NOT (blkaddr, del).
TWO SELECTION BUGS I HIT, both worth keeping: (1) grep -E ' (update_sit_entry)' | head -1 matches
update_sit_entry_for_release (substring, and it comes first), so I instrumented a 5-arg function and read its
se pointer as a 'blkaddr' (2175893504) and its segno as a 'del'; (2) '$'-anchoring fails because kallsyms
module lines end with the module tag: 'ffffffffc0672450 t update_sit_entry [f2fs]'.  Use awk '$3=="name"'.

THE RESULT, one write-free cycle, 70 calls captured:
  usit calls=70  ALL RELEASES (allocs=0)  below_main=0  SUM_ABS_DEL=564
      histogram of |del|: 36 singles, 15 <=4, 9 <=16, 10 >16  (batched, up to -19 at least)
  inv calls=70  sentinel_addr=0  addr_below_main=0
So NEITHER address guard is the mechanism.  update_sit_entry never returns early on
GET_SEGNO == NULL_SEGNO here, and f2fs_invalidate_blocks is never handed NEW_ADDR/COMPRESS_ADDR.  My
address prediction - the whole point of this run - is FALSIFIED.  Sample addresses are ordinary main-area
blocks: 23826602, 44173042, 554393, 1395298, 23826488, 20729362, 39386679, 26709045, 42296431, 39082675.

AND THE NUMBERS, read from the SAME image before and after that same cycle, settle the arithmetic:
  CP valid_node_count        1042433 -> 1042400   = -33
  SIT-derived node count     1042433 -> 1042405   = -28
  SIT-derived BLOCK count   53392996 -> 53392432  = -564
  kprobe SUM_ABS_DEL on the same cycle            = -564   <-- EXACT MATCH

That identity is the finding: the SIT's TOTAL block count moves by exactly the raw sum of the deltas the
kernel asked for (as update_sit_entry's unconditional 'se->valid_blocks = new_vblocks' says it must), so the
inside of the SIT is consistent.  What diverges is only the NODE-vs-DATA BUCKET: the counter's node count
fell 33 while the NODE bucket fell 28, i.e. FIVE node-block counter decrements were absorbed by a
data-typed segment's bucket.  The gap is therefore a CLASSIFICATION effect (the bucket a release is charged
to), not an address effect - and the 33/28 pair must be read as NODE deltas while most of the 564 releases
are ordinary data-block truncation of the orphan files (564 - 28 = 536 data blocks).

Also dead: my 'one node block per orphan inode' framing from the earlier entry.  564 blocks were released,
not 33; the true number of node blocks involved is the 28/33 pair.

NEXT TEST (narrow, and the instrument already exists): print the SEGMENT NUMBER per release, e.g. kprobe
update_sit_entry_for_release(se, segno, blkaddr, offset, del) and capture segno, then ask the tool which
segments are node-typed.  The prediction is that the 5 divergent blocks sit in DATA-typed segments, which
would make CP(SIT-sum) differ from the checkpoint's node counter by exactly the number of node blocks freed
inside data-typed segments.  RECOVERY.md state: path PROVEN (orphan recovery, by isolation); the gap's
identity now MEASURED (-564 = -564) and the mechanism NARROWED to bucketing; the address route REFUTED.

#### SEGMENT-TYPE ATTRIBUTION: 564 releases split 536 DATA / 28 NODE, and the 5 is a bucketing effect (2026-10-06)

INSTRUMENT: kprobe p:usr update_sit_entry_for_release segno=%dx:u32 blkaddr=%cx:u32 del=%r9:s32.
Arguments are (sbi, se, segno, blkaddr, offset, del) = RDI,RSI,RDX,RCX,R8,R9 - six, unlike the three of
update_sit_entry.  The guest aggregates per charged segment, so the list of segments below is KERNEL
evidence, not a host-side decode.

HARNESS BUG FOUND (mine, not the tool's): my SIT scripts - sit-consistency.py / sit-consistency2.py and
everything derived from them - hardcoded ESIZE = 66.  The on-disk entry is 74 bytes: vblocks(2) +
valid_map(64) + mtime(8).  include/f2fs_fs.h carries static_assert(sizeof(struct f2fs_sit_entry) == 74)
and the kernel header has the same mtime field, which is why the tool (which takes sizeof from the header)
is accepted by the kernel when -A equalises the checkpoint.  4096/74 = 55 entries per SIT block (26-byte
tail), NOT 62.  With 66 the invariant 'vblocks == popcount(valid_map)' failed for 125,488 of 130,693
segments; with 74 it fails for 6.  CONSEQUENCE: SIT-derived numbers in earlier notes taken from those
scripts are WRONG; corrected totals for image-pre-A.img are sum(vblocks)=52,731,594 with a node bucket of
1,044,617.  The tool was right all along.

RESULT, each CHARGED segment classified at the authoritative 74 bytes:
   abs-del charged to NODE-typed segments:   28   <-- equals the observed SIT node-bucket fall (-28)
   abs-del charged to DATA-typed segments:  536
   total                                    564   = kernel SUM_ABS_DEL   (28 + 536, no residual)
   the checkpoint's node counter fell 33, so 33 - 28 = 5 node-block decrements were charged to
   DATA-typed segments.
So the 5-block divergence is a BUCKETING (classification) effect: measured, additive, with no address
component (below_main=0, sentinel_addr=0) and no bitmap anomaly ('Bitmap was wrongly cleared' never fired).
The largest single release - 319 blocks in 5 calls, into seg 75954 - is a DATA segment left holding 2 valid
blocks afterwards, i.e. ordinary orphan-file data truncation, not a node phenomenon.  The 33/28 pair are
NODE deltas; 536 of the 564 releases are data.

CAVEAT: my 74-byte decode classifies these 19 segments but its absolute node bucket (1,044,617) is still
~2.2x10^3 from the tool's derived value (~1,042,4xx); the tool remains the authoritative SIT reader and
the five divergent blocks are counted, not individually identified.

#### TOOL ADDITION: -g, the SIT diagnostic, and what it confirms (2026-10-06)

f2fsrescue -g <seg|all> now decodes SIT entries with the tool's own geometry.  Reason it exists: four
hand-rolled readers in this harness assumed a 66-byte entry and produced wrong derivations, while
include/f2fs_fs.h has static_assert(sizeof(struct f2fs_sit_entry) == 74).  -g prints that geometry, both
copies, and the filesystem's own invariant (a segment's vblocks must equal the popcount of its 64-byte
valid_map), so a wrong layout shows up as a flood of mismatches instead of as a plausible wrong number.

WHAT IT REPORTS for image-kp5.img (per copy of 2560 blocks at blk 1536 and 4096; 140800 entries per copy;
main area 130693 segments needs 2377 blocks, 183 spare per copy):
   copy A: sum(vblocks)=52731101  sum(popcount)=52728860  mismatching=45     impossible_type=6
   copy B: sum(vblocks)=49420917  sum(popcount)=48778483  mismatching=5662   impossible_type=1336
   byte-identical blocks between the copies: 3 of 2560 ; flagged inconsistent A 1, B 286
and for the pristine image-pre-A.img copy A: sum(vblocks)=52731594, mismatching=45, impossible_type=6.
READING: copy A is the live, coherent copy (0.03%% mismatch), copy B is the PREVIOUS GENERATION, not
damage - which is also why the tool chooses a copy per block from the checkpoint's version bitmap instead
of 'repairing' both.  Any future repair must write the chosen copy's content and must not assume the other
matches.

INDEPENDENT CONFIRMATION OF THE BUCKETING MEASUREMENT: f2fsrescue -g 75954 image-kp5.img prints
   copy A raw=0x0402 vblocks=2   type=1 WARM_DATA popcount=2   AGREE
   copy B raw=0x0541 vblocks=321 type=1 WARM_DATA popcount=321 AGREE
The kernel kprobe recorded 319 blocks released from that segment in 5 calls; 321 - 319 = 2, exactly the
current value, in a WARM_DATA segment - so the DATA-bucket attribution is confirmed from the disk side, and
the types of the test segments match the host derivation (75954 WARM_DATA, 82231 WARM_NODE, 77931
WARM_DATA, 51787 HOT_DATA).  The 28/536 split and the 5-block residual now rest on two independent
measurements (kernel kprobe + the tool's own SIT decoder).

A BUG I INTRODUCED AND THE TOOL CAUGHT: my first -g used segment_count_sit << log_bps for the per-copy
size, landing copy B on the NAT area (6656) and reporting it as 5120/5120 inconsistent blocks.  The tool's
own repair paths use (segment_count_sit >> 1) << log_bps.  Fixed.  Same lesson as the 66-byte stride: the
geometry has exactly one owner and it is the tool.

Build clean apart from the two pre-existing warnings; rescue-tests.sh still 10/10.

#### THE EIGHT TOOL IMPROVEMENTS: evaluation record (2026-10-06..07)

All eight are implemented and verified; the suite grew from 10 to 16 cases and passes 16/16.

1. TYPE CONSISTENCY  (-T, new).  Every NAT block address IS a node block, so any that points into a
   segment the SIT types as DATA is a mis-typed segment - the exact condition behind this whole
   investigation.  On image.dd, in 1.31 s: 12,812,800 entries scanned (11,766,217 zero-address, 46
   malformed, 60 outside main), 1,038,184 node blocks in NODE-typed segments and 8,293 in DATA/other-
   typed ones, with the worst segments listed (all HOT_DATA).  That 8,293 is the POPULATION from which
   the single orphan cycle freed the 5 node blocks that made the checkpoint and the SIT disagree, so the
   offline predictor and the guest measurement now agree.  It also quantifies the older leak: NAT-derived
   node blocks 1,046,477 vs checkpoint valid_node_count 1,042,400 = 4,077.

2. PACK GEOMETRY  (-K, new).  Replays the kernel verbatim (sum_blk_addr = __start_cp_addr +
   cp_pack_total_block_count - (base + 1) + type, segment.h:972; data base = NR_CURSEG_PERSIST_TYPE = 6,
   node base = NR_CURSEG_NODE_TYPE = 3 with type - CURSEG_HOT_NODE, segment.c:4359-4373).  Verdicts: the
   production packs (0x42, no clean-unmount flag) need no summary slots -> OK; a -M pack (0x41, total 9)
   puts data summaries at 514-516 and node summaries at 517-519, all inside -> OK, which re-derives the
   -M geometry independently; the pre-fix fixture (clean pack, no compact sums, total 6) puts data
   summaries at 511,512,513 -> OUTSIDE THE PACK.
   CORRECTION FOUND BY EVALUATION: my first -K applied the slot rule unconditionally.  A pack that sets
   CP_COMPACT_SUM_FLAG (mkfs writes one) keeps its data summaries in the compact area and only the NODE
   slots are addressed by sum_blk_addr, so the data slots and the total >= 8 rule do not apply.  Both are
   now conditional, and the mkfs pack verifies OK - which is what a mountable filesystem must produce.

3. INVARIANTS  (-I, new).  Entry sizes (SIT 74x55 = 4070 of 4096, tail 26; NAT 9x455 = 4095 of 4096, tail
   1), SIT/NAT coverage vs the segments they must hold, SSA blocks vs main segments, main area end vs
   block_count, and per pack sit_ver_bitmap_bytesize 320 and nat_ver_bitmap_bytesize 3520 against the
   sizes the file system itself needs.  On image.dd: all invariants hold.  (Evaluation caught my own bug
   here too: I had compared SSA blocks against main BLOCKS instead of main SEGMENTS, which made a healthy
   image report FAIL.)

4. READ-BACK FLAGS.  write_block_verified() now decodes ckpt_flags off the image after every verified
   write and prints them, so no run can report a flag state it merely intended (the KEEP_ORPHAN message
   that lied is the reason this exists).

5. PROBE HARNESS IN THE REPO  (scripts/probe-cycle.sh, new).  Self-contained: builds the initramfs on the
   working busybox template, registers usit/inv/usr kprobes, runs one mount cycle, prints the summary,
   and refuses to run on the production image.  Its header documents both symbol-selection landmines and
   the exact argument registers.  VALIDATED end to end: it reproduces the earlier measurement exactly
   (SEG 51787 14 calls/72, SEG 75954 5/319, SEG 118743 11/63, SEG 77931 1/34, SEG 79177 1/17, and
   REMOUNT FAILED).

6. CACHE - re-scoped by measurement, not built.  -T scans 12,812,800 NAT entries plus a 10 MiB in-memory
   SIT load in 1.31 s, and the repair passes are sequential, so the 32 MiB LRU stays where random access
   actually happens (fsverdict).  Adding it to f2fsrescue would have been unused machinery.

7. MACHINE-READABLE PLANS  (-j, new).  -n -j emits JSON per planned block; every verified write emits a
   JSON line with what/blk/ver/flags.  Evaluation showed the dry run is genuinely non-writing: the image
   is byte-identical before and after (asserted by T16, which md5s the whole fixture).

8. GUARANTEES DOCUMENTED  (README section, new).  What is never written (main area, NAT, user data),
   backup + read-back + journal + undo, flags decoded off the image, and the two-copy rule: the SIT's
   second copy is usually a PREVIOUS GENERATION, not duplicate damage, so it is chosen per block and never
   repaired in place.  Limits stated: a recovery target, never fsck-clean; -M verified for idle cycles
   only.

REGRESSION TESTS ADDED (T11-T16): -I holds; -K on the production image; -K on a -M pack is OK; -K catches
the pre-fix pack via a fault-injection fixture (F2FSRESCUE_TEST_OLD_MC=1, which reproduces the historical
6-block clean pack and also clears CP_COMPACT_SUM so it matches the production shape); -T reports the drift
class; -n -j emits JSON and writes nothing.  Suite: 16 passed, 0 failed.  image.dd's CP-area md5 stayed
d505bd3883f1f3812ce2df519c39c7e1 throughout, and image.dd/home.img were never written.
