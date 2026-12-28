// A program's own operator new and delete replace the default ones for every
// library too (C++ standard, [replacement.functions]), also in a program
// linked with chained fixups. dyld only looked for replacements in the weak
// binding tables, which such a program doesn't have: libc++ then freed
// memory from the program's operator new with free(), and std::thread
// crashed at the thread's exit.
//
// Link with -lc++, once with -fixup_chains and once with -no_fixup_chains.
#include <stddef.h>
#include <stdio.h>

static _Alignas(16) char pool[4096];
static size_t used;
static int news, deletes, foreign;

void *op_new(size_t) __asm__("__Znwm");
void op_delete(void *) __asm__("__ZdlPv");
void op_delete_sized(void *, size_t) __asm__("__ZdlPvm");

// In the order of their symbol names: dyld expects the weak binding table
// sorted, and lld keeps the order of the object file.
void op_delete(void *p)
{
	deletes++;
	if ((char *)p < pool || (char *)p >= pool + sizeof(pool))
		foreign++;
}

void op_delete_sized(void *p, size_t size)
{
	op_delete(p);
}

void *op_new(size_t size)
{
	void *p = pool + used;

	used += (size + 15) & ~(size_t)15;
	news++;
	return used <= sizeof(pool) ? p : NULL;
}

// std::__thread_struct: libc++ allocates and frees its insides itself.
extern void thread_struct_init(void *) __asm__("__ZNSt3__115__thread_structC1Ev");
extern void thread_struct_destroy(void *) __asm__("__ZNSt3__115__thread_structD1Ev");

int main(void)
{
	void *object = NULL;

	thread_struct_init(&object);
	if (news != 1 || (char *)object < pool || (char *)object >= pool + sizeof(pool)) {
		printf("FAIL: libc++ doesn't use the program's operator new\n");
		return 1;
	}
	thread_struct_destroy(&object);
	if (deletes != 1 || foreign != 0) {
		printf("FAIL: libc++ doesn't use the program's operator delete\n");
		return 1;
	}
	printf("PASS\n");
	return 0;
}
