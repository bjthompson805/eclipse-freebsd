/*
 * attrtest: file flags (chflags, fchflags, st_flags) and setattrlist,
 * fsetattrlist, setattrlistat, as xnu answers them; libc's lutimes and
 * copyfile(COPYFILE_STAT) on top. Run as the user, in a scratch directory.
 */
#include <sys/attr.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/xattr.h>
#include <copyfile.h>
#include <errno.h>
#include <fcntl.h>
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

static uint32_t
flags_of(const char *path)
{
	struct stat sb;

	if (lstat(path, &sb) != 0)
		return (0xdeadbeef);
	return (sb.st_flags);
}

/* Darwin's flags with a FreeBSD meaning at the same value */
#define	SHARED	(UF_NODUMP | UF_IMMUTABLE | UF_APPEND | UF_OPAQUE | \
	UF_COMPRESSED | UF_TRACKED | UF_HIDDEN | SF_ARCHIVED | SF_IMMUTABLE | \
	SF_APPEND | SF_NOUNLINK)

static void
flags_tests(void)
{
	int fd, r;

	fd = open("f", O_RDWR | O_CREAT | O_TRUNC, 0644);
	expect((flags_of("f") & ~SHARED) == 0,
	    "st_flags: no FreeBSD-only bits (ZFS's UF_ARCHIVE hidden)");
	r = chflags("f", UF_HIDDEN | UF_NODUMP);
	expect(r == 0 && flags_of("f") == (UF_HIDDEN | UF_NODUMP),
	    "chflags UF_HIDDEN|UF_NODUMP");
	r = fchflags(fd, UF_HIDDEN);
	expect(r == 0 && flags_of("f") == UF_HIDDEN, "fchflags UF_HIDDEN");
	r = fchflags(fd, UF_HIDDEN | 0x80000000);
	expect(r == 0 && flags_of("f") == UF_HIDDEN,
	    "SF_SYNTHETIC bits are ignored");
	errno = 0;
	r = fchflags(fd, SF_IMMUTABLE);
	expect(r == -1 && errno == EPERM, "SF_IMMUTABLE as a user: EPERM");
	errno = 0;
	r = fchflags(fd, 0x00080000);
	expect(r == -1 && errno == EPERM, "SF_RESTRICTED: EPERM");
	errno = 0;
	r = fchflags(fd, 0x00000080);
	expect(r == -1 && errno == EPERM, "UF_DATAVAULT: EPERM");
	errno = 0;
	r = fchflags(fd, 0x00000010);
	expect(r == -1 && errno == ENOTSUP,
	    "a user bit FreeBSD can't keep: ENOTSUP");
	/* ZFS doesn't let a user set uchg (FreeBSD's chflags: EOPNOTSUPP) */
	errno = 0;
	r = fchflags(fd, UF_IMMUTABLE);
	if (r == -1 && errno == ENOTSUP)
		expect(1, "UF_IMMUTABLE: the file system's ENOTSUP (ZFS)");
	else
		expect(r == 0 && open("f", O_WRONLY) == -1 && errno == EPERM,
		    "UF_IMMUTABLE: no writing (EPERM)");
	r = fchflags(fd, 0);
	expect(r == 0 && flags_of("f") == 0, "flags cleared");
	close(fd);
	r = chflags("/etc/passwd", flags_of("/etc/passwd"));
	expect(r == 0, "someone else's file, unchanged flags: allowed");
	errno = 0;
	r = chflags("/etc/passwd", UF_HIDDEN);
	expect(r == -1 && errno == EPERM, "someone else's file: EPERM");
	errno = 0;
	r = chflags("nonexistent", 0);
	expect(r == -1 && errno == ENOENT, "chflags: ENOENT");
}

static int
same(struct timespec a, struct timespec b)
{
	return (a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec);
}

static void
attrlist_tests(void)
{
	struct attrlist al;
	struct {
		struct timespec crtime, modtime, acctime;
		char finfo[32];
		uint32_t mode, flags;
	} __attribute__((packed)) b;
	struct timespec t;
	struct timeval tv[2];
	struct stat sb, lsb, tsb;
	char got[64];
	char big[8200];
	int fd, r;

	memset(&al, 0, sizeof(al));
	al.bitmapcount = ATTR_BIT_MAP_COUNT;
	al.commonattr = ATTR_CMN_CRTIME | ATTR_CMN_MODTIME | ATTR_CMN_ACCTIME |
	    ATTR_CMN_FNDRINFO | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS;
	b.crtime.tv_sec = 1000000000;
	b.crtime.tv_nsec = 111;
	b.modtime.tv_sec = 1200000000;
	b.modtime.tv_nsec = 123456789;
	b.acctime.tv_sec = 1300000000;
	b.acctime.tv_nsec = 987654321;
	memset(b.finfo, 0, sizeof(b.finfo));
	memcpy(b.finfo, "TEXTttxt", 8);
	b.mode = 0600;
	b.flags = UF_NODUMP;
	r = setattrlist("f", &al, &b, sizeof(b), 0);
	expect(r == 0, "setattrlist: times, Finder info, mode, flags");
	stat("f", &sb);
	expect(same(sb.st_mtimespec, b.modtime) &&
	    same(sb.st_atimespec, b.acctime), "  mtime and atime, to the ns");
	expect(same(sb.st_birthtimespec, b.crtime), "  the creation time");
	expect((sb.st_mode & 07777) == 0600 && sb.st_flags == UF_NODUMP,
	    "  mode and flags");
	r = getxattr("f", XATTR_FINDERINFO_NAME, got, sizeof(got), 0, 0);
	expect(r == 32 && memcmp(got, b.finfo, 32) == 0,
	    "  Finder info as com.apple.FinderInfo");

	errno = 0;
	al.bitmapcount = 4;
	r = setattrlist("f", &al, &b, sizeof(b), 0);
	expect(r == -1 && errno == EINVAL, "bitmapcount 4: EINVAL");
	al.bitmapcount = ATTR_BIT_MAP_COUNT;
	al.commonattr = ATTR_CMN_NAME;
	errno = 0;
	r = setattrlist("f", &al, &b, sizeof(b), 0);
	expect(r == -1 && errno == EINVAL, "ATTR_CMN_NAME isn't settable");
	al.commonattr = ATTR_CMN_MODTIME;
	errno = 0;
	r = setattrlist("f", &al, &b, 8, 0);
	expect(r == -1 && errno == EINVAL, "buffer too short: EINVAL");
	errno = 0;
	r = setattrlist("f", &al, big, sizeof(big), 0);
	expect(r == -1 && errno == ENOMEM, "over ATTR_MAX_BUFFER: ENOMEM");
	al.commonattr = 0;
	r = setattrlist("f", &al, NULL, 0, 0);
	expect(r == 0, "nothing to set: 0");

	/* fsetattrlist, as copyfile sets m/atimes */
	fd = open("f", O_RDWR);
	al.commonattr = ATTR_CMN_MODTIME | ATTR_CMN_ACCTIME;
	t.tv_sec = 1400000000;
	t.tv_nsec = 5;
	b.crtime = t;		/* modtime, acctime: the first two slots */
	b.modtime = t;
	r = fsetattrlist(fd, &al, &b, 2 * sizeof(struct timespec), 0);
	fstat(fd, &sb);
	expect(r == 0 && same(sb.st_mtimespec, t) && same(sb.st_atimespec, t),
	    "fsetattrlist MODTIME|ACCTIME");
	close(fd);

	/* setattrlistat: relative to a directory descriptor */
	fd = open(".", O_RDONLY | O_DIRECTORY);
	al.commonattr = ATTR_CMN_ACCESSMASK;
	b.mode = 0640;
	r = setattrlistat(fd, "f", &al, &b.mode, sizeof(b.mode), 0);
	stat("f", &sb);
	expect(r == 0 && (sb.st_mode & 07777) == 0640, "setattrlistat mode");
	close(fd);

	errno = 0;
	al.commonattr = ATTR_CMN_OWNERID;
	b.mode = 0;
	r = setattrlist("f", &al, &b.mode, sizeof(b.mode), 0);
	expect(r == -1 && errno == EPERM, "OWNERID root as a user: EPERM");

	/* lutimes: libc's setattrlist with FSOPT_NOFOLLOW */
	unlink("l");
	symlink("f", "l");
	stat("f", &tsb);
	tv[0].tv_sec = tv[1].tv_sec = 1500000000;
	tv[0].tv_usec = tv[1].tv_usec = 7;
	r = lutimes("l", tv);
	lstat("l", &lsb);
	stat("f", &sb);
	expect(r == 0 && lsb.st_mtimespec.tv_sec == 1500000000 &&
	    lsb.st_mtimespec.tv_nsec == 7000 &&
	    same(sb.st_mtimespec, tsb.st_mtimespec),
	    "lutimes: the link, not its target");
	unlink("l");

	/* copyfile's COPYFILE_STAT: the keychain's commit */
	unlink("g");
	close(open("g", O_RDWR | O_CREAT, 0600));
	chflags("f", UF_HIDDEN);
	r = copyfile("f", "g", NULL, COPYFILE_STAT);
	stat("f", &tsb);
	stat("g", &sb);
	expect(r == 0 && same(sb.st_mtimespec, tsb.st_mtimespec) &&
	    (sb.st_mode & 07777) == (tsb.st_mode & 07777) &&
	    sb.st_flags == UF_HIDDEN, "copyfile COPYFILE_STAT");
	chflags("f", 0);
	unlink("g");
}

int
main(int argc, char **argv)
{
	char dir[] = "/tmp/attrtest.XXXXXX";

	if (mkdtemp(dir) == NULL || chdir(dir) != 0)
		return (1);
	flags_tests();
	attrlist_tests();
	unlink("f");
	chdir("/");
	rmdir(dir);
	printf("attrtest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
