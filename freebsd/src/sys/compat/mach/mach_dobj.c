/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Kernel-object ports for darwin.ko's own objects (IKOT_DARWIN_OBJECT):
 * one port type for whatever darwin.ko hands to Darwin programs as a send
 * right (IOSurfaces first: IOSurfaceCreateMachPort, LookupFromMachPort,
 * a framebuffer's default surface), so each new kind needs no port type
 * and notify case of its own here.
 *
 * A port carries its object and the object's ops.  darwin.ko copies out
 * send rights to the current task (mach_dobj_copyout_send), which arms a
 * no-senders request; when the last send right goes, ops->no_senders is
 * called on taskqueue_thread with nothing locked, unless a new right has
 * been made since (then the request is armed again).  Lookups by name in the current
 * task check the ops, so one kind's name can't be used as another's.
 * darwin.ko keeps its objects alive across these calls with its own
 * locks: the port holds no reference on the object, and
 * mach_dobj_port_destroy, called under that lock, takes the object off
 * the port before it is freed.  Declared for darwin.ko in
 * compat/darwin/darwin.h; exported by sys/modules/mach/Makefile.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/taskqueue.h>
#include <sys/mach/mach_types.h>
#include <sys/mach/kern_return.h>
#include <sys/mach/notify.h>
#include <sys/mach/ipc/ipc_port.h>
#include <sys/mach/ipc/ipc_object.h>
#include <sys/mach/ipc/ipc_space.h>
#include <sys/mach/ipc_kobject.h>
#include <sys/mach/task.h>
#include <sys/mach/thread.h>

static MALLOC_DEFINE(M_MACH_DOBJ, "mach_dobj", "darwin.ko object ports");

struct mach_dobj_ops {
	const char	*name;
	/*
	 * The port's last send right went.  Only the port: the object may
	 * be going at the same time, so darwin.ko finds it from the port
	 * under its own lock (the notification keeps the port itself).
	 */
	void		(*no_senders)(void *port);
};

/* a port's kobject */
struct mach_dobj {
	const struct mach_dobj_ops *ops;
	void		*obj;
};

void	*mach_dobj_port_alloc(void *obj, const struct mach_dobj_ops *ops);
mach_port_name_t mach_dobj_copyout_send(void *port);
void	*mach_dobj_lookup(mach_port_name_t name,
	    const struct mach_dobj_ops *ops, void **portp);
u_int	mach_dobj_senders(void *port);
void	mach_dobj_port_destroy(void *port);
void	mach_dobj_drain(void);
boolean_t mach_dobj_notify(mach_msg_header_t *msg);

/* A new port for obj, with no rights but the kernel's receive right. */
void *
mach_dobj_port_alloc(void *obj, const struct mach_dobj_ops *ops)
{
	struct mach_dobj *d;
	ipc_port_t port;

	d = malloc(sizeof(*d), M_MACH_DOBJ, M_WAITOK);
	d->ops = ops;
	d->obj = obj;
	port = ipc_port_alloc_kernel();
	if (port == IP_NULL) {
		free(d, M_MACH_DOBJ);
		return (NULL);
	}
	ipc_kobject_set(port, (ipc_kobject_t)d, IKOT_DARWIN_OBJECT);
	return (port);
}

/*
 * A send right to port in the current task's space, and its name, or
 * MACH_PORT_NAME_NULL.  A no-senders request is armed if none is.
 */
mach_port_name_t
mach_dobj_copyout_send(void *portv)
{
	ipc_port_t port = portv, send, notify, previous;
	ipc_space_t space;

	if ((space = current_space()) == IS_NULL)
		return (MACH_PORT_NAME_NULL);
	send = ipc_port_make_send(port);
	ip_lock(port);
	if (ip_active(port) && port->ip_nsrequest == IP_NULL) {
		ip_unlock(port);
		notify = ipc_port_make_sonce(port);
		ip_lock(port);
		if (port->ip_nsrequest == IP_NULL) {
			ipc_port_nsrequest(port, port->ip_mscount, notify,
			    &previous);
			/* unlocked; previous is IP_NULL */
		} else {
			ip_unlock(port);
			ipc_port_release_sonce(notify);
		}
	} else
		ip_unlock(port);
	return (ipc_port_copyout_send(send, space));
}

/*
 * The object a send right in the current task's space names, if its port
 * is a darwin.ko object of these ops; *portp gets the port.  The caller's
 * lock keeps the object (see above).
 */
void *
mach_dobj_lookup(mach_port_name_t name, const struct mach_dobj_ops *ops,
    void **portp)
{
	ipc_object_t object = IO_NULL;
	struct mach_dobj *d;
	ipc_space_t space;
	ipc_port_t port;
	void *obj = NULL;

	if (!MACH_PORT_VALID(name) || (space = current_space()) == IS_NULL)
		return (NULL);
	if (ipc_object_translate(space, name, MACH_PORT_RIGHT_SEND,
	    &object) != KERN_SUCCESS)
		return (NULL);
	/* object is locked */
	port = (ipc_port_t)object;
	if (ip_active(port) && ip_kotype(port) == IKOT_DARWIN_OBJECT &&
	    (d = (struct mach_dobj *)port->ip_kobject) != NULL &&
	    d->ops == ops) {
		obj = d->obj;
		if (portp != NULL)
			*portp = port;
	}
	ip_unlock(port);
	return (obj);
}

u_int
mach_dobj_senders(void *portv)
{
	ipc_port_t port = portv;
	u_int n;

	ip_lock(port);
	n = port->ip_srights;
	ip_unlock(port);
	return (n);
}

/*
 * The port goes: off its object, its senders' rights dead.  No
 * no_senders call for it starts after this.
 */
void
mach_dobj_port_destroy(void *portv)
{
	ipc_port_t port = portv;
	struct mach_dobj *d;

	ip_lock(port);
	d = (struct mach_dobj *)port->ip_kobject;
	ip_unlock(port);
	ipc_kobject_set(port, IKO_NULL, IKOT_NONE);
	ipc_port_dealloc_kernel(port);
	free(d, M_MACH_DOBJ);
}

/*
 * No senders: handled on taskqueue_thread, with a port reference, since
 * the notification comes in the thread that dropped the last right,
 * which may hold IPC locks, and darwin.ko's handlers take sleepable ones.
 */
struct mach_dobj_ns {
	struct task	task;
	ipc_port_t	port;
};

static void
mach_dobj_ns_task(void *arg, int pending __unused)
{
	struct mach_dobj_ns *ns = arg;
	ipc_port_t port = ns->port, notify, previous;
	const struct mach_dobj_ops *ops = NULL;
	struct mach_dobj *d;

	ip_lock(port);
	if (!ip_active(port) || ip_kotype(port) != IKOT_DARWIN_OBJECT ||
	    (d = (struct mach_dobj *)port->ip_kobject) == NULL) {
		ip_unlock(port);
	} else if (port->ip_srights != 0) {
		/* a right made since the notification was sent: wait again */
		ip_unlock(port);
		notify = ipc_port_make_sonce(port);
		ip_lock(port);
		if (port->ip_nsrequest == IP_NULL)
			ipc_port_nsrequest(port, port->ip_mscount, notify,
			    &previous);
		else {
			ip_unlock(port);
			ipc_port_release_sonce(notify);
		}
	} else {
		ops = d->ops;		/* darwin.ko's, static */
		ip_unlock(port);
	}
	if (ops != NULL && ops->no_senders != NULL)
		ops->no_senders(port);
	ip_release(port);
	free(ns, M_MACH_DOBJ);
}

boolean_t
mach_dobj_notify(mach_msg_header_t *msg)
{
	ipc_port_t port = (ipc_port_t)msg->msgh_remote_port;
	struct mach_dobj_ns *ns;

	if (msg->msgh_id != MACH_NOTIFY_NO_SENDERS)
		return (FALSE);
	ns = malloc(sizeof(*ns), M_MACH_DOBJ, M_NOWAIT);
	if (ns == NULL) {
		printf("mach: a darwin.ko object's no-senders notification "
		    "lost (no memory)\n");
		return (TRUE);
	}
	ip_reference(port);
	ns->port = port;
	TASK_INIT(&ns->task, 0, mach_dobj_ns_task, ns);
	taskqueue_enqueue(taskqueue_thread, &ns->task);
	return (TRUE);
}

/* darwin.ko's unload, after destroying its ports: no handler still runs. */
void
mach_dobj_drain(void)
{

	taskqueue_drain_all(taskqueue_thread);
}
