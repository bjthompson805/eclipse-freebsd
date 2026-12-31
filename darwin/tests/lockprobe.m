/*
 * What macOS's programs are told about the Mac's lock state: MobileKeyBag's
 * calls, over AppleKeyStore's selectors 7, 17 and 35 (darwin_keystore.c).
 * chronod shows the widgets' content only if the device was unlocked since
 * boot and its extended lock state is known.
 *
 * Build: sh darwin/tests/foundtest.sh lockprobe
 * Run in the Apple root as the logged-in user.  Exit status 0: all answered,
 * and unlocked.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdio.h>

int
main(void)
{
	void *h = dlopen("/System/Library/PrivateFrameworks/"
	    "MobileKeyBag.framework/MobileKeyBag", RTLD_NOW);
	int (*since)(void), (*state)(CFDictionaryRef);
	int s, plain, ext;

	if (h == NULL) {
		printf("no MobileKeyBag: %s\n", dlerror());
		return (2);
	}
	since = (int (*)(void))dlsym(h, "MKBDeviceUnlockedSinceBoot");
	state = (int (*)(CFDictionaryRef))dlsym(h, "MKBGetDeviceLockState");
	if (since == NULL || state == NULL) {
		printf("MobileKeyBag lacks a call\n");
		return (2);
	}
	@autoreleasepool {
		s = since();
		plain = state(NULL);
		ext = state((__bridge CFDictionaryRef)
		    @{ @"ExtendedDeviceLockState" : @YES });
	}
	printf("unlocked since boot: %d (1: yes)\n", s);
	printf("lock state: %d (0: unlocked, negative: an error)\n", plain);
	printf("extended lock state: %d\n", ext);
	return (s == 1 && plain == 0 && ext == 0 ? 0 : 1);
}
