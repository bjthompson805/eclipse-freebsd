/*
 * kauthtest: identitysvc (293), the kauth identity resolver's calls, as
 * darwin.ko answers them.  Run as a user: EPERM.  Run as root (sudo): the
 * resolver registers, reads and sets the cache sizes, and a worker waits
 * for work, which never comes, until the resolver deregisters (EIO).
 * Each jail has its own resolver: kauthjail.sh runs the root part in one,
 * away from the darwin service's opendirectoryd.
 */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"	/* syscall */

#define	REGISTER	0
#define	WORKER		0x02
#define	DEREGISTER	0x04
#define	GET_SIZES	0x08
#define	SET_SIZES	0x10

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

static int
svc(int op, void *msg)
{

	return (syscall(293, op, msg) == 0 ? 0 : errno);
}

static int worker_error = -1;

static void *
worker(void *arg)
{
	char buf[512];

	worker_error = svc(WORKER, buf);
	return (NULL);
}

int
main(void)
{
	uint32_t sz[2] = { 0, 0 }, nsz[2] = { 300, 400 };
	pthread_t t;

	/* persona (494): none exists, as on a Mac that made none */
	{
		uint32_t info[87];	/* struct kpersona_info, 348 bytes */
		uint64_t idlen = 4;
		uid_t ids[4];
		pid_t self = getpid();

		info[0] = 2;		/* PERSONA_INFO_V2 */
		errno = 0;
		expect(syscall(494, 4, 0, NULL, ids, NULL, NULL) == -1 &&
		    errno == ESRCH, "persona GET: none (ESRCH)");
		errno = 0;
		expect(syscall(494, 6, 0, info, &self, NULL, NULL) == -1 &&
		    errno == ESRCH, "persona PIDINFO of itself: ESRCH");
		expect(syscall(494, 7, 0, info, ids, &idlen, NULL) == 0 &&
		    idlen == 0, "persona FIND: 0 found");
		info[0] = 9;
		errno = 0;
		expect(syscall(494, 7, 0, info, ids, &idlen, NULL) == -1 &&
		    errno == EINVAL, "persona FIND, info version 9: EINVAL");
		errno = 0;
		expect(syscall(494, 1, 0, info, ids, NULL, NULL) == -1 &&
		    errno == EPERM, "persona ALLOC: EPERM");
	}
	if (geteuid() != 0) {
		expect(svc(REGISTER, NULL) == EPERM, "a user can't register");
		expect(svc(GET_SIZES, sz) == EPERM, "nor ask the resolver's "
		    "calls");
		goto done;
	}
	expect(svc(REGISTER, NULL) == 0, "root registers as the resolver");
	expect(svc(GET_SIZES, sz) == 0 && sz[0] == 100 && sz[1] == 100,
	    "cache sizes: 100 and 100");
	expect(svc(SET_SIZES, nsz) == 0 && svc(GET_SIZES, sz) == 0 &&
	    sz[0] == 300 && sz[1] == 400, "set and read back");
	nsz[0] = 20000;
	expect(svc(SET_SIZES, nsz) == EINVAL, "over 10000: EINVAL");
	pthread_create(&t, NULL, worker, NULL);
	usleep(300000);
	expect(worker_error == -1, "a worker waits for work");
	expect(svc(DEREGISTER, NULL) == 0, "deregister");
	pthread_join(t, NULL);
	expect(worker_error == EIO, "the waiting worker: EIO");
	expect(svc(GET_SIZES, sz) == EPERM, "no longer the resolver: EPERM");
	nsz[0] = 100;
	nsz[1] = 100;
	(void)svc(REGISTER, NULL);
	(void)svc(SET_SIZES, nsz);
	(void)svc(DEREGISTER, NULL);
done:
	printf("kauthtest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
