/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Darwin sockets. Numbers and layouts were compared with
 * tools/wow/darwin/test/constprobe.sh (SDK and FreeBSD headers compiled,
 * tables read back), and the syscall prototypes with xnu's syscalls.master:
 *
 * - struct sockaddr, sockaddr_in, sockaddr_in6, sockaddr_un, msghdr,
 *   cmsghdr, linger, ip_mreq and ipv6_mreq have the same layout; SOCK_*,
 *   SHUT_*, SOL_SOCKET and the IPPROTO_* numbers are the same.
 * - AF_INET6 is 30 on Darwin, 28 on FreeBSD (28 is Darwin's AF_ISDN), so
 *   every address is copied through the kernel and its family translated.
 *   Only AF_UNSPEC, AF_UNIX, AF_INET and AF_INET6 are accepted, and
 *   AF_SYSTEM's kernel event sockets (below) and kernel control sockets
 *   (darwin_kctl.c) (my choice: others, routing sockets included, are
 *   refused and logged).
 * - Control messages: Darwin aligns them to 4 bytes (__DARWIN_ALIGN32,
 *   CMSG_LEN(0) 12), FreeBSD to 8 (CMSG_LEN(0) 16), so they are repacked
 *   both ways, as freebsd32 does for 32-bit processes, and their types
 *   translated.
 * - Socket options: many share a number, several moved (SO_NOSIGPIPE,
 *   TCP_KEEPALIVE/KEEPINTVL/KEEPCNT, IP_RECVTTL/RECVTOS/DONTFRAG,
 *   IPV6_TCLASS/RECVTCLASS/RECVPKTINFO/RTHDRDSTOPTS), and some Darwin
 *   numbers are different FreeBSD options. Only options in the tables
 *   below go through; others get ENOPROTOOPT and a log line.
 * - MSG_NOSIGNAL is 0x80000 on Darwin, 0x20000 on FreeBSD.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/capsicum.h>
#include <sys/domain.h>
#include <sys/event.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/proc.h>
#include <sys/protosw.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/syscallsubr.h>
#include <sys/uio.h>

#include <netinet/in.h>
#include <netinet/tcp.h>

#include <compat/darwin/darwin.h>

#define	D_AF_INET6		30
#define	D_MSG_NOSIGNAL		0x80000

/* Darwin's control-message alignment: __DARWIN_ALIGN32 */
#define	D_CMSG_ALIGN(n)		(((n) + 3) & ~(size_t)3)
#define	D_CMSG_HDRLEN		D_CMSG_ALIGN(sizeof(struct cmsghdr))	/* 12 */
#define	D_CMSG_SPACE(l)		(D_CMSG_HDRLEN + D_CMSG_ALIGN(l))

#define	D_SO_EXECPATH		0x1085	/* xnu sys/socket.h, private */
#define	D_SO_RANDOMPORT		0x1082	/* xnu sys/socket.h */
/* xnu sys/socket_private.h */
#define	D_SO_NECP_ATTRIBUTES	0x1109
#define	D_SO_NECP_CLIENTUUID	0x1111
#define	D_SO_NECP_LISTENUUID	0x1120
#define	D_SO_NOAPNFALLBK	0x20000
#define	D_SO_NOWAKEFROMSLEEP	0x10000
#define	D_SO_TRAFFIC_CLASS	0x1086
#define	D_SO_TC_BE		0
#define	D_SO_TC_CTL		900
#define	D_SO_TC_NET_SERVICE_OFFSET 10000
#define	D_NET_SERVICE_TYPE_RD	8	/* the last (xnu sys/socket.h) */
/* xnu sys/socket.h */
#define	D_SO_NREAD		0x1020

/* xnu uipc_socket.c: SO_LINGER is in ticks of hz (100, kern_time.c HZ). */
#define	D_HZ			100

union darwin_sabuf {
	struct sockaddr		sa;
	char			buf[SOCK_MAXADDRLEN];
};

static void	darwin_connect_necp(struct thread *td, int s,
		    const struct sockaddr *dst, int error);

/*
 * Once a kind of call (by a hash of what, a and b into the set: a rare
 * collision leaves one unlogged).  It was 20 a second, and
 * networkserviceproxy's retries filled the log.
 */
static void
darwin_sock_log(struct thread *td, const char *what, int a, int b)
{
	static darwin_seen_t seen;
	u_int h = ((u_int)what[0] * 31 + (u_int)what[1]) * 0x9e3779b1u ^
	    (u_int)a * 0x85ebca6bu ^ (u_int)b * 0xc2b2ae35u;

	if (darwin_debug || darwin_first_seen(seen, (h >> 7) % DARWIN_SEEN_MAX))
		darwin_log("darwin: pid %d (%s): %s %d/%#x not translated\n",
		    td->td_proc->p_pid, td->td_proc->p_comm, what, a, b);
}

/* ---- address families and addresses ---- */

static int
darwin_af_in(int af)
{

	switch (af) {
	case AF_UNSPEC:
	case AF_UNIX:
	case AF_INET:
		return (af);
	case D_AF_INET6:
		return (AF_INET6);
	default:
		return (-1);
	}
}

static int
darwin_af_out(int af)
{

	return (af == AF_INET6 ? D_AF_INET6 : af);
}

/* A Darwin address from user space, as FreeBSD's getsockaddr() checks it. */
static int
darwin_sockaddr_in(struct thread *td, const void *uaddr, socklen_t len,
    union darwin_sabuf *sab)
{
	int af, error;

	if (len > SOCK_MAXADDRLEN)
		return (ENAMETOOLONG);
	if (len < offsetof(struct sockaddr, sa_data))
		return (EINVAL);
	error = copyin(uaddr, sab->buf, len);
	if (error != 0)
		return (error);
	sab->sa.sa_len = len;
	if ((af = darwin_af_in(sab->sa.sa_family)) < 0) {
		darwin_sock_log(td, "address family", sab->sa.sa_family, 0);
		return (EAFNOSUPPORT);
	}
	sab->sa.sa_family = af;
	return (0);
}

/*
 * Copy an address out the way FreeBSD's accept/getsockname do: at most the
 * caller's length, which then gets the full one.
 */
static int
darwin_sockaddr_out(struct sockaddr *sa, void *uaddr, socklen_t *ulenp)
{
	socklen_t len;
	int error;

	if ((error = copyin(ulenp, &len, sizeof(len))) != 0)
		return (error);
	sa->sa_family = darwin_af_out(sa->sa_family);
	len = MIN(len, sa->sa_len);
	if ((error = copyout(sa, uaddr, len)) != 0)
		return (error);
	len = sa->sa_len;
	return (copyout(&len, ulenp, sizeof(len)));
}

/* ---- socket options ---- */

struct darwin_optmap {
	int	darwin;
	int	freebsd;
};

/* SOL_SOCKET: same number on both, except where noted */
static const struct darwin_optmap darwin_so_opts[] = {
	{ SO_DEBUG, SO_DEBUG }, { SO_ACCEPTCONN, SO_ACCEPTCONN },
	{ SO_REUSEADDR, SO_REUSEADDR }, { SO_KEEPALIVE, SO_KEEPALIVE },
	{ SO_DONTROUTE, SO_DONTROUTE }, { SO_BROADCAST, SO_BROADCAST },
	{ SO_USELOOPBACK, SO_USELOOPBACK }, { SO_LINGER, SO_LINGER },
	{ SO_OOBINLINE, SO_OOBINLINE }, { SO_REUSEPORT, SO_REUSEPORT },
	{ SO_TIMESTAMP, SO_TIMESTAMP }, { SO_SNDBUF, SO_SNDBUF },
	{ SO_RCVBUF, SO_RCVBUF }, { SO_SNDLOWAT, SO_SNDLOWAT },
	{ SO_RCVLOWAT, SO_RCVLOWAT }, { SO_SNDTIMEO, SO_SNDTIMEO },
	{ SO_RCVTIMEO, SO_RCVTIMEO }, { SO_ERROR, SO_ERROR },
	{ SO_TYPE, SO_TYPE },
	{ 0x1022, SO_NOSIGPIPE },	/* Darwin SO_NOSIGPIPE */
	{ 0x1080, SO_LINGER },		/* Darwin SO_LINGER_SEC: seconds */
	{ 0, 0 }
};

/* IPPROTO_IP */
static const struct darwin_optmap darwin_ip_opts[] = {
	{ IP_OPTIONS, IP_OPTIONS }, { IP_HDRINCL, IP_HDRINCL },
	{ IP_TOS, IP_TOS }, { IP_TTL, IP_TTL },
	{ IP_RECVOPTS, IP_RECVOPTS }, { IP_RECVRETOPTS, IP_RECVRETOPTS },
	{ IP_RECVDSTADDR, IP_RECVDSTADDR }, { IP_RETOPTS, IP_RETOPTS },
	{ IP_MULTICAST_IF, IP_MULTICAST_IF },
	{ IP_MULTICAST_TTL, IP_MULTICAST_TTL },
	{ IP_MULTICAST_LOOP, IP_MULTICAST_LOOP },
	{ IP_ADD_MEMBERSHIP, IP_ADD_MEMBERSHIP },
	{ IP_DROP_MEMBERSHIP, IP_DROP_MEMBERSHIP },
	{ IP_PORTRANGE, IP_PORTRANGE }, { IP_RECVIF, IP_RECVIF },
	{ 0x18, IP_RECVTTL },		/* Darwin IP_RECVTTL */
	{ 0x1b, IP_RECVTOS },		/* Darwin IP_RECVTOS */
	{ 0x1c, IP_DONTFRAG },		/* Darwin IP_DONTFRAG */
	{ 0, 0 }
};

/*
 * IPPROTO_IPV6. Darwin's RFC 2292 options (19-25, its default IPV6_PKTINFO
 * etc. without __APPLE_USE_RFC_3542) have FreeBSD's numbers, and both
 * kernels implement them (xnu and FreeBSD ip6_output.c).
 */
static const struct darwin_optmap darwin_ip6_opts[] = {
	{ IPV6_UNICAST_HOPS, IPV6_UNICAST_HOPS },
	{ IPV6_MULTICAST_IF, IPV6_MULTICAST_IF },
	{ IPV6_MULTICAST_HOPS, IPV6_MULTICAST_HOPS },
	{ IPV6_MULTICAST_LOOP, IPV6_MULTICAST_LOOP },
	{ IPV6_JOIN_GROUP, IPV6_JOIN_GROUP },
	{ IPV6_LEAVE_GROUP, IPV6_LEAVE_GROUP },
	{ IPV6_PORTRANGE, IPV6_PORTRANGE }, { IPV6_CHECKSUM, IPV6_CHECKSUM },
	{ IPV6_V6ONLY, IPV6_V6ONLY },
	{ IPV6_RECVHOPLIMIT, IPV6_RECVHOPLIMIT },
	{ IPV6_RECVRTHDR, IPV6_RECVRTHDR },
	{ IPV6_RECVHOPOPTS, IPV6_RECVHOPOPTS },
	{ IPV6_RECVDSTOPTS, IPV6_RECVDSTOPTS },
	{ IPV6_RECVRTHDRDSTOPTS, IPV6_RECVRTHDRDSTOPTS },
	{ IPV6_USE_MIN_MTU, IPV6_USE_MIN_MTU },
	{ IPV6_RECVPATHMTU, IPV6_RECVPATHMTU }, { IPV6_PATHMTU, IPV6_PATHMTU },
	{ IPV6_PKTINFO, IPV6_PKTINFO }, { IPV6_HOPLIMIT, IPV6_HOPLIMIT },
	{ IPV6_NEXTHOP, IPV6_NEXTHOP }, { IPV6_HOPOPTS, IPV6_HOPOPTS },
	{ IPV6_DSTOPTS, IPV6_DSTOPTS }, { IPV6_RTHDR, IPV6_RTHDR },
	{ IPV6_AUTOFLOWLABEL, IPV6_AUTOFLOWLABEL },
	{ IPV6_DONTFRAG, IPV6_DONTFRAG },
	{ 35, IPV6_RECVTCLASS },	/* Darwin IPV6_RECVTCLASS */
	{ 36, IPV6_TCLASS },		/* Darwin IPV6_TCLASS */
	{ 57, IPV6_RTHDRDSTOPTS },	/* Darwin IPV6_RTHDRDSTOPTS */
	{ 61, IPV6_RECVPKTINFO },	/* Darwin IPV6_RECVPKTINFO */
	{ IPV6_2292PKTINFO, IPV6_2292PKTINFO },
	{ IPV6_2292HOPLIMIT, IPV6_2292HOPLIMIT },
	{ IPV6_2292NEXTHOP, IPV6_2292NEXTHOP },
	{ IPV6_2292HOPOPTS, IPV6_2292HOPOPTS },
	{ IPV6_2292DSTOPTS, IPV6_2292DSTOPTS },
	{ IPV6_2292RTHDR, IPV6_2292RTHDR },
	{ IPV6_2292PKTOPTIONS, IPV6_2292PKTOPTIONS },
	{ 0, 0 }
};

/* IPPROTO_TCP (Darwin's keepalive times are seconds, as FreeBSD's) */
static const struct darwin_optmap darwin_tcp_opts[] = {
	{ TCP_NODELAY, TCP_NODELAY }, { TCP_MAXSEG, TCP_MAXSEG },
	{ TCP_NOPUSH, TCP_NOPUSH }, { TCP_NOOPT, TCP_NOOPT },
	{ 0x10, TCP_KEEPIDLE },		/* Darwin TCP_KEEPALIVE */
	{ 0x101, TCP_KEEPINTVL },	/* Darwin TCP_KEEPINTVL */
	{ 0x102, TCP_KEEPCNT },		/* Darwin TCP_KEEPCNT */
	{ 0, 0 }
};

static const struct darwin_optmap *
darwin_opt_table(int level)
{

	switch (level) {
	case SOL_SOCKET:	return (darwin_so_opts);
	case IPPROTO_IP:	return (darwin_ip_opts);
	case IPPROTO_IPV6:	return (darwin_ip6_opts);
	case IPPROTO_TCP:	return (darwin_tcp_opts);
	default:		return (NULL);
	}
}

/* Darwin option -> FreeBSD option at the same level, or -1. */
static int
darwin_opt_in(int level, int name)
{
	const struct darwin_optmap *m;

	if ((m = darwin_opt_table(level)) == NULL)
		return (-1);
	for (; m->darwin != 0; m++)
		if (m->darwin == name)
			return (m->freebsd);
	return (-1);
}

/* FreeBSD option (or control message type) -> Darwin's, or -1. */
static int
darwin_opt_out(int level, int name)
{
	const struct darwin_optmap *m;

	if ((m = darwin_opt_table(level)) == NULL)
		return (-1);
	for (; m->darwin != 0; m++)
		if (m->freebsd == name && m->darwin != 0x1080)
			return (m->darwin);
	return (-1);
}

/*
 * A traffic class xnu's so_set_traffic_class() takes: a class (BE, BK_SYS,
 * BK, RD, OAM, AV, RV, VI, VO, CTL: multiples of 100 up to 900), a
 * deprecated one (1-3), or SO_TC_NET_SERVICE_OFFSET plus a net service
 * type (so_set_net_service_type: 0-8).
 */
static bool
darwin_tc_valid(int tc)
{

	if (tc >= D_SO_TC_NET_SERVICE_OFFSET)
		return (tc - D_SO_TC_NET_SERVICE_OFFSET <= D_NET_SERVICE_TYPE_RD);
	if (tc < D_SO_TC_BE || tc > D_SO_TC_CTL)
		return (false);
	return (tc <= 3 || tc % 100 == 0);
}

/*
 * SO_NREAD (getsockopt): as xnu, the first datagram's data bytes on an
 * atomic socket, else the bytes waiting less control data.
 */
static int
darwin_so_nread(struct thread *td, int s, int *v)
{
	struct file *fp;
	struct socket *so;
	struct mbuf *m;
	int error, n = 0;

	if ((error = getsock(td, s, &cap_getsockopt_rights, &fp)) != 0)
		return (error);
	so = fp->f_data;
	SOCK_LOCK(so);
	if (!SOLISTENING(so)) {
		SOCK_RECVBUF_LOCK(so);
		if (so->so_proto->pr_flags & PR_ATOMIC) {
			for (m = so->so_rcv.sb_mb; m != NULL; m = m->m_next)
				if (m->m_type == MT_DATA ||
				    m->m_type == MT_OOBDATA)
					n += m->m_len;
		} else
			n = sbavail(&so->so_rcv) - so->so_rcv.sb_ctl;
		SOCK_RECVBUF_UNLOCK(so);
	}
	SOCK_UNLOCK(so);
	fdrop(fp, td);
	*v = n;
	return (0);
}

/* setsockopt(s, level, name, val, valsize) */
int
darwin_setsockopt(struct thread *td, void *argp)
{
	register_t *a = argp;
	int s = (int)a[0], level = (int)a[1], name = (int)a[2];
	void *uval = (void *)a[3];
	socklen_t valsize = (socklen_t)a[4];
	struct timeval tv;
	struct linger l;
	struct file *fp;
	char *path;
	int fname, error;

	/*
	 * SO_EXECPATH (0x1085): the program a socket is made for, which xnu
	 * keeps for the Application Firewall; privileged.  launchd sets it on
	 * each socket it makes for a service, and dropped the socket when it
	 * failed: launch_activate_socket() then gave services none, and
	 * diagnosticd (log stream) and logd's syslog socket went without.
	 * Here the path is checked and nothing is kept: there is no firewall.
	 */
	if (level == SOL_SOCKET && name == D_SO_EXECPATH) {
		if (td->td_ucred->cr_uid != 0)
			return (EPERM);
		if ((error = getsock(td, s, &cap_setsockopt_rights, &fp)) != 0)
			return (error);
		fdrop(fp, td);
		if (uval == NULL || valsize == 0 || valsize > MAXPATHLEN)
			return (EINVAL);
		path = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
		error = copyinstr(uval, path, valsize, NULL);
		free(path, M_TEMP);
		return (error == ENAMETOOLONG ? EINVAL : error);
	}
	/*
	 * SO_RANDOMPORT (0x1082): bind to a random local port.  FreeBSD
	 * picks random ephemeral ports for every socket already
	 * (net.inet.ip.portrange.randomized, on by default), so the request
	 * is checked and kept by no one.  mDNSResponder sets it on each DNS
	 * query socket.
	 */
	/*
	 * SO_NECP_CLIENTUUID ties an IP socket to an NECP client's flow
	 * (darwin_necp.c), which is assigned when the socket connects;
	 * Network.framework waits for that.  The others are checked and kept
	 * by no one: SO_NECP_LISTENUUID (a listener's client), SO_NECP_
	 * ATTRIBUTES (TLVs for policies there are none of), SO_NOAPNFALLBK
	 * (cellular APN fallback).
	 */
	if (level == SOL_SOCKET && name == D_SO_NECP_CLIENTUUID) {
		uint8_t id[16];
		struct socket *so;

		if (uval == NULL || valsize != sizeof(id))
			return (EINVAL);
		if ((error = copyin(uval, id, sizeof(id))) != 0)
			return (error);
		if ((error = getsock(td, s, &cap_setsockopt_rights, &fp)) != 0)
			return (error);
		so = fp->f_data;
		if (so->so_proto->pr_domain->dom_family != AF_INET &&
		    so->so_proto->pr_domain->dom_family != AF_INET6)
			error = EINVAL;
		else
			error = darwin_necp_sock_register(td, so, id);
		fdrop(fp, td);
		return (error);
	}
	if (level == SOL_SOCKET && (name == D_SO_NECP_LISTENUUID ||
	    name == D_SO_NECP_ATTRIBUTES || name == D_SO_NOAPNFALLBK)) {
		if ((error = getsock(td, s, &cap_setsockopt_rights, &fp)) != 0)
			return (error);
		fdrop(fp, td);
		if (uval == NULL || valsize == 0)
			return (EINVAL);
		if (name == D_SO_NECP_LISTENUUID && valsize != 16)
			return (EINVAL);
		return (0);
	}
	if (level == SOL_SOCKET && name == D_SO_RANDOMPORT) {
		if ((error = getsock(td, s, &cap_setsockopt_rights, &fp)) != 0)
			return (error);
		fdrop(fp, td);
		return (uval == NULL || valsize < sizeof(int) ? EINVAL : 0);
	}
	/*
	 * SO_TRAFFIC_CLASS: xnu's per-socket service class, which orders its
	 * interface queues and TCP's send priority; SO_NOWAKEFROMSLEEP: no
	 * wake for this socket's traffic.  Both are checked as xnu checks
	 * them and kept by no one: FreeBSD has neither the queues nor the
	 * sleep (getsockopt reports best effort and off).  Network.framework
	 * fails a connection whose parameters name a class when the option
	 * fails (apsd's push courier: "Lower protocol stack error pre TLS
	 * handshake").
	 */
	if (level == SOL_SOCKET && (name == D_SO_TRAFFIC_CLASS ||
	    name == D_SO_NOWAKEFROMSLEEP)) {
		int v;

		if ((error = getsock(td, s, &cap_setsockopt_rights, &fp)) != 0)
			return (error);
		fdrop(fp, td);
		if (uval == NULL || valsize < sizeof(v))	/* sooptcopyin */
			return (EINVAL);
		if ((error = copyin(uval, &v, sizeof(v))) != 0)
			return (error);
		if (name == D_SO_TRAFFIC_CLASS && !darwin_tc_valid(v))
			return (EINVAL);
		return (0);
	}
	if ((fname = darwin_opt_in(level, name)) < 0) {
		darwin_sock_log(td, "setsockopt", level, name);
		return (ENOPROTOOPT);
	}
	if (level == SOL_SOCKET && (name == SO_SNDTIMEO ||
	    name == SO_RCVTIMEO)) {
		/* xnu: a 64-bit process passes its 16-byte timeval */
		if (uval == NULL || valsize < sizeof(struct darwin_timeval))
			return (EINVAL);
		if ((error = darwin_timeval_in(uval, &tv)) != 0)
			return (error);
		return (kern_setsockopt(td, s, level, fname, &tv,
		    UIO_SYSSPACE, sizeof(tv)));
	}
	if (level == SOL_SOCKET && name == SO_LINGER) {
		/* Darwin's l_linger is in ticks; rounded up to seconds */
		if (uval == NULL || valsize < sizeof(l))
			return (EINVAL);
		if ((error = copyin(uval, &l, sizeof(l))) != 0)
			return (error);
		if (l.l_linger > 0)
			l.l_linger = (l.l_linger + D_HZ - 1) / D_HZ;
		return (kern_setsockopt(td, s, level, SO_LINGER, &l,
		    UIO_SYSSPACE, sizeof(l)));
	}
	return (kern_setsockopt(td, s, level, fname, uval, UIO_USERSPACE,
	    valsize));
}

/* getsockopt(s, level, name, val, avalsize) */
int
darwin_getsockopt(struct thread *td, void *argp)
{
	register_t *a = argp;
	int s = (int)a[0], level = (int)a[1], name = (int)a[2];
	void *uval = (void *)a[3];
	socklen_t *ulenp = (socklen_t *)a[4];
	socklen_t valsize, ksize;
	struct linger l;
	int fname, v, error;

	/* SO_NREAD, and the two options setsockopt keeps for no one */
	if (level == SOL_SOCKET && (name == D_SO_NREAD ||
	    name == D_SO_TRAFFIC_CLASS || name == D_SO_NOWAKEFROMSLEEP)) {
		if ((error = copyin(ulenp, &valsize, sizeof(valsize))) != 0)
			return (error);
		if (name == D_SO_NREAD)
			error = darwin_so_nread(td, s, &v);
		else {
			struct file *fp;

			error = getsock(td, s, &cap_getsockopt_rights, &fp);
			if (error == 0)
				fdrop(fp, td);
			v = 0;		/* SO_TC_BE; off */
		}
		if (error != 0)
			return (error);
		ksize = MIN(valsize, sizeof(v));
		if ((error = copyout(&v, uval, ksize)) == 0)
			error = copyout(&ksize, ulenp, sizeof(ksize));
		return (error);
	}
	if ((fname = darwin_opt_in(level, name)) < 0) {
		darwin_sock_log(td, "getsockopt", level, name);
		return (ENOPROTOOPT);
	}
	if ((error = copyin(ulenp, &valsize, sizeof(valsize))) != 0)
		return (error);
	if (level == SOL_SOCKET && (name == SO_LINGER || name == SO_ERROR ||
	    name == 0x1022)) {
		if (name == SO_LINGER) {
			ksize = sizeof(l);
			error = kern_getsockopt(td, s, level, fname, &l,
			    UIO_SYSSPACE, &ksize);
			if (error != 0)
				return (error);
			if (l.l_linger > 0)
				l.l_linger *= D_HZ;	/* seconds -> ticks */
			ksize = MIN(valsize, sizeof(l));
			error = copyout(&l, uval, ksize);
		} else {
			ksize = sizeof(v);
			error = kern_getsockopt(td, s, level, fname, &v,
			    UIO_SYSSPACE, &ksize);
			if (error != 0)
				return (error);
			if (name == SO_ERROR)
				v = darwin_errno(v);	/* an errno */
			else	/* xnu: so_flags & SOF_NOSIGPIPE, i.e. 1 */
				v = v != 0;
			ksize = MIN(valsize, sizeof(v));
			error = copyout(&v, uval, ksize);
		}
		if (error == 0)
			error = copyout(&ksize, ulenp, sizeof(ksize));
		return (error);
	}
	error = kern_getsockopt(td, s, level, fname, uval, UIO_USERSPACE,
	    &valsize);
	if (error == 0)
		error = copyout(&valsize, ulenp, sizeof(valsize));
	return (error);
}

/* ---- message flags ---- */

#define	D_MSG_SAME	(MSG_OOB | MSG_PEEK | MSG_DONTROUTE | MSG_EOR | \
			 MSG_TRUNC | MSG_CTRUNC | MSG_WAITALL | MSG_DONTWAIT | \
			 MSG_EOF)

static int
darwin_msgflags_in(int f)
{

	/* Darwin's kernel-private MSG_HOLD/SEND/FLUSH/... are dropped. */
	return ((f & D_MSG_SAME) | (f & D_MSG_NOSIGNAL ? MSG_NOSIGNAL : 0));
}

static int
darwin_msgflags_out(int f)
{

	return (f & D_MSG_SAME);
}

/* ---- control messages ---- */

/* Control message type, Darwin -> FreeBSD; -1 if not passed. */
static int
darwin_cmsg_type_in(int level, int type)
{

	if (level == SOL_SOCKET)
		return (type == SCM_RIGHTS ? type : -1);
	return (darwin_opt_in(level, type));
}

static int
darwin_cmsg_type_out(int level, int type)
{

	if (level == SOL_SOCKET)
		return (type == SCM_RIGHTS || type == SCM_TIMESTAMP ? type :
		    -1);
	return (darwin_opt_out(level, type));
}

/*
 * Darwin control messages (4-byte aligned) from user space into an mbuf of
 * FreeBSD's (8-byte aligned) ones: freebsd32_copyin_control's two passes,
 * plus the type translation.
 */
static int
darwin_copyin_control(struct thread *td, struct mbuf **mp, void *ubuf,
    u_int buflen)
{
	struct cmsghdr *cm;
	struct mbuf *m;
	char *in, *in1, *md;
	u_int msglen, outlen, left;
	int error, type;

	if (buflen > MCLBYTES)
		return (EINVAL);
	in = malloc(buflen, M_TEMP, M_WAITOK);
	error = copyin(ubuf, in, buflen);
	if (error != 0)
		goto out;

	in1 = in;
	left = buflen;
	outlen = 0;
	while (left > 0) {
		if (left < sizeof(*cm)) {
			error = EINVAL;
			break;
		}
		cm = (struct cmsghdr *)in1;
		if (cm->cmsg_len < D_CMSG_HDRLEN || cm->cmsg_len > left) {
			error = EINVAL;
			break;
		}
		if (darwin_cmsg_type_in(cm->cmsg_level, cm->cmsg_type) < 0) {
			darwin_sock_log(td, "control message", cm->cmsg_level,
			    cm->cmsg_type);
			error = EINVAL;
			break;
		}
		msglen = D_CMSG_ALIGN(cm->cmsg_len);
		if (msglen > left)	/* the last padding may be left out */
			msglen = left;
		left -= msglen;
		in1 += msglen;
		outlen += CMSG_ALIGN(sizeof(*cm)) +
		    CMSG_ALIGN(cm->cmsg_len - D_CMSG_HDRLEN);
	}
	if (error != 0)
		goto out;

	m = m_get2(outlen, M_WAITOK, MT_CONTROL, 0);
	if (m == NULL) {
		error = EINVAL;
		goto out;
	}
	m->m_len = outlen;
	md = mtod(m, char *);
	memset(md, 0, outlen);
	in1 = in;
	while (outlen > 0) {
		cm = (struct cmsghdr *)md;
		memcpy(cm, in1, sizeof(*cm));
		type = darwin_cmsg_type_in(cm->cmsg_level, cm->cmsg_type);
		msglen = cm->cmsg_len - D_CMSG_HDRLEN;
		cm->cmsg_len = CMSG_ALIGN(sizeof(*cm)) + msglen;
		cm->cmsg_type = type;
		in1 += D_CMSG_HDRLEN;
		md += CMSG_ALIGN(sizeof(*cm));
		memcpy(md, in1, msglen);
		in1 += D_CMSG_ALIGN(msglen);
		md += CMSG_ALIGN(msglen);
		outlen -= CMSG_ALIGN(sizeof(*cm)) + CMSG_ALIGN(msglen);
	}
	*mp = m;
out:
	free(in, M_TEMP);
	return (error);
}

/*
 * FreeBSD's control messages out to the user's buffer in Darwin's layout
 * (freebsd32_copy_msg_out, plus the type translation). A message Darwin has
 * no type for is left out and logged; SCM_RIGHTS always has one, so no
 * descriptor is dropped that way. A buffer too short truncates, sets
 * MSG_CTRUNC and closes the descriptors not delivered, as FreeBSD's does.
 */
static int
darwin_copy_control_out(struct thread *td, struct msghdr *msg,
    struct mbuf *control)
{
	struct cmsghdr *cm, dcm;
	struct mbuf *m;
	char *data, *ctlbuf;
	socklen_t clen, datalen;
	int len, n, error, type;

	error = 0;
	len = msg->msg_controllen;
	msg->msg_controllen = 0;
	ctlbuf = msg->msg_control;
	for (m = control; m != NULL && len > 0; m = m->m_next) {
		cm = mtod(m, struct cmsghdr *);
		clen = m->m_len;
		while (cm != NULL) {
			if (sizeof(struct cmsghdr) > clen ||
			    cm->cmsg_len > clen) {
				error = EINVAL;
				break;
			}
			data = (char *)CMSG_DATA(cm);
			datalen = (char *)cm + cm->cmsg_len - data;
			type = darwin_cmsg_type_out(cm->cmsg_level,
			    cm->cmsg_type);
			if (type < 0) {
				darwin_sock_log(td, "received control message",
				    cm->cmsg_level, cm->cmsg_type);
			} else {
				/* header and data must fit; padding may not */
				if (len < (int)(D_CMSG_HDRLEN + datalen)) {
					msg->msg_flags |= MSG_CTRUNC;
					m_dispose_extcontrolm(m);
					goto exit;
				}
				dcm.cmsg_len = D_CMSG_HDRLEN + datalen;
				dcm.cmsg_level = cm->cmsg_level;
				dcm.cmsg_type = type;
				error = copyout(&dcm, ctlbuf, sizeof(dcm));
				if (error == 0)
					error = copyout(data, ctlbuf +
					    D_CMSG_HDRLEN, datalen);
				if (error != 0)
					goto exit;
				n = MIN((int)D_CMSG_SPACE(datalen), len);
				ctlbuf += n;
				len -= n;
				msg->msg_controllen += n;
			}
			if (CMSG_SPACE(datalen) < clen) {
				clen -= CMSG_SPACE(datalen);
				cm = (struct cmsghdr *)((char *)cm +
				    CMSG_SPACE(datalen));
			} else {
				clen = 0;
				cm = NULL;
			}
		}
	}
	if (len <= 0 && m != NULL) {
		msg->msg_flags |= MSG_CTRUNC;
		m_dispose_extcontrolm(m);
	}
exit:
	return (error);
}

/* ---- the calls ---- */

/*
 * Kernel event sockets: socket(PF_SYSTEM 32, SOCK_RAW, SYSPROTO_EVENT 1),
 * xnu kern_event.c.  On xnu one delivers a struct kern_event_msg for each
 * kernel event its filter passes (interfaces, addresses, power, ...).  No
 * FreeBSD event is translated yet, so these deliver none, as on a Mac
 * whose interfaces never change: an AF_UNIX datagram socket, never bound
 * or connected, that nothing can send to.  A read waits (or EAGAIN), and
 * kevent, FIONBIO, SO_RCVBUF and close work as on any socket; getsockname
 * and SO_TYPE tell AF_UNIX and SOCK_DGRAM (my choice).  configd's
 * KernelEventMonitor opens one when it loads and crashed without it
 * (prime() used the queue load() made after the socket).  Marked by
 * so_user_cookie, which no Darwin option reaches, for the ioctls below.
 * Kernel control sockets (SYSPROTO_CONTROL, SOCK_DGRAM) are darwin_kctl.c's;
 * other PF_SYSTEM sockets are refused.
 */
#define	D_PF_SYSTEM		32
#define	D_SYSPROTO_EVENT	1
#define	D_SYSPROTO_CONTROL	2
#define	D_KEV_COOKIE		0x6b657673	/* 'kevs' */

/* the event socket ioctls, group 'e' (SDK sys/kern_event.h) */
#define	D_SIOCGKEVID		0x40046501	/* _IOR('e', 1, u_int32_t) */
#define	D_SIOCSKEVFILT		0x800c6502	/* _IOW('e', 2, kev_request) */
#define	D_SIOCGKEVFILT		0x400c6503	/* _IOR('e', 3, kev_request) */

struct darwin_kev_request {
	uint32_t	vendor_code;
	uint32_t	kev_class;
	uint32_t	kev_subclass;
};

static int
darwin_kev_socket(struct thread *td)
{
	struct file *fp;
	struct socket *so;
	int error, fd;

	error = kern_socket(td, AF_UNIX, SOCK_DGRAM, 0);
	if (error != 0)
		return (error);
	fd = td->td_retval[0];
	if ((error = getsock(td, fd, &cap_no_rights, &fp)) != 0) {
		(void)kern_close(td, fd);
		return (error);
	}
	so = fp->f_data;
	SOCK_LOCK(so);
	so->so_user_cookie = D_KEV_COOKIE;
	SOCK_UNLOCK(so);
	fdrop(fp, td);
	td->td_retval[0] = fd;
	return (0);
}

/*
 * An event socket's ioctl (darwin_ioctl.c, group 'e'): 0 or an error, or
 * ENOIOCTL when fd isn't an event socket or com isn't one of these.
 */
int
darwin_kev_ioctl(struct thread *td, int fd, u_long com, void *uaddr)
{
	struct darwin_kev_request req;
	struct file *fp;
	uint32_t id;
	bool kev;

	if (com != D_SIOCGKEVID && com != D_SIOCSKEVFILT &&
	    com != D_SIOCGKEVFILT)
		return (ENOIOCTL);
	if (getsock(td, fd, &cap_ioctl_rights, &fp) != 0)
		return (ENOIOCTL);
	kev = ((struct socket *)fp->f_data)->so_user_cookie == D_KEV_COOKIE;
	fdrop(fp, td);
	if (!kev)
		return (ENOIOCTL);

	switch (com) {
	case D_SIOCGKEVID:
		/* the id of the last event posted: none ever was */
		id = 0;
		return (copyout(&id, uaddr, sizeof(id)));
	case D_SIOCSKEVFILT:
		/* checked and dropped: no event would pass it anyway */
		return (copyin(uaddr, &req, sizeof(req)));
	default:
		/* KEV_ANY_VENDOR (0) for all (my choice: the filter isn't kept) */
		memset(&req, 0, sizeof(req));
		return (copyout(&req, uaddr, sizeof(req)));
	}
}

/* socket(domain, type, protocol) */
int
darwin_socket(struct thread *td, void *argp)
{
	register_t *a = argp;
	int af;

	if ((int)a[0] == D_PF_SYSTEM && (int)a[1] == SOCK_RAW &&
	    (int)a[2] == D_SYSPROTO_EVENT)
		return (darwin_kev_socket(td));
	if ((int)a[0] == D_PF_SYSTEM && (int)a[1] == SOCK_DGRAM &&
	    (int)a[2] == D_SYSPROTO_CONTROL)
		return (darwin_kctl_socket(td));
	if ((af = darwin_af_in((int)a[0])) <= 0) {
		darwin_sock_log(td, "socket domain", (int)a[0], (int)a[1]);
		return (EAFNOSUPPORT);
	}
	return (kern_socket(td, af, (int)a[1], (int)a[2]));
}

/* socketpair(domain, type, protocol, rsv) */
int
darwin_socketpair(struct thread *td, void *argp)
{
	register_t *a = argp;
	int af, error, sv[2];

	if ((af = darwin_af_in((int)a[0])) <= 0) {
		darwin_sock_log(td, "socketpair domain", (int)a[0], (int)a[1]);
		return (EAFNOSUPPORT);
	}
	error = kern_socketpair(td, af, (int)a[1], (int)a[2], sv);
	if (error != 0)
		return (error);
	error = copyout(sv, (void *)a[3], sizeof(sv));
	if (error != 0) {
		(void)kern_close(td, sv[0]);
		(void)kern_close(td, sv[1]);
	}
	return (error);
}

/* bind(s, name, namelen) */
int
darwin_bind(struct thread *td, void *argp)
{
	register_t *a = argp;
	union darwin_sabuf sab;
	int error;

	error = darwin_sockaddr_in(td, (void *)a[1], (socklen_t)a[2], &sab);
	if (error != 0)
		return (error);
	return (kern_bindat(td, AT_FDCWD, (int)a[0], &sab.sa));
}

/* connect(s, name, namelen), connect_nocancel */
int
darwin_connect(struct thread *td, void *argp)
{
	register_t *a = argp;
	union darwin_sabuf sab;
	int error;

	error = darwin_kctl_connect(td, (int)a[0], (void *)a[1],
	    (socklen_t)a[2]);
	if (error != ENOIOCTL)
		return (error);
	error = darwin_sockaddr_in(td, (void *)a[1], (socklen_t)a[2], &sab);
	if (error != 0)
		return (error);
	error = kern_connectat(td, AT_FDCWD, (int)a[0], &sab.sa);
	darwin_connect_necp(td, (int)a[0], &sab.sa, error);
	return (error);
}

/*
 * A connect has started (or finished): an IP socket tied to an NECP flow
 * gets its flow assigned, as xnu's tcp/udp connect do.
 */
static void
darwin_connect_necp(struct thread *td, int s, const struct sockaddr *dst,
    int error)
{
	struct file *fp;

	if (error != 0 && error != EINPROGRESS)
		return;
	if (dst->sa_family != AF_INET && dst->sa_family != AF_INET6)
		return;
	if (getsock(td, s, &cap_no_rights, &fp) != 0)
		return;
	darwin_necp_sock_assign(td, fp->f_data, dst);
	fdrop(fp, td);
}

/* Is a (FreeBSD) address the wildcard address with port 0? */
static bool
darwin_sa_wildcard(const struct sockaddr *sa)
{
	const struct sockaddr_in *sin = (const struct sockaddr_in *)sa;
	const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)sa;

	if (sa->sa_family == AF_INET)
		return (sin->sin_addr.s_addr == INADDR_ANY &&
		    sin->sin_port == 0);
	if (sa->sa_family == AF_INET6)
		return (IN6_IS_ADDR_UNSPECIFIED(&sin6->sin6_addr) &&
		    sin6->sin6_port == 0);
	return (sa->sa_family == AF_UNSPEC);
}

/*
 * connectx(s, endpoints, associd, flags, iov, iovcnt, len, connid) (447),
 * connectx_nocancel's (xnu uipc_syscalls.c; Network.framework connects
 * its sockets with it): endpoints is sa_endpoints_t { srcif; srcaddr,
 * srcaddrlen; dstaddr, dstaddrlen } (LP64: 40 bytes).  Only association
 * SAE_ASSOCID_ANY (no MPTCP).  A source address is bound unless it is the
 * wildcard with port 0, then the destination connected, as
 * tcp_usr_connectx does; a nonblocking socket answers EINPROGRESS.
 * srcif (bind to an interface) isn't kept: FreeBSD has no IP_BOUND_IF.
 * Data in iov goes out once the connect has completed; while it is in
 * progress nothing is sent and *len says 0 (xnu would hold it for the
 * connection: CONNECT_RESUME_ON_READ_WRITE, TFO).  *connid is 1, a TCP or
 * UDP socket's only connection.
 */
#define	D_SAE_CONNID_TCP	1

int
darwin_connectx(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct {
		uint32_t	srcif;
		uint64_t	srcaddr;
		uint32_t	srcaddrlen;
		uint64_t	dstaddr;
		uint32_t	dstaddrlen;
	} ep;
	union darwin_sabuf sab;
	struct uio *auio = NULL;
	uint32_t cid = D_SAE_CONNID_TCP;
	uint64_t written = 0;
	int s = (int)a[0], error, error1;

	if (a[1] == 0)
		return (EINVAL);
	if ((error = copyin((void *)a[1], &ep, sizeof(ep))) != 0)
		return (error);
	if ((uint32_t)a[2] != 0)		/* SAE_ASSOCID_ANY */
		return (EINVAL);
	if (ep.dstaddr == 0)
		return (EINVAL);
	if (a[4] != 0) {
		if (a[5] == 0 || a[5] > UIO_MAXIOV || a[6] == 0)
			return (EINVAL);
		error = copyinuio((struct iovec *)a[4], (u_int)a[5], &auio);
		if (error != 0)
			return (error);
	}
	if (ep.srcaddr != 0) {
		error = darwin_sockaddr_in(td, (void *)(uintptr_t)ep.srcaddr,
		    ep.srcaddrlen, &sab);
		if (error == 0 && !darwin_sa_wildcard(&sab.sa))
			error = kern_bindat(td, AT_FDCWD, s, &sab.sa);
		if (error != 0)
			goto out;
	}
	error = darwin_sockaddr_in(td, (void *)(uintptr_t)ep.dstaddr,
	    ep.dstaddrlen, &sab);
	if (error == 0) {
		error = kern_connectat(td, AT_FDCWD, s, &sab.sa);
		darwin_connect_necp(td, s, &sab.sa, error);
	}
	if (error == 0 && auio != NULL) {
		error = kern_writev(td, s, auio);
		if (error == 0)
			written = td->td_retval[0];
	}
	td->td_retval[0] = 0;
	if (a[6] != 0) {
		error1 = copyout(&written, (void *)a[6], sizeof(written));
		if (error == 0)
			error = error1;
	}
	if (a[7] != 0) {
		error1 = copyout(&cid, (void *)a[7], sizeof(cid));
		if (error == 0)
			error = error1;
	}
out:
	free(auio, M_IOV);
	return (error);
}

/* accept(s, name, anamelen), accept_nocancel: FreeBSD's accept1() */
int
darwin_accept(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct sockaddr_storage ss = { .ss_len = sizeof(ss) };
	struct file *fp;
	int error;

	error = kern_accept4(td, (int)a[0], (struct sockaddr *)&ss,
	    ACCEPT4_INHERIT, &fp);
	if (error != 0)
		return (error);
	if (a[1] != 0)
		error = darwin_sockaddr_out((struct sockaddr *)&ss,
		    (void *)a[1], (socklen_t *)a[2]);
	if (error != 0)
		fdclose(td, fp, td->td_retval[0]);
	fdrop(fp, td);
	return (error);
}

/* getsockname(fd, asa, alen) */
int
darwin_getsockname(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct sockaddr_storage ss = { .ss_len = sizeof(ss) };
	int error;

	error = kern_getsockname(td, (int)a[0], (struct sockaddr *)&ss);
	if (error == 0)
		error = darwin_sockaddr_out((struct sockaddr *)&ss,
		    (void *)a[1], (socklen_t *)a[2]);
	return (error);
}

/* getpeername(fd, asa, alen) */
int
darwin_getpeername(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct sockaddr_storage ss = { .ss_len = sizeof(ss) };
	int error;

	error = kern_getpeername(td, (int)a[0], (struct sockaddr *)&ss);
	if (error == 0)
		error = darwin_sockaddr_out((struct sockaddr *)&ss,
		    (void *)a[1], (socklen_t *)a[2]);
	return (error);
}

/* sendto(s, buf, len, flags, to, tolen), sendto_nocancel */
int
darwin_sendto(struct thread *td, void *argp)
{
	register_t *a = argp;
	union darwin_sabuf sab;
	struct msghdr msg;
	struct iovec aiov;
	int error;

	error = darwin_kctl_send(td, (int)a[0], (void *)a[1], (size_t)a[2],
	    a[4] != 0);
	if (error != ENOIOCTL)
		return (error);
	memset(&msg, 0, sizeof(msg));
	if (a[4] != 0) {
		error = darwin_sockaddr_in(td, (void *)a[4], (socklen_t)a[5],
		    &sab);
		if (error != 0)
			return (error);
		msg.msg_name = &sab.sa;
		msg.msg_namelen = sab.sa.sa_len;
	}
	aiov.iov_base = (void *)a[1];
	aiov.iov_len = (size_t)a[2];
	msg.msg_iov = &aiov;
	msg.msg_iovlen = 1;
	return (kern_sendit(td, (int)a[0], &msg, darwin_msgflags_in((int)a[3]),
	    NULL, UIO_USERSPACE));
}

/* recvfrom(s, buf, len, flags, from, fromlenaddr), recvfrom_nocancel */
int
darwin_recvfrom(struct thread *td, void *argp)
{
	register_t *a = argp;
	union darwin_sabuf sab;
	struct msghdr msg;
	struct iovec aiov;
	socklen_t fromlen;
	int error;

	memset(&msg, 0, sizeof(msg));
	if (a[4] != 0 && a[5] != 0) {
		error = copyin((void *)a[5], &fromlen, sizeof(fromlen));
		if (error != 0)
			return (error);
		msg.msg_name = &sab;
		msg.msg_namelen = MIN(fromlen, sizeof(sab));
	}
	aiov.iov_base = (void *)a[1];
	aiov.iov_len = (size_t)a[2];
	msg.msg_iov = &aiov;
	msg.msg_iovlen = 1;
	msg.msg_flags = darwin_msgflags_in((int)a[3]);
	error = kern_recvit(td, (int)a[0], &msg, UIO_SYSSPACE, NULL);
	if (error != 0 || msg.msg_name == NULL)
		return (error);
	if (msg.msg_namelen > 0) {
		sab.sa.sa_family = darwin_af_out(sab.sa.sa_family);
		error = copyout(&sab, (void *)a[4], msg.msg_namelen);
	}
	if (error == 0)
		error = copyout(&msg.msg_namelen, (void *)a[5],
		    sizeof(msg.msg_namelen));
	return (error);
}

/* sendmsg(s, msg, flags), sendmsg_nocancel: struct msghdr is the same */
int
darwin_sendmsg(struct thread *td, void *argp)
{
	register_t *a = argp;
	union darwin_sabuf sab;
	struct mbuf *control = NULL;
	struct msghdr msg;
	struct iovec *iov;
	int error;

	if ((error = copyin((void *)a[1], &msg, sizeof(msg))) != 0)
		return (error);
	error = copyiniov(msg.msg_iov, msg.msg_iovlen, &iov, EMSGSIZE);
	if (error != 0)
		return (error);
	msg.msg_iov = iov;
	if (msg.msg_name != NULL) {
		error = darwin_sockaddr_in(td, msg.msg_name, msg.msg_namelen,
		    &sab);
		if (error != 0)
			goto out;
		msg.msg_name = &sab.sa;
		msg.msg_namelen = sab.sa.sa_len;
	}
	if (msg.msg_control != NULL && msg.msg_controllen > 0) {
		error = darwin_copyin_control(td, &control, msg.msg_control,
		    msg.msg_controllen);
		if (error != 0)
			goto out;
	}
	msg.msg_control = NULL;
	msg.msg_controllen = 0;
	msg.msg_flags = 0;
	/* kern_sendit consumes the control mbuf */
	error = kern_sendit(td, (int)a[0], &msg, darwin_msgflags_in((int)a[2]),
	    control, UIO_USERSPACE);
out:
	free(iov, M_IOV);
	return (error);
}

/* recvmsg(s, msg, flags), recvmsg_nocancel */
int
darwin_recvmsg(struct thread *td, void *argp)
{
	register_t *a = argp;
	union darwin_sabuf sab;
	struct mbuf *control = NULL;
	struct msghdr msg;
	struct iovec *uiov, *iov;
	void *uname;
	int error;

	if ((error = copyin((void *)a[1], &msg, sizeof(msg))) != 0)
		return (error);
	error = copyiniov(msg.msg_iov, msg.msg_iovlen, &iov, EMSGSIZE);
	if (error != 0)
		return (error);
	uiov = msg.msg_iov;
	msg.msg_iov = iov;
	uname = msg.msg_name;
	if (uname != NULL) {
		msg.msg_name = &sab;
		msg.msg_namelen = MIN(msg.msg_namelen, sizeof(sab));
	}
	msg.msg_flags = darwin_msgflags_in((int)a[2]);
	error = kern_recvit(td, (int)a[0], &msg, UIO_SYSSPACE,
	    msg.msg_control != NULL ? &control : NULL);
	if (error == 0) {
		if (uname != NULL && msg.msg_namelen > 0) {
			sab.sa.sa_family = darwin_af_out(sab.sa.sa_family);
			error = copyout(&sab, uname, msg.msg_namelen);
		}
		if (error == 0) {
			if (control != NULL)
				error = darwin_copy_control_out(td, &msg,
				    control);
			else
				msg.msg_controllen = 0;
		}
		if (error == 0) {
			msg.msg_iov = uiov;
			msg.msg_name = uname;
			msg.msg_flags = darwin_msgflags_out(msg.msg_flags);
			error = copyout(&msg, (void *)a[1], sizeof(msg));
		}
	}
	free(iov, M_IOV);
	if (control != NULL) {
		if (error != 0)
			m_dispose_extcontrolm(control);
		m_freem(control);
	}
	return (error);
}

/*
 * ---- Darwin's EVFILT_SOCK (-13), in the kernel's EVFILT_DARWINSOCK ----
 *
 * xnu's filt_sockev (uipc_socket.c): a socket's connection state as
 * fflags, which Network.framework watches its sockets with (it learns a
 * TCP connect has completed from NOTE_CONNECTED, not from writability).
 * The state events (connected, disconnected, read and write closed,
 * resumed) are level-triggered but delivered once each, as xnu keeps
 * them (kn_hook32 there, kn_hookid here, set as an event goes out:
 * f_touch EVENT_PROCESS); a pending socket error is delivered each time,
 * with EV_EOF and the error as data, as NOTE_CONNRESET (ECONNRESET) or
 * NOTE_TIMEOUT (ETIMEDOUT) when asked for.  Otherwise data is the state
 * (SOCKEV_CONNECTED 1, SOCKEV_DISCONNECTED 2).  Not here: NOTE_NOSRCADDR,
 * IFDENIED, KEEPALIVE, the adaptive timeouts, CONNINFO_UPDATED,
 * NOTIFY_ACK, WAKE_PKT and SUSPEND (FreeBSD has none of those events).
 * The knote is on the socket's receive knote list, which every state
 * change wakes.
 */
#define	D_NOTE_CONNRESET	0x0001
#define	D_NOTE_READCLOSED	0x0002
#define	D_NOTE_WRITECLOSED	0x0004
#define	D_NOTE_TIMEOUT		0x0008
#define	D_NOTE_RESUME		0x0080
#define	D_NOTE_CONNECTED	0x0800
#define	D_NOTE_DISCONNECTED	0x1000
#define	D_EVFILT_SOCK_LEVEL	(D_NOTE_READCLOSED | D_NOTE_WRITECLOSED | \
	0x0040 | D_NOTE_RESUME | D_NOTE_CONNECTED | D_NOTE_DISCONNECTED)
#define	D_EVFILT_SOCK_ALL	0xffffu
#define	D_SOCKEV_CONNECTED	0x1
#define	D_SOCKEV_DISCONNECTED	0x2

bool darwin_sockfilt_ready;

static int
dsock_attach(struct knote *kn)
{
	struct socket *so;

	if (kn->kn_fp->f_type != DTYPE_SOCKET)
		return (EINVAL);
	so = kn->kn_fp->f_data;
	kn->kn_hookid = 0;		/* level events delivered */
	SOCK_LOCK(so);
	if (SOLISTENING(so))
		knlist_add(&so->so_rdsel.si_note, kn, 1);
	else {
		SOCK_RECVBUF_LOCK(so);
		knlist_add(&so->so_rdsel.si_note, kn, 1);
		so->so_rcv.sb_flags |= SB_KNOTE;
		SOCK_RECVBUF_UNLOCK(so);
	}
	SOCK_UNLOCK(so);
	return (0);
}

static void
dsock_detach(struct knote *kn)
{
	struct socket *so = kn->kn_fp->f_data;

	/* SB_KNOTE stays: FreeBSD's own read knotes may share the list */
	knlist_remove(&so->so_rdsel.si_note, kn, 0);
}

static int
dsock_event(struct knote *kn, long hint __unused)
{
	struct socket *so = kn->kn_fp->f_data;
	uint32_t ev = 0, data = 0;
	int error;

	if (so->so_state & SS_ISCONNECTED) {
		ev |= D_NOTE_CONNECTED;
		data |= D_SOCKEV_CONNECTED;
	}
	if (so->so_state & SS_ISDISCONNECTED) {
		ev |= D_NOTE_DISCONNECTED;
		data |= D_SOCKEV_DISCONNECTED;
	}
	if (!SOLISTENING(so)) {
		if (so->so_rcv.sb_state & SBS_CANTRCVMORE)
			ev |= D_NOTE_READCLOSED;
		if (so->so_snd.sb_state & SBS_CANTSENDMORE)
			ev |= D_NOTE_WRITECLOSED;
	}
	ev |= D_NOTE_RESUME;		/* never suspended */
	if ((error = so->so_error) != 0) {
		if (error == ECONNRESET)
			ev |= D_NOTE_CONNRESET;
		else if (error == ETIMEDOUT)
			ev |= D_NOTE_TIMEOUT;
	}
	ev &= kn->kn_sfflags & D_EVFILT_SOCK_ALL;
	kn->kn_fflags = ev;
	if (error != 0) {
		kn->kn_flags |= EV_EOF;
		kn->kn_data = darwin_errno(error);
		return (1);
	}
	kn->kn_data = data;
	/* the level events not delivered yet, and any other */
	return ((ev & ~(kn->kn_hookid & D_EVFILT_SOCK_LEVEL)) != 0);
}

static void
dsock_touch(struct knote *kn, struct kevent *kev, u_long type)
{

	switch (type) {
	case EVENT_REGISTER:
		kn->kn_sfflags = kev->fflags;
		kn->kn_sdata = kev->data;
		break;
	case EVENT_PROCESS:
		*kev = kn->kn_kevent;
		kn->kn_hookid |= kn->kn_fflags & D_EVFILT_SOCK_LEVEL;
		if (kn->kn_flags & EV_CLEAR) {
			kn->kn_data = 0;
			kn->kn_fflags = 0;
		}
		break;
	}
}

static const struct filterops dsock_filtops = {
	.f_isfd = 1,
	.f_attach = dsock_attach,
	.f_detach = dsock_detach,
	.f_event = dsock_event,
	.f_touch = dsock_touch,
};

/* An older kernel has no EVFILT_DARWINSOCK slot: EVFILT_SOCK stays refused. */
void
darwin_sockfilt_init(void)
{
	int error;

	error = kqueue_add_filteropts(EVFILT_DARWINSOCK, &dsock_filtops);
	darwin_sockfilt_ready = error == 0;
	if (error != 0)
		printf("darwin: EVFILT_DARWINSOCK (%d) not registered (%d); "
		    "Darwin's EVFILT_SOCK is refused\n", EVFILT_DARWINSOCK,
		    error);
}

void
darwin_sockfilt_fini(void)
{

	if (darwin_sockfilt_ready)
		(void)kqueue_del_filteropts(EVFILT_DARWINSOCK);
	darwin_sockfilt_ready = false;
}
