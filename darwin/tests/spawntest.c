/*
 * spawntest: posix_spawn (xnu syscall 244) under darwin.ko. It spawns
 * itself as "spawntest child <check> ...", which looks at what it was
 * given and exits 0 when it is right, so every check is about what the
 * new program actually sees.
 */
#include <mach/mach.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* fixed, high descriptor numbers, clear of whatever pipe() returns */
#define	FD_OPEN		53	/* opened for the child */
#define	FD_CLOSE	50	/* closed for the child */
#define	FD_INHERIT	51	/* close-on-exec here, inherited by the child */
#define	FD_UNNAMED	52	/* unnamed under CLOEXEC_DEFAULT */

extern char **environ;
static int passed, failed;
static char *self;

static void
expect(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (ok)
		passed++;
	else
		failed++;
}

/* ---- the child side ---- */

static int
child(int argc, char **argv)
{
	const char *c = argv[2];
	char buf[256];
	sigset_t set;
	struct sigaction sa;

	if (strcmp(c, "fds") == 0) {
		/* FD_OPEN opened for us, fd 1 the parent's pipe */
		if (write(FD_OPEN, "file action\n", 12) != 12)
			return (1);
		if (write(1, "dup2 to stdout\n", 15) != 15)
			return (2);
		if (fcntl(FD_CLOSE, F_GETFD) != -1 || errno != EBADF)
			return (3);
		if (fcntl(FD_INHERIT, F_GETFD) != 0)	/* not cloexec */
			return (4);
		if (getcwd(buf, sizeof(buf)) == NULL ||
		    strcmp(buf, argv[3]) != 0)
			return (5);
		return (0);
	}
	if (strcmp(c, "cloexec") == 0) {
		/* fd 1 was named (dup2), FD_UNNAMED was not */
		if (fcntl(FD_UNNAMED, F_GETFD) != -1)
			return (1);
		if (write(1, "x", 1) != 1)
			return (2);
		return (0);
	}
	if (strcmp(c, "attrs") == 0) {
		if (getpgid(0) != getpid())
			return (1);
		if (getsid(0) != getpid())
			return (2);
		sigprocmask(SIG_BLOCK, NULL, &set);
		if (!sigismember(&set, SIGUSR1) || sigismember(&set, SIGUSR2))
			return (3);
		sigaction(SIGUSR2, NULL, &sa);
		if (sa.sa_handler != SIG_DFL)	/* parent ignored it */
			return (4);
		sigaction(SIGHUP, NULL, &sa);
		if (sa.sa_handler != SIG_IGN)	/* not in sigdefault */
			return (5);
		return (0);
	}
	if (strcmp(c, "bootstrap") == 0) {
		mach_port_t bp = MACH_PORT_NULL;
		mach_msg_header_t m;

		if (task_get_special_port(mach_task_self(),
		    TASK_BOOTSTRAP_PORT, &bp) != KERN_SUCCESS ||
		    bp == MACH_PORT_NULL)
			return (1);
		memset(&m, 0, sizeof(m));
		m.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
		m.msgh_size = sizeof(m);
		m.msgh_remote_port = bp;
		m.msgh_id = 0x5150;
		if (mach_msg(&m, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(m),
		    0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) != KERN_SUCCESS)
			return (2);
		return (0);
	}
	if (strcmp(c, "excport") == 0) {
		exception_mask_t masks[EXC_TYPES_COUNT];
		mach_port_t ports[EXC_TYPES_COUNT];
		exception_behavior_t beh[EXC_TYPES_COUNT];
		thread_state_flavor_t fl[EXC_TYPES_COUNT];
		mach_msg_type_number_t n = EXC_TYPES_COUNT;

		if (task_get_exception_ports(mach_task_self(),
		    EXC_MASK_BAD_ACCESS, masks, &n, ports, beh, fl) !=
		    KERN_SUCCESS)
			return (1);
		if (n != 1 || !MACH_PORT_VALID(ports[0]) ||
		    beh[0] != EXCEPTION_DEFAULT)
			return (2);
		return (0);
	}
	if (strcmp(c, "pgrp") == 0)
		return (getpgid(0) == getpid() && getsid(0) != getpid() ?
		    0 : 1);
	if (strcmp(c, "exit") == 0)
		return (atoi(argv[3]));
	return (99);
}

/* ---- the parent side ---- */

static int
run(posix_spawn_file_actions_t *fa, posix_spawnattr_t *sa, const char *check,
    const char *arg, pid_t *pidp)
{
	char *av[] = { self, "child", (char *)check, (char *)arg, NULL };
	pid_t pid = -1;
	int err, status;

	err = posix_spawn(&pid, self, fa, sa, av, environ);
	if (pidp != NULL)
		*pidp = pid;
	if (err != 0)
		return (-1000 - err);
	if (waitpid(pid, &status, 0) != pid)
		return (-1);
	return (WIFEXITED(status) ? WEXITSTATUS(status) : -2);
}

int
main(int argc, char **argv)
{
	posix_spawn_file_actions_t fa;
	posix_spawnattr_t sa;
	char out[] = "/tmp/spawntest.XXXXXX", buf[128], cwd[256], msgbuf[128];
	char *av[4];
	sigset_t set;
	pid_t pid, w;
	int p[2], fd, r, status, n;
	short flags;

	if (argc > 2 && strcmp(argv[1], "child") == 0)
		return (child(argc, argv));
	self = argv[0];
	if (self[0] != '/') {
		static char abs[512];
		getcwd(abs, sizeof(abs));
		strlcat(abs, "/", sizeof(abs));
		strlcat(abs, self, sizeof(abs));
		self = abs;
	}

	/* plain, a FreeBSD program */
	av[0] = "true";
	av[1] = NULL;
	r = posix_spawn(&pid, "/usr/bin/true", NULL, NULL, av, environ);
	expect(r == 0 && pid > 0 && waitpid(pid, &status, 0) == pid &&
	    WIFEXITED(status) && WEXITSTATUS(status) == 0,
	    "posix_spawn /usr/bin/true (FreeBSD), exit 0");
	expect(run(NULL, NULL, "exit", "42", NULL) == 42,
	    "posix_spawn itself (Darwin), exit 42");

	/* file actions */
	fd = mkstemp(out);
	close(fd);
	pipe(p);
	fd = open("/dev/null", O_RDONLY);	/* to close in the child */
	dup2(fd, FD_CLOSE);
	close(fd);
	fd = open("/dev/null", O_RDONLY);
	dup2(fd, FD_INHERIT);
	close(fd);
	fcntl(FD_INHERIT, F_SETFD, FD_CLOEXEC);	/* inherit_np clears it */
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, FD_OPEN, out, O_WRONLY | O_TRUNC,
	    0);
	posix_spawn_file_actions_adddup2(&fa, p[1], 1);
	posix_spawn_file_actions_addclose(&fa, FD_CLOSE);
	posix_spawn_file_actions_addinherit_np(&fa, FD_INHERIT);
	posix_spawn_file_actions_addchdir_np(&fa, "/tmp");
	realpath("/tmp", cwd);
	r = run(&fa, NULL, "fds", cwd, NULL);
	posix_spawn_file_actions_destroy(&fa);
	close(p[1]);
	n = read(p[0], buf, sizeof(buf) - 1);
	buf[n > 0 ? n : 0] = '\0';
	close(p[0]);
	snprintf(msgbuf, sizeof(msgbuf), "file actions: open, dup2, close, "
	    "inherit_np, chdir_np (child %d)", r);
	expect(r == 0, msgbuf);
	expect(strcmp(buf, "dup2 to stdout\n") == 0, "the child's stdout "
	    "reached our pipe");
	fd = open(out, O_RDONLY);
	n = read(fd, buf, sizeof(buf) - 1);
	buf[n > 0 ? n : 0] = '\0';
	close(fd);
	unlink(out);
	expect(strcmp(buf, "file action\n") == 0,
	    "the opened file got the child's write");
	close(FD_CLOSE);
	close(FD_INHERIT);

	/* POSIX_SPAWN_CLOEXEC_DEFAULT */
	fd = open("/dev/null", O_RDONLY);
	dup2(fd, FD_UNNAMED);
	close(fd);
	pipe(p);
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, p[1], 1);
	posix_spawnattr_init(&sa);
	posix_spawnattr_setflags(&sa, POSIX_SPAWN_CLOEXEC_DEFAULT);
	r = run(&fa, &sa, "cloexec", NULL, NULL);
	posix_spawnattr_destroy(&sa);
	posix_spawn_file_actions_destroy(&fa);
	close(p[1]);
	n = read(p[0], buf, 1);
	close(p[0]);
	close(FD_UNNAMED);
	snprintf(msgbuf, sizeof(msgbuf), "CLOEXEC_DEFAULT: an unnamed fd "
	    "closed, the dup2'd one kept (child %d)", r);
	expect(r == 0 && n == 1, msgbuf);

	/* attributes */
	signal(SIGUSR2, SIG_IGN);
	signal(SIGHUP, SIG_IGN);
	posix_spawnattr_init(&sa);
	posix_spawnattr_setflags(&sa, POSIX_SPAWN_SETSID |
	    POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	posix_spawnattr_setsigmask(&sa, &set);
	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	posix_spawnattr_setsigdefault(&sa, &set);
	r = run(NULL, &sa, "attrs", NULL, NULL);
	posix_spawnattr_destroy(&sa);
	signal(SIGUSR2, SIG_DFL);
	signal(SIGHUP, SIG_DFL);
	snprintf(msgbuf, sizeof(msgbuf), "SETSID (own group and session), "
	    "SETSIGMASK, SETSIGDEF (child %d)", r);
	expect(r == 0, msgbuf);
	posix_spawnattr_init(&sa);
	posix_spawnattr_setflags(&sa, POSIX_SPAWN_SETPGROUP);
	posix_spawnattr_setpgroup(&sa, 0);
	r = run(NULL, &sa, "pgrp", NULL, NULL);
	posix_spawnattr_destroy(&sa);
	snprintf(msgbuf, sizeof(msgbuf), "SETPGROUP 0: the child leads its "
	    "own group, in our session (child %d)", r);
	expect(r == 0, msgbuf);

	/* port actions */
	{
		mach_port_t rp;
		struct {
			mach_msg_header_t h;
			char pad[64];
		} m;

		mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
		    &rp);
		mach_port_insert_right(mach_task_self(), rp, rp,
		    MACH_MSG_TYPE_MAKE_SEND);
		posix_spawnattr_init(&sa);
		posix_spawnattr_setspecialport_np(&sa, rp,
		    TASK_BOOTSTRAP_PORT);
		r = run(NULL, &sa, "bootstrap", NULL, NULL);
		posix_spawnattr_destroy(&sa);
		memset(&m, 0, sizeof(m));
		n = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
		    sizeof(m), rp, 1000, MACH_PORT_NULL);
		snprintf(msgbuf, sizeof(msgbuf), "setspecialport_np bootstrap:"
		    " the child's message arrived (child %d, 0x%x)", r, n);
		expect(r == 0 && n == 0 && m.h.msgh_id == 0x5150, msgbuf);

		posix_spawnattr_init(&sa);
		posix_spawnattr_setexceptionports_np(&sa, EXC_MASK_BAD_ACCESS,
		    rp, EXCEPTION_DEFAULT, THREAD_STATE_NONE);
		r = run(NULL, &sa, "excport", NULL, NULL);
		posix_spawnattr_destroy(&sa);
		snprintf(msgbuf, sizeof(msgbuf), "setexceptionports_np: the "
		    "child has it (child %d)", r);
		expect(r == 0, msgbuf);
		mach_port_mod_refs(mach_task_self(), rp,
		    MACH_PORT_RIGHT_RECEIVE, -1);
		mach_port_deallocate(mach_task_self(), rp);
	}

	/* POSIX_SPAWN_SETEXEC from a forked child */
	pid = fork();
	if (pid == 0) {
		char *av3[] = { self, "child", "exit", "23", NULL };

		posix_spawnattr_init(&sa);
		posix_spawnattr_setflags(&sa, POSIX_SPAWN_SETEXEC);
		r = posix_spawn(NULL, self, NULL, &sa, av3, environ);
		_exit(100 + r);		/* only if it failed */
	}
	expect(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
	    WEXITSTATUS(status) == 23, "SETEXEC replaces the caller "
	    "(exit 23)");

	/* failure: the error, and no child left behind */
	av[0] = "nothing";
	av[1] = NULL;
	pid = -1;
	r = posix_spawn(&pid, "/nonexistent/program", NULL, NULL, av, environ);
	snprintf(msgbuf, sizeof(msgbuf), "missing program: ENOENT (%d)", r);
	expect(r == ENOENT, msgbuf);
	usleep(100 * 1000);
	w = waitpid(-1, &status, WNOHANG);
	snprintf(msgbuf, sizeof(msgbuf), "and nothing to wait for "
	    "(waitpid %d, errno %d)", (int)w, errno);
	expect(w == -1 && errno == ECHILD, msgbuf);

	posix_spawnattr_init(&sa);
	posix_spawnattr_setflags(&sa, POSIX_SPAWN_START_SUSPENDED);
	r = run(NULL, &sa, "exit", "0", NULL);
	posix_spawnattr_destroy(&sa);
	snprintf(msgbuf, sizeof(msgbuf), "START_SUSPENDED: ENOTSUP for now "
	    "(%d)", r);
	expect(r == -1000 - ENOTSUP, msgbuf);

	/* system(3) is posix_spawn of /bin/sh */
	r = system("exit 3");
	expect(WIFEXITED(r) && WEXITSTATUS(r) == 3, "system(\"exit 3\")");

	printf("spawntest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
