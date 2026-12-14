/*
 * Darwin sockets under darwin.ko (darwin_socket.c): AF_UNIX stream and
 * datagram, SCM_RIGHTS (control messages repacked both ways), TCP over
 * 127.0.0.1 and ::1 (AF_INET6 is 30 here), UDP control messages
 * (IP_RECVTTL, IPV6_PKTINFO), options whose number or unit differs
 * (SO_NOSIGPIPE, TCP_KEEPALIVE, IPV6_TCLASS, SO_LINGER in ticks, SO_RCVTIMEO
 * timeval, SO_ERROR), MSG_PEEK/MSG_DONTWAIT, kernel event sockets, and
 * refusals.
 * Build: semtest.sh socktest.  Run: socktest <scratch dir>
 */
#define	__APPLE_USE_RFC_3542	/* SDK netinet6/in6.h: the RFC 3542 numbers */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/kern_event.h>
#include <sys/socket.h>
#include <sys/sys_domain.h>
#include <sys/time.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

static int fails, checks;

#define CHECK(cond, ...) do {						\
	checks++;							\
	if (cond)							\
		printf("ok   ");					\
	else {								\
		printf("FAIL ");					\
		fails++;						\
	}								\
	printf(__VA_ARGS__);						\
	printf("\n");							\
	fflush(stdout);							\
} while (0)

static volatile sig_atomic_t got_pipe;

static void
on_pipe(int sig)
{
	(void)sig;
	got_pipe++;
}

static void
tcp_pair(int family, int *cs, int *ss, int *ls)
{
	struct sockaddr_storage sa;
	socklen_t len;
	int one = 1;

	memset(&sa, 0, sizeof(sa));
	if (family == AF_INET) {
		struct sockaddr_in *s4 = (struct sockaddr_in *)&sa;
		s4->sin_len = sizeof(*s4);
		s4->sin_family = AF_INET;
		s4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		len = sizeof(*s4);
	} else {
		struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&sa;
		s6->sin6_len = sizeof(*s6);
		s6->sin6_family = AF_INET6;
		s6->sin6_addr = in6addr_loopback;
		len = sizeof(*s6);
	}
	*ls = socket(family, SOCK_STREAM, 0);
	setsockopt(*ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	CHECK(bind(*ls, (struct sockaddr *)&sa, len) == 0 &&
	    listen(*ls, 4) == 0, "%s: bind + listen (errno %d)",
	    family == AF_INET ? "tcp4" : "tcp6", errno);
	len = sizeof(sa);
	CHECK(getsockname(*ls, (struct sockaddr *)&sa, &len) == 0 &&
	    sa.ss_family == family, "getsockname family %d (want %d), len %u",
	    sa.ss_family, family, len);
	*cs = socket(family, SOCK_STREAM, 0);
	CHECK(connect(*cs, (struct sockaddr *)&sa, len) == 0,
	    "connect (errno %d)", errno);
	len = sizeof(sa);
	memset(&sa, 0, sizeof(sa));
	*ss = accept(*ls, (struct sockaddr *)&sa, &len);
	CHECK(*ss >= 0 && sa.ss_family == family,
	    "accept: peer family %d len %u", sa.ss_family, len);
}

int
main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	struct sockaddr_un sun, from;
	struct sockaddr_in6 s6;
	struct sockaddr_in s4;
	struct msghdr msg;
	struct cmsghdr *cm;
	struct iovec iov;
	struct timeval tv, t0, t1;
	struct linger l;
	union {
		struct cmsghdr hdr;
		char buf[256];
	} cbuf;
	socklen_t len;
	char buf[256];
	int sv[2], p[2], fd, rfd, a, b, c, v, n, found;

	signal(SIGPIPE, on_pipe);

	/* AF_UNIX stream pair, SCM_RIGHTS */
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
	CHECK(write(sv[0], "ping", 4) == 4 && read(sv[1], buf, 4) == 4 &&
	    memcmp(buf, "ping", 4) == 0, "stream write/read");
	pipe(p);
	memset(&msg, 0, sizeof(msg));
	memset(&cbuf, 0, sizeof(cbuf));
	iov.iov_base = "F";
	iov.iov_len = 1;
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cbuf.buf;
	msg.msg_controllen = CMSG_SPACE(sizeof(int));
	cm = CMSG_FIRSTHDR(&msg);
	cm->cmsg_len = CMSG_LEN(sizeof(int));
	cm->cmsg_level = SOL_SOCKET;
	cm->cmsg_type = SCM_RIGHTS;
	memcpy(CMSG_DATA(cm), &p[1], sizeof(int));
	CHECK(sendmsg(sv[0], &msg, 0) == 1, "sendmsg SCM_RIGHTS (errno %d)",
	    errno);
	memset(&msg, 0, sizeof(msg));
	memset(&cbuf, 0, sizeof(cbuf));
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cbuf.buf;
	msg.msg_controllen = sizeof(cbuf.buf);
	n = recvmsg(sv[1], &msg, 0);
	cm = CMSG_FIRSTHDR(&msg);
	rfd = -1;
	if (cm != NULL && cm->cmsg_level == SOL_SOCKET &&
	    cm->cmsg_type == SCM_RIGHTS && cm->cmsg_len == CMSG_LEN(sizeof(int)))
		memcpy(&rfd, CMSG_DATA(cm), sizeof(int));
	CHECK(n == 1 && rfd >= 0 && msg.msg_controllen ==
	    CMSG_SPACE(sizeof(int)), "recvmsg SCM_RIGHTS: fd %d, controllen %u",
	    rfd, msg.msg_controllen);
	CHECK(rfd >= 0 && write(rfd, "via", 3) == 3 &&
	    read(p[0], buf, 3) == 3 && memcmp(buf, "via", 3) == 0,
	    "received descriptor works");
	close(rfd);

	/* MSG_PEEK, MSG_DONTWAIT */
	write(sv[0], "abc", 3);
	CHECK(recv(sv[1], buf, 3, MSG_PEEK) == 3 && recv(sv[1], buf, 3, 0) == 3,
	    "MSG_PEEK then read");
	n = recv(sv[1], buf, 3, MSG_DONTWAIT);
	CHECK(n == -1 && errno == EAGAIN, "MSG_DONTWAIT -> EAGAIN (%d)", errno);

	/* SO_EXECPATH (0x1085): launchd's, privileged; checked, not kept */
	errno = 0;
	n = setsockopt(sv[0], SOL_SOCKET, 0x1085, "/usr/libexec/x", 15);
	CHECK(geteuid() == 0 ? n == 0 : n == -1 && errno == EPERM,
	    "SO_EXECPATH: root only (%d)", errno);

	/* SO_RANDOMPORT (0x1082): FreeBSD randomizes ports already */
	v = 1;
	errno = 0;
	CHECK(setsockopt(sv[0], SOL_SOCKET, 0x1082, &v, sizeof(v)) == 0,
	    "SO_RANDOMPORT accepted (%d)", errno);

	/* a kernel event socket: opens, takes its filter, delivers nothing */
	{
		struct kev_request req = { KEV_VENDOR_APPLE,
		    KEV_NETWORK_CLASS, KEV_ANY_SUBCLASS };
		u_int32_t id = 7;
		int ks, nb = 1;

		ks = socket(PF_SYSTEM, SOCK_RAW, SYSPROTO_EVENT);
		CHECK(ks >= 0, "PF_SYSTEM event socket (%d)", errno);
		CHECK(ioctl(ks, SIOCSKEVFILT, &req) == 0 &&
		    ioctl(ks, SIOCGKEVID, &id) == 0 && id == 0,
		    "event socket: SIOCSKEVFILT, SIOCGKEVID (%d)", errno);
		n = ioctl(ks, FIONBIO, &nb);
		n = n == 0 ? recv(ks, buf, sizeof(buf), 0) : 0;
		CHECK(n == -1 && errno == EAGAIN, "event socket: no events (%d)",
		    errno);
		close(ks);
		errno = 0;
		CHECK(ioctl(sv[0], SIOCSKEVFILT, &req) == -1 && errno == ENOTTY,
		    "SIOCSKEVFILT on another socket refused (%d)", errno);
		errno = 0;
		ks = socket(PF_SYSTEM, SOCK_DGRAM, SYSPROTO_CONTROL);
		CHECK(ks == -1, "PF_SYSTEM control socket refused (%d)", errno);
	}

	/* SO_NOSIGPIPE (0x1022 on Darwin) */
	v = 1;
	CHECK(setsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &v, sizeof(v)) == 0,
	    "SO_NOSIGPIPE set");
	v = 0;
	len = sizeof(v);
	CHECK(getsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &v, &len) == 0 &&
	    v == 1, "SO_NOSIGPIPE reads back %d (xnu: 1)", v);
	close(sv[1]);
	n = write(sv[0], "x", 1);
	CHECK(n == -1 && errno == EPIPE && got_pipe == 0,
	    "write to closed peer: EPIPE, no SIGPIPE");
	close(sv[0]);

	/* AF_UNIX datagram with a path */
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	snprintf(sun.sun_path, sizeof(sun.sun_path), "%s/socktest.sock", dir);
	unlink(sun.sun_path);
	a = socket(AF_UNIX, SOCK_DGRAM, 0);
	CHECK(bind(a, (struct sockaddr *)&sun, SUN_LEN(&sun)) == 0,
	    "bind AF_UNIX %s (errno %d)", sun.sun_path, errno);
	b = socket(AF_UNIX, SOCK_DGRAM, 0);
	CHECK(sendto(b, "dgram", 5, 0, (struct sockaddr *)&sun,
	    SUN_LEN(&sun)) == 5, "sendto AF_UNIX");
	len = sizeof(from);
	memset(&from, 0, sizeof(from));
	n = recvfrom(a, buf, sizeof(buf), 0, (struct sockaddr *)&from, &len);
	CHECK(n == 5 && from.sun_family == AF_UNIX, "recvfrom: %d bytes, "
	    "family %d, len %u", n, from.sun_family, len);
	close(a);
	close(b);
	unlink(sun.sun_path);

	/* TCP over IPv4 */
	tcp_pair(AF_INET, &a, &b, &c);
	v = 1;
	CHECK(setsockopt(a, IPPROTO_TCP, TCP_NODELAY, &v, sizeof(v)) == 0,
	    "TCP_NODELAY");
	v = 42;
	CHECK(setsockopt(a, IPPROTO_TCP, TCP_KEEPALIVE, &v, sizeof(v)) == 0,
	    "TCP_KEEPALIVE (0x10) set");
	v = 0;
	len = sizeof(v);
	CHECK(getsockopt(a, IPPROTO_TCP, TCP_KEEPALIVE, &v, &len) == 0 &&
	    v == 42, "TCP_KEEPALIVE reads back %d", v);
	CHECK(send(a, "hello", 5, 0) == 5 && recv(b, buf, 5, MSG_WAITALL) == 5 &&
	    memcmp(buf, "hello", 5) == 0, "tcp send/recv");
	len = sizeof(s4);
	CHECK(getpeername(b, (struct sockaddr *)&s4, &len) == 0 &&
	    s4.sin_family == AF_INET &&
	    s4.sin_addr.s_addr == htonl(INADDR_LOOPBACK), "getpeername");
	l.l_onoff = 1;
	l.l_linger = 200;	/* ticks: 2 s */
	CHECK(setsockopt(a, SOL_SOCKET, SO_LINGER, &l, sizeof(l)) == 0,
	    "SO_LINGER set 200 ticks");
	memset(&l, 0, sizeof(l));
	len = sizeof(l);
	CHECK(getsockopt(a, SOL_SOCKET, SO_LINGER, &l, &len) == 0 &&
	    l.l_onoff != 0 && l.l_linger == 200, "SO_LINGER reads %d ticks",
	    l.l_linger);
	tv.tv_sec = 0;
	tv.tv_usec = 100000;
	CHECK(setsockopt(b, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0,
	    "SO_RCVTIMEO 100 ms");
	gettimeofday(&t0, NULL);
	n = recv(b, buf, 1, 0);
	gettimeofday(&t1, NULL);
	v = (int)((t1.tv_sec - t0.tv_sec) * 1000 +
	    (t1.tv_usec - t0.tv_usec) / 1000);
	CHECK(n == -1 && errno == EAGAIN && v >= 80 && v < 1000,
	    "recv timed out after %d ms (errno %d)", v, errno);
	close(a);
	close(b);
	close(c);

	/* SO_ERROR after a refused non-blocking connect */
	a = socket(AF_INET, SOCK_STREAM, 0);
	memset(&s4, 0, sizeof(s4));
	s4.sin_len = sizeof(s4);
	s4.sin_family = AF_INET;
	s4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	s4.sin_port = htons(1);
	fcntl(a, F_SETFL, O_NONBLOCK);
	n = connect(a, (struct sockaddr *)&s4, sizeof(s4));
	usleep(50000);
	v = 0;
	len = sizeof(v);
	getsockopt(a, SOL_SOCKET, SO_ERROR, &v, &len);
	CHECK((n == -1 && errno == ECONNREFUSED) || v == ECONNREFUSED,
	    "refused connect: SO_ERROR %d (ECONNREFUSED %d)", v, ECONNREFUSED);
	close(a);

	/* connectx (447), as Network.framework connects */
	{
		sa_endpoints_t ep;
		struct sockaddr_in any;
		struct iovec dv = { "hello", 5 };
		size_t sent = 99;
		sae_connid_t cid = 0;

		c = socket(AF_INET, SOCK_STREAM, 0);
		memset(&s4, 0, sizeof(s4));
		s4.sin_len = sizeof(s4);
		s4.sin_family = AF_INET;
		s4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		len = sizeof(s4);
		bind(c, (struct sockaddr *)&s4, len);
		listen(c, 4);
		getsockname(c, (struct sockaddr *)&s4, &len);
		memset(&any, 0, sizeof(any));
		any.sin_len = sizeof(any);
		any.sin_family = AF_INET;
		memset(&ep, 0, sizeof(ep));
		ep.sae_srcaddr = (struct sockaddr *)&any;
		ep.sae_srcaddrlen = sizeof(any);
		ep.sae_dstaddr = (struct sockaddr *)&s4;
		ep.sae_dstaddrlen = sizeof(s4);
		a = socket(AF_INET, SOCK_STREAM, 0);
		n = connectx(a, &ep, 0, 0, &dv, 1, &sent, &cid);
		b = accept(c, NULL, NULL);
		memset(buf, 0, sizeof(buf));
		CHECK(n == 0 && sent == 5 && cid == 1 && b >= 0 &&
		    recv(b, buf, 5, MSG_WAITALL) == 5 &&
		    memcmp(buf, "hello", 5) == 0,
		    "connectx with data: connected, 5 bytes sent, connid 1 "
		    "(%d, errno %d, sent %zu, cid %u)", n, errno, sent, cid);
		close(a);
		close(b);
		a = socket(AF_INET, SOCK_STREAM, 0);
		errno = 0;
		CHECK(connectx(a, &ep, 7, 0, NULL, 0, NULL, NULL) == -1 &&
		    errno == EINVAL, "connectx with an association: EINVAL (%d)",
		    errno);
		fcntl(a, F_SETFL, O_NONBLOCK);
		sent = 99;
		n = connectx(a, &ep, 0, 0, &dv, 1, &sent, NULL);
		CHECK((n == 0 && sent == 5) || (n == -1 &&
		    errno == EINPROGRESS && sent == 0),
		    "nonblocking connectx: done, or EINPROGRESS with nothing "
		    "sent (%d, errno %d, sent %zu)", n, errno, sent);
		close(a);
		close(c);
	}

	/*
	 * EVFILT_SOCK (-13), as Network.framework watches its sockets:
	 * NOTE_CONNECTED once when a connect completes, NOTE_READCLOSED when
	 * the peer closes.
	 */
	{
		struct kevent ke, ev;
		struct timespec ts1 = { 1, 0 }, ts0 = { 0, 100000000 };
		int kq, ls, cs, ss;
		const int sockf = -13;
		const unsigned conn = 0x800, rclosed = 0x2, all = 0x180f;

		ls = socket(AF_INET, SOCK_STREAM, 0);
		memset(&s4, 0, sizeof(s4));
		s4.sin_len = sizeof(s4);
		s4.sin_family = AF_INET;
		s4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		len = sizeof(s4);
		bind(ls, (struct sockaddr *)&s4, len);
		listen(ls, 2);
		getsockname(ls, (struct sockaddr *)&s4, &len);
		cs = socket(AF_INET, SOCK_STREAM, 0);
		fcntl(cs, F_SETFL, O_NONBLOCK);
		kq = kqueue();
		EV_SET(&ke, cs, sockf, EV_ADD | EV_CLEAR, all, 0, NULL);
		errno = 0;
		n = kevent(kq, &ke, 1, NULL, 0, NULL);
		CHECK(n == 0, "EVFILT_SOCK registers on a socket (%d)", errno);
		connect(cs, (struct sockaddr *)&s4, sizeof(s4));
		ss = accept(ls, NULL, NULL);
		memset(&ev, 0, sizeof(ev));
		n = kevent(kq, NULL, 0, &ev, 1, &ts1);
		CHECK(n == 1 && ev.filter == sockf && (ev.fflags & conn) &&
		    (ev.data & 1), "EVFILT_SOCK: NOTE_CONNECTED on connect "
		    "(%d, fflags %#x, data %ld)", n, ev.fflags, (long)ev.data);
		n = kevent(kq, NULL, 0, &ev, 1, &ts0);
		CHECK(n == 0, "and once only (%d, fflags %#x)", n, ev.fflags);
		close(ss);
		n = kevent(kq, NULL, 0, &ev, 1, &ts1);
		/* still connected: xnu reports that state along with it */
		CHECK(n == 1 && (ev.fflags & rclosed),
		    "the peer closes: NOTE_READCLOSED (%d, fflags %#x)", n,
		    ev.fflags);
		close(kq);
		close(cs);
		close(ls);
	}

	/* TCP over IPv6 */
	tcp_pair(AF_INET6, &a, &b, &c);
	CHECK(send(b, "six", 3, 0) == 3 && recv(a, buf, 3, MSG_WAITALL) == 3,
	    "tcp6 send/recv");
	close(a);
	close(b);
	close(c);

	/* UDP over IPv4 with IP_RECVTTL */
	a = socket(AF_INET, SOCK_DGRAM, 0);
	b = socket(AF_INET, SOCK_DGRAM, 0);
	memset(&s4, 0, sizeof(s4));
	s4.sin_len = sizeof(s4);
	s4.sin_family = AF_INET;
	s4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	bind(a, (struct sockaddr *)&s4, sizeof(s4));
	len = sizeof(s4);
	getsockname(a, (struct sockaddr *)&s4, &len);
	v = 1;
	CHECK(setsockopt(a, IPPROTO_IP, IP_RECVTTL, &v, sizeof(v)) == 0,
	    "IP_RECVTTL (0x18)");
	sendto(b, "u4", 2, 0, (struct sockaddr *)&s4, sizeof(s4));
	memset(&msg, 0, sizeof(msg));
	memset(&cbuf, 0, sizeof(cbuf));
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cbuf.buf;
	msg.msg_controllen = sizeof(cbuf.buf);
	msg.msg_name = &from;
	msg.msg_namelen = sizeof(from);
	n = recvmsg(a, &msg, 0);
	found = 0;
	for (cm = CMSG_FIRSTHDR(&msg); cm != NULL; cm = CMSG_NXTHDR(&msg, cm))
		if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_RECVTTL)
			found = *(unsigned char *)CMSG_DATA(cm);
	CHECK(n == 2 && found > 0, "recvmsg IP_RECVTTL: ttl %d", found);
	CHECK(((struct sockaddr_in *)&from)->sin_family == AF_INET,
	    "recvmsg source family");
	close(a);
	close(b);

	/* UDP over IPv6 with IPV6_RECVPKTINFO, IPV6_TCLASS */
	a = socket(AF_INET6, SOCK_DGRAM, 0);
	b = socket(AF_INET6, SOCK_DGRAM, 0);
	memset(&s6, 0, sizeof(s6));
	s6.sin6_len = sizeof(s6);
	s6.sin6_family = AF_INET6;
	s6.sin6_addr = in6addr_loopback;
	CHECK(bind(a, (struct sockaddr *)&s6, sizeof(s6)) == 0, "bind ::1");
	len = sizeof(s6);
	getsockname(a, (struct sockaddr *)&s6, &len);
	v = 1;
	CHECK(setsockopt(a, IPPROTO_IPV6, IPV6_RECVPKTINFO, &v, sizeof(v)) == 0,
	    "IPV6_RECVPKTINFO (61)");
	v = 0x28;
	CHECK(setsockopt(b, IPPROTO_IPV6, IPV6_TCLASS, &v, sizeof(v)) == 0,
	    "IPV6_TCLASS (36) set");
	v = 0;
	len = sizeof(v);
	CHECK(getsockopt(b, IPPROTO_IPV6, IPV6_TCLASS, &v, &len) == 0 &&
	    v == 0x28, "IPV6_TCLASS reads %#x", v);
	sendto(b, "u6", 2, 0, (struct sockaddr *)&s6, sizeof(s6));
	memset(&msg, 0, sizeof(msg));
	memset(&cbuf, 0, sizeof(cbuf));
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cbuf.buf;
	msg.msg_controllen = sizeof(cbuf.buf);
	n = recvmsg(a, &msg, 0);
	found = 0;
	for (cm = CMSG_FIRSTHDR(&msg); cm != NULL; cm = CMSG_NXTHDR(&msg, cm))
		if (cm->cmsg_level == IPPROTO_IPV6 &&
		    cm->cmsg_type == IPV6_PKTINFO &&
		    cm->cmsg_len == CMSG_LEN(sizeof(struct in6_pktinfo)) &&
		    IN6_IS_ADDR_LOOPBACK(
		    &((struct in6_pktinfo *)CMSG_DATA(cm))->ipi6_addr))
			found = 1;
	CHECK(n == 2 && found, "recvmsg IPV6_PKTINFO for ::1");
	close(a);
	close(b);

	/* refusals */
	a = socket(AF_INET, SOCK_STREAM, 0);
	len = sizeof(v);
	n = getsockopt(a, SOL_SOCKET, SO_NREAD, &v, &len);
	CHECK(n == -1 && errno == ENOPROTOOPT, "SO_NREAD -> ENOPROTOOPT (%d)",
	    errno);
	close(a);
	n = socket(32 /* AF_SYSTEM */, SOCK_DGRAM, 2);
	CHECK(n == -1 && errno == EAFNOSUPPORT, "AF_SYSTEM -> EAFNOSUPPORT (%d)",
	    errno);

	printf("%d/%d checks passed\n", checks - fails, checks);
	return (fails != 0);
}
