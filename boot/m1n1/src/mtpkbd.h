/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */

#ifndef MTPKBD_H
#define MTPKBD_H

#include "types.h"

/* Keys the boot menu understands (HID keyboard usage IDs). */
#define MTPKBD_KEY_1     0x1e
#define MTPKBD_KEY_9     0x26
#define MTPKBD_KEY_ENTER 0x28
#define MTPKBD_KEY_ESC   0x29
#define MTPKBD_KEY_DOWN  0x51
#define MTPKBD_KEY_UP    0x52

/*
 * Start the internal keyboard (the MTP coprocessor) from the device tree
 * the next stage will get. Returns 0 when the keyboard is ready; on failure
 * the MTP may or may not have been touched (see mtpkbd_started()).
 */
int mtpkbd_init(void *dt);
/* The driver's last status or error line ("" if none). */
const char *mtpkbd_last_message(void);
/* True once the MTP firmware has been asked to boot. */
bool mtpkbd_started(void);
/* The next newly pressed key (a HID usage ID), or 0. Services the MTP. */
int mtpkbd_getkey(void);
/*
 * Hand the running MTP to the next stage: record the live session in @dt
 * (U-Boot's "mtp-live-v1" contract) and replay the interfaces' startup
 * packets into the FIFO. @dt must be open with room to grow.
 */
int mtpkbd_handoff(void *dt);

#endif
