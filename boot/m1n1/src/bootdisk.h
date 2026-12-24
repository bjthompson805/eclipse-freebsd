/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifndef BOOTDISK_H
#define BOOTDISK_H

#include "types.h"

#define BOOTDISK_MAX 8

/* A FreeBSD install the boot menu can offer: a freebsd-zfs or -ufs partition. */
struct bootdisk_root {
    int part;      /* GPT index, as gpart and U-Boot number it (1-based) */
    bool zfs;      /* freebsd-zfs, else freebsd-ufs */
    char pool[64]; /* ZFS: the pool's name, from its label ("" if unreadable) */
    char label[40]; /* the GPT partition label, ASCII */
    bool bootme;   /* the GPT "bootme" attribute (gpart set -a bootme) */
};

/*
 * Read the internal SSD's GPT (and each ZFS partition's label). Needs the
 * NVMe controller up (nvme_init()). Returns the number of installs found,
 * or -1 if the disk could not be read. Installs with the bootme attribute
 * come first, then the rest; each group in partition order.
 */
int bootdisk_scan(void);
/* -1: not scanned or unreadable; else the count bootdisk_scan() found. */
int bootdisk_count(void);
const struct bootdisk_root *bootdisk_get(int i);
/* The FAT ("Microsoft basic data") partitions, where an installer may be. */
int bootdisk_fat_count(void);
int bootdisk_fat_part(int i);

#endif
