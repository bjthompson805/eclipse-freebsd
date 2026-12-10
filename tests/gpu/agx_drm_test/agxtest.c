/*
 * The first userspace GPU job on FreeBSD/M5: the m5_store_job compute job
 * (apple_agx_job.h, Aurora Mesa) through /dev/dri/renderD128 and the
 * drm/asahi UAPI of agxdrm.ko. Prints PASS when out[i] = 0xc0ffee00 + i.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <err.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "drm.h"
#include "asahi_drm.h"
#include "apple_agx_job.h"

/*
 * The job's CDM stream has no pointer to itself. Bind it in the data range:
 * the kernel keeps the M5 compact window (0x10_0000_0000) for its render
 * objects, where the self-test's AGX_JOB_CDM_VA lies.
 */
#define	CDM_VA	(AGX_JOB_OUT_VA + 0x100000ul)

static int fd;

static void
xioctl(unsigned long req, void *arg, const char *what)
{

	if (ioctl(fd, req, arg) != 0)
		err(1, "%s", what);
}

struct buf {
	uint32_t	handle;
	void		*map;
	uint64_t	size;
};

static void
bo(struct buf *b, uint64_t size, uint64_t va, uint32_t vm)
{
	struct drm_asahi_gem_create c = { .size = size };
	struct drm_asahi_gem_mmap_offset m = { 0 };
	struct drm_asahi_gem_bind_op op = { 0 };
	struct drm_asahi_vm_bind bind = { 0 };

	xioctl(DRM_IOCTL_ASAHI_GEM_CREATE, &c, "GEM_CREATE");
	m.handle = c.handle;
	xioctl(DRM_IOCTL_ASAHI_GEM_MMAP_OFFSET, &m, "GEM_MMAP_OFFSET");
	b->map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
	    m.offset);
	if (b->map == MAP_FAILED)
		err(1, "mmap");
	b->handle = c.handle;
	b->size = size;
	op.flags = DRM_ASAHI_BIND_READ | DRM_ASAHI_BIND_WRITE;
	op.handle = c.handle;
	op.range = size;
	op.addr = va;
	bind.vm_id = vm;
	bind.num_binds = 1;
	bind.stride = sizeof(op);
	bind.userptr = (uintptr_t)&op;
	xioctl(DRM_IOCTL_ASAHI_VM_BIND, &bind, "VM_BIND");
}

static void
prepare_buffers(uint32_t vm, struct buf *cdm, struct buf *usc, struct buf *out)
{
	bo(cdm, 0x4000, CDM_VA, vm);
	bo(usc, 0x4000, AGX_JOB_PROGRAM_VA, vm);
	bo(out, 0x4000, AGX_JOB_OUT_VA, vm);
	memcpy(cdm->map, agx_job_cdm, sizeof(agx_job_cdm));
	memcpy(usc->map, agx_job_program, sizeof(agx_job_program));
	memcpy((char *)usc->map + (AGX_JOB_SHADER_VA - AGX_JOB_PROGRAM_VA),
	    agx_job_shader, sizeof(agx_job_shader));
	memset(out->map, 0xa5, AGX_JOB_THREADS * 4);
	__asm__ volatile("dsb sy" ::: "memory");
}

static unsigned
matching_words(const struct buf *b, uint32_t expected, bool increment)
{
	const volatile uint32_t *words = b->map;
	unsigned i, good;

	for (i = 0, good = 0; i < AGX_JOB_THREADS; i++)
		good += words[i] == expected + (increment ? i : 0);
	return (good);
}

int
main(void)
{
	struct drm_asahi_params_global p;
	struct drm_asahi_get_params gp = { .pointer = (uintptr_t)&p,
	    .size = sizeof(p) };
	struct drm_asahi_vm_create vc = { 0 };
	struct drm_asahi_queue_create qc = { 0 };
	struct drm_syncobj_create sc = { 0 }, timeline = { 0 };
	struct drm_syncobj_timeline_wait timeline_wait = { 0 };
	struct drm_asahi_vm_status status = { 0 };
	struct drm_asahi_get_params status_query = {
		.param_group = DRM_ASAHI_PARAM_GROUP_VM_STATUS,
		.pointer = (uintptr_t)&status,
		.size = sizeof(status),
	};
	struct timespec now;
	int64_t deadline;
	uint64_t point = 1;
	struct drm_syncobj_wait sw = { 0 };
	struct drm_asahi_sync syncs[2] = { 0 };
	struct drm_asahi_submit sub = { 0 };
	struct {
		struct drm_asahi_cmd_header h;
		struct drm_asahi_cmd_compute c;
	} cmd;
	struct buf cdm, usc, out, peer_cdm, peer_usc, peer_out;
	struct drm_asahi_vm_create peer_vc;
	struct drm_asahi_queue_create peer_qc;
	struct drm_syncobj_create peer_sc = {0};
	unsigned good;
	int first, peer;

	if ((fd = open("/dev/dri/renderD128", O_RDWR)) < 0)
		err(1, "open renderD128");
	memset(&p, 0, sizeof(p));
	xioctl(DRM_IOCTL_ASAHI_GET_PARAMS, &gp, "GET_PARAMS");
	printf("agxtest: G%u%c rev %#x chip %#x, %u x %u cores, VM %#jx-%#jx\n",
	    p.gpu_generation, p.gpu_variant, p.gpu_revision, p.chip_id,
	    p.num_clusters_total, p.num_cores_per_cluster,
	    (uintmax_t)p.vm_start, (uintmax_t)p.vm_end);
	vc.kernel_start = 0x1000000000ull;
	vc.kernel_end = vc.kernel_start + 0x20000000ull;
	xioctl(DRM_IOCTL_ASAHI_VM_CREATE, &vc, "VM_CREATE");

	prepare_buffers(vc.vm_id, &cdm, &usc, &out);

	qc.vm_id = vc.vm_id;
	qc.priority = 1;
	qc.usc_exec_base = AGX_JOB_PROGRAM_VA;
	xioctl(DRM_IOCTL_ASAHI_QUEUE_CREATE, &qc, "QUEUE_CREATE");
	xioctl(DRM_IOCTL_SYNCOBJ_CREATE, &sc, "SYNCOBJ_CREATE");
	xioctl(DRM_IOCTL_SYNCOBJ_CREATE, &timeline, "SYNCOBJ_CREATE timeline");

	first = fd;
	if ((peer = open("/dev/dri/renderD128", O_RDWR)) < 0)
		err(1, "open peer renderD128");
	fd = peer;
	peer_vc = vc;
	peer_vc.vm_id = 0;
	xioctl(DRM_IOCTL_ASAHI_VM_CREATE, &peer_vc, "VM_CREATE peer");
	prepare_buffers(peer_vc.vm_id, &peer_cdm, &peer_usc, &peer_out);
	peer_qc = qc;
	peer_qc.vm_id = peer_vc.vm_id;
	peer_qc.queue_id = 0;
	xioctl(DRM_IOCTL_ASAHI_QUEUE_CREATE, &peer_qc, "QUEUE_CREATE peer");
	xioctl(DRM_IOCTL_SYNCOBJ_CREATE, &peer_sc, "SYNCOBJ_CREATE peer");
	fd = first;

	memset(&cmd, 0, sizeof(cmd));
	cmd.h.cmd_type = DRM_ASAHI_CMD_COMPUTE;
	cmd.h.size = sizeof(cmd.c);
	cmd.c.cdm_ctrl_stream_base = CDM_VA;
	cmd.c.cdm_ctrl_stream_end = CDM_VA + sizeof(agx_job_cdm);
	syncs[0].sync_type = DRM_ASAHI_SYNC_TIMELINE_SYNCOBJ;
	syncs[0].handle = timeline.handle;
	syncs[0].timeline_value = point;
	sub.syncs = (uintptr_t)syncs;
	sub.cmdbuf = (uintptr_t)&cmd;
	sub.cmdbuf_size = sizeof(cmd);
	sub.queue_id = qc.queue_id;
	sub.out_sync_count = 1;
	xioctl(DRM_IOCTL_ASAHI_SUBMIT, &sub, "SUBMIT timeline producer");

	/* Queue another kick before waiting. It depends on the producer. */
	syncs[1].sync_type = DRM_ASAHI_SYNC_SYNCOBJ;
	syncs[1].handle = sc.handle;
	sub.in_sync_count = 1;
	xioctl(DRM_IOCTL_ASAHI_SUBMIT, &sub, "SUBMIT timeline consumer");

	/* Closing the handle must leave the queued kicks' mapping alive. */
	struct drm_gem_close close_cdm = { .handle = cdm.handle };
	xioctl(DRM_IOCTL_GEM_CLOSE, &close_cdm, "GEM_CLOSE queued CDM");

	if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
		err(1, "clock_gettime");
	deadline = ((int64_t)now.tv_sec + 10) * 1000000000 + now.tv_nsec;
	timeline_wait.handles = (uintptr_t)&timeline.handle;
	timeline_wait.points = (uintptr_t)&point;
	timeline_wait.count_handles = 1;
	timeline_wait.timeout_nsec = deadline;
	xioctl(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &timeline_wait,
	    "SYNCOBJ_TIMELINE_WAIT");

	sw.handles = (uintptr_t)&sc.handle;
	sw.count_handles = 1;
	sw.timeout_nsec = deadline;
	xioctl(DRM_IOCTL_SYNCOBJ_WAIT, &sw, "SYNCOBJ_WAIT");
	if (p.features & DRM_ASAHI_FEATURE_VM_STATUS) {
		status.vm_id = vc.vm_id;
		xioctl(DRM_IOCTL_ASAHI_GET_PARAMS, &status_query, "VM_STATUS");
		if (status.error != 0)
			errx(1, "compute VM reported error %d", status.error);
	}

	if (matching_words(&out, AGX_JOB_STORE_BASE, true) != AGX_JOB_THREADS ||
	    matching_words(&peer_out, 0xa5a5a5a5u, false) != AGX_JOB_THREADS)
		errx(1, "first client dispatch affected the wrong buffer");

	/* Both clients use identical GPU VAs backed by different GEM objects. */
	fd = peer;
	sub.queue_id = peer_qc.queue_id;
	sub.in_sync_count = 0;
	syncs[0] = (struct drm_asahi_sync) {
		.sync_type = DRM_ASAHI_SYNC_SYNCOBJ, .handle = peer_sc.handle,
	};
	memset(out.map, 0xa5, AGX_JOB_THREADS * 4);
	__asm__ volatile("dsb sy" ::: "memory");
	xioctl(DRM_IOCTL_ASAHI_SUBMIT, &sub, "SUBMIT peer");
	sw.handles = (uintptr_t)&peer_sc.handle;
	xioctl(DRM_IOCTL_SYNCOBJ_WAIT, &sw, "SYNCOBJ_WAIT peer");
	if (matching_words(&peer_out, AGX_JOB_STORE_BASE, true) != AGX_JOB_THREADS ||
	    matching_words(&out, 0xa5a5a5a5u, false) != AGX_JOB_THREADS)
		errx(1, "peer dispatch affected the wrong buffer");

	fd = first;
	bo(&cdm, 0x4000, CDM_VA, vc.vm_id);
	memcpy(cdm.map, agx_job_cdm, sizeof(agx_job_cdm));
	memset(peer_out.map, 0xa5, AGX_JOB_THREADS * 4);
	__asm__ volatile("dsb sy" ::: "memory");
	sub.queue_id = qc.queue_id;
	syncs[0].handle = sc.handle;
	xioctl(DRM_IOCTL_ASAHI_SUBMIT, &sub, "SUBMIT first client again");
	sw.handles = (uintptr_t)&sc.handle;
	xioctl(DRM_IOCTL_SYNCOBJ_WAIT, &sw, "SYNCOBJ_WAIT first client again");
	if (matching_words(&peer_out, 0xa5a5a5a5u, false) != AGX_JOB_THREADS)
		errx(1, "return to first client affected the peer buffer");
	if (matching_words(&out, AGX_JOB_STORE_BASE, true) != AGX_JOB_THREADS)
		errx(1, "first client failed after switching back");

	/* Submit independent work to both queues before waiting on either. */
	memset(out.map, 0xa5, AGX_JOB_THREADS * 4);
	memset(peer_out.map, 0xa5, AGX_JOB_THREADS * 4);
	__asm__ volatile("dsb sy" ::: "memory");
	xioctl(DRM_IOCTL_ASAHI_SUBMIT, &sub, "SUBMIT concurrent first client");
	fd = peer;
	sub.queue_id = peer_qc.queue_id;
	syncs[0].handle = peer_sc.handle;
	xioctl(DRM_IOCTL_ASAHI_SUBMIT, &sub, "SUBMIT concurrent peer");
	sw.handles = (uintptr_t)&peer_sc.handle;
	xioctl(DRM_IOCTL_SYNCOBJ_WAIT, &sw, "SYNCOBJ_WAIT concurrent peer");
	fd = first;
	sw.handles = (uintptr_t)&sc.handle;
	xioctl(DRM_IOCTL_SYNCOBJ_WAIT, &sw, "SYNCOBJ_WAIT concurrent first");
	if (matching_words(&peer_out, AGX_JOB_STORE_BASE, true) != AGX_JOB_THREADS)
		errx(1, "concurrent peer dispatch missed stores");

	if (matching_words(&out, AGX_JOB_STORE_BASE, true) != AGX_JOB_THREADS)
		errx(1, "concurrent first dispatch missed stores");

	/* Return the peer lease, then acquire a second queue on the first VM. */
	fd = peer;
	struct drm_asahi_queue_destroy peer_destroy = {
		.queue_id = peer_qc.queue_id,
	};
	xioctl(DRM_IOCTL_ASAHI_QUEUE_DESTROY, &peer_destroy, "QUEUE_DESTROY peer");

	fd = first;
	struct drm_asahi_queue_create second = qc;
	second.queue_id = 0;
	xioctl(DRM_IOCTL_ASAHI_QUEUE_CREATE, &second, "QUEUE_CREATE same VM");
	if (second.queue_id == qc.queue_id)
		errx(1, "same-VM queues share an ID");
	struct drm_asahi_queue_limits limits = {0};
	struct drm_asahi_get_params limit_query = {
		.param_group = DRM_ASAHI_PARAM_GROUP_QUEUE_LIMITS,
		.pointer = (uintptr_t)&limits,
		.size = sizeof(limits),
	};
	xioctl(DRM_IOCTL_ASAHI_GET_PARAMS, &limit_query, "QUEUE_LIMITS");
	if (limits.max_queues != 2 || limits.max_in_flight_per_queue != 1)
		errx(1, "unexpected queue limits: %u queues, %u in flight",
		    limits.max_queues, limits.max_in_flight_per_queue);

	memset(out.map, 0xa5, AGX_JOB_THREADS * 4);
	__asm__ volatile("dsb sy" ::: "memory");
	sub.queue_id = qc.queue_id;
	syncs[0] = (struct drm_asahi_sync) {
		.sync_type = DRM_ASAHI_SYNC_TIMELINE_SYNCOBJ,
		.handle = timeline.handle,
		.timeline_value = 2,
	};
	xioctl(DRM_IOCTL_ASAHI_SUBMIT, &sub, "SUBMIT same-VM producer");
	sub.queue_id = second.queue_id;
	sub.in_sync_count = 1;
	xioctl(DRM_IOCTL_ASAHI_SUBMIT, &sub, "SUBMIT same-VM consumer");
	xioctl(DRM_IOCTL_SYNCOBJ_WAIT, &sw, "SYNCOBJ_WAIT same-VM consumer");
	status.vm_id = vc.vm_id;
	xioctl(DRM_IOCTL_ASAHI_GET_PARAMS, &status_query, "VM_STATUS same VM");
	if (status.error != 0)
		errx(1, "same-VM compute reported error %d", status.error);

	if (matching_words(&out, AGX_JOB_STORE_BASE, true) != AGX_JOB_THREADS)
		errx(1, "same-VM dispatch missed stores");
	struct drm_asahi_queue_destroy second_destroy = {
		.queue_id = second.queue_id,
	};
	xioctl(DRM_IOCTL_ASAHI_QUEUE_DESTROY, &second_destroy, "QUEUE_DESTROY same VM");
	memset(out.map, 0xa5, AGX_JOB_THREADS * 4);
	__asm__ volatile("dsb sy" ::: "memory");
	sub.queue_id = qc.queue_id;
	sub.in_sync_count = 0;
	syncs[0] = syncs[1];
	xioctl(DRM_IOCTL_ASAHI_SUBMIT, &sub, "SUBMIT after destroying sibling");
	xioctl(DRM_IOCTL_SYNCOBJ_WAIT, &sw, "SYNCOBJ_WAIT after destroying sibling");

	good = matching_words(&out, AGX_JOB_STORE_BASE, true);
	printf("agxtest: %s: %u/%u stores, isolated clients and two queues on one VM\n",
	    good == AGX_JOB_THREADS ? "PASS" : "FAIL", good, AGX_JOB_THREADS);
	return (good == AGX_JOB_THREADS ? 0 : 1);
}
