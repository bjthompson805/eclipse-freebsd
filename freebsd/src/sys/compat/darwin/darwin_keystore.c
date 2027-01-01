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
 * Selectors 10 (aks_wrap_key) and 11 (aks_unwrap_key) wrap a key with a
 * class key of the keybag; two scalars in, the keybag handle and the class,
 * the key in and the other form of it out, and for 10 the class used as a
 * scalar out. secd keeps the data protection keychain's keys this way, so
 * without them macOS can store no account or password. A Mac's class keys
 * never leave the enclave, but apple_sep writes nothing to it on purpose:
 * here they come from a key of this installation (compat.darwin.
 * keystore_key, which rc.d/darwin sets from a file of the host's that the
 * jail can't see). That is weaker: whoever can read the host's disk as root
 * can read the keychain. The wrapping is AES key wrap (RFC 3394), which
 * also shows whether the data is right. The keybag isn't part of it, as
 * the device's (-3) and the user's name the same keys here.
 *
 * secd deletes an item whose key answers kIOReturnError to 11, as one that
 * can never be read again. So only data that doesn't fit the key gets that;
 * without a key it is kIOReturnNotReady, which only fails the request.
 *
 * Every other selector answers kIOReturnUnsupported, logged once each.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/linker.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/sx.h>
#include <sys/sysctl.h>

#include <crypto/rijndael/rijndael.h>
#include <crypto/sha2/sha256.h>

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
#define	kIOReturnUnsupportedMode ((int)0xe00002e6)

#define	AKS_SEL_PROBE		0
#define	AKS_SEL_GET_LOCK_STATE	7
#define	AKS_SEL_WRAP_KEY	10
#define	AKS_SEL_UNWRAP_KEY	11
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

SYSCTL_DECL(_compat_darwin);

/* The entitlement libaks's callers have for wrapping keys (secd's). */
#define	AKS_KEYS_ENTITLEMENT	"com.apple.keystore.access-keychain-keys"

#define	AKS_ROOT_KEY_LEN	32
#define	AKS_WRAP_EXTRA		8	/* RFC 3394's check value */
#define	AKS_WRAP_MIN		16
#define	AKS_WRAP_MAX		128

static uint8_t darwin_aks_root_key[AKS_ROOT_KEY_LEN];
static bool darwin_aks_have_key;
static struct sx darwin_aks_key_sx;
SX_SYSINIT(darwin_aks_key_sx, &darwin_aks_key_sx, "darwin keystore key");

/*
 * compat.darwin.keystore_key: written, the installation's key as 64 hex
 * digits; read, only whether there is one. Not writable from a jail.
 */
static int
darwin_aks_key_sysctl(SYSCTL_HANDLER_ARGS)
{
	char hex[2 * AKS_ROOT_KEY_LEN + 1];
	uint8_t key[AKS_ROOT_KEY_LEN];
	const char *state;
	size_t len;
	int c, error, i;

	sx_slock(&darwin_aks_key_sx);
	state = darwin_aks_have_key ? "set" : "unset";
	sx_sunlock(&darwin_aks_key_sx);
	error = SYSCTL_OUT(req, state, strlen(state) + 1);
	if (error != 0 || req->newptr == NULL)
		return (error);

	/* sysctl(8) sends the string with or without its NUL. */
	len = req->newlen - req->newidx;
	if (len != sizeof(hex) && len != sizeof(hex) - 1)
		return (EINVAL);
	memset(hex, 0, sizeof(hex));
	memset(key, 0, sizeof(key));
	error = SYSCTL_IN(req, hex, len);
	for (i = 0; error == 0 && i < 2 * AKS_ROOT_KEY_LEN; i++) {
		c = hex[i];
		if (c >= '0' && c <= '9')
			c -= '0';
		else if (c >= 'a' && c <= 'f')
			c -= 'a' - 10;
		else if (c >= 'A' && c <= 'F')
			c -= 'A' - 10;
		else
			error = EINVAL;
		key[i / 2] = key[i / 2] << 4 | (c & 0xf);
	}
	if (error == 0 && hex[2 * AKS_ROOT_KEY_LEN] != '\0')
		error = EINVAL;
	if (error == 0) {
		sx_xlock(&darwin_aks_key_sx);
		memcpy(darwin_aks_root_key, key, sizeof(key));
		darwin_aks_have_key = true;
		sx_xunlock(&darwin_aks_key_sx);
	}
	explicit_bzero(hex, sizeof(hex));
	explicit_bzero(key, sizeof(key));
	return (error);
}
SYSCTL_PROC(_compat_darwin, OID_AUTO, keystore_key,
    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_MPSAFE, NULL, 0,
    darwin_aks_key_sysctl, "A",
    "AppleKeyStore's key for this installation (reads as set or unset)");

/* Class class's key, ready for AES; false without the installation's. */
static bool
darwin_aks_class_key(uint32_t class, rijndael_ctx *aes)
{
	static const char label[] = "darwin.ko AppleKeyStore class key 1";
	uint8_t key[SHA256_DIGEST_LENGTH], n[4];
	SHA256_CTX sha;
	bool have;

	le32enc(n, class);
	SHA256_Init(&sha);
	sx_slock(&darwin_aks_key_sx);
	have = darwin_aks_have_key;
	SHA256_Update(&sha, darwin_aks_root_key, sizeof(darwin_aks_root_key));
	sx_sunlock(&darwin_aks_key_sx);
	SHA256_Update(&sha, label, sizeof(label));
	SHA256_Update(&sha, n, sizeof(n));
	SHA256_Final(key, &sha);
	if (have)
		rijndael_set_key(aes, key, 256);
	explicit_bzero(key, sizeof(key));
	explicit_bzero(&sha, sizeof(sha));
	return (have);
}

/* RFC 3394, 2.2.1: len bytes (a multiple of 8) to len + 8. */
static void
darwin_aks_wrap(const rijndael_ctx *aes, const uint8_t *in, size_t len,
    uint8_t *out)
{
	uint8_t b[16];
	uint64_t t;
	size_t i, n;
	int j;

	n = len / 8;
	memset(b, 0xa6, 8);
	memcpy(out + 8, in, len);
	for (j = 0, t = 1; j < 6; j++)
		for (i = 1; i <= n; i++, t++) {
			memcpy(b + 8, out + 8 * i, 8);
			rijndael_encrypt(aes, b, b);
			memcpy(out + 8 * i, b + 8, 8);
			be64enc(b, be64dec(b) ^ t);
		}
	memcpy(out, b, 8);
	explicit_bzero(b, sizeof(b));
}

/* RFC 3394, 2.2.2: back to len bytes from len + 8; false if not wrapped so. */
static bool
darwin_aks_unwrap(const rijndael_ctx *aes, const uint8_t *in, size_t len,
    uint8_t *out)
{
	uint8_t b[16], iv[8];
	uint64_t t;
	size_t i, n;
	int j;
	bool ok;

	n = len / 8;
	memcpy(b, in, 8);
	memcpy(out, in + 8, len);
	for (j = 0, t = 6 * n; j < 6; j++)
		for (i = n; i >= 1; i--, t--) {
			be64enc(b, be64dec(b) ^ t);
			memcpy(b + 8, out + 8 * (i - 1), 8);
			rijndael_decrypt(aes, b, b);
			memcpy(out + 8 * (i - 1), b + 8, 8);
		}
	memset(iv, 0xa6, sizeof(iv));
	ok = timingsafe_bcmp(b, iv, sizeof(iv)) == 0;
	if (!ok)
		explicit_bzero(out, len);
	explicit_bzero(b, sizeof(b));
	return (ok);
}

/* aks_wrap_key and aks_unwrap_key: libaks's sizes are never out of line. */
static int
darwin_aks_wrap_op(struct iokit_call *c, bool wrap)
{
	rijndael_ctx aes;
	uint8_t out[AKS_WRAP_MAX + AKS_WRAP_EXTRA];
	size_t len, out_len;
	uint32_t room, scalars;
	int ret;

	room = c->struct_out_size;
	scalars = c->scalar_out_cnt;
	c->struct_out_size = 0;
	c->scalar_out_cnt = 0;
	c->ool_out_size = 0;
	if (!darwin_cs_entitled(curproc, AKS_KEYS_ENTITLEMENT)) {
		if (atomic_fetchadd_int(&darwin_aks_logged, 1) < 32)
			darwin_log("darwin: AppleKeyStore: pid %d (%s) may not "
			    "%s keys: no entitlement\n", curproc->p_pid,
			    curproc->p_comm, wrap ? "wrap" : "unwrap");
		return (kIOReturnNotPrivileged);
	}
	if (c->scalar_in_cnt != 2 || (wrap && scalars < 1))
		return (kIOReturnBadArgument);
	len = c->struct_in_size;
	if (!wrap) {
		if (len < AKS_WRAP_EXTRA)
			return (kIOReturnBadArgument);
		len -= AKS_WRAP_EXTRA;
	}
	if (len < AKS_WRAP_MIN || len > AKS_WRAP_MAX || len % 8 != 0)
		return (kIOReturnBadArgument);
	out_len = wrap ? len + AKS_WRAP_EXTRA : len;
	if (room < out_len)
		return (kIOReturnNoSpace);
	if (!darwin_aks_class_key((uint32_t)c->scalar_in[1], &aes)) {
		if (atomic_fetchadd_int(&darwin_aks_logged, 1) < 32)
			darwin_log("darwin: AppleKeyStore: pid %d (%s): no key "
			    "for the keychain: compat.darwin.keystore_key "
			    "isn't set\n", curproc->p_pid, curproc->p_comm);
		return (kIOReturnNotReady);
	}
	ret = kIOReturnSuccess;
	if (wrap)
		darwin_aks_wrap(&aes, c->struct_in, len, out);
	else if (!darwin_aks_unwrap(&aes, c->struct_in, len, out))
		ret = kIOReturnError;
	if (ret == kIOReturnSuccess) {
		memcpy(c->struct_out, out, out_len);
		c->struct_out_size = out_len;
		if (wrap) {
			c->scalar_out[0] = (uint32_t)c->scalar_in[1];
			c->scalar_out_cnt = 1;
		}
	} else if (atomic_fetchadd_int(&darwin_aks_logged, 1) < 32)
		darwin_log("darwin: AppleKeyStore: pid %d (%s): a key of class "
		    "%u isn't one wrapped here\n", curproc->p_pid,
		    curproc->p_comm, (uint32_t)c->scalar_in[1]);
	explicit_bzero(out, sizeof(out));
	explicit_bzero(&aes, sizeof(aes));
	return (ret);
}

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
	case AKS_SEL_WRAP_KEY:
	case AKS_SEL_UNWRAP_KEY:
		return (darwin_aks_wrap_op(c, sel == AKS_SEL_WRAP_KEY));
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
