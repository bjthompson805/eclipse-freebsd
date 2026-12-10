/*
 * Native kernel (DARLING_NATIVE_KERNEL: FreeBSD with darwin.ko).
 *
 * On Linux, mldr hands the emulation layer a table of ELF loader functions
 * (struct elf_calls, src/startup/mldr/elfcalls), published as _elfcalls
 * (emulation/src/other/mach/lkm.c). Frameworks use it to reach host ELF
 * libraries, and check it for NULL where a host library is optional.
 *
 * A native kernel runs no ELF code in a Darwin process: there is no loader, so
 * _elfcalls is NULL. Code that needs a host library either takes its path for a
 * missing one, or, in native mode, loads the Mach-O build of that library
 * (/usr/lib/native, src/native/macho) with dyld instead.
 */
#include <stddef.h>

struct elf_calls;

__attribute__((visibility("default")))
struct elf_calls* _elfcalls = NULL;

#if defined(__aarch64__)
__attribute__((visibility("default")))
size_t _elfcalls_size = 0;
#endif
