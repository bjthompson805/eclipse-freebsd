/*
 * M5 SMP diagnostic, started as PID 1 (init_path=/sbin/m5diag): with several
 * CPUs, /rescue/init (crunched) ran ifconfig's code on non-boot CPUs, as if
 * strcmp("init", "ifconfig") had matched. Run libc's string/memory routines
 * and the crunched-style name lookup on every CPU, print what goes wrong, then
 * exec the real init so the boot continues.
 */
#include <sys/param.h>
#include <sys/auxv.h>
#include <sys/cpuset.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <libgen.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *names[] = { "dhclient", "ifconfig", "init", "mount", "sh" };

static int
lookup(const char *argv0)
{
	char tmp[64];
	const char *base;

	strlcpy(tmp, argv0, sizeof(tmp));
	base = basename(tmp);
	for (size_t i = 0; i < nitems(names); i++)
		if (strcmp(base, names[i]) == 0)
			return ((int)i);
	return (-1);
}

/* Returns the number of wrong results in n rounds. */
static int
run_tests(int n, char *why, size_t whylen)
{
	static unsigned char buf[4096];
	char a[32], b[32];
	int bad = 0;

	why[0] = '\0';
	for (int r = 0; r < n; r++) {
		if (strcmp("init", "ifconfig") == 0 && bad++ == 0)
			snprintf(why, whylen, "strcmp(init,ifconfig)==0");
		if (strcmp("init", "init") != 0 && bad++ == 0)
			snprintf(why, whylen, "strcmp(init,init)!=0");
		strlcpy(a, "/rescue/init", sizeof(a));
		strlcpy(b, "ifconfig", sizeof(b));
		if (strcmp(basename(a), b) == 0 && bad++ == 0)
			snprintf(why, whylen, "basename strcmp matched ifconfig");
		if (lookup("/rescue/init") != 2 && bad++ == 0)
			snprintf(why, whylen, "lookup(/rescue/init)=%d",
			    lookup("/rescue/init"));
		/* memset/memcpy with guard bytes around the target. */
		for (size_t off = 0; off < 128; off += 7) {
			size_t len = 37 + (size_t)r % 300;

			memset(buf, 0xa5, sizeof(buf));
			memset(buf + 512 + off, 0, len);
			if (buf[511 + off] != 0xa5 || buf[512 + off + len] != 0xa5) {
				if (bad++ == 0)
					snprintf(why, whylen,
					    "memset(+%zu,%zu) overran", off, len);
			}
			for (size_t i = 0; i < len; i++)
				if (buf[512 + off + i] != 0) {
					if (bad++ == 0)
						snprintf(why, whylen,
						    "memset(+%zu,%zu) left %#x at %zu",
						    off, len, buf[512 + off + i], i);
					break;
				}
			memcpy(buf + 2048 + off, "0123456789abcdef0123456789abcdef", 32);
			if (memcmp(buf + 2048 + off, "0123456789abcdef0123456789abcdef", 32) != 0 &&
			    bad++ == 0)
				snprintf(why, whylen, "memcpy(+%zu) wrong", off);
		}
	}
	return (bad);
}

int
main(int argc, char **argv)
{
	unsigned long hw = 0, hw2 = 0;
	char why[96];
	int fd, ncpu = 1, bad;
	size_t sz = sizeof(ncpu);

	if ((fd = open("/dev/console", O_RDWR)) >= 0) {
		dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	elf_aux_info(AT_HWCAP, &hw, sizeof(hw));
	elf_aux_info(AT_HWCAP2, &hw2, sizeof(hw2));
	sysctlbyname("hw.ncpu", &ncpu, &sz, NULL, 0);
	printf("m5diag: pid %d on cpu %d, hwcap %#lx hwcap2 %#lx, %d cpus\n",
	    getpid(), sched_getcpu(), hw, hw2, ncpu);

	/* First, where the kernel put us, before any affinity change. */
	bad = run_tests(200, why, sizeof(why));
	printf("m5diag: start cpu %d: %d bad %s\n", sched_getcpu(), bad, why);

	/*
	 * 1. Ordinary (non-PID-1) children pinned to CPU 9..0 exec
	 * /rescue/echo; CPU 9's child is the first to load /rescue at all.
	 */
	for (int c = ncpu - 1; c >= 0; c--) {
		pid_t pid = fork();

		if (pid == 0) {
			cpuset_t set;
			char msg[32];

			CPU_ZERO(&set);
			CPU_SET(c, &set);
			cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1,
			    sizeof(set), &set);
			snprintf(msg, sizeof(msg), "m5diag: child cpu%d ok", c);
			execl("/rescue/echo", "/rescue/echo", msg, (char *)NULL);
			_exit(127);
		}
		if (pid > 0) {
			int st;

			waitpid(pid, &st, 0);
			if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
				printf("m5diag: child cpu%d status %#x\n", c, st);
		}
	}

	/*
	 * 1b. Non-PID-1 children pinned to CPU 9, 1, 0 exec /rescue/init: the
	 * real init refuses ("init: already running", exit 1); a wrong
	 * dispatch would print something else.
	 */
	{
		static const int cpus[] = { 9, 1, 0 };

		for (size_t k = 0; k < nitems(cpus); k++) {
			int c = cpus[k];
			pid_t pid;

			if (c >= ncpu)
				continue;
			printf("m5diag: child cpu%d exec /rescue/init:\n", c);
			pid = fork();
			if (pid == 0) {
				cpuset_t set;

				CPU_ZERO(&set);
				CPU_SET(c, &set);
				cpuset_setaffinity(CPU_LEVEL_WHICH,
				    CPU_WHICH_PID, -1, sizeof(set), &set);
				execl("/rescue/init", "/rescue/init", (char *)NULL);
				_exit(127);
			}
			if (pid > 0) {
				int st;

				waitpid(pid, &st, 0);
				printf("m5diag: child cpu%d init status %#x "
				    "(0x100 = exit 1, expected)\n", c, st);
			}
		}
	}

	/*
	 * 2. Chunk hashes of /rescue/init (256K chunks, FNV-1a 64): CPU c
	 * read()s chunk 20 + c and page-faults chunk 30 + c through mmap,
	 * both untouched so far; the host compares with the real file.
	 */
	{
		int rfd = open("/rescue/init", O_RDONLY);
		const size_t CH = 256 * 1024;
		static unsigned char cbuf[256 * 1024];
		unsigned char *map = NULL;
		off_t fsz = rfd >= 0 ? lseek(rfd, 0, SEEK_END) : 0;

		if (rfd >= 0)
			map = mmap(NULL, (size_t)fsz, PROT_READ, MAP_SHARED, rfd, 0);
		printf("m5diag: /rescue/init size %jd map %p\n", (intmax_t)fsz,
		    (void *)map);
		for (int c = 0; c < ncpu && rfd >= 0; c++) {
			cpuset_t set;
			uint64_t h1 = 0xcbf29ce484222325ULL, h2 = h1;
			off_t o1 = (off_t)(20 + c) * CH, o2 = (off_t)(30 + c) * CH;
			ssize_t n;

			CPU_ZERO(&set);
			CPU_SET(c, &set);
			cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1,
			    sizeof(set), &set);
			n = pread(rfd, cbuf, CH, o1);
			for (ssize_t i = 0; i < n; i++)
				h1 = (h1 ^ cbuf[i]) * 0x100000001b3ULL;
			if (map != MAP_FAILED && map != NULL && o2 + (off_t)CH <= fsz)
				for (size_t i = 0; i < CH; i++)
					h2 = (h2 ^ map[o2 + i]) * 0x100000001b3ULL;
			printf("m5diag: cpu%d read chunk %d %016jx mmap chunk %d %016jx\n",
			    sched_getcpu(), 20 + c, (uintmax_t)h1, 30 + c,
			    (uintmax_t)h2);
		}
		if (rfd >= 0)
			close(rfd);
	}
	{
		cpuset_t all;

		CPU_FILL(&all);
		cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1,
		    sizeof(all), &all);
	}
	printf("m5diag: exec /rescue/init\n");
	if (fd >= 0) {
		close(0); close(1); close(2); close(fd);
	}
	execl("/rescue/init", "/rescue/init", (char *)NULL);
	return (1);
}
