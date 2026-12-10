project(darling-libsystem_kernel)

cmake_minimum_required(VERSION 3.13)
if(COMMAND cmake_policy)
	cmake_policy(SET CMP0003 NEW)
	cmake_policy(SET CMP0018 NEW)
endif(COMMAND cmake_policy)

include_directories(${CMAKE_CURRENT_SOURCE_DIR})

# DARLING_NATIVE_KERNEL: the kernel implements Darwin's system call ABI itself (svc #0x80, Mach traps;
# FreeBSD with darwin.ko). libsystem_kernel is then Apple's libsyscall with its own trap stubs: no
# emulation layer (Linux syscalls, darlingserver) and no libkqueue (the kernel has kqueue).
if (NOT DARLING_NATIVE_KERNEL)
	add_subdirectory(emulation)
else()
	# The release the native kernel reports (FreeBSD darwin.ko: the macOS 27 stub
	# FreeBSD boots from, kern.osrelease/osversion/osproductversion), published as the
	# emulation layer does, so SystemVersion.plist and the kernel agree.
	set_property(GLOBAL PROPERTY DARLING_KERNEL_RELEASE "27.2.0")
	set_property(GLOBAL PROPERTY DARLING_OS_BUILD_VERSION "26B131")
	set_property(GLOBAL PROPERTY DARLING_OS_PRODUCT_VERSION "27.2.1")
endif()

# The SSE options are for the Intel slices only
darling_archs(_sse_archs FAMILY x86)
darling_xarch_flags(_sse_flags ARCHS ${_sse_archs} OPTIONS -msse -msse2 -msse3)
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${_sse_flags}")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -w -fblocks -ffreestanding")

# Why -bind_at_load is necessary:
# I couldn't find something like -Bsymbolic in Apple's ld
# -> internal functions are being resolved by dyld
# -> dyld places stubs -> stubs go into dyld_stub_binder at first use
# -> there is a temporary loss of 16-byte stack alignment in __darling_bsd_syscall
# -> dyld_stub_binder checks for this and bails out with a SIGSEGV
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -D__DARWIN_UNIX03 -fPIC -w -nostdinc -Wl,-bind_at_load")
set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -nostdlib")

#set(DYLIB_INSTALL_NAME "/usr/lib/system/libsystem_c.dylib")
#add_darling_library(fakelibc SHARED fakelibc.c)
#make_fat(fakelibc)
#set(DYLIB_INSTALL_NAME "/usr/lib/system/libdyld.dylib")
#add_darling_library(fakedyld SHARED fakedyld.c)
#make_fat(fakedyld)

add_definitions(-DHAVE_STDINT_H=1)
add_definitions(-DPRIVATE=1)

add_subdirectory(libsyscall)

if (DARLING_NATIVE_KERNEL)
	# No ELF loader: _elfcalls is NULL (native/elfcalls.c). No darlingserver: its IOSurface
	# service calls fail with ENOSYS (native/iosurface.c). One PID namespace and no platform
	# identity service (native/host.c).
	add_darling_object_library(native_elfcalls native/elfcalls.c native/iosurface.c native/host.c)
	set(system_kernel_emulation_objects $<TARGET_OBJECTS:native_elfcalls>)
	set(system_kernel_dyld_emulation_objects "")
else()
	set(system_kernel_emulation_objects $<TARGET_OBJECTS:kqueue> $<TARGET_OBJECTS:emulation>)
	set(system_kernel_dyld_emulation_objects $<TARGET_OBJECTS:emulation_dyld>)
endif()

set(DYLIB_INSTALL_NAME "/usr/lib/system/libsystem_kernel.dylib")
add_circular(system_kernel FAT
	OBJECTS
		$<IF:$<BOOL:${BUILD_TARGET_32BIT}>,$<TARGET_OBJECTS:libsyscall_32>,>
		$<IF:$<BOOL:${BUILD_TARGET_64BIT}>,$<TARGET_OBJECTS:libsyscall_64>,>
		$<TARGET_OBJECTS:libsyscall>
		${libsyscall_pre1050_objects}
		$<TARGET_OBJECTS:libsyscall_dynamic>
		${system_kernel_emulation_objects}
	SIBLINGS
		system_c
		compiler_rt
		system_dyld
	DEPENDENCIES
		libsimple_darling
	UPWARD
		system_malloc
		system_pthread
)
#target_link_libraries(system_kernel system_duct platform_static32 platform_static64)
make_fat(system_kernel)

if (BUILD_TARGET_32BIT)
	add_library(system_kernel_static32 STATIC
		$<TARGET_OBJECTS:libsyscall_32>
		$<TARGET_OBJECTS:libsyscall>
		${libsyscall_pre1050_objects}
		${system_kernel_dyld_emulation_objects}
	)
	target_link_libraries(system_kernel_static32 PRIVATE
		libsimple_darling
	)
endif()

if (BUILD_TARGET_64BIT)
	add_library(system_kernel_static64 STATIC
		$<TARGET_OBJECTS:libsyscall_64>
		$<TARGET_OBJECTS:libsyscall>
		${libsyscall_pre1050_objects}
		${system_kernel_dyld_emulation_objects}
	)
	target_link_libraries(system_kernel_static64 PRIVATE
		libsimple_darling
	)
endif()

install(TARGETS system_kernel DESTINATION libexec/darling/usr/lib/system)

add_dependencies(system_kernel migcom)
