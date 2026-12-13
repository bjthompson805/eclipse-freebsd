/*
 * wltest: the Mach-O wayland-client, wayland-cursor and xkbcommon from
 * build-native-libs.sh (in /compat/darling/usr/lib/native), run against the
 * host's compositor through darwin.ko.
 *
 *   1. wl_display_connect ($WAYLAND_DISPLAY in $XDG_RUNTIME_DIR, AF_UNIX).
 *   2. Registry roundtrip: wl_compositor, wl_shm, wl_seat, xdg_wm_base.
 *   3. wl_display_dispatch_timeout (the ppoll() -> poll() path).
 *   4. A cursor theme loaded into a wl_shm pool (an mkostemp file passed
 *      with SCM_RIGHTS), then a roundtrip so the compositor has mapped it.
 *   5. xkbcommon: the host's xkeyboard-config "us" keymap; 'a' -> keysym.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>

static int passed, failed;

static void
check(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (ok)
		passed++;
	else
		failed++;
}

struct globals {
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	int seat, xdg_wm_base, count;
};

static void
global(void *data, struct wl_registry *reg, uint32_t name,
    const char *iface, uint32_t version)
{
	struct globals *g = data;

	g->count++;
	if (strcmp(iface, wl_compositor_interface.name) == 0)
		g->compositor = wl_registry_bind(reg, name,
		    &wl_compositor_interface, 1);
	else if (strcmp(iface, wl_shm_interface.name) == 0)
		g->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	else if (strcmp(iface, "wl_seat") == 0)
		g->seat = 1;
	else if (strcmp(iface, "xdg_wm_base") == 0)
		g->xdg_wm_base = 1;
}

static void
global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
}

static const struct wl_registry_listener reg_listener = {
	global, global_remove
};

int
main(void)
{
	struct globals g = { 0 };
	struct wl_display *dpy;
	struct wl_registry *reg;
	struct timespec t = { 0, 50 * 1000 * 1000 };
	struct wl_cursor_theme *theme;
	struct wl_cursor *cursor;
	struct xkb_context *ctx;
	struct xkb_keymap *km;
	struct xkb_state *st;

	dpy = wl_display_connect(NULL);
	check(dpy != NULL, "wl_display_connect");
	if (dpy == NULL)
		return 1;

	reg = wl_display_get_registry(dpy);
	wl_registry_add_listener(reg, &reg_listener, &g);
	check(wl_display_roundtrip(dpy) >= 0, "registry roundtrip");
	printf("  %d globals\n", g.count);
	check(g.compositor != NULL, "wl_compositor");
	check(g.shm != NULL, "wl_shm");
	check(g.seat, "wl_seat");
	check(g.xdg_wm_base, "xdg_wm_base");

	/*
	 * The binds above bring events (wl_shm formats) after the first
	 * roundtrip: take them, then nothing is pending and the timeout
	 * expires (0) rather than failing.
	 */
	wl_display_roundtrip(dpy);
	check(wl_display_dispatch_timeout(dpy, &t) == 0,
	    "dispatch_timeout 50 ms, no events");

	theme = g.shm ? wl_cursor_theme_load(NULL, 24, g.shm) : NULL;
	check(theme != NULL, "wl_cursor_theme_load (shm pool)");
	cursor = theme ? wl_cursor_theme_get_cursor(theme, "left_ptr") : NULL;
	if (cursor == NULL && theme)
		cursor = wl_cursor_theme_get_cursor(theme, "default");
	check(cursor != NULL && cursor->image_count > 0 &&
	    wl_cursor_image_get_buffer(cursor->images[0]) != NULL,
	    "cursor image buffer");
	check(wl_display_roundtrip(dpy) >= 0 &&
	    wl_display_get_error(dpy) == 0, "roundtrip after shm, no error");
	if (theme)
		wl_cursor_theme_destroy(theme);

	ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	check(ctx != NULL, "xkb_context_new");
	km = ctx ? xkb_keymap_new_from_names(ctx, &(struct xkb_rule_names){
	    .rules = "evdev", .layout = "us" }, XKB_KEYMAP_COMPILE_NO_FLAGS) :
	    NULL;
	check(km != NULL, "xkb keymap evdev/us from xkeyboard-config");
	if (km) {
		st = xkb_state_new(km);
		/* evdev KEY_A is 30; xkb keycodes are evdev + 8. */
		check(xkb_state_key_get_one_sym(st, 30 + 8) == XKB_KEY_a,
		    "keycode 38 -> XKB_KEY_a");
		xkb_state_unref(st);
		xkb_keymap_unref(km);
	}
	if (ctx)
		xkb_context_unref(ctx);

	wl_display_disconnect(dpy);
	printf("wltest: %d/%d passed\n", passed, passed + failed);
	return failed != 0;
}
