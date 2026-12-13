/*
 * galtest: getattrlist, fgetattrlist and getattrlistat (darwin_getattr.c),
 * as xnu answers them: the buffer layout, values against stat() and
 * statfs(), ATTR_CMN_RETURNED_ATTRS and FSOPT_PACK_INVAL_ATTRS, the errors,
 * truncation, directories, symlinks, Finder info and the resource fork,
 * volume and common extended attributes. Run as the user.
 */
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vnode.h>
#include <sys/xattr.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
alist(attrgroup_t cmn, attrgroup_t vol, attrgroup_t dir, attrgroup_t file,
    attrgroup_t fork)
{
	struct attrlist al;

	memset(&al, 0, sizeof(al));
	al.bitmapcount = ATTR_BIT_MAP_COUNT;
	al.commonattr = cmn;
	al.volattr = vol;
	al.dirattr = dir;
	al.fileattr = file;
	al.forkattr = fork;
	return (al);
}

/* A cursor over a result buffer. */
struct cur {
	char	*p;
};

static uint32_t
u32(struct cur *c)
{
	uint32_t v;

	memcpy(&v, c->p, 4);
	c->p += 4;
	return (v);
}

static uint64_t
u64(struct cur *c)
{
	uint64_t v;

	memcpy(&v, c->p, 8);
	c->p += 8;
	return (v);
}

static struct timespec
ts(struct cur *c)
{
	struct timespec t;

	memcpy(&t, c->p, sizeof(t));
	c->p += sizeof(t);
	return (t);
}

/* An attrreference_t's data; the cursor moves past the reference. */
static const char *
ref(struct cur *c, uint32_t *lenp)
{
	attrreference_t r;
	const char *d;

	memcpy(&r, c->p, sizeof(r));
	d = c->p + r.attr_dataoffset;
	c->p += sizeof(r);
	if (lenp != NULL)
		*lenp = r.attr_length;
	return (d);
}

static void
common_tests(const char *dir)
{
	struct attrlist al;
	struct stat sb;
	struct cur c;
	char buf[2048], want[PATH_MAX], path[PATH_MAX];
	const char *s;
	uint32_t len, fsid[2];
	int r;

	snprintf(path, sizeof(path), "%s/f", dir);
	if (realpath(dir, want) == NULL)
		return;
	strlcat(want, "/f", sizeof(want));
	stat(path, &sb);

	al = alist(ATTR_CMN_FULLPATH, 0, 0, 0, 0);
	r = getattrlist(path, &al, buf, sizeof(buf), 0);
	c.p = buf;
	len = u32(&c);
	s = ref(&c, NULL);
	expect(r == 0 && strcmp(s, want) == 0, "ATTR_CMN_FULLPATH is the path");
	expect(len == (uint32_t)(4 + 8 + ((strlen(want) + 1 + 3) & ~3)),
	    "length counts the fixed and the padded variable part");

	al = alist(ATTR_CMN_ERROR | ATTR_CMN_NAME | ATTR_CMN_DEVID |
	    ATTR_CMN_FSID | ATTR_CMN_OBJTYPE | ATTR_CMN_OBJID |
	    ATTR_CMN_MODTIME | ATTR_CMN_OWNERID | ATTR_CMN_ACCESSMASK |
	    ATTR_CMN_FILEID | ATTR_CMN_PARENTID, 0, 0,
	    ATTR_FILE_LINKCOUNT | ATTR_FILE_TOTALSIZE | ATTR_FILE_DATALENGTH,
	    0);
	r = getattrlist(path, &al, buf, sizeof(buf), 0);
	c.p = buf + 4;
	expect(r == 0 && u32(&c) == 0, "ATTR_CMN_ERROR first, 0");
	s = ref(&c, &len);
	expect(strcmp(s, "f") == 0 && len == 2, "ATTR_CMN_NAME \"f\"");
	expect(u32(&c) == (uint32_t)sb.st_dev, "ATTR_CMN_DEVID is st_dev");
	fsid[0] = u32(&c);
	fsid[1] = u32(&c);
	{
		struct statfs sf;

		statfs(path, &sf);
		expect(fsid[0] == (uint32_t)sf.f_fsid.val[0] &&
		    fsid[1] == (uint32_t)sf.f_fsid.val[1],
		    "ATTR_CMN_FSID is statfs's f_fsid");
	}
	expect(u32(&c) == VREG, "ATTR_CMN_OBJTYPE VREG");
	expect(u64(&c) == sb.st_ino, "ATTR_CMN_OBJID is st_ino");
	{
		struct timespec t = ts(&c);

		expect(t.tv_sec == sb.st_mtimespec.tv_sec &&
		    t.tv_nsec == sb.st_mtimespec.tv_nsec,
		    "ATTR_CMN_MODTIME is st_mtime");
	}
	expect(u32(&c) == sb.st_uid, "ATTR_CMN_OWNERID is st_uid");
	expect(u32(&c) == sb.st_mode, "ATTR_CMN_ACCESSMASK is st_mode");
	expect(u64(&c) == sb.st_ino, "ATTR_CMN_FILEID is st_ino");
	{
		struct stat db;

		stat(dir, &db);
		expect(u64(&c) == db.st_ino, "ATTR_CMN_PARENTID is the dir");
	}
	expect(u32(&c) == sb.st_nlink, "ATTR_FILE_LINKCOUNT is st_nlink");
	expect(u64(&c) == (uint64_t)sb.st_size, "ATTR_FILE_TOTALSIZE");
	expect(u64(&c) == (uint64_t)sb.st_size, "ATTR_FILE_DATALENGTH");
	expect((size_t)(c.p - buf) == 4 + 4 + 8 + 4 + 8 + 4 + 8 + 16 + 4 + 4 +
	    8 + 8 + 4 + 8 + 8, "fixed attributes packed in order");
}

static void
returned_tests(const char *path)
{
	struct attrlist al;
	attribute_set_t rs;
	struct stat sb;
	struct cur c;
	char buf[1024];
	int r;

	stat(path, &sb);
	al = alist(ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_BKUPTIME |
	    ATTR_CMN_FILEID, 0, 0, 0, 0);
	r = getattrlist(path, &al, buf, sizeof(buf), 0);
	c.p = buf + 4;
	memcpy(&rs, c.p, sizeof(rs));
	c.p += sizeof(rs);
	expect(r == 0 && rs.commonattr == (ATTR_CMN_RETURNED_ATTRS |
	    ATTR_CMN_FILEID), "RETURNED_ATTRS: no backup time here");
	expect(u64(&c) == sb.st_ino,
	    "RETURNED_ATTRS: the missing attribute takes no space");

	r = getattrlist(path, &al, buf, sizeof(buf), FSOPT_PACK_INVAL_ATTRS);
	c.p = buf + 4;
	memcpy(&rs, c.p, sizeof(rs));
	c.p += sizeof(rs);
	{
		struct timespec t = ts(&c);

		expect(r == 0 && t.tv_sec == 0 && u64(&c) == sb.st_ino &&
		    (rs.commonattr & ATTR_CMN_BKUPTIME) == 0,
		    "PACK_INVAL_ATTRS: packed as 0, not returned");
	}
}

static void
error_tests(const char *path)
{
	struct attrlist al;
	char buf[256];
	uint32_t len;
	int r;

	al = alist(ATTR_CMN_NAME, 0, 0, 0, 0);
	al.bitmapcount = 4;
	r = getattrlist(path, &al, buf, sizeof(buf), 0);
	expect(r == -1 && errno == EINVAL, "bitmapcount 4: EINVAL");
	al = alist(ATTR_CMN_GEN_COUNT, 0, 0, 0, 0);
	r = getattrlist(path, &al, buf, sizeof(buf), 0);
	expect(r == -1 && errno == EINVAL,
	    "GEN_COUNT without FSOPT_ATTR_CMN_EXTENDED: EINVAL");
	al = alist(ATTR_CMN_NAME, 0, 0, 0, 0);
	r = getattrlist(path, &al, buf, sizeof(buf), FSOPT_PACK_INVAL_ATTRS);
	expect(r == -1 && errno == EINVAL,
	    "PACK_INVAL_ATTRS without RETURNED_ATTRS: EINVAL");
	al = alist(0, ATTR_VOL_INFO | ATTR_VOL_SIZE, 0, ATTR_FILE_LINKCOUNT, 0);
	r = getattrlist(path, &al, buf, sizeof(buf), 0);
	expect(r == -1 && errno == EINVAL, "volume and file attributes: EINVAL");
	al = alist(0, 0, 0, ATTR_FILE_FORKCOUNT, 0);
	r = getattrlist(path, &al, buf, sizeof(buf), 0);
	expect(r == -1 && errno == EINVAL, "an attribute not in xnu's table: EINVAL");
	al = alist(ATTR_CMN_NAME, 0, 0, 0, 0);
	r = getattrlist(path, &al, buf, 2, 0);
	expect(r == -1 && errno == ERANGE, "buffer under 4 bytes: ERANGE");
	r = getattrlist("/nonexistent/x", &al, buf, sizeof(buf), 0);
	expect(r == -1 && errno == ENOENT, "missing file: ENOENT");

	al = alist(ATTR_CMN_FULLPATH, 0, 0, 0, 0);
	memset(buf, 0x55, sizeof(buf));
	r = getattrlist(path, &al, buf, 8, 0);
	memcpy(&len, buf, 4);
	expect(r == 0 && len > 8 && (unsigned char)buf[8] == 0x55,
	    "short buffer: the full length, only 8 bytes written");
}

static void
dir_tests(const char *dir)
{
	struct attrlist al;
	struct cur c;
	char buf[256], sub[PATH_MAX];
	int r;

	snprintf(sub, sizeof(sub), "%s/d", dir);
	mkdir(sub, 0755);
	al = alist(ATTR_CMN_OBJTYPE, 0,
	    ATTR_DIR_LINKCOUNT | ATTR_DIR_ENTRYCOUNT | ATTR_DIR_MOUNTSTATUS,
	    ATTR_FILE_TOTALSIZE, 0);
	r = getattrlist(dir, &al, buf, sizeof(buf), 0);
	c.p = buf + 4;
	expect(r == 0 && u32(&c) == VDIR, "directory: ATTR_CMN_OBJTYPE VDIR");
	expect(u32(&c) == 1, "ATTR_DIR_LINKCOUNT 1");
	expect(u32(&c) == 3, "ATTR_DIR_ENTRYCOUNT: f, l, d");
	expect(u32(&c) == 0, "ATTR_DIR_MOUNTSTATUS: not a mount point");
	expect(*(uint32_t *)buf == 4 + 4 + 3 * 4,
	    "file attributes of a directory are skipped");
	rmdir(sub);
}

static void
fd_and_at_tests(const char *dir)
{
	struct attrlist al;
	struct stat sb;
	char buf[256], path[PATH_MAX];
	uint64_t id;
	int fd, dfd, r;

	snprintf(path, sizeof(path), "%s/f", dir);
	stat(path, &sb);
	al = alist(ATTR_CMN_FILEID, 0, 0, 0, 0);
	fd = open(path, O_RDONLY);
	r = fgetattrlist(fd, &al, buf, sizeof(buf), 0);
	memcpy(&id, buf + 4, 8);
	expect(r == 0 && id == sb.st_ino, "fgetattrlist: ATTR_CMN_FILEID");
	close(fd);
	dfd = open(dir, O_RDONLY | O_DIRECTORY);
	r = getattrlistat(dfd, "f", &al, buf, sizeof(buf), 0);
	memcpy(&id, buf + 4, 8);
	expect(r == 0 && id == sb.st_ino, "getattrlistat: relative to dirfd");
	close(dfd);

	al = alist(ATTR_CMN_OBJTYPE, 0, 0, 0, 0);
	snprintf(path, sizeof(path), "%s/l", dir);
	r = getattrlist(path, &al, buf, sizeof(buf), FSOPT_NOFOLLOW);
	expect(r == 0 && *(uint32_t *)(buf + 4) == VLNK,
	    "FSOPT_NOFOLLOW: the link itself");
	r = getattrlist(path, &al, buf, sizeof(buf), 0);
	expect(r == 0 && *(uint32_t *)(buf + 4) == VREG, "a link is followed");
}

static void
xattr_tests(const char *path)
{
	struct attrlist al;
	struct stat sb;
	struct cur c;
	char buf[256], fi[32];
	uint64_t tot, rlen;
	int r;

	memset(fi, 0, sizeof(fi));
	memcpy(fi, "TEXTttxt", 8);
	setxattr(path, XATTR_FINDERINFO_NAME, fi, sizeof(fi), 0, 0);
	setxattr(path, XATTR_RESOURCEFORK_NAME, "abc", 3, 0, 0);
	stat(path, &sb);
	al = alist(ATTR_CMN_FNDRINFO | ATTR_CMN_USERACCESS, 0, 0,
	    ATTR_FILE_TOTALSIZE | ATTR_FILE_RSRCLENGTH, 0);
	r = getattrlist(path, &al, buf, sizeof(buf), 0);
	c.p = buf + 4;
	expect(r == 0 && memcmp(c.p, fi, 32) == 0,
	    "ATTR_CMN_FNDRINFO from com.apple.FinderInfo");
	c.p += 32;
	expect(u32(&c) == (R_OK | W_OK), "ATTR_CMN_USERACCESS rw- for 0644");
	tot = u64(&c);
	rlen = u64(&c);
	expect(rlen == 3 && tot == (uint64_t)sb.st_size + 3,
	    "resource fork: RSRCLENGTH 3, in TOTALSIZE");
	removexattr(path, XATTR_FINDERINFO_NAME, 0);
	removexattr(path, XATTR_RESOURCEFORK_NAME, 0);
}

static void
volume_tests(const char *path)
{
	struct attrlist al;
	struct statfs sf;
	struct cur c;
	vol_capabilities_attr_t caps;
	char buf[2048];
	const char *s;
	uint64_t size;
	int r;

	statfs(path, &sf);
	al = alist(ATTR_CMN_NAME, ATTR_VOL_INFO | ATTR_VOL_SIZE |
	    ATTR_VOL_MOUNTPOINT | ATTR_VOL_CAPABILITIES | ATTR_VOL_FSTYPENAME,
	    0, 0, 0);
	r = getattrlist(path, &al, buf, sizeof(buf), 0);
	c.p = buf + 4;
	s = ref(&c, NULL);
	expect(r == 0 && *s != '\0', "volume: ATTR_CMN_NAME");
	size = u64(&c);
	expect(size == (uint64_t)sf.f_blocks * sf.f_bsize,
	    "ATTR_VOL_SIZE is statfs's");
	s = ref(&c, NULL);
	expect(strcmp(s, sf.f_mntonname) == 0, "ATTR_VOL_MOUNTPOINT");
	memcpy(&caps, c.p, sizeof(caps));
	c.p += sizeof(caps);
	expect((caps.valid[VOL_CAPABILITIES_INTERFACES] &
	    VOL_CAP_INT_ATTRLIST) && (caps.capabilities[
	    VOL_CAPABILITIES_INTERFACES] & VOL_CAP_INT_ATTRLIST) &&
	    (caps.capabilities[VOL_CAPABILITIES_FORMAT] &
	    VOL_CAP_FMT_CASE_PRESERVING),
	    "ATTR_VOL_CAPABILITIES: attrlist, case preserving");
	s = ref(&c, NULL);
	expect(strcmp(s, sf.f_fstypename) == 0, "ATTR_VOL_FSTYPENAME");

	al = alist(ATTR_CMN_FILEID, ATTR_VOL_INFO, 0, 0, 0);
	r = getattrlist(path, &al, buf, sizeof(buf), 0);
	expect(r == -1 && errno == EINVAL,
	    "volume: FILEID without RETURNED_ATTRS is EINVAL");
}

static void
extended_tests(const char *dir)
{
	struct attrlist al;
	struct stat sb;
	struct cur c;
	char buf[2048], path[PATH_MAX], full[PATH_MAX];
	const char *rel;
	size_t fl, rl;
	int r;

	snprintf(path, sizeof(path), "%s/f", dir);
	stat(path, &sb);
	realpath(path, full);
	al = alist(0, 0, 0, 0, ATTR_CMNEXT_RELPATH | ATTR_CMNEXT_LINKID);
	r = getattrlist(path, &al, buf, sizeof(buf), 0);
	expect(r == -1 && errno == EINVAL,
	    "common extended without FSOPT_ATTR_CMN_EXTENDED: EINVAL");
	r = getattrlist(path, &al, buf, sizeof(buf), FSOPT_ATTR_CMN_EXTENDED);
	c.p = buf + 4;
	rel = ref(&c, NULL);
	fl = strlen(full);
	rl = strlen(rel);
	/*
	 * Within the volume, not as the process sees it: the Darling root
	 * (/compat/darling, where /tmp is) may lie between the two.
	 */
	expect(r == 0 && rel[0] == '/' && rl >= fl &&
	    strcmp(rel + rl - fl, full) == 0,
	    "ATTR_CMNEXT_RELPATH: the path within the volume");
	expect(u64(&c) == sb.st_ino, "ATTR_CMNEXT_LINKID is st_ino");
}

int
main(int argc, char **argv)
{
	char dir[] = "/tmp/galtest.XXXXXX";
	char path[PATH_MAX];
	int fd;

	if (mkdtemp(dir) == NULL)
		return (1);
	snprintf(path, sizeof(path), "%s/f", dir);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	write(fd, "hello", 5);
	close(fd);
	snprintf(path, sizeof(path), "%s/l", dir);
	symlink("f", path);
	snprintf(path, sizeof(path), "%s/f", dir);

	common_tests(dir);
	returned_tests(path);
	error_tests(path);
	dir_tests(dir);
	fd_and_at_tests(dir);
	xattr_tests(path);
	volume_tests(path);
	extended_tests(dir);

	unlink(path);
	snprintf(path, sizeof(path), "%s/l", dir);
	unlink(path);
	rmdir(dir);
	printf("galtest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
