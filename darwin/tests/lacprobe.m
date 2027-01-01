/*
 * lacprobe PASSWORD: the credential manager (darwin_credman.c) and the key
 * store's password check (darwin_keystore.c), through the classes that
 * macOS's password boxes use: LocalAuthentication's contexts, their data,
 * and LACPasscodeHelper with the logged-in user's password, a wrong one and
 * an empty one.
 * Build: sh foundtest.sh lacprobe; run in the Apple jail as the user.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <stdio.h>
#include <string.h>

#define	FW	"/System/Library/PrivateFrameworks/"
#define	LAC	FW "LocalAuthenticationCore.framework/LocalAuthenticationCore"
#define	LACS	FW "LocalAuthenticationCredentialServices.framework/" \
	"LocalAuthenticationCredentialServices"

#undef check		/* AssertMacros.h's */
#undef verify

static int failed;

static void
check(const char *what, BOOL ok)
{

	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	failed |= !ok;
}

static id
get(id o, const char *sel)
{

	return (((id (*)(id, SEL))objc_msgSend)(o, sel_registerName(sel)));
}

/* LACPasscodeHelper's answer: 0 right, 1 wrong, 2 blocked, 3 an error */
static long
verify(NSString *password, NSData *ctx)
{
	audit_token_t tok;
	mach_msg_type_number_t n = TASK_AUDIT_TOKEN_COUNT;
	NSError * __autoreleasing err = nil;
	id pw, req;

	if (task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&tok,
	    &n) != KERN_SUCCESS)
		return (-1);
	/* (an initializer that fails frees the object itself: not ARC's) */
	pw = ((id (*)(void *, SEL, id, NSError **))objc_msgSend)(
	    (__bridge_retained void *)
	    [NSClassFromString(@"LACSUnmanagedExtractablePassword") alloc],
	    sel_registerName("initWithData:error:"),
	    [password dataUsingEncoding:NSUTF8StringEncoding], &err);
	if (pw == nil) {
		printf("no password object: %s\n", err.description.UTF8String);
		return (-2);
	}
	req = ((id (*)(id, SEL, id, id, audit_token_t))objc_msgSend)(
	    [NSClassFromString(@"LACMutablePasscodeVerificationRequest") alloc],
	    sel_registerName("initWithPasscode:acmContext:rawAuditToken:"),
	    pw, ctx, tok);
	return (((long (*)(id, SEL, id))objc_msgSend)(
	    get(NSClassFromString(@"LACPasscodeHelper"), "sharedInstance"),
	    sel_registerName("verifyPasscode:"), req));
}

int
main(int argc, char **argv)
{
	BOOL (*set)(id, SEL, id, uint32_t, NSError **) = (void *)objc_msgSend;
	id (*getd)(id, SEL, uint32_t, NSError **) = (void *)objc_msgSend;
	BOOL (*has)(id, SEL, uint32_t, NSError **) = (void *)objc_msgSend;
	id (*crypt)(id, SEL, id, id, id, NSError **) = (void *)objc_msgSend;
	SEL isset = sel_registerName("isCredentialOfTypeSet:error:");
	NSError *err = nil;
	NSData *ctx, *d, *e, *seed;
	NSMutableArray *las;
	id a, b;
	long rc;
	int i;

	if (argc != 2) {
		fprintf(stderr, "usage: lacprobe PASSWORD\n");
		return (2);
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	@autoreleasepool {
		if (dlopen(LAC, RTLD_NOW) == NULL ||
		    dlopen(LACS, RTLD_NOW) == NULL) {
			fprintf(stderr, "%s\n", dlerror());
			return (1);
		}
		a = [[NSClassFromString(@"LACACMHelper") alloc] init];
		ctx = get(a, "externalizedContext");
		check("a context is made", ctx.length == 16);
		if (ctx.length != 16)
			return (1);
		b = ((id (*)(id, SEL, id))objc_msgSend)(
		    [NSClassFromString(@"LACACMHelper") alloc],
		    sel_registerName("initWithExternalizedContext:"), ctx);
		check("it opens by its external form",
		    [get(b, "externalizedContext") isEqual:ctx]);

		d = [@"some data" dataUsingEncoding:NSUTF8StringEncoding];
		check("data set", set(a, sel_registerName("setData:type:error:"),
		    d, 4, &err));
		check("the same data read through the other",
		    [getd(b, sel_registerName("dataWithType:error:"), 4, &err)
		    isEqual:d]);

		rc = verify(@"not the password", ctx);
		printf("wrong password: %ld\n", rc);
		check("a wrong password is wrong", rc == 1);
		check("and the context isn't verified", !has(a, isset, 1, &err));
		rc = verify(@"", ctx);
		printf("empty password: %ld\n", rc);
		check("an empty one isn't right", rc != 0);
		rc = verify([NSString stringWithUTF8String:argv[1]], ctx);
		printf("the password: %ld\n", rc);
		check("the password is right", rc == 0);
		check("and the context is verified", has(a, isset, 1, &err));

		/*
		 * coreauthd's contexts, several at once: it ends one at each
		 * new one if it can't learn how many there is room for.
		 */
		dlopen("/System/Library/Frameworks/LocalAuthentication."
		    "framework/LocalAuthentication", RTLD_NOW);
		las = [NSMutableArray array];
		for (i = 0; i < 20; i++) {
			a = [[NSClassFromString(@"LAContext") alloc] init];
			if (((NSData *)get(a, "externalizedContext")).length !=
			    16)
				break;
			[las addObject:a];
		}
		check("20 of coreauthd's contexts are made", i == 20);
		for (i = 0; i < (int)las.count; i++)
			if (((NSData *)get(las[i],
			    "externalizedContext")).length != 16)
				break;
		printf("the first %d of them are still there\n", i);
		check("and all stay", i == 20);
		ctx = las.count > 0 ? get(las[0], "externalizedContext") : nil;
		check("the password is right for the first of them",
		    ctx.length == 16 &&
		    verify([NSString stringWithUTF8String:argv[1]], ctx) == 0);

		/* iCloud Keychain's setup reads the password back from it. */
		if (ctx.length == 16) {
			b = ((id (*)(id, SEL, id))objc_msgSend)(
			    [NSClassFromString(@"LACACMHelper") alloc],
			    sel_registerName("initWithExternalizedContext:"),
			    ctx);
			d = [[NSString stringWithUTF8String:argv[1]]
			    dataUsingEncoding:NSUTF8StringEncoding];
			seed = getd(b, sel_registerName("dataWithType:error:"),
			    13, &err);
			check("the context has a seed", seed.length == 32);
			if (seed.length != 32)
				return (1);
			/* "encoded" is data encrypted by the caller. */
			e = crypt([b class], sel_registerName("encodeData:seed:"
			    "externalizedContext:error:"), d, seed, ctx, &err);
			check("the password stored in it, encrypted",
			    e.length > d.length &&
			    ((BOOL (*)(id, SEL, id, uint32_t, BOOL,
			    NSError **))objc_msgSend)(b, sel_registerName(
			    "setData:type:encoded:error:"), e, 7, YES, &err));
			check("and read back", [getd(b, sel_registerName(
			    "dataWithType:error:"), 7, &err) isEqual:d]);
			e = ((id (*)(id, SEL, uint32_t, BOOL, NSError **))
			    objc_msgSend)(b, sel_registerName(
			    "dataWithType:encoded:error:"), 7, YES, &err);
			check("and encrypted", e.length > d.length &&
			    [crypt([b class], sel_registerName("decodeData:"
			    "seed:externalizedContext:error:"), e, seed, ctx,
			    &err) isEqual:d]);
		}
	}
	printf(failed ? "FAIL\n" : "PASS\n");
	return (failed);
}
