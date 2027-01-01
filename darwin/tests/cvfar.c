/*
 * pthread_cond_timedwait with a time far away: nobody signals, and a wait
 * that ends within 300 ms of its time limit being further off is wrong.
 * Each case is its own thread; after 1 s, those still waiting pass.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

struct wait_case {
	const char	*name;
	int		relative;
	long		sec;		/* relative: from now; else the date */
	long		nsec;
	int		must_end;	/* within the second */
	volatile int	ended;
	volatile int	error;
} cases[] = {
	{ "absolute, year 4001 (distantFuture)", 0, 64092211200L, 0, 0 },
	{ "absolute, year 2286", 0, 9999999999L, 0, 0 },
	{ "absolute, 2106 (past 32 bits)", 0, 4294967297L, 0, 0 },
	{ "absolute, 2^62", 0, 1L << 62, 0, 0 },
	{ "absolute, the greatest", 0, 0x7fffffffffffffffL, 999999999, 0 },
	{ "absolute, in the past", 0, 1000000000L, 0, 1 },
	{ "relative, an hour", 1, 3600, 0, 0 },
	{ "relative, 2^32 + 1 s", 1, 4294967297L, 0, 0 },
	{ "relative, 62135596800 s", 1, 62135596800L, 0, 0 },
	{ "relative, the greatest", 1, 0x7fffffffffffffffL, 999999999, 0 },
	{ "relative, 50 ms", 1, 0, 50000000, 1 },
};
#define	NCASES	(sizeof(cases) / sizeof(cases[0]))

static void *
waiter(void *arg)
{
	struct wait_case *c = arg;
	pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
	pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
	struct timespec ts = { c->sec, c->nsec };

	pthread_mutex_lock(&m);
	if (c->relative)
		c->error = pthread_cond_timedwait_relative_np(&cv, &m, &ts);
	else
		c->error = pthread_cond_timedwait(&cv, &m, &ts);
	c->ended = 1;
	pthread_mutex_unlock(&m);
	return (NULL);
}

int
main(void)
{
	pthread_t t;
	int bad = 0;

	for (size_t i = 0; i < NCASES; i++)
		pthread_create(&t, NULL, waiter, &cases[i]);
	sleep(1);
	for (size_t i = 0; i < NCASES; i++) {
		struct wait_case *c = &cases[i];
		int ok = c->ended == c->must_end &&
		    (!c->ended || c->error == ETIMEDOUT);

		printf("%s: %s: %s", ok ? "ok" : "FAIL", c->name,
		    c->ended ? "ended, " : "still waiting\n");
		if (c->ended)
			printf("%s\n", strerror(c->error));
		bad += !ok;
	}
	printf("%s\n", bad ? "FAIL" : "PASS");
	return (bad != 0);
}
