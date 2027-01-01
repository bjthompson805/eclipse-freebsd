/*
 * threadcwdtest: a current directory for one thread (__pthread_chdir 348,
 * __pthread_fchdir 349), as Spotlight makes an index's files: seen by every
 * kind of relative lookup of that thread, by no other thread, by a child it
 * forks, and gone with -1 and with the thread.  Run in an empty directory
 * of its own, which it makes under /tmp.
 */
#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"

static int failed;

static void
check(const char *what, int ok)
{

	printf("%s: %s\n", ok ? "ok" : "FAILED", what);
	failed += !ok;
}

static int
thread_fchdir(int fd)
{

	return (syscall(349, fd));
}

static int
exists(const char *path)
{
	struct stat st;

	return (stat(path, &st) == 0);
}

/* another thread: looks for the file named arg in its current directory */
static void *
look(void *arg)
{

	return ((void *)(long)exists(arg));
}

static long
other_sees(const char *name)
{
	pthread_t t;
	void *r;

	if (pthread_create(&t, NULL, look, (void *)name) != 0 ||
	    pthread_join(t, &r) != 0)
		return (-1);
	return ((long)r);
}

/* a thread that ends with a directory of its own */
static void *
leave(void *arg)
{

	return ((void *)(long)thread_fchdir(*(int *)arg));
}

int
main(void)
{
	char top[] = "/tmp/threadcwd.XXXXXX", path[PATH_MAX], want[PATH_MAX];
	pthread_t t;
	void *r;
	pid_t pid;
	int dir, fd, i, status;

	if (mkdtemp(top) == NULL || chdir(top) != 0 || mkdir("sub", 0755) != 0 ||
	    (dir = open("sub", O_RDONLY | O_DIRECTORY)) < 0 ||
	    (fd = open("plain", O_CREAT | O_RDWR, 0644)) < 0) {
		perror(top);
		return (1);
	}
	check("-1 without a directory: EBADF",
	    thread_fchdir(-1) == -1 && errno == EBADF);
	check("a bad descriptor: EBADF",
	    thread_fchdir(999) == -1 && errno == EBADF);
	check("a file: ENOTDIR", thread_fchdir(fd) == -1 && errno == ENOTDIR);
	close(fd);

	check("fchdir(sub)", thread_fchdir(dir) == 0);
	check("open creates in it", (fd = open("a", O_CREAT | O_RDWR, 0644)) >= 0);
	close(fd);
	check("stat sees it", exists("a") && !exists("plain"));
	check("rename, mkdir", rename("a", "b") == 0 && mkdir("d", 0755) == 0);
	check("openat(AT_FDCWD)", (fd = openat(AT_FDCWD, "b", O_RDONLY)) >= 0);
	check("F_GETPATH", fcntl(fd, F_GETPATH, path) == 0 &&
	    realpath(top, want) != NULL && strlcat(want, "/sub/b",
	    sizeof(want)) < sizeof(want) && strcmp(path, want) == 0);
	close(fd);
	check("..", exists("../plain"));
	check("another thread isn't in it", other_sees("plain") == 1 &&
	    other_sees("b") == 0);

	if ((pid = fork()) == 0)
		_exit(exists("b") ? 0 : 1);
	check("a forked child is", waitpid(pid, &status, 0) == pid &&
	    status == 0);

	check("chdir by path, from there", syscall(348, "d") == 0 &&
	    exists("../b"));
	check("-1: the process's again", thread_fchdir(-1) == 0 &&
	    exists("plain") && exists("sub/b"));
	check("-1 again: EBADF", thread_fchdir(-1) == -1 && errno == EBADF);

	/* (threads' directories let go, so the directory isn't busy) */
	for (i = 0; i < 2000; i++)
		if (pthread_create(&t, NULL, leave, &dir) != 0 ||
		    pthread_join(t, &r) != 0 || r != NULL)
			break;
	check("2000 threads that end in it", i == 2000);
	check("clean up", unlink("sub/b") == 0 && rmdir("sub/d") == 0 &&
	    rmdir("sub") == 0 && unlink("plain") == 0 && rmdir(top) == 0);
	printf("%s\n", failed ? "FAILED" : "all ok");
	return (failed != 0);
}
