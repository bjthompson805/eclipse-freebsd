/*
 * drmtest: a Darwin process on agxdrm through darwin.ko's DRM pass-through
 * (darwin_ioctl.c): opening the render node, the core DRM ioctls, the asahi
 * ones our Metal driver uses, and mapping a buffer object.
 *
 * Also libdrm's own wrappers (the Mach-O libdrm in /compat/darling/usr/lib/
 * native, Darling's build-native-libs.sh), as the asahi driver calls them.
 *
 * Build: sh drmtest.sh
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "drm.h"
#include "asahi_drm.h"
#include <xf86drm.h>

static int passed, failed;

static void
check(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (ok)
		passed++;
	else
		failed++;
}

int
main(void)
{
	int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	check(fd >= 0, "open /dev/dri/renderD128");
	if (fd < 0) {
		printf("open: %s\n", strerror(errno));
		return 1;
	}

	/* core: DRM_IOCTL_VERSION, the driver's name */
	char name[64] = {0};
	struct drm_version v = {.name = name, .name_len = sizeof(name) - 1};
	int r = ioctl(fd, DRM_IOCTL_VERSION, &v);
	printf("driver \"%s\" %d.%d.%d\n", name, v.version_major, v.version_minor,
	    v.version_patchlevel);
	check(r == 0 && !strcmp(name, "asahi"), "DRM_IOCTL_VERSION names asahi");

	/* asahi: the global parameters */
	struct drm_asahi_params_global params;
	memset(&params, 0, sizeof(params));
	struct drm_asahi_get_params gp = {
		.param_group = 0,
		.pointer = (uint64_t)(uintptr_t)&params,
		.size = sizeof(params),
	};
	r = ioctl(fd, DRM_IOCTL_ASAHI_GET_PARAMS, &gp);
	printf("GPU G%u%c, chip %#x, features %#llx\n", params.gpu_generation,
	    (char)params.gpu_variant, params.chip_id,
	    (unsigned long long)params.features);
	check(r == 0 && params.gpu_generation == 17 && params.gpu_variant == 'G',
	    "DRM_IOCTL_ASAHI_GET_PARAMS: the M5's G17G");

	/* a buffer object, mapped, written, mapped again and read */
	struct drm_asahi_gem_create gc = {.size = 16384};
	r = ioctl(fd, DRM_IOCTL_ASAHI_GEM_CREATE, &gc);
	check(r == 0 && gc.handle != 0, "DRM_IOCTL_ASAHI_GEM_CREATE");
	struct drm_asahi_gem_mmap_offset mo = {.handle = gc.handle};
	r = ioctl(fd, DRM_IOCTL_ASAHI_GEM_MMAP_OFFSET, &mo);
	check(r == 0, "DRM_IOCTL_ASAHI_GEM_MMAP_OFFSET");
	uint32_t *map = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    (off_t)mo.offset);
	check(map != MAP_FAILED, "mmap the buffer object");
	if (map != MAP_FAILED) {
		for (unsigned i = 0; i < 4096; i++)
			map[i] = 0xc0de0000u + i;
		munmap(map, 16384);
		map = mmap(NULL, 16384, PROT_READ, MAP_SHARED, fd, (off_t)mo.offset);
		int same = map != MAP_FAILED;
		for (unsigned i = 0; same && i < 4096; i++)
			same = map[i] == 0xc0de0000u + i;
		check(same, "the buffer keeps what was written, mapped again");
		if (map != MAP_FAILED)
			munmap(map, 16384);
	}
	struct drm_gem_close gcl = {.handle = gc.handle};
	check(ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gcl) == 0, "DRM_IOCTL_GEM_CLOSE");

	/* sync objects, which the submit path waits on */
	struct drm_syncobj_create sc = {0};
	r = ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &sc);
	check(r == 0 && sc.handle != 0, "DRM_IOCTL_SYNCOBJ_CREATE");
	struct drm_syncobj_destroy sd = {.handle = sc.handle};
	check(ioctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &sd) == 0,
	    "DRM_IOCTL_SYNCOBJ_DESTROY");

	/* libdrm: drmGetVersion, and a syncobj created and waited on (a new
	 * syncobj has no fence: DRM refuses the wait with EINVAL unless it
	 * waits for a submission, which with a zero deadline times out) */
	drmVersionPtr ver = drmGetVersion(fd);
	check(ver && !strcmp(ver->name, "asahi"), "libdrm drmGetVersion names asahi");
	if (ver)
		drmFreeVersion(ver);
	uint32_t so = 0;
	r = drmSyncobjCreate(fd, 0, &so);
	check(r == 0 && so != 0, "libdrm drmSyncobjCreate");
	r = drmSyncobjWait(fd, &so, 1, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, NULL);
	check(r == -ETIME || (r == -1 && errno == ETIME) || r == -ETIMEDOUT ||
	    (r == -1 && errno == ETIMEDOUT),
	    "libdrm drmSyncobjWait on an unsignalled syncobj times out");
	if (r != 0)
		printf("  (drmSyncobjWait returned %d, errno %d)\n", r, errno);
	drmSyncobjDestroy(fd, so);

	/* a DRM command on something that is not a DRM device stays refused */
	int p[2];
	pipe(p);
	errno = 0;
	r = ioctl(p[0], DRM_IOCTL_VERSION, &v);
	check(r == -1 && errno == ENOTTY, "DRM_IOCTL_VERSION on a pipe: ENOTTY");
	close(p[0]);
	close(p[1]);
	close(fd);

	printf("drmtest: %d/%d passed\n", passed, passed + failed);
	return failed != 0;
}
