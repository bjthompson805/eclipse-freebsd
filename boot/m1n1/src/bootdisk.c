/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * FreeBSD installs on the internal SSD, for the boot menu: the GPT's
 * freebsd-zfs and freebsd-ufs partitions, and each ZFS pool's name from its
 * vdev label. Read once, while m1n1 has the NVMe controller up to prime it
 * for U-Boot (payload.c).
 *
 * The SSD's first namespace holds the GPT; Apple's NVMe uses 4 KiB blocks,
 * which is also all nvme_read() reads.
 */

#include "bootdisk.h"
#include "malloc.h"
#include "nvme.h"
#include "string.h"
#include "utils.h"

#define NVME_NSID  1
#define BLOCK_SIZE SZ_4K

/* GUIDs as GPT stores them (the first three fields little-endian) */
static const u8 guid_freebsd_zfs[16] = {0xba, 0x7c, 0x6e, 0x51, 0xcf, 0x6e, 0xd6, 0x11,
                                        0x8f, 0xf8, 0x00, 0x02, 0x2d, 0x09, 0x71, 0x2b};
static const u8 guid_freebsd_ufs[16] = {0xb6, 0x7c, 0x6e, 0x51, 0xcf, 0x6e, 0xd6, 0x11,
                                        0x8f, 0xf8, 0x00, 0x02, 0x2d, 0x09, 0x71, 0x2b};

/* FreeBSD's GPT attribute for "boot this one" (sys/disk/gpt.h), set by gpart. */
#define GPT_ATTR_BOOTME (1ULL << 59)

static const u8 guid_basic_data[16] = {0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44,
                                       0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7};

static struct bootdisk_root roots[BOOTDISK_MAX];
static int nroots = -1;
static int fats[BOOTDISK_MAX];
static int nfats;

int bootdisk_fat_count(void)
{
    return nfats;
}

int bootdisk_fat_part(int i)
{
    return (i >= 0 && i < nfats) ? fats[i] : -1;
}

int bootdisk_count(void)
{
    return nroots;
}

const struct bootdisk_root *bootdisk_get(int i)
{
    return (i >= 0 && i < nroots) ? &roots[i] : NULL;
}

static u32 le32(const u8 *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24;
}

static u64 le64(const u8 *p)
{
    return le32(p) | (u64)le32(p + 4) << 32;
}

static u32 be32(const u8 *p)
{
    return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

/*
 * The pool name from a ZFS vdev label's nvlist (XDR-encoded, at 16 KiB into
 * the partition; its first pairs are version, name, state). A destroyed
 * pool (state 2) gets no name.
 */
#define NV_TYPE_UINT64 8
#define NV_TYPE_STRING 9

static void zfs_pool_name(const u8 *nv, size_t len, char *name, size_t size)
{
    const u8 *end = nv + len;
    char found[64] = "";
    u64 state = 0;

    /* nvs header: encoding 1 (XDR); then the nvlist's version and flags */
    if (len < 12 || nv[0] != 1)
        return;
    const u8 *p = nv + 12;

    while (p + 8 <= end) {
        u32 encoded = be32(p);
        if (!encoded || encoded > (u32)(end - p))
            break;
        const u8 *pair = p;
        p += 8; /* encoded and decoded sizes */
        u32 nlen = be32(p);
        if (nlen > encoded)
            break;
        const char *key = (const char *)p + 4;
        p += 4 + ALIGN_UP(nlen, 4);
        if (p + 8 > pair + encoded)
            break;
        u32 type = be32(p), nelem = be32(p + 4);
        p += 8;

        if (nlen == 4 && !memcmp(key, "name", 4) && type == NV_TYPE_STRING && nelem == 1 &&
            p + 4 <= pair + encoded) {
            u32 slen = be32(p);
            if (slen < sizeof(found) && p + 4 + slen <= pair + encoded) {
                memcpy(found, p + 4, slen);
                found[slen] = 0;
            }
        } else if (nlen == 5 && !memcmp(key, "state", 5) && type == NV_TYPE_UINT64 &&
                   p + 8 <= pair + encoded) {
            state = (u64)be32(p) << 32 | be32(p + 4);
        }
        p = pair + encoded;
    }

    if (state != 2 && found[0] && strlen(found) < size)
        strcpy(name, found);
}

int bootdisk_scan(void)
{
    u8 *blk = memalign(BLOCK_SIZE, BLOCK_SIZE);
    u8 *ents = NULL;
    int ret = -1;

    nroots = -1;
    if (!blk)
        return -1;

    if (!nvme_read(NVME_NSID, 1, blk) || memcmp(blk, "EFI PART", 8)) {
        printf("bootdisk: no GPT on the SSD\n");
        goto out;
    }
    u64 ent_lba = le64(blk + 72);
    u32 nent = le32(blk + 80), entsize = le32(blk + 84);
    if (entsize < 128 || entsize > BLOCK_SIZE || nent > 256) {
        printf("bootdisk: unexpected GPT geometry (%u entries of %u bytes)\n", nent, entsize);
        goto out;
    }

    u32 nblocks = ALIGN_UP(nent * entsize, BLOCK_SIZE) / BLOCK_SIZE;
    ents = memalign(BLOCK_SIZE, nblocks * BLOCK_SIZE);
    if (!ents)
        goto out;
    for (u32 i = 0; i < nblocks; i++) {
        if (!nvme_read(NVME_NSID, ent_lba + i, ents + i * BLOCK_SIZE)) {
            printf("bootdisk: GPT entries unreadable\n");
            goto out;
        }
    }

    nroots = 0;
    nfats = 0;
    for (u32 i = 0; i < nent && nroots < BOOTDISK_MAX; i++) {
        const u8 *e = ents + i * entsize;
        bool zfs = !memcmp(e, guid_freebsd_zfs, 16);

        if (!memcmp(e, guid_basic_data, 16) && nfats < BOOTDISK_MAX) {
            fats[nfats++] = i + 1;
            printf("bootdisk: partition %d is FAT (an installer may be on it)\n", i + 1);
        }
        if (!zfs && memcmp(e, guid_freebsd_ufs, 16))
            continue;
        /* UFS2's superblock: 64 KiB in, its magic at offset 1372. */
        if (!zfs && (!nvme_read(NVME_NSID, le64(e + 32) + 65536 / BLOCK_SIZE, blk) ||
                     le32(blk + 1372) != 0x19540119)) {
            printf("bootdisk: partition %d is freebsd-ufs without a UFS2 file system\n", i + 1);
            continue;
        }

        struct bootdisk_root *r = &roots[nroots++];
        memset(r, 0, sizeof(*r));
        r->part = i + 1;
        r->zfs = zfs;
        r->bootme = !!(le64(e + 48) & GPT_ATTR_BOOTME);
        /* The UTF-16LE name, ASCII only. */
        for (int c = 0; c < 36 && c < (int)sizeof(r->label) - 1; c++) {
            u16 ch = e[56 + 2 * c] | e[57 + 2 * c] << 8;
            if (!ch)
                break;
            r->label[c] = (ch >= 0x20 && ch < 0x7f) ? ch : '?';
        }

        /* Vdev label 0: its nvlist starts 16 KiB into the partition. */
        if (zfs && nvme_read(NVME_NSID, le64(e + 32) + SZ_16K / BLOCK_SIZE, blk))
            zfs_pool_name(blk, BLOCK_SIZE, r->pool, sizeof(r->pool));

        printf("bootdisk: partition %d (%s) is freebsd-%s%s%s%s\n", r->part, r->label,
               zfs ? "zfs" : "ufs", r->pool[0] ? ", pool " : "", r->pool,
               r->bootme ? ", bootme" : "");
    }

    /* bootme installs first (the menu's default is the first), else GPT order. */
    for (int i = 1; i < nroots; i++) {
        struct bootdisk_root r = roots[i];
        int j = i;
        for (; j > 0 && r.bootme && !roots[j - 1].bootme; j--)
            roots[j] = roots[j - 1];
        roots[j] = r;
    }
    ret = nroots;

out:
    free(ents);
    free(blk);
    return ret;
}
