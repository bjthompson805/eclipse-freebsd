/*
 * throwlog.dylib: logs every C++ exception thrown in a Darwin process, with
 * its type, first words and a symbolized backtrace, to the file named by
 * $THROWLOG (default /tmp/throwlog.txt). For daemons that catch and abort
 * without saying why where we can see it (securityd). Use:
 *   DYLD_INSERT_LIBRARIES=$PWD/throwlog.dylib THROWLOG=/tmp/x.txt prog
 * Built by throwlog.sh.
 */
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void __cxa_throw(void *thrown, void *tinfo, void (*dest)(void *));

static void
my_cxa_throw(void *thrown, void *tinfo, void (*dest)(void *))
{
	const char *path = getenv("THROWLOG");
	void *frames[32];
	char line[512];
	Dl_info di;
	int fd, n, i;
	const uint32_t *w = thrown;

	fd = open(path != NULL ? path : "/tmp/throwlog.txt",
	    O_WRONLY | O_CREAT | O_APPEND, 0644);
	if (fd >= 0) {
		/*
		 * Itanium type_info: vtable, then the mangled name. Security's
		 * CommonError keeps its what() text right after the vtable
		 * pointer ("CSSM Exception: <code> <name>"), so print it too.
		 */
		snprintf(line, sizeof(line),
		    "pid %d throw %s: %08x %08x [%.100s]\n",
		    (int)getpid(), ((const char **)tinfo)[1], w[2], w[3],
		    (const char *)thrown + 8);
		write(fd, line, strlen(line));
		n = backtrace(frames, 32);
		for (i = 1; i < n; i++) {
			if (dladdr(frames[i], &di) && di.dli_sname != NULL)
				snprintf(line, sizeof(line), "  %s+0x%lx (%s)\n",
				    di.dli_sname, (unsigned long)((char *)frames[i] -
				    (char *)di.dli_saddr), di.dli_fname);
			else
				snprintf(line, sizeof(line), "  %p\n", frames[i]);
			write(fd, line, strlen(line));
		}
		close(fd);
	}
	__cxa_throw(thrown, tinfo, dest);
}

__attribute__((used, section("__DATA,__interpose")))
static const struct {
	const void *replacement;
	const void *replacee;
} interpose[] = {
	{ (const void *)my_cxa_throw, (const void *)__cxa_throw },
};
