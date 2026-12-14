/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Work intervals (xnu bsd/kern/sys_work_interval.c, osfmk/kern/
 * work_interval.c): work_interval_ctl (Darwin syscall 499, darwin.ko's
 * table), which CoreAnimation, CoreAudio and SkyLight use to tell the
 * scheduler about periodic real-time work (frames, audio buffers, HID
 * delivery).  SkyLight's server startup creates one and uses it without
 * checking: with the syscall missing, WindowServer dies on a NULL
 * work_interval_t.
 *
 * Here they're bookkeeping only; nothing changes how threads are
 * scheduled.  CREATE2 gives a new interval its unique ID; a joinable one
 * (WORK_INTERVAL_FLAG_JOINABLE, or _GROUP, which implies it) is also an
 * IKOT_WORK_INTERVAL kobject port, whose send right goes to the caller and
 * which lives until its last send right goes, as xnu's.  JOIN of such a
 * port (or of 0, to leave), GET_FLAGS, SET_NAME and SET_WORKLOAD_ID work
 * on it; NOTIFY and DESTROY take any nonzero ID.  The workload ID's
 * syscall mask (the system calls a real-time thread of that workload may
 * make) allows every call.  The deprecated CREATE is ENOTSUP, as xnu's.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/mach/mach_types.h>
#include <sys/mach/kern_return.h>
#include <sys/mach/notify.h>
#include <sys/mach/ipc/ipc_port.h>
#include <sys/mach/ipc/ipc_object.h>
#include <sys/mach/ipc/ipc_space.h>
#include <sys/mach/ipc_kobject.h>
#include <sys/mach/task.h>
#include <sys/mach/thread.h>

static MALLOC_DEFINE(M_WORK_INTERVAL, "work_interval", "Mach work intervals");

/* bsd/sys/work_interval.h */
#define	WORK_INTERVAL_OPERATION_CREATE		0x00000001
#define	WORK_INTERVAL_OPERATION_DESTROY		0x00000002
#define	WORK_INTERVAL_OPERATION_NOTIFY		0x00000003
#define	WORK_INTERVAL_OPERATION_CREATE2		0x00000004
#define	WORK_INTERVAL_OPERATION_JOIN		0x00000005
#define	WORK_INTERVAL_OPERATION_GET_FLAGS	0x00000009
#define	WORK_INTERVAL_OPERATION_SET_NAME	0x0000000a
#define	WORK_INTERVAL_OPERATION_SET_WORKLOAD_ID	0x0000000b
#define	WORK_INTERVAL_NAME_MAX			32
#define	WORK_INTERVAL_WORKLOAD_ID_NAME_MAX	64
#define	WORK_INTERVAL_FLAG_JOINABLE		0x1
#define	WORK_INTERVAL_FLAG_GROUP		0x2

struct work_interval_notification {
	uint64_t	start;
	uint64_t	finish;
	uint64_t	deadline;
	uint64_t	next_start;
	uint32_t	notify_flags;
	uint32_t	create_flags;
};

struct work_interval_create_params {
	uint64_t	wicp_id;
	mach_port_name_t wicp_port;
	uint32_t	wicp_create_flags;
};

struct work_interval_workload_id_params {
	uint32_t	wlidp_flags;
	uint32_t	wlidp_wicreate_flags;
	uint64_t	wlidp_name;
	uint64_t	wlidp_syscall_mask[2];
};

/* A joinable interval: its port's kobject. */
struct work_interval {
	uint64_t	id;
	uint32_t	create_flags;
	char		name[WORK_INTERVAL_NAME_MAX];
};

int	mach_darwin_work_interval_ctl(struct thread *td, void *argp);
boolean_t mach_work_interval_notify(mach_msg_header_t *msg);
int	mach_darwin_port_deallocate(mach_port_name_t name);	/* mach_darwin.c */

static uint64_t work_interval_next_id = 1;
static struct mtx work_interval_mtx;	/* names and flags */
MTX_SYSINIT(work_interval, &work_interval_mtx, "work intervals", MTX_DEF);

/* A send right to a new joinable interval's port, in the caller's space. */
static int
work_interval_makeport(struct work_interval *wi, mach_port_name_t *namep)
{
	ipc_port_t port, send, notify, previous;
	mach_port_name_t name;

	port = ipc_port_alloc_kernel();
	if (port == IP_NULL)
		return (ENOMEM);
	ipc_kobject_set(port, (ipc_kobject_t)wi, IKOT_WORK_INTERVAL);
	send = ipc_port_make_send(port);
	notify = ipc_port_make_sonce(port);
	ip_lock(port);
	ipc_port_nsrequest(port, port->ip_mscount, notify, &previous);
	/* port unlocked; previous is IP_NULL for a new port */
	name = ipc_port_copyout_send(send, current_space());
	if (!MACH_PORT_VALID(name))
		return (ENOMEM);	/* the right went: no senders, freed */
	*namep = name;
	return (0);
}

/*
 * The interval name names a send right to in the caller's space, or
 * NULL.  The port's reference keeps it while the caller holds the right;
 * the caller uses it at once.
 */
static struct work_interval *
work_interval_from_name(mach_port_name_t name)
{
	ipc_object_t object = IO_NULL;
	struct work_interval *wi = NULL;
	ipc_port_t port;

	if (!MACH_PORT_VALID(name))
		return (NULL);
	if (ipc_object_translate(current_space(), name, MACH_PORT_RIGHT_SEND,
	    &object) != KERN_SUCCESS)
		return (NULL);
	/* object is locked */
	port = (ipc_port_t)object;
	if (ip_active(port) && ip_kotype(port) == IKOT_WORK_INTERVAL)
		wi = (struct work_interval *)port->ip_kobject;
	ip_unlock(port);
	return (wi);
}

/* work_interval_ctl(operation, work_interval_id, arg, len) */
int
mach_darwin_work_interval_ctl(struct thread *td, void *argp)
{
	register_t *a = argp;
	uint32_t op = (uint32_t)a[0];
	uint64_t id = (uint64_t)a[1];
	void *uarg = (void *)a[2];
	size_t len = (size_t)a[3];
	struct work_interval_create_params cp;
	struct work_interval_notification wn;
	struct work_interval_workload_id_params wl;
	struct work_interval *wi;
	char name[WORK_INTERVAL_WORKLOAD_ID_NAME_MAX];
	size_t done;
	int error;

	switch (op) {
	case WORK_INTERVAL_OPERATION_CREATE:
		return (ENOTSUP);
	case WORK_INTERVAL_OPERATION_CREATE2:
		if (uarg == NULL || id != 0 || len < sizeof(cp))
			return (EINVAL);
		if ((error = copyin(uarg, &cp, sizeof(cp))) != 0)
			return (error);
		if (cp.wicp_create_flags & WORK_INTERVAL_FLAG_GROUP)
			cp.wicp_create_flags |= WORK_INTERVAL_FLAG_JOINABLE;
		cp.wicp_id = atomic_fetchadd_64(&work_interval_next_id, 1);
		cp.wicp_port = 0;
		if (cp.wicp_create_flags & WORK_INTERVAL_FLAG_JOINABLE) {
			wi = malloc(sizeof(*wi), M_WORK_INTERVAL,
			    M_WAITOK | M_ZERO);
			wi->id = cp.wicp_id;
			wi->create_flags = cp.wicp_create_flags;
			if ((error = work_interval_makeport(wi,
			    &cp.wicp_port)) != 0)
				return (error);
		}
		if ((error = copyout(&cp, uarg, sizeof(cp))) != 0 &&
		    cp.wicp_port != 0)
			(void)mach_darwin_port_deallocate(cp.wicp_port);
		return (error);
	case WORK_INTERVAL_OPERATION_DESTROY:
		return (uarg != NULL || id == 0 ? EINVAL : 0);
	case WORK_INTERVAL_OPERATION_NOTIFY:
		if (uarg == NULL || id == 0 || len < sizeof(wn))
			return (EINVAL);
		return (copyin(uarg, &wn, sizeof(wn)));
	case WORK_INTERVAL_OPERATION_JOIN:
		if (uarg != NULL)
			return (EINVAL);
		/* 0 leaves the thread's interval */
		if ((mach_port_name_t)id != 0 &&
		    work_interval_from_name((mach_port_name_t)id) == NULL)
			return (EINVAL);
		return (0);
	case WORK_INTERVAL_OPERATION_GET_FLAGS:
		if (uarg == NULL || len < sizeof(cp))
			return (EINVAL);
		if ((wi = work_interval_from_name((mach_port_name_t)id)) ==
		    NULL)
			return (EINVAL);
		memset(&cp, 0, sizeof(cp));
		cp.wicp_port = (mach_port_name_t)id;
		cp.wicp_create_flags = wi->create_flags;
		return (copyout(&cp, uarg, sizeof(cp)));
	case WORK_INTERVAL_OPERATION_SET_NAME:
		if (uarg == NULL || len < WORK_INTERVAL_NAME_MAX)
			return (EINVAL);
		if ((error = copyinstr(uarg, name, WORK_INTERVAL_NAME_MAX,
		    &done)) != 0)
			return (error);
		if ((wi = work_interval_from_name((mach_port_name_t)id)) ==
		    NULL)
			return (EINVAL);
		mtx_lock(&work_interval_mtx);
		strlcpy(wi->name, name, sizeof(wi->name));
		mtx_unlock(&work_interval_mtx);
		return (0);
	case WORK_INTERVAL_OPERATION_SET_WORKLOAD_ID:
		if (uarg == NULL || len < sizeof(wl))
			return (EINVAL);
		if ((error = copyin(uarg, &wl, sizeof(wl))) != 0)
			return (error);
		if (wl.wlidp_name != 0 && (error = copyinstr(
		    (void *)(uintptr_t)wl.wlidp_name, name, sizeof(name),
		    &done)) != 0)
			return (error);
		if (work_interval_from_name((mach_port_name_t)id) == NULL)
			return (EINVAL);
		wl.wlidp_name = 0;
		wl.wlidp_syscall_mask[0] = ~0ULL;
		wl.wlidp_syscall_mask[1] = ~0ULL;
		return (copyout(&wl, uarg, sizeof(wl)));
	default:
		return (ENOTSUP);
	}
}

/* No senders left on a work interval's port: it goes. */
boolean_t
mach_work_interval_notify(mach_msg_header_t *msg)
{
	ipc_port_t port = (ipc_port_t)msg->msgh_remote_port;
	struct work_interval *wi;

	if (msg->msgh_id != MACH_NOTIFY_NO_SENDERS)
		return (FALSE);
	ip_lock(port);
	if (!ip_active(port) || ip_kotype(port) != IKOT_WORK_INTERVAL) {
		ip_unlock(port);
		return (TRUE);
	}
	wi = (struct work_interval *)port->ip_kobject;
	ip_unlock(port);
	ipc_kobject_set(port, IKO_NULL, IKOT_NONE);
	ipc_port_dealloc_kernel(port);
	free(wi, M_WORK_INTERVAL);
	return (TRUE);
}
