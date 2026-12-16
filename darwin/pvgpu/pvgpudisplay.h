/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * pvgpuhost's display window (pvgpudisplay.c).
 */

#ifndef PVGPUDISPLAY_H
#define	PVGPUDISPLAY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A window of the display's size on the Wayland compositor; 0 if made */
int	pvd_open(uint32_t width, uint32_t height);
/* Whether IOSurface sid has a buffer already */
bool	pvd_has(uint32_t sid);
/*
 * IOSurface sid as a buffer: its memory (the host's mapping, 16K-aligned,
 * a multiple of 16K; needed only during the call), its pixels at offset,
 * stride bytes a row, BGRA.  0 if made.
 */
int	pvd_surface(uint32_t sid, void *mem, uint64_t size, uint64_t offset,
	    uint32_t stride, uint32_t width, uint32_t height);
/* Shows sid's buffer (pvd_surface's) */
void	pvd_show(uint32_t sid);
/* How many frames were shown */
uint64_t pvd_shown(void);

#ifdef __cplusplus
}
#endif

#endif
