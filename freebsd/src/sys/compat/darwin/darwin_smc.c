/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * AppleSMC with no keys, for libSMC in the Apple root.
 *
 * Who needs it: PerfPowerServices.  PowerlogLiteOperators'
 * -[PLSMCMetricsAgent getAllKeys] lists the SMC's keys with
 * SMCGetKeyFromIndex(conn, i, &key) for i = 0, 1, ... and stops only when
 * it returns -4, the SMC's "index out of range" (result 0xb8).  With no
 * AppleSMC service SMCOpen fails, every call returns -1 (no connection),
 * and the loop ran forever: a whole core.
 *
 * libSMC's calls are IOConnectCallStructMethod(conn, 2 (kSMCHandleYPCEvent),
 * in, 168, out, 168) on a SMCKeyData_t: key at +0, keyInfo.dataSize at +28,
 * result at +40, the command (data8) at +42, data32 (the index) at +44.
 * This SMC has no keys: get-key-from-index (8) answers 0xb8, every other
 * command 0x84 (key not found).  Other selectors (open, close) succeed.
 * Each command is logged the first time, so the log shows who asks for
 * what.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>

#include <sys/mach/iokit.h>

#include <compat/darwin/darwin.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"

#define	kIOReturnSuccess	0
#define	kIOReturnBadArgument	0xe00002c2

#define	SMC_HANDLE_YPC_EVENT	2	/* the selector */
#define	SMC_PARAM_SIZE		168	/* SMCKeyData_t */
#define	SMC_RESULT		40
#define	SMC_DATA8		42	/* the command */
#define	SMC_CMD_KEY_FROM_INDEX	8
#define	SMC_KEY_NOT_FOUND	0x84
#define	SMC_INDEX_RANGE		0xb8

static darwin_seen_t smc_seen;		/* the selectors logged */
static darwin_seen_t smc_cmds;		/* the commands logged */

static int
smc_open(void *arg __unused, uint32_t type __unused, struct proc *p __unused,
    void **privp)
{

	*privp = NULL;
	return (kIOReturnSuccess);
}

static void
smc_close(void *priv __unused)
{
}

static int
smc_method(void *priv __unused, struct iokit_call *c)
{
	uint8_t *out;
	uint8_t cmd;

	if (c->selector != SMC_HANDLE_YPC_EVENT) {
		darwin_iokit_log_call("smc", smc_seen, c);
		memset(c->scalar_out, 0, c->scalar_out_cnt * sizeof(uint64_t));
		if (c->struct_out != NULL)
			memset(c->struct_out, 0, c->struct_out_size);
		c->ool_out_size = 0;
		return (kIOReturnSuccess);
	}
	if (c->struct_in == NULL || c->struct_in_size != SMC_PARAM_SIZE ||
	    c->struct_out == NULL || c->struct_out_size < SMC_PARAM_SIZE)
		return (kIOReturnBadArgument);
	cmd = ((const uint8_t *)c->struct_in)[SMC_DATA8];
	if (darwin_first_seen(smc_cmds, cmd))
		darwin_log("darwin: smc: pid %d (%s) command %u key %4.4s\n",
		    curproc->p_pid, curproc->p_comm, cmd,
		    (const char *)c->struct_in);
	out = c->struct_out;
	memcpy(out, c->struct_in, SMC_PARAM_SIZE);
	out[SMC_RESULT] = cmd == SMC_CMD_KEY_FROM_INDEX ? SMC_INDEX_RANGE :
	    SMC_KEY_NOT_FOUND;
	c->struct_out_size = SMC_PARAM_SIZE;
	c->ool_out_size = 0;
	return (kIOReturnSuccess);
}

static const struct iokit_uc_ops smc_ops = {
	.open = smc_open,
	.close = smc_close,
	.method = smc_method,
};

/* Under res (IOResources); matched by class, as IOServiceMatching("AppleSMC"). */
void
darwin_smc_init(struct iokit_object *res)
{
	struct iokit_object *e;

	memset(smc_seen, 0, sizeof(smc_seen));
	memset(smc_cmds, 0, sizeof(smc_cmds));
	e = iokit_entry_create(ENTRY_CLASSES("AppleSMCKeysEndpoint\0AppleSMC"),
	    "AppleSMCKeysEndpoint");
	iokit_entry_set_property(e, "IOUserClientClass",
	    iokit_value_string("AppleSMCClient"));
	iokit_entry_set_userclient(e, "AppleSMCClient", &smc_ops, NULL);
	iokit_entry_attach(e, res, IOKIT_PLANE_SERVICE);
}
