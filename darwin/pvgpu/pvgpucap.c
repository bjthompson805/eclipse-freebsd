/*
 * pvgpucap OUTDIR [COUNT]: attaches to the paravirtual GPU as its host
 * (darwin.ko's AppleParavirtGPUHost; root, outside the Apple jail) and
 * saves what the guests send to OUTDIR, in order.  A submission: NNNN.rec
 * (the record: sequence, guest, pid, kind 1, queue, notification queue,
 * arguments' size, the submit's arguments), NNNN-ID.bin for each device
 * shmem the arguments name (the u32s at 0 and 4), as it is when
 * submitted, and NNNN-rID.pg, the PG command bytes of each resource the
 * kernel command buffer's exec commands name; then it is completed
 * (status 0).  An object operation (kind 2, the driver's methods
 * 0x100-0x10d): NNNN-mSEL.op, its record.  Stops after COUNT messages
 * (default 50) or 60 s.  For working out the PG protocol; the host
 * helper will grow from it.
 */
#define	IOKIT	1
#include <mach/mach.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "iokit_user.c"

extern kern_return_t host_get_io_master(host_t, mach_port_t *);

#define	HOST_WAIT	0
#define	HOST_COMPLETE	1
#define	HOST_SELECT	2
#define	HOST_SELECT_RES	3
#define	MSG_METHOD	2	/* a record's kind: an object operation */

static mach_msg_type_number_t
match1(char *buf, const char *key, const char *str)
{
	uint32_t *w = (uint32_t *)buf, n = 0, len;

	w[n++] = 0x000000d3;
	w[n++] = 0x80000000 | 0x01000000 | 1;
	len = strlen(key) + 1;
	w[n++] = 0x08000000 | len;
	memset(&w[n], 0, (len + 3) & ~3);
	memcpy(&w[n], key, len);
	n += (len + 3) / 4;
	len = strlen(str);
	w[n++] = 0x80000000 | 0x09000000 | len;
	memset(&w[n], 0, (len + 3) & ~3);
	memcpy(&w[n], str, len);
	n += (len + 3) / 4;
	return (n * 4);
}

static kern_return_t
scalars(mach_port_t conn, uint32_t sel, uint64_t *in, uint32_t nin,
    uint64_t *out, uint32_t nout, void *sout, uint32_t *soutlen)
{
	io_struct_inband_t so;
	mach_msg_type_number_t sc = soutlen != NULL ? *soutlen : 0, oc = nout;
	mach_vm_size_t oolsize = 0;
	uint64_t dummy[4];
	kern_return_t kr;

	kr = io_connect_method(conn, sel, in, nin, NULL, 0, 0, 0, so, &sc,
	    out != NULL ? out : dummy, &oc, 0, &oolsize);
	if (soutlen != NULL) {
		memcpy(sout, so, sc < *soutlen ? sc : *soutlen);
		*soutlen = sc;
	}
	return (kr);
}

static int
save(const char *dir, const char *name, const void *p, size_t len)
{
	char path[1024];
	int fd;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0) {
		fprintf(stderr, "pvgpucap: %s: %s\n", path, strerror(errno));
		return (-1);
	}
	if (write(fd, p, len) != (ssize_t)len)
		fprintf(stderr, "pvgpucap: %s: short write\n", path);
	close(fd);
	return (0);
}

/*
 * Map the guest's shmem (sel HOST_SELECT) or resource (HOST_SELECT_RES)
 * id, then save at most max bytes of it (0: all) as name; returns a copy
 * (malloc'd, *lenp bytes) when keep, else NULL.
 */
static uint8_t *
save_range(mach_port_t host, uint32_t sel, const char *dir, const char *name,
    uint32_t gid, uint32_t id, size_t off, size_t max, bool keep,
    size_t *lenp);

static uint8_t *
save_mem(mach_port_t host, uint32_t sel, const char *dir, const char *name,
    uint32_t gid, uint32_t id, size_t max, bool keep, size_t *lenp)
{

	return (save_range(host, sel, dir, name, gid, id, 0, max, keep, lenp));
}

/* As save_mem, from byte off of it. */
static uint8_t *
save_range(mach_port_t host, uint32_t sel, const char *dir, const char *name,
    uint32_t gid, uint32_t id, size_t off, size_t max, bool keep,
    size_t *lenp)
{
	uint64_t in[2] = { gid, id }, size = 0;
	mach_vm_address_t addr = 0;
	mach_vm_size_t msize = 0;
	uint8_t *copy = NULL;
	kern_return_t kr;
	size_t len;

	kr = scalars(host, sel, in, 2, &size, 1, NULL, NULL);
	if (kr == KERN_SUCCESS)
		kr = io_connect_map_memory_into_task(host, 0, mach_task_self(),
		    &addr, &msize, 1 /* kIOMapAnywhere */);
	if (kr != KERN_SUCCESS) {
		fprintf(stderr, "pvgpucap: %s: guest %u %s %u: 0x%x\n", name,
		    gid, sel == HOST_SELECT ? "shmem" : "resource", id, kr);
		return (NULL);
	}
	if (off > msize)
		off = msize;
	len = max != 0 && max < msize - off ? max : msize - off;
	save(dir, name, (void *)(addr + off), len);
	if (keep && (copy = malloc(len)) != NULL) {
		memcpy(copy, (void *)(addr + off), len);
		*lenp = len;
	}
	io_connect_unmap_memory_from_task(host, 0, mach_task_self(), addr);
	return (copy);
}

/*
 * The kernel command buffer kc (len bytes): {u32 ?, u32 first command's
 * offset}, then commands {u32 type, u32 size, ...}.  Type 0x10000 is an
 * exec: {u32 count}, then {u32 resource ID, u32 length} each: PG command
 * bytes in that resource.  Each is saved as NNNN-rID.pg.
 */
#define	KC_EXEC		0x10000

static int
save_execs(mach_port_t host, const char *dir, int n, uint32_t gid,
    const uint8_t *kc, size_t len)
{
	uint32_t off, type, size, count, i, rid, rlen;
	char name[64];
	int saved = 0;

	if (len < 8)
		return (0);
	off = *(const uint32_t *)(kc + 4);
	while (off + 8 <= len) {
		type = *(const uint32_t *)(kc + off);
		size = *(const uint32_t *)(kc + off + 4);
		if (type == 0 || size < 8 || off + size > len)
			break;
		if (type == KC_EXEC && size >= 12) {
			count = *(const uint32_t *)(kc + off + 8);
			for (i = 0; i < count && 12 + 8 * (i + 1) <= size;
			    i++) {
				rid = *(const uint32_t *)(kc + off + 12 + 8 * i);
				rlen = *(const uint32_t *)(kc + off + 16 + 8 *
				    i);
				snprintf(name, sizeof(name), "%04d-r%u.pg", n,
				    rid);
				(void)save_mem(host, HOST_SELECT_RES, dir, name,
				    gid, rid, rlen, false, NULL);
				saved++;
			}
		}
		off += size;
	}
	return (saved);
}

int
main(int argc, char **argv)
{
	mach_port_t main_port, host = MACH_PORT_NULL;
	NDR_record_t ndr = NDR_record;
	io_object_t svc = MACH_PORT_NULL;
	static uint8_t rec[4096];
	uint64_t in[2];
	uint32_t len, gid, a, b;
	kern_return_t kr, result = 0;
	time_t end;
	char m[256], name[64];
	int n = 0, count;

	if (argc < 2) {
		fprintf(stderr, "usage: pvgpucap OUTDIR [COUNT]\n");
		return (2);
	}
	count = argc > 2 ? atoi(argv[2]) : 50;
	host_get_io_master(mach_host_self(), &main_port);
	io_service_get_matching_service_bin(main_port, m,
	    match1(m, "IOProviderClass", "AppleParavirtGPUHost"), &svc);
	kr = io_service_open_extended(svc, mach_task_self(), 0, ndr, NULL, 0,
	    &result, &host);
	if (svc == MACH_PORT_NULL || kr != KERN_SUCCESS || result != 0) {
		fprintf(stderr, "pvgpucap: no host connection (0x%x, 0x%x)\n",
		    kr, result);
		return (1);
	}
	end = time(NULL) + 60;
	while (n < count && time(NULL) < end) {
		in[0] = 500;
		len = sizeof(rec);
		kr = scalars(host, HOST_WAIT, in, 1, NULL, 0, rec, &len);
		if (kr == (kern_return_t)0xe00002d6)	/* timeout */
			continue;
		if (kr != KERN_SUCCESS) {
			fprintf(stderr, "pvgpucap: wait: 0x%x\n", kr);
			break;
		}
		gid = *(uint32_t *)(rec + 8);
		if (*(uint32_t *)(rec + 16) == MSG_METHOD) {
			/* an object operation: its record, nothing to answer */
			snprintf(name, sizeof(name), "%04d-m%x.op", n,
			    *(uint32_t *)(rec + 20));
			save(argv[1], name, rec, len);
			/*
			 * 0x104, a function variant: {u32 function ref, u32
			 * resource, u64 offset, u64 length}: its code
			 */
			if (*(uint32_t *)(rec + 20) == 0x104 && len >= 32 + 24) {
				snprintf(name, sizeof(name), "%04d-f%x.code", n,
				    *(uint32_t *)(rec + 32));
				(void)save_range(host, HOST_SELECT_RES, argv[1],
				    name, gid, *(uint32_t *)(rec + 36),
				    *(uint64_t *)(rec + 40),
				    *(uint64_t *)(rec + 48), false, NULL);
			}
			n++;
			continue;
		}
		a = *(uint32_t *)(rec + 32);
		b = *(uint32_t *)(rec + 36);
		snprintf(name, sizeof(name), "%04d.rec", n);
		save(argv[1], name, rec, len);
		/* a: the kernel command buffer; b: IOGPU's segment list */
		if (a != 0) {
			size_t kclen = 0;
			uint8_t *kc;

			snprintf(name, sizeof(name), "%04d-%u.bin", n, a);
			kc = save_mem(host, HOST_SELECT, argv[1], name, gid, a,
			    0, true, &kclen);
			if (kc != NULL) {
				save_execs(host, argv[1], n, gid, kc, kclen);
				free(kc);
			}
		}
		if (b != 0 && b != a) {
			snprintf(name, sizeof(name), "%04d-%u.bin", n, b);
			(void)save_mem(host, HOST_SELECT, argv[1], name, gid, b,
			    0, false, NULL);
		}
		in[0] = *(uint64_t *)rec;
		in[1] = 0;
		(void)scalars(host, HOST_COMPLETE, in, 2, NULL, 0, NULL, NULL);
		n++;
	}
	printf("pvgpucap: %d submissions saved in %s\n", n, argv[1]);
	io_service_close(host);
	return (0);
}
