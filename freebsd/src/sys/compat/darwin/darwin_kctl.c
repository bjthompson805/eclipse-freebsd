/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Kernel control sockets: socket(PF_SYSTEM 32, SOCK_DGRAM, SYSPROTO_CONTROL
 * 2), xnu bsd/kern/kern_control.c.  A program asks for a control's number by
 * its name (CTLIOCGINFO), connects to it, and then exchanges messages with
 * the kernel.  One control exists here, com.apple.network.statistics (xnu
 * bsd/net/ntstat.c); any other name is ENOENT, as on a kernel without it.
 *
 * Network statistics: a client adds sources (a route, all TCP connections,
 * ...) and asks for their counts.  No source is made here yet, and a client
 * is told so: adding one, and subscribing to the system's counts, is
 * refused with an error message (ENOTSUP), and so is a question about a
 * source it can't have (ENOENT).  A question about all its sources succeeds
 * and has none.  Each kind of request is logged once.
 *
 * symptomsd needs the connection to exist: it stops configuring itself at
 * the first part that fails, and the kernel statistics one fails without it.
 *
 * The socket is an AF_UNIX datagram socket connected to itself, made so
 * before the program has its descriptor: what the kernel sends on it is what
 * the program receives, with FreeBSD's own queueing, kevent, FIONBIO,
 * SO_RCVBUF and close.  Nothing here ever connects a socket a program can
 * already reach.  Marked by so_user_cookie, which no Darwin option reaches.
 * Only send(2) and sendto(2) reach the control: write(2) and sendmsg(2),
 * which NetworkStatistics doesn't use, give the program its own message
 * back.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/capsicum.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/lock.h>
#include <sys/mbuf.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/syscallsubr.h>

#include <compat/darwin/darwin.h>

#define	D_CTLIOCGINFO		0xc0644e03	/* _IOWR('N', 3, ctl_info) */
#define	D_MAX_KCTL_NAME		96
#define	D_AF_SYSTEM		32
#define	D_AF_SYS_CONTROL	2

/* so_user_cookie: made, and connected to the statistics control */
#define	D_KCTL_COOKIE		0x6b63746c	/* 'kctl' */
#define	D_NSTAT_COOKIE		0x6e737461	/* 'nsta' */

#define	D_NSTAT_NAME		"com.apple.network.statistics"
#define	D_NSTAT_ID		1		/* xnu gives them out from 1 */

/* sys/kern_control.h */
struct darwin_ctl_info {
	uint32_t	ctl_id;
	char		ctl_name[D_MAX_KCTL_NAME];
};
_Static_assert(sizeof(struct darwin_ctl_info) == 100, "ctl_info");

struct darwin_sockaddr_ctl {
	uint8_t		sc_len;
	uint8_t		sc_family;
	uint16_t	ss_sysaddr;
	uint32_t	sc_id;
	uint32_t	sc_unit;
	uint32_t	sc_reserved[5];
};
_Static_assert(sizeof(struct darwin_sockaddr_ctl) == 32, "sockaddr_ctl");

/* net/ntstat.h */
#define	D_NSTAT_SUCCESS			0
#define	D_NSTAT_ERROR			1
#define	D_NSTAT_ADD_SRC			1001
#define	D_NSTAT_ADD_ALL_SRCS		1002
#define	D_NSTAT_REM_SRC			1003
#define	D_NSTAT_QUERY_SRC		1004
#define	D_NSTAT_GET_SRC_DESC		1005
#define	D_NSTAT_GET_UPDATE		1007
#define	D_NSTAT_SUBSCRIBE_SYSINFO	1008
#define	D_NSTAT_SRC_REF_ALL		0xffffffffffffffffULL

struct darwin_nstat_hdr {
	uint64_t	context;
	uint32_t	type;
	uint16_t	length;
	uint16_t	flags;
};
_Static_assert(sizeof(struct darwin_nstat_hdr) == 16, "nstat_msg_hdr");

struct darwin_nstat_error {
	struct darwin_nstat_hdr hdr;
	uint32_t	error;
	uint32_t	reserved;
};
_Static_assert(sizeof(struct darwin_nstat_error) == 24, "nstat_msg_error");

/*
 * The longest request: xnu takes 2 KB of parameters after ADD_SRC's 24
 * bytes.  An error's answer carries the request and still fits a client's
 * 4 KB buffer.
 */
#define	D_NSTAT_MAXREQ		(24 + 2048)

/* socket(PF_SYSTEM, SOCK_DGRAM, SYSPROTO_CONTROL) */
int
darwin_kctl_socket(struct thread *td)
{
	struct socket *so;
	struct file *fp;
	int error, fd;

	error = falloc(td, &fp, &fd, 0);
	if (error != 0)
		return (error);
	error = socreate(AF_UNIX, &so, SOCK_DGRAM, 0, td->td_ucred, td);
	if (error == 0 && (error = soconnect2(so, so)) != 0)
		(void)soclose(so);
	if (error != 0) {
		fdclose(td, fp, fd);
		fdrop(fp, td);
		return (error);
	}
	SOCK_LOCK(so);
	so->so_user_cookie = D_KCTL_COOKIE;
	SOCK_UNLOCK(so);
	/* from here on the program can use it */
	finit(fp, FREAD | FWRITE, DTYPE_SOCKET, so, &socketops);
	fdrop(fp, td);
	td->td_retval[0] = fd;
	return (0);
}

/* fd's file when it is a kernel control socket: 0, or ENOIOCTL */
static int
darwin_kctl_get(struct thread *td, int fd, struct file **fpp,
    uint32_t *cookiep)
{
	struct file *fp;
	uint32_t cookie;

	if (getsock(td, fd, &cap_no_rights, &fp) != 0)
		return (ENOIOCTL);
	cookie = ((struct socket *)fp->f_data)->so_user_cookie;
	if (cookie != D_KCTL_COOKIE && cookie != D_NSTAT_COOKIE) {
		fdrop(fp, td);
		return (ENOIOCTL);
	}
	*fpp = fp;
	*cookiep = cookie;
	return (0);
}

/*
 * A control socket's ioctl (darwin_ioctl.c, group 'N'): 0 or an error, or
 * ENOIOCTL when fd isn't one or com isn't CTLIOCGINFO.
 */
int
darwin_kctl_ioctl(struct thread *td, int fd, u_long com, void *uaddr)
{
	static darwin_seen_t seen;
	struct darwin_ctl_info info;
	struct file *fp;
	uint32_t cookie, h;
	size_t i, len;
	int error;

	if (com != D_CTLIOCGINFO)
		return (ENOIOCTL);
	if ((error = darwin_kctl_get(td, fd, &fp, &cookie)) != 0)
		return (error);
	fdrop(fp, td);

	if ((error = copyin(uaddr, &info, sizeof(info))) != 0)
		return (error);
	len = strnlen(info.ctl_name, sizeof(info.ctl_name));
	if (len == 0 || len == sizeof(info.ctl_name))
		return (EINVAL);
	if (strcmp(info.ctl_name, D_NSTAT_NAME) != 0) {
		for (h = 0, i = 0; i < len; i++)
			h = h * 31 + (uint8_t)info.ctl_name[i];
		if (darwin_debug ||
		    darwin_first_seen(seen, h % DARWIN_SEEN_MAX))
			darwin_log("darwin: pid %d (%s): no kernel control "
			    "%s\n", td->td_proc->p_pid, td->td_proc->p_comm,
			    info.ctl_name);
		return (ENOENT);
	}
	info.ctl_id = D_NSTAT_ID;
	return (copyout(&info, uaddr, sizeof(info)));
}

/* connect(2) on a control socket: 0 or an error, ENOIOCTL for any other */
int
darwin_kctl_connect(struct thread *td, int fd, const void *uaddr, size_t len)
{
	struct darwin_sockaddr_ctl sac;
	struct socket *so;
	struct file *fp;
	uint32_t cookie;
	int error;

	if ((error = darwin_kctl_get(td, fd, &fp, &cookie)) != 0)
		return (error);
	so = fp->f_data;

	if (len != sizeof(sac))
		error = EINVAL;
	else
		error = copyin(uaddr, &sac, sizeof(sac));
	if (error == 0) {
		if (sac.sc_family != D_AF_SYSTEM ||
		    sac.ss_sysaddr != D_AF_SYS_CONTROL)
			error = EINVAL;
		else if (sac.sc_id != D_NSTAT_ID)
			error = ENOENT;
	}
	if (error == 0) {
		SOCK_LOCK(so);
		if (so->so_user_cookie == D_KCTL_COOKIE)
			so->so_user_cookie = D_NSTAT_COOKIE;
		else
			error = EISCONN;
		SOCK_UNLOCK(so);
	}
	fdrop(fp, td);
	return (error);
}

/*
 * What a statistics request gets, as nstat_control_send() decides it for a
 * client without sources: 0 for a success message, or the error message's
 * errno (Darwin's numbers: these three are FreeBSD's too, ENOTSUP being
 * EOPNOTSUPP's 45).
 */
static int
darwin_nstat_answer(const uint8_t *req, size_t len)
{
	const struct darwin_nstat_hdr *hdr = (const void *)req;
	uint64_t srcref;

	switch (hdr->type) {
	case D_NSTAT_ADD_SRC:
	case D_NSTAT_ADD_ALL_SRCS:
	case D_NSTAT_SUBSCRIBE_SYSINFO:
		return (EOPNOTSUPP);
	case D_NSTAT_REM_SRC:
	case D_NSTAT_QUERY_SRC:
	case D_NSTAT_GET_SRC_DESC:
	case D_NSTAT_GET_UPDATE:
		if (len < sizeof(*hdr) + sizeof(srcref))
			return (EINVAL);
		memcpy(&srcref, req + sizeof(*hdr), sizeof(srcref));
		if (srcref == D_NSTAT_SRC_REF_ALL &&
		    hdr->type != D_NSTAT_REM_SRC)
			return (0);
		return (ENOENT);
	default:
		return (EINVAL);
	}
}

/* Log a request refused, once for each type and provider. */
static void
darwin_nstat_log(struct thread *td, const uint8_t *req, size_t len, int error)
{
	static darwin_seen_t seen;
	const struct darwin_nstat_hdr *hdr = (const void *)req;
	uint32_t provider = 0;
	size_t off;

	off = hdr->type == D_NSTAT_ADD_SRC ? 16 :
	    hdr->type == D_NSTAT_ADD_ALL_SRCS ? 32 : 0;
	if (off != 0 && len >= off + sizeof(provider))
		memcpy(&provider, req + off, sizeof(provider));
	if (darwin_debug || darwin_first_seen(seen,
	    ((hdr->type % 32) * 16 + provider % 16) % DARWIN_SEEN_MAX))
		darwin_log("darwin: pid %d (%s): network statistics request "
		    "%u, provider %u: error %d\n", td->td_proc->p_pid,
		    td->td_proc->p_comm, hdr->type, provider, error);
}

/*
 * send(2) or sendto(2) on a control socket: the request is read, and its
 * answer queued on the same socket.  ENOIOCTL for any other socket.
 */
int
darwin_kctl_send(struct thread *td, int fd, const void *ubuf, size_t len,
    bool addressed)
{
	struct darwin_nstat_error err;
	struct darwin_nstat_hdr *hdr;
	struct file *fp;
	struct mbuf *m;
	uint32_t cookie;
	size_t total;
	int error;

	if ((error = darwin_kctl_get(td, fd, &fp, &cookie)) != 0)
		return (error);
	if (cookie != D_NSTAT_COOKIE)
		error = ENOTCONN;
	else if (addressed)
		error = EISCONN;
	else if (len < sizeof(*hdr))
		error = EINVAL;
	else if (len > D_NSTAT_MAXREQ)
		error = EMSGSIZE;
	if (error != 0)
		goto out;

	/* one contiguous mbuf: an error message, then the request */
	total = sizeof(err) + len;
	m = m_get2(total, M_WAITOK, MT_DATA, M_PKTHDR);
	if (m == NULL) {
		error = ENOBUFS;
		goto out;
	}
	error = copyin(ubuf, mtod(m, char *) + sizeof(err), len);
	if (error != 0) {
		m_freem(m);
		goto out;
	}
	hdr = (struct darwin_nstat_hdr *)(mtod(m, char *) + sizeof(err));
	if (hdr->length != len) {
		/* as xnu does for clients that don't set it */
		hdr->length = len;
		hdr->flags = 0;
	}

	memset(&err, 0, sizeof(err));
	err.hdr.context = hdr->context;
	err.error = darwin_nstat_answer((uint8_t *)hdr, len);
	if (err.error != 0) {
		darwin_nstat_log(td, (uint8_t *)hdr, len, err.error);
		err.hdr.type = D_NSTAT_ERROR;
	} else {
		/* the header alone: success, and no more to ask for */
		err.hdr.type = D_NSTAT_SUCCESS;
		total = sizeof(err.hdr);
	}
	err.hdr.length = total;
	memcpy(mtod(m, char *), &err, MIN(total, sizeof(err)));
	m->m_len = m->m_pkthdr.len = total;

	/* consumes m; never waits for room (ENOBUFS) */
	error = sosend(fp->f_data, NULL, NULL, m, NULL, 0, td);
	if (error == 0)
		td->td_retval[0] = len;
out:
	fdrop(fp, td);
	return (error);
}
