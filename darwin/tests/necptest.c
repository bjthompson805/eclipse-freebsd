/*
 * necptest: darwin.ko's NECP clients (darwin_necp.c), through the system
 * calls Network.framework makes: necp_open (501), necp_client_action
 * (502: add, copy result, updated result, parameters, interface details,
 * remove) and necp_match_policy (460).  Results come from the routing
 * table: a public address goes out the default route's interface with
 * SATISFIED and HAS_IPV4 and the gateway, 127.0.0.1 out lo0 as local and
 * direct, and a client bound to lo0 that requires a wired interface isn't
 * satisfied.  The fd is readable (poll, kqueue) while a result is unread.
 * Needs an IPv4 default route.  Build: semtest.sh necptest.
 */
#include <sys/types.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int syscall(int, ...);

#define	SYS_necp_match_policy	460
#define	SYS_necp_open		501
#define	SYS_necp_client_action	502

#define	ADD			1
#define	REMOVE			2
#define	COPY_PARAMETERS		3
#define	COPY_RESULT		4
#define	COPY_INTERFACE		9
#define	COPY_UPDATED_RESULT	16

#define	P_BOUND_INTERFACE	9
#define	P_REQUIRE_IF_TYPE	111
#define	P_REMOTE_ENDPOINT	201

#define	R_CLIENT_ID		1
#define	R_INTERFACE_INDEX	5
#define	R_FLAGS			7
#define	R_GATEWAY		212

#define	F_IS_LOCAL		0x0001
#define	F_IS_DIRECT		0x0002
#define	F_HAS_IPV4		0x0004
#define	F_SATISFIED		0x0020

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
action(int fd, uint32_t act, void *id, size_t idlen, void *buf, size_t len)
{

	return (syscall(SYS_necp_client_action, fd, act, id, idlen, buf, len));
}

/* One TLV: type, 32-bit length, value. */
static size_t
tlv(uint8_t *p, uint8_t type, uint32_t len, const void *v)
{

	p[0] = type;
	memcpy(p + 1, &len, 4);
	memcpy(p + 5, v, len);
	return (5 + len);
}

static size_t
remote(uint8_t *p, const char *addr, int port)
{
	struct sockaddr_in6 ep;		/* necp_client_endpoint's union */
	struct sockaddr_in *sin = (struct sockaddr_in *)&ep;

	memset(&ep, 0, sizeof(ep));
	sin->sin_len = sizeof(*sin);
	sin->sin_family = AF_INET;
	sin->sin_port = htons(port);
	inet_pton(AF_INET, addr, &sin->sin_addr);
	return (tlv(p, P_REMOTE_ENDPOINT, sizeof(ep), &ep));
}

/* The value of the first TLV of a type in a result, or NULL. */
static const uint8_t *
find(const uint8_t *r, int len, uint8_t type, uint32_t *vlen)
{
	uint32_t l;
	int off = 0;

	while (off + 5 <= len) {
		memcpy(&l, r + off + 1, 4);
		if (r[off] == type) {
			*vlen = l;
			return (r + off + 5);
		}
		off += 5 + l;
	}
	return (NULL);
}

static uint32_t
u32(const uint8_t *r, int len, uint8_t type)
{
	const uint8_t *v;
	uint32_t vl, x = 0;

	if ((v = find(r, len, type, &vl)) != NULL && vl == 4)
		memcpy(&x, v, 4);
	return (x);
}

static int
readable(int fd)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };

	return (poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN));
}

int
main(void)
{
	uint8_t params[256], params2[256], res[1024], id[16], id2[16];
	uint8_t zero[16] = { 0 };
	struct kevent kev;
	struct timespec ts0 = { 0, 0 };
	char name[IFNAMSIZ], buf[160];
	const uint8_t *v;
	uint32_t vl, flags, ifindex, lo, wired = 2;
	size_t plen, p2len;
	int fd, kq, n;

	setvbuf(stdout, NULL, _IONBF, 0);
	errno = 0;
	expect(syscall(SYS_necp_open, 0x01) == -1 && errno == EACCES,
	    "an observer fd: EACCES");
	fd = syscall(SYS_necp_open, 0);
	expect(fd >= 0, "necp_open gives an fd");
	expect(!readable(fd), "no clients: not readable");

	plen = remote(params, "1.1.1.1", 443);
	memset(id, 0, sizeof(id));
	expect(action(fd, ADD, id, 16, params, plen) == 0 &&
	    memcmp(id, zero, 16) != 0 && (id[9] & 1) == 0,
	    "add a client for 1.1.1.1:443: an ID (not a flow's)");
	expect(readable(fd), "its result unread: readable");

	n = action(fd, COPY_UPDATED_RESULT, zero, 16, res, sizeof(res));
	flags = u32(res, n, R_FLAGS);
	ifindex = u32(res, n, R_INTERFACE_INDEX);
	v = find(res, n, R_CLIENT_ID, &vl);
	snprintf(buf, sizeof(buf), "the updated result (any client): flags "
	    "%#x, interface %u", flags, ifindex);
	expect(n > 0 && (flags & (F_SATISFIED | F_HAS_IPV4)) ==
	    (F_SATISFIED | F_HAS_IPV4) && (flags & F_IS_LOCAL) == 0 &&
	    ifindex != 0 && v != NULL && vl == 16 && memcmp(v, id, 16) == 0,
	    buf);
	v = find(res, n, R_GATEWAY, &vl);
	expect(v != NULL && vl >= 16 && v[1] == AF_INET,
	    "and the IPv4 gateway");
	expect(!readable(fd) &&
	    action(fd, COPY_UPDATED_RESULT, zero, 16, res, sizeof(res)) == 0,
	    "read: not readable, no update");
	expect(action(fd, COPY_RESULT, id, 16, res, sizeof(res)) == n,
	    "COPY_RESULT by ID: the same length");
	expect(action(fd, COPY_RESULT, id, 16, res, 8) == -1 &&
	    errno == EINVAL, "into too small a buffer: EINVAL");
	memset(params2, 0, sizeof(params2));
	expect(action(fd, COPY_PARAMETERS, id, 16, params2, sizeof(params2)) ==
	    (int)plen && memcmp(params, params2, plen) == 0,
	    "COPY_PARAMETERS: the parameters given");

	{
		struct {
			char name[24];
			uint32_t index, generation, functional_type,
			    delegate_index, flags, mtu;
			uint8_t sig4[21], sig6[21];
			uint32_t netmask, broadcast, tso4, tso6, hwcsum;
			uint8_t radio_type, radio_channel, l4s;
		} d;

		memset(&d, 0, sizeof(d));
		n = action(fd, COPY_INTERFACE, &ifindex, 4, &d, sizeof(d));
		snprintf(buf, sizeof(buf), "COPY_INTERFACE %u: %s, type %u, "
		    "flags %#x, mtu %u", ifindex, d.name, d.functional_type,
		    d.flags, d.mtu);
		/* xnu returns 0, not the size */
		expect(n == 0 && sizeof(d) == 116 &&
		    if_indextoname(ifindex, name) != NULL &&
		    strcmp(name, d.name) == 0 && d.functional_type == 2 &&
		    (d.flags & 0x1000) && d.mtu > 0, buf);
	}

	kq = kqueue();
	EV_SET(&kev, fd, EVFILT_READ, EV_ADD, 0, 0, NULL);
	expect(kevent(kq, &kev, 1, NULL, 0, NULL) == 0 &&
	    kevent(kq, NULL, 0, &kev, 1, &ts0) == 0,
	    "kqueue EVFILT_READ on the fd: nothing yet");

	p2len = remote(params2, "127.0.0.1", 80);
	expect(action(fd, ADD, id2, 16, params2, p2len) == 0 &&
	    kevent(kq, NULL, 0, &kev, 1, &ts0) == 1 &&
	    (int)kev.ident == fd, "a second client: the kqueue fires");
	n = action(fd, COPY_RESULT, id2, 16, res, sizeof(res));
	flags = u32(res, n, R_FLAGS);
	lo = u32(res, n, R_INTERFACE_INDEX);
	snprintf(buf, sizeof(buf), "127.0.0.1: lo0, local and direct (flags "
	    "%#x, interface %u)", flags, lo);
	expect(n > 0 && (flags & (F_SATISFIED | F_IS_LOCAL | F_IS_DIRECT)) ==
	    (F_SATISFIED | F_IS_LOCAL | F_IS_DIRECT) &&
	    if_indextoname(lo, name) != NULL && strcmp(name, "lo0") == 0, buf);
	expect(kevent(kq, NULL, 0, &kev, 1, &ts0) == 0,
	    "read: the kqueue is quiet");

	p2len = tlv(params2, P_BOUND_INTERFACE, 4, "lo0");
	p2len += tlv(params2 + p2len, P_REQUIRE_IF_TYPE, 1, &wired);
	expect(action(fd, ADD, id2, 16, params2, p2len) == 0 &&
	    (n = action(fd, COPY_RESULT, id2, 16, res, sizeof(res))) > 0 &&
	    (u32(res, n, R_FLAGS) & F_SATISFIED) == 0 &&
	    u32(res, n, R_INTERFACE_INDEX) == 0,
	    "bound to lo0, wired required: not satisfied");

	{
		/* struct necp_client_add_flow: agent, registration, flags, n */
		uint8_t req[36], fid[16];
		int rlen;

		memset(req, 0, sizeof(req));
		rlen = action(fd, COPY_RESULT, id, 16, res, sizeof(res));
		expect(action(fd, 17, id, 16, req, sizeof(req)) == 0 &&
		    memcmp(req + 16, zero, 16) != 0 && (req[16 + 9] & 1) != 0,
		    "ADD_FLOW: a registration ID (a flow's)");
		memcpy(fid, req + 16, 16);
		expect(action(fd, COPY_RESULT, fid, 16, res, sizeof(res)) ==
		    rlen, "the flow's ID copies its client's result");
		req[32] = 0x04;		/* a browse agent: none here */
		expect(action(fd, 17, id, 16, req, sizeof(req)) == -1 &&
		    errno == ENOENT, "ADD_FLOW with an agent: ENOENT");
		expect(action(fd, REMOVE, fid, 16, NULL, 0) == -1 &&
		    errno == ENOENT, "REMOVE of a flow's ID: ENOENT");
		expect(action(fd, 18, fid, 16, NULL, 0) == 0 &&
		    action(fd, 18, fid, 16, NULL, 0) == -1 && errno == ENOENT,
		    "REMOVE_FLOW, then it is gone");
	}
	{
		/* a socket tied to a flow, assigned when it connects */
		uint8_t req[36], fid[16], bogus[16];
		struct sockaddr_in l, me;
		socklen_t sl = sizeof(l);
		const uint8_t *fl, *fv, *ep;
		uint32_t fvl, ffl;
		int ls, s, n2, flen;

		ls = socket(AF_INET, SOCK_STREAM, 0);
		memset(&l, 0, sizeof(l));
		l.sin_len = sizeof(l);
		l.sin_family = AF_INET;
		l.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		bind(ls, (struct sockaddr *)&l, sizeof(l));
		listen(ls, 2);
		getsockname(ls, (struct sockaddr *)&l, &sl);
		memset(req, 0, sizeof(req));
		action(fd, 17, id, 16, req, sizeof(req));
		memcpy(fid, req + 16, 16);
		(void)action(fd, COPY_UPDATED_RESULT, zero, 16, res,
		    sizeof(res));	/* read what ADD_FLOW left unread */
		s = socket(AF_INET, SOCK_STREAM, 0);
		memset(bogus, 0x5a, sizeof(bogus));
		expect(setsockopt(s, SOL_SOCKET, 0x1111, bogus, 16) == -1 &&
		    errno == ENOENT, "SO_NECP_CLIENTUUID of no flow: ENOENT");
		expect(setsockopt(s, SOL_SOCKET, 0x1111, fid, 16) == 0 &&
		    !readable(fd), "SO_NECP_CLIENTUUID ties a socket to the flow");
		expect(connect(s, (struct sockaddr *)&l, sizeof(l)) == 0 &&
		    readable(fd), "it connects: the fd is readable (assigned)");
		n2 = action(fd, COPY_UPDATED_RESULT, fid, 16, res, sizeof(res));
		fl = find(res, n2, 11, &fvl);	/* NECP_CLIENT_RESULT_FLOW */
		flen = (int)fvl;
		ffl = 0;
		if (fl != NULL && (fv = find(fl, flen, 7, &vl)) != NULL &&
		    vl == 4)
			memcpy(&ffl, fv, 4);
		sl = sizeof(me);
		getsockname(s, (struct sockaddr *)&me, &sl);
		snprintf(buf, sizeof(buf), "the flow's result: FLOW TLV, flow "
		    "ID, flags %#x (assigned, viable), endpoints", ffl);
		expect(fl != NULL &&
		    (fv = find(fl, flen, 16, &vl)) != NULL && vl == 16 &&
		    memcmp(fv, fid, 16) == 0 && (ffl & 0xc0) == 0xc0 &&
		    (ep = find(fl, flen, 200, &vl)) != NULL && ep[1] == AF_INET &&
		    memcmp(ep + 2, &me.sin_port, 2) == 0 &&
		    (ep = find(fl, flen, 201, &vl)) != NULL &&
		    memcmp(ep + 2, &l.sin_port, 2) == 0 && !readable(fd), buf);
		close(s);
		close(ls);
		action(fd, 18, fid, 16, NULL, 0);
	}
	expect(action(fd, REMOVE, id, 16, NULL, 0) == 0 &&
	    action(fd, REMOVE, id, 16, NULL, 0) == -1 && errno == ENOENT &&
	    action(fd, COPY_RESULT, id, 16, res, sizeof(res)) == -1 &&
	    errno == ENOENT, "remove; then it is gone (ENOENT)");
	expect(action(fd, 99, id2, 16, res, sizeof(res)) == -1 && errno != 0,
	    "an action not here: an error");

	{
		uint8_t agg[1024];

		memset(agg, 0xff, sizeof(agg));
		expect(syscall(SYS_necp_match_policy, params, plen, agg) == 0 &&
		    *(uint32_t *)agg == 0 &&
		    *(uint32_t *)(agg + 16) == ifindex,
		    "necp_match_policy: no policy, the routed interface");
	}
	close(kq);
	close(fd);
	printf("necptest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
