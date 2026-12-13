/*
 * iopoltest: iopolicysys (322) as darwin.ko answers it, through libSystem's
 * setiopolicy_np/getiopolicy_np and the raw call.  Policies are checked as
 * xnu checks them and read back; the disk policy reads back as xnu's tier
 * (IMPORTANT and DEFAULT as DEFAULT, DARWIN_BG unset as UTILITY).  Process
 * policies are inherited by a forked child; thread ones aren't shared.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"	/* syscall */

#define	CMD_GET	1
#define	CMD_SET	2

struct iopol_param {
	int scope, iotype, policy;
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

/* The raw call: 0 or errno; GET's policy in *outp. */
static int
iopol(int cmd, int type, int scope, int policy, int *outp)
{
	struct iopol_param p = { scope, type, policy };

	if (syscall(322, cmd, &p) != 0)
		return (errno);
	if (outp != NULL)
		*outp = p.policy;
	return (0);
}

static int
get(int type, int scope)
{
	int v = -1;

	return (iopol(CMD_GET, type, scope, 0, &v) == 0 ? v : -1);
}

static void *
thread_main(void *arg)
{
	int *res = arg;

	res[0] = getiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD);
	res[1] = setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD,
	    IOPOL_UTILITY);
	res[2] = getiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD);
	return (NULL);
}

int
main(void)
{
	pthread_t t;
	int res[3], st, v;
	pid_t pid;

	/* the disk policy */
	expect(getiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS) ==
	    IOPOL_DEFAULT, "a new process: DEFAULT");
	expect(setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS,
	    IOPOL_THROTTLE) == 0, "set THROTTLE (xpcproxy's LowPriorityIO)");
	expect(getiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS) ==
	    IOPOL_THROTTLE, "reads back THROTTLE");
	setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS, IOPOL_IMPORTANT);
	expect(getiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS) ==
	    IOPOL_DEFAULT, "IMPORTANT reads back as DEFAULT (tier 0)");
	setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS, IOPOL_STANDARD);
	expect(getiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS) ==
	    IOPOL_STANDARD, "STANDARD");
	expect(iopol(CMD_SET, IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS, 9,
	    NULL) == EINVAL, "policy 9: EINVAL");
	expect(iopol(CMD_SET, IOPOL_TYPE_DISK, 7, IOPOL_THROTTLE, NULL) ==
	    EINVAL, "scope 7: EINVAL");
	expect(iopol(3, IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS, 0, NULL) ==
	    EINVAL, "command 3: EINVAL");
	expect(iopol(CMD_GET, 1000, IOPOL_SCOPE_PROCESS, 0, NULL) == EINVAL,
	    "type 1000: EINVAL");

	/* DARWIN_BG */
	expect(get(IOPOL_TYPE_DISK, IOPOL_SCOPE_DARWIN_BG) == IOPOL_UTILITY,
	    "DARWIN_BG unset: UTILITY");
	expect(iopol(CMD_SET, IOPOL_TYPE_DISK, IOPOL_SCOPE_DARWIN_BG,
	    IOPOL_IMPORTANT, NULL) == EINVAL, "DARWIN_BG IMPORTANT: EINVAL");
	expect(iopol(CMD_SET, IOPOL_TYPE_DISK, IOPOL_SCOPE_DARWIN_BG,
	    IOPOL_THROTTLE, NULL) == 0 &&
	    get(IOPOL_TYPE_DISK, IOPOL_SCOPE_DARWIN_BG) == IOPOL_THROTTLE,
	    "DARWIN_BG THROTTLE");

	/* thread scope: its own, not the process's or another thread's */
	expect(setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD,
	    IOPOL_PASSIVE) == 0 &&
	    getiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD) ==
	    IOPOL_PASSIVE, "the main thread: PASSIVE");
	memset(res, 0xff, sizeof(res));
	pthread_create(&t, NULL, thread_main, res);
	pthread_join(t, NULL);
	expect(res[0] == IOPOL_DEFAULT && res[1] == 0 &&
	    res[2] == IOPOL_UTILITY, "a new thread: DEFAULT, then UTILITY");
	expect(getiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD) ==
	    IOPOL_PASSIVE && getiopolicy_np(IOPOL_TYPE_DISK,
	    IOPOL_SCOPE_PROCESS) == IOPOL_STANDARD,
	    "the main thread and the process keep theirs");

	/* VFS types */
	expect(get(2, IOPOL_SCOPE_PROCESS) == 0 &&
	    setiopolicy_np(2, IOPOL_SCOPE_PROCESS, 1) == 0 &&
	    get(2, IOPOL_SCOPE_PROCESS) == 1, "ATIME_UPDATES off");
	expect(setiopolicy_np(3, IOPOL_SCOPE_THREAD, 2) == 0 &&
	    get(3, IOPOL_SCOPE_THREAD) == 2 && get(3, IOPOL_SCOPE_PROCESS) == 0,
	    "MATERIALIZE_DATALESS_FILES on, thread scope");
	expect(iopol(CMD_SET, 3, IOPOL_SCOPE_PROCESS, 3, NULL) == EINVAL,
	    "MATERIALIZE_DATALESS_FILES 3: EINVAL");
	expect(iopol(CMD_SET, 5, IOPOL_SCOPE_THREAD, 1, NULL) == EINVAL,
	    "TRIGGER_RESOLVE, thread scope: EINVAL");
	expect(iopol(CMD_SET, 11, IOPOL_SCOPE_PROCESS, 0, NULL) == EINVAL &&
	    iopol(CMD_SET, 11, IOPOL_SCOPE_PROCESS, 1, NULL) == 0 &&
	    iopol(CMD_SET, 11, IOPOL_SCOPE_PROCESS, 0, NULL) == EINVAL &&
	    get(11, IOPOL_SCOPE_PROCESS) == 1, "ALTLINK: on, never off");
	v = iopol(CMD_SET, 6, IOPOL_SCOPE_PROCESS, 1, NULL);
	expect(geteuid() == 0 ? v == 0 : v == EPERM,
	    "IGNORE_CONTENT_PROTECTION: root only");
	expect(get(6, IOPOL_SCOPE_PROCESS) == (geteuid() == 0),
	    "IGNORE_CONTENT_PROTECTION reads back");

	/* fork: the child has the process policies */
	if ((pid = fork()) == 0)
		_exit(getiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS) ==
		    IOPOL_STANDARD && get(2, IOPOL_SCOPE_PROCESS) == 1 &&
		    get(11, IOPOL_SCOPE_PROCESS) == 1 ? 0 : 1);
	waitpid(pid, &st, 0);
	expect(WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "a forked child inherits them");

	printf("iopoltest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
