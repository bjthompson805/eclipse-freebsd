/*
 * bulktest: getattrlistbulk (darwin_getattr.c), as xnu answers it: the
 * entries of a directory with their attributes, without . and .., each one
 * padded to 8 bytes; the place kept in the descriptor across calls (lseek
 * to 0 starts over), 0 at the end, ERANGE when not even one fits, and the
 * errors.  Values against lstat().  Run as the user: bulktest [dir], its
 * directory made in dir (/tmp).  Build: sh semtest.sh bulktest.
 * bulkmount.sh runs it in a nullfs mount, which must unmount afterwards.
 */
#include <sys/attr.h>
#include <sys/stat.h>
#include <sys/vnode.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define	NFILES	40
#define	NENT	(NFILES + 2)		/* the files, "sub" and "lnk" */

static int passed, failed;

static void
expect(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (ok)
		passed++;
	else
		failed++;
}

static struct attrlist
alist(attrgroup_t cmn, attrgroup_t dir, attrgroup_t file)
{
	struct attrlist al;

	memset(&al, 0, sizeof(al));
	al.bitmapcount = ATTR_BIT_MAP_COUNT;
	al.commonattr = cmn;
	al.dirattr = dir;
	al.fileattr = file;
	return (al);
}

/* What the standard request below gives for one entry. */
struct ent {
	char		name[256];
	uint32_t	len;
	attribute_set_t	ret;
	uint32_t	objtype;
	uint64_t	fileid, parentid, datalen;
	uint32_t	entries;
};

#define	STD_CMN	(ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_ERROR | \
	ATTR_CMN_OBJTYPE | ATTR_CMN_FILEID | ATTR_CMN_PARENTID)
#define	STD_DIR	ATTR_DIR_ENTRYCOUNT
#define	STD_FILE ATTR_FILE_DATALENGTH

/* One entry at p (xnu's layout for STD_*); its padded length in e->len. */
static int
parse(const char *p, struct ent *e)
{
	const char *c = p;
	attrreference_t ar;
	uint32_t err;

	memset(e, 0, sizeof(*e));
	memcpy(&e->len, c, 4);
	c += 4;
	memcpy(&e->ret, c, sizeof(e->ret));
	c += sizeof(e->ret);
	if (e->ret.commonattr & ATTR_CMN_ERROR) {
		memcpy(&err, c, 4);
		c += 4;
		if (err != 0)
			return (-1);
	}
	if ((e->ret.commonattr & ATTR_CMN_NAME) == 0)
		return (-1);
	memcpy(&ar, c, sizeof(ar));
	if (ar.attr_length == 0 || ar.attr_length > sizeof(e->name))
		return (-1);
	memcpy(e->name, c + ar.attr_dataoffset, ar.attr_length);
	e->name[sizeof(e->name) - 1] = '\0';
	c += sizeof(ar);
	if (e->ret.commonattr & ATTR_CMN_OBJTYPE) {
		memcpy(&e->objtype, c, 4);
		c += 4;
	}
	if (e->ret.commonattr & ATTR_CMN_FILEID) {
		memcpy(&e->fileid, c, 8);
		c += 8;
	}
	if (e->ret.commonattr & ATTR_CMN_PARENTID) {
		memcpy(&e->parentid, c, 8);
		c += 8;
	}
	if (e->ret.dirattr & ATTR_DIR_ENTRYCOUNT) {
		memcpy(&e->entries, c, 4);
		c += 4;
	}
	if (e->ret.fileattr & ATTR_FILE_DATALENGTH) {
		memcpy(&e->datalen, c, 8);
		c += 8;
	}
	return (0);
}

/*
 * Every entry of fd from its offset on, size bytes a call: the names seen
 * (each one once) in seen[], their count, and whether every entry was
 * well formed, 8-byte padded and true to lstat().
 */
static int
list_all(int fd, size_t size, const char *dir, ino_t dirino, char seen[][32],
    int *calls, int *good)
{
	struct attrlist al = alist(STD_CMN, STD_DIR, STD_FILE);
	char *buf = malloc(size), path[1024], *p;
	struct ent e;
	struct stat st;
	int n = 0, r, i, j;

	*calls = 0;
	*good = 1;
	for (;;) {
		r = getattrlistbulk(fd, &al, buf, size, 0);
		(*calls)++;
		if (r <= 0 || *calls > 1000)
			break;
		for (p = buf, i = 0; i < r; i++, p += e.len) {
			if (parse(p, &e) != 0 || (e.len % 8 != 0 &&
			    i != r - 1)) {
				*good = 0;
				break;
			}
			snprintf(path, sizeof(path), "%s/%s", dir, e.name);
			if (lstat(path, &st) != 0 || e.fileid != st.st_ino ||
			    e.parentid != dirino ||
			    e.objtype != (S_ISDIR(st.st_mode) ? VDIR :
			    S_ISLNK(st.st_mode) ? VLNK : VREG) ||
			    (S_ISREG(st.st_mode) &&
			    e.datalen != (uint64_t)st.st_size) ||
			    (S_ISDIR(st.st_mode) && e.entries != 1))
				*good = 0;
			for (j = 0; j < n; j++)
				if (strcmp(seen[j], e.name) == 0)
					*good = 0;	/* twice */
			if (n < NENT + 8)
				strlcpy(seen[n], e.name, 32);
			n++;
		}
	}
	free(buf);
	return (r < 0 ? -errno : n);
}

int
main(int argc, char **argv)
{
	char dir[1024], path[1024], seen[NENT + 8][32];
	struct attrlist al;
	struct stat dst;
	char buf[4096];
	int fd, ffd, i, n, calls, good, r, all;

	/* the directory is made in argv[1] if given (bulkmount.sh), /tmp else */
	snprintf(dir, sizeof(dir), "%s/bulktest.XXXXXX",
	    argc > 1 ? argv[1] : "/tmp");
	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return (1);
	}
	for (i = 0; i < NFILES; i++) {
		snprintf(path, sizeof(path), "%s/file-%02d", dir, i);
		ffd = open(path, O_CREAT | O_WRONLY, 0644);
		memset(buf, 'x', i);
		write(ffd, buf, i);
		close(ffd);
	}
	snprintf(path, sizeof(path), "%s/sub", dir);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/sub/inner", dir);
	close(open(path, O_CREAT | O_WRONLY, 0644));
	snprintf(path, sizeof(path), "%s/lnk", dir);
	symlink("file-00", path);
	stat(dir, &dst);
	fd = open(dir, O_RDONLY | O_DIRECTORY);

	/* -- errors -- */
	al = alist(ATTR_CMN_RETURNED_ATTRS, 0, 0);
	r = getattrlistbulk(fd, &al, buf, sizeof(buf), 0);
	expect(r == -1 && errno == EINVAL, "no ATTR_CMN_NAME: EINVAL");
	al = alist(ATTR_CMN_NAME, 0, 0);
	r = getattrlistbulk(fd, &al, buf, sizeof(buf), 0);
	expect(r == -1 && errno == EINVAL, "no ATTR_CMN_RETURNED_ATTRS: EINVAL");
	al = alist(ATTR_BULK_REQUIRED, 0, 0);
	al.volattr = ATTR_VOL_INFO | ATTR_VOL_SIZE;
	r = getattrlistbulk(fd, &al, buf, sizeof(buf), 0);
	expect(r == -1 && errno == EINVAL, "volume attributes: EINVAL");
	snprintf(path, sizeof(path), "%s/file-01", dir);
	ffd = open(path, O_RDONLY);
	al = alist(ATTR_BULK_REQUIRED, 0, 0);
	r = getattrlistbulk(ffd, &al, buf, sizeof(buf), 0);
	expect(r == -1 && errno == ENOTDIR, "a file: ENOTDIR");
	close(ffd);
	r = getattrlistbulk(-1, &al, buf, sizeof(buf), 0);
	expect(r == -1 && errno == EBADF, "no descriptor: EBADF");
	/*
	 * 32 bytes: the smallest entry (length, returned attrs, name ref and a
	 * 1-character name) is 36, and 36 holds "lnk" or "sub" exactly, which
	 * comes first in about one ZFS directory in eight.
	 */
	r = getattrlistbulk(fd, &al, buf, 32, 0);
	expect(r == -1 && errno == ERANGE, "a buffer no entry fits: ERANGE");

	/* -- one call takes them all -- */
	lseek(fd, 0, SEEK_SET);
	{
		struct attrlist sal = alist(STD_CMN, STD_DIR, STD_FILE);
		static char big[65536];
		struct ent e;
		char *p;
		int dots = 0;

		r = getattrlistbulk(fd, &sal, big, sizeof(big), 0);
		expect(r == NENT, "one large buffer: every entry");
		for (p = big, i = 0, good = 1; i < r; i++, p += e.len) {
			if (parse(p, &e) != 0 || e.len % 8 != 0)
				good = 0;
			if (strcmp(e.name, ".") == 0 ||
			    strcmp(e.name, "..") == 0)
				dots++;
			if ((e.ret.commonattr & STD_CMN) !=
			    (STD_CMN & ~ATTR_CMN_ERROR))
				good = 0;
			if (strcmp(e.name, "lnk") == 0 && e.objtype != VLNK)
				good = 0;	/* not followed */
			if (strcmp(e.name, "sub") == 0 &&
			    (e.ret.dirattr != ATTR_DIR_ENTRYCOUNT ||
			    e.ret.fileattr != 0))
				good = 0;
			if (strncmp(e.name, "file-", 5) == 0 &&
			    (e.ret.fileattr != ATTR_FILE_DATALENGTH ||
			    e.ret.dirattr != 0))
				good = 0;
		}
		expect(good, "entries 8-byte padded, attributes by type, "
		    "symlinks not followed");
		expect(dots == 0, "no . or ..");
		r = getattrlistbulk(fd, &sal, big, sizeof(big), 0);
		expect(r == 0, "then 0: the end");
		r = getattrlistbulk(fd, &sal, big, sizeof(big), 0);
		expect(r == 0, "and 0 again");
	}

	/* -- values, and across calls -- */
	lseek(fd, 0, SEEK_SET);
	n = list_all(fd, 65536, dir, dst.st_ino, seen, &calls, &good);
	expect(n == NENT && good, "names, types, file IDs, parent, sizes "
	    "and entry counts as lstat()");
	lseek(fd, 0, SEEK_SET);
	n = list_all(fd, 200, dir, dst.st_ino, seen, &calls, &good);
	printf("     (200-byte buffer: %d entries in %d calls)\n", n, calls);
	expect(n == NENT && good && calls > 5,
	    "a small buffer: each entry once, over many calls");
	n = list_all(fd, 4096, dir, dst.st_ino, seen, &calls, &good);
	expect(n == 0, "at the end it stays at the end");
	lseek(fd, 0, SEEK_SET);
	n = list_all(fd, 4096, dir, dst.st_ino, seen, &calls, &good);
	expect(n == NENT && good, "lseek to 0 starts over");
	for (i = 0, all = 1; i < NFILES; i++) {
		snprintf(path, sizeof(path), "file-%02d", i);
		for (r = 0; r < n && strcmp(seen[r], path) != 0; r++)
			continue;
		if (r == n)
			all = 0;
	}
	expect(all, "every file named");

	/* -- an entry whose attributes fail: there is none to make here;
	 * an entry removed between calls is just not listed -- */
	lseek(fd, 0, SEEK_SET);
	snprintf(path, sizeof(path), "%s/file-39", dir);
	unlink(path);
	n = list_all(fd, 4096, dir, dst.st_ino, seen, &calls, &good);
	expect(n == NENT - 1 && good, "a removed file isn't listed");
	close(fd);

	/* -- an empty directory -- */
	snprintf(path, sizeof(path), "%s/sub/empty", dir);
	mkdir(path, 0755);
	fd = open(path, O_RDONLY | O_DIRECTORY);
	al = alist(ATTR_BULK_REQUIRED, 0, 0);
	r = getattrlistbulk(fd, &al, buf, sizeof(buf), 0);
	expect(r == 0, "an empty directory: 0");
	close(fd);

	/* -- FSOPT_PACK_INVAL_ATTRS: the invalid ones packed, not returned -- */
	snprintf(path, sizeof(path), "%s/sub", dir);
	fd = open(path, O_RDONLY | O_DIRECTORY);
	al = alist(ATTR_BULK_REQUIRED | ATTR_CMN_BKUPTIME, 0, 0);
	r = getattrlistbulk(fd, &al, buf, sizeof(buf), FSOPT_PACK_INVAL_ATTRS);
	{
		attribute_set_t ret;
		uint32_t len;

		memcpy(&len, buf, 4);
		memcpy(&ret, buf + 4, sizeof(ret));
		expect(r >= 1 && (ret.commonattr & ATTR_CMN_BKUPTIME) == 0 &&
		    len >= 4 + sizeof(ret) + sizeof(attrreference_t) +
		    sizeof(struct timespec),
		    "PACK_INVAL_ATTRS: backup time packed, not returned");
	}
	close(fd);

	snprintf(path, sizeof(path), "rm -rf %s", dir);
	system(path);
	printf("bulktest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
