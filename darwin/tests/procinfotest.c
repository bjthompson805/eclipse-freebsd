/*
 * procinfotest: proc_info (xnu syscall 336) through libproc, as launchd uses
 * it for processes it did not start and for its jobs: pid lists, short and
 * full BSD info and unique ids for other processes (zombies too), the path,
 * dirty tracking, process control and proc_terminate; coalition ids, exit
 * reasons and proc_pid_rusage (Apple's launchd asks for each of its jobs).
 */
#include <errno.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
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
#define	PROC_PIDCOALITIONINFO		20
struct proc_pidcoalitioninfo {
	uint64_t	coalition_id[2];
	uint64_t	reserved1;
	uint64_t	reserved2;
	uint64_t	reserved3;
};
#define	PROC_PIDEXITREASONBASICINFO	25
/* xnu bsd/sys/proc_info_private.h, libsyscall's __proc_info_extended_id */
#define	PROC_INFO_CALL_PIDINFO		2
#define	PIF_COMPARE_IDVERSION		0x01
#define	PIF_COMPARE_UNIQUEID		0x02
int __proc_info_extended_id(int32_t callnum, int32_t pid, uint32_t flavor,
    uint32_t flags, uint64_t ext_id, uint64_t arg, void *buffer,
    int32_t buffersize);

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

	/*
	 * p_uuid: our executable's LC_UUID (logd harvests format strings by
	 * it), and the forked child's the same image's.
	 */
	{
		const struct mach_header_64 *mh =
		    (const void *)_dyld_get_image_header(0);
		const struct load_command *lc = (const void *)(mh + 1);
		uint8_t mine[16] = { 0 }, zero[16] = { 0 };

		for (uint32_t i = 0; i < mh->ncmds; i++) {
			if (lc->cmd == LC_UUID)
				memcpy(mine, ((const struct uuid_command *)lc)->uuid,
				    16);
			lc = (const void *)((const char *)lc + lc->cmdsize);
		}
		expect(memcmp(mine, zero, 16) != 0 &&
		    memcmp(u1.p_uuid, mine, 16) == 0 &&
		    memcmp(uc.p_uuid, mine, 16) == 0,
		    "p_uuid: the executable's LC_UUID, the forked child's too");
	}

	memset(path, 0, sizeof(path));
	n = proc_pidpath(child, path, sizeof(path));
	snprintf(msg, sizeof(msg), "proc_pidpath of the child: %s", path);
	expect(n > 0 && strstr(path, "/procinfotest") != NULL, msg);

	/*
	 * proc_info_extended_id (545): proc_pidpath_audittoken, by which
	 * XPC services (airportd's CoreWiFi) name a peer; a token whose pid
	 * version is stale names no process.
	 */
	{
		audit_token_t tok;
		mach_msg_type_number_t cnt = TASK_AUDIT_TOKEN_COUNT;

		memset(path, 0, sizeof(path));
		n = -1;
		if (task_info(mach_task_self(), TASK_AUDIT_TOKEN,
		    (task_info_t)&tok, &cnt) == KERN_SUCCESS)
			n = proc_pidpath_audittoken(&tok, path, sizeof(path));
		snprintf(msg, sizeof(msg), "proc_pidpath_audittoken of us: %s",
		    path);
		expect(n > 0 && strstr(path, "/procinfotest") != NULL, msg);
		tok.val[7]++;
		errno = 0;
		n = proc_pidpath_audittoken(&tok, path, sizeof(path));
		expect(n == 0 && errno == ESRCH,
		    "proc_pidpath_audittoken, stale pid version: ESRCH");
		errno = 0;
		n = __proc_info_extended_id(PROC_INFO_CALL_PIDINFO, me,
		    PROC_PIDPATHINFO, PIF_COMPARE_UNIQUEID, u1.p_uniqueid, 0,
		    path, sizeof(path));
		expect(n == 0, "proc_info_extended_id by unique id");
		n = __proc_info_extended_id(PROC_INFO_CALL_PIDINFO, me,
		    PROC_PIDPATHINFO, PIF_COMPARE_UNIQUEID, u1.p_uniqueid + 1, 0,
		    path, sizeof(path));
		expect(n == -1 && errno == ESRCH,
		    "proc_info_extended_id, other unique id: ESRCH");
		n = __proc_info_extended_id(PROC_INFO_CALL_PIDINFO, me,
		    PROC_PIDPATHINFO, PIF_COMPARE_IDVERSION | PIF_COMPARE_UNIQUEID,
		    0, 0, path, sizeof(path));
		expect(n == -1 && errno == EINVAL,
		    "proc_info_extended_id, both comparisons: EINVAL");
	}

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

	/* coalitions, exit reasons, rusage_info: what launchd asks of a job */
	{
		struct proc_pidcoalitioninfo ci;
		struct proc_exitreasonbasicinfo beri;
		/* rusage_info_v6 is 464 bytes; the SDK's v5 is its prefix */
		union {
			struct rusage_info_v5 ri;
			char	v6[464];
		} me_ri, ch_ri;
		uint64_t now;

		memset(&ci, 0xff, sizeof(ci));
		n = proc_pidinfo(me, PROC_PIDCOALITIONINFO, 0, &ci, sizeof(ci));
		snprintf(msg, sizeof(msg), "PROC_PIDCOALITIONINFO: %llu, %llu",
		    (unsigned long long)ci.coalition_id[0],
		    (unsigned long long)ci.coalition_id[1]);
		expect(n == sizeof(ci) && ci.coalition_id[0] == 1 &&
		    ci.coalition_id[1] == 2 && ci.reserved1 == 0, msg);

		errno = 0;
		n = proc_pidinfo(child, PROC_PIDEXITREASONBASICINFO, 0, &beri,
		    sizeof(beri));
		expect(n <= 0 && errno == ENOENT,
		    "EXITREASONBASICINFO of our zombie: ENOENT (no reason)");
		errno = 0;
		n = proc_pidinfo(getppid(), PROC_PIDEXITREASONBASICINFO, 0,
		    &beri, sizeof(beri));
		expect(n <= 0 && errno == EACCES,
		    "EXITREASONBASICINFO of a non-child: EACCES");

		memset(&me_ri, 0, sizeof(me_ri));
		n = proc_pid_rusage(me, 6, (rusage_info_t *)&me_ri);
		now = mach_absolute_time();
		snprintf(msg, sizeof(msg), "proc_pid_rusage(us, v6): start %llu "
		    "now %llu resident %llu", me_ri.ri.ri_proc_start_abstime,
		    (unsigned long long)now, me_ri.ri.ri_resident_size);
		expect(n == 0 && me_ri.ri.ri_proc_start_abstime != 0 &&
		    me_ri.ri.ri_proc_start_abstime < now &&
		    me_ri.ri.ri_proc_exit_abstime == 0 &&
		    me_ri.ri.ri_resident_size > 0, msg);
		memset(&ch_ri, 0, sizeof(ch_ri));
		n = proc_pid_rusage(child, RUSAGE_INFO_V2,
		    (rusage_info_t *)&ch_ri);
		snprintf(msg, sizeof(msg), "proc_pid_rusage(zombie, v2): "
		    "start %llu exit %llu", ch_ri.ri.ri_proc_start_abstime,
		    ch_ri.ri.ri_proc_exit_abstime);
		expect(n == 0 && ch_ri.ri.ri_proc_exit_abstime >
		    ch_ri.ri.ri_proc_start_abstime &&
		    ch_ri.ri.ri_proc_start_abstime >=
		    me_ri.ri.ri_proc_start_abstime &&
		    ch_ri.v6[200] == 0, msg);
		errno = 0;
		n = proc_pid_rusage(me, 7, (rusage_info_t *)&me_ri);
		expect(n != 0 && errno == EINVAL, "proc_pid_rusage flavor 7: "
		    "EINVAL");
	}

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
