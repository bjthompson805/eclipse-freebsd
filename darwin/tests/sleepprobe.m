/*
 * sleepprobe [SECONDS]: what eclipse-darwin-display-agent goes by to wake macOS's displays
 * (its user_active), each second: which displays are asleep, and how long
 * ago the last input was, by CoreGraphics' two states (0: the session's,
 * 1: the HID system's), of any kind, a pointer's move and a modifier key.
 *
 * Build: sh foundtest.sh sleepprobe; run in the Apple jail as the user, in
 * the user's session (launchctl asuser).
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/"
	    "CoreGraphics", RTLD_NOW);
	double (*since)(int, uint32_t) =
	    dlsym(cg, "CGEventSourceSecondsSinceLastEventType");
	int (*asleep)(uint32_t) = dlsym(cg, "CGDisplayIsAsleep");
	uint32_t (*mainid)(void) = dlsym(cg, "CGMainDisplayID");
	int (*online)(uint32_t, uint32_t *, uint32_t *) =
	    dlsym(cg, "CGGetOnlineDisplayList");
	int i, n = argc > 1 ? atoi(argv[1]) : 10;
	uint32_t ids[16], k, m;

	setvbuf(stdout, NULL, _IONBF, 0);
	for (i = 0; i < n; i++) {
		m = 0;
		online(16, ids, &m);
		printf("main %u asleep %d;", mainid(), asleep(mainid()));
		for (k = 0; k < m; k++)
			printf(" %u:%d", ids[k], asleep(ids[k]));
		printf("; any %.1f/%.1f move %.1f/%.1f flags %.1f/%.1f\n",
		    since(0, ~0u), since(1, ~0u), since(0, 5), since(1, 5),
		    since(0, 12), since(1, 12));
		sleep(1);
	}
	return (0);
}
