/*-
 * SPDX-License-Identifier: MIT
 *
 * Apple Video Decoder (AVD), T8142 (M5): H.264, HEVC, VP9 and AV1.  Follows
 * aurora-silicon's Linux drivers/media/platform/apple/avd (avd-hw.c,
 * avd-regs.h, avd-backend-queue.c's wire format) and its open firmware for
 * the decoder's Cortex-M3, avd-fw (MIT), the build for "v5 tier 2"
 * (Hibiscus): /boot/firmware/apple/avd-fw-v5-t2.bin.
 *
 * So far it only brings the decoder up: its power domain on, the firmware
 * copied to the Cortex-M3's code memory and started, and what the firmware
 * says of itself read back from its SRAM (the ABI, the instruction FIFOs and
 * the engines of each codec).  Then the Cortex-M3 is stopped again.  Nothing
 * is mapped in the decoder's DART and nothing is decoded: the decoder can't
 * reach memory.
 *
 * It isn't loaded at boot: kldload apple_avd.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/firmware.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/rman.h>
#include <sys/sysctl.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include <arm64/apple/apple_pmgr.h>

#define	AVD_FIRMWARE		"apple/avd-fw-v5-t2.bin"

/* "mbox": the Cortex-M3's control and mailboxes (avd-regs.h) */
#define	AVD_RUN_CTRL		0x08
#define	  AVD_RUN_CTRL_RUN	0x01
#define	  AVD_RUN_CTRL_STOP	0x0e
#define	AVD_MBOX_IRQ_ENABLE	0x48
#define	AVD_FLAG0_SET		0x90	/* 1 once the firmware is up */
#define	AVD_FLAG0_CLR		0x98

/* "sram": what the firmware publishes (avd-fw's queue-fw.c and pool.h) */
#define	AVD_INFO		0x7fc0	/* u32 [16] */
#define	AVD_INFO_MAGIC		0x41565131	/* "AVQ1" */
#define	AVD_INFO_VERSION	2
#define	AVD_POOL		0x7f80	/* u32 [8] */
#define	AVD_POOL_MAGIC		0x41564d32	/* "AVM2" */

#define	AVD_BOOT_MS		10

enum { AVD_CODE, AVD_SRAM, AVD_MBOX, AVD_CTRL, AVD_NRES };
static const char *const avd_res_names[AVD_NRES] = {
	"code", "sram", "mbox", "ctrl",
};

struct apple_avd_softc {
	device_t	dev;
	struct resource	*res[AVD_NRES];
	int		rid[AVD_NRES];
	uint32_t	hw_version;
	uint32_t	info[16];
	uint32_t	pool[8];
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

	fw = firmware_get(AVD_FIRMWARE);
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
	error = 0;
out:
	firmware_put(fw, FIRMWARE_UNLOAD);
	return (error);
}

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

	for (i = 0; i < AVD_NRES; i++)
		if (sc->res[i] != NULL)
			bus_release_resource(sc->dev, SYS_RES_MEMORY,
			    sc->rid[i], sc->res[i]);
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

	error = avd_boot(sc);
	avd_stop(sc);
	if (error != 0) {
		avd_release(sc);
		return (error);
	}
	device_printf(dev, "firmware ABI %u: %u frames queued, %u instruction "
	    "FIFOs, features %#x; engines HEVC %d, H.264 %d, VP9 %d, AV1 %d\n",
	    sc->info[1], sc->info[2], sc->info[10], sc->info[11],
	    bitcount32(sc->pool[2]), bitcount32(sc->pool[3]),
	    bitcount32(sc->pool[4]), bitcount32(sc->pool[5]));
	SYSCTL_ADD_U32(ctx, top, OID_AUTO, "hw_version", CTLFLAG_RD,
	    &sc->hw_version, 0, "The hardware's version");
	return (0);
}

static int
apple_avd_detach(device_t dev)
{
	struct apple_avd_softc *sc = device_get_softc(dev);

	/* (stopped since attach; the power stays on) */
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
