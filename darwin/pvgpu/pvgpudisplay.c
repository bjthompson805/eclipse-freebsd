/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * darwin-display-host's displays: each paravirtual display's frames in a window of
 * its own on the host's Wayland compositor, without copying them.  The
 * guest's displays come and go and change size (darwin_pvgpu.c's "The
 * displays"); a window is opened, resized and closed with its display.
 * What follows is one display and its window.
 *
 * WindowServer swaps IOSurfaces onto the display (IOMFB SwapEnd; darwin.ko
 * sends the host the swap's layers, PVGPU_HOST_SWAP).  The surfaces are
 * guest memory the host already draws into in place: 16K blocks darwin.ko
 * allocates, mapped into the host.  Each one shown is made an agxdrm
 * object over the host's mapping (GEM_USERPTR, as Indium imports it),
 * exported as a dma-buf and given to the compositor as a linear
 * linux-dmabuf buffer once; a swap attaches the surface's buffer.  So the
 * compositor samples the guest's own pixels: no frame is copied.
 *
 * The window is an xdg-shell toplevel.  Its own surface is black, scaled
 * to whatever size the compositor gives the window; the display is a
 * subsurface over it, scaled with wp_viewporter to the largest rect of the
 * display's shape that fits, centered (a tiled window has any shape, and
 * the display stretched to it is distorted).  A display can be cropped
 * (pvd_crop): the window then shows its top-left part alone, at a fixed
 * size, by the viewport's source rect on the same buffers (an Apple window
 * of a fixed size, smaller than any display WindowServer gives a mode of
 * two pixels a point).  Events are dispatched on a
 * thread of their own (pings, configures, input); requests may come from
 * any thread (pvd_show from a Metal completion handler), under pvd_mtx.
 *
 * Input: the seat's pointer and keyboard in the window go to pvd_open's
 * input function: the pointer as a fraction of the display's rect in the
 * window, so the guest's pointer is where the host's is; keys as
 * HID usages (evdev codes, which Wayland sends, mapped as Linux's
 * hid-input maps them back).  Keys still down when the window loses the
 * keyboard are let go, so none sticks in the guest.
 *
 * The pointer (WindowServer's hardware cursor, layer 1) is a subsurface
 * over the window: its IOSurface a buffer too, with alpha, placed and
 * scaled as the display is; it takes no input, and the host's own cursor
 * is hidden over the window, so the guest's is the one seen.
 *
 * Not done yet: a swap completes on darwin.ko's vblank, not when the
 * compositor shows it, so the guest may draw into a surface still on
 * screen (a torn frame, not a fault: the pages stay held while the buffer
 * exists).
 */

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/mman.h>

#include <wayland-client.h>
#include <xf86drm.h>
#include <drm_fourcc.h>

#include "asahi_drm.h"
#include "xdg-shell-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "viewporter-client-protocol.h"

#include "pvgpudisplay.h"

#define	PVD_BUFFERS	64	/* surfaces kept as buffers, the oldest let go */
#define	PVD_WINDOWS	16	/* displays (darwin_pvgpu.c's PVGPU_DISPLAYS_MAX) */

struct pvd_buffer {
	uint32_t	sid;		/* the IOSurface; 0: free */
	uint32_t	handle;		/* the agxdrm object */
	struct wl_buffer *buffer;
	uint32_t	w, h;		/* its pixels */
	uint64_t	used;		/* the last pvd_show, for eviction */
};

/*
 * A display's window; pvd_mtx's, but for what the event thread alone uses.
 * A window shows display disp: the one it was opened for, or one it was
 * handed to (pvd_adopt), so windows[] is by slot, not by display.
 */
struct pvd_window {
	bool		open;
	uint32_t	disp;
	struct wl_surface *surface;
	struct xdg_surface *xsurface;
	struct xdg_toplevel *toplevel;
	struct wp_viewport *viewport;
	bool		configured;
	int32_t		win_w, win_h;	/* the compositor's size; 0: ours */
	uint32_t	disp_w, disp_h;
	/*
	 * Handed to this display (pvd_adopt): its size, taken at its first
	 * frame; until then the frame of the display it showed is laid out
	 * at that one's size (the Apple logo was stretched)
	 */
	uint32_t	next_w, next_h;
	/*
	 * The display's surface: a subsurface over the window's black one,
	 * or (no subcompositor or viewporter) the window's surface itself,
	 * stretched
	 */
	struct wl_surface *screen;
	struct wl_subsurface *screen_sub;
	struct wp_viewport *screen_vp;
	int32_t		fit[4];		/* its x, y, w, h in the window */
	uint32_t	shown;		/* the surface on screen */
	/* the pointer layer (NULL: the compositor has no subsurfaces) */
	struct wl_surface *cursor;
	struct wl_subsurface *cursor_sub;
	struct wp_viewport *cursor_vp;
	uint32_t	cursor_sid;	/* its surface; 0: hidden */
	int32_t		cursor_rect[4];	/* x, y, w, h, display pixels */
};

static pthread_mutex_t pvd_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct wl_display *display;
static struct wl_compositor *compositor;
static struct xdg_wm_base *wm_base;
static struct zwp_linux_dmabuf_v1 *dmabuf;
static struct wp_viewporter *viewporter;
static struct wl_subcompositor *subcompositor;
static struct wl_shm *shm;		/* the start-up placeholder's (splash) */
static bool broken;
static struct pvd_window windows[PVD_WINDOWS];
/*
 * The part of each display its window shows, by display (pvd_crop, which
 * may come before the window opens): from x, y; 0 x 0, all of it.
 */
static struct {
	uint32_t	w, h, x, y;
} crops[PVD_WINDOWS];
#define	CROP(w)		(&crops[(w)->disp])
static struct wl_buffer *black;		/* the windows' surfaces' buffer */
static uint32_t black_handle;
#define	BLACK_SIZE	64		/* pixels a side: one 16K GPU page */

static int	mem_import(const char *, uint32_t, void *, uint64_t,
		    uint32_t *, int *);
static struct wl_buffer *dmabuf_buffer(int, uint64_t, uint32_t, uint32_t,
		    uint32_t, bool);
static struct pvd_buffer *buffer_of(uint32_t);
static void	fixed_size(struct pvd_window *);
static int drm_fd = -1;
static struct pvd_buffer buffers[PVD_BUFFERS];
static uint64_t shows;
/*
 * The built-in display's last frame, shown or not.  Its window closes and
 * opens again (the desktop) without the guest knowing, so the guest draws
 * nothing for the new window: that one starts with this frame (it was
 * black until something on the display changed).
 */
static uint32_t main_sid;

/*
 * The part of w's display its window shows, in pixels: the crop (pvd_crop;
 * within the display), from shown_x, shown_y, or all of it.  A display that
 * is its window's surface (no subsurfaces) is shown whole.
 */
static bool
cropped(struct pvd_window *w)
{

	return (CROP(w)->w != 0 && CROP(w)->h != 0 && w->screen != w->surface &&
	    CROP(w)->x < w->disp_w && CROP(w)->y < w->disp_h);
}

static uint32_t
shown_x(struct pvd_window *w)
{

	return (cropped(w) ? CROP(w)->x : 0);
}

static uint32_t
shown_y(struct pvd_window *w)
{

	return (cropped(w) ? CROP(w)->y : 0);
}

static uint32_t
shown_w(struct pvd_window *w)
{

	if (!cropped(w))
		return (w->disp_w);
	return (CROP(w)->w < w->disp_w - CROP(w)->x ? CROP(w)->w :
	    w->disp_w - CROP(w)->x);
}

static uint32_t
shown_h(struct pvd_window *w)
{

	if (!cropped(w))
		return (w->disp_h);
	return (CROP(w)->h < w->disp_h - CROP(w)->y ? CROP(w)->h :
	    w->disp_h - CROP(w)->y);
}

/*
 * The display surface's source rect for buffer b (the next commit applies
 * it): the part shown, within b (a frame of an older size may still be on
 * it, and a source past a buffer's edge is a protocol error); pvd_mtx held.
 */
static void
crop_source(struct pvd_window *w, struct pvd_buffer *b)
{
	wl_fixed_t none = wl_fixed_from_int(-1);
	uint32_t sx, sy, sw, sh;

	if (w->screen == w->surface || b == NULL)
		return;
	sx = shown_x(w);
	sy = shown_y(w);
	sw = shown_w(w);
	sh = shown_h(w);
	if ((sw == w->disp_w && sh == w->disp_h) || sx >= b->w || sy >= b->h) {
		wp_viewport_set_source(w->screen_vp, none, none, none, none);
		return;
	}
	wp_viewport_set_source(w->screen_vp, wl_fixed_from_int(sx),
	    wl_fixed_from_int(sy),
	    wl_fixed_from_int(sw < b->w - sx ? sw : b->w - sx),
	    wl_fixed_from_int(sh < b->h - sy ? sh : b->h - sy));
}

/* input (the event thread's alone) */
static pvd_input_fn *input_fn;
static struct wl_seat *seat;
static struct wl_pointer *pointer;
static struct wl_keyboard *keyboard;
static struct pvd_window *ptr_win, *key_win;	/* where each is; or NULL */
static double ptr_x, ptr_y;		/* surface coordinates */
static uint32_t ptr_buttons;
static uint8_t keys_down[256 / 8];	/* HID usages sent down */

/* The window of one of our surfaces (an event's), or NULL */
static struct pvd_window *
window_of(struct wl_surface *s)
{
	int i;

	if (s == NULL)
		return (NULL);
	for (i = 0; i < PVD_WINDOWS; i++)
		if (windows[i].open && windows[i].surface == s)
			return (&windows[i]);
	return (NULL);
}

/* (the display it shows: input is that display's) */
#define	WINDOW_INDEX(w)	((w)->disp)

/* The open window that shows display index, or NULL; pvd_mtx held */
static struct pvd_window *
window_shows(uint32_t index)
{
	int i;

	for (i = 0; i < PVD_WINDOWS; i++)
		if (windows[i].open && windows[i].disp == index)
			return (&windows[i]);
	return (NULL);
}

/*
 * evdev key codes (linux/input-event-codes.h) to HID keyboard usages
 * (page 7); 0: not mapped.  Command is the GUI key (KEY_LEFTMETA), Option
 * Alt.
 */
static const uint8_t evdev_hid[] = {
	[1] = 0x29,				/* ESC */
	[2] = 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, /* 1-9 */
	[11] = 0x27,				/* 0 */
	[12] = 0x2d, 0x2e, 0x2a, 0x2b,	/* - = BACKSPACE TAB */
	[16] = 0x14, 0x1a, 0x08, 0x15, 0x17, 0x1c, 0x18, 0x0c, 0x12, 0x13,
						/* Q-P */
	[26] = 0x2f, 0x30, 0x28, 0xe0,	/* [ ] ENTER LEFTCTRL */
	[30] = 0x04, 0x16, 0x07, 0x09, 0x0a, 0x0b, 0x0d, 0x0e, 0x0f, /* A-L */
	[39] = 0x33, 0x34, 0x35, 0xe1, 0x31,	/* ; ' ` LEFTSHIFT \ */
	[44] = 0x1d, 0x1b, 0x06, 0x19, 0x05, 0x11, 0x10, /* Z-M */
	[51] = 0x36, 0x37, 0x38, 0xe5, 0x55,	/* , . / RIGHTSHIFT KP* */
	[56] = 0xe2, 0x2c, 0x39,		/* LEFTALT SPACE CAPSLOCK */
	[59] = 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f, 0x40, 0x41, 0x42, 0x43,
						/* F1-F10 */
	[69] = 0x53, 0x47,			/* NUMLOCK SCROLLLOCK */
	[71] = 0x5f, 0x60, 0x61, 0x56,	/* KP7 KP8 KP9 KP- */
	[75] = 0x5c, 0x5d, 0x5e, 0x57,	/* KP4 KP5 KP6 KP+ */
	[79] = 0x59, 0x5a, 0x5b, 0x62, 0x63,	/* KP1 KP2 KP3 KP0 KP. */
	[86] = 0x64,				/* 102ND */
	[87] = 0x44, 0x45,			/* F11 F12 */
	[96] = 0x58, 0xe4, 0x54, 0x46, 0xe6,	/* KPENTER RIGHTCTRL KP/
						   SYSRQ RIGHTALT */
	[102] = 0x4a, 0x52, 0x4b, 0x50, 0x4f, 0x4d, 0x51, 0x4e, 0x49, 0x4c,
		/* HOME UP PAGEUP LEFT RIGHT END DOWN PAGEDOWN INSERT DELETE */
	[117] = 0x67,				/* KP= */
	[119] = 0x48,				/* PAUSE */
	[125] = 0xe3, 0xe7, 0x65,		/* LEFTMETA RIGHTMETA COMPOSE */
};

#define	BTN_LEFT	0x110
#define	BTN_RIGHT	0x111
#define	BTN_MIDDLE	0x112

/*
 * The pointer's place as IOFixed fractions of the display's rect (over the
 * black around it: the nearest edge), and buttons.  fit is pvd_mtx's: a
 * configure may change it between two reads, which only moves one event.
 */
static void
pointer_send(void)
{
	struct pvd_window *w = ptr_win;
	double fx, fy;

	if (input_fn == NULL || w == NULL || w->fit[2] <= 0 || w->fit[3] <= 0)
		return;
	fx = (ptr_x - w->fit[0]) / w->fit[2];
	fy = (ptr_y - w->fit[1]) / w->fit[3];
	fx = fx < 0 ? 0 : fx > 1 ? 1 : fx;
	fy = fy < 0 ? 0 : fy > 1 ? 1 : fy;
	/* (fit is the part shown: the fraction is the whole display's) */
	fx = (shown_x(w) + fx * shown_w(w)) / w->disp_w;
	fy = (shown_y(w) + fy * shown_h(w)) / w->disp_h;
	input_fn(WINDOW_INDEX(w), PVD_INPUT_POINTER, (int64_t)(fx * 65536),
	    (int64_t)(fy * 65536), ptr_buttons);
}

static void
pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
    struct wl_surface *s, wl_fixed_t x, wl_fixed_t y)
{

	ptr_win = window_of(s);
	/* the guest draws its own pointer (when there is a layer for it) */
	if (ptr_win != NULL && ptr_win->cursor != NULL)
		wl_pointer_set_cursor(p, serial, NULL, 0, 0);
	ptr_x = wl_fixed_to_double(x);
	ptr_y = wl_fixed_to_double(y);
	pointer_send();
}

static void
pointer_leave(void *data, struct wl_pointer *p, uint32_t serial,
    struct wl_surface *s)
{

	/* buttons held as it left are let go */
	if (ptr_buttons != 0) {
		ptr_buttons = 0;
		pointer_send();
	}
	ptr_win = NULL;
}

static void
pointer_motion(void *data, struct wl_pointer *p, uint32_t time,
    wl_fixed_t x, wl_fixed_t y)
{

	ptr_x = wl_fixed_to_double(x);
	ptr_y = wl_fixed_to_double(y);
	pointer_send();
}

static void
pointer_button(void *data, struct wl_pointer *p, uint32_t serial,
    uint32_t time, uint32_t button, uint32_t state)
{
	uint32_t bit;

	switch (button) {
	case BTN_LEFT:
		bit = 1;
		break;
	case BTN_RIGHT:
		bit = 2;
		break;
	case BTN_MIDDLE:
		bit = 4;
		break;
	default:
		return;
	}
	if (state == WL_POINTER_BUTTON_STATE_PRESSED)
		ptr_buttons |= bit;
	else
		ptr_buttons &= ~bit;
	pointer_send();
}

/* value: surface units, 10 a wheel step (libinput's); positive is down */
static void
pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis,
    wl_fixed_t value)
{
	int64_t lines = (int64_t)(-wl_fixed_to_double(value) / 10 * 65536);

	/* (a touchpad's end: 0) */
	if (input_fn == NULL || ptr_win == NULL || lines == 0)
		return;
	if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
		input_fn(WINDOW_INDEX(ptr_win), PVD_INPUT_SCROLL, 0, lines, 0);
	else
		input_fn(WINDOW_INDEX(ptr_win), PVD_INPUT_SCROLL, lines, 0, 0);
}

static void
pointer_frame(void *data, struct wl_pointer *p)
{
}

static void
pointer_axis_source(void *data, struct wl_pointer *p, uint32_t source)
{
}

static void
pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t time,
    uint32_t axis)
{
}

static void
pointer_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis,
    int32_t discrete)
{
}

static const struct wl_pointer_listener pointer_listener = {
	pointer_enter, pointer_leave, pointer_motion, pointer_button,
	pointer_axis, pointer_frame, pointer_axis_source, pointer_axis_stop,
	pointer_axis_discrete,
};

static void
key_send(uint32_t usage, bool down)
{
	bool was = (keys_down[usage / 8] & (1 << (usage % 8))) != 0;

	if (down == was)
		return;
	if (down)
		keys_down[usage / 8] |= 1 << (usage % 8);
	else
		keys_down[usage / 8] &= ~(1 << (usage % 8));
	if (input_fn != NULL && key_win != NULL)
		input_fn(WINDOW_INDEX(key_win), PVD_INPUT_KEY, 7, usage, down);
}

static void
keyboard_keymap(void *data, struct wl_keyboard *k, uint32_t format, int fd,
    uint32_t size)
{

	close(fd);			/* usages, not the host's layout */
}

static void
keyboard_enter(void *data, struct wl_keyboard *k, uint32_t serial,
    struct wl_surface *s, struct wl_array *keys)
{

	/* the window that has the keyboard: the guest's display to make active */
	key_win = window_of(s);
	if (input_fn != NULL && key_win != NULL)
		input_fn(WINDOW_INDEX(key_win), PVD_INPUT_FOCUS, 0, 0, 0);
}

static void
keyboard_leave(void *data, struct wl_keyboard *k, uint32_t serial,
    struct wl_surface *s)
{
	uint32_t u;

	for (u = 0; u < 256; u++)
		key_send(u, false);
	key_win = NULL;
}

static void
keyboard_key(void *data, struct wl_keyboard *k, uint32_t serial,
    uint32_t time, uint32_t key, uint32_t state)
{

	if (key < sizeof(evdev_hid) && evdev_hid[key] != 0)
		key_send(evdev_hid[key],
		    state == WL_KEYBOARD_KEY_STATE_PRESSED);
}

static void
keyboard_modifiers(void *data, struct wl_keyboard *k, uint32_t serial,
    uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group)
{
}

static void
keyboard_repeat(void *data, struct wl_keyboard *k, int32_t rate,
    int32_t delay)
{
}

static const struct wl_keyboard_listener keyboard_listener = {
	keyboard_keymap, keyboard_enter, keyboard_leave, keyboard_key,
	keyboard_modifiers, keyboard_repeat,
};

static void
seat_capabilities(void *data, struct wl_seat *s, uint32_t caps)
{

	if ((caps & WL_SEAT_CAPABILITY_POINTER) != 0 && pointer == NULL) {
		pointer = wl_seat_get_pointer(s);
		wl_pointer_add_listener(pointer, &pointer_listener, NULL);
	}
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0 && keyboard == NULL) {
		keyboard = wl_seat_get_keyboard(s);
		wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL);
	}
}

static void
seat_name(void *data, struct wl_seat *s, const char *name)
{
}

static const struct wl_seat_listener seat_listener = {
	seat_capabilities, seat_name,
};

static void
registry_global(void *data, struct wl_registry *r, uint32_t name,
    const char *iface, uint32_t version)
{

	if (strcmp(iface, wl_compositor_interface.name) == 0)
		compositor = wl_registry_bind(r, name, &wl_compositor_interface,
		    version < 4 ? version : 4);
	else if (strcmp(iface, xdg_wm_base_interface.name) == 0)
		wm_base = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
	else if (strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0 &&
	    version >= 2)
		/* 2: create_immed */
		dmabuf = wl_registry_bind(r, name,
		    &zwp_linux_dmabuf_v1_interface, 3);
	else if (strcmp(iface, wp_viewporter_interface.name) == 0)
		viewporter = wl_registry_bind(r, name, &wp_viewporter_interface,
		    1);
	else if (strcmp(iface, wl_subcompositor_interface.name) == 0)
		subcompositor = wl_registry_bind(r, name,
		    &wl_subcompositor_interface, 1);
	else if (strcmp(iface, wl_shm_interface.name) == 0)
		shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (strcmp(iface, wl_seat_interface.name) == 0 && seat == NULL &&
	    input_fn != NULL && version >= 5) {
		/* 5: the pointer's frame and axis events listened to above */
		seat = wl_registry_bind(r, name, &wl_seat_interface, 5);
		wl_seat_add_listener(seat, &seat_listener, NULL);
	}
}

static void
registry_remove(void *data, struct wl_registry *r, uint32_t name)
{
}

static const struct wl_registry_listener registry_listener = {
	registry_global, registry_remove,
};

static void
wm_ping(void *data, struct xdg_wm_base *b, uint32_t serial)
{

	xdg_wm_base_pong(b, serial);
}

static const struct xdg_wm_base_listener wm_listener = { wm_ping };

/*
 * The pointer's subsurface where its rect is on the display as the window
 * shows it (the position is the parent's state: its next commit applies
 * it); pvd_mtx held.
 */
static void
cursor_place(struct pvd_window *w)
{
	int32_t cw, ch;

	if (w->cursor == NULL || w->cursor_sid == 0)
		return;
	cw = (int32_t)((int64_t)w->cursor_rect[2] * w->fit[2] / shown_w(w));
	ch = (int32_t)((int64_t)w->cursor_rect[3] * w->fit[3] / shown_h(w));
	wl_subsurface_set_position(w->cursor_sub, w->fit[0] +
	    (int32_t)((int64_t)(w->cursor_rect[0] - (int32_t)shown_x(w)) *
	    w->fit[2] / shown_w(w)), w->fit[1] +
	    (int32_t)((int64_t)(w->cursor_rect[1] - (int32_t)shown_y(w)) *
	    w->fit[3] / shown_h(w)));
	wp_viewport_set_destination(w->cursor_vp, cw > 0 ? cw : 1,
	    ch > 0 ? ch : 1);
}

/*
 * fit for the window's size, and the surfaces' sizes and the display's
 * place (applied by their next commits); pvd_mtx held.  A window the
 * compositor leaves the size of is the display's in points (two pixels
 * a point, as WindowServer draws).
 */
static void
layout(struct pvd_window *w)
{
	int32_t sw = (int32_t)shown_w(w), sh = (int32_t)shown_h(w);
	int32_t ww = w->win_w > 0 ? w->win_w : (sw + 1) / 2;
	int32_t wh = w->win_h > 0 ? w->win_h : (sh + 1) / 2;
	int32_t *fit = w->fit;

	if (w->screen == w->surface) {
		/* stretched (or, with no viewporter, as it is) */
		fit[0] = fit[1] = 0;
		fit[2] = w->viewport != NULL ? ww : (int32_t)w->disp_w;
		fit[3] = w->viewport != NULL ? wh : (int32_t)w->disp_h;
		if (w->viewport != NULL)
			wp_viewport_set_destination(w->viewport, ww, wh);
		return;
	}
	/* (the part shown, which is the whole display but for a crop) */
	if ((int64_t)ww * sh > (int64_t)wh * sw) {
		/* wider than the display: black left and right */
		fit[3] = wh;
		fit[2] = (int32_t)((int64_t)wh * sw / sh);
	} else {
		fit[2] = ww;
		fit[3] = (int32_t)((int64_t)ww * sh / sw);
	}
	if (fit[2] < 1)
		fit[2] = 1;
	if (fit[3] < 1)
		fit[3] = 1;
	fit[0] = (ww - fit[2]) / 2;
	fit[1] = (wh - fit[3]) / 2;
	wp_viewport_set_destination(w->viewport, ww, wh);
	wp_viewport_set_destination(w->screen_vp, fit[2], fit[3]);
	wl_subsurface_set_position(w->screen_sub, fit[0], fit[1]);
}

/*
 * The window's surfaces committed for a new layout (a configure, or the
 * display resized); pvd_mtx held.  The last frame goes on again, all of it
 * damaged: the first time it is one pvd_show was given before the
 * configure; later, the guest draws nothing new for a window that was
 * resized or moved to another workspace, and Hyprland, given only the
 * surface's new size, went on drawing it wrong until the guest did.
 */
static void
relayout(struct pvd_window *w)
{
	struct pvd_buffer *b;

	layout(w);
	if (w->cursor_sid != 0) {
		cursor_place(w);
		wl_surface_commit(w->cursor);
	}
	if (w->shown != 0 && (b = buffer_of(w->shown)) != NULL) {
		wl_surface_attach(w->screen, b->buffer, 0, 0);
		wl_surface_damage_buffer(w->screen, 0, 0, INT32_MAX, INT32_MAX);
	}
	if (w->screen != w->surface) {
		if (w->shown != 0) {
			crop_source(w, buffer_of(w->shown));
			wl_surface_commit(w->screen);
		}
		/* the black at the new size, and the subsurfaces' places */
		wl_surface_attach(w->surface, black, 0, 0);
		wl_surface_damage_buffer(w->surface, 0, 0, INT32_MAX,
		    INT32_MAX);
		wl_surface_commit(w->surface);
	} else if (w->shown != 0)
		wl_surface_commit(w->surface);
}

static void
xsurface_configure(void *data, struct xdg_surface *s, uint32_t serial)
{
	struct pvd_window *w = data;
	int32_t ww = 0, wh = 0;

	pthread_mutex_lock(&pvd_mtx);
	if (w->open && w->xsurface == s) {
		xdg_surface_ack_configure(s, serial);
		relayout(w);
		w->configured = true;
		wl_display_flush(display);
		ww = w->win_w;
		wh = w->win_h;
	}
	pthread_mutex_unlock(&pvd_mtx);
	/* the compositor's size, for a display that fills the window */
	if (ww > 0 && wh > 0 && input_fn != NULL)
		input_fn(WINDOW_INDEX(w), PVD_INPUT_SIZE, 2 * (int64_t)ww,
		    2 * (int64_t)wh, 0);
}

static const struct xdg_surface_listener xsurface_listener = {
	xsurface_configure,
};

static void
toplevel_configure(void *data, struct xdg_toplevel *t, int32_t width,
    int32_t height, struct wl_array *states)
{
	struct pvd_window *w = data;

	pthread_mutex_lock(&pvd_mtx);
	if (w->open && w->toplevel == t) {
		w->win_w = width;
		w->win_h = height;
	}
	pthread_mutex_unlock(&pvd_mtx);
}

/* The window's close button: the guest's to act on (nothing closes here) */
static void
toplevel_close(void *data, struct xdg_toplevel *t)
{
	struct pvd_window *w = data;

	if (input_fn != NULL)
		input_fn(WINDOW_INDEX(w), PVD_INPUT_CLOSE, 0, 0, 0);
}

static const struct xdg_toplevel_listener toplevel_listener = {
	toplevel_configure, toplevel_close,
};

static void *
dispatcher(void *arg)
{

	while (wl_display_dispatch(display) != -1)
		;
	fprintf(stderr, "darwin-display-host: display: the compositor's connection "
	    "ended: %s\n", strerror(wl_display_get_error(display)));
	pthread_mutex_lock(&pvd_mtx);
	broken = true;
	pthread_mutex_unlock(&pvd_mtx);
	/*
	 * Without the compositor nothing can be shown, and the session would
	 * hold GPU memory, and keep the GPU busy, that a compositor started
	 * again needs (a restarted Hyprland froze, 2026-12-20).  So the host
	 * ends as for SIGTERM; apple-open's daemon then stops the jail.
	 */
	kill(getpid(), SIGTERM);
	return (NULL);
}

/*
 * The black buffer a window's surface shows around its display; without
 * it (black stays NULL) a display is its window's surface, stretched.
 */
static void
black_open(void)
{
	struct drm_asahi_gem_create gc;
	int fd;

	/*
	 * agxdrm's own object, made zeros (XRGB black); not GEM_USERPTR of
	 * anonymous memory, whose 16K pages are seldom contiguous (EINVAL)
	 */
	memset(&gc, 0, sizeof(gc));
	gc.size = BLACK_SIZE * BLACK_SIZE * 4;
	if (drmIoctl(drm_fd, DRM_IOCTL_ASAHI_GEM_CREATE, &gc) != 0) {
		fprintf(stderr, "darwin-display-host: display: black: GEM_CREATE: %s\n",
		    strerror(errno));
		return;
	}
	black_handle = gc.handle;
	if (drmPrimeHandleToFD(drm_fd, black_handle, DRM_CLOEXEC | DRM_RDWR,
	    &fd) != 0) {
		struct drm_gem_close c = { .handle = black_handle };

		fprintf(stderr, "darwin-display-host: display: black: dma-buf export: "
		    "%s\n", strerror(errno));
		(void)drmIoctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &c);
		black_handle = 0;
		return;
	}
	black = dmabuf_buffer(fd, 0, BLACK_SIZE * 4, BLACK_SIZE, BLACK_SIZE,
	    false);
	close(fd);
}

/*
 * A layer of w: a subsurface over the window's surface whose own commits
 * show it, scaled by *vp, taking no input (the pointer's input is the
 * window's surface's, in its coordinates, the black around the display
 * included).
 */
static struct wl_surface *
layer_open(struct pvd_window *w, struct wl_subsurface **sub,
    struct wp_viewport **vp)
{
	struct wl_surface *s;
	struct wl_region *none;

	s = wl_compositor_create_surface(compositor);
	*sub = wl_subcompositor_get_subsurface(subcompositor, s, w->surface);
	wl_subsurface_set_desync(*sub);
	*vp = wp_viewporter_get_viewport(viewporter, s);
	none = wl_compositor_create_region(compositor);
	wl_surface_set_input_region(s, none);
	wl_region_destroy(none);
	wl_surface_commit(s);
	return (s);
}

int
pvd_init(pvd_input_fn *input)
{
	struct wl_registry *registry;
	pthread_t t;

	input_fn = input;
	if ((display = wl_display_connect(NULL)) == NULL) {
		fprintf(stderr, "darwin-display-host: display: no Wayland compositor "
		    "(WAYLAND_DISPLAY %s)\n", getenv("WAYLAND_DISPLAY") ?
		    getenv("WAYLAND_DISPLAY") : "unset");
		return (-1);
	}
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (compositor == NULL || wm_base == NULL || dmabuf == NULL) {
		fprintf(stderr, "darwin-display-host: display: the compositor lacks %s\n",
		    compositor == NULL ? "wl_compositor" : wm_base == NULL ?
		    "xdg_wm_base" : "zwp_linux_dmabuf_v1 2+");
		return (-1);
	}
	if ((drm_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC)) < 0) {
		fprintf(stderr, "darwin-display-host: display: /dev/dri/renderD128: %s\n",
		    strerror(errno));
		return (-1);
	}
	xdg_wm_base_add_listener(wm_base, &wm_listener, NULL);
	if (subcompositor != NULL && viewporter != NULL)
		black_open();
	wl_display_roundtrip(display);		/* the seat's capabilities */
	if (pthread_create(&t, NULL, dispatcher, NULL) != 0)
		return (-1);
	pthread_detach(t);
	printf("darwin-display-host: display: on the compositor; a display is %s%s%s\n",
	    black != NULL ? "fit to its window's size" : viewporter != NULL ?
	    "stretched to its window's size" : "its window's size",
	    black != NULL ? ", with a pointer layer" : "",
	    seat != NULL ? ", its window's input the guest's" : "");
	return (0);
}

/* w's Wayland objects go; pvd_mtx held */
static void
window_close(struct pvd_window *w)
{

	if (w->cursor != NULL) {
		wp_viewport_destroy(w->cursor_vp);
		wl_subsurface_destroy(w->cursor_sub);
		wl_surface_destroy(w->cursor);
	}
	if (w->screen != w->surface) {
		wp_viewport_destroy(w->screen_vp);
		wl_subsurface_destroy(w->screen_sub);
		wl_surface_destroy(w->screen);
	}
	if (w->viewport != NULL)
		wp_viewport_destroy(w->viewport);
	xdg_toplevel_destroy(w->toplevel);
	xdg_surface_destroy(w->xsurface);
	wl_surface_destroy(w->surface);
	if (ptr_win == w)
		ptr_win = NULL;
	if (key_win == w)
		key_win = NULL;
	memset(w, 0, sizeof(*w));
}

/*
 * The start-up placeholder (splash): the built-in display's first window is
 * black until WindowServer's first frame, about 7 seconds after the start,
 * which is the Apple logo over a progress bar.  Until then the window shows
 * that bar's empty track where macOS draws it, a highlight sweeping along
 * it, so the start shows something and macOS's frame carries on from it.
 * The bar as macOS 27 draws it on the 2880x1800 display (measured): 41.85%
 * to 58.15% of the width, its middle at 90.03% of the height, ~14 pixels
 * high with round ends, track 43 grey (the fill is 212); the placeholder's
 * is lighter (the user's choice).  Above it, where macOS's logo will be,
 * eclipse-freebsd's mark (brand/eclipse-mark-simple.svg: a dark disk, a
 * cream ring, a corona fading out), until macOS's first frame replaces the
 * whole placeholder.  Drawn by the CPU
 * into two wl_shm buffers of the display's shape (the GPU path is for the
 * guest's frames), until the display's first frame or its window goes;
 * once per darwin-display-host (a later window of display 0 isn't a start).
 */
#define	SPLASH_W	960		/* 2880x1800 / 3 */
#define	SPLASH_H	600
#define	SPLASH_TICK_MS	33
#define	SPLASH_SWEEP_MS	1600		/* the highlight's way across */
#define	SPLASH_TRACK	75		/* grey levels (macOS's track: 43) */
#define	SPLASH_GLOW	200
#define	SPLASH_MARK_R	(SPLASH_H * 9 / 100)	/* the mark's radius, corona in */

struct splash_buf {
	struct wl_buffer *buffer;
	uint32_t	*pixels;
	volatile bool	busy;		/* the compositor has it */
};
static struct splash_buf splash[2];
static bool splash_started;

static void
splash_release(void *data, struct wl_buffer *b)
{

	((struct splash_buf *)data)->busy = false;
}

static const struct wl_buffer_listener splash_listener = { splash_release };

/*
 * eclipse-mark-simple.svg's colour at d (its units: the mark's radius is
 * 200), over black, into rgb: the disk to 143, its ring to 157 (a 14-wide
 * stroke at 150), then the corona's gradient (stops at 0.72, 0.82 and 1 of
 * 200: cream at 0.9 to tan at 0.35 to nothing).
 */
static void
splash_mark_at(double d, double rgb[3])
{
	static const double disk[3] = { 5, 5, 6 }, cream[3] = { 255, 246, 228 },
	    tan[3] = { 217, 178, 106 };
	const double *c0, *c1;
	double t = d / 200, f, a;
	int i;

	if (d <= 143) {
		for (i = 0; i < 3; i++)
			rgb[i] = disk[i];
		return;
	}
	if (d <= 157) {
		for (i = 0; i < 3; i++)
			rgb[i] = cream[i];
		return;
	}
	if (t >= 1) {
		rgb[0] = rgb[1] = rgb[2] = 0;
		return;
	}
	if (t < 0.82) {
		f = (t - 0.72) / 0.10;
		c0 = cream;
		c1 = tan;
		a = 0.9 + (0.35 - 0.9) * f;
	} else {
		f = (t - 0.82) / 0.18;
		c0 = c1 = tan;
		a = 0.35 * (1 - f);
	}
	for (i = 0; i < 3; i++)
		rgb[i] = (c0[i] + (c1[i] - c0[i]) * f) * a;
}

/* The mark into px, centred, 4x4 samples a pixel (once, at the start) */
static void
splash_mark(uint32_t *px)
{
	const int cx = SPLASH_W / 2, cy = SPLASH_H / 2, r = SPLASH_MARK_R;
	double rgb[3], sum[3], dx, dy;
	int x, y, sx, sy, i;

	for (y = cy - r; y <= cy + r; y++)
		for (x = cx - r; x <= cx + r; x++) {
			sum[0] = sum[1] = sum[2] = 0;
			for (sy = 0; sy < 4; sy++)
				for (sx = 0; sx < 4; sx++) {
					dx = x + (sx + 0.5) / 4 - cx - 0.5;
					dy = y + (sy + 0.5) / 4 - cy - 0.5;
					splash_mark_at(sqrt(dx * dx + dy * dy) *
					    200 / r, rgb);
					for (i = 0; i < 3; i++)
						sum[i] += rgb[i];
				}
			px[y * SPLASH_W + x] = (uint32_t)(sum[0] / 16 + 0.5) <<
			    16 | (uint32_t)(sum[1] / 16 + 0.5) << 8 |
			    (uint32_t)(sum[2] / 16 + 0.5);
		}
}

/* Two black buffers in one shared memory file; false if not made */
static bool
splash_buffers(void)
{
	char path[] = "/tmp/darwin-display-host-splash-XXXXXX";
	size_t size = (size_t)SPLASH_W * SPLASH_H * 4;
	struct wl_shm_pool *pool;
	uint8_t *mem;
	int fd, i;

	if ((fd = mkstemp(path)) < 0)
		return (false);
	(void)unlink(path);
	if (ftruncate(fd, (off_t)(2 * size)) != 0 ||
	    (mem = mmap(NULL, 2 * size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    0)) == MAP_FAILED) {
		close(fd);
		return (false);
	}
	memset(mem, 0, 2 * size);		/* XRGB black */
	pool = wl_shm_create_pool(shm, fd, (int32_t)(2 * size));
	for (i = 0; i < 2; i++) {
		splash[i].pixels = (uint32_t *)(mem + i * size);
		splash_mark(splash[i].pixels);
		splash[i].buffer = wl_shm_pool_create_buffer(pool,
		    (int32_t)(i * size), SPLASH_W, SPLASH_H, SPLASH_W * 4,
		    WL_SHM_FORMAT_XRGB8888);
		wl_buffer_add_listener(splash[i].buffer, &splash_listener,
		    &splash[i]);
	}
	wl_shm_pool_destroy(pool);
	close(fd);
	return (true);
}

/* The bar into px at ms milliseconds: its rows alone (the rest stays black) */
static void
splash_draw(uint32_t *px, uint64_t ms)
{
	const int x0 = SPLASH_W * 4185 / 10000, x1 = SPLASH_W * 5815 / 10000;
	const int yc = SPLASH_H * 9003 / 10000, r = 2;	/* ~14 / 3 high */
	const int glow = (x1 - x0) / 4;		/* the highlight's half width */
	int x, y, dx, dy, s, d, g;

	/* the highlight's middle: from before the track to past its end */
	s = x0 - glow + (int)((ms % SPLASH_SWEEP_MS) * (uint64_t)(x1 - x0 +
	    2 * glow) / SPLASH_SWEEP_MS);
	for (y = yc - r; y <= yc + r; y++)
		for (x = x0; x <= x1; x++) {
			/* round ends: within r of the end circles' middles */
			dx = x < x0 + r ? x0 + r - x : x > x1 - r ? x - (x1 - r) :
			    0;
			dy = y - yc;
			if (dx * dx + dy * dy > r * r + 1) {
				px[y * SPLASH_W + x] = 0;
				continue;
			}
			d = x > s ? x - s : s - x;
			g = SPLASH_TRACK + (d < glow ? (SPLASH_GLOW -
			    SPLASH_TRACK) * (glow - d) / glow : 0);
			px[y * SPLASH_W + x] = (uint32_t)(g << 16 | g << 8 | g);
		}
}

static void *
splash_thread(void *arg __unused)
{
	wl_fixed_t none = wl_fixed_from_int(-1);
	struct timespec tick = { 0, SPLASH_TICK_MS * 1000000L };
	struct pvd_window *w;
	uint64_t ms = 0;
	int i;

	for (;; ms += SPLASH_TICK_MS) {
		pthread_mutex_lock(&pvd_mtx);
		w = window_shows(0);
		if (broken || w == NULL || w->shown != 0) {
			pthread_mutex_unlock(&pvd_mtx);
			break;
		}
		for (i = 0; i < 2 && splash[i].busy; i++)
			;
		if (w->configured && w->screen != w->surface && i < 2) {
			splash_draw(splash[i].pixels, ms);
			splash[i].busy = true;
			wp_viewport_set_source(w->screen_vp, none, none, none,
			    none);
			wl_surface_attach(w->screen, splash[i].buffer, 0, 0);
			wl_surface_damage_buffer(w->screen, 0, 0, INT32_MAX,
			    INT32_MAX);
			wl_surface_commit(w->screen);
			wl_display_flush(display);
		}
		pthread_mutex_unlock(&pvd_mtx);
		nanosleep(&tick, NULL);
	}
	return (NULL);
}

bool
pvd_placeholder(uint32_t index)
{
	struct pvd_window *w;
	bool up;

	pthread_mutex_lock(&pvd_mtx);
	up = index == 0 && splash_started && !broken &&
	    (w = window_shows(0)) != NULL && w->shown == 0;
	pthread_mutex_unlock(&pvd_mtx);
	return (up);
}

/* The placeholder for display 0's first window; pvd_mtx held */
static void
splash_start(void)
{
	pthread_t t;

	if (splash_started || shm == NULL || black == NULL)
		return;
	splash_started = true;
	if (!splash_buffers() || pthread_create(&t, NULL, splash_thread,
	    NULL) != 0)
		return;
	pthread_detach(t);
}

int
pvd_open(uint32_t index, uint32_t width, uint32_t height)
{
	struct pvd_window *w;
	char title[32];

	if (display == NULL || index >= PVD_WINDOWS || width == 0 ||
	    height == 0)
		return (-1);
	pthread_mutex_lock(&pvd_mtx);
	if (broken) {
		pthread_mutex_unlock(&pvd_mtx);
		return (-1);
	}
	if ((w = window_shows(index)) != NULL) {
		/*
		 * Resized: the guest's surfaces of the old size are no frames
		 * of this one, so nothing shows until it swaps again.
		 */
		if (w->next_w != 0) {
			/* (handed over, no frame yet: the size it takes then) */
			w->next_w = width;
			w->next_h = height;
		} else if (w->disp_w != width || w->disp_h != height) {
			w->disp_w = width;
			w->disp_h = height;
			if (w->configured)
				relayout(w);
			wl_display_flush(display);
		}
		pthread_mutex_unlock(&pvd_mtx);
		return (0);
	}
	/* a free slot (as many as displays: one is) */
	for (w = windows; w < windows + PVD_WINDOWS && w->open; w++)
		;
	if (w == windows + PVD_WINDOWS) {
		pthread_mutex_unlock(&pvd_mtx);
		return (-1);
	}
	w->open = true;
	w->disp = index;
	w->disp_w = width;
	w->disp_h = height;
	w->surface = wl_compositor_create_surface(compositor);
	if (viewporter != NULL)
		w->viewport = wp_viewporter_get_viewport(viewporter,
		    w->surface);
	w->xsurface = xdg_wm_base_get_xdg_surface(wm_base, w->surface);
	xdg_surface_add_listener(w->xsurface, &xsurface_listener, w);
	w->toplevel = xdg_surface_get_toplevel(w->xsurface);
	xdg_toplevel_add_listener(w->toplevel, &toplevel_listener, w);
	if (index == 0)
		strlcpy(title, "Apple display", sizeof(title));
	else
		snprintf(title, sizeof(title), "Apple display %u", index);
	xdg_toplevel_set_title(w->toplevel, title);
	xdg_toplevel_set_app_id(w->toplevel, "darwin-display-host");
	w->screen = w->surface;
	if (black != NULL) {
		w->screen = layer_open(w, &w->screen_sub, &w->screen_vp);
		/* (over the display's: made after it) */
		w->cursor = layer_open(w, &w->cursor_sub, &w->cursor_vp);
	}
	if (CROP(w)->w != 0)
		fixed_size(w);
	/* opened again: the last frame, put on by the first configure */
	if (index == 0 && main_sid != 0 && buffer_of(main_sid) != NULL)
		w->shown = main_sid;
	/* (the start: something shows before WindowServer's first frame) */
	else if (index == 0)
		splash_start();
	/* the first configure answers this; frames show from then on */
	wl_surface_commit(w->surface);
	wl_display_flush(display);
	pthread_mutex_unlock(&pvd_mtx);
	printf("darwin-display-host: display %u: a window for %ux%u\n", index, width,
	    height);
	return (0);
}

void
pvd_close(uint32_t index)
{
	struct pvd_window *w;

	if (display == NULL || index >= PVD_WINDOWS)
		return;
	pthread_mutex_lock(&pvd_mtx);
	/* (and its crop: pvd_crop comes again for the next window) */
	memset(&crops[index], 0, sizeof(crops[index]));
	if ((w = window_shows(index)) != NULL && !broken) {
		window_close(w);
		wl_display_flush(display);
	}
	pthread_mutex_unlock(&pvd_mtx);
}

bool
pvd_is_open(uint32_t index)
{
	bool open;

	pthread_mutex_lock(&pvd_mtx);
	open = window_shows(index) != NULL;
	pthread_mutex_unlock(&pvd_mtx);
	return (open);
}

int
pvd_adopt(uint32_t index, uint32_t from, uint32_t width, uint32_t height)
{
	struct pvd_window *w;
	int32_t ww = 0, wh = 0;
	char title[32];

	if (display == NULL || index >= PVD_WINDOWS || from >= PVD_WINDOWS ||
	    index == from || width == 0 || height == 0)
		return (-1);
	pthread_mutex_lock(&pvd_mtx);
	if (broken || window_shows(index) != NULL ||
	    (w = window_shows(from)) == NULL) {
		pthread_mutex_unlock(&pvd_mtx);
		return (-1);
	}
	/*
	 * The window, its title and its size stay; what it shows is the other
	 * display's from now on.  The frame on it stays, as it was, until that
	 * display swaps (next_w), the pointer goes.
	 */
	w->disp = index;
	w->next_w = width;
	w->next_h = height;
	snprintf(title, sizeof(title), "Apple display %u", index);
	xdg_toplevel_set_title(w->toplevel, title);
	fixed_size(w);
	if (w->cursor != NULL && w->cursor_sid != 0) {
		w->cursor_sid = 0;
		wl_surface_attach(w->cursor, NULL, 0, 0);
		wl_surface_commit(w->cursor);
	}
	if (w->configured) {
		relayout(w);
		ww = w->win_w;
		wh = w->win_h;
	} else
		wl_surface_commit(w->surface);
	wl_display_flush(display);
	pthread_mutex_unlock(&pvd_mtx);
	printf("darwin-display-host: display %u: display %u's window, for %ux%u\n", index,
	    from, width, height);
	/* (the window's size, for a display that fills it, as at a configure) */
	if (ww > 0 && wh > 0 && input_fn != NULL)
		input_fn(index, PVD_INPUT_SIZE, 2 * (int64_t)ww, 2 * (int64_t)wh,
		    0);
	return (0);
}

void
pvd_title(uint32_t index, const char *title)
{
	struct pvd_window *w;

	if (display == NULL || index >= PVD_WINDOWS)
		return;
	pthread_mutex_lock(&pvd_mtx);
	if ((w = window_shows(index)) != NULL && !broken) {
		xdg_toplevel_set_title(w->toplevel, title);
		wl_display_flush(display);
	}
	pthread_mutex_unlock(&pvd_mtx);
}

/*
 * A cropped display's window has the crop's size, fixed (min = max), as
 * the Apple window's is: a compositor floats such a window at that size,
 * not tiled, but decides so when the window first shows, so a crop comes
 * before pvd_open; pvd_mtx held.
 */
static void
fixed_size(struct pvd_window *w)
{
	int32_t mw = 0, mh = 0;

	if (CROP(w)->w != 0 && CROP(w)->h != 0) {
		mw = (int32_t)(shown_w(w) + 1) / 2;
		mh = (int32_t)(shown_h(w) + 1) / 2;
	}
	xdg_toplevel_set_min_size(w->toplevel, mw, mh);
	xdg_toplevel_set_max_size(w->toplevel, mw, mh);
}

void
pvd_crop(uint32_t index, uint32_t width, uint32_t height, uint32_t x,
    uint32_t y)
{
	struct pvd_window *w;

	if (display == NULL || index >= PVD_WINDOWS)
		return;
	pthread_mutex_lock(&pvd_mtx);
	if (!broken && (crops[index].w != width || crops[index].h != height ||
	    crops[index].x != x || crops[index].y != y)) {
		/* (for a window not open yet: pvd_open's, see fixed_size) */
		crops[index].w = width;
		crops[index].h = height;
		crops[index].x = x;
		crops[index].y = y;
		if ((w = window_shows(index)) != NULL) {
			fixed_size(w);
			if (w->configured)
				relayout(w);
			else
				wl_surface_commit(w->surface);
			wl_display_flush(display);
			printf("darwin-display-host: display %u: shows %ux%u of it at "
			    "%u,%u\n", index, shown_w(w), shown_h(w),
			    shown_x(w), shown_y(w));
		}
	}
	pthread_mutex_unlock(&pvd_mtx);
}

static void
buffer_free(struct pvd_buffer *b)
{
	struct drm_gem_close gc = { .handle = b->handle };

	if (b->buffer != NULL)
		wl_buffer_destroy(b->buffer);
	if (b->handle != 0)
		(void)drmIoctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &gc);
	memset(b, 0, sizeof(*b));
}

static struct pvd_buffer *
buffer_of(uint32_t sid)
{
	int i;

	for (i = 0; i < PVD_BUFFERS; i++)
		if (buffers[i].sid == sid)
			return (&buffers[i]);
	return (NULL);
}

/* Whether a window shows sid, as its display or its pointer; pvd_mtx held */
static bool
buffer_on_screen(uint32_t sid)
{
	int i;

	for (i = 0; i < PVD_WINDOWS; i++)
		if (windows[i].open && (windows[i].shown == sid ||
		    windows[i].cursor_sid == sid))
			return (true);
	return (false);
}

bool
pvd_has(uint32_t sid)
{
	bool has;

	pthread_mutex_lock(&pvd_mtx);
	has = buffer_of(sid) != NULL;
	pthread_mutex_unlock(&pvd_mtx);
	return (has);
}

/*
 * Memory (16K-aligned, a multiple of 16K) as an agxdrm object, *handle,
 * and its dma-buf, *fd; 0 if made.  what names it in messages.
 */
static int
mem_import(const char *what, uint32_t n, void *mem, uint64_t size,
    uint32_t *handle, int *fd)
{
	struct drm_asahi_gem_userptr up;

	if (((uintptr_t)mem | size) & 0x3fff)
		return (-1);
	memset(&up, 0, sizeof(up));
	up.userptr = (uintptr_t)mem;
	up.size = size;
	/* (not READ_ONLY: the compositor's Mesa binds what it imports
	 * read-write, and agxdrm refuses that for a read-only object) */
	if (drmIoctl(drm_fd, DRM_IOCTL_ASAHI_GEM_USERPTR, &up) != 0) {
		fprintf(stderr, "darwin-display-host: display: %s %u: GEM_USERPTR: "
		    "%s\n", what, n, strerror(errno));
		return (-1);
	}
	/* read-write, as Mesa exports: the dma-buf's sync ioctls refuse a
	 * read-only file (EBADF), and the compositor's Mesa then drops every
	 * batch sampling the buffer (importtest.c shows it) */
	if (drmPrimeHandleToFD(drm_fd, up.handle, DRM_CLOEXEC | DRM_RDWR,
	    fd) != 0) {
		struct drm_gem_close gc = { .handle = up.handle };

		fprintf(stderr, "darwin-display-host: display: %s %u: dma-buf "
		    "export: %s\n", what, n, strerror(errno));
		(void)drmIoctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &gc);
		return (-1);
	}
	*handle = up.handle;
	return (0);
}

/*
 * A linear linux-dmabuf buffer of fd's pixels at offset, stride bytes a
 * row.  BGRA in memory is DRM's XRGB8888 (the display's alpha unused) or
 * ARGB8888 (the pointer's, premultiplied as Wayland's is).
 */
static struct wl_buffer *
dmabuf_buffer(int fd, uint64_t offset, uint32_t stride, uint32_t width,
    uint32_t height, bool alpha)
{
	struct zwp_linux_buffer_params_v1 *params;
	struct wl_buffer *buffer;

	params = zwp_linux_dmabuf_v1_create_params(dmabuf);
	zwp_linux_buffer_params_v1_add(params, fd, 0, (uint32_t)offset, stride,
	    (uint32_t)(DRM_FORMAT_MOD_LINEAR >> 32),
	    (uint32_t)DRM_FORMAT_MOD_LINEAR);
	buffer = zwp_linux_buffer_params_v1_create_immed(params,
	    (int32_t)width, (int32_t)height,
	    alpha ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888, 0);
	zwp_linux_buffer_params_v1_destroy(params);
	return (buffer);
}

int
pvd_surface(uint32_t sid, void *mem, uint64_t size, uint64_t offset,
    uint32_t stride, uint32_t width, uint32_t height, bool alpha)
{
	struct pvd_buffer *b, *old = NULL;
	uint32_t handle;
	int fd = -1, i, error = -1;

	if (display == NULL ||
	    mem_import("surface", sid, mem, size, &handle, &fd) != 0)
		return (-1);
	pthread_mutex_lock(&pvd_mtx);
	if (broken)
		goto out;
	/* a free slot, or the one shown longest ago (never one on screen) */
	for (i = 0; i < PVD_BUFFERS; i++) {
		b = &buffers[i];
		if (b->sid == 0) {
			old = b;
			break;
		}
		if (!buffer_on_screen(b->sid) &&
		    (old == NULL || b->used < old->used))
			old = b;
	}
	if (old == NULL)
		goto out;
	buffer_free(old);
	b = old;
	b->sid = sid;
	b->handle = handle;
	b->w = width;
	b->h = height;
	b->buffer = dmabuf_buffer(fd, offset, stride, width, height, alpha);
	wl_display_flush(display);
	handle = 0;
	error = 0;
out:
	pthread_mutex_unlock(&pvd_mtx);
	close(fd);
	if (handle != 0) {
		struct drm_gem_close gc = { .handle = handle };

		(void)drmIoctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &gc);
	}
	return (error);
}

void
pvd_show(uint32_t index, uint32_t sid)
{
	struct pvd_window *w;
	struct pvd_buffer *b;
	bool sized = false;

	if (index >= PVD_WINDOWS)
		return;
	pthread_mutex_lock(&pvd_mtx);
	if (index == 0)
		main_sid = sid;
	if (!broken && (w = window_shows(index)) != NULL &&
	    (b = buffer_of(sid)) != NULL) {
		b->used = ++shows;
		w->shown = sid;
		/* the display it was handed to: its size from its first frame */
		if (w->next_w != 0) {
			w->disp_w = w->next_w;
			w->disp_h = w->next_h;
			w->next_w = w->next_h = 0;
			if (w->configured)
				layout(w);
			sized = true;
		}
		/* (before the first configure: it puts the frame on) */
		if (w->configured) {
			crop_source(w, b);
			wl_surface_attach(w->screen, b->buffer, 0, 0);
			wl_surface_damage_buffer(w->screen, 0, 0, INT32_MAX,
			    INT32_MAX);
			wl_surface_commit(w->screen);
			/* (the layout's place and size are the window's state) */
			if (sized && w->screen != w->surface)
				wl_surface_commit(w->surface);
			wl_display_flush(display);
		}
	}
	pthread_mutex_unlock(&pvd_mtx);
}

void
pvd_pointer(uint32_t index, uint32_t sid, struct pvd_rect src,
    struct pvd_rect dst)
{
	struct pvd_window *w;
	struct pvd_buffer *b = NULL;
	wl_fixed_t none = wl_fixed_from_int(-1);

	if (index >= PVD_WINDOWS)
		return;
	if (dst.w <= 0 || dst.h <= 0)
		sid = 0;
	pthread_mutex_lock(&pvd_mtx);
	if (broken || (w = window_shows(index)) == NULL || !w->configured ||
	    w->cursor == NULL ||
	    (sid != 0 && (b = buffer_of(sid)) == NULL)) {
		pthread_mutex_unlock(&pvd_mtx);
		return;
	}
	if (b == NULL) {
		if (w->cursor_sid != 0) {
			w->cursor_sid = 0;
			wl_surface_attach(w->cursor, NULL, 0, 0);
			wl_surface_commit(w->cursor);
		}
	} else {
		b->used = shows;	/* (not a frame of the display's) */
		w->cursor_sid = sid;
		w->cursor_rect[0] = dst.x;
		w->cursor_rect[1] = dst.y;
		w->cursor_rect[2] = dst.w;
		w->cursor_rect[3] = dst.h;
		cursor_place(w);
		/*
		 * At a display's edge WindowServer shows a part of it: that
		 * part, not all of it squeezed into the part's place.  (One
		 * outside the buffer is a protocol error: all of it, then.)
		 */
		if (src.x >= 0 && src.y >= 0 && src.w > 0 && src.h > 0 &&
		    (int64_t)src.x + src.w <= b->w &&
		    (int64_t)src.y + src.h <= b->h)
			wp_viewport_set_source(w->cursor_vp,
			    wl_fixed_from_int(src.x), wl_fixed_from_int(src.y),
			    wl_fixed_from_int(src.w), wl_fixed_from_int(src.h));
		else
			wp_viewport_set_source(w->cursor_vp, none, none, none,
			    none);
		wl_surface_attach(w->cursor, b->buffer, 0, 0);
		wl_surface_damage_buffer(w->cursor, 0, 0, INT32_MAX,
		    INT32_MAX);
		wl_surface_commit(w->cursor);
		/* the position is the window's surface's state (which has a
		 * buffer from the start, the black, or once a frame shows) */
		if (w->screen != w->surface || w->shown != 0)
			wl_surface_commit(w->surface);
	}
	wl_display_flush(display);
	pthread_mutex_unlock(&pvd_mtx);
}

uint64_t
pvd_shown(void)
{

	return (shows);
}
