/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * BootPolicy, for libbootpolicy in the Apple root (mobileactivationd's
 * bootpolicy_get_oic, the security mode, the booted LocalPolicy, ...).
 *
 * On a Mac the BootPolicy kext (IOResources, user client
 * BootPolicyUserClient) carries libbootpolicy's requests to the Secure
 * Enclave's boot-policy service: IOServiceOpen type 0, then struct method
 * 0 with a "hcPB" frame in and room for a "hrPB" frame out (the OIC read
 * gives 32 bytes and 0x1024 of room, so its output is out of line). Here
 * apple_sep(4) sends it to the same service, and refuses every operation
 * that writes before it reaches the enclave; this file only finds
 * apple_sep_pnon_call (a linker reference while it runs, so darwin.ko
 * neither depends on nor loads apple_sep) and moves the buffers.
 *
 * Only root opens it (the kext wants an entitlement darwin.ko can't
 * check). Without a ready enclave every call is kIOReturnNotReady.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/linker.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/proc.h>
#include <sys/sx.h>
#include <sys/ucred.h>

#include <machine/atomic.h>

#include <sys/mach/iokit.h>

#include <arm64/apple/apple_sep.h>

#include <compat/darwin/darwin.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"

#define	kIOReturnSuccess	0
#define	kIOReturnError		((int)0xe00002bc)
#define	kIOReturnNotPrivileged	((int)0xe00002c1)
#define	kIOReturnBadArgument	((int)0xe00002c2)
#define	kIOReturnUnsupported	((int)0xe00002c7)
#define	kIOReturnBusy		((int)0xe00002d5)
#define	kIOReturnTimeout	((int)0xe00002d6)
#define	kIOReturnNotReady	((int)0xe00002d8)
#define	kIOReturnNoSpace	((int)0xe00002db)
#define	kIOReturnNotPermitted	((int)0xe00002e2)

#define	BP_SEP_MODULE		"apple_sep"	/* MODULE_VERSION's */
#define	BP_SEP_DRIVER		"simplebus/apple_sep"	/* DRIVER_MODULE's */
#define	BP_SEP_CALL		"apple_sep_pnon_call"

static u_int darwin_bp_logged;

static int
darwin_bp_open(void *arg __unused, uint32_t type, struct proc *p,
    void **privp)
{

	if (p->p_ucred->cr_uid != 0) {
		darwin_log("darwin: BootPolicy: pid %d (%s) isn't root\n",
		    p->p_pid, p->p_comm);
		return (kIOReturnNotPrivileged);
	}
	if (type != 0)
		darwin_log("darwin: BootPolicy: pid %d (%s) opens connect type "
		    "%u\n", p->p_pid, p->p_comm, type);
	*privp = NULL;
	return (kIOReturnSuccess);
}

static void
darwin_bp_close(void *priv __unused)
{
}

/*
 * A function of apple_sep's, with the module held until
 * darwin_sep_release(); NULL if it isn't loaded. Also for
 * darwin_keystore.c.
 */
void *
darwin_sep_lookup(const char *name, struct linker_file **lfp)
{
	linker_file_t lf;
	void *fn;
	bool loaded;

	/*
	 * Loaded? (MODULE_VERSION's name is only linker metadata: the
	 * module object is the driver's.) linker_reference_module would
	 * load it otherwise.
	 */
	MOD_SLOCK;
	loaded = module_lookupbyname(BP_SEP_DRIVER) != NULL;
	MOD_SUNLOCK;
	if (!loaded || linker_reference_module(BP_SEP_MODULE, NULL, &lf) != 0)
		return (NULL);
	fn = linker_file_lookup_symbol(lf, name, 0);
	if (fn == NULL) {
		linker_release_module(NULL, NULL, lf);
		return (NULL);
	}
	*lfp = lf;
	return (fn);
}

void
darwin_sep_release(struct linker_file *lf)
{

	linker_release_module(NULL, NULL, lf);
}

/* apple_sep's call; ENXIO if it isn't loaded. */
static int
darwin_bp_sep(const void *req, size_t req_len, void *reply,
    size_t *reply_len, uint32_t *status)
{
	apple_sep_pnon_call_t *fn;
	linker_file_t lf;
	int error;

	fn = (apple_sep_pnon_call_t *)darwin_sep_lookup(BP_SEP_CALL, &lf);
	if (fn == NULL)
		return (ENXIO);
	error = fn(req, req_len, reply, reply_len, status);
	darwin_sep_release(lf);
	return (error);
}

static int
darwin_bp_method(void *priv __unused, struct iokit_call *c)
{
	uint8_t *in, *out;
	size_t in_len, out_room, out_len;
	uint32_t status;
	int error, ret;

	if (c->selector != 0 || c->scalar_in_cnt != 0) {
		darwin_log("darwin: BootPolicy: pid %d (%s) selector %u "
		    "(%u scalars in)\n", curproc->p_pid, curproc->p_comm,
		    c->selector, c->scalar_in_cnt);
		return (kIOReturnUnsupported);
	}
	in_len = c->struct_in_size > 0 ? c->struct_in_size : c->ool_in_size;
	out_room = c->ool_out_size > 0 ? c->ool_out_size : c->struct_out_size;
	c->scalar_out_cnt = 0;
	if (in_len < 8 || in_len > APPLE_SEP_PNON_MAX_IN || out_room == 0)
		return (kIOReturnBadArgument);
	out_room = MIN(out_room, APPLE_SEP_PNON_MAX_OUT);

	in = malloc(in_len, M_TEMP, M_WAITOK);
	out = malloc(APPLE_SEP_PNON_MAX_OUT, M_TEMP, M_WAITOK | M_ZERO);
	error = 0;
	if (c->struct_in_size > 0)
		memcpy(in, c->struct_in, in_len);
	else
		error = copyin((void *)(uintptr_t)c->ool_in, in, in_len);
	if (error != 0) {
		c->struct_out_size = 0;
		c->ool_out_size = 0;
		ret = kIOReturnBadArgument;
		goto done;
	}

	out_len = out_room;
	status = 0;
	error = darwin_bp_sep(in, in_len, out, &out_len, &status);
	switch (error) {
	case 0:
		ret = status == 0 ? kIOReturnSuccess : kIOReturnError;
		break;
	case EPERM:
		ret = kIOReturnNotPermitted;	/* a write: refused */
		break;
	case EMSGSIZE:
		ret = kIOReturnNoSpace;
		break;
	case EBUSY:
		ret = kIOReturnBusy;
		break;
	case ETIMEDOUT:
		ret = kIOReturnTimeout;
		break;
	case ENXIO:
	case ENODEV:
		ret = kIOReturnNotReady;
		break;
	default:
		ret = kIOReturnError;
	}
	if (ret != kIOReturnSuccess)
		out_len = 0;
	if (ret != kIOReturnSuccess &&
	    atomic_fetchadd_int(&darwin_bp_logged, 1) < 32)
		darwin_log("darwin: BootPolicy: pid %d (%s) operation %#x: error "
		    "%d, status %u -> %#x\n", curproc->p_pid, curproc->p_comm,
		    le32dec(in + 4), error, status, ret);

	if (c->ool_out_size > 0) {
		if (out_len > 0 && copyout(out, (void *)(uintptr_t)c->ool_out,
		    out_len) != 0)
			ret = kIOReturnBadArgument;
		c->ool_out_size = ret == kIOReturnSuccess ? out_len : 0;
		c->struct_out_size = 0;
	} else {
		memcpy(c->struct_out, out, out_len);
		c->struct_out_size = out_len;
	}
done:
	free(in, M_TEMP);
	free(out, M_TEMP);
	return (ret);
}

static const struct iokit_uc_ops darwin_bp_ops = {
	.open = darwin_bp_open,
	.close = darwin_bp_close,
	.method = darwin_bp_method,
};

/* BootPolicy under res (IOResources), as the kext's personality. */
void
darwin_bootpolicy_init(struct iokit_object *res)
{
	struct iokit_object *e;

	darwin_bp_logged = 0;
	e = iokit_entry_create(ENTRY_CLASSES("BootPolicy"), "BootPolicy");
	iokit_entry_set_userclient(e, "BootPolicyUserClient", &darwin_bp_ops,
	    NULL);
	iokit_entry_attach(e, res, IOKIT_PLANE_SERVICE);
}
