/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * AppleCredentialManager, for ACMLib (LocalAuthentication, libcoreauthd,
 * Security's ACLs) in the Apple root.
 *
 * On a Mac the AppleCredentialManager kext (IOResources, user client
 * AppleCredentialManagerUserClient) keeps "contexts" for ACMLib, each with
 * the credentials a program has collected (a password typed, a fingerprint
 * matched), and says whether a context satisfies a policy.  Part of it is in
 * the Secure Enclave; here all of it is this file, and nothing is sent to
 * the enclave.  Without it LocalAuthentication can make no context, and
 * every password box of the system refuses every password.
 *
 * ACMLib opens connect type 0.  Selector 2 is its log level (one scalar
 * out).  Selector 0 carries the commands, structures in and out: a header
 * of 8 bytes, "DRCS", the command, two bytes and the version (2), then the
 * command's own data.  The method's return value is ACMLib's error (0,
 * -3 a bad parameter or something not known here, -4 no memory, -7 not
 * there), not an IOReturn.  Numbers are little-endian and unaligned.  The
 * commands, read from coreauthd's ACMLib:
 *
 *	0x16		the server's version: a byte out
 *	0x24, 0x34	make a context: its external form (16 bytes), the log
 *			level (a byte) and a tracking number (4) out; 0x34's is
 *			a reserved one, see below
 *	0x01		the same as 0x24 without the tracking number
 *	0x25, 0x12	open one by its external form: 4 bytes out, not 0 if it
 *			is there, the log level, and for 0x25 the number
 *	0x13		a context's external form is asked for: nothing out
 *	0x02		delete a context
 *	0x05		add a credential: the context, the credential, a scope
 *	0x06, 0x09	remove by value, or by type and scope
 *	0x04		how many credentials of a type and scope: 4 bytes out
 *	0x28		set a context's data: the context, a type, the length,
 *			the data, parameters
 *	0x29		get it: the context, the type, a byte, not 0 if only
 *			the size is asked for (4 bytes out), parameters
 *	0x35		copy data: 4 bytes, not 0, the context, the one to copy
 *			to, the type, flags (1 takes it from the first, 2 makes
 *			a password one that can't be read)
 *	0x03		verify a policy: the context, the policy's name, a byte,
 *			an age, parameters; out 4 bytes, not 0 if it is
 *			satisfied, and the requirement
 *	0x19		get a variable: its number (4 bytes)
 *
 * There is room for 256 contexts, 192 of them reserved.  When all are taken,
 * a new one takes the place of the one used longest ago that isn't reserved.
 * Variable 69 says how many there are: 13 numbers of 2 bytes, the two limits,
 * the contexts, those not reserved, those reserved, and how many were last
 * used over a week, a day, 12 hours, an hour, 30, 10 and 1 minutes ago, and
 * since.  coreauthd asks for it at each new context, and without an answer
 * takes the pool for full and ends the context it has had longest: that of a
 * password box that is open.
 *
 * Parameters are their number, and for each its type, length and bytes.
 *
 * A credential is 0x20 bytes, the type first and the length of what follows
 * last, then that.  A password typed is type 2 (a purpose, the length, 128
 * bytes) or 13, "extractable" (the length, 128 bytes), which is the same thing
 * as the context's data of type 7.  Data of type 5 is a password too, one no
 * program can read.  The other types are the programs' own, but for 13, the
 * context's seed: 32 bytes that don't change.
 *
 * With parameter 14 (a byte, 2) data goes in and out encrypted: that byte, an
 * IV of 16 bytes, AES-256-GCM's output and its tag of 16.  The key is
 * HKDF-SHA256 of the seed, the salt the context's external form, the info
 * "acm_transport".  (This, the types and their longest data are read from the
 * kext in macOS 27.2.1's kernel.)
 *
 * An external form is random and is all a program needs to use a context, as
 * on a Mac: it is how one program hands its context to another.  A password
 * in data of type 7 can be read with it, as there; no command gives back
 * another credential, or data of type 5.
 *
 * Only AppleKeyStore's password check (darwin_keystore.c) makes a context
 * satisfy "DeviceOwnerAuthentication", the one policy known here: a password
 * added to a context is only what someone typed.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/sx.h>

#include <crypto/rijndael/rijndael.h>
#include <crypto/sha2/sha256.h>

#include <machine/atomic.h>

#include <sys/mach/iokit.h>

#include <compat/darwin/darwin.h>

#define	ENTRY_CLASSES(c)	c "\0IOService\0IORegistryEntry\0"

#define	kIOReturnSuccess	0
#define	kIOReturnBadArgument	((int)0xe00002c2)
#define	kIOReturnUnsupported	((int)0xe00002c7)

#define	ACM_OK			0
#define	ACM_ERR_PARAM		(-3)
#define	ACM_ERR_MEMORY		(-4)
#define	ACM_ERR_NOT_FOUND	(-7)

#define	ACM_SEL_COMMAND		0
#define	ACM_SEL_LOG_LEVEL	2

#define	ACM_MAGIC		0x53435244	/* "DRCS" */
#define	ACM_VERSION		2
#define	ACM_HEADER		8

#define	ACM_CMD_CREATE_OLD	0x01
#define	ACM_CMD_DELETE		0x02
#define	ACM_CMD_VERIFY_POLICY	0x03
#define	ACM_CMD_CONTAINS	0x04
#define	ACM_CMD_ADD		0x05
#define	ACM_CMD_REMOVE_VALUE	0x06
#define	ACM_CMD_REMOVE_TYPE	0x09
#define	ACM_CMD_OPEN_OLD	0x12
#define	ACM_CMD_EXTERNAL_FORM	0x13
#define	ACM_CMD_SERVER_VERSION	0x16
#define	ACM_CMD_GET_VARIABLE	0x19
#define	ACM_CMD_CREATE		0x24
#define	ACM_CMD_OPEN		0x25
#define	ACM_CMD_SET_DATA	0x28
#define	ACM_CMD_GET_DATA	0x29
#define	ACM_CMD_CREATE_RESERVED	0x34
#define	ACM_CMD_COPY_DATA	0x35

#define	ACM_LOG_ERRORS		0x46	/* ACMLib prints errors only */

#define	ACM_CRED_PASSCODE_VALID	1
#define	ACM_CRED_PASSPHRASE	2
#define	ACM_CRED_PASSCODE_VALID2 10
#define	ACM_CRED_EXTRACTABLE	13
#define	ACM_CRED_TYPES		23
#define	ACM_CRED_HEADER		0x20
#define	ACM_CRED_LEN		0x1c	/* the length's offset */

#define	ACM_REQ_PASSCODE_VALID	1
#define	ACM_STATE_UNSATISFIED	1
#define	ACM_STATE_SATISFIED	2

#define	ACM_MAX_INPUT		0x2000
#define	ACM_DATA_HIDDEN		5	/* a password no program can read */
#define	ACM_DATA_PASSWORD	7
#define	ACM_DATA_SEED		13
#define	ACM_DATA_TYPES		15

#define	ACM_COPY_LEN		0x2c
#define	ACM_COPY_MOVE		1
#define	ACM_COPY_HIDE		2

#define	ACM_PARAM_ENCRYPTED	14
#define	ACM_MAX_PARAMS		10
#define	ACM_TRANSPORT		2	/* the encryption's version */
#define	ACM_IV_LEN		16
#define	ACM_TAG_LEN		16
#define	ACM_TRANSPORT_LEN	(1 + ACM_IV_LEN + ACM_TAG_LEN)
#define	ACM_SEED_LEN		32

#define	ACM_MAX_DATA		0xe00
#define	ACM_MAX_POLICY		0x80
#define	ACM_MAX_ITEMS		32	/* credentials, or data, of a context */
#define	ACM_MAX_CONTEXTS	256	/* of all programs */
#define	ACM_MAX_RESERVED	192
#define	ACM_SCOPE_CONTEXT	1

#define	ACM_VAR_POOL		69	/* how many contexts there are */
#define	ACM_POOL_AGES		7
#define	ACM_POOL_LEN		(2 * (5 + ACM_POOL_AGES + 1))

struct acm_item {
	TAILQ_ENTRY(acm_item) link;
	uint32_t	type;
	uint32_t	scope;		/* a credential's */
	size_t		len;
	uint8_t		bytes[];
};
TAILQ_HEAD(acm_items, acm_item);

struct acm_conn {
	char		unused;		/* its address is what counts */
};

struct acm_context {
	TAILQ_ENTRY(acm_context) link;
	struct acm_conn	*owner;		/* the connection that made it */
	uint8_t		id[DARWIN_ACM_ID_LEN];
	uint8_t		seed[ACM_SEED_LEN];
	uint32_t	number;
	time_t		used;		/* uptime at its last command */
	bool		reserved;
	bool		verified;	/* AppleKeyStore checked a password */
	struct acm_items creds, data;
	u_int		ncreds, ndata;
};

static MALLOC_DEFINE(M_ACM, "darwin_acm", "Darwin credential manager");

static TAILQ_HEAD(, acm_context) acm_contexts =
    TAILQ_HEAD_INITIALIZER(acm_contexts);
static uint32_t acm_last_number;
static struct sx acm_sx;
SX_SYSINIT(darwin_acm_sx, &acm_sx, "darwin credential manager");

/* The longest data of each type; 0 for those a program can't set. */
static const uint16_t acm_data_max[ACM_DATA_TYPES] = {
	0, ACM_MAX_DATA, 0x20, ACM_MAX_DATA, 0x6f8, 0x100, ACM_MAX_DATA, 0x100,
	0x2b, 0x14, 0x10, ACM_MAX_DATA, 0x100, 0, 0
};

static const int acm_pool_ages[ACM_POOL_AGES] = {	/* seconds */
	7 * 86400, 86400, 12 * 3600, 3600, 1800, 600, 60
};

static darwin_seen_t acm_seen;		/* commands, from 256 on variables */
static u_int acm_logged;

static struct acm_context *
acm_find(const uint8_t *id)
{
	struct acm_context *ctx;

	sx_assert(&acm_sx, SX_LOCKED);
	TAILQ_FOREACH(ctx, &acm_contexts, link)
		if (timingsafe_bcmp(ctx->id, id, sizeof(ctx->id)) == 0)
			return (ctx);
	return (NULL);
}

static void
acm_item_free(struct acm_items *items, struct acm_item *it, u_int *count)
{

	TAILQ_REMOVE(items, it, link);
	(*count)--;
	zfree(it, M_ACM);
}

static void
acm_context_free(struct acm_context *ctx)
{
	struct acm_item *it;

	sx_assert(&acm_sx, SX_XLOCKED);
	while ((it = TAILQ_FIRST(&ctx->creds)) != NULL)
		acm_item_free(&ctx->creds, it, &ctx->ncreds);
	while ((it = TAILQ_FIRST(&ctx->data)) != NULL)
		acm_item_free(&ctx->data, it, &ctx->ndata);
	TAILQ_REMOVE(&acm_contexts, ctx, link);
	zfree(ctx, M_ACM);
}

static struct acm_item *
acm_item_new(uint32_t type, uint32_t scope, const uint8_t *bytes, size_t len)
{
	struct acm_item *it;

	it = malloc(sizeof(*it) + len, M_ACM, M_WAITOK | M_ZERO);
	it->type = type;
	it->scope = scope;
	it->len = len;
	memcpy(it->bytes, bytes, len);
	return (it);
}

static struct acm_item *
acm_data_find(struct acm_context *ctx, uint32_t type)
{
	struct acm_item *it;

	TAILQ_FOREACH(it, &ctx->data, link)
		if (it->type == type)
			break;
	return (it);
}

/* Data of type is these bytes now, or with none of them there is none. */
static int
acm_data_store(struct acm_context *ctx, uint32_t type, const uint8_t *bytes,
    size_t len)
{
	struct acm_item *it, *old;

	if (type >= ACM_DATA_TYPES || acm_data_max[type] == 0 ||
	    len > acm_data_max[type])
		return (ACM_ERR_PARAM);
	old = acm_data_find(ctx, type);
	if (len > 0) {
		/* (bytes may be the old item's; the macro evaluates it twice) */
		it = acm_item_new(type, 0, bytes, len);
		TAILQ_INSERT_HEAD(&ctx->data, it, link);
		ctx->ndata++;
	}
	if (old != NULL)
		acm_item_free(&ctx->data, old, &ctx->ndata);
	return (ACM_OK);
}

/* HMAC-SHA256 of a and then b; the key is at most a block. */
static void
acm_hmac(const uint8_t *key, size_t key_len, const void *a, size_t a_len,
    const void *b, size_t b_len, uint8_t *out)
{
	SHA256_CTX sha;
	uint8_t block[SHA256_BLOCK_LENGTH];
	int i;

	memset(block, 0, sizeof(block));
	memcpy(block, key, key_len);
	for (i = 0; i < SHA256_BLOCK_LENGTH; i++)
		block[i] ^= 0x36;
	SHA256_Init(&sha);
	SHA256_Update(&sha, block, sizeof(block));
	SHA256_Update(&sha, a, a_len);
	SHA256_Update(&sha, b, b_len);
	SHA256_Final(out, &sha);
	for (i = 0; i < SHA256_BLOCK_LENGTH; i++)
		block[i] ^= 0x36 ^ 0x5c;
	SHA256_Init(&sha);
	SHA256_Update(&sha, block, sizeof(block));
	SHA256_Update(&sha, out, SHA256_DIGEST_LENGTH);
	SHA256_Final(out, &sha);
	explicit_bzero(block, sizeof(block));
	explicit_bzero(&sha, sizeof(sha));
}

/* x = (x ^ b) * h in GCM's field; b is n bytes, zeros after them. */
static void
acm_ghash(uint8_t *x, const uint8_t *h, const uint8_t *b, size_t n)
{
	uint64_t vh, vl, xh, xl, zh, zl, m;
	size_t i;

	for (i = 0; i < n; i++)
		x[i] ^= b[i];
	xh = be64dec(x);
	xl = be64dec(x + 8);
	vh = be64dec(h);
	vl = be64dec(h + 8);
	zh = zl = 0;
	for (i = 0; i < 128; i++) {
		m = -((i < 64 ? xh >> (63 - i) : xl >> (127 - i)) & 1);
		zh ^= vh & m;
		zl ^= vl & m;
		m = -(vl & 1);
		vl = vl >> 1 | vh << 63;
		vh = vh >> 1 ^ (m & 0xe100000000000000ULL);
	}
	be64enc(x, zh);
	be64enc(x + 8, zl);
}

/*
 * AES-256-GCM with the context's key (see the top), without additional data:
 * len bytes of in to out, and the tag.  (The kernel's own takes IVs of 12
 * bytes only.)
 */
static void
acm_gcm(struct acm_context *ctx, const uint8_t *iv, const uint8_t *in,
    size_t len, uint8_t *out, uint8_t *tag, bool encrypt)
{
	static const char info[] = "acm_transport";
	static const uint8_t one = 1;
	rijndael_ctx aes;
	uint8_t prk[SHA256_DIGEST_LENGTH], key[SHA256_DIGEST_LENGTH];
	uint8_t h[16], ctr[16], pad[16], sum[16], lens[16];
	size_t i, j, n;

	/* HKDF: extract, then expand to one digest, AES-256's key */
	acm_hmac(ctx->id, sizeof(ctx->id), ctx->seed, sizeof(ctx->seed), "", 0,
	    prk);
	acm_hmac(prk, sizeof(prk), info, sizeof(info) - 1, &one, 1, key);
	rijndael_set_key(&aes, key, 256);
	memset(pad, 0, sizeof(pad));
	rijndael_encrypt(&aes, pad, h);

	/* the first counter, from an IV that isn't 12 bytes */
	memset(ctr, 0, sizeof(ctr));
	acm_ghash(ctr, h, iv, ACM_IV_LEN);
	memset(lens, 0, sizeof(lens));
	be64enc(lens + 8, ACM_IV_LEN * 8);
	acm_ghash(ctr, h, lens, sizeof(lens));
	rijndael_encrypt(&aes, ctr, tag);

	memset(sum, 0, sizeof(sum));
	for (i = 0; i < len; i += n) {
		n = MIN(len - i, sizeof(pad));
		be32enc(ctr + 12, be32dec(ctr + 12) + 1);
		rijndael_encrypt(&aes, ctr, pad);
		if (!encrypt)
			acm_ghash(sum, h, in + i, n);
		for (j = 0; j < n; j++)
			out[i + j] = in[i + j] ^ pad[j];
		if (encrypt)
			acm_ghash(sum, h, out + i, n);
	}
	be64enc(lens + 8, len * 8);
	acm_ghash(sum, h, lens, sizeof(lens));
	for (i = 0; i < ACM_TAG_LEN; i++)
		tag[i] ^= sum[i];

	explicit_bzero(&aes, sizeof(aes));
	explicit_bzero(prk, sizeof(prk));
	explicit_bzero(key, sizeof(key));
	explicit_bzero(h, sizeof(h));
	explicit_bzero(pad, sizeof(pad));
}

/* Parameters: whether data is encrypted, in *encp; the others don't matter. */
static int
acm_params(const uint8_t *in, size_t len, bool *encp)
{
	uint32_t count, type;
	size_t n;

	*encp = false;
	if (len == 0)
		return (ACM_OK);
	if (len < 4 || (count = le32dec(in)) > ACM_MAX_PARAMS)
		return (ACM_ERR_PARAM);
	in += 4;
	len -= 4;
	for (; count > 0; count--) {
		if (len < 8)
			return (ACM_ERR_PARAM);
		type = le32dec(in);
		n = le32dec(in + 4);
		if (n > len - 8)
			return (ACM_ERR_PARAM);
		if (type == ACM_PARAM_ENCRYPTED && n == 1 && in[8] != 0) {
			if (in[8] != ACM_TRANSPORT)
				return (ACM_ERR_PARAM);
			*encp = true;
		}
		in += 8 + n;
		len -= 8 + n;
	}
	return (ACM_OK);
}

static int
acm_create(struct acm_conn *conn, uint8_t *out, size_t room, size_t *lenp,
    bool numbered, bool reserve)
{
	struct acm_context *ctx, *oldest;
	size_t len;
	u_int count, reserved;

	len = DARWIN_ACM_ID_LEN + 1 + (numbered ? 4 : 0);
	if (room < len)
		return (ACM_ERR_PARAM);
	oldest = NULL;
	count = reserved = 0;
	TAILQ_FOREACH(ctx, &acm_contexts, link) {
		count++;
		if (ctx->reserved)
			reserved++;
		else if (oldest == NULL || ctx->used <= oldest->used)
			oldest = ctx;	/* (the list starts with the newest) */
	}
	if (reserve && reserved >= ACM_MAX_RESERVED)
		return (ACM_ERR_MEMORY);
	if (count >= ACM_MAX_CONTEXTS) {
		if (oldest == NULL)
			return (ACM_ERR_MEMORY);
		acm_context_free(oldest);
	}
	ctx = malloc(sizeof(*ctx), M_ACM, M_WAITOK | M_ZERO);
	ctx->owner = conn;
	ctx->used = time_uptime;
	ctx->reserved = reserve;
	TAILQ_INIT(&ctx->creds);
	TAILQ_INIT(&ctx->data);
	arc4random_buf(ctx->id, sizeof(ctx->id));
	arc4random_buf(ctx->seed, sizeof(ctx->seed));
	if (++acm_last_number == 0)
		acm_last_number = 1;
	ctx->number = acm_last_number;
	TAILQ_INSERT_HEAD(&acm_contexts, ctx, link);

	memcpy(out, ctx->id, sizeof(ctx->id));
	out[DARWIN_ACM_ID_LEN] = ACM_LOG_ERRORS;
	if (numbered)
		le32enc(out + DARWIN_ACM_ID_LEN + 1, ctx->number);
	*lenp = len;
	return (ACM_OK);
}

static int
acm_get_variable(const uint8_t *in, size_t len, uint8_t *out, size_t room,
    size_t *lenp)
{
	struct acm_context *ctx;
	uint16_t n[ACM_POOL_LEN / 2];
	uint32_t var;
	u_int i;

	if (len < 4)
		return (ACM_ERR_PARAM);
	var = le32dec(in);
	if (var != ACM_VAR_POOL) {
		if (var < 256 && darwin_first_seen(acm_seen, 256 + var))
			darwin_log("darwin: AppleCredentialManager: pid %d (%s) "
			    "variable %u: not known\n", curproc->p_pid,
			    curproc->p_comm, var);
		return (ACM_ERR_NOT_FOUND);
	}
	if (room < ACM_POOL_LEN)
		return (ACM_ERR_PARAM);

	memset(n, 0, sizeof(n));
	n[0] = ACM_MAX_CONTEXTS;
	n[1] = ACM_MAX_RESERVED;
	TAILQ_FOREACH(ctx, &acm_contexts, link) {
		n[2]++;
		n[ctx->reserved ? 4 : 3]++;
		for (i = 0; i < ACM_POOL_AGES; i++)
			if (time_uptime - ctx->used > acm_pool_ages[i])
				break;
		n[5 + i]++;
	}
	for (i = 0; i < nitems(n); i++)
		le16enc(out + 2 * i, n[i]);
	*lenp = ACM_POOL_LEN;
	return (ACM_OK);
}

static int
acm_open_context(const uint8_t *in, size_t len, uint8_t *out, size_t room,
    size_t *lenp, bool numbered)
{
	struct acm_context *ctx;
	size_t n;

	n = 4 + 1 + (numbered ? 4 : 0);
	if (len != DARWIN_ACM_ID_LEN || room < n)
		return (ACM_ERR_PARAM);
	ctx = acm_find(in);
	le32enc(out, ctx != NULL);
	out[4] = ACM_LOG_ERRORS;
	if (numbered)
		le32enc(out + 5, ctx != NULL ? ctx->number : 0);
	*lenp = n;
	return (ACM_OK);
}

/* A credential and its scope, checked: in is what follows the context. */
static int
acm_credential(const uint8_t *in, size_t len, uint32_t *typep, size_t *lenp,
    uint32_t *scopep)
{
	size_t n;

	if (len < ACM_CRED_HEADER + 4)
		return (ACM_ERR_PARAM);
	n = le32dec(in + ACM_CRED_LEN);
	if (n != len - ACM_CRED_HEADER - 4)
		return (ACM_ERR_PARAM);
	*typep = le32dec(in);
	if (*typep == 0 || *typep > ACM_CRED_TYPES)
		return (ACM_ERR_PARAM);
	*lenp = ACM_CRED_HEADER + n;
	*scopep = le32dec(in + *lenp);
	return (ACM_OK);
}

static int
acm_add(struct acm_context *ctx, const uint8_t *in, size_t len)
{
	struct acm_item *it;
	uint32_t type, scope;
	size_t n;
	int error;

	error = acm_credential(in, len, &type, &n, &scope);
	if (error != ACM_OK)
		return (error);
	/*
	 * That a password was checked, or a finger matched, is for the
	 * system to say, not for a program.  So are credentials for every
	 * context (scope 2).
	 */
	if ((type != ACM_CRED_PASSPHRASE && type != ACM_CRED_EXTRACTABLE) ||
	    scope != ACM_SCOPE_CONTEXT) {
		if (atomic_fetchadd_int(&acm_logged, 1) < 32)
			darwin_log("darwin: AppleCredentialManager: pid %d (%s) "
			    "adds a credential of type %u, scope %u: refused\n",
			    curproc->p_pid, curproc->p_comm, type, scope);
		return (ACM_ERR_PARAM);
	}
	if (type == ACM_CRED_EXTRACTABLE) {
		if (n < ACM_CRED_HEADER + 4 ||
		    le32dec(in + ACM_CRED_HEADER) > n - ACM_CRED_HEADER - 4)
			return (ACM_ERR_PARAM);
		return (acm_data_store(ctx, ACM_DATA_PASSWORD,
		    in + ACM_CRED_HEADER + 4, le32dec(in + ACM_CRED_HEADER)));
	}
	if (ctx->ncreds >= ACM_MAX_ITEMS)
		return (ACM_ERR_MEMORY);
	/* (the macro evaluates its argument more than once) */
	it = acm_item_new(type, scope, in, n);
	TAILQ_INSERT_HEAD(&ctx->creds, it, link);
	ctx->ncreds++;
	return (ACM_OK);
}

static int
acm_remove_value(struct acm_context *ctx, const uint8_t *in, size_t len)
{
	struct acm_item *it, *next;
	uint32_t type, scope;
	size_t n;
	int error;

	error = acm_credential(in, len, &type, &n, &scope);
	if (error != ACM_OK)
		return (error);
	if (type == ACM_CRED_EXTRACTABLE && scope == ACM_SCOPE_CONTEXT)
		return (acm_data_store(ctx, ACM_DATA_PASSWORD, NULL, 0));
	error = ACM_ERR_NOT_FOUND;
	TAILQ_FOREACH_SAFE(it, &ctx->creds, link, next)
		if (it->type == type && it->scope == scope && it->len == n &&
		    timingsafe_bcmp(it->bytes + ACM_CRED_HEADER,
		    in + ACM_CRED_HEADER, n - ACM_CRED_HEADER) == 0) {
			acm_item_free(&ctx->creds, it, &ctx->ncreds);
			error = ACM_OK;
		}
	return (error);
}

static bool
acm_type_is_validated(uint32_t type)
{

	return (type == ACM_CRED_PASSCODE_VALID ||
	    type == ACM_CRED_PASSCODE_VALID2);
}

static int
acm_remove_type(struct acm_context *ctx, const uint8_t *in, size_t len)
{
	struct acm_item *it, *next;
	uint32_t type, scope;

	if (len != 8)
		return (ACM_ERR_PARAM);
	type = le32dec(in);
	scope = le32dec(in + 4);
	if (type == ACM_CRED_EXTRACTABLE && scope == ACM_SCOPE_CONTEXT)
		return (acm_data_store(ctx, ACM_DATA_PASSWORD, NULL, 0));
	if (acm_type_is_validated(type))
		ctx->verified = false;
	TAILQ_FOREACH_SAFE(it, &ctx->creds, link, next)
		if (it->type == type && it->scope == scope)
			acm_item_free(&ctx->creds, it, &ctx->ncreds);
	return (ACM_OK);
}

static int
acm_contains(struct acm_context *ctx, const uint8_t *in, size_t len,
    uint8_t *out, size_t room, size_t *lenp)
{
	struct acm_item *it;
	uint32_t n, type, scope;

	if (len != 8 || room < 4)
		return (ACM_ERR_PARAM);
	type = le32dec(in);
	scope = le32dec(in + 4);
	n = acm_type_is_validated(type) && ctx->verified;
	if (type == ACM_CRED_EXTRACTABLE && scope == ACM_SCOPE_CONTEXT &&
	    acm_data_find(ctx, ACM_DATA_PASSWORD) != NULL)
		n++;
	TAILQ_FOREACH(it, &ctx->creds, link)
		if (it->type == type && it->scope == scope)
			n++;
	le32enc(out, n);
	*lenp = 4;
	return (ACM_OK);
}

/* type, length, the data, parameters */
static int
acm_set_data(struct acm_context *ctx, const uint8_t *in, size_t len)
{
	uint8_t tag[ACM_TAG_LEN], *plain;
	uint32_t type;
	size_t n;
	int error;
	bool enc;

	if (len < 8)
		return (ACM_ERR_PARAM);
	type = le32dec(in);
	n = le32dec(in + 4);
	in += 8;
	len -= 8;
	if (n > len)
		return (ACM_ERR_PARAM);
	error = acm_params(in + n, len - n, &enc);
	if (error != ACM_OK)
		return (error);
	if (!enc || n == 0)
		return (acm_data_store(ctx, type, in, n));

	if (n <= ACM_TRANSPORT_LEN || n > ACM_MAX_DATA + ACM_TRANSPORT_LEN ||
	    in[0] != ACM_TRANSPORT)
		return (ACM_ERR_PARAM);
	n -= ACM_TRANSPORT_LEN;
	plain = malloc(n, M_ACM, M_WAITOK);
	acm_gcm(ctx, in + 1, in + 1 + ACM_IV_LEN, n, plain, tag, false);
	if (timingsafe_bcmp(tag, in + 1 + ACM_IV_LEN + n, sizeof(tag)) == 0)
		error = acm_data_store(ctx, type, plain, n);
	else
		error = ACM_ERR_PARAM;
	zfree(plain, M_ACM);
	return (error);
}

static int
acm_get_data(struct acm_context *ctx, const uint8_t *in, size_t len,
    uint8_t *out, size_t room, size_t *lenp)
{
	struct acm_item *it;
	const uint8_t *bytes;
	uint32_t type;
	size_t n, total;
	int error;
	bool enc;

	if (len < 5)
		return (ACM_ERR_PARAM);
	type = le32dec(in);
	error = acm_params(in + 5, len - 5, &enc);
	if (error != ACM_OK)
		return (error);
	if (type == ACM_DATA_HIDDEN) {
		if (atomic_fetchadd_int(&acm_logged, 1) < 32)
			darwin_log("darwin: AppleCredentialManager: pid %d (%s) "
			    "asks for a password it can't read\n",
			    curproc->p_pid, curproc->p_comm);
		return (ACM_ERR_PARAM);
	}
	if (type == ACM_DATA_SEED) {
		bytes = ctx->seed;
		n = sizeof(ctx->seed);
		enc = false;
	} else if ((it = acm_data_find(ctx, type)) != NULL) {
		bytes = it->bytes;
		n = it->len;
	} else
		return (ACM_ERR_NOT_FOUND);

	total = n + (enc ? ACM_TRANSPORT_LEN : 0);
	if (in[4] != 0) {
		if (room < 4)
			return (ACM_ERR_PARAM);
		le32enc(out, total);
		*lenp = 4;
		return (ACM_OK);
	}
	if (room < total)
		return (ACM_ERR_PARAM);
	if (enc) {
		out[0] = ACM_TRANSPORT;
		arc4random_buf(out + 1, ACM_IV_LEN);
		acm_gcm(ctx, out + 1, bytes, n, out + 1 + ACM_IV_LEN,
		    out + 1 + ACM_IV_LEN + n, true);
	} else
		memcpy(out, bytes, n);
	*lenp = total;
	return (ACM_OK);
}

/* A password, from one context to another (or to data of the other type). */
static int
acm_copy_data(const uint8_t *in, size_t len)
{
	struct acm_context *from, *to;
	struct acm_item *it;
	uint32_t type, to_type;
	uint8_t flags;
	int error;

	if (len < ACM_COPY_LEN || le32dec(in) == 0)
		return (ACM_ERR_PARAM);
	from = acm_find(in + 4);
	to = acm_find(in + 4 + DARWIN_ACM_ID_LEN);
	type = le32dec(in + 0x24);
	flags = in[0x28];
	if (from == NULL || to == NULL ||
	    (type != ACM_DATA_HIDDEN && type != ACM_DATA_PASSWORD))
		return (ACM_ERR_PARAM);
	to_type = type;
	if ((flags & ACM_COPY_HIDE) != 0) {
		if (type != ACM_DATA_PASSWORD)
			return (ACM_ERR_PARAM);
		to_type = ACM_DATA_HIDDEN;
	}
	if (from == to && type == to_type)
		return (ACM_OK);
	it = acm_data_find(from, type);
	if (it == NULL)
		return (ACM_ERR_NOT_FOUND);
	error = acm_data_store(to, to_type, it->bytes, it->len);
	if (error == ACM_OK && (flags & ACM_COPY_MOVE) != 0)
		error = acm_data_store(from, type, NULL, 0);
	return (error);
}

/*
 * The requirement in the answer: type, state, flags, length, and for a
 * password checked 4 bytes of its own.
 */
static int
acm_verify_policy(struct acm_context *ctx, const uint8_t *in, size_t len,
    uint8_t *out, size_t room, size_t *lenp)
{
	char policy[ACM_MAX_POLICY + 1];
	size_t n;

	n = strnlen((const char *)in, MIN(len, sizeof(policy)));
	/* the name's NUL, the byte, the age, the number of parameters */
	if (n == MIN(len, sizeof(policy)) || len < n + 1 + 1 + 4 + 4 ||
	    room < 4 + 0x14)
		return (ACM_ERR_PARAM);
	memcpy(policy, in, n + 1);
	if (strcmp(policy, "DeviceOwnerAuthentication") != 0) {
		for (n = 0; policy[n] != '\0'; n++)
			if (policy[n] < ' ' || policy[n] > '~')
				policy[n] = '?';
		if (atomic_fetchadd_int(&acm_logged, 1) < 32)
			darwin_log("darwin: AppleCredentialManager: pid %d (%s): "
			    "policy %s isn't known\n", curproc->p_pid,
			    curproc->p_comm, policy);
		return (ACM_ERR_PARAM);
	}
	memset(out, 0, 4 + 0x14);
	le32enc(out, ctx->verified);
	le32enc(out + 4, ACM_REQ_PASSCODE_VALID);
	le32enc(out + 8, ctx->verified ? ACM_STATE_SATISFIED :
	    ACM_STATE_UNSATISFIED);
	le32enc(out + 16, 4);
	*lenp = 4 + 0x14;
	return (ACM_OK);
}

static int
acm_command(struct acm_conn *conn, const uint8_t *in, size_t len,
    uint8_t *out, size_t room, size_t *lenp)
{
	struct acm_context *ctx;
	u_int cmd;

	if (len < ACM_HEADER || le32dec(in) != ACM_MAGIC ||
	    in[7] != ACM_VERSION)
		return (ACM_ERR_PARAM);
	cmd = in[4];
	in += ACM_HEADER;
	len -= ACM_HEADER;

	/* These name no context, or one that needn't be there. */
	switch (cmd) {
	case ACM_CMD_SERVER_VERSION:
		if (room < 1)
			return (ACM_ERR_PARAM);
		out[0] = ACM_VERSION;
		*lenp = 1;
		return (ACM_OK);
	case ACM_CMD_GET_VARIABLE:
		return (acm_get_variable(in, len, out, room, lenp));
	case ACM_CMD_CREATE_OLD:
	case ACM_CMD_CREATE:
	case ACM_CMD_CREATE_RESERVED:
		return (acm_create(conn, out, room, lenp,
		    cmd != ACM_CMD_CREATE_OLD,
		    cmd == ACM_CMD_CREATE_RESERVED));
	case ACM_CMD_OPEN_OLD:
	case ACM_CMD_OPEN:
		return (acm_open_context(in, len, out, room, lenp,
		    cmd == ACM_CMD_OPEN));
	case ACM_CMD_COPY_DATA:
		return (acm_copy_data(in, len));
	case ACM_CMD_EXTERNAL_FORM:
	case ACM_CMD_DELETE:
	case ACM_CMD_VERIFY_POLICY:
	case ACM_CMD_CONTAINS:
	case ACM_CMD_ADD:
	case ACM_CMD_REMOVE_VALUE:
	case ACM_CMD_REMOVE_TYPE:
	case ACM_CMD_SET_DATA:
	case ACM_CMD_GET_DATA:
		break;
	default:
		if (darwin_first_seen(acm_seen, cmd))
			darwin_log("darwin: AppleCredentialManager: pid %d (%s) "
			    "command %#x (%zu bytes in, %zu out): "
			    "unsupported\n", curproc->p_pid, curproc->p_comm,
			    cmd, len, room);
		return (ACM_ERR_PARAM);
	}

	if (len < DARWIN_ACM_ID_LEN || (ctx = acm_find(in)) == NULL)
		return (ACM_ERR_PARAM);
	ctx->used = time_uptime;
	in += DARWIN_ACM_ID_LEN;
	len -= DARWIN_ACM_ID_LEN;
	switch (cmd) {
	case ACM_CMD_EXTERNAL_FORM:
		return (ACM_OK);
	case ACM_CMD_DELETE:
		acm_context_free(ctx);
		return (ACM_OK);
	case ACM_CMD_VERIFY_POLICY:
		return (acm_verify_policy(ctx, in, len, out, room, lenp));
	case ACM_CMD_CONTAINS:
		return (acm_contains(ctx, in, len, out, room, lenp));
	case ACM_CMD_ADD:
		return (acm_add(ctx, in, len));
	case ACM_CMD_REMOVE_VALUE:
		return (acm_remove_value(ctx, in, len));
	case ACM_CMD_REMOVE_TYPE:
		return (acm_remove_type(ctx, in, len));
	case ACM_CMD_SET_DATA:
		return (acm_set_data(ctx, in, len));
	case ACM_CMD_GET_DATA:
		return (acm_get_data(ctx, in, len, out, room, lenp));
	}
	return (ACM_ERR_PARAM);
}

/*
 * For AppleKeyStore: the password in context id, its length in *lenp; false
 * if there is no such context or no password in it.
 */
bool
darwin_credman_password(const uint8_t *id, uint8_t *pw, size_t *lenp)
{
	struct acm_context *ctx;
	struct acm_item *it;
	size_t n;
	bool found;

	/* a credential's: a purpose, the length, the password */
	const size_t off = ACM_CRED_HEADER + 4;

	found = false;
	sx_slock(&acm_sx);
	if ((ctx = acm_find(id)) == NULL)
		goto done;
	TAILQ_FOREACH(it, &ctx->creds, link) {
		if (it->type != ACM_CRED_PASSPHRASE || it->len < off + 4)
			continue;
		n = le32dec(it->bytes + off);
		if (n > DARWIN_ACM_PASSWORD_MAX || n > it->len - off - 4)
			continue;
		memcpy(pw, it->bytes + off + 4, n);
		*lenp = n;
		found = true;
		goto done;
	}
	if ((it = acm_data_find(ctx, ACM_DATA_PASSWORD)) == NULL)
		it = acm_data_find(ctx, ACM_DATA_HIDDEN);
	if (it != NULL && it->len <= DARWIN_ACM_PASSWORD_MAX) {
		memcpy(pw, it->bytes, it->len);
		*lenp = it->len;
		found = true;
	}
done:
	sx_sunlock(&acm_sx);
	return (found);
}

/* For AppleKeyStore: the user's password was checked for context id. */
void
darwin_credman_verified(const uint8_t *id)
{
	struct acm_context *ctx;

	sx_xlock(&acm_sx);
	if ((ctx = acm_find(id)) != NULL)
		ctx->verified = true;
	sx_xunlock(&acm_sx);
}

static int
acm_open(void *arg __unused, uint32_t type, struct proc *p __unused,
    void **privp)
{

	if (type != 0)
		return (kIOReturnUnsupported);
	*privp = malloc(sizeof(struct acm_conn), M_ACM, M_WAITOK | M_ZERO);
	return (kIOReturnSuccess);
}

/* A program's contexts go with it. */
static void
acm_close(void *priv)
{
	struct acm_conn *conn = priv;
	struct acm_context *ctx, *next;

	sx_xlock(&acm_sx);
	TAILQ_FOREACH_SAFE(ctx, &acm_contexts, link, next)
		if (ctx->owner == conn)
			acm_context_free(ctx);
	sx_xunlock(&acm_sx);
	free(conn, M_ACM);
}

static int
acm_method(void *priv, struct iokit_call *c)
{
	uint8_t *in, *out;
	size_t in_len, len, room;
	u_int scalars;
	int ret;

	scalars = c->scalar_out_cnt;
	c->scalar_out_cnt = 0;
	if (c->selector == ACM_SEL_LOG_LEVEL && scalars >= 1) {
		c->scalar_out[0] = ACM_LOG_ERRORS;
		c->scalar_out_cnt = 1;
		c->struct_out_size = 0;
		c->ool_out_size = 0;
		return (kIOReturnSuccess);
	}
	if (c->selector != ACM_SEL_COMMAND) {
		if (atomic_fetchadd_int(&acm_logged, 1) < 32)
			darwin_log("darwin: AppleCredentialManager: pid %d (%s) "
			    "selector %u: unsupported\n", curproc->p_pid,
			    curproc->p_comm, c->selector);
		c->struct_out_size = 0;
		c->ool_out_size = 0;
		return (kIOReturnUnsupported);
	}

	in_len = c->struct_in_size > 0 ? c->struct_in_size : c->ool_in_size;
	room = c->ool_out_size > 0 ? c->ool_out_size : c->struct_out_size;
	room = MIN(room, ACM_MAX_INPUT);
	if (in_len > ACM_MAX_INPUT) {
		c->struct_out_size = 0;
		c->ool_out_size = 0;
		return (ACM_ERR_PARAM);
	}
	in = malloc(in_len + 1, M_ACM, M_WAITOK | M_ZERO);
	out = malloc(room + 1, M_ACM, M_WAITOK | M_ZERO);
	len = 0;
	if (c->struct_in_size > 0)
		memcpy(in, c->struct_in, in_len);
	else if (in_len > 0 &&
	    copyin((void *)(uintptr_t)c->ool_in, in, in_len) != 0) {
		ret = kIOReturnBadArgument;
		goto done;
	}
	sx_xlock(&acm_sx);
	ret = acm_command(priv, in, in_len, out, room, &len);
	sx_xunlock(&acm_sx);
done:
	if (ret != ACM_OK)
		len = 0;
	if (c->ool_out_size > 0) {
		if (len > 0 && copyout(out, (void *)(uintptr_t)c->ool_out,
		    len) != 0) {
			ret = kIOReturnBadArgument;
			len = 0;
		}
		c->ool_out_size = len;
		c->struct_out_size = 0;
	} else {
		memcpy(c->struct_out, out, len);
		c->struct_out_size = len;
	}
	zfree(in, M_ACM);
	zfree(out, M_ACM);
	return (ret);
}

static const struct iokit_uc_ops acm_ops = {
	.open = acm_open,
	.close = acm_close,
	.method = acm_method,
};

/* AppleCredentialManager under res (IOResources), as the kext's. */
void
darwin_credman_init(struct iokit_object *res)
{
	struct iokit_object *e;

	memset(acm_seen, 0, sizeof(acm_seen));
	acm_logged = 0;
	e = iokit_entry_create(ENTRY_CLASSES("AppleCredentialManager"),
	    "AppleCredentialManager");
	iokit_entry_set_userclient(e, "AppleCredentialManagerUserClient",
	    &acm_ops, NULL);
	iokit_entry_attach(e, res, IOKIT_PLANE_SERVICE);
}
