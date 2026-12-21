/*
 * mgprobe KEY...: MobileGestalt's answer (MGCopyAnswer) for each key, as
 * CoreFoundation describes it.  Build: sh semtest.sh mgprobe (with
 * DARWIN_LDFLAGS="-framework CoreFoundation"); run in the Apple jail.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <stdio.h>

int
main(int argc, char **argv)
{
	CFTypeRef (*answer)(CFStringRef, CFDictionaryRef);
	CFStringRef key, desc;
	CFTypeRef v;
	char buf[512];
	void *h;
	int i;

	h = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_NOW);
	if (h == NULL || (answer = (CFTypeRef (*)(CFStringRef,
	    CFDictionaryRef))dlsym(h, "MGCopyAnswer")) == NULL) {
		printf("no MGCopyAnswer\n");
		return (1);
	}
	for (i = 1; i < argc; i++) {
		key = CFStringCreateWithCString(NULL, argv[i],
		    kCFStringEncodingUTF8);
		v = answer(key, NULL);
		if (v == NULL)
			printf("%s: (null)\n", argv[i]);
		else {
			desc = CFCopyDescription(v);
			CFStringGetCString(desc, buf, sizeof(buf),
			    kCFStringEncodingUTF8);
			printf("%s: %s\n", argv[i], buf);
			CFRelease(desc);
			CFRelease(v);
		}
		CFRelease(key);
	}
	return (0);
}
