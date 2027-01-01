/*
 * kctltest: kernel control sockets and the network statistics control
 * (darwin_kctl.c), used the way Apple's NetworkStatistics does, then the
 * wrong ways.
 * Build: sh semtest.sh kctltest; run in the Apple jail, as any user.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define	GINFO	0xc0644e03UL
#define	NAME	"com.apple.network.statistics"
#define	ALL	0xffffffffffffffffULL

struct info { uint32_t id; char name[96]; };
struct addr {
	uint8_t len, family;
	uint16_t sys;
	uint32_t id, unit, reserved[5];
};
struct hdr { uint64_t context; uint32_t type; uint16_t length, flags; };
struct ref { struct hdr h; uint64_t ref; };
struct addall {
	struct hdr h;
	uint64_t filter, events;
	uint32_t provider;
	int32_t pid;
	uint8_t uuid[16];
};
struct err { struct hdr h; uint32_t error, reserved; };

static int fails;

static void
check(const char *what, long got, long want)
{
	int ok = got == want;

	printf("%s %s: %ld%s\n", ok ? "ok  " : "FAIL", what, got,
	    ok ? "" : " (wrong)");
	fails += !ok;
}

static int
info(int s, const char *name, struct info *i)
{
	memset(i, 0, sizeof(*i));
	strlcpy(i->name, name, sizeof(i->name));
	return (ioctl(s, GINFO, i) == 0 ? 0 : errno);
}

static int
conn(int s, uint32_t id, int family, int sys, socklen_t len)
{
	struct addr a = { sizeof(a), family, sys, id, 0, { 0 } };

	return (connect(s, (struct sockaddr *)&a, len) == 0 ? 0 : errno);
}

/* a connected one */
static int
open_stats(void)
{
	struct info i;
	int s = socket(32, SOCK_DGRAM, 2);

	if (s < 0 || info(s, NAME, &i) != 0 ||
	    conn(s, i.id, 32, 2, sizeof(struct addr)) != 0)
		return (-1);
	fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
	return (s);
}

/* send a request, check its answer: want 0 is success */
static void
ask(int s, const char *what, void *req, size_t len, int want)
{
	struct hdr *h = req;
	union { struct err e; uint8_t b[4096]; } r;
	ssize_t n;

	h->context = 0x1122334455667788ULL + h->type;
	h->length = len;
	check(what, send(s, req, len, 0), len);
	memset(&r, 0xaa, sizeof(r));
	n = recv(s, &r, sizeof(r), 0);
	check("  answer's length", n, want == 0 ? 16 : 24 + (long)len);
	check("  in its header", r.e.h.length, n);
	check("  type", r.e.h.type, want == 0 ? 0 : 1);
	check("  context", r.e.h.context == h->context, 1);
	check("  flags", r.e.h.flags, 0);
	if (want != 0) {
		check("  error", r.e.error, want);
		check("  request in it", memcmp(r.b + 24, req, len), 0);
	}
	n = recv(s, &r, sizeof(r), 0);
	check("  nothing more", n < 0 ? errno : 0, EAGAIN);
}

static void *
sender(void *arg)
{
	struct ref q;
	uint8_t b[64];
	int i, s = *(int *)arg;

	memset(&q, 0, sizeof(q));
	q.h.type = 1004;
	q.h.length = sizeof(q);
	q.ref = ALL;
	for (i = 0; i < 2000; i++) {
		send(s, &q, sizeof(q), 0);
		recv(s, b, sizeof(b), 0);
	}
	return (NULL);
}

int
main(void)
{
	struct sockaddr_un un;
	struct pollfd p;
	struct info i;
	struct addall all;
	struct ref r;
	struct hdr h;
	pthread_t t[4];
	uint8_t big[3000];
	int buf = 0x20000, j, n, s, u;

	s = socket(32, SOCK_DGRAM, 2);
	check("socket", s >= 0, 1);
	memset(&h, 0, sizeof(h));
	check("send before connect", send(s, &h, sizeof(h), 0) < 0 ? errno : 0,
	    ENOTCONN);
	check("no such control", info(s, "com.example.none", &i), ENOENT);
	check("no name", info(s, "", &i), EINVAL);
	memset(&i, 'x', sizeof(i));
	check("name without an end", ioctl(s, GINFO, &i) == 0 ? 0 : errno,
	    EINVAL);
	check("the statistics control", info(s, NAME, &i), 0);
	check("  has a number", i.id != 0, 1);
	check("  name kept", strcmp(i.name, NAME), 0);
	check("bad address", connect(s, (struct sockaddr *)8, 32) == 0 ? 0 :
	    errno, EFAULT);
	check("short address", conn(s, i.id, 32, 2, 16), EINVAL);
	check("wrong family", conn(s, i.id, 2, 2, 32), EINVAL);
	check("wrong number", conn(s, i.id + 7, 32, 2, 32), ENOENT);
	check("connect", conn(s, i.id, 32, 2, 32), 0);
	check("connect again", conn(s, i.id, 32, 2, 32), EISCONN);
	check("SO_RCVBUF", setsockopt(s, SOL_SOCKET, SO_RCVBUF, &buf,
	    sizeof(buf)), 0);
	check("O_NONBLOCK", fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK),
	    0);

	p.fd = s;
	p.events = POLLIN;
	check("nothing to read", poll(&p, 1, 0), 0);
	memset(&r, 0, sizeof(r));
	r.h.type = 1004;
	r.ref = ALL;
	check("one request", send(s, &r, sizeof(r), 0), sizeof(r));
	check("  wakes the reader", poll(&p, 1, 1000), 1);
	check("  its answer", recv(s, big, sizeof(big), 0), 16);

	memset(&all, 0, sizeof(all));
	all.h.type = 1002;
	all.provider = 4;
	ask(s, "add all sources", &all, sizeof(all), ENOTSUP);
	all.h.type = 1001;
	ask(s, "add a source", &all, sizeof(all), ENOTSUP);
	h.type = 1008;
	ask(s, "system counts", &h, sizeof(h), ENOTSUP);
	ask(s, "query all", &r, sizeof(r), 0);
	r.h.type = 1007;
	ask(s, "update all", &r, sizeof(r), 0);
	r.h.type = 1005;
	ask(s, "describe all", &r, sizeof(r), 0);
	r.h.type = 1003;
	ask(s, "remove all", &r, sizeof(r), ENOENT);
	r.h.type = 1004;
	r.ref = 5;
	ask(s, "query one", &r, sizeof(r), ENOENT);
	h.type = 1004;
	ask(s, "query, cut short", &h, sizeof(h), EINVAL);
	h.type = 77;
	ask(s, "no such request", &h, sizeof(h), EINVAL);
	memset(big, 0, sizeof(big));
	((struct hdr *)big)->type = 1001;
	ask(s, "the longest request", big, 24 + 2048, ENOTSUP);

	check("too long", send(s, big, sizeof(big), 0) < 0 ? errno : 0,
	    EMSGSIZE);
	check("too short", send(s, big, 8, 0) < 0 ? errno : 0, EINVAL);
	check("bad buffer", send(s, (void *)8, 16, 0) < 0 ? errno : 0, EFAULT);
	memset(&un, 0, sizeof(un));
	un.sun_len = sizeof(un);
	un.sun_family = AF_UNIX;
	strlcpy(un.sun_path, "/nowhere", sizeof(un.sun_path));
	check("send to an address", sendto(s, &h, sizeof(h), 0,
	    (struct sockaddr *)&un, sizeof(un)) < 0 ? errno : 0, EISCONN);

	/* answers nobody reads: refused once the buffer is full */
	r.ref = ALL;
	r.h.length = sizeof(r);
	for (n = 0; n < 100000 && send(s, &r, sizeof(r), 0) > 0; n++)
		;
	check("full", n < 100000 ? errno : 0, ENOBUFS);
	for (j = 0; recv(s, big, sizeof(big), 0) == 16; j++)
		;
	check("  all of them arrive", j == n && n > 10, 1);
	ask(s, "  and it works again", &r, sizeof(r), 0);

	for (j = 0; j < 4; j++)
		pthread_create(&t[j], NULL, sender, &s);
	for (j = 0; j < 4; j++)
		pthread_join(t[j], NULL);
	check("four threads", 1, 1);

	/* closed with answers waiting, and by another thread in use */
	for (j = 0; j < 300; j++) {
		if ((u = open_stats()) < 0)
			break;
		send(u, &r, sizeof(r), 0);
		send(u, &r, sizeof(r), 0);
		close(u);
	}
	check("closed unread", j, 300);
	for (j = 0; j < 50; j++) {
		if ((u = open_stats()) < 0)
			break;
		pthread_create(&t[0], NULL, sender, &u);
		usleep(200);
		shutdown(u, SHUT_RDWR);
		pthread_join(t[0], NULL);
		close(u);
	}
	check("shut down in use", j, 50);

	close(s);
	check("other sockets send", socketpair(AF_UNIX, SOCK_DGRAM, 0,
	    (int *)big), 0);
	check("  16 bytes", send(((int *)big)[0], &h, sizeof(h), 0), 16);
	check("  not a control", info(((int *)big)[0], NAME, &i) != 0, 1);
	printf("%s\n", fails == 0 ? "PASS" : "FAIL");
	return (fails != 0);
}
