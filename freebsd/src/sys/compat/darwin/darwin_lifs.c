/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * lifs.kext's service, for FSKit in the Apple root: com_apple_filesystems_lifs
 * (IOResources, user client AppleLIFSUserClient), the kernel half of FSKit's
 * user-space file systems (msdos, exfat, ntfs, ...: "LiveFS").
 *
 * Who needs it first: DiskArbitration.  It probes a new disk with each file
 * system it knows; FSKit's are probed through fskitd (DA logs "FSClient
 * setting up privileged connection to fskitd" and waits for the answer).
 * fskitd starts by giving the kernel a Mach port through this user client
 * ("-[FSKitDaemon start]"); with no service it logs "Didn't find matching
 * client", "get client returned e0000001", "ERROR: sending mach port to
 * kernel" and exits, launchd starts it again ten seconds later, and DA's
 * probe never ends: so neither does a disk image's attach, which waits for
 * DA ("Waiting for disk arbitration to finish mount", diskimagesiod).
 *
 * The probes themselves are user space (the FSKit modules read the raw
 * disk); only an FSKit mount needs the kernel, and none is wanted yet.  So
 * this is the service and its user client and no file system: every call
 * is taken and answered with zeros, and logged (each selector's first) so
 * that a run shows what fskitd asks of it.  NOT DECODED YET.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>

#include <sys/mach/iokit.h>

#include <compat/darwin/darwin.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"

#define	kIOReturnSuccess	0

static darwin_seen_t lifs_seen;		/* the selectors logged */

static int
lifs_open(void *arg __unused, uint32_t type, struct proc *p, void **privp)
{

	darwin_log("darwin: lifs: pid %d (%s) opened it, type %u\n",
	    p->p_pid, p->p_comm, type);
	*privp = NULL;
	return (kIOReturnSuccess);
}

static void
lifs_close(void *priv __unused)
{

	darwin_log("darwin: lifs: closed\n");
}

static int
lifs_method(void *priv __unused, struct iokit_call *c)
{
	uint32_t i;

	darwin_iokit_log_call("lifs", lifs_seen, c);
	/* taken, answered with zeros of the size the caller left room for */
	for (i = 0; i < c->scalar_out_cnt; i++)
		c->scalar_out[i] = 0;
	if (c->struct_out != NULL)
		memset(c->struct_out, 0, c->struct_out_size);
	c->ool_out_size = 0;
	return (kIOReturnSuccess);
}

static void
lifs_notify_port(void *priv __unused, uint32_t type, void *port,
    uint64_t reference)
{

	darwin_log("darwin: lifs: pid %d (%s): notification port type %u "
	    "reference 0x%jx%s\n", curproc->p_pid, curproc->p_comm, type,
	    (uintmax_t)reference, port == NULL ? " (taken away)" : "");
	iokit_port_release(port);
}

static const struct iokit_uc_ops lifs_ops = {
	.open = lifs_open,
	.close = lifs_close,
	.method = lifs_method,
	.notify_port = lifs_notify_port,
};

/* Under res (IOResources), as the kext's personality. */
void
darwin_lifs_init(struct iokit_object *res)
{
	struct iokit_object *e;

	memset(lifs_seen, 0, sizeof(lifs_seen));
	e = iokit_entry_create(ENTRY_CLASSES("com_apple_filesystems_lifs"),
	    "com_apple_filesystems_lifs");
	iokit_entry_set_property(e, "IOClass",
	    iokit_value_string("com_apple_filesystems_lifs"));
	iokit_entry_set_property(e, "IOProviderClass",
	    iokit_value_string("IOResources"));
	iokit_entry_set_property(e, "IOMatchCategory",
	    iokit_value_string("com_apple_filesystems_lifs"));
	iokit_entry_set_property(e, "CFBundleIdentifier",
	    iokit_value_string("com.apple.filesystems.lifs"));
	iokit_entry_set_userclient(e, "AppleLIFSUserClient", &lifs_ops, NULL);
	iokit_entry_attach(e, res, IOKIT_PLANE_SERVICE);
}
