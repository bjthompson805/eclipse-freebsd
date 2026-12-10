/*
 * machmsg: end-to-end Mach IPC check on a COMPAT_MACH kernel (NextBSD's C3 test).
 * Finds the wired Mach trap numbers in sysctl mach.syscall.*, allocates a reply
 * port, then receives on it with a zero timeout: MACH_RCV_TIMED_OUT (0x10004003)
 * means the trap reached the kernel's mach_msg and came back.
 *
 * cc -O2 -o machmsg machmsg.c
 */
#include <sys/types.h>
#include <sys/sysctl.h>
#include <err.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define	MACH_RCV_MSG		0x00000002
#define	MACH_RCV_TIMEOUT	0x00000100
#define	MACH_RCV_TIMED_OUT	0x10004003

struct hdr {			/* mach_msg_header_t */
	uint32_t bits, size, remote, local, voucher;
	int32_t id;
};

static int
trapno(const char *name)
{
	char oid[64];
	int n;
	size_t len = sizeof(n);

	snprintf(oid, sizeof(oid), "mach.syscall.%s", name);
	if (sysctlbyname(oid, &n, &len, NULL, 0) != 0)
		err(1, "%s", oid);
	return (n);
}

int
main(void)
{
	int reply = trapno("mach_reply_port"), msg = trapno("mach_msg_trap");
	int task = trapno("task_self_trap");
	struct {
		struct hdr h;
		char body[256];
	} m;
	long port, self, kr;

	self = syscall(task);
	port = syscall(reply);
	printf("syscalls: task_self_trap %d mach_reply_port %d mach_msg_trap %d\n", task, reply, msg);
	printf("task_self %#lx reply port %#lx\n", self, port);
	if (port == 0)
		errx(1, "FAIL: no reply port");
	memset(&m, 0, sizeof(m));
	kr = syscall(msg, &m, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), port, 0, 0);
	printf("mach_msg(RCV, timeout 0) = %#lx (%s)\n", kr,
	    kr == MACH_RCV_TIMED_OUT ? "MACH_RCV_TIMED_OUT: PASS" : "FAIL");
	return (kr == MACH_RCV_TIMED_OUT ? 0 : 1);
}
