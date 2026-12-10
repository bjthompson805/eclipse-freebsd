/*
 * procinfotest: proc_info (xnu syscall 336) through libproc, as launchd uses
 * it for processes it did not start and for its jobs: pid lists, short and
 * full BSD info and unique ids for other processes (zombies too), the path,
 * dirty tracking, process control and proc_terminate.
 */
#include <errno.h>
#include <libproc.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc_info.h>
#include <sys/wait.h>
#include <unistd.h>

/* libproc_internal.h (private) */
int proc_track_dirty(pid_t pid, uint32_t flags);
int proc_set_dirty(pid_t pid, bool dirty);
int proc_get_dirty(pid_t pid, uint32_t *flags);
int proc_terminate(pid_t pid, int *sig);
int proc_setpcontrol(const int control);
#define	PROC_DIRTY_TRACK		0x1
#define	PROC_DIRTY_ALLOW_IDLE_EXIT	0x2
#define	PROC_DIRTY_TRACKED		0x1
#define	PROC_DIRTY_ALLOWS_IDLE_EXIT	0x2
#define	PROC_DIRTY_IS_DIRTY		0x4
#define	PROC_SETPC_TERMINATE		3
/* xnu-7195 bsd/sys/proc_info.h, PRIVATE */
#define	PROC_PIDUNIQIDENTIFIERINFO	17
struct proc_uniqidentifierinfo {
	uint8_t		p_uuid[16];
	uint64_t	p_uniqueid;
	uint64_t	p_puniqueid;
	int32_t		p_idversion;
	uint32_t	p_reserve2;
	uint64_t	p_reserve3;
	uint64_t	p_reserve4;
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

int
main(void)
{
	struct proc_bsdshortinfo sh;
	struct proc_bsdinfo bi;
	struct proc_uniqidentifierinfo u1, u2, uc;
	char path[PROC_PIDPATHINFO_MAXSIZE], msg[160];
	pid_t me = getpid(), child, pids[4096];
	int n, i, found, status, sig, p[2];
	uint32_t dirty;
	char c;

	/* a child that waits on a pipe */
	pipe(p);
	child = fork();
	if (child == 0) {
		close(p[1]);
		read(p[0], &c, 1);
		_exit(7);
	}
	close(p[0]);

	n = proc_listallpids(pids, sizeof(pids));
	for (i = found = 0; i < n; i++)
		found += pids[i] == me || pids[i] == child;
	snprintf(msg, sizeof(msg), "proc_listallpids: %d pids, us and the "
	    "child among them", n);
	expect(n > 10 && found == 2, msg);
	n = proc_listpids(PROC_PPID_ONLY, me, pids, sizeof(pids));
	expect(n == (int)sizeof(int) && pids[0] == child,
	    "proc_listpids(PROC_PPID_ONLY, us): the child");
	n = proc_listpids(PROC_UID_ONLY, getuid(), pids, sizeof(pids));
	expect(n >= 2 * (int)sizeof(int), "proc_listpids(PROC_UID_ONLY)");
	n = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
	expect(n > 0, "proc_listpids with no buffer: a size estimate");

	memset(&sh, 0, sizeof(sh));
	n = proc_pidinfo(child, PROC_PIDT_SHORTBSDINFO, 0, &sh, sizeof(sh));
	snprintf(msg, sizeof(msg), "SHORTBSDINFO of the child: pid %u ppid %u "
	    "status %u comm %s", sh.pbsi_pid, sh.pbsi_ppid, sh.pbsi_status,
	    sh.pbsi_comm);
	expect(n == sizeof(sh) && sh.pbsi_pid == (uint32_t)child &&
	    sh.pbsi_ppid == (uint32_t)me && sh.pbsi_status == 2 &&
	    strcmp(sh.pbsi_comm, "procinfotest") == 0 &&
	    sh.pbsi_uid == getuid() && (sh.pbsi_flags & PROC_FLAG_LP64), msg);
	n = proc_pidinfo(me, PROC_PIDTBSDINFO, 0, &bi, sizeof(bi));
	expect(n == sizeof(bi) && bi.pbi_pid == (uint32_t)me &&
	    bi.pbi_ppid == (uint32_t)getppid() && bi.pbi_pgid ==
	    (uint32_t)getpgrp() && bi.pbi_start_tvsec > 1700000000,
	    "TBSDINFO of us: pid, ppid, pgid, start time");
	n = proc_pidinfo(1, PROC_PIDT_SHORTBSDINFO, 0, &sh, sizeof(sh));
	expect(n == sizeof(sh) && sh.pbsi_pid == 1,
	    "SHORTBSDINFO of pid 1 (any user)");
	errno = 0;
	n = proc_pidinfo(1, PROC_PIDTBSDINFO, 0, &bi, sizeof(bi));
	expect(getuid() == 0 || (n <= 0 && errno == EPERM),
	    "TBSDINFO of root's pid 1: EPERM for us");
	n = proc_pidinfo(child, PROC_PIDT_SHORTBSDINFO, 0, &sh, 10);
	expect(n <= 0, "a short buffer is refused");

	n = proc_pidinfo(me, PROC_PIDUNIQIDENTIFIERINFO, 0, &u1, sizeof(u1));
	proc_pidinfo(me, PROC_PIDUNIQIDENTIFIERINFO, 0, &u2, sizeof(u2));
	proc_pidinfo(child, PROC_PIDUNIQIDENTIFIERINFO, 0, &uc, sizeof(uc));
	expect(n == sizeof(u1) && u1.p_uniqueid != 0 &&
	    u1.p_uniqueid == u2.p_uniqueid && uc.p_uniqueid != u1.p_uniqueid &&
	    uc.p_puniqueid == u1.p_uniqueid,
	    "unique ids: stable, distinct, the child's parent is us");

	memset(path, 0, sizeof(path));
	n = proc_pidpath(child, path, sizeof(path));
	snprintf(msg, sizeof(msg), "proc_pidpath of the child: %s", path);
	expect(n > 0 && strstr(path, "/procinfotest") != NULL, msg);

	/* dirty tracking, on the child (we are its parent) */
	dirty = 99;
	expect(proc_get_dirty(child, &dirty) == 0 && dirty == 0,
	    "proc_get_dirty: untracked");
	expect(proc_set_dirty(child, true) == EINVAL,
	    "proc_set_dirty before tracking: EINVAL");
	expect(proc_track_dirty(child, PROC_DIRTY_TRACK |
	    PROC_DIRTY_ALLOW_IDLE_EXIT) == 0, "proc_track_dirty");
	expect(proc_set_dirty(child, true) == 0 &&
	    proc_get_dirty(child, &dirty) == 0 && dirty ==
	    (PROC_DIRTY_TRACKED | PROC_DIRTY_ALLOWS_IDLE_EXIT |
	    PROC_DIRTY_IS_DIRTY), "proc_set_dirty: tracked, idle exit, dirty");
	expect(proc_set_dirty(child, false) == 0 &&
	    proc_get_dirty(child, &dirty) == 0 && !(dirty &
	    PROC_DIRTY_IS_DIRTY), "proc_set_dirty false: clean again");

	/* process control */
	expect(proc_setpcontrol(PROC_SETPC_TERMINATE) == 0 &&
	    proc_pidinfo(me, PROC_PIDTBSDINFO, 0, &bi, sizeof(bi)) ==
	    sizeof(bi) && (bi.pbi_flags & PROC_FLAG_PC_MASK) == PROC_FLAG_PC_KILL,
	    "proc_setpcontrol: shows as PROC_FLAG_PC_KILL");

	/* proc_terminate: SIGTERM, not ourselves */
	sig = 0;
	expect(proc_terminate(me, &sig) == EPERM, "proc_terminate(us): EPERM");
	expect(proc_terminate(child, &sig) == 0 && sig == SIGTERM,
	    "proc_terminate(child): SIGTERM");
	usleep(200 * 1000);

	/* the child is a zombie now: found only when asked for zombies */
	memset(&sh, 0, sizeof(sh));
	n = proc_pidinfo(child, PROC_PIDT_SHORTBSDINFO, 1, &sh, sizeof(sh));
	snprintf(msg, sizeof(msg), "SHORTBSDINFO with zombies: status %u",
	    sh.pbsi_status);
	expect(n == sizeof(sh) && sh.pbsi_status == 5, msg);
	errno = 0;
	n = proc_pidinfo(child, PROC_PIDT_SHORTBSDINFO, 0, &sh, sizeof(sh));
	expect(n <= 0 && errno == ESRCH, "and without: ESRCH");

	/* waitid (173): look without reaping, then the plain wait */
	{
		siginfo_t si;

		memset(&si, 0, sizeof(si));
		n = waitid(P_PID, child, &si, WEXITED | WNOWAIT);
		snprintf(msg, sizeof(msg), "waitid(P_PID, WNOWAIT): pid %d "
		    "code %d status %d", si.si_pid, si.si_code, si.si_status);
		expect(n == 0 && si.si_pid == child &&
		    si.si_code == CLD_KILLED && si.si_status == SIGTERM, msg);
		expect(waitid(P_ALL, 0, &si, 0) == -1 && errno == EINVAL,
		    "waitid with no options: EINVAL");
	}
	expect(waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
	    WTERMSIG(status) == SIGTERM, "the child died of SIGTERM");
	{
		siginfo_t si;

		errno = 0;
		expect(waitid(P_ALL, 0, &si, WEXITED | WNOHANG) == -1 &&
		    errno == ECHILD, "waitid with no children: ECHILD");
	}

	printf("procinfotest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
