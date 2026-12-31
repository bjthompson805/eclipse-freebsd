/*
 * settid(2)'s identity must not outlive the thread or process that has it:
 * "settidtest thread N" ends N threads that have one, "settidtest exit N"
 * N processes, "settidtest exec N" N processes by an exec.  settidtest.sh
 * counts the kernel's credentials before and after.  Run as root.
 */
#include <sys/wait.h>
#include <err.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define	SYS_settid	285

static void
take(void)
{

	if (syscall(SYS_settid, 501, 20) != 0)
		err(1, "settid");
	if (geteuid() != 501)
		errx(1, "geteuid: %d, not 501", (int)geteuid());
}

static void *
thread(void *arg)
{

	take();
	return (arg);
}

int
main(int argc, char **argv)
{
	char *args[] = { "true", NULL };
	pthread_t t;
	pid_t pid;
	int error, i, n, status;

	if (argc != 3)
		errx(1, "usage: settidtest thread|exit|exec N");
	n = atoi(argv[2]);
	for (i = 0; i < n; i++) {
		if (strcmp(argv[1], "thread") == 0) {
			if ((error = pthread_create(&t, NULL, thread,
			    NULL)) != 0)
				errx(1, "pthread_create: %s", strerror(error));
			pthread_join(t, NULL);
			continue;
		}
		if ((pid = fork()) == -1)
			err(1, "fork");
		if (pid == 0) {
			take();
			if (strcmp(argv[1], "exec") == 0)
				execv("/usr/bin/true", args);
			_exit(0);
		}
		if (waitpid(pid, &status, 0) != pid || status != 0)
			errx(1, "child: status %#x", status);
	}
	if (geteuid() != 0)
		errx(1, "the process is no longer root");
	return (0);
}
