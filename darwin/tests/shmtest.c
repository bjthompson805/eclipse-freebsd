/*
 * shmtest: POSIX shared memory names as Darwin takes them: with or without
 * a leading '/' (notifyd's has none), at most 31 characters, not empty.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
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

int
main(void)
{
	char name[64];
	int fd, fd2;
	char *p, *q;

	snprintf(name, sizeof(name), "shmtest.%d", (int)getpid());
	fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
	expect(fd >= 0, "shm_open of a name without '/' creates it");
	expect(fd >= 0 && ftruncate(fd, 4096) == 0, "ftruncate");
	p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	expect(p != MAP_FAILED, "mmap");
	if (p != MAP_FAILED)
		strcpy(p, "hello");
	fd2 = shm_open(name, O_RDWR, 0);
	q = fd2 >= 0 ? mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd2, 0) :
	    MAP_FAILED;
	expect(q != MAP_FAILED && strcmp(q, "hello") == 0,
	    "opened again by name: the same object");
	expect((fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0, "close-on-exec");
	expect(shm_unlink(name) == 0, "shm_unlink of the name without '/'");
	errno = 0;
	expect(shm_open(name, O_RDWR, 0) == -1 && errno == ENOENT,
	    "gone after shm_unlink (ENOENT)");
	errno = 0;
	expect(shm_open("", O_RDWR | O_CREAT, 0600) == -1 && errno == EINVAL,
	    "empty name: EINVAL");
	errno = 0;
	expect(shm_open("0123456789012345678901234567890123", O_RDWR | O_CREAT,
	    0600) == -1 && errno == ENAMETOOLONG,
	    "a 34-character name: ENAMETOOLONG");
	snprintf(name, sizeof(name), "/shmtest.%d", (int)getpid());
	fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
	expect(fd >= 0 && shm_unlink(name) == 0, "a name with '/' still works");
	printf("shmtest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
