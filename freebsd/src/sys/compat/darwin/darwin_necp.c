/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * NECP clients (xnu bsd/net/necp_client.c): how Network.framework, and so
 * CFNetwork and mDNSResponder, learn whether and over which interface a
 * connection can go.  necp_open (501) makes a client fd; necp_client_action
 * (502) adds clients, each with its parameters (TLVs: remote address or
 * endpoint, bound interface, required or prohibited interface types,
 * flags), and copies out each client's result (TLVs: flags, client ID,
 * policy result, interface index, MTU, gateway, interface).  The fd is
 * readable (poll, kqueue EVFILT_READ) while some client has a result not
 * yet read; COPY_UPDATED_RESULT with a null client ID takes the first.
 *
 * Flows: ADD_FLOW registers a socket flow under a client (a new ID, a
 * flow's: bit 0 of byte 9 set), REMOVE_FLOW drops it, and a flow's ID
 * names its client for the COPY actions.  SO_NECP_CLIENTUUID ties a
 * socket to a flow (darwin_necp_sock_register), and when it connects the
 * flow is assigned (darwin_necp_sock_assign): the result then carries a
 * FLOW TLV with the flow's ID, flags (assigned, viable), interface and
 * local and remote endpoints, and the fd is readable again.
 * Network.framework waits for that before it calls a socket connected.
 *
 * There are no NECP policies here (necp_session_*, 522/523, aren't
 * implemented), no network agents or Skywalk nexuses.  A result is
 * FreeBSD's routing table's answer, as xnu's is with no policy matching:
 *  - the interface: the bound one (NECP_CLIENT_PARAMETER_BOUND_INTERFACE),
 *    or the route to the remote address, or the default route (IPv4,
 *    then IPv6) when there is none; it must be up, and of a functional
 *    type (loopback for IFF_LOOPBACK, wired otherwise) not prohibited and
 *    the required one if one is;
 *  - flags: SATISFIED with an interface (a listener always is); HAS_IPV4,
 *    HAS_IPV6 when the default route of that family uses the interface;
 *    IS_LOCAL|IS_DIRECT for one of this host's addresses, IS_DIRECT for an
 *    on-link one;
 *  - the IPv4 default route's gateway, the route's MTU.
 * Results are worked out again when an address, a link state, an
 * interface or a route changes, and the clients whose result changed are
 * unread again.
 * COPY_INTERFACE gives an interface's details (name, index, functional
 * type, MTU, IPv4 netmask and broadcast, multicast, routable flags).
 * UPDATE_CACHE (TFO/ECN heuristics) is accepted and dropped; AGENT_USE
 * finds no agent; COPY_ROUTE_STATISTICS is zeros.  Other actions, and
 * observer fds, are refused and logged.  Interface generations are 1:
 * nothing here tells a replaced interface from the old one but its index.
 *
 * necp_match_policy (460) answers the same question for a parameter list
 * without a client: routing result NONE and the routed interface index.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/event.h>
#include <sys/eventhandler.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/jail.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/selinfo.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/stat.h>
#include <sys/taskqueue.h>
#include <sys/user.h>

#include <net/if.h>
#include <net/if_var.h>
#include <net/if_dl.h>
#include <net/route.h>
#include <net/route/nhop.h>
#include <net/route/route_ctl.h>
#include <net/vnet.h>
#include <netinet/in.h>
#include <netinet/in_fib.h>
#include <netinet/in_var.h>
#include <netinet6/in6_fib.h>

#include <compat/darwin/darwin.h>

static MALLOC_DEFINE(M_DARWIN_NECP, "darwin_necp", "Darwin NECP clients");

/* bsd/net/necp.h */
#define	NECP_OPEN_FLAG_OBSERVER		0x01
#define	NECP_OPEN_FLAG_PUSH_OBSERVER	0x04

#define	NECP_CLIENT_ACTION_ADD			1
#define	NECP_CLIENT_ACTION_REMOVE		2
#define	NECP_CLIENT_ACTION_COPY_PARAMETERS	3
#define	NECP_CLIENT_ACTION_COPY_RESULT		4
#define	NECP_CLIENT_ACTION_AGENT_USE		12
#define	NECP_CLIENT_ACTION_COPY_INTERFACE	9
#define	NECP_CLIENT_ACTION_COPY_ROUTE_STATISTICS 11
#define	NECP_CLIENT_ACTION_UPDATE_CACHE		14
#define	NECP_CLIENT_ACTION_ADD_FLOW		17
#define	NECP_CLIENT_ACTION_REMOVE_FLOW		18
#define	NECP_CLIENT_ACTION_COPY_UPDATED_RESULT	16
#define	NECP_CLIENT_ACTION_COPY_UPDATED_RESULT_FINAL 26

/*
 * 2048 in macOS 27.2's kernel (1024 in older ones).  Network.framework
 * doesn't report a refused client: a request with a long URL, such as the
 * page after Google's password one, never ended.
 */
#define	NECP_MAX_CLIENT_PARAMETERS_SIZE	2048
#define	NECP_BASE_CLIENT_RESULT_SIZE	1024
#define	NECP_COPY_MAX			8192	/* result + flows */

#define	NECP_CLIENT_PARAMETER_BOUND_INTERFACE	9	/* string */
#define	NECP_CLIENT_PARAMETER_REMOTE_ADDRESS	13	/* policy_condition_addr */
#define	NECP_CLIENT_PARAMETER_PROHIBIT_INTERFACE 100	/* string */
#define	NECP_CLIENT_PARAMETER_PROHIBIT_IF_TYPE	101	/* uint8_t */
#define	NECP_CLIENT_PARAMETER_REQUIRE_IF_TYPE	111	/* uint8_t */
#define	NECP_CLIENT_PARAMETER_REMOTE_ENDPOINT	201	/* client_endpoint */
#define	NECP_CLIENT_PARAMETER_FLAGS		250	/* uint32_t */
#define	NECP_CLIENT_PARAMETER_FLAG_LISTENER	0x0008

#define	NECP_CLIENT_RESULT_CLIENT_ID		1
#define	NECP_CLIENT_RESULT_POLICY_RESULT	2
#define	NECP_CLIENT_RESULT_INTERFACE_INDEX	5
#define	NECP_CLIENT_RESULT_FLAGS		7
#define	NECP_CLIENT_RESULT_INTERFACE		8
#define	NECP_CLIENT_RESULT_EFFECTIVE_MTU	10
#define	NECP_CLIENT_RESULT_GATEWAY		212

#define	NECP_CLIENT_RESULT_FLAG_IS_LOCAL	0x0001
#define	NECP_CLIENT_RESULT_FLAG_IS_DIRECT	0x0002
#define	NECP_CLIENT_RESULT_FLAG_HAS_IPV4	0x0004
#define	NECP_CLIENT_RESULT_FLAG_HAS_IPV6	0x0008
#define	NECP_CLIENT_RESULT_FLAG_SATISFIED	0x0020

#define	NECP_INTERFACE_FLAG_HAS_NETMASK		0x0080
#define	NECP_INTERFACE_FLAG_HAS_BROADCAST	0x0100
#define	NECP_INTERFACE_FLAG_SUPPORTS_MULTICAST	0x0200
#define	NECP_INTERFACE_FLAG_IPV4_ROUTABLE	0x1000
#define	NECP_INTERFACE_FLAG_IPV6_ROUTABLE	0x2000

#define	NECP_KERNEL_POLICY_RESULT_NONE		0

/* net/if.h: IFRTYPE_FUNCTIONAL_* */
#define	D_IFRTYPE_FUNCTIONAL_LOOPBACK	1
#define	D_IFRTYPE_FUNCTIONAL_WIRED	2

#define	D_AF_INET6		30
#define	D_IFXNAMSIZ		(IFNAMSIZ + 8)
#define	D_IFNET_SIGNATURELEN	20
#define	D_NECP_MAX_NETAGENTS	16
#define	D_NAT64_MAX_NUM_PREFIXES 4

struct necp_tlv_header {
	uint8_t		type;
	uint32_t	length;
} __packed;

/* Darwin's sockaddrs: the same as FreeBSD's but AF_INET6's number. */
union necp_sockaddr {
	struct sockaddr		sa;
	struct sockaddr_in	sin;
	struct sockaddr_in6	sin6;
};

struct necp_client_endpoint {
	union necp_sockaddr u;
};

struct necp_policy_condition_addr {
	uint8_t		prefix;
	union necp_sockaddr address;
} __packed;

struct necp_client_result_interface {
	uint32_t	generation;
	uint32_t	index;
};

struct necp_interface_signature {
	uint8_t		signature[D_IFNET_SIGNATURELEN];
	uint8_t		signature_len;
};

struct necp_interface_details {
	char		name[D_IFXNAMSIZ];
	uint32_t	index;
	uint32_t	generation;
	uint32_t	functional_type;
	uint32_t	delegate_index;
	uint32_t	flags;
	uint32_t	mtu;
	struct necp_interface_signature ipv4_signature;
	struct necp_interface_signature ipv6_signature;
	uint32_t	ipv4_netmask;
	uint32_t	ipv4_broadcast;
	uint32_t	tso_max_segment_size_v4;
	uint32_t	tso_max_segment_size_v6;
	uint32_t	hwcsum_flags;
	uint8_t		radio_type;
	uint8_t		radio_channel;
	uint8_t		l4s_mode;
};
CTASSERT(sizeof(struct necp_interface_details) == 116);

struct necp_stat_counts {
	uint64_t	counts64[4];
	uint32_t	counts32[9];
} __aligned(8);
CTASSERT(sizeof(struct necp_stat_counts) == 72);

struct necp_agent_use_parameters {
	uint8_t		agent_uuid[16];
	uint64_t	out_use_count;
};

struct necp_policy_condition_agent_type {
	char		agent_domain[32];
	char		agent_type[32];
};

struct ipv6_prefix_d {
	struct in6_addr	ipv6_prefix;
	uint32_t	prefix_len;
};

struct necp_aggregate_result {
	uint32_t	routing_result;
	uint32_t	routing_result_parameter;
	uint32_t	filter_control_unit;
	uint32_t	flow_divert_aggregate_unit;
	u_int		routed_interface_index;
	uint32_t	policy_id;
	uint32_t	skip_policy_id;
	uint8_t		netagents[D_NECP_MAX_NETAGENTS][16];
	uint32_t	netagent_use_flags[D_NECP_MAX_NETAGENTS];
	struct necp_policy_condition_agent_type
			remove_netagent_types[4];
	struct ipv6_prefix_d nat64_prefixes[D_NAT64_MAX_NUM_PREFIXES];
	uint8_t		mss_recommended;
};

/*
 * A socket tied to a flow (SO_NECP_CLIENTUUID): known by its address and
 * generation (so_gencnt, never reused), never followed; assigned when it
 * connects (xnu necp_client_assign_from_socket).
 */
struct necp_sockflow {
	TAILQ_ENTRY(necp_sockflow) link;
	const void	*so;
	so_gen_t	gen;
	bool		assigned;
	uint32_t	ifindex;
	struct necp_client_endpoint local, remote;	/* Darwin's form */
};

/* A flow registration (ADD_FLOW): an ID a socket flow is known by. */
struct necp_flowreg {
	TAILQ_ENTRY(necp_flowreg) link;
	TAILQ_HEAD(, necp_sockflow) socks;
	uint8_t		id[16];		/* bit 0 of byte 9 set: a flow's */
	uint16_t	flags;
	bool		read;		/* its flows' results copied out */
};

struct necp_client {
	TAILQ_ENTRY(necp_client) link;
	TAILQ_HEAD(, necp_flowreg) flows;
	uint8_t		id[16];
	uint8_t		*params;
	uint32_t	plen;
	uint8_t		result[NECP_BASE_CLIENT_RESULT_SIZE];
	uint32_t	rlen;
	bool		read;		/* the result was copied out */
};

struct necp_fd {
	struct mtx	mtx;
	TAILQ_HEAD(, necp_client) clients;
	struct selinfo	si;
	struct vnet	*vnet;
	int		fib;
	pid_t		pid;		/* its process (a socket's must match) */
	LIST_ENTRY(necp_fd) all;
};

static struct mtx necp_all_mtx;
MTX_SYSINIT(darwin_necp_all, &necp_all_mtx, "darwin necp fds", MTX_DEF);
static LIST_HEAD(, necp_fd) necp_all = LIST_HEAD_INITIALIZER(necp_all);

/* What the parameters ask for. */
struct necp_parsed {
	union necp_sockaddr remote;	/* FreeBSD's family; 0 when none */
	char		bound[IFNAMSIZ];
	char		prohibit_if[4][IFNAMSIZ];
	int		nprohibit_if;
	uint8_t		prohibit_type[4];
	int		nprohibit_type;
	uint8_t		require_type;
	uint32_t	flags;
};

/* The routing answer for a client. */
struct necp_route {
	u_int		ifindex;
	uint32_t	flags;
	uint32_t	mtu;
	struct sockaddr_in gw4;		/* sin_len 0: none */
};

static fo_poll_t	necp_fo_poll;
static fo_kqfilter_t	necp_fo_kqfilter;
static fo_stat_t	necp_fo_stat;
static fo_close_t	necp_fo_close;
static fo_fill_kinfo_t	necp_fo_fill_kinfo;

static const struct fileops necp_fileops = {
	.fo_read = invfo_rdwr,
	.fo_write = invfo_rdwr,
	.fo_truncate = invfo_truncate,
	.fo_ioctl = invfo_ioctl,
	.fo_poll = necp_fo_poll,
	.fo_kqfilter = necp_fo_kqfilter,
	.fo_stat = necp_fo_stat,
	.fo_close = necp_fo_close,
	.fo_chmod = invfo_chmod,
	.fo_chown = invfo_chown,
	.fo_sendfile = invfo_sendfile,
	.fo_fill_kinfo = necp_fo_fill_kinfo,
	.fo_flags = DFLAG_PASSABLE,
};

static void
necp_log(struct thread *td, const char *what, u_int n)
{
	static struct timeval last;
	static int count;

	if (ppsratecheck(&last, &count, 20))
		darwin_log("darwin: pid %d (%s): %s %u not implemented\n",
		    td->td_proc->p_pid, td->td_proc->p_comm, what, n);
}

/* ---- parameters ---- */

/* Darwin's sockaddr at p (len bytes) as FreeBSD's, if it is an address. */
static bool
necp_sockaddr_in(union necp_sockaddr *out, const void *p, size_t len)
{
	union necp_sockaddr sa;

	memset(&sa, 0, sizeof(sa));
	memcpy(&sa, p, MIN(len, sizeof(sa)));
	if (sa.sa.sa_family == AF_INET && sa.sa.sa_len >= sizeof(sa.sin)) {
		*out = sa;
		out->sin.sin_len = sizeof(sa.sin);
		return (true);
	}
	if (sa.sa.sa_family == D_AF_INET6 && sa.sa.sa_len >= sizeof(sa.sin6)) {
		*out = sa;
		out->sin6.sin6_family = AF_INET6;
		out->sin6.sin6_len = sizeof(sa.sin6);
		return (true);
	}
	return (false);
}

static void
necp_parse(const uint8_t *p, uint32_t len, struct necp_parsed *pp)
{
	struct necp_tlv_header h;
	const uint8_t *v;
	uint32_t off = 0;
	size_t n;

	memset(pp, 0, sizeof(*pp));
	while (off + sizeof(h) <= len) {
		memcpy(&h, p + off, sizeof(h));
		if (h.length > len - off - sizeof(h))
			break;
		v = p + off + sizeof(h);
		off += sizeof(h) + h.length;
		if (h.length == 0)
			continue;
		switch (h.type) {
		case NECP_CLIENT_PARAMETER_BOUND_INTERFACE:
			n = MIN(h.length, sizeof(pp->bound) - 1);
			memcpy(pp->bound, v, n);
			pp->bound[n] = '\0';
			break;
		case NECP_CLIENT_PARAMETER_PROHIBIT_INTERFACE:
			if (pp->nprohibit_if < nitems(pp->prohibit_if)) {
				n = MIN(h.length, IFNAMSIZ - 1);
				memcpy(pp->prohibit_if[pp->nprohibit_if], v, n);
				pp->prohibit_if[pp->nprohibit_if++][n] = '\0';
			}
			break;
		case NECP_CLIENT_PARAMETER_REMOTE_ADDRESS:
			if (h.length >= sizeof(struct necp_policy_condition_addr))
				(void)necp_sockaddr_in(&pp->remote, v + 1,
				    h.length - 1);
			break;
		case NECP_CLIENT_PARAMETER_REMOTE_ENDPOINT:
			(void)necp_sockaddr_in(&pp->remote, v, h.length);
			break;
		case NECP_CLIENT_PARAMETER_PROHIBIT_IF_TYPE:
			if (pp->nprohibit_type < nitems(pp->prohibit_type))
				pp->prohibit_type[pp->nprohibit_type++] = v[0];
			break;
		case NECP_CLIENT_PARAMETER_REQUIRE_IF_TYPE:
			if (pp->require_type == 0)
				pp->require_type = v[0];
			break;
		case NECP_CLIENT_PARAMETER_FLAGS:
			if (h.length >= sizeof(uint32_t))
				memcpy(&pp->flags, v, sizeof(uint32_t));
			break;
		}
	}
}

/* ---- the routing answer ---- */

/* Also SIOCGIFFUNCTIONALTYPE's answer (darwin_ifioctl.c) */
uint32_t
darwin_if_functional_type(bool loopback)
{

	return (loopback ? D_IFRTYPE_FUNCTIONAL_LOOPBACK :
	    D_IFRTYPE_FUNCTIONAL_WIRED);
}

static uint32_t
necp_functional_type(if_t ifp)
{

	return (darwin_if_functional_type(
	    (if_getflags(ifp) & IFF_LOOPBACK) != 0));
}

static bool
necp_if_allowed(if_t ifp, const struct necp_parsed *pp)
{
	uint32_t ft;
	int i;

	if ((if_getflags(ifp) & IFF_UP) == 0)
		return (false);
	ft = necp_functional_type(ifp);
	if (pp->require_type != 0 && pp->require_type != ft)
		return (false);
	for (i = 0; i < pp->nprohibit_type; i++)
		if (pp->prohibit_type[i] == ft)
			return (false);
	for (i = 0; i < pp->nprohibit_if; i++)
		if (strcmp(pp->prohibit_if[i], if_name(ifp)) == 0)
			return (false);
	return (true);
}

/*
 * A route packets can take: not a reject or blackhole one (FreeBSD's
 * ::/96 reject route on lo0 is what a lookup of :: finds without an IPv6
 * default route).
 */
static bool
necp_nh_usable(const struct nhop_object *nh)
{

	return (nh != NULL &&
	    (nh->nh_flags & (NHF_REJECT | NHF_BLACKHOLE)) == 0);
}

/* The default route of a family, if it goes out ifp (any if NULL). */
static struct nhop_object *
necp_default_nh(int fib, int af, if_t ifp)
{
	struct nhop_object *nh;
	struct in_addr any4 = { INADDR_ANY };

	if (af == AF_INET)
		nh = fib4_lookup(fib, any4, 0, NHR_NONE, 0);
	else
		nh = fib6_lookup(fib, &in6addr_any, 0, NHR_NONE, 0);
	if (!necp_nh_usable(nh) || (ifp != NULL && nh->nh_ifp != ifp))
		return (NULL);
	return (nh);
}

/* In the fd's vnet, in the net epoch. */
static void
necp_route(int fib, const struct necp_parsed *pp, struct necp_route *r)
{
	struct nhop_object *nh = NULL;
	if_t ifp = NULL;

	NET_EPOCH_ASSERT();
	memset(r, 0, sizeof(*r));
	if (pp->bound[0] != '\0') {
		ifp = ifunit(pp->bound);
	} else if (pp->remote.sa.sa_family == AF_INET) {
		nh = fib4_lookup(fib, pp->remote.sin.sin_addr, 0, NHR_NONE, 0);
	} else if (pp->remote.sa.sa_family == AF_INET6) {
		nh = fib6_lookup(fib, &pp->remote.sin6.sin6_addr,
		    pp->remote.sin6.sin6_scope_id, NHR_NONE, 0);
	} else {
		if ((nh = necp_default_nh(fib, AF_INET, NULL)) == NULL)
			nh = necp_default_nh(fib, AF_INET6, NULL);
	}
	if (!necp_nh_usable(nh))
		nh = NULL;
	if (nh != NULL)
		ifp = nh->nh_ifp;
	if (ifp != NULL && !necp_if_allowed(ifp, pp))
		ifp = NULL;

	if (ifp != NULL) {
		r->ifindex = if_getindex(ifp);
		r->flags |= NECP_CLIENT_RESULT_FLAG_SATISFIED;
		r->mtu = nh != NULL && nh->nh_mtu != 0 ? nh->nh_mtu :
		    if_getmtu(ifp);
		if (pp->remote.sa.sa_family != 0) {
			/* xnu compares the address without the port */
			union necp_sockaddr addr = pp->remote;

			if (addr.sa.sa_family == AF_INET)
				addr.sin.sin_port = 0;
			else
				addr.sin6.sin6_port = 0;
			if (ifa_ifwithaddr_check(&addr.sa))
				r->flags |= NECP_CLIENT_RESULT_FLAG_IS_LOCAL |
				    NECP_CLIENT_RESULT_FLAG_IS_DIRECT;
			else if (nh != NULL &&
			    (nh->nh_flags & NHF_GATEWAY) == 0 &&
			    (if_getflags(ifp) & IFF_POINTOPOINT) == 0)
				r->flags |= NECP_CLIENT_RESULT_FLAG_IS_DIRECT;
		}
		if ((nh = necp_default_nh(fib, AF_INET, ifp)) != NULL) {
			r->flags |= NECP_CLIENT_RESULT_FLAG_HAS_IPV4;
			if ((nh->nh_flags & NHF_GATEWAY) != 0 &&
			    nh->gw_sa.sa_family == AF_INET) {
				r->gw4 = nh->gw4_sa;
				memset(r->gw4.sin_zero, 0, sizeof(r->gw4.sin_zero));
			}
		}
		if (necp_default_nh(fib, AF_INET6, ifp) != NULL)
			r->flags |= NECP_CLIENT_RESULT_FLAG_HAS_IPV6;
	}
	/* xnu: listeners are valid unless dropped */
	if ((pp->flags & NECP_CLIENT_PARAMETER_FLAG_LISTENER) != 0)
		r->flags |= NECP_CLIENT_RESULT_FLAG_SATISFIED;
}

static uint8_t *
necp_tlv(uint8_t *cur, const uint8_t *end, uint8_t type, uint32_t len,
    const void *v)
{
	struct necp_tlv_header h = { .type = type, .length = len };

	if (cur == NULL || (size_t)(end - cur) < sizeof(h) + len)
		return (NULL);
	memcpy(cur, &h, sizeof(h));
	memcpy(cur + sizeof(h), v, len);
	return (cur + sizeof(h) + len);
}

/*
 * c's result, worked out again (fd locked); true if it changed, and then
 * it is unread.
 */
static bool
necp_client_update(struct necp_fd *f, struct necp_client *c)
{
	struct epoch_tracker et;
	struct necp_parsed pp;
	struct necp_route r;
	struct necp_client_result_interface ri;
	struct necp_client_endpoint gw;
	uint8_t buf[NECP_BASE_CLIENT_RESULT_SIZE], *cur, *end;
	uint32_t policy = NECP_KERNEL_POLICY_RESULT_NONE;
	uint32_t len;

	mtx_assert(&f->mtx, MA_OWNED);
	necp_parse(c->params, c->plen, &pp);
	CURVNET_SET(f->vnet);
	NET_EPOCH_ENTER(et);
	necp_route(f->fib, &pp, &r);
	NET_EPOCH_EXIT(et);
	CURVNET_RESTORE();

	cur = buf;
	end = buf + sizeof(buf);
	cur = necp_tlv(cur, end, NECP_CLIENT_RESULT_FLAGS, sizeof(r.flags),
	    &r.flags);
	cur = necp_tlv(cur, end, NECP_CLIENT_RESULT_CLIENT_ID, sizeof(c->id),
	    c->id);
	cur = necp_tlv(cur, end, NECP_CLIENT_RESULT_POLICY_RESULT,
	    sizeof(policy), &policy);
	if (r.ifindex != 0) {
		cur = necp_tlv(cur, end, NECP_CLIENT_RESULT_INTERFACE_INDEX,
		    sizeof(uint32_t), &r.ifindex);
		cur = necp_tlv(cur, end, NECP_CLIENT_RESULT_EFFECTIVE_MTU,
		    sizeof(r.mtu), &r.mtu);
	}
	if (r.gw4.sin_len != 0) {
		memset(&gw, 0, sizeof(gw));
		gw.u.sin = r.gw4;
		cur = necp_tlv(cur, end, NECP_CLIENT_RESULT_GATEWAY,
		    sizeof(gw), &gw);
	}
	if (r.ifindex != 0) {
		ri.generation = 1;
		ri.index = r.ifindex;
		cur = necp_tlv(cur, end, NECP_CLIENT_RESULT_INTERFACE,
		    sizeof(ri), &ri);
	}
	KASSERT(cur != NULL, ("necp result overflow"));
	len = cur - buf;
	if (len == c->rlen && memcmp(buf, c->result, len) == 0)
		return (false);
	memcpy(c->result, buf, len);
	c->rlen = len;
	c->read = false;
	return (true);
}

/* Its result, or one of its flows', not yet copied out (xnu: unread). */
static bool
necp_client_unread(const struct necp_client *c)
{
	const struct necp_flowreg *fr;

	if (!c->read)
		return (true);
	TAILQ_FOREACH(fr, &c->flows, link)
		if (!fr->read)
			return (true);
	return (false);
}

static bool
necp_fd_unread(struct necp_fd *f)
{
	struct necp_client *c;

	mtx_assert(&f->mtx, MA_OWNED);
	TAILQ_FOREACH(c, &f->clients, link)
		if (necp_client_unread(c))
			return (true);
	return (false);
}

/*
 * A flow registration's assigned socket flows as xnu's
 * necp_client_fillout_flow_tlvs writes them: per flow a FLOW TLV holding
 * FLOW_ID, FLAGS (assigned, viable), INTERFACE (generation 0), then the
 * assignment necp_client_assign_from_socket makes (flow index 0, local
 * and remote endpoints).  Stops where end leaves no room for another.
 */
#define	NECP_CLIENT_RESULT_FLOW			11
#define	NECP_CLIENT_RESULT_FLOW_ID		16
#define	NECP_CLIENT_RESULT_NEXUS_PORT_FLOW_INDEX 103
#define	NECP_CLIENT_RESULT_LOCAL_ENDPOINT	200
#define	NECP_CLIENT_RESULT_REMOTE_ENDPOINT	201
#define	NECP_CLIENT_RESULT_FLAG_FLOW_ASSIGNED	0x0040
#define	NECP_CLIENT_RESULT_FLAG_FLOW_VIABLE	0x0080
#define	NECP_FLOW_TLV_INNER	((5 + 16) + (5 + 4) + (5 + 8) + (5 + 4) + \
	2 * (5 + sizeof(struct necp_client_endpoint)))

static uint8_t *
necp_flow_tlvs(uint8_t *cur, const uint8_t *end, const struct necp_flowreg *fr)
{
	struct necp_tlv_header h;
	struct necp_client_result_interface ri;
	const struct necp_sockflow *sf;
	uint32_t flags, idx = 0;

	TAILQ_FOREACH(sf, &fr->socks, link) {
		if (!sf->assigned)
			continue;
		if ((size_t)(end - cur) < sizeof(h) + NECP_FLOW_TLV_INNER)
			break;
		h.type = NECP_CLIENT_RESULT_FLOW;
		h.length = NECP_FLOW_TLV_INNER;
		memcpy(cur, &h, sizeof(h));
		cur += sizeof(h);
		flags = NECP_CLIENT_RESULT_FLAG_FLOW_ASSIGNED;
		if (sf->ifindex != 0)
			flags |= NECP_CLIENT_RESULT_FLAG_FLOW_VIABLE;
		ri.generation = 0;
		ri.index = sf->ifindex;
		cur = necp_tlv(cur, end, NECP_CLIENT_RESULT_FLOW_ID,
		    sizeof(fr->id), fr->id);
		cur = necp_tlv(cur, end, NECP_CLIENT_RESULT_FLAGS,
		    sizeof(flags), &flags);
		cur = necp_tlv(cur, end, NECP_CLIENT_RESULT_INTERFACE,
		    sizeof(ri), &ri);
		cur = necp_tlv(cur, end,
		    NECP_CLIENT_RESULT_NEXUS_PORT_FLOW_INDEX, sizeof(idx), &idx);
		cur = necp_tlv(cur, end, NECP_CLIENT_RESULT_LOCAL_ENDPOINT,
		    sizeof(sf->local), &sf->local);
		cur = necp_tlv(cur, end, NECP_CLIENT_RESULT_REMOTE_ENDPOINT,
		    sizeof(sf->remote), &sf->remote);
	}
	return (cur);
}

static void
necp_fd_wakeup(struct necp_fd *f)
{

	mtx_assert(&f->mtx, MA_OWNED);
	selwakeuppri(&f->si, PZERO);
	KNOTE_LOCKED(&f->si.si_note, 0);
}

/* ---- updates: addresses, links, interfaces and routes change ---- */

static struct task necp_update_task;
static eventhandler_tag necp_addr_tag, necp_link_tag, necp_arrival_tag,
    necp_departure_tag;
static struct rib_subscription *necp_rib4, *necp_rib6;

static void
necp_update_all(void *arg __unused, int pending __unused)
{
	struct necp_fd *f;
	struct necp_client *c;
	bool changed;

	mtx_lock(&necp_all_mtx);
	LIST_FOREACH(f, &necp_all, all) {
		mtx_lock(&f->mtx);
		changed = false;
		TAILQ_FOREACH(c, &f->clients, link)
			changed |= necp_client_update(f, c);
		if (changed)
			necp_fd_wakeup(f);
		mtx_unlock(&f->mtx);
	}
	mtx_unlock(&necp_all_mtx);
}

static void
necp_changed(void)
{

	taskqueue_enqueue(taskqueue_thread, &necp_update_task);
}

static void
necp_addr_event(void *arg __unused, if_t ifp __unused,
    struct ifaddr *ifa __unused, int event __unused)
{

	necp_changed();
}

static void
necp_link_event(void *arg __unused, if_t ifp __unused, int state __unused)
{

	necp_changed();
}

static void
necp_if_event(void *arg __unused, if_t ifp __unused)
{

	necp_changed();
}

static void
necp_rib_event(struct rib_head *rnh __unused, struct rib_cmd_info *rc __unused,
    void *arg __unused)
{

	necp_changed();
}

void
darwin_necp_init(void)
{

	TASK_INIT(&necp_update_task, 0, necp_update_all, NULL);
	necp_addr_tag = EVENTHANDLER_REGISTER(ifaddr_event_ext,
	    necp_addr_event, NULL, EVENTHANDLER_PRI_ANY);
	necp_link_tag = EVENTHANDLER_REGISTER(ifnet_link_event,
	    necp_link_event, NULL, EVENTHANDLER_PRI_ANY);
	necp_arrival_tag = EVENTHANDLER_REGISTER(ifnet_arrival_event,
	    necp_if_event, NULL, EVENTHANDLER_PRI_ANY);
	necp_departure_tag = EVENTHANDLER_REGISTER(ifnet_departure_event,
	    necp_if_event, NULL, EVENTHANDLER_PRI_ANY);
	/* the host's routes (the Apple jail shares its stack) */
	CURVNET_SET(vnet0);
	necp_rib4 = rib_subscribe(RT_DEFAULT_FIB, AF_INET, necp_rib_event,
	    NULL, RIB_NOTIFY_DELAYED, true);
	necp_rib6 = rib_subscribe(RT_DEFAULT_FIB, AF_INET6, necp_rib_event,
	    NULL, RIB_NOTIFY_DELAYED, true);
	CURVNET_RESTORE();
}

/* No fd is left (darwin.ko unloads only without Darwin processes). */
void
darwin_necp_fini(void)
{

	EVENTHANDLER_DEREGISTER(ifaddr_event_ext, necp_addr_tag);
	EVENTHANDLER_DEREGISTER(ifnet_link_event, necp_link_tag);
	EVENTHANDLER_DEREGISTER(ifnet_arrival_event, necp_arrival_tag);
	EVENTHANDLER_DEREGISTER(ifnet_departure_event, necp_departure_tag);
	CURVNET_SET(vnet0);
	if (necp_rib4 != NULL)
		rib_unsubscribe(necp_rib4);
	if (necp_rib6 != NULL)
		rib_unsubscribe(necp_rib6);
	CURVNET_RESTORE();
	NET_EPOCH_WAIT();
	NET_EPOCH_DRAIN_CALLBACKS();
	taskqueue_drain(taskqueue_thread, &necp_update_task);
}

/* ---- the fd ---- */

static int
necp_fo_poll(struct file *fp, int events, struct ucred *cred __unused,
    struct thread *td)
{
	struct necp_fd *f = fp->f_data;
	int revents = 0;

	mtx_lock(&f->mtx);
	if ((events & (POLLIN | POLLRDNORM)) != 0) {
		if (necp_fd_unread(f))
			revents = events & (POLLIN | POLLRDNORM);
		else
			selrecord(td, &f->si);
	}
	mtx_unlock(&f->mtx);
	return (revents);
}

static void
necp_filt_detach(struct knote *kn)
{
	struct necp_fd *f = kn->kn_hook;

	knlist_remove(&f->si.si_note, kn, 0);
}

static int
necp_filt_read(struct knote *kn, long hint __unused)
{
	struct necp_fd *f = kn->kn_hook;

	mtx_assert(&f->mtx, MA_OWNED);
	return (necp_fd_unread(f));
}

static const struct filterops necp_read_filtops = {
	.f_isfd = 1,
	.f_detach = necp_filt_detach,
	.f_event = necp_filt_read,
};

static int
necp_fo_kqfilter(struct file *fp, struct knote *kn)
{
	struct necp_fd *f = fp->f_data;

	if (kn->kn_filter != EVFILT_READ)
		return (EINVAL);
	kn->kn_fop = &necp_read_filtops;
	kn->kn_hook = f;
	knlist_add(&f->si.si_note, kn, 0);
	return (0);
}

static int
necp_fo_stat(struct file *fp __unused, struct stat *sb,
    struct ucred *cred __unused)
{

	memset(sb, 0, sizeof(*sb));
	return (0);
}

static int
necp_fo_fill_kinfo(struct file *fp __unused, struct kinfo_file *kif,
    struct filedesc *fdp __unused)
{

	kif->kf_type = KF_TYPE_UNKNOWN;
	return (0);
}

static u_int necp_nsockflows;	/* sockets tied to flows, anywhere */

static struct necp_flowreg *
necp_flowreg_alloc(void)
{
	struct necp_flowreg *fr;

	fr = malloc(sizeof(*fr), M_DARWIN_NECP, M_WAITOK | M_ZERO);
	TAILQ_INIT(&fr->socks);
	/* xnu necp_generate_client_id: random, bit 0 of byte 9 a flow's */
	arc4random_buf(fr->id, sizeof(fr->id));
	fr->id[9] |= 0x01;
	return (fr);
}

static void
necp_flowreg_free(struct necp_flowreg *fr)
{
	struct necp_sockflow *sf;

	while ((sf = TAILQ_FIRST(&fr->socks)) != NULL) {
		TAILQ_REMOVE(&fr->socks, sf, link);
		atomic_subtract_int(&necp_nsockflows, 1);
		free(sf, M_DARWIN_NECP);
	}
	free(fr, M_DARWIN_NECP);
}

static void
necp_client_free(struct necp_client *c)
{
	struct necp_flowreg *fr;

	while ((fr = TAILQ_FIRST(&c->flows)) != NULL) {
		TAILQ_REMOVE(&c->flows, fr, link);
		necp_flowreg_free(fr);
	}
	free(c->params, M_DARWIN_NECP);
	free(c, M_DARWIN_NECP);
}

static int
necp_fo_close(struct file *fp, struct thread *td __unused)
{
	struct necp_fd *f = fp->f_data;
	struct necp_client *c;

	mtx_lock(&necp_all_mtx);
	LIST_REMOVE(f, all);
	mtx_unlock(&necp_all_mtx);
	while ((c = TAILQ_FIRST(&f->clients)) != NULL) {
		TAILQ_REMOVE(&f->clients, c, link);
		necp_client_free(c);
	}
	seldrain(&f->si);
	knlist_destroy(&f->si.si_note);
	mtx_destroy(&f->mtx);
	free(f, M_DARWIN_NECP);
	fp->f_ops = &badfileops;
	return (0);
}

/* necp_open(flags) */
int
darwin_necp_open(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct necp_fd *f;
	struct file *fp;
	int fd, error;

	if (((int)a[0] & (NECP_OPEN_FLAG_OBSERVER |
	    NECP_OPEN_FLAG_PUSH_OBSERVER)) != 0) {
		/* xnu: an entitlement; observers aren't done here */
		necp_log(td, "necp_open observer flags", (u_int)a[0]);
		return (EACCES);
	}
	error = falloc_caps(td, &fp, &fd, O_CLOEXEC, NULL);
	if (error != 0)
		return (error);
	f = malloc(sizeof(*f), M_DARWIN_NECP, M_WAITOK | M_ZERO);
	mtx_init(&f->mtx, "darwin necp fd", NULL, MTX_DEF);
	TAILQ_INIT(&f->clients);
	knlist_init_mtx(&f->si.si_note, &f->mtx);
	f->vnet = TD_TO_VNET(td);
	f->fib = td->td_proc->p_fibnum;
	f->pid = td->td_proc->p_pid;
	mtx_lock(&necp_all_mtx);
	LIST_INSERT_HEAD(&necp_all, f, all);
	mtx_unlock(&necp_all_mtx);
	finit(fp, FREAD, DTYPE_NONE, f, &necp_fileops);
	fdrop(fp, td);
	td->td_retval[0] = fd;
	return (0);
}

static int	necp_client_id_in(register_t *a, uint8_t id[16]);

static bool
necp_id_is_flow(const uint8_t id[16])
{

	return ((id[9] & 0x01) != 0);
}

/* The flow registration id names, and its client in *cp. */
static struct necp_flowreg *
necp_find_flow(struct necp_fd *f, const uint8_t id[16],
    struct necp_client **cp)
{
	struct necp_client *c;
	struct necp_flowreg *fr;

	mtx_assert(&f->mtx, MA_OWNED);
	TAILQ_FOREACH(c, &f->clients, link)
		TAILQ_FOREACH(fr, &c->flows, link)
			if (memcmp(fr->id, id, 16) == 0) {
				*cp = c;
				return (fr);
			}
	return (NULL);
}

/* The client id names: a client's own ID, or one of its flows'. */
static struct necp_client *
necp_find(struct necp_fd *f, const uint8_t id[16])
{
	struct necp_client *c;

	mtx_assert(&f->mtx, MA_OWNED);
	if (necp_id_is_flow(id))
		return (necp_find_flow(f, id, &c) != NULL ? c : NULL);
	TAILQ_FOREACH(c, &f->clients, link)
		if (memcmp(c->id, id, 16) == 0)
			return (c);
	return (NULL);
}

/*
 * ADD_FLOW: buffer is struct necp_client_add_flow { agent UUID;
 * registration ID (out); flags; stats request count; stats requests;
 * maybe an override address and protocol }.  A socket flow (no nexus,
 * browse or resolve agent; there are no agents) only needs its
 * registration ID; stats requests are left as they came (no stats arena).
 */
#define	NECP_ADD_FLOW_SIZE		36	/* the packed header */
#define	NECP_ADD_FLOW_MAX		1024
#define	NECP_CLIENT_FLOW_FLAGS_AGENTS	(0x01 | 0x04 | 0x08)

static int
necp_add_flow(struct necp_fd *f, register_t *a)
{
	struct necp_client *c;
	struct necp_flowreg *fr;
	size_t size = (size_t)a[5];
	uint8_t id[16], *req;
	uint16_t flags;
	int error;

	if ((error = necp_client_id_in(a, id)) != 0)
		return (error);
	if (a[4] == 0 || size < NECP_ADD_FLOW_SIZE || size > NECP_ADD_FLOW_MAX)
		return (EINVAL);
	req = malloc(size, M_DARWIN_NECP, M_WAITOK);
	if ((error = copyin((void *)a[4], req, size)) != 0)
		goto out;
	memcpy(&flags, req + 32, sizeof(flags));
	if ((flags & NECP_CLIENT_FLOW_FLAGS_AGENTS) != 0) {
		/* xnu: the agent named isn't found */
		error = ENOENT;
		goto out;
	}
	fr = necp_flowreg_alloc();
	fr->flags = flags;
	mtx_lock(&f->mtx);
	if (necp_id_is_flow(id) || (c = necp_find(f, id)) == NULL) {
		mtx_unlock(&f->mtx);
		necp_flowreg_free(fr);
		error = ENOENT;
		goto out;
	}
	TAILQ_INSERT_TAIL(&c->flows, fr, link);
	memcpy(req + 16, fr->id, sizeof(fr->id));
	mtx_unlock(&f->mtx);
	error = copyout(req, (void *)a[4], size);
	if (error != 0) {
		mtx_lock(&f->mtx);
		if (necp_find_flow(f, fr->id, &c) == fr) {
			TAILQ_REMOVE(&c->flows, fr, link);
			necp_flowreg_free(fr);
		}
		mtx_unlock(&f->mtx);
	}
out:
	free(req, M_DARWIN_NECP);
	return (error);
}

/* REMOVE_FLOW: the client ID is the flow's; buffer has optional stats. */
static int
necp_remove_flow(struct necp_fd *f, register_t *a)
{
	struct necp_client *c;
	struct necp_flowreg *fr;
	uint8_t id[16];
	int error;

	if ((error = necp_client_id_in(a, id)) != 0)
		return (error);
	mtx_lock(&f->mtx);
	if ((fr = necp_find_flow(f, id, &c)) != NULL)
		TAILQ_REMOVE(&c->flows, fr, link);
	mtx_unlock(&f->mtx);
	if (fr == NULL)
		return (ENOENT);
	necp_flowreg_free(fr);
	return (0);
}

static bool
necp_id_null(const uint8_t id[16])
{
	int i;

	for (i = 0; i < 16; i++)
		if (id[i] != 0)
			return (false);
	return (true);
}

static int
necp_add(struct thread *td, struct necp_fd *f, register_t *a)
{
	struct necp_client *c;
	size_t plen = (size_t)a[5];
	int error;

	if (a[2] == 0 || a[3] != 16 || plen == 0 ||
	    plen > NECP_MAX_CLIENT_PARAMETERS_SIZE || a[4] == 0)
		return (EINVAL);
	c = malloc(sizeof(*c), M_DARWIN_NECP, M_WAITOK | M_ZERO);
	TAILQ_INIT(&c->flows);
	c->params = malloc(plen, M_DARWIN_NECP, M_WAITOK);
	c->plen = plen;
	if ((error = copyin((void *)a[4], c->params, plen)) != 0)
		goto fail;
	/* xnu necp_generate_client_id: random, bit 0 of byte 9 is a flow's */
	arc4random_buf(c->id, sizeof(c->id));
	c->id[9] &= ~0x01;
	if ((error = copyout(c->id, (void *)a[2], sizeof(c->id))) != 0)
		goto fail;
	mtx_lock(&f->mtx);
	TAILQ_INSERT_TAIL(&f->clients, c, link);
	(void)necp_client_update(f, c);
	c->read = false;
	necp_fd_wakeup(f);
	mtx_unlock(&f->mtx);
	td->td_retval[0] = 0;
	return (0);
fail:
	necp_client_free(c);
	return (error);
}

static int
necp_client_id_in(register_t *a, uint8_t id[16])
{

	if (a[2] == 0 || a[3] != 16)
		return (EINVAL);
	return (copyin((void *)a[2], id, 16));
}

static int
necp_remove(struct necp_fd *f, register_t *a)
{
	struct necp_client *c;
	uint8_t id[16];
	int error;

	if ((error = necp_client_id_in(a, id)) != 0)
		return (error);
	if (necp_id_is_flow(id))
		return (ENOENT);	/* REMOVE_FLOW removes those */
	mtx_lock(&f->mtx);
	if ((c = necp_find(f, id)) != NULL)
		TAILQ_REMOVE(&f->clients, c, link);
	mtx_unlock(&f->mtx);
	if (c == NULL)
		return (ENOENT);
	necp_client_free(c);
	return (0);
}

/* COPY_PARAMETERS, COPY_RESULT, COPY_UPDATED_RESULT(_FINAL) */
static int
necp_copy(struct thread *td, struct necp_fd *f, u_int action, register_t *a)
{
	struct necp_client *c = NULL;
	struct necp_flowreg *fr, *only = NULL;
	uint8_t id[16], *buf, *cur, *end;
	size_t size = (size_t)a[5];
	uint32_t len = 0;
	int error;

	td->td_retval[0] = 0;
	if (size == 0 || a[4] == 0)
		return (EINVAL);
	memset(id, 0, sizeof(id));
	if (a[2] != 0) {
		if (a[3] != 16)
			return (ERANGE);
		if ((error = copyin((void *)a[2], id, 16)) != 0)
			return (error);
	}
	buf = malloc(NECP_COPY_MAX, M_DARWIN_NECP, M_WAITOK);
	end = buf + NECP_COPY_MAX;
	mtx_lock(&f->mtx);
	if (necp_id_null(id)) {
		if (action != NECP_CLIENT_ACTION_COPY_PARAMETERS)
			TAILQ_FOREACH(c, &f->clients, link)
				if (necp_client_unread(c))
					break;
	} else if (necp_id_is_flow(id))
		only = necp_find_flow(f, id, &c);	/* that flow alone */
	else
		c = necp_find(f, id);
	error = 0;
	if (c == NULL) {
		/* a wildcard with nothing unread copies nothing */
		if (!necp_id_null(id) ||
		    action == NECP_CLIENT_ACTION_COPY_PARAMETERS)
			error = ENOENT;
	} else if (action == NECP_CLIENT_ACTION_COPY_PARAMETERS) {
		if (size < c->plen)
			error = EINVAL;
		else
			memcpy(buf, c->params, len = c->plen);
	} else if (action != NECP_CLIENT_ACTION_COPY_RESULT &&
	    !necp_client_unread(c)) {
		/* updates only, and nothing new */
	} else {
		/* the client's result, then its flows' (or the one named) */
		memcpy(buf, c->result, c->rlen);
		cur = buf + c->rlen;
		TAILQ_FOREACH(fr, &c->flows, link)
			if (only == NULL || fr == only)
				cur = necp_flow_tlvs(cur, end, fr);
		len = cur - buf;
		if (size < len) {
			len = 0;
			error = EINVAL;
		}
		if (error == 0 ||
		    action == NECP_CLIENT_ACTION_COPY_UPDATED_RESULT_FINAL) {
			c->read = true;
			TAILQ_FOREACH(fr, &c->flows, link)
				if (only == NULL || fr == only)
					fr->read = true;
		}
	}
	mtx_unlock(&f->mtx);
	if (error == 0 && len > 0)
		error = copyout(buf, (void *)a[4], len);
	free(buf, M_DARWIN_NECP);
	if (error == 0)
		td->td_retval[0] = len;
	return (error);
}

/* The first IPv4 address's netmask and broadcast address, into d. */
static u_int
necp_ifa_v4(void *arg, struct ifaddr *ifa, u_int count)
{
	struct necp_interface_details *d = arg;

	if (count > 0)
		return (0);
	if (ifa->ifa_netmask != NULL) {
		d->flags |= NECP_INTERFACE_FLAG_HAS_NETMASK;
		d->ipv4_netmask =
		    ((struct sockaddr_in *)ifa->ifa_netmask)->sin_addr.s_addr;
	}
	if (ifa->ifa_broadaddr != NULL) {
		d->flags |= NECP_INTERFACE_FLAG_HAS_BROADCAST;
		d->ipv4_broadcast =
		    ((struct sockaddr_in *)ifa->ifa_broadaddr)->sin_addr.s_addr;
	}
	return (1);
}

/* COPY_INTERFACE: the client ID is the interface index (a uint32_t). */
static int
necp_copy_interface(struct thread *td, struct necp_fd *f, register_t *a)
{
	struct epoch_tracker et;
	struct necp_interface_details d;
	uint32_t index;
	if_t ifp;
	int error;

	if (a[2] == 0 || a[3] != sizeof(uint32_t) ||
	    (size_t)a[5] < sizeof(d) || a[4] == 0)
		return (EINVAL);
	if ((error = copyin((void *)a[2], &index, sizeof(index))) != 0)
		return (error);
	if (index == 0)
		return (ENOENT);
	memset(&d, 0, sizeof(d));
	CURVNET_SET(f->vnet);
	NET_EPOCH_ENTER(et);
	if ((ifp = ifnet_byindex(index)) != NULL) {
		strlcpy(d.name, if_name(ifp), sizeof(d.name));
		d.index = index;
		d.generation = 1;
		d.functional_type = necp_functional_type(ifp);
		d.mtu = if_getmtu(ifp);
		if ((if_getflags(ifp) & IFF_MULTICAST) != 0)
			d.flags |= NECP_INTERFACE_FLAG_SUPPORTS_MULTICAST;
		if (necp_default_nh(f->fib, AF_INET, ifp) != NULL)
			d.flags |= NECP_INTERFACE_FLAG_IPV4_ROUTABLE;
		if (necp_default_nh(f->fib, AF_INET6, ifp) != NULL)
			d.flags |= NECP_INTERFACE_FLAG_IPV6_ROUTABLE;
		/* xnu: the first IPv4 address's netmask and broadcast */
		(void)if_foreach_addr_type(ifp, AF_INET, necp_ifa_v4, &d);
		if ((if_getflags(ifp) & IFF_BROADCAST) == 0) {
			d.flags &= ~NECP_INTERFACE_FLAG_HAS_BROADCAST;
			d.ipv4_broadcast = 0;
		}
	}
	NET_EPOCH_EXIT(et);
	CURVNET_RESTORE();
	if (d.index == 0)
		return (ENOENT);
	/* xnu: the return value is the error, 0 */
	return (copyout(&d, (void *)a[4], sizeof(d)));
}

/* necp_client_action(fd, action, client_id, client_id_len, buffer, size) */
int
darwin_necp_client_action(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct necp_agent_use_parameters use;
	struct necp_stat_counts stats;
	struct necp_client *c;
	struct necp_fd *f;
	struct file *fp;
	u_int action = (u_int)a[1];
	uint8_t id[16];
	int error;

	error = fget(td, (int)a[0], &cap_no_rights, &fp);
	if (error != 0)
		return (error);
	if (fp->f_ops != &necp_fileops) {
		fdrop(fp, td);
		return (EINVAL);
	}
	f = fp->f_data;
	td->td_retval[0] = 0;
	switch (action) {
	case NECP_CLIENT_ACTION_ADD:
		error = necp_add(td, f, a);
		break;
	case NECP_CLIENT_ACTION_REMOVE:
		error = necp_remove(f, a);
		break;
	case NECP_CLIENT_ACTION_COPY_PARAMETERS:
	case NECP_CLIENT_ACTION_COPY_RESULT:
	case NECP_CLIENT_ACTION_COPY_UPDATED_RESULT:
	case NECP_CLIENT_ACTION_COPY_UPDATED_RESULT_FINAL:
		error = necp_copy(td, f, action, a);
		break;
	case NECP_CLIENT_ACTION_COPY_INTERFACE:
		error = necp_copy_interface(td, f, a);
		break;
	case NECP_CLIENT_ACTION_ADD_FLOW:
		error = necp_add_flow(f, a);
		break;
	case NECP_CLIENT_ACTION_REMOVE_FLOW:
		error = necp_remove_flow(f, a);
		break;
	case NECP_CLIENT_ACTION_UPDATE_CACHE:
		/* TFO/ECN heuristics for the client: nothing keeps them */
		if ((error = necp_client_id_in(a, id)) != 0)
			break;
		mtx_lock(&f->mtx);
		c = necp_find(f, id);
		mtx_unlock(&f->mtx);
		error = c == NULL ? ENOENT : 0;
		break;
	case NECP_CLIENT_ACTION_AGENT_USE:
		/* xnu netagent_use: no such agent */
		if ((size_t)a[5] != sizeof(use) || a[4] == 0)
			error = EINVAL;
		else
			error = ENOENT;
		break;
	case NECP_CLIENT_ACTION_COPY_ROUTE_STATISTICS:
		if ((error = necp_client_id_in(a, id)) != 0)
			break;
		if ((size_t)a[5] < sizeof(stats) || a[4] == 0) {
			error = EINVAL;
			break;
		}
		mtx_lock(&f->mtx);
		c = necp_find(f, id);
		mtx_unlock(&f->mtx);
		if (c == NULL) {
			error = ENOENT;
			break;
		}
		memset(&stats, 0, sizeof(stats));
		/* xnu: the return value is the error, 0 */
		error = copyout(&stats, (void *)a[4], sizeof(stats));
		break;
	default:
		necp_log(td, "necp_client_action", action);
		error = ENOTSUP;
		break;
	}
	fdrop(fp, td);
	return (error);
}

/* ---- sockets tied to flows ---- */

/*
 * SO_NECP_CLIENTUUID: tie so to the flow id names, or to a client with no
 * flows yet (a new registration), as xnu's
 * necp_client_register_socket_flow; only the caller's own clients.  A
 * socket tied before is untied first.  ENOENT if there is no such flow.
 */
int
darwin_necp_sock_register(struct thread *td, struct socket *so,
    const uint8_t id[16])
{
	struct necp_fd *f;
	struct necp_client *c;
	struct necp_flowreg *fr, *nfr;
	struct necp_sockflow *sf, *old, *tmp;
	pid_t pid = td->td_proc->p_pid;
	so_gen_t gen = so->so_gencnt;
	bool found = false;

	sf = malloc(sizeof(*sf), M_DARWIN_NECP, M_WAITOK | M_ZERO);
	sf->so = so;
	sf->gen = gen;
	nfr = necp_flowreg_alloc();
	mtx_lock(&necp_all_mtx);
	LIST_FOREACH(f, &necp_all, all) {
		if (f->pid != pid)
			continue;
		mtx_lock(&f->mtx);
		/* untie it from any flow it had (xnu: necp_inpcb_remove_cb) */
		TAILQ_FOREACH(c, &f->clients, link)
			TAILQ_FOREACH(fr, &c->flows, link)
				TAILQ_FOREACH_SAFE(old, &fr->socks, link, tmp) {
					if (old->so != so || old->gen != gen)
						continue;
					TAILQ_REMOVE(&fr->socks, old, link);
					atomic_subtract_int(&necp_nsockflows, 1);
					free(old, M_DARWIN_NECP);
				}
		mtx_unlock(&f->mtx);
	}
	LIST_FOREACH(f, &necp_all, all) {
		if (f->pid != pid || found)
			continue;
		mtx_lock(&f->mtx);
		fr = NULL;
		if (necp_id_is_flow(id))
			fr = necp_find_flow(f, id, &c);
		else if ((c = necp_find(f, id)) != NULL &&
		    TAILQ_EMPTY(&c->flows)) {
			fr = nfr;
			nfr = NULL;
			TAILQ_INSERT_TAIL(&c->flows, fr, link);
		}
		if (fr != NULL) {
			TAILQ_INSERT_TAIL(&fr->socks, sf, link);
			atomic_add_int(&necp_nsockflows, 1);
			found = true;
		}
		mtx_unlock(&f->mtx);
	}
	mtx_unlock(&necp_all_mtx);
	if (nfr != NULL)
		necp_flowreg_free(nfr);
	if (!found) {
		free(sf, M_DARWIN_NECP);
		return (ENOENT);
	}
	return (0);
}

/* A FreeBSD socket address as a Darwin necp_client_endpoint. */
static void
necp_endpoint_out(struct necp_client_endpoint *ep, const struct sockaddr *sa)
{

	memset(ep, 0, sizeof(*ep));
	memcpy(&ep->u, sa, MIN(sa->sa_len, sizeof(ep->u)));
	if (sa->sa_family == AF_INET6)
		ep->u.sa.sa_family = D_AF_INET6;
}

/*
 * so has started connecting to dst (connect, connectx): its flow, if it is
 * tied to one, is assigned (local and remote address, the interface the
 * route takes, viable when there is one) and its client is unread again,
 * as xnu's necp_client_assign_from_socket after tcp_connect.
 */
void
darwin_necp_sock_assign(struct thread *td, struct socket *so,
    const struct sockaddr *dst)
{
	struct sockaddr_storage local = { .ss_len = sizeof(local) };
	struct epoch_tracker et;
	struct necp_parsed pp;
	struct necp_route r;
	struct necp_fd *f;
	struct necp_client *c;
	struct necp_flowreg *fr;
	struct necp_sockflow *sf;
	pid_t pid = td->td_proc->p_pid;
	so_gen_t gen = so->so_gencnt;
	bool updated;

	if (atomic_load_int(&necp_nsockflows) == 0)
		return;
	if (dst->sa_family != AF_INET && dst->sa_family != AF_INET6)
		return;
	if (sosockaddr(so, (struct sockaddr *)&local) != 0)
		return;
	memset(&pp, 0, sizeof(pp));
	memcpy(&pp.remote, dst, MIN(dst->sa_len, sizeof(pp.remote)));
	CURVNET_SET(TD_TO_VNET(td));
	NET_EPOCH_ENTER(et);
	necp_route(td->td_proc->p_fibnum, &pp, &r);
	NET_EPOCH_EXIT(et);
	CURVNET_RESTORE();

	mtx_lock(&necp_all_mtx);
	LIST_FOREACH(f, &necp_all, all) {
		if (f->pid != pid)
			continue;
		mtx_lock(&f->mtx);
		updated = false;
		TAILQ_FOREACH(c, &f->clients, link)
			TAILQ_FOREACH(fr, &c->flows, link)
				TAILQ_FOREACH(sf, &fr->socks, link) {
					if (sf->so != so || sf->gen != gen)
						continue;
					necp_endpoint_out(&sf->local,
					    (struct sockaddr *)&local);
					necp_endpoint_out(&sf->remote, dst);
					sf->ifindex = r.ifindex;
					sf->assigned = true;
					fr->read = false;
					updated = true;
				}
		if (updated)
			necp_fd_wakeup(f);
		mtx_unlock(&f->mtx);
	}
	mtx_unlock(&necp_all_mtx);
}

/* necp_match_policy(parameters, size, returned_result) */
int
darwin_necp_match_policy(struct thread *td, void *argp)
{
	register_t *a = argp;
	struct epoch_tracker et;
	struct necp_aggregate_result *res;
	struct necp_parsed pp;
	struct necp_route r;
	uint8_t *params;
	size_t len = (size_t)a[1];
	int error;

	if (a[0] == 0 || len == 0 || len > NECP_MAX_CLIENT_PARAMETERS_SIZE ||
	    a[2] == 0)
		return (EINVAL);
	params = malloc(len, M_DARWIN_NECP, M_WAITOK);
	if ((error = copyin((void *)a[0], params, len)) != 0) {
		free(params, M_DARWIN_NECP);
		return (error);
	}
	necp_parse(params, len, &pp);
	free(params, M_DARWIN_NECP);
	CURVNET_SET(TD_TO_VNET(td));
	NET_EPOCH_ENTER(et);
	necp_route(td->td_proc->p_fibnum, &pp, &r);
	NET_EPOCH_EXIT(et);
	CURVNET_RESTORE();
	res = malloc(sizeof(*res), M_DARWIN_NECP, M_WAITOK | M_ZERO);
	res->routing_result = NECP_KERNEL_POLICY_RESULT_NONE;
	res->routed_interface_index = r.ifindex;
	error = copyout(res, (void *)a[2], sizeof(*res));
	free(res, M_DARWIN_NECP);
	return (error);
}
