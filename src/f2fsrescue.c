// SPDX-License-Identifier: GPL-2.0
/*
 * f2fsrescue - checkpoint recovery for f2fs
 *
 * A checkpoint pack holds the header twice:
 *   page1 = pack_base
 *   page2 = pack_base + cp_pack_total_block_count - 1
 * validate_checkpoint() requires both to be CRC-valid and to carry the same
 * checkpoint_ver.  This tool inspects both copies of both packs and repairs the
 * SAME-GENERATION cases; it never mixes fields from different generations,
 * because the header carries sit_nat_version_bitmap, which selects WHICH COPY of
 * every SIT/NAT block is live.  Composing a header from two generations silently
 * redirects those reads (measured on the reference image: reading the wrong SIT
 * copy misstates allocation by 670,058 blocks).
 *
 * Repairs it performs (all within one pack, all same-generation):
 *   page1 valid, page2 missing/corrupt  -> write page2 := page1
 *   page1 corrupt, page2 valid          -> write page1 := page2
 *   both valid, versions differ         -> rewrite the lower version from the higher
 *
 * When no pack can be completed it reports every valid checkpoint header left in
 * the CP areas (stale remnants from earlier generations) as roll-back
 * candidates.  Rolling back abandons newer state and leaves the pack's SSA blocks
 * belonging to a later generation, so it is NEVER done implicitly: it needs -r.
 *
 * READ-ONLY unless -c (or -r) is given.
 */
/* No _GNU_SOURCE: it makes <fcntl.h> pull in linux/types.h, whose __u64/__le64
 * conflict with the typedefs in f2fs_fs.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include "f2fs_fs.h"

#define BLK 4096
#define CRCPOLY_LE 0xedb88320
/*
 * CP_CHKSUM_OFFSET in f2fs_fs.h expands to (c.blksize - 4), a runtime config
 * field, so it is unusable from a standalone tool.  For 4 KiB blocks it is 4092,
 * the classic on-disk value.  CP_MIN_CHKSUM_OFFSET is offsetof-based and is used
 * straight from the header.
 */
#define RESCUE_CP_CHKSUM_OFFSET ((uint32_t)(BLK - sizeof(uint32_t)))
#define MAX_CAND 128

static uint32_t crc32_f2fs(uint32_t crc, const void *buf, int len)
{
	const unsigned char *p = buf;
	while (len--) {
		int i;
		crc ^= *p++;
		for (i = 0; i < 8; i++)
			crc = (crc >> 1) ^ ((crc & 1) ? CRCPOLY_LE : 0);
	}
	return crc;
}

static inline uint32_t le32p(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t le64p(const unsigned char *p)
{
	return (uint64_t)le32p(p) | ((uint64_t)le32p(p + 4) << 32);
}

struct cphdr {
	unsigned char	raw[BLK];
	int		valid;
	uint64_t	ver;
	uint32_t	total;
	uint32_t	cso;
};

static int g_json;
static void cp_flags_line(const char *tag, uint32_t fl);
static void plan_write(const char *what, uint32_t blk, const unsigned char *buf);
static void plan_note(const char *what, uint64_t a, uint64_t b, uint64_t c);

static int read_cphdr(int fd, uint32_t blk, struct cphdr *h)
{
	memset(h, 0, sizeof(*h));
	if (pread(fd, h->raw, BLK, (off_t)blk * BLK) != BLK)
		return -1;
	h->cso = le32p(h->raw + 164);
	h->ver = le64p(h->raw);
	h->total = le32p(h->raw + 136);
	if (h->cso < CP_MIN_CHKSUM_OFFSET || h->cso > RESCUE_CP_CHKSUM_OFFSET || h->cso > BLK - 4)
		return 0;
	{
		uint32_t ofs = h->cso;
		uint32_t calc = crc32_f2fs(F2FS_SUPER_MAGIC, h->raw, ofs);
		if (ofs < RESCUE_CP_CHKSUM_OFFSET) {
			ofs += sizeof(uint32_t);
			calc = crc32_f2fs(calc, h->raw + ofs, BLK - ofs);
		}
		if (le32p(h->raw + h->cso) == calc)
			h->valid = 1;
	}
	return 0;
}

/* ------------------------------------------------------------------ *
 * Write-path safety: back up before writing, read back after writing. *
 * ------------------------------------------------------------------ */
#define CP_BACKUP_SUFFIX ".cp.bak"

/*
 * Success is decided by reading the block back, not by trusting the write call.
 * A device that acknowledges a write without persisting it is exactly what tore
 * this filesystem, so pwrite+fsync returning 0 proves nothing here.
 */
static int write_block_verified(int fd, uint32_t blk, const unsigned char *want,
				const char *what, uint64_t want_ver)
{
	unsigned char got[BLK];
	struct cphdr chk;

	if (pwrite(fd, want, BLK, (off_t)blk * BLK) != BLK) {
		fprintf(stderr, "  !! %s: write to blk %u FAILED: %s\n", what, blk, strerror(errno));
		return -1;
	}
	if (fsync(fd) < 0)
		fprintf(stderr, "  !! %s: fsync on blk %u failed: %s\n", what, blk, strerror(errno));

	if (getenv("F2FSRESCUE_TEST_DROP_TAIL")) {
		unsigned char junk[BLK];
		printf("  !! TEST FAULT INJECTION ACTIVE: discarding the write to blk %u\n", blk);
		memset(junk, 0xA5, sizeof(junk));
		if (pwrite(fd, junk, BLK, (off_t)blk * BLK) != BLK)
			fprintf(stderr, "  !! fault injection could not corrupt blk %u\n", blk);
		fsync(fd);
	}

	if (pread(fd, got, BLK, (off_t)blk * BLK) != BLK) {
		fprintf(stderr, "  !! %s: read-back of blk %u FAILED\n", what, blk);
		return -1;
	}
	if (memcmp(got, want, BLK) != 0) {
		fprintf(stderr, "  !! %s: read-back of blk %u does NOT match what was written\n", what, blk);
		return -1;
	}
	if (read_cphdr(fd, blk, &chk) != 0 || !chk.valid) {
		fprintf(stderr, "  !! %s: blk %u is not a CRC-valid checkpoint after the write\n", what, blk);
		return -1;
	}
	if (want_ver && chk.ver != want_ver) {
		fprintf(stderr, "  !! %s: blk %u has ver %llu, expected %llu\n", what, blk,
			(unsigned long long)chk.ver, (unsigned long long)want_ver);
		return -1;
	}
	/* The flags are read back OFF THE IMAGE, not taken from what this run intended. */
	{
		uint32_t rbflags = le32p(chk.raw + 132);
		if (g_json)
			printf("{\"op\":\"wrote\",\"what\":\"%s\",\"blk\":%u,\"ver\":%llu,\"flags\":%u}\n",
			       what, blk, (unsigned long long)chk.ver, rbflags);
		else
			cp_flags_line("read-back", rbflags);
	}
	return 0;
}

/* Copy the CP area aside before the first write, and verify the backup by read-back. */
static int backup_cp(int fdr, const char *dev, uint32_t cp_blkaddr, uint32_t span, int *made)
{
	char path[4096];
	unsigned char *buf, *chk;
	size_t bytes = (size_t)span * BLK;
	uint32_t i;
	int fdw, fdv, ok = 0;

	*made = 0;
	if (snprintf(path, sizeof(path), "%s%s", dev, CP_BACKUP_SUFFIX) >= (int)sizeof(path)) {
		fprintf(stderr, "  !! backup path too long\n");
		return -1;
	}
	if (access(path, F_OK) == 0) {
		printf("  (backup already present at %s; not overwriting)\n", path);
		return 0;
	}
	buf = malloc(bytes);
	if (!buf) { fprintf(stderr, "  !! cannot allocate %zu bytes for backup\n", bytes); return -1; }
	for (i = 0; i < span; i++) {
		if (pread(fdr, buf + (size_t)i * BLK, BLK, (off_t)(cp_blkaddr + i) * BLK) != BLK) {
			fprintf(stderr, "  !! backup read failed at blk %u\n", cp_blkaddr + i);
			goto out;
		}
	}
	fdw = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
	if (fdw < 0) { fprintf(stderr, "  !! cannot create %s: %s\n", path, strerror(errno)); goto out; }
	if (write(fdw, buf, bytes) != (ssize_t)bytes) {
		fprintf(stderr, "  !! backup write failed\n");
		close(fdw); goto out;
	}
	if (fsync(fdw) < 0) fprintf(stderr, "  !! backup fsync: %s\n", strerror(errno));
	close(fdw);
	chk = malloc(bytes);
	if (!chk) goto out;
	fdv = open(path, O_RDONLY);
	if (fdv < 0) { free(chk); goto out; }
	if (read(fdv, chk, bytes) != (ssize_t)bytes || memcmp(chk, buf, bytes) != 0) {
		fprintf(stderr, "  !! backup at %s does not match the CP area; refusing to write\n", path);
		free(chk); close(fdv); goto out;
	}
	free(chk); close(fdv);
	printf("  backup: %s (%u blocks, %.1f MiB), verified by read-back\n", path, span,
	       (double)bytes / 1048576.0);
	printf("  undo  : dd if=%s of=%s bs=%d seek=%u conv=notrunc status=none\n", path, dev, BLK, cp_blkaddr);
	*made = 1;
	ok = 1;
out:
	free(buf);
	return ok ? 0 : -1;
}

/* ------------------------------------------------------------------ *
 * A2: conservative SIT / allocation repair.                          *
 *                                                                    *
 * A torn metadata burst can leave the checkpoint's sit_nat_version_  *
 * bitmap pointing at a SIT copy that was never written (it still     *
 * holds summary bytes or pre-f2fs content) while the twin copy is a  *
 * clean earlier generation.  The kernel does NOT run the per-entry   *
 * consistency check that fsck does, so it will mount read-write and  *
 * mis-allocate.  Every repair here moves in ONE direction only:      *
 * it can mark blocks allocated and can never free one.               *
 * ------------------------------------------------------------------ */
#define SIT_ESIZE ((int)sizeof(struct f2fs_sit_entry))
#define SIT_EPB2  (BLK / SIT_ESIZE)
#define BLK_JOURNAL_SUFFIX ".blocks.bak"

static int bit_test(unsigned nr, const unsigned char *p)
{
	return (p[nr >> 3] >> (7 - (nr & 7))) & 1;
}
static int sit_entry_bad(const unsigned char *e)
{
	unsigned v = (unsigned)e[0] | ((unsigned)e[1] << 8);
	int vb = v & SIT_VBLOCKS_MASK;
	int typ = (v & ~SIT_VBLOCKS_MASK) >> SIT_VBLOCKS_SHIFT;
	int pc = 0, i;
	for (i = 0; i < SIT_VBLOCK_MAP_SIZE; i++) pc += __builtin_popcount(e[2 + i]);
	return (vb != pc) || (typ >= NO_CHECK_TYPE);
}
static int sit_block_bad(const unsigned char *blk)
{
	int i, bad = 0;
	for (i = 0; i < SIT_EPB2; i++)
		bad += sit_entry_bad(blk + i * SIT_ESIZE);
	return bad;
}
/* every block of every segment marked allocated: leaks space, frees nothing */
static void sit_make_allocated(unsigned char *blk, uint32_t bps)
{
	int i;
	memset(blk, 0, BLK);
	for (i = 0; i < SIT_EPB2; i++) {
		unsigned char *e = blk + i * SIT_ESIZE;
		unsigned v = bps & SIT_VBLOCKS_MASK;
		e[0] = v & 0xff;
		e[1] = (v >> 8) & 0xff;
		memset(e + 2, 0xff, SIT_VBLOCK_MAP_SIZE);
	}
}
/* generic verified write: write, fsync, read back, compare */
static int write_block_verified_blk(int fd, uint32_t blk, const unsigned char *want, const char *what)
{
	unsigned char got[BLK];
	if (pwrite(fd, want, BLK, (off_t)blk * BLK) != BLK) {
		fprintf(stderr, "  !! %s: write to blk %u FAILED: %s\n", what, blk, strerror(errno));
		return -1;
	}
	if (fsync(fd) < 0)
		fprintf(stderr, "  !! %s: fsync on blk %u failed: %s\n", what, blk, strerror(errno));
	if (pread(fd, got, BLK, (off_t)blk * BLK) != BLK) {
		fprintf(stderr, "  !! %s: read-back of blk %u FAILED\n", what, blk);
		return -1;
	}
	if (memcmp(got, want, BLK) != 0) {
		fprintf(stderr, "  !! %s: read-back of blk %u does NOT match what was written\n", what, blk);
		return -1;
	}
	return 0;
}
/*
 * Every block is appended to a journal before it is written, so the whole run
 * can be undone with --undo.  This is broader than the CP-area backup: a SIT
 * repair touches SIT blocks that live outside the CP area.
 */
static unsigned char *claims_load(const char *path, uint32_t *main_blk, uint32_t *bps,
				  uint32_t *seg_main, size_t *bytes)
{
	struct { char magic[4]; uint32_t main_blk, bps, seg_main, ver; } hd;
	FILE *f = fopen(path, "rb");
	unsigned char *bm;
	size_t want;

	if (!f) { perror(path); return NULL; }
	if (fread(&hd, sizeof(hd), 1, f) != 1 || memcmp(hd.magic, "FCBM", 4) != 0) {
		fprintf(stderr, "  !! %s is not a claims bitmap\n", path);
		fclose(f);
		return NULL;
	}
	want = (((size_t)hd.seg_main * hd.bps) + 7) / 8;
	bm = malloc(want);
	if (!bm) { fclose(f); return NULL; }
	if (fread(bm, 1, want, f) != want) {
		fprintf(stderr, "  !! %s is truncated\n", path);
		free(bm);
		fclose(f);
		return NULL;
	}
	fclose(f);
	*main_blk = hd.main_blk;
	*bps = hd.bps;
	*seg_main = hd.seg_main;
	*bytes = want;
	return bm;
}

/* one journal per run: the printed undo command must reverse only that run's writes,
 * and an accumulating journal would silently revert earlier repairs too. */
static void journal_name(const char *dev, char *out, size_t n)
{
	int k;
	for (k = 1; k < 10000; k++) {
		snprintf(out, n, "%s.blocks.%d.bak", dev, k);
		if (access(out, F_OK) != 0) return;
	}
	snprintf(out, n, "%s.blocks.bak", dev);
}

static int do_fix_sit(const char *dev, int fdr, int opt_dry, const char *claims_path)
{
	unsigned char sbraw[BLK], a[BLK], b[BLK];
	struct f2fs_super_block *sb;
	struct cphdr h;
	struct f2fs_checkpoint *cp = NULL;
	const unsigned char *sit_bm;
	char jpath[4096];
	uint32_t cp_blkaddr, sit_blkaddr, sit_blocks, seg_main, main_blk, bps, log_bps, n_sit, k;
	unsigned char *claims = NULL;
	size_t claims_bytes = 0;
	int fdw = -1, fdj = -1, twin_fixes = 0, leak_fixes = 0, intact = 0;
	int union_ent = 0, union_blocks = 0, union_blks = 0;

	if (pread(fdr, sbraw, BLK, 0) != BLK) return -1;
	sb = (struct f2fs_super_block *)(sbraw + F2FS_SUPER_OFFSET);
	if (le32_to_cpu(sb->magic) != F2FS_SUPER_MAGIC) { fprintf(stderr, "not f2fs\n"); return -1; }
	cp_blkaddr  = le32_to_cpu(sb->cp_blkaddr);
	sit_blkaddr = le32_to_cpu(sb->sit_blkaddr);
	seg_main    = le32_to_cpu(sb->segment_count_main);
	main_blk    = le32_to_cpu(sb->main_blkaddr);
	log_bps     = le32_to_cpu(sb->log_blocks_per_seg);
	bps         = 1u << log_bps;
	sit_blocks  = (le32_to_cpu(sb->segment_count_sit) >> 1) << log_bps;
	n_sit       = (seg_main + SIT_EPB2 - 1) / SIT_EPB2;

	if (read_cphdr(fdr, cp_blkaddr, &h) == 0 && h.valid) cp = (struct f2fs_checkpoint *)h.raw;
	else if (read_cphdr(fdr, cp_blkaddr + bps, &h) == 0 && h.valid) cp = (struct f2fs_checkpoint *)h.raw;
	if (!cp) {
		fprintf(stderr, "f2fsrescue: no CRC-valid checkpoint at blk %u or %u; run -c first\n",
			cp_blkaddr, cp_blkaddr + bps);
		return -1;
	}
	sit_bm = cp->sit_nat_version_bitmap;
	printf("SIT repair: %u SIT blocks covering %u segments (sit_blkaddr=%u, sit_blocks=%u)\n",
	       n_sit, seg_main, sit_blkaddr, sit_blocks);

	if (claims_path) {
		uint32_t cm = 0, cb = 0, cs = 0;
		claims = claims_load(claims_path, &cm, &cb, &cs, &claims_bytes);
		if (!claims) return -1;
		if (cm != main_blk || cb != bps || cs != seg_main) {
			fprintf(stderr, "  !! claims bitmap describes a different layout "
				"(main %u/%u, bps %u/%u, segs %u/%u)\n", cm, main_blk, cb, bps, cs, seg_main);
			free(claims);
			return -1;
		}
		printf("  claims: %zu bytes from %s (union pass enabled)\n", claims_bytes, claims_path);
	}

	/* pass 1: a live copy that was never written, while its twin is a clean generation */
	for (k = 0; k < n_sit; k++) {
		int live = bit_test(k, sit_bm) ? 1 : 0;
		int ba, bb, livebad, otherbad;
		const unsigned char *other;
		unsigned char newblk[BLK];
		uint32_t dst;
		const char *what;

		if (pread(fdr, a, BLK, (off_t)(sit_blkaddr + k) * BLK) != BLK) return -1;
		if (pread(fdr, b, BLK, (off_t)(sit_blkaddr + k + sit_blocks) * BLK) != BLK) return -1;
		ba = sit_block_bad(a);
		bb = sit_block_bad(b);
		livebad  = live ? bb : ba;
		otherbad = live ? ba : bb;
		if (livebad == 0) { intact++; continue; }

		other = live ? a : b;
		if (otherbad == 0) {
			memcpy(newblk, other, BLK);
			what = "copy of the intact twin";
			twin_fixes++;
		} else {
			sit_make_allocated(newblk, bps);
			what = "all-allocated block (leak; frees nothing)";
			leak_fixes++;
		}
		dst = sit_blkaddr + k + (live ? sit_blocks : 0);
		printf("  SIT blk %-5u segments %-7u..%-7u live copy %d has %2d/%d inconsistent entries;"
		       " twin has %2d -> writing %s at blk %u\n",
		       k, k * SIT_EPB2, k * SIT_EPB2 + SIT_EPB2 - 1, live, livebad, SIT_EPB2, otherbad, what, dst);
		if (opt_dry) { plan_write(what, dst, newblk); continue; }

		if (fdw < 0) {
			journal_name(dev, jpath, sizeof(jpath));
			fdj = open(jpath, O_WRONLY | O_CREAT | O_APPEND, 0644);
			if (fdj < 0) { fprintf(stderr, "  !! cannot create %s: %s\n", jpath, strerror(errno)); if (claims) free(claims); return -1; }
			fdw = open(dev, O_RDWR);
			if (fdw < 0) { perror("open(O_RDWR)"); close(fdj); if (claims) free(claims); return -1; }
			printf("  journal: %s\n", jpath);
			printf("  undo   : f2fsrescue -u %s %s\n", jpath, dev);
		}
		{
			uint32_t rec = dst;
			unsigned char orig[BLK];
			if (pread(fdr, orig, BLK, (off_t)dst * BLK) != BLK) return -1;
			if (write(fdj, &rec, 4) != 4 || write(fdj, orig, BLK) != BLK || fsync(fdj) < 0) {
				fprintf(stderr, "  !! journal write failed; refusing to continue\n");
				close(fdw); close(fdj); if (claims) free(claims);
				return -1;
			}
		}
		if (write_block_verified_blk(fdw, dst, newblk, "SIT repair") < 0) {
			close(fdw); close(fdj); if (claims) free(claims);
			return -1;
		}
	}

	/*
	 * pass 2 (union): a SIT entry can be internally consistent yet an OLDER
	 * generation than the inodes above it, so it may call a live block free.
	 * Harmless read-only, dangerous read-write - the allocator would hand that
	 * block out.  Mark every block a live object claims.  Bits are only ever
	 * set and vblocks is recomputed from the entry's own bitmap, so nothing can
	 * be freed by this pass.
	 */
	if (claims) {
		for (k = 0; k < n_sit; k++) {
			unsigned char orig[BLK], cur[BLK];
			uint32_t live = bit_test(k, sit_bm) ? 1 : 0;
			uint32_t addr = sit_blkaddr + k + (live ? sit_blocks : 0);
			int i, j, added_here = 0;

			if (pread(fdr, orig, BLK, (off_t)addr * BLK) != BLK) { free(claims); return -1; }
			memcpy(cur, orig, BLK);
			for (i = 0; i < SIT_EPB2; i++) {
				uint32_t segno = k * SIT_EPB2 + i, within = 0;
				unsigned char *e = cur + i * SIT_ESIZE;
				if (segno >= seg_main) break;
				for (j = 0; j < (int)bps; j++) {
					uint32_t rel = segno * bps + j;
					if (!(claims[rel >> 3] & (1u << (rel & 7)))) continue;
					/* SIT valid_map uses f2fs_test_bit ordering: MSB-first */
					if (bit_test((unsigned)j, e + 2)) continue;
					e[2 + (j >> 3)] |= (unsigned char)(1u << (7 - (j & 7)));
					within++;
				}
				if (within) {
					int pc = 0, q;
					for (q = 0; q < SIT_VBLOCK_MAP_SIZE; q++) pc += __builtin_popcount(e[2 + q]);
					e[0] = (unsigned char)(pc & 0xff);
					e[1] = (unsigned char)((pc >> 8) & 0x3f);
					union_ent++;
					union_blocks += (int)within;
					added_here += (int)within;
				}
			}
			if (!added_here) continue;
			union_blks++;
			printf("  SIT blk %-5u union: marked %d live block(s) the SIT called free\n", k, added_here);
			if (opt_dry) { plan_write("SIT union", addr, cur); continue; }
			if (fdw < 0) {
				journal_name(dev, jpath, sizeof(jpath));
				fdj = open(jpath, O_WRONLY | O_CREAT | O_APPEND, 0644);
				if (fdj < 0) { perror(jpath); free(claims); return -1; }
				fdw = open(dev, O_RDWR);
				if (fdw < 0) { perror("open(O_RDWR)"); close(fdj); free(claims); return -1; }
				printf("  journal: %s\n", jpath);
				printf("  undo   : f2fsrescue -u %s %s\n", jpath, dev);
			}
			{
				uint32_t rec = addr;
				if (write(fdj, &rec, 4) != 4 || write(fdj, orig, BLK) != BLK || fsync(fdj) < 0) {
					fprintf(stderr, "  !! journal write failed\n");
					close(fdw); close(fdj); free(claims);
					return -1;
				}
			}
			if (write_block_verified_blk(fdw, addr, cur, "SIT union") < 0) {
				close(fdw); close(fdj); free(claims);
				return -1;
			}
		}
	}

	if (fdw >= 0) { close(fdw); close(fdj); }
	printf("\nSIT repair: %u intact, %d restored from an intact twin, %d marked all-allocated\n",
	       intact, twin_fixes, leak_fixes);
	if (claims)
		printf("union pass: %d entries updated across %d block(s); %d live block(s) newly marked%s\n",
		       union_ent, union_blks, union_blocks, opt_dry ? " (dry run)" : "");
	else
		printf("(no claims bitmap: the union pass was skipped, so blocks that live inodes claim\n"
		       " but a stale SIT calls free are still unfixed - pass -C <claims> to fix them)\n");
	if (claims) free(claims);
	return 0;
}

/* replay a block journal in reverse: the whole run is undone, last write first */
static int do_undo(const char *dev, const char *path)
{
	int fdj, fdw;
	unsigned char *buf, *grow;
	size_t cap = 1 << 20, len = 0;
	ssize_t r;
	long nrec, i;

	fdj = open(path, O_RDONLY);
	if (fdj < 0) { perror("--undo"); return 1; }
	buf = malloc(cap);
	if (!buf) { fprintf(stderr, "no memory\n"); return 1; }
	while ((r = read(fdj, buf + len, cap - len)) > 0) {
		len += (size_t)r;
		if (len == cap) {
			grow = realloc(buf, cap * 2);
			if (!grow) { fprintf(stderr, "no memory\n"); return 1; }
			buf = grow;
			cap *= 2;
		}
	}
	close(fdj);
	nrec = (long)(len / (4 + BLK));
	if (nrec <= 0) { fprintf(stderr, "journal %s holds no records\n", path); return 1; }
	printf("undoing %ld journal record(s) from %s into %s (reverse order)\n", nrec, path, dev);
	fdw = open(dev, O_RDWR);
	if (fdw < 0) { perror("open(O_RDWR)"); return 1; }
	for (i = nrec - 1; i >= 0; i--) {
		unsigned char *rec = buf + (size_t)i * (4 + BLK);
		uint32_t blk = (uint32_t)rec[0] | ((uint32_t)rec[1] << 8) |
			       ((uint32_t)rec[2] << 16) | ((uint32_t)rec[3] << 24);
		if (write_block_verified_blk(fdw, blk, rec + 4, "undo") < 0) {
			close(fdw); free(buf); return 1;
		}
		printf("  restored blk %u\n", blk);
	}
	close(fdw);
	free(buf);
	{
		char done[4096];
		if (snprintf(done, sizeof(done), "%s.undone", path) < (int)sizeof(done)) {
			if (rename(path, done) == 0)
				printf("journal consumed; moved to %s so a re-run starts a fresh one.\n", done);
		}
	}
	printf("undo complete.\n");
	return 0;
}

/* ------------------------------------------------------------------ *
 * A4: checkpoint synthesis.                                           *
 *                                                                     *
 * With no valid checkpoint there is no sit_nat_version_bitmap, so the  *
 * kernel has no way to know which SIT/NAT copy to trust.  But that     *
 * bitmap is not evidence - it is a RECORD OF A CHOICE, and the choice  *
 * can be re-derived by scoring both copies of every SIT/NAT block for   *
 * internal consistency.  Synthesis = recording that derived choice in   *
 * a CRC-valid pair of checkpoint pages.                                *
 * ------------------------------------------------------------------ */
#define NAT_EPB2 455   /* 4096/9; from measured addressing, and NAT_ENTRY_PER_BLOCK
			* cannot be used here because it expands to c.blksize */

static uint32_t rd32p(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr16p(unsigned char *p, uint32_t v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; }
static void wr32p(unsigned char *p, uint32_t v)
{
	p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff;
}
static void wr64p(unsigned char *p, uint64_t v)
{
	wr32p(p, (uint32_t)(v & 0xffffffffu));
	wr32p(p + 4, (uint32_t)(v >> 32));
}

/* how plausible is this page as a serialised checkpoint?  Needs no CRC. */
static int cp_page_score(const unsigned char *p, uint32_t sit_bytes_want, uint32_t nat_bytes_want)
{
	int sc = 0;
	uint32_t cso = rd32p(p + 164), tot = rd32p(p + 136), ss = rd32p(p + 140);
	uint32_t sitb = rd32p(p + 156), natb = rd32p(p + 160);
	if (cso >= CP_MIN_CHKSUM_OFFSET && cso <= RESCUE_CP_CHKSUM_OFFSET) sc++;
	if (tot >= 4 && tot <= 32) sc++;
	if (ss >= 1 && ss <= tot) sc++;
	if (sitb == sit_bytes_want) sc += 2;
	if (natb == nat_bytes_want) sc += 2;
	return sc;
}

static int nat_block_bad(const unsigned char *blk, uint32_t main_blk, uint32_t block_count)
{
	int i, bad = 0;
	for (i = 0; i < NAT_EPB2; i++) {
		const unsigned char *e = blk + i * 9;
		uint32_t ino = rd32p(e + 1), addr = rd32p(e + 5);
		if (addr == 0) continue;
		if (ino == 0) { bad++; continue; }
		if (addr < main_blk || addr >= block_count) bad++;
	}
	return bad;
}

static uint32_t sit_block_vb(const unsigned char *d)
{
	int i;
	uint32_t s = 0;
	for (i = 0; i < SIT_EPB2; i++)
		s += (uint32_t)(d[i * SIT_ESIZE] | (d[i * SIT_ESIZE + 1] << 8)) & SIT_VBLOCKS_MASK;
	return s;
}

static int do_dump(const char *dev, int fd)
{
	unsigned char sbraw[BLK];
	struct f2fs_super_block *sb;
	uint32_t cp, bps, i, sbz, nbz;
	struct cphdr p1[2], p2[2];
	uint32_t base[2], tot[2];

	if (pread(fd, sbraw, BLK, 0) != BLK) { perror("read superblock"); return 1; }
	sb = (struct f2fs_super_block *)(sbraw + F2FS_SUPER_OFFSET);
	if (le32_to_cpu(sb->magic) != F2FS_SUPER_MAGIC) { fprintf(stderr, "not f2fs\n"); return 1; }

	printf("f2fsrescue metadata dump: %s\n", dev);
	printf("superblock @ blk 0 (super offset %u)\n", (unsigned)F2FS_SUPER_OFFSET);
	printf("  magic 0x%08x  version %u.%u  block %u bytes  segment %u bytes\n",
	       le32_to_cpu(sb->magic), le16_to_cpu(sb->major_ver), le16_to_cpu(sb->minor_ver),
	       1u << le32_to_cpu(sb->log_blocksize),
	       1u << (le32_to_cpu(sb->log_blocksize) + le32_to_cpu(sb->log_blocks_per_seg)));
	printf("  block_count %llu  segments %u (ckpt %u sit %u nat %u ssa %u main %u)\n",
	       (unsigned long long)le64_to_cpu(sb->block_count), le32_to_cpu(sb->segment_count),
	       le32_to_cpu(sb->segment_count_ckpt), le32_to_cpu(sb->segment_count_sit),
	       le32_to_cpu(sb->segment_count_nat), le32_to_cpu(sb->segment_count_ssa),
	       le32_to_cpu(sb->segment_count_main));
	printf("  segment0 %u  cp %u  sit %u  nat %u  ssa %u  main %u\n",
	       le32_to_cpu(sb->segment0_blkaddr), le32_to_cpu(sb->cp_blkaddr),
	       le32_to_cpu(sb->sit_blkaddr), le32_to_cpu(sb->nat_blkaddr),
	       le32_to_cpu(sb->ssa_blkaddr), le32_to_cpu(sb->main_blkaddr));
	printf("  root_ino %u  node_ino %u  meta_ino %u  feature 0x%08x\n",
	       le32_to_cpu(sb->root_ino), le32_to_cpu(sb->node_ino), le32_to_cpu(sb->meta_ino),
	       le32_to_cpu(sb->feature));

	cp = le32_to_cpu(sb->cp_blkaddr);
	bps = 1u << le32_to_cpu(sb->log_blocks_per_seg);
	base[0] = cp; base[1] = cp + bps;

	sbz = nbz = 0;
	printf("checkpoint copies\n");
	for (i = 0; i < 2; i++) {
		int h1 = (read_cphdr(fd, base[i], &p1[i]) == 0 && p1[i].valid);
		/* Page 2 lives at base + cp_pack_total_block_count - 1, NOT base + blocks_per_seg.
		 * Reading the latter is the same address-base mistake this whole exercise is about:
		 * on the small image it made the dump report pack 1 page2 = 1024, which is really
		 * pack 2 page 1, so the versions it printed were nonsense.  Without a valid page 1 the
		 * total is unknown, so probe at base + blocks_per_seg and say so. */
		uint32_t p2blk = base[i] + (h1 && p1[i].total >= 2 ? p1[i].total - 1 : bps);
		int h2 = (read_cphdr(fd, p2blk, &p2[i]) == 0 && p2[i].valid);
		tot[i] = h1 ? p1[i].total : (h2 ? p2[i].total : 0);
		if (!h1) printf("          (page 1 invalid: page 2 address unknown; probed %u)\n", p2blk);
		printf("  pack %d: page1 @ %u %s (ver %llu)  page2 @ %u %s (ver %llu)  total %u\n",
		       i + 1, base[i], h1 ? "CRC-OK" : "invalid",
		       (unsigned long long)(h1 ? p1[i].ver : 0),
		       p2blk, h2 ? "CRC-OK" : "invalid",
		       (unsigned long long)(h2 ? p2[i].ver : 0), tot[i]);
		if (h1 || h2) {
			struct f2fs_checkpoint *c = (struct f2fs_checkpoint *)(h1 ? p1[i].raw : p2[i].raw);
			printf("          cp_pack_start_sum %u  cp_payload %u  valid_node_count %u  valid_inode_count %u\n",
			       le32_to_cpu(c->cp_pack_start_sum), le32_to_cpu(sb->cp_payload),
			       le32_to_cpu(c->valid_node_count),
			       le32_to_cpu(c->valid_inode_count));
			{
				uint32_t fl = le32_to_cpu(c->ckpt_flags);
				printf("          ckpt_flags 0x%08x [%s%s%s%s%s%s]\n", fl,
					(fl & CP_UMOUNT_FLAG) ? "CP_UMOUNT " : "",
					(fl & CP_ORPHAN_PRESENT_FLAG) ? "CP_ORPHAN_PRESENT " : "",
					(fl & CP_COMPACT_SUM_FLAG) ? "CP_COMPACT_SUM " : "",
					(fl & CP_FSCK_FLAG) ? "CP_FSCK " : "",
					(fl & CP_FASTBOOT_FLAG) ? "CP_FASTBOOT " : "",
					(fl & CP_CRC_RECOVERY_FLAG) ? "CP_CRC_RECOVERY " : "");
			}
			printf("          valid_block_count %llu of user_block_count %llu  free_segment_count %u  next_free_nid %u\n",
			       (unsigned long long)le64_to_cpu(c->valid_block_count),
			       (unsigned long long)le64_to_cpu(c->user_block_count),
			       le32_to_cpu(c->free_segment_count), le32_to_cpu(c->next_free_nid));
			printf("          checksum_offset %u  sit bitmap bytes %u  nat bitmap bytes %u\n",
			       le32_to_cpu(c->checksum_offset),
			       le32_to_cpu(c->sit_ver_bitmap_bytesize),
			       le32_to_cpu(c->nat_ver_bitmap_bytesize));
			if (sbz == 0) {
				sbz = le32_to_cpu(c->sit_ver_bitmap_bytesize);
				nbz = le32_to_cpu(c->nat_ver_bitmap_bytesize);
			}
		}
	}
	printf("derived: SIT holds %u segments, NAT holds %u inodes (max nid)\n",
	       sbz * 8 * 55, nbz * 8 * 455);
	return 0;
}

static uint32_t g_ids[64];
static int g_nids;

static int do_synth(const char *dev, int fdr, int opt_dry, int fix_only, int mark_clean)
{
	unsigned char sbraw[BLK], tmpl[BLK];
	struct f2fs_super_block *sb;
	uint32_t cp_blkaddr, bps, log_bps, sit_blkaddr, sit_blocks, nat_blkaddr;
	uint32_t ssa_blkaddr;
	uint32_t seg_main, seg_sit, seg_nat, main_blk, block_count, n_sit, n_nat;
	uint32_t sit_bytes, nat_bytes, k, i;
	uint64_t base_ver = 0, sum_vb = 0;
	unsigned long sit_amb = 0, nat_amb = 0;
	uint64_t n_valid_nodes = 0, n_valid_inodes = 0, next_nid = 0;
	unsigned char *sitvb = NULL;
	uint64_t node_vb = 0;
	unsigned char *sbm, *nbm;
	const unsigned char *tbm = NULL, *tnbm = NULL;
	int tbm_ok = 0;
	uint16_t *segvb;
	int best = -1, best_score = 0, have_crc = 0;
	int fdw = -1, fdj = -1, rc = -1;
	char jpath[4096];
	struct cphdr chk;
	/*
	 * -M bookkeeping, filled in by the mark-clean block below and consumed by the
	 * write stage: the node-summary blocks a clean pack additionally carries, and
	 * the CP-payload orphan blocks whose entry_count is zeroed belt-and-braces.
	 */
	int mc_nc = 0;
	uint32_t mc_orphan_blk = 0, mc_orphan_cnt = 0;
	uint32_t mc_node_dst[NR_CURSEG_NODE_TYPE], mc_node_src[NR_CURSEG_NODE_TYPE];

	if (pread(fdr, sbraw, BLK, 0) != BLK) return -1;
	sb = (struct f2fs_super_block *)(sbraw + F2FS_SUPER_OFFSET);
	if (le32_to_cpu(sb->magic) != F2FS_SUPER_MAGIC) { fprintf(stderr, "not f2fs\n"); return -1; }
	cp_blkaddr  = le32_to_cpu(sb->cp_blkaddr);
	sit_blkaddr = le32_to_cpu(sb->sit_blkaddr);
	nat_blkaddr = le32_to_cpu(sb->nat_blkaddr);
	ssa_blkaddr = le32_to_cpu(sb->ssa_blkaddr);
	seg_main    = le32_to_cpu(sb->segment_count_main);
	seg_sit     = le32_to_cpu(sb->segment_count_sit);
	seg_nat     = le32_to_cpu(sb->segment_count_nat);
	main_blk    = le32_to_cpu(sb->main_blkaddr);
	block_count = le32_to_cpu(sb->block_count);
	log_bps     = le32_to_cpu(sb->log_blocks_per_seg);
	bps         = 1u << log_bps;
	sit_blocks  = (seg_sit >> 1) << log_bps;
	n_sit       = (seg_main + SIT_EPB2 - 1) / SIT_EPB2;
	n_nat       = (seg_nat >> 1) << log_bps;
	sit_bytes   = (sit_blocks + 7) / 8;
	nat_bytes   = (n_nat + 7) / 8;

	printf("checkpoint synthesis: geometry sit_blocks=%u (%u bitmap bytes), nat_blocks=%u (%u bytes)\n",
	       sit_blocks, sit_bytes, n_nat, nat_bytes);

	/* 1. Choose the template.  A CRC-valid page outranks a merely plausible one, and among
	 * equals the highest checkpoint_ver wins: older content must never be promoted to newest,
	 * which is exactly what picking on structure alone (or on "prefer pack 1") would do.
	 * On a version tie prefer pack 1, so a rewrite uses pack 1's own geometry.  When no page
	 * is CRC-valid the versions are not evidence, so structure decides - and base_ver then
	 * falls back to the largest version seen, so the synthesized page still outranks the
	 * remnants it must supersede. */
	{
		int best_rank = 0, best_is_p1 = 0, pack, j;
		uint64_t best_ver = 0, max_any_ver = 0;
		for (pack = 0; pack < 2; pack++) {
			for (j = 0; j < 6; j++) {
				uint32_t blk = cp_blkaddr + pack * bps + j;
				unsigned char pg[BLK];
				struct cphdr h2;
				int sc, rank, is_p1, take = 0;
				if (pread(fdr, pg, BLK, (off_t)blk * BLK) != BLK) break;
				if (read_cphdr(fdr, blk, &h2) != 0) break;
				/* Explicit checkpoint ids (the skill's <id>..., and -r's single-id case)
				 * restrict which pages are candidates.  valid-wins / later-wins below
				 * then chooses among them, and a bad id is refused rather than trusted.
				 * With no ids given the automatic scan runs exactly as before. */
				if (g_nids) {
					int want = 0, z;
					for (z = 0; z < g_nids; z++)
						if (g_ids[z] == blk) want = 1;
					if (!want) continue;
				}
				sc = cp_page_score(pg, sit_bytes, nat_bytes);
				rank = h2.valid ? 2 : (sc >= 6 ? 1 : 0);
				if (rank == 0) continue;
				if (h2.ver > max_any_ver) max_any_ver = h2.ver;
				is_p1 = (pack == 0);
				if (h2.valid) {
					printf("  pack %d blk %u is CRC-valid (ver %llu)\n", pack + 1, blk,
					       (unsigned long long)h2.ver);
					have_crc = 1;
					if (h2.ver > base_ver) base_ver = h2.ver;
				}
				if (rank > best_rank) take = 1;
				else if (rank == best_rank) {
					if (rank == 2) {
						if (h2.ver > best_ver) take = 1;
						else if (h2.ver == best_ver && is_p1 && !best_is_p1) take = 1;
					} else {
						if (sc > best_score) take = 1;
						else if (sc == best_score && is_p1 && !best_is_p1) take = 1;
					}
				}
				if (take) {
					best_rank = rank; best_ver = h2.ver; best_score = sc;
					best_is_p1 = is_p1; best = (int)blk;
					memcpy(tmpl, pg, BLK);
				}
			}
		}
		if (!have_crc) base_ver = max_any_ver;
		printf("  template: %s (blk %d, ver %llu, score %d/8)\n",
		       best < 0 ? "none" : (best_rank == 2 ? "CRC-valid page" : "plausible page"),
		       best, (unsigned long long)best_ver, best_score);
	}
	if (best < 0) {
		fprintf(stderr, "  no page carries plausible checkpoint fields: refusing to invent\n"
				"  allocation state (block/victim counts, curseg pointers) with no evidence.\n");
		return -1;
	}

	/* 2. choose a SIT copy per block; the template's bitmap is the primary record */
	tbm = tmpl + CP_BITMAP_OFFSET;
	tnbm = tmpl + CP_BITMAP_OFFSET + sit_bytes;
	tbm_ok = (rd32p(tmpl + 156) == sit_bytes && rd32p(tmpl + 160) == nat_bytes);
	sbm = calloc(1, sit_bytes);
	sitvb = calloc(((size_t)seg_main * bps + 7) / 8, 1);
	segvb = calloc(seg_main ? seg_main : 1, sizeof(uint16_t));
	if (!sbm || !segvb) { fprintf(stderr, "calloc failed\n"); free(sbm); free(segvb); return -1; }
	for (k = 0; k < n_sit; k++) {
		unsigned char a[BLK], b[BLK];
		int ba, bb, pick, j;
		uint32_t base_seg = k * SIT_EPB2;
		if (pread(fdr, a, BLK, (off_t)(sit_blkaddr + k) * BLK) != BLK) goto out;
		if (pread(fdr, b, BLK, (off_t)(sit_blkaddr + k + sit_blocks) * BLK) != BLK) goto out;
		ba = sit_block_bad(a);
		bb = sit_block_bad(b);
		if (tbm_ok) {
			/* The template records which copy the filesystem itself was using.
			 * Two internally consistent copies can be different generations and
			 * consistency alone cannot say which is current, so trust the record
			 * and override only when that choice is provably damaged. */
			int t = bit_test(k, tbm) ? 1 : 0;
			int lb = t ? bb : ba, ob = t ? ba : bb;
			pick = (lb > 0 && ob == 0) ? !t : t;
		} else {
			pick = (bb < ba) ? 1 : 0;      /* no record: fall back to consistency */
		}
		if (ba && bb) sit_amb++;
		if (pick) sbm[k >> 3] |= (unsigned char)(1u << (7 - (k & 7)));
		for (j = 0; j < SIT_EPB2; j++) {
			uint32_t segno = base_seg + j;
			const unsigned char *e = (pick ? b : a) + j * SIT_ESIZE;
			uint32_t vb = (uint32_t)(e[0] | (e[1] << 8)) & SIT_VBLOCKS_MASK;
			if (segno < seg_main) segvb[segno] = (uint16_t)(vb > 0xffff ? 0xffff : vb);
			{
				uint32_t typ = (uint32_t)(e[0] | (e[1] << 8)) & ~SIT_VBLOCKS_MASK;
				typ >>= SIT_VBLOCKS_SHIFT;
				if (typ >= 3 && typ <= 5) node_vb += vb;   /* node segment types */
			}
			if (sitvb && segno < seg_main) {
				int bi;
				uint64_t br = (uint64_t)segno * bps;
				for (bi = 0; bi < (int)bps; bi++)
					if (bit_test((unsigned)bi, e + 2))
						sitvb[(br + bi) >> 3] |= (unsigned char)(1u << ((br + bi) & 7));
			}
			sum_vb += vb;
		}
	}
	printf("  SIT: chose copy for %u blocks; %lu block(s) had BOTH copies inconsistent\n",
	       n_sit, sit_amb);

	/* 3. same for NAT */
	nbm = calloc(1, nat_bytes);
	if (!nbm) goto out;
	for (k = 0; k < n_nat; k++) {
		unsigned char a[BLK], b[BLK];
		uint32_t c0 = nat_blkaddr + ((k >> log_bps) << log_bps << 1) + (k & (bps - 1));
		uint32_t c1 = c0 + bps;
		int ba, bb, pick;
		if (pread(fdr, a, BLK, (off_t)c0 * BLK) != BLK) goto out;
		if (pread(fdr, b, BLK, (off_t)c1 * BLK) != BLK) goto out;
		ba = nat_block_bad(a, main_blk, block_count);
		bb = nat_block_bad(b, main_blk, block_count);
		/* the checkpoint stores summary counts; the kernel rejects a mount when they
		 * disagree with the bitmaps, so derive them from the copy we trust */
		{
			int j2;
			const unsigned char *ep = (bb <= ba) ? b : a;
			for (j2 = 0; j2 < NAT_EPB2; j2++) {
				uint32_t ino2 = rd32p(ep + j2 * 9 + 1), ad2 = rd32p(ep + j2 * 9 + 5);
				uint32_t nid2 = k * NAT_EPB2 + j2;
				if (ad2 == 0 || ad2 < main_blk || ad2 >= block_count) continue;
				if (sitvb) {
					uint64_t r2 = (uint64_t)ad2 - main_blk;
					if (!(sitvb[r2 >> 3] & (1u << (r2 & 7)))) continue;
				}
				n_valid_nodes++;
				if (ino2 == nid2) n_valid_inodes++;
				if (nid2 + 1 > next_nid) next_nid = nid2 + 1;
			}
		}
		if (tbm_ok) {
			int t = bit_test(k, tnbm) ? 1 : 0;
			int lb = t ? bb : ba, ob = t ? ba : bb;
			pick = (lb > 0 && ob == 0) ? !t : t;
		} else {
			pick = (bb < ba) ? 1 : 0;
		}
		if (ba && bb) nat_amb++;
		if (pick) nbm[k >> 3] |= (unsigned char)(1u << (7 - (k & 7)));
	}
	printf("  NAT: %u blocks; %lu had BOTH copies inconsistent\n", n_nat, nat_amb);

	/* 4. build the checkpoint from the template */
	{
		unsigned char out[BLK];
		uint16_t *used;
		uint32_t next_seg = 0, cso = RESCUE_CP_CHKSUM_OFFSET;

		memcpy(out, tmpl, BLK);
		/* Keep the geometry the pack itself declares and put page 2 where that
		 * geometry says it is; they must agree or the kernel will not find the copy. */
		wr32p(out + 156, sit_bytes);
		wr32p(out + 160, nat_bytes);
		wr32p(out + 164, cso);
		/* Reconcile the checkpoint's summary counters with the bitmaps.  These are a
		 * SUMMARY of allocated state, not state: the kernel refuses to mount when they
		 * disagree with the SIT/NAT ("SIT is corrupted ... vs ..."), and correcting
		 * them allocates and frees nothing. */
		wr64p(out + 16, sum_vb);
		wr32p(out + 144, (uint32_t)node_vb);   /* node-type segment sum: the kernel's rule */
		if (getenv("F2FSRESCUE_TRACE"))
			fprintf(stderr, "  counters: block=%llu node=%llu inode=%llu next_nid=%llu\n",
				(unsigned long long)sum_vb, (unsigned long long)node_vb,
				(unsigned long long)n_valid_inodes, (unsigned long long)next_nid);
		wr32p(out + 148, (uint32_t)n_valid_inodes);
		wr32p(out + 152, (uint32_t)next_nid);
		wr64p(out + 0, base_ver + 1);
		if (best_score < 6 || fix_only) {
			/* not enough of the original survived: rebuild the fields that can be
			 * derived, and reserve fresh segments for the current allocation heads
			 * rather than trusting a partially plausible pointer */
			uint32_t free_segs = 0;
			for (i = 0; i < seg_main; i++) if (segvb[i] == 0) free_segs++;
			if (!fix_only)
				wr32p(out + 32, free_segs);   /* the filesystem's own value stands otherwise */
			used = calloc(seg_main ? seg_main : 1, sizeof(uint16_t));
			if (!used) goto out;
			for (i = 0; i < 16; i++) {   /* 8 node + 8 data curseg */
				uint32_t hseg, hoff;
				uint64_t rel;
				int usable = 0;
				if (i < 8) { hseg = rd32p(out + 36 + 4 * i); hoff = rd32p(out + 68 + 2 * i) & 0xffff; }
				else { hseg = rd32p(out + 84 + 4 * (i - 8)); hoff = rd32p(out + 116 + 2 * (i - 8)) & 0xffff; }
				/* a head is usable when the block it names is actually free; the filesystem's
				 * own heads are usually fine and must be left alone - only provably bad ones
				 * are re-pointed, which is the conservative direction. */
				if (sitvb && hseg < seg_main && hoff < bps) {
					rel = (uint64_t)hseg * bps + hoff;
					usable = !(sitvb[rel >> 3] & (1u << (rel & 7)));
				}
				if (usable) continue;
				while (next_seg < seg_main && (segvb[next_seg] != 0 || used[next_seg])) next_seg++;
				if (next_seg >= seg_main) break;
				used[next_seg] = 1;
				if (i < 8) { wr32p(out + 36 + 4 * i, next_seg); wr16p(out + 68 + 2 * i, 0); }
				else { wr32p(out + 84 + 4 * (i - 8), next_seg); wr16p(out + 116 + 2 * (i - 8), 0); }
				printf("  curseg %d: head seg %u off %u is not free -> re-pointed to seg %u\n",
				       i, hseg, hoff, next_seg);
			}
			free(used);
			if (!fix_only)
				wr32p(out + 132, CP_UMOUNT_FLAG);   /* present a clean state: do not replay */
			printf("  %s: %u free segments; curseg heads re-reserved into fresh segments\n",
			       fix_only ? "curseg repair" : "partial template", free_segs);
		}
		/* ------------------------------------------------------------------ *
		 * -M: present the kernel with a clean-unmount checkpoint.             *
		 *                                                                    *
		 * Kernel rules mirrored (v7.0):                                       *
		 *  checkpoint.c:936    f2fs_recover_orphan_inodes() returns at once   *
		 *                      unless CP_ORPHAN_PRESENT_FLAG is set, so       *
		 *                      clearing that ONE flag skips orphan recovery.  *
		 *  checkpoint.c:975    the kernel clears it itself after processing,  *
		 *                      so cleared is what a clean unmount leaves.     *
		 *  checkpoint.c:1551-3 a clean checkpoint sets CP_UMOUNT_FLAG and     *
		 *                      clears CP_ORPHAN_PRESENT_FLAG; CP_FSCK_FLAG is *
		 *                      a separate decision and is left alone.         *
		 *  recovery.c:895      f2fs_recover_fsync_data() returns early only   *
		 *                      when the inode list is EMPTY; that list is     *
		 *                      built by scanning the warm-node curseg from    *
		 *                      its head, so the pack carries no fsync record  *
		 *                      this tool could - or should - clear.           *
		 *  segment.h sum_blk_addr() + checkpoint.c:1729: __remain_node_       *
		 *                      summaries(CP_UMOUNT) is TRUE, so a clean pack  *
		 *                      is NR_CURSEG_NODE_TYPE blocks longer and its   *
		 *                      summaries are addressed from the pack END.     *
		 *                      OR-ing the flag into a pack without those      *
		 *                      blocks would aim all 6 summary slots BELOW     *
		 *                      cp_blkaddr, so they are added and filled from  *
		 *                      the SSA blocks the kernel itself reads for the *
		 *                      same cursors (GET_SUM_BLOCK = ssa + segno).    *
		 * ------------------------------------------------------------------ */
		if (mark_clean) {
			/* ISOLATION PROBE: F2FSRESCUE_MC_KEEP_ORPHAN=1 keeps CP_ORPHAN_PRESENT_FLAG
			 * and the orphan payload exactly as found, so the only -M effects left are
			 * CP_UMOUNT and the node-summary geometry.  Separates the flag from the
			 * geometry when attributing the drift. */
			uint32_t mc_keep_orphan = getenv("F2FSRESCUE_MC_KEEP_ORPHAN") ? 1u : 0u;
			uint32_t cp_payload = le32_to_cpu(sb->cp_payload);
			uint32_t start_sum  = rd32p(out + 140);
			uint32_t old_fl     = rd32p(out + 132);
			uint32_t fl         = old_fl;
			uint32_t new_total  = rd32p(out + 136);

			fl |= CP_UMOUNT_FLAG;
			/* fixture: mimic the production pack, which carries no compact sums */
			if (getenv("F2FSRESCUE_TEST_OLD_MC"))
				fl &= ~(uint32_t)CP_COMPACT_SUM_FLAG;   /* clear COMPACT_SUM */
			if (!mc_keep_orphan)
				fl &= ~(uint32_t)CP_ORPHAN_PRESENT_FLAG;
			wr32p(out + 132, fl);
			printf("  mark-clean: ckpt_flags 0x%08x -> 0x%08x (%s; CP_FSCK and every "
			       "other bit left as found)\n",
			       old_fl, fl, mc_keep_orphan ? "CP_UMOUNT set, CP_ORPHAN_PRESENT KEPT"
						 : "CP_UMOUNT set, CP_ORPHAN_PRESENT cleared");

			/* The kernel locates summary blocks from the pack END
			 * (sum_blk_addr = start_cp_addr + cp_pack_total_block_count - (base+1) + type)
			 * and CP_UMOUNT_FLAG makes base NR_CURSEG_PERSIST_TYPE.  So a pack that did
			 * not already carry node summaries must grow by exactly those blocks, and
			 * page 2 moves to the new end.  The data summaries stay where they were,
			 * because start_sum still points at them. */
			if (!(old_fl & (CP_UMOUNT_FLAG | CP_FASTBOOT_FLAG))) {
				if (getenv("F2FSRESCUE_TEST_OLD_MC")) {
					printf("  !! TEST FIXTURE (F2FSRESCUE_TEST_OLD_MC): reproducing the pre-fix\n"
					       "  !! 6-block clean pack, whose data summary slots land below SEG0.\n"
					       "  !! For exercising -K only; never on a real repair.\n");
				} else {
					new_total += NR_CURSEG_NODE_TYPE;
				}
				if (new_total + 1 > bps) {
					fprintf(stderr, "  !! mark-clean: %u-block pack does not fit in a %u-block segment\n",
						new_total, bps);
					goto out;
				}
				wr32p(out + 136, new_total);
				mc_nc = getenv("F2FSRESCUE_TEST_OLD_MC") ? 0u : (uint32_t)NR_CURSEG_NODE_TYPE;
				printf("  mark-clean: pack grows to %u blocks; node summaries", new_total);
				for (i = 0; i < (uint32_t)NR_CURSEG_NODE_TYPE; i++) {
					uint32_t seg = rd32p(out + 36 + 4 * i);
					if (seg >= seg_main) {
						fprintf(stderr, "  !! mark-clean: cur_node_segno[%u]=%u is out of range\n", i, seg);
						goto out;
					}
					mc_node_dst[i] = cp_blkaddr + new_total - 4 + i;
					mc_node_src[i] = ssa_blkaddr + seg;
					printf(" %u<-%u", mc_node_dst[i], mc_node_src[i]);
				}
				printf("; page 2 at %u\n", cp_blkaddr + new_total - 1);
			}

			/* CP-payload orphan blocks: a DERIVED range, not a checkpoint field
			 * (start_blk = cp+1+cp_payload, count = start_sum-1-cp_payload).  With the
			 * flag above the kernel never reads them; zeroing entry_count is belt-and-braces. */
			if (mc_keep_orphan) {
				printf("  mark-clean: ISOLATION PROBE - orphan payload left INTACT, CP_ORPHAN_PRESENT kept\n");
			} else if (start_sum > cp_payload + 1) {
				mc_orphan_cnt = start_sum - 1 - cp_payload;
				mc_orphan_blk = cp_blkaddr + 1 + cp_payload;
				printf("  mark-clean: CP-payload orphan blocks %u..%u (%u) will be zeroed\n",
				       mc_orphan_blk, mc_orphan_blk + mc_orphan_cnt - 1, mc_orphan_cnt);
			} else {
				printf("  mark-clean: pack declares no CP-payload orphan blocks\n");
			}
		}
		memset(out + CP_BITMAP_OFFSET, 0, RESCUE_CP_CHKSUM_OFFSET - CP_BITMAP_OFFSET);
		memcpy(out + CP_BITMAP_OFFSET, sbm, sit_bytes);
		memcpy(out + CP_BITMAP_OFFSET + sit_bytes, nbm, nat_bytes);
		wr32p(out + cso, crc32_f2fs(F2FS_SUPER_MAGIC, out, cso));

		printf("  synthesized: ver=%llu valid_block_count=%llu sit_bytes=%u nat_bytes=%u\n",
		       (unsigned long long)(base_ver + 1), (unsigned long long)sum_vb, sit_bytes, nat_bytes);
		if (best_score < 6)
			printf("  curseg heads will point into reserved free segments\n");
		if (opt_dry) { plan_note("synthesized pack", base_ver + 1, sum_vb, sit_bytes); rc = 0; goto out; }

		journal_name(dev, jpath, sizeof(jpath));
		fdj = open(jpath, O_WRONLY | O_CREAT | O_APPEND, 0644);
		fdw = open(dev, O_RDWR);
		if (fdj < 0 || fdw < 0) { perror("open"); goto out; }
		printf("  journal: %s\n  undo   : f2fsrescue -u %s %s\n", jpath, jpath, dev);

		{
			uint32_t pack_total = rd32p(out + 136);
			uint32_t dsts[2];
			if (pack_total < 4 || pack_total > 32) pack_total = 6;
			dsts[0] = cp_blkaddr;
			dsts[1] = cp_blkaddr + pack_total - 1;   /* page 2 is a copy of page 1 */
			printf("  pack geometry: total=%u start_sum=%u -> page 2 at block %u\n",
			       pack_total, rd32p(out + 140), dsts[1]);
			/*
			 * -M auxiliary blocks are written FIRST: neither a zeroed orphan block nor
			 * a node-summary block carries a valid checkpoint header, so a crash before
			 * page 1 lands leaves pack 2 selectable - older, not corrupt.  Each block is
			 * journalled and verified by read-back like every other write here.
			 */
			if (mark_clean && mc_orphan_cnt > 0) {
				unsigned char zero[BLK], morig[BLK];
				uint32_t b;
				memset(zero, 0, sizeof(zero));
				for (b = 0; b < mc_orphan_cnt; b++) {
					uint32_t blk = mc_orphan_blk + b;
					if (pread(fdr, morig, BLK, (off_t)blk * BLK) != BLK) goto out;
					if (write(fdj, &blk, 4) != 4 || write(fdj, morig, BLK) != BLK ||
					    fsync(fdj) < 0) {
						fprintf(stderr, "  journal write failed\n");
						goto out;
					}
					if (write_block_verified_blk(fdw, blk, zero, "orphan payload") < 0)
						goto out;
					printf("  mark-clean: orphan block %u entry_count zeroed\n", blk);
				}
			}
			for (i = 0; i < (uint32_t)mc_nc; i++) {
				unsigned char sum[BLK], morig[BLK];
				uint32_t blk = mc_node_dst[i];
				if (pread(fdr, sum, BLK, (off_t)mc_node_src[i] * BLK) != BLK) {
					fprintf(stderr, "  !! mark-clean: cannot read SSA block %u\n", mc_node_src[i]);
					goto out;
				}
				if (pread(fdr, morig, BLK, (off_t)blk * BLK) != BLK) goto out;
				if (write(fdj, &blk, 4) != 4 || write(fdj, morig, BLK) != BLK ||
				    fsync(fdj) < 0) {
					fprintf(stderr, "  journal write failed\n");
					goto out;
				}
				if (write_block_verified_blk(fdw, blk, sum, "node summary") < 0)
					goto out;
				printf("  mark-clean: node summary block %u <- SSA block %u\n",
				       blk, mc_node_src[i]);
			}
			for (i = 0; i < 2; i++) {
				uint32_t rec = dsts[i];
				unsigned char orig[BLK];
				if (pread(fdr, orig, BLK, (off_t)dsts[i] * BLK) != BLK) goto out;
				if (write(fdj, &rec, 4) != 4 || write(fdj, orig, BLK) != BLK || fsync(fdj) < 0) {
					fprintf(stderr, "  journal write failed\n");
					goto out;
				}
				if (write_block_verified_blk(fdw, dsts[i], out, "CP synth") < 0) goto out;
				printf("  wrote block %u\n", dsts[i]);
			}
		}
		/* 5. accept only if the pair now validates as a checkpoint */
		if (read_cphdr(fdr, cp_blkaddr, &chk) == 0 && chk.valid)
			printf("  verified: blk %u now carries a CRC-valid checkpoint (ver %llu)\n",
			       cp_blkaddr, (unsigned long long)chk.ver);
		else {
			fprintf(stderr, "  !! read-back did not validate; synthesis NOT accepted\n");
			goto out;
		}
		rc = 0;
	}
out:
	if (fdw >= 0) close(fdw);
	if (fdj >= 0) close(fdj);
	free(sbm);
	free(nbm);
	free(segvb);
	free(sitvb);
	return rc;
}

/* --- SIT segment diagnostic (-g) ------------------------------------------
 * The on-disk SIT geometry belongs in exactly one place: sizeof(struct
 * f2fs_sit_entry) from include/f2fs_fs.h (74 bytes: vblocks(2) + valid_map(64)
 * + mtime(8); 55 entries per 4 KiB block, 26 bytes of tail padding).  Rescue
 * scripts that hand-rolled this assumed 66/62 and produced wrong derivations,
 * so the tool reports the layout and the per-segment agreement itself.
 * The self-check is the filesystem's own invariant: a segment's vblocks must
 * equal the popcount of its 64-byte valid_map.
 * ------------------------------------------------------------------------ */
static const char *seg_type_name(unsigned int t)
{
	switch (t) {
	case 0: return "HOT_DATA";
	case 1: return "WARM_DATA";
	case 2: return "COLD_DATA";
	case 3: return "HOT_NODE";
	case 4: return "WARM_NODE";
	case 5: return "COLD_NODE";
	default: return "IMPOSSIBLE";
	}
}

static unsigned popcount_bytes(const unsigned char *p, int n)
{
	unsigned c = 0;
	int i;
	for (i = 0; i < n; i++) {
		unsigned char b = p[i];
		while (b) { c += b & 1u; b >>= 1; }
	}
	return c;
}

static int do_sit_seg(const char *dev, const char *spec)
{
	unsigned char sbraw[BLK], a[BLK], b[BLK];
	struct f2fs_super_block *sb;
	uint32_t sit_blkaddr, sit_blocks, seg_main, n_sit, k;
	int fd, tail;

	fd = open(dev, O_RDONLY);
	if (fd < 0) { perror(dev); return 1; }
	if (pread(fd, sbraw, BLK, 0) != BLK) { perror("read superblock"); close(fd); return 1; }
	sb = (struct f2fs_super_block *)(sbraw + F2FS_SUPER_OFFSET);
	if (le32_to_cpu(sb->magic) != F2FS_SUPER_MAGIC) { fprintf(stderr, "not f2fs\n"); close(fd); return 1; }
	sit_blkaddr = le32_to_cpu(sb->sit_blkaddr);
	/* per-copy size: the SIT area holds TWO copies, as the repair paths assume */
	sit_blocks = (le32_to_cpu(sb->segment_count_sit) >> 1) << le32_to_cpu(sb->log_blocks_per_seg);
	seg_main = le32_to_cpu(sb->segment_count_main);
	n_sit = (seg_main + SIT_EPB2 - 1) / SIT_EPB2;
	tail = BLK - SIT_EPB2 * SIT_ESIZE;

	printf("SIT geometry: entry %d bytes, %d entries per block, %d bytes tail per block,\n",
	       SIT_ESIZE, SIT_EPB2, tail);
	printf("  two copies of %u blocks at blk %u and %u; %u entries per copy; main area %u segments\n",
	       sit_blocks, sit_blkaddr, sit_blkaddr + sit_blocks,
	       sit_blocks * (uint32_t)SIT_EPB2, seg_main);
	printf("  the main area needs %u of those blocks (%u spare per copy)\n",
	       n_sit, sit_blocks - n_sit);

	if (!strcmp(spec, "all")) {
		uint64_t sumv[2] = {0, 0}, sump[2] = {0, 0};
		uint32_t mism[2] = {0, 0}, imp[2] = {0, 0};
		uint32_t hist[2][6] = {{0}};
		uint32_t same = 0, bad_a = 0, bad_b = 0, bad_both = 0;

		for (k = 0; k < sit_blocks; k++) {
			int ba, bb, j, c;
			if (pread(fd, a, BLK, (off_t)(sit_blkaddr + k) * BLK) != BLK) { perror("read SIT A"); close(fd); return 1; }
			if (pread(fd, b, BLK, (off_t)(sit_blkaddr + k + sit_blocks) * BLK) != BLK) { perror("read SIT B"); close(fd); return 1; }
			ba = sit_block_bad(a);
			bb = sit_block_bad(b);
			if (ba) bad_a++;
			if (bb) bad_b++;
			if (ba && bb) bad_both++;
			if (!memcmp(a, b, BLK)) same++;
			for (j = 0; j < SIT_EPB2; j++) {
				uint32_t segno = k * (uint32_t)SIT_EPB2 + (uint32_t)j;
				if (segno >= seg_main) continue;
				for (c = 0; c < 2; c++) {
					const unsigned char *e = (c ? b : a) + j * SIT_ESIZE;
					uint32_t raw = (uint32_t)(e[0] | (e[1] << 8));
					uint32_t vb = raw & SIT_VBLOCKS_MASK;
					uint32_t t = raw >> SIT_VBLOCKS_SHIFT;
					unsigned pc = popcount_bytes(e + 2, SIT_VBLOCK_MAP_SIZE);
					sumv[c] += vb;
					sump[c] += pc;
					if (vb != pc) mism[c]++;
					if (t < 6) hist[c][t]++; else imp[c]++;
				}
			}
		}
		printf("  copy A: sum(vblocks)=%llu sum(popcount)=%llu mismatching=%u impossible_type=%u\n",
		       (unsigned long long)sumv[0], (unsigned long long)sump[0], mism[0], imp[0]);
		printf("  copy B: sum(vblocks)=%llu sum(popcount)=%llu mismatching=%u impossible_type=%u\n",
		       (unsigned long long)sumv[1], (unsigned long long)sump[1], mism[1], imp[1]);
		printf("  types A: HOT_DATA %u WARM_DATA %u COLD_DATA %u HOT_NODE %u WARM_NODE %u COLD_NODE %u\n",
		       hist[0][0], hist[0][1], hist[0][2], hist[0][3], hist[0][4], hist[0][5]);
		printf("  blocks byte-identical between copies: %u ; flagged inconsistent A %u B %u both %u\n",
		       same, bad_a, bad_b, bad_both);
	} else {
		char *copy = strdup(spec);
		char *tok;
		if (!copy) { close(fd); return 1; }
		for (tok = strtok(copy, ", "); tok; tok = strtok(NULL, ", ")) {
			char *dash = strchr(tok, '-');
			long lo = strtol(tok, NULL, 0);
			long hi = (dash && dash != tok) ? strtol(dash + 1, NULL, 0) : lo;
			long s;
			for (s = lo; s <= hi && s < (long)seg_main; s++) {
				uint32_t kk = (uint32_t)s / (uint32_t)SIT_EPB2;
				uint32_t jj = (uint32_t)s % (uint32_t)SIT_EPB2;
				int c;
				if (pread(fd, a, BLK, (off_t)(sit_blkaddr + kk) * BLK) != BLK) { perror("read SIT A"); free(copy); close(fd); return 1; }
				if (pread(fd, b, BLK, (off_t)(sit_blkaddr + kk + sit_blocks) * BLK) != BLK) { perror("read SIT B"); free(copy); close(fd); return 1; }
				printf("seg %ld  block A %u +%u (inconsistent %d)  block B %u +%u (inconsistent %d)\n",
				       s, sit_blkaddr + kk, jj * (uint32_t)SIT_ESIZE, sit_block_bad(a),
				       sit_blkaddr + kk + sit_blocks, jj * (uint32_t)SIT_ESIZE, sit_block_bad(b));
				for (c = 0; c < 2; c++) {
					const unsigned char *e = (c ? b : a) + jj * SIT_ESIZE;
					uint32_t raw = (uint32_t)(e[0] | (e[1] << 8));
					uint32_t vb = raw & SIT_VBLOCKS_MASK;
					uint32_t t = raw >> SIT_VBLOCKS_SHIFT;
					unsigned pc = popcount_bytes(e + 2, SIT_VBLOCK_MAP_SIZE);
					printf("  %s raw=0x%04x vblocks=%-4u type=%-2u %-10s popcount=%-4u %s\n",
					       c ? "B" : "A", raw, vb, t, seg_type_name(t), pc,
					       vb == pc ? "AGREE" : "MISMATCH");
				}
			}
		}
		free(copy);
	}
	close(fd);
	return 0;
}

/* --- offline diagnostics (-T, -K, -I) and machine-readable output (-j) --- *
 * -T  type consistency: every NAT block address is a NODE block, so any that
 *     points into a segment the SIT types as DATA is a mis-typed segment.  That
 *     is exactly the condition that makes the checkpoint's valid_node_count and
 *     the SIT's NODE bucket diverge at mount time; -T predicts it offline.
 * -K  pack geometry: replays the kernel's own addressing,
 *     sum_blk_addr(base,type) = __start_cp_addr + cp_pack_total_block_count
 *                               - (base + 1) + type
 *     (segment.h:972), data types with base = NR_CURSEG_PERSIST_TYPE = 6,
 *     node types with base = NR_CURSEG_NODE_TYPE = 3 and type - CURSEG_HOT_NODE
 *     (segment.c:4359-4373), and says whether every summary block the kernel
 *     will read lands inside the pack.  __exist_node_summaries() is
 *     CP_UMOUNT_FLAG || CP_FASTBOOT_FLAG (f2fs.h:2494).
 * -I  invariant report: geometry, entry sizes, bitmap byte sizes against the
 *     segments they must cover, checksum offset, SSA coverage.
 * -j  JSON lines instead of prose, for -n plans and for the read-back flags of
 *     every verified write.
 * ------------------------------------------------------------------------- */

#ifndef CP_COMPACT_SUM_FLAG
#define CP_COMPACT_SUM_FLAG 0x00000004
#endif
#ifndef CP_ERROR_FLAG
#define CP_ERROR_FLAG 0x00000008
#endif
#ifndef CP_FSCK_FLAG
#define CP_FSCK_FLAG 0x00000010
#endif
#ifndef CP_FASTBOOT_FLAG
#define CP_FASTBOOT_FLAG 0x00000020
#endif
#ifndef CP_CRC_RECOVERY_FLAG
#define CP_CRC_RECOVERY_FLAG 0x00000040
#endif
#ifndef CP_NOCRC_RECOVERY_FLAG
#define CP_NOCRC_RECOVERY_FLAG 0x00000200
#endif
#ifndef CP_QUOTA_NEED_FSCK_FLAG
#define CP_QUOTA_NEED_FSCK_FLAG 0x00000800
#endif
#ifndef CP_TRIMMED_FLAG
#define CP_TRIMMED_FLAG 0x00004000
#endif

#define RESCUE_NR_CURSEG_DATA_TYPE   3
#define RESCUE_NR_CURSEG_NODE_TYPE   3
#define RESCUE_NR_CURSEG_PERSIST_TYPE 6
#define RESCUE_CURSEG_HOT_NODE       3

static int g_json;

static void plan_write(const char *what, uint32_t blk, const unsigned char *buf)
{
	uint32_t crc = crc32_f2fs(F2FS_SUPER_MAGIC, buf, BLK);
	if (g_json)
		printf("{\"op\":\"write\",\"what\":\"%s\",\"blk\":%u,\"len\":%u,\"crc32\":%u}\n",
		       what, blk, (unsigned)BLK, crc);
	else
		printf("  PLAN %s: would write blk %u (crc32 0x%08x)\n", what, blk, crc);
}

static void plan_note(const char *what, uint64_t a, uint64_t b, uint64_t c)
{
	if (g_json)
		printf("{\"op\":\"note\",\"what\":\"%s\",\"a\":%llu,\"b\":%llu,\"c\":%llu}\n",
		       what, (unsigned long long)a, (unsigned long long)b, (unsigned long long)c);
	else
		printf("  PLAN %s: %llu / %llu / %llu\n", what,
		       (unsigned long long)a, (unsigned long long)b, (unsigned long long)c);
}

static void cp_flags_line(const char *tag, uint32_t fl)
{
	char b[224];
	b[0] = 0;
	if (fl & CP_UMOUNT_FLAG) strcat(b, "CP_UMOUNT ");
	if (fl & CP_ORPHAN_PRESENT_FLAG) strcat(b, "CP_ORPHAN_PRESENT ");
	if (fl & CP_COMPACT_SUM_FLAG) strcat(b, "CP_COMPACT_SUM ");
	if (fl & CP_ERROR_FLAG) strcat(b, "CP_ERROR ");
	if (fl & CP_FSCK_FLAG) strcat(b, "CP_FSCK ");
	if (fl & CP_FASTBOOT_FLAG) strcat(b, "CP_FASTBOOT ");
	if (fl & CP_CRC_RECOVERY_FLAG) strcat(b, "CP_CRC_RECOVERY ");
	if (fl & CP_NOCRC_RECOVERY_FLAG) strcat(b, "CP_NOCRC_RECOVERY ");
	if (fl & CP_QUOTA_NEED_FSCK_FLAG) strcat(b, "CP_QUOTA_NEED_FSCK ");
	if (fl & CP_TRIMMED_FLAG) strcat(b, "CP_TRIMMED ");
	if (g_json)
		printf("{\"op\":\"flags\",\"tag\":\"%s\",\"flags\":%u,\"names\":\"%s\"}\n", tag, fl, b);
	else
		printf("  %s ckpt_flags=0x%08x [%s]\n", tag, fl, b[0] ? b : "-");
}

struct sitmem {
	unsigned char *buf;
	uint32_t sit_blkaddr, sit_blocks, seg_main, main_blk, bps, block_count;
	int ambiguous;
};

static int sitmem_load(int fd, struct sitmem *m)
{
	unsigned char sbraw[BLK];
	struct f2fs_super_block *sb;
	uint32_t k;
	memset(m, 0, sizeof(*m));
	if (pread(fd, sbraw, BLK, 0) != BLK) return -1;
	sb = (struct f2fs_super_block *)(sbraw + F2FS_SUPER_OFFSET);
	if (le32_to_cpu(sb->magic) != F2FS_SUPER_MAGIC) return -1;
	m->sit_blkaddr = le32_to_cpu(sb->sit_blkaddr);
	m->sit_blocks = ((uint32_t)le32_to_cpu(sb->segment_count_sit) >> 1)
			<< le32_to_cpu(sb->log_blocks_per_seg);
	m->seg_main = le32_to_cpu(sb->segment_count_main);
	m->main_blk = le32_to_cpu(sb->main_blkaddr);
	m->bps = 1u << le32_to_cpu(sb->log_blocks_per_seg);
	m->block_count = (uint32_t)le64_to_cpu(sb->block_count);
	m->buf = malloc((size_t)m->sit_blocks * BLK);
	if (!m->buf) return -1;
	for (k = 0; k < m->sit_blocks; k++) {
		unsigned char a[BLK], b[BLK];
		int ba, bb;
		if (pread(fd, a, BLK, (off_t)(m->sit_blkaddr + k) * BLK) != BLK) return -1;
		if (pread(fd, b, BLK, (off_t)(m->sit_blkaddr + k + m->sit_blocks) * BLK) != BLK) return -1;
		ba = sit_block_bad(a);
		bb = sit_block_bad(b);
		if (ba && bb) m->ambiguous++;
		memcpy(m->buf + (size_t)k * BLK, (bb < ba) ? b : a, BLK);
	}
	return 0;
}

static void sitmem_type(const struct sitmem *m, uint32_t segno, uint32_t *type, uint32_t *vb)
{
	const unsigned char *e;
	uint32_t raw;
	if (segno >= m->seg_main) { *type = 0xff; *vb = 0; return; }
	e = m->buf + (size_t)(segno / SIT_EPB2) * BLK + (size_t)(segno % SIT_EPB2) * SIT_ESIZE;
	raw = (uint32_t)(e[0] | (e[1] << 8));
	*vb = raw & SIT_VBLOCKS_MASK;
	*type = raw >> SIT_VBLOCKS_SHIFT;
}

static int do_type_check(const char *dev)
{
	int fd = open(dev, O_RDONLY);
	unsigned char sbraw[BLK];
	struct f2fs_super_block *sb;
	struct sitmem m;
	uint32_t nat_blkaddr, log_bps, bps, seg_nat, n_nat, k, i, best = 0;
	uint64_t entries = 0, zero = 0, malformed = 0, outside = 0, in_node = 0, in_data = 0;
	uint32_t *per_seg;
	int rc = 0;

	if (fd < 0) { perror(dev); return 1; }
	if (pread(fd, sbraw, BLK, 0) != BLK) { perror("read superblock"); close(fd); return 1; }
	sb = (struct f2fs_super_block *)(sbraw + F2FS_SUPER_OFFSET);
	if (le32_to_cpu(sb->magic) != F2FS_SUPER_MAGIC) { fprintf(stderr, "not f2fs\n"); close(fd); return 1; }
	log_bps = le32_to_cpu(sb->log_blocks_per_seg);
	bps = 1u << log_bps;
	nat_blkaddr = le32_to_cpu(sb->nat_blkaddr);
	seg_nat = le32_to_cpu(sb->segment_count_nat);
	n_nat = (seg_nat >> 1) << log_bps;
	if (sitmem_load(fd, &m) != 0) { fprintf(stderr, "  !! cannot load the SIT\n"); close(fd); return 1; }
	per_seg = calloc(m.seg_main ? m.seg_main : 1, sizeof(uint32_t));
	if (!per_seg) { free(m.buf); close(fd); return 1; }

	printf("type consistency (-T) on %s\n", dev);
	printf("  NAT blk %u, %u blocks per copy, %u entries per block -> %llu node ids\n",
	       nat_blkaddr, n_nat, NAT_EPB2, (unsigned long long)n_nat * NAT_EPB2);
	printf("  SIT %u blocks per copy, main area %u segments\n", m.sit_blocks, m.seg_main);

	for (k = 0; k < n_nat; k++) {
		unsigned char a[BLK], b[BLK];
		uint32_t ba_blk = nat_blkaddr + ((k >> log_bps) << log_bps << 1) + (k & (bps - 1));
		uint32_t bb_blk = ba_blk + bps, src, j;
		int ba, bb;
		if (pread(fd, a, BLK, (off_t)ba_blk * BLK) != BLK) { perror("read NAT A"); rc = 1; goto out; }
		if (pread(fd, b, BLK, (off_t)bb_blk * BLK) != BLK) { perror("read NAT B"); rc = 1; goto out; }
		ba = nat_block_bad(a, m.main_blk, m.block_count);
		bb = nat_block_bad(b, m.main_blk, m.block_count);
		src = (bb < ba) ? 1u : 0u;
		for (j = 0; j < NAT_EPB2; j++) {
			const unsigned char *e = (src ? b : a) + j * 9;
			uint32_t ino = rd32p(e + 1), addr = rd32p(e + 5);
			uint32_t type, vb, segno;
			entries++;
			if (addr == 0) { zero++; continue; }
			if (ino == 0) { malformed++; continue; }
			if (addr < m.main_blk || addr >= m.block_count) { outside++; continue; }
			segno = (addr - m.main_blk) / bps;
			sitmem_type(&m, segno, &type, &vb);
			if (type >= 3 && type <= 5) in_node++;
			else { in_data++; if (segno < m.seg_main) per_seg[segno]++; }
		}
	}
	printf("  entries scanned %llu: zero-address %llu, malformed %llu, outside-main %llu\n",
	       (unsigned long long)entries, (unsigned long long)zero,
	       (unsigned long long)malformed, (unsigned long long)outside);
	printf("  node blocks in NODE-typed segments: %llu ; in DATA/other-typed: %llu\n",
	       (unsigned long long)in_node, (unsigned long long)in_data);
	printf("  SIT blocks where neither copy was clean: %d\n", m.ambiguous);
	for (i = 0; i < m.seg_main; i++) if (per_seg[i] > best) best = per_seg[i];
	if (in_data) {
		uint32_t shown = 0, threshold = best / 4 + 1;
		printf("  worst affected segments (node blocks inside a non-NODE segment):\n");
		for (i = 0; i < m.seg_main && shown < 12; i++) {
			uint32_t type, vb;
			if (per_seg[i] < threshold) continue;
			sitmem_type(&m, i, &type, &vb);
			printf("    seg %-8u type=%-3u %-11s vblocks=%-4u node blocks here=%u\n",
			       i, type, seg_type_name(type), vb, per_seg[i]);
			shown++;
		}
		printf("  PREDICTION: freeing these node blocks moves the checkpoint's node count\n"
		       "  without moving the SIT's NODE bucket by the same amount, so the mount-time\n"
		       "  check 'SIT node vs checkpoint node' can fail exactly as it did here.\n");
	} else {
		printf("  consistent: every referenced node block lives in a NODE-typed segment.\n");
	}
out:
	free(per_seg);
	free(m.buf);
	close(fd);
	return rc;
}

static int do_pack_check(const char *dev)
{
	int fd = open(dev, O_RDONLY);
	unsigned char sbraw[BLK];
	struct f2fs_super_block *sb;
	uint32_t cp_blkaddr, bps, log_bps, i, t;
	int fails = 0;

	if (fd < 0) { perror(dev); return 1; }
	if (pread(fd, sbraw, BLK, 0) != BLK) { perror("read superblock"); close(fd); return 1; }
	sb = (struct f2fs_super_block *)(sbraw + F2FS_SUPER_OFFSET);
	if (le32_to_cpu(sb->magic) != F2FS_SUPER_MAGIC) { fprintf(stderr, "not f2fs\n"); close(fd); return 1; }
	cp_blkaddr = le32_to_cpu(sb->cp_blkaddr);
	log_bps = le32_to_cpu(sb->log_blocks_per_seg);
	bps = 1u << log_bps;

	printf("checkpoint pack geometry (-K) on %s\n", dev);
	printf("  kernel rule: sum_blk_addr(base,type) = cp_start + total - (base + 1) + type\n");
	printf("    data types base=%d, node types base=%d with type-%d (segment.c:4359-4373)\n",
	       RESCUE_NR_CURSEG_PERSIST_TYPE, RESCUE_NR_CURSEG_NODE_TYPE, RESCUE_CURSEG_HOT_NODE);
	printf("    node summaries exist only when CP_UMOUNT or CP_FASTBOOT is set (f2fs.h:2494)\n");

	for (i = 0; i < 2; i++) {
		struct cphdr p1, p2;
		uint32_t base = cp_blkaddr + i * bps, fl = 0, total = 0, ss = 0, p2blk;
		int compact = 0;
		int have1 = (read_cphdr(fd, base, &p1) == 0 && p1.valid);
		int have2;
		p2blk = base + (have1 && p1.total >= 2 ? p1.total - 1 : bps);
		have2 = (read_cphdr(fd, p2blk, &p2) == 0 && p2.valid);
		printf("  pack %d at blk %u: page1 %s, page2 @%u %s\n", i + 1, base,
		       have1 ? "CRC-OK" : "invalid", p2blk, have2 ? "CRC-OK" : "invalid");
		if (!have1 && !have2) { printf("    no valid page: geometry unknown\n"); fails++; continue; }
		{
			const unsigned char *pg = have1 ? p1.raw : p2.raw;
			total = have1 ? p1.total : p2.total;
			fl = rd32p(pg + 132);
			ss = rd32p(pg + 140);
		}
		printf("    total=%u cp_pack_start_sum=%u (start_sum_block = blk %u)\n", total, ss, base + ss);
		cp_flags_line("   ", fl);
		compact = (fl & CP_COMPACT_SUM_FLAG) ? 1 : 0;
		if (compact)
			printf("    CP_COMPACT_SUM is set: data summaries come from the compact area\n"
			       "    at blk %u; only the NODE summary slots are addressed by sum_blk_addr\n",
			       base + ss);
		if (!(fl & (CP_UMOUNT_FLAG | CP_FASTBOOT_FLAG))) {
			printf("    no node summaries expected (neither CP_UMOUNT nor CP_FASTBOOT);\n"
			       "    the kernel reads summaries from the SSA via GET_SUM_BLOCK\n");
			continue;
		}
		printf("    because a clean pack is declared, the kernel will read:\n");
		for (t = 0; t < 6; t++) {
			uint32_t blk, lo, hi;
			int inside;
			if (compact && t < RESCUE_NR_CURSEG_DATA_TYPE) {
				printf("      type %u %-11s summary: from the compact area\n", t, seg_type_name(t));
				continue;
			}
			if (t < RESCUE_NR_CURSEG_DATA_TYPE)
				blk = base + total - (RESCUE_NR_CURSEG_PERSIST_TYPE + 1) + t;
			else
				blk = base + total - (RESCUE_NR_CURSEG_NODE_TYPE + 1)
				      + (t - RESCUE_CURSEG_HOT_NODE);
			lo = base + 1;
			hi = base + total;              /* exclusive: page 2 lives at base+total-1 */
			inside = (blk >= lo && blk < hi);
			printf("      type %u %-11s summary blk %u %s\n", t, seg_type_name(t), blk,
			       inside ? "inside" : "OUTSIDE THE PACK");
			if (!inside) fails++;
		}
		if (!compact && total < RESCUE_NR_CURSEG_PERSIST_TYPE + 2) {
			printf("    total=%u is too small: a clean pack needs at least %d blocks so the\n"
			       "    data summary slots stay inside it (page1 + payload + 6 summaries)\n",
			       total, RESCUE_NR_CURSEG_PERSIST_TYPE + 2);
			fails++;
		}
	}
	close(fd);
	printf("  verdict: %s\n", fails ? "FAIL (a mount would read summaries from outside the pack)"
				      : "OK (every summary block the kernel reads is inside its pack)");
	return fails ? 2 : 0;
}

static int do_invariants(const char *dev)
{
	int fd = open(dev, O_RDONLY);
	unsigned char sbraw[BLK];
	struct f2fs_super_block *sb;
	uint32_t log_bps, bps, seg_main, seg_sit, seg_nat, seg_ssa, seg_ckpt;
	uint32_t sit_blkaddr, nat_blkaddr, ssa_blkaddr, main_blkaddr, cp_blkaddr;
	uint32_t sit_blocks, n_nat, nat_blocks_avail, ssa_blocks, main_blocks;
	uint64_t block_count;
	int fails = 0;

	if (fd < 0) { perror(dev); return 1; }
	if (pread(fd, sbraw, BLK, 0) != BLK) { perror("read superblock"); close(fd); return 1; }
	sb = (struct f2fs_super_block *)(sbraw + F2FS_SUPER_OFFSET);
	if (le32_to_cpu(sb->magic) != F2FS_SUPER_MAGIC) { fprintf(stderr, "not f2fs\n"); close(fd); return 1; }
	log_bps = le32_to_cpu(sb->log_blocks_per_seg);
	bps = 1u << log_bps;
	block_count = le64_to_cpu(sb->block_count);
	seg_main = le32_to_cpu(sb->segment_count_main);
	seg_sit = le32_to_cpu(sb->segment_count_sit);
	seg_nat = le32_to_cpu(sb->segment_count_nat);
	seg_ssa = le32_to_cpu(sb->segment_count_ssa);
	seg_ckpt = le32_to_cpu(sb->segment_count_ckpt);
	cp_blkaddr = le32_to_cpu(sb->cp_blkaddr);
	sit_blkaddr = le32_to_cpu(sb->sit_blkaddr);
	nat_blkaddr = le32_to_cpu(sb->nat_blkaddr);
	ssa_blkaddr = le32_to_cpu(sb->ssa_blkaddr);
	main_blkaddr = le32_to_cpu(sb->main_blkaddr);
	sit_blocks = (seg_sit >> 1) << log_bps;
	nat_blocks_avail = (seg_nat >> 1) << log_bps;
	n_nat = nat_blocks_avail;
	ssa_blocks = (uint64_t)seg_ssa << log_bps;
	main_blocks = (uint64_t)seg_main << log_bps;

	printf("geometry invariants (-I) on %s\n", dev);
	printf("  block_count %llu, block size %d, blocks/segment %u\n",
	       (unsigned long long)block_count, BLK, bps);
	printf("  segments: ckpt %u sit %u nat %u ssa %u main %u\n", seg_ckpt, seg_sit, seg_nat, seg_ssa, seg_main);
	printf("  layout: cp %u sit %u nat %u ssa %u main %u\n", cp_blkaddr, sit_blkaddr, nat_blkaddr,
	       ssa_blkaddr, main_blkaddr);

	printf("  [%s] SIT entry geometry: %d bytes x %d per block = %d of %d (tail %d)\n",
	       SIT_EPB2 * SIT_ESIZE <= BLK ? "ok" : "FAIL", SIT_ESIZE, SIT_EPB2,
	       SIT_EPB2 * SIT_ESIZE, BLK, BLK - SIT_EPB2 * SIT_ESIZE);
	if (SIT_EPB2 * SIT_ESIZE > BLK) fails++;
	printf("  [%s] NAT entry geometry: 9 bytes x %d per block = %d of %d (tail %d)\n",
	       NAT_EPB2 * 9 <= BLK ? "ok" : "FAIL", NAT_EPB2, NAT_EPB2 * 9, BLK, BLK - NAT_EPB2 * 9);
	if (NAT_EPB2 * 9 > BLK) fails++;
	printf("  [%s] SIT blocks per copy %u hold %u segments, main area needs %u\n",
	       sit_blocks * (uint32_t)SIT_EPB2 >= seg_main ? "ok" : "FAIL",
	       sit_blocks, sit_blocks * (uint32_t)SIT_EPB2, seg_main);
	if (sit_blocks * (uint32_t)SIT_EPB2 < seg_main) fails++;
	printf("  [%s] NAT blocks per copy %u hold %llu node ids\n",
	       n_nat ? "ok" : "FAIL", n_nat, (unsigned long long)n_nat * NAT_EPB2);
	if (!n_nat) fails++;
	/* one summary BLOCK per main SEGMENT, so compare blocks against segments */
	printf("  [%s] SSA blocks %llu cover %u main segments (one summary per segment)\n",
	       ssa_blocks >= seg_main ? "ok" : "FAIL",
	       (unsigned long long)ssa_blocks, seg_main);
	if (ssa_blocks < seg_main) fails++;
	printf("  [%s] main area %u..%llu fits inside block_count\n",
	       (uint64_t)main_blkaddr + main_blocks <= block_count ? "ok" : "FAIL",
	       main_blkaddr, (unsigned long long)main_blkaddr + main_blocks);
	if ((uint64_t)main_blkaddr + main_blocks > block_count) fails++;
	{
		uint32_t i, sit_bytes_want = (sit_blocks + 7) / 8, nat_bytes_want = (n_nat + 7) / 8;
		for (i = 0; i < 2; i++) {
			struct cphdr p1;
			uint32_t base = cp_blkaddr + i * bps;
			uint32_t sb_, nb_, cso;
			if (read_cphdr(fd, base, &p1) != 0 || !p1.valid) {
				printf("  [--] pack %d: no CRC-valid page 1 to check bitmap sizes against\n", i + 1);
				continue;
			}
			sb_ = rd32p(p1.raw + 156);
			nb_ = rd32p(p1.raw + 160);
			cso = p1.cso;
			printf("  [%s] pack %d sit_ver_bitmap_bytesize %u (want %u), nat_ver_bitmap_bytesize %u (want %u)\n",
			       (sb_ == sit_bytes_want && nb_ == nat_bytes_want) ? "ok" : "FAIL",
			       i + 1, sb_, sit_bytes_want, nb_, nat_bytes_want);
			if (sb_ != sit_bytes_want || nb_ != nat_bytes_want) fails++;
			printf("  [%s] pack %d checksum_offset %u (in %u..%d, <= %d)\n",
			       (cso >= CP_MIN_CHKSUM_OFFSET && cso <= RESCUE_CP_CHKSUM_OFFSET && cso <= (uint32_t)(BLK - 4)) ? "ok" : "FAIL",
			       i + 1, cso, (unsigned)CP_MIN_CHKSUM_OFFSET, RESCUE_CP_CHKSUM_OFFSET, BLK - 4);
			if (!(cso >= CP_MIN_CHKSUM_OFFSET && cso <= RESCUE_CP_CHKSUM_OFFSET && cso <= (uint32_t)(BLK - 4))) fails++;
		}
	}
	close(fd);
	printf("  verdict: %s\n", fails ? "FAIL" : "all invariants hold");
	return fails ? 2 : 0;
}

static void usage(void)
{
	fprintf(stderr,
		"Usage: f2fsrescue [options] <device>\n"
		"  -l            list both packs: page1/page2 CRC, versions, pair status, candidates\n"
		"  -D            dump superblock, checkpoint copies and derived geometry (read-only)\n"
		"  -c            repair same-generation checkpoint damage (no-op if both packs are complete)\n"
		"  -r <block>    roll back: synthesize the pack from the checkpoint header at <block>\n"
		"                (same guarded write path as -S; refuses an invalid block)\n"
		"                (abandons newer state; reported explicitly, never done implicitly)\n"
		"  -s            repair SIT/allocation damage conservatively (never frees a block)\n"
		"  -S            synthesize a checkpoint pair when none is valid\n"
		"  -A            repair the allocation head (curseg) without touching anything else\n"
		"  -M            with -A: also make the synthesized pack a CLEAN-UNMOUNT pack --\n"
		"                CP_UMOUNT_FLAG set, CP_ORPHAN_PRESENT_FLAG cleared, CP-payload\n"
		"                orphan entries zeroed, and the node-summary blocks a CP_UMOUNT\n"
		"                pack carries (so the kernel summary addressing stays inside the\n"
		"                pack).  CP_FSCK_FLAG and the SIT-derived counters are left\n"
		"                exactly as -A produces them\n"
		"  -u <journal>  replay a .blocks.bak journal in reverse\n"
		"  -C <claims>   union a claims bitmap (from fsverdict --claims) into the SIT;\n"
		"                REQUIRES -s: the union runs inside the SIT pass, so -C alone is\n"
		"                accepted and silently ignored\n"
		"  -n            dry run: print the writes that would be made (per block), and make none\n"
		"  -j            machine-readable: JSON lines for -n plans and for the read-back flags\n"		"                of every verified write\n"
		"  -T            type consistency (read-only): every NAT block address is a node block,\n"
		"                so report any that point into a segment the SIT types as DATA -- the\n"
		"                condition that makes the checkpoint node count and the SIT NODE bucket\n"
		"                diverge at mount time\n"
		"  -K            pack geometry (read-only): replay the kernel sum_blk_addr() rule and say\n"
		"                whether every summary block it will read is inside the pack\n"
		"  -I            invariant report (read-only): geometry, entry sizes, bitmap byte sizes,\n"
		"                checksum offset, SSA coverage\n"
		"  -g <seg|all>  decode SIT entries (read-only): 'all' prints the geometry, both\n"
		"                copies' totals and the vblocks-vs-valid_map invariant; a list/RANGE\n"
		"                such as 75954,82231,100-110 prints both copies per segment\n"
		"  -y            confirm writing to a block device (refused without it)\n"
		"  -h            help\n"
		"  <id>...       checkpoint block ids to consider (for a header reachable but corrupt\n"
		"                another way); with none given the automatic scan decides\n"
		"Without -c/-r the tool only reads. Every write is preceded by a verified CP-area\n"
		"backup (.cp.bak) and followed by a read-back that decides success.\n");
}

int main(int argc, char **argv)
{
	int opt_list = 0, opt_dump = 0, opt_fix = 0, opt_roll = 0, opt_dry = 0, opt_yes = 0, opt_sit = 0, opt_synth = 0, opt_curseg = 0, opt_markclean = 0, ch, i;
	const char *undo_path = NULL, *claims_path = NULL, *sit_spec = NULL;
	int opt_type = 0, opt_pack = 0, opt_inv = 0;
	long roll_blk = -1;
	const char *dev;
	int fd;
	unsigned char sbraw[BLK];
	uint32_t cp_blkaddr, log_bps, bps, seg_ckpt;
	uint32_t base[2], tot[2];
	struct cphdr p1[2], p2[2];
	int have1[2] = {0,0}, have2[2] = {0,0}, complete[2] = {0,0};
	int nwrite = 0, k, nfail = 0, backed_up = 0, bkmade = 0;

	while ((ch = getopt(argc, argv, "lDcr:g:jTKInyhsu:C:SAM")) != -1) {
		switch (ch) {
		case 'l': opt_list = 1; break;
		case 'D': opt_dump = 1; break;
		case 'g': sit_spec = optarg; break;
		case 'j': g_json = 1; break;
		case 'T': opt_type = 1; break;
		case 'K': opt_pack = 1; break;
		case 'I': opt_inv = 1; break;
		case 'c': opt_fix = 1; break;
		case 'r': opt_roll = 1; opt_synth = 1; roll_blk = strtol(optarg, NULL, 0); break;
		case 'n': opt_dry = 1; break;
		case 's': opt_sit = 1; break;
		case 'S': opt_synth = 1; break;
		case 'A': opt_curseg = 1; opt_synth = 1; break;
		case 'M': opt_markclean = 1; break;
		case 'u': undo_path = optarg; break;
		case 'C': claims_path = optarg; break;
		case 'y': opt_yes = 1; break;
		case 'h': usage(); return 0;
		default: usage(); return 1;
		}
	}
	if (sit_spec || opt_type || opt_pack || opt_inv) {
		if (optind >= argc) { usage(); return 1; }
		if (sit_spec) return do_sit_seg(argv[optind], sit_spec);
		if (opt_type) return do_type_check(argv[optind]);
		if (opt_pack) return do_pack_check(argv[optind]);
		return do_invariants(argv[optind]);
	}
	if (optind >= argc) { usage(); return 1; }
	dev = argv[optind];
	/* Optional checkpoint block ids.  Without them the automatic scan decides, so
	 * the default behaviour of every mode is unchanged. */
	if (roll_blk >= 0) g_ids[g_nids++] = (uint32_t)roll_blk;
	for (i = optind + 1; i < argc && g_nids < 64; i++) {
		char *endp = NULL;
		unsigned long v = strtoul(argv[i], &endp, 0);
		if (!endp || *endp) { fprintf(stderr, "f2fsrescue: not a checkpoint id: %s\n", argv[i]); return 1; }
		g_ids[g_nids++] = (uint32_t)v;
	}
	if (g_nids)
		fprintf(stderr, "f2fsrescue: %d checkpoint id(s) given; synthesis will choose among "
			"them only (valid wins, then later wins)\n", g_nids);
	if (!opt_dump && !opt_fix && !opt_roll && !opt_sit && !opt_synth && !undo_path)
		opt_list = 1;
	/* -M only has meaning on a pack this tool synthesizes from the SIT, so it is bound
	 * to -A rather than silently ignored.  Binding it also guarantees the "-S partial
	 * template" branch (which replaces the whole ckpt_flags word) can never run
	 * underneath it, so CP_FSCK_FLAG is provably left as found. */
	if (opt_markclean && !opt_curseg) {
		fprintf(stderr, "f2fsrescue: -M marks the checkpoint -A synthesizes; combine it with -A\n"
				"            (e.g. f2fsrescue -A -M -y <device>)\n");
		return 1;
	}

	if (opt_fix || opt_roll || opt_sit || opt_synth) {
		struct stat st;
		if (stat(dev, &st) == 0 && S_ISBLK(st.st_mode) && !opt_yes) {
			fprintf(stderr, "f2fsrescue: %s is a block device; re-run with -y to confirm\n", dev);
			return 1;
		}
	}

	fd = open(dev, O_RDONLY);
	if (fd < 0) { perror("open"); return 1; }
	if (undo_path) {
		close(fd);
		return do_undo(dev, undo_path);
	}
	if (opt_dump) {
		int rc4 = do_dump(dev, fd);
		close(fd);
		return rc4;
	}
	if (opt_synth) {
		int rc2 = do_synth(dev, fd, opt_dry, opt_curseg, opt_markclean);
		close(fd);
		return rc2 == 0 ? 0 : 1;
	}
	if (opt_sit) {
		int rc = do_fix_sit(dev, fd, opt_dry, claims_path);
		close(fd);
		return rc == 0 ? 0 : 1;
	}
	if (pread(fd, sbraw, BLK, F2FS_SUPER_OFFSET) != BLK) {
		fprintf(stderr, "f2fsrescue: cannot read superblock\n"); return 1;
	}
	if (le32p(sbraw) != F2FS_SUPER_MAGIC) {
		fprintf(stderr, "f2fsrescue: not f2fs (magic 0x%x)\n", le32p(sbraw)); return 1;
	}
	cp_blkaddr = le32p(sbraw + 76);
	log_bps = le32p(sbraw + 20);
	bps = 1u << log_bps;
	seg_ckpt = le32p(sbraw + 52);

	printf("f2fsrescue: %s\n", dev);
	printf("  block_count=%llu cp_blkaddr=%u blocks_per_seg=%u segment_count_ckpt=%u\n",
	       (unsigned long long)le64p(sbraw + 36), cp_blkaddr, bps, seg_ckpt);

	for (i = 0; i < 2; i++) {
		int last = -1, scanned = 0;
		base[i] = cp_blkaddr + i * bps;
		have1[i] = (read_cphdr(fd, base[i], &p1[i]) == 0 && p1[i].valid);
		/*
		 * Only page1's own total may locate page2.  When page1 is invalid its
		 * fields are garbage, so the page2 slot is found by looking for a valid
		 * header that sits exactly at its own total-1 offset (page2 shape).
		 */
		if (have1[i] && p1[i].total >= 2 && p1[i].total <= bps) {
			tot[i] = p1[i].total;
			last = (int)(base[i] + tot[i] - 1);
		} else {
			int b2;
			for (b2 = 1; b2 < (int)bps; b2++) {
				struct cphdr t;
				uint32_t cand = base[i] + b2;
				if (read_cphdr(fd, cand, &t) == 0 && t.valid &&
				    t.total >= 2 && t.total <= bps &&
				    cand == base[i] + t.total - 1) {
					last = (int)cand;
					tot[i] = t.total;
					p2[i] = t;
					scanned = 1;
					break;
				}
			}
		}
		if (scanned)
			have2[i] = 1;
		else if (last >= 0)
			have2[i] = (read_cphdr(fd, last, &p2[i]) == 0 && p2[i].valid);
		complete[i] = have1[i] && have2[i] && p1[i].ver == p2[i].ver;

		printf("  pack %d @ blk %u: page1 ver=%s crc=%s | page2 @ blk %d ver=%s crc=%s | total=%u\n",
		       i + 1, base[i],
		       have1[i] ? "valid" : "INVALID",
		       have1[i] ? "OK" : "BAD",
		       last,
		       have2[i] ? "valid" : "INVALID",
		       have2[i] ? "OK" : "BAD",
		       tot[i]);
		if (complete[i])
			printf("          -> PAIR COMPLETE (ver %llu)\n", (unsigned long long)p1[i].ver);
		else if (have1[i] && !have2[i])
			printf("          -> page1 valid, page2 missing/corrupt: TORN CHECKPOINT WRITE\n");
		else if (!have1[i] && have2[i])
			printf("          -> page1 corrupt, page2 valid: header lost from the first slot\n");
		else if (have1[i] && have2[i] && p1[i].ver != p2[i].ver)
			printf("          -> both copies valid but versions differ (%llu vs %llu): stale copy\n",
			       (unsigned long long)p1[i].ver, (unsigned long long)p2[i].ver);
		else
			printf("          -> no usable copy in this pack\n");
	}

	/* ---- safe, same-generation repairs ---- */
	if (opt_fix) {
		int fdw = open(dev, O_RDWR);
		if (fdw < 0) {
			fprintf(stderr, "f2fsrescue: cannot open %s for writing: %s\n", dev, strerror(errno));
			close(fd); return 1;
		}
		/* The skill's <id>... names which checkpoint headers to consider.  With ids
		 * given, only the packs whose page-1 address is one of them take part in the
		 * merge; an id that is neither is a header corrupt some other way, which is
		 * -S / -r territory, not a page-to-page copy.  With no ids the automatic
		 * merge runs exactly as before. */
		if (g_nids) {
			int z;
			for (z = 0; z < g_nids; z++)
				if (g_ids[z] != base[0] && g_ids[z] != base[1])
					fprintf(stderr, "  id %u is not a pack page-1 address (%u or %u); "
						"for a header damaged another way use -S or -r\n",
						g_ids[z], base[0], base[1]);
		}
		for (i = 0; i < 2; i++) {
			uint32_t dst, src;
			const struct cphdr *hp;
			if (g_nids) {
				int want = 0, z;
				for (z = 0; z < g_nids; z++)
					if (g_ids[z] == base[i]) want = 1;
				if (!want) {
					printf("  pack %d (page 1 at blk %u) is not among the given ids; skipped\n",
					       i + 1, base[i]);
					continue;
				}
			}
			if (complete[i])
				continue;
			if (have1[i] && !have2[i]) {
				if (tot[i] < 2 || tot[i] > bps) {
					fprintf(stderr, "  pack %d: cp_pack_total_block_count=%u out of range; refusing\n",
						i + 1, tot[i]);
					continue;
				}
				hp = &p1[i]; src = base[i]; dst = base[i] + tot[i] - 1;
			} else if (!have1[i] && have2[i]) {
				hp = &p2[i]; src = base[i] + p2[i].total - 1; dst = base[i];
			} else if (have1[i] && have2[i] && p1[i].ver != p2[i].ver) {
				hp = (p1[i].ver > p2[i].ver) ? &p1[i] : &p2[i];
				src = (p1[i].ver > p2[i].ver) ? base[i] : (base[i] + p1[i].total - 1);
				dst = (p1[i].ver > p2[i].ver) ? (base[i] + p1[i].total - 1) : base[i];
			} else {
				continue;
			}
			if (dst >= cp_blkaddr + 2 * bps) {
				fprintf(stderr, "  pack %d: target blk %u outside the CP areas; refusing\n",
					i + 1, dst);
				continue;
			}
			if (opt_dry) {
				printf("  pack %d: WOULD write blk %u <- copy at blk %u (ver %llu)\n",
				       i + 1, dst, src, (unsigned long long)hp->ver);
				continue;
			}
			if (!backed_up) {
				if (backup_cp(fd, dev, cp_blkaddr, 2 * bps, &bkmade) < 0) {
					fprintf(stderr, "  !! refusing to write without a verified backup\n");
					close(fdw); close(fd); return 1;
				}
				backed_up = 1;
			}
			if (write_block_verified(fdw, dst, hp->raw, "pack repair", hp->ver) < 0) {
				nfail++;
				continue;
			}
			printf("  pack %d: wrote blk %u <- copy at blk %u (ver %llu); read back and re-validated\n",
			       i + 1, dst, src, (unsigned long long)hp->ver);
			nwrite++;
			{
				struct cphdr a, b;
				int va = (read_cphdr(fdw, base[i], &a) == 0 && a.valid);
				int vb = (read_cphdr(fdw, base[i] + tot[i] - 1, &b) == 0 && b.valid);
				complete[i] = va && vb && a.ver == b.ver;
				if (!complete[i])
					printf("  !! pack %d is still incomplete after the write\n", i + 1);
			}
		}
		close(fdw);
		if (nwrite)
			printf("\n%d checkpoint copy/copies repaired and read back OK.\n", nwrite);
		if (nfail)
			printf("%d write(s) FAILED verification: this device dropped or altered them.\n", nfail);
	}

	{
		int done = complete[0] + complete[1];
		int best = -1;
		for (i = 0; i < 2; i++)
			if (complete[i] && (best < 0 || p1[i].ver > p1[best].ver))
				best = i;
		if (done)
			printf("\n%d complete pack(s); the kernel will mount with pack %d (ver %llu).\n",
			       done, best + 1, (unsigned long long)p1[best].ver);
		else
			printf("\nNO complete checkpoint pack.\n");
	}

	/* ---- stale-remnant scan: what is left when no pack can be completed ---- */
	{
		struct { uint32_t blk; uint64_t ver; uint32_t total; } cand[MAX_CAND];
		int nc = 0;
		uint32_t span = 2 * bps, b;
		for (b = 0; b < span && nc < MAX_CAND; b++) {
			struct cphdr t;
			uint32_t blk = cp_blkaddr + b;
			if (read_cphdr(fd, blk, &t) != 0 || !t.valid)
				continue;
			if (blk == base[0] || blk == base[1])
				continue;		/* the live page1 slots */
			if ((have1[0] && blk == base[0] + tot[0] - 1) ||
			    (have1[1] && blk == base[1] + tot[1] - 1))
				continue;		/* a usable pack's own page2 */
			cand[nc].blk = blk; cand[nc].ver = t.ver; cand[nc].total = t.total;
			nc++;
		}
		if (nc) {
			int bi = 0;
			printf("\n%d other valid checkpoint header(s) in the CP areas (stale remnants of\n"
			       "earlier generations whose live slot has since been overwritten):\n", nc);
			for (k = 0; k < nc; k++) {
				if (cand[k].ver > cand[bi].ver) bi = k;
				if (k < 8)
					printf("   blk %-6u ver=%-12llu total=%-3u %s\n", cand[k].blk,
					       (unsigned long long)cand[k].ver, cand[k].total,
					       (cand[k].blk >= cp_blkaddr + (cand[k].blk >= base[1] ? bps : 0) &&
					        cand[k].blk == cp_blkaddr + (cand[k].blk >= base[1] ? bps : 0) + cand[k].total - 1)
					       ? "(page2-shaped)" : "(stray)");
			}
			if (nc > 8) printf("   ... and %d more\n", nc - 8);
			if (!opt_roll)
				printf("\nhighest-version candidate: blk %u (ver %llu).\n"
				       "Rolling back uses that header AND abandons everything newer; the pack's\n"
				       "SSA blocks may belong to a later generation. Re-run with -r %u to do it,\n"
				       "ONLY on a copy.\n", cand[bi].blk, (unsigned long long)cand[bi].ver, cand[bi].blk);
			else
				printf("\n");
		} else if (!opt_roll) {
			printf("\nNo other valid checkpoint header exists in the CP areas.\n");
			printf("Nothing safe can be written: reconstructing a checkpoint from NAT/SIT/SSA\n"
			       "is NOT implemented, and is not attempted rather than guessed.\n");
		}

		if (opt_roll) {
			struct cphdr src;
			uint32_t dstb, dstc;
			int fdw;
			if (roll_blk < 0 || read_cphdr(fd, (uint32_t)roll_blk, &src) != 0 || !src.valid) {
				fprintf(stderr, "f2fsrescue: -r %ld is not a CRC-valid checkpoint header\n", roll_blk);
				close(fd); return 1;
			}
			if (src.total < 2 || src.total > bps) {
				fprintf(stderr, "f2fsrescue: candidate total=%u out of range; refusing\n", src.total);
				close(fd); return 1;
			}
			k = ((uint32_t)roll_blk >= base[1]) ? 1 : 0;
			dstb = base[k];
			dstc = base[k] + src.total - 1;
			if (opt_dry) {
				printf("DRY RUN: WOULD roll back pack %d to ver %llu (blk %u and %u); nothing written.\n",
				       k + 1, (unsigned long long)src.ver, dstb, dstc);
				close(fd); return 0;
			}
			fdw = open(dev, O_RDWR);
			if (fdw < 0) { perror("open(O_RDWR)"); close(fd); return 1; }
			if (backup_cp(fd, dev, cp_blkaddr, 2 * bps, &bkmade) < 0) {
				fprintf(stderr, "  !! refusing to write without a verified backup\n");
				close(fdw); close(fd); return 1;
			}
			if (write_block_verified(fdw, dstb, src.raw, "rollback head", src.ver) < 0 ||
			    write_block_verified(fdw, dstc, src.raw, "rollback copy", src.ver) < 0) {
				close(fdw); close(fd); return 1;
			}
			close(fdw);
			printf("rolled back: pack %d now carries the header from blk %ld (ver %llu) at\n"
			       "blk %u and blk %u. Anything newer than ver %llu is abandoned.\n",
			       k + 1, roll_blk, (unsigned long long)src.ver, dstb, dstc,
			       (unsigned long long)src.ver);
		}
	}

	if (opt_list && !opt_fix && !opt_roll)
		printf("\n(read-only pass; nothing was written)\n");
	close(fd);
	return 0;
}
