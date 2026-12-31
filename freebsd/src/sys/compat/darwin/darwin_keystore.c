/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * AppleKeyStore, for libaks (AppleKeyStore.framework) in the Apple root.
 *
 * On a Mac the AppleSEPKeyStore kext (IOResources, user client
 * AppleKeyStoreUserClient) carries libaks's calls to the Secure Enclave's
 * key store. libaks opens IOService:/IOResources/AppleKeyStore (or matches
 * the name), connect type 0, and calls selector 0 with nothing as a probe:
 * it must succeed. From the kext (handleUserClientSelector; index =
 * selector - 1): selector 43 is a reference-key operation, one scalar in
 * (the keybag handle, -1 passed through as is) and a DER request in, the
 * DER reply out (libaks gives 0x8000 of room, so out of line); the kext
 * sends it as the key store's PERFORM_OPERATION (0x22).
 *
 * Here selector 43 goes to apple_sep's apple_sep_sks_op, which sends only
 * "oskgp" (a system key's public half: mobileactivationd's verify_oic
 * reads the OIK, system key 6 generation 2) and refuses every other
 * operation before it reaches the enclave. Selector 84
 * (aks_fv_sidp_status) answers kIOReturnUnsupportedMode.
 *
 * Selectors 7 (aks_get_lock_state), 17 (aks_get_device_state) and 35
 * (aks_get_extended_device_state, the same request and reply as 17), one
 * scalar in (the keybag handle: -3 for the device, -uid for a user), ask
 * whether files are readable: MobileKeyBag's MKBDeviceUnlockedSinceBoot
 * and MKBUserUnlockedSinceBoot are bit 2 of 7's answer, and
 * MKBGetDeviceLockState is the "sls" of 17's, or of 35's when its caller
 * asks for the extended state (chronod). No file here is locked by a key
 * class, so every keybag is unlocked and has been. With them
 * refused, macOS holds that no one has unlocked it since boot (7) or that
 * its state is unknown (35), and chronod keeps the widgets at their
 * placeholders.
 *
 * Every other selector answers kIOReturnUnsupported, logged once each.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/linker.h>
#include <sys/malloc.h>
#include <sys/proc.h>

#include <machine/atomic.h>

#include <sys/mach/iokit.h>

#include <arm64/apple/apple_sep.h>

#include <compat/darwin/darwin.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"

#define	kIOReturnSuccess	0
#define	kIOReturnError		((int)0xe00002bc)
#define	kIOReturnBadArgument	((int)0xe00002c2)
#define	kIOReturnUnsupported	((int)0xe00002c7)
#define	kIOReturnBusy		((int)0xe00002d5)
#define	kIOReturnTimeout	((int)0xe00002d6)
#define	kIOReturnNotReady	((int)0xe00002d8)
#define	kIOReturnNoSpace	((int)0xe00002db)
#define	kIOReturnNotPermitted	((int)0xe00002e2)
#define	kIOReturnUnsupportedMode ((int)0xe00002e6)

#define	AKS_SEL_PROBE		0
#define	AKS_SEL_GET_LOCK_STATE	7
#define	AKS_SEL_GET_DEVICE_STATE 17
#define	AKS_SEL_GET_EXT_DEVICE_STATE 35
#define	AKS_SEL_REF_KEY_OP	43
#define	AKS_SEL_FV_SIDP_STATUS	84

/* The state's flags: 1 is locked, 2 no passcode, 4 unlocked since boot. */
#define	AKS_STATE_BEEN_UNLOCKED	0x4

/*
 * aks_get_device_state's reply: a DER set of (name, integer) sequences.
 * libaks reads a name that is missing as 0.
 */
static const uint8_t darwin_aks_device_state[] = {
	0x31, 19,
	0x30, 7, 0x0c, 2, 's', 's', 0x02, 1, AKS_STATE_BEEN_UNLOCKED,
	0x30, 8, 0x0c, 3, 's', 'l', 's', 0x02, 1, 0,	/* 0: unlocked */
};

static darwin_seen_t darwin_aks_seen;
static u_int darwin_aks_logged;

static int
darwin_aks_open(void *arg __unused, uint32_t type, struct proc *p,
    void **privp)
{

	if (type != 0)
		darwin_log("darwin: AppleKeyStore: pid %d (%s) opens connect type "
		    "%u\n", p->p_pid, p->p_comm, type);
	*privp = NULL;
	return (kIOReturnSuccess);
}

static void
darwin_aks_close(void *priv __unused)
{
}

static int
darwin_aks_ref_key_op(struct iokit_call *c)
{
	apple_sep_sks_op_t *fn;
	struct linker_file *lf;
	uint8_t *der, *out;
	size_t der_len, room, out_len;
	int32_t status;
	int error, ret;

	der_len = c->struct_in_size > 0 ? c->struct_in_size : c->ool_in_size;
	room = c->ool_out_size > 0 ? c->ool_out_size : c->struct_out_size;
	c->scalar_out_cnt = 0;
	if (c->scalar_in_cnt != 1 || der_len == 0 ||
	    der_len > APPLE_SEP_SKS_MAX_DER)
		return (kIOReturnBadArgument);
	room = MIN(room, APPLE_SEP_SKS_MAX_OUT);
	der = malloc(der_len, M_TEMP, M_WAITOK);
	out = malloc(APPLE_SEP_SKS_MAX_OUT, M_TEMP, M_WAITOK | M_ZERO);
	error = 0;
	if (c->struct_in_size > 0)
		memcpy(der, c->struct_in, der_len);
	else
		error = copyin((void *)(uintptr_t)c->ool_in, der, der_len);
	if (error != 0) {
		c->struct_out_size = 0;
		c->ool_out_size = 0;
		ret = kIOReturnBadArgument;
		goto done;
	}

	out_len = room;
	status = 0;
	fn = (apple_sep_sks_op_t *)darwin_sep_lookup("apple_sep_sks_op", &lf);
	if (fn != NULL) {
		error = fn((int32_t)c->scalar_in[0], der, der_len, out,
		    &out_len, &status);
		darwin_sep_release(lf);
	} else
		error = ENXIO;
	switch (error) {
	case 0:
		ret = status == 0 ? kIOReturnSuccess : kIOReturnError;
		break;
	case EPERM:
		ret = kIOReturnNotPermitted;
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
	if (ret != kIOReturnSuccess) {
		out_len = 0;
		if (atomic_fetchadd_int(&darwin_aks_logged, 1) < 32)
			darwin_log("darwin: AppleKeyStore: pid %d (%s) ref-key "
			    "operation on keybag %d: error %d, status %d -> "
			    "%#x\n", curproc->p_pid, curproc->p_comm,
			    (int32_t)c->scalar_in[0], error, status, ret);
	}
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
	free(der, M_TEMP);
	free(out, M_TEMP);
	return (ret);
}

static int
darwin_aks_method(void *priv __unused, struct iokit_call *c)
{
	u_int sel = c->selector;

	switch (sel) {
	case AKS_SEL_PROBE:
		c->scalar_out_cnt = 0;
		c->struct_out_size = 0;
		c->ool_out_size = 0;
		return (kIOReturnSuccess);
	case AKS_SEL_GET_LOCK_STATE:
		c->struct_out_size = 0;
		c->ool_out_size = 0;
		if (c->scalar_in_cnt != 1 || c->scalar_out_cnt < 1) {
			c->scalar_out_cnt = 0;
			return (kIOReturnBadArgument);
		}
		c->scalar_out[0] = AKS_STATE_BEEN_UNLOCKED;
		c->scalar_out_cnt = 1;
		return (kIOReturnSuccess);
	case AKS_SEL_GET_DEVICE_STATE:
	case AKS_SEL_GET_EXT_DEVICE_STATE:
		/* libaks gives 4096 bytes of room, so never out of line. */
		c->scalar_out_cnt = 0;
		c->ool_out_size = 0;
		if (c->scalar_in_cnt != 1 ||
		    c->struct_out_size < sizeof(darwin_aks_device_state)) {
			c->struct_out_size = 0;
			return (kIOReturnBadArgument);
		}
		memcpy(c->struct_out, darwin_aks_device_state,
		    sizeof(darwin_aks_device_state));
		c->struct_out_size = sizeof(darwin_aks_device_state);
		return (kIOReturnSuccess);
	case AKS_SEL_REF_KEY_OP:
		return (darwin_aks_ref_key_op(c));
	case AKS_SEL_FV_SIDP_STATUS:
		/*
		 * aks_fv_sidp_status (4 scalars in): Setup Assistant asks
		 * it at start (-[MacBuddyAppDelegate init], "SIPD check")
		 * and puts up its security repair alert for any error but
		 * this one, which it takes as "nothing to check here".
		 * No state is made up for it (my choice).
		 */
		c->scalar_out_cnt = 0;
		c->struct_out_size = 0;
		c->ool_out_size = 0;
		return (kIOReturnUnsupportedMode);
	}
	if (darwin_first_seen(darwin_aks_seen, sel))
		darwin_log("darwin: AppleKeyStore: pid %d (%s) selector %u "
		    "(%u scalars, %u+%ju bytes in): unsupported\n",
		    curproc->p_pid, curproc->p_comm, sel, c->scalar_in_cnt,
		    c->struct_in_size, (uintmax_t)c->ool_in_size);
	c->scalar_out_cnt = 0;
	c->struct_out_size = 0;
	c->ool_out_size = 0;
	return (kIOReturnUnsupported);
}

static const struct iokit_uc_ops darwin_aks_ops = {
	.open = darwin_aks_open,
	.close = darwin_aks_close,
	.method = darwin_aks_method,
};

/* AppleKeyStore under res (IOResources), as the kext's personality. */
void
darwin_keystore_init(struct iokit_object *res)
{
	struct iokit_object *e;

	memset(darwin_aks_seen, 0, sizeof(darwin_aks_seen));
	darwin_aks_logged = 0;
	e = iokit_entry_create(ENTRY_CLASSES("AppleKeyStore"),
	    "AppleKeyStore");
	iokit_entry_set_userclient(e, "AppleKeyStoreUserClient",
	    &darwin_aks_ops, NULL);
	iokit_entry_attach(e, res, IOKIT_PLANE_SERVICE);
}
