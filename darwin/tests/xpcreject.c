/*
 * xpcreject: what an XPC client sees when a service refuses its connection.
 *
 *	xpcreject SERVICE [sync|async] [COUNT]
 *
 * Connects to SERVICE and sends a message that wants a reply.  A service
 * that refuses the connection must give an error object at once; prints
 * what came, or HANG after 5 s.  It hung while a receive right sent in a
 * message kept its old receiver's guard (ipc_port_clear_receiver): the
 * service couldn't destroy the port.
 *
 * Runs in the Apple root's session.  Build, with ROOT the repository and
 * tools/env.sh sourced:
 *	clang19 -target arm64-apple-macos11 -isysroot $DARLING_SDK -O1 \
 *	    -fblocks -c xpcreject.c -o xpcreject.o
 *	ld64.lld19 -arch arm64 -platform_version macos 11.0 11.0 \
 *	    -syslibroot $DARLING_ROOT -undefined dynamic_lookup \
 *	    -o xpcreject xpcreject.o -lSystem
 * Run, as root, from /compat/apple/private/tmp:
 *	env -i jexec apple /bin/launchctl asuser 501 /usr/bin/sudo -n -u USER \
 *	    /private/tmp/xpcreject com.apple.ScreenTimeAgent.private
 * That one refuses it (no entitlement); com.apple.cfprefsd.daemon answers.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef void *xpc_object_t;
typedef void *xpc_connection_t;
typedef void *dispatch_queue_t;

xpc_connection_t xpc_connection_create_mach_service(const char *,
    dispatch_queue_t, uint64_t);
void	xpc_connection_set_event_handler(xpc_connection_t,
	    void (^)(xpc_object_t));
void	xpc_connection_resume(xpc_connection_t);
void	xpc_connection_send_message_with_reply(xpc_connection_t, xpc_object_t,
	    dispatch_queue_t, void (^)(xpc_object_t));
xpc_object_t xpc_connection_send_message_with_reply_sync(xpc_connection_t,
	    xpc_object_t);
xpc_object_t xpc_dictionary_create(const char *const *, const xpc_object_t *,
	    size_t);
void	xpc_dictionary_set_string(xpc_object_t, const char *, const char *);
char	*xpc_copy_description(xpc_object_t);

static struct timespec t0;
static volatile int done;

static double
ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return ((t.tv_sec - t0.tv_sec) * 1e3 + (t.tv_nsec - t0.tv_nsec) / 1e6);
}

static void
show(const char *what, xpc_object_t o)
{
	char *d = xpc_copy_description(o);

	printf("  %8.2f ms %s: %.150s\n", ms(), what, d);
	fflush(stdout);
	free(d);
}

static void *
sync_thread(void *c)
{
	xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);

	xpc_dictionary_set_string(m, "probe", "xpcreject");
	show("sync reply", xpc_connection_send_message_with_reply_sync(c, m));
	done = 1;
	return (NULL);
}

int
main(int argc, char **argv)
{
	int hangs = 0, i, n = argc > 3 ? atoi(argv[3]) : 1;
	int sync = argc < 3 || strcmp(argv[2], "sync") == 0;

	if (argc < 2)
		return (2);
	for (i = 0; i < n; i++) {
		xpc_connection_t c;
		pthread_t t;

		printf("try %d\n", i);
		done = 0;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		c = xpc_connection_create_mach_service(argv[1], NULL, 0);
		xpc_connection_set_event_handler(c, ^(xpc_object_t o) {
			show("event", o);
		});
		xpc_connection_resume(c);
		if (sync) {
			pthread_create(&t, NULL, sync_thread, c);
		} else {
			xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);

			xpc_connection_send_message_with_reply(c, m, NULL,
			    ^(xpc_object_t o) {
				show("async reply", o);
				done = 1;
			});
		}
		while (!done && ms() < 5000)
			usleep(1000);
		if (!done) {
			printf("  HANG\n");
			hangs++;
		}
		usleep(20000);
	}
	printf("%d of %d hung\n", hangs, n);
	return (hangs != 0);
}
