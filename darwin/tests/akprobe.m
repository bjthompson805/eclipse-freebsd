/*
 * akprobe [-l]: what AuthKit's AKDevice says of this Mac, which akd sends
 * Apple at a sign-in.  Serial numbers and other identifiers are shown by
 * their length only.  -l lists the class's methods.  Sends nothing.
 * Build: sh foundtest.sh akprobe; run in the Apple jail, as the user.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <string.h>

/* Safe to show: models, versions, yes and no. */
static const char *const shown[] = {
	"serverFriendlyDescription", "modelNumber", "hardwareModel",
	"buildNumber", "osName", "osVersion", "color", "coverGlassColor",
	"enclosureColor", "housingColor", "locale", "type",
	"regionalModelNumber", NULL
};
static const char *const hidden[] = {
	"serialNumber", "MLBSerialNumber", "ROMAddress",
	"uniqueDeviceIdentifier", "localUserUUID", "secureDeviceId",
	"stableDeviceIdentifier", "linkedDeviceId", "userChosenName",
	"deviceName", "phoneNumber", NULL
};
static const char *const flags[] = {
	"isVirtualMachine", "isInternalBuild", "isProtectedWithPasscode",
	"isUnlocked", "isBiometricAuthCapable", "supportsSecureElement",
	"isInCircle", "isMultiUserMode", "isAuthKitSolariumFeatureEnabled",
	NULL
};

static void
one(id dev, const char *name, int mode)
{
	SEL s = sel_registerName(name);
	const char *t;
	Method m;
	id v;

	m = class_getInstanceMethod([dev class], s);
	if (m == NULL) {
		printf("  %-28s (no such method)\n", name);
		return;
	}
	t = method_getTypeEncoding(m);
	if (t[0] != '@') {
		if (strchr("BcCiIqQlLsS", t[0]) == NULL) {
			printf("  %-28s (type %s)\n", name, t);
			return;
		}
		if (t[0] == 'B' || t[0] == 'c')
			printf("  %-28s %s\n", name,
			    ((BOOL (*)(id, SEL))objc_msgSend)(dev, s) ?
			    "YES" : "NO");
		else
			printf("  %-28s %lld\n", name,
			    ((long long (*)(id, SEL))objc_msgSend)(dev, s));
		return;
	}
	v = ((id (*)(id, SEL))objc_msgSend)(dev, s);
	if (v == nil)
		printf("  %-28s MISSING\n", name);
	else if (mode == 0)
		printf("  %-28s %s\n", name, [[v description] UTF8String]);
	else
		printf("  %-28s there, %lu long\n", name,
		    (unsigned long)[[v description] length]);
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		Class c;
		Method *ms;
		unsigned n, i;
		id dev;

		if (dlopen("/System/Library/PrivateFrameworks/"
		    "AuthKit.framework/AuthKit", RTLD_NOW) == NULL) {
			printf("AuthKit: %s\n", dlerror());
			return (1);
		}
		if ((c = objc_getClass("AKDevice")) == Nil) {
			printf("no AKDevice\n");
			return (1);
		}
		if (argc > 1 && strcmp(argv[1], "-l") == 0) {
			ms = class_copyMethodList(c, &n);
			for (i = 0; i < n; i++)
				printf("- %s %s\n",
				    sel_getName(method_getName(ms[i])),
				    method_getTypeEncoding(ms[i]));
			ms = class_copyMethodList(object_getClass(c), &n);
			for (i = 0; i < n; i++)
				printf("+ %s %s\n",
				    sel_getName(method_getName(ms[i])),
				    method_getTypeEncoding(ms[i]));
			return (0);
		}
		dev = ((id (*)(id, SEL))objc_msgSend)((id)c,
		    sel_registerName("currentDevice"));
		for (i = 0; shown[i] != NULL; i++)
			one(dev, shown[i], 0);
		for (i = 0; hidden[i] != NULL; i++)
			one(dev, hidden[i], 1);
		for (i = 0; flags[i] != NULL; i++)
			one(dev, flags[i], 0);
	}
	return (0);
}
