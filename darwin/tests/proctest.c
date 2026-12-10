/*
 * The everyday BSD calls under darwin.ko: fork/vfork/execve/wait4 (exit,
 * signal, stop and continue status), getrusage, process groups, sigpending
 * and sigsuspend with Darwin's 32-bit sigset_t, setitimer/getitimer,
 * select and poll, the *at calls with Darwin's AT_FDCWD and AT_* flags,
 * utimes/futimes, readv/writev.  Build: semtest.sh proctest.
 * Run: proctest <scratch dir>
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>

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

static volatile sig_atomic_t got_alrm, got_usr1;

static void
on_alrm(int sig)
{
	(void)sig;
	got_alrm++;
}

static void
on_usr1(int sig)
{
	(void)sig;
	got_usr1++;
}

int
main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char path[1024], buf[256], a[8], b[8];
	struct rusage ru;
	struct itimerval itv, oitv;
	struct timeval tv, times[2];
	struct pollfd pfd;
	struct iovec iov[2];
	struct stat st;
	sigset_t set, old;
	fd_set rfds;
	pid_t pid, r;
	int status, p[2], dfd, fd, n;

	/* fork: child sees 0, parent the child's pid */
	pid = fork();
	if (pid == 0)
		_exit(42);
	CHECK(pid > 0, "fork = %d", pid);
	r = wait4(pid, &status, 0, &ru);
	CHECK(r == pid && WIFEXITED(status) && WEXITSTATUS(status) == 42,
	    "wait4: exited 42 (status %#x)", status);

	/* vfork + execve of a FreeBSD binary (cross-ABI exec) */
	pid = vfork();
	if (pid == 0) {
		char *av[] = { "true", NULL };
		execve("/usr/bin/true", av, NULL);
		_exit(99);
	}
	r = waitpid(pid, &status, 0);
	CHECK(r == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "vfork + execve /usr/bin/true (status %#x)", status);

	/* execve of a Darwin binary */
	pid = fork();
	if (pid == 0) {
		char *av[] = { "tput", "cols", NULL };
		char *ev[] = { "TERM=vt100", NULL };
		int nul = open("/dev/null", O_WRONLY);
		dup2(nul, 1);
		execve("/usr/bin/tput", av, ev);
		_exit(99);
	}
	r = waitpid(pid, &status, 0);
	CHECK(r == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "fork + execve /usr/bin/tput (Darwin) (status %#x)", status);

	/* killed by a signal */
	pid = fork();
	if (pid == 0) {
		pause();
		_exit(0);
	}
	usleep(20000);
	kill(pid, SIGTERM);
	r = waitpid(pid, &status, 0);
	CHECK(r == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM,
	    "WIFSIGNALED SIGTERM (status %#x)", status);

	/* stopped, continued, WNOHANG */
	pid = fork();
	if (pid == 0) {
		for (;;)
			pause();
	}
	r = waitpid(pid, &status, WNOHANG);
	CHECK(r == 0, "WNOHANG with a live child = %d", r);
	kill(pid, SIGSTOP);
	r = waitpid(pid, &status, WUNTRACED);
	CHECK(r == pid && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP,
	    "WUNTRACED: stopped by SIGSTOP (status %#x)", status);
	kill(pid, SIGCONT);
	r = waitpid(pid, &status, WCONTINUED);
	CHECK(r == pid && WIFCONTINUED(status) && !WIFSTOPPED(status),
	    "WCONTINUED: continued (status %#x)", status);
	kill(pid, SIGKILL);
	waitpid(pid, &status, 0);

	/*
	 * getrusage: Darwin's ru_maxrss is in bytes (FreeBSD's in KiB). The
	 * kernel samples it at clock ticks, so a short run can read under
	 * 1 MiB; 100 KiB still tells bytes from KiB.
	 */
	CHECK(getrusage(RUSAGE_SELF, &ru) == 0 && ru.ru_maxrss > 100 * 1024,
	    "getrusage maxrss %ld bytes", ru.ru_maxrss);
	CHECK(ru.ru_utime.tv_usec >= 0 && ru.ru_utime.tv_usec < 1000000,
	    "ru_utime %ld.%06d", ru.ru_utime.tv_sec, ru.ru_utime.tv_usec);

	/* process groups and sessions */
	CHECK(getpgrp() == getpgid(0), "getpgrp %d == getpgid(0)", getpgrp());
	CHECK(getsid(0) > 0, "getsid %d", getsid(0));
	pid = fork();
	if (pid == 0)
		_exit(setsid() == getpid() && getsid(0) == getpid() ? 0 : 1);
	waitpid(pid, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "setsid in a child");
	n = umask(022);
	CHECK(umask(n) == 022, "umask");

	/* sigpending, sigsuspend */
	signal(SIGUSR1, on_usr1);
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	sigprocmask(SIG_BLOCK, &set, &old);
	kill(getpid(), SIGUSR1);
	sigemptyset(&set);
	CHECK(sigpending(&set) == 0 && sigismember(&set, SIGUSR1),
	    "sigpending shows SIGUSR1 (%#x)", *(unsigned *)&set);
	sigemptyset(&set);
	r = sigsuspend(&set);
	CHECK(r == -1 && errno == EINTR && got_usr1 == 1,
	    "sigsuspend delivered SIGUSR1");
	sigprocmask(SIG_SETMASK, NULL, &set);
	CHECK(sigismember(&set, SIGUSR1), "sigsuspend restored the mask");
	sigprocmask(SIG_SETMASK, &old, NULL);

	/* interval timer */
	signal(SIGALRM, on_alrm);
	memset(&itv, 0, sizeof(itv));
	itv.it_value.tv_usec = 50000;
	CHECK(setitimer(ITIMER_REAL, &itv, &oitv) == 0, "setitimer 50 ms");
	CHECK(getitimer(ITIMER_REAL, &oitv) == 0 &&
	    oitv.it_value.tv_sec == 0 && oitv.it_value.tv_usec > 0 &&
	    oitv.it_value.tv_usec <= 50000, "getitimer: %d us left",
	    oitv.it_value.tv_usec);
	usleep(150000);
	CHECK(got_alrm == 1, "SIGALRM delivered");

	/* select and poll */
	pipe(p);
	FD_ZERO(&rfds);
	FD_SET(p[0], &rfds);
	tv.tv_sec = 0;
	tv.tv_usec = 30000;
	n = select(p[0] + 1, &rfds, NULL, NULL, &tv);
	CHECK(n == 0, "select empty pipe times out (%d)", n);
	write(p[1], "x", 1);
	FD_ZERO(&rfds);
	FD_SET(p[0], &rfds);
	tv.tv_sec = 1;
	tv.tv_usec = 0;
	n = select(p[0] + 1, &rfds, NULL, NULL, &tv);
	CHECK(n == 1 && FD_ISSET(p[0], &rfds), "select readable");
	pfd.fd = p[0];
	pfd.events = POLLIN;
	pfd.revents = 0;
	CHECK(poll(&pfd, 1, 100) == 1 && (pfd.revents & POLLIN),
	    "poll readable");

	/* readv / writev */
	iov[0].iov_base = "ab";
	iov[0].iov_len = 2;
	iov[1].iov_base = "cd";
	iov[1].iov_len = 2;
	read(p[0], buf, 1);
	CHECK(writev(p[1], iov, 2) == 4, "writev");
	memset(a, 0, sizeof(a));
	memset(b, 0, sizeof(b));
	iov[0].iov_base = a;
	iov[0].iov_len = 1;
	iov[1].iov_base = b;
	iov[1].iov_len = 3;
	CHECK(readv(p[0], iov, 2) == 4 && strcmp(a, "a") == 0 &&
	    strcmp(b, "bcd") == 0, "readv");

	/* *at calls */
	snprintf(path, sizeof(path), "%s/proctest.d", dir);
	CHECK(mkdir(path, 0755) == 0 || errno == EEXIST, "mkdir %s", path);
	dfd = open(path, O_RDONLY | O_DIRECTORY);
	CHECK(dfd >= 0, "open dir");
	CHECK(mkdirat(dfd, "sub", 0700) == 0, "mkdirat");
	fd = openat(dfd, "f", O_CREAT | O_WRONLY | O_TRUNC, 0600);
	CHECK(fd >= 0 && write(fd, "hello", 5) == 5, "openat + write");
	CHECK(fchmodat(dfd, "f", 0640, 0) == 0 &&
	    fstatat(dfd, "f", &st, 0) == 0 && (st.st_mode & 0777) == 0640,
	    "fchmodat 0640 (%o)", st.st_mode & 0777);
	CHECK(faccessat(dfd, "f", R_OK, 0) == 0, "faccessat R_OK");
	CHECK(faccessat(AT_FDCWD, "/nonexistent", F_OK, 0) == -1 &&
	    errno == ENOENT, "faccessat AT_FDCWD missing -> ENOENT");
	CHECK(linkat(dfd, "f", dfd, "hard", 0) == 0 &&
	    fstatat(dfd, "f", &st, 0) == 0 && st.st_nlink == 2, "linkat");
	CHECK(symlinkat("f", dfd, "sym") == 0, "symlinkat");
	n = readlinkat(dfd, "sym", buf, sizeof(buf));
	CHECK(n == 1 && buf[0] == 'f', "readlinkat = %.*s", n > 0 ? n : 0,
	    buf);
	CHECK(fstatat(dfd, "sym", &st, AT_SYMLINK_NOFOLLOW) == 0 &&
	    S_ISLNK(st.st_mode), "fstatat AT_SYMLINK_NOFOLLOW sees a link");
	CHECK(fchownat(dfd, "f", getuid(), getgid(), 0) == 0, "fchownat");
	CHECK(renameat(dfd, "hard", dfd, "hard2") == 0 &&
	    fstatat(dfd, "hard2", &st, 0) == 0, "renameat");

	/* utimes / futimes */
	times[0].tv_sec = 1000000000;
	times[0].tv_usec = 0;
	times[1].tv_sec = 1234567890;
	times[1].tv_usec = 250000;
	snprintf(buf, sizeof(buf), "%s/f", path);
	CHECK(utimes(buf, times) == 0 && stat(buf, &st) == 0 &&
	    st.st_mtimespec.tv_sec == 1234567890 &&
	    st.st_mtimespec.tv_nsec == 250000000,
	    "utimes: mtime %ld.%09ld", st.st_mtimespec.tv_sec,
	    st.st_mtimespec.tv_nsec);
	times[1].tv_sec = 1500000000;
	CHECK(futimes(fd, times) == 0 && fstat(fd, &st) == 0 &&
	    st.st_mtimespec.tv_sec == 1500000000, "futimes");
	close(fd);

	CHECK(unlinkat(dfd, "sym", 0) == 0 && unlinkat(dfd, "hard2", 0) == 0 &&
	    unlinkat(dfd, "f", 0) == 0, "unlinkat files");
	CHECK(unlinkat(dfd, "sub", 0) == -1 && errno == EPERM,
	    "unlinkat dir without AT_REMOVEDIR refused (errno %d)", errno);
	CHECK(unlinkat(dfd, "sub", AT_REMOVEDIR) == 0, "unlinkat AT_REMOVEDIR");
	close(dfd);
	CHECK(rmdir(path) == 0, "rmdir");

	/* pathconf: 1-9 shared, the later POSIX names renumbered */
	CHECK(pathconf("/", _PC_NAME_MAX) == 255, "_PC_NAME_MAX %ld",
	    pathconf("/", _PC_NAME_MAX));
	CHECK(pathconf("/", _PC_FILESIZEBITS) >= 64, "_PC_FILESIZEBITS %ld",
	    pathconf("/", _PC_FILESIZEBITS));
	CHECK(pathconf("/", _PC_CASE_SENSITIVE) == 1, "_PC_CASE_SENSITIVE");
	CHECK(fpathconf(p[0], _PC_PIPE_BUF) > 0, "fpathconf _PC_PIPE_BUF %ld",
	    fpathconf(p[0], _PC_PIPE_BUF));
	errno = 0;
	CHECK(pathconf("/", _PC_NAME_CHARS_MAX) == -1 && errno == EINVAL,
	    "_PC_NAME_CHARS_MAX refused (errno %d)", errno);

	printf("%d/%d checks passed\n", checks - fails, checks);
	return (fails != 0);
}
