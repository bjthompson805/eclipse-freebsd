/*
 * psetrace: a port destroyed while a thread that waited on its port set is
 * being handed a message from it.  The receiver held only the set; mach.ko
 * handed it the port unreferenced, and it referenced and locked the port
 * itself once awake -- freed memory, if another thread had destroyed the
 * port in between (a panic in WindowServer's receive, 2026-12-15).
 *
 * One thread receives on a set; the main thread, over and over, makes a
 * port, moves it into the set, sends to it and destroys it at once.  Each
 * message is received or destroyed with its port; the test passes if all
 * rounds complete (a kernel without the fix may panic: don't run it on
 * one).
 *
 * Build: sh semtest.sh psetrace.  Run: ./psetrace [rounds]
 */
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

static mach_port_t set;
static volatile int stop;
static volatile unsigned long received;

static void *
receiver(void *arg)
{
	struct {
		mach_msg_header_t h;
		char pad[64];
	} m;

	(void)arg;
	while (!stop)
		if (mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
		    sizeof(m), set, 20, MACH_PORT_NULL) == MACH_MSG_SUCCESS)
			received++;
	return (NULL);
}

int
main(int argc, char **argv)
{
	unsigned long rounds = argc > 1 ? strtoul(argv[1], NULL, 0) : 200000;
	unsigned long i, sent = 0;
	pthread_t t[3];
	mach_msg_header_t h;
	mach_port_t p;
	int k;

	setvbuf(stdout, NULL, _IONBF, 0);
	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &set);
	for (k = 0; k < 3; k++)
		pthread_create(&t[k], NULL, receiver, NULL);
	for (i = 0; i < rounds; i++) {
		if (mach_port_allocate(mach_task_self(),
		    MACH_PORT_RIGHT_RECEIVE, &p) != KERN_SUCCESS ||
		    mach_port_insert_right(mach_task_self(), p, p,
		    MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS ||
		    mach_port_move_member(mach_task_self(), p, set) !=
		    KERN_SUCCESS) {
			printf("FAIL: round %lu: port setup\n", i);
			return (1);
		}
		h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
		h.msgh_size = sizeof(h);
		h.msgh_remote_port = p;
		h.msgh_local_port = MACH_PORT_NULL;
		h.msgh_id = 4242;
		if (mach_msg(&h, MACH_SEND_MSG, sizeof(h), 0, MACH_PORT_NULL,
		    0, MACH_PORT_NULL) == MACH_MSG_SUCCESS)
			sent++;
		/* the receive right and the send right, both at once */
		mach_port_destroy(mach_task_self(), p);
	}
	stop = 1;
	for (k = 0; k < 3; k++)
		pthread_join(t[k], NULL);
	printf("ok: %lu rounds, %lu sent, %lu received before their port "
	    "went\npsetrace: 1/1 passed\n", rounds, sent, received);
	return (0);
}
