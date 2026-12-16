/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * pvgpuhost's display: the paravirtual display's frames in a window on
 * the host's Wayland compositor, without copying them.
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
 * The window is an xdg-shell toplevel; wp_viewporter scales the display
 * to whatever size the compositor gives it.  Events are dispatched on a
 * thread of their own (pings, configures, input); requests may come from
 * any thread (pvd_show from a Metal completion handler), under pvd_mtx.
 *
 * Input: the seat's pointer and keyboard in the window go to pvd_open's
 * input function: the pointer as a fraction of the window (the display
 * scaled to it), so the guest's pointer is where the host's is; keys as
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
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <wayland-client.h>
#include <xf86drm.h>
#include <drm_fourcc.h>

#include "asahi_drm.h"
#include "xdg-shell-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "viewporter-client-protocol.h"

#include "pvgpudisplay.h"

#define	PVD_BUFFERS	8	/* surfaces kept as buffers, the oldest let go */

struct pvd_buffer {
	uint32_t	sid;		/* the IOSurface; 0: free */
	uint32_t	handle;		/* the agxdrm object */
	struct wl_buffer *buffer;
	uint64_t	used;		/* the last pvd_show, for eviction */
};

static pthread_mutex_t pvd_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct wl_display *display;
static struct wl_compositor *compositor;
static struct xdg_wm_base *wm_base;
static struct zwp_linux_dmabuf_v1 *dmabuf;
static struct wp_viewporter *viewporter;
static struct wl_surface *surface;
static struct xdg_surface *xsurface;
static struct xdg_toplevel *toplevel;
static struct wp_viewport *viewport;
static bool configured, broken;
static int32_t win_w, win_h;		/* the compositor's size; 0: ours */
static uint32_t disp_w, disp_h;
static int drm_fd = -1;
static struct pvd_buffer buffers[PVD_BUFFERS];
static uint64_t shows;
static uint32_t shown;			/* the surface on screen */

/* the pointer layer (NULL: the compositor has no subsurfaces) */
static struct wl_subcompositor *subcompositor;
static struct wl_surface *cursor;
static struct wl_subsurface *cursor_sub;
static struct wp_viewport *cursor_vp;
static uint32_t cursor_sid;		/* its surface; 0: hidden */
static int32_t cursor_rect[4];		/* x, y, w, h, display pixels */

/* input (the event thread's alone) */
static pvd_input_fn *input_fn;
static struct wl_seat *seat;
static struct wl_pointer *pointer;
static struct wl_keyboard *keyboard;
static double ptr_x, ptr_y;		/* surface coordinates */
static uint32_t ptr_buttons;
static uint8_t keys_down[256 / 8];	/* HID usages sent down */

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

/* The pointer's place as IOFixed fractions of the window, and buttons. */
static void
pointer_send(void)
{
	double w = win_w > 0 ? win_w : disp_w, h = win_h > 0 ? win_h : disp_h;
	double fx = ptr_x / w, fy = ptr_y / h;

	if (input_fn == NULL)
		return;
	fx = fx < 0 ? 0 : fx > 1 ? 1 : fx;
	fy = fy < 0 ? 0 : fy > 1 ? 1 : fy;
	input_fn(PVD_INPUT_POINTER, (int64_t)(fx * 65536), (int64_t)(fy * 65536),
	    ptr_buttons);
}

static void
pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
    struct wl_surface *s, wl_fixed_t x, wl_fixed_t y)
{

	/* the guest draws its own pointer (when there is a layer for it) */
	if (cursor != NULL)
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

	if (input_fn == NULL || lines == 0)	/* (a touchpad's end: 0) */
		return;
	if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
		input_fn(PVD_INPUT_SCROLL, 0, lines, 0);
	else
		input_fn(PVD_INPUT_SCROLL, lines, 0, 0);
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
	if (input_fn != NULL)
		input_fn(PVD_INPUT_KEY, 7, usage, down);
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
}

static void
keyboard_leave(void *data, struct wl_keyboard *k, uint32_t serial,
    struct wl_surface *s)
{
	uint32_t u;

	for (u = 0; u < 256; u++)
		key_send(u, false);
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
 * scales it (the position is the parent's state: its next commit applies
 * it); pvd_mtx held.
 */
static void
cursor_place(void)
{
	int32_t w = win_w > 0 ? win_w : (int32_t)disp_w;
	int32_t h = win_h > 0 ? win_h : (int32_t)disp_h;
	int32_t cw, ch;

	if (cursor == NULL || cursor_sid == 0)
		return;
	cw = (int32_t)((int64_t)cursor_rect[2] * w / disp_w);
	ch = (int32_t)((int64_t)cursor_rect[3] * h / disp_h);
	wl_subsurface_set_position(cursor_sub,
	    (int32_t)((int64_t)cursor_rect[0] * w / disp_w),
	    (int32_t)((int64_t)cursor_rect[1] * h / disp_h));
	wp_viewport_set_destination(cursor_vp, cw > 0 ? cw : 1,
	    ch > 0 ? ch : 1);
}

static void
xsurface_configure(void *data, struct xdg_surface *s, uint32_t serial)
{

	pthread_mutex_lock(&pvd_mtx);
	xdg_surface_ack_configure(s, serial);
	if (viewport != NULL)
		wp_viewport_set_destination(viewport,
		    win_w > 0 ? win_w : (int32_t)disp_w,
		    win_h > 0 ? win_h : (int32_t)disp_h);
	if (cursor_sid != 0) {
		cursor_place();
		wl_surface_commit(cursor);
	}
	/* (the next attach commits it) */
	if (configured && shown != 0)
		wl_surface_commit(surface);
	configured = true;
	pthread_mutex_unlock(&pvd_mtx);
}

static const struct xdg_surface_listener xsurface_listener = {
	xsurface_configure,
};

static void
toplevel_configure(void *data, struct xdg_toplevel *t, int32_t w, int32_t h,
    struct wl_array *states)
{

	win_w = w;
	win_h = h;
}

static void
toplevel_close(void *data, struct xdg_toplevel *t)
{
}

static const struct xdg_toplevel_listener toplevel_listener = {
	toplevel_configure, toplevel_close,
};

static void *
dispatcher(void *arg)
{

	while (wl_display_dispatch(display) != -1)
		;
	fprintf(stderr, "pvgpuhost: display: the compositor's connection "
	    "ended: %s\n", strerror(wl_display_get_error(display)));
	pthread_mutex_lock(&pvd_mtx);
	broken = true;
	pthread_mutex_unlock(&pvd_mtx);
	return (NULL);
}

int
pvd_open(uint32_t width, uint32_t height, pvd_input_fn *input)
{
	struct wl_registry *registry;
	pthread_t t;

	disp_w = width;
	disp_h = height;
	input_fn = input;
	if ((display = wl_display_connect(NULL)) == NULL) {
		fprintf(stderr, "pvgpuhost: display: no Wayland compositor "
		    "(WAYLAND_DISPLAY %s)\n", getenv("WAYLAND_DISPLAY") ?
		    getenv("WAYLAND_DISPLAY") : "unset");
		return (-1);
	}
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (compositor == NULL || wm_base == NULL || dmabuf == NULL) {
		fprintf(stderr, "pvgpuhost: display: the compositor lacks %s\n",
		    compositor == NULL ? "wl_compositor" : wm_base == NULL ?
		    "xdg_wm_base" : "zwp_linux_dmabuf_v1 2+");
		return (-1);
	}
	if ((drm_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC)) < 0) {
		fprintf(stderr, "pvgpuhost: display: /dev/dri/renderD128: %s\n",
		    strerror(errno));
		return (-1);
	}
	xdg_wm_base_add_listener(wm_base, &wm_listener, NULL);
	surface = wl_compositor_create_surface(compositor);
	if (viewporter != NULL)
		viewport = wp_viewporter_get_viewport(viewporter, surface);
	xsurface = xdg_wm_base_get_xdg_surface(wm_base, surface);
	xdg_surface_add_listener(xsurface, &xsurface_listener, NULL);
	toplevel = xdg_surface_get_toplevel(xsurface);
	xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
	xdg_toplevel_set_title(toplevel, "Apple display");
	xdg_toplevel_set_app_id(toplevel, "pvgpuhost");
	if (subcompositor != NULL && viewporter != NULL) {
		struct wl_region *none;

		cursor = wl_compositor_create_surface(compositor);
		cursor_sub = wl_subcompositor_get_subsurface(subcompositor,
		    cursor, surface);
		/* its own commits show it, the display's or not */
		wl_subsurface_set_desync(cursor_sub);
		cursor_vp = wp_viewporter_get_viewport(viewporter, cursor);
		/* the pointer's input is the window's, not the layer's */
		none = wl_compositor_create_region(compositor);
		wl_surface_set_input_region(cursor, none);
		wl_region_destroy(none);
		wl_surface_commit(cursor);
	}
	wl_surface_commit(surface);
	while (!configured)
		if (wl_display_dispatch(display) == -1)
			return (-1);
	if (pthread_create(&t, NULL, dispatcher, NULL) != 0)
		return (-1);
	pthread_detach(t);
	printf("pvgpuhost: display: a %ux%u window on the compositor%s%s%s\n",
	    width, height, viewport != NULL ? ", scaled to its size" : "",
	    cursor != NULL ? ", a pointer layer" : "",
	    seat != NULL ? ", its input to the guest" : "");
	return (0);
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

bool
pvd_has(uint32_t sid)
{
	bool has;

	pthread_mutex_lock(&pvd_mtx);
	has = buffer_of(sid) != NULL;
	pthread_mutex_unlock(&pvd_mtx);
	return (has);
}

int
pvd_surface(uint32_t sid, void *mem, uint64_t size, uint64_t offset,
    uint32_t stride, uint32_t width, uint32_t height, bool alpha)
{
	struct drm_asahi_gem_userptr up;
	struct zwp_linux_buffer_params_v1 *params;
	struct pvd_buffer *b, *old = NULL;
	int fd = -1, i, error = -1;

	if (display == NULL || ((uintptr_t)mem | size) & 0x3fff)
		return (-1);
	memset(&up, 0, sizeof(up));
	up.userptr = (uintptr_t)mem;
	up.size = size;
	/* (not READ_ONLY: the compositor's Mesa binds what it imports
	 * read-write, and agxdrm refuses that for a read-only object) */
	if (drmIoctl(drm_fd, DRM_IOCTL_ASAHI_GEM_USERPTR, &up) != 0) {
		fprintf(stderr, "pvgpuhost: display: surface %u: GEM_USERPTR: "
		    "%s\n", sid, strerror(errno));
		return (-1);
	}
	/* read-write, as Mesa exports: the dma-buf's sync ioctls refuse a
	 * read-only file (EBADF), and the compositor's Mesa then drops every
	 * batch sampling the buffer (importtest.c shows it) */
	if (drmPrimeHandleToFD(drm_fd, up.handle, DRM_CLOEXEC | DRM_RDWR,
	    &fd) != 0) {
		struct drm_gem_close gc = { .handle = up.handle };

		fprintf(stderr, "pvgpuhost: display: surface %u: dma-buf "
		    "export: %s\n", sid, strerror(errno));
		(void)drmIoctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &gc);
		return (-1);
	}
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
		if (b->sid != shown && b->sid != cursor_sid &&
		    (old == NULL || b->used < old->used))
			old = b;
	}
	buffer_free(old);
	b = old;
	b->sid = sid;
	b->handle = up.handle;
	/*
	 * BGRA in memory is DRM's XRGB8888 (the display's alpha unused) or
	 * ARGB8888 (the pointer's, premultiplied as Wayland's is)
	 */
	params = zwp_linux_dmabuf_v1_create_params(dmabuf);
	zwp_linux_buffer_params_v1_add(params, fd, 0, (uint32_t)offset, stride,
	    (uint32_t)(DRM_FORMAT_MOD_LINEAR >> 32),
	    (uint32_t)DRM_FORMAT_MOD_LINEAR);
	b->buffer = zwp_linux_buffer_params_v1_create_immed(params,
	    (int32_t)width, (int32_t)height,
	    alpha ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888, 0);
	zwp_linux_buffer_params_v1_destroy(params);
	wl_display_flush(display);
	up.handle = 0;
	error = 0;
out:
	pthread_mutex_unlock(&pvd_mtx);
	close(fd);
	if (up.handle != 0) {
		struct drm_gem_close gc = { .handle = up.handle };

		(void)drmIoctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &gc);
	}
	return (error);
}

void
pvd_show(uint32_t sid)
{
	struct pvd_buffer *b;

	pthread_mutex_lock(&pvd_mtx);
	if (!broken && (b = buffer_of(sid)) != NULL) {
		b->used = ++shows;
		shown = sid;
		wl_surface_attach(surface, b->buffer, 0, 0);
		wl_surface_damage_buffer(surface, 0, 0, INT32_MAX, INT32_MAX);
		wl_surface_commit(surface);
		wl_display_flush(display);
	}
	pthread_mutex_unlock(&pvd_mtx);
}

void
pvd_pointer(uint32_t sid, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
	struct pvd_buffer *b = NULL;

	pthread_mutex_lock(&pvd_mtx);
	if (broken || cursor == NULL || (sid != 0 &&
	    (b = buffer_of(sid)) == NULL)) {
		pthread_mutex_unlock(&pvd_mtx);
		return;
	}
	if (b == NULL) {
		if (cursor_sid != 0) {
			cursor_sid = 0;
			wl_surface_attach(cursor, NULL, 0, 0);
			wl_surface_commit(cursor);
		}
	} else {
		b->used = shows;	/* (not a frame of the display's) */
		cursor_sid = sid;
		cursor_rect[0] = x;
		cursor_rect[1] = y;
		cursor_rect[2] = (int32_t)w;
		cursor_rect[3] = (int32_t)h;
		cursor_place();
		wl_surface_attach(cursor, b->buffer, 0, 0);
		wl_surface_damage_buffer(cursor, 0, 0, INT32_MAX, INT32_MAX);
		wl_surface_commit(cursor);
		/* the position is the display's state */
		if (shown != 0)
			wl_surface_commit(surface);
	}
	wl_display_flush(display);
	pthread_mutex_unlock(&pvd_mtx);
}

uint64_t
pvd_shown(void)
{

	return (shows);
}
