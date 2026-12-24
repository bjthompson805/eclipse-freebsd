/*
 * apfsinfo: list the volumes of an APFS container, read-only, for the
 * installer's choice of target partitions (it refuses a container that
 * holds macOS: a System, Data, Preboot or Recovery volume).
 *
 *   apfsinfo /dev/nda0p4
 *
 * prints one line per volume, "role name" (the role in hex, 0 for none),
 * and exits 0; exits 1 if the partition is not an APFS container it can
 * read, 2 on usage errors.
 *
 * It follows Apple's APFS reference: the newest container superblock in
 * the checkpoint descriptor area, the container's object map (a B-tree of
 * fixed-size keys and values, descended to its leaves), and each volume
 * superblock it maps (apfs_volname, apfs_role). Only what that needs.
 */

#include <sys/types.h>

#include <err.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NX_MAGIC 0x4253584e   /* "NXSB" */
#define APFS_MAGIC 0x42535041 /* "APSB" */
#define MAX_FS 100

static int fd;
static uint32_t bsize = 4096;

static uint16_t
le16(const uint8_t *p)
{
	return (p[0] | p[1] << 8);
}

static uint32_t
le32(const uint8_t *p)
{
	return (p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24);
}

static uint64_t
le64(const uint8_t *p)
{
	return (le32(p) | (uint64_t)le32(p + 4) << 32);
}

static int
readblk(uint64_t paddr, uint8_t *buf)
{
	return (pread(fd, buf, bsize, (off_t)(paddr * bsize)) == (ssize_t)bsize ? 0 : -1);
}

/* Fletcher-64 as APFS uses it: the first 8 bytes hold the checksum. */
static int
cksum_ok(const uint8_t *b)
{
	uint64_t s1 = 0, s2 = 0, m = 0xffffffff;

	for (uint32_t i = 8; i < bsize; i += 4) {
		s1 = (s1 + le32(b + i)) % m;
		s2 = (s2 + s1) % m;
	}
	uint64_t c1 = m - ((s1 + s2) % m), c2 = m - ((s1 + c1) % m);
	return ((c2 << 32 | c1) == le64(b));
}

/*
 * Look @oid up in the object map B-tree rooted at @node (fixed-size keys
 * <oid, xid> and values <flags, size, paddr>), the newest entry with an xid
 * not above @xid. Returns the physical address, or 0.
 */
static uint64_t
omap_lookup(uint64_t node, uint64_t oid, uint64_t xid, int depth)
{
	uint8_t *b = malloc(bsize);
	uint64_t found = 0, best_xid = 0;

	if (b == NULL || depth > 8 || readblk(node, b) != 0 || !cksum_ok(b))
		goto out;

	uint16_t flags = le16(b + 32), level = le16(b + 34);
	uint32_t nkeys = le32(b + 36);
	uint16_t toc_off = le16(b + 40), toc_len = le16(b + 42);
	uint32_t keys = 56 + toc_off + toc_len;
	/* The root node ends with the 40-byte btree_info. */
	uint32_t vals_end = (flags & 1) ? bsize - 40 : bsize;

	if (!(flags & 4)) /* omap trees use fixed-size entries */
		goto out;
	for (uint32_t i = 0; i < nkeys; i++) {
		const uint8_t *t = b + 56 + toc_off + i * 4;
		uint32_t k = keys + le16(t), v = le16(t + 2);
		if (k + 16 > bsize || v > vals_end)
			goto out;
		uint64_t koid = le64(b + k), kxid = le64(b + k + 8);

		if (level > 0) {
			/* Index node: values are child addresses; take the last key <= oid. */
			if (koid > oid)
				break;
			if (vals_end - v + 8 > bsize)
				goto out;
			uint64_t child = le64(b + vals_end - v);
			if (i + 1 < nkeys) {
				const uint8_t *nt = b + 56 + toc_off + (i + 1) * 4;
				if (le64(b + keys + le16(nt)) <= oid)
					continue;
			}
			found = omap_lookup(child, oid, xid, depth + 1);
			goto out;
		}
		if (koid == oid && kxid <= xid && kxid >= best_xid) {
			best_xid = kxid;
			found = le64(b + vals_end - v + 8);
		}
	}
out:
	free(b);
	return (found);
}

int
main(int argc, char **argv)
{
	uint8_t *b, *nx, *sb;

	if (argc != 2) {
		fprintf(stderr, "usage: apfsinfo partition\n");
		return (2);
	}
	if ((fd = open(argv[1], O_RDONLY)) < 0)
		err(1, "%s", argv[1]);
	b = malloc(65536);
	nx = malloc(65536);
	sb = malloc(65536);
	if (b == NULL || nx == NULL || sb == NULL)
		return (1);

	/* Block 0 names the block size and the checkpoint descriptor area. */
	if (pread(fd, nx, 4096, 0) != 4096 || le32(nx + 32) != NX_MAGIC)
		return (1);
	bsize = le32(nx + 36);
	if (bsize < 4096 || bsize > 65536 || readblk(0, nx) != 0 || !cksum_ok(nx))
		return (1);

	/* The newest valid superblock in the (contiguous) descriptor area. */
	uint32_t xp_blocks = le32(nx + 104);
	uint64_t xp_base = le64(nx + 112);
	if (!(xp_blocks & 0x80000000) && xp_blocks < 100000) {
		for (uint32_t i = 0; i < xp_blocks; i++) {
			if (readblk(xp_base + i, b) != 0 || le32(b + 32) != NX_MAGIC || !cksum_ok(b))
				continue;
			if (le64(b + 16) > le64(nx + 16))
				memcpy(nx, b, bsize);
		}
	}

	uint64_t xid = le64(nx + 16);
	uint64_t omap = le64(nx + 160);
	uint32_t max_fs = le32(nx + 180);
	if (readblk(omap, b) != 0 || !cksum_ok(b))
		return (1);
	uint64_t tree = le64(b + 48); /* om_tree_oid */

	int nvol = 0;
	for (uint32_t i = 0; i < max_fs && i < MAX_FS; i++) {
		uint64_t oid = le64(nx + 184 + 8 * i);
		if (oid == 0)
			continue;
		uint64_t paddr = omap_lookup(tree, oid, xid, 0);
		if (paddr == 0 || readblk(paddr, sb) != 0 || le32(sb + 32) != APFS_MAGIC ||
		    !cksum_ok(sb))
			return (1);
		char name[257];
		memcpy(name, sb + 704, 256);
		name[256] = '\0';
		printf("%x %s\n", le16(sb + 964), name);
		nvol++;
	}
	return (nvol > 0 ? 0 : 1);
}
