/*
 * kqdeftest: xnu's EV_DISPATCH2 defer-delete, which libdispatch relies on
 * to free a source only after the thread handling its event is done:
 * deleting a delivered (disabled) EV_DISPATCH2 knote answers EINPROGRESS;
 * enabling it then delivers EV_DELETE|EV_ONESHOT and drops it.  And a
 * change's error or receipt is the change as given plus EV_ERROR (xnu's
 * kevent_register): libdispatch leaves the udata of a failed EV_DELETE
 * alone, since it may have freed it (configd crashed when the flags came
 * back as EV_ERROR alone).
 */
#include <errno.h>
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

/* One change; its error (0 when it worked), as KEVENT_FLAG_ERROR_EVENTS. */
static int
change(int kq, int fd, uint16_t flags, uint64_t udata)
{
	struct kevent64_s ch, out;
	int n;

	memset(&ch, 0, sizeof(ch));
	ch.ident = fd;
	ch.filter = EVFILT_READ;
	ch.flags = flags | EV_UDATA_SPECIFIC;
	ch.udata = udata;
	n = kevent64(kq, &ch, 1, &out, 1, KEVENT_FLAG_ERROR_EVENTS, NULL);
	if (n < 0)
		return (errno);
	return (n == 0 ? 0 : (int)out.data);
}

/* One event within ms (0 for none); its flags and udata. */
static int
take(int kq, int ms, struct kevent64_s *ev)
{
	struct timespec ts = { 0, ms * 1000000L };

	memset(ev, 0, sizeof(*ev));
	return (kevent64(kq, NULL, 0, ev, 1, 0, &ts));
}

int
main(void)
{
	struct kevent64_s ev;
	int kq, p[2], q[2], err;
	char buf[128];
	const uint64_t A = 0x1111, B = 0x2222;

	kq = kqueue();
	pipe(p);
	pipe(q);		/* stays empty */
	write(p[1], "x", 1);

	/*
	 * Deleting an enabled one (nothing delivered): immediate. (xnu defers
	 * the delete of any disabled one, EV_DISABLE'd too.)
	 */
	expect(change(kq, q[0], EV_ADD | EV_DISPATCH, B) == 0,
	    "add EV_DISPATCH2 on an empty pipe (udata B)");
	expect(change(kq, q[0], EV_DELETE, B) == 0,
	    "delete it while enabled: immediate (not EINPROGRESS)");

	expect(change(kq, p[0], EV_ADD | EV_DISPATCH, A) == 0,
	    "add EV_DISPATCH2 (udata A)");
	expect(take(kq, 100, &ev) == 1 && ev.udata == A,
	    "event taken: the knote is now disabled");
	err = change(kq, p[0], EV_DELETE, A);
	snprintf(buf, sizeof(buf), "delete while taken: EINPROGRESS (%d)", err);
	expect(err == EINPROGRESS, buf);
	expect(take(kq, 100, &ev) == 0, "nothing delivered before enabling");
	expect(change(kq, p[0], EV_ENABLE, A) == 0, "the taker enables it");
	expect(take(kq, 100, &ev) == 1 && ev.udata == A &&
	    (ev.flags & (EV_DELETE | EV_ONESHOT | EV_DISPATCH2)) ==
	    (EV_DELETE | EV_ONESHOT | EV_DISPATCH2),
	    "last event: EV_DISPATCH2|EV_ONESHOT|EV_DELETE, udata A");
	expect(change(kq, p[0], EV_DELETE, A) == ENOENT,
	    "then it is gone (ENOENT)");

	/* EV_DELETE|EV_ENABLE: immediate even while taken */
	expect(change(kq, p[0], EV_ADD | EV_DISPATCH, B) == 0 &&
	    take(kq, 100, &ev) == 1 && ev.udata == B, "add and take (udata B)");
	expect(change(kq, p[0], EV_DELETE | EV_ENABLE, B) == 0,
	    "EV_DELETE|EV_ENABLE while taken: immediate");
	expect(take(kq, 100, &ev) == 0, "and no last event");

	/* plain EV_DISPATCH (no udata-specific) is FreeBSD's as before */
	struct kevent64_s ch = { .ident = p[0], .filter = EVFILT_READ,
	    .flags = EV_ADD | EV_DISPATCH, .udata = 7 };
	struct kevent64_s out;
	expect(kevent64(kq, &ch, 1, &out, 1, 0, NULL) == 1 &&
	    out.udata == 7, "plain EV_DISPATCH: event");
	ch.flags = EV_DELETE;
	expect(kevent64(kq, &ch, 1, NULL, 0, 0, NULL) == 0,
	    "plain EV_DISPATCH delete while disabled: immediate");

	/* change errors and receipts: the change, plus EV_ERROR */
	int closed = dup(q[0]);
	close(closed);
	memset(&ch, 0, sizeof(ch));
	ch.ident = closed;
	ch.filter = EVFILT_READ;
	ch.flags = EV_DELETE | EV_UDATA_SPECIFIC;
	ch.fflags = 0x1;
	ch.udata = A;
	expect(kevent64(kq, &ch, 1, &out, 1, KEVENT_FLAG_ERROR_EVENTS, NULL) ==
	    1 && out.data == EBADF && out.flags == (EV_DELETE |
	    EV_UDATA_SPECIFIC | EV_ERROR) && out.filter == EVFILT_READ &&
	    out.fflags == 0x1 && out.udata == A && out.ident == (uint64_t)closed,
	    "delete on a closed fd: EBADF, flags EV_DELETE|EV_UDATA_SPECIFIC|"
	    "EV_ERROR");
	ch.ident = q[0];
	expect(kevent64(kq, &ch, 1, &out, 1, 0, NULL) == 1 &&
	    out.data == ENOENT && out.flags == (EV_DELETE | EV_UDATA_SPECIFIC |
	    EV_ERROR), "delete of nothing: ENOENT, the delete's flags");
	ch.flags = EV_ADD | EV_RECEIPT | EV_CLEAR;
	ch.fflags = 0;
	expect(kevent64(kq, &ch, 1, &out, 1, 0, NULL) == 1 && out.data == 0 &&
	    out.flags == (EV_ADD | EV_RECEIPT | EV_CLEAR | EV_ERROR) &&
	    out.udata == A, "EV_RECEIPT: EV_ADD|EV_RECEIPT|EV_CLEAR|EV_ERROR, 0");
	ch.flags = EV_DELETE;
	(void)kevent64(kq, &ch, 1, NULL, 0, 0, NULL);
	struct kevent k = { .ident = 1, .filter = EVFILT_VM, .flags = EV_ADD,
	    .udata = (void *)B };
	struct kevent ko;
	expect(kevent(kq, &k, 1, &ko, 1, NULL) == 1 && (ko.flags & EV_ERROR) &&
	    ko.filter == EVFILT_VM && ko.flags == (EV_ADD | EV_ERROR) &&
	    ko.udata == (void *)B, "a filter not here (EVFILT_VM): its own "
	    "filter and flags back with the error");

	printf("kqdeftest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
