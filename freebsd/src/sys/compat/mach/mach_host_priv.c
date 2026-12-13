
#include <sys/cdefs.h>
__FBSDID("$FreeBSD$");

#include <sys/types.h>
#include <sys/malloc.h>
#include <sys/param.h>
#include <sys/kernel.h>
#include <sys/systm.h>
#include <sys/signal.h>
#include <sys/proc.h>

#include <sys/mach/mach_types.h>
#include <sys/mach/host_priv_server.h>
#include <sys/mach/host.h>		/* realhost, host_lock */
#include <sys/mach/host_special_ports.h>
#include <sys/mach/ndr.h>
#include <sys/mach/ipc/ipc_kmsg.h>
#include <sys/mach/ipc/ipc_mqueue.h>
#include <sys/mach/ipc/ipc_port.h>


int
get_dp_control_port(
	host_priv_t host,
	mach_port_t *contorl_port
)
UNSUPPORTED;

int
host_default_memory_manager(
	host_priv_t host_priv,
	memory_object_default_t *default_manager,
	memory_object_cluster_size_t cluster_size
)
UNSUPPORTED;

int
host_get_UNDServer(
	host_priv_t host,
	UNDServerRef *server
)
UNSUPPORTED;

int
host_get_boot_info(
	host_priv_t host_priv,
	kernel_boot_info_t boot_info
)
UNSUPPORTED;

int
host_get_clock_control(
	host_priv_t host_priv,
	clock_id_t clock_id,
	clock_ctrl_t *clock_ctrl
)
UNSUPPORTED;

/*
 *	Routine:	host_get_special_port [kernel call]
 *	Purpose:
 *		Return a send right for one of the host's special
 *		ports (nextbsd-userland#93 group 5; Apple's
 *		host_get_host_port() / host_get_host_priv_port()
 *		macros are this with HOST_PORT / HOST_PRIV_PORT).
 *		This tree does not keep the kernel ports in
 *		special[] as XNU does, so they are taken from the
 *		host directly.  The host is host_priv's: realhost, or
 *		a jail's own (kern/ipc_host.c mach_host_for_cred):
 *
 *		HOST_PORT		the unprivileged host port
 *		HOST_PRIV_PORT		the host_priv port (the caller
 *					already holds it)
 *		the settable slots	whatever userland registered
 *		(host_special_port_	with host_set_special_port();
 *		settable below)		MACH_PORT_NULL if unset
 *
 *		Any other slot is KERN_INVALID_ARGUMENT. `node` is
 *		ignored, as in XNU: there is only the local node.
 *	Conditions:
 *		Nothing locked.
 *	Returns:
 *		KERN_SUCCESS		*port holds a naked send right
 *					(possibly IP_NULL).
 *		KERN_INVALID_HOST	host_priv is not the host_priv port.
 *		KERN_INVALID_ARGUMENT	Unsupported slot.
 */
kern_return_t
host_get_special_port(
	host_priv_t host_priv,
	int node __unused,
	int which,
	mach_port_t *port
)
{

	if (host_priv == HOST_NULL)
		return (KERN_INVALID_HOST);

	switch (which) {
	case HOST_PORT:
		host_lock(host_priv);
		*port = ipc_port_make_send(host_priv->host_self);
		host_unlock(host_priv);
		break;
	case HOST_PRIV_PORT:
		host_lock(host_priv);
		*port = ipc_port_make_send(host_priv->host_priv_self);
		host_unlock(host_priv);
		break;
	default:
		if (!host_special_port_settable(which))
			return (KERN_INVALID_ARGUMENT);
		host_lock(host_priv);
		*port = ipc_port_copy_send(host_priv->special[which]);
		host_unlock(host_priv);
		break;
	}
	return (KERN_SUCCESS);
}

int
host_priv_statistics(
	host_priv_t host_priv,
	host_flavor_t flavor,
	host_info_t host_info_out,
	mach_msg_type_number_t *host_info_outCnt
)
UNSUPPORTED;

int
host_processor_set_priv(
	host_priv_t host_priv,
	processor_set_name_t set_name,
	processor_set_t *set
)
UNSUPPORTED;

int
host_processor_sets(
	host_priv_t host_priv,
	processor_set_name_array_t *processor_sets,
	mach_msg_type_number_t *processor_setsCnt
)
UNSUPPORTED;

int
host_processors(
	host_priv_t host_priv,
	processor_array_t *out_processor_list,
	mach_msg_type_number_t *out_processor_listCnt
)
UNSUPPORTED;

int
host_reboot(
	host_priv_t host_priv,
	int options
)
UNSUPPORTED;

int
host_set_UNDServer(
	host_priv_t host,
	UNDServerRef server
)

UNSUPPORTED;

/*
 * host_special_port_settable — the host special-port slots userland may
 * set (nextbsd-userland#84): xnu's, every slot above the kernel-provided
 * ones (HOST_PORT, HOST_PRIV_PORT, ...) up to HOST_MAX_SPECIAL_PORT, but
 * HOST_NODE_PORT (KERN_NOT_SUPPORTED there; refused here). Among them
 * HOST_BOOTSTRAP_PORT is the bootstrap server, HOST_KEXTD_PORT kextd's
 * load-request receive right (K3b #216) and HOST_COALITION_PORT the
 * receiver of darwin.ko's coalition notifications (mach_coalition_notify);
 * Apple's launchd sets several more.  xnu lets only process 1 set them;
 * here it is root with host_priv, and a jail's root sets its jail's.
 * Shared by host_get_special_port above and the host_set_special_port MIG
 * handler below.
 */
boolean_t
host_special_port_settable(int which)
{

	return (which > HOST_MAX_SPECIAL_KERNEL_PORT &&
	    which <= HOST_MAX_SPECIAL_PORT && which != HOST_NODE_PORT);
}

/*
 * xnu osfmk/mach/coalition_notification.defs: subsystem 5300, one
 * simpleroutine, coalition_notification(port, id, flags).  The request as
 * MIG lays it out (msgh_size 44), plus the trailer the receiver gets.
 */
#define	COALITION_NOTIFICATION_MSGID	5300

typedef struct {
	mach_msg_header_t		Head;
	NDR_record_t			NDR;
	uint64_t			id;
	uint32_t			flags;
	mach_msg_format_0_trailer_t	trailer;
} __packed __aligned(4) coalition_notification_msg_t;

/*
 *	Routine:	mach_coalition_notify
 *	Purpose:
 *		xnu's coalition_notify_user(): send a
 *		coalition_notification to the HOST_COALITION_PORT of
 *		cred's host (realhost, or its jail's), if one is
 *		registered.  Apple's launchd registers it, and reaps a
 *		coalition it terminated when told it has emptied.
 *		darwin.ko (darwin_coalition.c) calls it.  The same
 *		kernel-originated send as mach_swap_triggers.c's.
 *	Conditions:
 *		Nothing locked; may sleep.
 */
void
mach_coalition_notify(struct ucred *cred, uint64_t id, uint32_t flags)
{
	coalition_notification_msg_t *m;
	ipc_kmsg_t kmsg;
	ipc_port_t port;
	host_t host;

	if ((host = mach_host_for_cred(cred)) == HOST_NULL)
		return;
	host_lock(host);
	port = ipc_port_copy_send(host->special[HOST_COALITION_PORT]);
	host_unlock(host);
	if (!IP_VALID(port))
		return;
	kmsg = ikm_alloc(sizeof(*m));
	if (kmsg == IKM_NULL) {
		ipc_port_release_send(port);
		return;
	}
	ikm_init(kmsg, sizeof(*m));
	m = (coalition_notification_msg_t *)kmsg->ikm_header;
	m->Head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_PORT_SEND, 0);
	m->Head.msgh_local_port = MACH_PORT_NULL;
	m->Head.msgh_remote_port = (mach_port_t)port;	/* consumed by send */
	m->Head.msgh_voucher_port = 0;
	m->Head.msgh_id = COALITION_NOTIFICATION_MSGID;
	m->Head.msgh_size = (mach_msg_size_t)
	    __offsetof(coalition_notification_msg_t, trailer);
	m->NDR = NDR_record;
	m->id = id;
	m->flags = flags;
	m->trailer.msgh_seqno = 0;
	m->trailer.msgh_sender = KERNEL_SECURITY_TOKEN;
	m->trailer.msgh_trailer_type = MACH_MSG_TRAILER_FORMAT_0;
	m->trailer.msgh_trailer_size = MACH_MSG_TRAILER_MINIMUM_SIZE;
	ipc_mqueue_send_always(kmsg);
}

/*
 *	Routine:	host_set_special_port [kernel call]
 *	Purpose:
 *		Set one of the host's userland-settable special ports
 *		(nextbsd-userland#84, Phase B2). Reached over MIG
 *		(host_priv 413), which needs a host_priv request port:
 *		mach_host_self() hands that to euid-0 tasks, a jailed
 *		one its jail's (kern/ipc_host.c), so a jail's root sets
 *		its jail's slots only. The old host_set_special_port
 *		trap is gone (#84 Phase C); MIG is the only path.
 *	Conditions:
 *		Nothing locked. If successful, consumes the supplied
 *		send right (which may be IP_NULL to clear the slot);
 *		on failure the caller still owns it (MIG destroys the
 *		request message).
 *	Returns:
 *		KERN_SUCCESS		Changed the special port.
 *		KERN_INVALID_HOST	host_priv is not the host_priv port.
 *		KERN_INVALID_ARGUMENT	Not a userland-settable slot.
 */
kern_return_t
host_set_special_port(
	host_priv_t host_priv,
	int which,
	mach_port_t port
)
{
	ipc_port_t old;

	if (host_priv == HOST_NULL)
		return (KERN_INVALID_HOST);
	if (!host_special_port_settable(which))
		return (KERN_INVALID_ARGUMENT);

	host_lock(host_priv);
	if (host_priv->host_priv_self == IP_NULL) {
		host_unlock(host_priv);
		return (KERN_INVALID_HOST);	/* a jail's, gone */
	}
	old = host_priv->special[which];
	host_priv->special[which] = port;
	host_unlock(host_priv);

	if (IP_VALID(old))
		ipc_port_release_send(old);
	return (KERN_SUCCESS);
}

int
kext_request(
	host_priv_t host_priv,
	uint32_t user_log_flags,
	vm_offset_t request_data,
	mach_msg_type_number_t request_dataCnt,
	vm_offset_t *response_data,
	mach_msg_type_number_t *response_dataCnt,
	vm_offset_t *log_data,
	mach_msg_type_number_t *log_dataCnt,
	kern_return_t *op_result
)
UNSUPPORTED;

int
set_dp_control_port(
	host_priv_t host,
	mach_port_t control_port
)
UNSUPPORTED;

int
thread_wire(
	host_priv_t host_priv,
	thread_act_t thread,
	boolean_t wired
)
UNSUPPORTED;
