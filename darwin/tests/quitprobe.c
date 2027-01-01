/*
 * quitprobe PID...: asks each application to quit as loginwindow does when
 * the Mac shuts down: the quit Apple event with two attributes, its reason
 * (kAEQuitReason 'why?': kAEShutDown) and kAEQuitPreserveState ('stat':
 * kAEYes), as type codes.  AppKit's applications then save an unsaved
 * document for the next login, where a plain quit has them ask about it.
 * Doesn't wait for an answer.  Build: sh semtest.sh quitprobe; run in the
 * Apple jail as the logged-in user.
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define	FOUR(a, b, c, d)						\
	((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (d))

#define	NO_REPLY	0x1	/* NSAppleEventSendNoReply */
#define	NEVER_INTERACT	0x10

static void *(*get_class)(const char *);
static void *(*sel)(const char *);
static void *msg;

#define	CALL(type, ...)	((type (*)(void *, void *, ##__VA_ARGS__))msg)

int
main(int argc, char **argv)
{
	void *cls, *ev, *keep, *reason, *target, *err;
	int i, ok;

	(void)dlopen("/System/Library/Frameworks/AppKit.framework/AppKit",
	    RTLD_NOW);
	get_class = dlsym(RTLD_DEFAULT, "objc_getClass");
	sel = dlsym(RTLD_DEFAULT, "sel_registerName");
	msg = dlsym(RTLD_DEFAULT, "objc_msgSend");
	if (get_class == NULL || sel == NULL || msg == NULL ||
	    (cls = get_class("NSAppleEventDescriptor")) == NULL)
		return (1);
	for (i = 1; i < argc; i++) {
		target = CALL(void *, int)(cls,
		    sel("descriptorWithProcessIdentifier:"), atoi(argv[i]));
		ev = CALL(void *, uint32_t, uint32_t, void *, int16_t,
		    int32_t)(cls, sel("appleEventWithEventClass:eventID:"
		    "targetDescriptor:returnID:transactionID:"),
		    FOUR('a', 'e', 'v', 't'), FOUR('q', 'u', 'i', 't'), target,
		    -1 /* auto */, 0 /* any */);
		reason = CALL(void *, uint32_t)(cls,
		    sel("descriptorWithTypeCode:"), FOUR('s', 'h', 'u', 't'));
		CALL(void, void *, uint32_t)(ev,
		    sel("setAttributeDescriptor:forKeyword:"), reason,
		    FOUR('w', 'h', 'y', '?'));
		keep = CALL(void *, uint32_t)(cls,
		    sel("descriptorWithTypeCode:"), FOUR('y', 'e', 's', ' '));
		CALL(void, void *, uint32_t)(ev,
		    sel("setAttributeDescriptor:forKeyword:"), keep,
		    FOUR('s', 't', 'a', 't'));
		err = NULL;
		ok = CALL(void *, unsigned long, double, void **)(ev,
		    sel("sendEventWithOptions:timeout:error:"),
		    NO_REPLY | NEVER_INTERACT, 2.0, &err) != NULL;
		printf("%s: %s", argv[i], ok && err == NULL ? "sent\n" : "");
		if (err != NULL)
			printf("error %ld\n",
			    CALL(long)(err, sel("code")));
	}
	return (0);
}
