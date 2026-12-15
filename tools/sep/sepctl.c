/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * sepctl: drive apple_sep(4), the read-only Secure Enclave driver.
 *
 *   sepctl load [DEVICE]  find the xART gigalocker (the .gl file of the
 *                         xART volume in the iBootSystemContainer APFS
 *                         container, found by GPT name if no DEVICE),
 *                         check it, hand the driver a snapshot of it
 *   sepctl start          register with the enclave (once per boot!)
 *   sepctl status         the driver's dev.apple_sep.0 sysctls
 *   sepctl entropy [N]    N (<= 16) random words from the enclave
 *   sepctl pnon OP [FILE] a header-only boot-policy read (0x26 = the OIC,
 *                         0x36 = the booted LocalPolicy, 0x0e = the blessed
 *                         nonce digest): the reply as hex, or into FILE
 *   sepctl syskey TYPE GEN [FILE]
 *                         a system key's public half from the key store
 *                         (mobileactivationd's OIK is type 6, generation 2)
 *
 * The disk is opened read-only. The APFS walk follows aurora's
 * xart_apfs.rs: every object's Fletcher-64 is checked, the newest valid
 * checkpoint superblock, the container and volume object maps (single
 * fixed leaves), exactly one volume with the xART role, its root tree
 * (a single leaf), exactly one *.gl in its root directory, and its one
 * unencrypted 6 MiB extent. Anything else is refused.
 */

#include <sys/param.h>
#include <sys/disk.h>
#include <sys/endian.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sysctl.h>

#include <err.h>
#include <fcntl.h>
#include <libgeom.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <arm64/apple/apple_sep.h>

#define	BS		4096
#define	SEPDEV		"/dev/apple_sep0"
#define	PARTNAME	"iBootSystemContainer"
#define	ROLE_XART	0x100

static int	disk = -1;
static off_t	disksize;

static uint64_t
fletcher64(const uint8_t *b)
{
	const uint64_t m = 0xffffffff;
	uint64_t lo = 0, hi = 0, c1, c2;
	int i;

	for (i = 8; i < BS; i += 4) {
		lo = (lo + le32dec(b + i)) % m;
		hi = (hi + lo) % m;
	}
	c1 = m - ((lo + hi) % m);
	c2 = m - ((lo + c1) % m);
	return (c2 << 32 | c1);
}

/* Page-aligned reads: raw devices take whole sectors only. */
static void *
readat(off_t off, size_t len)
{
	void *p;

	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON, -1, 0);
	if (p == MAP_FAILED)
		err(1, "mmap");
	if (off < 0 || off + (off_t)len > disksize ||
	    pread(disk, p, len, off) != (ssize_t)len)
		err(1, "read %zu bytes at %#jx", len, (intmax_t)off);
	return (p);
}

static void
release(void *p, size_t len)
{

	munmap(p, len);
}

static uint8_t *
object(uint64_t paddr, bool check)
{
	uint8_t *b = readat((off_t)paddr * BS, BS);

	if (check && le64dec(b) != fletcher64(b))
		errx(1, "block %#jx: bad checksum", (uintmax_t)paddr);
	return (b);
}

struct entry {
	const uint8_t	*k, *v;
	unsigned	klen, vlen;
};

/* The entries of a single-leaf B-tree node (fixed: 16-byte k and v). */
static int
leaf(const uint8_t *n, bool fixed, struct entry *e, int max)
{
	unsigned flags = le16dec(n + 32), level = le16dec(n + 34);
	unsigned nkeys = le32dec(n + 36), toff = le16dec(n + 40);
	unsigned tlen = le16dec(n + 42), kstart, vend, i;
	const uint8_t *t;

	if (level != 0 || ((flags & 4) != 0) != fixed || nkeys > 512 ||
	    (int)nkeys > max)
		errx(1, "unsupported B-tree node (flags %#x level %u, %u keys)",
		    flags, level, nkeys);
	kstart = 56 + toff + tlen;
	vend = BS - ((flags & 1) ? 40 : 0);
	for (i = 0; i < nkeys; i++) {
		t = n + 56 + toff + i * (fixed ? 4 : 8);
		if (fixed) {
			e[i].k = n + kstart + le16dec(t);
			e[i].klen = 16;
			e[i].v = n + vend - le16dec(t + 2);
			e[i].vlen = 16;
		} else {
			e[i].k = n + kstart + le16dec(t);
			e[i].klen = le16dec(t + 2);
			e[i].v = n + vend - le16dec(t + 4);
			e[i].vlen = le16dec(t + 6);
		}
		if (e[i].k + e[i].klen > n + BS || e[i].v < n ||
		    e[i].v + e[i].vlen > n + BS)
			errx(1, "B-tree entry out of its node");
	}
	return (nkeys);
}

/* The newest mapping of oid at or before xid in an object map. */
static uint64_t
omap_lookup(uint64_t omap, uint64_t oid, uint64_t xid)
{
	static struct entry e[512];
	uint8_t *om, *n;
	uint64_t best = 0, bestxid = 0, kx;
	uint32_t flags = 0, size = 0;
	int i, cnt;
	bool found = false;

	om = object(omap, true);
	n = object(le64dec(om + 48), true);
	cnt = leaf(n, true, e, 512);
	for (i = 0; i < cnt; i++) {
		kx = le64dec(e[i].k + 8);
		if (le64dec(e[i].k) != oid || kx > xid ||
		    (found && kx <= bestxid))
			continue;
		found = true;
		bestxid = kx;
		flags = le32dec(e[i].v);
		size = le32dec(e[i].v + 4);
		best = le64dec(e[i].v + 8);
	}
	release(n, BS);
	release(om, BS);
	if (!found || (flags & 1) != 0 || size != BS)
		errx(1, "object %#jx: no usable mapping", (uintmax_t)oid);
	return (best);
}

static char *
find_partition(void)
{
	struct gmesh mesh;
	struct gclass *c;
	struct ggeom *g;
	struct gprovider *p;
	struct gconfig *cf;
	char *dev = NULL;

	if (geom_gettree(&mesh) != 0)
		err(1, "geom_gettree");
	LIST_FOREACH(c, &mesh.lg_class, lg_class) {
		if (strcmp(c->lg_name, "PART") != 0)
			continue;
		LIST_FOREACH(g, &c->lg_geom, lg_geom)
			LIST_FOREACH(p, &g->lg_provider, lg_provider)
				LIST_FOREACH(cf, &p->lg_config, lg_config)
					if (strcmp(cf->lg_name, "label") == 0 &&
					    cf->lg_val != NULL &&
					    strcmp(cf->lg_val, PARTNAME) == 0) {
						if (dev != NULL)
							errx(1, "two %s "
							    "partitions",
							    PARTNAME);
						asprintf(&dev, "/dev/%s",
						    p->lg_name);
					}
	}
	geom_deletetree(&mesh);
	if (dev == NULL)
		errx(1, "no %s partition", PARTNAME);
	return (dev);
}

static int
cmd_load(const char *dev)
{
	static struct entry e[512];
	struct apple_sep_xart x;
	uint8_t *b0, *sb = NULL, *b, *vsb, *root;
	uint64_t descbase, xid = 0, oid, fileid = 0, priv = 0, len, pblk = 0;
	uint32_t descblocks, i;
	int cnt, fd, j, nvol = 0, ngl = 0, nino = 0, next = 0;
	char name[64];

	disk = open(dev, O_RDONLY);
	if (disk < 0)
		err(1, "%s", dev);
	if (ioctl(disk, DIOCGMEDIASIZE, &disksize) != 0)
		disksize = lseek(disk, 0, SEEK_END);
	b0 = object(0, false);
	if (memcmp(b0 + 32, "NXSB", 4) != 0 || le32dec(b0 + 36) != BS)
		errx(1, "%s: not an APFS container", dev);
	descblocks = le32dec(b0 + 104);
	descbase = le64dec(b0 + 112);
	if (descblocks == 0 || descblocks > 1024 || (descblocks >> 31) != 0)
		errx(1, "unsupported checkpoint area");
	for (i = 0; i < descblocks; i++) {
		b = object(descbase + i, false);
		if (memcmp(b + 32, "NXSB", 4) == 0 &&
		    le64dec(b) == fletcher64(b) &&
		    le64dec(b + 40) == le64dec(b0 + 40) &&
		    (sb == NULL || le64dec(b + 16) > xid)) {
			if (sb != NULL)
				release(sb, BS);
			sb = b;
			xid = le64dec(b + 16);
		} else
			release(b, BS);
	}
	release(b0, BS);
	if (sb == NULL)
		errx(1, "no valid checkpoint superblock");

	for (j = 0; j < 100; j++) {
		oid = le64dec(sb + 184 + 8 * j);
		if (oid == 0)
			continue;
		vsb = object(omap_lookup(le64dec(sb + 160), oid, xid), true);
		if (memcmp(vsb + 32, "APSB", 4) != 0 ||
		    le64dec(vsb + 8) != oid)
			errx(1, "volume %#jx: bad superblock", (uintmax_t)oid);
		if (le16dec(vsb + 964) != ROLE_XART) {
			release(vsb, BS);
			continue;
		}
		if (nvol++ > 0)
			errx(1, "two xART volumes");
		if ((le64dec(vsb + 264) & 1) == 0)
			errx(1, "the xART volume is encrypted");
		root = object(omap_lookup(le64dec(vsb + 128),
		    le64dec(vsb + 136), le64dec(vsb + 16)), true);
		cnt = leaf(root, false, e, 512);
		/* The .gl in the root directory, its inode, its extent. */
		for (i = 0; i < (uint32_t)cnt; i++) {
			uint64_t h = le64dec(e[i].k);
			unsigned nl;

			if (h != ((uint64_t)9 << 60 | 2) || e[i].klen < 12)
				continue;
			nl = le32dec(e[i].k + 8) & 0x3ff;
			if (nl < 4 || nl > sizeof(name) || 12 + nl > e[i].klen)
				continue;
			memcpy(name, e[i].k + 12, nl);
			name[nl - 1] = '\0';
			if (strlen(name) < 3 ||
			    strcmp(name + strlen(name) - 3, ".gl") != 0)
				continue;
			ngl++;
			fileid = le64dec(e[i].v);
			printf("gigalocker: %s\n", name);
		}
		if (ngl != 1)
			errx(1, "%d .gl files in the xART volume", ngl);
		for (i = 0; i < (uint32_t)cnt; i++)
			if (le64dec(e[i].k) == ((uint64_t)3 << 60 | fileid) &&
			    e[i].vlen >= 92) {
				nino++;
				priv = le64dec(e[i].v + 8);
			}
		if (nino != 1)
			errx(1, "%d inodes for the .gl", nino);
		for (i = 0; i < (uint32_t)cnt; i++)
			if (le64dec(e[i].k) == ((uint64_t)8 << 60 | priv) &&
			    e[i].klen >= 16 && le64dec(e[i].k + 8) == 0 &&
			    e[i].vlen >= 24) {
				next++;
				len = le64dec(e[i].v);
				pblk = le64dec(e[i].v + 8);
				if (len != APPLE_SEP_XART_SIZE ||
				    le64dec(e[i].v + 16) != 0)
					errx(1, "unexpected extent: %#jx bytes, "
					    "crypto %#jx", (uintmax_t)len,
					    (uintmax_t)le64dec(e[i].v + 16));
			}
		if (next != 1)
			errx(1, "%d extents at offset 0 for the .gl", next);
		release(root, BS);
		release(vsb, BS);
	}
	if (nvol != 1)
		errx(1, "no xART volume");

	x.offset = pblk * BS;
	x.len = APPLE_SEP_XART_SIZE;
	x.buf = readat((off_t)x.offset, x.len);
	printf("extent: %#zx bytes at block %#jx\n", x.len, (uintmax_t)pblk);
	fd = open(SEPDEV, O_RDWR);
	if (fd < 0)
		err(1, "%s", SEPDEV);
	if (ioctl(fd, APPLE_SEP_XART, &x) != 0)
		err(1, "APPLE_SEP_XART (the driver's log says why)");
	printf("snapshot loaded\n");
	return (0);
}

static int
cmd_start(void)
{
	int fd;

	fd = open(SEPDEV, O_RDWR);
	if (fd < 0)
		err(1, "%s", SEPDEV);
	if (ioctl(fd, APPLE_SEP_START) != 0)
		err(1, "APPLE_SEP_START");
	printf("started: watch dev.apple_sep.0.phase and dmesg\n");
	return (0);
}

static int
cmd_entropy(int n)
{
	struct apple_sep_entropy e;
	uint32_t i;
	int fd;

	fd = open(SEPDEV, O_RDWR);
	if (fd < 0)
		err(1, "%s", SEPDEV);
	memset(&e, 0, sizeof(e));
	e.n = n;
	if (ioctl(fd, APPLE_SEP_ENTROPY, &e) != 0)
		err(1, "APPLE_SEP_ENTROPY");
	for (i = 0; i < e.n; i++)
		printf("%08x%s", e.words[i], i + 1 < e.n ? " " : "\n");
	return (0);
}

/* A header-only boot-policy request; the reply to stdout or to a file. */
static int
cmd_pnon(const char *opstr, const char *out)
{
	struct apple_sep_pnon p;
	uint8_t req[32], *reply;
	unsigned long op;
	size_t i;
	char *end;
	FILE *f;
	int fd;

	op = strtoul(opstr, &end, 0);
	if (*end != '\0' || op > 0xff)
		errx(2, "bad operation %s", opstr);
	memset(req, 0, sizeof(req));
	memcpy(req, "hcPB", 4);
	le32enc(req + 4, (uint32_t)op);
	if ((reply = malloc(APPLE_SEP_PNON_MAX_OUT)) == NULL)
		err(1, "malloc");
	fd = open(SEPDEV, O_RDWR);
	if (fd < 0)
		err(1, "%s", SEPDEV);
	memset(&p, 0, sizeof(p));
	p.req = req;
	p.req_len = sizeof(req);
	p.reply = reply;
	p.reply_len = APPLE_SEP_PNON_MAX_OUT;
	if (ioctl(fd, APPLE_SEP_PNON, &p) != 0)
		err(1, "APPLE_SEP_PNON %#lx", op);
	printf("status %u, %zu bytes", p.status, p.reply_len);
	if (p.reply_len >= 8)
		printf(", result %#x", le32dec(reply + 4));
	printf("\n");
	if (out != NULL) {
		if ((f = fopen(out, "w")) == NULL ||
		    fwrite(reply, 1, p.reply_len, f) != p.reply_len ||
		    fclose(f) != 0)
			err(1, "%s", out);
		return (0);
	}
	for (i = 0; i < p.reply_len && i < 512; i++)
		printf("%02x%s", reply[i], (i + 1) % 32 == 0 ||
		    i + 1 == p.reply_len ? "\n" : " ");
	if (p.reply_len > 512)
		printf("... (%zu more)\n", p.reply_len - 512);
	return (0);
}

/* DER INTEGER of a small non-negative value. */
static size_t
der_int(uint8_t *p, unsigned v)
{

	if (v < 0x80) {
		p[0] = 0x02, p[1] = 1, p[2] = (uint8_t)v;
		return (3);
	}
	p[0] = 0x02, p[1] = 2, p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
	return (4);
}

/* One SEQUENCE { UTF8String key, value } (short lengths only). */
static size_t
der_member(uint8_t *p, const char *key, const uint8_t *val, size_t vlen)
{
	size_t klen = strlen(key);

	p[0] = 0x30;
	p[1] = (uint8_t)(2 + klen + vlen);
	p[2] = 0x0c;
	p[3] = (uint8_t)klen;
	memcpy(p + 4, key, klen);
	memcpy(p + 4 + klen, val, vlen);
	return (4 + klen + vlen);
}

/*
 * A system key's public half, as libaks's aks_system_key_get_public
 * builds it: SET { o: "oskgp", skg: GEN, skt: TYPE } (sorted by key), on
 * keybag -1. The DER reply as hex, or into FILE.
 */
static int
cmd_syskey(const char *typestr, const char *genstr, const char *out)
{
	struct apple_sep_sks_op k;
	uint8_t der[64], v[8], *result;
	static const uint8_t op[] = { 0x0c, 5, 'o', 's', 'k', 'g', 'p' };
	unsigned type, gen;
	size_t n, i, vl;
	FILE *f;
	int fd;

	type = (unsigned)strtoul(typestr, NULL, 0);
	gen = (unsigned)strtoul(genstr, NULL, 0);
	if (type > 0x7fff || gen > 0x7fff)
		errx(2, "type and generation: 0..0x7fff");
	n = 2;
	n += der_member(der + n, "o", op, sizeof(op));
	vl = der_int(v, gen);
	n += der_member(der + n, "skg", v, vl);
	vl = der_int(v, type);
	n += der_member(der + n, "skt", v, vl);
	der[0] = 0x31;
	der[1] = (uint8_t)(n - 2);
	if ((result = malloc(APPLE_SEP_SKS_MAX_OUT)) == NULL)
		err(1, "malloc");
	fd = open(SEPDEV, O_RDWR);
	if (fd < 0)
		err(1, "%s", SEPDEV);
	memset(&k, 0, sizeof(k));
	k.bag = -1;
	k.der = der;
	k.der_len = n;
	k.result = result;
	k.result_len = APPLE_SEP_SKS_MAX_OUT;
	if (ioctl(fd, APPLE_SEP_SKS_OP, &k) != 0)
		err(1, "APPLE_SEP_SKS_OP");
	printf("status %d, %zu bytes\n", k.status, k.result_len);
	if (out != NULL) {
		if ((f = fopen(out, "w")) == NULL ||
		    fwrite(result, 1, k.result_len, f) != k.result_len ||
		    fclose(f) != 0)
			err(1, "%s", out);
		return (0);
	}
	for (i = 0; i < k.result_len && i < 512; i++)
		printf("%02x%s", result[i], (i + 1) % 32 == 0 ||
		    i + 1 == k.result_len ? "\n" : " ");
	return (0);
}

static int
cmd_status(void)
{
	static const char *const names[] = { "phase", "endpoints", "last_error",
	    "xart_records", "rx", "rx_drops", "irqs", "xarm_reads",
	    "xarm_refused", "xarm_other", "pnon_calls", "pnon_refused",
	    "sks_calls", "sks_refused" };
	char mib[64], buf[1024];
	size_t len;
	u_long ul;
	int iv;
	u_int i;

	for (i = 0; i < nitems(names); i++) {
		snprintf(mib, sizeof(mib), "dev.apple_sep.0.%s", names[i]);
		len = sizeof(buf) - 1;
		if (sysctlbyname(mib, buf, &len, NULL, 0) != 0) {
			warn("%s", mib);
			continue;
		}
		if (i < 3) {
			buf[len] = '\0';
			printf("%-13s %s\n", names[i], buf);
		} else if (len == sizeof(int)) {
			memcpy(&iv, buf, sizeof(iv));
			printf("%-13s %d\n", names[i], iv);
		} else {
			memcpy(&ul, buf, sizeof(ul));
			printf("%-13s %lu\n", names[i], ul);
		}
	}
	return (0);
}

static void
usage(void)
{

	fprintf(stderr, "usage: sepctl load [DEVICE] | start | status | "
	    "entropy [N] | pnon OP [FILE] | syskey TYPE GEN [FILE]\n");
	exit(2);
}

int
main(int argc, char **argv)
{

	if (argc < 2)
		usage();
	if (strcmp(argv[1], "load") == 0 && argc <= 3)
		return (cmd_load(argc == 3 ? argv[2] : find_partition()));
	if (strcmp(argv[1], "start") == 0 && argc == 2)
		return (cmd_start());
	if (strcmp(argv[1], "status") == 0 && argc == 2)
		return (cmd_status());
	if (strcmp(argv[1], "entropy") == 0 && argc <= 3)
		return (cmd_entropy(argc == 3 ? atoi(argv[2]) : 4));
	if (strcmp(argv[1], "pnon") == 0 && (argc == 3 || argc == 4))
		return (cmd_pnon(argv[2], argc == 4 ? argv[3] : NULL));
	if (strcmp(argv[1], "syskey") == 0 && (argc == 4 || argc == 5))
		return (cmd_syskey(argv[2], argv[3], argc == 5 ? argv[4] :
		    NULL));
	usage();
}
