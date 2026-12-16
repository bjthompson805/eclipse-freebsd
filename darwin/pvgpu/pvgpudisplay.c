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
 * thread of their own (pings, configures); requests may come from any
 * thread (pvd_show from a Metal completion handler), under pvd_mtx.
 *
 * Not done yet: the pointer layer (WindowServer's layer 1), and a swap
 * completes on darwin.ko's vblank, not when the compositor shows it, so
 * the guest may draw into a surface still on screen (a torn frame, not a
 * fault: the pages stay held while the buffer exists).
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

static void
xsurface_configure(void *data, struct xdg_surface *s, uint32_t serial)
{

	pthread_mutex_lock(&pvd_mtx);
	xdg_surface_ack_configure(s, serial);
	if (viewport != NULL)
		wp_viewport_set_destination(viewport,
		    win_w > 0 ? win_w : (int32_t)disp_w,
		    win_h > 0 ? win_h : (int32_t)disp_h);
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
pvd_open(uint32_t width, uint32_t height)
{
	struct wl_registry *registry;
	pthread_t t;

	disp_w = width;
	disp_h = height;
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
	wl_surface_commit(surface);
	while (!configured)
		if (wl_display_dispatch(display) == -1)
			return (-1);
	if (pthread_create(&t, NULL, dispatcher, NULL) != 0)
		return (-1);
	pthread_detach(t);
	printf("pvgpuhost: display: a %ux%u window on the compositor%s\n",
	    width, height, viewport != NULL ? ", scaled to its size" : "");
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
    uint32_t stride, uint32_t width, uint32_t height)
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
	/* a free slot, or the one shown longest ago (never the one shown) */
	for (i = 0; i < PVD_BUFFERS; i++) {
		b = &buffers[i];
		if (b->sid == 0) {
			old = b;
			break;
		}
		if (b->sid != shown && (old == NULL || b->used < old->used))
			old = b;
	}
	buffer_free(old);
	b = old;
	b->sid = sid;
	b->handle = up.handle;
	/* BGRA in memory is DRM's XRGB8888; the display's alpha is unused */
	params = zwp_linux_dmabuf_v1_create_params(dmabuf);
	zwp_linux_buffer_params_v1_add(params, fd, 0, (uint32_t)offset, stride,
	    (uint32_t)(DRM_FORMAT_MOD_LINEAR >> 32),
	    (uint32_t)DRM_FORMAT_MOD_LINEAR);
	b->buffer = zwp_linux_buffer_params_v1_create_immed(params,
	    (int32_t)width, (int32_t)height, DRM_FORMAT_XRGB8888, 0);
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

uint64_t
pvd_shown(void)
{

	return (shows);
}
