/*
 * guardtest: the guarded descriptor calls darwin.ko accepts (darwin_file.c)
 * through the raw system calls: guarded_open_np (441) and its checks,
 * guarded_open_dprotected_np (484), guarded_write_np (485),
 * guarded_pwrite_np (486), guarded_writev_np (487) and guarded_close_np
 * (442).  Guards are read (EFAULT for a bad one) but not enforced.  SQLite
 * writes its databases through these on macOS.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"	/* syscall */

#define	GUARD_CLOSE	0x1
#define	GUARD_DUP	0x2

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

/* the result, or -errno */
static long
sc(int n, long a, long b, long c, long d, long e, long f, long g)
{
	long r = syscall(n, a, b, c, d, e, f, g);

	return (r == -1 ? -errno : r);
}

int
main(void)
{
	char path[] = "/tmp/guardtest.XXXXXX", buf[32];
	uint64_t guard = 0x1234, zero = 0;
	struct iovec iov[2];
	long fd, fd2, r;
	int tmp;

	setvbuf(stdout, NULL, _IONBF, 0);
	if ((tmp = mkstemp(path)) < 0) {
		printf("guardtest: mkstemp failed\n");
		return (2);
	}
	close(tmp);

	expect(sc(441, (long)path, (long)&guard, GUARD_CLOSE | GUARD_DUP,
	    O_RDWR, 0, 0, 0) == -EINVAL, "guarded_open_np without O_CLOEXEC: "
	    "EINVAL");
	expect(sc(441, (long)path, (long)&zero, GUARD_CLOSE | GUARD_DUP,
	    O_RDWR | O_CLOEXEC, 0, 0, 0) == -EINVAL, "a zero guard: EINVAL");
	fd = sc(441, (long)path, (long)&guard, GUARD_CLOSE | GUARD_DUP,
	    O_RDWR | O_CLOEXEC | O_TRUNC, 0, 0, 0);
	expect(fd >= 0, "guarded_open_np");

	expect(sc(485, fd, (long)&guard, (long)"hello", 5, 0, 0, 0) == 5,
	    "guarded_write_np");
	expect(sc(486, fd, (long)&guard, (long)"XY", 2, 1, 0, 0) == 2,
	    "guarded_pwrite_np at an offset");
	iov[0].iov_base = " wor";
	iov[0].iov_len = 4;
	iov[1].iov_base = "ld";
	iov[1].iov_len = 2;
	expect(sc(487, fd, (long)&guard, (long)iov, 2, 0, 0, 0) == 6,
	    "guarded_writev_np");
	expect(sc(486, fd, 0, (long)"Z", 1, 0, 0, 0) == -EFAULT,
	    "a guard that can't be read: EFAULT");
	memset(buf, 0, sizeof(buf));
	r = pread((int)fd, buf, sizeof(buf) - 1, 0);
	expect(r == 11 && strcmp(buf, "hXYlo world") == 0,
	    "the file has every write");

	fd2 = sc(484, (long)path, (long)&guard, GUARD_CLOSE | GUARD_DUP,
	    O_RDONLY | O_CLOEXEC, 3, 0, 0);
	memset(buf, 0, sizeof(buf));
	expect(fd2 >= 0 && read((int)fd2, buf, 5) == 5 &&
	    memcmp(buf, "hXYlo", 5) == 0,
	    "guarded_open_dprotected_np (class 3) reads it");
	expect(sc(442, fd2, (long)&guard, 0, 0, 0, 0, 0) == 0,
	    "guarded_close_np");
	expect(sc(485, fd2, (long)&guard, (long)"x", 1, 0, 0, 0) == -EBADF,
	    "a write after the close: EBADF");
	sc(442, fd, (long)&guard, 0, 0, 0, 0, 0);
	unlink(path);

	printf("guardtest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
