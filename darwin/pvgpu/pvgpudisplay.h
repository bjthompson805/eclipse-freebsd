/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * darwin-display-host's display windows (pvgpudisplay.c): a window for each of the
 * guest's displays, by the display's index (darwin_pvgpu.c's).
 */

#ifndef PVGPUDISPLAY_H
#define	PVGPUDISPLAY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Input in a display's window, for the guest (darwin_pvgpu.c's
 * PVGPU_INPUT_*): the pointer at x, y (IOFixed, 0..1 across the display)
 * with buttons (bit 0 left, 1 right, 2 middle); scrolling by dx, dy
 * (IOFixed lines, y up); a key as a HID keyboard usage (page 7), down or
 * up.  And what the compositor does with the window: it got the keyboard
 * (its display is the one to make active); its close button was used (the
 * window stays until pvd_close); it gave the window a size (a, b: that
 * size in the display's pixels, two a point, for a display of just that
 * size).  Called on the event thread.
 */
#define	PVD_INPUT_POINTER	1	/* x, y, buttons */
#define	PVD_INPUT_SCROLL	2	/* dx, dy, 0 */
#define	PVD_INPUT_KEY		3	/* usage page, usage, down */
#define	PVD_INPUT_FOCUS		4
#define	PVD_INPUT_CLOSE		5
#define	PVD_INPUT_SIZE		6	/* width, height, 0 */
typedef void pvd_input_fn(uint32_t display, uint32_t kind, int64_t a,
	    int64_t b, int64_t c);

/*
 * Connects to the Wayland compositor; the windows' input goes to input (or
 * nowhere, if NULL).  0 if connected.
 */
int	pvd_init(pvd_input_fn *input);
/*
 * A window for display index, width x height pixels (the window is that in
 * points, two pixels a point, where the compositor leaves it the size); or,
 * if it has one, the display's new size.  0 if made.
 */
int	pvd_open(uint32_t index, uint32_t width, uint32_t height);
/* The display's window goes */
void	pvd_close(uint32_t index);
/* Whether display index has a window */
bool	pvd_is_open(uint32_t index);
/*
 * Display from's window becomes display index's (width x height pixels),
 * which has none: the window stays open (the first Apple window's display
 * takes the built-in display's, which showed the start up, with no window
 * closed and another opened).  0 if done; else nothing changed.
 */
int	pvd_adopt(uint32_t index, uint32_t from, uint32_t width,
	    uint32_t height);
/* The title of display index's window, if it has one open (UTF-8). */
void	pvd_title(uint32_t index, const char *title);
/*
 * Display index's window shows only its width x height pixels from x, y
 * (a window that can't be made the display's size: it and the menu bar
 * above it, or it alone for an application without a menu bar), at that
 * size; 0 x 0 shows the whole display again.  Before pvd_open, for the
 * window it opens (fixed in size from its start, which a compositor
 * floats); pvd_close forgets it.
 */
void	pvd_crop(uint32_t index, uint32_t width, uint32_t height, uint32_t x,
	    uint32_t y);
/* Whether IOSurface sid has a buffer already */
bool	pvd_has(uint32_t sid);
/*
 * IOSurface sid as a buffer: its memory (the host's mapping, 16K-aligned,
 * a multiple of 16K; needed only during the call), its pixels at offset,
 * stride bytes a row, BGRA (premultiplied alpha if alpha, else none).
 * 0 if made.
 */
int	pvd_surface(uint32_t sid, void *mem, uint64_t size, uint64_t offset,
	    uint32_t stride, uint32_t width, uint32_t height, bool alpha);
/*
 * Whether display index's window still shows the start-up placeholder
 * (no frame of the display's yet): a blank frame isn't shown then
 */
bool	pvd_placeholder(uint32_t index);
/* Shows sid's buffer (pvd_surface's) in display index's window */
void	pvd_show(uint32_t index, uint32_t sid);
/*
 * A display's pointer: the part src of sid's buffer (an alpha one) over the
 * display at dst, in display pixels; sid 0, or nothing of it, hides it
 */
struct pvd_rect { int32_t x, y, w, h; };
void	pvd_pointer(uint32_t index, uint32_t sid, struct pvd_rect src,
	    struct pvd_rect dst);
/* How many frames were shown */
uint64_t pvd_shown(void);

#ifdef __cplusplus
}
#endif

#endif
