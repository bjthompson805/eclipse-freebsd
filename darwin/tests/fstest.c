/*
 * Darwin statfs64/fstatfs64/getfsstat64 and getdirentries64 under darwin.ko
 * (darwin_file.c): the statfs of / and of an open fd agree, getfsstat
 * counts and lists mounts, and readdir sees every entry of a directory
 * (count given by the caller from FreeBSD's ls), with names, d_type,
 * rewinddir and telldir/seekdir; renameatx_np's flags.
 * Build: semtest.sh fstest.  Run: fstest [dir count], dir as the Darwin
 * process sees it (inside /compat/darling), count = entries incl. . and ..
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/fsgetpath.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/acl.h>
#include <sys/xattr.h>

/* lstatx_np without ACL handling: lstat64_extended through Libc's wrapper */
static int
lstat64_extended_test(const char *path, struct stat *st, uint64_t *xsize)
{
	filesec_t fsec = filesec_init();
	int r;

	r = lstatx_np(path, st, fsec);
	if (r == 0) {
		size_t sz = 0;

		/* no ACL: filesec_get_property says ENOENT for the ACL */
		*xsize = filesec_get_property(fsec, FILESEC_ACL_ALLOCSIZE,
		    &sz) == 0 ? sz : 0;
	}
	filesec_free(fsec);
	return (r);
}

static int fails, checks;

#define CHECK(cond, ...) do {						\
	checks++;							\
	if (cond)							\
		printf("ok   ");					\
	else {								\
		printf("FAIL ");					\
		fails++;						\
	}								\
	printf(__VA_ARGS__);						\
	printf("\n");							\
	fflush(stdout);							\
} while (0)

int
main(int argc, char **argv)
{
	struct statfs sf, sf2, *list;
	struct dirent *de;
	const char *dir = argc > 2 ? argv[1] : "/usr/lib";
	int want = argc > 2 ? atoi(argv[2]) : -1;
	int fd, n, m, i, r, ndir, nreg, dot, dotdot, found;
	long pos;
	char name3[1024];
	DIR *d;

	/* statfs / fstatfs */
	memset(&sf, 0, sizeof(sf));
	r = statfs("/", &sf);
	CHECK(r == 0, "statfs / (errno %d)", r ? errno : 0);
	CHECK(sf.f_bsize > 0 && sf.f_blocks > 0 && sf.f_bfree <= sf.f_blocks,
	    "sizes: bsize %u blocks %llu bfree %llu", sf.f_bsize,
	    (unsigned long long)sf.f_blocks, (unsigned long long)sf.f_bfree);
	CHECK(sf.f_fstypename[0] != 0 && strlen(sf.f_mntonname) > 0,
	    "type %s on %s from %s flags %#x", sf.f_fstypename,
	    sf.f_mntonname, sf.f_mntfromname, sf.f_flags);
	CHECK(sf.f_flags & MNT_LOCAL, "MNT_LOCAL set");
	fd = open("/usr/lib", O_RDONLY);
	CHECK(fd >= 0, "open /usr/lib");
	memset(&sf2, 0, sizeof(sf2));
	r = fstatfs(fd, &sf2);
	CHECK(r == 0 && strcmp(sf2.f_fstypename, sf.f_fstypename) == 0,
	    "fstatfs: type %s on %s", sf2.f_fstypename, sf2.f_mntonname);
	close(fd);
	r = statfs("/nonexistent/x", &sf2);
	CHECK(r == -1 && errno == ENOENT, "statfs missing -> ENOENT (%d)",
	    errno);

	/* getfsstat */
	n = getfsstat(NULL, 0, MNT_NOWAIT);
	CHECK(n > 0, "getfsstat count = %d", n);
	list = calloc(n + 4, sizeof(*list));
	m = getfsstat(list, (n + 4) * sizeof(*list), MNT_NOWAIT);
	CHECK(m == n, "getfsstat list = %d", m);
	found = 0;
	for (i = 0; i < m; i++) {
		if (strcmp(list[i].f_mntonname, "/") == 0)
			found = 1;
		if (i < 4)
			printf("     %s on %s (%s)\n", list[i].f_mntfromname,
			    list[i].f_mntonname, list[i].f_fstypename);
	}
	CHECK(found, "/ is listed");
	m = getfsstat(list, sizeof(*list), MNT_WAIT);
	CHECK(m == 1, "getfsstat with room for one = %d", m);

	/* readdir */
	d = opendir(dir);
	CHECK(d != NULL, "opendir %s (errno %d)", dir, d ? 0 : errno);
	if (d == NULL)
		goto done;
	n = ndir = nreg = dot = dotdot = 0;
	pos = -1;
	name3[0] = 0;
	while ((de = readdir(d)) != NULL) {
		/* telldir after the 4th entry; remember the 5th's name */
		if (n == 4)
			strlcpy(name3, de->d_name, sizeof(name3));
		n++;
		if (n == 4)
			pos = telldir(d);
		if (strcmp(de->d_name, ".") == 0)
			dot++;
		if (strcmp(de->d_name, "..") == 0)
			dotdot++;
		if (de->d_type == DT_DIR)
			ndir++;
		if (de->d_type == DT_REG)
			nreg++;
		if (de->d_namlen != strlen(de->d_name))
			CHECK(0, "d_namlen %d for %s", de->d_namlen,
			    de->d_name);
	}
	CHECK(dot == 1 && dotdot == 1, ". and .. once each");
	if (want >= 0)
		CHECK(n == want, "%d entries (FreeBSD's ls: %d)", n, want);
	else
		CHECK(n > 2, "%d entries", n);
	CHECK(ndir >= 2 && nreg + ndir <= n, "d_type: %d dirs, %d files",
	    ndir, nreg);
	if (pos >= 0) {
		seekdir(d, pos);
		de = readdir(d);
		CHECK(de != NULL && strcmp(de->d_name, name3) == 0,
		    "seekdir/telldir: %s", de ? de->d_name : "(null)");
	}
	rewinddir(d);
	m = 0;
	while (readdir(d) != NULL)
		m++;
	CHECK(m == n, "rewinddir: %d again", m);
	closedir(d);
done:
	/* fsgetpath: (st_dev, st_ino) back to the path, as the caller sees it */
	{
		struct stat st;
		fsid_t fsid;
		char path[1024];
		ssize_t len;

		stat("/usr/lib/libSystem.B.dylib", &st);
		fsid.val[0] = st.st_dev;
		fsid.val[1] = 0;
		len = fsgetpath(path, sizeof(path), &fsid, st.st_ino);
		CHECK(len == (ssize_t)strlen("/usr/lib/libSystem.B.dylib") + 1 &&
		    strcmp(path, "/usr/lib/libSystem.B.dylib") == 0,
		    "fsgetpath = %zd \"%s\"", len, len > 0 ? path : "");
		len = fsgetpath(path, 8, &fsid, st.st_ino);
		CHECK(len == -1 && errno == ENOSPC, "short buffer -> ENOSPC (%d)",
		    errno);
		fsid.val[0] = 0x7eadbeef;
		len = fsgetpath(path, sizeof(path), &fsid, st.st_ino);
		CHECK(len == -1 && errno == ENOTSUP, "unknown volume -> ENOTSUP "
		    "(%d)", errno);
	}

	/* extended attributes, extended stat, rmdir through unlinkat */
	if (argc > 3) {
		char f[1024], d[1024], list[256], val[64];
		struct stat st;
		uint64_t xsize = 99;
		ssize_t n;
		int fd;

		snprintf(d, sizeof(d), "%s/fstest.x", argv[3]);
		snprintf(f, sizeof(f), "%s/file", d);
		mkdir(d, 0755);
		fd = open(f, O_CREAT | O_RDWR, 0644);
		CHECK(setxattr(f, "com.example.a", "hello", 5, 0, 0) == 0,
		    "setxattr (errno %d)", errno);
		CHECK(fsetxattr(fd, "com.example.b", "xy", 2, 0, 0) == 0,
		    "fsetxattr");
		CHECK(setxattr(f, "com.example.a", "z", 1, 0, XATTR_CREATE) == -1 &&
		    errno == EEXIST, "XATTR_CREATE on an existing one -> EEXIST");
		CHECK(setxattr(f, "com.example.c", "z", 1, 0, XATTR_REPLACE) ==
		    -1 && errno == ENOATTR, "XATTR_REPLACE on a missing one -> "
		    "ENOATTR (%d)", errno);
		n = getxattr(f, "com.example.a", NULL, 0, 0, 0);
		CHECK(n == 5, "getxattr size = %zd", n);
		memset(val, 0, sizeof(val));
		n = getxattr(f, "com.example.a", val, sizeof(val), 0, 0);
		CHECK(n == 5 && memcmp(val, "hello", 5) == 0, "getxattr = %.*s",
		    (int)(n > 0 ? n : 0), val);
		n = getxattr(f, "com.example.a", val, 2, 0, 0);
		CHECK(n == -1 && errno == ERANGE, "short buffer -> ERANGE (%d)",
		    errno);
		n = fgetxattr(fd, "com.example.missing", val, sizeof(val), 0, 0);
		CHECK(n == -1 && errno == ENOATTR, "missing -> ENOATTR (%d)",
		    errno);
		n = listxattr(f, NULL, 0, 0);
		CHECK(n == (ssize_t)(strlen("com.example.a") + 1 +
		    strlen("com.example.b") + 1), "listxattr size = %zd", n);
		memset(list, 0, sizeof(list));
		n = flistxattr(fd, list, sizeof(list), 0);
		CHECK(n > 0 && memchr(list, 0, n) != NULL &&
		    (strcmp(list, "com.example.a") == 0 ||
		    strcmp(list, "com.example.b") == 0),
		    "listxattr names: %s, %s", list, list + strlen(list) + 1);
		CHECK(removexattr(f, "com.example.a", 0) == 0 &&
		    fremovexattr(fd, "com.example.b", 0) == 0 &&
		    listxattr(f, NULL, 0, 0) == 0, "removexattr");
		close(fd);
		CHECK(lstat64_extended_test(f, &st, &xsize) == 0 && xsize == 0 &&
		    st.st_size == 0, "lstat_extended: no ACL (size %llu)",
		    (unsigned long long)xsize);
		unlink(f);
		CHECK(unlinkat(AT_FDCWD, d, 0x100 /* AT_REMOVEDIR_DATALESS */) ==
		    0, "unlinkat AT_REMOVEDIR_DATALESS removes a directory (%d)",
		    errno);
	}

	/* renameatx_np (488): RENAME_EXCL, NOFOLLOW_ANY, refusals */
	{
		char t[] = "/tmp/fstest.XXXXXX", a[64], b[64], c[64];
		int fd;

		if (mkdtemp(t) == NULL) {
			CHECK(0, "mkdtemp (%d)", errno);
		} else {
			snprintf(a, sizeof(a), "%s/a", t);
			snprintf(b, sizeof(b), "%s/b", t);
			snprintf(c, sizeof(c), "%s/c", t);
			fd = open(a, O_CREAT | O_WRONLY, 0644);
			close(fd);
			fd = open(b, O_CREAT | O_WRONLY, 0644);
			close(fd);
			CHECK(renameatx_np(AT_FDCWD, a, AT_FDCWD, b, RENAME_EXCL) ==
			    -1 && errno == EEXIST && access(a, F_OK) == 0,
			    "RENAME_EXCL onto an existing name -> EEXIST (%d)",
			    errno);
			/* RENAME_NOFOLLOW_ANY: 0x10, newer than this SDK */
			CHECK(renamex_np(a, c, RENAME_EXCL | 0x10) ==
			    0 && access(a, F_OK) == -1 && access(c, F_OK) == 0,
			    "renamex_np EXCL|NOFOLLOW_ANY to a new name (%d)",
			    errno);
			CHECK(renamex_np(c, b, 0) == 0 && access(c, F_OK) == -1,
			    "renamex_np(0) replaces, as rename (%d)", errno);
			errno = 0;
			CHECK(renamex_np(b, c, RENAME_EXCL | RENAME_SWAP) == -1 &&
			    errno == EINVAL, "EXCL|SWAP -> EINVAL (%d)", errno);
			errno = 0;
			CHECK(renamex_np(b, c, 0x1000) == -1 && errno == EINVAL,
			    "unknown flag -> EINVAL (%d)", errno);
			errno = 0;
			CHECK(renamex_np(b, c, RENAME_SWAP) == -1 && errno == ENOTSUP,
			    "RENAME_SWAP -> ENOTSUP here (%d)", errno);
			unlink(b);
			rmdir(t);
		}
	}

	/* lchown (364): the link's owner, not its target's */
	{
		char t[] = "/tmp/fstest.XXXXXX", f[64], l[64];
		struct stat ls, fs;

		if (mkdtemp(t) != NULL) {
			snprintf(f, sizeof(f), "%s/f", t);
			snprintf(l, sizeof(l), "%s/l", t);
			close(open(f, O_CREAT | O_WRONLY, 0644));
			(void)symlink(f, l);
			errno = 0;
			if (geteuid() == 0)
				CHECK(lchown(l, 1, 2) == 0 && lstat(l, &ls) == 0 &&
				    ls.st_uid == 1 && ls.st_gid == 2 &&
				    stat(f, &fs) == 0 && fs.st_uid == 0,
				    "lchown sets the link's owner (%d)", errno);
			else
				CHECK(lchown(l, getuid(), -1) == 0 &&
				    lchown(l, 0, -1) == -1 && errno == EPERM,
				    "lchown: own uid, another EPERM (%d)", errno);
			unlink(l);
			unlink(f);
			rmdir(t);
		}
	}

	/*
	 * Locks: F_GETLK fills Darwin's 24-byte struct flock and no more;
	 * OFD locks (F_OFD_SETLK/GETLK, 90/92) belong to the open file:
	 * another open conflicts, a dup shares it, the last close frees it.
	 */
	{
		char t[] = "/tmp/fstest.XXXXXX", f[64];
		struct {
			struct flock fl;
			unsigned char guard[8];
		} g;
		struct flock fl;
		int fd1, fd2, fd3, i, ok;

		if (mkdtemp(t) != NULL) {
			snprintf(f, sizeof(f), "%s/locked", t);
			fd1 = open(f, O_CREAT | O_RDWR, 0644);
			fd2 = open(f, O_RDWR);
			write(fd1, "0123456789", 10);

			memset(&g, 0xa5, sizeof(g));
			g.fl.l_type = F_WRLCK;
			g.fl.l_whence = SEEK_SET;
			g.fl.l_start = 0;
			g.fl.l_len = 0;
			g.fl.l_pid = 0;
			ok = fcntl(fd1, F_GETLK, &g.fl) == 0 &&
			    g.fl.l_type == F_UNLCK;
			for (i = 0; i < 8; i++)
				ok &= g.guard[i] == 0xa5;
			CHECK(ok && sizeof(struct flock) == 24,
			    "F_GETLK: no lock, nothing written past the flock");

			memset(&fl, 0, sizeof(fl));
			fl.l_type = F_WRLCK;
			fl.l_whence = SEEK_SET;
			fl.l_start = 2;
			fl.l_len = 3;
			CHECK(fcntl(fd1, 90, &fl) == 0,
			    "F_OFD_SETLK: a write lock on bytes 2-4 (%d)", errno);
			fl.l_type = F_WRLCK;
			errno = 0;
			CHECK(fcntl(fd2, 90, &fl) == -1 &&
			    (errno == EAGAIN || errno == EACCES),
			    "another open of the file: refused (%d)", errno);
			memset(&fl, 0, sizeof(fl));
			fl.l_type = F_WRLCK;
			fl.l_start = 0;
			fl.l_len = 10;
			CHECK(fcntl(fd2, 92, &fl) == 0 && fl.l_type == F_WRLCK &&
			    fl.l_start == 2 && fl.l_len == 3 && fl.l_pid == -1,
			    "F_OFD_GETLK from it: the lock, bytes 2-4, pid -1 "
			    "(type %d start %lld len %lld pid %d)", fl.l_type,
			    (long long)fl.l_start, (long long)fl.l_len, fl.l_pid);
			{
				/* F_OFD_SETLKWTIMEOUT (93): gives up in time */
				struct {
					struct flock fl;
					struct timespec ts;
				} ft;
				struct timespec t0, t1;
				long ms;

				memset(&ft, 0, sizeof(ft));
				ft.fl.l_type = F_WRLCK;
				ft.fl.l_start = 3;
				ft.fl.l_len = 1;
				ft.ts.tv_nsec = 200000000;
				clock_gettime(CLOCK_MONOTONIC, &t0);
				errno = 0;
				i = fcntl(fd2, 93, &ft);
				clock_gettime(CLOCK_MONOTONIC, &t1);
				ms = (t1.tv_sec - t0.tv_sec) * 1000 +
				    (t1.tv_nsec - t0.tv_nsec) / 1000000;
				CHECK(i == -1 && errno == ETIMEDOUT &&
				    ms >= 150 && ms < 2000,
				    "F_OFD_SETLKWTIMEOUT on a held range: "
				    "ETIMEDOUT after %ld ms (%d)", ms, errno);
			}
			memset(&fl, 0, sizeof(fl));
			fl.l_type = F_WRLCK;
			fl.l_start = 6;
			fl.l_len = 2;
			CHECK(fcntl(fd2, 90, &fl) == 0,
			    "a lock on other bytes: granted (%d)", errno);
			fd3 = dup(fd1);
			memset(&fl, 0, sizeof(fl));
			fl.l_type = F_WRLCK;
			fl.l_start = 2;
			fl.l_len = 3;
			CHECK(fcntl(fd3, 90, &fl) == 0,
			    "a dup shares the lock (%d)", errno);
			close(fd1);
			errno = 0;
			CHECK(fcntl(fd2, 90, &fl) == -1,
			    "one descriptor closed: still held (%d)", errno);
			close(fd3);
			CHECK(fcntl(fd2, 90, &fl) == 0,
			    "the last one closed: freed (%d)", errno);
			fl.l_pid = 1;
			errno = 0;
			CHECK(fcntl(fd2, 90, &fl) == -1 && errno == EINVAL,
			    "l_pid not 0: EINVAL (%d)", errno);
			close(fd2);
			unlink(f);
			rmdir(t);
		}
	}

	/*
	 * open_dprotected_np (216): open with a data protection class
	 * (here none, ignored); containermanagerd creates its files so.
	 */
	{
		char p[] = "/tmp/fstest-dp.XXXXXX";
		struct stat st;
		int fd;

		mktemp(p);
		fd = syscall(216, p, O_CREAT | O_RDWR | O_EXCL, 3 /* class C */,
		    0, 0640);
		CHECK(fd >= 0 && write(fd, "dp", 2) == 2 &&
		    fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
		    (st.st_mode & 0777) == 0640 && st.st_size == 2,
		    "open_dprotected_np: a new file, its mode, written (%d)",
		    errno);
		/*
		 * F_GETPROTECTIONCLASS (63), F_SETPROTECTIONCLASS (64): no
		 * content protection on any volume here, ENOTSUP as xnu's
		 * answer without MNT_CPROTECT; a bad descriptor is EBADF.
		 */
		errno = 0;
		CHECK(fd >= 0 && fcntl(fd, 64, 4) == -1 && errno == ENOTSUP,
		    "F_SETPROTECTIONCLASS: ENOTSUP (%d)", errno);
		errno = 0;
		CHECK(fd >= 0 && fcntl(fd, 63) == -1 && errno == ENOTSUP,
		    "F_GETPROTECTIONCLASS: ENOTSUP (%d)", errno);
		errno = 0;
		CHECK(fcntl(-1, 64, 4) == -1 && errno == EBADF,
		    "F_SETPROTECTIONCLASS on a bad descriptor: EBADF (%d)", errno);
		if (fd >= 0)
			close(fd);
		unlink(p);
	}

	printf("%d/%d checks passed\n", checks - fails, checks);
	return (fails != 0);
}
