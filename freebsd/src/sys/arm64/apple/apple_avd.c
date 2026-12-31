/*-
 * SPDX-License-Identifier: MIT
 *
 * Apple Video Decoder (AVD), T8142 (M5): H.264, HEVC, VP9 and AV1.  Follows
 * aurora-silicon's Linux drivers/media/platform/apple/avd (avd-hw.c,
 * avd-regs.h, avd-backend-queue.c's wire format) and its open firmware for
 * the decoder's Cortex-M3, avd-fw (MIT), the build for "v5 tier 2"
 * (Hibiscus): /boot/firmware/apple/avd-fw-v5-t2.bin.
 *
 * What there is so far; the first three are tried at attach:
 * - the power domain on, the firmware copied to the Cortex-M3's code memory
 *   and started, and what it says of itself read back from its SRAM (the
 *   ABI, the instruction FIFOs and the engines of each codec);
 * - memory for the decoder (avd_mem): its three DART streams get tables of
 *   ours, empty but for what avd_mem_alloc() maps, at the same address in
 *   each, so that the decoder reaches that memory and no other;
 * - the queue (avd-fw's docs/queue.md): a job's descriptor goes into the
 *   SRAM and its address into mailbox 0; the firmware answers with the job's
 *   tag in mailbox 1 and an interrupt.  avd_queue_test() sends jobs with a
 *   codec that doesn't exist, which the firmware refuses before it touches
 *   the decoder;
 * - pictures: a codec file (avd/avd-hevc.c, avd-h264.c, avd-vp9.c or
 *   avd-av1.c, aurora's) turns the parameters of one into the decoder's
 *   program, which goes through a ring in the SRAM.  One picture at a time;
 * - programs: V4L2's stateless decoder interface (avd/avd_v4l2.c), and
 *   /dev/avd_test for tools/avd's test.
 * After a job that fails or doesn't end (a damaged stream), the firmware is
 * started again and the queue tried.  If that fails too the decoder is given
 * up until the module is loaded again, and memory it had is never given to
 * others.
 *
 * It isn't loaded at boot: kldload apple_avd.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/firmware.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/rman.h>
#include <sys/rwlock.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/taskqueue.h>
#include <sys/vmem.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_kern.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pageout.h>
#include <vm/vm_pager.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/ofw/ofw_subr.h>

#include <arm64/apple/apple_dart.h>
#include <arm64/apple/apple_pmgr.h>
#include <arm64/apple/avd/avd.h>
#include <arm64/apple/avd/avd-inst.h>
#include <arm64/apple/avd/avd_core.h>
#include <arm64/apple/avd/avd_test_ioctl.h>

#define	AVD_FIRMWARE		"apple/avd-fw-v5-t2.bin"

/* "mbox": the Cortex-M3's control and mailboxes (avd-regs.h) */
#define	AVD_RUN_CTRL		0x08
#define	  AVD_RUN_CTRL_RUN	0x01
#define	  AVD_RUN_CTRL_STOP	0x0e
#define	AVD_MBOX_IRQ_ENABLE	0x48
#define	AVD_MBOX_IRQ_CLR	0x4c
#define	  AVD_MBOX1_NOT_EMPTY	0x08
#define	AVD_MBOX0_STATUS	0x50	/* jobs to the firmware */
#define	AVD_MBOX0_SEND		0x54
#define	AVD_MBOX1_STATUS	0x5c	/* its answers */
#define	  AVD_MBOX_ENABLE	0x01
#define	  AVD_MBOX_EMPTY	0x20000
#define	AVD_MBOX1_RETRIEVE	0x64
#define	AVD_FLAG0_SET		0x90	/* 1 once the firmware is up */
#define	AVD_FLAG0_CLR		0x98

/* "sram": what the firmware publishes (avd-fw's queue-fw.c and pool.h) */
#define	AVD_INFO		0x7fc0	/* u32 [16] */
#define	AVD_INFO_MAGIC		0x41565131	/* "AVQ1" */
#define	AVD_INFO_VERSION	2
#define	AVD_POOL		0x7f80	/* u32 [8] */
#define	AVD_POOL_MAGIC		0x41564d32	/* "AVM2" */

/*
 * A job's descriptor, u32 [16] at AVD_RING + 64 * its slot.  The firmware
 * knows it by its address as the Cortex-M3 has it (info[4] is its SRAM's),
 * which is what goes into mailbox 0.  The answer: AVD_NOTIFY, the tag's
 * bits 15:4 and the slot.
 */
#define	AVD_RING		0x8000
#define	AVD_JOBS		16
#define	AVD_JOB_SIZE		64
enum {
	AVD_JOB_MAGIC, AVD_JOB_TAG, AVD_JOB_CODEC, AVD_JOB_VP,
	AVD_JOB_PROG_LO, AVD_JOB_PROG_HI, AVD_JOB_WORDS, AVD_JOB_KICK,
	AVD_JOB_STATE, AVD_JOB_STATUS, AVD_JOB_DONE_TAG, AVD_JOB_FLAGS,
	AVD_JOB_PP_EXTRA, AVD_JOB_PP_CONT,
	AVD_JOB_NWORDS = 16
};
#define	AVD_JOB_SUBMITTED	1	/* AVD_JOB_STATE */
#define	AVD_JOB_COMPLETE	2
#define	AVD_JOB_INVALID		1	/* AVD_JOB_STATUS */
#define	AVD_JOB_FLAG_SRAM	1	/* the program is in the SRAM's ring */
#define	AVD_NOTIFY_MASK		0xffff0000
#define	AVD_NOTIFY		0x54530000

/*
 * The ring of program words in the SRAM (at info[12], info[13] words long):
 * the words read so far (the firmware's count) and written (ours), which
 * run on past the ring's length.
 */
#define	AVD_RING_READ		(AVD_INFO + 0x38)
#define	AVD_RING_WRITTEN	(AVD_INFO + 0x3c)

/* "ctrl": where instruction FIFO n is, and the engines' interrupts */
#define	AVD_FIFO_IOVA_HI(n)	(0x20c + (n) * 4)
#define	AVD_FIFO_IOVA_LO(n)	(0x1d0 + (n) * 4)
#define	AVD_FIFO_MASK(n)	(0x248 + (n) * 4)
#define	AVD_FIFO_CACH(n)	(0x284 + (n) * 4)
#define	AVD_FIFO_XFER(n)	(0x2c0 + (n) * 4)
#define	AVD_VP_IRQ_MASK(vp)	(0x15c + (vp) * 4)
#define	  AVD_VP_IRQS		0x7
#define	AVD_PP_IRQ_MASK		0x190
#define	  AVD_PP_IRQS		0x5
#define	AVD_VP_STATUS(vp)	(0x1000 | (vp) << 8)	/* u32 [8] */

#define	AVD_BOOT_MS		10
#define	AVD_ANSWER_MS		500

/*
 * The decoder's addresses for its memory, on each of its streams: below
 * 4 GB, none at 0 (apple_dart.c has leaf tables for that many).
 */
#define	AVD_STREAMS		3
#define	AVD_IOVA_BASE		0x02000000ul
#define	AVD_IOVA_SIZE		0xfe000000ul
#define	AVD_PAGE_SIZE		16384
#define	AVD_MEM_MAX		(256ul << 20)
#define	AVD_RECLAIM		512	/* blocks (8 MB) a scan of memory */

/* The DART's (T8110) last error */
#define	AVD_DART_ERROR		0x100
#define	AVD_DART_ERROR_ADDR_LO	0x170
#define	AVD_DART_ERROR_ADDR_HI	0x174

#define	AVD_MAX_SLICES		600	/* H.265's most, level 6.2 */
#define	AVD_MAX_ENTRY_POINTS	(16 * 1024)
#define	AVD_MAX_DATA		(32u << 20)

enum { AVD_CODE, AVD_SRAM, AVD_MBOX, AVD_CTRL, AVD_NRES };
static const char *const avd_res_names[AVD_NRES] = {
	"code", "sram", "mbox", "ctrl",
};

struct apple_avd_softc {
	device_t	dev;
	struct resource	*res[AVD_NRES];
	int		rid[AVD_NRES];
	struct resource	*irq;		/* the mailboxes' (the second one) */
	int		irq_rid;
	void		*irq_cookie;
	struct apple_dart_fw *dart[AVD_STREAMS];
	uint32_t	hw_version;
	uint32_t	info[16];
	uint32_t	pool[8];

	struct mtx	mtx;		/* the jobs and the mailboxes */
	uint32_t	seq;		/* the next job's number */
	struct {
		uint32_t	tag;
		bool		busy;	/* the firmware's */
		uint32_t	status;	/* AVD_JOB_STATUS, once it isn't */
	} jobs[AVD_JOBS];
	bool		failed;		/* the firmware gave up */
	u_int		interrupts, strays;

	vmem_t		*iovas;
	vm_offset_t	dart_regs;	/* for its errors */
	struct avd_dev	avd;		/* the codec files' */
	struct sx	lock;		/* one picture at a time */
	uint32_t	ring_written;
	struct cdev	*cdev;
	u_int		opens;		/* under lock */
	bool		going;		/* detaching: no more opens */
	u_int		pictures, restarts;
	u_int		mems;		/* avd_mem there are (atomic) */

	/*
	 * The power (avd_power_get()): nothing of the decoder's or its DART's
	 * may be read or written without it, which stops the machine.
	 */
	struct sx	power_lock;
	u_int		power_users;
	bool		powered;
	bool		booted;		/* the firmware runs (also sc->lock) */
	bool		intr_ok;	/* under mtx */
	struct timeout_task power_task;
	u_int		power_ups;
	/*
	 * The DART's registers, which streams come and go with at any time:
	 * not while the domain is reset (avd_restart()), which has them
	 * answer nothing either, and one flush at a time, as the three
	 * streams have one register for it.  The last lock taken.
	 */
	struct sx	dart_lock;
	bool		dead;		/* not reset: no register any more */
	struct avd_v4l2	*v4l2;
};

MALLOC_DEFINE(M_APPLEAVD, "apple_avd", "Apple Video Decoder");

static const struct avd_variant avd_t8142 = {
	.quirks = AVD_QUIRK_HEVC_V5_HEADER | AVD_QUIRK_H264_MV_128,
	.fifo_slots = 15,
	.revision = 4,
};

static struct ofw_compat_data compat_data[] = {
	{ "apple,t8142-avd",	1 },
	{ NULL,			0 }
};

static void
avd_stop(struct apple_avd_softc *sc)
{

	bus_write_4(sc->res[AVD_MBOX], AVD_RUN_CTRL, AVD_RUN_CTRL_STOP);
	bus_write_4(sc->res[AVD_MBOX], AVD_FLAG0_CLR, 1);
	bus_write_4(sc->res[AVD_MBOX], AVD_MBOX_IRQ_ENABLE, 0);
	/* (read back: the writes have arrived when this returns) */
	(void)bus_read_4(sc->res[AVD_MBOX], AVD_RUN_CTRL);
}

/* The firmware into the code memory, a word at a time, and started. */
static int
avd_boot(struct apple_avd_softc *sc)
{
	const struct firmware *fw;
	const uint32_t *w;
	uint32_t flag;
	size_t i, n;
	int error, ms;

	/* (quietly: a module of that name is looked for first) */
	fw = firmware_get_flags(AVD_FIRMWARE, FIRMWARE_GET_NOWARN);
	if (fw == NULL) {
		device_printf(sc->dev, "no /boot/firmware/%s\n", AVD_FIRMWARE);
		return (ENOENT);
	}
	if (fw->datasize == 0 || fw->datasize % 4 != 0 ||
	    fw->datasize > rman_get_size(sc->res[AVD_CODE])) {
		device_printf(sc->dev, "%s: %zu bytes, the code memory has "
		    "%ju\n", AVD_FIRMWARE, fw->datasize,
		    (uintmax_t)rman_get_size(sc->res[AVD_CODE]));
		error = EINVAL;
		goto out;
	}
	w = fw->data;
	n = fw->datasize / 4;
	for (i = 0; i < n; i++)
		bus_write_4(sc->res[AVD_CODE], i * 4, w[i]);
	/* (not read back: aurora's driver never reads the code memory) */
	/* no signature left over from an earlier start */
	bus_write_4(sc->res[AVD_SRAM], AVD_INFO, 0);
	bus_write_4(sc->res[AVD_SRAM], AVD_POOL, 0);
	bus_barrier(sc->res[AVD_CODE], 0, fw->datasize,
	    BUS_SPACE_BARRIER_WRITE);

	bus_write_4(sc->res[AVD_MBOX], AVD_MBOX1_STATUS, AVD_MBOX_ENABLE);
	bus_write_4(sc->res[AVD_MBOX], AVD_MBOX_IRQ_ENABLE,
	    AVD_MBOX1_NOT_EMPTY);
	bus_write_4(sc->res[AVD_MBOX], AVD_RUN_CTRL, AVD_RUN_CTRL_RUN);
	for (ms = 0; ms < AVD_BOOT_MS; ms++) {
		flag = bus_read_4(sc->res[AVD_MBOX], AVD_FLAG0_SET);
		if (flag == 1)
			break;
		pause_sbt("avdboot", SBT_1MS, 0, C_PREL(1));
	}
	if (flag != 1) {
		device_printf(sc->dev, "the firmware didn't start (flag "
		    "%#x)\n", flag);
		error = ETIMEDOUT;
		goto out;
	}
	for (i = 0; i < nitems(sc->info); i++)
		sc->info[i] = bus_read_4(sc->res[AVD_SRAM], AVD_INFO + i * 4);
	for (i = 0; i < nitems(sc->pool); i++)
		sc->pool[i] = bus_read_4(sc->res[AVD_SRAM], AVD_POOL + i * 4);
	if (sc->info[0] != AVD_INFO_MAGIC || sc->info[1] != AVD_INFO_VERSION ||
	    sc->pool[0] != AVD_POOL_MAGIC) {
		device_printf(sc->dev, "the firmware is up but says %#x "
		    "version %u, %#x\n", sc->info[0], sc->info[1],
		    sc->pool[0]);
		error = ENXIO;
		goto out;
	}
	if (sc->info[2] != AVD_JOBS || sc->info[3] != AVD_JOB_SIZE ||
	    sc->info[5] != AVD_RING) {
		device_printf(sc->dev, "the firmware has %u jobs of %u bytes "
		    "at %#x\n", sc->info[2], sc->info[3], sc->info[5]);
		error = ENXIO;
		goto out;
	}
	/* the ring: its words end where the firmware's own state starts */
	if (sc->info[13] < 1024 || sc->info[12] % 4 != 0 ||
	    (uint64_t)sc->info[12] + sc->info[13] * 4ul > 0x6000 ||
	    sc->info[14] != 0 || sc->info[15] != 0 ||
	    sc->info[10] != avd_t8142.fifo_slots) {
		device_printf(sc->dev, "the firmware's ring is %u words at "
		    "%#x, with %u FIFOs\n", sc->info[13], sc->info[12],
		    sc->info[10]);
		error = ENXIO;
		goto out;
	}
	sc->ring_written = 0;
	bus_write_4(sc->res[AVD_MBOX], AVD_MBOX0_STATUS, AVD_MBOX_ENABLE);
	error = 0;
out:
	firmware_put(fw, FIRMWARE_UNLOAD);
	return (error);
}

/*
 * The decoder on, until avd_power_put(): its domain, and in it its DART's
 * streams with their tables, which a power-down loses the registers of.  The
 * firmware is started by who needs it (avd_decode()).
 */
static int
avd_power_get(struct apple_avd_softc *sc)
{
	int error, i;

	error = 0;
	sx_xlock(&sc->power_lock);
	if (!sc->powered) {
		error = apple_pmgr_set_domain(sc->dev, 0, true);
		for (i = 0; i < AVD_STREAMS && error == 0; i++)
			error = apple_dart_fw_restore(sc->dart[i]);
		if (error == 0) {
			sc->powered = true;
			sc->power_ups++;
			mtx_lock(&sc->mtx);
			sc->intr_ok = true;
			mtx_unlock(&sc->mtx);
		} else
			device_printf(sc->dev, "cannot power up: %d\n", error);
	}
	if (error == 0)
		sc->power_users++;
	sx_xunlock(&sc->power_lock);
	return (error);
}

static void
avd_power_put(struct apple_avd_softc *sc)
{

	sx_xlock(&sc->power_lock);
	MPASS(sc->power_users > 0);
	if (--sc->power_users == 0)
		taskqueue_enqueue_timeout(taskqueue_thread, &sc->power_task,
		    hz);
	sx_xunlock(&sc->power_lock);
}

/* Off, a second after the last use. */
static void
avd_power_off(void *arg, int pending __unused)
{
	struct apple_avd_softc *sc = arg;
	int error, i;

	sx_xlock(&sc->power_lock);
	if (sc->power_users != 0 || !sc->powered || sc->dead) {
		sx_xunlock(&sc->power_lock);
		return;
	}
	avd_stop(sc);
	sc->booted = false;
	/* an interrupt that is still on its way finds nothing to read */
	mtx_lock(&sc->mtx);
	sc->intr_ok = false;
	mtx_unlock(&sc->mtx);
	for (error = i = 0; i < AVD_STREAMS && error == 0; i++)
		error = apple_dart_fw_block(sc->dart[i]);
	if (error == 0)
		error = apple_pmgr_set_domain(sc->dev, 0, false);
	/* (it counts as off in any case: avd_power_get() sets it all up) */
	sc->powered = false;
	if (error != 0)
		device_printf(sc->dev, "cannot power down: %d\n", error);
	sx_xunlock(&sc->power_lock);
}

/*
 * n pages into m->obj and ma, zeroed, in blocks of the DART's pages, each
 * aligned and contiguous.  Write-combining, for a program's mappings too.
 *
 * With no such block free the kernel makes some, by a scan of all memory:
 * each is for as many as are still missing (up to AVD_RECLAIM).  By
 * vm_page_reclaim_contig(), two blocks a scan, a video's first frame took
 * five seconds once memory was fragmented.
 */
static int
avd_mem_pages(struct avd_mem *m, vm_page_t *ma, u_int n)
{
	const u_int block = AVD_PAGE_SIZE / PAGE_SIZE;
	vm_page_t p;
	u_int i, j, tries;

	VM_OBJECT_WLOCK(m->obj);
	for (i = 0; i < n; i += block) {
		tries = 0;
		while ((p = vm_page_alloc_contig(m->obj, i, VM_ALLOC_NORMAL |
		    VM_ALLOC_ZERO, block, 0, (1ul << 42) - 1, AVD_PAGE_SIZE, 0,
		    VM_MEMATTR_WRITE_COMBINING)) == NULL) {
			VM_OBJECT_WUNLOCK(m->obj);
			if (tries++ >= 3)
				return (ENOMEM);
			/* (a Mac's memory is one domain) */
			if (vm_page_reclaim_contig_domain_ext(0,
			    VM_ALLOC_NORMAL, block, 0, (1ul << 42) - 1,
			    AVD_PAGE_SIZE, 0, min((n - i) / block,
			    AVD_RECLAIM)) == ENOMEM)
				vm_wait(NULL);
			VM_OBJECT_WLOCK(m->obj);
		}
		for (j = 0; j < block; j++) {
			vm_page_valid(&p[j]);
			vm_page_xunbusy(&p[j]);
			ma[i + j] = &p[j];
		}
	}
	VM_OBJECT_WUNLOCK(m->obj);
	return (0);
}

/* The pages on each stream at m->iova, a contiguous run at a time. */
static int
avd_mem_map(struct apple_avd_softc *sc, struct avd_mem *m, vm_page_t *ma,
    u_int n)
{
	u_int i, len, start;
	int error;

	if ((error = avd_power_get(sc)) != 0)
		return (error);
	sx_xlock(&sc->dart_lock);
	if (sc->dead)
		error = ENXIO;
	for (start = 0; start < n && error == 0; start += len) {
		for (len = 1; start + len < n && len < atop(16 << 20) &&
		    VM_PAGE_TO_PHYS(ma[start + len]) ==
		    VM_PAGE_TO_PHYS(ma[start]) + ptoa(len); len++)
			;
		for (i = 0; i < AVD_STREAMS && error == 0; i++)
			error = apple_dart_fw_map_at(sc->dart[i], m->iova +
			    ptoa(start), VM_PAGE_TO_PHYS(ma[start]),
			    ptoa(len));
	}
	sx_xunlock(&sc->dart_lock);
	avd_power_put(sc);
	return (error);
}

/* size bytes the decoder can reach, zeroed; NULL if there is no memory. */
struct avd_mem *
avd_mem_alloc(void *arg, size_t size)
{
	struct apple_avd_softc *sc = arg;
	struct avd_mem *m;
	vm_page_t *ma;
	vmem_addr_t iova;
	u_int n;
	int error;

	if (size == 0 || size > AVD_MEM_MAX)
		return (NULL);
	size = roundup2(size, AVD_PAGE_SIZE);
	n = atop(size);
	/* (NOWAIT: what is needed may only come free with this stream) */
	if (vmem_alloc(sc->iovas, size, M_BESTFIT | M_NOWAIT, &iova) != 0) {
		device_printf(sc->dev, "no addresses left for %#zx bytes\n",
		    size);
		return (NULL);
	}
	m = malloc(sizeof(*m), M_APPLEAVD, M_WAITOK | M_ZERO);
	ma = mallocarray(n, sizeof(*ma), M_APPLEAVD, M_WAITOK);
	m->sc = sc;
	m->refs = 1;
	m->size = size;
	m->iova = iova;
	m->obj = vm_pager_allocate(OBJT_PHYS, NULL, size, VM_PROT_DEFAULT, 0,
	    NULL);
	if (avd_mem_pages(m, ma, n) != 0 ||
	    (m->va = (void *)kva_alloc(size)) == NULL) {
		vm_object_deallocate(m->obj);
		vmem_free(sc->iovas, iova, size);
		free(ma, M_APPLEAVD);
		free(m, M_APPLEAVD);
		return (NULL);
	}
	pmap_qenter((vm_offset_t)m->va, ma, n);
	/*
	 * Nothing of these pages stays in the CPU's caches: neither we nor
	 * the decoder see it there, but the GPU does, instead of the picture.
	 */
	cpu_dcache_wbinv_range(m->va, size);
	memset(m->va, 0, size);
	error = avd_mem_map(sc, m, ma, n);
	free(ma, M_APPLEAVD);
	atomic_add_int(&sc->mems, 1);
	if (error != 0) {
		/* (out of the DART's tables, most likely) */
		device_printf(sc->dev, "cannot map %#zx bytes: %d\n", size,
		    error);
		avd_mem_rele(m);
		return (NULL);
	}
	return (m);
}

void
avd_mem_hold(struct avd_mem *m)
{

	atomic_add_int(&m->refs, 1);
}

void
avd_mem_rele(struct avd_mem *m)
{
	struct apple_avd_softc *sc = m->sc;
	int error, i;

	if (atomic_fetchadd_int(&m->refs, -1) != 1)
		return;
	/* (ENOENT: a mapping that stopped half way) */
	error = avd_power_get(sc);
	if (error == 0) {
		sx_xlock(&sc->dart_lock);
		if (sc->dead)
			error = ENXIO;
		for (i = 0; i < AVD_STREAMS && !sc->dead; i++)
			if (apple_dart_fw_unmap(sc->dart[i], m->iova,
			    m->size) == EIO)
				error = EIO;
		sx_xunlock(&sc->dart_lock);
		avd_power_put(sc);
	}
	pmap_qremove((vm_offset_t)m->va, atop(m->size));
	kva_free((vm_offset_t)m->va, m->size);
	/* memory the decoder may still reach is never given to others */
	if (error != 0)
		device_printf(sc->dev, "%#zx bytes at %#jx kept: cannot "
		    "unmap\n", m->size, (uintmax_t)m->iova);
	else if (!sc->failed) {
		vm_object_deallocate(m->obj);
		vmem_free(sc->iovas, m->iova, m->size);
	}
	free(m, M_APPLEAVD);
	atomic_subtract_int(&sc->mems, 1);
}

/* The codec files' memory; their errors are negative. */
int
avd_buf_alloc(struct avd_dev *avd, struct avd_buf *buf, size_t size)
{

	avd_buf_free(avd, buf);
	buf->mem = avd_mem_alloc(avd->sc, size);
	if (buf->mem == NULL)
		return (-ENOMEM);
	buf->cpu = buf->mem->va;
	buf->addr = buf->mem->iova;
	buf->size = size;
	return (0);
}

void
avd_buf_free(struct avd_dev *avd, struct avd_buf *buf)
{

	if (buf->mem != NULL)
		avd_mem_rele(buf->mem);
	memset(buf, 0, sizeof(*buf));
}

/* ctx->job emptied, with room for that many segments (avd-drv.c's). */
int
avd_init_job(struct avd_ctx *ctx, enum avd_codec codec, size_t segments)
{
	struct avd_job *job = &ctx->job;
	size_t i;

	job->codec = codec;
	job->num = 0;
	job->overflow = false;
	if (segments > job->cap) {
		free(job->segments, M_APPLEAVD);
		job->segments = mallocarray(segments, sizeof(*job->segments),
		    M_APPLEAVD, M_WAITOK);
		job->cap = segments;
	}
	for (i = 0; i < segments; i++)
		job->segments[i].num = 0;
	job->max = segments;
	return (0);
}

static uint32_t
avd_job_read(struct apple_avd_softc *sc, u_int slot, u_int word)
{

	return (bus_read_4(sc->res[AVD_SRAM], AVD_RING + slot * AVD_JOB_SIZE +
	    word * 4));
}

/*
 * A job (its descriptor's words; the magic, the tag and the state are set
 * here) to the firmware in a free slot, *slotp.  EBUSY: no slot is free or
 * the mailbox is full, to be tried again.
 */
static int
avd_submit(struct apple_avd_softc *sc, uint32_t job[AVD_JOB_NWORDS],
    u_int *slotp)
{
	bus_size_t at;
	u_int i, slot;

	mtx_lock(&sc->mtx);
	if (sc->failed) {
		mtx_unlock(&sc->mtx);
		return (EIO);
	}
	for (slot = 0; slot < AVD_JOBS && sc->jobs[slot].busy; slot++)
		;
	if (slot == AVD_JOBS || (bus_read_4(sc->res[AVD_MBOX],
	    AVD_MBOX0_STATUS) & AVD_MBOX_EMPTY) == 0) {
		mtx_unlock(&sc->mtx);
		return (EBUSY);
	}
	job[AVD_JOB_MAGIC] = AVD_INFO_MAGIC;
	job[AVD_JOB_TAG] = sc->seq++ << 4 | slot;
	job[AVD_JOB_STATUS] = 0;
	job[AVD_JOB_DONE_TAG] = 0;
	job[AVD_JOB_STATE] = AVD_JOB_SUBMITTED;
	sc->jobs[slot].tag = job[AVD_JOB_TAG];
	sc->jobs[slot].busy = true;
	at = AVD_RING + slot * AVD_JOB_SIZE;
	for (i = 0; i < AVD_JOB_NWORDS; i++)
		if (i != AVD_JOB_STATE)
			bus_write_4(sc->res[AVD_SRAM], at + i * 4, job[i]);
	bus_write_4(sc->res[AVD_SRAM], at + AVD_JOB_STATE * 4,
	    job[AVD_JOB_STATE]);
	/* there, before the mailbox says so */
	(void)bus_read_4(sc->res[AVD_SRAM], at + AVD_JOB_STATE * 4);
	bus_barrier(sc->res[AVD_SRAM], at, AVD_JOB_SIZE,
	    BUS_SPACE_BARRIER_READ | BUS_SPACE_BARRIER_WRITE);
	bus_write_4(sc->res[AVD_MBOX], AVD_MBOX0_SEND, sc->info[4] + at);
	mtx_unlock(&sc->mtx);
	*slotp = slot;
	return (0);
}

/*
 * n program words into the ring, for the job just sent (avd_qfw_stream()).
 * Both counts run on, and word n is at n % the ring's length: as that
 * doesn't divide 2^32, the words of the lap in which the count wraps are
 * fewer.
 */
static int
avd_stream(struct apple_avd_softc *sc, const uint32_t *words, uint32_t n)
{
	const uint32_t len = sc->info[13];
	sbintime_t end;
	uint32_t chunk, done, i, pos, rd, skip, space, used;

	end = sbinuptime() + AVD_ANSWER_MS * SBT_1MS;
	for (done = 0; done < n; done += chunk) {
		chunk = 0;
		rd = bus_read_4(sc->res[AVD_SRAM], AVD_RING_READ);
		used = sc->ring_written - rd;
		if (used > len)
			return (EIO);
		space = len - used;
		if (rd > sc->ring_written) {
			skip = (len - (uint32_t)((1ul << 32) % len)) % len;
			space = space > skip ? space - skip : 0;
		}
		if (space == 0) {
			if (sbinuptime() > end)
				return (ETIMEDOUT);
			pause_sbt("avdring", 50 * SBT_1US, 0, C_PREL(1));
			continue;
		}
		pos = sc->ring_written % len;
		chunk = MIN(MIN(space, n - done), len - pos);
		chunk = MIN((uint64_t)chunk, (1ul << 32) - sc->ring_written);
		for (i = 0; i < chunk; i++)
			bus_write_4(sc->res[AVD_SRAM], sc->info[12] +
			    (pos + i) * 4, words[done + i]);
		sc->ring_written += chunk;
		/* the words, before the count that says they are there */
		wmb();
		bus_write_4(sc->res[AVD_SRAM], AVD_RING_WRITTEN,
		    sc->ring_written);
	}
	return (0);
}

/* The firmware's answers (an interrupt thread). */
static void
avd_intr(void *arg)
{
	struct apple_avd_softc *sc = arg;
	uint32_t word;
	u_int n, slot;

	mtx_lock(&sc->mtx);
	if (!sc->intr_ok) {
		mtx_unlock(&sc->mtx);
		return;
	}
	sc->interrupts++;
	/* (one answer a job at most, and one that it gave up) */
	for (n = 0; n <= AVD_JOBS; n++) {
		/*
		 * Cleared before the look at the status, so that an answer
		 * coming after it interrupts again.  An empty mailbox isn't
		 * read: it gives the last answer again.
		 */
		bus_write_4(sc->res[AVD_MBOX], AVD_MBOX_IRQ_CLR,
		    AVD_MBOX1_NOT_EMPTY);
		if (bus_read_4(sc->res[AVD_MBOX], AVD_MBOX1_STATUS) &
		    AVD_MBOX_EMPTY)
			break;
		word = bus_read_4(sc->res[AVD_MBOX], AVD_MBOX1_RETRIEVE);
		slot = word & 15;
		if ((word & AVD_NOTIFY_MASK) != AVD_NOTIFY) {
			device_printf(sc->dev, "the firmware gave up (%#x)\n",
			    word);
			sc->failed = true;
		} else if (!sc->jobs[slot].busy ||
		    ((sc->jobs[slot].tag ^ word) & 0xfff0) != 0 ||
		    avd_job_read(sc, slot, AVD_JOB_STATE) !=
		    AVD_JOB_COMPLETE ||
		    avd_job_read(sc, slot, AVD_JOB_DONE_TAG) !=
		    sc->jobs[slot].tag) {
			sc->strays++;
			continue;
		} else {
			sc->jobs[slot].status = avd_job_read(sc, slot,
			    AVD_JOB_STATUS);
			sc->jobs[slot].busy = false;
		}
		wakeup(sc->jobs);
	}
	mtx_unlock(&sc->mtx);
}

/* The job in slot done, its status in *statusp; ETIMEDOUT, EIO. */
static int
avd_wait(struct apple_avd_softc *sc, u_int slot, uint32_t *statusp)
{
	sbintime_t end;
	int error;

	end = sbinuptime() + AVD_ANSWER_MS * SBT_1MS;
	error = 0;
	mtx_lock(&sc->mtx);
	while (sc->jobs[slot].busy && !sc->failed && error == 0)
		error = msleep_sbt(sc->jobs, &sc->mtx, 0, "avdjob", end, 0,
		    C_ABSOLUTE);
	if (!sc->jobs[slot].busy) {
		*statusp = sc->jobs[slot].status;
		error = 0;
	} else
		error = sc->failed ? EIO : ETIMEDOUT;
	mtx_unlock(&sc->mtx);
	return (error);
}

/*
 * The queue tried: jobs whose codec doesn't exist, one at a time around the
 * slots' tags and then as many as fit at once.  The firmware's check of a
 * descriptor comes before anything it does to the decoder.
 */
static int
avd_queue_test(struct apple_avd_softc *sc)
{
	uint32_t job[AVD_JOB_NWORDS], status;
	u_int i, n, slot, slots[AVD_JOBS];
	int error, tries;

	n = 0;
	for (i = 0; i < 2 * AVD_JOBS; i++) {
		memset(job, 0, sizeof(job));
		job[AVD_JOB_CODEC] = 0xff;
		job[AVD_JOB_WORDS] = 1;
		job[AVD_JOB_KICK] = 1;
		job[AVD_JOB_FLAGS] = AVD_JOB_FLAG_SRAM;
		for (tries = 0; (error = avd_submit(sc, job, &slot)) == EBUSY &&
		    tries < 100; tries++)
			pause_sbt("avdbusy", SBT_1MS, 0, C_PREL(1));
		if (error != 0) {
			device_printf(sc->dev, "job %u: not sent: %d\n", i,
			    error);
			return (error);
		}
		slots[n++] = slot;
		/* (the first half alone, the second all at once) */
		if (i >= AVD_JOBS && n < AVD_JOBS)
			continue;
		while (n > 0) {
			status = ~0u;
			error = avd_wait(sc, slots[--n], &status);
			if (error != 0 || status != AVD_JOB_INVALID) {
				device_printf(sc->dev, "job in slot %u: error "
				    "%d, status %#x\n", slots[n], error,
				    status);
				return (error != 0 ? error : EIO);
			}
		}
	}
	return (0);
}

/*
 * What there is to say of a job that failed (not of each one: a damaged
 * stream has many), and the decoder reset (avd_pm_recover()): the engine that
 * had the picture stays stuck in it if only the firmware is started again.
 * Its memory is taken away first, so that nothing is being written then,
 * and given back after: the reset clears the DART too.
 *
 * A register of the decoder's or its DART's that is read or written during
 * the reset stops the machine.  Our caller has the decoder (sc->lock);
 * dart_lock keeps out the streams that map or unmap memory, and intr_ok an
 * interrupt that is still on its way.
 */
static void
avd_restart(struct apple_avd_softc *sc, u_int vp, int error, uint32_t status)
{
	static struct timeval said;
	uint32_t v[8];
	u_int i;

	if (!ratecheck(&said, &(const struct timeval){ .tv_sec = 10 }))
		goto restart;
	for (i = 0; i < nitems(v); i++)
		v[i] = bus_read_4(sc->res[AVD_CTRL], AVD_VP_STATUS(vp) + i * 4);
	device_printf(sc->dev, "the picture failed: error %d, status %#x; "
	    "ring %u of %u words read\n", error, status,
	    bus_read_4(sc->res[AVD_SRAM], AVD_RING_READ), sc->ring_written);
	device_printf(sc->dev, "engine %u: %08x %08x %08x %08x %08x %08x %08x "
	    "%08x\n", vp, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
	if (sc->dart_regs != 0) {
		v[0] = *(volatile uint32_t *)(sc->dart_regs + AVD_DART_ERROR);
		v[1] = *(volatile uint32_t *)(sc->dart_regs +
		    AVD_DART_ERROR_ADDR_LO);
		v[2] = *(volatile uint32_t *)(sc->dart_regs +
		    AVD_DART_ERROR_ADDR_HI);
		device_printf(sc->dev, "DART error %#x at %#x%08x\n", v[0],
		    v[2], v[1]);
	}
restart:
	sc->restarts++;
	avd_stop(sc);
	mtx_lock(&sc->mtx);
	for (i = 0; i < AVD_JOBS; i++)
		sc->jobs[i].busy = false;
	sc->failed = false;
	sc->intr_ok = false;
	mtx_unlock(&sc->mtx);
	sx_xlock(&sc->dart_lock);
	for (error = i = 0; i < AVD_STREAMS && error == 0; i++)
		error = apple_dart_fw_block(sc->dart[i]);
	if (error == 0) {
		/* what is under way runs into faults */
		pause_sbt("avdreset", 5 * SBT_1MS, 0, C_PREL(1));
		error = apple_pmgr_reset_domain(sc->dev, 0);
	}
	for (i = 0; i < AVD_STREAMS && error == 0; i++)
		error = apple_dart_fw_restore(sc->dart[i]);
	if (error != 0)
		sc->dead = true;
	sx_xunlock(&sc->dart_lock);
	if (error == 0) {
		mtx_lock(&sc->mtx);
		sc->intr_ok = true;
		mtx_unlock(&sc->mtx);
	}
	if (error == 0 && (error = avd_boot(sc)) == 0 &&
	    (error = avd_queue_test(sc)) == 0)
		return;
	device_printf(sc->dev, "not reset (%d): the decoder is given up\n",
	    error);
	mtx_lock(&sc->mtx);
	sc->failed = true;
	mtx_unlock(&sc->mtx);
	if (!sc->dead)
		avd_stop(sc);
}

/*
 * ctx->job, the program of a picture, run to its end: fifo is the memory
 * for the parsed picture, kicks how often the pixel stage is started (the
 * first time and that many less one).  sc->lock held, so all the slots are
 * free, and the first is taken: a program names its instruction FIFO, which
 * is its slot's.  (avd_open_build_program(), avd_qfw_submit().)
 */
static int
avd_run_job(struct apple_avd_softc *sc, struct avd_ctx *ctx, uint64_t fifo,
    uint32_t kicks)
{
	const struct avd_job *job = &ctx->job;
	uint32_t desc[AVD_JOB_NWORDS], cont, *prog, status;
	size_t i, j, n, words;
	u_int slot, vp;
	int error;

	sx_assert(&sc->lock, SA_XLOCKED);
	if (job->overflow || job->num >= job->max || kicks == 0 ||
	    kicks > 256 || job->codec > AVD_CODEC_AV1 ||
	    sc->pool[2 + job->codec] == 0)
		return (EINVAL);
	slot = 0;
	vp = ffs(sc->pool[2 + job->codec]) - 1;

	words = 1;
	for (i = 0; i <= job->num; i++)
		words += job->segments[i].num + (i != 0);
	prog = mallocarray(words, sizeof(*prog), M_APPLEAVD, M_WAITOK);
	n = 0;
	prog[n++] = AVD_OP_EXEC | AVD_OP_EXEC_FLAG_START_REV4(1) |
	    AVD_OP_EXEC_FIFO_IDX(slot);
	for (i = 0; i <= job->num; i++) {
		for (j = 0; j < job->segments[i].num; j++)
			prog[n++] = job->segments[i].instructions[j];
		if (i != 0)
			prog[n++] = AVD_OP_EXEC | AVD_OP_EXEC_FIFO_IDX(slot) |
			    AVD_OP_EXEC_FLAG_END(i == job->num);
	}
	MPASS(n == words);

	/* (t8122_configure_stream()) */
	bus_write_4(sc->res[AVD_CTRL], AVD_FIFO_IOVA_HI(slot), fifo >> 32);
	bus_write_4(sc->res[AVD_CTRL], AVD_FIFO_IOVA_LO(slot),
	    fifo & 0xffffffff);
	bus_write_4(sc->res[AVD_CTRL], AVD_FIFO_MASK(slot), 0);
	bus_write_4(sc->res[AVD_CTRL], AVD_FIFO_CACH(slot), 0);
	bus_write_4(sc->res[AVD_CTRL], AVD_FIFO_XFER(slot), 0);
	bus_write_4(sc->res[AVD_CTRL], AVD_VP_IRQ_MASK(vp), AVD_VP_IRQS |
	    bus_read_4(sc->res[AVD_CTRL], AVD_VP_IRQ_MASK(vp)));
	bus_write_4(sc->res[AVD_CTRL], AVD_PP_IRQ_MASK, AVD_PP_IRQS |
	    bus_read_4(sc->res[AVD_CTRL], AVD_PP_IRQ_MASK));

	cont = AVD_OP_EXEC | AVD_OP_EXEC_FIFO_IDX(slot) |
	    AVD_OP_EXEC_FIFO_MASK(avd_t8142.fifo_slots);
	memset(desc, 0, sizeof(desc));
	desc[AVD_JOB_CODEC] = job->codec;
	desc[AVD_JOB_VP] = vp;
	desc[AVD_JOB_PROG_LO] = sc->ring_written;
	desc[AVD_JOB_WORDS] = words;
	desc[AVD_JOB_KICK] = cont | AVD_OP_EXEC_FLAG_START_REV4(1);
	desc[AVD_JOB_FLAGS] = AVD_JOB_FLAG_SRAM;
	desc[AVD_JOB_PP_EXTRA] = kicks - 1;
	desc[AVD_JOB_PP_CONT] = kicks > 1 ? cont : 0;
	/* what the CPU wrote to the pictures' memory, before it is used */
	wmb();
	status = ~0u;
	error = avd_submit(sc, desc, &slot);
	if (error == 0) {
		MPASS(slot == 0);
		error = avd_stream(sc, prog, words);
		if (error == 0)
			error = avd_wait(sc, slot, &status);
		if (error != 0 || status != 0) {
			avd_restart(sc, vp, error, status);
			error = EIO;
		}
	}
	free(prog, M_APPLEAVD);
	return (error);
}

/* The memory tried: mapped on each stream where it should be, and gone. */
static int
avd_mem_test(struct apple_avd_softc *sc)
{
	struct avd_mem *m;
	vm_paddr_t pa;
	uint64_t iova;
	size_t off, size;
	int i;

	m = avd_mem_alloc(sc, 1 << 20);
	if (m == NULL)
		return (ENOMEM);
	iova = m->iova;
	size = m->size;
	for (i = 0; i < AVD_STREAMS; i++)
		for (off = 0; off < size; off += AVD_PAGE_SIZE)
			if (apple_dart_fw_lookup(sc->dart[i], iova + off,
			    AVD_PAGE_SIZE, &pa) != 0 ||
			    pa != vtophys((char *)m->va + off)) {
				device_printf(sc->dev, "stream %d: %#jx isn't "
				    "mapped\n", i, (uintmax_t)(iova + off));
				avd_mem_rele(m);
				return (EIO);
			}
	avd_mem_rele(m);
	for (i = 0; i < AVD_STREAMS; i++)
		if (apple_dart_fw_lookup(sc->dart[i], iova, AVD_PAGE_SIZE,
		    &pa) == 0) {
			device_printf(sc->dev, "stream %d: %#jx is still "
			    "mapped\n", i, (uintmax_t)iova);
			return (EIO);
		}
	return (0);
}

/*
 * The layout of a compressed picture, which the decoder keeps next to the
 * plain one and takes references from (fill_comp() of avd-drv.c, 4:2:0):
 * luma in tiles of 32x32 and chroma of 16x16, each followed by its tiles'
 * metadata.
 */
static void
avd_tiles(uint32_t w, uint32_t h, uint32_t bits, uint32_t dim,
    uint32_t meta_bytes, uint32_t *tiles, uint32_t *meta)
{
	uint32_t tw = howmany(w, dim), th = howmany(h, dim);

	*tiles = roundup2(tw * th * dim * dim * howmany(bits, 8), 16);
	*meta = roundup2(roundup_pow_of_two(tw) * roundup_pow_of_two(th) *
	    meta_bytes, 16);
}

static void
avd_fill_comp(struct avd_comp *comp, uint32_t w, uint32_t h, uint32_t depth)
{
	uint32_t uv, uv_meta, y, y_meta;

	avd_tiles(w, h, depth, 32, 32, &y, &y_meta);
	avd_tiles(w / 2, h / 2, depth * 2, 16, 8, &uv, &uv_meta);
	comp->offsets[0] = y;
	comp->offsets[1] = 0;
	comp->offsets[2] = y + y_meta + uv;
	comp->offsets[3] = y + y_meta;
	comp->size = y + y_meta + uv + uv_meta;
}

void
avd_ctx_format(struct avd_ctx *ctx, uint32_t cw, uint32_t ch, uint32_t dw,
    uint32_t dh, uint32_t depth)
{
	size_t plain, tail;

	ctx->coded_fmt.fmt.pix_mp.width = cw;
	ctx->coded_fmt.fmt.pix_mp.height = ch;
	ctx->decoded_fmt.fmt.pix_mp.width = dw;
	ctx->decoded_fmt.fmt.pix_mp.height = dh;
	ctx->decoded_fmt.fmt.pix_mp.plane_fmt[0].bytesperline =
	    dw * (depth > 8 ? 2 : 1);
	ctx->image_fmt = depth > 8 ? AVD_IMG_FMT_420_10BIT :
	    AVD_IMG_FMT_420_8BIT;
	ctx->decomp = true;
	plain = avd_ctx_plain(ctx);
	/* the plain picture, the compressed one, the codec's */
	avd_fill_comp(&ctx->comp, dw, dh, depth);
	ctx->comp.start_offset = plain;
	switch (ctx->codec) {
	case AVD_CODEC_HEVC:
		tail = avd_hevc_picture_tail(dw, dh);
		break;
	case AVD_CODEC_H264:
		tail = avd_h264_picture_tail(ctx, dw, dh);
		break;
	case AVD_CODEC_AV1:
		tail = avd_av1_picture_tail(dw, dh);
		break;
	default:
		tail = 0;
		break;
	}
	ctx->picture_size = roundup2(plain + ctx->comp.size, AVD_ALIGN) + tail;
	ctx->fifo_size = avd_fifo_size(cw, ch);
}

size_t
avd_ctx_plain(const struct avd_ctx *ctx)
{

	return ((size_t)ctx->decoded_fmt.fmt.pix_mp.plane_fmt[0].bytesperline *
	    ctx->decoded_fmt.fmt.pix_mp.height * 3 / 2);
}

/* p's program (the codec files' errors are negative). */
static int
avd_build(struct avd_ctx *ctx, struct avd_picture *p,
    struct avd_decoded_buffer *dst, dma_addr_t *fifo, uint32_t *kicks)
{
	int error;

	switch (ctx->codec) {
	case AVD_CODEC_HEVC:
		if (ctx->priv == NULL && avd_hevc_open(ctx) != 0)
			return (ENOMEM);
		return (-avd_hevc_build(ctx, &p->hevc, dst, fifo, kicks));
	case AVD_CODEC_H264:
		if (ctx->priv == NULL && (error = avd_h264_open(ctx)) != 0)
			return (-error);
		return (-avd_h264_build(ctx, &p->h264, dst, fifo, kicks));
	case AVD_CODEC_VP9:
		if (ctx->priv == NULL && (error = avd_vp9_open(ctx)) != 0)
			return (-error);
		return (-avd_vp9_build(ctx, &p->vp9, dst, fifo, kicks));
	case AVD_CODEC_AV1:
		if (ctx->priv == NULL && (error = avd_av1_open(ctx)) != 0)
			return (-error);
		return (-avd_av1_build(ctx, &p->av1, dst, fifo, kicks));
	default:
		return (EINVAL);
	}
}

void
avd_codec_close(struct avd_ctx *ctx)
{

	switch (ctx->codec) {
	case AVD_CODEC_HEVC:
		avd_hevc_close(ctx);
		break;
	case AVD_CODEC_H264:
		avd_h264_close(ctx);
		break;
	case AVD_CODEC_VP9:
		avd_vp9_close(ctx);
		break;
	case AVD_CODEC_AV1:
		avd_av1_close(ctx);
		break;
	default:
		break;
	}
}

int
avd_decode(void *arg, struct avd_ctx *ctx, struct avd_picture *p,
    struct avd_decoded_buffer *dst, uint32_t *usec)
{
	struct apple_avd_softc *sc = arg;
	dma_addr_t fifo;
	sbintime_t start;
	uint32_t kicks;
	int error;

	dst->valid = false;
	sx_xlock(&sc->lock);
	if (sc->failed) {
		sx_xunlock(&sc->lock);
		return (ENXIO);
	}
	error = avd_build(ctx, p, dst, &fifo, &kicks);
	if (error == 0) {
		if ((error = avd_power_get(sc)) == 0) {
			if (!sc->booted && (error = avd_boot(sc)) == 0)
				sc->booted = true;
			start = sbinuptime();
			if (error == 0)
				error = avd_run_job(sc, ctx, fifo, kicks);
			if (usec != NULL)
				*usec = (sbinuptime() - start) / SBT_1US;
			avd_power_put(sc);
		}
		if (ctx->codec == AVD_CODEC_HEVC)
			avd_hevc_finish(ctx, dst);
		else if (ctx->codec == AVD_CODEC_VP9)
			avd_vp9_finish(ctx, dst, error == 0);
		else if (ctx->codec == AVD_CODEC_AV1)
			avd_av1_finish(ctx, dst, error == 0);
	}
	if (error == 0) {
		sc->pictures++;
		dst->valid = true;
		rmb();
	}
	sx_xunlock(&sc->lock);
	return (error);
}

void
avd_picture_free(struct avd_picture *p)
{

	if (p == NULL)
		return;
	free(p->hevc.slices, M_APPLEAVD);
	free(p->hevc.entry_points, M_APPLEAVD);
	free(p->av1.tiles, M_APPLEAVD);
	free(p, M_APPLEAVD);
}

/* /dev/avd_test: see avd/avd_test_ioctl.h. */
struct avd_test {
	struct apple_avd_softc *sc;
	struct sx	lock;
	struct avd_ctx	ctx;
	bool		set;
	size_t		out_size;	/* of a plain picture */
};

static void
avd_test_dtor(void *arg)
{
	struct avd_test *t = arg;
	struct apple_avd_softc *sc = t->sc;
	int i;

	sx_xlock(&sc->lock);
	avd_codec_close(&t->ctx);
	for (i = 0; i < AVD_PICTURES; i++)
		avd_buf_free(&sc->avd, &t->ctx.pictures[i].mem);
	avd_buf_free(&sc->avd, &t->ctx.coded);
	free(t->ctx.job.segments, M_APPLEAVD);
	sc->opens--;
	sx_xunlock(&sc->lock);
	sx_destroy(&t->lock);
	free(t, M_APPLEAVD);
}

static int
avd_test_open(struct cdev *cdev, int flags __unused, int type __unused,
    struct thread *td __unused)
{
	struct apple_avd_softc *sc = cdev->si_drv1;
	struct avd_test *t;
	int error;

	t = malloc(sizeof(*t), M_APPLEAVD, M_WAITOK | M_ZERO);
	t->sc = sc;
	t->ctx.dev = &sc->avd;
	sx_xlock(&sc->lock);
	if (sc->going) {
		sx_xunlock(&sc->lock);
		free(t, M_APPLEAVD);
		return (ENXIO);
	}
	sc->opens++;
	sx_xunlock(&sc->lock);
	sx_init(&t->lock, "avd_test");
	error = devfs_set_cdevpriv(t, avd_test_dtor);
	if (error != 0)
		avd_test_dtor(t);
	return (error);
}

static int
avd_test_setup(struct avd_test *t, struct avd_test_setup *s)
{
	struct avd_ctx *ctx = &t->ctx;
	uint32_t h, w;

	if (t->set)
		return (EBUSY);
	if (s->width == 0 || s->width > 8192 || s->height == 0 ||
	    s->height > 8192 || (s->bit_depth != 8 && s->bit_depth != 10))
		return (EINVAL);
	w = roundup2(MAX(s->width, 64), 64);
	h = roundup2(MAX(s->height, 64), 16);
	avd_ctx_format(ctx, w, h, w, h, s->bit_depth);
	t->out_size = avd_ctx_plain(ctx);
	t->set = true;
	s->stride = ctx->decoded_fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
	s->rows = h;
	s->pictures = AVD_PICTURES;
	s->picture_size = t->out_size;
	return (0);
}

static int
avd_test_hevc(struct avd_test *t, struct avd_test_hevc *a)
{
	struct apple_avd_softc *sc = t->sc;
	struct avd_ctx *ctx = &t->ctx;
	struct avd_decoded_buffer *dst;
	struct avd_picture *pic;
	struct avd_hevc_picture *p;
	int error;

	if (!t->set)
		return (ENXIO);
	if (a->num_slices == 0 || a->num_slices > AVD_MAX_SLICES ||
	    a->num_entry_points > AVD_MAX_ENTRY_POINTS || a->data_size == 0 ||
	    a->data_size > AVD_MAX_DATA || a->picture >= AVD_PICTURES)
		return (EINVAL);
	pic = malloc(sizeof(*pic), M_APPLEAVD, M_WAITOK | M_ZERO);
	p = &pic->hevc;
	p->num_slices = a->num_slices;
	p->num_entry_points = a->num_entry_points;
	p->payload = a->data_size;
	p->slices = mallocarray(a->num_slices, sizeof(*p->slices), M_APPLEAVD,
	    M_WAITOK);
	p->entry_points = mallocarray(a->num_entry_points + 1,
	    sizeof(*p->entry_points), M_APPLEAVD, M_WAITOK);
	if ((error = copyin(a->sps, &p->sps, sizeof(p->sps))) != 0 ||
	    (error = copyin(a->pps, &p->pps, sizeof(p->pps))) != 0 ||
	    (error = copyin(a->decode, &p->decode, sizeof(p->decode))) != 0 ||
	    (error = copyin(a->scaling, &p->scaling,
	    sizeof(p->scaling))) != 0 ||
	    (error = copyin(a->slices, p->slices, a->num_slices *
	    sizeof(*p->slices))) != 0 ||
	    (error = copyin(a->entry_points, p->entry_points,
	    a->num_entry_points * sizeof(*p->entry_points))) != 0)
		goto out;

	dst = &ctx->pictures[a->picture];
	dst->valid = false;
	if (dst->mem.mem == NULL) {
		if (avd_buf_alloc(&sc->avd, &dst->mem,
		    ctx->picture_size) != 0) {
			error = ENOMEM;
			goto out;
		}
		dst->base.vb.vb2_buf.addr = dst->mem.addr;
		dst->base.vb.vb2_buf.size = dst->mem.size;
	}
	if (ctx->coded.size < a->data_size && avd_buf_alloc(&sc->avd,
	    &ctx->coded, roundup2(a->data_size, 1 << 20)) != 0) {
		error = ENOMEM;
		goto out;
	}
	if ((error = copyin(a->data, ctx->coded.cpu, a->data_size)) != 0)
		goto out;
	error = avd_decode(sc, ctx, pic, dst, &a->usec);
	if (error == 0 && a->out != NULL)
		error = copyout(dst->mem.cpu, a->out, t->out_size);
out:
	avd_picture_free(pic);
	return (error);
}

static int
avd_test_ioctl(struct cdev *cdev __unused, u_long cmd, caddr_t data,
    int flags __unused, struct thread *td __unused)
{
	struct avd_test *t;
	int error;

	if ((error = devfs_get_cdevpriv((void **)&t)) != 0)
		return (error);
	sx_xlock(&t->lock);
	switch (cmd) {
	case AVD_TEST_SETUP:
		error = avd_test_setup(t, (struct avd_test_setup *)data);
		break;
	case AVD_TEST_HEVC:
		error = avd_test_hevc(t, (struct avd_test_hevc *)data);
		break;
	default:
		error = ENOTTY;
		break;
	}
	sx_xunlock(&t->lock);
	return (error);
}

static struct cdevsw avd_test_cdevsw = {
	.d_version =	D_VERSION,
	.d_name =	"avd_test",
	.d_open =	avd_test_open,
	.d_ioctl =	avd_test_ioctl,
};

static int
apple_avd_probe(device_t dev)
{

	if (!ofw_bus_status_okay(dev) ||
	    ofw_bus_search_compatible(dev, compat_data)->ocd_data == 0)
		return (ENXIO);
	device_set_desc(dev, "Apple Video Decoder");
	return (BUS_PROBE_DEFAULT);
}

static void
avd_release(struct apple_avd_softc *sc)
{
	int i;

	if (sc->irq_cookie != NULL)
		bus_teardown_intr(sc->dev, sc->irq, sc->irq_cookie);
	if (sc->irq != NULL)
		bus_release_resource(sc->dev, SYS_RES_IRQ, sc->irq_rid,
		    sc->irq);
	for (i = 0; i < AVD_NRES; i++)
		if (sc->res[i] != NULL)
			bus_release_resource(sc->dev, SYS_RES_MEMORY,
			    sc->rid[i], sc->res[i]);
	/* (a decoder given up still has addresses) */
	if (sc->iovas != NULL && !sc->failed)
		vmem_destroy(sc->iovas);
	if (sc->dart_regs != 0)
		pmap_unmapdev((void *)sc->dart_regs, PAGE_SIZE);
	taskqueue_drain_timeout(taskqueue_thread, &sc->power_task);
	sx_destroy(&sc->dart_lock);
	sx_destroy(&sc->power_lock);
	sx_destroy(&sc->lock);
	mtx_destroy(&sc->mtx);
}

/* The DART's registers, only to say its last error. */
static void
avd_map_dart(struct apple_avd_softc *sc)
{
	pcell_t *cells;
	bus_addr_t pa;
	bus_size_t size;
	ssize_t n;

	n = OF_getencprop_alloc_multi(ofw_bus_get_node(sc->dev), "iommus",
	    sizeof(*cells), (void **)&cells);
	if (n <= 0)
		return;
	if (ofw_reg_to_paddr(OF_node_from_xref(cells[0]), 0, &pa, &size,
	    NULL) == 0)
		sc->dart_regs = (vm_offset_t)pmap_mapdev(pa, PAGE_SIZE);
	OF_prop_free(cells);
}

static int
apple_avd_attach(device_t dev)
{
	struct apple_avd_softc *sc = device_get_softc(dev);
	struct sysctl_ctx_list *ctx = device_get_sysctl_ctx(dev);
	struct sysctl_oid_list *top =
	    SYSCTL_CHILDREN(device_get_sysctl_tree(dev));
	int error, i;

	sc->dev = dev;
	/* before any register: a read with the power off stops the machine */
	if ((error = apple_pmgr_power_on(dev)) != 0) {
		device_printf(dev, "cannot power on: %d\n", error);
		return (ENXIO);
	}
	mtx_init(&sc->mtx, "apple_avd", NULL, MTX_DEF);
	sx_init(&sc->lock, "apple_avd pictures");
	sx_init(&sc->power_lock, "apple_avd power");
	sx_init(&sc->dart_lock, "apple_avd DART");
	TIMEOUT_TASK_INIT(taskqueue_thread, &sc->power_task, 0,
	    avd_power_off, sc);
	/* on, and used by us until the end of this */
	sc->power_users = 1;
	sc->powered = true;
	sc->intr_ok = true;
	sc->avd.dev = dev;
	sc->avd.variant = &avd_t8142;
	sc->avd.sc = sc;
	for (i = 0; i < AVD_NRES; i++) {
		if (ofw_bus_find_string_index(ofw_bus_get_node(dev),
		    "reg-names", avd_res_names[i], &sc->rid[i]) != 0 ||
		    (sc->res[i] = bus_alloc_resource_any(dev, SYS_RES_MEMORY,
		    &sc->rid[i], RF_ACTIVE)) == NULL) {
			device_printf(dev, "no \"%s\" registers\n",
			    avd_res_names[i]);
			avd_release(sc);
			return (ENXIO);
		}
	}
	sc->hw_version = bus_read_4(sc->res[AVD_CTRL], 0);
	device_printf(dev, "hardware version %#x\n", sc->hw_version);

	/* no interrupt until avd_boot() asks for the mailbox's */
	avd_stop(sc);
	sc->irq_rid = 1;
	sc->irq = bus_alloc_resource_any(dev, SYS_RES_IRQ, &sc->irq_rid,
	    RF_ACTIVE);
	if (sc->irq == NULL || bus_setup_intr(dev, sc->irq, INTR_TYPE_MISC |
	    INTR_MPSAFE, NULL, avd_intr, sc, &sc->irq_cookie) != 0) {
		device_printf(dev, "no interrupt\n");
		error = ENXIO;
		goto fail;
	}
	/* (tables of 2 levels: 64 GB of addresses) */
	for (i = 0; i < AVD_STREAMS; i++)
		if ((error = apple_dart_fw_attach_window(dev,
		    ofw_bus_get_node(dev), i, 2, AVD_IOVA_BASE, AVD_IOVA_SIZE,
		    &sc->dart[i])) != 0) {
			device_printf(dev, "DART stream %d: %d\n", i, error);
			goto fail;
		}
	avd_map_dart(sc);
	sc->iovas = vmem_create("apple_avd", AVD_IOVA_BASE, AVD_IOVA_SIZE,
	    AVD_PAGE_SIZE, 0, M_WAITOK);
	if ((error = avd_mem_test(sc)) != 0)
		goto fail;
	error = avd_boot(sc);
	if (error == 0)
		error = avd_queue_test(sc);
	if (error != 0) {
		avd_stop(sc);
fail:
		avd_release(sc);
		return (error);
	}
	sc->booted = true;
	device_printf(dev, "firmware ABI %u: %u frames queued, %u instruction "
	    "FIFOs, features %#x; engines HEVC %d, H.264 %d, VP9 %d, AV1 %d\n",
	    sc->info[1], sc->info[2], sc->info[10], sc->info[11],
	    bitcount32(sc->pool[2]), bitcount32(sc->pool[3]),
	    bitcount32(sc->pool[4]), bitcount32(sc->pool[5]));
	SYSCTL_ADD_U32(ctx, top, OID_AUTO, "hw_version", CTLFLAG_RD,
	    &sc->hw_version, 0, "The hardware's version");
	SYSCTL_ADD_UINT(ctx, top, OID_AUTO, "pictures", CTLFLAG_RD,
	    &sc->pictures, 0, "Pictures decoded");
	SYSCTL_ADD_BOOL(ctx, top, OID_AUTO, "failed", CTLFLAG_RD,
	    &sc->failed, 0, "The decoder was given up");
	SYSCTL_ADD_UINT(ctx, top, OID_AUTO, "restarts", CTLFLAG_RD,
	    &sc->restarts, 0, "Starts of the firmware after a failed picture");
	SYSCTL_ADD_UINT(ctx, top, OID_AUTO, "buffers", CTLFLAG_RD,
	    &sc->mems, 0, "Buffers mapped for the decoder");
	SYSCTL_ADD_BOOL(ctx, top, OID_AUTO, "powered", CTLFLAG_RD,
	    &sc->powered, 0, "The decoder's power is on");
	SYSCTL_ADD_UINT(ctx, top, OID_AUTO, "power_ups", CTLFLAG_RD,
	    &sc->power_ups, 0, "Times the decoder was powered up again");
	sc->cdev = make_dev(&avd_test_cdevsw, 0, UID_ROOT, GID_WHEEL, 0600,
	    "avd_test");
	sc->cdev->si_drv1 = sc;
	if (avd_v4l2_attach(dev, sc, &sc->avd, &sc->v4l2) != 0)
		device_printf(dev, "no video device\n");
	avd_power_put(sc);
	return (0);
}

static int
apple_avd_detach(device_t dev)
{
	struct apple_avd_softc *sc = device_get_softc(dev);

	int error;

	/* (a dma-buf that is still somewhere holds its buffer) */
	sx_xlock(&sc->lock);
	if (sc->opens != 0 || sc->mems != 0) {
		sx_xunlock(&sc->lock);
		return (EBUSY);
	}
	/* (attaching again would read its registers) */
	if (sc->dead) {
		sx_xunlock(&sc->lock);
		device_printf(dev, "not reset: here until a restart\n");
		return (EBUSY);
	}
	sc->going = true;
	sx_xunlock(&sc->lock);
	if (sc->v4l2 != NULL && (error = avd_v4l2_detach(sc->v4l2)) != 0) {
		sc->going = false;
		return (error);
	}
	destroy_dev(sc->cdev);
	/*
	 * The power stays on, with the streams set up: the next attach looks
	 * for their tables in the DART's registers.
	 */
	if (avd_power_get(sc) == 0)
		avd_stop(sc);
	avd_release(sc);
	return (0);
}

static device_method_t apple_avd_methods[] = {
	DEVMETHOD(device_probe,		apple_avd_probe),
	DEVMETHOD(device_attach,	apple_avd_attach),
	DEVMETHOD(device_detach,	apple_avd_detach),
	DEVMETHOD_END
};

static driver_t apple_avd_driver = {
	"apple_avd",
	apple_avd_methods,
	sizeof(struct apple_avd_softc),
};

DRIVER_MODULE(apple_avd, simplebus, apple_avd_driver, 0, 0);
MODULE_DEPEND(apple_avd, firmware, 1, 1, 1);
MODULE_VERSION(apple_avd, 1);
