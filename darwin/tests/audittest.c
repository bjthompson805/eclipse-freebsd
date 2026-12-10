/*
 * audittest: xnu's audit sessions (getaudit_addr, setaudit_addr, auditon's
 * session calls, audit_session_self/port/join, the asid in audit tokens).
 * Run as the user it checks the login session a program started from
 * FreeBSD joins, and xnu's refusals; run as root (sudo) it also makes and
 * joins sessions.
 */
#include <bsm/audit.h>
#include <bsm/audit_session.h>
#include <errno.h>
#include <mach/mach.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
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

static au_asid_t
token_asid(void)
{
	audit_token_t tok;
	mach_msg_type_number_t n = TASK_AUDIT_TOKEN_COUNT;

	if (task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&tok,
	    &n) != KERN_SUCCESS)
		return (-2);
	return ((au_asid_t)tok.val[6]);
}

/*
 * Started from FreeBSD, a Darwin program joins the login session of its
 * uid when it execs (graphic, tty, console, authenticated; not initial).
 */
#define	LOGIN_FLAGS	(AU_SESSION_FLAG_HAS_GRAPHIC_ACCESS | \
	AU_SESSION_FLAG_HAS_TTY | AU_SESSION_FLAG_HAS_CONSOLE_ACCESS | \
	AU_SESSION_FLAG_HAS_AUTHENTICATED)

static void
as_user(void)
{
	auditinfo_addr_t aia, got;
	uint64_t flags = 1;
	mach_port_name_t port, other;
	int r, st;
	pid_t pid;

	memset(&aia, 0x55, sizeof(aia));
	r = getaudit_addr(&aia, sizeof(aia));
	expect(r == 0 && aia.ai_asid >= 100000 &&
	    aia.ai_auid == getuid() && aia.ai_termid.at_type == AU_IPv4 &&
	    aia.ai_flags == LOGIN_FLAGS,
	    "getaudit_addr: the uid's login session (auid uid, login flags)");
	expect(aia.ai_mask.am_success == ~0U && aia.ai_mask.am_failure == ~0U,
	    "non-root sees the masks as ~0");
	expect(token_asid() == aia.ai_asid, "audit token val[6]: that asid");
	errno = 0;
	r = setaudit_addr(&aia, sizeof(aia));
	expect(r == -1 && errno == EPERM, "setaudit_addr needs root (EPERM)");
	port = audit_session_self();
	r = audit_session_port(-1, &other);
	expect(MACH_PORT_VALID(port) && r == 0 && other == port,
	    "audit_session_self/port(-1): the session's port");
	memset(&got, 0, sizeof(got));
	got.ai_asid = aia.ai_asid;
	r = auditon(A_GETSINFO_ADDR, &got, sizeof(got));
	expect(r == 0 && got.ai_flags == LOGIN_FLAGS,
	    "A_GETSINFO_ADDR on it, no privilege needed");
	memset(&got, 0, sizeof(got));
	got.ai_asid = AU_DEFAUDITSID;
	errno = 0;
	r = auditon(A_GETSINFO_ADDR, &got, sizeof(got));
	expect(r == -1 && errno == EINVAL,
	    "A_GETSINFO_ADDR on the default session: EINVAL");
	r = auditon(A_GETSFLAGS, &flags, sizeof(flags));
	expect(r == 0 && flags == LOGIN_FLAGS, "A_GETSFLAGS: the login flags");
	errno = 0;
	r = audit_session_port(aia.ai_asid + 1, &other);
	expect(r == -1 && errno == EPERM,
	    "another session's port needs root (EPERM)");
	/* a second program started from FreeBSD joins the same session */
	pid = fork();
	if (pid == 0) {
		execl("/usr/bin/true", "true", (char *)NULL);
		_exit(127);
	}
	waitpid(pid, &st, 0);
	memset(&got, 0, sizeof(got));
	getaudit_addr(&got, sizeof(got));
	expect(got.ai_asid == aia.ai_asid, "still in it after a child");
}

static void
as_root(void)
{
	auditinfo_addr_t aia, got;
	auditpinfo_addr_t pia;
	mach_port_name_t self, other;
	au_asid_t first, second, joined;
	int r, st;
	pid_t pid;

	memset(&aia, 0, sizeof(aia));
	aia.ai_auid = 501;
	aia.ai_asid = AU_ASSIGN_ASID;
	aia.ai_termid.at_type = AU_IPv4;
	aia.ai_flags = 0x10;
	r = setaudit_addr(&aia, sizeof(aia));
	first = aia.ai_asid;
	expect(r == 0 && first >= 100000,
	    "setaudit_addr(AU_ASSIGN_ASID): a new asid >= 100000, copied back");
	memset(&got, 0, sizeof(got));
	r = getaudit_addr(&got, sizeof(got));
	expect(r == 0 && got.ai_asid == first && got.ai_auid == 501 &&
	    got.ai_flags == 0x10, "getaudit_addr: the new session");
	expect(token_asid() == first, "audit token val[6]: the new asid");

	memset(&got, 0, sizeof(got));
	got.ai_asid = first;
	r = auditon(A_GETSINFO_ADDR, &got, sizeof(got));
	expect(r == 0 && got.ai_auid == 501 && got.ai_flags == 0x10,
	    "A_GETSINFO_ADDR: the session's info");
	memset(&pia, 0, sizeof(pia));
	pia.ap_pid = getpid();
	r = auditon(A_GETPINFO_ADDR, &pia, sizeof(pia));
	expect(r == 0 && pia.ap_asid == first && pia.ap_auid == 501,
	    "A_GETPINFO_ADDR: this process's session");

	pid = fork();
	if (pid == 0) {
		memset(&got, 0, sizeof(got));
		getaudit_addr(&got, sizeof(got));
		_exit(got.ai_asid == first ? 0 : 1);
	}
	waitpid(pid, &st, 0);
	expect(WIFEXITED(st) && WEXITSTATUS(st) == 0,
	    "a forked child is in the same session");

	self = audit_session_self();
	expect(MACH_PORT_VALID(self), "audit_session_self: a send right");
	r = audit_session_port(-1, &other);
	expect(r == 0 && other == self,
	    "audit_session_port(-1): the same port");

	/* a second session, then back to the first through its port */
	memset(&aia, 0, sizeof(aia));
	aia.ai_auid = 501;
	aia.ai_asid = AU_ASSIGN_ASID;
	aia.ai_termid.at_type = AU_IPv4;
	setaudit_addr(&aia, sizeof(aia));
	second = aia.ai_asid;
	expect(second != first && second >= 100000, "a second session");
	r = audit_session_port(first, &other);
	expect(r == 0 && MACH_PORT_VALID(other),
	    "root: audit_session_port(another session)");
	joined = audit_session_join(self);
	memset(&got, 0, sizeof(got));
	getaudit_addr(&got, sizeof(got));
	expect(joined == first && got.ai_asid == first &&
	    token_asid() == first, "audit_session_join: back in the first");

	/* changing a set auid is refused (immutability) */
	memset(&aia, 0, sizeof(aia));
	aia.ai_auid = 502;
	aia.ai_asid = first;
	aia.ai_termid.at_type = AU_IPv4;
	errno = 0;
	r = setaudit_addr(&aia, sizeof(aia));
	expect(r == -1 && errno == EINVAL,
	    "a session's set auid can't change (EINVAL)");

	memset(&got, 0, sizeof(got));
	got.ai_asid = second;
	r = auditon(A_GETSINFO_ADDR, &got, sizeof(got));
	expect(r == -1 && errno == EINVAL,
	    "the second session ended with its last process");
}

int
main(void)
{
	auditinfo_addr_t aia;

	expect(sizeof(auditinfo_addr_t) == 48 &&
	    offsetof(auditinfo_addr_t, ai_flags) == 40 &&
	    sizeof(auditpinfo_addr_t) == 56,
	    "Darwin layouts: auditinfo_addr 48, auditpinfo_addr 56");
	memset(&aia, 0, sizeof(aia));
	getaudit_addr(&aia, sizeof(aia));
	if (getuid() == 0)
		as_root();
	else
		as_user();
	printf("audittest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
