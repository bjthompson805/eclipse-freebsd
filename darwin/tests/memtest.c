/*
 * memtest: named memory entries, mach_make_memory_entry_64() and
 * mach_vm_map() of one, as libdispatch and XPC use them to pass memory
 * between tasks: a copy (MAP_MEM_VM_COPY, what dispatch_data sends), a
 * shared range, a new object (MAP_MEM_NAMED_CREATE), a part of a parent
 * entry, copy-on-write and shared mappings, the protections an entry
 * allows, and mappings that outlive the entry's port.
 */
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int passed, failed;

static void
expect(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (ok)
		passed++;
	else
		failed++;
}

static void
expect_kr(kern_return_t kr, kern_return_t want, const char *what)
{
	char buf[160];

	snprintf(buf, sizeof(buf), "%s (0x%x)", what, kr);
	expect(kr == want, buf);
}

static mach_vm_address_t
map_entry(mach_port_t entry, mach_vm_size_t size, memory_object_offset_t off,
    boolean_t copy, vm_prot_t prot, kern_return_t *krp)
{
	mach_vm_address_t addr = 0;

	*krp = mach_vm_map(mach_task_self(), &addr, size, 0, VM_FLAGS_ANYWHERE,
	    entry, off, copy, prot, prot, VM_INHERIT_NONE);
	return (addr);
}

int
main(void)
{
	mach_port_t self = mach_task_self(), entry, part;
	mach_vm_address_t src, m1, m2;
	memory_object_size_t size;
	vm_size_t pg = getpagesize();
	kern_return_t kr;
	char *s, *a, *b;

	setvbuf(stdout, NULL, _IONBF, 0);
	kr = mach_vm_allocate(self, &src, 4 * pg, VM_FLAGS_ANYWHERE);
	expect_kr(kr, KERN_SUCCESS, "allocate a source of 4 pages");
	s = (char *)src;
	memset(s, 'a', 4 * pg);
	strcpy(s + pg, "page one");

	/* MAP_MEM_VM_COPY: a snapshot */
	size = 3 * pg;
	kr = mach_make_memory_entry_64(self, &size, src,
	    VM_PROT_READ | MAP_MEM_VM_COPY, &entry, MACH_PORT_NULL);
	expect_kr(kr, KERN_SUCCESS, "make a VM_COPY entry of 3 pages");
	expect(size == 3 * pg, "its size");
	strcpy(s + pg, "changed after");
	m1 = map_entry(entry, 3 * pg, 0, FALSE, VM_PROT_READ, &kr);
	expect_kr(kr, KERN_SUCCESS, "map it read-only");
	a = (char *)m1;
	expect(kr == KERN_SUCCESS && strcmp(a + pg, "page one") == 0 &&
	    a[0] == 'a' && a[3 * pg - 1] == 'a',
	    "the copy holds the contents as they were");
	(void)map_entry(entry, 3 * pg, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
	    &kr);
	expect_kr(kr, KERN_INVALID_RIGHT, "mapping it writable: refused");
	(void)map_entry(entry, 4 * pg, 0, FALSE, VM_PROT_READ, &kr);
	expect(kr != KERN_SUCCESS, "mapping past its end: refused");
	m2 = map_entry(entry, pg, pg, FALSE, VM_PROT_READ, &kr);
	expect(kr == KERN_SUCCESS && strcmp((char *)m2, "page one") == 0,
	    "mapping its second page alone");
	mach_vm_deallocate(self, m2, pg);
	mach_port_deallocate(self, entry);
	expect(strcmp(a + pg, "page one") == 0,
	    "the mapping outlives the entry's port");
	mach_vm_deallocate(self, m1, 3 * pg);

	/* shared: the source's own memory */
	size = 2 * pg;
	kr = mach_make_memory_entry_64(self, &size, src,
	    VM_PROT_READ | VM_PROT_WRITE, &entry, MACH_PORT_NULL);
	expect_kr(kr, KERN_SUCCESS, "make a shared read-write entry");
	m1 = map_entry(entry, 2 * pg, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
	    &kr);
	expect_kr(kr, KERN_SUCCESS, "map it read-write");
	a = (char *)m1;
	strcpy(a + pg, "written through the entry");
	expect(strcmp(s + pg, "written through the entry") == 0,
	    "a write to the mapping shows in the source");
	strcpy(s, "written in the source");
	expect(strcmp(a, "written in the source") == 0,
	    "a write to the source shows in the mapping");
	m2 = map_entry(entry, 2 * pg, 0, TRUE, VM_PROT_READ | VM_PROT_WRITE,
	    &kr);
	b = (char *)m2;
	expect(kr == KERN_SUCCESS && strcmp(b, "written in the source") == 0,
	    "a copy-on-write mapping of it");
	strcpy(b, "private");
	expect(strcmp(s, "written in the source") == 0 &&
	    strcmp(a, "written in the source") == 0,
	    "its writes stay private");
	mach_vm_deallocate(self, m2, 2 * pg);
	mach_vm_deallocate(self, m1, 2 * pg);
	mach_port_deallocate(self, entry);

	/* MAP_MEM_NAMED_CREATE, and a part of it */
	size = 3 * pg;
	kr = mach_make_memory_entry_64(self, &size, 0,
	    VM_PROT_READ | VM_PROT_WRITE | MAP_MEM_NAMED_CREATE, &entry,
	    MACH_PORT_NULL);
	expect_kr(kr, KERN_SUCCESS, "make a NAMED_CREATE entry of 3 pages");
	m1 = map_entry(entry, 3 * pg, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
	    &kr);
	m2 = map_entry(entry, 3 * pg, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
	    &kr);
	a = (char *)m1;
	b = (char *)m2;
	expect(kr == KERN_SUCCESS && a[0] == 0 && a[3 * pg - 1] == 0,
	    "mapped twice, zero-filled");
	strcpy(a + 2 * pg, "shared object");
	expect(strcmp(b + 2 * pg, "shared object") == 0,
	    "one mapping's write shows in the other");
	size = pg;
	kr = mach_make_memory_entry_64(self, &size, 2 * pg, VM_PROT_READ,
	    &part, entry);
	expect_kr(kr, KERN_SUCCESS, "make an entry of its third page");
	m2 = map_entry(part, pg, 0, FALSE, VM_PROT_READ, &kr);
	expect(kr == KERN_SUCCESS && strcmp((char *)m2, "shared object") == 0,
	    "the part maps that page");
	(void)map_entry(part, pg, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE, &kr);
	expect_kr(kr, KERN_INVALID_RIGHT, "the part is read-only");
	mach_port_deallocate(self, part);
	mach_port_deallocate(self, entry);
	mach_vm_deallocate(self, m2, pg);
	mach_vm_deallocate(self, m1, 3 * pg);

	/* nothing there */
	mach_vm_deallocate(self, src, 4 * pg);
	size = pg;
	kr = mach_make_memory_entry_64(self, &size, src,
	    VM_PROT_READ | MAP_MEM_VM_COPY, &entry, MACH_PORT_NULL);
	expect(kr != KERN_SUCCESS, "a copy of unmapped memory: refused");

	printf("memtest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
