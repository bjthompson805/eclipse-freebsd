/*
 * Native kernel (DARLING_NATIVE_KERNEL: FreeBSD with darwin.ko).
 *
 * The Darling-private calls about the host (emulation/include/
 * linux_premigration/ext/host-pid.h and for-platform-identity.h). On Linux,
 * Darling processes have their own PIDs and darlingserver holds the platform
 * identity. Under a native kernel a Darwin process is a host process.
 */
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <unistd.h>

#define VISIBLE __attribute__((visibility("default")))

/* One PID namespace: the host PID is the PID. */
VISIBLE
int __darling_host_pid(pid_t* host_pid)
{
	*host_pid = getpid();
	return 0;
}

/* The same PID, when a process has it (ESRCH otherwise, as on Linux). */
VISIBLE
int __darling_pid_for_host_pid(pid_t host_pid, pid_t* pid)
{
	if (host_pid <= 0 || (kill(host_pid, 0) != 0 && errno != EPERM))
		return ESRCH;
	*pid = host_pid;
	return 0;
}

/*
 * No darlingserver holds a platform identity; hw.model and the brand string
 * come from darwin.ko's sysctls. Callers (iokitd) treat the failure as an
 * identity without a serial number.
 */
VISIBLE
int __darling_get_platform_identity(void* identity)
{
	return ENOSYS;
}
