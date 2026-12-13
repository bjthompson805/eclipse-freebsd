/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Fileports (xnu bsd/kern/kern_descrip.c, osfmk/kern/ipc_misc.c): a Mach
 * port (an IKOT_FILEPORT kobject) that holds an open file, so that a file
 * can travel in Mach messages as a send right.  fileport_makeport(fd)
 * makes one in the caller's space; fileport_makefd(name) gives the caller
 * a new descriptor for the file (close-on-exec, as xnu's).  The port's
 * send rights hold the file's reference: the no-senders notification drops
 * it.  libxpc carries descriptors this way (xpc_fd_create), and launchd
 * hands each service the sockets it made for it so (launch_activate_socket).
 * darwin.ko's syscalls 430 and 431 call in here.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/capsicum.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/kernel.h>
#include <sys/lock.h>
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

int	mach_fileport_makeport(struct thread *td, int fd,
	    mach_port_name_t *namep);
int	mach_fileport_makefd(struct thread *td, mach_port_name_t name,
	    int *fdp);
boolean_t mach_fileport_notify(mach_msg_header_t *msg);

/* xnu's fg_sendable(): the kinds of file that may travel. */
static bool
fileport_sendable(struct file *fp)
{

	switch (fp->f_type) {
	case DTYPE_VNODE:
	case DTYPE_SOCKET:
	case DTYPE_PIPE:
	case DTYPE_FIFO:
	case DTYPE_SHM:
		return (true);
	default:
		return (false);
	}
}

/*
 * fileport_makeport(fd, &name): a fileport for fd's file, its send right
 * in the caller's space.  EBADF for no such descriptor, EINVAL for a file
 * that can't be sent, EAGAIN if no port can be made.
 */
int
mach_fileport_makeport(struct thread *td, int fd, mach_port_name_t *namep)
{
	ipc_port_t port, send, notify, previous;
	mach_port_name_t name;
	struct file *fp;
	int error;

	if ((error = fget(td, fd, &cap_no_rights, &fp)) != 0)
		return (error);
	if (!fileport_sendable(fp)) {
		fdrop(fp, td);
		return (EINVAL);
	}
	port = ipc_port_alloc_kernel();
	if (port == IP_NULL) {
		fdrop(fp, td);
		return (EAGAIN);
	}
	/* fget's reference passes to the port */
	ipc_kobject_set(port, (ipc_kobject_t)fp, IKOT_FILEPORT);
	send = ipc_port_make_send(port);
	notify = ipc_port_make_sonce(port);
	ip_lock(port);
	ipc_port_nsrequest(port, port->ip_mscount, notify, &previous);
	/* port unlocked; previous is IP_NULL for a new port */
	name = ipc_port_copyout_send(send, current_space());
	if (!MACH_PORT_VALID(name))
		return (EINVAL);	/* the right went: no senders, freed */
	*namep = name;
	return (0);
}

/*
 * fileport_makefd(name): a new close-on-exec descriptor for the file of
 * the fileport name names in the caller's space.  EINVAL if name isn't a
 * send right to a fileport.
 */
int
mach_fileport_makefd(struct thread *td, mach_port_name_t name, int *fdp)
{
	ipc_object_t object = IO_NULL;
	ipc_port_t port;
	struct file *fp = NULL;
	int error;

	if (!MACH_PORT_NAME_VALID(name))
		return (EINVAL);
	if (ipc_object_translate(current_space(), name, MACH_PORT_RIGHT_SEND,
	    &object) != KERN_SUCCESS)
		return (EINVAL);
	/* object is locked */
	port = (ipc_port_t)object;
	if (ip_active(port) && ip_kotype(port) == IKOT_FILEPORT) {
		fp = (struct file *)port->ip_kobject;
		fhold(fp);
	}
	ip_unlock(port);
	if (fp == NULL)
		return (EINVAL);
	error = finstall(td, fp, fdp, O_CLOEXEC, NULL);
	fdrop(fp, td);
	return (error);
}

/* No senders left on a fileport: the port and its file reference go. */
boolean_t
mach_fileport_notify(mach_msg_header_t *msg)
{
	ipc_port_t port = (ipc_port_t)msg->msgh_remote_port;
	struct file *fp;

	if (msg->msgh_id != MACH_NOTIFY_NO_SENDERS)
		return (FALSE);
	ip_lock(port);
	if (!ip_active(port) || ip_kotype(port) != IKOT_FILEPORT) {
		ip_unlock(port);
		return (TRUE);
	}
	fp = (struct file *)port->ip_kobject;
	ip_unlock(port);
	ipc_kobject_set(port, IKO_NULL, IKOT_NONE);
	ipc_port_dealloc_kernel(port);
	fdrop(fp, curthread);
	return (TRUE);
}
