/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * IOWatchdog, a watchdog that is never armed, for watchdogd in the Apple
 * root.
 *
 * watchdogd looks the IOWatchdog service up, opens it and calls scalar
 * methods (kIOWatchdogDaemonCheckEnabled, ...CheckUserspaceDefanged,
 * ...Checkin, ...DisableUserspaceMonitoring).  With no such service it
 * logged "failed to discover watchdog KEXT service" and trapped (SIGTRAP),
 * and launchd started it again about once a minute; only in a virtual
 * machine does it exit quietly without one.  Nothing here resets the
 * machine, so every call succeeds with zeroed outputs (enabled: no).
 * Each selector is logged the first time, so the log shows what it asks.
 *
 * watchdogd also looks up the primary PMU, IOServiceMatching("IOService")
 * with IOPropertyMatch { IOPMUPrimary = 1 }, asserts it is there, and sets
 * its IOPMUBootStage (0xfe), logging if that fails.  The entry here is
 * that match and no more: a plain IOService named pmu (the Mac's is a
 * SPMI PMU driver, not modelled), without the boot stage register.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>

#include <sys/mach/iokit.h>

#include <compat/darwin/darwin.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"

#define	kIOReturnSuccess	0

static darwin_seen_t wd_seen;		/* the selectors logged */

static int
wd_open(void *arg __unused, uint32_t type __unused, struct proc *p __unused,
    void **privp)
{

	*privp = NULL;
	return (kIOReturnSuccess);
}

static void
wd_close(void *priv __unused)
{
}

static int
wd_method(void *priv __unused, struct iokit_call *c)
{

	darwin_iokit_log_call("watchdog", wd_seen, c);
	memset(c->scalar_out, 0, c->scalar_out_cnt * sizeof(uint64_t));
	if (c->struct_out != NULL)
		memset(c->struct_out, 0, c->struct_out_size);
	c->ool_out_size = 0;
	return (kIOReturnSuccess);
}

static const struct iokit_uc_ops wd_ops = {
	.open = wd_open,
	.close = wd_close,
	.method = wd_method,
};

/* Under res (IOResources); matched by class, as IOServiceMatching("IOWatchdog"). */
void
darwin_watchdog_init(struct iokit_object *res)
{
	struct iokit_object *e;

	memset(wd_seen, 0, sizeof(wd_seen));
	e = iokit_entry_create(ENTRY_CLASSES("IOWatchdog"), "IOWatchdog");
	iokit_entry_set_property(e, "IOUserClientClass",
	    iokit_value_string("IOWatchdogUserClient"));
	iokit_entry_set_userclient(e, "IOWatchdogUserClient", &wd_ops, NULL);
	iokit_entry_attach(e, res, IOKIT_PLANE_SERVICE);

	e = iokit_entry_create("IOService\0IORegistryEntry\0", "pmu");
	iokit_entry_set_property(e, "IOPMUPrimary", iokit_value_number(1, 32));
	iokit_entry_attach(e, res, IOKIT_PLANE_SERVICE);
}
