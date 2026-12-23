/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * The M5's internal keyboard, for m1n1's boot menu.
 *
 * The keyboard sits behind the MTP, an RTKit coprocessor that talks HID
 * over a DockChannel FIFO pair. Its firmware cannot be restarted once it
 * has been quiesced, so whoever starts it first hands it on running. This
 * is U-Boot's M5 keyboard path (boot/u-boot: drivers/input/apple_mtp_kbd.c,
 * arch/arm/mach-apple/rtkit_helper.c and rtkit.c, drivers/iommu/apple_dart.c;
 * Copyright The Asahi Linux Contributors and Mark Kettenis, GPL-2.0+ OR MIT)
 * moved into m1n1, step for step:
 *
 *  - the MTP DART goes to bypass, so the firmware takes buffers by physical
 *    address;
 *  - RTKit boots with INIT, every advertised endpoint started, then AP power
 *    ON; its buffers are carved from the MTP's own SRAM (OSLog at the top,
 *    the rest downward from 64K below it), since a DRAM reservation keeps
 *    the display coprocessor from booting under FreeBSD;
 *  - the interfaces announce themselves on the comm interface; the startup
 *    packets are kept, and once the announcements stop the keyboard
 *    interface is enabled;
 *  - at handoff the session is described in the next stage's device tree
 *    ("apple,rtkit-handoff" = "mtp-live-v1", the buffer inventory, the DART
 *    stream left in bypass) and the startup packets are replayed into the
 *    FIFO, so U-Boot, and FreeBSD after it, adopt the running firmware.
 *
 * DockChannel HID framing and the interface enable command come from Linux's
 * drivers/hid/dockchannel-hid/dockchannel-hid.c (Copyright The Asahi Linux
 * Contributors, GPL-2.0 OR MIT), used here under its MIT license.
 */

#include "mtpkbd.h"
#include "adt.h"
#include "malloc.h"
#include "string.h"
#include "utils.h"

#include "libfdt/libfdt.h"

/* The last message is also kept for the boot menu to show. */
static char last_msg[192];
#define mtp_printf(...)                                                                            \
    do {                                                                                           \
        snprintf(last_msg, sizeof(last_msg), __VA_ARGS__);                                         \
        printf("mtpkbd: %s", last_msg);                                                            \
    } while (0)

const char *mtpkbd_last_message(void)
{
    return last_msg;
}

#define SZ_64K (1 << 16)

/* ASC */
#define ASC_CPU_CTRL     0x44
#define ASC_CPU_CTRL_RUN BIT(4)

/* ASC mailbox (apple,asc-mailbox-v4) */
#define MBOX_A2I_STAT  0x110
#define MBOX_I2A_STAT  0x114
#define MBOX_STAT_FULL BIT(16)
#define MBOX_STAT_EMPTY BIT(17)
#define MBOX_A2I_MSG0  0x800
#define MBOX_A2I_MSG1  0x808
#define MBOX_I2A_MSG0  0x830
#define MBOX_I2A_MSG1  0x838

/* DART (t8110) */
#define DART_T8110_PARAMS2          0x0004
#define DART_PARAMS2_BYPASS_SUPPORT BIT(0)
#define DART_T8110_PARAMS4          0x000c
#define DART_T8110_PARAMS4_NSID     0x1ff
#define DART_T8110_TLB_CMD          0x0080
#define DART_T8110_TLB_CMD_BUSY     BIT(31)
#define DART_T8110_TLB_CMD_FLUSH_SID (1 << 8)
#define DART_T8110_PROTECT          0x0200
#define DART_T8110_PROTECT_TTBR_TCR BIT(0)
#define DART_T8110_TCR(sid)         (0x1000 + 4 * (sid))
#define DART_T8110_TCR_BYPASS       (BIT(2) | BIT(1)) /* DAPF and DART */
#define DART_T8110_TTBR(sid)        (0x1400 + 4 * (sid))

/* RTKit */
#define EP_MGMT     0
#define EP_CRASHLOG 1
#define EP_SYSLOG   2
#define EP_DEBUG    3
#define EP_IOREPORT 4
#define EP_OSLOG    8
#define EP_TRACEKIT 10

#define MGMT_TYPE          GENMASK(59, 52)
#define MGMT_PWR_STATE     GENMASK(15, 0)
#define MGMT_HELLO         1
#define MGMT_HELLO_REPLY   2
#define MGMT_HELLO_MINVER  GENMASK(15, 0)
#define MGMT_HELLO_MAXVER  GENMASK(31, 16)
#define MGMT_STARTEP       5
#define MGMT_STARTEP_EP    GENMASK(39, 32)
#define MGMT_STARTEP_FLAG  BIT(1)
#define MGMT_SET_IOP_PWR   6
#define MGMT_IOP_PWR_ACK   7
#define MGMT_EPMAP         8
#define MGMT_EPMAP_LAST    BIT(51)
#define MGMT_EPMAP_BASE    GENMASK(34, 32)
#define MGMT_EPMAP_BITMAP  GENMASK(31, 0)
#define MGMT_EPMAP_MORE    BIT(0)
#define MGMT_SET_AP_PWR    11

#define PWR_SLEEP    0x01
#define PWR_QUIESCED 0x10
#define PWR_ON       0x20
#define PWR_INIT     0x220

#define BUF_REQUEST      1
#define BUF_REQUEST_SIZE GENMASK(51, 44)
#define BUF_REQUEST_IOVA GENMASK(43, 0)
#define OSLOG_TYPE       GENMASK(63, 56)
#define OSLOG_SIZE       GENMASK(55, 36)
#define OSLOG_IOVA       GENMASK(35, 0)

#define RTKIT_MIN_VERSION 11
#define RTKIT_MAX_VERSION 12

/* DockChannel FIFO registers, relative to each FIFO's data/config region */
#define DATA_TX32     0x10
#define DATA_TX_FREE  0x14
#define DATA_RX8      0x1c
#define DATA_RX_COUNT 0x2c
#define CONFIG_RX_THRESH 0x4
#define IRQ_MASK      0x0
#define IRQ_FLAG      0x4

/* DockChannel HID */
#define DCHID_CHANNEL_CMD    0x11
#define DCHID_CHANNEL_REPORT 0x12
#define DCHID_IFACE_COMM     0
#define DCHID_MAX_PKT        (0xffff + 4)
#define DCHID_FLAGS_FEATURE_SET (2 << 6)
#define DCHID_EVENT_INIT     0xf0
#define DCHID_EVENT_READY    0xf1
#define DCHID_CMD_ENABLE_IFACE 0xb4

/* Wait this long after the last announcement before enabling the keyboard. */
#define MTP_ENUM_QUIET_MS   50
/* How long the MTP gets to announce a ready keyboard. */
#define MTP_STARTUP_WAIT_MS 1000

struct dchid_hdr {
    u8 hdr_len;
    u8 channel;
    u16 length;
    u8 seq;
    u8 iface;
    u16 pad;
} PACKED;

struct dchid_subhdr {
    u8 flags;
    u8 unk;
    u16 length;
    u32 retcode;
} PACKED;

struct dchid_init_hdr {
    u8 type;
    u8 unk1;
    u8 unk2;
    u8 iface;
    char name[16];
    u8 more_packets;
    u8 unkpad;
} PACKED;

struct kbd_report {
    u8 reportid;
    u8 modifiers;
    u8 reserved;
    u8 keycode[6];
    u8 fn;
} PACKED;

struct rtk_buf {
    u64 dva;
    u64 size;
    bool mapped; /* the firmware chose the address */
};

static struct {
    bool started;
    bool ready;
    bool rtk_dead;

    /* registers */
    u64 asc, mbox, dart, sram, sram_size;
    u64 local_cfg, local, rmt;
    u64 irq_base;
    u32 rx_irq_mask, fifo_size;
    u32 dart_sid;

    /* RTKit */
    int iop_pwr, ap_pwr;
    struct rtk_buf crashlog, syslog, ioreport, oslog;
    u64 sram_next;

    /* HID */
    u8 *pkt;
    u8 *init_data;
    u32 init_size;
    int kbd_iface;
    u8 tx_seq;
    bool enable_pending;
    u64 last_rx;
    struct kbd_report old;
    u8 keys[16];
    int nkeys;
} mtp;

static u64 msecs(void)
{
    return ticks_to_msecs(get_ticks());
}

/*
 * reg-name lookup with translation through the parents' ranges (the MTP's
 * DockChannel maps its FIFOs into /soc with a 1-cell child address).
 */
static int fdt_reg_named(void *dt, int node, const char *name, u64 *addr, u64 *size)
{
    int idx = 0;

    if (name) {
        idx = fdt_stringlist_search(dt, node, "reg-names", name);
        if (idx < 0)
            return -1;
    }

    int parent = fdt_parent_offset(dt, node);
    if (parent < 0)
        return -1;
    int ac = fdt_address_cells(dt, parent), sc = fdt_size_cells(dt, parent);
    int len;
    const fdt32_t *reg = fdt_getprop(dt, node, "reg", &len);
    if (ac < 1 || ac > 2 || sc < 0 || sc > 2 || !reg ||
        (idx + 1) * (ac + sc) * (int)sizeof(*reg) > len)
        return -1;
    reg += idx * (ac + sc);

    u64 a = 0, s = 0;
    for (int i = 0; i < ac; i++)
        a = (a << 32) | fdt32_ld(reg++);
    for (int i = 0; i < sc; i++)
        s = (s << 32) | fdt32_ld(reg++);

    /* Walk up: each bus with a non-empty ranges moves the address. */
    for (int bus = parent; bus > 0; bus = fdt_parent_offset(dt, bus)) {
        const fdt32_t *r = fdt_getprop(dt, bus, "ranges", &len);
        if (!r || len <= 0)
            continue;
        int gp = fdt_parent_offset(dt, bus);
        if (gp < 0)
            return -1;
        int cac = fdt_address_cells(dt, bus), csc = fdt_size_cells(dt, bus);
        int pac = fdt_address_cells(dt, gp);
        int stride = cac + pac + csc;
        bool found = false;

        if (cac < 1 || cac > 2 || pac < 1 || pac > 2 || csc < 1 || csc > 2)
            return -1;
        for (int e = 0; (e + 1) * stride * (int)sizeof(*r) <= len; e++) {
            const fdt32_t *p = r + e * stride;
            u64 child = 0, paddr = 0, rsize = 0;
            for (int i = 0; i < cac; i++)
                child = (child << 32) | fdt32_ld(p++);
            for (int i = 0; i < pac; i++)
                paddr = (paddr << 32) | fdt32_ld(p++);
            for (int i = 0; i < csc; i++)
                rsize = (rsize << 32) | fdt32_ld(p++);
            if (a >= child && a - child < rsize) {
                a = paddr + (a - child);
                found = true;
                break;
            }
        }
        if (!found)
            return -1;
    }

    *addr = a;
    if (size)
        *size = s;
    return 0;
}

static int fdt_phandle_node(void *dt, int node, const char *prop, int index, u32 *arg)
{
    int len;
    const fdt32_t *p = fdt_getprop(dt, node, prop, &len);
    int cells = arg ? 2 : 1;

    if (!p || len < (index + 1) * cells * (int)sizeof(*p))
        return -1;
    p += index * cells;
    if (arg)
        *arg = fdt32_ld(p + 1);
    return fdt_node_offset_by_phandle(dt, fdt32_ld(p));
}

/* --- mailbox and RTKit --- */

static void mbox_send(u32 ep, u64 msg)
{
    write64(mtp.mbox + MBOX_A2I_MSG0, msg);
    write64(mtp.mbox + MBOX_A2I_MSG1, ep);
    u64 timeout = timeout_calculate(100000);
    while (read32(mtp.mbox + MBOX_A2I_STAT) & MBOX_STAT_FULL) {
        if (timeout_expired(timeout)) {
            mtp_printf("mailbox stuck full\n");
            mtp.rtk_dead = true;
            return;
        }
        udelay(1);
    }
}

static bool mbox_recv(u32 *ep, u64 *msg, u32 usec)
{
    u64 timeout = timeout_calculate(usec);

    for (;;) {
        if (!(read32(mtp.mbox + MBOX_I2A_STAT) & MBOX_STAT_EMPTY)) {
            *msg = read64(mtp.mbox + MBOX_I2A_MSG0);
            *ep = read64(mtp.mbox + MBOX_I2A_MSG1);
            return true;
        }
        if (!usec || timeout_expired(timeout))
            return false;
        udelay(1);
    }
}

/* Zero a buffer in SRAM: device memory, so word stores only. */
static void sram_zero(u64 addr, u64 size)
{
    for (u64 off = 0; off < size; off += 4)
        write32(addr + off, 0);
}

static int rtk_buf_setup(int ep, struct rtk_buf *buf)
{
    if (buf->mapped) {
        /* Firmware-owned mappings must lie inside the helper SRAM. */
        if (buf->dva < mtp.sram || buf->size > mtp.sram_size ||
            buf->dva - mtp.sram > mtp.sram_size - buf->size)
            return -1;
        return 0;
    }

    if (ep == EP_OSLOG) {
        /* The top of SRAM, as U-Boot (and older MTP firmware) does. */
        if (!buf->size || buf->size > mtp.sram_size)
            return -1;
        buf->dva = ALIGN_DOWN(mtp.sram + mtp.sram_size - buf->size, SZ_16K);
        return 0;
    }

    /* The rest from 64K below the top, downward, in the upper half. */
    if (!mtp.sram_next)
        mtp.sram_next = mtp.sram + mtp.sram_size - SZ_64K;
    u64 addr = mtp.sram_next - ALIGN_UP(buf->size, SZ_16K);
    if (addr < mtp.sram + mtp.sram_size / 2)
        return -1;
    mtp.sram_next = addr;
    buf->dva = addr;
    sram_zero(addr, ALIGN_UP(buf->size, SZ_16K));
    return 0;
}

static int rtk_handle_buf_req(u32 ep, u64 msg)
{
    struct rtk_buf *buf, req;

    switch (ep) {
        case EP_CRASHLOG:
            buf = &mtp.crashlog;
            break;
        case EP_SYSLOG:
            buf = &mtp.syslog;
            break;
        case EP_IOREPORT:
            buf = &mtp.ioreport;
            break;
        case EP_OSLOG:
            buf = &mtp.oslog;
            break;
        default:
            return -1;
    }

    if (ep == EP_OSLOG) {
        req.size = FIELD_GET(OSLOG_SIZE, msg);
        req.dva = FIELD_GET(OSLOG_IOVA, msg) << 12;
    } else {
        req.size = FIELD_GET(BUF_REQUEST_SIZE, msg) << 12;
        req.dva = FIELD_GET(BUF_REQUEST_IOVA, msg);
    }
    req.mapped = !!req.dva;
    if (!req.size)
        return -1;

    if (buf->size) {
        /* A repeated request gets the same buffer. */
        if (req.size != buf->size || (req.dva != buf->dva && (req.dva || buf->mapped)))
            return -1;
    } else {
        if (rtk_buf_setup(ep, &req) < 0) {
            mtp_printf("no buffer for endpoint %d (size 0x%lx)\n", ep, req.size);
            return -1;
        }
        *buf = req;
    }

    if (buf->mapped)
        return 0;

    if (ep == EP_OSLOG)
        msg = FIELD_PREP(OSLOG_TYPE, BUF_REQUEST) | FIELD_PREP(OSLOG_SIZE, buf->size) |
              FIELD_PREP(OSLOG_IOVA, buf->dva >> 12);
    else
        msg = FIELD_PREP(MGMT_TYPE, BUF_REQUEST) | FIELD_PREP(BUF_REQUEST_SIZE, buf->size >> 12) |
              FIELD_PREP(BUF_REQUEST_IOVA, buf->dva);
    mbox_send(ep, msg);
    return 0;
}

/* One message, as U-Boot's apple_rtkit_poll(). 1: handled, 0: none, <0: error. */
static int rtk_poll(u32 usec)
{
    u32 ep;
    u64 msg;

    if (mtp.rtk_dead || !mbox_recv(&ep, &msg, usec))
        return 0;

    u32 type = FIELD_GET(MGMT_TYPE, msg);

    switch (ep) {
        case EP_CRASHLOG:
            if (type == BUF_REQUEST) {
                /* A second crashlog request means the firmware crashed. */
                if (mtp.crashlog.size) {
                    mtp_printf("MTP firmware crashed\n");
                    mtp.rtk_dead = true;
                    return -1;
                }
                return rtk_handle_buf_req(ep, msg) < 0 ? -1 : 1;
            }
            return 1;
        case EP_SYSLOG:
            if (type == BUF_REQUEST)
                return rtk_handle_buf_req(ep, msg) < 0 ? -1 : 1;
            if (type == 5) /* a log line: ack it */
                mbox_send(ep, msg);
            return 1;
        case EP_IOREPORT:
            if (type == BUF_REQUEST)
                return rtk_handle_buf_req(ep, msg) < 0 ? -1 : 1;
            if (type == 0x8 || type == 0xc) /* must be acked for startup */
                mbox_send(ep, msg);
            return 1;
        case EP_OSLOG:
            if (FIELD_GET(OSLOG_TYPE, msg) == BUF_REQUEST)
                return rtk_handle_buf_req(ep, msg) < 0 ? -1 : 1;
            return 1;
        case EP_MGMT:
            if (type == MGMT_IOP_PWR_ACK)
                mtp.iop_pwr = FIELD_GET(MGMT_PWR_STATE, msg);
            else if (type == MGMT_SET_AP_PWR)
                mtp.ap_pwr = FIELD_GET(MGMT_PWR_STATE, msg);
            return 1;
        default:
            /* debug, tracekit and application endpoints: nothing to do */
            return 1;
    }
}

static int rtk_wait_pwr(int *state, int want)
{
    u64 timeout = timeout_calculate(USEC_PER_SEC);

    while (*state != want) {
        if (rtk_poll(1000) < 0 || mtp.rtk_dead)
            return -1;
        if (timeout_expired(timeout))
            return -1;
    }
    return 0;
}

static int rtk_boot(void)
{
    u32 ep;
    u64 msg;

    set32(mtp.asc + ASC_CPU_CTRL, ASC_CPU_CTRL_RUN);
    mtp.started = true;

    /* INIT, not ON: ON alone may skip starting the application protocol. */
    mbox_send(EP_MGMT, FIELD_PREP(MGMT_TYPE, MGMT_SET_IOP_PWR) | FIELD_PREP(MGMT_PWR_STATE, PWR_INIT));

    if (!mbox_recv(&ep, &msg, USEC_PER_SEC) || ep != EP_MGMT ||
        FIELD_GET(MGMT_TYPE, msg) != MGMT_HELLO) {
        mtp_printf("no RTKit HELLO\n");
        return -1;
    }
    u32 minver = FIELD_GET(MGMT_HELLO_MINVER, msg), maxver = FIELD_GET(MGMT_HELLO_MAXVER, msg);
    u32 want = min(RTKIT_MAX_VERSION, maxver);
    if (minver > RTKIT_MAX_VERSION || maxver < RTKIT_MIN_VERSION) {
        mtp_printf("unsupported RTKit versions %d-%d\n", minver, maxver);
        return -1;
    }
    mbox_send(EP_MGMT, FIELD_PREP(MGMT_TYPE, MGMT_HELLO_REPLY) | FIELD_PREP(MGMT_HELLO_MINVER, want) |
                           FIELD_PREP(MGMT_HELLO_MAXVER, want));

    u8 eps[256];
    int neps = 0;
    for (;;) {
        if (!mbox_recv(&ep, &msg, USEC_PER_SEC) || ep != EP_MGMT ||
            FIELD_GET(MGMT_TYPE, msg) != MGMT_EPMAP) {
            mtp_printf("no RTKit endpoint map\n");
            return -1;
        }
        u32 bitmap = FIELD_GET(MGMT_EPMAP_BITMAP, msg);
        u32 base = FIELD_GET(MGMT_EPMAP_BASE, msg);
        for (int i = 0; i < 32; i++)
            if (bitmap & BIT(i))
                eps[neps++] = base * 32 + i;

        bool last = msg & MGMT_EPMAP_LAST;
        mbox_send(EP_MGMT, FIELD_PREP(MGMT_TYPE, MGMT_EPMAP) | FIELD_PREP(MGMT_EPMAP_BASE, base) |
                               (last ? MGMT_EPMAP_LAST : MGMT_EPMAP_MORE));
        if (last)
            break;
    }

    /* Every advertised endpoint, as Linux does: MTP waits for them. */
    for (int i = 0; i < neps; i++) {
        if (eps[i] == EP_MGMT)
            continue;
        mbox_send(EP_MGMT, FIELD_PREP(MGMT_TYPE, MGMT_STARTEP) |
                               FIELD_PREP(MGMT_STARTEP_EP, eps[i]) | MGMT_STARTEP_FLAG);
    }

    mtp.iop_pwr = PWR_SLEEP;
    mtp.ap_pwr = PWR_QUIESCED;
    if (rtk_wait_pwr(&mtp.iop_pwr, PWR_ON) < 0) {
        mtp_printf("IOP did not reach ON (state 0x%x)\n", mtp.iop_pwr);
        return -1;
    }

    mbox_send(EP_MGMT, FIELD_PREP(MGMT_TYPE, MGMT_SET_AP_PWR) | FIELD_PREP(MGMT_PWR_STATE, PWR_ON));
    if (rtk_wait_pwr(&mtp.ap_pwr, PWR_ON) < 0) {
        mtp_printf("no AP power ack (state 0x%x)\n", mtp.ap_pwr);
        return -1;
    }

    return mtp.rtk_dead ? -1 : 0;
}

/* --- DART --- */

static int dart_bypass(void)
{
    if (read32(mtp.dart + DART_T8110_PROTECT) & DART_T8110_PROTECT_TTBR_TCR) {
        mtp_printf("MTP DART is locked\n");
        return -1;
    }
    if (!(read32(mtp.dart + DART_T8110_PARAMS2) & DART_PARAMS2_BYPASS_SUPPORT)) {
        mtp_printf("MTP DART cannot bypass\n");
        return -1;
    }

    u32 nsid = read32(mtp.dart + DART_T8110_PARAMS4) & DART_T8110_PARAMS4_NSID;
    if (mtp.dart_sid >= nsid)
        return -1;

    for (u32 sid = 0; sid < nsid; sid++)
        write32(mtp.dart + DART_T8110_TCR(sid), 0);
    for (u32 sid = 0; sid < nsid; sid++)
        write32(mtp.dart + DART_T8110_TTBR(sid), 0);
    dma_wmb();
    for (u32 sid = 0; sid < nsid; sid++) {
        write32(mtp.dart + DART_T8110_TLB_CMD, DART_T8110_TLB_CMD_FLUSH_SID | sid);
        u64 timeout = timeout_calculate(10000);
        while (read32(mtp.dart + DART_T8110_TLB_CMD) & DART_T8110_TLB_CMD_BUSY)
            if (timeout_expired(timeout))
                return -1;
    }
    for (u32 sid = 0; sid < nsid; sid++)
        write32(mtp.dart + DART_T8110_TCR(sid), DART_T8110_TCR_BYPASS);

    return 0;
}

/* --- DockChannel HID --- */

static int dc_read(void *buf, size_t size)
{
    u8 *p = buf;

    while (size--) {
        u64 timeout = timeout_calculate(100000);
        while (!read32(mtp.local + DATA_RX_COUNT))
            if (timeout_expired(timeout))
                return -1;
        u8 b = read32(mtp.local + DATA_RX8) >> 8;
        if (p)
            *p++ = b;
    }
    return 0;
}

static int dc_write(const void *buf, size_t size)
{
    const u8 *p = buf;

    /* 32-bit writes only: byte writes to DATA_TX8 abort on T8140. */
    if (size & 3)
        return -1;
    while (size) {
        u64 timeout = timeout_calculate(100000);
        while (read32(mtp.local + DATA_TX_FREE) < 4)
            if (timeout_expired(timeout))
                return -1;
        u32 v;
        memcpy(&v, p, 4);
        write32(mtp.local + DATA_TX32, v);
        p += 4;
        size -= 4;
    }
    return 0;
}

static u32 dchid_sum(const void *buf, size_t size)
{
    const u8 *p = buf;
    u32 sum = 0;

    for (; size >= 4; size -= 4, p += 4) {
        u32 v;
        memcpy(&v, p, 4);
        sum += v;
    }
    return sum;
}

static int dchid_enable_keyboard(void)
{
    struct {
        struct dchid_hdr hdr;
        struct dchid_subhdr sub;
        u8 data[4];
    } PACKED pkt;
    u8 msg[2] = {DCHID_CMD_ENABLE_IFACE, mtp.kbd_iface};

    memset(&pkt, 0, sizeof(pkt));
    pkt.hdr.hdr_len = sizeof(pkt.hdr);
    pkt.hdr.channel = DCHID_CHANNEL_CMD;
    pkt.hdr.length = sizeof(pkt.sub) + sizeof(pkt.data);
    pkt.hdr.seq = mtp.tx_seq++;
    pkt.hdr.iface = DCHID_IFACE_COMM;
    pkt.sub.flags = DCHID_FLAGS_FEATURE_SET;
    pkt.sub.length = sizeof(msg);
    memcpy(pkt.data, msg, sizeof(msg));

    u32 checksum = 0xffffffff - dchid_sum(&pkt, sizeof(pkt));
    if (dc_write(&pkt, sizeof(pkt)) < 0 || dc_write(&checksum, sizeof(checksum)) < 0)
        return -1;
    return 0;
}

static void kbd_report(const u8 *data, size_t len)
{
    struct kbd_report rep;

    if (len < sizeof(rep))
        return;
    memcpy(&rep, data, sizeof(rep));
    if (rep.reportid != 1)
        return;

    /* Newly pressed keys: in this report, not in the last one. */
    for (int i = 0; i < 6; i++) {
        u8 k = rep.keycode[i];
        bool held = false;
        if (k < 4)
            continue;
        for (int j = 0; j < 6; j++)
            if (mtp.old.keycode[j] == k)
                held = true;
        if (!held && mtp.nkeys < (int)sizeof(mtp.keys))
            mtp.keys[mtp.nkeys++] = k;
    }
    mtp.old = rep;
}

static void dchid_event(const u8 *p, size_t len)
{
    const struct dchid_init_hdr *init = (const void *)p;

    if (!len)
        return;
    switch (p[0]) {
        case DCHID_EVENT_INIT:
            if (len < sizeof(*init) || strncmp(init->name, "keyboard", sizeof(init->name)))
                return;
            mtp.kbd_iface = init->iface;
            if (!init->more_packets)
                mtp.enable_pending = true; /* sent once the MTP goes quiet */
            break;
        case DCHID_EVENT_READY:
            if (len >= 2 && p[1] == mtp.kbd_iface && !mtp.ready) {
                mtp.ready = true;
                mtp_printf("keyboard ready\n");
            }
            break;
    }
}

/* Read one packet from the FIFO, if a header is there. <0: FIFO error. */
static int dchid_poll(void)
{
    struct dchid_hdr hdr;

    if (read32(mtp.local + DATA_RX_COUNT) < sizeof(hdr)) {
        if (mtp.enable_pending && msecs() - mtp.last_rx >= MTP_ENUM_QUIET_MS) {
            mtp.enable_pending = false;
            if (dchid_enable_keyboard() < 0)
                mtp_printf("failed to enable keyboard interface %d\n", mtp.kbd_iface);
        }
        return 0;
    }
    mtp.last_rx = msecs();

    if (dc_read(&hdr, sizeof(hdr)) < 0)
        return -1;
    u32 length = hdr.length;
    if (dc_read(mtp.pkt, length + 4) < 0)
        return -1;

    if (hdr.hdr_len != sizeof(hdr) ||
        dchid_sum(&hdr, sizeof(hdr)) + dchid_sum(mtp.pkt, length + 4) != 0xffffffff) {
        mtp_printf("bad packet (iface %d, channel 0x%x)\n", hdr.iface, hdr.channel);
        return 0;
    }
    if (hdr.channel != DCHID_CHANNEL_REPORT || length < sizeof(struct dchid_subhdr))
        return 0;

    const struct dchid_subhdr *sub = (const void *)mtp.pkt;
    u32 plen = sub->length;
    if (plen + sizeof(*sub) > length)
        return 0;
    const u8 *payload = mtp.pkt + sizeof(*sub);

    if (hdr.iface == DCHID_IFACE_COMM) {
        /* Keep the discovery packets: the next stage must see them. */
        if (plen && payload[0] == DCHID_EVENT_INIT) {
            u32 need = sizeof(hdr) + length + 4;
            if (need & 3) {
                mtp_printf("unaligned startup packet (%u bytes)\n", need);
            } else if (need > mtp.fifo_size - mtp.init_size) {
                mtp_printf("out of init buffer space (%u > %u)\n", need,
                           mtp.fifo_size - mtp.init_size);
            } else {
                memcpy(mtp.init_data + mtp.init_size, &hdr, sizeof(hdr));
                memcpy(mtp.init_data + mtp.init_size + sizeof(hdr), mtp.pkt, length + 4);
                mtp.init_size += need;
            }
        }
        dchid_event(payload, plen);
        return 0;
    }

    if (hdr.iface == mtp.kbd_iface)
        kbd_report(payload, plen);
    return 0;
}

static void mtp_service(void)
{
    while (!mtp.rtk_dead && rtk_poll(0) > 0)
        ;
    for (int i = 0; i < 64 && read32(mtp.local + DATA_RX_COUNT) >= sizeof(struct dchid_hdr); i++)
        if (dchid_poll() < 0)
            break;
    dchid_poll(); /* sends the enable once the announcements stop */
}

/* --- interface --- */

bool mtpkbd_started(void)
{
    return mtp.started;
}

int mtpkbd_init(void *dt)
{
    int hid = fdt_node_offset_by_compatible(dt, -1, "apple,dockchannel-hid");
    if (hid < 0) {
        mtp_printf("no DockChannel keyboard in the device tree\n");
        return -1;
    }
    int helper = fdt_phandle_node(dt, hid, "apple,helper-cpu", 0, NULL);
    if (helper < 0 || !fdt_getprop(dt, helper, "apple,rtkit-keep-running", NULL)) {
        /* Only a helper the OS adopts running can be started here. */
        mtp_printf("MTP is not marked apple,rtkit-keep-running\n");
        return -1;
    }
    u32 sid = 0;
    int dart = fdt_phandle_node(dt, helper, "iommus", 0, &sid);
    int mbox = fdt_phandle_node(dt, helper, "mboxes", 0, NULL);
    int dc = fdt_parent_offset(dt, hid);
    int len;
    const fdt32_t *irqs = fdt_getprop(dt, hid, "interrupts", &len);
    const fdt32_t *fifo = fdt_getprop(dt, hid, "apple,fifo-size", NULL);

    if (dart < 0 || mbox < 0 || dc < 0 || !irqs || len < 3 * (int)sizeof(*irqs) || !fifo ||
        fdt_reg_named(dt, helper, "asc", &mtp.asc, NULL) ||
        fdt_reg_named(dt, helper, "sram", &mtp.sram, &mtp.sram_size) ||
        fdt_reg_named(dt, mbox, NULL, &mtp.mbox, NULL) ||
        /* The first range, as U-Boot reads it: J815's DART has no reg-names. */
        fdt_reg_named(dt, dart, NULL, &mtp.dart, NULL) ||
        fdt_reg_named(dt, dc, "irq", &mtp.irq_base, NULL) ||
        fdt_reg_named(dt, hid, "config", &mtp.local_cfg, NULL) ||
        fdt_reg_named(dt, hid, "data", &mtp.local, NULL) ||
        fdt_reg_named(dt, hid, "rmt-data", &mtp.rmt, NULL)) {
        mtp_printf("incomplete MTP nodes in the device tree (asc %lx sram %lx mbox %lx dart %lx "
                   "irq %lx fifo %lx/%lx/%lx)\n",
                   mtp.asc, mtp.sram, mtp.mbox, mtp.dart, mtp.irq_base, mtp.local_cfg, mtp.local,
                   mtp.rmt);
        return -1;
    }
    u32 rx_irq = fdt32_ld(irqs + 2);
    mtp.fifo_size = fdt32_ld(fifo);
    if (rx_irq >= 32 || !mtp.fifo_size || !mtp.sram_size) {
        mtp_printf("bad MTP properties\n");
        return -1;
    }
    mtp.rx_irq_mask = BIT(rx_irq);
    mtp.dart_sid = sid;

    /* iBoot may leave the MTP running (its boot picker reads the keyboard):
     * as in U-Boot, the INIT power state below restarts its protocol. */
    if (read32(mtp.asc + ASC_CPU_CTRL) & ASC_CPU_CTRL_RUN)
        mtp_printf("MTP CPU already running\n");

    mtp.pkt = malloc(DCHID_MAX_PKT);
    mtp.init_data = malloc(mtp.fifo_size);
    if (!mtp.pkt || !mtp.init_data)
        return -1;
    mtp.kbd_iface = -1;

    printf("mtpkbd: MTP at 0x%lx, FIFO at 0x%lx, DART at 0x%lx stream %u\n", mtp.asc, mtp.local,
           mtp.dart, mtp.dart_sid);

    if (dart_bypass() < 0)
        return -1;

    /* Linux's sequence: mask, ack, threshold of one header, unmask RX. */
    write32(mtp.irq_base + IRQ_MASK, 0);
    write32(mtp.irq_base + IRQ_FLAG, ~0U);
    write32(mtp.local_cfg + CONFIG_RX_THRESH, sizeof(struct dchid_hdr));
    write32(mtp.irq_base + IRQ_MASK, mtp.rx_irq_mask);

    if (rtk_boot() < 0)
        return -1;

    u64 start = msecs();
    while (!mtp.ready && !mtp.rtk_dead && msecs() - start < MTP_STARTUP_WAIT_MS)
        mtp_service();
    if (!mtp.ready) {
        mtp_printf("keyboard not ready after %d ms\n", MTP_STARTUP_WAIT_MS);
        return -1;
    }
    printf("mtpkbd: keyboard ready after %ld ms, %u startup bytes kept\n", msecs() - start,
           mtp.init_size);
    return 0;
}

int mtpkbd_getkey(void)
{
    if (!mtp.started)
        return 0;
    if (!mtp.nkeys)
        mtp_service();
    if (!mtp.nkeys)
        return 0;

    int k = mtp.keys[0];
    memmove(mtp.keys, mtp.keys + 1, --mtp.nkeys);
    return k;
}

static int mtp_nodes(void *dt, int *helper, int *dart)
{
    int hid = fdt_node_offset_by_compatible(dt, -1, "apple,dockchannel-hid");

    *helper = hid < 0 ? -1 : fdt_phandle_node(dt, hid, "apple,helper-cpu", 0, NULL);
    *dart = *helper < 0 ? -1 : fdt_phandle_node(dt, *helper, "iommus", 0, NULL);
    return *dart < 0 ? -1 : 0;
}

/* Describe the live session in @dt, as U-Boot's rtkit_helper_fdt_publish(). */
static int mtp_publish(void *dt)
{
    /* The buffer inventory: <endpoint, dva hi, dva lo, size, mapped> each. */
    const struct {
        int ep;
        struct rtk_buf *buf;
    } live[] = {
        {EP_CRASHLOG, &mtp.crashlog},
        {EP_SYSLOG, &mtp.syslog},
        {EP_IOREPORT, &mtp.ioreport},
        {EP_OSLOG, &mtp.oslog},
    };
    fdt32_t inventory[4 * 5];
    for (int i = 0; i < 4; i++) {
        const struct rtk_buf *b = live[i].buf;
        if (!b->size || b->size > 0xffffffff) {
            mtp_printf("endpoint %d has no buffer\n", live[i].ep);
            return -1;
        }
        inventory[5 * i] = cpu_to_fdt32(live[i].ep);
        inventory[5 * i + 1] = cpu_to_fdt32(b->dva >> 32);
        inventory[5 * i + 2] = cpu_to_fdt32(b->dva);
        inventory[5 * i + 3] = cpu_to_fdt32(b->size);
        inventory[5 * i + 4] = cpu_to_fdt32(b->mapped);
    }

    /*
     * The buffers are in the MTP's SRAM: nothing to reserve (a DRAM
     * reservation keeps DCP from booting under FreeBSD). Node offsets move
     * with every change, so look the nodes up again each time.
     */
    int helper, dart;
    if (mtp_nodes(dt, &helper, &dart) < 0)
        return -1;
    fdt_delprop(dt, helper, "memory-region");
    if (mtp_nodes(dt, &helper, &dart) < 0 ||
        fdt_setprop_u32(dt, dart, "apple,bypass-handoff-streams", mtp.dart_sid) ||
        mtp_nodes(dt, &helper, &dart) < 0 ||
        fdt_setprop(dt, helper, "apple,rtkit-buffers", inventory, sizeof(inventory)) ||
        mtp_nodes(dt, &helper, &dart) < 0 ||
        fdt_setprop_string(dt, helper, "apple,rtkit-handoff", "mtp-live-v1")) {
        mtp_printf("no room in the device tree for the handoff\n");
        return -1;
    }
    return 0;
}

int mtpkbd_handoff(void *dt)
{
    if (!mtp.started)
        return 0;
    if (!mtp.ready || mtp.rtk_dead) {
        mtp_printf("no live session to hand over\n");
        return -1;
    }
    if (mtp_publish(dt) < 0)
        return -1;

    /* Last RTKit messages, then the FIFO: mask, ack, drain. */
    mtp_service();
    write32(mtp.irq_base + IRQ_MASK, 0);
    write32(mtp.irq_base + IRQ_FLAG, mtp.rx_irq_mask);
    u64 timeout = timeout_calculate(100000);
    while (read32(mtp.local + DATA_RX_COUNT) && !timeout_expired(timeout))
        if (dchid_poll() < 0)
            break;
    /* A partial header that never grows: drop it. */
    while (read32(mtp.local + DATA_RX_COUNT))
        (void)read32(mtp.local + DATA_RX8);

    /* Replay the startup packets in their wire order (32-bit writes). */
    for (u32 i = 0; i < mtp.init_size; i += 4) {
        u32 v;
        memcpy(&v, mtp.init_data + i, 4);
        write32(mtp.rmt + DATA_TX32, v);
    }
    printf("mtpkbd: MTP handed over running, %u startup bytes replayed\n", mtp.init_size);
    return 0;
}
