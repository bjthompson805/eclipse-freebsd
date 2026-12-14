/*
 * pvgpucap OUTDIR [COUNT]: attaches to the paravirtual GPU as its host
 * (darwin.ko's AppleParavirtGPUHost; root, outside the Apple jail) and
 * saves the guests' submissions to OUTDIR: for each, NNNN.rec (the
 * 96-byte record: sequence, guest, pid, queue, notification queue,
 * arguments' size, the submit's arguments) and NNNN-ID.bin for each
 * device shmem the arguments name (the u32s at 0 and 4), as it is when
 * submitted.  Each is completed (status 0) once saved.  Stops after COUNT
 * submissions (default 50) or 60 s.  For working out the PG command
 * stream; the host helper will grow from it.
 */
#define	IOKIT	1
#include <mach/mach.h>
#include <errno.h>
#include <fcntl.h>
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

/* Map the guest's shmem id (method 2, then type 0) and save it. */
static void
save_shmem(mach_port_t host, const char *dir, int n, uint32_t gid,
    uint32_t id)
{
	uint64_t in[2] = { gid, id }, size = 0;
	mach_vm_address_t addr = 0;
	mach_vm_size_t msize = 0;
	char name[64];
	kern_return_t kr;

	kr = scalars(host, HOST_SELECT, in, 2, &size, 1, NULL, NULL);
	if (kr == KERN_SUCCESS)
		kr = io_connect_map_memory_into_task(host, 0, mach_task_self(),
		    &addr, &msize, 1 /* kIOMapAnywhere */);
	if (kr != KERN_SUCCESS) {
		fprintf(stderr, "pvgpucap: %04d: guest %u shmem %u: 0x%x\n",
		    n, gid, id, kr);
		return;
	}
	snprintf(name, sizeof(name), "%04d-%u.bin", n, id);
	save(dir, name, (void *)addr, msize);
	io_connect_unmap_memory_from_task(host, 0, mach_task_self(), addr);
}

int
main(int argc, char **argv)
{
	mach_port_t main_port, host = MACH_PORT_NULL;
	NDR_record_t ndr = NDR_record;
	io_object_t svc = MACH_PORT_NULL;
	uint8_t rec[96];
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
		a = *(uint32_t *)(rec + 32);
		b = *(uint32_t *)(rec + 36);
		snprintf(name, sizeof(name), "%04d.rec", n);
		save(argv[1], name, rec, sizeof(rec));
		if (a != 0)
			save_shmem(host, argv[1], n, gid, a);
		if (b != 0 && b != a)
			save_shmem(host, argv[1], n, gid, b);
		in[0] = *(uint64_t *)rec;
		in[1] = 0;
		(void)scalars(host, HOST_COMPLETE, in, 2, NULL, 0, NULL, NULL);
		n++;
	}
	printf("pvgpucap: %d submissions saved in %s\n", n, argv[1]);
	io_service_close(host);
	return (0);
}
