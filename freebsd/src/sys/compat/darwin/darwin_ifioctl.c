/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Darwin's questions about a network interface: ioctl(2) commands of group
 * 'i' on a socket, answered from FreeBSD's ifnet.  Numbers, structures and
 * answers from xnu (bsd/sys/sockio.h, bsd/net/if.h, ifioctl() in
 * bsd/net/if.c):
 *
 * - SIOCGIFTYPE and SIOCGIFFUNCTIONALTYPE: what kind of interface it is.
 *   Ethernet whatever the hardware is, as in the I/O Registry
 *   (darwin_iokit.c) and in NECP's answers (darwin_necp.c).  symptomsd
 *   ignores an interface whose functional type it can't get.
 * - SIOCGIFMEDIA and SIOCGIFXMEDIA: the link's status, from the interface's
 *   link state.  configd publishes it (State:/Network/Interface/NAME/Link).
 *   One medium, Ethernet autoselect: FreeBSD's own media words aren't
 *   translated.  Loopback has none (EOPNOTSUPP), as on xnu.
 * - SIOCGIFLINKQUALITYMETRIC: loopback is always good; others are unknown,
 *   as on xnu until the driver tells a quality, which no FreeBSD driver
 *   does.
 * - SIOCSIFNETSIGNATURE and SIOCGIFNETSIGNATURE: the signature of the
 *   network an interface is on, per address family.  xnu only keeps it for
 *   its users: configd sets it (a hash of the service's NetworkSignature,
 *   which rc.d/darwin publishes) and symptomsd reads it, to tell networks
 *   apart.  Kept here per jail; FreeBSD's ifnet has no place for it.
 *
 * Every other command is left to darwin_ioctl.c, which refuses it.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/capsicum.h>
#include <sys/file.h>
#include <sys/jail.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/socketvar.h>

#include <net/if.h>
#include <net/if_var.h>
#include <net/vnet.h>

#include <compat/darwin/darwin.h>

#define	D_SIOCGIFMEDIA		0xc02c6938	/* _IOWR('i', 56, ifmediareq) */
#define	D_SIOCGIFXMEDIA		0xc02c6948	/* _IOWR('i', 72, ifmediareq) */
#define	D_SIOCGIFLINKQUALITYMETRIC 0xc020698a	/* _IOWR('i', 138, ifreq) */
#define	D_SIOCGIFTYPE		0xc020699f	/* _IOWR('i', 159, ifreq) */
#define	D_SIOCGIFFUNCTIONALTYPE	0xc02069ad	/* _IOWR('i', 173, ifreq) */
#define	D_SIOCSIFNETSIGNATURE	0xc02869ae	/* _IOWR('i', 174, if_nsreq) */
#define	D_SIOCGIFNETSIGNATURE	0xc02869af	/* _IOWR('i', 175, if_nsreq) */

#define	D_EOPNOTSUPP		DARWIN_ERRNO(102)
#define	D_AF_INET		2
#define	D_AF_INET6		30

/* net/if.h */
#define	D_IFRTYPE_FAMILY_LOOPBACK	1
#define	D_IFRTYPE_FAMILY_ETHERNET	2
#define	D_IFRTYPE_SUBFAMILY_ANY		0
#define	D_IFNET_LQM_THRESH_UNKNOWN	(-1)
#define	D_IFNET_LQM_THRESH_GOOD		100

/* net/if_media.h */
#define	D_IFM_ETHER		0x00000020
#define	D_IFM_AUTO		0
#define	D_IFM_AVALID		0x00000001
#define	D_IFM_ACTIVE		0x00000002

struct darwin_ifreq {
	char		ifr_name[16];
	union {
		struct {
			uint32_t	type;
			uint32_t	family;
			uint32_t	subfamily;
		}		ifr_type;
		uint32_t	ifr_functional_type;
		int32_t		ifr_link_quality_metric;
		char		ifr_pad[16];
	};
};
CTASSERT(sizeof(struct darwin_ifreq) == 32);

struct darwin_ifmediareq {
	char		ifm_name[16];
	int32_t		ifm_current;
	int32_t		ifm_mask;
	int32_t		ifm_status;
	int32_t		ifm_active;
	int32_t		ifm_count;
	uint64_t	ifm_ulist;
} __packed;
CTASSERT(sizeof(struct darwin_ifmediareq) == 44);

struct darwin_if_nsreq {
	char		ifnsr_name[16];
	uint8_t		ifnsr_family;
	uint8_t		ifnsr_len;
	uint16_t	ifnsr_flags;
	uint8_t		ifnsr_data[20];
};
CTASSERT(sizeof(struct darwin_if_nsreq) == 40);

/*
 * The signatures kept: one per jail, interface and family.  A full table
 * gives up its oldest entry (a stopped jail's stay until then; jail ids
 * aren't used again soon, so nobody reads them).
 */
#define	NETSIG_MAX	32

static struct netsig {
	int		jid;
	u_int		ifindex;
	uint8_t		family;
	uint8_t		len;		/* 0: free */
	uint8_t		data[20];
	uint64_t	set;		/* when, by netsig_count */
} netsigs[NETSIG_MAX];
static uint64_t netsig_count;
static struct mtx netsig_mtx;
MTX_SYSINIT(darwin_netsig, &netsig_mtx, "darwin network signatures", MTX_DEF);

static int
netsig_ioctl(struct thread *td, bool set, u_int ifindex,
    struct darwin_if_nsreq *r)
{
	struct netsig *n, *found = NULL, *room = &netsigs[0];
	int error = 0, jid = td->td_ucred->cr_prison->pr_id;

	if (set && td->td_ucred->cr_uid != 0)
		return (EPERM);
	if (set && r->ifnsr_len > sizeof(r->ifnsr_data))
		return (EINVAL);
	if (r->ifnsr_family != D_AF_INET && r->ifnsr_family != D_AF_INET6)
		return (EINVAL);

	mtx_lock(&netsig_mtx);
	for (n = netsigs; n < &netsigs[NETSIG_MAX]; n++) {
		if (n->len != 0 && n->jid == jid && n->ifindex == ifindex &&
		    n->family == r->ifnsr_family)
			found = n;
		if (room->len != 0 && (n->len == 0 || n->set < room->set))
			room = n;
	}
	if (!set) {
		if (found == NULL)
			error = ENOENT;
		else {
			r->ifnsr_len = found->len;
			r->ifnsr_flags = 0;
			memcpy(r->ifnsr_data, found->data, sizeof(found->data));
		}
	} else if (r->ifnsr_len == 0) {
		if (found != NULL)
			found->len = 0;
	} else {
		n = found != NULL ? found : room;
		n->jid = jid;
		n->ifindex = ifindex;
		n->family = r->ifnsr_family;
		n->len = r->ifnsr_len;
		memset(n->data, 0, sizeof(n->data));
		memcpy(n->data, r->ifnsr_data, r->ifnsr_len);
		n->set = ++netsig_count;
	}
	mtx_unlock(&netsig_mtx);
	return (error);
}

/*
 * An interface command on a socket (darwin_ioctl.c, group 'i'): 0 or an
 * error, or ENOIOCTL when fd isn't a socket or com isn't one of these.
 */
int
darwin_if_ioctl(struct thread *td, int fd, u_long com, void *uaddr)
{
	union {
		struct darwin_ifreq	ifr;
		struct darwin_ifmediareq ifm;
		struct darwin_if_nsreq	nsr;
		char			name[16];
	} u;
	struct file *fp;
	struct vnet *vnet;
	size_t len;
	if_t ifp;
	int32_t medium, room;
	u_int index;
	int error, link, type;
	bool loop;

	switch (com) {
	case D_SIOCGIFMEDIA:
	case D_SIOCGIFXMEDIA:
		len = sizeof(u.ifm);
		break;
	case D_SIOCGIFLINKQUALITYMETRIC:
	case D_SIOCGIFTYPE:
	case D_SIOCGIFFUNCTIONALTYPE:
		len = sizeof(u.ifr);
		break;
	case D_SIOCSIFNETSIGNATURE:
	case D_SIOCGIFNETSIGNATURE:
		len = sizeof(u.nsr);
		break;
	default:
		return (ENOIOCTL);
	}
	if (getsock(td, fd, &cap_ioctl_rights, &fp) != 0)
		return (ENOIOCTL);
	vnet = ((struct socket *)fp->f_data)->so_vnet;
	if ((error = copyin(uaddr, &u, len)) != 0) {
		fdrop(fp, td);
		return (error);
	}
	u.name[sizeof(u.name) - 1] = '\0';

	CURVNET_SET(vnet);
	if ((ifp = ifunit_ref(u.name)) != NULL) {
		loop = (if_getflags(ifp) & IFF_LOOPBACK) != 0;
		type = if_gettype(ifp);
		link = if_getlinkstate(ifp);
		index = if_getindex(ifp);
		if_rele(ifp);
	}
	CURVNET_RESTORE();
	fdrop(fp, td);
	if (ifp == NULL)
		return (ENXIO);

	switch (com) {
	case D_SIOCGIFTYPE:
		u.ifr.ifr_type.type = type;
		u.ifr.ifr_type.family = loop ? D_IFRTYPE_FAMILY_LOOPBACK :
		    D_IFRTYPE_FAMILY_ETHERNET;
		u.ifr.ifr_type.subfamily = D_IFRTYPE_SUBFAMILY_ANY;
		break;
	case D_SIOCGIFFUNCTIONALTYPE:
		u.ifr.ifr_functional_type = darwin_if_functional_type(loop);
		break;
	case D_SIOCGIFLINKQUALITYMETRIC:
		u.ifr.ifr_link_quality_metric = loop ?
		    D_IFNET_LQM_THRESH_GOOD : D_IFNET_LQM_THRESH_UNKNOWN;
		break;
	case D_SIOCSIFNETSIGNATURE:
	case D_SIOCGIFNETSIGNATURE:
		error = netsig_ioctl(td, com == D_SIOCSIFNETSIGNATURE, index,
		    &u.nsr);
		if (error != 0)
			return (error);
		break;
	default:
		if (loop)
			return (D_EOPNOTSUPP);
		medium = D_IFM_ETHER | D_IFM_AUTO;
		room = u.ifm.ifm_count;
		if (room < 0)
			return (EINVAL);
		u.ifm.ifm_current = u.ifm.ifm_active = medium;
		u.ifm.ifm_mask = 0;
		/* a driver that doesn't know its link's state: not valid */
		u.ifm.ifm_status = link == LINK_STATE_UNKNOWN ? 0 :
		    D_IFM_AVALID | (link == LINK_STATE_UP ? D_IFM_ACTIVE : 0);
		u.ifm.ifm_count = 1;
		if (room > 0 && u.ifm.ifm_ulist != 0 &&
		    (error = copyout(&medium, (void *)u.ifm.ifm_ulist,
		    sizeof(medium))) != 0)
			return (error);
		break;
	}
	return (copyout(&u, uaddr, len));
}
