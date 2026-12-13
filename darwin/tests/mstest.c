/*
 * mstest: memorystatus_control (440) as darwin.ko answers it: a process's
 * jetsam priority, user data and memory limits kept and read back (nothing
 * acts on them), from the SET commands and posix_spawn's jetsam attributes;
 * the defaults (priority 180, no limits); kept across exec, reset by fork;
 * the priority list; the errors xnu gives.  Run as root (as xnu, the calls
 * need it; a child checks that others get EPERM).
 */
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"	/* syscall */

extern char **environ;
/* libsystem_kernel, spawn_private.h */
int posix_spawnattr_setjetsam_ext(posix_spawnattr_t *, short, int, int, int);

#define	GET_PRIORITY_LIST		1
#define	SET_PRIORITY_PROPERTIES		2
#define	GET_PRESSURE_STATUS		4
#define	SET_JETSAM_HIGH_WATER_MARK	5
#define	SET_MEMLIMIT_PROPERTIES		7
#define	GET_MEMLIMIT_PROPERTIES		8
#define	LENIENT_ENABLE			11
#define	LENIENT_DISABLE			12
#define	ELEVATED_INACTIVE_ENABLE	14
#define	ELEVATED_INACTIVE_DISABLE	15
#define	SET_PROCESS_IS_MANAGED		16
#define	GET_PROCESS_IS_MANAGED		17
#define	GET_LENIENT_MODE		21
#define	CONVERT_MEMLIMIT_MB		28
#define	GET_PRIORITY_LIST_V2		35

#define	JETSAM_SET			0x8000
#define	JETSAM_ACTIVE_FATAL		0x04

struct entry {
	int32_t pid, priority;
	uint64_t user_data;
	int32_t limit;
	uint32_t state;
};
struct prio_props {
	int32_t priority;
	uint64_t user_data;
};
struct limits {
	int32_t active;
	uint32_t active_attr;
	int32_t inactive;
	uint32_t inactive_attr;
};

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
static int
msc(uint32_t cmd, pid_t pid, uint32_t flags, void *buf, size_t size)
{
	int r = syscall(440, cmd, pid, flags, buf, size);

	return (r == -1 ? -errno : r);
}

static int
get(pid_t pid, struct entry *e)
{
	return (msc(GET_PRIORITY_LIST, pid, 0, e, sizeof(*e)));
}

static int
setprio(pid_t pid, int32_t prio, uint64_t ud, uint32_t flags)
{
	struct prio_props pp = { prio, ud };

	return (msc(SET_PRIORITY_PROPERTIES, pid, flags, &pp, sizeof(pp)));
}

static int
prio(pid_t pid)
{
	struct entry e;

	return (get(pid, &e) < 0 ? -1000 : e.priority);
}

int
main(int argc, char **argv)
{
	struct entry e, *list;
	struct limits l;
	posix_spawnattr_t sa;
	pid_t me = getpid(), pid;
	char *cargv[3];
	int r, st, n, i, found;

	if (argc > 1) {		/* the exec'd image: its own priority */
		r = prio(getpid());
		return (r == 77 ? 0 : 1);
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	if (geteuid() != 0) {
		printf("mstest: run as root\n");
		return (2);
	}

	r = get(me, &e);
	expect(r == 24 && e.pid == me && e.priority == 180 && e.limit == -1 &&
	    e.user_data == 0, "defaults: priority 180, no limit");
	expect(get(99999, &e) == -ESRCH, "no such process: ESRCH");
	expect(msc(GET_PRIORITY_LIST, me, 0, &e, 10) == -EINVAL,
	    "a short buffer: EINVAL");
	expect(msc(999, 0, 0, NULL, 0) == -EINVAL, "unknown command: EINVAL");

	expect(setprio(me, 40, 0x1234, 0) == 0 && get(me, &e) == 24 &&
	    e.priority == 40 && e.user_data == 0x1234,
	    "SET_PRIORITY_PROPERTIES, read back");
	expect(setprio(me, 5, 0, 0) == 0 && prio(me) == 0,
	    "an aging band (5) is idle");
	expect(setprio(me, -1, 0, 0) == 0 && prio(me) == 180,
	    "-1 is the default");
	expect(setprio(me, 300, 0, 0) == -EINVAL, "over the maximum: EINVAL");
	expect(setprio(me, 100, 0, 1) == -EPERM,
	    "an assertion for an unmanaged process: EPERM");
	expect(msc(SET_PROCESS_IS_MANAGED, me, 1, NULL, 0) == 0 &&
	    msc(GET_PROCESS_IS_MANAGED, me, 0, NULL, 0) == 1,
	    "SET/GET_PROCESS_IS_MANAGED");
	expect(setprio(me, 100, 0, 1) == 0 && get(me, &e) == 24 &&
	    e.priority == 100 && (e.state & 0x40) != 0,
	    "an assertion for a managed process, in its state");
	expect(setprio(me, 0, 0, 1) == 0 && get(me, &e) == 24 &&
	    (e.state & 0x40) == 0, "an idle assertion drops it");
	msc(SET_PROCESS_IS_MANAGED, me, 0, NULL, 0);
	expect(msc(GET_PROCESS_IS_MANAGED, me, 0, NULL, 0) == 0,
	    "unmanaged again");

	expect(msc(ELEVATED_INACTIVE_ENABLE, me, 1, NULL, 0) == 0 &&
	    setprio(me, 0, 0, 0) == 0 && prio(me) == 40,
	    "elevated inactive: idle goes to 40");
	expect(msc(ELEVATED_INACTIVE_DISABLE, me, 1, NULL, 0) == 0 &&
	    prio(me) == 0, "and back to idle when disabled");

	l = (struct limits){ 100, 1, 50, 0 };
	expect(msc(SET_MEMLIMIT_PROPERTIES, me, 0, &l, sizeof(l)) == 0,
	    "SET_MEMLIMIT_PROPERTIES");
	memset(&l, 0, sizeof(l));
	expect(msc(GET_MEMLIMIT_PROPERTIES, me, 0, &l, sizeof(l)) == 0 &&
	    l.active == 100 && l.active_attr == 1 && l.inactive == 50 &&
	    l.inactive_attr == 0, "GET_MEMLIMIT_PROPERTIES reads them back");
	expect(msc(SET_JETSAM_HIGH_WATER_MARK, me, 77, NULL, 0) == 0 &&
	    msc(GET_MEMLIMIT_PROPERTIES, me, 0, &l, sizeof(l)) == 0 &&
	    l.active == 77 && l.inactive == 77 && l.active_attr == 0,
	    "SET_JETSAM_HIGH_WATER_MARK: both, not fatal");
	l = (struct limits){ -1, 0, 0, 0 };
	msc(SET_MEMLIMIT_PROPERTIES, me, 0, &l, sizeof(l));
	expect(msc(GET_MEMLIMIT_PROPERTIES, me, 0, &l, sizeof(l)) == 0 &&
	    l.active == -1 && l.inactive == -1, "no limits read back -1");
	expect(msc(GET_MEMLIMIT_PROPERTIES, 0, 0, &l, sizeof(l)) == -EINVAL,
	    "GET_MEMLIMIT_PROPERTIES of pid 0: EINVAL");
	expect(msc(CONVERT_MEMLIMIT_MB, me, 0, NULL, 0) == INT32_MAX &&
	    msc(CONVERT_MEMLIMIT_MB, me, 123, NULL, 0) == 123,
	    "CONVERT_MEMLIMIT_MB: none is INT32_MAX");
	expect(msc(GET_PRESSURE_STATUS, 0, 0, NULL, 0) == 0,
	    "no memory pressure");
	expect(msc(LENIENT_ENABLE, 0, 0, NULL, 0) == 0 &&
	    msc(LENIENT_ENABLE, 0, 0, NULL, 0) == -EINVAL &&
	    msc(GET_LENIENT_MODE, 0, 0, NULL, 0) == 1 &&
	    msc(LENIENT_DISABLE, 0, 0, NULL, 0) == 0 &&
	    msc(GET_LENIENT_MODE, 0, 0, NULL, 0) == 0, "lenient mode");

	/* the list */
	setprio(me, 33, 0, 0);
	n = msc(GET_PRIORITY_LIST, 0, 0, NULL, 0);
	expect(n > 0 && n % 24 == 0, "the list's size");
	list = calloc(1, n + 24 * 16);
	r = msc(GET_PRIORITY_LIST, 0, 0, list, n + 24 * 16);
	found = 0;
	for (i = 0; r > 0 && i < r / 24; i++) {
		if (list[i].pid == me && list[i].priority == 33)
			found = 1;
		if (i > 0 && list[i].priority < list[i - 1].priority)
			found = -100;
	}
	expect(r > 0 && found == 1, "the list has this process, by priority");
	expect(msc(GET_PRIORITY_LIST_V2, me, 0, list, 128) == 128 &&
	    list[0].pid == me, "a v2 entry");
	free(list);

	/* fork: the defaults */
	if ((pid = fork()) == 0)
		_exit(prio(getpid()) == 180 ? 0 : 1);
	waitpid(pid, &st, 0);
	expect(WIFEXITED(st) && WEXITSTATUS(st) == 0, "a fork has the defaults");

	/* exec keeps them */
	cargv[0] = argv[0];
	cargv[1] = "child";
	cargv[2] = NULL;
	if ((pid = fork()) == 0) {
		setprio(getpid(), 77, 0, 0);
		execve(argv[0], cargv, environ);
		_exit(3);
	}
	waitpid(pid, &st, 0);
	expect(WIFEXITED(st) && WEXITSTATUS(st) == 0, "exec keeps them");

	/* posix_spawn's jetsam attributes */
	posix_spawnattr_init(&sa);
	posix_spawnattr_setjetsam_ext(&sa,
	    (short)(JETSAM_SET | JETSAM_ACTIVE_FATAL), 77, 300, 200);
	cargv[0] = "/bin/sleep";
	cargv[1] = "5";
	r = posix_spawn(&pid, "/bin/sleep", NULL, &sa, cargv, environ);
	posix_spawnattr_destroy(&sa);
	memset(&l, 0, sizeof(l));
	expect(r == 0 && prio(pid) == 77 &&
	    msc(GET_MEMLIMIT_PROPERTIES, pid, 0, &l, sizeof(l)) == 0 &&
	    l.active == 300 && l.active_attr == 1 && l.inactive == 200 &&
	    l.inactive_attr == 0, "posix_spawn's jetsam attributes");
	if (r == 0) {
		kill(pid, SIGKILL);
		waitpid(pid, &st, 0);
	}

	/* not root */
	if ((pid = fork()) == 0) {
		setuid(65534);
		_exit(get(getpid(), &e) == -EPERM ? 0 : 1);
	}
	waitpid(pid, &st, 0);
	expect(WIFEXITED(st) && WEXITSTATUS(st) == 0, "not root: EPERM");

	printf("mstest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
