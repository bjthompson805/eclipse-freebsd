/*
 * mactest: __mac_syscall (381) as darwin.ko answers it.  AMFI's call 90
 * (dyld's policy check) and Sandbox's call 2, the check behind
 * sandbox_check() and rootless_check_trusted_fd(): a process without a
 * sandbox profile on a Mac with System Integrity Protection, so everything
 * is allowed but writing to a protected file.  Sandbox extensions (5
 * issue, 6 consume, 7 release) work and grant nothing.  The argument
 * blocks are those macOS 27's dyld and libsystem_sandbox build.
 */
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int __mac_syscall(const char *policy, int call, void *arg);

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

/* Sandbox call 2: the result (0 allowed, 1 denied), or -1 with errno. */
static long
sb_check(int pid, const char *op, uint64_t ftype, uint64_t farg)
{
	uint64_t result = 0xdead, a[22];

	memset(a, 0, sizeof(a));
	a[0] = (uintptr_t)&result;
	a[1] = pid;
	a[2] = (uintptr_t)op;
	a[3] = ftype;
	a[4] = farg;
	a[5] = 0x20000005;
	if (__mac_syscall("Sandbox", 2, a) != 0)
		return (-1);
	return ((long)result);
}

int
main(void)
{
	char msg[160], tmp[] = "/tmp/mactest.XXXXXX";
	uint64_t amfi[2], out = 0;
	long r;
	int fd, tfd;

	amfi[0] = 0;
	amfi[1] = (uintptr_t)&out;
	expect(__mac_syscall("AMFI", 90, amfi) == 0 && out == 0x1ff,
	    "AMFI 90: dyld's policy, permissive");

	r = sb_check(getpid(), "mach-lookup", 0, 0);
	snprintf(msg, sizeof(msg), "Sandbox 2: mach-lookup allowed (%ld)", r);
	expect(r == 0, msg);
	r = sb_check(getpid(), "file-read-data", 0xf0,
	    (uintptr_t)"/System/Library");
	expect(r == 0, "Sandbox 2: reading /System allowed");

	fd = open("/usr/lib/libSystem.B.dylib", O_RDONLY);
	r = sb_check(1, "file-write-data", 0xf0, fd);
	snprintf(msg, sizeof(msg), "rootless: /usr/lib/libSystem.B.dylib by fd "
	    "%d is protected (%ld)", fd, r);
	expect(fd >= 0 && r == 1, msg);
	close(fd);

	tfd = mkstemp(tmp);
	r = sb_check(1, "file-write-data", 0xf0, tfd);
	snprintf(msg, sizeof(msg), "rootless: a /tmp file is not (%ld)", r);
	expect(tfd >= 0 && r == 0, msg);
	close(tfd);
	unlink(tmp);

	expect(sb_check(1, "file-write-data", 0xf0,
	    (uintptr_t)"/System/Library/CoreServices") == 1,
	    "rootless: /System/Library/CoreServices by path is protected");
	expect(sb_check(1, "file-write-create", 0xf0,
	    (uintptr_t)"/System/no-such-file") == 1,
	    "rootless: a new file in /System is protected");
	expect(sb_check(1, "file-write-data", 0xf0,
	    (uintptr_t)"/usr/local/no-such-file") == 0,
	    "rootless: /usr/local is not");
	expect(sb_check(1, "file-write-data", 0, 0) == 0,
	    "file-write with no filter: allowed");

	/* call 0, sandbox_apply_bytecode()'s: accepted, not enforced */
	{
		static const char prof[16] = "bytecode";
		uint64_t ap[4] = { (uintptr_t)prof, sizeof(prof), 0, 0 };

		expect(__mac_syscall("Sandbox", 0, ap) == 0,
		    "Sandbox 0: a profile is accepted");
		expect(sb_check(getpid(), "mach-lookup", 0, 0) == 0,
		    "and the process stays unsandboxed");
		ap[0] = 0;
		errno = 0;
		expect(__mac_syscall("Sandbox", 0, ap) == -1 && errno == EINVAL,
		    "Sandbox 0 without a profile: EINVAL");
	}
	/* 261/264, rootless_mkdir_nounlink()'s: a directory, protected */
	{
		uint64_t r[2] = { 0, (uintptr_t)"" };
		int dfd = open("/tmp", O_RDONLY | O_DIRECTORY);
		int ffd = open("/usr/lib/libSystem.B.dylib", O_RDONLY);

		r[0] = dfd;
		expect(__mac_syscall("Sandbox", 261, r) == 0 &&
		    __mac_syscall("Sandbox", 264, r) == 0,
		    "Sandbox 261/264: a directory is protected");
		r[0] = ffd;
		errno = 0;
		expect(__mac_syscall("Sandbox", 261, r) == -1 &&
		    errno == ENOTDIR, "Sandbox 261 on a file: ENOTDIR");
		close(dfd);
		close(ffd);
	}
	/* Quarantine 87, _qtn_proc_apply_to_pid()'s: accepted */
	{
		uint64_t q[9];

		memset(q, 0, sizeof(q));
		expect(__mac_syscall("Quarantine", 87, q) == 0,
		    "Quarantine 87: the caller's quarantine info accepted");
		q[0] = getpid();
		expect(__mac_syscall("Quarantine", 87, q) == 0,
		    "Quarantine 87 by its own pid");
		q[0] = 99999999;
		errno = 0;
		expect(__mac_syscall("Quarantine", 87, q) == -1 &&
		    errno == ESRCH, "Quarantine 87, no such process: ESRCH");
		errno = 0;
		expect(__mac_syscall("Quarantine", 80, q) == -1 &&
		    errno == 103, "Quarantine 80: ENOPOLICY");
	}
	/*
	 * Responsibility (libquarantine's responsibility_*): 180 gets,
	 * 181 sets ({ pid, responsible }; responsibility_init is { 0, pid }),
	 * kept across fork.
	 */
	{
		uint64_t set[2], get[5], rpid = 0, ruid = 0, cpid = 0;
		pid_t child;
		int st;

		memset(get, 0, sizeof(get));
		get[0] = 0;
		get[1] = (uint64_t)&rpid;
		get[2] = (uint64_t)&ruid;
		expect(__mac_syscall("Quarantine", 180, get) == 0 &&
		    rpid == (uint64_t)getpid() && ruid != 0,
		    "Quarantine 180: responsible for itself at first");
		set[0] = 0;
		set[1] = getppid();
		rpid = 0;
		expect(__mac_syscall("Quarantine", 181, set) == 0 &&
		    __mac_syscall("Quarantine", 180, get) == 0 &&
		    rpid == (uint64_t)getppid(),
		    "Quarantine 181: its parent made responsible, 180 says so");
		child = fork();
		if (child == 0) {
			/* set[1]: the test's parent, not the child's */
			get[1] = (uint64_t)&cpid;
			_exit(__mac_syscall("Quarantine", 180, get) == 0 &&
			    cpid == set[1] ? 0 : 1);
		}
		expect(child > 0 && waitpid(child, &st, 0) == child &&
		    WIFEXITED(st) && WEXITSTATUS(st) == 0,
		    "a forked child keeps it (its parent's parent, not its own)");
		set[1] = getpid();
		rpid = 0;
		expect(__mac_syscall("Quarantine", 181, set) == 0 &&
		    __mac_syscall("Quarantine", 180, get) == 0 &&
		    rpid == (uint64_t)getpid(),
		    "Quarantine 181 with its own pid: itself again");
		set[0] = 1;
		set[1] = getpid();
		errno = 0;
		expect(getuid() == 0 || (__mac_syscall("Quarantine", 181, set) ==
		    -1 && errno == EPERM),
		    "Quarantine 181 for another process, not root: EPERM");
		set[0] = 99999999;
		errno = 0;
		expect(__mac_syscall("Quarantine", 181, set) == -1 &&
		    errno == ESRCH, "Quarantine 181, no such process: ESRCH");
	}
	/* built-in profiles: every name is one, applying it is accepted */
	{
		uint64_t b[3] = { (uintptr_t)"com.apple.opendirectoryd", 0, 0 };

		expect(__mac_syscall("Sandbox", 22, b) == 0,
		    "Sandbox 22: com.apple.opendirectoryd is built in");
		expect(__mac_syscall("Sandbox", 1, b) == 0,
		    "Sandbox 1: applying it is accepted");
		b[0] = 0;
		errno = 0;
		expect(__mac_syscall("Sandbox", 1, b) == -1 && errno == EINVAL,
		    "Sandbox 1 without a name: EINVAL");
	}
	{
		/* extensions: issue (5), consume (6), release (7) */
		char tok[16368];
		uint64_t is[7] = { (uintptr_t)"com.apple.app-sandbox.read", 0,
		    (uintptr_t)"/private/tmp/x", 0, (uintptr_t)tok, 0, 0 };
		int64_t h1 = 0, h2 = 0;
		uint64_t cs[3] = { (uintptr_t)tok, 0, (uintptr_t)&h1 };
		uint64_t rel[3] = { 0, 0, 0 };
		size_t n;

		memset(tok, 'z', sizeof(tok));
		n = strnlen(tok, sizeof(tok));
		expect(__mac_syscall("Sandbox", 5, is) == 0 &&
		    (n = strlen(tok)) > 64 && tok[64] == ';' &&
		    strstr(tok, ";com.apple.app-sandbox.read;") != NULL &&
		    strcmp(tok + n - 15, ";/private/tmp/x") == 0,
		    "Sandbox 5 issues a token (xnu's form, class, path)");
		cs[1] = n + 1;
		expect(__mac_syscall("Sandbox", 6, cs) == 0 && h1 > 0,
		    "Sandbox 6 consumes it: a handle");
		cs[2] = (uintptr_t)&h2;
		expect(__mac_syscall("Sandbox", 6, cs) == 0 && h2 > 0 &&
		    h2 != h1, "consumed again: another handle");
		rel[0] = (uint64_t)h1;
		expect(__mac_syscall("Sandbox", 7, rel) == 0,
		    "Sandbox 7 releases it");
		is[2] = 0;
		expect(__mac_syscall("Sandbox", 5, is) == -1 && errno == EINVAL,
		    "an extension without a value: EINVAL");
	}
	{
		/* Quarantine 84/85: no process is quarantined (ENOATTR, 93) */
		char id[257], meta[65], trk[64];
		uint64_t q[8] = { 0, (uintptr_t)id, 0, (uintptr_t)meta, 0,
		    (uintptr_t)trk, 0, 0 };

		errno = 0;
		expect(__mac_syscall("Quarantine", 84, q) == -1 && errno == 93,
		    "Quarantine 84 (self): ENOATTR, not quarantined");
		q[7] = (uint64_t)getpid();
		errno = 0;
		expect(__mac_syscall("Quarantine", 85, q) == -1 && errno == 93,
		    "Quarantine 85 (by pid): ENOATTR");
		q[7] = 999999;
		errno = 0;
		expect(__mac_syscall("Quarantine", 85, q) == -1 &&
		    errno == ESRCH, "Quarantine 85, no such process: ESRCH");
	}
	errno = 0;
	expect(__mac_syscall("Sandbox", 99, amfi) == -1 && errno == 103,
	    "another Sandbox call: ENOPOLICY");
	errno = 0;
	expect(__mac_syscall("NoSuchPolicy", 1, amfi) == -1 && errno == 103,
	    "an unknown policy: ENOPOLICY");

	printf("mactest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
