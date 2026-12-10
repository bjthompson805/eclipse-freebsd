/*
 * httpstest: HTTPS through CFNetwork (NSURLSession over SecureTransport and
 * SecTrust), the path a login takes, against a local `openssl s_server
 * -www` whose certificate a test CA signed. Without the CA the request
 * must fail as untrusted; with a delegate that anchors the CA it must get
 * the page. Run by httpstest.sh: httpstest <port> <ca.der>
 */
#import <Foundation/Foundation.h>
#include <Security/Security.h>

static int passed, failed;

static void
expect(int ok, NSString *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what.UTF8String);
	if (ok)
		passed++;
	else
		failed++;
}

@interface Anchor : NSObject <NSURLSessionDelegate>
@property (nonatomic) SecCertificateRef ca;
@property (nonatomic) BOOL asked;
@property (nonatomic) OSStatus evalStatus;
@end

@implementation Anchor
- (void)URLSession:(NSURLSession *)session
    didReceiveChallenge:(NSURLAuthenticationChallenge *)challenge
    completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition,
    NSURLCredential *))done
{
	NSURLProtectionSpace *ps = challenge.protectionSpace;
	SecTrustRef trust;
	CFErrorRef err = NULL;
	const void *certs[1];
	CFArrayRef anchors;

	if (![ps.authenticationMethod
	    isEqualToString:NSURLAuthenticationMethodServerTrust]) {
		done(NSURLSessionAuthChallengePerformDefaultHandling, nil);
		return;
	}
	self.asked = YES;
	trust = ps.serverTrust;
	certs[0] = self.ca;
	anchors = CFArrayCreate(NULL, certs, 1, &kCFTypeArrayCallBacks);
	SecTrustSetAnchorCertificates(trust, anchors);
	CFRelease(anchors);
	if (SecTrustEvaluateWithError(trust, &err)) {
		self.evalStatus = 0;
		done(NSURLSessionAuthChallengeUseCredential,
		    [NSURLCredential credentialForTrust:trust]);
	} else {
		self.evalStatus = err != NULL ? (OSStatus)CFErrorGetCode(err) : -1;
		if (err != NULL)
			CFRelease(err);
		done(NSURLSessionAuthChallengeCancelAuthenticationChallenge,
		    nil);
	}
}
@end

/* One GET; returns the response, or nil with *errp set. */
static NSHTTPURLResponse *
get(NSURLSession *s, NSURL *url, NSData **bodyp, NSError **errp)
{
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	__block NSHTTPURLResponse *resp = nil;
	__block NSData *body = nil;
	__block NSError *error = nil;

	[[s dataTaskWithURL:url completionHandler:^(NSData *d, NSURLResponse *r,
	    NSError *e) {
		body = d;
		resp = (NSHTTPURLResponse *)r;
		error = e;
		dispatch_semaphore_signal(sem);
	}] resume];
	if (dispatch_semaphore_wait(sem,
	    dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) != 0) {
		*errp = [NSError errorWithDomain:@"httpstest" code:-1
		    userInfo:nil];
		return (nil);
	}
	*bodyp = body;
	*errp = error;
	return (resp);
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		NSURLSessionConfiguration *cfg;
		NSURLSession *plain, *anchored;
		NSHTTPURLResponse *r;
		NSData *body, *der;
		NSError *e;
		NSURL *url;
		Anchor *a;
		NSString *page;

		if (argc != 3) {
			fprintf(stderr, "usage: httpstest port ca.der\n");
			return (2);
		}
		url = [NSURL URLWithString:[NSString
		    stringWithFormat:@"https://localhost:%s/", argv[1]]];
		der = [NSData dataWithContentsOfFile:@(argv[2])];
		cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];

		plain = [NSURLSession sessionWithConfiguration:cfg];
		r = get(plain, url, &body, &e);
		expect(r == nil && e != nil &&
		    [e.domain isEqualToString:NSURLErrorDomain] &&
		    (e.code == NSURLErrorServerCertificateUntrusted ||
		    e.code == NSURLErrorServerCertificateHasUnknownRoot),
		    [NSString stringWithFormat:
		    @"unknown CA: untrusted (%@ %ld)", e.domain, (long)e.code]);

		a = [Anchor new];
		a.ca = SecCertificateCreateWithData(NULL,
		    (__bridge CFDataRef)der);
		expect(a.ca != NULL, @"the test CA parses");
		anchored = [NSURLSession sessionWithConfiguration:cfg
		    delegate:a delegateQueue:nil];
		r = get(anchored, url, &body, &e);
		if (!a.asked) {
			/*
			 * Darling's NSURLSession runs on libcurl, which trusts
			 * only its CA bundle and offers delegates no
			 * ServerTrust challenge. Deferred (the user's choice)
			 * until WoW shows it needs delegate trust or pinning.
			 */
			printf("known: no ServerTrust challenge (Darling's "
			    "curl NSURLSession; deferred)\n");
			expect(r == nil && e.code ==
			    NSURLErrorServerCertificateUntrusted,
			    @"so the anchored request is untrusted too (-1202)");
		} else {
			expect(a.evalStatus == 0, [NSString stringWithFormat:
			    @"the delegate's SecTrust evaluation passes (%d)",
			    (int)a.evalStatus]);
			expect(r != nil && r.statusCode == 200,
			    [NSString stringWithFormat:
			    @"GET over TLS: HTTP %ld (%@)",
			    (long)r.statusCode, e]);
			page = body != nil ? [[NSString alloc]
			    initWithData:body encoding:NSASCIIStringEncoding] :
			    nil;
			expect([page containsString:@"Cipher"],
			    @"the page: s_server's session report");
		}
		[plain invalidateAndCancel];
		[anchored invalidateAndCancel];
		printf("httpstest: %d/%d passed\n", passed, passed + failed);
	}
	return (failed != 0);
}
