/*
 * trustprobe: why a trust evaluation fails. trustprobe <ca.der> [leaf.der]
 * Prints the certificate's key, a basic-X509 evaluation of the CA anchored
 * on itself, and the error's description.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <stdio.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"

static SecCertificateRef
load(const char *path)
{
	unsigned char buf[8192];
	FILE *f = fopen(path, "rb");
	size_t n;
	CFDataRef d;
	SecCertificateRef c;

	if (f == NULL)
		return (NULL);
	n = fread(buf, 1, sizeof(buf), f);
	fclose(f);
	d = CFDataCreate(NULL, buf, n);
	c = SecCertificateCreateWithData(NULL, d);
	CFRelease(d);
	return (c);
}

static void
show(const char *what, CFTypeRef t)
{
	CFStringRef s;
	char buf[2048] = "(null)";

	if (t != NULL) {
		s = CFCopyDescription(t);
		CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8);
		CFRelease(s);
	}
	printf("%s: %s\n", what, buf);
}

int
main(int argc, char **argv)
{
	SecCertificateRef ca, leaf;
	SecKeyRef key;
	SecTrustRef trust = NULL;
	SecPolicyRef pol;
	CFArrayRef certs, anchors;
	CFErrorRef err = NULL;
	OSStatus st;
	bool ok;

	ca = load(argv[1]);
	show("ca", ca);
	key = SecCertificateCopyKey(ca);
	show("SecCertificateCopyKey(ca)", key);
	leaf = argc > 2 ? load(argv[2]) : ca;
	pol = argc > 2 ? SecPolicyCreateSSL(true, CFSTR("localhost")) :
	    SecPolicyCreateBasicX509();
	certs = CFArrayCreate(NULL, (const void **)&leaf, 1,
	    &kCFTypeArrayCallBacks);
	anchors = CFArrayCreate(NULL, (const void **)&ca, 1,
	    &kCFTypeArrayCallBacks);
	st = SecTrustCreateWithCertificates(certs, pol, &trust);
	printf("SecTrustCreateWithCertificates: %d\n", (int)st);
	st = SecTrustSetAnchorCertificates(trust, anchors);
	printf("SecTrustSetAnchorCertificates: %d\n", (int)st);
	ok = SecTrustEvaluateWithError(trust, &err);
	printf("SecTrustEvaluateWithError: %d\n", ok);
	show("error", err);
	show("SecTrustCopyPublicKey", SecTrustCopyPublicKey(trust));
	show("SecTrustCopyResult", SecTrustCopyResult(trust));
	return (0);
}
