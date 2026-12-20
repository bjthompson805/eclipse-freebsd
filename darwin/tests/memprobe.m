/*
 * memprobe [FILE]: whether a Mach memory entry made over memory carries
 * that memory's contents, for anonymous memory and for a file's mapping.
 * CoreAnimation hands a large image to WindowServer so: the Dock's icons
 * are mapped from IconServices' store (.isdata files), and WindowServer's
 * textures of them came out all zero.  Each case: the memory filled (or
 * mapped), mach_make_memory_entry_64 over it, the entry mapped again with
 * mach_vm_map, and the two compared.
 * Build: sh foundtest.sh memprobe; run in the Apple jail (any user).
 */
#import <Foundation/Foundation.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void
probe_entry(const char *what, const uint8_t *mem, mach_vm_size_t size)
{
	memory_object_size_t esize = size;
	mach_port_t entry = MACH_PORT_NULL;
	mach_vm_address_t back = 0;
	kern_return_t kr;
	size_t same = 0, nonzero = 0, i;

	kr = mach_make_memory_entry_64(mach_task_self(), &esize,
	    (memory_object_offset_t)(uintptr_t)mem, VM_PROT_READ, &entry,
	    MACH_PORT_NULL);
	if (kr != KERN_SUCCESS) {
		printf("%s: mach_make_memory_entry_64: %#x\n", what, kr);
		return;
	}
	kr = mach_vm_map(mach_task_self(), &back, esize, 0, VM_FLAGS_ANYWHERE,
	    entry, 0, FALSE, VM_PROT_READ, VM_PROT_READ, VM_INHERIT_NONE);
	if (kr != KERN_SUCCESS) {
		printf("%s: mach_vm_map: %#x\n", what, kr);
		return;
	}
	for (i = 0; i < size; i++) {
		same += mem[i] == ((const uint8_t *)(uintptr_t)back)[i];
		nonzero += ((const uint8_t *)(uintptr_t)back)[i] != 0;
	}
	printf("%s: %llu bytes, entry %llu: %zu the same, %zu not zero in the "
	    "mapping of the entry (%s)\n", what, (unsigned long long)size,
	    (unsigned long long)esize, same, nonzero,
	    same == size ? "RIGHT" : "WRONG");
}

/*
 * The same memory sent in a Mach message as out-of-line memory (copied,
 * as a cross-task send copies it) to our own port, received, compared.
 */
static void
probe_ool(const char *what, const uint8_t *mem, mach_vm_size_t size)
{
	struct {
		mach_msg_header_t h;
		mach_msg_body_t b;
		mach_msg_ool_descriptor_t d;
	} snd;
	struct {
		mach_msg_header_t h;
		mach_msg_body_t b;
		mach_msg_ool_descriptor_t d;
		mach_msg_trailer_t t;
	} rcv;
	mach_port_t port;
	kern_return_t kr;
	const uint8_t *got;
	size_t same = 0, nonzero = 0, i;

	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
	if (kr == KERN_SUCCESS)
		kr = mach_port_insert_right(mach_task_self(), port, port,
		    MACH_MSG_TYPE_MAKE_SEND);
	if (kr != KERN_SUCCESS) {
		printf("%s: port: %#x\n", what, kr);
		return;
	}
	memset(&snd, 0, sizeof(snd));
	snd.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) |
	    MACH_MSGH_BITS_COMPLEX;
	snd.h.msgh_size = sizeof(snd);
	snd.h.msgh_remote_port = port;
	snd.b.msgh_descriptor_count = 1;
	snd.d.address = (void *)(uintptr_t)mem;
	snd.d.size = (mach_msg_size_t)size;
	snd.d.deallocate = FALSE;
	snd.d.copy = MACH_MSG_VIRTUAL_COPY;
	snd.d.type = MACH_MSG_OOL_DESCRIPTOR;
	kr = mach_msg(&snd.h, MACH_SEND_MSG, sizeof(snd), 0, MACH_PORT_NULL,
	    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr == KERN_SUCCESS)
		kr = mach_msg(&rcv.h, MACH_RCV_MSG, 0, sizeof(rcv), port,
		    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS) {
		printf("%s: mach_msg: %#x\n", what, kr);
		return;
	}
	got = rcv.d.address;
	for (i = 0; i < size && i < rcv.d.size; i++) {
		same += mem[i] == got[i];
		nonzero += got[i] != 0;
	}
	printf("%s, out of line: %llu bytes, %u received: %zu the same, %zu "
	    "not zero (%s)\n", what, (unsigned long long)size, rcv.d.size,
	    same, nonzero, same == size ? "RIGHT" : "WRONG");
}

int
main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/System/Library/CoreServices/"
	    "Finder.app/Contents/Resources/Finder.icns";
	const size_t n = 4 * 16384;
	uint8_t *anon;
	void *map;
	struct stat st;
	int fd;

	setvbuf(stdout, NULL, _IONBF, 0);
	anon = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE,
	    -1, 0);
	for (size_t i = 0; i < n; i++)
		anon[i] = (uint8_t)(i * 7 + 1);
	probe_entry("anonymous", anon, n);
	probe_ool("anonymous", anon, n);

	if ((fd = open(path, O_RDONLY)) < 0 || fstat(fd, &st) != 0) {
		perror(path);
		return (1);
	}
	map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		perror("mmap");
		return (1);
	}
	probe_entry("a file's shared mapping", map, (mach_vm_size_t)st.st_size &
	    ~(mach_vm_size_t)16383);
	probe_ool("a file's shared mapping", map, (mach_vm_size_t)st.st_size &
	    ~(mach_vm_size_t)16383);
	map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	probe_entry("a file's private mapping", map, (mach_vm_size_t)st.st_size &
	    ~(mach_vm_size_t)16383);
	probe_ool("a file's private mapping", map, (mach_vm_size_t)st.st_size &
	    ~(mach_vm_size_t)16383);
	return (0);
}
