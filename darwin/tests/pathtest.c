/*
 * pathtest: how a Darwin program finds its own path and resolves symlinks
 * (realpath, _NSGetExecutablePath, F_GETPATH, proc_pidpath), the way
 * LLVM's getMainExecutable does. Usage: pathtest [path ...] prints realpath
 * of each argument too.
 */
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	char buf[PATH_MAX], rp[PATH_MAX];
	uint32_t size = sizeof(buf);
	int fd, i;

	if (_NSGetExecutablePath(buf, &size) == 0) {
		printf("_NSGetExecutablePath: %s\n", buf);
		printf("realpath of it:       %s\n",
		    realpath(buf, rp) ? rp : strerror(errno));
	}
	if (proc_pidpath(getpid(), buf, sizeof(buf)) > 0)
		printf("proc_pidpath:         %s\n", buf);
	for (i = 1; i < argc; i++) {
		printf("realpath(%s): %s\n", argv[i],
		    realpath(argv[i], rp) ? rp : strerror(errno));
		if ((fd = open(argv[i], O_RDONLY)) >= 0) {
			if (fcntl(fd, F_GETPATH, buf) == 0)
				printf("  F_GETPATH: %s\n", buf);
			else
				printf("  F_GETPATH: %s\n", strerror(errno));
			close(fd);
		}
	}
	return (0);
}
