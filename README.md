# f2fsrescue

Recovery and inspection tools for damaged **f2fs** filesystems: checkpoint repair,
SIT/allocation repair, object-graph walking, per-file verdicts, extraction, and
lost+found recovery. Read-only by default; every repair is journalled, backed up
and read back.

The toolchain grew out of a real recovery of a 256 GiB f2fs volume whose crash
left a torn checkpoint, destroyed SIT blocks and two destroyed NAT blocks. It is
designed for recovery targets, not for making a filesystem fsck-clean.

## Tools

| tool | purpose |
|---|---|
| `f2fsrescue` | checkpoint repair (`-c`), rollback (`-r`), checkpoint synthesis (`-S`), SIT repair (`-s`), claims union (`-C`), allocation-head / checkpoint reconcile (`-A`), clean-unmount pack (`-M`), invariants (`-I`, `-K`, `-T`), SIT diagnostics (`-g`), dry-run (`-n`, `-j`), journal undo (`-u`) |
| `fsverdict` | walks the object graph through a chosen checkpoint view; emits per-object verdicts (TSV/JSON), extracts files with integrity verdicts, recovers unreferenced inodes (`--lostfound`), emits claims bitmaps, duplicate-claim checks, view diffs, directory-slot tidy |
| `fsprobe` | small cross-view reader probe (NAT -> node -> footer identity) |

The core safety and correctness model is documented in
[`docs/RECOVERY.md`](docs/RECOVERY.md) — the chronological engineering log from
the recovery that produced these tools. Later entries supersede earlier ones.

## Build

Requirements: a C compiler (`gcc`/`clang`), Linux headers and `f2fs_fs.h`
(vendored under `include/`, taken from
[f2fs-tools](https://git.kernel.org/pub/scm/linux/kernel/git/jaegeuk/f2fs-tools.git)).

```sh
make
# -> bin/f2fsrescue bin/fsverdict bin/fsprobe
```

`make install` installs into `$(PREFIX)/sbin` (default `/usr/local/sbin`).

The tests also use `mkfs.f2fs` (f2fs-tools), `python3` and, for the VM probe, a
kernel and a busybox initramfs template.

## Quick start

Inspect both checkpoint packs and their CRC state:

```sh
f2fsrescue -l image.dd
f2fsrescue -D image.dd        # superblock, checkpoint copies, derived geometry
f2fsrescue -I image.dd        # geometry invariants
```

Repair a torn checkpoint (page 1 valid, page 2 missing), then repair the SIT and
union the object graph's claims so no live block is considered free:

```sh
f2fsrescue -c -y image.dd
fsverdict image.dd --claims claims.bin
f2fsrescue -s -C claims.bin -y image.dd
f2fsrescue -A -M -y image.dd   # reconcile counters; clean-unmount pack
```

Note: on a block device `-y` confirms the write; on an image file it is not
required. Always work on a copy when testing read-write behavior.

Walk the filesystem and produce per-file verdicts, an extraction, or lost+found:

```sh
fsverdict image.dd --tsv verdicts.tsv
fsverdict image.dd --extract /path/to/out --limit 1000
fsverdict image.dd --lostfound /path/to/lost+found --lostfound-max 200
fsverdict image.dd --dupcheck --tsv verdicts.tsv
fsverdict image.dd --diff-list kernel-paths.txt --limit 1000
```

Mount tests, VM probe, view classification and a kernel path-list audit live
under `scripts/`.

## Read-only and write safety

- Running any tool without a write flag only reads. `f2fsrescue` writes only with
  `-c`, `-r`, `-s`, `-S`, `-A`, `-M` (or `-u`). Writes to a block device require
  `-y`.
- Every write is preceded by a journal/backup and verified by read-back.
  `-u <journal>` replays a `.blocks.bak` journal in reverse; `-n` prints the
  planned writes without writing and `-j` makes that output JSON lines.
- Repairs never free blocks: the SIT union only sets bits; when both SIT copies
  are inconsistent the block is marked all-allocated (a leak), never cleared.
- **Never run `fsck.f2fs -f` on the original**: it re-derives state from its own
  counters and can free blocks live inodes still reference. Test read-write on a
  copy; read-only mounting of the original is the safe mode.
- Every extracted file carries its own integrity verdict. Structurally incomplete
  files, recycled extents and stale generations are reported, not hidden.
- Known limits: the filesystem will not be fsck-clean if SIT segments were
  destroyed or NAT blocks were lost; destroyed NAT entries are unrecoverable.
  See `docs/RECOVERY.md` for the full list and the measured results.

## Tests

```sh
RESCUE_IMAGE=/path/to/test.img make test
```

With no `RESCUE_IMAGE`, the synthetic tests (checkpoint tear/repair, template
selection, dry-run, clean-pack geometry) still run; image-dependent tests are
reported as skipped. `tests/rescue-tests-T10.py` additionally needs a populated
large-directory image in `RESCUE_LARGE_DIR_IMAGE` (otherwise it skips).

The suite never copies the production image; it only reads it and writes inside
its work directory (`/tmp/rescue-tests` by default).

## License and provenance

The `f2fsrescue`, `fsverdict` and `fsprobe` sources are distributed under the
GNU General Public License, version 2 (`LICENSE`). `include/f2fs_fs.h` is vendored
from f2fs-tools and carries its original dual GPL / LGPL-2.1 license header.

f2fs is a filesystem by Samsung Electronics; f2fs-tools is maintained upstream at
<https://git.kernel.org/pub/scm/linux/kernel/git/jaegeuk/f2fs-tools.git>. This
project is independent of that tree.
