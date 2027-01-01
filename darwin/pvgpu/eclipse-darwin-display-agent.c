/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * eclipse-darwin-display-agent: the Apple session's agent for darwin.ko's displays
 * (darwin_pvgpu.c, "The displays"), a launchd agent of the Apple jail's
 * user session (rc.d/darwin installs it: eclipse-darwin.displays).  An Apple
 * window on the FreeBSD desktop is a display of its own in a host window
 * of its own (darwin-display-host's), and this makes it so from inside:
 * - a display taken for each standard window of the session, in the mode
 *   of two pixels a point, and given back when the window is gone;
 * - the window kept filling its display under the menu bar, and the
 *   display at its host window's size;
 * - what the host window asks done: its close button, the keyboard
 *   focus; and its title set to the window's;
 * - an application whose last window closed asked to quit;
 * - the cursor taken to the display whose host window the pointer is in;
 * - macOS told that the user is active when there is input (user_active);
 * - the built-in display's host window shown only while something is on
 *   that display; or, asked for by apple-desktop, kept shown as the whole
 *   desktop, with the windows opened there (see desktop_window).
 * It needs the Accessibility permission (TCC) for its path.
 *
 * With arguments it is a probe of the same things instead, for a run in
 * the session (launchctl asuser UID eclipse-darwin-display-agent VERB ...): "displays" (the
 * online and the active ones), "enable ID X Y" and "disable ID" (SkyLight's
 * SLSConfigureDisplayEnabled, the origin in the global coordinate space),
 * and modes, windows, spaces, ax, warp, post, mouse, dump, described at
 * main.
 *
 * CoreGraphics is loaded at run time (the Darling SDK this is built with
 * needn't have it): build as darwin/pvgpu/build.sh builds a C program.
 */

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include <sys/types.h>
#include <sys/file.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/wait.h>

int	proc_name(int, void *, uint32_t);	/* libproc's */
int	proc_pidpath(int, void *, uint32_t);
int	proc_listallpids(void *, int);

typedef struct { double x, y, w, h; } rect_t;
typedef void *config_t;

#define	CG	"/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics"
#define	SL	"/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight"

static void *cg, *sl;

static void *
sym(const char *name)
{
	void *p = dlsym(cg, name);

	if (p == NULL && sl != NULL)
		p = dlsym(sl, name);
	if (p == NULL) {
		fprintf(stderr, "eclipse-darwin-display-agent: no %s\n", name);
		exit(1);
	}
	return (p);
}

static void
list(const char *what, const char *fn)
{
	int (*get)(uint32_t, uint32_t *, uint32_t *) = sym(fn);
	rect_t (*bounds)(uint32_t) = sym("CGDisplayBounds");
	size_t (*wide)(uint32_t) = sym("CGDisplayPixelsWide");
	size_t (*high)(uint32_t) = sym("CGDisplayPixelsHigh");
	int (*active)(uint32_t) = sym("CGDisplayIsActive");
	int (*online)(uint32_t) = sym("CGDisplayIsOnline");
	int (*asleep)(uint32_t) = sym("CGDisplayIsAsleep");
	int (*builtin)(uint32_t) = sym("CGDisplayIsBuiltin");
	int (*inset)(uint32_t) = sym("CGDisplayIsInMirrorSet");
	uint32_t (*mirrors)(uint32_t) = sym("CGDisplayMirrorsDisplay");
	uint32_t (*mainid)(void) = sym("CGMainDisplayID");
	uint32_t ids[32], n = 0, i;
	rect_t r;
	int error;

	error = get(32, ids, &n);
	printf("%s: %u display%s (error %d), main %#x\n", what, n,
	    n == 1 ? "" : "s", error, mainid());
	for (i = 0; i < n && i < 32; i++) {
		r = bounds(ids[i]);
		printf("  %#x: bounds %.0f,%.0f %.0fx%.0f, %zux%zu pixels%s%s%s%s"
		    "%s, mirrors %#x\n", ids[i], r.x, r.y, r.w, r.h,
		    wide(ids[i]), high(ids[i]),
		    online(ids[i]) ? ", online" : "",
		    active(ids[i]) ? ", active" : "",
		    asleep(ids[i]) ? ", asleep" : "",
		    builtin(ids[i]) ? ", built-in" : "",
		    inset(ids[i]) ? ", in a mirror set" : "",
		    mirrors(ids[i]));
	}
}

/*
 * Mode m made the built-in display's and kept in WindowServer's preferences,
 * which it starts with if it can (see builtin_mode).
 */
static int
builtin_setmode(uint32_t id, void *m)
{
	int (*begin)(config_t *) = sym("CGBeginDisplayConfiguration");
	int (*mode)(config_t, uint32_t, void *, void *) =
	    sym("CGConfigureDisplayWithDisplayMode");
	int (*complete)(config_t, int) = sym("CGCompleteDisplayConfiguration");
	int (*cancel)(config_t) = sym("CGCancelDisplayConfiguration");
	config_t config;
	int error;

	if ((error = begin(&config)) != 0)
		return (error);
	if ((error = mode(config, id, m, NULL)) != 0) {
		(void)cancel(config);
		return (error);
	}
	/* 2: kCGConfigurePermanently */
	return (complete(config, 2));
}

/*
 * Display id's mode of pw x ph pixels at two pixels a point (the one a
 * display of darwin.ko's is to be in: WindowServer's own choice is the
 * mode of one pixel a point for a small display and for the built-in one,
 * and after a change of size something else), made its mode if set; with
 * list, all its modes printed.  False if there is no such mode or it wasn't
 * taken.
 */
static int
display_mode(uint32_t id, size_t pw, size_t ph, int set, int list)
{
	void *(*all)(uint32_t, void *) = sym("CGDisplayCopyAllDisplayModes");
	size_t (*width)(void *) = sym("CGDisplayModeGetWidth");
	size_t (*height)(void *) = sym("CGDisplayModeGetHeight");
	size_t (*pwidth)(void *) = sym("CGDisplayModeGetPixelWidth");
	size_t (*pheight)(void *) = sym("CGDisplayModeGetPixelHeight");
	double (*rate)(void *) = sym("CGDisplayModeGetRefreshRate");
	uint32_t (*flags)(void *) = sym("CGDisplayModeGetIOFlags");
	int (*usable)(void *) = sym("CGDisplayModeIsUsableForDesktopGUI");
	void *(*current)(uint32_t) = sym("CGDisplayCopyDisplayMode");
	int (*setmode)(uint32_t, void *, void *) =
	    sym("CGDisplaySetDisplayMode");
	int (*builtin)(uint32_t) = sym("CGDisplayIsBuiltin");
	void *(*dict)(void *, const void **, const void **, long, const void *,
	    const void *) = dlsym(RTLD_DEFAULT, "CFDictionaryCreate");
	long (*count)(void *) = dlsym(RTLD_DEFAULT, "CFArrayGetCount");
	void *(*at)(void *, long) = dlsym(RTLD_DEFAULT, "CFArrayGetValueAtIndex");
	void (*release)(void *) = dlsym(RTLD_DEFAULT, "CFRelease");
	const void *key = *(void **)sym("kCGDisplayShowDuplicateLowResolutionModes");
	const void *yes = *(void **)dlsym(RTLD_DEFAULT, "kCFBooleanTrue");
	void *opts, *modes, *m, *now;
	long i, n;
	int error = -1;

	/* (with the modes of two pixels a point, which aren't listed else) */
	opts = dict(NULL, &key, &yes, 1,
	    dlsym(RTLD_DEFAULT, "kCFTypeDictionaryKeyCallBacks"),
	    dlsym(RTLD_DEFAULT, "kCFTypeDictionaryValueCallBacks"));
	modes = all(id, opts);
	release(opts);
	if (modes == NULL)
		return (0);
	now = current(id);
	if (list && now != NULL)
		printf("  current: %zux%zu points, %zux%zu pixels\n", width(now),
		    height(now), pwidth(now), pheight(now));
	n = count(modes);
	for (i = 0; i < n; i++) {
		m = at(modes, i);
		if (list)
			printf("  mode %ld: %zux%zu points, %zux%zu pixels, "
			    "%.0f Hz, flags %#x%s\n", i, width(m), height(m),
			    pwidth(m), pheight(m), rate(m), flags(m),
			    usable(m) ? ", usable" : "");
		if (error != 0 && pwidth(m) == pw && pheight(m) == ph &&
		    2 * width(m) == pw && 2 * height(m) == ph) {
			if (!set || (now != NULL && width(now) == width(m) &&
			    pwidth(now) == pw && pheight(now) == ph))
				error = 0;
			else {
				error = builtin(id) ? builtin_setmode(id, m) :
				    setmode(id, m, NULL);
				printf("display %#x: mode %zux%zu points of "
				    "%zux%zu pixels: %d\n", id, width(m),
				    height(m), pw, ph, error);
			}
		}
	}
	if (now != NULL)
		release(now);
	release(modes);
	return (error == 0);
}

/*
 * This program run with args (args[0] is filled in), in a process of its
 * own: true if it exited with 0.
 */
static int
run_self(char **args)
{
	extern char **environ;
	char path[1024];
	pid_t pid;
	int status;

	if (proc_pidpath(getpid(), path, sizeof(path)) <= 0)
		return (0);
	args[0] = path;
	if (posix_spawn(&pid, path, NULL, NULL, args, environ) != 0)
		return (0);
	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR)
			return (0);
	return (WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/*
 * The same, set, by a process of its own ("eclipse-darwin-display-agent mode
 * ID W H"): CoreGraphics may still have the display's modes as they were
 * here, without the new size's.
 */
static int
display_mode_fresh(uint32_t id, size_t pw, size_t ph)
{
	char ids[16], ws[16], hs[16];
	char *args[] = { NULL, "mode", ids, ws, hs, NULL };

	snprintf(ids, sizeof(ids), "%#x", id);
	snprintf(ws, sizeof(ws), "%zu", pw);
	snprintf(hs, sizeof(hs), "%zu", ph);
	return (run_self(args));
}

/*
 * The built-in display, if it is in the mode WindowServer takes when it has
 * none (all of its pixels, one a point), in the one of two pixels a point;
 * another, chosen in System Settings, is left.  To be done at each start:
 * WindowServer's preferences are for all of the displays at once, and it
 * leaves them all aside when one has no such mode any more, as a display
 * that had a window's size.
 *
 * In a process of its own: in the agent's, CoreGraphics went on having the
 * displays displays_power turned off as active, and it tried again three
 * times a second.
 */
static void
builtin_mode(void)
{
	int (*get)(uint32_t, uint32_t *, uint32_t *) =
	    sym("CGGetActiveDisplayList");
	int (*builtin)(uint32_t) = sym("CGDisplayIsBuiltin");
	void *(*current)(uint32_t) = sym("CGDisplayCopyDisplayMode");
	size_t (*width)(void *) = sym("CGDisplayModeGetWidth");
	size_t (*pwidth)(void *) = sym("CGDisplayModeGetPixelWidth");
	size_t (*pheight)(void *) = sym("CGDisplayModeGetPixelHeight");
	uint32_t (*flags)(void *) = sym("CGDisplayModeGetIOFlags");
	void (*release)(void *) = dlsym(RTLD_DEFAULT, "CFRelease");
	uint32_t ids[32], n = 0, i;
	size_t w, h;
	void *now;
	int fresh;

	if (get(32, ids, &n) != 0)
		return;
	for (i = 0; i < n && !builtin(ids[i]); i++)
		;
	if (i == n || (now = current(ids[i])) == NULL)
		return;
	w = pwidth(now);
	h = pheight(now);
	/* 0x4: kDisplayModeDefaultFlag */
	fresh = width(now) == w && (flags(now) & 0x4) != 0;
	release(now);
	if (fresh)
		(void)display_mode_fresh(ids[i], w, h);
}

/*
 * sysctlbyname as the system call (274).  libc's looks the name up first
 * (sysctl {0, 3}), and darwin.ko translates only Darwin's names there; its
 * own compat.darwin.* names go through the system call alone.
 */
static int
ksysctl(const char *name, void *old, size_t *oldlen, void *new, size_t newlen)
{

	return (syscall(274, name, strlen(name), old, oldlen, new, newlen));
}

#define	AS	"/System/Library/Frameworks/ApplicationServices.framework/" \
		"ApplicationServices"
#define	UTF8	0x08000100		/* kCFStringEncodingUTF8 */
/* The menu bar's height in points, which a window is put under. */
#define	MENU_BAR	31

struct pt { double x, y; };

/* Accessibility (HIServices) and CoreFoundation, loaded by ax_init. */
static int (*ax_trusted)(void);
static void *(*ax_app)(int);
static int (*ax_copy)(void *, void *, void **);
static int (*ax_set)(void *, void *, void *);
static int (*ax_timeout)(void *, float);
static int (*ax_window)(void *, uint32_t *);
static void *(*ax_value)(int, const void *);
static int (*ax_get)(void *, int, void *);
static void *(*cf_str)(void *, const char *, uint32_t);
static long (*cf_count)(void *);
static void *(*cf_at)(void *, long);
static const void *(*cf_dict)(void *, const void *);
static int (*cf_number)(const void *, int, void *);
static int (*cf_equal)(const void *, const void *);
static void (*cf_release)(void *);
static void (*cf_show)(void *);
static int (*ax_act)(void *, void *);
static int (*cf_cstring)(void *, char *, long, uint32_t);
static int (*ax_settable)(void *, void *, unsigned char *);
static void *s_windows, *s_position, *s_size, *s_title, *s_subrole,
    *s_standard, *s_pid, *s_layer, *s_close, *s_press, *s_raise, *s_main,
    *s_frontmost, *s_onscreen, *s_bounds, *s_modal, *s_children, *s_role,
    *s_sheet, *s_minimize, *s_enabled, *cf_true;

/*
 * The agent's windows: display N (1..) is window wins[N].wid's, of process
 * wins[N].pid; placed once the display is in the desktop.
 */
#define	WINS	16
static struct {
	uint32_t wid;
	int pid;
	int placed, seen;
	struct pt to, fill;	/* where it was last put, and how big */
	char title[128];	/* its title, as the host window has it */
	unsigned w, h;		/* the display's pixels */
	/* from the display's host window (agent_events): */
	unsigned want_w, want_h; /* the size it was given, if not 0 */
	uint64_t want_ms;	/* and when */
	int moded, modetries;	/* the display's mode is set (2: can't be) */
	uint64_t mode_ms;	/* tried since */
	int close, focus;	/* its close button; it has the keyboard */
	/*
	 * A window of a fixed size (its AXSize can't be set: Settings, About
	 * This Mac) is left that size at its display's top left, and the
	 * host window shows that part alone (compat.darwin.pvgpu_crop):
	 * crop_w x crop_h, the pixels asked for.
	 */
	int fixed;
	unsigned crop_w, crop_h;
	/*
	 * Its application has no menu bar (an accessory one, LSUIElement:
	 * System Information's About This Mac): the menu bar above it is
	 * another application's, greyed on this display, and its menus
	 * opened on that one's display; a fixed window is shown without it.
	 */
	int nomenu;
} wins[WINS];
static uint64_t now_ms;
/*
 * The windows are looked at by a thread of their own (windows_thread), as
 * the main one waits in darwin.ko for the pointer: wins_lock is for wins[]
 * and now_ms, wins_asked wakes that thread at once, and hurry says a
 * window is on its way to its display (looked at again right away).
 */
static pthread_mutex_t wins_lock = PTHREAD_MUTEX_INITIALIZER;
static int hurry;
/*
 * Whether the built-in display's host window is shown (agent_windows);
 * the first window's display takes it (display_take).
 */
static int main_shown = 1;
/* whether any window has had a display (agent_windows) */
static int took;
/*
 * The whole desktop, asked for by apple-desktop (apple-open.c): the
 * built-in display's host window kept shown, and a window opened on that
 * display left there (desktop_window).  DESKTOP_FILE's number, new for
 * each request: one not seen before brings the host window to the
 * workspace the command was run on (closed and opened again).  Its close
 * button ends it (desktop_close, from agent_events), once what is on it
 * has closed (desktop_closing): DESKTOP_CLOSED, the agent's own file, says
 * which number was closed.
 */
#define	DESKTOP_FILE	"/private/tmp/eclipse-darwin.displays.desktop"
#define	DESKTOP_CLOSED	"/private/tmp/eclipse-darwin.displays.desktop-closed"
#define	OPENS_FILE	"/private/tmp/eclipse-darwin.displays.opens"
#define	OPENS_SECS	90	/* apple-open's OPEN_GRACE */
static long desktop_gen, desktop_seen;
static int desktop_on, desktop_close;
/* the built-in display's host window's size, pixels (agent_events) */
static unsigned main_w, main_h;
/*
 * What the host windows asked (agent_events' lines), queued by the main
 * thread for that one under ev_lock alone: the main thread warps the
 * cursor between displays, which waited for a whole look at the windows
 * (Accessibility calls into every application) when it took wins_lock, and
 * switching windows was choppy.  asked: something is queued (wins_asked,
 * on ev_lock, wakes the windows thread).
 */
#define	EVQ	8
#define	EVLEN	256
static pthread_mutex_t ev_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wins_asked = PTHREAD_COND_INITIALIZER;
static char evq[EVQ][EVLEN];
static int evq_n, asked;

static uint64_t
clock_ms(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return ((uint64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000);
}

static void
ax_init(void)
{
	void *as = dlopen(AS, RTLD_NOW);

	if (as == NULL) {
		fprintf(stderr, "eclipse-darwin-display-agent: %s\n", dlerror());
		exit(1);
	}
	ax_trusted = dlsym(as, "AXIsProcessTrusted");
	ax_app = dlsym(as, "AXUIElementCreateApplication");
	ax_copy = dlsym(as, "AXUIElementCopyAttributeValue");
	ax_set = dlsym(as, "AXUIElementSetAttributeValue");
	ax_timeout = dlsym(as, "AXUIElementSetMessagingTimeout");
	ax_window = dlsym(as, "_AXUIElementGetWindow");
	ax_value = dlsym(as, "AXValueCreate");
	ax_get = dlsym(as, "AXValueGetValue");
	cf_str = dlsym(RTLD_DEFAULT, "CFStringCreateWithCString");
	cf_count = dlsym(RTLD_DEFAULT, "CFArrayGetCount");
	cf_at = dlsym(RTLD_DEFAULT, "CFArrayGetValueAtIndex");
	cf_dict = dlsym(RTLD_DEFAULT, "CFDictionaryGetValue");
	cf_number = dlsym(RTLD_DEFAULT, "CFNumberGetValue");
	cf_equal = dlsym(RTLD_DEFAULT, "CFEqual");
	cf_release = dlsym(RTLD_DEFAULT, "CFRelease");
	cf_show = dlsym(RTLD_DEFAULT, "CFShow");
	if (ax_trusted == NULL || ax_app == NULL || ax_copy == NULL ||
	    ax_set == NULL || ax_timeout == NULL || ax_window == NULL ||
	    ax_value == NULL || ax_get == NULL || cf_str == NULL ||
	    cf_dict == NULL || cf_number == NULL || cf_equal == NULL) {
		fprintf(stderr, "eclipse-darwin-display-agent: Accessibility: a function is "
		    "missing\n");
		exit(1);
	}
	s_windows = cf_str(NULL, "AXWindows", UTF8);
	s_position = cf_str(NULL, "AXPosition", UTF8);
	s_size = cf_str(NULL, "AXSize", UTF8);
	s_title = cf_str(NULL, "AXTitle", UTF8);
	s_subrole = cf_str(NULL, "AXSubrole", UTF8);
	s_standard = cf_str(NULL, "AXStandardWindow", UTF8);
	s_pid = cf_str(NULL, "kCGWindowOwnerPID", UTF8);
	s_layer = cf_str(NULL, "kCGWindowLayer", UTF8);
	s_close = cf_str(NULL, "AXCloseButton", UTF8);
	s_minimize = cf_str(NULL, "AXMinimizeButton", UTF8);
	s_enabled = cf_str(NULL, "AXEnabled", UTF8);
	s_press = cf_str(NULL, "AXPress", UTF8);
	s_raise = cf_str(NULL, "AXRaise", UTF8);
	s_main = cf_str(NULL, "AXMain", UTF8);
	s_frontmost = cf_str(NULL, "AXFrontmost", UTF8);
	s_onscreen = cf_str(NULL, "kCGWindowIsOnscreen", UTF8);
	s_bounds = cf_str(NULL, "kCGWindowBounds", UTF8);
	s_modal = cf_str(NULL, "AXModal", UTF8);
	s_children = cf_str(NULL, "AXChildren", UTF8);
	s_role = cf_str(NULL, "AXRole", UTF8);
	s_sheet = cf_str(NULL, "AXSheet", UTF8);
	ax_act = dlsym(as, "AXUIElementPerformAction");
	cf_cstring = dlsym(RTLD_DEFAULT, "CFStringGetCString");
	ax_settable = dlsym(as, "AXUIElementIsAttributeSettable");
	if (ax_act == NULL || cf_cstring == NULL || ax_settable == NULL ||
	    dlsym(RTLD_DEFAULT, "kCFBooleanTrue") == NULL) {
		fprintf(stderr, "eclipse-darwin-display-agent: Accessibility: a function is "
		    "missing\n");
		exit(1);
	}
	cf_true = *(void **)dlsym(RTLD_DEFAULT, "kCFBooleanTrue");
}

/*
 * What the displays' host windows ask (darwin_pvgpu.c's
 * pvgpu_window_event), from the rest of compat.darwin.pvgpu_cursor's line:
 * " focus closemask" and " index:WIDTHxHEIGHT"s.  Noted for
 * agent_window; true if there is anything for it to do.
 */
static int
agent_events(const char *s)
{
	static unsigned focused;
	unsigned focus, mask, d, w, h;
	int n = 0, any = 0;

	if (sscanf(s, "%u %x%n", &focus, &mask, &n) < 2)
		return (0);
	if (focus != focused) {
		focused = focus;
		if (focus != 0 && focus < WINS && wins[focus].wid != 0)
			wins[focus].focus = any = 1;
	}
	for (d = 1; d < WINS; d++)
		if ((mask & (1u << d)) != 0 && wins[d].wid != 0)
			wins[d].close = any = 1;
	/* the built-in display's: the desktop's, if it is shown */
	if ((mask & 1u) != 0)
		desktop_close = any = 1;
	for (s += n; sscanf(s, " %u:%ux%u%n", &d, &w, &h, &n) == 3; s += n) {
		if (d == 0) {
			/* (for the display that takes it: display_take) */
			main_w = w & ~1u;
			main_h = h & ~1u;
			continue;
		}
		if (d >= WINS || wins[d].wid == 0)
			continue;
		/* (whole points) */
		wins[d].want_w = w & ~1u;
		wins[d].want_h = h & ~1u;
		wins[d].want_ms = now_ms;
		any = 1;
	}
	return (any);
}

/* An Accessibility window's place and size in points; false without. */
static int
ax_frame(void *win, struct pt *pos, struct pt *size)
{
	void *v;
	int ok = 1;

	v = NULL;
	if (ax_copy(win, s_position, &v) == 0 && v != NULL) {
		/* 1: kAXValueCGPointType; 2: kAXValueCGSizeType */
		ax_get(v, 1, pos);
		cf_release(v);
	} else
		ok = 0;
	v = NULL;
	if (ax_copy(win, s_size, &v) == 0 && v != NULL) {
		ax_get(v, 2, size);
		cf_release(v);
	} else
		ok = 0;
	return (ok);
}

static void
ax_place(void *win, struct pt pos, struct pt size)
{
	void *p = ax_value(1, &pos), *s = ax_value(2, &size);

	/*
	 * The place first and last: the size is kept to the screen the
	 * window is on, and the place to where the whole window fits.
	 */
	ax_set(win, s_position, p);
	ax_set(win, s_size, s);
	ax_set(win, s_position, p);
	cf_release(p);
	cf_release(s);
}

static int
display_set(unsigned index, unsigned width, unsigned height)
{
	char buf[48];

	snprintf(buf, sizeof(buf), "%u %u %u", index, width, height);
	return (ksysctl("compat.darwin.pvgpu_display", NULL, NULL, buf,
	    strlen(buf) + 1));
}

/*
 * The displays no window has are off in WindowServer: plugged in, but not
 * in the desktop, so nothing is drawn for them (each had a wallpaper of its
 * own, on the lock screen a 4K video decoded once a display).  They aren't
 * unplugged, as one plugged in later has no menu bar (darwin_pvgpu.c's
 * pvgpu_display_set): one turned off and on again has its menu bar and its
 * place (without CGConfigureDisplayOrigin, which fails for one that is
 * off).
 *
 * display_ids[N]: display N's ID (its serial number is N), as one that is
 * off isn't in any list.  They stay off when the agent ends, so the IDs are
 * in IDS_FILE too, for the next agent.  WindowServer starts with all of the
 * displays on, so those of a session before this one are replaced.
 */
#define	IDS_FILE	"/private/tmp/eclipse-darwin.displays.ids"
static uint32_t display_ids[WINS];

/* The IDs an agent before this one left. */
static void
displays_load(void)
{
	unsigned d, id;
	FILE *f;

	if ((f = fopen(IDS_FILE, "r")) == NULL)
		return;
	while (fscanf(f, "%u %u", &d, &id) == 2)
		if (d > 0 && d < WINS)
			display_ids[d] = id;
	fclose(f);
}

/* The displays that are on, kept in display_ids and IDS_FILE. */
static void
displays_find(void)
{
	int (*get)(uint32_t, uint32_t *, uint32_t *) =
	    sym("CGGetOnlineDisplayList");
	int (*builtin)(uint32_t) = sym("CGDisplayIsBuiltin");
	uint32_t (*serial)(uint32_t) = sym("CGDisplaySerialNumber");
	uint32_t ids[32], n = 0, i, s;
	int new = 0;
	FILE *f;

	if (get(32, ids, &n) != 0)
		return;
	for (i = 0; i < n && i < 32; i++) {
		s = builtin(ids[i]) ? 0 : serial(ids[i]);
		if (s > 0 && s < WINS && display_ids[s] != ids[i]) {
			display_ids[s] = ids[i];
			new = 1;
		}
	}
	if (!new || (f = fopen(IDS_FILE, "w")) == NULL)
		return;
	for (i = 1; i < WINS; i++)
		if (display_ids[i] != 0)
			fprintf(f, "%u %u\n", i, display_ids[i]);
	fclose(f);
}

/*
 * "power ON ID...": the displays with these IDs turned on or off, those
 * that aren't already, in one change of the desktop.  False if that failed.
 */
static int
power(int on, char **ids, int n)
{
	int (*active)(uint32_t) = sym("CGDisplayIsActive");
	int (*begin)(config_t *) = sym("CGBeginDisplayConfiguration");
	int (*complete)(config_t, int) = sym("CGCompleteDisplayConfiguration");
	int (*cancel)(config_t) = sym("CGCancelDisplayConfiguration");
	int (*enable)(config_t, uint32_t, int) =
	    sym("SLSConfigureDisplayEnabled");
	config_t config;
	uint32_t id;
	int error, i;

	if ((error = begin(&config)) == 0) {
		for (i = 0; i < n && error == 0; i++) {
			id = (uint32_t)strtoul(ids[i], NULL, 0);
			if (!active(id) != !on)
				error = enable(config, id, on);
		}
		/* 1: kCGConfigureForSession */
		if (error != 0)
			(void)cancel(config);
		else
			error = complete(config, 1);
	}
	if (error != 0)
		printf("displays: not turned %s, error %d\n", on ? "on" :
		    "off", error);
	return (error == 0);
}

/*
 * The displays in mask (bit N: display N) turned on or off, those that
 * aren't already; false if that failed.
 *
 * By a process of its own: in the one that does it, CoreGraphics may keep
 * the other displays as they were.  A display that got a new size while
 * another was turned off (one of two host windows side by side closed) had
 * its old bounds in the agent from then on: its window was never placed
 * again, and cursor_keep took the cursor back to the old bounds' middle
 * whenever it went past them.
 */
static int
displays_power(unsigned mask, int on)
{
	int (*active)(uint32_t) = sym("CGDisplayIsActive");
	char ids[WINS][16];
	char *args[WINS + 4] = { NULL, "power", on ? "1" : "0" };
	unsigned d;
	int n = 3;

	for (d = 1; d < WINS; d++)
		if ((mask & 1u << d) != 0 && display_ids[d] != 0 &&
		    !active(display_ids[d]) != !on) {
			snprintf(ids[d], sizeof(ids[d]), "%#x",
			    display_ids[d]);
			args[n++] = ids[d];
		}
	return (n == 3 || run_self(args));
}


/*
 * Display index taken for a window: while the built-in display's host
 * window is shown and no window has a display yet (the session starting:
 * that window showed the Apple logo and its progress bar), the display
 * takes that host window instead of opening one, and the built-in display
 * has none; else display_set.  Taking it, the display is made the size of
 * that host window at once (*wp, *hp), as for a host window's new size:
 * the host tells that size as soon as it gives the window, and a display
 * resized right after the window was moved onto it left the window placed
 * 65 points low and moved again, with old pieces of it drawn over it
 * (ghost toolbars, flickering).
 */
static void display_size(unsigned, unsigned, unsigned *, unsigned *);

static int
display_take(unsigned index, unsigned *wp, unsigned *hp)
{
	char buf[48];
	unsigned d;

	for (d = 1; d < WINS && wins[d].wid == 0; d++)
		;
	took = 1;
	if (!main_shown || d < WINS || desktop_on)
		return (display_set(index, *wp, *hp));
	if (main_w != 0 && main_h != 0)
		display_size(main_w, main_h, wp, hp);
	snprintf(buf, sizeof(buf), "%u %u %u 0", index, *wp, *hp);
	if (ksysctl("compat.darwin.pvgpu_display", NULL, NULL, buf,
	    strlen(buf) + 1) != 0)
		return (-1);
	main_shown = 0;
	printf("display %u: takes the built-in display's window\n", index);
	return (0);
}

/*
 * The display for a host window (or an Apple window) of w x h pixels: of
 * that shape, and no smaller than WindowServer has a mode of two pixels a
 * point for (darwin_pvgpu.c's pvgpu_display_set: 1600x1200 and 1920x1080
 * had one, 1742x1016 and 1600x1000 not).  A smaller window shows its
 * display scaled down.
 */
static void
display_size(unsigned w, unsigned h, unsigned *dw, unsigned *dh)
{
	double k = 1;

	if (w < 64)
		w = 64;
	if (h < 64)
		h = 64;
	if (w * k < 1600)
		k = 1600.0 / w;
	if (h * k < 1080)
		k = 1080.0 / h;
	if ((double)w * k * h * k < 2000000)
		k *= sqrt(2000000 / ((double)w * k * h * k));
	*dw = ((unsigned)(w * k + 1.5)) & ~1u;
	*dh = ((unsigned)(h * k + 1.5)) & ~1u;
}

/*
 * darwin.ko's display index in the desktop: its bounds in *r and its ID in
 * *idp; else false.
 */
static int
display_bounds(unsigned index, rect_t *r, uint32_t *idp)
{
	int (*get)(uint32_t, uint32_t *, uint32_t *) =
	    sym("CGGetActiveDisplayList");
	rect_t (*bounds)(uint32_t) = sym("CGDisplayBounds");
	int (*builtin)(uint32_t) = sym("CGDisplayIsBuiltin");
	uint32_t (*serial)(uint32_t) = sym("CGDisplaySerialNumber");
	uint32_t ids[32], n = 0, i;

	if (get(32, ids, &n) != 0)
		return (0);
	for (i = 0; i < n; i++)
		if ((builtin(ids[i]) ? 0 : serial(ids[i])) == index) {
			*r = bounds(ids[i]);
			*idp = ids[i];
			return (1);
		}
	return (0);
}

/*
 * Process pid's NSRunningApplication activationPolicy: 0 regular (in the
 * Dock, with a menu bar of its own), 1 accessory, 2 prohibited; -1 if it
 * isn't an application.
 */
static long
app_policy(int pid)
{
	static void *(*get_class)(const char *), *(*sel)(const char *);
	static void *msg;
	void *app;

	if (msg == NULL) {
		(void)dlopen("/System/Library/Frameworks/AppKit.framework/"
		    "AppKit", RTLD_NOW);
		get_class = dlsym(RTLD_DEFAULT, "objc_getClass");
		sel = dlsym(RTLD_DEFAULT, "sel_registerName");
		msg = dlsym(RTLD_DEFAULT, "objc_msgSend");
		if (get_class == NULL || sel == NULL || msg == NULL) {
			msg = NULL;
			return (-1);
		}
	}
	app = ((void *(*)(void *, void *, int))msg)(
	    get_class("NSRunningApplication"),
	    sel("runningApplicationWithProcessIdentifier:"), pid);
	return (app == NULL ? -1 :
	    ((long (*)(void *, void *))msg)(app, sel("activationPolicy")));
}

/*
 * Whether process pid is an application with a menu bar of its own; one
 * that isn't an application counts as having one.
 */
static int
app_has_menu(int pid)
{

	return (app_policy(pid) <= 0);
}

/* Display d's host window shows w x h pixels from 0, y (0 x 0: all). */
static int
crop_set(unsigned d, unsigned w, unsigned h, unsigned y)
{
	char msg[64];

	snprintf(msg, sizeof(msg), "%u %u %u 0 %u", d, w, h, y);
	return (ksysctl("compat.darwin.pvgpu_crop", NULL, NULL, msg,
	    strlen(msg) + 1));
}

/*
 * One standard window of process pid: given a display of its size if it
 * has none (and one is free), and kept filling that display under the
 * menu bar.
 */
/* A number from file path (a line of text); 0 without. */
static long
file_number(const char *path)
{
	char buf[32];
	ssize_t n;
	int fd;

	if ((fd = open(path, O_RDONLY)) < 0)
		return (0);
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return (0);
	buf[n] = '\0';
	return (strtol(buf, NULL, 10));
}

/* desktop_gen and desktop_on, from DESKTOP_FILE and DESKTOP_CLOSED */
static void
desktop_read(void)
{

	desktop_gen = file_number(DESKTOP_FILE);
	desktop_on = desktop_gen != 0 &&
	    desktop_gen != file_number(DESKTOP_CLOSED);
}

/*
 * Whether process pid is an application apple-open opened lately (an
 * OPENS_FILE line of the last OPENS_SECS): APP a name ("Safari": its path
 * has /Safari.app/) or the application's path.
 */
static int
opened_app(int pid)
{
	char path[1024], line[256], needle[260], *app;
	time_t now = time(NULL);
	size_t len;
	long t;
	int found = 0, n;
	FILE *f;

	if (proc_pidpath(pid, path, sizeof(path)) <= 0 ||
	    (f = fopen(OPENS_FILE, "r")) == NULL)
		return (0);
	while (!found && fgets(line, sizeof(line), f) != NULL) {
		n = 0;
		if (sscanf(line, "%ld %n", &t, &n) < 1 || n == 0 ||
		    now - t > OPENS_SECS)
			continue;
		app = line + n;
		app[strcspn(app, "\n")] = '\0';
		while ((len = strlen(app)) > 1 && app[len - 1] == '/')
			app[--len] = '\0';
		if (len == 0)
			continue;
		if (app[0] == '/')
			snprintf(needle, sizeof(needle), "%s/", app);
		else if (len > 4 && strcasecmp(app + len - 4, ".app") == 0)
			snprintf(needle, sizeof(needle), "/%s/", app);
		else
			snprintf(needle, sizeof(needle), "/%s.app/", app);
		found = app[0] == '/' ? strncmp(path, needle,
		    strlen(needle)) == 0 : strcasestr(path, needle) != NULL;
	}
	fclose(f);
	return (found);
}

/*
 * Whether a new window of process pid at pos, size is to stay where it is,
 * on the desktop: while the desktop is shown, one opened on the built-in
 * display but not by apple-open (from the Dock, the Finder on the desktop,
 * a menu there).  The others get a display of their own; and a window
 * that finds no display left stays where it is (on the desktop, if it is
 * shown; else the built-in display's host window is shown for it).
 */
static int
desktop_window(int pid, struct pt pos, struct pt size)
{
	uint32_t id;
	rect_t r;
	double cx = pos.x + size.x / 2, cy = pos.y + size.y / 2;

	if (!desktop_on || !display_bounds(0, &r, &id))
		return (0);
	if (cx < r.x || cx >= r.x + r.w || cy < r.y || cy >= r.y + r.h)
		return (0);
	return (!opened_app(pid));
}

/* Whether win has a minimize button that is on: an alert has none. */
static int
can_minimize(void *win)
{
	void *button = NULL, *on = NULL;
	int yes;

	if (ax_copy(win, s_minimize, &button) != 0 || button == NULL)
		return (0);
	yes = ax_copy(button, s_enabled, &on) == 0 && on != NULL &&
	    cf_equal(on, cf_true);
	if (on != NULL)
		cf_release(on);
	cf_release(button);
	return (yes);
}

/*
 * Whether window wid, which doesn't take another size, is to be asked again:
 * for 3 seconds from the first time.
 */
static int
size_asked(uint32_t wid)
{
	static struct { uint32_t wid; uint64_t ms; } asked[WINS];
	static unsigned next;
	unsigned i;

	for (i = 0; i < WINS; i++)
		if (asked[i].wid == wid)
			return (now_ms - asked[i].ms < 3000);
	asked[next].wid = wid;
	asked[next].ms = now_ms;
	next = (next + 1) % WINS;
	return (1);
}

static void
agent_window(int pid, void *app, void *win)
{
	struct pt pos, size, to, fill;
	uint32_t wid = 0;
	unsigned d, spare = 0, dw, dh, cw, ch;
	uint32_t id;
	void *button, *v;
	char wt[96], at[32], title[128], msg[144];
	unsigned char settable;
	int fixed, nomenu;
	unsigned cy;
	rect_t r;

	if (ax_window(win, &wid) != 0 || wid == 0)
		return;
	for (d = 1; d < WINS; d++) {
		if (wins[d].wid == wid && wins[d].pid == pid)
			break;
		if (wins[d].wid == 0 && spare == 0)
			spare = d;
	}
	if (d == WINS) {
		if (spare == 0 || !ax_frame(win, &pos, &size) ||
		    desktop_window(pid, pos, size))
			return;
		/* (2 pixels a point; no display left: ENXIO, and it stays) */
		display_size(2 * (unsigned)size.x,
		    2 * ((unsigned)size.y + MENU_BAR), &dw, &dh);
		r.w = 0;
		(void)displays_power(1u << spare, 1);
		(void)display_bounds(spare, &r, &id);
		/*
		 * A window of a fixed size: its host window's crop first, so
		 * that window is fixed in size from its start (two pixels a
		 * point, the mode display_mode sets; corrected below if not)
		 */
		settable = 1;
		fixed = ax_settable(win, s_size, &settable) == 0 && !settable;
		nomenu = fixed && !app_has_menu(pid);
		if (!fixed) {
			/*
			 * An alert (the Finder's "can't complete the operation")
			 * says its size can be set and keeps it: asked to fill
			 * its display it stayed a small panel in the corner of a
			 * big host window.  So a window that doesn't take a
			 * bigger size is one of a fixed size too, and such a one
			 * is shown alone, without the menu bar.
			 */
			/*
			 * (Nor a smaller one: a window as big as its screen
			 * doesn't grow, and one at its smallest doesn't shrink.)
			 */
			struct pt other = size, got_pos, got;

			other.x += 32;
			other.y += 32;
			ax_place(win, pos, other);
			if (ax_frame(win, &got_pos, &got) && got.x == size.x &&
			    got.y == size.y && size.x > 64 && size.y > 64) {
				other.x = size.x - 32;
				other.y = size.y - 32;
				ax_place(win, pos, other);
				if (ax_frame(win, &got_pos, &got) &&
				    got.x == size.x && got.y == size.y) {
					/*
					 * An application that is still opening
					 * keeps its size a while too (System
					 * Settings): a window that isn't an
					 * alert, as it can be minimized, is
					 * asked again for 3 seconds.
					 */
					fixed = 1;
					nomenu = !can_minimize(win);
					if (!nomenu && size_asked(wid)) {
						hurry = 1;
						return;
					}
				}
			}
		}
		cw = ch = 0;
		if (fixed) {
			cw = 2 * (unsigned)size.x;
			ch = 2 * ((unsigned)size.y + (nomenu ? 0 : MENU_BAR));
			(void)crop_set(spare, cw, ch, nomenu ? 2 * MENU_BAR : 0);
		}
		if (display_take(spare, &dw, &dh) != 0) {
			if (fixed)
				(void)crop_set(spare, 0, 0, 0);
			return;
		}
		/*
		 * Off the display it opened on (another window's) at once,
		 * to where its own is now; it is made to fill it below, once
		 * that display has its size and mode.
		 */
		if (r.w != 0) {
			to.x = r.x;
			to.y = r.y + MENU_BAR;
			ax_place(win, to, size);
		}
		hurry = 1;
		d = spare;
		memset(&wins[d], 0, sizeof(wins[d]));
		wins[d].wid = wid;
		wins[d].pid = pid;
		wins[d].w = dw;
		wins[d].h = dh;
		wins[d].fixed = fixed;
		wins[d].nomenu = nomenu;
		wins[d].crop_w = cw;
		wins[d].crop_h = ch;
		printf("window %u of %d: display %u, %.0fx%.0f%s%s\n", wid, pid,
		    d, size.x, size.y, wins[d].fixed ? ", a fixed size" : "",
		    nomenu ? ", no menu bar" : "");
	}
	wins[d].seen = 1;
	if (wins[d].close) {
		/* the host window's close button: the window's own */
		wins[d].close = 0;
		button = NULL;
		if (ax_copy(win, s_close, &button) == 0 && button != NULL) {
			ax_act(button, s_press);
			cf_release(button);
		}
		printf("window %u: closed from its host window\n", wid);
		return;
	}
	if (wins[d].focus) {
		/* the host window has the keyboard: the active window */
		wins[d].focus = 0;
		ax_set(app, s_frontmost, cf_true);
		ax_set(win, s_main, cf_true);
		ax_act(win, s_raise);
	}
	/* the window's title and its application's name: the host window's */
	wt[0] = at[0] = '\0';
	v = NULL;
	if (ax_copy(win, s_title, &v) == 0 && v != NULL) {
		(void)cf_cstring(v, wt, sizeof(wt), UTF8);
		cf_release(v);
	}
	v = NULL;
	if (ax_copy(app, s_title, &v) == 0 && v != NULL) {
		(void)cf_cstring(v, at, sizeof(at), UTF8);
		cf_release(v);
	}
	snprintf(title, sizeof(title), "%s%s%s", wt, wt[0] != '\0' &&
	    at[0] != '\0' ? " \xe2\x80\x94 " : "", at);
	if (title[0] != '\0' && strcmp(title, wins[d].title) != 0) {
		strlcpy(wins[d].title, title, sizeof(wins[d].title));
		snprintf(msg, sizeof(msg), "%u %s", d, title);
		(void)ksysctl("compat.darwin.pvgpu_title", NULL, NULL, msg,
		    strlen(msg) + 1);
	}
	/*
	 * The host window's size, once it has stayed a quarter of a second:
	 * the display at that size (display_size).  (Not for a window of a
	 * fixed size: its host window shows it as it is.)
	 */
	if (wins[d].fixed)
		wins[d].want_w = 0;
	if (wins[d].want_w != 0)
		hurry = 1;
	if (wins[d].want_w != 0 && now_ms - wins[d].want_ms >= 250) {
		display_size(wins[d].want_w, wins[d].want_h, &dw, &dh);
		wins[d].want_w = 0;
		if ((dw != wins[d].w || dh != wins[d].h) &&
		    display_set(d, dw, dh) == 0) {
			printf("window %u: display %u to %ux%u\n", wid, d, dw,
			    dh);
			wins[d].w = dw;
			wins[d].h = dh;
			wins[d].placed = wins[d].moded = 0;
			wins[d].modetries = 0;
			return;
		}
	}
	if (!display_bounds(d, &r, &id))
		return;
	/* the mode of two pixels a point, which isn't WindowServer's choice */
	if (wins[d].moded == 0) {
		hurry = 1;
		/*
		 * (WindowServer may take a while to list a new size's modes:
		 * 10 tries 50 ms apart weren't always enough, so 2 seconds)
		 */
		if (wins[d].modetries++ == 0)
			wins[d].mode_ms = now_ms;
		if (display_mode(id, wins[d].w, wins[d].h, 1, 0) ||
		    display_mode_fresh(id, wins[d].w, wins[d].h))
			wins[d].moded = 1;
		else if (now_ms - wins[d].mode_ms >= 2000) {
			/* (as WindowServer has it, then) */
			printf("window %u: display %u has no mode of %ux%u "
			    "pixels at 2x\n", wid, d, wins[d].w, wins[d].h);
			wins[d].moded = 2;
		}
		return;
	}
	/* (the bounds of the mode set: a display that grew only in height
	 * had the old height a while, and a fixed window's crop from it was
	 * too high) */
	if ((wins[d].moded == 1 && (r.w != wins[d].w / 2 ||
	    r.h != wins[d].h / 2)) ||
	    !ax_frame(win, &pos, &size))
		return;
	to.x = r.x;
	to.y = r.y + MENU_BAR;
	fill.x = r.w;
	fill.y = r.h - MENU_BAR;
	if (wins[d].fixed) {
		/*
		 * As it is, at the top left; the host window shows the menu
		 * bar and it, as big as it has ever been: a window of a fixed
		 * size that changes it (Safari's Settings, a pane at a time)
		 * keeps its host window's size, not one change of the host
		 * window (and a wait for it) a pane.  Two pixels a point, the
		 * mode set (not from r: a display without that mode has its
		 * bounds in another, and a crop from them grew it without end).
		 */
		fill = size;
		/* (without a menu bar: below it, see nomenu) */
		cy = wins[d].nomenu ? 2 * MENU_BAR : 0;
		cw = 2 * (unsigned)size.x;
		ch = 2 * ((unsigned)size.y + MENU_BAR) - cy;
		if (cw < wins[d].crop_w)
			cw = wins[d].crop_w;
		if (ch < wins[d].crop_h)
			ch = wins[d].crop_h;
		/*
		 * Grown past its display: a bigger one, only from a display
		 * with its mode (a display that got none isn't grown again)
		 */
		if ((cw > wins[d].w || cy + ch > wins[d].h) &&
		    wins[d].moded == 1) {
			display_size(cw > wins[d].w ? cw : wins[d].w,
			    cy + ch > wins[d].h ? cy + ch : wins[d].h, &dw, &dh);
			if (display_set(d, dw, dh) == 0) {
				printf("window %u: display %u to %ux%u (%.0fx%.0f"
				    " in %.0fx%.0f points, %ux%u pixels: "
				    "%ux%u)\n", wid, d, dw, dh, size.x, size.y,
				    r.w, r.h, wins[d].w, wins[d].h, cw, ch);
				wins[d].w = dw;
				wins[d].h = dh;
				wins[d].placed = wins[d].moded = 0;
				wins[d].modetries = 0;
				hurry = 1;
				return;
			}
		}
		cw = cw > wins[d].w ? wins[d].w : cw;
		ch = cy + ch > wins[d].h ? wins[d].h - cy : ch;
		if (pos.x == to.x && pos.y == to.y &&
		    (cw != wins[d].crop_w || ch != wins[d].crop_h)) {
			if (crop_set(d, cw, ch, cy) == 0) {
				wins[d].crop_w = cw;
				wins[d].crop_h = ch;
				printf("window %u: display %u shows %ux%u\n",
				    wid, d, cw, ch);
			}
		}
	}
	if (pos.x == to.x && pos.y == to.y && size.x == fill.x &&
	    size.y == fill.y)
		return;
	/* (the displays' places change as others change size) */
	if (to.x != wins[d].to.x || to.y != wins[d].to.y ||
	    fill.x != wins[d].fill.x || fill.y != wins[d].fill.y) {
		wins[d].to = to;
		wins[d].fill = fill;
		wins[d].placed = 0;
	}
	/* (a window that won't take the size is left after a few tries) */
	if (wins[d].placed < 5) {
		hurry = 1;
		ax_place(win, to, fill);
		wins[d].placed++;
		printf("window %u: %.0f,%.0f %.0fx%.0f -> %.0f,%.0f %.0fx%.0f\n",
		    wid, pos.x, pos.y, size.x, size.y, to.x, to.y, fill.x,
		    fill.y);
	}
}

/*
 * An application whose last window closed is asked to quit, as with no
 * Dock and no display of its own nothing of it is left to be seen or
 * used: [NSRunningApplication terminate], which it may refuse (unsaved
 * documents: its sheet is a window again).  leaving[] are the processes
 * that lost their last window, and when.
 */
#define	LEAVING_MS	2000
#define	IDLE_FILE	"/private/tmp/eclipse-darwin.displays.idle"
#define	NOTHING_MS	60000	/* nothing shown this long after the start */
#define	LOCK_FILE	"/private/tmp/eclipse-darwin.displays.lock"
static struct {
	int pid;
	uint64_t ms;
} leaving[WINS];

static void
app_quit(int pid)
{
	static void *(*get_class)(const char *), *(*sel)(const char *);
	static void *msg;
	void *app;

	if (msg == NULL) {
		(void)dlopen("/System/Library/Frameworks/AppKit.framework/"
		    "AppKit", RTLD_NOW);
		get_class = dlsym(RTLD_DEFAULT, "objc_getClass");
		sel = dlsym(RTLD_DEFAULT, "sel_registerName");
		msg = dlsym(RTLD_DEFAULT, "objc_msgSend");
		if (get_class == NULL || sel == NULL || msg == NULL) {
			msg = NULL;
			return;
		}
	}
	app = ((void *(*)(void *, void *, int))msg)(
	    get_class("NSRunningApplication"),
	    sel("runningApplicationWithProcessIdentifier:"), pid);
	printf("process %d: asked to quit%s\n", pid,
	    app == NULL ? " (not an application)" : "");
	if (app != NULL)
		(void)((int (*)(void *, void *))msg)(app, sel("terminate"));
}

/* Process pid lost a window of its own display (has: it has others). */
static void
app_leaving(int pid, int has)
{
	int i, spare = -1;

	for (i = 0; i < WINS; i++) {
		if (leaving[i].pid == pid) {
			if (has)
				leaving[i].pid = 0;
			return;
		}
		if (leaving[i].pid == 0 && spare < 0)
			spare = i;
	}
	if (!has && spare >= 0) {
		leaving[spare].pid = pid;
		leaving[spare].ms = now_ms;
	}
}

/*
 * The desktop's close button: what is on the desktop is closed as at a
 * logout, and only then the desktop's host window (agent_windows), so an
 * application's question (unsaved changes) is seen and answered there.
 * quitting[] are the applications asked to quit: each one in the Dock with
 * no window on a display of its own, whether it has a window or not (it
 * may be hidden).  The others, and the Finder, which is always there, have
 * only their windows on the desktop closed.
 *
 * An application doesn't say that its question was cancelled.  So when
 * something is left QUIT_MS after the last question was seen, the desktop
 * stays; its close button asks again.
 */
#define	QUIT_MS		10000
#define	FINDER		"/System/Library/CoreServices/Finder.app/"
static int quitting[64], nquitting, quit_front;
static uint64_t quit_ms;	/* since when nothing is asked; 0: not closing */
static long quit_gen;		/* the desktop_gen that is closing */

static int
window_has_display(uint32_t wid)
{
	unsigned d;

	for (d = 1; d < WINS; d++)
		if (wins[d].wid == wid)
			return (1);
	return (0);
}

static int
app_is_quitting(int pid)
{
	int i;

	for (i = 0; i < nquitting; i++)
		if (quitting[i] == pid)
			return (1);
	return (0);
}

/* The applications to quit, asked to. */
static void
desktop_quit(void)
{
	static int all[4096];
	char path[1024];
	unsigned d;
	int i, n;

	nquitting = 0;
	quit_front = 0;
	n = proc_listallpids(all, sizeof(all));
	for (i = 0; i < n && nquitting < 64; i++) {
		if (all[i] <= 1 || all[i] == getpid() ||
		    kill(all[i], 0) != 0 ||
		    proc_pidpath(all[i], path, sizeof(path)) <= 0 ||
		    strstr(path, ".app/Contents/MacOS/") == NULL ||
		    strncmp(path, FINDER, sizeof(FINDER) - 1) == 0)
			continue;
		for (d = 1; d < WINS; d++)
			if (wins[d].wid != 0 && wins[d].pid == all[i])
				break;
		/* (nor one apple-open started, its window yet to come) */
		if (d < WINS || app_policy(all[i]) != 0 || opened_app(all[i]))
			continue;
		quitting[nquitting++] = all[i];
		app_quit(all[i]);
	}
}

/* Whether window win asks something: it is modal, or has a sheet. */
static int
window_asks(void *win)
{
	void *v, *role;
	long i, n;
	int asks = 0;

	v = NULL;
	if (ax_copy(win, s_modal, &v) == 0 && v != NULL) {
		asks = v == cf_true;
		cf_release(v);
	}
	v = NULL;
	if (asks || ax_copy(win, s_children, &v) != 0 || v == NULL)
		return (asks);
	n = cf_count(v);
	for (i = 0; i < n && !asks; i++) {
		role = NULL;
		if (ax_copy(cf_at(v, i), s_role, &role) == 0 && role != NULL) {
			asks = cf_equal(role, s_sheet);
			cf_release(role);
		}
	}
	cf_release(v);
	return (asks);
}

/*
 * Process pid's part of the closing desktop: its windows there closed
 * (ask: this once), unless it quits as a whole.  True while something of
 * it is left; *asks set if it has a question, which is brought to the
 * front.
 */
static int
desktop_left(int pid, int ask, int *asks)
{
	void *app, *awins, *win, *sub, *button;
	uint32_t wid;
	long i, n;
	int left, mine, quits;

	quits = app_is_quitting(pid);
	if (quits && kill(pid, 0) != 0)
		return (0);
	left = quits;
	mine = 0;
	app = ax_app(pid);
	ax_timeout(app, 1.0);
	awins = NULL;
	if (ax_copy(app, s_windows, &awins) != 0 || awins == NULL) {
		cf_release(app);
		return (left);
	}
	n = cf_count(awins);
	for (i = 0; i < n; i++) {
		win = cf_at(awins, i);
		wid = 0;
		if (ax_window(win, &wid) != 0 || wid == 0 ||
		    window_has_display(wid))
			continue;
		if (window_asks(win))
			mine = 1;
		sub = NULL;
		if (quits || ax_copy(win, s_subrole, &sub) != 0 || sub == NULL)
			continue;
		if (cf_equal(sub, s_standard)) {
			left = 1;
			button = NULL;
			if (ask && ax_copy(win, s_close, &button) == 0 &&
			    button != NULL) {
				ax_act(button, s_press);
				cf_release(button);
				printf("window %u of %d: closed with the "
				    "desktop\n", wid, pid);
			}
		}
		cf_release(sub);
	}
	if (left && mine) {
		/* (one at a time, the next once this one is answered) */
		if (!*asks && quit_front != pid) {
			quit_front = pid;
			ax_set(app, s_frontmost, cf_true);
			printf("process %d asks before it closes\n", pid);
		}
		*asks = 1;
	}
	cf_release(awins);
	cf_release(app);
	return (left);
}

/*
 * The closing desktop looked at, pids[] the processes with a window; begin:
 * its close button was used just now.  True once nothing is left on it.
 */
static int
desktop_closing(const int *pids, int npids, int begin)
{
	int asks = 0, i, left = 0;

	if (begin) {
		printf("the desktop: closing\n");
		quit_gen = desktop_gen;
		quit_ms = now_ms;
		desktop_quit();
	} else if (!desktop_on || desktop_gen != quit_gen) {
		/* (asked for again meanwhile: it stays) */
		quit_ms = 0;
		return (0);
	}
	for (i = 0; i < nquitting; i++)
		left += desktop_left(quitting[i], 0, &asks);
	for (i = 0; i < npids; i++)
		if (!app_is_quitting(pids[i]))
			left += desktop_left(pids[i], begin, &asks);
	if (left == 0) {
		quit_ms = 0;
		return (1);
	}
	if (asks)
		quit_ms = now_ms;
	else if (now_ms - quit_ms >= QUIT_MS) {
		quit_ms = 0;
		printf("the desktop: stays, %d still open\n", left);
	}
	return (0);
}

/*
 * The session's windows looked over: each process with a window (the
 * window list says which) asked for its standard windows.  A display whose
 * window is gone is unplugged.
 */
/*
 * A process whose Accessibility answers took 150 ms or more (since t0):
 * said, at most once in 5 seconds (a slow one delays every window).
 */
static void
slow_app(int pid, uint64_t t0, const char *what)
{
	static uint64_t said;
	uint64_t now = clock_ms();
	char name[64];

	if (now - t0 < 150 || now - said < 5000)
		return;
	said = now;
	name[0] = '\0';
	(void)proc_name(pid, name, sizeof(name));
	printf("process %d (%s): %s in %llu ms\n", pid, name, what,
	    (unsigned long long)(now - t0));
}

static void
agent_windows(void)
{
	void *(*list)(uint32_t, uint32_t) = sym("CGWindowListCopyWindowInfo");
	int (*cg_rect)(const void *, rect_t *) =
	    sym("CGRectMakeWithDictionaryRepresentation");
	static int main_count, had, idle;
	static uint64_t start_ms;
	uint64_t t0;
	int busy, closing;
	void *all, *app, *awins, *sub;
	const void *n;
	rect_t mr, wr;
	uint32_t mid;
	int pids[64], npids = 0, pid, layer, i, onmain;
	long count, j;
	unsigned d, displays_off;

	/* 16: kCGWindowListExcludeDesktopElements */
	if ((all = list(16, 0)) == NULL)
		return;
	count = cf_count(all);
	onmain = 0;
	if (!display_bounds(0, &mr, &mid))
		mr.w = mr.h = 0;
	for (j = 0; j < count && npids < 64; j++) {
		layer = -1;
		pid = 0;
		/* 9: kCFNumberIntType */
		if ((n = cf_dict(cf_at(all, j), s_layer)) != NULL)
			cf_number(n, 9, &layer);
		if ((n = cf_dict(cf_at(all, j), s_pid)) != NULL)
			cf_number(n, 9, &pid);
		if (layer != 0 || pid <= 0 || pid == getpid())
			continue;
		/* a window to be seen on the built-in display? */
		if (cf_dict(cf_at(all, j), s_onscreen) == cf_true &&
		    (n = cf_dict(cf_at(all, j), s_bounds)) != NULL &&
		    cg_rect(n, &wr) && wr.w >= 64 && wr.h >= 64 &&
		    wr.x + wr.w / 2 >= mr.x && wr.x + wr.w / 2 < mr.x + mr.w &&
		    wr.y + wr.h / 2 >= mr.y && wr.y + wr.h / 2 < mr.y + mr.h)
			onmain = 1;
		for (i = 0; i < npids && pids[i] != pid; i++)
			;
		if (i == npids)
			pids[npids++] = pid;
	}
	cf_release(all);
	/*
	 * The built-in display's host window is there while a window is on
	 * that display for a second or so (one no display was left for, or
	 * not a standard one), and not for a new window on its way to its
	 * own display.  Before any window had a display it stays (the
	 * session starting: the first window's display takes it, see
	 * display_take; hidden a second after the start, it closed before
	 * that window came, and that display opened a window of its own).
	 */
	desktop_read();
	/* (the built-in display's close button: the desktop's) */
	closing = desktop_close && desktop_on;
	desktop_close = 0;
	if ((closing || quit_ms != 0) &&
	    desktop_closing(pids, npids, closing)) {
		char text[32];

		snprintf(text, sizeof(text), "%ld\n", desktop_gen);
		if ((i = open(DESKTOP_CLOSED, O_WRONLY | O_CREAT |
		    O_TRUNC, 0644)) >= 0) {
			(void)write(i, text, strlen(text));
			close(i);
		}
		desktop_on = 0;
		desktop_seen = desktop_gen;
		main_shown = 0;
		main_count = 0;
		(void)display_set(0, 0, 0);
		printf("the desktop: closed\n");
	}
	if (desktop_on) {
		/*
		 * Shown, and a new request's on the workspace it was made on:
		 * closed and opened again (a window the compositor places
		 * anew).  The one the session started with is that already.
		 */
		if (desktop_gen != desktop_seen) {
			if (main_shown && (desktop_seen != 0 || took))
				(void)display_set(0, 0, 0);
			if (!main_shown || desktop_seen != 0 || took)
				(void)display_set(0, 1, 0);
			main_shown = 1;
			desktop_seen = desktop_gen;
			printf("the desktop: shown\n");
		}
		main_count = 0;
	} else if (onmain == main_shown || (!onmain && !took))
		main_count = 0;
	else if (++main_count >= 3) {
		main_shown = onmain;
		main_count = 0;
		(void)display_set(0, onmain, 0);
		printf("the built-in display's window: %s\n", onmain ?
		    "shown" : "hidden");
	}
	for (d = 1; d < WINS; d++)
		wins[d].seen = 0;
	for (i = 0; i < npids; i++) {
		t0 = clock_ms();
		app = ax_app(pids[i]);
		ax_timeout(app, 1.0);
		awins = NULL;
		if (ax_copy(app, s_windows, &awins) != 0 || awins == NULL) {
			/* no answer isn't "its windows are gone" */
			for (d = 1; d < WINS; d++)
				if (wins[d].pid == pids[i])
					wins[d].seen = 1;
			cf_release(app);
			slow_app(pids[i], t0, "no windows");
			continue;
		}
		count = cf_count(awins);
		for (j = 0; j < count; j++) {
			sub = NULL;
			if (ax_copy(cf_at(awins, j), s_subrole, &sub) != 0 ||
			    sub == NULL)
				continue;
			if (cf_equal(sub, s_standard)) {
				agent_window(pids[i], app, cf_at(awins, j));
				/* (a window again: it isn't leaving) */
				app_leaving(pids[i], 1);
			}
			cf_release(sub);
		}
		cf_release(awins);
		cf_release(app);
		slow_app(pids[i], t0, "windows");
	}
	for (d = 1; d < WINS; d++)
		if (wins[d].wid != 0 && !wins[d].seen) {
			printf("window %u gone: display %u given back\n",
			    wins[d].wid, d);
			(void)display_set(d, 0, 0);
			wins[d].wid = 0;
			app_leaving(wins[d].pid, 0);
		}
	/* (those just given back, those whose window went elsewhere, and at
	 * the start all of them) */
	displays_off = 0;
	for (d = 1; d < WINS; d++)
		if (wins[d].wid == 0)
			displays_off |= 1u << d;
	displays_find();
	(void)displays_power(displays_off, 0);
	for (i = 0; i < WINS; i++)
		if (leaving[i].pid != 0 &&
		    now_ms - leaving[i].ms >= LEAVING_MS) {
			app_quit(leaving[i].pid);
			leaving[i].pid = 0;
		}
	/*
	 * Nothing left to show, after there was something: the session is
	 * idle, which IDLE_FILE says for as long as it is (the host's
	 * apple-open stops a session that stays idle).  So is a session
	 * that showed nothing in its first NOTHING_MS (an application that
	 * opens no window, or none at all).
	 */
	if (start_ms == 0)
		start_ms = now_ms;
	if (!had && now_ms - start_ms >= NOTHING_MS)
		had = 1;
	busy = onmain || desktop_on;
	for (d = 1; d < WINS; d++)
		if (wins[d].wid != 0 || leaving[d].pid != 0)
			busy = 1;
	if (leaving[0].pid != 0)
		busy = 1;
	if (busy) {
		had = 1;
		if (idle) {
			(void)unlink(IDLE_FILE);
			idle = 0;
		}
	} else if (had && !idle) {
		if ((i = open(IDLE_FILE, O_WRONLY | O_CREAT | O_TRUNC,
		    0644)) >= 0)
			close(i);
		idle = 1;
		printf("the session is idle\n");
	}
	fflush(stdout);
}

/*
 * The display the cursor was taken to and acknowledged on (agent), -1
 * while it is on its way, and where in it the pointer came in (in
 * thousandths).
 */
static volatile int cursor_on = -1, cursor_x, cursor_y;

/* A point of display rectangle r, x and y thousandths in: inside it. */
static struct pt
cursor_point(rect_t r, int x, int y)
{
	struct pt at;

	/*
	 * The host's pointer comes in at an edge, and the far edges'
	 * coordinates (x + width, y + height) are the next display's or
	 * nobody's, where a warp leaves the cursor on the display it was
	 * on.
	 */
	at.x = r.x + r.w * x / 1000;
	at.y = r.y + r.h * y / 1000;
	if (at.x < r.x + 2)
		at.x = r.x + 2;
	if (at.x > r.x + r.w - 3)
		at.x = r.x + r.w - 3;
	if (at.y < r.y + 2)
		at.y = r.y + 2;
	if (at.y > r.y + r.h - 3)
		at.y = r.y + r.h - 3;
	return (at);
}

/*
 * The cursor kept on the display it was acknowledged on: the displays
 * change places and sizes as windows come and go (a new window's display
 * right after the pointer went into its host window), which leaves the
 * cursor where another display is now, and darwin.ko's pointer events are
 * for the display the cursor is on.
 */
static void
cursor_keep(void)
{
	int (*warp)(struct pt) = sym("CGWarpMouseCursorPosition");
	int (*associate)(int) = sym("CGAssociateMouseAndMouseCursorPosition");
	void *(*evcreate)(void *) = sym("CGEventCreate");
	struct pt (*evloc)(void *) = sym("CGEventGetLocation");
	void (*release)(void *) = dlsym(RTLD_DEFAULT, "CFRelease");
	int on = cursor_on;
	struct pt now;
	uint32_t id;
	void *ev;
	rect_t r;

	if (on < 0 || !display_bounds((unsigned)on, &r, &id))
		return;
	ev = evcreate(NULL);
	now = evloc(ev);
	release(ev);
	if (now.x >= r.x && now.x < r.x + r.w && now.y >= r.y &&
	    now.y < r.y + r.h)
		return;
	if (on != cursor_on)
		return;
	warp(cursor_point(r, cursor_x, cursor_y));
	associate(1);
	printf("the cursor: back on display %d\n", on);
}

/*
 * The windows looked at three times a second; right away when a host
 * window asked for something (asked), and 20 times a second while a
 * window is on its way to its display (hurry).
 */
static void *
windows_thread(void *arg)
{
	struct timespec wait;
	char evs[EVQ][EVLEN];
	static uint64_t slow_ms;
	uint64_t took;
	int trusted, i, n;

	for (;;) {
		/* what the host windows asked since the last look */
		pthread_mutex_lock(&ev_lock);
		n = evq_n;
		memcpy(evs, evq, sizeof(evs[0]) * n);
		evq_n = 0;
		asked = 0;
		pthread_mutex_unlock(&ev_lock);
		trusted = ax_trusted();
		pthread_mutex_lock(&wins_lock);
		now_ms = clock_ms();
		for (i = 0; i < n; i++)
			(void)agent_events(evs[i]);
		hurry = 0;
		if (trusted)
			agent_windows();
		cursor_keep();
		took = clock_ms() - now_ms;
		pthread_mutex_unlock(&wins_lock);
		/* (a slow look delays what a host window asked; said seldom) */
		if (took >= 200 && now_ms - slow_ms >= 10000) {
			slow_ms = now_ms;
			printf("the windows took %llu ms to look at\n",
			    (unsigned long long)took);
		}
		wait.tv_sec = 0;
		wait.tv_nsec = hurry ? 50000000 : 330000000;
		pthread_mutex_lock(&ev_lock);
		if (!asked)
			(void)pthread_cond_timedwait_relative_np(&wins_asked,
			    &ev_lock, &wait);
		pthread_mutex_unlock(&ev_lock);
	}
	return (arg);
}

/*
 * The user is at the Mac: said to powerd when there was input, at most
 * every 5 seconds, or at once if the displays are asleep.  On a Mac the
 * HID drivers tell the kernel's power management, which has none here:
 * without this a locked session's displays went to sleep after 30 seconds
 * and no input woke them (the desktop looked frozen).
 *
 * moved: the host's pointer has moved since the last call.  A key wakes the
 * displays by itself; the pointer doesn't, and CoreGraphics' times of the
 * last input can't be relied on for it: the HID system's stood still in a
 * session after a logout.
 */
static void
user_active(int moved)
{
	static double (*since)(int, uint32_t);
	static int (*asleep)(uint32_t), (*declare)(void *, int, uint32_t *);
	static uint32_t (*mainid)(void);
	static void *name;
	static uint32_t id;
	static uint64_t last;
	struct timespec ts;
	uint64_t ms;
	void *iokit, *(*str)(void *, const char *, uint32_t);
	int sleeping, error;

	if (since == NULL) {
		since = sym("CGEventSourceSecondsSinceLastEventType");
		asleep = sym("CGDisplayIsAsleep");
		mainid = sym("CGMainDisplayID");
		iokit = dlopen("/System/Library/Frameworks/IOKit.framework/"
		    "IOKit", RTLD_NOW);
		str = dlsym(RTLD_DEFAULT, "CFStringCreateWithCString");
		if (iokit != NULL && str != NULL) {
			declare = dlsym(iokit,
			    "IOPMAssertionDeclareUserActivity");
			name = str(NULL, "eclipse-darwin.displays: input", 0x08000100);
		}
		if (declare == NULL || name == NULL) {
			declare = NULL;
			printf("agent: no IOPMAssertionDeclareUserActivity\n");
		}
	}
	if (declare == NULL)
		return;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	ms = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
	/* (not more than 4 times a second: each pointer move comes here) */
	if (ms - last < 250)
		return;
	sleeping = asleep(mainid());
	if (!sleeping && ms - last < 5000)
		return;
	/* of any kind, in the session (0) and in the HID system (1) */
	if (!moved && fmin(since(0, ~0u), since(1, ~0u)) >
	    (sleeping ? 1.5 : 5))
		return;
	last = ms;
	/* kIOPMUserActiveLocal */
	error = declare(name, 0, &id);
	if (sleeping || error != 0)
		printf("agent: input%s: user active, error %#x\n",
		    sleeping ? " with the displays asleep" : "", error);
}

/*
 * The agent: a display for each window (agent_windows), and the
 * cursor taken to the display the host's pointer is
 * in (darwin_pvgpu.c's pvgpu_pointer and its sysctl
 * compat.darwin.pvgpu_cursor), for as long as it runs.  darwin.ko's
 * display N is the display whose serial number is N (darwin_pvgpu_attrs),
 * the built-in one 0.
 */
static void
agent(void)
{
	int (*get)(uint32_t, uint32_t *, uint32_t *) =
	    sym("CGGetActiveDisplayList");
	rect_t (*bounds)(uint32_t) = sym("CGDisplayBounds");
	int (*builtin)(uint32_t) = sym("CGDisplayIsBuiltin");
	uint32_t (*serial)(uint32_t) = sym("CGDisplaySerialNumber");
	pthread_t thread;
	int (*warp)(struct pt) = sym("CGWarpMouseCursorPosition");
	int (*associate)(int) = sym("CGAssociateMouseAndMouseCursorPosition");
	void *(*evcreate)(void *) = sym("CGEventCreate");
	struct pt (*evloc)(void *) = sym("CGEventGetLocation");
	void (*release)(void *) = dlsym(RTLD_DEFAULT, "CFRelease");
	struct pt now;
	void *ev;
	char buf[512], ack[16];
	uint32_t ids[32], n, i;
	unsigned want, on, focus, mask, last_focus = 0;
	int x, y, ev_at, n_at, lock;
	size_t len;
	rect_t r;

	/* (its log is a file, launchd's StandardOutPath) */
	setvbuf(stdout, NULL, _IOLBF, 0);
	/*
	 * One agent at a time (two give each window two displays in turn):
	 * one started while another still runs waits for it to go.
	 */
	if ((lock = open(LOCK_FILE, O_RDWR | O_CREAT, 0644)) >= 0 &&
	    flock(lock, LOCK_EX | LOCK_NB) != 0) {
		printf("agent: waiting for the agent that is running\n");
		(void)flock(lock, LOCK_EX);
	}
	ax_init();
	(void)unlink(IDLE_FILE);
	printf("agent: Accessibility %s\n", ax_trusted() ? "allowed" :
	    "REFUSED (no windows moved)");
	builtin_mode();
	/* displays an agent before this one took */
	for (i = 1; i < WINS; i++)
		(void)display_set(i, 0, 0);
	displays_load();
	if (pthread_create(&thread, NULL, windows_thread, NULL) != 0) {
		perror("eclipse-darwin-display-agent: pthread_create");
		exit(1);
	}
	for (;;) {
		/* (the read waits a second at most) */
		len = sizeof(buf) - 1;
		if (ksysctl("compat.darwin.pvgpu_cursor", buf, &len, NULL,
		    0) != 0) {
			perror("eclipse-darwin-display-agent: compat.darwin.pvgpu_cursor");
			exit(1);
		}
		buf[len] = '\0';
		ev_at = 0;
		if (sscanf(buf, "%u %u %d %d%n", &want, &on, &x, &y,
		    &ev_at) != 4)
			continue;
		user_active(x != cursor_x || y != cursor_y);
		/*
		 * What a host window asks: to the windows thread at once,
		 * without waiting for it (see evq; a full queue loses its
		 * oldest line)
		 */
		if (sscanf(buf + ev_at, "%u %x%n", &focus, &mask, &n_at) == 2 &&
		    (focus != last_focus || mask != 0 ||
		    strchr(buf + ev_at + n_at, ':') != NULL)) {
			last_focus = focus;
			pthread_mutex_lock(&ev_lock);
			if (evq_n == EVQ) {
				memmove(evq[0], evq[1], sizeof(evq[0]) *
				    (EVQ - 1));
				evq_n--;
			}
			strlcpy(evq[evq_n++], buf + ev_at, EVLEN);
			asked = 1;
			pthread_cond_signal(&wins_asked);
			pthread_mutex_unlock(&ev_lock);
		}
		cursor_x = x;
		cursor_y = y;
		cursor_on = want == on ? (int)want : -1;
		if (want == on)
			continue;
		n = 0;
		if (get(32, ids, &n) != 0)
			n = 0;
		for (i = 0; i < n; i++)
			if ((builtin(ids[i]) ? 0 : serial(ids[i])) == want)
				break;
		if (i == n) {
			/* not in the desktop (yet): look again soon */
			usleep(100000);
			continue;
		}
		r = bounds(ids[i]);
		warp(cursor_point(r, x, y));
		/* (a warp holds the pointer device's events back a quarter
		 * of a second; this lets them through at once) */
		associate(1);
		/*
		 * Acknowledged only once the cursor is there: darwin.ko sends
		 * the pointer's events from then on, and WindowServer takes
		 * them for the display the cursor is on.
		 */
		ev = evcreate(NULL);
		now = evloc(ev);
		release(ev);
		if (now.x < r.x || now.x >= r.x + r.w || now.y < r.y ||
		    now.y >= r.y + r.h) {
			usleep(20000);
			continue;
		}
		snprintf(ack, sizeof(ack), "%u", want);
		(void)ksysctl("compat.darwin.pvgpu_cursor", NULL, NULL, ack,
		    strlen(ack) + 1);
	}
}

#define	AS	"/System/Library/Frameworks/ApplicationServices.framework/" \
		"ApplicationServices"

/* The element under el (depth first) whose AXTitle is title, or NULL. */
static void *
ax_find(int (*copy)(void *, void *, void **),
    void *(*str)(void *, const char *, uint32_t), void *el, const char *title,
    int depth)
{
	int (*cstr)(void *, char *, long, uint32_t) =
	    dlsym(RTLD_DEFAULT, "CFStringGetCString");
	long (*count)(void *) = dlsym(RTLD_DEFAULT, "CFArrayGetCount");
	void *(*at)(void *, long) = dlsym(RTLD_DEFAULT, "CFArrayGetValueAtIndex");
	void *v = NULL, *kids = NULL, *found = NULL;
	char t[128];
	long i;

	if (copy(el, str(NULL, "AXTitle", 0x08000100), &v) == 0 && v != NULL &&
	    cstr(v, t, sizeof(t), 0x08000100) && strcmp(t, title) == 0)
		return (el);
	if (depth >= 6 || copy(el, str(NULL, "AXChildren", 0x08000100),
	    &kids) != 0 || kids == NULL)
		return (NULL);
	for (i = 0; i < count(kids) && found == NULL; i++)
		found = ax_find(copy, str, at(kids, i), title, depth + 1);
	return (found);
}

/*
 * "eclipse-darwin-display-agent ax PID [X Y W H]": whether this process may use the
 * Accessibility API (TCC), process PID's windows as it gives them (role,
 * subrole, title), and with a rectangle, the first window moved and sized
 * to it.  "eclipse-darwin-display-agent menu PID ITEM": the same, then ITEM in its menus
 * pressed.
 */
static void
ax(int argc, char **argv)
{
	void *as = dlopen(AS, RTLD_NOW);
	int (*trusted)(void) = dlsym(as, "AXIsProcessTrusted");
	void *(*app)(int) = dlsym(as, "AXUIElementCreateApplication");
	int (*copy)(void *, void *, void **) =
	    dlsym(as, "AXUIElementCopyAttributeValue");
	int (*set)(void *, void *, void *) =
	    dlsym(as, "AXUIElementSetAttributeValue");
	void *(*value)(int, const void *) = dlsym(as, "AXValueCreate");
	int (*get)(void *, int, void *) = dlsym(as, "AXValueGetValue");
	void *(*str)(void *, const char *, uint32_t) =
	    dlsym(RTLD_DEFAULT, "CFStringCreateWithCString");
	long (*count)(void *) = dlsym(RTLD_DEFAULT, "CFArrayGetCount");
	void *(*at)(void *, long) = dlsym(RTLD_DEFAULT, "CFArrayGetValueAtIndex");
	void (*show)(void *) = dlsym(RTLD_DEFAULT, "CFShow");
	struct { double a, b; } pos, size;
	void *el, *wins = NULL, *win, *v;
	long i, n;
	int error;

	if (as == NULL || trusted == NULL) {
		fprintf(stderr, "eclipse-darwin-display-agent: no ApplicationServices\n");
		exit(1);
	}
	printf("trusted: %d (uid %d)\n", trusted(), (int)getuid());
	el = app(atoi(argv[2]));
	error = copy(el, str(NULL, "AXWindows", 0x08000100), &wins);
	printf("AXWindows: error %d\n", error);
	if (error != 0 || wins == NULL)
		return;
	n = count(wins);
	for (i = 0; i < n; i++) {
		win = at(wins, i);
		pos.a = pos.b = size.a = size.b = -1;
		v = NULL;
		if (copy(win, str(NULL, "AXPosition", 0x08000100), &v) == 0)
			get(v, 1, &pos);
		v = NULL;
		if (copy(win, str(NULL, "AXSize", 0x08000100), &v) == 0)
			get(v, 2, &size);
		printf("  window %ld: %.0f,%.0f %.0fx%.0f ", i, pos.a, pos.b,
		    size.a, size.b);
		fflush(stdout);
		v = NULL;
		if (copy(win, str(NULL, "AXRole", 0x08000100), &v) == 0)
			show(v);
		v = NULL;
		if (copy(win, str(NULL, "AXSubrole", 0x08000100), &v) == 0)
			show(v);
		v = NULL;
		if (copy(win, str(NULL, "AXTitle", 0x08000100), &v) == 0)
			show(v);
		else
			printf("\n");
	}
	if (argc == 4 && strcmp(argv[1], "menu") == 0) {
		/*
		 * "menu PID ITEM": the menu item titled ITEM pressed, or else
		 * the element of its windows titled so (a toolbar's button)
		 */
		int (*act)(void *, void *) = dlsym(as, "AXUIElementPerformAction");
		void *bar = NULL, *item = NULL;

		if (copy(el, str(NULL, "AXMenuBar", 0x08000100), &bar) == 0 &&
		    bar != NULL)
			item = ax_find(copy, str, bar, argv[3], 0);
		for (i = 0; item == NULL && i < n; i++)
			item = ax_find(copy, str, at(wins, i), argv[3], 0);
		if (item == NULL) {
			printf("no element %s\n", argv[3]);
			return;
		}
		printf("press %s: %d\n", argv[3], act(item, str(NULL, "AXPress",
		    0x08000100)));
		return;
	}
	if (argc == 4 && strcmp(argv[3], "close") == 0 && n > 0) {
		/* "ax PID close": the first window's close button pressed */
		int (*act)(void *, void *) =
		    dlsym(as, "AXUIElementPerformAction");

		v = NULL;
		error = copy(at(wins, 0), str(NULL, "AXCloseButton",
		    0x08000100), &v);
		printf("close button: %d, press: %d\n", error, v != NULL ?
		    act(v, str(NULL, "AXPress", 0x08000100)) : -1);
	}
	if (argc >= 7 && n > 0) {
		win = at(wins, 0);
		pos.a = atof(argv[3]);
		pos.b = atof(argv[4]);
		size.a = atof(argv[5]);
		size.b = atof(argv[6]);
		/* 1: kAXValueCGPointType; 2: kAXValueCGSizeType */
		printf("set position: %d\n", set(win,
		    str(NULL, "AXPosition", 0x08000100), value(1, &pos)));
		printf("set size: %d\n", set(win,
		    str(NULL, "AXSize", 0x08000100), value(2, &size)));
	}
}

/* An event mouse_watch sees: kCGMouseEvent*'s fields 0 to 3 and 7. */
static void *
mouse_event(void *proxy, uint32_t type, void *ev, void *arg)
{
	static int64_t (*field)(void *, uint32_t);
	static struct pt (*evloc)(void *);
	struct pt at;

	if (field == NULL) {
		field = sym("CGEventGetIntegerValueField");
		evloc = sym("CGEventGetLocation");
	}
	at = evloc(ev);
	printf("type %u at %.1f,%.1f: number %lld, click count %lld, "
	    "button %lld, subtype %lld\n", type, at.x, at.y,
	    (long long)field(ev, 0), (long long)field(ev, 1),
	    (long long)field(ev, 3), (long long)field(ev, 7));
	return (ev);
}

/*
 * "mouse SECONDS": the presses, releases and drags of the mouse as
 * WindowServer hands them out.  A press with a click count other than 1
 * brings no window to the front and drags none (SkyLight begins its
 * gestures at a count of 1).
 */
static void
mouse_watch(double seconds)
{
	void *(*tap)(uint32_t, uint32_t, uint32_t, uint64_t, void *, void *) =
	    sym("CGEventTapCreate");
	void *(*source)(void *, void *, long) =
	    dlsym(RTLD_DEFAULT, "CFMachPortCreateRunLoopSource");
	void *(*current)(void) = dlsym(RTLD_DEFAULT, "CFRunLoopGetCurrent");
	void (*add)(void *, void *, void *) =
	    dlsym(RTLD_DEFAULT, "CFRunLoopAddSource");
	int (*run)(void *, double, unsigned char) =
	    dlsym(RTLD_DEFAULT, "CFRunLoopRunInMode");
	void **mode = dlsym(RTLD_DEFAULT, "kCFRunLoopDefaultMode");
	void *port;

	setvbuf(stdout, NULL, _IOLBF, 0);
	/*
	 * 1: kCGSessionEventTap; 0: kCGHeadInsertEventTap; 1: listen only;
	 * left and right down, up (1 to 4) and dragged (6, 7)
	 */
	port = tap(1, 0, 1, 0xde, mouse_event, NULL);
	if (port == NULL) {
		printf("mouse: no event tap\n");
		return;
	}
	add(current(), source(NULL, port, 0), *mode);
	(void)run(*mode, seconds, 0);
}

/*
 * "saveall SECONDS", for rc.d/darwin's guard, before it kills macOS: every
 * application with a place in the Dock is asked to quit as loginwindow has
 * them at a shutdown, all at once, and waited for.  (Shut Down itself asks
 * one after the other: one that hangs kept the rest from saving.)
 *
 * What loginwindow does is the quit Apple event with two attributes, both
 * type codes: kAEQuitReason 'why?', kAEShutDown, and kAEQuitPreserveState
 * 'stat', kAEYes.  With the second, an application with autosave saves an
 * unsaved document by itself and has it again when it is next opened;
 * without it, it asks.  One without autosave asks all the same.
 *
 * Gives how many are still open after that time.
 */
static int
save_all(int secs)
{
	enum { NO_REPLY = 1, TYPE_AEVT = 0x61657674 /* 'aevt' */ };
	static int all[4096];
	static int asked[256];
	void *(*get_class)(const char *), *(*sel)(const char *);
	void *app, *attr, *cls, *err, *ev, *msg;
	char path[1024];
	int i, n, nasked = 0, open = 0, t;

	if (app_policy(getpid()) == 0)		/* (this loads AppKit) */
		return (0);
	get_class = dlsym(RTLD_DEFAULT, "objc_getClass");
	sel = dlsym(RTLD_DEFAULT, "sel_registerName");
	msg = dlsym(RTLD_DEFAULT, "objc_msgSend");
	if (get_class == NULL || sel == NULL || msg == NULL ||
	    (cls = get_class("NSAppleEventDescriptor")) == NULL)
		return (-1);
	n = proc_listallpids(all, sizeof(all));
	for (i = 0; i < n && nasked < 256; i++) {
		if (all[i] <= 1 || all[i] == getpid() ||
		    kill(all[i], 0) != 0 ||
		    proc_pidpath(all[i], path, sizeof(path)) <= 0 ||
		    strstr(path, ".app/Contents/MacOS/") == NULL ||
		    strncmp(path, FINDER, sizeof(FINDER) - 1) == 0 ||
		    app_policy(all[i]) != 0)
			continue;
		app = ((void *(*)(void *, void *, int))msg)(cls,
		    sel("descriptorWithProcessIdentifier:"), all[i]);
		ev = ((void *(*)(void *, void *, uint32_t, uint32_t, void *,
		    int16_t, int32_t))msg)(cls,
		    sel("appleEventWithEventClass:eventID:targetDescriptor:"
		    "returnID:transactionID:"), TYPE_AEVT,
		    0x71756974 /* 'quit' */, app, -1, 0);
		attr = ((void *(*)(void *, void *, uint32_t))msg)(cls,
		    sel("descriptorWithTypeCode:"), 0x73687574 /* 'shut' */);
		((void (*)(void *, void *, void *, uint32_t))msg)(ev,
		    sel("setAttributeDescriptor:forKeyword:"), attr,
		    0x7768793f /* 'why?' */);
		attr = ((void *(*)(void *, void *, uint32_t))msg)(cls,
		    sel("descriptorWithTypeCode:"), 0x79657320 /* 'yes ' */);
		((void (*)(void *, void *, void *, uint32_t))msg)(ev,
		    sel("setAttributeDescriptor:forKeyword:"), attr,
		    0x73746174 /* 'stat' */);
		err = NULL;
		(void)((void *(*)(void *, void *, unsigned long, double,
		    void **))msg)(ev,
		    sel("sendEventWithOptions:timeout:error:"), NO_REPLY, 2.0,
		    &err);
		printf("process %d: asked to save and quit%s\n", all[i],
		    err != NULL ? " (error)" : "");
		asked[nasked++] = all[i];
	}
	for (t = 0; t <= secs * 5; t++) {
		for (i = open = 0; i < nasked; i++)
			open += kill(asked[i], 0) == 0;
		if (open == 0)
			break;
		usleep(200000);
	}
	printf("%d of %d still open\n", open, nasked);
	return (open);
}

int
main(int argc, char **argv)
{
	int (*begin)(config_t *), (*complete)(config_t, int);
	int (*enable)(config_t, uint32_t, int);
	int (*origin)(config_t, uint32_t, int32_t, int32_t);
	config_t config;
	uint32_t id;
	int error;

	if ((cg = dlopen(CG, RTLD_NOW)) == NULL) {
		fprintf(stderr, "eclipse-darwin-display-agent: %s\n", dlerror());
		return (1);
	}
	sl = dlopen(SL, RTLD_NOW);
	if (argc < 2)
		agent();
	if (argc >= 4 && strcmp(argv[1], "dump") == 0) {
		/* "dump SYMBOL BYTES": a function's code, raw, on stdout */
		void *p = dlsym(RTLD_DEFAULT, argv[2]);

		if (p == NULL) {
			fprintf(stderr, "eclipse-darwin-display-agent: no %s\n", argv[2]);
			return (1);
		}
		fprintf(stderr, "%s %p\n", argv[2], p);
		fwrite(p, 1, strtoul(argv[3], NULL, 0), stdout);
		return (0);
	}
	if (argc >= 3 && strcmp(argv[1], "saveall") == 0)
		return (save_all(atoi(argv[2])) != 0);
	if (argc >= 3 && strcmp(argv[1], "mouse") == 0) {
		mouse_watch(atof(argv[2]));
		return (0);
	}
	if (argc >= 2 && strcmp(argv[1], "windows") == 0) {
		/* "windows": every window WindowServer has, as CFShow has it */
		void *(*list)(uint32_t, uint32_t) =
		    sym("CGWindowListCopyWindowInfo");
		void (*show)(void *) = dlsym(RTLD_DEFAULT, "CFShow");
		void *all = list(0, 0);

		if (all != NULL)
			show(all);
		return (0);
	}
	if (argc >= 2 && strncmp(argv[1], "space", 5) == 0) {
		/*
		 * "spaces": the displays' spaces as SkyLight has them.
		 * "spacecall NAME SID": int NAME(connection, SID) called;
		 * "spacecalla NAME SID": the same with SID in an array.
		 */
		int (*conn)(void) = sym("SLSMainConnectionID");
		void *(*copy)(int) = sym("SLSCopyManagedDisplaySpaces");
		void (*show)(void *) = dlsym(RTLD_DEFAULT, "CFShow");
		void *(*number)(void *, int, void *) =
		    dlsym(RTLD_DEFAULT, "CFNumberCreate");
		void *(*array)(void *, const void **, long, const void *) =
		    dlsym(RTLD_DEFAULT, "CFArrayCreate");
		int cid = conn();
		uint64_t sid;
		const void *n;

		if (argc >= 4 && strcmp(argv[1], "spacecall") == 0) {
			int (*f)(int, uint64_t) = sym(argv[2]);

			sid = strtoull(argv[3], NULL, 0);
			printf("%s(%d, %llu): %d\n", argv[2], cid,
			    (unsigned long long)sid, f(cid, sid));
		} else if (argc >= 4 && strcmp(argv[1], "spacecalla") == 0) {
			int (*f)(int, void *) = sym(argv[2]);

			sid = strtoull(argv[3], NULL, 0);
			/* 4: kCFNumberSInt64Type */
			n = number(NULL, 4, &sid);
			printf("%s(%d, [%llu]): %d\n", argv[2], cid,
			    (unsigned long long)sid, f(cid, array(NULL, &n, 1,
			    dlsym(RTLD_DEFAULT, "kCFTypeArrayCallBacks"))));
		}
		show(copy(cid));
		return (0);
	}
	if (argc >= 4 && strcmp(argv[1], "power") == 0)
		/* "power ON ID...": displays turned on or off */
		return (!power(atoi(argv[2]), argv + 3, argc - 3));
	if (argc >= 5 && strcmp(argv[1], "mode") == 0)
		/* "mode ID WIDTH HEIGHT": that mode set (display_mode_fresh) */
		return (!display_mode((uint32_t)strtoul(argv[2], NULL, 0),
		    atoi(argv[3]), atoi(argv[4]), 1, 0));
	if (argc >= 3 && strcmp(argv[1], "modes") == 0) {
		/* "modes ID [WIDTH HEIGHT]": its modes; that one set (2x) */
		id = (uint32_t)strtoul(argv[2], NULL, 0);
		printf("found: %d\n", display_mode(id, argc >= 5 ?
		    atoi(argv[3]) : 0, argc >= 5 ? atoi(argv[4]) : 0,
		    argc >= 5, 1));
	}
	if (argc >= 3 && (strcmp(argv[1], "ax") == 0 ||
	    strcmp(argv[1], "menu") == 0)) {
		ax(argc, argv);
		return (0);
	}
	if (argc >= 3 && (strcmp(argv[1], "enable") == 0 ||
	    strcmp(argv[1], "disable") == 0)) {
		id = (uint32_t)strtoul(argv[2], NULL, 0);
		begin = sym("CGBeginDisplayConfiguration");
		complete = sym("CGCompleteDisplayConfiguration");
		enable = sym("SLSConfigureDisplayEnabled");
		origin = sym("CGConfigureDisplayOrigin");
		error = begin(&config);
		printf("begin: %d\n", error);
		/* (a display in the desktop already is only moved) */
		if (argv[1][0] != 'e' ||
		    !((int (*)(uint32_t))sym("CGDisplayIsActive"))(id)) {
			error = enable(config, id, argv[1][0] == 'e');
			printf("%s %#x: %d\n", argv[1], id, error);
		}
		if (argv[1][0] == 'e' && argc >= 5) {
			error = origin(config, id, atoi(argv[3]),
			    atoi(argv[4]));
			printf("origin %s,%s: %d\n", argv[3], argv[4], error);
		}
		/* 1: kCGConfigureForSession */
		error = complete(config, 1);
		printf("complete: %d\n", error);
	}
	if (argc >= 4 && (strcmp(argv[1], "post") == 0 ||
	    strcmp(argv[1], "warp") == 0)) {
		struct pt { double x, y; } at = { atof(argv[2]), atof(argv[3]) };
		void *(*mouse)(void *, int, struct pt, int) =
		    sym("CGEventCreateMouseEvent");
		void (*post)(int, void *) = sym("CGEventPost");
		int (*warp)(struct pt) = sym("CGWarpMouseCursorPosition");
		void *ev;

		if (argv[1][0] == 'w')
			printf("warp: %d\n", warp(at));
		else {
			/* 5: kCGEventMouseMoved; 0: kCGHIDEventTap */
			ev = mouse(NULL, 5, at, 0);
			printf("event %p\n", ev);
			post(0, ev);
		}
		usleep(300000);
	}
	list("online", "CGGetOnlineDisplayList");
	list("active", "CGGetActiveDisplayList");
	{
		void *(*evcreate)(void *) = sym("CGEventCreate");
		struct { double x, y; } (*evloc)(void *) =
		    sym("CGEventGetLocation"), at;

		at = evloc(evcreate(NULL));
		printf("pointer: %.1f,%.1f\n", at.x, at.y);
	}
	return (0);
}
