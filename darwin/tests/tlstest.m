/*
 * tlstest: the Security calls WoW imports (tools/wow/darwin/imports.txt),
 * against local peers only.
 * - SecureTransport TLS to `openssl s_server -www` on 127.0.0.1, breaking
 *   on server auth to evaluate the trust with our own CA as the anchor
 *   (SSLCopyPeerTrust, SecTrustSetAnchorCertificates, ...EvaluateWithError),
 *   ALPN, then an HTTP request over the session.
 * - SecItem: add, find, update, delete a generic password.
 * - CSSM: AES-128-CBC with the Apple CSP, compared with OpenSSL's output.
 * Run by tlstest.sh: tlstest <port> <ca.der> <aes key hex> <iv hex> <ct hex>
 */
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <Security/SecureTransport.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"

static int fails, checks;

#define CHECK(cond, ...) do {						\
	checks++;							\
	printf((cond) ? "ok   " : "FAIL ");				\
	if (!(cond))							\
		fails++;						\
	printf(__VA_ARGS__);						\
	printf("\n");							\
	fflush(stdout);							\
} while (0)

/* SSL I/O callbacks on a socket; the connection ref is the fd. */
static OSStatus
sock_read(SSLConnectionRef conn, void *data, size_t *len)
{
	int fd = (int)(intptr_t)conn;
	size_t want = *len, got = 0;
	ssize_t n;

	while (got < want) {
		n = read(fd, (char *)data + got, want - got);
		if (n == 0) {
			*len = got;
			return (errSSLClosedGraceful);
		}
		if (n < 0) {
			*len = got;
			return (errno == EAGAIN ? errSSLWouldBlock : errSecIO);
		}
		got += n;
	}
	*len = got;
	return (noErr);
}

static OSStatus
sock_write(SSLConnectionRef conn, const void *data, size_t *len)
{
	int fd = (int)(intptr_t)conn;
	size_t want = *len, put = 0;
	ssize_t n;

	while (put < want) {
		n = write(fd, (const char *)data + put, want - put);
		if (n <= 0) {
			*len = put;
			return (errSecIO);
		}
		put += n;
	}
	*len = put;
	return (noErr);
}

static int
connect_local(int port)
{
	struct sockaddr_in sin;
	int fd;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	memset(&sin, 0, sizeof(sin));
	sin.sin_len = sizeof(sin);
	sin.sin_family = AF_INET;
	sin.sin_port = htons(port);
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
		close(fd);
		return (-1);
	}
	return (fd);
}

static SecCertificateRef
load_cert(const char *path)
{
	unsigned char buf[8192];
	CFDataRef d;
	SecCertificateRef c;
	FILE *f;
	size_t n;

	if ((f = fopen(path, "rb")) == NULL)
		return (NULL);
	n = fread(buf, 1, sizeof(buf), f);
	fclose(f);
	d = CFDataCreate(NULL, buf, n);
	c = SecCertificateCreateWithData(NULL, d);
	CFRelease(d);
	return (c);
}

static OSStatus
handshake(SSLContextRef ctx)
{
	OSStatus st;

	do
		st = SSLHandshake(ctx);
	while (st == errSSLWouldBlock);
	return (st);
}

/*
 * One TLS session to the server as `host`, our CA as the only anchor.
 * Returns whether the trust evaluated as trusted; full checks when `full`.
 */
static int
tls_session(int port, SecCertificateRef ca, const char *host, int full)
{
	SSLContextRef ctx;
	SecTrustRef trust = NULL;
	CFErrorRef err = NULL;
	CFArrayRef anchors, alpn;
	OSStatus st;
	int fd, trusted;

	fd = connect_local(port);
	if (fd < 0) {
		CHECK(0, "connect to 127.0.0.1:%d (errno %d)", port, errno);
		return (0);
	}
	ctx = SSLCreateContext(NULL, kSSLClientSide, kSSLStreamType);
	if (full)
		CHECK(ctx != NULL, "SSLCreateContext");
	if (ctx == NULL) {
		close(fd);
		return (0);
	}
	st = SSLSetIOFuncs(ctx, sock_read, sock_write);
	st = st ?: SSLSetConnection(ctx, (SSLConnectionRef)(intptr_t)fd);
	st = st ?: SSLSetPeerDomainName(ctx, host, strlen(host));
	st = st ?: SSLSetSessionOption(ctx, kSSLSessionOptionBreakOnServerAuth,
	    true);
	st = st ?: SSLSetProtocolVersionMin(ctx, kTLSProtocol12);
	st = st ?: SSLSetProtocolVersionMax(ctx, kTLSProtocol12);
	st = st ?: SSLSetPeerID(ctx, "tlstest", 7);
	if (full)
		CHECK(st == noErr, "SSLSetIOFuncs/Connection/PeerDomainName/"
		    "SessionOption/ProtocolVersionMin+Max/PeerID (%d)", (int)st);

	if (full) {
		const void *proto[] = { CFSTR("http/1.1") };
		size_t nsup = 0;
		SSLCipherSuite *sup;

		alpn = CFArrayCreate(NULL, proto, 1, &kCFTypeArrayCallBacks);
		st = SSLSetALPNProtocols(ctx, alpn);
		CFRelease(alpn);
		CHECK(st == noErr, "SSLSetALPNProtocols http/1.1 (%d)", (int)st);
		st = SSLGetNumberSupportedCiphers(ctx, &nsup);
		sup = calloc(nsup ? nsup : 1, sizeof(*sup));
		st = st ?: SSLGetSupportedCiphers(ctx, sup, &nsup);
		st = st ?: SSLSetEnabledCiphers(ctx, sup, nsup);
		CHECK(st == noErr && nsup > 0,
		    "SSLGet(Number)SupportedCiphers, SSLSetEnabledCiphers: "
		    "%zu suites (%d)", nsup, (int)st);
		free(sup);
	}

	st = handshake(ctx);
	if (full)
		CHECK(st == errSSLServerAuthCompleted,
		    "SSLHandshake breaks on server auth (%d)", (int)st);
	st = SSLCopyPeerTrust(ctx, &trust);
	if (full)
		CHECK(st == noErr && trust != NULL, "SSLCopyPeerTrust (%d)",
		    (int)st);
	if (trust == NULL) {
		SSLClose(ctx);
		CFRelease(ctx);
		close(fd);
		return (0);
	}

	if (full) {
		SecCertificateRef leaf;
		CFStringRef cn = NULL;
		char cnbuf[64] = "";

		CHECK(SecTrustGetCertificateCount(trust) >= 1,
		    "SecTrustGetCertificateCount = %ld",
		    (long)SecTrustGetCertificateCount(trust));
		leaf = SecTrustGetCertificateAtIndex(trust, 0);
		if (leaf != NULL &&
		    SecCertificateCopyCommonName(leaf, &cn) == noErr && cn) {
			CFStringGetCString(cn, cnbuf, sizeof(cnbuf),
			    kCFStringEncodingUTF8);
			CFRelease(cn);
		}
		CHECK(strcmp(cnbuf, "localhost") == 0,
		    "leaf common name \"%s\"", cnbuf);
		trusted = SecTrustEvaluateWithError(trust, &err);
		CHECK(!trusted, "without our CA: not trusted (error %ld)",
		    err ? (long)CFErrorGetCode(err) : 0L);
		if (err) {
			CFRelease(err);
			err = NULL;
		}
	}

	anchors = CFArrayCreate(NULL, (const void **)&ca, 1,
	    &kCFTypeArrayCallBacks);
	st = SecTrustSetAnchorCertificates(trust, anchors);
	st = st ?: SecTrustSetAnchorCertificatesOnly(trust, true);
	CFRelease(anchors);
	if (full)
		CHECK(st == noErr, "SecTrustSetAnchorCertificates(Only) (%d)",
		    (int)st);
	trusted = SecTrustEvaluateWithError(trust, &err);
	if (full) {
		SecTrustResultType res = kSecTrustResultInvalid;
		SecKeyRef pk;

		CHECK(trusted, "with our CA as anchor: trusted (error %ld)",
		    err ? (long)CFErrorGetCode(err) : 0L);
		st = SecTrustEvaluate(trust, &res);
		CHECK(st == noErr && (res == kSecTrustResultUnspecified ||
		    res == kSecTrustResultProceed),
		    "SecTrustEvaluate result %d", (int)res);
		pk = SecTrustCopyPublicKey(trust);
		CHECK(pk != NULL, "SecTrustCopyPublicKey");
		if (pk)
			CFRelease(pk);
	}
	if (err)
		CFRelease(err);
	CFRelease(trust);

	if (full && trusted) {
		SSLProtocol proto = kSSLProtocolUnknown;
		SSLCipherSuite cs = 0;
		SSLSessionState state = kSSLIdle;
		char req[] = "GET / HTTP/1.0\r\n\r\n", resp[512];
		size_t n = 0, total = 0;

		st = handshake(ctx);
		CHECK(st == noErr, "SSLHandshake completes (%d)", (int)st);
		SSLGetSessionState(ctx, &state);
		SSLGetNegotiatedProtocolVersion(ctx, &proto);
		SSLGetNegotiatedCipher(ctx, &cs);
		CHECK(state == kSSLConnected && proto == kTLSProtocol12 &&
		    cs != 0, "connected, TLS 1.2, cipher 0x%04x", cs);
		alpn = NULL;
		st = SSLCopyALPNProtocols(ctx, &alpn);
		CHECK(st == noErr && alpn != NULL &&
		    CFArrayGetCount(alpn) == 1 && CFEqual(
		    CFArrayGetValueAtIndex(alpn, 0), CFSTR("http/1.1")),
		    "SSLCopyALPNProtocols: http/1.1 (%d)", (int)st);
		if (alpn)
			CFRelease(alpn);
		st = SSLWrite(ctx, req, strlen(req), &n);
		CHECK(st == noErr && n == strlen(req), "SSLWrite request");
		memset(resp, 0, sizeof(resp));
		do {
			size_t buffered = 0;

			n = 0;
			st = SSLRead(ctx, resp + total,
			    sizeof(resp) - 1 - total, &n);
			total += n;
			SSLGetBufferedReadSize(ctx, &buffered);
		} while ((st == noErr || st == errSSLWouldBlock) &&
		    total < 32);
		CHECK(strncmp(resp, "HTTP/1.0 200 ok", 15) == 0,
		    "SSLRead: \"%.15s\" (%zu bytes, %d)", resp, total, (int)st);
	}
	SSLClose(ctx);
	CFRelease(ctx);
	close(fd);
	return (trusted);
}

/* ---- keychain ---- */

static CFMutableDictionaryRef
item_query(void)
{
	CFMutableDictionaryRef q;

	q = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFDictionarySetValue(q, kSecClass, kSecClassGenericPassword);
	CFDictionarySetValue(q, kSecAttrService, CFSTR("tlstest"));
	CFDictionarySetValue(q, kSecAttrAccount, CFSTR("player"));
	return (q);
}

static int
item_value(char *out, size_t outlen)
{
	CFMutableDictionaryRef q = item_query();
	CFTypeRef res = NULL;
	OSStatus st;

	CFDictionarySetValue(q, kSecReturnData, kCFBooleanTrue);
	CFDictionarySetValue(q, kSecMatchLimit, kSecMatchLimitOne);
	st = SecItemCopyMatching(q, &res);
	CFRelease(q);
	out[0] = '\0';
	if (st == noErr && res != NULL &&
	    CFGetTypeID(res) == CFDataGetTypeID()) {
		size_t n = CFDataGetLength(res);
		if (n >= outlen)
			n = outlen - 1;
		memcpy(out, CFDataGetBytePtr(res), n);
		out[n] = '\0';
	}
	if (res)
		CFRelease(res);
	return ((int)st);
}

static void
keychain_test(void)
{
	CFMutableDictionaryRef q, upd;
	CFDataRef d;
	OSStatus st;
	char val[64];

	q = item_query();
	SecItemDelete(q);	/* left over from an earlier run */
	d = CFDataCreate(NULL, (const UInt8 *)"secret-1", 8);
	CFDictionarySetValue(q, kSecValueData, d);
	CFDictionarySetValue(q, kSecAttrLabel, CFSTR("tlstest item"));
	CFRelease(d);
	st = SecItemAdd(q, NULL);
	CFRelease(q);
	CHECK(st == noErr, "SecItemAdd generic password (%d)", (int)st);
	st = item_value(val, sizeof(val));
	CHECK(st == noErr && strcmp(val, "secret-1") == 0,
	    "SecItemCopyMatching: \"%s\" (%d)", val, (int)st);

	q = item_query();
	upd = CFDictionaryCreateMutable(NULL, 0,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	d = CFDataCreate(NULL, (const UInt8 *)"secret-2", 8);
	CFDictionarySetValue(upd, kSecValueData, d);
	CFRelease(d);
	st = SecItemUpdate(q, upd);
	CFRelease(upd);
	CHECK(st == noErr, "SecItemUpdate (%d)", (int)st);
	st = item_value(val, sizeof(val));
	CHECK(st == noErr && strcmp(val, "secret-2") == 0,
	    "after update: \"%s\" (%d)", val, (int)st);

	st = SecItemDelete(q);
	CFRelease(q);
	CHECK(st == noErr, "SecItemDelete (%d)", (int)st);
	st = item_value(val, sizeof(val));
	CHECK(st == errSecItemNotFound, "gone after delete (%d)", (int)st);
}

/* ---- CSSM ---- */

static void *cssm_malloc(CSSM_SIZE n, void *r) { return (malloc(n)); }
static void cssm_free(void *p, void *r) { free(p); }
static void *cssm_realloc(void *p, CSSM_SIZE n, void *r)
    { return (realloc(p, n)); }
static void *cssm_calloc(uint32 c, CSSM_SIZE n, void *r)
    { return (calloc(c, n)); }

static const CSSM_API_MEMORY_FUNCS memfuncs = {
	cssm_malloc, cssm_free, cssm_realloc, cssm_calloc, NULL
};

static size_t
unhex(const char *s, uint8_t *out, size_t max)
{
	size_t n = 0;
	unsigned v;

	while (n < max && sscanf(s + 2 * n, "%2x", &v) == 1)
		out[n++] = v;
	return (n);
}

static void
cssm_test(const char *keyhex, const char *ivhex, const char *cthex)
{
	static const CSSM_GUID caller = { 0x7c11e5a1, 0x7e57, 0x4a11,
	    { 1, 2, 3, 4, 5, 6, 7, 8 } };
	CSSM_VERSION vers = { 2, 0 };
	CSSM_PVC_MODE pvc = CSSM_PVC_NONE;
	CSSM_CSP_HANDLE csp = 0;
	CSSM_CC_HANDLE cc = 0;
	CSSM_KEY key;
	CSSM_DATA iv, pt, ct = { 0, NULL }, rem = { 0, NULL }, back = { 0, NULL };
	CSSM_SIZE done = 0;
	CSSM_RETURN r;
	uint8_t k[16], ivb[16], want[64];
	const char *msg = "hello from Darwin";
	size_t wantlen, ctlen = 0;

	r = CSSM_Init(&vers, CSSM_PRIVILEGE_SCOPE_NONE, &caller,
	    CSSM_KEY_HIERARCHY_NONE, &pvc, NULL);
	CHECK(r == CSSM_OK, "CSSM_Init (0x%x)", r);
	r = CSSM_ModuleLoad(&gGuidAppleCSP, CSSM_KEY_HIERARCHY_NONE, NULL,
	    NULL);
	CHECK(r == CSSM_OK, "CSSM_ModuleLoad Apple CSP (0x%x)", r);
	r = CSSM_ModuleAttach(&gGuidAppleCSP, &vers, &memfuncs, 0,
	    CSSM_SERVICE_CSP, 0, CSSM_KEY_HIERARCHY_NONE, NULL, 0, NULL, &csp);
	CHECK(r == CSSM_OK && csp != 0, "CSSM_ModuleAttach (0x%x)", r);
	if (r != CSSM_OK)
		return;

	unhex(keyhex, k, sizeof(k));
	unhex(ivhex, ivb, sizeof(ivb));
	wantlen = unhex(cthex, want, sizeof(want));
	memset(&key, 0, sizeof(key));
	key.KeyHeader.HeaderVersion = CSSM_KEYHEADER_VERSION;
	key.KeyHeader.BlobType = CSSM_KEYBLOB_RAW;
	key.KeyHeader.Format = CSSM_KEYBLOB_RAW_FORMAT_OCTET_STRING;
	key.KeyHeader.AlgorithmId = CSSM_ALGID_AES;
	key.KeyHeader.KeyClass = CSSM_KEYCLASS_SESSION_KEY;
	key.KeyHeader.LogicalKeySizeInBits = 128;
	key.KeyHeader.KeyUsage = CSSM_KEYUSE_ANY;
	key.KeyData.Data = k;
	key.KeyData.Length = 16;
	iv.Data = ivb;
	iv.Length = 16;

	r = CSSM_CSP_CreateSymmetricContext(csp, CSSM_ALGID_AES,
	    CSSM_ALGMODE_CBCPadIV8, NULL, &key, &iv, CSSM_PADDING_PKCS7, NULL,
	    &cc);
	CHECK(r == CSSM_OK, "CSSM_CSP_CreateSymmetricContext AES-128-CBC "
	    "(0x%x)", r);
	pt.Data = (uint8 *)msg;
	pt.Length = strlen(msg);
	/*
	 * As Apple's pkcs12Crypto.cpp: the CSP mallocs ct, done is its whole
	 * length, rem "never contains valid data".
	 */
	r = CSSM_EncryptData(cc, &pt, 1, &ct, 1, &done, &rem);
	if (r == CSSM_OK)
		ctlen = done;
	CHECK(r == CSSM_OK && ctlen == wantlen &&
	    memcmp(ct.Data, want, wantlen) == 0,
	    "CSSM_EncryptData = OpenSSL's ciphertext (%zu bytes, 0x%x)",
	    ctlen, r);
	CSSM_DeleteContext(cc);

	r = CSSM_CSP_CreateSymmetricContext(csp, CSSM_ALGID_AES,
	    CSSM_ALGMODE_CBCPadIV8, NULL, &key, &iv, CSSM_PADDING_PKCS7, NULL,
	    &cc);
	ct.Length = ctlen;
	free(rem.Data);
	rem.Data = NULL;
	rem.Length = 0;
	done = 0;
	if (r == CSSM_OK)
		r = CSSM_DecryptData(cc, &ct, 1, &back, 1, &done, &rem);
	CHECK(r == CSSM_OK && done == strlen(msg) &&
	    memcmp(back.Data, msg, done) == 0,
	    "CSSM_DecryptData round trip (%zu bytes, 0x%x)", (size_t)done, r);
	CSSM_DeleteContext(cc);
	free(ct.Data);
	free(back.Data);
	free(rem.Data);
	r = CSSM_ModuleDetach(csp);
	CHECK(r == CSSM_OK, "CSSM_ModuleDetach (0x%x)", r);
}

int
main(int argc, char **argv)
{
	SecCertificateRef ca;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 6) {
		fprintf(stderr,
		    "usage: tlstest port ca.der keyhex ivhex cthex\n");
		return (2);
	}
	ca = load_cert(argv[2]);
	CHECK(ca != NULL, "SecCertificateCreateWithData (our CA)");
	if (ca != NULL) {
		tls_session(atoi(argv[1]), ca, "localhost", 1);
		CHECK(!tls_session(atoi(argv[1]), ca, "wrong.example", 0),
		    "wrong peer domain name: not trusted");
	}
	cssm_test(argv[3], argv[4], argv[5]);
	keychain_test();
	printf("tlstest: %d/%d passed\n", checks - fails, checks);
	return (fails != 0);
}
