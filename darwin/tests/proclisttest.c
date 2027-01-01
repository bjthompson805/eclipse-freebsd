/*
 * proclisttest: what ps and Activity Monitor (sysmond) list processes with:
 * kern.proc.all, .pgrp, .uid and .ruid, sysctl.proc_cputype of a pid, and
 * PROC_PIDTASKINFO.  Build: sh semtest.sh proclisttest.
 */
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <errno.h>
#include <libproc.h>
#include <pthread.h>
#include <signal.h>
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

/* The list, *np records; NULL if it failed. */
static struct kinfo_proc *
list(int what, int arg, int mibs, size_t *np)
{
	int mib[4] = { CTL_KERN, KERN_PROC, what, arg };
	struct kinfo_proc *kp;
	size_t len = 0;

	*np = 0;
	if (sysctl(mib, mibs, NULL, &len, NULL, 0) != 0 || len == 0 ||
	    (kp = malloc(len)) == NULL)
		return (NULL);
	if (sysctl(mib, mibs, kp, &len, NULL, 0) != 0) {
		free(kp);
		return (NULL);
	}
	*np = len / sizeof(*kp);
	return (kp);
}

static int
has(const struct kinfo_proc *kp, size_t n, pid_t pid)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (kp[i].kp_proc.p_pid == pid)
			return (1);
	return (0);
}

static void *
sleeper(void *arg)
{
	sleep(20);
	return (arg);
}

int
main(void)
{
	struct kinfo_proc *kp, one[1];
	struct proc_taskinfo ti, ti2;
	pthread_t t;
	pid_t child, me = getpid();
	size_t i, len, n, bad;
	volatile unsigned long spin;
	char *mem;
	int cpu, mib[8], r;

	if ((child = fork()) == 0) {
		setpgid(0, 0);
		sleep(20);
		_exit(0);
	}
	setpgid(child, child);

	kp = list(KERN_PROC_ALL, 0, 4, &n);
	printf("kern.proc.all: %zu\n", n);
	expect(kp != NULL && has(kp, n, me) && has(kp, n, child),
	    "kern.proc.all has this process and its child");
	free(kp);
	kp = list(KERN_PROC_ALL, 0, 3, &n);
	expect(kp != NULL && has(kp, n, me), "kern.proc.all without an argument");
	free(kp);
	kp = list(KERN_PROC_PGRP, child, 4, &n);
	expect(kp != NULL && n == 1 && has(kp, n, child),
	    "kern.proc.pgrp has the child alone");
	free(kp);
	kp = list(KERN_PROC_UID, geteuid(), 4, &n);
	for (bad = i = 0; i < n; i++)
		bad += kp[i].kp_eproc.e_ucred.cr_uid != geteuid();
	expect(kp != NULL && has(kp, n, me) && bad == 0, "kern.proc.uid");
	free(kp);
	kp = list(KERN_PROC_RUID, getuid(), 4, &n);
	expect(kp != NULL && has(kp, n, me), "kern.proc.ruid");
	free(kp);

	mib[0] = CTL_KERN, mib[1] = KERN_PROC, mib[2] = KERN_PROC_ALL;
	mib[3] = 0;
	len = sizeof(one);
	r = sysctl(mib, 4, one, &len, NULL, 0);
	expect(r == -1 && errno == ENOMEM && len == sizeof(one),
	    "a short buffer: what fits, and ENOMEM");

	len = 7;
	r = sysctlnametomib("sysctl.proc_cputype", mib, &len);
	expect(r == 0 && len < 8, "sysctl.proc_cputype has a mib");
	if (r == 0) {
		mib[len] = child;
		i = sizeof(cpu);
		r = sysctl(mib, (u_int)len + 1, &cpu, &i, NULL, 0);
		expect(r == 0 && cpu == 0x0100000c, "the child's is arm64");
	}

	pthread_create(&t, NULL, sleeper, NULL);
	r = proc_pidinfo(me, PROC_PIDTASKINFO, 0, &ti, sizeof(ti));
	expect(r == (int)sizeof(ti), "PROC_PIDTASKINFO");
	printf("resident %llu, virtual %llu, threads %d, running %d\n",
	    ti.pti_resident_size, ti.pti_virtual_size, ti.pti_threadnum,
	    ti.pti_numrunning);
	expect(ti.pti_threadnum == 2 && ti.pti_numrunning >= 1,
	    "two threads, one running");
	len = 32 << 20;
	mem = malloc(len);
	/* (not memset: nothing reads it, so the compiler left it out) */
	for (i = 0; i < len; i += 4096)
		((volatile char *)mem)[i] = 1;
	for (spin = 0; spin < 200000000; spin++)
		;
	proc_pidinfo(me, PROC_PIDTASKINFO, 0, &ti2, sizeof(ti2));
	expect(ti2.pti_resident_size >= ti.pti_resident_size + (30 << 20),
	    "32 MB more are resident");
	expect(ti2.pti_total_user > ti.pti_total_user, "its CPU time grew");
	errno = 0;
	r = proc_pidinfo(me, PROC_PIDTASKINFO, 0, &ti2, sizeof(ti2) - 1);
	expect(r <= 0 && errno == ENOMEM, "a short buffer is refused");
	free(mem);

	kill(child, 9);
	waitpid(child, NULL, 0);
	printf("%d passed, %d failed\n", passed, failed);
	return (failed != 0);
}
