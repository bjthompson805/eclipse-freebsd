/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef BOOTMENU_H
#define BOOTMENU_H

/*
 * Eclipse FreeBSD's boot menu, after the payload is prepared and before
 * m1n1 hands over to it. Returns when the prepared next stage should run.
 */
void bootmenu_run(void);

#endif
