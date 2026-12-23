// SPDX-License-Identifier: GPL-2.0
/* fsprobe: validate the f2fs cross-view reader against known ground truth
 *
 * Everything the header defines via F2FS_BLKSIZE is unusable standalone (it
 * expands to c.blksize), so the block-size-dependent constants are derived here.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include "f2fs_fs.h"

#define BLK 4096
#define NAT_EPB        (BLK / (int)sizeof(struct f2fs_nat_entry))
#define SIT_EPB        (BLK / (int)sizeof(struct f2fs_sit_entry))
#define ADDRS_PER_INO  923                                   /* (4096-360-20-24)/4 */
#define ADDRS_PER_BLK  ((BLK - (int)sizeof(struct node_footer)) / 4)   /* 1018 */
#define NIDS_PER_BLK   ((BLK - (int)sizeof(struct node_footer)) / 4)   /* 1018 */
/* dentry block layout, NR_DENTRY_IN_BLOCK also derives from F2FS_BLKSIZE */
#define SIZE_OF_DIR_ENTRY 11
#define NR_DENTRY         214
#define DENT_BITMAP_SIZE  27
#define DENT_RESERVED     3
#define DENT_ENTRY_OFF    (DENT_BITMAP_SIZE + DENT_RESERVED)
#define DENT_NAME_OFF     (DENT_ENTRY_OFF + NR_DENTRY * SIZE_OF_DIR_ENTRY)

struct de {
	uint32_t hash;
	uint32_t ino;
	uint16_t name_len;
	uint8_t  file_type;
} __attribute__((packed));
/* F2FS_NODE_FOOTER() also goes through F2FS_BLKSIZE (= c.blksize), so derive it */
#define NODE_FOOTER(blk) ((struct node_footer *) \
	((unsigned char *)(blk) + BLK - (int)sizeof(struct node_footer)))

static int ffd = -1;

static int rd(uint32_t blk, void *buf)
{
	return pread(ffd, buf, BLK, (off_t)blk * BLK) == BLK ? 0 : -1;
}
static int test_bit(unsigned nr, const unsigned char *p)
{
	return (p[nr >> 3] >> (7 - (nr & 7))) & 1;
}

struct view {
	uint32_t nat_blkaddr, sit_blkaddr, main_blkaddr, bps, log_bps, seg_main, sit_blocks;
	uint32_t sit_bytes, nat_bytes;
	const unsigned char *sit_bm, *nat_bm;
	unsigned char sit_buf[4096], nat_buf[4096];   /* the CP buffer is reused, so copy */
};

/* A view is exactly one checkpoint header: its version bitmaps select which
 * physical SIT/NAT copies are authoritative for that generation. */
static int load_view(struct view *v, uint32_t hdr_blk, uint64_t *ver, uint64_t *elapsed)
{
	unsigned char cpraw[BLK];
	struct f2fs_checkpoint *cp;
	if (rd(hdr_blk, cpraw) < 0) return -1;
	cp = (struct f2fs_checkpoint *)cpraw;
	v->sit_bytes = le32_to_cpu(cp->sit_ver_bitmap_bytesize);
	v->nat_bytes = le32_to_cpu(cp->nat_ver_bitmap_bytesize);
	if (v->sit_bytes > sizeof(v->sit_buf) || v->nat_bytes > sizeof(v->nat_buf)) return -1;
	memcpy(v->sit_buf, cp->sit_nat_version_bitmap, v->sit_bytes);
	memcpy(v->nat_buf, cp->sit_nat_version_bitmap + v->sit_bytes, v->nat_bytes);
	v->sit_bm = v->sit_buf;
	v->nat_bm = v->nat_buf;
	*ver = le64_to_cpu(cp->checkpoint_ver);
	*elapsed = le64_to_cpu(cp->elapsed_time);
	return 0;
}

static uint32_t nat_addr(const struct view *v, uint32_t nid)
{
	uint32_t block_off = nid / NAT_EPB;
	uint32_t seg_off   = block_off >> v->log_bps;
	uint32_t a = v->nat_blkaddr + (seg_off << v->log_bps << 1)
	           + (block_off & ((1u << v->log_bps) - 1));
	if (test_bit(block_off, v->nat_bm)) a += v->bps;
	return a;
}
static uint32_t sit_addr(const struct view *v, uint32_t segno)
{
	uint32_t off = segno / SIT_EPB;
	uint32_t a = v->sit_blkaddr + off;
	if (test_bit(off, v->sit_bm)) a += v->sit_blocks;
	return a;
}
static int nat_lookup(const struct view *v, uint32_t nid, uint32_t *node_blk)
{
	unsigned char b[BLK];
	uint32_t a = nat_addr(v, nid), idx = nid % NAT_EPB;
	struct f2fs_nat_entry *e;
	if (rd(a, b) < 0) return -1;
	e = (struct f2fs_nat_entry *)(b + idx * sizeof(struct f2fs_nat_entry));
	*node_blk = le32_to_cpu(e->block_addr);
	return 0;
}
static int sit_valid(const struct view *v, uint32_t blk, unsigned *vblocks, unsigned *pop)
{
	unsigned char b[BLK];
	uint32_t rel;
	struct f2fs_sit_entry *e;
	int i, c = 0;
	if (blk < v->main_blkaddr) return -1;
	rel = blk - v->main_blkaddr;
	if (rd(sit_addr(v, rel / v->bps), b) < 0) return -1;
	e = (struct f2fs_sit_entry *)(b + ((rel / v->bps) % SIT_EPB) * sizeof(struct f2fs_sit_entry));
	for (i = 0; i < SIT_VBLOCK_MAP_SIZE; i++)
		c += __builtin_popcount((unsigned)e->valid_map[i]);
	if (vblocks) *vblocks = le16_to_cpu(e->vblocks) & SIT_VBLOCKS_MASK;
	if (pop) *pop = c;
	return test_bit(rel % v->bps, e->valid_map);
}

int main(int argc, char **argv)
{
	unsigned char sbraw[BLK], node[BLK];
	struct f2fs_super_block *sb;
	struct f2fs_node *nd;
	struct f2fs_inode *ino;
	struct view v;
	uint32_t hdr_blk = 512, node_blk = 0, root_ino;
	uint64_t blk_count, hdr_ver = 0, hdr_elapsed = 0;
	int i;

	if (argc < 2) { fprintf(stderr, "usage: fsprobe <img> [cp_header_blk]\n"); return 1; }
	if (argc > 2) hdr_blk = (uint32_t)strtoul(argv[2], 0, 0);
	ffd = open(argv[1], O_RDONLY);
	if (ffd < 0) { perror("open"); return 1; }

	if (rd(0, sbraw) < 0) { fprintf(stderr, "no block 0\n"); return 1; }
	sb = (struct f2fs_super_block *)(sbraw + F2FS_SUPER_OFFSET);
	if (le32_to_cpu(sb->magic) != F2FS_SUPER_MAGIC) { fprintf(stderr, "not f2fs\n"); return 1; }
	blk_count = le64_to_cpu(sb->block_count);
	root_ino  = le32_to_cpu(sb->root_ino);
	v.nat_blkaddr  = le32_to_cpu(sb->nat_blkaddr);
	v.sit_blkaddr  = le32_to_cpu(sb->sit_blkaddr);
	v.main_blkaddr = le32_to_cpu(sb->main_blkaddr);
	v.log_bps      = le32_to_cpu(sb->log_blocks_per_seg);
	v.bps          = 1u << v.log_bps;
	v.seg_main     = le32_to_cpu(sb->segment_count_main);
	v.sit_blocks   = (le32_to_cpu(sb->segment_count_sit) >> 1) << v.log_bps;
	printf("geometry: block_count=%llu root_ino=%u nat=%u sit=%u main=%u bps=%u seg_main=%u sit_blocks=%u\n",
	       (unsigned long long)blk_count, root_ino, v.nat_blkaddr, v.sit_blkaddr,
	       v.main_blkaddr, v.bps, v.seg_main, v.sit_blocks);
	printf("derived: sizeof(nat)=%zu NAT_EPB=%d | sizeof(sit)=%zu SIT_EPB=%d | ADDRS_PER_BLK=%d NR_DENTRY=%d\n",
	       sizeof(struct f2fs_nat_entry), NAT_EPB, sizeof(struct f2fs_sit_entry), SIT_EPB,
	       ADDRS_PER_BLK, NR_DENTRY);

	if (load_view(&v, hdr_blk, &hdr_ver, &hdr_elapsed) < 0) { fprintf(stderr, "no cp header\n"); return 1; }
	printf("header blk %u: ver=%llu elapsed=%llu sit_bm=%uB nat_bm=%uB\n",
	       hdr_blk, (unsigned long long)hdr_ver, (unsigned long long)hdr_elapsed,
	       v.sit_bytes, v.nat_bytes);

	if (nat_lookup(&v, root_ino, &node_blk) < 0) { fprintf(stderr, "nat read fail\n"); return 1; }
	printf("NAT[%u] -> node blk %u\n", root_ino, node_blk);
	if (rd(node_blk, node) < 0) { fprintf(stderr, "node read fail\n"); return 1; }
	nd = (struct f2fs_node *)node;
	printf("  footer: nid=%u ino=%u flag=0x%x cp_ver=%llu  %s\n",
	       le32_to_cpu(NODE_FOOTER(nd)->nid), le32_to_cpu(NODE_FOOTER(nd)->ino),
	       le32_to_cpu(NODE_FOOTER(nd)->flag),
	       (unsigned long long)le64_to_cpu(NODE_FOOTER(nd)->cp_ver),
	       le32_to_cpu(NODE_FOOTER(nd)->nid) == root_ino ? "IDENTITY OK" : "STALE NAT");
	ino = &nd->i;
	printf("  i_mode=0x%x i_links=%u i_size=%llu i_blocks=%llu i_addr[0]=%u i_nid[0]=%u\n",
	       le16_to_cpu(ino->i_mode), le32_to_cpu(ino->i_links),
	       (unsigned long long)le64_to_cpu(ino->i_size),
	       (unsigned long long)le64_to_cpu(ino->i_blocks),
	       le32_to_cpu(ino->i_addr[0]),
	       le32_to_cpu(((struct f2fs_inode_nids *)(&ino->i_addr[ADDRS_PER_INO]))->i_nid[0]));
	printf("  dump.f2fs says: i_mode=0x41ed i_links=3 i_size=4096 i_addr[0]=1029637\n");

	{
		unsigned vb = 0, pop = 0;
		uint32_t db = le32_to_cpu(ino->i_addr[0]);
		int r = sit_valid(&v, db, &vb, &pop);
		printf("  SIT lookup for data blk %u (seg %u): bit=%d entry_vblocks=%u popcount=%u\n",
		       db, (db - v.main_blkaddr) / v.bps, r, vb, pop);
	}
	{
		unsigned char db[BLK];
		uint32_t db_blk = le32_to_cpu(ino->i_addr[0]);
		struct de *des;
		unsigned char (*names)[8];
		if (rd(db_blk, db) < 0) { fprintf(stderr, "dentry read fail\n"); return 1; }
		des = (struct de *)(db + DENT_ENTRY_OFF);
		names = (unsigned char (*)[8])(db + DENT_NAME_OFF);
		printf("  dentries in blk %u:\n", db_blk);
		for (i = 0; i < NR_DENTRY; i++) {
			uint16_t nl = des[i].name_len;
			uint32_t di = des[i].ino;
			int k, trail = 0;
			if (!nl && !di) continue;
			for (k = (int)nl - 1; k >= 0 && names[i][k] == 0; k--) trail++;
			printf("     slot %3d ino=%-10u name_len=%-3u type=%u name=\"", i, di, nl, des[i].file_type);
			for (k = 0; k < (int)nl - trail; k++) putchar(names[i][k]);
			printf("\" (trailing NULs %d)\n", trail);
		}
	}

	/* --- cross-view verdict: is the older view's pointer still trustworthy? --- */
	if (argc > 3) {
		uint32_t hdrB = (uint32_t)strtoul(argv[3], 0, 0), nbB = 0;
		unsigned char nb[BLK];
		struct f2fs_node *ndB;
		struct view b;
		uint64_t bv = 0, be = 0;
		unsigned vb = 0, pop = 0;
		int sv;
		memcpy(&b, &v, sizeof(b));          /* inherit geometry, replace bitmaps */
		if (load_view(&b, hdrB, &bv, &be) < 0) { fprintf(stderr, "no cp header at %u\n", hdrB); return 1; }
		printf("\n=== view B (hdr %u ver %llu) vs view A (hdr %u ver %llu) ===\n",
		       hdrB, (unsigned long long)bv, hdr_blk, (unsigned long long)hdr_ver);
		printf("  rollback window = %.0f s of mounted time\n", (double)(hdr_elapsed - be));
		if (nat_lookup(&b, root_ino, &nbB) < 0) { fprintf(stderr, "B nat read fail\n"); return 1; }
		printf("  inode %u node blk: A=%u  B=%u  %s\n", root_ino, node_blk, nbB,
		       nbB == node_blk ? "SAME (nothing moved)" : "MOVED (wandering tree)");
		if (nbB != node_blk) {
			if (rd(nbB, nb) < 0) { fprintf(stderr, "B node read fail\n"); return 1; }
			ndB = (struct f2fs_node *)nb;
			printf("  B's node blk %u holds now: footer nid=%u ino=%u -> %s\n", nbB,
			       le32_to_cpu(NODE_FOOTER(ndB)->nid), le32_to_cpu(NODE_FOOTER(ndB)->ino),
			       le32_to_cpu(NODE_FOOTER(ndB)->nid) == root_ino ? "still the same inode" : "REUSED by another node");
			sv = sit_valid(&v, nbB, &vb, &pop);
			printf("  in view A's SIT that block is %s (entry vblocks=%u popcount=%u)\n",
			       sv == 1 ? "still VALID (not recycled)" : sv == 0 ? "INVALID/free -> RECYCLED" : "out of range",
			       vb, pop);
		}
	}
	close(ffd);
	return 0;
}
