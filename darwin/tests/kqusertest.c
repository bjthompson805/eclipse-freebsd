/*
 * kqusertest: EVFILT_USER as xnu has it. A NOTE_TRIGGER given with the
 * EV_ADD fires at once (xnu filt_userattach reads kn_sfflags); msquic wakes
 * its worker thread with EV_ADD | EV_ONESHOT | NOTE_TRIGGER, and WoW's
 * shutdown waited forever when FreeBSD dropped that trigger. Also the
 * usual add-then-trigger form, fflags control, and a blocked waiter.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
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

static int
change(int kq, uintptr_t ident, uint16_t flags, uint32_t fflags, void *udata)
{
	struct kevent ch;

	EV_SET(&ch, ident, EVFILT_USER, flags, fflags, 0, udata);
	return (kevent(kq, &ch, 1, NULL, 0, NULL));
}

/* Events within ms into ev (up to n); the count. */
static int
take(int kq, int ms, struct kevent *ev, int n)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	memset(ev, 0, n * sizeof(*ev));
	return (kevent(kq, NULL, 0, ev, n, &ts));
}

static int waiter_kq, waiter_got;
static struct kevent waiter_ev;

static void *
waiter(void *arg)
{

	(void)arg;
	waiter_got = kevent(waiter_kq, NULL, 0, &waiter_ev, 1, NULL);
	return (NULL);
}

int
main(void)
{
	struct kevent ev[4];
	pthread_t t;
	int kq, n, i, z = 0;

	kq = kqueue();
	expect(kq >= 0, "kqueue");

	/* msquic's form: add, one-shot, triggered in the same change */
	expect(change(kq, 7, EV_ADD | EV_ONESHOT, NOTE_TRIGGER, &z) == 0,
	    "EV_ADD|EV_ONESHOT|NOTE_TRIGGER accepted");
	n = take(kq, 0, ev, 4);
	expect(n == 1 && ev[0].ident == 7 && ev[0].filter == EVFILT_USER &&
	    ev[0].udata == &z, "the trigger in the adding change fires at once");
	expect(take(kq, 0, ev, 4) == 0, "one-shot: gone after delivery");
	expect(change(kq, 7, 0, NOTE_TRIGGER, NULL) == -1 && errno == ENOENT,
	    "one-shot knote deleted (trigger -> ENOENT)");

	/* add without a trigger: nothing, until triggered */
	close(kq);
	kq = kqueue();
	expect(change(kq, 8, EV_ADD | EV_CLEAR, 0, NULL) == 0, "EV_ADD|EV_CLEAR");
	expect(take(kq, 0, ev, 4) == 0, "no event before a trigger");
	expect(change(kq, 8, 0, NOTE_TRIGGER | NOTE_FFCOPY | 0x5, NULL) == 0,
	    "trigger with NOTE_FFCOPY 0x5");
	n = take(kq, 0, ev, 4);
	expect(n == 1 && ev[0].ident == 8 && (ev[0].fflags & 0x00ffffff) == 0x5,
	    "triggered event carries fflags 0x5");
	expect(take(kq, 0, ev, 4) == 0, "EV_CLEAR: not active again");
	/* xnu filt_userprocess: kn_sfflags is kept across EV_CLEAR */
	expect(change(kq, 8, 0, NOTE_TRIGGER | NOTE_FFOR | 0x10, NULL) == 0 &&
	    take(kq, 0, ev, 4) == 1 && (ev[0].fflags & 0x00ffffff) == 0x15,
	    "NOTE_FFOR 0x10 onto 0x5 gives 0x15");

	/* a thread blocked in kevent is woken by another's adding trigger */
	waiter_kq = kqueue();
	pthread_create(&t, NULL, waiter, NULL);
	usleep(200000);
	expect(change(waiter_kq, 0x80000002, EV_ADD | EV_ONESHOT,
	    NOTE_TRIGGER, &z) == 0, "wake registered from another thread");
	for (i = 0; i < 100 && waiter_got == 0; i++)
		usleep(10000);
	expect(waiter_got == 1 && waiter_ev.ident == 0x80000002,
	    "blocked waiter woken by the adding trigger");
	if (waiter_got == 0) {
		change(waiter_kq, 0x80000002, 0, NOTE_TRIGGER, &z);
		pthread_join(t, NULL);
	} else
		pthread_join(t, NULL);

	close(waiter_kq);
	close(kq);
	printf("kqusertest: %d passed, %d failed\n", passed, failed);
	return (failed != 0);
}
