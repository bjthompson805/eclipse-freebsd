/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Eclipse FreeBSD's boot menu.
 *
 * It runs once the payload (the device tree, the loader's RAM disk and
 * U-Boot) is prepared, so the internal keyboard comes up at the point of
 * the boot where U-Boot used to start it, after all of m1n1's own
 * hardware set-up. It offers the FreeBSD installs bootdisk.c found on the
 * SSD and the USB proxy. Without a key press the first install boots after
 * BOOTMENU_TIMEOUT seconds, so a keyboard that fails to start still boots.
 *
 * Booting an install means U-Boot's boot command for it: mkimage.sh puts
 * boot-root.cmd in /config/eclipse,bootcmd-template with @PART@ (the GPT
 * index) and @ROOTDEV@ (the loader's root) open, and this fills them in as
 * /config/bootcmd. If the SSD could not be read, /config/bootcmd keeps its
 * built-in default (the reference Mac's partition 3, pool zroot).
 */

#include "bootmenu.h"
#include "bootdisk.h"
#include "kboot.h"
#include "malloc.h"
#include "mtpkbd.h"
#include "string.h"
#include "uartproxy.h"
#include "usb.h"
#include "utils.h"
#include "xnuboot.h"

#include "libfdt/libfdt.h"

#ifndef BOOTMENU_TIMEOUT
#define BOOTMENU_TIMEOUT 5
#endif

enum entry_kind {
    ENTRY_ROOT,
    ENTRY_PROXY,
};

struct entry {
    enum entry_kind kind;
    int root; /* bootdisk index; -1: the built-in boot command */
};

static struct entry entries[BOOTDISK_MAX + 2];
static int nentries;
static int chosen_root = -2; /* -2: nothing to set */

static void add_entry(enum entry_kind kind, int root)
{
    entries[nentries].kind = kind;
    entries[nentries].root = root;
    nentries++;
}

static bool pool_shared(int i)
{
    const struct bootdisk_root *r = bootdisk_get(i);

    for (int j = 0; j < bootdisk_count(); j++) {
        const struct bootdisk_root *o = bootdisk_get(j);
        if (j != i && o->zfs && !strcmp(o->pool, r->pool))
            return true;
    }
    return false;
}

static void build_menu(void)
{
    int n = bootdisk_count();

    printf("\n");
    printf("  Eclipse FreeBSD\n");
    printf("\n");

    nentries = 0;
    if (n < 0) {
        add_entry(ENTRY_ROOT, -1);
        printf("    %d  Boot FreeBSD (pool zroot, partition 3: the SSD could not be read)\n",
               nentries);
    }
    for (int i = 0; i < n; i++) {
        const struct bootdisk_root *r = bootdisk_get(i);

        if (!r->zfs || !r->pool[0])
            continue;
        add_entry(ENTRY_ROOT, i);
        printf("    %d  Boot FreeBSD: pool %s (partition %d%s%s)\n", nentries, r->pool, r->part,
               r->label[0] ? ", " : "", r->label);
    }
    add_entry(ENTRY_PROXY, -1);
    printf("    %d  Start the m1n1 proxy (USB)\n", nentries);
    printf("\n");

    /* What could not be offered, and why. */
    for (int i = 0; i < n; i++) {
        const struct bootdisk_root *r = bootdisk_get(i);

        if (!r->zfs)
            printf("  Partition %d is UFS, which this boot menu cannot boot yet.\n", r->part);
        else if (!r->pool[0])
            printf("  Partition %d has no readable ZFS pool.\n", r->part);
        else if (pool_shared(i))
            printf("  Pool %s is on more than one partition; the loader may pick either.\n",
                   r->pool);
    }
    if (n == 0)
        printf("  No FreeBSD install found on the SSD.\n");
}

/* The default entry: the first install, if there is one. */
static int default_entry(void)
{
    for (int i = 0; i < nentries; i++)
        if (entries[i].kind == ENTRY_ROOT)
            return i;
    return -1;
}

static int wait_choice(bool keyboard)
{
    int def = default_entry();
    u64 start = get_ticks();
    int shown = -1;
    bool counting = def >= 0;

    if (!keyboard && def < 0) {
        printf("  No keyboard and nothing to boot.\n");
        return -1;
    }
    if (keyboard)
        printf("  Press a number. ");
    for (;;) {
        int key = keyboard ? mtpkbd_getkey() : 0;

        if (key >= MTPKBD_KEY_1 && key < MTPKBD_KEY_1 + nentries) {
            printf("\n");
            return key - MTPKBD_KEY_1;
        }
        if (key == MTPKBD_KEY_ENTER && def >= 0) {
            printf("\n");
            return def;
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
                return def;
            }
            if (left != shown) {
                printf("%sBooting %d in %d s ", shown < 0 ? "" : "\r  Press a number. ",
                       def + 1, left);
                shown = left;
            }
        }
        udelay(1000);
    }
}

/* /config/bootcmd for bootdisk root @i, from the template. */
static int set_bootcmd(void *dt, int i)
{
    const struct bootdisk_root *r = bootdisk_get(i);
    int node = fdt_path_offset(dt, "/config");
    int len;
    const char *tmpl = node < 0 ? NULL : fdt_getprop(dt, node, "eclipse,bootcmd-template", &len);

    if (!r || !tmpl || len <= 0) {
        printf("  No boot command template in the device tree.\n");
        return -1;
    }

    char part[16], rootdev[80];
    snprintf(part, sizeof(part), "%d", r->part);
    snprintf(rootdev, sizeof(rootdev), "zfs:%s:", r->pool);

    size_t size = len + 64;
    char *cmd = malloc(size), *o = cmd;
    if (!cmd)
        return -1;
    for (const char *p = tmpl; *p;) {
        const char *sub = NULL;
        size_t skip = 0;
        if (!strncmp(p, "@PART@", 6)) {
            sub = part;
            skip = 6;
        } else if (!strncmp(p, "@ROOTDEV@", 9)) {
            sub = rootdev;
            skip = 9;
        }
        size_t need = sub ? strlen(sub) : 1;
        if ((size_t)(o - cmd) + need + 1 > size) {
            free(cmd);
            return -1;
        }
        if (sub) {
            memcpy(o, sub, need);
            o += need;
            p += skip;
        } else {
            *o++ = *p++;
        }
    }
    *o = 0;

    /* The template moves when the blob changes: it was copied out first. */
    node = fdt_path_offset(dt, "/config");
    int ret = node < 0 ? -1 : fdt_setprop_string(dt, node, "bootcmd", cmd);
    free(cmd);
    if (ret)
        printf("  Could not set U-Boot's boot command.\n");
    else
        printf("  Booting partition %d, rootdev=%s\n", r->part, rootdev);
    return ret ? -1 : 0;
}

static int prepare_dt(void *dt)
{
    int ret = 0;

    if (chosen_root >= 0 && set_bootcmd(dt, chosen_root) < 0)
        ret = -1;
    if (mtpkbd_started() && mtpkbd_handoff(dt) < 0) {
        printf("  The keyboard handoff failed; FreeBSD may have no keyboard.\n");
        ret = -1;
    }
    return ret;
}

void bootmenu_run(void)
{
    void *dt = (void *)next_stage.args[0];
    bool keyboard = false;

    if (dt && mtpkbd_init(dt) == 0)
        keyboard = true;

    build_menu();
    if (!keyboard) {
        if (mtpkbd_started())
            printf("  The internal keyboard did not start; FreeBSD may have no keyboard.\n");
        else
            printf("  The internal keyboard was not started.\n");
        printf("  Keyboard: %s\n", mtpkbd_last_message()[0] ? mtpkbd_last_message() : "?");
    }

    for (;;) {
        int choice = wait_choice(keyboard);

        if (choice < 0) {
            /* Nothing bootable and no keyboard: the proxy is all there is. */
            choice = nentries - 1;
        }
        if (entries[choice].kind == ENTRY_ROOT) {
            chosen_root = entries[choice].root;
            break;
        }

        printf("  Starting the proxy; connect a host over USB.\n");
        usb_init();
        usb_iodev_init();
        uartproxy_run(NULL);
        printf("  Proxy exited.\n");
        if (default_entry() < 0)
            continue;
        chosen_root = entries[default_entry()].root;
        break;
    }

    kboot_dt_edit(prepare_dt);
}
