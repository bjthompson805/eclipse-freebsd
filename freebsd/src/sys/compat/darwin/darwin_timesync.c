/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * IOTimeSyncFamily's services, for clocksyncd (TimeSync.framework's
 * daemon): IOTimeSyncRootService under IOResources (the kext's
 * personality), and below it the daemon service and the clock manager.
 *
 * clocksyncd's main thread waits, with no timeout, for an
 * IOTimeSyncDaemonService to match before it answers anyone, and
 * QuartzCore's first use of TimeSync is a synchronous XPC call to it:
 * without the service, WindowServer hangs in SLXServer's startup.  There
 * are no time-sync domains or clocks here (no gPTP, no audio or video
 * clocks), so the user clients are darwin_iokit.c's stubs: every call
 * succeeds with nothing in it, and each new selector is logged.
 */

#include <sys/param.h>
#include <sys/systm.h>

#include <sys/mach/iokit.h>

#include <compat/darwin/darwin.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"

static struct darwin_iokit_stub darwin_timesync_daemon = {
	.cls = "IOTimeSyncDaemonUserClient",
};
static struct darwin_iokit_stub darwin_timesync_clockmgr = {
	.cls = "IOTimeSyncClockManagerUserClient",
};
static struct darwin_iokit_stub darwin_timesync_gptp = {
	.cls = "IOTimeSyncgPTPManagerUserClient",
};

void
darwin_timesync_init(struct iokit_object *res)
{
	struct iokit_object *root, *daemon, *mgr, *gptp;

	root = iokit_entry_create(ENTRY_CLASSES("IOTimeSyncRootService"),
	    "IOTimeSyncRootService");
	iokit_entry_attach(root, res, IOKIT_PLANE_SERVICE);

	daemon = iokit_entry_create(ENTRY_CLASSES("IOTimeSyncDaemonService"),
	    "IOTimeSyncDaemonService");
	darwin_iokit_stub_userclient(daemon, &darwin_timesync_daemon);
	iokit_entry_attach(daemon, root, IOKIT_PLANE_SERVICE);

	mgr = iokit_entry_create(ENTRY_CLASSES("IOTimeSyncClockManager"),
	    "IOTimeSyncClockManager");
	darwin_iokit_stub_userclient(mgr, &darwin_timesync_clockmgr);
	iokit_entry_attach(mgr, root, IOKIT_PLANE_SERVICE);

	/* TSDgPTPManager (QuartzCore's TSgPTPManager) waits for this one */
	gptp = iokit_entry_create(ENTRY_CLASSES("IOTimeSyncgPTPManager"),
	    "IOTimeSyncgPTPManager");
	darwin_iokit_stub_userclient(gptp, &darwin_timesync_gptp);
	iokit_entry_attach(gptp, root, IOKIT_PLANE_SERVICE);
}
