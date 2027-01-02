/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Code signatures, as xnu-7195 reads them at exec (bsd/kern/mach_loader.c
 * load_code_signature; ubc_subr.c cs_validate_csblob and
 * cs_blob_create_validated; kern_exec.c's csflags) and answers csops about
 * them (kern_proc.c csops_internal, kern_cs.c).
 *
 * At exec the main executable's LC_CODE_SIGNATURE blob is read and checked
 * as xnu checks its structure. The best CodeDirectory (by hash type) gives
 * the cdhash, the team identifier and the flags; the slot-0 one the
 * identifier; the entitlements blob is checked against the CodeDirectory's
 * special slot when csops asks for it. The process gets xnu's csflags: the
 * CodeDirectory's flags within CS_ALLOWED_MACHO, CS_VALID, and CS_SIGNED.
 * On macOS AMFI (closed source) adds CS_SIGNED for signed code; kern_exec.c
 * keeps it from the load result and kern_cs.c reads every signature only
 * through it (my reading of the open source). A signature that fails the
 * checks leaves the process unsigned and running, as xnu does without
 * global enforcement (macOS).
 *
 * My choices:
 *  - Page hashes aren't checked (xnu checks each page as it faults in and
 *    marks the process invalid, or kills it with CS_KILL); nor is the CMS
 *    signature or a trust cache (AMFI's work): no CS_DYLD_PLATFORM, and
 *    CS_PLATFORM_BINARY by darwin_cs_exec_flags's rule.
 *  - The signature is copied per exec, not cached on the vnode; at most
 *    16 MiB.
 *  - CS_OPS_CLEAR_LV is EPERM: entitlements aren't parsed.
 *  - The pid version in audit tokens is mach.ko's stand-in for xnu's
 *    p_idversion (mach_proc_idversion: FreeBSD has none).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/capsicum.h>
#include <sys/endian.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/namei.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/refcount.h>
#include <sys/signalvar.h>
#include <sys/ucred.h>
#include <sys/vnode.h>

#include <machine/atomic.h>

#include <crypto/sha1.h>
#include <crypto/sha2/sha256.h>
#include <crypto/sha2/sha384.h>

#include <compat/darwin/darwin.h>

static MALLOC_DEFINE(M_DARWIN_CS, "darwin_cs", "Darwin code signatures");

/* xnu's errors below, as the raw Darwin errno csops returns them */
#define	EBADEXEC	D_EBADEXEC

/* osfmk/kern/cs_blobs.h */
#define	D_CS_VALID			0x00000001
#define	D_CS_ADHOC			0x00000002
#define	D_CS_GET_TASK_ALLOW		0x00000004
#define	D_CS_INSTALLER			0x00000008
#define	D_CS_FORCED_LV			0x00000010
#define	D_CS_HARD			0x00000100
#define	D_CS_KILL			0x00000200
#define	D_CS_CHECK_EXPIRATION		0x00000400
#define	D_CS_RESTRICT			0x00000800
#define	D_CS_ENFORCEMENT		0x00001000
#define	D_CS_REQUIRE_LV			0x00002000
#define	D_CS_ENTITLEMENTS_VALIDATED	0x00004000
#define	D_CS_NVRAM_UNRESTRICTED		0x00008000
#define	D_CS_RUNTIME			0x00010000
#define	D_CS_LINKER_SIGNED		0x00020000
#define	D_CS_EXEC_SET_HARD		0x00100000
#define	D_CS_EXEC_SET_KILL		0x00200000
#define	D_CS_EXEC_SET_ENFORCEMENT	0x00400000
#define	D_CS_EXEC_INHERIT_SIP		0x00800000
#define	D_CS_KILLED			0x01000000
#define	D_CS_DYLD_PLATFORM		0x02000000
#define	D_CS_PLATFORM_BINARY		0x04000000
#define	D_CS_DEBUGGED			0x10000000
#define	D_CS_SIGNED			0x20000000
#define	D_CS_DEV_CODE			0x40000000
#define	D_CS_DATAVAULT_CONTROLLER	0x80000000
#define	D_CS_ENTITLEMENT_FLAGS	(D_CS_GET_TASK_ALLOW | D_CS_INSTALLER | \
	D_CS_DATAVAULT_CONTROLLER | D_CS_NVRAM_UNRESTRICTED)
#define	D_CSMAGIC_CODEDIRECTORY		0xfade0c02
#define	D_CSMAGIC_EMBEDDED_SIGNATURE	0xfade0cc0
#define	D_CSMAGIC_EMBEDDED_ENTITLEMENTS	0xfade7171
#define	D_CSMAGIC_EMBEDDED_DER_ENTITLEMENTS 0xfade7172
#define	D_CSSLOT_CODEDIRECTORY		0
#define	D_CSSLOT_ENTITLEMENTS		5
#define	D_CSSLOT_DER_ENTITLEMENTS	7
#define	D_CSSLOT_ALTERNATE_CODEDIRECTORIES 0x1000
#define	D_CSSLOT_ALTERNATE_CODEDIRECTORY_LIMIT (0x1000 + 5)
#define	D_CS_HASHTYPE_SHA1		1
#define	D_CS_HASHTYPE_SHA256		2
#define	D_CS_HASHTYPE_SHA256_TRUNCATED	3
#define	D_CS_HASHTYPE_SHA384		4
#define	D_CS_SUPPORTSSCATTER		0x20100
#define	D_CS_SUPPORTSTEAMID		0x20200
#define	D_CS_SUPPORTSLINKAGE		0x20600
#define	D_CS_CDHASH_LEN			20
#define	D_CS_HASH_MAX_SIZE		48
#define	D_CS_ALLOWED_MACHO	(D_CS_ADHOC | D_CS_HARD | D_CS_KILL | \
	D_CS_CHECK_EXPIRATION | D_CS_RESTRICT | D_CS_ENFORCEMENT | \
	D_CS_REQUIRE_LV | D_CS_RUNTIME | D_CS_LINKER_SIGNED)
/* xnu: 4 KiB pages up to the kernel's (16 KiB on arm64) */
#define	D_CS_PAGE_SHIFT_MIN		12
#define	D_CS_PAGE_SHIFT_MAX		14
#define	D_CS_BLOB_MAX			(16 * 1024 * 1024)	/* my choice */

/* All fields big-endian. */
struct d_cs_blob {
	uint32_t	magic;
	uint32_t	length;
} __packed;

struct d_cs_superblob {
	uint32_t	magic;
	uint32_t	length;
	uint32_t	count;
	struct {
		uint32_t type;
		uint32_t offset;
	} __packed	index[];
} __packed;

struct d_cs_scatter {
	uint32_t	count;
	uint32_t	base;
	uint64_t	targetOffset;
	uint64_t	spare;
} __packed;

/* CS_CodeDirectory through version 0x20600, as xnu-7195 declares it. */
struct d_cs_cd {
	uint32_t	magic;
	uint32_t	length;
	uint32_t	version;
	uint32_t	flags;
	uint32_t	hashOffset;
	uint32_t	identOffset;
	uint32_t	nSpecialSlots;
	uint32_t	nCodeSlots;
	uint32_t	codeLimit;
	uint8_t		hashSize;
	uint8_t		hashType;
	uint8_t		platform;
	uint8_t		pageSize;
	uint32_t	spare2;
	uint32_t	scatterOffset;
	uint32_t	teamOffset;
	uint32_t	spare3;
	uint64_t	codeLimit64;
	uint64_t	execSegBase;
	uint64_t	execSegLimit;
	uint64_t	execSegFlags;
	uint32_t	runtime;
	uint32_t	preEncryptOffset;
	uint8_t		linkageHashType;
	uint8_t		linkageTruncated;
	uint16_t	spare4;
	uint32_t	linkageOffset;
	uint32_t	linkageSize;
} __packed;

struct darwin_csblob {
	u_int		refs;
	uint32_t	flags;		/* the image's csflags */
	bool		platform;	/* the CodeDirectory names a platform */
	uint8_t		cdhash[D_CS_CDHASH_LEN];
	char		*mem;		/* the whole signature (CS_OPS_BLOB) */
	size_t		memlen;
	const char	*ident;		/* NULL: none */
	const char	*team;
	const struct d_cs_blob *ents;	/* checked: ents_error 0 */
	int		ents_error;
	const struct d_cs_blob *der;	/* DER entitlements, checked */
	int		der_error;
};

/* xnu's cs_find_md: the slot size of each hash type, 0 unsupported. */
static size_t
cs_hash_size(uint8_t type)
{

	switch (type) {
	case D_CS_HASHTYPE_SHA1:
	case D_CS_HASHTYPE_SHA256_TRUNCATED:
		return (20);
	case D_CS_HASHTYPE_SHA256:
		return (32);
	case D_CS_HASHTYPE_SHA384:
		return (48);
	}
	return (0);
}

/* xnu's hash_rank: SHA-1 < SHA-256 truncated < SHA-256 < SHA-384. */
static u_int
cs_hash_rank(uint8_t type)
{

	switch (type) {
	case D_CS_HASHTYPE_SHA1:
		return (1);
	case D_CS_HASHTYPE_SHA256_TRUNCATED:
		return (2);
	case D_CS_HASHTYPE_SHA256:
		return (3);
	case D_CS_HASHTYPE_SHA384:
		return (4);
	}
	return (0);
}

/* The full digest (cs_digest_size bytes) of buf. */
static void
cs_digest(uint8_t type, const void *buf, size_t len,
    uint8_t out[D_CS_HASH_MAX_SIZE])
{
	union {
		SHA1_CTX	sha1;
		SHA256_CTX	sha256;
		SHA384_CTX	sha384;
	} c;

	switch (type) {
	case D_CS_HASHTYPE_SHA1:
		SHA1Init(&c.sha1);
		SHA1Update(&c.sha1, buf, len);
		SHA1Final(out, &c.sha1);
		break;
	case D_CS_HASHTYPE_SHA256:
	case D_CS_HASHTYPE_SHA256_TRUNCATED:
		SHA256_Init(&c.sha256);
		SHA256_Update(&c.sha256, buf, len);
		SHA256_Final(out, &c.sha256);
		break;
	case D_CS_HASHTYPE_SHA384:
		SHA384_Init(&c.sha384);
		SHA384_Update(&c.sha384, buf, len);
		SHA384_Final(out, &c.sha384);
		break;
	}
}

/* xnu's cs_validate_blob */
static int
cs_validate_blob(const struct d_cs_blob *b, size_t length)
{

	if (length < sizeof(*b) || length < be32toh(b->length))
		return (EBADEXEC);
	return (0);
}

/* xnu's cs_validate_codedirectory */
static int
cs_validate_cd(const struct d_cs_cd *cd, size_t length)
{
	const uint8_t *base = (const uint8_t *)cd;
	size_t hsize;
	uint32_t off;

	if (length < sizeof(*cd))
		return (EBADEXEC);
	if (be32toh(cd->magic) != D_CSMAGIC_CODEDIRECTORY)
		return (EBADEXEC);
	if (cd->pageSize < D_CS_PAGE_SHIFT_MIN ||
	    cd->pageSize > D_CS_PAGE_SHIFT_MAX)
		return (EBADEXEC);
	hsize = cs_hash_size(cd->hashType);
	if (hsize == 0 || cd->hashSize != hsize)
		return (EBADEXEC);
	off = be32toh(cd->hashOffset);
	if (length < off)
		return (EBADEXEC);
	if (off / hsize < be32toh(cd->nSpecialSlots))
		return (EBADEXEC);
	if ((length - off) / hsize < be32toh(cd->nCodeSlots))
		return (EBADEXEC);
	if (be32toh(cd->version) >= D_CS_SUPPORTSSCATTER &&
	    cd->scatterOffset != 0) {
		const struct d_cs_scatter *sc;
		uint32_t n, npages = 0;

		off = be32toh(cd->scatterOffset);
		if (length < off)
			return (EBADEXEC);
		for (sc = (const void *)(base + off);; sc++) {
			if ((const uint8_t *)(sc + 1) > base + length)
				return (EBADEXEC);
			if ((n = be32toh(sc->count)) == 0)
				break;
			if (npages + n < npages)
				return (EBADEXEC);
			npages += n;
		}
	}
	off = be32toh(cd->identOffset);
	if (length < off)
		return (EBADEXEC);
	if (off != 0 && memchr(base + off, 0, length - off) == NULL)
		return (EBADEXEC);
	if (be32toh(cd->version) >= D_CS_SUPPORTSTEAMID &&
	    (off = be32toh(cd->teamOffset)) != 0) {
		if (length < off)
			return (EBADEXEC);
		if (memchr(base + off, 0, length - off) == NULL)
			return (EBADEXEC);
	}
	if (be32toh(cd->version) >= D_CS_SUPPORTSLINKAGE &&
	    cd->linkageHashType != 0) {
		uint64_t s = be32toh(cd->linkageOffset);
		uint64_t e = s + be32toh(cd->linkageSize);

		if (e > length)
			return (EBADEXEC);
	}
	return (0);
}

/*
 * xnu's cs_validate_csblob: a superblob (or a bare CodeDirectory); returns
 * the best CodeDirectory and the entitlements blob, if any.
 */
static int
cs_validate_csblob(const uint8_t *addr, size_t length,
    const struct d_cs_cd **rcd, const struct d_cs_blob **rents)
{
	const struct d_cs_blob *b = (const void *)addr;
	const struct d_cs_cd *best = NULL;
	u_int rank, best_rank = 0;
	int error;

	*rcd = NULL;
	*rents = NULL;
	if ((error = cs_validate_blob(b, length)) != 0)
		return (error);
	length = be32toh(b->length);

	if (be32toh(b->magic) == D_CSMAGIC_EMBEDDED_SIGNATURE) {
		const struct d_cs_superblob *sb = (const void *)addr;
		uint32_t n, count, type, offset;
		size_t sublen;

		if (length < sizeof(*sb))
			return (EBADEXEC);
		count = be32toh(sb->count);
		if ((length - sizeof(*sb)) / sizeof(sb->index[0]) < count)
			return (EBADEXEC);
		for (n = 0; n < count; n++) {
			const struct d_cs_blob *sub;

			type = be32toh(sb->index[n].type);
			offset = be32toh(sb->index[n].offset);
			if (length < offset)
				return (EBADEXEC);
			sub = (const void *)(addr + offset);
			sublen = length - offset;
			if ((error = cs_validate_blob(sub, sublen)) != 0)
				return (error);
			sublen = be32toh(sub->length);
			if (type == D_CSSLOT_CODEDIRECTORY ||
			    (type >= D_CSSLOT_ALTERNATE_CODEDIRECTORIES &&
			    type < D_CSSLOT_ALTERNATE_CODEDIRECTORY_LIMIT)) {
				const struct d_cs_cd *cand = (const void *)sub;

				if ((error = cs_validate_cd(cand, sublen)) != 0)
					return (error);
				rank = cs_hash_rank(cand->hashType);
				if (best == NULL || rank > best_rank) {
					best = cand;
					best_rank = rank;
				} else if (rank == best_rank)
					return (EBADEXEC);  /* repeated type */
			} else if (type == D_CSSLOT_ENTITLEMENTS) {
				if (be32toh(sub->magic) !=
				    D_CSMAGIC_EMBEDDED_ENTITLEMENTS ||
				    *rents != NULL)
					return (EBADEXEC);
				*rents = sub;
			}
		}
	} else if (be32toh(b->magic) == D_CSMAGIC_CODEDIRECTORY) {
		if ((error = cs_validate_cd((const void *)addr, length)) != 0)
			return (error);
		best = (const void *)addr;
	} else
		return (EBADEXEC);
	if (best == NULL)
		return (EBADEXEC);
	*rcd = best;
	return (0);
}

/* xnu's csblob_find_blob_bytes, for an already validated signature. */
static const struct d_cs_blob *
cs_find_blob(const uint8_t *addr, size_t length, uint32_t type,
    uint32_t magic)
{
	const struct d_cs_blob *b = (const void *)addr;
	const struct d_cs_superblob *sb = (const void *)addr;
	uint32_t n, offset;

	if (be32toh(b->magic) == D_CSMAGIC_EMBEDDED_SIGNATURE) {
		for (n = 0; n < be32toh(sb->count); n++) {
			if (be32toh(sb->index[n].type) != type)
				continue;
			offset = be32toh(sb->index[n].offset);
			if (length - sizeof(*b) < offset)
				return (NULL);
			b = (const void *)(addr + offset);
			if (be32toh(b->magic) != magic)
				continue;
			return (b);
		}
	} else if (type == D_CSSLOT_CODEDIRECTORY &&
	    be32toh(b->magic) == D_CSMAGIC_CODEDIRECTORY &&
	    magic == D_CSMAGIC_CODEDIRECTORY)
		return (b);
	return (NULL);
}

/*
 * xnu's csblob_get_entitlements and csblob_get_der_entitlements: the
 * entitlements blob (XML in special slot 5, DER in 7) must match the
 * CodeDirectory's special slot (all zero, or no slot, when there is none).
 */
static int
cs_check_entitlements(const struct d_cs_cd *cd, const struct d_cs_blob *ents,
    uint32_t slotno)
{
	static const uint8_t zero[D_CS_HASH_MAX_SIZE];
	uint8_t hash[D_CS_HASH_MAX_SIZE];
	const uint8_t *slot;
	size_t hsize = cd->hashSize;

	if (be32toh(cd->nSpecialSlots) < slotno)
		slot = NULL;
	else
		slot = (const uint8_t *)cd + be32toh(cd->hashOffset) -
		    hsize * slotno;
	if (slot == NULL)
		return (ents != NULL ? EBADEXEC : 0);
	if (ents == NULL)
		return (memcmp(slot, zero, hsize) != 0 ? EBADEXEC : 0);
	cs_digest(cd->hashType, ents, be32toh(ents->length), hash);
	return (memcmp(hash, slot, hsize) != 0 ? EBADEXEC : 0);
}

/*
 * Reads and checks the signature at off (size bytes) of the locked vnode.
 * 0 with *csp set, or an error: the image is then unsigned.
 */
int
darwin_cs_load(struct vnode *vp, struct ucred *cred, uint64_t off,
    uint32_t size, struct darwin_csblob **csp)
{
	struct darwin_csblob *cs;
	const struct d_cs_cd *cd, *cd0;
	const struct d_cs_blob *ents;
	uint8_t hash[D_CS_HASH_MAX_SIZE];
	ssize_t resid;
	uint32_t o;
	char *mem;
	int error;

	*csp = NULL;
	if (size < sizeof(struct d_cs_blob) || size > D_CS_BLOB_MAX)
		return (EBADEXEC);
	mem = malloc(size, M_DARWIN_CS, M_WAITOK);
	error = vn_rdwr(UIO_READ, vp, mem, size, off, UIO_SYSSPACE,
	    IO_NODELOCKED, cred, NOCRED, &resid, curthread);
	if (error == 0 && resid != 0)
		error = EIO;
	if (error == 0)
		error = cs_validate_csblob((const uint8_t *)mem, size, &cd,
		    &ents);
	if (error != 0) {
		free(mem, M_DARWIN_CS);
		return (error);
	}

	cs = malloc(sizeof(*cs), M_DARWIN_CS, M_WAITOK | M_ZERO);
	refcount_init(&cs->refs, 1);
	cs->mem = mem;
	cs->memlen = size;
	cs->flags = (be32toh(cd->flags) & D_CS_ALLOWED_MACHO) | D_CS_VALID |
	    D_CS_SIGNED;
	cs->platform = cd->platform != 0;
	cs_digest(cd->hashType, cd, be32toh(cd->length), hash);
	memcpy(cs->cdhash, hash, D_CS_CDHASH_LEN);
	cd0 = (const void *)cs_find_blob((const uint8_t *)mem, size,
	    D_CSSLOT_CODEDIRECTORY, D_CSMAGIC_CODEDIRECTORY);
	if (cd0 != NULL && (o = be32toh(cd0->identOffset)) != 0)
		cs->ident = (const char *)cd0 + o;
	if (be32toh(cd->version) >= D_CS_SUPPORTSTEAMID &&
	    (o = be32toh(cd->teamOffset)) != 0)
		cs->team = (const char *)cd + o;
	cs->ents_error = cs_check_entitlements(cd, ents, D_CSSLOT_ENTITLEMENTS);
	if (cs->ents_error == 0)
		cs->ents = ents;
	ents = cs_find_blob((const uint8_t *)mem, size,
	    D_CSSLOT_DER_ENTITLEMENTS, D_CSMAGIC_EMBEDDED_DER_ENTITLEMENTS);
	cs->der_error = cs_check_entitlements(cd, ents,
	    D_CSSLOT_DER_ENTITLEMENTS);
	if (cs->der_error == 0)
		cs->der = ents;
	*csp = cs;
	return (0);
}

uint32_t
darwin_cs_flags(const struct darwin_csblob *cs)
{

	return (cs->flags);
}

void
darwin_cs_hold(struct darwin_csblob *cs)
{

	if (cs != NULL)
		refcount_acquire(&cs->refs);
}

void
darwin_cs_rele(struct darwin_csblob *cs)
{

	if (cs != NULL && refcount_release(&cs->refs)) {
		free(cs->mem, M_DARWIN_CS);
		free(cs, M_DARWIN_CS);
	}
}

/*
 * The exec strings xnu gives signed code (kern_exec.c
 * exec_add_apple_strings): "executable_cdhash=" with the cdhash in hex, and
 * "executable_boothash=" with the first 20 bytes of SHA-256(salt, boot
 * session UUID, cdhash) in hex -- per executable, the same all boot.
 * libmalloc's xzone malloc takes its bucketing keys from it, and aborts
 * launchd and the other security-critical processes without it.  Here one
 * salt, drawn when first needed, stands for xnu's salt and boot session.
 * Unsigned code gets neither (false), as in xnu.  Each buffer holds
 * D_CS_APPLE_STRLEN bytes.
 */
bool
darwin_cs_apple_strings(const struct darwin_csblob *cs, char *cdhash,
    char *boothash)
{
	static volatile u_long salt;
	uint8_t digest[SHA256_DIGEST_LENGTH];
	SHA256_CTX ctx;
	u_long s;
	int i;

	if (cs == NULL)
		return (false);
	while ((s = salt) == 0) {
		arc4random_buf(&s, sizeof(s));
		if (s != 0)
			(void)atomic_cmpset_long(&salt, 0, s);
	}
	SHA256_Init(&ctx);
	SHA256_Update(&ctx, &s, sizeof(s));
	SHA256_Update(&ctx, cs->cdhash, sizeof(cs->cdhash));
	SHA256_Final(digest, &ctx);
	strlcpy(cdhash, "executable_cdhash=", D_CS_APPLE_STRLEN);
	strlcpy(boothash, "executable_boothash=", D_CS_APPLE_STRLEN);
	for (i = 0; i < D_CS_CDHASH_LEN; i++) {
		snprintf(cdhash + strlen(cdhash), 3, "%02x", cs->cdhash[i]);
		snprintf(boothash + strlen(boothash), 3, "%02x", digest[i]);
	}
	return (true);
}

/*
 * The csflags of a new image (kern_exec.c exec_mach_imgact): the
 * signature's when it is valid, plus what the old image asked for every
 * exec (CS_EXEC_SET_*) and the SIP-inherited bits.
 *
 * CS_PLATFORM_BINARY is AMFI's on a Mac, for code in a trust cache: the
 * system's own.  Security answers "anchor apple" for a running process
 * from it (authd and SecurityAgent ask it of each other, and the setup
 * user's login fails without it).  No trust cache is read here (my choice,
 * as the validation category below): an Apple root executable whose
 * CodeDirectory carries a platform identifier, which Apple's system code
 * does and what a linker or codesign signs does not, is a platform binary.
 */
/*
 * Whether p's (checked) entitlements give key the value true: the XML
 * entitlements' "<key>key</key>" followed by "<true/>".  Entitlements
 * aren't parsed otherwise (see the top); this is enough for a boolean.
 */
bool
darwin_cs_entitled(struct proc *p, const char *key)
{
	struct darwin_csblob *cs;
	const char *xml, *end, *at;
	char pat[160];
	uint64_t textoff;
	size_t len, plen;
	bool yes = false;

	darwin_pdata_cs(p, &cs, &textoff);
	if (cs == NULL)
		return (false);
	if (cs->ents != NULL && cs->ents_error == 0 &&
	    (len = be32toh(cs->ents->length)) > sizeof(*cs->ents)) {
		xml = (const char *)(cs->ents + 1);
		end = xml + len - sizeof(*cs->ents);
		plen = snprintf(pat, sizeof(pat), "<key>%s</key>", key);
		/* (the kernel exports no memmem) */
		for (at = xml; plen < sizeof(pat) && (size_t)(end - at) >= plen;
		    at++)
			if (memcmp(at, pat, plen) == 0)
				break;
		if (plen < sizeof(pat) && (size_t)(end - at) >= plen) {
			at += plen;
			while (at < end && (*at == ' ' || *at == '\t' ||
			    *at == '\n' || *at == '\r'))
				at++;
			yes = end - at >= 7 && memcmp(at, "<true/>", 7) == 0;
		}
	}
	darwin_cs_rele(cs);
	return (yes);
}

/* Whether p runs a platform binary (CS_PLATFORM_BINARY, as set below). */
bool
darwin_cs_platform(struct proc *p)
{
	uint32_t flags;

	darwin_pdata_csflags(p, 0, 0, &flags);
	return ((flags & D_CS_PLATFORM_BINARY) != 0);
}

uint32_t
darwin_cs_exec_flags(uint32_t oldflags, const struct darwin_csblob *cs,
    bool apple)
{
	uint32_t f = 0;

	if (apple && cs != NULL && (cs->flags & D_CS_VALID) != 0 &&
	    cs->platform)
		f |= D_CS_PLATFORM_BINARY;
	if (cs != NULL && (cs->flags & D_CS_VALID) != 0)
		f |= cs->flags & (D_CS_VALID | D_CS_SIGNED | D_CS_DEV_CODE |
		    D_CS_LINKER_SIGNED | D_CS_HARD | D_CS_KILL | D_CS_RESTRICT |
		    D_CS_ENFORCEMENT | D_CS_REQUIRE_LV | D_CS_FORCED_LV |
		    D_CS_ENTITLEMENTS_VALIDATED | D_CS_DYLD_PLATFORM |
		    D_CS_RUNTIME | D_CS_ENTITLEMENT_FLAGS |
		    D_CS_EXEC_SET_HARD | D_CS_EXEC_SET_KILL |
		    D_CS_EXEC_SET_ENFORCEMENT);
	if (oldflags & D_CS_EXEC_SET_HARD)
		f |= D_CS_HARD;
	if (oldflags & D_CS_EXEC_SET_KILL)
		f |= D_CS_KILL;
	if (oldflags & D_CS_EXEC_SET_ENFORCEMENT)
		f |= D_CS_ENFORCEMENT;
	if (oldflags & D_CS_EXEC_INHERIT_SIP)
		f |= oldflags & (D_CS_INSTALLER | D_CS_DATAVAULT_CONTROLLER |
		    D_CS_NVRAM_UNRESTRICTED);
	return (f);
}

/*
 * csops (169) and csops_audittoken (170), as xnu-7195 kern_proc.c
 * csops_internal. pid 0 is the caller; ops other than the read-only ones
 * need the caller itself or root (EPERM); a pid that doesn't exist is
 * ESRCH. csops_audittoken also checks the token against the process:
 * val[5] the pid, val[7] the pid version (mach.ko's mach_proc_idversion).
 */
#define	D_CS_OPS_STATUS			0
#define	D_CS_OPS_MARKINVALID		1
#define	D_CS_OPS_MARKHARD		2
#define	D_CS_OPS_MARKKILL		3
#define	D_CS_OPS_CDHASH			5
#define	D_CS_OPS_PIDOFFSET		6
#define	D_CS_OPS_ENTITLEMENTS_BLOB	7
#define	D_CS_OPS_MARKRESTRICT		8
#define	D_CS_OPS_SET_STATUS		9
#define	D_CS_OPS_BLOB			10
#define	D_CS_OPS_IDENTITY		11
#define	D_CS_OPS_CLEARINSTALLER		12
#define	D_CS_OPS_CLEARPLATFORM		13
#define	D_CS_OPS_TEAMID			14
#define	D_CS_OPS_CLEAR_LV		15
#define	D_CS_OPS_DER_ENTITLEMENTS_BLOB	16
/*
 * CS_OPS_VALIDATION_CATEGORY: a u32, the category AMFI gave the process at
 * exec. 17 is AppSandbox's csops_audittoken(pid, 17, &u32, 4) in secinitd
 * (macOS 27.2.1), whose table (AppSandbox 0x244a32fda, unslid) takes 0-10:
 * 0 invalid, 1 platform, ..., 10 none (xnu's cs_blobs.h numbering).
 * secinitd asks it of every app-sandboxed process it sets up, and gives up
 * on an error: libsecinit then traps the process in its initializer
 * (MenuBarAgent, SIGTRAP 20 ms in, every 10 s).
 */
#define	D_CS_OPS_VALIDATION_CATEGORY	17
#define	D_CS_VALIDATION_CATEGORY_INVALID	0
#define	D_CS_VALIDATION_CATEGORY_PLATFORM	1
#define	D_CS_VALIDATION_CATEGORY_NONE		10

/* xnu's csops_copy_token: a blob, or its length in a header (ERANGE). */
static int
cs_copy_token(const void *start, size_t length, size_t usize, void *uaddr)
{
	uint8_t hdr[8] = { 0 };
	uint32_t l;
	int error;

	if (usize < sizeof(hdr))
		return (ERANGE);
	if (start == NULL) {
		start = hdr;
		length = sizeof(hdr);
	} else if (usize < length) {
		l = htobe32((uint32_t)length);
		memcpy(&hdr[4], &l, sizeof(l));
		error = copyout(hdr, uaddr, sizeof(hdr));
		return (error != 0 ? error : ERANGE);
	}
	return (copyout(start, uaddr, length));
}

/* SIGKILL p (CS_KILL or CS_OPS_MARKKILL on an invalid process). */
static void
cs_kill(struct proc *p)
{

	PROC_LOCK(p);
	kern_psignal(p, SIGKILL);
	PROC_UNLOCK(p);
}

static int
darwin_csops_internal(struct thread *td, pid_t pid, int ops, void *uaddr,
    size_t usize, void *utoken)
{
	struct darwin_csblob *cs = NULL;
	struct proc *p;
	uint32_t token[8], flags, old;
	uint64_t textoff;
	uint8_t hdr[8];
	const char *id;
	size_t len;
	int forself, error = 0;

	if (pid == 0)
		pid = td->td_proc->p_pid;
	forself = pid == td->td_proc->p_pid;
	switch (ops) {
	case D_CS_OPS_STATUS:
	case D_CS_OPS_CDHASH:
	case D_CS_OPS_PIDOFFSET:
	case D_CS_OPS_ENTITLEMENTS_BLOB:
	case D_CS_OPS_DER_ENTITLEMENTS_BLOB:
	case D_CS_OPS_IDENTITY:
	case D_CS_OPS_BLOB:
	case D_CS_OPS_TEAMID:
	case D_CS_OPS_CLEAR_LV:
	case D_CS_OPS_VALIDATION_CATEGORY:
		break;
	default:
		if (!forself && td->td_ucred->cr_uid != 0)
			return (EPERM);
	}
	/* an exiting process can't be held, and its record is going */
	if (pget(pid, PGET_HOLD | PGET_NOTWEXIT, &p) != 0)
		return (ESRCH);
	if (utoken != NULL) {
		if ((error = copyin(utoken, token, sizeof(token))) != 0)
			goto out;
		if (token[5] != (uint32_t)pid ||
		    token[7] != (uint32_t)mach_proc_idversion(p)) {
			error = ESRCH;
			goto out;
		}
	}
	flags = darwin_pdata_cs(p, &cs, &textoff);

	switch (ops) {
	case D_CS_OPS_STATUS:
		/* CS_FORCED_LV hides the CS_REQUIRE_LV it turned on */
		if ((flags & D_CS_FORCED_LV) != 0)
			flags &= ~D_CS_REQUIRE_LV;
		if (uaddr != NULL)
			error = copyout(&flags, uaddr, sizeof(flags));
		break;
	case D_CS_OPS_VALIDATION_CATEGORY: {
		/*
		 * AMFI's, on a Mac: platform for Apple's own code. darwin.ko
		 * checks no CMS signature or trust cache (see above), so the
		 * Apple root's validly signed processes (that Mac's macOS) are
		 * platform; another validly signed one has none; no valid
		 * signature, invalid.
		 */
		uint32_t cat;

		if ((flags & D_CS_VALID) == 0)
			cat = D_CS_VALIDATION_CATEGORY_INVALID;
		else if (darwin_proc_apple(p))
			cat = D_CS_VALIDATION_CATEGORY_PLATFORM;
		else
			cat = D_CS_VALIDATION_CATEGORY_NONE;
		if (usize < sizeof(cat))
			error = EINVAL;
		else if (uaddr != NULL)
			error = copyout(&cat, uaddr, sizeof(cat));
		break;
	}
	case D_CS_OPS_MARKINVALID:
		(void)darwin_pdata_csflags(p, D_CS_VALID, 0, &old);
		if ((old & (D_CS_VALID | D_CS_KILL)) ==
		    (D_CS_VALID | D_CS_KILL)) {
			(void)darwin_pdata_csflags(p, 0, D_CS_KILLED, &old);
			cs_kill(p);
		}
		break;
	case D_CS_OPS_MARKHARD:
		(void)darwin_pdata_csflags(p, 0, D_CS_HARD, &old);
		if ((old & D_CS_VALID) == 0)
			error = EINVAL;
		break;
	case D_CS_OPS_MARKKILL:
		(void)darwin_pdata_csflags(p, 0, D_CS_KILL, &old);
		if ((old & D_CS_VALID) == 0)
			cs_kill(p);
		break;
	case D_CS_OPS_PIDOFFSET:
		error = copyout(&textoff, uaddr, sizeof(textoff));
		break;
	case D_CS_OPS_CDHASH:
		/* xnu: wrong size EINVAL; no code directory EBADEXEC */
		if (usize != D_CS_CDHASH_LEN)
			error = EINVAL;
		else if (cs == NULL)
			error = D_EBADEXEC;
		else
			error = copyout(cs->cdhash, uaddr, D_CS_CDHASH_LEN);
		break;
	case D_CS_OPS_ENTITLEMENTS_BLOB:
		if ((flags & (D_CS_VALID | D_CS_DEBUGGED)) == 0)
			error = EINVAL;
		else if ((flags & D_CS_SIGNED) == 0 || cs == NULL)
			error = cs_copy_token(NULL, 0, usize, uaddr);
		else if (cs->ents_error != 0)
			error = D_EBADEXEC;
		else
			error = cs_copy_token(cs->ents, cs->ents == NULL ? 0 :
			    be32toh(cs->ents->length), usize, uaddr);
		break;
	case D_CS_OPS_DER_ENTITLEMENTS_BLOB:
		/*
		 * xnu-12377: EBADEXEC without a signature or with a DER blob
		 * that doesn't match its slot; with no DER entitlements, 0
		 * and nothing copied out.  libxpc's entitlement checks
		 * (xpc_connection_copy_entitlement_value) read this one:
		 * without it every check failed, and services such as
		 * logd_helper ignored their clients.
		 */
		if ((flags & (D_CS_VALID | D_CS_DEBUGGED)) == 0)
			error = EINVAL;
		else if ((flags & D_CS_SIGNED) == 0 || cs == NULL ||
		    cs->der_error != 0)
			error = D_EBADEXEC;
		else if (cs->der != NULL)
			error = cs_copy_token(cs->der, be32toh(cs->der->length),
			    usize, uaddr);
		break;
	case D_CS_OPS_MARKRESTRICT:
		(void)darwin_pdata_csflags(p, 0, D_CS_RESTRICT, &old);
		break;
	case D_CS_OPS_SET_STATUS:
		if (usize < sizeof(flags)) {
			error = ERANGE;
			break;
		}
		if ((error = copyin(uaddr, &flags, sizeof(flags))) != 0)
			break;
		flags &= D_CS_HARD | D_CS_EXEC_SET_HARD | D_CS_KILL |
		    D_CS_EXEC_SET_KILL | D_CS_RESTRICT | D_CS_REQUIRE_LV |
		    D_CS_ENFORCEMENT | D_CS_EXEC_SET_ENFORCEMENT;
		error = darwin_pdata_csflags_valid(p, flags);
		break;
	case D_CS_OPS_BLOB:
		if ((flags & (D_CS_VALID | D_CS_DEBUGGED)) == 0)
			error = EINVAL;
		else if (cs == NULL)
			error = cs_copy_token(NULL, 0, usize, uaddr);
		else
			error = cs_copy_token(cs->mem, cs->memlen, usize,
			    uaddr);
		break;
	case D_CS_OPS_IDENTITY:
	case D_CS_OPS_TEAMID:
		/* a blob header first, so userland can learn the length */
		if (usize < sizeof(hdr)) {
			error = ERANGE;
			break;
		}
		if ((flags & (D_CS_VALID | D_CS_DEBUGGED)) == 0) {
			error = EINVAL;
			break;
		}
		id = NULL;
		if ((flags & D_CS_SIGNED) != 0 && cs != NULL)
			id = ops == D_CS_OPS_TEAMID ? cs->team : cs->ident;
		if (id == NULL) {
			error = ENOENT;
			break;
		}
		len = strlen(id) + 1;
		memset(hdr, 0, sizeof(hdr));
		old = htobe32((uint32_t)(len + sizeof(hdr)));
		memcpy(&hdr[4], &old, sizeof(old));
		if ((error = copyout(hdr, uaddr, sizeof(hdr))) != 0)
			break;
		if (usize < sizeof(hdr) + len)
			error = ERANGE;
		else
			error = copyout(id, (char *)uaddr + sizeof(hdr), len);
		break;
	case D_CS_OPS_CLEARINSTALLER:
		(void)darwin_pdata_csflags(p, D_CS_INSTALLER |
		    D_CS_DATAVAULT_CONTROLLER | D_CS_EXEC_INHERIT_SIP, 0, &old);
		break;
	case D_CS_OPS_CLEARPLATFORM:	/* a release kernel's answer */
		error = ENOTSUP;
		break;
	case D_CS_OPS_CLEAR_LV:		/* entitlements aren't parsed */
		error = EPERM;
		break;
	default:
		error = EINVAL;
	}
out:
	darwin_cs_rele(cs);
	PRELE(p);
	return (error);
}

int
darwin_csops(struct thread *td, void *argp)
{
	register_t *a = argp;

	return (darwin_csops_internal(td, (pid_t)a[0], (int)a[1],
	    (void *)a[2], (size_t)a[3], NULL));
}

int
darwin_csops_audittoken(struct thread *td, void *argp)
{
	register_t *a = argp;

	if ((void *)a[4] == NULL)
		return (EINVAL);
	return (darwin_csops_internal(td, (pid_t)a[0], (int)a[1],
	    (void *)a[2], (size_t)a[3], (void *)a[4]));
}

/*
 * __mac_syscall(policy, call, arg): a call into a MAC policy by name. AMFI
 * and Sandbox are closed source; what is answered here is read from their
 * callers (dyld-1378, and its own copy of the libsystem_kernel wrapper).
 *
 * AMFI's call 90 is amfi_check_dyld_policy_self(input, &output): arg points
 * at { uint64_t input_flags; uint64_t *output_flags; } and AMFI stores the
 * output flags through the second member. The answer here is what AMFI gives
 * when it is permissive (development Macs): dyld may honor DYLD_* paths and
 * printing, @-paths, fallback paths, interposing, insertion failures, and a
 * custom or private shared cache (DYLD_SHARED_REGION=private, which is how
 * Apple's own shared cache runs here). Not granted: libSystem override.
 *
 * AMFI's call 102 matches a process against a lightweight code requirement
 * (read from macOS 27's libxpc, which checks XPC peers this way): arg points
 * at { audit_token_t token; const void *lwcr; uint32_t lwcr_len;
 * struct { uint32_t error_code; char message[1024]; } *result;
 * uint32_t result_size; }.  error_code 0 (AICMR_MATCH) is a match.  libxpc
 * zeroes the result first and asserts that a failed call left a nonzero
 * code, so refusing the call aborted analyticsd; with no code signing here
 * every process matches, as with the dyld policy above.
 *
 * Sandbox's call 2 is the check behind sandbox_check(),
 * sandbox_check_by_audit_token() and rootless_check_trusted*() (read from
 * macOS 27's libsystem_sandbox): arg points at { uint64_t *result; pid;
 * const char *operation; filter type; filter argument; flags; pid version
 * (flags 0x40000000: by audit token); ... }, and the policy stores 0
 * (allowed) or 1 (denied) through result.  The answer here is a Mac's for
 * a process without a sandbox profile, with System Integrity Protection
 * on: everything is allowed but writing to a protected file
 * (darwin_sip_protected()).  rootless_check_trusted_fd() asks exactly
 * that, as pid 1, "file-write-data", filter 0xf0 (a descriptor, or a path
 * pointer), or filter 1 (a path) when given a path (rootless_check_
 * trusted_class(), a storage class in the arguments: any SIP path counts),
 * and calls a file trusted when the write is denied: Apple's launchd
 * checks each LaunchDaemons plist with it, and Metal its GPU driver
 * bundle (gpu_bundle_find_trusted, class KernelExtensionManagement;
 * without filter 1 no Metal device was ever made).  ENOPOLICY made every
 * check -1, "denied": launchd refused its services' lookups (error 159,
 * "Sandbox restriction") and their plists weren't trusted.
 *
 * One lookup is denied to a sandboxed process, as no profile is enforced
 * but dasd depends on its own: "mach-lookup" of the global name
 * com.apple.OSIntelligence.charging.  ospredictiond's plist has that
 * service, but nothing in the program opens it (macOS 27.2), and no profile
 * in /System/Library/Sandbox/Profiles allows it.  dasd asks it, waiting for
 * the reply, when the Mac is on its charger (-[_OSChargingPredictor
 * chargePredictionOutputOfScheme:withError:]): a Mac's launchd refuses the
 * lookup and dasd goes on; allowed, it waited forever, dasd took no more
 * clients, cloudd never started its service, and what waits for CloudKit
 * (the Stocks widget) got nothing.
 *
 * Another is denied to an app in the app sandbox without the entitlement
 * com.apple.private.corewifi: airportd's com.apple.private.corewifi-xpc.
 * The app sandbox allows it only to an app with an exception for it, and
 * those looked at have the entitlement too (Passwords).  Daemons have
 * profiles of their own, and some of those allow it without that
 * entitlement (airportd, bluetoothd): they aren't denied here.  Safari has
 * neither, and its password code asks for Wi-Fi events.  A Mac's
 * launchd refuses the lookup, the connection is invalid, and CoreWiFi gives
 * up; allowed, airportd's refusal came as an interruption, at which
 * CoreWiFi connects again at once, for ever: a whole core for airportd.
 *
 * Sandbox's call 0 applies a compiled profile (sandbox_apply_bytecode(),
 * behind sandbox_init*()): arg points at { profile bytes; size; container
 * path or NULL; its length + 1 }, nothing comes back.  It is accepted and
 * not enforced (my choice: there is no Seatbelt here to run the profile,
 * and the daemons that sandbox themselves, notifyd first, exit when it
 * fails: "sandbox initialization failed: Policy not found").  Nothing
 * confines the process but the jail around the Apple root, and call 2
 * answers its checks as for any other; asked whether it is sandboxed at
 * all (no operation), call 2 says it is.  The container is kept,
 * though (an app sandbox's: Safari's ~/Library/Containers/.../Data), and
 * call 4 (sandbox_container_path_for_pid and _for_audit_token) gives it
 * back, ENOPOLICY for a process without one.  libxpc calls a process
 * app-sandboxed when it has one (_xpc_runtime_is_app_sandboxed), and
 * HIToolbox sends a sandboxed app's Apple menu events (About This Mac,
 * aevt/abtm) through HIServices' XPC service: sent by Safari itself,
 * loginwindow refused them (errAEPrivilegeError, not entitled).
 *
 * Call 1 applies a built-in profile (Sandbox.kext's own, compiled in) by
 * name: arg points at { name; 0; 0 }.  Call 22 is sandbox_builtin_query(
 * { name }), 0 if Sandbox.kext has one of that name.  libsandbox asks it
 * before looking for a .sb file, and some daemons' profiles exist only
 * built in (opendirectoryd: "profile not found", then a trap).  darwin.ko
 * can't know the list, so every name is built in, and applying one is
 * accepted and not enforced, as call 0 is.
 *
 * Calls 5, 6 and 7 issue, consume and release extensions (tokens one
 * process hands another to widen its sandbox): issued in xnu's token
 * form, consumed with a new handle, released; nothing is enforced, as for
 * profiles.  nsurlsessiond exits when it can't issue one for its client.
 *
 * Call 12 is sandbox_passthrough_access(fd, oflags): arg points at { fd;
 * open flags }.  cfprefsd asks it of the parent directory before it writes
 * a preferences file for a client (CoreFoundation, oflags O_RDWR |
 * O_NOFOLLOW), and calls the path "not accessible" when it fails: with
 * ENOPOLICY no daemon's preferences were ever saved (PowerLog's Mode among
 * them, so PerfPowerServices never ran and every synchronous PowerLog call
 * waited forever).  Answered as call 2: allowed, but writing to a SIP file.
 *
 * Calls 261 and 264 are rootless_mkdir_nounlink()'s ("rootless_mkdir_
 * protected"): 261 protects a new directory, 264 checks it is protected;
 * arg points at { descriptor; storage class name or ""; }.  dirhelper makes
 * /var/folders/zz this way, and without it no per-user folder exists and
 * confstr(_CS_DARWIN_USER_DIR) waits forever (tccd's "confstr failed").
 * Here a directory descriptor is protected, and checks as protected, with
 * nothing enforced; anything else is EBADF or ENOTDIR.  One exception:
 * the class "shortcuts_sandbox_profile" is where Shortcuts' daemons keep
 * their own compiled profile.  Once sandboxed they open that directory to
 * see that they can't, and exit when they can ("sandbox not properly
 * applied"): siriactionsd never ran, chronod waited forever for it to
 * resolve the widgets' default intents, and the Weather widget was empty.
 * So the process that protected it can't open it after its profile is
 * applied (darwin_kern_openat()).
 *
 * Calls 75 and 76 enable and disable a container's privacy protection:
 * arg points at { descriptor } (libsystem_sandbox's wrappers, which return
 * the errno).  secinitd's AppContainer opens each sandboxed app's
 * Containers/<id>/Data directory and enables it before the app may run
 * (0 or EEXIST is success); on failure it refuses the app's AppSandbox
 * request and the app traps in libsystem_secinit (Safari, MenuBarAgent,
 * every app extension).  Answered as 261: a directory descriptor succeeds,
 * nothing enforced.  Call 51 (a query by audit token, secinitd too) stays
 * ENOPOLICY, which secinitd takes.
 *
 * Call 31 is sandboxd's sandcastle_pattern_set(): the path patterns the
 * kernel is to guard for TCC (app data protection), set again when TCC's
 * database changes.  With ENOPOLICY sandboxd tried again at once, for
 * ever: 100000 "sandcastle_pattern_set(3): [103: Policy not found]" log
 * lines a second, a core busy, and 22 MB more memory every second (the
 * memory guard stopped the jail twice, 2026-12-17).  Accepted, nothing
 * enforced: no sandbox profile is, here.
 *
 * Quarantine's call 87 is _qtn_proc_apply_to_pid(): arg points at { pid
 * (0: the caller); the qtn_proc; its identifier, metadata, metadata size,
 * path exclusion pattern and flags; tracking data and its size }, read
 * from macOS 27's libquarantine.  Files a quarantined process creates get
 * a com.apple.quarantine attribute on a Mac.  Here the request is checked
 * (the process exists; another's needs root) and accepted with nothing
 * tagged (my choice, as for Sandbox profiles: cfprefsd exits -2 when
 * the call fails, libquarantine's answer to ENOPOLICY).  Calls 84 and 85
 * (a process's quarantine information) answer ENOATTR, not quarantined.
 *
 * Calls 180-187 are libquarantine's responsibility_*(): which process is
 * responsible for another (TCC attributes a helper's requests to it).
 * 181 sets it: arg points at { pid (0: the caller); responsible pid },
 * responsibility_init(pid) being { 0, pid }; xpcproxy does that for every
 * XPC service it starts and exits 78 when it fails ("Failed to setup
 * responsibility: 103"), so no XPC service ran.  180 reads it: { pid;
 * u64 *pid out; u64 *unique ID out; ... }, the process itself when none
 * was set.  It is kept in the process's darwin_pdata, inherited across
 * fork and exec as xnu's.  183 (an audit token's process is responsible
 * for the caller: { pid; pid version }) sets it too; 184, 185 (the
 * caller's caller) and 186, 187 (hosted path, team ID) are accepted with
 * nothing kept.  182 (the responsible process's audit token, by audit
 * token) is darwin_responsibility_token below.
 * The other calls (80-83 files) stay ENOPOLICY, which their callers so
 * far have taken.
 *
 * Any other policy or call: ENOPOLICY, xnu's answer when no policy of that
 * name is registered (mac_base.c); logged with compat.darwin.debug.
 */
#define	D_ENOPOLICY			DARWIN_ERRNO(103)
#define	AMFI_CHECK_DYLD_POLICY_SELF	90
#define	AMFI_DYLD_OUTPUT_PERMISSIVE	0x1ff	/* bits 0-8, dyld's enum */
#define	AMFI_LWCR_MATCH_PROCESS		102
#define	AMFI_LWCR_RESULT_OFF		0x30	/* result pointer in arg */
#define	AMFI_LWCR_RESULT_SIZE_OFF	0x38	/* its size, a u32 */
#define	SANDBOX_APPLY			0
#define	SANDBOX_APPLY_BUILTIN		1
#define	SANDBOX_CHECK			2
#define	SANDBOX_CONTAINER_PATH		4
#define	SANDBOX_EXT_ISSUE		5
#define	SANDBOX_EXT_CONSUME		6
#define	SANDBOX_EXT_RELEASE		7
#define	SANDBOX_PASSTHROUGH_ACCESS	12
#define	D_O_ACCMODE			0x3	/* Darwin's O_RDONLY/O_WRONLY/O_RDWR */
#define	SANDBOX_BUILTIN_QUERY		22
#define	SANDBOX_PATTERN_SET		31
#define	SANDBOX_STATE_FLAG_ENABLE	65
#define	SANDBOX_ROOTLESS_PROTECT_DIR	261
#define	SANDBOX_ROOTLESS_CHECK_DIR	264
#define	SANDBOX_PRIVACY_ENABLE		75
#define	SANDBOX_PRIVACY_DISABLE		76
/*
 * As the kernel gets them: libsystem_sandbox's sandbox_check_common()
 * translates sandbox_check()'s own numbers (there a global name is 2).
 */
#define	SANDBOX_FILTER_PATH		1	/* a path string */
#define	SANDBOX_FILTER_GLOBAL_NAME	6	/* a Mach service's name */
#define	SANDBOX_FILTER_VNODE		0xf0	/* a descriptor or a path */
#define	SANDBOX_PROFILE_MAX		(64 * 1024 * 1024)
#define	QTN_PROC_GET_SELF		84
#define	QTN_PROC_GET_PID		85
#define	QTN_PROC_APPLY			87
#define	QTN_RESP_GET_PID		180
#define	QTN_RESP_SET_PID		181
#define	QTN_RESP_GET_TOKEN		182
#define	QTN_RESP_SET_TOKEN_SELF		183
#define	QTN_RESP_SET_TOKEN_CALLER	184
#define	QTN_RESP_SET_CALLER_SELF	185
#define	QTN_RESP_SET_HOSTED_PATH	186
#define	QTN_RESP_SET_HOSTED_TEAM	187

/*
 * rootless.conf's exceptions in the system's tree: "*" (class NULL), not
 * protected; a storage class, protected but for a process entitled
 * com.apple.rootless.storage.<class> (mobileassetd for the assets, which
 * nsurlsessiond downloads for it only after asking: "not allowed to create
 * /System/Library/AssetsV2/downloadDir/...", and no asset came).
 */
static const struct {
	const char	*path;
	const char	*class;
} darwin_sip_except[] = {
	{ "/System/Library/Assets", "MobileAsset" },
	{ "/System/Library/AssetsV2", "MobileAsset" },
	{ "/System/Library/Caches", NULL },
	{ "/System/Library/Caches/com.apple.kext.caches",
	    "KernelExtensionManagement" },
	{ "/System/Library/PreinstalledAssets", "MobileAsset" },
	{ "/System/Library/PreinstalledAssetsV2", "MobileAsset" },
	{ "/System/Library/Speech", NULL },
};

#define	DARWIN_DATA_VOLUME	"/System/Volumes/Data"

/*
 * Whether path (as the process sees it) is protected by SIP for p (NULL:
 * no process's entitlements count), after rootless.conf's main entries:
 * the system, its tools and libraries, Apple's /Library/Apple, not
 * /usr/local; and its exceptions above.  A path on the Data volume counts
 * by its path there ("/System/Volumes/Data/Library/Apple/x" is
 * "/Library/Apple/x"), as rootless.conf's entries are per volume; a
 * "/.nofollow" prefix (see darwin_sysvec.c) is passed over.
 */
static bool
darwin_sip_path(const char *path, struct proc *p)
{
	static const char *const prot[] = {
		"/System/", "/bin/", "/sbin/", "/usr/", "/Library/Apple/",
		"/private/var/db/dyld/",
	};
	char key[96];
	size_t len, best = 0;
	u_int i, which = 0;

	if (strncmp(path, "/.nofollow/", 11) == 0)
		path += 10;
	if (strncmp(path, DARWIN_DATA_VOLUME "/",
	    sizeof(DARWIN_DATA_VOLUME)) == 0)
		path += sizeof(DARWIN_DATA_VOLUME) - 1;
	if (strncmp(path, "/usr/local/", 11) == 0)
		return (false);
	for (i = 0; i < nitems(prot); i++)
		if (strncmp(path, prot[i], strlen(prot[i])) == 0)
			break;
	if (i == nitems(prot))
		return (false);
	/* the longest exception that holds the path */
	for (i = 0; i < nitems(darwin_sip_except); i++) {
		len = strlen(darwin_sip_except[i].path);
		if (len > best &&
		    strncmp(path, darwin_sip_except[i].path, len) == 0 &&
		    (path[len] == '/' || path[len] == '\0')) {
			best = len;
			which = i;
		}
	}
	if (best == 0)
		return (true);
	if (darwin_sip_except[which].class == NULL)
		return (false);
	if (p == NULL)
		return (true);
	snprintf(key, sizeof(key), "com.apple.rootless.storage.%s",
	    darwin_sip_except[which].class);
	return (!darwin_cs_entitled(p, key));
}

/*
 * The file named by arg, a descriptor or a path pointer: SIP-protected for
 * p (see darwin_sip_path)?
 */
static bool
darwin_sip_protected(struct thread *td, uint64_t arg, struct proc *p)
{
	struct nameidata nd;
	struct file *fp;
	struct vnode *vp;
	char *path, *freepath, *upath;
	bool prot = false;

	if (arg < 0x100000000ULL) {		/* below __PAGEZERO: an fd */
		if (getvnode(td, (int)arg, &cap_no_rights, &fp) != 0)
			return (false);
		vp = fp->f_vnode;
		vref(vp);
		fdrop(fp, td);
	} else {
		NDINIT(&nd, LOOKUP, FOLLOW, UIO_USERSPACE, (const char *)arg);
		if (namei(&nd) != 0) {
			/* not there (yet): by the name as given */
			upath = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
			if (copyinstr((const char *)arg, upath, MAXPATHLEN,
			    NULL) == 0)
				prot = darwin_sip_path(upath, p);
			free(upath, M_TEMP);
			return (prot);
		}
		NDFREE_PNBUF(&nd);
		vp = nd.ni_vp;
	}
	if (vn_fullpath(vp, &path, &freepath) == 0) {
		prot = darwin_sip_path(darwin_path_view(path), p);
		free(freepath, M_TEMP);
	}
	vrele(vp);
	return (prot);
}

static struct proc *darwin_resp_proc(struct thread *, pid_t);

/*
 * __mac_syscall("Sandbox", 2, arg): see above.  With no operation it asks
 * whether the process is sandboxed at all (sandbox_check(pid, NULL, 0)), 1
 * when a profile was applied to it (calls 0 and 1, not enforced): libxpc's
 * xpc_main traps in an app extension that isn't (_xpc_objc_main's brk), and
 * every ExtensionKit extension (the wallpapers, the speech synthesizers)
 * died at its start.
 */
static int
darwin_sandbox_check(struct thread *td, void *uarg)
{
	struct proc *p;
	uint64_t a[8], denied = 0;
	char name[64], op[64];
	bool wifi;
	int error;

	if ((error = copyin(uarg, a, sizeof(a))) != 0)
		return (error);
	if (a[2] == 0) {
		if ((p = darwin_resp_proc(td, (pid_t)a[1])) == NULL)
			return (ESRCH);
		_PHOLD(p);
		PROC_UNLOCK(p);
		denied = darwin_pdata_sandboxed(p, 0) ? 1 : 0;
		PRELE(p);
		return (copyout(&denied, (void *)(uintptr_t)a[0],
		    sizeof(denied)));
	}
	if (copyinstr((void *)(uintptr_t)a[2], op, sizeof(op), NULL) != 0)
		op[0] = '\0';
	if (strcmp(op, "mach-lookup") == 0 &&
	    a[3] == SANDBOX_FILTER_GLOBAL_NAME && a[4] != 0) {
		/* launchd, for a sandboxed client: see above */
		if (copyinstr((void *)(uintptr_t)a[4], name, sizeof(name),
		    NULL) != 0)
			name[0] = '\0';
		wifi = strcmp(name, "com.apple.private.corewifi-xpc") == 0;
		if ((wifi ||
		    strcmp(name, "com.apple.OSIntelligence.charging") == 0) &&
		    (p = darwin_resp_proc(td, (pid_t)a[1])) != NULL) {
			_PHOLD(p);
			PROC_UNLOCK(p);
			denied = darwin_pdata_sandboxed(p, 0) && (!wifi ||
			    (darwin_cs_entitled(p,
			    "com.apple.security.app-sandbox") &&
			    !darwin_cs_entitled(p,
			    "com.apple.private.corewifi"))) ? 1 : 0;
			PRELE(p);
		}
	} else if (strncmp(op, "file-write", 10) == 0 &&
	    (a[3] == SANDBOX_FILTER_VNODE || a[3] == SANDBOX_FILTER_PATH)) {
		/* for the process asked about: its storage entitlements */
		if ((p = darwin_resp_proc(td, (pid_t)a[1])) != NULL) {
			_PHOLD(p);
			PROC_UNLOCK(p);
		}
		denied = darwin_sip_protected(td, a[4], p);
		if (p != NULL)
			PRELE(p);
	}
	return (copyout(&denied, (void *)(uintptr_t)a[0], sizeof(denied)));
}

/*
 * __mac_syscall("Sandbox", 12, arg): sandbox_passthrough_access(fd, oflags)
 * (see above).
 */
static int
darwin_sandbox_passthrough(struct thread *td, void *uarg)
{
	struct file *fp;
	uint64_t a[2];
	int error, fd;

	if ((error = copyin(uarg, a, sizeof(a))) != 0)
		return (error);
	fd = (int)a[0];
	if (fd < 0)
		return (EBADF);
	if ((error = getvnode(td, fd, &cap_no_rights, &fp)) != 0)
		return (error);
	fdrop(fp, td);
	if ((a[1] & D_O_ACCMODE) != 0 &&
	    darwin_sip_protected(td, fd, td->td_proc))
		return (EPERM);
	return (0);
}

static struct proc *darwin_resp_proc(struct thread *, pid_t);

/* __mac_syscall("Sandbox", 0, arg): see above. */
static int
darwin_sandbox_apply(struct thread *td, void *uarg)
{
	uint64_t a[4];
	char *container;
	int error;

	if ((error = copyin(uarg, a, sizeof(a))) != 0)
		return (error);
	if (a[0] == 0 || a[1] == 0 || a[1] > SANDBOX_PROFILE_MAX)
		return (EINVAL);
	DARWIN_DPRINTF("pid %d: sandbox profile (%ju bytes) not enforced\n",
	    td->td_proc->p_pid, (uintmax_t)a[1]);
	darwin_pdata_sandboxed(td->td_proc, 1);
	/* its container, kept (call 4) */
	if (a[2] != 0 && a[3] > 1 && a[3] <= MAXPATHLEN) {
		container = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
		if (copyinstr((void *)(uintptr_t)a[2], container, MAXPATHLEN,
		    NULL) == 0 && container[0] == '/')
			darwin_pdata_container(td->td_proc, 1, container, 0);
		free(container, M_TEMP);
	}
	return (0);
}

/*
 * __mac_syscall("Sandbox", 4, arg): sandbox_container_path_for_pid() and
 * _for_audit_token().  arg points at { pid; pid version (by token); buffer;
 * its size; 1 by token, else 0 } (macOS 27's libsystem_sandbox): the
 * container the process's sandbox was applied with (call 0), with its NUL.
 */
static int
darwin_sandbox_container(struct thread *td, void *uarg)
{
	struct proc *p;
	uint64_t a[5];
	char *path;
	size_t len;
	int error;

	if ((error = copyin(uarg, a, sizeof(a))) != 0)
		return (error);
	if ((p = darwin_resp_proc(td, (pid_t)a[0])) == NULL)
		return (ESRCH);
	if (a[4] != 0 && (uint32_t)a[1] != (uint32_t)mach_proc_idversion(p)) {
		PROC_UNLOCK(p);
		return (ESRCH);
	}
	_PHOLD(p);
	PROC_UNLOCK(p);
	path = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
	darwin_pdata_container(p, 0, path, MAXPATHLEN);
	PRELE(p);
	len = strlen(path) + 1;
	if (len == 1)
		error = D_ENOPOLICY;	/* no container: as before it was kept */
	else if (a[2] == 0 || a[3] < len)
		error = ERANGE;
	else
		error = copyout(path, (void *)(uintptr_t)a[2], len);
	free(path, M_TEMP);
	return (error);
}

/*
 * __mac_syscall("Sandbox", 1 or 22, arg): apply, or ask for, a built-in
 * profile; arg starts with its name.  See above.
 */
static int
darwin_sandbox_builtin(struct thread *td, int call, void *uarg)
{
	uint64_t name;
	char buf[128];
	int error;

	if ((error = copyin(uarg, &name, sizeof(name))) != 0)
		return (error);
	if (name == 0)
		return (EINVAL);
	error = copyinstr((void *)(uintptr_t)name, buf, sizeof(buf), NULL);
	if (error != 0)
		return (error == ENAMETOOLONG ? EINVAL : error);
	if (call == SANDBOX_APPLY_BUILTIN) {
		DARWIN_DPRINTF("pid %d: built-in sandbox profile \"%s\" not "
		    "enforced\n", td->td_proc->p_pid, buf);
		darwin_pdata_sandboxed(td->td_proc, 1);
	}
	return (0);
}

/*
 * __mac_syscall("Sandbox", 5, arg): issue an extension token.  arg points
 * at { class; type (0 file, then mach, iokit, generic, ...); value (a path,
 * a service name, ...); flags; out, the caller's buffer (libsandbox's is
 * 16368 bytes); pid; a word }, read from macOS 27's libsystem_sandbox
 * (sandbox_extension_issue_*).  The token, NUL-terminated in out, has
 * xnu's form (semicolon-separated: an HMAC, flags, the class with its
 * length, the file's device and inode, the type, the value), here with
 * a random HMAC and no file identity: nothing checks it, as nothing
 * enforces a profile.  Only a file's extension must have a value: a
 * generic one (sandbox_extension_issue_generic(class, flags)) has none, and
 * with EINVAL for it tccd refused Contacts and Photos to every program
 * ("Failed to issue Sandbox Extension for kTCCServicePhotos").
 */
static int
darwin_sandbox_ext_issue(struct thread *td __unused, void *uarg)
{
	uint64_t a[7];
	uint8_t mac[32];
	char class[128], *value, *tok, *p;
	size_t len;
	int error, i;

	if ((error = copyin(uarg, a, sizeof(a))) != 0)
		return (error);
	if (a[0] == 0 || a[4] == 0 || (a[2] == 0 && (a[1] & 0xff) == 0))
		return (EINVAL);
	error = copyinstr((void *)(uintptr_t)a[0], class, sizeof(class), NULL);
	if (error != 0)
		return (error == ENAMETOOLONG ? EINVAL : error);
	value = malloc(MAXPATHLEN, M_TEMP, M_WAITOK);
	tok = malloc(MAXPATHLEN + 256, M_TEMP, M_WAITOK);
	value[0] = '\0';
	if (a[2] != 0)
		error = copyinstr((void *)(uintptr_t)a[2], value, MAXPATHLEN,
		    NULL);
	if (error == 0) {
		arc4random_buf(mac, sizeof(mac));
		p = tok;
		for (i = 0; i < (int)sizeof(mac); i++, p += 2)
			snprintf(p, 3, "%02x", mac[i]);
		snprintf(p, MAXPATHLEN + 256 - (p - tok),
		    ";%02x;00000000;00000000;00000000;%016zx;%s;01;"
		    "00000000;0000000000000000;%02x;%s",
		    (u_int)(a[3] & 0xff), strlen(class), class,
		    (u_int)(a[1] & 0xff), value);
		len = strlen(tok) + 1;
		error = copyout(tok, (void *)(uintptr_t)a[4], len);
	} else if (error == ENAMETOOLONG)
		error = EINVAL;
	free(tok, M_TEMP);
	free(value, M_TEMP);
	return (error);
}

/*
 * __mac_syscall("Sandbox", 6, arg): consume a token: arg points at
 * { token; its length + 1; int64_t *handle }; a new handle comes back.
 * Call 7 releases { handle }.  Nothing is granted or taken away (no
 * profile is enforced); the handles only need to be distinct and
 * positive, as xnu's.
 */
static int
darwin_sandbox_ext_consume(struct thread *td __unused, void *uarg)
{
	static uint64_t next_handle;
	uint64_t a[3];
	int64_t handle;
	int error;

	if ((error = copyin(uarg, a, sizeof(a))) != 0)
		return (error);
	if (a[0] == 0 || a[1] == 0 || a[2] == 0)
		return (EINVAL);
	handle = (int64_t)atomic_fetchadd_64(&next_handle, 1) + 1;
	return (copyout(&handle, (void *)(uintptr_t)a[2], sizeof(handle)));
}

/*
 * __mac_syscall("Sandbox", 75, 76, 261 or 264, arg): see above.  arg's
 * first word is a directory descriptor (all 75 and 76 have).
 */
static int
darwin_sandbox_dir(struct thread *td, int call, void *uarg)
{
	struct file *fp;
	struct vattr va;
	struct vnode *vp;
	uint64_t a[2], dev, fd, ino;
	char class[64];
	int error;

	if ((error = copyin(uarg, &fd, sizeof(fd))) != 0)
		return (error);
	if ((error = getvnode(td, (int)fd, &cap_no_rights, &fp)) != 0)
		return (error);
	vp = fp->f_vnode;
	if (vp->v_type != VDIR)
		error = ENOTDIR;
	else if (call == SANDBOX_ROOTLESS_PROTECT_DIR &&
	    copyin(uarg, a, sizeof(a)) == 0 && a[1] != 0 &&
	    copyinstr((void *)(uintptr_t)a[1], class, sizeof(class),
	    NULL) == 0 && strcmp(class, "shortcuts_sandbox_profile") == 0) {
		vn_lock(vp, LK_SHARED | LK_RETRY);
		error = VOP_GETATTR(vp, &va, td->td_ucred);
		VOP_UNLOCK(vp);
		if (error == 0) {
			dev = va.va_fsid;
			ino = va.va_fileid;
			darwin_pdata_vault(td->td_proc, 1, &dev, &ino);
		}
	}
	fdrop(fp, td);
	return (error);
}

/* __mac_syscall("Quarantine", 87, arg): see above. */
static int
darwin_qtn_proc_apply(struct thread *td, void *uarg)
{
	uint64_t a[9];
	struct proc *p;
	pid_t pid;
	int error;

	if ((error = copyin(uarg, a, sizeof(a))) != 0)
		return (error);
	pid = (pid_t)a[0];
	if (pid != 0 && pid != darwin_apple_pid(td->td_proc)) {
		/* one it can see: not outside its jail */
		if (pget(darwin_apple_pid_in(td, pid), PGET_CANSEE, &p) != 0)
			return (ESRCH);
		PROC_UNLOCK(p);
		if (td->td_ucred->cr_uid != 0)
			return (EPERM);
	}
	return (0);
}

/*
 * __mac_syscall("Quarantine", 84 or 85, arg): a process's quarantine
 * information (qtn_proc_init_with_pid(): 84 for the caller, 85 for the
 * pid in arg, which points at { length out; identifier buffer; length
 * out; metadata buffer; length out; tracking buffer; flags out; pid }).
 * No process is quarantined here (call 87 tags nothing), so the answer
 * is ENOATTR, which libquarantine takes as "not quarantined"; ENOPOLICY
 * made nsurlsessiond_privileged exit ("Failed to enable quarantine").
 */
static int
darwin_qtn_proc_get(struct thread *td, int call, void *uarg)
{
	uint64_t a[8];
	struct proc *p;
	pid_t pid;
	int error;

	if ((error = copyin(uarg, a, sizeof(a))) != 0)
		return (error);
	pid = (pid_t)a[7];
	if (call == QTN_PROC_GET_PID && pid != 0 &&
	    pid != darwin_apple_pid(td->td_proc)) {
		if (pget(darwin_apple_pid_in(td, pid), PGET_CANSEE, &p) != 0)
			return (ESRCH);
		PROC_UNLOCK(p);
	}
	return (ENOATTR);
}

/*
 * The process pid names for td (0: td's own), held, or NULL; another
 * process only as one td can see.
 */
static struct proc *
darwin_resp_proc(struct thread *td, pid_t pid)
{
	struct proc *p;

	if (pid == 0 || pid == darwin_apple_pid(td->td_proc)) {
		PROC_LOCK(td->td_proc);
		return (td->td_proc);
	}
	/* callers hold it, which an exiting process no longer waits for */
	if (pget(darwin_apple_pid_in(td, pid), PGET_CANSEE | PGET_NOTWEXIT,
	    &p) != 0)
		return (NULL);
	return (p);
}

/* __mac_syscall("Quarantine", 180, 181 or 183, arg): see above. */
static int
darwin_responsibility(struct thread *td, int call, void *uarg)
{
	struct proc *p, *rp;
	uint64_t a[3], uid, out;
	pid_t rpid;
	int error;

	if ((error = copyin(uarg, a, call == QTN_RESP_GET_PID ? sizeof(a) :
	    2 * sizeof(a[0]))) != 0)
		return (error);
	if (call == QTN_RESP_GET_PID) {
		if ((p = darwin_resp_proc(td, (pid_t)a[0])) == NULL)
			return (ESRCH);
		_PHOLD(p);
		PROC_UNLOCK(p);
		darwin_pdata_responsible(p, 0, &rpid, &uid);
		rp = NULL;
		if (rpid != 0 && (rp = pfind(rpid)) != NULL) {
			/* the same process, not a reused pid */
			if (mach_proc_uniqueid(rp) != uid) {
				PROC_UNLOCK(rp);
				rp = NULL;
			} else {
				out = darwin_apple_pid(rp);
				PROC_UNLOCK(rp);
			}
		}
		if (rp == NULL) {
			out = darwin_apple_pid(p);
			uid = mach_proc_uniqueid(p);
		}
		PRELE(p);
		if (a[1] != 0 && (error = copyout(&out,
		    (void *)(uintptr_t)a[1], sizeof(out))) != 0)
			return (error);
		if (a[2] != 0)
			error = copyout(&uid, (void *)(uintptr_t)a[2],
			    sizeof(uid));
		return (error);
	}
	/* 181: { pid, responsible }; 183: { responsible, its version } */
	if (call == QTN_RESP_SET_PID) {
		if ((p = darwin_resp_proc(td, (pid_t)a[0])) == NULL)
			return (ESRCH);
		if (p != td->td_proc && td->td_ucred->cr_uid != 0) {
			PROC_UNLOCK(p);
			return (EPERM);
		}
		rpid = (pid_t)a[1];
	} else {
		p = td->td_proc;
		PROC_LOCK(p);
		rpid = (pid_t)a[0];
	}
	_PHOLD(p);
	PROC_UNLOCK(p);
	if ((rp = darwin_resp_proc(td, rpid)) == NULL) {
		PRELE(p);
		return (ESRCH);
	}
	rpid = rp->p_pid;
	uid = mach_proc_uniqueid(rp);
	PROC_UNLOCK(rp);
	if (rp == p)
		rpid = 0, uid = 0;	/* itself */
	darwin_pdata_responsible(p, 1, &rpid, &uid);
	PRELE(p);
	return (0);
}

/*
 * __mac_syscall("Quarantine", 182, arg): libquarantine's
 * responsibility_get_responsible_audit_token_for_audit_token().  arg
 * points at { pid; pid version (the token's val[5] and val[7]);
 * audit_token_t *out; u64 *; ... } (read from macOS 27's libquarantine):
 * the audit token of the process responsible for that one, the process's
 * own when none was set.  tccd asks for every request ("Failed to create
 * attribution chain" and the request refused when it fails), so with
 * ENOPOLICY here nothing TCC guards was ever allowed: Accessibility, Apple
 * events, posted events.  The token is mach.ko's
 * (mach_audit_token_from_cred's layout).  The fourth word is left as it
 * is.
 */
static int
darwin_responsibility_token(struct thread *td, void *uarg)
{
	struct proc *p, *rp;
	struct ucred *cred;
	uint64_t a[3], uid;
	uint32_t tok[8];
	pid_t rpid;
	int error;

	if ((error = copyin(uarg, a, sizeof(a))) != 0)
		return (error);
	if ((p = darwin_resp_proc(td, (pid_t)a[0])) == NULL)
		return (ESRCH);
	if ((uint32_t)a[1] != (uint32_t)mach_proc_idversion(p)) {
		PROC_UNLOCK(p);
		return (ESRCH);
	}
	_PHOLD(p);
	PROC_UNLOCK(p);
	darwin_pdata_responsible(p, 0, &rpid, &uid);
	rp = NULL;
	if (rpid != 0 && (rp = pfind(rpid)) != NULL &&
	    mach_proc_uniqueid(rp) != uid) {
		/* a reused pid */
		PROC_UNLOCK(rp);
		rp = NULL;
	}
	if (rp == NULL) {
		rp = p;
		PROC_LOCK(rp);
	}
	cred = crhold(rp->p_ucred);
	tok[5] = darwin_apple_pid(rp);
	tok[7] = (uint32_t)mach_proc_idversion(rp);
	PROC_UNLOCK(rp);
	PRELE(p);
	tok[0] = cred->cr_audit.ai_auid;
	tok[1] = cred->cr_uid;
	tok[2] = cred->cr_gid;
	tok[3] = cred->cr_ruid;
	tok[4] = cred->cr_rgid;
	tok[6] = cred->cr_audit.ai_asid;
	crfree(cred);
	if (a[2] == 0)
		return (0);
	return (copyout(tok, (void *)(uintptr_t)a[2], sizeof(tok)));
}

int
darwin_mac_syscall(struct thread *td, void *argp)
{
	register_t *a = argp;
	char policy[32];
	int call = (int)a[1], error;

	error = copyinstr((void *)a[0], policy, sizeof(policy), NULL);
	if (error != 0)
		return (error == ENAMETOOLONG ? D_ENOPOLICY : error);
	if (strcmp(policy, "FreeBSD.inotify") == 0)
		return (darwin_host_inotify(td, call, (void *)a[2]));
	if (strcmp(policy, "AMFI") == 0 &&
	    call == AMFI_CHECK_DYLD_POLICY_SELF) {
		uint64_t args[2], out = AMFI_DYLD_OUTPUT_PERMISSIVE;

		error = copyin((void *)a[2], args, sizeof(args));
		if (error != 0)
			return (error);
		return (copyout(&out, (void *)(uintptr_t)args[1], sizeof(out)));
	}
	if (strcmp(policy, "AMFI") == 0 && call == AMFI_LWCR_MATCH_PROCESS) {
		uint64_t res;
		uint32_t size, code = 0;	/* AICMR_MATCH */

		error = copyin((char *)a[2] + AMFI_LWCR_RESULT_OFF, &res,
		    sizeof(res));
		if (error == 0)
			error = copyin((char *)a[2] + AMFI_LWCR_RESULT_SIZE_OFF,
			    &size, sizeof(size));
		if (error != 0)
			return (error);
		if (size < sizeof(code))
			return (EINVAL);
		return (copyout(&code, (void *)(uintptr_t)res, sizeof(code)));
	}
	if (strcmp(policy, "Sandbox") == 0 && call == SANDBOX_CHECK)
		return (darwin_sandbox_check(td, (void *)a[2]));
	if (strcmp(policy, "Sandbox") == 0 && call == SANDBOX_APPLY)
		return (darwin_sandbox_apply(td, (void *)a[2]));
	if (strcmp(policy, "Sandbox") == 0 && call == SANDBOX_CONTAINER_PATH)
		return (darwin_sandbox_container(td, (void *)a[2]));
	if (strcmp(policy, "Sandbox") == 0 && (call == SANDBOX_APPLY_BUILTIN ||
	    call == SANDBOX_BUILTIN_QUERY))
		return (darwin_sandbox_builtin(td, call, (void *)a[2]));
	if (strcmp(policy, "Sandbox") == 0 && call == SANDBOX_EXT_ISSUE)
		return (darwin_sandbox_ext_issue(td, (void *)a[2]));
	if (strcmp(policy, "Sandbox") == 0 && call == SANDBOX_EXT_CONSUME)
		return (darwin_sandbox_ext_consume(td, (void *)a[2]));
	if (strcmp(policy, "Sandbox") == 0 && (call == SANDBOX_EXT_RELEASE ||
	    call == SANDBOX_PATTERN_SET))
		return (0);
	/*
	 * sandbox_enable_state_flag(name, token): arg is { pid, pidversion,
	 * name }; true when this returns 0.  It moves the process's profile
	 * to the rules for that state; no profile is enforced here, so there
	 * is nothing to move.  BlastDoor's services (IDSBlastDoorService)
	 * call it after launch and trap when it fails ("failed to enter post
	 * launch sandbox state").
	 */
	if (strcmp(policy, "Sandbox") == 0 && call == SANDBOX_STATE_FLAG_ENABLE) {
		uint64_t sf[3];
		char name[64];

		if ((error = copyin((void *)a[2], sf, sizeof(sf))) != 0)
			return (error);
		error = copyinstr((void *)(uintptr_t)sf[2], name, sizeof(name),
		    NULL);
		return (error == ENAMETOOLONG ? 0 : error);
	}
	if (strcmp(policy, "Sandbox") == 0 && call == SANDBOX_PASSTHROUGH_ACCESS)
		return (darwin_sandbox_passthrough(td, (void *)a[2]));
	if (strcmp(policy, "Sandbox") == 0 && (call ==
	    SANDBOX_ROOTLESS_PROTECT_DIR || call == SANDBOX_ROOTLESS_CHECK_DIR ||
	    call == SANDBOX_PRIVACY_ENABLE || call == SANDBOX_PRIVACY_DISABLE))
		return (darwin_sandbox_dir(td, call, (void *)a[2]));
	if (strcmp(policy, "Quarantine") == 0 && call == QTN_PROC_APPLY)
		return (darwin_qtn_proc_apply(td, (void *)a[2]));
	if (strcmp(policy, "Quarantine") == 0 && (call == QTN_PROC_GET_SELF ||
	    call == QTN_PROC_GET_PID))
		return (darwin_qtn_proc_get(td, call, (void *)a[2]));
	if (strcmp(policy, "Quarantine") == 0 && (call == QTN_RESP_GET_PID ||
	    call == QTN_RESP_SET_PID || call == QTN_RESP_SET_TOKEN_SELF))
		return (darwin_responsibility(td, call, (void *)a[2]));
	if (strcmp(policy, "Quarantine") == 0 && call == QTN_RESP_GET_TOKEN)
		return (darwin_responsibility_token(td, (void *)a[2]));
	if (strcmp(policy, "Quarantine") == 0 &&
	    (call == QTN_RESP_SET_TOKEN_CALLER ||
	    call == QTN_RESP_SET_CALLER_SELF ||
	    call == QTN_RESP_SET_HOSTED_PATH ||
	    call == QTN_RESP_SET_HOSTED_TEAM))
		return (0);
	DARWIN_DPRINTF("pid %d (%s): __mac_syscall(\"%s\", %d) not "
	    "supported\n", td->td_proc->p_pid, td->td_proc->p_comm, policy,
	    call);
	return (D_ENOPOLICY);
}
