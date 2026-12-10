/*
 * psemtest: Darwin named POSIX semaphores (sem_open & co.), as xnu's
 * posix_sem.c: libpulse and others use them.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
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

static sem_t *shared;
static int woke;

static void *
waiter(void *arg)
{

	if (sem_wait(shared) == 0)
		woke = 1;
	return (NULL);
}

int
main(void)
{
	char name[64], longname[40];
	sem_t *s, *s2;
	pthread_t th;
	pid_t pid;
	int st;

	snprintf(name, sizeof(name), "/psemtest.%d", getpid());
	sem_unlink(name);

	s = sem_open(name, O_CREAT | O_EXCL, 0600, 1);
	expect(s != SEM_FAILED, "sem_open O_CREAT|O_EXCL, value 1");
	s2 = sem_open(name, O_CREAT | O_EXCL, 0600, 0);
	expect(s2 == SEM_FAILED && errno == EEXIST, "again with O_EXCL: EEXIST");
	s2 = sem_open(name, 0);
	expect(s2 != SEM_FAILED && s2 != s, "open the existing one: "
	    "another descriptor");

	expect(sem_trywait(s) == 0, "trywait at 1");
	expect(sem_trywait(s2) == -1 && errno == EAGAIN,
	    "trywait at 0 (through the other descriptor): EAGAIN");
	expect(sem_post(s2) == 0 && sem_wait(s) == 0, "post, then wait");

	shared = s;
	pthread_create(&th, NULL, waiter, NULL);
	usleep(100000);
	expect(woke == 0, "a waiter blocks at 0");
	sem_post(s2);
	pthread_join(th, NULL);
	expect(woke == 1, "post wakes it");

	pid = fork();
	if (pid == 0) {
		usleep(50000);
		_exit(sem_post(s) == 0 ? 0 : 1);	/* inherited */
	}
	expect(sem_wait(s) == 0, "a forked child posts through the inherited "
	    "descriptor");
	waitpid(pid, &st, 0);

	expect(sem_open("/psemtest.nonexistent", 0) == SEM_FAILED &&
	    errno == ENOENT, "missing name without O_CREAT: ENOENT");
	expect(sem_open("/psemtest.big", O_CREAT, 0600, 32768) == SEM_FAILED &&
	    errno == EINVAL, "value above SEM_VALUE_MAX: EINVAL");
	/* xnu counts the NUL: 30 characters is the longest name */
	memset(longname, 'x', sizeof(longname));
	longname[0] = '/';
	longname[31] = '\0';
	expect(sem_open(longname, O_CREAT, 0600, 0) == SEM_FAILED &&
	    errno == ENAMETOOLONG, "31-character name: ENAMETOOLONG");
	longname[30] = '\0';
	s2 = sem_open(longname, O_CREAT, 0600, 0);
	expect(s2 != SEM_FAILED, "30-character name");
	if (s2 != SEM_FAILED) {
		sem_close(s2);
		sem_unlink(longname);
	}

	expect(sem_unlink(name) == 0, "sem_unlink");
	expect(sem_open(name, 0) == SEM_FAILED && errno == ENOENT,
	    "unlinked: the name is gone");
	expect(sem_post(s) == 0 && sem_trywait(s) == 0,
	    "an unlinked semaphore still works while open");
	expect(sem_close(s) == 0, "sem_close");
	expect(sem_post(s) == -1 && errno == EBADF, "closed: EBADF");
	expect(sem_post((sem_t *)(long)STDOUT_FILENO) == -1 && errno == EBADF,
	    "not a semaphore descriptor: EBADF");

	printf("psemtest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
