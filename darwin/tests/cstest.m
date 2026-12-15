/*
 * cstest: code-signing status (darwin.ko reads LC_CODE_SIGNATURE at exec
 * and answers csops from it, as xnu does), and Security's view of it:
 * SecCodeCheckValidity on itself, the cdhash matching the file's.
 * Built twice by cstest.sh: cstest (ld64.lld's ad-hoc signature) and
 * cstest-unsigned (-no_adhoc_codesign), which it runs to check that side.
 */
#include <Security/Security.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);

#define	CS_OPS_STATUS		0
#define	CS_OPS_MARKINVALID	1
#define	CS_OPS_MARKKILL		3
#define	CS_OPS_CDHASH		5
#define	CS_OPS_PIDOFFSET	6
#define	CS_OPS_ENTITLEMENTS_BLOB 7
#define	CS_OPS_SET_STATUS	9
#define	CS_OPS_BLOB		10
#define	CS_OPS_IDENTITY		11
#define	CS_OPS_TEAMID		14
#define	CS_OPS_DER_ENTITLEMENTS_BLOB 16
#define	CS_OPS_VALIDATION_CATEGORY 17	/* secinitd's (AppSandbox) */

#define	CS_VALID		0x00000001
#define	CS_ADHOC		0x00000002
#define	CS_KILL			0x00000200
#define	CS_LINKER_SIGNED	0x00020000
#define	CS_SIGNED		0x20000000
#define	EBADEXEC_DARWIN		85

static int passed, failed;

static void
expect(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (ok)
		passed++;
	else
		failed++;
}

static uint32_t
be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]);
}

static uint32_t
status(pid_t pid)
{
	uint32_t st = 0xdeadbeef;

	if (csops(pid, CS_OPS_STATUS, &st, sizeof(st)) != 0)
		return (0xdeadbeef);
	return (st);
}

/* What Security reads from the file: identifier and cdhash. */
static int
static_info(const char *path, char *ident, size_t identlen, uint8_t cdhash[20])
{
	CFURLRef url;
	SecStaticCodeRef sc = NULL;
	CFDictionaryRef info = NULL;
	CFDataRef unique;
	CFStringRef id;
	int ok = 0;

	url = CFURLCreateFromFileSystemRepresentation(NULL,
	    (const UInt8 *)path, strlen(path), false);
	if (SecStaticCodeCreateWithPath(url, kSecCSDefaultFlags, &sc) == 0 &&
	    SecCodeCopySigningInformation(sc, kSecCSSigningInformation,
	    &info) == 0) {
		unique = CFDictionaryGetValue(info, kSecCodeInfoUnique);
		id = CFDictionaryGetValue(info, kSecCodeInfoIdentifier);
		if (unique != NULL && CFDataGetLength(unique) == 20 &&
		    id != NULL && CFStringGetCString(id, ident, identlen,
		    kCFStringEncodingUTF8)) {
			memcpy(cdhash, CFDataGetBytePtr(unique), 20);
			ok = 1;
		}
	}
	if (info != NULL)
		CFRelease(info);
	if (sc != NULL)
		CFRelease(sc);
	CFRelease(url);
	return (ok);
}

static void
signed_checks(const char *self)
{
	uint8_t hash[20], fhash[20], hdr[8], *blob;
	char ident[256], fident[256];
	SecCodeRef code = NULL;
	SecRequirementRef req = NULL;
	OSStatus os;
	uint32_t st, len;
	int64_t off = -1;
	int r;

	st = status(0);
	/* kern_exec.c's mask keeps CS_LINKER_SIGNED but not CS_ADHOC */
	expect(st == (CS_VALID | CS_SIGNED | CS_LINKER_SIGNED),
	    "STATUS: valid, signed, linker-signed (no CS_ADHOC, as xnu)");
	expect(status(getpid()) == st, "STATUS by pid: the same");

	errno = 0;
	r = csops(0, CS_OPS_CDHASH, hash, 19);
	expect(r == -1 && errno == EINVAL, "CDHASH with 19 bytes: EINVAL");
	r = csops(0, CS_OPS_CDHASH, hash, sizeof(hash));
	expect(r == 0, "CDHASH");
	r = static_info(self, fident, sizeof(fident), fhash);
	expect(r && memcmp(hash, fhash, 20) == 0,
	    "the cdhash is Security's for the file");

	r = csops(0, CS_OPS_IDENTITY, ident, sizeof(ident));
	len = be32((uint8_t *)ident + 4);
	expect(r == 0 && be32((uint8_t *)ident) == 0 &&
	    len == 8 + strlen(ident + 8) + 1 && strcmp(ident + 8, fident) == 0,
	    "IDENTITY: header + the file's identifier");
	errno = 0;
	r = csops(0, CS_OPS_IDENTITY, hdr, 4);
	expect(r == -1 && errno == ERANGE, "IDENTITY in 4 bytes: ERANGE");
	errno = 0;
	r = csops(0, CS_OPS_TEAMID, ident, sizeof(ident));
	expect(r == -1 && errno == ENOENT, "TEAMID: ENOENT (ad-hoc)");

	errno = 0;
	r = csops(0, CS_OPS_BLOB, hdr, sizeof(hdr));
	len = be32(hdr + 4);
	expect(r == -1 && errno == ERANGE && len > 8,
	    "BLOB in 8 bytes: ERANGE, the length in the header");
	blob = malloc(len);
	r = csops(0, CS_OPS_BLOB, blob, len);
	expect(r == 0 && be32(blob) == 0xfade0cc0,
	    "BLOB: the embedded signature");
	free(blob);
	memset(hdr, 0x55, sizeof(hdr));
	r = csops(0, CS_OPS_ENTITLEMENTS_BLOB, hdr, sizeof(hdr));
	expect(r == 0 && be32(hdr) == 0 && be32(hdr + 4) == 0,
	    "ENTITLEMENTS_BLOB: none, a zero header");
	memset(hdr, 0x55, sizeof(hdr));
	r = csops(0, CS_OPS_DER_ENTITLEMENTS_BLOB, hdr, sizeof(hdr));
	expect(r == 0 && be32(hdr) == 0x55555555,
	    "DER_ENTITLEMENTS_BLOB: none, 0 and nothing copied");
	r = csops(0, CS_OPS_PIDOFFSET, &off, sizeof(off));
	expect(r == 0 && off == 0, "PIDOFFSET: 0 (thin file)");
	{
		uint32_t cat = 0x55;

		r = csops(0, CS_OPS_VALIDATION_CATEGORY, &cat, sizeof(cat));
		expect(r == 0 && cat == 10,
		    "VALIDATION_CATEGORY: none (10), signed outside the Apple "
		    "root");
		r = csops(0, CS_OPS_VALIDATION_CATEGORY, &cat, 2);
		expect(r == -1 && errno == EINVAL,
		    "VALIDATION_CATEGORY into 2 bytes: EINVAL");
	}

	os = SecCodeCopySelf(kSecCSDefaultFlags, &code);
	expect(os == 0, "SecCodeCopySelf");
	if (os == 0) {
		os = SecCodeCheckValidity(code, kSecCSDefaultFlags, NULL);
		printf("  SecCodeCheckValidity: %d\n", (int)os);
		expect(os == 0, "SecCodeCheckValidity(self)");
		os = SecCodeCopyDesignatedRequirement(code, kSecCSDefaultFlags,
		    &req);
		expect(os == 0 && SecCodeCheckValidity(code, kSecCSDefaultFlags,
		    req) == 0, "it meets its designated requirement");
		if (req != NULL)
			CFRelease(req);
		CFRelease(code);
	}
}

/* A child changes its own flags; returns its wait status. */
static int
child(int what)
{
	uint32_t st;
	char buf[64];
	pid_t pid;
	int ws;

	if ((pid = fork()) == 0) {
		switch (what) {
		case 0:	/* inherits the parent's flags */
			_exit(status(0) == status(getppid()) ? 0 : 1);
		case 1:	/* invalid: still signed, no identity */
			if (csops(0, CS_OPS_MARKINVALID, NULL, 0) != 0)
				_exit(2);
			st = status(0);
			if ((st & CS_VALID) || !(st & CS_SIGNED))
				_exit(3);
			errno = 0;
			if (csops(0, CS_OPS_IDENTITY, buf, sizeof(buf)) == 0 ||
			    errno != EINVAL)
				_exit(4);
			st = CS_KILL;
			if (csops(0, CS_OPS_SET_STATUS, &st, sizeof(st)) == 0 ||
			    errno != EINVAL)
				_exit(5);
			_exit(0);
		case 2:	/* CS_KILL, then invalid: SIGKILL */
			st = CS_KILL;
			if (csops(0, CS_OPS_SET_STATUS, &st, sizeof(st)) != 0 ||
			    !(status(0) & CS_KILL))
				_exit(2);
			csops(0, CS_OPS_MARKINVALID, NULL, 0);
			_exit(3);
		case 3:	/* MARKKILL while invalid: SIGKILL */
			csops(0, CS_OPS_MARKINVALID, NULL, 0);
			csops(0, CS_OPS_MARKKILL, NULL, 0);
			_exit(3);
		}
		_exit(9);
	}
	waitpid(pid, &ws, 0);
	return (ws);
}

static void
unsigned_checks(void)
{
	uint8_t hash[20];
	char buf[64];
	int r;

	expect(status(0) == 0, "unsigned: STATUS 0");
	errno = 0;
	r = csops(0, CS_OPS_CDHASH, hash, sizeof(hash));
	expect(r == -1 && errno == EBADEXEC_DARWIN, "unsigned: CDHASH EBADEXEC");
	errno = 0;
	r = csops(0, CS_OPS_IDENTITY, buf, sizeof(buf));
	expect(r == -1 && errno == EINVAL, "unsigned: IDENTITY EINVAL");
	errno = 0;
	r = csops(0, CS_OPS_DER_ENTITLEMENTS_BLOB, buf, sizeof(buf));
	expect(r == -1 && errno == EINVAL,
	    "unsigned: DER_ENTITLEMENTS_BLOB EINVAL");
}

int
main(int argc, char **argv)
{
	int ws;

	if (argc > 1 && strcmp(argv[1], "-u") == 0) {
		unsigned_checks();
		return (failed != 0);
	}
	signed_checks(argv[0]);
	ws = child(0);
	expect(WIFEXITED(ws) && WEXITSTATUS(ws) == 0,
	    "a forked child has the same flags");
	ws = child(1);
	expect(WIFEXITED(ws) && WEXITSTATUS(ws) == 0,
	    "MARKINVALID: no CS_VALID, no identity, no SET_STATUS");
	ws = child(2);
	expect(WIFSIGNALED(ws) && WTERMSIG(ws) == SIGKILL,
	    "CS_KILL then MARKINVALID: SIGKILL");
	ws = child(3);
	expect(WIFSIGNALED(ws) && WTERMSIG(ws) == SIGKILL,
	    "MARKKILL while invalid: SIGKILL");
	ws = system("./cstest-unsigned -u");
	expect(WIFEXITED(ws) && WEXITSTATUS(ws) == 0,
	    "an unsigned program is unsigned (cstest-unsigned)");
	printf("cstest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
