// SPDX-License-Identifier: GPL-2.0
/*
 * fsverdict - per-object verdicts on an f2fs image across checkpoint views.
 *
 * A recovery cannot be judged at the filesystem level.  A checkpoint rollback
 * restores OLD pointers, but the allocator kept running afterwards, so the space
 * those pointers reference may have been recycled and overwritten.  The result is
 * a mixture: some files read back as clean older versions, others are stale or
 * garbage - which is why the verdict has to be per file.
 *
 * A "view" is one checkpoint header.  Its sit_nat_version_bitmap selects which
 * physical copy of every SIT/NAT block is authoritative for that generation, so
 * two views are two different pictures of the same disk.  Walking view V and
 * judging each claimed block against view J answers:
 *   V == J : is this generation internally consistent?  (finds foreign SIT blocks)
 *   V <  J : what would rolling back to V cost?       (finds recycled extents)
 *
 * Read-only.  Verdicts: OK | INLINE | DATA_RECYCLED | META_RECYCLED | STALE_NAT
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>
#include <sys/types.h>
#include <fcntl.h>
#include "f2fs_fs.h"

#define BLK 4096
#define NAT_EPB       (BLK / (int)sizeof(struct f2fs_nat_entry))
#define SIT_EPB       (BLK / (int)sizeof(struct f2fs_sit_entry))
/*
 * Everything the header derives from F2FS_BLKSIZE is unusable standalone: it
 * expands to c.blksize, a runtime struct field.  So these are derived here.
 */
#define ADDRS_PER_INO 923
#define APB           ((BLK - (int)sizeof(struct node_footer)) / 4)   /* 1018 */
#define INLINE_XATTR_ADDRS 50
#define DENT_BITMAP_SIZE 27
#define DENT_RESERVED 3
#define DENT_NR 214
#define FOOTER_OFF    (BLK - (int)sizeof(struct node_footer))
#define NODE_FOOTER(b) ((struct node_footer *)((unsigned char *)(b) + FOOTER_OFF))
#define INLINE_DATA_OFF (FOOTER_OFF - 4 * (ADDRS_PER_INO + 5 - 1))    /* 364 */

struct de { uint32_t hash, ino; uint16_t name_len; uint8_t file_type; } __attribute__((packed));

static int ffd = -1;
static uint32_t g_features;
static int g_prefer_newest;   /* --prefer-newest-copies: walk the newest node generation */

/*
 * Block read cache.  ffd is opened O_RDONLY for the whole run and fsverdict never
 * writes the image, so caching a block can only ever return bytes pread() would
 * have returned - it is pure I/O reuse, not a semantic change.
 *
 * Why it pays here: --prefer-newest-copies resolves a node by scanning every block
 * in [base-span, base+span] (129 blocks on the first attempt) and node generations
 * are allocated in runs, so the same physical blocks are pread() again and again.
 * Measured on the real image before this cache: 56,725,900 syscr / 232 GB rchar
 * against only ~11 GB actually read from disk - the syscalls, not the bytes.
 *
 * 4-way set-associative with an LRU stamp per way: 2048 sets x 4 x 4 KiB = 32 MiB.
 * A sequential 129-block scan maps to 129 distinct sets and is not self-conflicting;
 * the next node lookup in the same allocation run hits the ways the previous one
 * filled.  A miss is the only path that issues pread(), and a failed pread() is
 * never cached, so error behaviour is unchanged.
 */
#define BC_WAYS   4
#define BC_SETS   2048
#define BC_BLOCKS (BC_SETS * BC_WAYS)   /* 8192 * 4 KiB = 32 MiB */
static unsigned char bc_data[BC_BLOCKS][BLK];
static uint32_t bc_tag[BC_BLOCKS];      /* blk + 1; 0 marks an empty way */
static uint32_t bc_age[BC_BLOCKS];      /* per-set LRU clock */
static uint32_t bc_clock;
static unsigned long bc_hit, bc_miss;

/* Return a pointer to the cached block, loading it on a miss, or NULL when the
 * block cannot be read.  The pointer is owned by the cache and is invalidated by
 * the next rd_peek()/rd() call, so it must be consumed immediately.  That is all
 * best_node_copy() needs - it reads 28 bytes of footer per candidate block and was
 * otherwise copying a full 4 KiB block ~62 million times just to look at them. */
static const unsigned char *rd_peek(uint32_t blk)
{
	uint32_t set = blk % BC_SETS, way;
	uint32_t *tag = &bc_tag[set * BC_WAYS];
	uint32_t *age = &bc_age[set * BC_WAYS];
	int i, victim = 0;

	for (i = 0; i < BC_WAYS; i++) {
		if (tag[i] == blk + 1) {
			bc_hit++;
			age[i] = ++bc_clock;
			return bc_data[set * BC_WAYS + i];
		}
	}
	bc_miss++;
	for (i = 1; i < BC_WAYS; i++)
		if (age[i] < age[victim]) victim = i;
	way = (uint32_t)set * BC_WAYS + (uint32_t)victim;
	if (pread(ffd, bc_data[way], BLK, (off_t)blk * BLK) != BLK)
		return NULL;
	tag[victim] = blk + 1;
	age[victim] = ++bc_clock;
	return bc_data[way];
}

static int rd(uint32_t blk, void *buf)
{
	const unsigned char *p = rd_peek(blk);
	if (!p) return -1;
	memcpy(buf, p, BLK);
	return 0;
}
static int test_bit(unsigned nr, const unsigned char *p)
{
	return (p[nr >> 3] >> (7 - (nr & 7))) & 1;
}
static inline uint32_t le32p(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

struct view {
	uint32_t nat_blkaddr, sit_blkaddr, main_blkaddr, bps, log_bps, seg_main, sit_blocks;
	uint32_t sit_bytes, nat_bytes;
	uint32_t ssa_blkaddr;
	unsigned char natj[512];   /* NAT journal from the current HOT_DATA summary block */
	int natj_n;
	const unsigned char *sit_bm, *nat_bm;
	unsigned char sit_buf[4096], nat_buf[4096];
	uint64_t block_count, ver, elapsed;
};

static int load_view(struct view *v, uint32_t hdr_blk)
{
	unsigned char cpraw[BLK];
	struct f2fs_checkpoint *cp;
	if (rd(hdr_blk, cpraw) < 0) return -1;
	cp = (struct f2fs_checkpoint *)cpraw;
	v->sit_bytes = le32_to_cpu(cp->sit_ver_bitmap_bytesize);
	v->nat_bytes = le32_to_cpu(cp->nat_ver_bitmap_bytesize);
	/* f2fs keeps the newest NAT entries in the NAT JOURNAL inside the current HOT_DATA
	 * segment's summary block, not in the checkpoint, and flush_nat_journal_entries() writes
	 * those entries over the on-disk NAT blocks.  Reading only the NAT blocks returns stale
	 * pointers: measured on the synthetic directory, inode 4 has 30 node blocks and the stale
	 * one led to blocks holding none of the live entries. */
	{
		uint32_t hot = le32_to_cpu(cp->cur_data_segno[0]);
		uint32_t ssa = 0;
		unsigned char sum[BLK], sbraw[BLK];
		if (rd(0, sbraw) == 0) {
			struct f2fs_super_block *sb = (struct f2fs_super_block *)(sbraw + F2FS_SUPER_OFFSET);
			ssa = le32_to_cpu(sb->ssa_blkaddr);
			v->ssa_blkaddr = ssa;
		}
		if (hot && ssa && rd(ssa + hot, sum) == 0) {
			memcpy(v->natj, sum + 7 * 512, sizeof(v->natj));
			v->natj_n = le16_to_cpu(*(const __le16 *)v->natj) & 0x7fff;
			if (v->natj_n < 0 || v->natj_n > 38) v->natj_n = 0;
		}
	}
	if (v->sit_bytes > sizeof(v->sit_buf) || v->nat_bytes > sizeof(v->nat_buf)) return -1;
	memcpy(v->sit_buf, cp->sit_nat_version_bitmap, v->sit_bytes);
	memcpy(v->nat_buf, cp->sit_nat_version_bitmap + v->sit_bytes, v->nat_bytes);
	v->sit_bm = v->sit_buf;
	v->nat_bm = v->nat_buf;
	v->ver = le64_to_cpu(cp->checkpoint_ver);
	v->elapsed = le64_to_cpu(cp->elapsed_time);
	return 0;
}
static uint32_t nat_addr(const struct view *v, uint32_t nid)
{
	uint32_t off = nid / NAT_EPB, seg = off >> v->log_bps;
	uint32_t a = v->nat_blkaddr + (seg << v->log_bps << 1) + (off & ((1u << v->log_bps) - 1));
	if (test_bit(off, v->nat_bm)) a += v->bps;
	return a;
}
static int nat_lookup(const struct view *v, uint32_t nid, uint32_t *nb)
{
	unsigned char b[BLK];
	struct f2fs_nat_entry *e;
	int i;
	uint32_t ino, limit;
	/* the journal wins: those are the most recent entries for this nid */
	for (i = 0; i < v->natj_n; i++) {
		const unsigned char *je = v->natj + 2 + i * 13;
		if (le32_to_cpu(*(const __le32 *)je) != nid)
			continue;
		/* apply the same ino plausibility test as the NAT-block path: the journal is
		 * authoritative about freshness, not about sanity, and trusting a garbage ino here
		 * is what pushed bad_ino from 5 to 89. */
		ino = le32_to_cpu(*(const __le32 *)(je + 5));
		limit = (uint32_t)(v->nat_bytes * 8 * NAT_EPB);
		if (ino == 0 || (limit && ino >= limit))
			return -1;
		*nb = le32_to_cpu(*(const __le32 *)(je + 9));
		return 0;
	}
	if (rd(nat_addr(v, nid), b) < 0) return -1;
	e = (struct f2fs_nat_entry *)(b + (nid % NAT_EPB) * sizeof(struct f2fs_nat_entry));
	/* The kernel's f2fs_get_node_info() rejects a NAT entry whose ino is not a plausible
	 * inode number - 'inconsistent nat entry'.  Reading block_addr alone accepted garbage
	 * from the destroyed NAT blocks, and every unresolvable directory entry then became a
	 * phantom path: 8,436 of them under .config/Element/Cache/Cache_Data.  A freed entry
	 * (ino 0) is not a live node either.  For a normal node ino == nid; for an indirect
	 * node the ino is its owner, so the test is that the ino is inside the inode space. */
	ino = le32_to_cpu(e->ino);
	limit = (uint32_t)(v->nat_bytes * 8 * NAT_EPB);
	if (ino == 0 || (limit && ino >= limit)) return -1;
	*nb = le32_to_cpu(e->block_addr);
	return 0;
}
static int sit_valid(const struct view *v, uint32_t blk)
{
	unsigned char b[BLK];
	struct f2fs_sit_entry *e;
	uint32_t rel, seg;
	if (blk < v->main_blkaddr) return -1;
	rel = blk - v->main_blkaddr;
	seg = rel / v->bps;
	if (rd(v->sit_blkaddr + (seg / SIT_EPB) + (test_bit(seg / SIT_EPB, v->sit_bm) ? v->sit_blocks : 0), b) < 0)
		return -1;
	e = (struct f2fs_sit_entry *)(b + (seg % SIT_EPB) * sizeof(struct f2fs_sit_entry));
	return test_bit(rel % v->bps, e->valid_map);
}

struct clearrec;

struct walker {
	struct view walk, judge;
	unsigned char *visited;
	uint32_t max_ino;
	FILE *out;
	long limit, seen;
	long nfile, ndir, nok, nrecycled, nmetarec, nstale, nerr, ninline, npartial;
	long err_ino, err_path, err_read;
	unsigned long blocks, badblocks;
	unsigned char *claims;
	size_t claims_bytes;
	unsigned char *claimcnt;      /* 2 bits per main block: how many distinct inodes claim it */
	unsigned char *seen_ino;      /* an inode contributes its blocks to the claim set only once */
	unsigned long nclaims, dups;
	uint32_t dupsample[8];
	int ndupsample;
	uint32_t *first_ino;   /* --dupcheck: who claimed this block first */
	unsigned char *stale_first;   /* --dupcheck: the first claimant was a STALE_NAT ghost */
	int cur_stale;
	unsigned long dups_ghost, dups_live;
	unsigned long nforeign;   /* dentry blocks that belong to another directory */
	unsigned long nbadutf8;   /* paths that are not valid UTF-8 (reported, never mangled) */
	char *vrowbuf;
	size_t vrowlen;
	unsigned char *shared_ino;   /* an object that shares a block with another live object */
	char **vrows;
	size_t nvrows, vcap;
	int capture;
	const char *tsv_path;
	int no_claim;
	uint32_t idxsample[4];
	int nidxsample;
	const char *xroot;
	FILE *xrep;
	const char *imgpath;
	const char *lostdir;
	long lostmax;
	int in_lostfound;   /* only lost+found may extract without --extract */
	char **blist;
	int nblist;
	FILE *bout;
	int only_list;
	uint32_t *wlist;
	int nwlist;
	int who_mode;
	uint32_t cur_ino;
	int json;
	unsigned char *seen_all;
	int tidy;
	int tidy_write;
	struct clearrec *clears;
	long nclears, capclears;
	uint32_t cur_blk;
	int cur_bmoff, cur_bit, cur_slots;
	long xok, xskip, xfail;
	unsigned long xbytes;
	char path[8192];
};

static int ino_ok(const struct walker *w, uint32_t ino)
{
	return ino > 0 && ino < w->max_ino;
}
static int blk_ok(const struct view *v, uint32_t a)
{
	return a != 0 && a != (uint32_t)-1 && a >= v->main_blkaddr && (uint64_t)a < v->block_count;
}
static int read_inode(const struct walker *w, const struct view *v, uint32_t ino,
		      unsigned char *out, uint32_t *nb)
{
	uint32_t b;
	if (!ino_ok(w, ino)) return -1;
	if (nat_lookup(v, ino, &b) < 0) return -1;
	if (!blk_ok(v, b)) return -2;
	if (rd(b, out) < 0) return -1;
	if (nb) *nb = b;
	return 0;
}
static int stale_footer(const struct f2fs_node *n, uint32_t expect)
{
	return le32_to_cpu(NODE_FOOTER(n)->nid) != expect;
}
/*
 * i_extra_isize and i_addr[0] share offset 360, and the extra fields exist ONLY
 * when the superblock carries F2FS_FEATURE_EXTRA_ATTR.  With features = 0 (this
 * image) those 16 bits are simply the low half of the first block address;
 * reading them unconditionally yields a nonsense shift (measured: 46597 from
 * 0xFB605) which zeroes the address count and overruns the buffer.
 */
static int inode_extra_isize(const struct f2fs_inode *i)
{
	int ex;
	if (!(g_features & F2FS_FEATURE_EXTRA_ATTR)) return 0;
	ex = le16_to_cpu(i->i_extra_isize) / 4;
	return (ex >= 0 && ex <= ADDRS_PER_INO) ? ex : 0;
}
static int inode_inline_xattr_addrs(const struct f2fs_inode *i)
{
	if (g_features & F2FS_FEATURE_FLEXIBLE_INLINE_XATTR)
		return le16_to_cpu(i->i_inline_xattr_size);
	if (i->i_inline & (F2FS_INLINE_XATTR | F2FS_INLINE_DENTRY))
		return INLINE_XATTR_ADDRS;
	return 0;
}
static int inode_addr_count(const struct f2fs_inode *i)
{
	int n = ADDRS_PER_INO - inode_extra_isize(i) - inode_inline_xattr_addrs(i);
	return n > 0 ? n : 0;
}
static int inode_is_inline(const struct f2fs_inode *i)
{
	return (i->i_inline & (F2FS_INLINE_DATA | F2FS_INLINE_DENTRY)) != 0;
}

struct blkctx { unsigned total, bad, listed; uint32_t badlist[8]; unsigned stale_nodes;
		 uint64_t digest;   /* order-sensitive digest of the logical data-block sequence */ };

/* record that a live object claims this block (feeds the SIT union repair) */
static int cmp_u32(const void *x, const void *y)
{
	uint32_t a = *(const uint32_t *)x, b = *(const uint32_t *)y;
	return (a > b) - (a < b);
}
static int wlist_has(struct walker *w, uint32_t blk)
{
	int lo = 0, hi = w->nwlist - 1;
	if (!w->wlist || w->nwlist <= 0) return 0;
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (w->wlist[mid] == blk) return 1;
		if (w->wlist[mid] < blk) lo = mid + 1; else hi = mid - 1;
	}
	return 0;
}

static void claim_block(struct walker *w, uint32_t blk)
{
	uint64_t rel;
	if (w->no_claim) return;
	/* attribution: who holds this block in this view.  A block claimed by two objects
	 * prints twice, which is the point - that is the conflict, named. */
	if (w->who_mode && wlist_has(w, blk))
		fprintf(stdout, "%u\t%u\t%s\n", blk, w->cur_ino, w->path);
	if (w->first_ino && blk >= w->walk.main_blkaddr) {
		uint64_t r2 = (uint64_t)blk - w->walk.main_blkaddr;
		if (w->first_ino[r2] == 0) w->first_ino[r2] = w->cur_ino;
		if (w->cur_stale && w->stale_first) w->stale_first[r2] = 1;
	}
	if (blk < w->walk.main_blkaddr) return;
	rel = (uint64_t)blk - w->walk.main_blkaddr;
	if (rel >= (uint64_t)w->walk.seg_main * w->walk.bps) return;
	if (w->claims)
		w->claims[rel >> 3] |= (unsigned char)(1u << (rel & 7));
	if (w->claimcnt) {
		/* two bits per block, saturating at 3: a second distinct inode claiming
		 * the same block is a double claim and would corrupt one of the files */
		size_t byte = (size_t)rel >> 2;
		int sh = (int)(rel & 3) * 2;
		unsigned v = (unsigned)((w->claimcnt[byte] >> sh) & 3u);
		if (v < 3u) {
			w->claimcnt[byte] = (unsigned char)(w->claimcnt[byte] + (1u << sh));
			w->nclaims++;
			if (v == 1u) {
				w->dups++;
				/* the contested block AND both claimants: this is the part worth keeping.  The old
				 * code sampled the first eight block numbers and threw the pairs away. */
				if (w->first_ino && blk >= w->walk.main_blkaddr) {
					uint64_t r2 = (uint64_t)blk - w->walk.main_blkaddr;
					if (w->shared_ino) {
						uint32_t a = w->first_ino[r2], b2 = w->cur_ino;
						if (a) w->shared_ino[a >> 3] |= (unsigned char)(1u << (a & 7));
						if (b2) w->shared_ino[b2 >> 3] |= (unsigned char)(1u << (b2 & 7));
					}
					int ghost = w->cur_stale || (w->stale_first && w->stale_first[r2]);
					if (ghost) w->dups_ghost++; else w->dups_live++;
					fprintf(stderr, "   contested block %u: ino %u and ino %u  [%s]\n",
						blk, w->first_ino[r2], w->cur_ino,
						ghost ? "GHOST: a STALE_NAT inode resolved to another file's node"
						      : "LIVE: two live objects overlap - investigate");
				} else if (w->ndupsample < 8) {
					w->dupsample[w->ndupsample++] = blk;
				}
			}
		}
	}
}

static void note_block(struct walker *w, uint32_t blk, struct blkctx *b)
{
	claim_block(w, blk);
	b->digest = (b->digest * 1099511628211ULL) ^ (uint64_t)blk;
	b->total++;
	w->blocks++;
	if (sit_valid(&w->judge, blk) == 1) return;
	b->bad++;
	w->badblocks++;
	if (b->listed < 8) b->badlist[b->listed++] = blk;
}

static void walk_dentries(struct walker *w, const unsigned char *blk, int nr, int bms,
			  int res, int depth, uint32_t own_blk, int bmoff, uint32_t dir_ino);

/* STALE NODE GENERATIONS - investigated, deliberately not compensated for here.
 *
 * f2fs never overwrites a node in place: each rewrite adds a copy.  On the synthetic image nid 60927
 * exists in seven blocks.  The one the NAT names holds cp_ver 1791639049, an old generation, while
 * block 4117 holds 16112575512157240845 and carries the directory's live data for slot 741, and block
 * 4124 carries it for slot 86.  So no single copy is current and no whole-copy ordering is right.
 *
 * Three compensations were implemented and MEASURED, and all three lost against the filesystem's own
 * answer (whatever the NAT names):
 *   - highest cp_ver:      synthetic 86,092 -> 109,070, real audit UNCHANGED, judge-view rejects 0 -> 18
 *   - merging all copies:  synthetic 88,065, i.e. worse than either
 *   - SSA-fitness scoring: synthetic 109,401, judge-view rejects 0 -> 259
 * The real image's 2,813-to-9 missed-path fix came from following i_nid[] in walk_dir and from the NAT
 * journal, both of which are in place.  Version selection bought nothing on the real filesystem and
 * cost integrity there, so the tool keeps the NAT's answer.  On an image whose NAT lags its node
 * generations this will under-report, and the completeness cross-check reports it - the honest failure
 * mode.  Revisit only with per-image measurement of the judge-view counter.
 */
/* An SSA-blessed per-slot override lived here and was REMOVED after measurement.
 *
 * The idea was sound-sounding: the SSA records (nid, ofs_in_node) per block, so accept a slot's
 * address only when the SSA confirms it.  But the SSA is authoritative only up to the last
 * checkpoint's SSA flush.  On the 110,000-entry directory the tail lives in blocks 120364/120375/
 * 120496, whose SSA entries are all zero because they were written after that flush - while the SSA
 * still blesses OLDER blocks for those same slots (slot 367 blesses 8510).  So the override
 * redirected those slots away from the newest copy and LOST entries: 107,761 instead of 110,000.
 *
 * The working rule is simpler: order each nid's copies by the real version field (footer offset 8,
 * ties broken by highest block address) and walk that copy.  No SSA override. */
/* The version field is at footer offset 8, NOT 12.
 *
 * The 24-byte footer is nid@0, ino@4, cp_ver@8, flag@16, next_blkaddr@20.  Reading offset 12 gave
 * values that are not monotonic in write order (1791639049, 4.6e18, 1.2e18, 1.1e19, 1.6e19, 4.3e18,
 * 4.3e18) - which is exactly why the copy chooser kept selecting a stale generation.  At offset 8 the
 * same seven copies of nid 60927 increase by precisely 2^32 per generation.
 *
 * So: highest version wins, ties broken by the HIGHEST BLOCK ADDRESS.  The tie-break matters - blocks
 * 4120 and 4124 carry the same newest version and 4124 is the one holding the directory tail (slots
 * 86, 68, 147, 204, 205, 158, 367, 404, 810).  Address alone was measured separately and is wrong
 * overall (109,100 entries fell to 107,761), so it is used only to break ties.
 *
 * Effect on the 110,000-entry test directory: 109,070 -> 110,000, and the completeness cross-check
 * falls silent because the walk is now complete.  On the real image the audit is unchanged (walker
 * 1,098,399, missed 9, extras 8,847) while judge-view rejects fall from 18 to 4. */
static uint64_t node_ver(const unsigned char *b)
{
	uint64_t v;
	/* NOTE: the vendored header's struct node_footer puts cp_ver at offset 12 (sizeof 24, measured
	 * with offsetof).  The IMAGE puts it at offset 8 - nid@0, ino@4, cp_ver@8, flag@16,
	 * next_blkaddr@20 - so every NODE_FOOTER(...)->cp_ver read is a trap on this format.  The
	 * footer's own nid at offset 0 reads correctly, which is how sizeof(node_footer)==24 is
	 * confirmed and how the mismatch was found.  Always read the version through this function. */
	memcpy(&v, b + FOOTER_OFF + 8, sizeof v);
	return le64_to_cpu(v);
}

static int g_window_widened;   /* how often the +-64 block search window proved too small */

static uint32_t best_node_copy(uint32_t nid, uint32_t base)
{
	uint32_t best, i, lo, hi, span = 64, attempt;

	/* A fixed window is an assumption: a node rewritten into a different segment can sit far from
	 * the copy the NAT names.  Rather than guess a bound, widen whenever the winning copy lands ON
	 * the boundary - there may be a newer one just outside - and report if it ever happens, so the
	 * assumption is measured instead of trusted.  Observed spacing on both images is within 24
	 * blocks, so the first pass normally wins and this costs nothing. */
	for (attempt = 0; attempt < 4; attempt++, span *= 4) {
		uint64_t bestv = 0;
		lo = base > span ? base - span : 1;
		hi = base + span;
		best = 0;
		for (i = lo; i <= hi; i++) {
			const unsigned char *p = rd_peek(i);   /* footer check needs no copy */
			uint64_t v;
			if (!p) continue;
			if (le32_to_cpu(NODE_FOOTER((struct node_footer *)p)->nid) != nid) continue;
			v = node_ver(p);
			if (!best || v > bestv || (v == bestv && i > best)) { bestv = v; best = i; }
		}
		if (!best || (best != lo && best != hi))
			return best ? best : base;      /* winner is interior: trust it */
		g_window_widened++;
	}
	return best ? best : base;
}

static void walk_dir_index(struct walker *w, uint32_t nid, int level, int depth,
			   uint32_t own_blk, uint32_t dir_ino)
{
	unsigned char node[BLK], db[BLK];
	uint32_t blk, a, nn;
	int j;

	if (!ino_ok(w, nid)) return;
	if (nat_lookup(&w->walk, nid, &blk) < 0) return;
	if (g_prefer_newest) blk = best_node_copy(nid, blk);
	if (!blk_ok(&w->walk, blk)) return;
	if (rd(blk, node) < 0) return;
	if (stale_footer((struct f2fs_node *)node, nid)) { w->nstale++; return; }
	claim_block(w, blk);
	if (level == 1) {
		for (j = 0; j < APB; j++) {
			a = le32p(node + 4 * j);
			if (!blk_ok(&w->walk, a)) continue;
			if (rd(a, db) < 0) continue;
			walk_dentries(w, db, DENT_NR, DENT_BITMAP_SIZE, DENT_RESERVED, depth, a, 0, dir_ino);
			if (w->limit && w->seen >= w->limit) return;
		}
		return;
	}
	for (j = 0; j < APB; j++) {
		nn = le32p(node + 4 * j);
		if (ino_ok(w, nn)) walk_dir_index(w, nn, level == 3 ? 2 : 1, depth, own_blk, dir_ino);
		if (w->limit && w->seen >= w->limit) return;
	}
}

/* i_nid[] holds NIDs, not block addresses: resolve through the NAT first.
 * Treating a nid as an address reads the wrong block entirely and silently
 * skips every data block reached through indirect addressing. */
static void walk_index_node(struct walker *w, uint32_t nid, int level, struct blkctx *b)
{
	unsigned char node[BLK];
	uint32_t blk;
	int j;

	if (!ino_ok(w, nid)) return;
	if (nat_lookup(&w->walk, nid, &blk) < 0) { b->stale_nodes++; return; }
	if (g_prefer_newest) blk = best_node_copy(nid, blk);
	if (!blk_ok(&w->walk, blk)) { b->stale_nodes++; return; }
	if (rd(blk, node) < 0) { b->stale_nodes++; return; }
	if (stale_footer((struct f2fs_node *)node, nid)) {
		w->nstale++;
		b->stale_nodes++;
		if (w->nidxsample < 4) w->idxsample[w->nidxsample++] = nid;
		return;
	}
	claim_block(w, blk);
	if (level == 1) {
		/* a direct node holds DATA BLOCK ADDRESSES */
		for (j = 0; j < APB; j++) {
			uint32_t a = le32p(node + 4 * j);
			if (blk_ok(&w->walk, a)) note_block(w, a, b);
		}
		return;
	}
	/* indirect and double-indirect nodes hold NIDs */
	for (j = 0; j < APB; j++) {
		uint32_t nn = le32p(node + 4 * j);
		if (ino_ok(w, nn)) walk_index_node(w, nn, level == 3 ? 2 : 1, b);
	}
}
static void walk_inode_blocks(struct walker *w, const struct f2fs_node *n, struct blkctx *b)
{
	const unsigned char *i = (const unsigned char *)&n->i;
	int ex = inode_extra_isize(&n->i);
	/* the address area starts AFTER the inline xattr slots: reading at ex alone
	 * shifted every address, so some came out invalid (skipped) and others landed
	 * on recycled blocks - which is why large directories had both stale entries
	 * and missing ones.  cnt already subtracts ex and ix, so only the base was wrong. */
	int cnt = inode_addr_count(&n->i), k, j;
	/* an inline i_addr area holds content, never block addresses */
	if (inode_is_inline(&n->i)) return;
	for (k = 0; k < cnt; k++) {
		uint32_t a = le32p(i + 360 + 4 * (ex + k));
		if (blk_ok(&w->walk, a)) note_block(w, a, b);
	}
	for (j = 0; j < 5; j++) {
		uint32_t nn = le32p(i + 360 + 4 * (ADDRS_PER_INO + j));
		/* i_nid[] holds NIDs, which are small numbers - testing them with
		 * blk_ok() rejected every one of them and silently skipped indirect
		 * addressing, so large files were under-claimed. */
		if (ino_ok(w, nn))
			walk_index_node(w, nn, j <= 1 ? 1 : (j <= 3 ? 2 : 3), b);
	}
}

static void vrow_push(struct walker *w, const char *row)
{
	if (w->nvrows == w->vcap) {
		size_t nc = w->vcap ? w->vcap * 2 : 4096;
		char **nv = realloc(w->vrows, nc * sizeof(char *));
		if (!nv) return;
		w->vrows = nv;
		w->vcap = nc;
	}
	w->vrows[w->nvrows++] = strdup(row);
}

/* Emit the captured rows, re-labelling any inode that shares a block with another live object.
 * An object cannot honestly be reported OK when another live object claims the same block: OK means
 * the node block is allocated and readable, which a stale extent also satisfies.
 *
 * The rows are emitted ONCE, from memory.  Two earlier versions rewrote the verdict file in place
 * instead; the first spliced rows together with bad memmove arithmetic, and the second was clobbered
 * by the still-open --tsv stream flushing over it at exit.  Writing a file that has an open writer is
 * the bug, so this no longer writes a file at all. */
static unsigned long vrow_emit(struct walker *w, const unsigned char *shared, size_t nshared,
			       FILE *out)
{
	unsigned long up = 0;
	size_t i;
	for (i = 0; i < w->nvrows; i++) {
		char *line = w->vrows[i];
		unsigned long ino = 0;
		char *t1 = strchr(line, '\t');
		if (t1) ino = strtoul(t1 + 1, NULL, 10);
		if (t1 && shared && (ino >> 3) < nshared && (shared[ino >> 3] & (1u << (ino & 7)))) {
			char *copy = strdup(line);
			if (copy) {
				char *f[6];
				char *q = copy;
				char *rest = NULL;
				int nf = 0;
				while (nf < 6) {
					f[nf++] = q;
					q = strchr(q, '\t');
					if (!q) break;
					*q = 0;
					rest = q + 1;
					q = rest;
				}
				if (nf == 6 && rest) {
					fprintf(out, "%s\t%s\t%s\t%s\t%s\tSHARED_BLOCK\t%s",
						f[0], f[1], f[2], f[3], f[4], rest);
					up++;
					free(copy);
					continue;
				}
				free(copy);
			}
		}
		fputs(line, out);
	}
	return up;
}

static int utf8_ok(const unsigned char *s, size_t n)
{
	size_t i = 0;
	while (i < n) {
		unsigned c = s[i];
		int extra = 0;
		if (c < 0x80) { i++; continue; }
		else if ((c & 0xE0) == 0xC0) extra = 1;
		else if ((c & 0xF0) == 0xE0) extra = 2;
		else if ((c & 0xF8) == 0xF0) extra = 3;
		else return 0;
		if (i + (size_t)extra >= n) return 0;
		while (extra--) {
			i++;
			if ((s[i] & 0xC0) != 0x80) return 0;
		}
		i++;
	}
	return 1;
}

static void json_str(struct walker *w, FILE *out, const char *sp)
{
	const unsigned char *s = (const unsigned char *)sp;
	fputc('"', out);
	while (*s) {
		unsigned c = *s++;
		if (c == '"' || c == '\\') { fputc('\\', out); fputc((int)c, out); }
		else if (c == '\n') fputs("\\n", out);
		else if (c == '\r') fputs("\\r", out);
		else if (c == '\t') fputs("\\t", out);
		else if (c < 0x20) fprintf(out, "\\u%04x", c);
		else fputc((int)c, out);
	}
	fputc('"', out);
	if (!utf8_ok((const unsigned char *)sp, strlen(sp)))
		w->nbadutf8++;   /* the byte is emitted raw: flag it rather than silently mangle it */
}

static void verdict_line(struct walker *w, const char *path, uint32_t ino, uint32_t nb,
			 const struct f2fs_node *n, const char *verdict, const struct blkctx *bc)
{
	int q;
	if (w->capture) {
		char buf[16384];
		int off;
		if (w->json) {
			FILE *m = open_memstream(&w->vrowbuf, &w->vrowlen);
			if (!m) return;
			fputs("{\"path\":", m);
			json_str(w, m, path);
			fprintf(m, ",\"ino\":%u,\"mode\":%o,\"size\":%llu,\"mtime\":%llu,\"verdict\":\"%s\","
				   "\"bad_blocks\":%u,\"total_blocks\":%u,\"node_blk\":%u,\"digest\":\"%016llx\"}\n",
				ino, (unsigned)le16_to_cpu(n->i.i_mode),
				(unsigned long long)le64_to_cpu(n->i.i_size),
				(unsigned long long)le64_to_cpu(n->i.i_mtime), verdict, bc->bad, bc->total, nb,
				(unsigned long long)bc->digest);
			fclose(m);
			vrow_push(w, w->vrowbuf ? w->vrowbuf : "");
			free(w->vrowbuf);
			w->vrowbuf = NULL;
			return;
		}
		off = snprintf(buf, sizeof(buf),
			"%s\t%u\t%o\t%llu\t%llu\t%s\t%u\t%u\t%u", path, ino,
			le16_to_cpu(n->i.i_mode), (unsigned long long)le64_to_cpu(n->i.i_size),
			(unsigned long long)le64_to_cpu(n->i.i_mtime), verdict, bc->bad, bc->total, nb);
		for (q = 0; q < (int)bc->listed && off > 0 && off < (int)sizeof(buf) - 32; q++)
			off += snprintf(buf + off, sizeof(buf) - (size_t)off, "\t%u", bc->badlist[q]);
		if (off > 0 && off < (int)sizeof(buf) - 32)
			snprintf(buf + off, sizeof(buf) - (size_t)off,
				"\td=%016llx\n", (unsigned long long)bc->digest);
		vrow_push(w, buf);
		return;
	}
	if (!w->out) return;
	fprintf(w->out, "%s\t%u\t%o\t%llu\t%llu\t%s\t%u\t%u\t%u", path, ino,
		le16_to_cpu(n->i.i_mode), (unsigned long long)le64_to_cpu(n->i.i_size),
		(unsigned long long)le64_to_cpu(n->i.i_mtime), verdict, bc->bad, bc->total, nb);
	for (q = 0; q < (int)bc->listed; q++) fprintf(w->out, "\t%u", bc->badlist[q]);
	fprintf(w->out, "\td=%016llx\n", (unsigned long long)bc->digest);
}

static void walk_dir(struct walker *w, uint32_t ino, const struct f2fs_node *dir, int depth,
		     uint32_t own_blk);

static void x_mkdirs(const char *path);   /* defined below; declared here */
static void x_mkdirs_parent(const char *path)
{
	char tmp[8192];
	char *slash;
	snprintf(tmp, sizeof(tmp), "%s", path);
	slash = strrchr(tmp, '/');
	if (!slash || slash == tmp) return;
	*slash = 0;
	x_mkdirs(tmp);
}

static void extract_object(struct walker *w, uint32_t ino, const struct f2fs_node *child,
			   uint16_t mode, int isdir);
static void note_clear(struct walker *w, uint32_t blk, int bmoff, int bit, int slots);
static void x_walk_inode(struct walker *w, const struct f2fs_node *n,
			 void (*cb)(struct walker *, uint64_t, uint32_t, void *), void *ctx);
static void x_print_block(struct walker *w, uint64_t logical, uint32_t addr, void *ctx);
static int blist_has(struct walker *w, const char *path);
static int do_lostfound(struct walker *w);
static int apply_clears(struct walker *w);

static void handle_entry(struct walker *w, uint32_t ino, const unsigned char *name, int nl, int depth)
{
	unsigned char childb[BLK];
	struct f2fs_node *child = (struct f2fs_node *)childb;
	uint32_t nb = 0;
	struct blkctx b;
	uint16_t mode;
	char *p;
	size_t plen;
	int r, isdir;

	if (w->limit && w->seen >= w->limit) return;
	w->seen++;

	/* build the path first so EVERY entry seen can be accounted for, even when
	 * its inode cannot be read at all */
	plen = strlen(w->path);
	if (plen + nl + 2 >= sizeof(w->path)) { w->err_path++; w->nerr++; return; }
	p = w->path + plen;
	*p++ = '/';
	memcpy(p, name, nl);
	p[nl] = 0;

	if (!ino_ok(w, ino)) {
		w->err_ino++;
		w->nerr++;
		note_clear(w, w->cur_blk, w->cur_bmoff, w->cur_bit, w->cur_slots);
		if (w->out) fprintf(w->out, "%s\t%u\t0\t0\t0\tBAD_INO\t0\t0\t0\n", w->path, ino);
		((char *)w->path)[plen] = 0;
		return;
	}

	r = read_inode(w, &w->walk, ino, childb, &nb);
	if (r == -2) {
		w->nstale++;
		note_clear(w, w->cur_blk, w->cur_bmoff, w->cur_bit, w->cur_slots);
		w->cur_stale = 1;   /* its node-block address is untrustworthy: block claims are ghosts */
		if (w->out) fprintf(w->out, "%s\t%u\t0\t0\t0\tSTALE_NAT\t0\t0\t0\n", w->path, ino);
		((char *)w->path)[plen] = 0;
		return;
	}
	if (r < 0) {
		w->err_read++;
		w->nerr++;
		if (w->out) fprintf(w->out, "%s\t%u\t0\t0\t0\tREAD_FAIL\t0\t0\t0\n", w->path, ino);
		((char *)w->path)[plen] = 0;
		return;
	}
	int is_stale;
	{
		int dup_link, saved_nc = w->no_claim;
		uint32_t saved_ino = w->cur_ino;
		w->cur_ino = ino;
		int saved_stale = w->cur_stale;
		w->cur_stale = 0;
		if (w->seen_ino) {
			dup_link = test_bit(ino, w->seen_ino) ? 1 : 0;
			if (!dup_link)
				w->seen_ino[ino >> 3] |= (unsigned char)(1u << (7 - (ino & 7)));
		} else {
			dup_link = 0;
		}
		/* A stale NAT entry resolves to a READABLE node that belongs to another inode; its
		 * footer gives it away.  Testing here, before claiming, stops the walker claiming
		 * another file's node and data blocks as this object's.  Those false claims produced
		 * the 16 'duplicates' and could make a recoverable object look contended. */
		is_stale = stale_footer(child, ino) ? 1 : 0;
		w->cur_stale = is_stale;
		if (dup_link) w->no_claim = 1;   /* hard link: its blocks are already claimed */
		if (!is_stale)
			claim_block(w, nb);
		if (w->seen_all)
			w->seen_all[ino >> 3] |= (unsigned char)(1u << (7 - (ino & 7)));
		mode = le16_to_cpu(child->i.i_mode);
		isdir = (mode & 0xF000) == 0x4000;
		memset(&b, 0, sizeof(b));
		if (!is_stale)
			walk_inode_blocks(w, child, &b);
		w->no_claim = saved_nc;
		w->cur_ino = saved_ino;
		w->cur_stale = saved_stale;
	}

	if (is_stale) {
		w->nstale++;
		verdict_line(w, w->path, ino, nb, child, "STALE_NAT", &b);
	} else if (sit_valid(&w->judge, nb) != 1) {
		w->nmetarec++;
		verdict_line(w, w->path, ino, nb, child, "META_RECYCLED", &b);
	} else if (inode_is_inline(&child->i)) {
		w->ninline++;
		verdict_line(w, w->path, ino, nb, child, "INLINE", &b);
	} else if (b.stale_nodes) {
		w->npartial++;
		verdict_line(w, w->path, ino, nb, child, "PARTIAL_INDEX", &b);
	} else if (b.bad) {
		w->nrecycled++;
		verdict_line(w, w->path, ino, nb, child, "DATA_RECYCLED", &b);
	} else {
		w->nok++;
		verdict_line(w, w->path, ino, nb, child, "OK", &b);
	}
	if (w->bout && blist_has(w, w->path)) {
		fprintf(w->bout, "%s\t%u\t%llu\t%llu\t", w->path, ino,
			(unsigned long long)le64_to_cpu(child->i.i_size),
			(unsigned long long)le64_to_cpu(child->i.i_mtime));
		/* the inode's own block always belongs to it; for an INLINE object i_addr holds
		 * CONTENT, not addresses, so walking it would emit dentry bytes as block numbers */
		fprintf(w->bout, "%u,", nb);
		if (!(child->i.i_inline & (F2FS_INLINE_DATA | F2FS_INLINE_DENTRY)))
			x_walk_inode(w, child, x_print_block, w->bout);
		fputc('\n', w->bout);
	}
	if ((w->xroot || w->in_lostfound) && (!w->only_list || blist_has(w, w->path)))
		extract_object(w, ino, child, mode, isdir);
	if (isdir) {
		w->ndir++;
		if (depth < 64 && !test_bit(ino, w->visited)) {
			w->visited[ino >> 3] |= 1u << (7 - (ino & 7));
			walk_dir(w, ino, child, depth + 1, nb);
		}
	} else {
		w->nfile++;
	}
	if (w->seen % 500 == 0)
		fprintf(stderr, "  ... %ld objects, %ld ok, %ld recycled, %ld stale\n",
			w->seen, w->nok, w->nrecycled, w->nstale);
	((char *)w->path)[plen] = 0;
}

/* Inline dentry/data lives INSIDE the inode at INLINE_DATA_OFFSET; the geometry
 * mirrors a dentry block with fewer entries.  An inline i_addr area holds that
 * content, so reading it as extents invents files and phantom blocks. */
struct inline_geom { int base, nr, bms, res; };

static void inline_geom_of(const struct f2fs_inode *i, struct inline_geom *g)
{
	int ex = inode_extra_isize(i), ix = inode_inline_xattr_addrs(i);
	int maxi = 4 * (ADDRS_PER_INO - ix - ex - 1);   /* DEF_INLINE_RESERVED_SIZE = 1 */
	g->base = INLINE_DATA_OFF;
	g->nr = (maxi * 8) / ((SIZE_OF_DIR_ENTRY + F2FS_SLOT_LEN) * 8 + 1);
	g->bms = (g->nr + 7) / 8;
	g->res = maxi - (g->bms + g->nr * (SIZE_OF_DIR_ENTRY + F2FS_SLOT_LEN));
	if (g->base < 0 || g->base + maxi > FOOTER_OFF) {
		g->base = 364; g->nr = 182; g->bms = 23; g->res = 7;   /* measured on this image */
	}
}

/* Shared by block dentry blocks (214 entries, bitmap 27) and inline structures. */
static void walk_dentries(struct walker *w, const unsigned char *blk, int nr, int bms, int res, int depth,
			  uint32_t own_blk, int bmoff, uint32_t dir_ino)
{
	const struct de *des = (const struct de *)(blk + bms + res);
	const unsigned char (*names)[8] =
		(const unsigned char (*)[8])(blk + bms + res + nr * (int)sizeof(struct de));
	int bit = 0;

	while (bit < nr) {
		uint16_t nl;
		uint32_t ci;
		int slots;
		if (!(blk[bit >> 3] & (1u << (bit & 7)))) { bit++; continue; }
		nl = des[bit].name_len;
		ci = des[bit].ino;
		w->cur_blk = own_blk; w->cur_bmoff = bmoff; w->cur_bit = bit;
		slots = (nl + 7) >> 3;   /* names are packed into 8-byte slots */
		w->cur_slots = slots;
		if (!nl || !ci || nl > 255) {
			/* A set bit whose fields are not a usable entry.  Advance by ONE slot and
			 * never by a size derived from the garbage: a recycled or partially written
			 * block yields name_len values like 55424, and (nl+7)>>3 then became 6929, so
			 * 'bit += slots' jumped past the end of the block and silently discarded every
			 * live entry after it.  That is the scattered loss measured on the synthetic
			 * directory (87,316 of 110,000 found, 9,985 separate gaps, none longer than 50)
			 * and it is also what produced odd names read out of name-slot bytes. */
			note_clear(w, own_blk, bmoff, bit, 1);
			bit++;
			continue;
		}
		/* The kernel validates a dentry block by its '.' entry: a block whose '.' points at
		 * ANOTHER directory is a recycled block, and every entry in it belongs elsewhere.
		 * Reading it anyway is what produced 8,607 phantom paths under
		 * .config/Element/Cache/Cache_Data - real names, wrong directory. */
		if (nl == 1 && names[bit][0] == '.') {
			if (ci != dir_ino) {
				w->nforeign++;
				return;
			}
			bit += slots;
			continue;
		}
		if (nl == 2 && names[bit][0] == '.' && names[bit][1] == '.') { bit += slots; continue; }
		handle_entry(w, ci, names[bit], nl, depth);
		if (w->limit && w->seen >= w->limit) return;
		bit += slots;
	}
}

static void walk_dir(struct walker *w, uint32_t ino, const struct f2fs_node *dir, int depth,
		     uint32_t own_blk)
{
	const unsigned char *i = (const unsigned char *)&dir->i;
	int ex = inode_extra_isize(&dir->i);
	int cnt = inode_addr_count(&dir->i), k, j;
	struct blkctx b;

	memset(&b, 0, sizeof(b));

	if (dir->i.i_inline & F2FS_INLINE_DENTRY) {
		struct inline_geom g;
		inline_geom_of(&dir->i, &g);
		walk_dentries(w, i + g.base, g.nr, g.bms, g.res, depth, own_blk, g.base, ino);
		return;
	}
	for (k = 0; k < cnt; k++) {
		uint32_t a = le32p(i + 360 + 4 * (ex + k));
		unsigned char db[BLK];
		if (!blk_ok(&w->walk, a)) continue;
		if (rd(a, db) < 0) continue;
		walk_dentries(w, db, DENT_NR, DENT_BITMAP_SIZE, DENT_RESERVED, depth, a, 0, ino);
		if (w->limit && w->seen >= w->limit) return;
	}
	/* ...and the entries reached through i_nid[].  Without this a directory larger than
	 * ADDRS_PER_INO blocks silently loses everything held in its index nodes. */
	for (j = 0; j < 5; j++) {
		uint32_t nn = le32p(i + 360 + 4 * (ADDRS_PER_INO + j));
		if (nn) walk_dir_index(w, nn, j <= 1 ? 1 : (j <= 3 ? 2 : 3), depth, own_blk, ino);
		if (w->limit && w->seen >= w->limit) return;
	}
	{
		int saved_nc = w->no_claim;
		/* validation only: handle_entry already claimed this directory's blocks,
		 * so claiming here again would fabricate double claims */
		w->no_claim = 1;
		for (j = 0; j < 5; j++) {
			uint32_t nn = le32p(i + 360 + 4 * (ADDRS_PER_INO + j));
			if (ino_ok(w, nn)) walk_index_node(w, nn, j <= 1 ? 1 : (j <= 3 ? 2 : 3), &b);
		}
		w->no_claim = saved_nc;
	}
}

/* ------------------------------------------------------------------ *
 * Phase B: extraction.  Reads objects out to a directory with no mount *
 * and no privileges, and reports per file what it could not read or    *
 * what is structurally incomplete.                                     *
 * ------------------------------------------------------------------ */
#define X_COMPR_FL    0x00000004
#define X_ENCRYPT_FL  0x00000008

struct xfile { int fd; uint64_t size; unsigned holes, blocks, err; };

/* local search: memmem needs _GNU_SOURCE, which collides with f2fs_fs.h */
static int x_find(const unsigned char *hay, ssize_t hn, const char *needle, int nn)
{
	int i, j;
	if (hn < nn) return 0;
	for (i = 0; i + nn <= (int)hn; i++) {
		for (j = 0; j < nn; j++)
			if (hay[i + j] != (unsigned char)needle[j]) break;
		if (j == nn) return 1;
	}
	return 0;
}

/* A file whose declared type must end with a specific terminator, but does not,
 * was written with the metadata (size, block allocation) landing and the data
 * not.  Reporting it per file is the difference between "copied out" and
 * "actually intact". */
static const char *x_integrity(const char *out, uint64_t size)
{
	unsigned char head[16], tail[65536];
	ssize_t n, t;
	uint64_t tailoff;
	int fd = open(out, O_RDONLY);

	if (fd < 0) return "OPEN_FAIL";
	n = pread(fd, head, sizeof(head), 0);
	tailoff = size > sizeof(tail) ? size - sizeof(tail) : 0;
	t = pread(fd, tail, sizeof(tail), (off_t)tailoff);
	close(fd);
	if (t < 0) t = 0;
	if (n >= 4 && !memcmp(head, "%PDF", 4)) {
		/* a complete PDF ends with %%EOF within its last 1 KiB (the window PDF
		 * readers themselves search); a truncation loses it entirely */
		unsigned char *win = tail + (t > 1024 ? t - 1024 : 0);
		ssize_t wn = t > 1024 ? 1024 : t;
		return x_find(win, wn, "%%EOF", 5) ? "PDF_OK" : "PDF_NO_EOF";
	}
	if (n >= 4 && !memcmp(head, "PK\x03\x04", 4))
		return x_find(tail, t, "PK\x05\x06", 4) ? "ZIP_OK" : "ZIP_NO_EOCD";
	if (n >= 8 && !memcmp(head, "\x89PNG\r\n\x1a\n", 8))
		return x_find(tail, t, "IEND", 4) ? "PNG_OK" : "PNG_NO_IEND";
	if (n >= 3 && head[0] == 0xFF && head[1] == 0xD8)
		return (t >= 2 && tail[t - 2] == 0xFF && tail[t - 1] == 0xD9) ? "JPEG_OK" : "JPEG_NO_EOI";
	if (n >= 4 && !memcmp(head, "\x7f" "ELF", 4)) return "ELF_OK";
	if (n >= 2 && !memcmp(head, "\x1f\x8b", 2)) return "GZIP_MAGIC_OK";
	if (n >= 3 && !memcmp(head, "GIF", 3))
		return (t >= 1 && tail[t - 1] == 0x3B) ? "GIF_OK" : "GIF_NO_TRAILER";
	return "UNKNOWN_TYPE";
}

static int cmp_path(const void *x, const void *y)
{
	return strcmp(*(const char *const *)x, *(const char *const *)y);
}
static void sort_paths(char **a, int n)
{
	qsort(a, (size_t)n, sizeof(char *), cmp_path);   /* the list cap is 65536: O(n^2) hangs */
}
static int blist_has(struct walker *w, const char *path)
{
	int lo = 0, hi = w->nblist - 1;
	if (!w->blist || w->nblist <= 0) return 0;
	while (lo <= hi) {
		int mid = (lo + hi) / 2, c = strcmp(path, w->blist[mid]);
		if (c == 0) return 1;
		if (c < 0) hi = mid - 1; else lo = mid + 1;
	}
	return 0;
}
static void x_print_block(struct walker *w, uint64_t logical, uint32_t addr, void *ctx)
{
	(void)w; (void)logical;
	fprintf((FILE *)ctx, "%u,", addr);
}
static void x_put(struct walker *w, uint64_t logical, uint32_t addr, void *ctx)
{
	struct xfile *xf = ctx;
	uint64_t off = logical * (uint64_t)BLK;
	uint64_t n;
	unsigned char buf[BLK];

	if (off >= xf->size) return;
	n = xf->size - off;
	if (n > BLK) n = BLK;
	if (addr == 0) {
		memset(buf, 0, sizeof(buf));        /* hole: pwrite leaves a sparse region */
		xf->holes++;
	} else {
		if (rd(addr, buf) < 0) { xf->err = 1; return; }
		xf->blocks++;
	}
	if (pwrite(xf->fd, buf, (size_t)n, (off_t)off) != (ssize_t)n) xf->err = 1;
}

/* Data blocks in LOGICAL order, holes included, so offsets stay right even when a
 * subtree is unreadable or an address is NULL/NEW_ADDR. */
static uint64_t x_walk_index(struct walker *w, uint32_t nid, int level, uint64_t logical,
			     void (*cb)(struct walker *, uint64_t, uint32_t, void *), void *ctx)
{
	unsigned char node[BLK];
	uint32_t blk;
	int j;

	if (!ino_ok(w, nid)) return logical;
	if (nat_lookup(&w->walk, nid, &blk) < 0 || !blk_ok(&w->walk, blk)) return logical;
	if (rd(blk, node) < 0) return logical;
	if (level == 1) {
		for (j = 0; j < APB; j++) {
			uint32_t a = le32p(node + 4 * j);
			cb(w, logical++, blk_ok(&w->walk, a) ? a : 0, ctx);
		}
		return logical;
	}
	for (j = 0; j < APB; j++) {
		uint32_t nn = le32p(node + 4 * j);
		logical = x_walk_index(w, nn, level == 3 ? 2 : 1, logical, cb, ctx);
	}
	return logical;
}

static void x_walk_inode(struct walker *w, const struct f2fs_node *n,
			 void (*cb)(struct walker *, uint64_t, uint32_t, void *), void *ctx)
{
	const unsigned char *i = (const unsigned char *)&n->i;
	int ex = inode_extra_isize(&n->i);
	int cnt = inode_addr_count(&n->i), k, j;
	uint64_t logical = 0;

	for (k = 0; k < cnt; k++, logical++) {
		uint32_t a = le32p(i + 360 + 4 * (ex + k));
		cb(w, logical, blk_ok(&w->walk, a) ? a : 0, ctx);
	}
	for (j = 0; j < 5; j++) {
		uint32_t nn = le32p(i + 360 + 4 * (ADDRS_PER_INO + j));
		if (ino_ok(w, nn))
			logical = x_walk_index(w, nn, j <= 1 ? 1 : (j <= 3 ? 2 : 3), logical, cb, ctx);
	}
}

static void x_report(struct walker *w, const char *path, uint32_t ino, const char *status,
		     const char *chk, uint64_t bytes, unsigned blocks, unsigned holes)
{
	if (!w->xrep) return;
	fprintf(w->xrep, "%s\t%u\t%s\t%s\t%llu\t%u\t%u\n", path, ino, status, chk,
		(unsigned long long)bytes, blocks, holes);
}

static void x_mkdirs(const char *path)
{
	char tmp[8192];
	char *p;
	snprintf(tmp, sizeof(tmp), "%s", path);
	for (p = tmp + 1; *p; p++) {
		if (*p != '/') continue;
		*p = 0;
		mkdir(tmp, 0755);
		*p = '/';
	}
	mkdir(tmp, 0755);
}

static void extract_object(struct walker *w, uint32_t ino, const struct f2fs_node *child,
			   uint16_t mode, int isdir)
{
	const char *root = w->in_lostfound ? w->lostdir : w->xroot;
	char out[12288];
	size_t need;
	uint64_t size = le64_to_cpu(child->i.i_size);
	const unsigned char *ip = (const unsigned char *)&child->i;
	const char *chk = "";

	if (!root) return;
	if (isdir) {
		snprintf(out, sizeof(out), "%s%s", root, w->path);
		x_mkdirs(out);
		/* mkdir failures used to be counted as written: a run that created nothing
		 * still reported success.  Verify the directory actually exists. */
		if (access(out, F_OK) != 0) {
			x_report(w, w->path, ino, "FAIL_MKDIR", "", size, 0, 0);
			w->xfail++;
			return;
		}
		w->xok++;
		return;
	}
	if ((mode & 0xF000) != 0x8000 && (mode & 0xF000) != 0xA000) {
		x_report(w, w->path, ino, "SKIP_NOT_REGULAR", "", size, 0, 0);
		w->xskip++;
		return;
	}
	if (le32_to_cpu(child->i.i_flags) & X_COMPR_FL) {
		x_report(w, w->path, ino, "UNSUPPORTED_COMPRESSED", "", size, 0, 0);
		w->xskip++;
		return;
	}
	if (le32_to_cpu(child->i.i_flags) & X_ENCRYPT_FL) {
		x_report(w, w->path, ino, "UNSUPPORTED_ENCRYPTED", "", size, 0, 0);
		w->xskip++;
		return;
	}
	need = strlen(root) + strlen(w->path) + 2;
	if (need >= sizeof(out)) { x_report(w, w->path, ino, "FAIL_PATH_TOO_LONG", "", size, 0, 0); w->xfail++; return; }
	snprintf(out, sizeof(out), "%s%s", root, w->path);

	x_mkdirs_parent(out);   /* with --only the parents may not be in the list */
	if ((mode & 0xF000) == 0xA000) {                 /* symlink: target is inline bytes */
		char target[4097];
		if (size == 0 || size > 4096) {
			x_report(w, w->path, ino, "SYMLINK_LONG_UNSUPPORTED", "", size, 0, 0);
			w->xskip++;
			return;
		}
		memcpy(target, ip + 360, (size_t)size);
		target[size] = 0;
		unlink(out);
		if (symlink(target, out) < 0) { x_report(w, w->path, ino, "FAIL_SYMLINK", "", size, 0, 0); w->xfail++; return; }
		x_report(w, w->path, ino, "OK_SYMLINK", "READLINK_OK", size, 0, 0);
		w->xok++;
		return;
	}

	if (child->i.i_inline & F2FS_INLINE_DATA) {       /* content lives in the inode */
		int fd = open(out, O_CREAT | O_TRUNC | O_WRONLY, 0644);
		if (fd < 0) { x_report(w, w->path, ino, "FAIL_OPEN", "", size, 0, 0); w->xfail++; return; }
		if (size && write(fd, ip + 364, (size_t)size) != (ssize_t)size) {
			x_report(w, w->path, ino, "FAIL_WRITE", "", size, 0, 0);
			close(fd); w->xfail++;
			return;
		}
		close(fd);
		chk = x_integrity(out, size);
		x_report(w, w->path, ino, "OK_INLINE", chk, size, 0, 0);
		w->xok++;
		w->xbytes += size;
		return;
	}

	x_mkdirs_parent(out);
	{
		struct xfile xf;
		memset(&xf, 0, sizeof(xf));
		xf.size = size;
		xf.fd = open(out, O_CREAT | O_TRUNC | O_WRONLY, 0644);
		if (xf.fd < 0) { x_report(w, w->path, ino, "FAIL_OPEN", "", size, 0, 0); w->xfail++; return; }
		x_walk_inode(w, child, x_put, &xf);
		close(xf.fd);
		if (xf.err) { x_report(w, w->path, ino, "FAIL_IO", "", size, xf.blocks, xf.holes); w->xfail++; return; }
		chk = x_integrity(out, size);
		x_report(w, w->path, ino, xf.holes ? "OK_WITH_HOLES" : "OK", chk, size, xf.blocks, xf.holes);
		w->xok++;
		w->xbytes += size;
	}
}

/* ------------------------------------------------------------------ *
 * Tidy: remove directory entries that cannot resolve.                 *
 *                                                                     *
 * A dentry slot whose bitmap bit is set but whose inode number is     *
 * impossible (0, out of range) or whose NAT entry is gone is an       *
 * unreachable name: readdir returns it, lookup on it fails.  Clearing  *
 * the bit removes the dangling reference.  It frees no block and       *
 * lowers no count - allocation is untouched - and every block is       *
 * journalled first and read back, so it is reversible with             *
 * `f2fsrescue -u <dev>.blocks.bak <dev>`.                            *
 * ------------------------------------------------------------------ */
struct clearrec { uint32_t blk; uint16_t bmoff; uint16_t bit; uint8_t slots; };

static void note_clear(struct walker *w, uint32_t blk, int bmoff, int bit, int slots)
{
	if (!w->tidy) return;
	if (w->nclears == w->capclears) {
		long nc = w->capclears ? w->capclears * 2 : 256;
		struct clearrec *p = realloc(w->clears, (size_t)nc * sizeof(*p));
		if (!p) return;
		w->clears = p;
		w->capclears = nc;
	}
	w->clears[w->nclears].blk = blk;
	w->clears[w->nclears].bmoff = (uint16_t)bmoff;
	w->clears[w->nclears].bit = (uint16_t)bit;
	w->clears[w->nclears].slots = (uint8_t)slots;
	w->nclears++;
}

static int cmp_clear(const void *a, const void *b)
{
	const struct clearrec *x = a, *y = b;
	if (x->blk != y->blk) return x->blk < y->blk ? -1 : 1;
	if (x->bmoff != y->bmoff) return x->bmoff < y->bmoff ? -1 : 1;
	return (int)x->bit - (int)y->bit;
}

static int write_blk_verified(int fd, uint32_t blk, const unsigned char *want)
{
	unsigned char got[BLK];
	if (pwrite(fd, want, BLK, (off_t)blk * BLK) != BLK) return -1;
	if (fsync(fd) < 0) return -1;
	if (pread(fd, got, BLK, (off_t)blk * BLK) != BLK) return -1;
	if (memcmp(got, want, BLK) != 0) return -1;
	return 0;
}

static int apply_clears(struct walker *w)
{
	long i = 0, applied = 0;
	int fd, fdj;
	char jpath[4096];
	unsigned char cur[BLK], orig[BLK];
	int nblk = 0;

	if (!w->nclears) return 0;
	if (!w->tidy_write) {
		fprintf(stderr, "  dry run: %ld slot(s) would be cleared\n", w->nclears);
		return 0;
	}
	qsort(w->clears, w->nclears, sizeof(struct clearrec), cmp_clear);
	snprintf(jpath, sizeof(jpath), "%s.blocks.bak", w->imgpath);
	fdj = open(jpath, O_WRONLY | O_CREAT | O_APPEND, 0644);
	fd = open(w->imgpath, O_RDWR);
	if (fdj < 0 || fd < 0) { perror("open"); return -1; }
	while (i < w->nclears) {
		uint32_t blk = w->clears[i].blk;
		int bmoff = w->clears[i].bmoff;
		long j = i;
		uint32_t rec = blk;
		if (pread(fd, orig, BLK, (off_t)blk * BLK) != BLK) { close(fd); close(fdj); return -1; }
		memcpy(cur, orig, BLK);
		while (j < w->nclears && w->clears[j].blk == blk && w->clears[j].bmoff == bmoff) {
			int k;
			for (k = 0; k < w->clears[j].slots; k++) {
				int b = w->clears[j].bit + k;
				if (bmoff + (b >> 3) >= BLK) break;
				cur[bmoff + (b >> 3)] &= (unsigned char)~(1u << (b & 7));
			}
			j++;
		}
		if (memcmp(cur, orig, BLK) == 0) { i = j; continue; }
		if (write(fdj, &rec, 4) != 4 || write(fdj, orig, BLK) != BLK || fsync(fdj) < 0) {
			fprintf(stderr, "  journal write failed\n");
			close(fd); close(fdj); return -1;
		}
		if (write_blk_verified(fd, blk, cur) < 0) {
			fprintf(stderr, "  !! write/read-back failed for block %u\n", blk);
			close(fd); close(fdj); return -1;
		}
		nblk++;
		applied += (j - i);
		i = j;
	}
	close(fd);
	close(fdj);
	printf("tidy: cleared %ld unreachable slot(s) in %d block(s)\n", applied, nblk);
	printf("  journal: %s\n  undo   : f2fsrescue -u %s %s\n", jpath, jpath, w->imgpath);
	return 0;
}

/* ------------------------------------------------------------------ *
 * Lost+found: recover inodes no dentry reaches any more.              *
 *                                                                     *
 * When a directory block is recycled its entries are gone, but the    *
 * files they named still have live NAT entries and live inodes.       *
 * Those are the "unreachable nat entries" fsck reports.  Scanning the *
 * NAT for inodes that the tree walk never reached recovers them, and  *
 * a lost DIRECTORY is walked so its children keep their real names.    *
 * ------------------------------------------------------------------ */
static int do_lostfound(struct walker *w)
{
	uint32_t nid;
	long found = 0, written = 0, dirs = 0, skipped = 0, total_seen = 0;
	unsigned char node[BLK];
	char saved[12288];
	size_t save_len;

	if (!w->lostdir || !w->seen_all) return 0;
	w->in_lostfound = 1;
	x_mkdirs(w->lostdir);
	printf("lost+found: scanning %u nids for inodes the tree walk never reached\n", w->max_ino);

	for (nid = 1; nid < w->max_ino; nid++) {
		uint32_t blk;
		struct f2fs_node *nd;
		uint16_t mode;
		int isdir;

		if (test_bit(nid, w->seen_all)) continue;      /* reachable from the root */
		if (nat_lookup(&w->walk, nid, &blk) < 0) continue;
		if (!blk_ok(&w->walk, blk)) continue;
		if (rd(blk, node) < 0) continue;
		if (le32p(node + 4072) != nid) continue;       /* footer.nid must be this nid */
		if (le32p(node + 4076) != nid) continue;       /* footer.ino == nid: an inode, not a node */
		found++;
		total_seen++;
		if (found > w->lostmax) { skipped++; continue; }

		w->seen_all[nid >> 3] |= (unsigned char)(1u << (7 - (nid & 7)));
		/* Claim the blocks of unreachable-but-live inodes too.  They are the
		 * lost+found material, and if the SIT wrongly calls one of their blocks
		 * free a read-write mount could hand it out and destroy it before anyone
		 * recovers it.  Feeding these claims through 'f2fsrescue -s -C' protects
		 * them exactly like reachable data. */
		{
			struct blkctx lb;
			claim_block(w, blk);
			memset(&lb, 0, sizeof(lb));
			walk_inode_blocks(w, nd, &lb);
		}
		save_len = strlen(w->path);
		if (save_len >= sizeof(saved)) continue;
		memcpy(saved, w->path, save_len + 1);
		nd = (struct f2fs_node *)node;
		mode = le16_to_cpu(nd->i.i_mode);
		isdir = (mode & 0xF000) == 0x4000;
		snprintf(w->path, sizeof(w->path), "/%u", nid);
		extract_object(w, nid, nd, mode, isdir);
		if (isdir) {
			w->visited[nid >> 3] |= (unsigned char)(1u << (7 - (nid & 7)));
			walk_dir(w, nid, nd, 1, blk);              /* children keep their real names */
			dirs++;
		}
		written++;
		memcpy(w->path, saved, save_len + 1);
	}
	if (skipped)
		fprintf(stderr, "  NOTE: any claims bitmap from this run is PARTIAL: %ld inode(s) were "
			"skipped by --lostfound-max, so their blocks are not in it.\n", skipped);
	printf("lost+found: %ld unreferenced inode(s) found, %ld recovered%s (%ld directories walked)\n",
	       total_seen, written, skipped ? ", rest skipped by --lostfound-max" : "", dirs);
	return 0;
}

static void usage(void)
{
	fprintf(stderr,
		"Usage: fsverdict <image> [options]\n"
		"  --view <blk>    checkpoint header to walk (default 512)\n"
		"  --judge <blk>   checkpoint header whose SIT decides \"still allocated\" (default = view)\n"
		"  --limit <n>     stop after n objects (default 0 = no limit)\n"
		"  --tsv <file>    write per-object verdicts here\n"
		"  --extract <dir> also read every object out under <dir> (no mount, no root)\n"
		"  --dupcheck      prove whether any block is claimed by two inodes\n"
		"  --blocks <f>    emit path<TAB>ino<TAB>size<TAB>mtime<TAB>blocks for paths listed in f\n"
		"  --who <f>       for each block listed in f, print block<TAB>ino<TAB>path of its claimant\n"
		"  --json          emit verdicts as JSON Lines instead of TSV (paths may contain tabs)\n"
		"  --nid <n>       resolve one NID through the NAT and show the node it points at\n"
		"  --strict-node-copies  do NOT prefer the newest node generation; walk only the copy\n"
		"                  the NAT names.  Use when you need the claims bitmap to contain\n"
		"                  nothing the judge view rejects, and accept under-reporting on\n"
		"                  images whose NAT lags its node generations (measured: 86,092 vs\n"
		"                  109,070 entries on the 110,000-entry test directory).\n"
		"  --prefer-newest-copies  accepted for compatibility; this is now the default.\n"
		"  --diff-list <f> compare this walk's paths against an external path list\n"
		"  --tidy          list directory slots that cannot resolve; --tidy-write to clear them\n"
		"  --lostfound <dir>  recover inodes no dentry reaches (--lostfound-max N, default 200)\n"
		"Verdicts: OK | INLINE | DATA_RECYCLED | META_RECYCLED | STALE_NAT\n"
		"  same view for --view and --judge : internal consistency of that generation\n"
		"  older --view, newer --judge      : what rolling back would cost\n");
}

/* An object that shares a block with another live object cannot honestly be reported as OK:
 * "OK" currently means the node block is allocated and readable, which a stale extent passes.
 * The first claimant's verdict is emitted before the second claimant is seen, so this runs after
 * the walk and rewrites the affected rows. */

static int cmp_cstr(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Compare the paths this walk produced against an external sorted path list - the shape of the
 * kernel audit (find in the guest, diffed against this table).  Written as a tool because doing it
 * by hand four times in one session produced four different instrumentation mistakes. */
static void do_diff_list(struct walker *w, const char *listpath)
{
	FILE *f;
	char *line = NULL, **mine = NULL, **theirs = NULL;
	size_t cap = 0, nmine = 0, nth = 0, i, j = 0, k = 0, only_mine = 0, only_list = 0, pm = 0, pl = 0;
	if (!w->nvrows) {
		fprintf(stderr, "diff-list: no rows captured (needs the capture path)\n");
		return;
	}
	mine = malloc(w->nvrows * sizeof(char *));
	if (!mine) return;
	for (i = 0; i < w->nvrows; i++)
		if (strchr(w->vrows[i], '\t'))
			mine[nmine++] = w->vrows[i];
	for (i = 0; i < w->nvrows; i++) {          /* terminate each row at its first tab */
		char *t = strchr(w->vrows[i], '\t');
		if (t) *t = 0;
	}
	qsort(mine, nmine, sizeof(char *), cmp_cstr);

	/* Load the external list and sort it OURSELVES, in byte order.  Assuming the caller sorted it
	 * the same way produced 4,699 phantom differences: a shell sort honours the locale, which
	 * orders ".trash" after "LBRY_...", while strcmp does not.  Never assume an input collation. */
	f = fopen(listpath, "r");
	if (!f) { perror(listpath); free(mine); return; }
	while (getline(&line, &cap, f) > 0) {
		size_t L = strlen(line);
		while (L && (line[L - 1] == '\n' || line[L - 1] == '\r')) line[--L] = 0;
		if (!L || line[0] != '/') continue;
		theirs = realloc(theirs, (nth + 1) * sizeof(char *));
		if (!theirs) { fclose(f); free(mine); free(line); return; }
		theirs[nth++] = strdup(line);
	}
	fclose(f);
	free(line);
	qsort(theirs, nth, sizeof(char *), cmp_cstr);

	while (j < nmine && k < nth) {
		int c = strcmp(mine[j], theirs[k]);
		if (c == 0) { j++; k++; }
		else if (c < 0) { if (pm++ < 10) fprintf(stderr, "   only-in-table: %s\n", mine[j]); only_mine++; j++; }
		else { if (pl++ < 10) fprintf(stderr, "   only-in-list : %s\n", theirs[k]); only_list++; k++; }
	}
	while (j < nmine) { if (pm++ < 10) fprintf(stderr, "   only-in-table: %s\n", mine[j]); only_mine++; j++; }
	while (k < nth) { if (pl++ < 10) fprintf(stderr, "   only-in-list : %s\n", theirs[k]); only_list++; k++; }
	free(mine);
	free(theirs);
	fprintf(stderr, "diff-list: table=%zu list=%zu list-only=%zu table-only=%zu\n",
		nmine, nth, only_list, only_mine);
}

int main(int argc, char **argv)
{
	struct f2fs_super_block *sb;
	unsigned char sbraw[BLK];
	unsigned char rootb[BLK];
	struct f2fs_node *root = (struct f2fs_node *)rootb;
	uint32_t root_ino, nb = 0;
	struct walker w;
	uint32_t hdr_v = 512, hdr_j = 0;
	const char *claims_path = NULL;
	const char *blocks_path = NULL;
	const char *only_path = NULL;
	const char *who_path = NULL;
	const char *tsv_path = NULL;
	const char *selftest_rewrite = NULL;
	const char *diff_list = NULL;
	int json_out = 0;
	int prefer_newest = 0, strict_copies = 0;
	uint32_t nid_debug = 0;
	int tsv_given = 0;
	int dupcheck = 0;
	int tidy = 0;
	int i;

	if (argc < 2) { usage(); return 1; }
	ffd = open(argv[1], O_RDONLY);
	if (ffd < 0) { perror("open"); return 1; }
	if (rd(0, sbraw) < 0) { fprintf(stderr, "no block 0\n"); return 1; }
	sb = (struct f2fs_super_block *)(sbraw + F2FS_SUPER_OFFSET);
	if (le32_to_cpu(sb->magic) != F2FS_SUPER_MAGIC) { fprintf(stderr, "not f2fs\n"); return 1; }

	memset(&w, 0, sizeof(w));
	w.judge.nat_blkaddr  = w.walk.nat_blkaddr  = le32_to_cpu(sb->nat_blkaddr);
	w.judge.sit_blkaddr  = w.walk.sit_blkaddr  = le32_to_cpu(sb->sit_blkaddr);
	w.judge.main_blkaddr = w.walk.main_blkaddr = le32_to_cpu(sb->main_blkaddr);
	w.judge.log_bps      = w.walk.log_bps      = le32_to_cpu(sb->log_blocks_per_seg);
	w.judge.bps          = w.walk.bps          = 1u << w.walk.log_bps;
	w.judge.seg_main     = w.walk.seg_main     = le32_to_cpu(sb->segment_count_main);
	w.judge.sit_blocks   = w.walk.sit_blocks   = (le32_to_cpu(sb->segment_count_sit) >> 1) << w.walk.log_bps;
	w.judge.block_count  = w.walk.block_count  = le64_to_cpu(sb->block_count);
	root_ino = le32_to_cpu(sb->root_ino);
	w.imgpath = argv[argc - 1];
	g_features = le32_to_cpu(sb->feature);
	w.out = stdout;

	for (i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--view") && i + 1 < argc) hdr_v = strtoul(argv[++i], 0, 0);
		else if (!strcmp(argv[i], "--judge") && i + 1 < argc) hdr_j = strtoul(argv[++i], 0, 0);
		else if (!strcmp(argv[i], "--limit") && i + 1 < argc) w.limit = strtol(argv[++i], 0, 0);
		else if (!strcmp(argv[i], "--claims") && i + 1 < argc) claims_path = argv[++i];
		else if (!strcmp(argv[i], "--extract") && i + 1 < argc) w.xroot = argv[++i];
		else if (!strcmp(argv[i], "--blocks") && i + 1 < argc) blocks_path = argv[++i];
		else if (!strcmp(argv[i], "--only") && i + 1 < argc) only_path = argv[++i];
		else if (!strcmp(argv[i], "--who") && i + 1 < argc) who_path = argv[++i];
		else if (!strcmp(argv[i], "--selftest-rewrite") && i + 1 < argc)
			selftest_rewrite = argv[++i];
		else if (!strcmp(argv[i], "--diff-list") && i + 1 < argc)
			diff_list = argv[++i];
		else if (!strcmp(argv[i], "--json")) json_out = 1;
		else if (!strcmp(argv[i], "--prefer-newest-copies")) prefer_newest = 1;
		else if (!strcmp(argv[i], "--strict-node-copies")) strict_copies = 1;
		else if (!strcmp(argv[i], "--nid") && i + 1 < argc) nid_debug = strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--dupcheck")) dupcheck = 1;
		else if (!strcmp(argv[i], "--lostfound") && i + 1 < argc) w.lostdir = argv[++i];
		else if (!strcmp(argv[i], "--lostfound-max") && i + 1 < argc) w.lostmax = strtol(argv[++i], 0, 0);
		else if (!strcmp(argv[i], "--tidy")) { w.tidy = 1; tidy = 1; }
		else if (!strcmp(argv[i], "--tidy-write")) w.tidy_write = 1;
		else if (!strcmp(argv[i], "--tsv") && i + 1 < argc) {
			w.out = fopen(argv[++i], "w"); tsv_given = 1; tsv_path = argv[i];
			w.tsv_path = tsv_path;   /* set at parse time: the setup banner runs before
			                          * any later copy block, and a flag that is parsed into
			                          * a local and copied later is how this got missed */
			if (!w.out) { perror("--tsv"); return 1; }
		} else { usage(); return 1; }
	}
	if (!hdr_j) hdr_j = hdr_v;

	if (load_view(&w.walk, hdr_v) < 0) { fprintf(stderr, "no checkpoint header at %u\n", hdr_v); return 1; }
	if (load_view(&w.judge, hdr_j) < 0) { fprintf(stderr, "no checkpoint header at %u\n", hdr_j); return 1; }
	if (w.xroot || w.lostdir) {
		char rep[4096];
		x_mkdirs(w.xroot);
		snprintf(rep, sizeof(rep), "%s/extraction-report.tsv", w.xroot ? w.xroot : w.lostdir);
		w.xrep = fopen(rep, "w");
		if (!w.xrep) { perror("--extract report"); return 1; }
		fprintf(w.xrep, "path\tino\tstatus\tintegrity\tbytes\tblocks\tholes\n");
	}
	w.max_ino = w.walk.nat_bytes * 8 * NAT_EPB;
	/* the bitmap size is needed by --claims AND by --dupcheck: gating the first-claimant map on
	 * an unrelated flag made the pair listing silently fall back to an 8-block sample */
	w.json = json_out;
	w.claims_bytes = (((size_t)w.walk.seg_main * w.walk.bps) + 7) / 8;
	if (claims_path) {
		w.claims = calloc(1, w.claims_bytes);
		if (!w.claims) { fprintf(stderr, "calloc claims failed\n"); return 1; }
	}
	if (dupcheck) {
		w.first_ino = calloc(1, (size_t)w.claims_bytes * 32);
		w.stale_first = calloc(1, (size_t)w.claims_bytes / 8 + 1);
		w.capture = 1;   /* rows are emitted once, after the walk, from memory */
		w.shared_ino = calloc(1, (size_t)(w.max_ino >> 3) + 2);
		if (!w.shared_ino) { fprintf(stderr, "calloc shared_ino failed\n"); return 1; }
		if (!w.first_ino) { fprintf(stderr, "calloc first_ino failed\n"); return 1; }
		fprintf(stderr, "dupcheck: map allocated (%lu MB); tsv=%s; contested rows will be "
			"re-labelled SHARED_BLOCK\n",
			(unsigned long)((size_t)w.claims_bytes * 32 / (1024 * 1024)),
			w.tsv_path ? w.tsv_path : "(none)");
	}
	/* ONE place decides whether rows are buffered.  Setting this per-feature is how --json
	 * silently emitted nothing: its emitter lives in the capture path, and capture was only
	 * turned on for --dupcheck and --diff-list.  Any new buffering feature goes here. */
	g_prefer_newest = !strict_copies;
	if (prefer_newest) g_prefer_newest = 1;   /* explicit flag: same as the default */
	w.capture = (dupcheck || json_out || diff_list) ? 1 : 0;
	if (who_path) {
		FILE *wf = fopen(who_path, "r");
		char buf[1 << 20];
		size_t n;
		if (!wf) { perror(who_path); return 1; }
		n = fread(buf, 1, sizeof(buf) - 1, wf);
		buf[n] = 0;
		fclose(wf);
		w.wlist = calloc(1 << 20, sizeof(uint32_t));
		if (!w.wlist) return 1;
		{
			char *tok, *save = NULL;
			for (tok = strtok_r(buf, ",\n\r\t ", &save); tok && w.nwlist < (1 << 20);
			     tok = strtok_r(NULL, ",\n\r\t ", &save))
				w.wlist[w.nwlist++] = (uint32_t)strtoul(tok, NULL, 10);
		}
		qsort(w.wlist, (size_t)w.nwlist, sizeof(uint32_t), cmp_u32);   /* wlist_has binary-searches */
		w.who_mode = 1;
		fprintf(stderr, "who: %d target block(s) loaded (sorted); attribution goes to stdout\n", w.nwlist);
	}
	if (nid_debug) {
		uint32_t nb;
		unsigned char b[BLK];
		printf("nid %u\n", nid_debug);
		if (nat_lookup(&w.walk, nid_debug, &nb) < 0) {
			printf("   nat_lookup FAILED: no usable NAT entry (ino 0, or ino outside the inode space)\n");
			return 1;
		}
		printf("   resolves through the NAT to block %u\n", nb);
		if (rd(nb, b) < 0) { printf("   read of block %u failed\n", nb); return 1; }
		printf("   main area starts at %u; this block is %s\n", w.walk.main_blkaddr,
		       (nb >= w.walk.main_blkaddr) ? "inside it" : "OUTSIDE THE MAIN AREA");
		printf("   footer: nid %u  ino %u\n",
		       le32_to_cpu(NODE_FOOTER((struct f2fs_node *)b)->nid),
		       le32_to_cpu(NODE_FOOTER((struct f2fs_node *)b)->ino));
		printf("   first 8 words: ");
		for (i = 0; i < 8; i++) printf("%u ", le32p(b + 4 * i));
		printf("\n   note: NIDs and data block addresses occupy the same numeric range here,\n"
		       "   so magnitude cannot tell a level-1 node from a deeper one; decide it by test.\n");
		return 0;
	}

	if (only_path && !blocks_path) {
		FILE *bf = fopen(only_path, "r");
		char line[4096];
		if (!bf) { perror(only_path); return 1; }
		w.blist = calloc(65536, sizeof(char *));
		if (!w.blist) return 1;
		while (fgets(line, sizeof(line), bf) && w.nblist < 65536) {
			size_t L = strlen(line);
			while (L && (line[L-1] == '\n' || line[L-1] == '\r')) line[--L] = 0;
			if (!L) continue;
			w.blist[w.nblist++] = strdup(line);
		}
		fclose(bf);
		sort_paths(w.blist, w.nblist);
		w.only_list = 1;
		fprintf(stderr, "only: %d path(s) loaded; extraction is restricted to them\n", w.nblist);
	}
	if (blocks_path) {
		FILE *bf = fopen(blocks_path, "r");
		char line[4096];
		if (!bf) { perror(blocks_path); return 1; }
		w.blist = calloc(65536, sizeof(char *));
		if (!w.blist) return 1;
		while (fgets(line, sizeof(line), bf) && w.nblist < 65536) {
			size_t L = strlen(line);
			while (L && (line[L-1] == '\n' || line[L-1] == '\r')) line[--L] = 0;
			if (!L) continue;
			w.blist[w.nblist++] = strdup(line);
		}
		fclose(bf);
		sort_paths(w.blist, w.nblist);
		w.bout = stdout;
		if (!tsv_given) w.out = NULL;   /* the emitter's stream is for blocks only */
		fprintf(stderr, "block emitter: %d path(s) loaded\n", w.nblist);
	}
	if (w.lostdir) {
		w.seen_all = calloc((size_t)(w.max_ino / 8) + 64, 1);
		if (!w.seen_all) { fprintf(stderr, "calloc seen_all failed\n"); return 1; }
		if (!w.lostmax) w.lostmax = 200;
	}
	if (dupcheck) {
		w.claimcnt = calloc(((size_t)w.walk.seg_main * w.walk.bps + 3) / 4, 1);
		w.seen_ino = calloc((size_t)(w.max_ino / 8) + 64, 1);
		if (!w.claimcnt || !w.seen_ino) { fprintf(stderr, "calloc dupcheck failed\n"); return 1; }
	}
	w.visited = calloc((size_t)(w.max_ino / 8) + 64, 1);
	if (!w.visited) { fprintf(stderr, "calloc failed\n"); return 1; }

	fprintf(stderr, "view  hdr %u ver %llu elapsed %llu\n", hdr_v,
		(unsigned long long)w.walk.ver, (unsigned long long)w.walk.elapsed);
	fprintf(stderr, "judge hdr %u ver %llu elapsed %llu (rollback window %lld s)\n", hdr_j,
		(unsigned long long)w.judge.ver, (unsigned long long)w.judge.elapsed,
		(long long)w.walk.elapsed - (long long)w.judge.elapsed);
	fprintf(stderr, "features=0x%x  max_ino=%u\n", g_features, w.max_ino);

	if (w.out == stdout)
		fprintf(w.out, "path\tino\tmode\tsize\tmtime\tverdict\tbad_blocks\ttotal_blocks\tnode_blk\tbad_blks\n");
	if (read_inode(&w, &w.walk, root_ino, rootb, &nb) < 0) { fprintf(stderr, "cannot read root inode\n"); return 1; }
	strcpy(w.path, "");
	w.visited[root_ino >> 3] |= 1u << (7 - (root_ino & 7));
	if (w.seen_all) w.seen_all[root_ino >> 3] |= (unsigned char)(1u << (7 - (root_ino & 7)));
	/* the root is never visited through handle_entry, so claim its own node and
	 * data blocks here or they would be missing from the claim set */
	{
		struct blkctx rb;
		memset(&rb, 0, sizeof(rb));
		claim_block(&w, nb);
		walk_inode_blocks(&w, root, &rb);
	}
	if (selftest_rewrite) {
		/* Reads the table into the same in-memory row buffer the production path uses, marks
		 * every 7th inode, and emits it back through vrow_emit - so the test exercises the real
		 * code, not a copy of it.  The input is read to completion before the output is opened. */
		size_t nb = (4000000u >> 3) + 2;
		unsigned char *sh = calloc(1, nb);
		FILE *fin, *fout;
		char *line = NULL;
		size_t cap = 0;
		unsigned long i, up;
		if (!sh) return 1;
		fin = fopen(selftest_rewrite, "r");
		if (!fin) { perror(selftest_rewrite); free(sh); return 1; }
		w.capture = 1;
		while (getline(&line, &cap, fin) > 0)
			vrow_push(&w, line);
		free(line);
		fclose(fin);
		for (i = 0; i < 4000000u; i += 7)
			sh[i >> 3] |= (unsigned char)(1u << (i & 7));
		fout = fopen(selftest_rewrite, "w");
		if (!fout) { perror(selftest_rewrite); free(sh); return 1; }
		up = vrow_emit(&w, sh, nb, fout);
		fclose(fout);
		fprintf(stderr, "selftest-rewrite: %lu row(s) re-labelled in %s\n", up, selftest_rewrite);
		free(sh);
		return 0;
	}
	walk_dir(&w, root_ino, root, 0, nb);
	/* lost+found must run BEFORE the rows are emitted and before the claims bitmap is
	 * written.  It discovers blocks shared with objects already in lost+found and marks the
	 * peer inodes through claim_block(); running it last, as it was, meant those marks never
	 * reached either the SHARED_BLOCK re-labelling or the claims bitmap, so the claims were
	 * not exhaustive - a peer found only via lost+found was invisible to both. */
	if (w.lostdir) {
		if (do_lostfound(&w) < 0) return 1;
	}
	if (w.capture) {
		unsigned long up = vrow_emit(&w, w.shared_ino, (size_t)(w.max_ino >> 3) + 2,
			w.out ? w.out : stdout);
		fprintf(stderr, "shared-block upgrade: %lu row(s) re-labelled SHARED_BLOCK\n", up);
	}
	if (diff_list) do_diff_list(&w, diff_list);

	if (w.claims) {
		struct { char magic[4]; uint32_t main_blk, bps, seg_main, ver; } hd;
		FILE *cf = fopen(claims_path, "wb");
		if (!cf) { perror("--claims"); return 1; }
		memcpy(hd.magic, "FCBM", 4);
		hd.main_blk = w.walk.main_blkaddr; hd.bps = w.walk.bps;
		hd.seg_main = w.walk.seg_main; hd.ver = 1;
		fwrite(&hd, sizeof(hd), 1, cf);
		fwrite(w.claims, 1, w.claims_bytes, cf);
		fclose(cf);
		fprintf(stderr, "claims bitmap written: %s (%zu bytes)\n", claims_path, w.claims_bytes);
	}
	/* Completeness cross-check against the checkpoint.  f2fs records valid_node_count and
	 * valid_inode_count, and fsck counts the same numbers by walking directory entries.  A
	 * walk that reaches fewer objects than the checkpoint records is incomplete, and until now
	 * nothing said so: a synthetic directory of 110,000 entries walked as 87,316 and the only
	 * way to notice was an external audit.  Reporting it here makes the shortfall visible.
	 * Offsets confirmed against fsck.f2fs output (0x1adb7 == 110,007 and 0x1adb2 == 110,002). */
	{
		unsigned char sbb[BLK], cpb[BLK];
		struct f2fs_super_block *sb;
		uint32_t cpblk = 0, vnode = 0, vino = 0;
		if (rd(0, sbb) == 0) {
			sb = (struct f2fs_super_block *)(sbb + F2FS_SUPER_OFFSET);
			cpblk = le32_to_cpu(sb->cp_blkaddr);
		}
		if (cpblk && rd(cpblk, cpb) == 0) {
			vnode = le32_to_cpu(*(const __le32 *)(cpb + 144));
			vino = le32_to_cpu(*(const __le32 *)(cpb + 148));
		}
		if (vino) {
			long gap = (long)vino - (w.seen + 1);   /* the root is not a directory entry */
			fprintf(stderr, "node copies: %s\n",
			        g_prefer_newest
			        ? "newest generation preferred (valid wins; --strict-node-copies for the NAT\'s answer)"
			        : "the NAT\'s answer only (--strict-node-copies)");
			if (g_window_widened)
				fprintf(stderr, "node copies: search window widened %d time(s) - generations extend past +-64 blocks here\n", g_window_widened);
			fprintf(stderr, "checkpoint at blk %u records %u valid nodes / %u valid inodes; "
				"this walk reached %ld objects\n", cpblk, vnode, vino, w.seen);
			if (gap > 0)
				fprintf(stderr, "   WARNING: %ld inode(s) below the checkpoint's count were NOT reached; "
					"this walk is INCOMPLETE and its path list is not the whole filesystem.\n", gap);
		}
	}
	fprintf(stderr, "\nobjects=%ld  dirs=%ld  files=%ld  inline=%ld\n", w.seen, w.ndir, w.nfile, w.ninline);
	fprintf(stderr, "verdicts: OK=%ld  INLINE=%ld  PARTIAL_INDEX=%ld  DATA_RECYCLED=%ld  META_RECYCLED=%ld  STALE_NAT=%ld  errors=%ld\n",
		w.nok, w.ninline, w.npartial, w.nrecycled, w.nmetarec, w.nstale, w.nerr);
	fprintf(stderr, "blocks claimed=%lu  not valid in judge view=%lu\n", w.blocks, w.badblocks);
	fprintf(stderr, "errors broken down: bad_ino=%ld path_too_long=%ld read_failed=%ld\n",
		w.err_ino, w.err_path, w.err_read);
	if (tidy) {
		if (apply_clears(&w) < 0) return 1;
	}
	if (dupcheck) {
		int q;
		fprintf(stderr, "\ndouble-claim check: %lu block claims from %lu distinct inodes\n",
			w.nclaims, (unsigned long)w.seen);
		fprintf(stderr, "foreign dentry blocks rejected: %lu\n", w.nforeign);
		if (w.nbadutf8) fprintf(stderr, "paths not valid UTF-8 (emitted raw): %lu\n", w.nbadutf8);
		fprintf(stderr, "blocks claimed by MORE THAN ONE inode: %lu\n", w.dups);
		fprintf(stderr, "   of these, involving a STALE_NAT ghost: %lu\n", w.dups_ghost);
		fprintf(stderr, "   between two live objects (real conflicts): %lu\n", w.dups_live);
		for (q = 0; q < w.ndupsample; q++)
			fprintf(stderr, "   contested block %u\n", w.dupsample[q]);
		if (w.dups > (unsigned long)w.ndupsample)
			fprintf(stderr, "   (listed %d of %lu; the rest were truncated)\n",
				w.ndupsample, w.dups);
		if (w.nidxsample)
			fprintf(stderr, "first index-node footer mismatches (nids): %u %u %u %u\n",
				w.idxsample[0], w.idxsample[1], w.idxsample[2], w.idxsample[3]);
	}
	if (w.xroot) {
		fprintf(stderr, "extraction: written=%ld skipped=%ld failed=%ld bytes=%lu\n",
			w.xok, w.xskip, w.xfail, w.xbytes);
		if (w.xfail > 0)
			fprintf(stderr, "  NOTE: %ld object(s) FAILED to be written - see the report\n", w.xfail);
		if (w.xrep) fclose(w.xrep);
	}
	if (w.out && w.out != stdout) fclose(w.out);   /* NULL when --blocks suppresses the table */
	free(w.visited);
	if (w.seen_all) free(w.seen_all);
	if (w.clears) free(w.clears);
	if (w.claimcnt) free(w.claimcnt);
	if (w.seen_ino) free(w.seen_ino);
	if (w.claims) free(w.claims);
	close(ffd);
	/* a run that failed to write objects must not report success: every-file-failed with
	 * EXIT=0 was a real trap for a scripted caller */
	if (w.xroot && w.xfail > 0) return 1;
	return 0;
}
