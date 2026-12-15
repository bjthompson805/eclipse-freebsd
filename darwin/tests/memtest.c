/*
 * memtest: named memory entries, mach_make_memory_entry_64() and
 * mach_vm_map() of one, as libdispatch and XPC use them to pass memory
 * between tasks: a copy (MAP_MEM_VM_COPY, what dispatch_data sends), a
 * shared range, a new object (MAP_MEM_NAMED_CREATE), a part of a parent
 * entry, copy-on-write and shared mappings, the protections an entry
 * allows, mappings that outlive the entry's port, and a mapping into
 * another task through its task port.
 */
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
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

/* xnu's VM_PROT_IS_MASK: at most what the entry allows */
#define	D_VM_PROT_IS_MASK	0x40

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
	/* libxpc's mapping of a large xpc_data: a copy, read-write | IS_MASK */
	m2 = map_entry(entry, 3 * pg, 0, TRUE,
	    VM_PROT_READ | VM_PROT_WRITE | D_VM_PROT_IS_MASK, &kr);
	expect_kr(kr, KERN_SUCCESS,
	    "a copy, read-write | VM_PROT_IS_MASK: masked to read, mapped");
	expect(kr == KERN_SUCCESS && strcmp((char *)m2 + pg, "page one") == 0 &&
	    mach_vm_protect(self, m2, pg, FALSE, VM_PROT_READ | VM_PROT_WRITE) !=
	    KERN_SUCCESS, "with the copy's contents, and read-only at most");
	if (kr == KERN_SUCCESS)
		mach_vm_deallocate(self, m2, 3 * pg);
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

	/*
	 * Into another task, as coreservicesd shares its memory with its
	 * clients: a child sends its task port and a reply port through a
	 * registered port it inherits; the parent maps a shared object into
	 * it and writes there; the child reads what the parent wrote.
	 */
	{
		struct {
			mach_msg_header_t h;
			mach_msg_body_t b;
			mach_msg_port_descriptor_t task;
			mach_msg_trailer_t t;
		} tm;
		struct {
			mach_msg_header_t h;
			mach_vm_address_t addr;
			mach_msg_trailer_t t;
		} am;
		mach_port_t rp, *reg;
		mach_msg_type_number_t nreg;
		mach_vm_address_t caddr = 0;
		pid_t pid;
		int st;

		mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &rp);
		mach_port_insert_right(self, rp, rp, MACH_MSG_TYPE_MAKE_SEND);
		mach_ports_register(self, &rp, 1);
		if ((pid = fork()) == 0) {
			mach_port_t me = mach_task_self(), cp;

			if (mach_ports_lookup(me, &reg, &nreg) != 0 || nreg < 1)
				_exit(2);
			mach_port_allocate(me, MACH_PORT_RIGHT_RECEIVE, &cp);
			memset(&tm, 0, sizeof(tm));
			tm.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
			    MACH_MSG_TYPE_MAKE_SEND) | MACH_MSGH_BITS_COMPLEX;
			tm.h.msgh_size = sizeof(tm) - sizeof(tm.t);
			tm.h.msgh_remote_port = reg[0];
			tm.h.msgh_local_port = cp;
			tm.b.msgh_descriptor_count = 1;
			tm.task.name = me;
			tm.task.disposition = MACH_MSG_TYPE_COPY_SEND;
			tm.task.type = MACH_MSG_PORT_DESCRIPTOR;
			if (mach_msg(&tm.h, MACH_SEND_MSG, tm.h.msgh_size, 0,
			    MACH_PORT_NULL, 0, MACH_PORT_NULL) != 0)
				_exit(3);
			memset(&am, 0, sizeof(am));
			if (mach_msg(&am.h, MACH_RCV_MSG, 0, sizeof(am), cp, 0,
			    MACH_PORT_NULL) != 0 || am.addr == 0)
				_exit(4);
			_exit(strcmp((char *)am.addr, "from the parent") == 0 ?
			    0 : 5);
		}
		memset(&tm, 0, sizeof(tm));
		kr = mach_msg(&tm.h, MACH_RCV_MSG, 0, sizeof(tm), rp, 0,
		    MACH_PORT_NULL);
		expect(kr == KERN_SUCCESS && tm.b.msgh_descriptor_count == 1,
		    "the child's task port arrives");
		size = pg;
		kr = mach_make_memory_entry_64(self, &size, 0,
		    VM_PROT_READ | VM_PROT_WRITE | MAP_MEM_NAMED_CREATE,
		    &entry, MACH_PORT_NULL);
		m1 = map_entry(entry, pg, 0, FALSE,
		    VM_PROT_READ | VM_PROT_WRITE, &kr);
		kr = mach_vm_map(tm.task.name, &caddr, pg, 0,
		    VM_FLAGS_ANYWHERE, entry, 0, FALSE, VM_PROT_READ,
		    VM_PROT_READ, VM_INHERIT_NONE);
		expect_kr(kr, KERN_SUCCESS, "mach_vm_map into the child");
		strcpy((char *)m1, "from the parent");
		memset(&am, 0, sizeof(am));
		am.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND, 0);
		am.h.msgh_size = sizeof(am) - sizeof(am.t);
		am.h.msgh_remote_port = tm.h.msgh_remote_port;
		am.addr = caddr;
		mach_msg(&am.h, MACH_SEND_MSG, am.h.msgh_size, 0,
		    MACH_PORT_NULL, 0, MACH_PORT_NULL);
		waitpid(pid, &st, 0);
		expect(WIFEXITED(st) && WEXITSTATUS(st) == 0,
		    "the child reads what the parent wrote there");
		mach_port_deallocate(self, tm.task.name);
		mach_port_deallocate(self, entry);
		mach_vm_deallocate(self, m1, pg);
		mach_ports_register(self, NULL, 0);
		mach_port_mod_refs(self, rp, MACH_PORT_RIGHT_RECEIVE, -1);
		mach_port_deallocate(self, rp);
	}

	/* nothing there */
	mach_vm_deallocate(self, src, 4 * pg);
	size = pg;
	kr = mach_make_memory_entry_64(self, &size, src,
	    VM_PROT_READ | MAP_MEM_VM_COPY, &entry, MACH_PORT_NULL);
	expect(kr != KERN_SUCCESS, "a copy of unmapped memory: refused");

	/*
	 * libdispatch's firehose buffer (os_log), as logd sees it: a
	 * purgeable anonymous region, its first page written, a read-only
	 * MAP_MEM_VM_SHARE entry for it, mapped read-only elsewhere; what
	 * the owner writes afterwards, to pages touched before and after
	 * the entry was made, shows in that mapping.
	 */
	{
		mach_vm_address_t fb = 0, view = 0;
		mach_vm_size_t fbsize = 64 * pg;
		volatile char *w;
		const volatile char *r;
		int i, seen;

		kr = mach_vm_map(self, &fb, fbsize, 0, VM_FLAGS_ANYWHERE |
		    VM_FLAGS_PURGABLE | VM_MAKE_TAG(VM_MEMORY_GENEALOGY),
		    MACH_PORT_NULL, 0, FALSE, VM_PROT_DEFAULT, VM_PROT_ALL,
		    VM_INHERIT_NONE);
		w = (volatile char *)fb;
		if (kr == KERN_SUCCESS)
			w[0] = 1;		/* the header, before the entry */
		size = fbsize;
		if (kr == KERN_SUCCESS)
			kr = mach_make_memory_entry_64(self, &size, fb,
			    VM_PROT_READ | MAP_MEM_VM_SHARE, &entry,
			    MACH_PORT_NULL);
		if (kr == KERN_SUCCESS)
			kr = mach_vm_map(self, &view, fbsize, 0,
			    VM_FLAGS_ANYWHERE, entry, 0, FALSE, VM_PROT_READ,
			    VM_PROT_READ, VM_INHERIT_NONE);
		expect(kr == KERN_SUCCESS,
		    "firehose's buffer: purgeable region, shared read-only "
		    "entry, mapped");
		if (kr == KERN_SUCCESS) {
			r = (const volatile char *)view;
			for (i = 0; i < 64; i++)
				w[i * pg + 7] = (char)(i + 2);
			w[0] = 99;
			for (seen = 0, i = 0; i < 64; i++)
				seen += r[i * pg + 7] == (char)(i + 2);
			expect(seen == 64 && r[0] == 99,
			    "writes after the entry, to touched and untouched "
			    "pages, show in its mapping");
			mach_vm_deallocate(self, view, fbsize);
			mach_port_deallocate(self, entry);
		}
		if (fb != 0)
			mach_vm_deallocate(self, fb, fbsize);
	}

	/*
	 * mach_vm_remap, as libobjc's block trampolines use it: two pages
	 * allocated, a code page remapped copy-on-write over the second
	 * (FIXED | OVERWRITE); then a byte copy of writable memory, and
	 * sharing (copy false), touched and untouched.
	 */
	{
		mach_vm_address_t tramp = 0, code, cp = 0, sh = 0, un, unt = 0;
		vm_prot_t cur = 0, max = 0;
		vm_address_t v = 0;
		char *c, *w;

		code = (mach_vm_address_t)(uintptr_t)&expect & ~(mach_vm_address_t)(pg - 1);
		kr = mach_vm_allocate(self, &tramp, 2 * pg, VM_FLAGS_ANYWHERE);
		if (kr == KERN_SUCCESS) {
			mach_vm_address_t t = tramp + pg;

			kr = mach_vm_remap(self, &t, pg, 0,
			    VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, self, code, TRUE,
			    &cur, &max, VM_INHERIT_SHARE);
			expect(kr == KERN_SUCCESS && t == tramp + pg &&
			    memcmp((void *)t, (void *)code, pg) == 0 &&
			    (cur & VM_PROT_EXECUTE) != 0 &&
			    (cur & VM_PROT_WRITE) == 0,
			    "mach_vm_remap: a code page copied over the second "
			    "of two (libobjc's trampolines), read-execute");
			if (kr != KERN_SUCCESS || t != tramp + pg)
				printf("  kr %#x, at %#llx (asked %#llx), cur %#x "
				    "max %#x\n", kr, (unsigned long long)t,
				    (unsigned long long)(tramp + pg), cur, max);
			mach_vm_deallocate(self, tramp, 2 * pg);
		}

		/* its own source: earlier cases deallocated src */
		{
			mach_vm_address_t mem = 0;

			(void)mach_vm_allocate(self, &mem, pg, VM_FLAGS_ANYWHERE);
			src = mem;
		}
		c = (char *)src;
		memset(c, 'a', pg);
		strcpy(c, "before the copy");
		kr = mach_vm_remap(self, &cp, pg, 0, VM_FLAGS_ANYWHERE, self,
		    src, TRUE, &cur, &max, VM_INHERIT_COPY);
		w = (char *)cp;
		expect(kr == KERN_SUCCESS && cp != 0 &&
		    strcmp(w, "before the copy") == 0 &&
		    (cur & VM_PROT_WRITE) != 0,
		    "a copy of writable memory, anywhere, with its bytes");
		if (kr != KERN_SUCCESS)
			printf("  kr %#x\n", kr);
		if (kr == KERN_SUCCESS) {
			strcpy(c, "source after");
			strcpy(w + 64, "copy after");
			expect(strcmp(w, "before the copy") == 0 &&
			    c[64] == 'a',
			    "and later writes stay on their side");
			mach_vm_deallocate(self, cp, pg);
		}

		kr = mach_vm_remap(self, &sh, pg, 0, VM_FLAGS_ANYWHERE, self,
		    src, FALSE, &cur, &max, VM_INHERIT_SHARE);
		w = (char *)sh;
		if (kr == KERN_SUCCESS) {
			strcpy(w + 128, "through the share");
			strcpy(c + 256, "through the source");
		}
		expect(kr == KERN_SUCCESS && sh != 0 &&
		    strcmp(c + 128, "through the share") == 0 &&
		    strcmp(w + 256, "through the source") == 0,
		    "sharing (copy false): writes show both ways");
		if (kr == KERN_SUCCESS)
			mach_vm_deallocate(self, sh, pg);

		/* untouched memory: an object made for it to share */
		kr = mach_vm_allocate(self, &un, 2 * pg, VM_FLAGS_ANYWHERE);
		if (kr == KERN_SUCCESS)
			kr = mach_vm_remap(self, &unt, 2 * pg, 0,
			    VM_FLAGS_ANYWHERE, self, un, FALSE, &cur, &max,
			    VM_INHERIT_SHARE);
		if (kr == KERN_SUCCESS)
			strcpy((char *)unt + pg, "untouched, then shared");
		expect(kr == KERN_SUCCESS && unt != 0 &&
		    strcmp((char *)un + pg, "untouched, then shared") == 0,
		    "sharing memory never touched: the source sees the write");
		if (kr == KERN_SUCCESS) {
			mach_vm_deallocate(self, unt, 2 * pg);
			mach_vm_deallocate(self, un, 2 * pg);
		}

		/* vm_remap (vm_map.defs), the same with vm_address_t */
		kr = vm_remap(self, &v, pg, 0, VM_FLAGS_ANYWHERE, self,
		    (vm_address_t)code, TRUE, &cur, &max, VM_INHERIT_SHARE);
		expect(kr == KERN_SUCCESS && v != 0 &&
		    memcmp((void *)v, (void *)code, pg) == 0,
		    "vm_remap: the same, through vm_map.defs");
		if (kr == KERN_SUCCESS)
			vm_deallocate(self, v, pg);
	}

	printf("memtest: %d/%d passed\n", passed, passed + failed);
	return (failed != 0);
}
