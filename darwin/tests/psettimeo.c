/*
 * psettimeo: a receive on a port set that times out just as a sender hands
 * the waiting thread a message.  mach.ko took the receiver out of the
 * set's pool, dropped the set's lock, and only then gave it the message:
 * a receiver whose timeout fired in between returned MACH_RCV_TIMED_OUT
 * and had the message and its port written into its thread state
 * afterwards -- a message lost, or, inside the thread's next receive, the
 * wrong object unlocked (a panic in turnstile_broadcast from
 * WindowServer's main thread, twice on 2026-12-15).
 *
 * Receivers wait on a set with short timeouts of varying length, one
 * after another; the main thread sends to a member port at intervals of
 * about a timeout, so that sends and timeouts keep meeting.  Every message
 * sent must be received: the test fails on a lost one (a kernel without
 * the fix may panic instead: don't run it on one).
 *
 * Build: sh semtest.sh psettimeo.  Run: ./psettimeo [rounds]
 */
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define	RECEIVERS	4

static mach_port_t set;
static volatile int stop;
static volatile unsigned long received, timeouts, wrong;

static void *
receiver(void *arg)
{
	struct {
		mach_msg_header_t h;
		char pad[64];
	} m;
	unsigned seed = (unsigned)(uintptr_t)arg;
	kern_return_t kr;

	while (!stop) {
		seed = seed * 1103515245 + 12345;
		kr = mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
		    sizeof(m), set, 1 + (seed >> 16) % 3, MACH_PORT_NULL);
		if (kr == MACH_MSG_SUCCESS) {
			if (m.h.msgh_id != 4243)
				__sync_fetch_and_add(&wrong, 1);
			__sync_fetch_and_add(&received, 1);
		} else if (kr == MACH_RCV_TIMED_OUT)
			__sync_fetch_and_add(&timeouts, 1);
		else
			__sync_fetch_and_add(&wrong, 1);
	}
	return (NULL);
}

int
main(int argc, char **argv)
{
	unsigned long rounds = argc > 1 ? strtoul(argv[1], NULL, 0) : 20000;
	unsigned long i, sent = 0;
	pthread_t t[RECEIVERS];
	mach_msg_header_t h;
	mach_port_t p[2];
	unsigned seed = 1;
	int k;

	setvbuf(stdout, NULL, _IONBF, 0);
	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &set);
	for (k = 0; k < 2; k++)
		if (mach_port_allocate(mach_task_self(),
		    MACH_PORT_RIGHT_RECEIVE, &p[k]) != KERN_SUCCESS ||
		    mach_port_insert_right(mach_task_self(), p[k], p[k],
		    MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS ||
		    mach_port_move_member(mach_task_self(), p[k], set) !=
		    KERN_SUCCESS) {
			printf("FAIL: port setup\n");
			return (1);
		}
	for (k = 0; k < RECEIVERS; k++)
		pthread_create(&t[k], NULL, receiver, (void *)(uintptr_t)(k + 7));
	for (i = 0; i < rounds; i++) {
		h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
		h.msgh_size = sizeof(h);
		h.msgh_remote_port = p[i & 1];
		h.msgh_local_port = MACH_PORT_NULL;
		h.msgh_id = 4243;
		if (mach_msg(&h, MACH_SEND_MSG, sizeof(h), 0, MACH_PORT_NULL,
		    0, MACH_PORT_NULL) == MACH_MSG_SUCCESS)
			sent++;
		/* around the receivers' timeouts, never in step with them */
		seed = seed * 1103515245 + 12345;
		usleep(200 + (seed >> 16) % 1200);
	}
	/* what is still queued is received before the receivers stop */
	for (i = 0; i < 200 && received < sent; i++)
		usleep(10000);
	stop = 1;
	for (k = 0; k < RECEIVERS; k++)
		pthread_join(t[k], NULL);
	printf("%s: %lu sent, %lu received, %lu timeouts, %lu wrong\n"
	    "psettimeo: %d/1 passed\n", sent == rounds && received == sent &&
	    wrong == 0 ? "ok" : "FAIL", sent, received, timeouts, wrong,
	    sent == rounds && received == sent && wrong == 0);
	return (sent == rounds && received == sent && wrong == 0 ? 0 : 1);
}
