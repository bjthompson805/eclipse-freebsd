/*
 * sbcheckprobe PID...: whether each process is sandboxed, and whether it is
 * denied the lookup of com.apple.OSIntelligence.charging (1: denied), asked
 * through libsystem_sandbox as launchd does.  The library translates the
 * filter's number, so a call of __mac_syscall itself proves nothing.  A
 * sandboxed process must be denied (darwin_sandbox_check() in darwin_cs.c):
 * allowed, dasd waits for that service forever.
 * Build: sh semtest.sh sbcheckprobe; run in the Apple jail.  Exits with 1
 * when an answer is wrong.
 */
#include <sys/types.h>

#include <stdio.h>
#include <stdlib.h>

#define	FILTER_GLOBAL_NAME	2	/* sandbox_check()'s number */

int sandbox_check(pid_t pid, const char *operation, int type, ...);

int
main(int argc, char **argv)
{
	int bad = 0, i, denied, sandboxed;
	pid_t pid;

	if (argc < 2) {
		fprintf(stderr, "usage: sbcheckprobe PID...\n");
		return (2);
	}
	for (i = 1; i < argc; i++) {
		pid = atoi(argv[i]);
		sandboxed = sandbox_check(pid, NULL, 0);
		denied = sandbox_check(pid, "mach-lookup", FILTER_GLOBAL_NAME,
		    "com.apple.OSIntelligence.charging");
		printf("%s: %d: sandboxed %d, lookup denied %d\n",
		    sandboxed == denied ? "ok" : "WRONG", pid, sandboxed,
		    denied);
		if (sandboxed != denied)
			bad = 1;
		/* Safari: 1; Passwords and chronod, which are entitled: 0 */
		printf("    Wi-Fi lookup denied %d\n", sandbox_check(pid,
		    "mach-lookup", FILTER_GLOBAL_NAME,
		    "com.apple.private.corewifi-xpc"));
	}
	return (bad);
}
