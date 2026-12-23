/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Eclipse FreeBSD's boot menu.
 *
 * It runs once the payload (the device tree, the loader's RAM disk and
 * U-Boot) is prepared, so the internal keyboard comes up at the point of
 * the boot where U-Boot used to start it, after all of m1n1's own
 * hardware set-up. Without a key press the first entry boots after
 * BOOTMENU_TIMEOUT seconds, so a keyboard that fails to start still boots.
 */

#include "bootmenu.h"
#include "kboot.h"
#include "mtpkbd.h"
#include "uartproxy.h"
#include "usb.h"
#include "utils.h"
#include "xnuboot.h"

#ifndef BOOTMENU_TIMEOUT
#define BOOTMENU_TIMEOUT 5
#endif

enum choice {
    CHOICE_FREEBSD = 1,
    CHOICE_PROXY,
    CHOICE_COUNT = CHOICE_PROXY,
};

static void show_menu(void)
{
    printf("\n");
    printf("  Eclipse FreeBSD\n");
    printf("\n");
    printf("    1  Boot FreeBSD\n");
    printf("    2  Start the m1n1 proxy (USB)\n");
    printf("\n");
}

static enum choice wait_choice(bool keyboard)
{
    u64 start = get_ticks();
    int shown = -1;
    bool counting = true;

    if (keyboard)
        printf("  Press a number. ");
    for (;;) {
        int key = keyboard ? mtpkbd_getkey() : 0;

        if (key >= MTPKBD_KEY_1 && key < MTPKBD_KEY_1 + CHOICE_COUNT) {
            printf("\n");
            return key - MTPKBD_KEY_1 + 1;
        }
        if (key == MTPKBD_KEY_ENTER) {
            printf("\n");
            return CHOICE_FREEBSD;
        }
        if (key && counting) {
            /* Any other key stops the countdown: overwrite its line. */
            counting = false;
            printf("\r  Waiting for a choice; press a number.");
        }

        if (counting) {
            int left = BOOTMENU_TIMEOUT - (int)(ticks_to_msecs(get_ticks() - start) / 1000);
            if (left <= 0) {
                printf("\n");
                return CHOICE_FREEBSD;
            }
            if (left != shown) {
                printf("%sBooting 1 in %d s ", shown < 0 ? "" : "\r  Press a number. ", left);
                shown = left;
            }
        }
        udelay(1000);
    }
}

static int handoff(void *dt)
{
    return mtpkbd_handoff(dt);
}

void bootmenu_run(void)
{
    void *dt = (void *)next_stage.args[0];
    bool keyboard = false;

    if (dt && mtpkbd_init(dt) == 0)
        keyboard = true;

    show_menu();
    if (!keyboard) {
        if (mtpkbd_started())
            printf("  The internal keyboard did not start; FreeBSD may have no keyboard.\n");
        else
            printf("  The internal keyboard was not started.\n");
        printf("  Keyboard: %s\n", mtpkbd_last_message()[0] ? mtpkbd_last_message() : "?");
    }

    switch (wait_choice(keyboard)) {
        case CHOICE_PROXY:
            printf("  Starting the proxy; connect a host over USB.\n");
            usb_init();
            usb_iodev_init();
            uartproxy_run(NULL);
            printf("  Proxy exited; continuing the boot.\n");
            break;
        case CHOICE_FREEBSD:
        default:
            break;
    }

    if (mtpkbd_started() && kboot_dt_edit(handoff) < 0)
        printf("  The keyboard handoff failed; FreeBSD may have no keyboard.\n");
}
