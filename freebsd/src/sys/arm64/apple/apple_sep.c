/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Apple Secure Enclave (SEP), T8142 (M5), read-only. Follows aurora's
 * drivers/soc/apple/sep.rs, proto.rs, shmem.rs, xarm.rs and xart_store.rs
 * (GPL-2.0-only OR MIT; ported under MIT) for the warm attach: iBoot has
 * booted sepOS, and the host never loads firmware or boots it.
 *
 * Nothing touches the enclave, its mailbox or its DART at attach: the
 * driver reads the boot manifests m1n1 published on the node and waits.
 * sepctl(8) then loads a snapshot of the xART gigalocker (APPLE_SEP_XART)
 * and starts the bring-up (APPLE_SEP_START), which a kernel thread runs:
 *
 *  1. The shared-memory table (CINP, OPLA = local-policy-manifest, IPIS =
 *     iboot-manifest) goes into the SEP's DART at its window (bit 40 set:
 *     the SEP takes the IOVA as is), and one message on endpoint 0xfe
 *     registers it. Only once per boot: a second registration parks the
 *     enclave until reboot, so the kenv variable hw.apple_sep.registered
 *     is set before it is sent and checked before every start, and the
 *     driver refuses to detach once it has been sent.
 *  2. The enclave advertises its endpoints on 0xfd; the attach phase ends
 *     on a quiet 200 ms tick. A control survey (NOP x3, SECMODE), then the
 *     xarm endpoint's out-of-line buffers (4 control requests).
 *  3. The enclave asks for its xART records over xarm; reads are answered
 *     from the snapshot, every write and delete is refused (status 0x16,
 *     as from a read-only gigalocker). Ready once sks (0x12) is advertised
 *     and traffic is quiet: 12 endpoints on a J815.
 *
 * Then GET_ENTROPY works (APPLE_SEP_ENTROPY), and the boot-policy service
 * (pnon) answers libbootpolicy's read operations (the OIC, the booted
 * LocalPolicy, nonce digests: APPLE_SEP_PNON, apple_sep_pnon_call for
 * darwin.ko); its buffers are registered at the first request, and every
 * operation that writes is refused before it is sent. The key store (sks)
 * takes one reference-key operation, a system key's public half ("oskgp"
 * on keybag -1, as libaks's aks_system_key_get_public through macOS's
 * AppleKeyStoreUserClient selector 43: APPLE_SEP_SKS_OP,
 * apple_sep_sks_op); its buffers too are registered at the first request.
 * Nothing else is sent to it or any other endpoint, nothing at shutdown,
 * and system suspend is
 * refused (a firmware sleep commit over an enclave that wasn't told resets
 * the SoC). Registered memory is never freed.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/ctype.h>
#include <sys/endian.h>
#include <sys/gsb_crc32.h>
#include <sys/kernel.h>
#include <sys/kthread.h>
#include <sys/libkern.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/rman.h>
#include <sys/sbuf.h>
#include <sys/sx.h>
#include <sys/sysctl.h>

#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>

#include <crypto/sha2/sha256.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/ofw/ofw_subr.h>
#include <dev/ofw/openfirm.h>

#include <arm64/apple/apple_dart.h>
#include <arm64/apple/apple_sep.h>

/* ASC mailbox v4 (aurora mailbox.c apple_mbox_asc_hw) */
#define	MBOX_A2I_CONTROL	0x110
#define	MBOX_I2A_CONTROL	0x114
#define	MBOX_CONTROL_FULL	(1u << 16)
#define	MBOX_CONTROL_EMPTY	(1u << 17)
#define	MBOX_A2I_SEND0		0x800
#define	MBOX_A2I_SEND1		0x808
#define	MBOX_I2A_RECV0		0x830
#define	MBOX_I2A_RECV1		0x838
#define	MBOX_TX_TIMEOUT_US	500000

/* msg0: ep 7:0, tag 15:8, type 23:16, param 31:24, data 63:32 (proto.rs) */
#define	MSG_EP(m)		((uint8_t)(m))
#define	MSG_TAG(m)		((uint8_t)((m) >> 8))
#define	MSG_TYPE(m)		((uint8_t)((m) >> 16))
#define	MSG_PARAM(m)		((uint8_t)((m) >> 24))
#define	MSG_DATA(m)		((uint32_t)((m) >> 32))
#define	MSG(ep, tag, type, param, data)					\
	((uint64_t)(ep) | (uint64_t)(tag) << 8 | (uint64_t)(type) << 16 |	\
	(uint64_t)(param) << 24 | (uint64_t)(data) << 32)

#define	EP_CONTROL		0x00
#define	EP_SKS			0x12
#define	EP_XARM			0x13
#define	EP_DISCOVERY		0xfd
#define	EP_SHMEM		0xfe

#define	DISC_NAME		0x00
#define	DISC_LAYOUT		0x01

#define	CTL_NOP			0x00
#define	CTL_REPLY		0x01
#define	CTL_OOL_IN_ADDR		0x02
#define	CTL_OOL_OUT_ADDR	0x03
#define	CTL_OOL_IN_SIZE		0x04
#define	CTL_OOL_OUT_SIZE	0x05
#define	CTL_SECMODE		0x14
#define	CTL_GET_ENTROPY		0x36
#define	CTL_TAG_SLEEP		0x08	/* reserved: never used here */
#define	CTL_TAG_ENTROPY		0xe7
#define	CTL_TIMEOUT_MS		2000

/* xarm (xarm.rs): msg0 bytes {ep, tag, op/status, len lo, len hi, args} */
#define	XARM_LEN(m)		((uint16_t)((m) >> 24))
#define	XARM_ARG(m, i)		((uint8_t)((m) >> (40 + 8 * (i))))
#define	XARM_ROOT_READ		0x00
#define	XARM_ROOT_WRITE		0x01
#define	XARM_SESSION_READ	0x05
#define	XARM_SESSION_WRITE	0x06
#define	XARM_SESSION_DELETE	0x07
#define	XARM_QUERY_PROTECTED	0x0e
#define	XARM_GET_OS_UUID	0x13
#define	XARM_NOTIFY_FIRST	0x1d	/* 0x1d..0x1f: no reply */
#define	XARM_NOTIFY_LAST	0x1f
#define	XARM_OK			0x00
#define	XARM_UNAVAILABLE	0x02
#define	XARM_FAILED		0x16
#define	XARM_ROOT_PREFIX	17	/* zero bytes before a root's value */
#define	XARM_POISON_IN		0xa5	/* host -> SEP */
#define	XARM_POISON_OUT		0x5a	/* SEP -> host */

/* Boot policy (aurora's pnon.rs; operations from libbootpolicy) */
#define	EP_PNON			0x15
#define	PNON_LAYOUT		0x05050707	/* 5-7 pages each way */
#define	PNON_IN_SIZE		APPLE_SEP_PNON_MAX_IN	/* host writes */
#define	PNON_OUT_SIZE		APPLE_SEP_PNON_MAX_OUT	/* SEP writes */
#define	PNON_TAG		0x02
#define	PNON_HDR		32
#define	PNON_REQ_MAGIC		0x42506368	/* "hcPB" */
#define	PNON_REPLY_MAGIC	0x42507268	/* "hrPB" */
#define	PNON_TIMEOUT_MS		2000

/* Key store (aurora's sks.rs, image.rs, refkey.rs, der.rs: the Variant5
 * store of T8112 and later, which T8142 inherits) */
#define	SKS_LAYOUT		0x02010201	/* 2 pages in, 1 out */
#define	SKS_IN_SIZE		0x8000
#define	SKS_OUT_SIZE		0x4000
#define	SKS_REPLY_BIT		0x80
#define	SKS_SEQ_MIN		0x60
#define	SKS_PERFORM_OPERATION	0x22
#define	SKS_IMG_HDR		0x50	/* after its u32 size */
#define	SKS_IMG_VERSION		1
#define	SKS_REFKEY_ENVELOPE	2
#define	SKS_CLIENT_ID		0x4652454542534453ULL	/* "FREEBSDS" */
#define	SKS_TIMEOUT_MS		2000
#define	SKS_TIMEOUT_PER_KIB_MS	6000
#define	SKS_TIMEOUT_MAX_MS	30000

#define	OOL_SIZE		0x8000
#define	SHMEM_SIZE		0x40000
#define	SHMEM_CINP_SIZE		0x8000
#define	SEP_PAGE		0x4000

/* The gigalocker (xart_store.rs) */
#define	XART_SLOT		0x9000
#define	XART_NSLOTS		(APPLE_SEP_XART_SIZE / XART_SLOT)
#define	XART_HDR		0x22
#define	XART_MAX_VALUE		0x8000

#define	SETTLE_MS		200
#define	FIRST_RESPONSE_MS	3000
#define	EXCHANGE_TIMEOUT_MS	15000
#define	RING			256
#define	NTAGS			256
#define	MAX_INFLIGHT		8

#define	SEP_KENV		"hw.apple_sep.registered"

enum sep_phase {
	PHASE_IDLE,		/* nothing sent */
	PHASE_ATTACH,		/* registered: collecting advertisements */
	PHASE_EXCHANGE,		/* xarm buffers registered */
	PHASE_READY,
	PHASE_FAILED,		/* refused before registering: may retry */
	PHASE_BROKEN,		/* failed after registering: reboot */
};

static const char *const sep_phase_names[] = {
	"idle", "attach", "exchange", "ready", "failed", "broken (reboot)",
};

enum tag_state { TAG_FREE, TAG_WAIT, TAG_DONE, TAG_RETIRED };

struct sep_record {
	uint8_t		kind;		/* 1, 2: roots; 3, 4: sessions */
	uint8_t		uuid[16];
	uint32_t	len;
	uint64_t	rev;
	uint32_t	slot;
};

struct sep_dma {
	void		*va;
	vm_paddr_t	pa;
	uint64_t	iova;
	size_t		size;
};

struct apple_sep_softc {
	device_t		dev;
	phandle_t		node;
	struct mtx		mtx;
	struct sx		ent_lock;	/* one entropy request at a time */
	struct cdev		*cdev;

	/* From the DT */
	uint8_t			*lpol, *ibot;
	ssize_t			lpol_len, ibot_len;
	uint8_t			os_uuid[16];
	bool			have_uuid;

	/* The gigalocker snapshot */
	uint8_t			*xart;
	uint64_t		xart_offset;
	struct sep_record	recs[XART_NSLOTS];
	int			nrecs;

	/* Mailbox */
	phandle_t		mbox_node;
	vm_offset_t		mbox;
	vm_size_t		mbox_size;
	struct resource		*irq;
	void			*irq_tag;
	u_long			irq_count, irq_empty;
	bool			irq_kill;
	uint64_t		ring[RING];
	u_int			ring_head, ring_tail;
	u_long			ring_drops;

	/* Bring-up */
	struct thread		*td;
	bool			start, dying, td_done;
	enum sep_phase		phase;
	bool			registered;	/* the 0xfe message went out */
	struct apple_dart_fw	*fw;
	struct sep_dma		shmem, xin, xout;
	u_long			rx_count;
	uint8_t			ep_known[256];
	char			ep_name[256][5];
	uint32_t		ep_layout[256];
	int			nendpoints;
	bool			xarm_ool;
	int			deferred_query;	/* tag, or -1 */
	uint8_t			next_tag;
	int			inflight;
	enum tag_state		tag_state[NTAGS];
	uint32_t		tag_data[NTAGS];

	/* Boot policy: one request at a time (pnon_lock) */
	struct sx		pnon_lock;
	struct sep_dma		pin, pout;
	bool			pnon_ool;	/* buffers registered */
	bool			pnon_wait, pnon_done;
	bool			pnon_stray;	/* unanswered: no more until */
	uint8_t			pnon_status;
	uint32_t		pnon_len;

	/* Key store: one request at a time (sks_lock) */
	struct sx		sks_lock;
	struct sep_dma		kin, kout;
	bool			sks_ool;	/* buffers registered */
	bool			sks_wedged;	/* unanswered: none after */
	bool			sks_wait, sks_done;
	uint8_t			sks_seq, sks_sent_seq;
	int8_t			sks_status;
	uint16_t		sks_len;

	/* Statistics */
	u_long			pnon_calls, pnon_refused;
	u_long			sks_calls, sks_refused;
	u_long			xarm_reads, xarm_refused, xarm_other;
	u_long			other_msgs, unsolicited;
	char			last_error[96];
};

static MALLOC_DEFINE(M_APPLESEP, "apple_sep", "Apple SEP");

static int	sep_send(struct apple_sep_softc *, uint64_t);
static void	sep_process(struct apple_sep_softc *);

#define	MBOX_RD4(sc, o)	(*(volatile uint32_t *)((sc)->mbox + (o)))
#define	MBOX_RD8(sc, o)	(*(volatile uint64_t *)((sc)->mbox + (o)))
#define	MBOX_WR8(sc, o, v) (*(volatile uint64_t *)((sc)->mbox + (o)) = (v))

static void
sep_fail(struct apple_sep_softc *sc, const char *why)
{

	mtx_assert(&sc->mtx, MA_OWNED);
	if (why != sc->last_error)
		strlcpy(sc->last_error, why, sizeof(sc->last_error));
	device_printf(sc->dev, "%s\n", why);
	sc->phase = sc->registered ? PHASE_BROKEN : PHASE_FAILED;
}

/* /chosen/apfs-preboot-uuid ("xxxxxxxx-xxxx-..."), as m1n1 publishes it. */
static bool
sep_chosen_uuid(uint8_t uuid[16])
{
	char s[37];
	phandle_t chosen;
	int i, j, hi, lo;

	chosen = OF_finddevice("/chosen");
	if (chosen == -1 || OF_getprop(chosen, "apfs-preboot-uuid", s,
	    sizeof(s)) < 36)
		return (false);
	for (i = 0, j = 0; i < 16; i++) {
		if (j == 8 || j == 13 || j == 18 || j == 23) {
			if (s[j] != '-')
				return (false);
			j++;
		}
		hi = isxdigit(s[j]) ? (isdigit(s[j]) ? s[j] - '0' :
		    (s[j] | 0x20) - 'a' + 10) : -1;
		lo = isxdigit(s[j + 1]) ? (isdigit(s[j + 1]) ? s[j + 1] - '0' :
		    (s[j + 1] | 0x20) - 'a' + 10) : -1;
		if (hi < 0 || lo < 0)
			return (false);
		uuid[i] = hi << 4 | lo;
		j += 2;
	}
	return (true);
}

/*
 * The volume group UUID of this boot's LocalPolicy (its IM4M's "vuid"):
 * the identity aurora takes from /chosen/apfs-preboot-uuid, for boot
 * loaders that don't publish it. It selects the OS's anti-replay lane.
 */
static bool
sep_find_vuid(const uint8_t *der, ssize_t len, uint8_t uuid[16])
{
	static const uint8_t pat[] = { 0x16, 0x04, 'v', 'u', 'i', 'd',
	    0x04, 0x10 };
	ssize_t i, found = -1;

	for (i = 0; i + (ssize_t)sizeof(pat) + 16 <= len; i++) {
		if (memcmp(der + i, pat, sizeof(pat)) != 0)
			continue;
		if (found >= 0)
			return (false);		/* two: don't guess */
		found = i;
	}
	if (found < 0)
		return (false);
	memcpy(uuid, der + found + sizeof(pat), 16);
	for (i = 0; i < 16; i++)
		if (uuid[i] != 0)
			return (true);
	return (false);
}

/* ---- The gigalocker snapshot ---- */

static struct sep_record *
sep_xart_lookup(struct apple_sep_softc *sc, uint8_t kind,
    const uint8_t uuid[16])
{
	int i;

	for (i = 0; i < sc->nrecs; i++)
		if (sc->recs[i].kind == kind &&
		    memcmp(sc->recs[i].uuid, uuid, 16) == 0)
			return (&sc->recs[i]);
	return (NULL);
}

/*
 * Every valid record (xart_store.rs scan): kind 1..4, roots with a zero
 * UUID, 1 <= length <= 0x8000, CRC-32 of the payload; the highest revision
 * of a key wins, the later slot on a tie. Both roots must be there:
 * serving an unrelated window once desynchronised SEP's anti-replay state.
 */
static int
sep_xart_index(struct apple_sep_softc *sc, uint8_t *win)
{
	static const uint8_t zero[16];
	struct sep_record *r;
	const uint8_t *h;
	uint32_t len, crc;
	uint64_t rev;
	int i, bad;

	sc->nrecs = 0;
	bad = 0;
	for (i = 0; i < XART_NSLOTS; i++) {
		h = win + (size_t)i * XART_SLOT;
		if (h[1] == 0)
			continue;
		len = le32dec(h + 0x12);
		crc = le32dec(h + 0x16);
		rev = le64dec(h + 0x1a);
		if (h[1] > 4 || (h[1] <= 2 && memcmp(h + 2, zero, 16) != 0) ||
		    len < 1 || len > XART_MAX_VALUE ||
		    crc32(h + XART_HDR, len) != crc) {
			bad++;
			continue;
		}
		r = sep_xart_lookup(sc, h[1], h + 2);
		if (r == NULL)
			r = &sc->recs[sc->nrecs++];
		else if (rev < r->rev)
			continue;
		r->kind = h[1];
		memcpy(r->uuid, h + 2, 16);
		r->len = len;
		r->rev = rev;
		r->slot = i;
	}
	if (sep_xart_lookup(sc, 1, zero) == NULL ||
	    sep_xart_lookup(sc, 2, zero) == NULL) {
		device_printf(sc->dev, "xART: no root records (%d records, "
		    "%d malformed): refusing this gigalocker\n", sc->nrecs, bad);
		sc->nrecs = 0;
		return (EINVAL);
	}
	device_printf(sc->dev, "xART: %d records (%d malformed ignored)\n",
	    sc->nrecs, bad);
	return (0);
}

/* ---- Mailbox ---- */

static void
sep_mbox_drain(struct apple_sep_softc *sc)
{
	uint64_t msg;
	u_int next;

	mtx_assert(&sc->mtx, MA_OWNED);
	while ((MBOX_RD4(sc, MBOX_I2A_CONTROL) & MBOX_CONTROL_EMPTY) == 0) {
		msg = MBOX_RD8(sc, MBOX_I2A_RECV0);
		(void)MBOX_RD8(sc, MBOX_I2A_RECV1);	/* msg1: unused */
		next = (sc->ring_head + 1) % RING;
		if (next == sc->ring_tail) {
			sc->ring_drops++;
			continue;
		}
		sc->ring[sc->ring_head] = msg;
		sc->ring_head = next;
	}
	rmb();
}

static int
sep_send(struct apple_sep_softc *sc, uint64_t msg)
{
	int us;

	mtx_assert(&sc->mtx, MA_OWNED);
	for (us = 0; MBOX_RD4(sc, MBOX_A2I_CONTROL) & MBOX_CONTROL_FULL;
	    us += 10) {
		if (us >= MBOX_TX_TIMEOUT_US) {
			device_printf(sc->dev, "mailbox full: %#jx not sent\n",
			    (uintmax_t)msg);
			return (ETIMEDOUT);
		}
		DELAY(10);
	}
	wmb();		/* buffers before the message */
	MBOX_WR8(sc, MBOX_A2I_SEND0, msg);
	MBOX_WR8(sc, MBOX_A2I_SEND1, 0);
	return (0);
}

/*
 * The mailbox's recv-not-empty line: level, dropped by draining the FIFO
 * (no interrupt controls). One that keeps firing with nothing to read is
 * torn down by the thread, which then polls.
 */
static void
sep_intr(void *arg)
{
	struct apple_sep_softc *sc = arg;
	u_int head;

	mtx_lock(&sc->mtx);
	sc->irq_count++;
	if (!sc->irq_kill) {
		head = sc->ring_head;
		sep_mbox_drain(sc);
		if (head != sc->ring_head)
			sc->irq_empty = 0;
		else if (++sc->irq_empty >= 1000) {
			device_printf(sc->dev, "mailbox interrupt fired %lu "
			    "times without a message: polling instead\n",
			    sc->irq_empty);
			sc->irq_kill = true;
		}
		wakeup(sc);
	}
	mtx_unlock(&sc->mtx);
}

static int
sep_irq_setup(struct apple_sep_softc *sc)
{
	pcell_t *cells;
	phandle_t iparent;
	int error, idx, n, ncells, rid;
	u_int vec;

	if (ofw_bus_find_string_index(sc->mbox_node, "interrupt-names",
	    "recv-not-empty", &idx) != 0)
		return (ENXIO);
	iparent = ofw_bus_find_iparent(sc->mbox_node);
	if (OF_searchencprop(OF_node_from_xref(iparent), "#interrupt-cells",
	    &ncells, sizeof(ncells)) == -1 || ncells < 1 || ncells > 4)
		return (ENXIO);
	n = OF_getencprop_alloc_multi(sc->mbox_node, "interrupts",
	    sizeof(*cells), (void **)&cells);
	if (n < (idx + 1) * ncells) {
		if (n > 0)
			OF_prop_free(cells);
		return (ENXIO);
	}
	vec = ofw_bus_map_intr(sc->dev, iparent, ncells, &cells[idx * ncells]);
	OF_prop_free(cells);
	rid = 0;
	error = bus_set_resource(sc->dev, SYS_RES_IRQ, rid, vec, 1);
	if (error != 0)
		return (error);
	sc->irq = bus_alloc_resource_any(sc->dev, SYS_RES_IRQ, &rid,
	    RF_ACTIVE);
	if (sc->irq == NULL)
		return (ENXIO);
	error = bus_setup_intr(sc->dev, sc->irq, INTR_TYPE_MISC | INTR_MPSAFE,
	    NULL, sep_intr, sc, &sc->irq_tag);
	if (error != 0) {
		bus_release_resource(sc->dev, SYS_RES_IRQ, rid, sc->irq);
		sc->irq = NULL;
	}
	return (error);
}

/* ---- Control requests ---- */

static uint8_t
sep_tag_alloc(struct apple_sep_softc *sc)
{
	int i;
	uint8_t t;

	for (i = 0; i < 0x7e; i++) {
		t = sc->next_tag;
		sc->next_tag = sc->next_tag >= 0x7e ? 1 : sc->next_tag + 1;
		if (t != CTL_TAG_SLEEP && sc->tag_state[t] == TAG_FREE)
			return (t);
	}
	return (0);
}

/*
 * A control request and its reply's data word. The bring-up thread keeps
 * dispatching while it waits (xarm requests may come first); other threads
 * sleep until it hands them the reply.
 */
static int
sep_control(struct apple_sep_softc *sc, uint8_t type, uint8_t param,
    uint32_t data, bool entropy, uint32_t *reply)
{
	sbintime_t deadline;
	uint8_t tag;
	int error;
	bool own = curthread == sc->td;

	mtx_assert(&sc->mtx, MA_OWNED);
	if (sc->inflight >= MAX_INFLIGHT)
		return (EBUSY);
	tag = entropy ? CTL_TAG_ENTROPY : sep_tag_alloc(sc);
	if (tag == 0 || sc->tag_state[tag] != TAG_FREE)
		return (EBUSY);
	sc->tag_state[tag] = TAG_WAIT;
	sc->inflight++;
	error = sep_send(sc, MSG(EP_CONTROL, tag, type, param, data));
	if (error != 0) {
		sc->tag_state[tag] = TAG_FREE;
		sc->inflight--;
		return (error);
	}
	deadline = getsbinuptime() + SBT_1MS * CTL_TIMEOUT_MS;
	for (;;) {
		if (own)
			sep_process(sc);
		if (sc->tag_state[tag] == TAG_DONE)
			break;
		if (getsbinuptime() >= deadline) {
			/* A late reply un-retires it and is dropped. */
			sc->tag_state[tag] = TAG_RETIRED;
			sc->inflight--;
			return (ETIMEDOUT);
		}
		msleep_sbt(own ? (void *)sc : (void *)&sc->tag_state[tag],
		    &sc->mtx, 0, "sepctl", SBT_1MS * 20, 0, 0);
	}
	if (reply != NULL)
		*reply = sc->tag_data[tag];
	sc->tag_state[tag] = TAG_FREE;
	sc->inflight--;
	return (0);
}

static void
sep_control_reply(struct apple_sep_softc *sc, uint64_t msg)
{
	uint8_t tag = MSG_TAG(msg);

	switch (sc->tag_state[tag]) {
	case TAG_WAIT:
		sc->tag_data[tag] = MSG_DATA(msg);
		sc->tag_state[tag] = TAG_DONE;
		wakeup(&sc->tag_state[tag]);
		break;
	case TAG_RETIRED:
		sc->tag_state[tag] = TAG_FREE;
		break;
	default:
		device_printf(sc->dev, "control reply for idle tag %#x: %#jx\n",
		    tag, (uintmax_t)msg);
	}
}

/* ---- xarm ---- */

static void
sep_xarm_reply(struct apple_sep_softc *sc, uint8_t tag, uint8_t status,
    uint16_t len, uint8_t arg0)
{

	(void)sep_send(sc, (uint64_t)EP_XARM | (uint64_t)tag << 8 |
	    (uint64_t)status << 16 | (uint64_t)len << 24 |
	    (uint64_t)arg0 << 40);
}

static const char *
sep_xarm_opname(uint8_t op)
{

	switch (op) {
	case XARM_ROOT_READ:		return ("root read");
	case XARM_ROOT_WRITE:		return ("root write");
	case XARM_SESSION_READ:		return ("session read");
	case XARM_SESSION_WRITE:	return ("session write");
	case XARM_SESSION_DELETE:	return ("session delete");
	case XARM_QUERY_PROTECTED:	return ("query protected");
	case XARM_GET_OS_UUID:		return ("get OS UUID");
	default:			return ("?");
	}
}

/*
 * One enclave request (sep.rs service_xarm, xarm.rs). Reads come from the
 * snapshot; writes and deletes of existing records are refused.
 */
static void
sep_xarm(struct apple_sep_softc *sc, uint64_t msg)
{
	static const uint8_t zero[16];
	struct sep_record *r;
	uint8_t req[16], *in, *out, op, tag, status;
	uint16_t len, rlen;
	int i, tries;

	tag = MSG_TAG(msg);
	op = MSG_TYPE(msg);
	len = XARM_LEN(msg);
	if (op >= XARM_NOTIFY_FIRST && op <= XARM_NOTIFY_LAST)
		return;
	if (!sc->xarm_ool) {
		if (op == XARM_QUERY_PROTECTED)
			sc->deferred_query = tag;
		else
			sep_xarm_reply(sc, tag, XARM_FAILED, 0, 0);
		device_printf(sc->dev, "xarm %s (%#x) before its buffers: %s\n",
		    sep_xarm_opname(op), op, op == XARM_QUERY_PROTECTED ?
		    "deferred" : "failed");
		return;
	}
	in = sc->xin.va;
	out = sc->xout.va;
	if (len > OOL_SIZE) {
		sep_xarm_reply(sc, tag, XARM_FAILED, 0, 0);
		return;
	}
	/* The request bytes: wait until the poison is gone. */
	for (tries = 0; len > 0; tries++) {
		for (i = 0; i < len && out[i] == XARM_POISON_OUT; i++)
			;
		if (i < len)
			break;
		if (tries >= 200) {
			device_printf(sc->dev, "xarm %s: request bytes never "
			    "arrived\n", sep_xarm_opname(op));
			sep_xarm_reply(sc, tag, XARM_FAILED, 0, 0);
			return;
		}
		msleep_sbt(&tries, &sc->mtx, 0, "sepxarm", SBT_1MS, 0, 0);
	}
	rmb();
	memcpy(req, out, MIN(len, sizeof(req)));

	status = XARM_FAILED;
	rlen = 0;
	switch (op) {
	case XARM_ROOT_READ:
		sc->xarm_reads++;
		r = sep_xart_lookup(sc, 1 + (XARM_ARG(msg, 0) & 1), zero);
		status = XARM_OK;
		if (r == NULL)
			break;
		if (XARM_ROOT_PREFIX + r->len > OOL_SIZE) {
			status = XARM_FAILED;
			break;
		}
		memset(in, 0, XARM_ROOT_PREFIX);
		memcpy(in + XARM_ROOT_PREFIX, sc->xart +
		    (size_t)r->slot * XART_SLOT + XART_HDR, r->len);
		rlen = XARM_ROOT_PREFIX + r->len;
		break;
	case XARM_SESSION_READ:
		sc->xarm_reads++;
		if (len != 16)
			break;
		r = sep_xart_lookup(sc, 3 + (XARM_ARG(msg, 0) & 1), req);
		status = XARM_OK;
		if (r == NULL)
			break;
		memcpy(in, sc->xart + (size_t)r->slot * XART_SLOT + XART_HDR,
		    r->len);
		rlen = r->len;
		break;
	case XARM_SESSION_DELETE:
		/* As a read-only store: an absent record is no change. */
		if (len >= 16 && sep_xart_lookup(sc, 3 +
		    (XARM_ARG(msg, 0) & 1), req) == NULL) {
			status = XARM_OK;
			break;
		}
		/* FALLTHROUGH */
	case XARM_ROOT_WRITE:
	case XARM_SESSION_WRITE:
		sc->xarm_refused++;
		break;
	case XARM_QUERY_PROTECTED:
		sep_xarm_reply(sc, tag, XARM_OK, 0, 1);
		device_printf(sc->dev, "xarm query protected: yes\n");
		return;
	case XARM_GET_OS_UUID:
		if (!sc->have_uuid) {
			status = XARM_UNAVAILABLE;
			break;
		}
		memcpy(in, sc->os_uuid, 16);
		status = XARM_OK;
		rlen = len;	/* echo the request's length (xarm.rs) */
		break;
	default:
		sc->xarm_other++;
		break;
	}
	sep_xarm_reply(sc, tag, status, rlen, 0);
	device_printf(sc->dev, "xarm %s (%#x) len %u args %02x %02x %02x: "
	    "%s%s, %u bytes\n", sep_xarm_opname(op), op, len,
	    XARM_ARG(msg, 0), XARM_ARG(msg, 1), XARM_ARG(msg, 2),
	    status == XARM_OK ? "ok" : status == XARM_UNAVAILABLE ?
	    "unavailable" : "failed", status == XARM_FAILED &&
	    (op == XARM_ROOT_WRITE || op == XARM_SESSION_WRITE ||
	    op == XARM_SESSION_DELETE) ? " (write refused: read-only)" : "",
	    rlen);
}

/*
 * A pnon reply: type = the transport status, data = the reply's length in
 * the out buffer. The reply header names no operation, so after a request
 * goes unanswered none is sent until its late answer comes (pnon.rs).
 */
static void
sep_pnon_reply(struct apple_sep_softc *sc, uint64_t msg)
{

	if (MSG_TAG(msg) == PNON_TAG && MSG_PARAM(msg) == 0) {
		if (sc->pnon_wait && !sc->pnon_done) {
			sc->pnon_status = MSG_TYPE(msg);
			sc->pnon_len = MSG_DATA(msg);
			sc->pnon_done = true;
			wakeup(&sc->pnon_wait);
			return;
		}
		if (sc->pnon_stray) {
			sc->pnon_stray = false;
			memset(sc->pout.va, XARM_POISON_OUT, sc->pout.size);
			device_printf(sc->dev, "pnon: late answer (status %u, "
			    "%u bytes)\n", MSG_TYPE(msg), MSG_DATA(msg));
			return;
		}
	}
	if (sc->other_msgs++ < 32)
		device_printf(sc->dev, "pnon: unexpected message %#jx\n",
		    (uintmax_t)msg);
}

/*
 * An sks reply: tag = the selector (reply bit 0x80), type = the sequence,
 * param = the transport status (signed), bits 48-63 = the response length
 * in the out buffer (sks.rs decode_sks).
 */
static void
sep_sks_reply(struct apple_sep_softc *sc, uint64_t msg)
{

	if (sc->sks_wait && !sc->sks_done &&
	    (MSG_TAG(msg) & ~SKS_REPLY_BIT) == SKS_PERFORM_OPERATION &&
	    MSG_TYPE(msg) == sc->sks_sent_seq) {
		sc->sks_status = (int8_t)MSG_PARAM(msg);
		sc->sks_len = (uint16_t)(msg >> 48);
		sc->sks_done = true;
		wakeup(&sc->sks_wait);
		return;
	}
	if (sc->other_msgs++ < 32)
		device_printf(sc->dev, "sks: unexpected message %#jx\n",
		    (uintmax_t)msg);
}

/* ---- Dispatch ---- */

static void
sep_dispatch(struct apple_sep_softc *sc, uint64_t msg)
{
	uint8_t ep = MSG_EP(msg), p;
	uint32_t d;

	sc->rx_count++;
	switch (ep) {
	case EP_DISCOVERY:
		p = MSG_PARAM(msg);
		d = MSG_DATA(msg);
		if (MSG_TYPE(msg) != DISC_NAME && MSG_TYPE(msg) != DISC_LAYOUT)
			break;
		if (!sc->ep_known[p]) {
			sc->ep_known[p] = 1;
			sc->nendpoints++;
		}
		if (MSG_TYPE(msg) == DISC_NAME) {
			sc->ep_name[p][0] = d >> 24;
			sc->ep_name[p][1] = d >> 16;
			sc->ep_name[p][2] = d >> 8;
			sc->ep_name[p][3] = d;
			sc->ep_name[p][4] = '\0';
		} else
			sc->ep_layout[p] = d;
		break;
	case EP_CONTROL:
		if (MSG_TYPE(msg) == CTL_REPLY)
			sep_control_reply(sc, msg);
		else if (sc->unsolicited++ < 32)
			device_printf(sc->dev, "unsolicited control %#jx\n",
			    (uintmax_t)msg);
		break;
	case EP_XARM:
		sep_xarm(sc, msg);
		break;
	case EP_PNON:
		sep_pnon_reply(sc, msg);
		break;
	case EP_SKS:
		sep_sks_reply(sc, msg);
		break;
	default:
		if (sc->other_msgs++ < 32)
			device_printf(sc->dev, "message on endpoint %#x (%s): "
			    "%#jx\n", ep, sc->ep_name[ep][0] != '\0' ?
			    sc->ep_name[ep] : "?", (uintmax_t)msg);
	}
}

static void
sep_process(struct apple_sep_softc *sc)
{
	uint64_t msg;

	mtx_assert(&sc->mtx, MA_OWNED);
	/* Also with the line: a miswired one must not strand messages. */
	sep_mbox_drain(sc);
	while (sc->ring_tail != sc->ring_head) {
		msg = sc->ring[sc->ring_tail];
		sc->ring_tail = (sc->ring_tail + 1) % RING;
		sep_dispatch(sc, msg);
	}
}

/* Sleep one settle tick while dispatching. */
static void
sep_tick(struct apple_sep_softc *sc)
{
	sbintime_t end = getsbinuptime() + SBT_1MS * SETTLE_MS;

	sep_process(sc);
	while (getsbinuptime() < end) {
		msleep_sbt(sc, &sc->mtx, 0, "septick", end, 0, C_ABSOLUTE);
		sep_process(sc);
	}
}

/* ---- Bring-up ---- */

static int
sep_dma_alloc(struct apple_sep_softc *sc, struct sep_dma *d, size_t size,
    int poison)
{
	int error;

	d->size = size;
	d->va = kmem_alloc_contig(size, M_WAITOK | M_ZERO, 0, ~(vm_paddr_t)0,
	    SEP_PAGE, 0, VM_MEMATTR_UNCACHEABLE);
	if (d->va == NULL)
		return (ENOMEM);
	if (poison >= 0)
		memset(d->va, poison, size);
	d->pa = pmap_kextract((vm_offset_t)d->va);
	error = apple_dart_fw_map(sc->fw, d->pa, size, &d->iova);
	if (error != 0) {
		kmem_free(d->va, size);
		d->va = NULL;
		return (error);
	}
	if ((d->iova & (SEP_PAGE - 1)) != 0 || (d->iova >> 12) > UINT32_MAX) {
		device_printf(sc->dev, "IOVA %#jx can't be sent\n",
		    (uintmax_t)d->iova);
		return (ERANGE);
	}
	return (0);
}

/* shmem.rs: {fourcc, u32 size, u64 offset} entries, regions from 0x4000. */
static void
sep_shmem_fill(struct apple_sep_softc *sc)
{
	uint8_t *t = sc->shmem.va;
	uint32_t off, size;

	/* Payloads first, then the entries (aurora's order). */
	off = SEP_PAGE;
	le32enc(t + off, 1);			/* CINP: one zero byte */
	size = SHMEM_CINP_SIZE;
	memcpy(t + 0x00, "CINP", 4);
	le32enc(t + 0x04, size);
	le64enc(t + 0x08, off);

	off += size;
	size = roundup2(sc->lpol_len + 4, SEP_PAGE);
	le32enc(t + off, sc->lpol_len);
	memcpy(t + off + 4, sc->lpol, sc->lpol_len);
	memcpy(t + 0x10, "OPLA", 4);
	le32enc(t + 0x14, size);
	le64enc(t + 0x18, off);

	off += size;
	size = roundup2(sc->ibot_len + 4, SEP_PAGE);
	le32enc(t + off, sc->ibot_len);
	memcpy(t + off + 4, sc->ibot, sc->ibot_len);
	memcpy(t + 0x20, "IPIS", 4);
	le32enc(t + 0x24, size);
	le64enc(t + 0x28, off);

	memcpy(t + 0x30, "llun", 4);		/* the terminator */
}

static int
sep_register(struct apple_sep_softc *sc)
{
	char buf[32], *prev;
	size_t need;
	int error;

	mtx_assert(&sc->mtx, MA_OWNED);
	need = SEP_PAGE + SHMEM_CINP_SIZE + roundup2(sc->lpol_len + 4,
	    SEP_PAGE) + roundup2(sc->ibot_len + 4, SEP_PAGE);
	if (need > SHMEM_SIZE) {
		sep_fail(sc, "manifests don't fit the shared-memory table");
		return (EFBIG);
	}
	prev = kern_getenv(SEP_KENV);
	if (prev != NULL) {
		freeenv(prev);
		sep_fail(sc, "already registered this boot: reboot to start "
		    "again");
		return (EBUSY);
	}

	mtx_unlock(&sc->mtx);
	/*
	 * iBoot leaves stream 0 translating with no table (J815: TCR 0x1,
	 * TTBR 0), and the enclave's own firmware doesn't use it: give it a
	 * 3-level table of ours (the window is at bit 40), as Linux's DART
	 * driver does for aurora. A locked DART (PROTECT) is refused.
	 */
	error = apple_dart_fw_attach_own(sc->dev, sc->node, 0, 3, &sc->fw);
	if (error == 0)
		error = sep_dma_alloc(sc, &sc->shmem, SHMEM_SIZE, -1);
	if (error == 0)
		error = sep_dma_alloc(sc, &sc->xin, OOL_SIZE, XARM_POISON_IN);
	if (error == 0)
		error = sep_dma_alloc(sc, &sc->xout, OOL_SIZE,
		    XARM_POISON_OUT);
	if (error == 0) {
		sep_shmem_fill(sc);
		error = sep_irq_setup(sc);
		if (error != 0) {
			device_printf(sc->dev, "no mailbox interrupt (%d): "
			    "polling\n", error);
			error = 0;
		}
	}
	mtx_lock(&sc->mtx);
	if (error != 0) {
		/* Mapped buffers stay: the DART may hold them (fw never
		 * rewrites a valid entry), and nothing was sent. */
		snprintf(sc->last_error, sizeof(sc->last_error),
		    "DART or buffers: error %d", error);
		sep_fail(sc, sc->last_error);
		return (error);
	}

	/* Anything left from the boot loader (m1n1's ROM RNG calls). */
	sep_mbox_drain(sc);
	while (sc->ring_tail != sc->ring_head) {
		device_printf(sc->dev, "stale message %#jx\n",
		    (uintmax_t)sc->ring[sc->ring_tail]);
		sc->ring_tail = (sc->ring_tail + 1) % RING;
	}

	snprintf(buf, sizeof(buf), "%#jx", (uintmax_t)sc->shmem.iova);
	if (kern_setenv(SEP_KENV, buf) != 0) {
		sep_fail(sc, "couldn't record the registration: not sent");
		return (EIO);
	}
	sc->registered = true;
	sc->phase = PHASE_ATTACH;
	device_printf(sc->dev, "registering shared memory at IOVA %#jx "
	    "(OPLA %zd, IPIS %zd bytes)\n", (uintmax_t)sc->shmem.iova,
	    sc->lpol_len, sc->ibot_len);
	error = sep_send(sc, MSG(EP_SHMEM, 0, SHMEM_SIZE >> 12, 0,
	    sc->shmem.iova >> 12));
	if (error != 0)
		sep_fail(sc, "registration message not sent");
	return (error);
}

static void
sep_print_endpoints(struct apple_sep_softc *sc, const char *what)
{
	struct sbuf *sb;
	int ep;

	sb = sbuf_new_auto();
	for (ep = 0; ep < 256; ep++)
		if (sc->ep_known[ep])
			sbuf_printf(sb, " %02x:%s", ep, sc->ep_name[ep][0] ?
			    sc->ep_name[ep] : "?");
	sbuf_finish(sb);
	device_printf(sc->dev, "%s: %d endpoints in %lu messages:%s\n", what,
	    sc->nendpoints, sc->rx_count, sbuf_data(sb));
	sbuf_delete(sb);
}

static void
sep_bringup(struct apple_sep_softc *sc)
{
	static const uint8_t nops[] = { 0x00, 0x01, 0xff };
	sbintime_t t0;
	uint32_t r;
	u_long last;
	int error, i, waited;

	mtx_assert(&sc->mtx, MA_OWNED);
	if (sep_register(sc) != 0)
		return;
	t0 = getsbinuptime();

	/* Attach: endpoints, then one quiet tick. */
	last = 0;
	for (waited = 0;; waited += SETTLE_MS) {
		sep_tick(sc);
		if (sc->dying)
			return;
		if (sc->nendpoints == 0) {
			if (waited >= FIRST_RESPONSE_MS) {
				snprintf(sc->last_error,
				    sizeof(sc->last_error), "%lu messages, "
				    "no endpoint advertised", sc->rx_count);
				sep_fail(sc, sc->last_error);
				return;
			}
			continue;
		}
		if (sc->rx_count != last) {
			last = sc->rx_count;
			continue;
		}
		break;
	}
	sep_print_endpoints(sc, "attach");

	/* aurora's control survey: results unused, part of the tested path */
	for (i = 0; i < nitems(nops); i++) {
		error = sep_control(sc, CTL_NOP, nops[i], 0, false, &r);
		device_printf(sc->dev, "NOP %#x: %s %#x\n", nops[i],
		    error == 0 ? "reply" : "no reply", error == 0 ? r : error);
	}
	error = sep_control(sc, CTL_SECMODE, 0, 0, false, &r);
	device_printf(sc->dev, "SECMODE: %s %#x\n", error == 0 ? "reply" :
	    "no reply", error == 0 ? r : error);

	/* xarm's buffers: in = host writes, out = SEP writes */
	error = sep_control(sc, CTL_OOL_IN_SIZE, EP_XARM, OOL_SIZE, false,
	    NULL);
	if (error == 0)
		error = sep_control(sc, CTL_OOL_IN_ADDR, EP_XARM,
		    sc->xin.iova >> 12, false, NULL);
	if (error == 0)
		error = sep_control(sc, CTL_OOL_OUT_SIZE, EP_XARM, OOL_SIZE,
		    false, NULL);
	if (error == 0)
		error = sep_control(sc, CTL_OOL_OUT_ADDR, EP_XARM,
		    sc->xout.iova >> 12, false, NULL);
	if (error != 0) {
		snprintf(sc->last_error, sizeof(sc->last_error),
		    "xarm buffer registration: error %d", error);
		sep_fail(sc, sc->last_error);
		return;
	}
	sc->xarm_ool = true;
	sc->phase = PHASE_EXCHANGE;
	if (sc->deferred_query >= 0) {
		sep_xarm_reply(sc, sc->deferred_query, XARM_OK, 0, 1);
		device_printf(sc->dev, "xarm query protected (deferred): "
		    "yes\n");
		sc->deferred_query = -1;
	}

	/* Exchange: until sks is advertised and traffic is quiet. */
	last = sc->rx_count;
	for (waited = 0;;) {
		sep_tick(sc);
		if (sc->dying)
			return;
		if (sc->rx_count != last) {
			last = sc->rx_count;
			waited = 0;
			continue;
		}
		if (sc->ep_known[EP_SKS])
			break;
		waited += SETTLE_MS;
		if (waited >= EXCHANGE_TIMEOUT_MS) {
			device_printf(sc->dev, "no sks after %d ms of quiet\n",
			    waited);
			break;
		}
	}
	sc->phase = PHASE_READY;
	device_printf(sc->dev, "ready in %ju ms\n",
	    (uintmax_t)((getsbinuptime() - t0) / SBT_1MS));
	sep_print_endpoints(sc, "ready");
}

static void
sep_thread(void *arg)
{
	struct apple_sep_softc *sc = arg;

	mtx_lock(&sc->mtx);
	sep_bringup(sc);
	/* Serve the enclave for the rest of the boot. */
	while (!sc->dying || sc->registered) {
		if (sc->irq != NULL && sc->irq_kill) {
			mtx_unlock(&sc->mtx);
			bus_teardown_intr(sc->dev, sc->irq, sc->irq_tag);
			bus_release_resource(sc->dev, SYS_RES_IRQ, 0, sc->irq);
			mtx_lock(&sc->mtx);
			sc->irq = NULL;
		}
		sep_process(sc);
		if (!sc->registered && sc->phase == PHASE_FAILED)
			break;
		msleep(sc, &sc->mtx, 0, "sepidle", sc->irq != NULL ? hz / 5 :
		    MAX(hz / 100, 1));
	}
	sc->td_done = true;
	wakeup(&sc->td_done);
	mtx_unlock(&sc->mtx);
	kthread_exit();
}

/* ---- Boot policy (pnon) ---- */

/*
 * The operations sent: libbootpolicy's getters (named from the calls in
 * its bootpolicy_get_* and _verify_ functions), a superset of aurora's
 * read set. Everything that stores, creates, updates, deletes, reverts,
 * sets or opens a nonce transaction is refused here: store_oic 0x1d,
 * linked-manifest create/delete 0x59/0x35, the LocalPolicy updates and
 * creates, MDM mode changes, kcos tokens, hibernation 0x40, debug 0x15.
 */
static bool
sep_pnon_op_ok(uint32_t op)
{

	switch (op) {
	case 0x0b: case 0x0c: case 0x0d:	/* proposed nonce digests */
	case 0x0e: case 0x0f: case 0x10:	/* blessed nonce digests */
	case 0x11:				/* security mode */
	case 0x26:				/* OIC */
	case 0x2d:				/* linked manifest tags */
	case 0x36:				/* booted LocalPolicy */
	case 0x3a:				/* MDM managed */
	case 0x3b: case 0x3c: case 0x4c:	/* bool/int/uuid tag */
	case 0x3d:				/* digest tag */
	case 0x3e:				/* current OS type */
	case 0x3f:				/* OS restrictions override */
	case 0x43:				/* pairing status */
	case 0x44:				/* verify pairing */
	case 0x47:				/* MDM DEP managed */
	case 0x5a:				/* linked manifest */
		return (true);
	default:
		return (false);
	}
}

/* The endpoint's buffers, once: 7 pages in, 5 out, as macOS (pnon.rs). */
static int
sep_pnon_setup(struct apple_sep_softc *sc)
{
	int error;

	sx_assert(&sc->pnon_lock, SA_XLOCKED);
	if (sc->pnon_ool)
		return (0);
	mtx_lock(&sc->mtx);
	if (sc->phase != PHASE_READY)
		error = ENXIO;
	else if (!sc->ep_known[EP_PNON] ||
	    strcmp(sc->ep_name[EP_PNON], "pnon") != 0 ||
	    sc->ep_layout[EP_PNON] != PNON_LAYOUT) {
		/* Other layouts are another version of the service. */
		device_printf(sc->dev, "pnon: endpoint %s layout %#x: not "
		    "the known one\n", sc->ep_name[EP_PNON],
		    sc->ep_layout[EP_PNON]);
		error = ENODEV;
	} else
		error = 0;
	mtx_unlock(&sc->mtx);
	if (error != 0)
		return (error);

	if (sc->pin.va == NULL) {
		error = sep_dma_alloc(sc, &sc->pin, PNON_IN_SIZE,
		    XARM_POISON_IN);
		if (error == 0)
			error = sep_dma_alloc(sc, &sc->pout, PNON_OUT_SIZE,
			    XARM_POISON_OUT);
		if (error != 0) {
			/* As sep_register: what's mapped stays. */
			sc->pin.va = sc->pout.va = NULL;
			device_printf(sc->dev, "pnon: buffers: error %d\n",
			    error);
			return (error);
		}
	}

	mtx_lock(&sc->mtx);
	error = sep_control(sc, CTL_OOL_IN_SIZE, EP_PNON, PNON_IN_SIZE, false,
	    NULL);
	if (error == 0)
		error = sep_control(sc, CTL_OOL_IN_ADDR, EP_PNON,
		    sc->pin.iova >> 12, false, NULL);
	if (error == 0)
		error = sep_control(sc, CTL_OOL_OUT_SIZE, EP_PNON,
		    PNON_OUT_SIZE, false, NULL);
	if (error == 0)
		error = sep_control(sc, CTL_OOL_OUT_ADDR, EP_PNON,
		    sc->pout.iova >> 12, false, NULL);
	if (error == 0)
		sc->pnon_ool = true;
	mtx_unlock(&sc->mtx);
	device_printf(sc->dev, "pnon: buffers %s (in %#x at %#jx, out %#x at "
	    "%#jx)\n", error == 0 ? "registered" : "NOT registered", PNON_IN_SIZE,
	    (uintmax_t)sc->pin.iova, PNON_OUT_SIZE, (uintmax_t)sc->pout.iova);
	return (error);
}

static int
sep_pnon(struct apple_sep_softc *sc, const uint8_t *req, size_t req_len,
    uint8_t *reply, size_t *reply_len, uint32_t *status)
{
	const uint8_t *o;
	sbintime_t deadline;
	uint32_t op;
	size_t len, room = *reply_len, i;
	int error, tries;

	*reply_len = 0;
	*status = 0;
	if (req_len < PNON_HDR || req_len > PNON_IN_SIZE ||
	    le32dec(req) != PNON_REQ_MAGIC)
		return (EINVAL);
	op = le32dec(req + 4);
	if (!sep_pnon_op_ok(op)) {
		if (atomic_fetchadd_long(&sc->pnon_refused, 1) < 32)
			device_printf(sc->dev, "pnon: operation %#x (%zu bytes) "
			    "refused: not a read\n", op, req_len);
		return (EPERM);
	}

	sx_xlock(&sc->pnon_lock);
	error = sep_pnon_setup(sc);
	if (error != 0) {
		sx_xunlock(&sc->pnon_lock);
		return (error);
	}
	mtx_lock(&sc->mtx);
	if (sc->pnon_stray) {
		error = EBUSY;
		goto out;
	}
	sc->pnon_calls++;
	/* The last answer must not be taken for this one's. */
	memset(sc->pout.va, XARM_POISON_OUT, sc->pout.size);
	memcpy(sc->pin.va, req, req_len);
	sc->pnon_wait = true;
	sc->pnon_done = false;
	error = sep_send(sc, MSG(EP_PNON, PNON_TAG, 0, 0, req_len));
	if (error != 0) {
		sc->pnon_wait = false;
		goto out;
	}
	deadline = getsbinuptime() + SBT_1MS * PNON_TIMEOUT_MS;
	while (!sc->pnon_done) {
		if (getsbinuptime() >= deadline) {
			sc->pnon_wait = false;
			sc->pnon_stray = true;
			device_printf(sc->dev, "pnon: operation %#x: no answer "
			    "in %d ms\n", op, PNON_TIMEOUT_MS);
			error = ETIMEDOUT;
			goto out;
		}
		msleep_sbt(&sc->pnon_wait, &sc->mtx, 0, "seppnon",
		    SBT_1MS * 20, 0, 0);
	}
	sc->pnon_wait = false;
	*status = sc->pnon_status;
	len = sc->pnon_len;
	if (*status != 0)
		goto log;
	if (len < PNON_HDR || len > PNON_OUT_SIZE) {
		error = EIO;
		goto log;
	}
	if (len > room) {
		error = EMSGSIZE;
		goto log;
	}
	/* The bytes may land after the message: wait for the poison to go. */
	o = sc->pout.va;
	for (tries = 0;; tries++) {
		for (i = 0; i < len && o[i] == XARM_POISON_OUT; i++)
			;
		if (i < len)
			break;
		if (tries >= 200) {
			error = EIO;
			goto log;
		}
		msleep_sbt(&tries, &sc->mtx, 0, "seppnonb", SBT_1MS, 0, 0);
	}
	rmb();
	if (le32dec(o) != PNON_REPLY_MAGIC) {
		error = EIO;
		goto log;
	}
	memcpy(reply, o, len);
	*reply_len = len;
log:
	device_printf(sc->dev, "pnon: operation %#x (%zu bytes): status %u, "
	    "%zu bytes, result %#x%s\n", op, req_len, *status, len,
	    *reply_len >= 8 ? le32dec(reply + 4) : 0,
	    error == 0 ? "" : error == EMSGSIZE ? " (no room)" : " (bad reply)");
	memset(sc->pout.va, XARM_POISON_OUT, sc->pout.size);
out:
	mtx_unlock(&sc->mtx);
	sx_xunlock(&sc->pnon_lock);
	return (error);
}

/* ---- Key store (sks) ---- */

/* One DER TLV with a short or 1-2 byte long length (der.rs take_tlv). */
static bool
sep_der_tlv(const uint8_t **p, size_t *left, uint8_t *tag,
    const uint8_t **val, size_t *len)
{
	const uint8_t *b = *p;
	size_t l, off;

	if (*left < 2)
		return (false);
	if (b[1] < 0x80) {
		l = b[1];
		off = 2;
	} else if (b[1] == 0x81 && *left >= 3) {
		l = b[2];
		off = 3;
	} else if (b[1] == 0x82 && *left >= 4) {
		l = (size_t)b[2] << 8 | b[3];
		off = 4;
	} else
		return (false);
	if (l > *left - off)
		return (false);
	*tag = b[0];
	*val = b + off;
	*len = l;
	*p = b + off + l;
	*left -= off + l;
	return (true);
}

/*
 * The operation a reference-key request names: its one "o" member, in a
 * well-formed SET OF SEQUENCE {UTF8String key, value} with nothing after.
 */
static bool
sep_sks_op_name(const uint8_t *der, size_t der_len, char *op, size_t oplen)
{
	const uint8_t *p = der, *set, *seq, *key, *val;
	size_t left = der_len, setlen, seqlen, keylen, vallen;
	uint8_t tag;
	bool found = false;

	if (!sep_der_tlv(&p, &left, &tag, &set, &setlen) || tag != 0x31 ||
	    left != 0)
		return (false);
	p = set;
	left = setlen;
	while (left > 0) {
		if (!sep_der_tlv(&p, &left, &tag, &seq, &seqlen) || tag != 0x30)
			return (false);
		if (!sep_der_tlv(&seq, &seqlen, &tag, &key, &keylen) ||
		    tag != 0x0c)
			return (false);
		if (!sep_der_tlv(&seq, &seqlen, &tag, &val, &vallen) ||
		    seqlen != 0)
			return (false);
		if (keylen != 1 || key[0] != 'o')
			continue;
		if (found || tag != 0x0c || vallen == 0 || vallen >= oplen)
			return (false);
		memcpy(op, val, vallen);
		op[vallen] = '\0';
		found = true;
	}
	return (found);
}

/* The endpoint's buffers, once: 0x8000 in, 0x4000 out (sep.rs). */
static int
sep_sks_setup(struct apple_sep_softc *sc)
{
	int error;

	sx_assert(&sc->sks_lock, SA_XLOCKED);
	if (sc->sks_ool)
		return (0);
	mtx_lock(&sc->mtx);
	if (sc->phase != PHASE_READY)
		error = ENXIO;
	else if (!sc->ep_known[EP_SKS] ||
	    strcmp(sc->ep_name[EP_SKS], "sks ") != 0 ||
	    sc->ep_layout[EP_SKS] != SKS_LAYOUT) {
		device_printf(sc->dev, "sks: endpoint %s layout %#x: not the "
		    "known one\n", sc->ep_name[EP_SKS], sc->ep_layout[EP_SKS]);
		error = ENODEV;
	} else
		error = 0;
	mtx_unlock(&sc->mtx);
	if (error != 0)
		return (error);

	if (sc->kin.va == NULL) {
		error = sep_dma_alloc(sc, &sc->kin, SKS_IN_SIZE, 0);
		if (error == 0)
			error = sep_dma_alloc(sc, &sc->kout, SKS_OUT_SIZE, 0);
		if (error != 0) {
			sc->kin.va = sc->kout.va = NULL;
			device_printf(sc->dev, "sks: buffers: error %d\n",
			    error);
			return (error);
		}
	}

	mtx_lock(&sc->mtx);
	error = sep_control(sc, CTL_OOL_IN_SIZE, EP_SKS, SKS_IN_SIZE, false,
	    NULL);
	if (error == 0)
		error = sep_control(sc, CTL_OOL_IN_ADDR, EP_SKS,
		    sc->kin.iova >> 12, false, NULL);
	if (error == 0)
		error = sep_control(sc, CTL_OOL_OUT_SIZE, EP_SKS, SKS_OUT_SIZE,
		    false, NULL);
	if (error == 0)
		error = sep_control(sc, CTL_OOL_OUT_ADDR, EP_SKS,
		    sc->kout.iova >> 12, false, NULL);
	if (error == 0)
		sc->sks_ool = true;
	mtx_unlock(&sc->mtx);
	device_printf(sc->dev, "sks: buffers %s (in %#x at %#jx, out %#x at "
	    "%#jx)\n", error == 0 ? "registered" : "NOT registered", SKS_IN_SIZE,
	    (uintmax_t)sc->kin.iova, SKS_OUT_SIZE, (uintmax_t)sc->kout.iova);
	return (error);
}

/*
 * PERFORM_OPERATION (refkey.rs sks_req_refkey): a version-1 request image
 * (u32 0x50, then the header: the first 16 bytes of SHA-256 over header
 * 0x10..0x48 and the body, version, boot-time timestamp in us, the rest
 * zero) whose body is u32 0, u64 client, i32 keybag, u32 envelope 2 and
 * the DER as a blob; the response image's body is i32 status and the DER
 * result as a blob.
 */
static int
sep_sks_perform(struct apple_sep_softc *sc, int32_t bag, const uint8_t *der,
    size_t der_len, uint8_t *result, size_t *result_len, int32_t *status)
{
	SHA256_CTX ctx;
	sbintime_t deadline;
	uint8_t digest[SHA256_DIGEST_LENGTH], *img, *h, *b, seq;
	const uint8_t *r, *body;
	size_t room = *result_len, body_len, img_len, rlen, hdr, blen, l;
	char op[16];
	int error, timeout_ms;

	*result_len = 0;
	*status = 0;
	if (der_len == 0 || der_len > APPLE_SEP_SKS_MAX_DER)
		return (EINVAL);
	if (!sep_sks_op_name(der, der_len, op, sizeof(op)))
		strlcpy(op, "?", sizeof(op));
	if (strcmp(op, "oskgp") != 0 || bag != -1) {
		if (atomic_fetchadd_long(&sc->sks_refused, 1) < 32)
			device_printf(sc->dev, "sks: operation \"%s\" on keybag "
			    "%d refused: not a read\n", op, bag);
		return (EPERM);
	}

	body_len = 4 + 8 + 4 + 4 + 4 + roundup2(der_len, 4);
	img_len = 4 + SKS_IMG_HDR + body_len;
	if (img_len > SKS_IN_SIZE)
		return (EFBIG);
	img = malloc(img_len, M_APPLESEP, M_WAITOK | M_ZERO);
	le32enc(img, SKS_IMG_HDR);
	h = img + 4;
	le32enc(h + 0x10, SKS_IMG_VERSION);
	le64enc(h + 0x14, sbttous(getsbinuptime()));
	b = h + SKS_IMG_HDR;
	le64enc(b + 4, SKS_CLIENT_ID);
	le32enc(b + 12, (uint32_t)bag);
	le32enc(b + 16, SKS_REFKEY_ENVELOPE);
	le32enc(b + 20, (uint32_t)der_len);
	memcpy(b + 24, der, der_len);
	SHA256_Init(&ctx);
	SHA256_Update(&ctx, h + 0x10, 0x48 - 0x10);
	SHA256_Update(&ctx, b, body_len);
	SHA256_Final(digest, &ctx);
	memcpy(h, digest, 16);

	sx_xlock(&sc->sks_lock);
	error = sep_sks_setup(sc);
	if (error != 0) {
		sx_xunlock(&sc->sks_lock);
		free(img, M_APPLESEP);
		return (error);
	}
	mtx_lock(&sc->mtx);
	if (sc->sks_wedged) {
		error = EBUSY;
		goto out;
	}
	sc->sks_calls++;
	memset(sc->kin.va, 0, SKS_IN_SIZE);
	memset(sc->kout.va, 0, SKS_OUT_SIZE);
	memcpy(sc->kin.va, img, img_len);
	seq = SKS_SEQ_MIN | (sc->sks_seq++ & ~SKS_SEQ_MIN);
	sc->sks_sent_seq = seq;
	sc->sks_wait = true;
	sc->sks_done = false;
	error = sep_send(sc, (uint64_t)EP_SKS |
	    (uint64_t)SKS_PERFORM_OPERATION << 8 | (uint64_t)seq << 16 |
	    (uint64_t)img_len << 48);
	if (error != 0) {
		sc->sks_wait = false;
		goto out;
	}
	timeout_ms = MIN(SKS_TIMEOUT_MS + SKS_TIMEOUT_PER_KIB_MS *
	    (int)(img_len / 1024), SKS_TIMEOUT_MAX_MS);
	deadline = getsbinuptime() + SBT_1MS * timeout_ms;
	while (!sc->sks_done) {
		if (getsbinuptime() >= deadline) {
			/* A late reply can't be told from the next one's. */
			sc->sks_wait = false;
			sc->sks_wedged = true;
			device_printf(sc->dev, "sks: \"%s\": no answer in %d ms; "
			    "the key store stays closed this boot\n", op,
			    timeout_ms);
			error = ETIMEDOUT;
			goto out;
		}
		msleep_sbt(&sc->sks_wait, &sc->mtx, 0, "sepsks", SBT_1MS * 20,
		    0, 0);
	}
	sc->sks_wait = false;
	rlen = sc->sks_len;
	if (sc->sks_status != 0) {
		*status = sc->sks_status;
		goto log;
	}
	rmb();
	r = sc->kout.va;
	if (rlen < 4 || rlen > SKS_OUT_SIZE || (hdr = le32dec(r)) < 0x14 ||
	    hdr > rlen - 4 - 4) {
		error = EIO;
		goto log;
	}
	body = r + 4 + hdr;
	blen = rlen - 4 - hdr;
	*status = (int32_t)le32dec(body);
	if (*status == 0 && blen >= 8) {
		l = le32dec(body + 4);
		if (l > blen - 8)
			error = EIO;
		else if (l > room)
			error = EMSGSIZE;
		else {
			memcpy(result, body + 8, l);
			*result_len = l;
		}
	}
log:
	device_printf(sc->dev, "sks: \"%s\" (image %zu bytes): transport %d, "
	    "%zu bytes back, status %d, result %zu bytes%s\n", op, img_len,
	    sc->sks_status, rlen, *status, *result_len, error == 0 ? "" :
	    error == EMSGSIZE ? " (no room)" : " (bad response)");
	memset(sc->kin.va, 0, SKS_IN_SIZE);
	memset(sc->kout.va, 0, SKS_OUT_SIZE);
out:
	mtx_unlock(&sc->mtx);
	sx_xunlock(&sc->sks_lock);
	free(img, M_APPLESEP);
	return (error);
}

/* The registered enclave's softc; registered means it can't detach. */
static struct apple_sep_softc *
sep_registered(void)
{
	struct apple_sep_softc *sc;
	devclass_t dc;
	device_t dev;

	bus_topo_lock();
	dc = devclass_find("apple_sep");
	dev = dc != NULL ? devclass_get_device(dc, 0) : NULL;
	sc = dev != NULL && device_is_attached(dev) ? device_get_softc(dev) :
	    NULL;
	if (sc != NULL && !sc->registered)
		sc = NULL;
	bus_topo_unlock();
	return (sc);
}

int
apple_sep_pnon_call(const void *req, size_t req_len, void *reply,
    size_t *reply_len, uint32_t *status)
{
	struct apple_sep_softc *sc = sep_registered();

	if (sc == NULL)
		return (ENXIO);
	return (sep_pnon(sc, req, req_len, reply, reply_len, status));
}

int
apple_sep_sks_op(int32_t bag, const void *der, size_t der_len, void *result,
    size_t *result_len, int32_t *status)
{
	struct apple_sep_softc *sc = sep_registered();

	if (sc == NULL)
		return (ENXIO);
	return (sep_sks_perform(sc, bag, der, der_len, result, result_len,
	    status));
}

/* ---- Device ---- */

static int
sep_ioctl(struct cdev *cdev, u_long cmd, caddr_t data, int fflag,
    struct thread *td)
{
	struct apple_sep_softc *sc = cdev->si_drv1;
	struct apple_sep_xart *x;
	struct apple_sep_entropy *e;
	struct apple_sep_pnon *p;
	struct apple_sep_sks_op *k;
	uint8_t *buf, *rbuf;
	uint32_t i, n;
	size_t room;
	int error;

	switch (cmd) {
	case APPLE_SEP_XART:
		x = (struct apple_sep_xart *)data;
		if (x->len != APPLE_SEP_XART_SIZE)
			return (EINVAL);
		buf = malloc(APPLE_SEP_XART_SIZE, M_APPLESEP, M_WAITOK);
		error = copyin(x->buf, buf, APPLE_SEP_XART_SIZE);
		mtx_lock(&sc->mtx);
		if (error == 0 && (sc->registered ||
		    (sc->td != NULL && !sc->td_done)))
			error = EBUSY;		/* fixed once started */
		if (error == 0)
			error = sep_xart_index(sc, buf);
		if (error == 0) {
			free(sc->xart, M_APPLESEP);
			sc->xart = buf;
			sc->xart_offset = x->offset;
			buf = NULL;
			device_printf(sc->dev, "xART snapshot from disk offset "
			    "%#jx\n", (uintmax_t)x->offset);
		}
		mtx_unlock(&sc->mtx);
		free(buf, M_APPLESEP);
		return (error);
	case APPLE_SEP_START:
		mtx_lock(&sc->mtx);
		if (sc->td != NULL && sc->td_done && !sc->registered)
			sc->td = NULL;		/* refused before sending: retry */
		if (sc->xart == NULL || sc->nrecs == 0)
			error = ENOENT;		/* no gigalocker snapshot */
		else if (sc->td != NULL)
			error = EBUSY;
		else {
			sc->phase = PHASE_IDLE;
			sc->td_done = false;
			error = kthread_add(sep_thread, sc, NULL, &sc->td, 0, 0,
			    "apple_sep");
		}
		mtx_unlock(&sc->mtx);
		return (error);
	case APPLE_SEP_ENTROPY:
		e = (struct apple_sep_entropy *)data;
		n = MIN(e->n, nitems(e->words));
		e->n = 0;
		sx_xlock(&sc->ent_lock);
		mtx_lock(&sc->mtx);
		error = sc->phase == PHASE_READY ? 0 : ENXIO;
		for (i = 0; error == 0 && i < n; i++) {
			error = sep_control(sc, CTL_GET_ENTROPY, 0, 0, true,
			    &e->words[i]);
			if (error == 0)
				e->n++;
		}
		mtx_unlock(&sc->mtx);
		sx_xunlock(&sc->ent_lock);
		return (e->n > 0 ? 0 : error);
	case APPLE_SEP_PNON:
		p = (struct apple_sep_pnon *)data;
		if (p->req_len < PNON_HDR || p->req_len > PNON_IN_SIZE)
			return (EINVAL);
		room = MIN(p->reply_len, PNON_OUT_SIZE);
		buf = malloc(p->req_len, M_APPLESEP, M_WAITOK);
		rbuf = malloc(PNON_OUT_SIZE, M_APPLESEP, M_WAITOK | M_ZERO);
		error = copyin(p->req, buf, p->req_len);
		if (error == 0)
			error = sep_pnon(sc, buf, p->req_len, rbuf, &room,
			    &p->status);
		if (error == 0 && room > 0)
			error = copyout(rbuf, p->reply, room);
		p->reply_len = error == 0 ? room : 0;
		free(buf, M_APPLESEP);
		free(rbuf, M_APPLESEP);
		return (error);
	case APPLE_SEP_SKS_OP:
		k = (struct apple_sep_sks_op *)data;
		if (k->der_len == 0 || k->der_len > APPLE_SEP_SKS_MAX_DER)
			return (EINVAL);
		room = MIN(k->result_len, APPLE_SEP_SKS_MAX_OUT);
		buf = malloc(k->der_len, M_APPLESEP, M_WAITOK);
		rbuf = malloc(APPLE_SEP_SKS_MAX_OUT, M_APPLESEP,
		    M_WAITOK | M_ZERO);
		error = copyin(k->der, buf, k->der_len);
		if (error == 0)
			error = sep_sks_perform(sc, k->bag, buf, k->der_len,
			    rbuf, &room, &k->status);
		if (error == 0 && room > 0)
			error = copyout(rbuf, k->result, room);
		k->result_len = error == 0 ? room : 0;
		free(buf, M_APPLESEP);
		free(rbuf, M_APPLESEP);
		return (error);
	default:
		return (ENOTTY);
	}
}

static struct cdevsw sep_cdevsw = {
	.d_version =	D_VERSION,
	.d_ioctl =	sep_ioctl,
	.d_name =	"apple_sep",
};

static int
sep_sysctl_phase(SYSCTL_HANDLER_ARGS)
{
	struct apple_sep_softc *sc = arg1;

	return (sysctl_handle_string(oidp,
	    __DECONST(char *, sep_phase_names[sc->phase]), 0, req));
}

static int
sep_sysctl_endpoints(SYSCTL_HANDLER_ARGS)
{
	struct apple_sep_softc *sc = arg1;
	struct sbuf sb;
	int ep, error;

	sbuf_new_for_sysctl(&sb, NULL, 128, req);
	mtx_lock(&sc->mtx);
	for (ep = 0; ep < 256; ep++)
		if (sc->ep_known[ep])
			sbuf_printf(&sb, "%s%02x:%s/%08x", sbuf_len(&sb) ?
			    " " : "", ep, sc->ep_name[ep][0] ?
			    sc->ep_name[ep] : "?", sc->ep_layout[ep]);
	mtx_unlock(&sc->mtx);
	error = sbuf_finish(&sb);
	sbuf_delete(&sb);
	return (error);
}

static int
apple_sep_probe(device_t dev)
{
	phandle_t root = OF_finddevice("/");

	/* The DT leaves the node disabled until a driver takes it. */
	if (!ofw_bus_is_compatible(dev, "apple,sep") ||
	    !ofw_bus_node_is_compatible(root, "apple,t8142"))
		return (ENXIO);
	device_set_desc(dev, "Apple Secure Enclave (read-only)");
	return (BUS_PROBE_DEFAULT);
}

static int
apple_sep_attach(device_t dev)
{
	struct apple_sep_softc *sc = device_get_softc(dev);
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid_list *tree;
	bus_addr_t pa;
	bus_size_t size;
	pcell_t xref;
	uint8_t *u, vuid[16];
	int error;

	sc->dev = dev;
	sc->node = ofw_bus_get_node(dev);
	sc->deferred_query = -1;
	sc->next_tag = 1;
	mtx_init(&sc->mtx, "apple_sep", NULL, MTX_DEF);
	sx_init(&sc->ent_lock, "apple_sep entropy");
	sx_init(&sc->pnon_lock, "apple_sep pnon");
	sx_init(&sc->sks_lock, "apple_sep sks");

	sc->lpol_len = OF_getprop_alloc(sc->node, "local-policy-manifest",
	    (void **)&sc->lpol);
	sc->ibot_len = OF_getprop_alloc(sc->node, "iboot-manifest",
	    (void **)&sc->ibot);
	if (sc->lpol_len <= 0 || sc->ibot_len <= 0) {
		/* A table without them burns the one registration. */
		device_printf(dev, "no boot manifests on the node\n");
		error = ENXIO;
		goto fail;
	}
	sc->have_uuid = sep_find_vuid(sc->lpol, sc->lpol_len, sc->os_uuid);
	if (sep_chosen_uuid(vuid)) {
		if (sc->have_uuid && memcmp(vuid, sc->os_uuid, 16) != 0)
			device_printf(dev, "/chosen/apfs-preboot-uuid differs "
			    "from the LocalPolicy's vuid: using the former\n");
		memcpy(sc->os_uuid, vuid, 16);
		sc->have_uuid = true;
	}
	if (sc->have_uuid) {
		u = sc->os_uuid;
		device_printf(dev, "OS identity "
		    "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-"
		    "%02x%02x%02x%02x%02x%02x\n", u[0], u[1], u[2], u[3], u[4],
		    u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13],
		    u[14], u[15]);
	} else
		device_printf(dev, "no OS identity: GET_OS_UUID will answer "
		    "unavailable\n");

	if (OF_getencprop(sc->node, "mboxes", &xref, sizeof(xref)) !=
	    sizeof(xref) || (sc->mbox_node = OF_node_from_xref(xref)) <= 0 ||
	    !ofw_bus_node_is_compatible(sc->mbox_node,
	    "apple,asc-mailbox-v4") ||
	    ofw_reg_to_paddr(sc->mbox_node, 0, &pa, &size, NULL) != 0) {
		device_printf(dev, "no ASC v4 mailbox\n");
		error = ENXIO;
		goto fail;
	}
	/* Mapped, not touched until APPLE_SEP_START. */
	sc->mbox = (vm_offset_t)pmap_mapdev(pa, size);
	sc->mbox_size = size;

	sc->cdev = make_dev(&sep_cdevsw, device_get_unit(dev), UID_ROOT,
	    GID_WHEEL, 0600, "apple_sep%d", device_get_unit(dev));
	sc->cdev->si_drv1 = sc;

	ctx = device_get_sysctl_ctx(dev);
	tree = SYSCTL_CHILDREN(device_get_sysctl_tree(dev));
	SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "phase", CTLTYPE_STRING |
	    CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0, sep_sysctl_phase, "A",
	    "bring-up phase");
	SYSCTL_ADD_PROC(ctx, tree, OID_AUTO, "endpoints", CTLTYPE_STRING |
	    CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0, sep_sysctl_endpoints, "A",
	    "advertised endpoints: id:name/layout");
	SYSCTL_ADD_STRING(ctx, tree, OID_AUTO, "last_error", CTLFLAG_RD,
	    sc->last_error, 0, "why the bring-up stopped");
	SYSCTL_ADD_INT(ctx, tree, OID_AUTO, "xart_records", CTLFLAG_RD,
	    &sc->nrecs, 0, "records in the gigalocker snapshot");
	SYSCTL_ADD_ULONG(ctx, tree, OID_AUTO, "rx", CTLFLAG_RD,
	    &sc->rx_count, "messages received");
	SYSCTL_ADD_ULONG(ctx, tree, OID_AUTO, "rx_drops", CTLFLAG_RD,
	    &sc->ring_drops, "messages lost to a full ring");
	SYSCTL_ADD_ULONG(ctx, tree, OID_AUTO, "irqs", CTLFLAG_RD,
	    &sc->irq_count, "mailbox interrupts");
	SYSCTL_ADD_ULONG(ctx, tree, OID_AUTO, "xarm_reads", CTLFLAG_RD,
	    &sc->xarm_reads, "xART reads served");
	SYSCTL_ADD_ULONG(ctx, tree, OID_AUTO, "xarm_refused", CTLFLAG_RD,
	    &sc->xarm_refused, "xART writes and deletes refused");
	SYSCTL_ADD_ULONG(ctx, tree, OID_AUTO, "xarm_other", CTLFLAG_RD,
	    &sc->xarm_other, "unknown xarm requests");
	SYSCTL_ADD_ULONG(ctx, tree, OID_AUTO, "pnon_calls", CTLFLAG_RD,
	    &sc->pnon_calls, "boot-policy requests sent");
	SYSCTL_ADD_ULONG(ctx, tree, OID_AUTO, "pnon_refused", CTLFLAG_RD,
	    &sc->pnon_refused, "boot-policy requests refused (not reads)");
	SYSCTL_ADD_ULONG(ctx, tree, OID_AUTO, "sks_calls", CTLFLAG_RD,
	    &sc->sks_calls, "key-store requests sent");
	SYSCTL_ADD_ULONG(ctx, tree, OID_AUTO, "sks_refused", CTLFLAG_RD,
	    &sc->sks_refused, "key-store requests refused (not reads)");
	return (0);

fail:
	OF_prop_free(sc->lpol);
	OF_prop_free(sc->ibot);
	sx_destroy(&sc->sks_lock);
	sx_destroy(&sc->pnon_lock);
	sx_destroy(&sc->ent_lock);
	mtx_destroy(&sc->mtx);
	return (error);
}

static int
apple_sep_detach(device_t dev)
{
	struct apple_sep_softc *sc = device_get_softc(dev);

	mtx_lock(&sc->mtx);
	if (sc->registered) {
		/* Its memory is the enclave's now, and it can't be told. */
		mtx_unlock(&sc->mtx);
		device_printf(dev, "registered with the enclave: staying\n");
		return (EBUSY);
	}
	sc->dying = true;
	wakeup(sc);
	while (sc->td != NULL && !sc->td_done)
		msleep(&sc->td_done, &sc->mtx, 0, "sepdie", 0);
	mtx_unlock(&sc->mtx);
	if (sc->irq != NULL) {
		bus_teardown_intr(dev, sc->irq, sc->irq_tag);
		bus_release_resource(dev, SYS_RES_IRQ, 0, sc->irq);
	}
	/* DART-mapped buffers of a failed start are leaked on purpose. */
	destroy_dev(sc->cdev);
	pmap_unmapdev((void *)sc->mbox, sc->mbox_size);
	free(sc->xart, M_APPLESEP);
	OF_prop_free(sc->lpol);
	OF_prop_free(sc->ibot);
	sx_destroy(&sc->sks_lock);
	sx_destroy(&sc->pnon_lock);
	sx_destroy(&sc->ent_lock);
	mtx_destroy(&sc->mtx);
	return (0);
}

static int
apple_sep_suspend(device_t dev)
{
	struct apple_sep_softc *sc = device_get_softc(dev);

	/* SLEEP isn't implemented: a sleep commit would reset the SoC. */
	return (sc->registered ? EBUSY : 0);
}

static device_method_t apple_sep_methods[] = {
	DEVMETHOD(device_probe,		apple_sep_probe),
	DEVMETHOD(device_attach,	apple_sep_attach),
	DEVMETHOD(device_detach,	apple_sep_detach),
	DEVMETHOD(device_suspend,	apple_sep_suspend),
	DEVMETHOD_END
};

static driver_t apple_sep_driver = {
	"apple_sep",
	apple_sep_methods,
	sizeof(struct apple_sep_softc),
};

DRIVER_MODULE(apple_sep, simplebus, apple_sep_driver, NULL, NULL);
MODULE_VERSION(apple_sep, 1);
