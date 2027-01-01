# mach.ko: NextBSD's Mach IPC (sys/compat/mach) as a loadable module, the
# same sources as `options COMPAT_MACH` (conf/files). darwin.ko depends on it.

.PATH: ${SRCTOP}/sys/compat/mach ${SRCTOP}/sys/compat/mach/ipc \
	${SRCTOP}/sys/compat/mach/kern

KMOD=	mach
SRCS=	clock_server.c compat_stubs.c host_priv_server.c iokit_kextd.c \
	iokit_notify.c \
	ipc_entry.c ipc_hash.c ipc_init.c ipc_kmsg.c ipc_kobject.c \
	ipc_mqueue.c ipc_notify.c ipc_object.c ipc_port.c ipc_pset.c \
	ipc_right.c ipc_space.c ipc_table.c ipc_thread.c mach_debug.c \
	mach_msg.c mach_port.c \
	ipc_host.c ipc_tt.c task.c thread_pool.c \
	mach_busystate.c mach_clock.c mach_convert.c mach_darwin.c \
	mach_host_priv.c \
	mach_host_server.c mach_host.c mach_misc.c mach_mk_timer.c \
	mach_module.c \
	mach_port_server.c mach_processor.c mach_semaphore.c mach_stats.c \
	mach_swap_triggers.c mach_syscall_wire.c mach_task.c mach_test.c \
	mach_thread.c mach_traps.c mach_vm_server.c mach_vm.c proc_info.c \
	task_server.c vm_map_server.c thread_act_server.c mach_thread_act.c \
	exc_user.c mach_exc_user.c mach_exception.c mach_audit.c \
	mach_task_ident.c mach_voucher.c mach_memory_entry.c mach_fileport.c \
	mach_work_interval.c mach_dobj.c \
	iokit.c iokit_server.c iokit_value.c \
	opt_compat_mach.h vnode_if.h

# As COMPAT_MACH_C in conf/kern.pre.mk; the code isn't -Werror clean.
CFLAGS+=	-DCOMPAT_MACH -DMACH_INTERNAL= -DAUDIT -I${SRCTOP}/sys/apple
WERROR=
# The kernel-client stubs: send through mach_msg_rpc_from_kernel, not mach_msg.
CFLAGS.exc_user.c=	-D_MIG_KERNEL_SPECIFIC_CODE_=1
CFLAGS.mach_exc_user.c=	-D_MIG_KERNEL_SPECIFIC_CODE_=1
# The shim goes into the module's own sources only. kmod.mk compiles
# genoffset.c with CFLAGS too, and through the shim's headers it would
# reach sys/kpilite.h before its GENOFFSET: in a kernel build (tied
# modules) genoffset.o then needs the offset.inc it generates.
.for _src in ${SRCS:M*.c}
CFLAGS.${_src}+=	-include ${SRCTOP}/sys/compat/mach/compat_shim.h
.endfor

# What darwin.ko calls directly (compat/darwin/darwin.h).
EXPORT_SYMS=	mach_darwin_thread_port mach_darwin_port_to_thread \
		mach_darwin_port_deallocate semaphore_signal_internal_trap \
		semaphore_wait_names mach_thread_dispatch_qaddr_hook \
		mach_exception_triage \
		sys_semaphore_signal_trap sys_semaphore_signal_all_trap \
		sys_semaphore_signal_thread_trap sys_semaphore_wait_trap \
		sys_semaphore_wait_signal_trap sys_semaphore_timedwait_trap \
		sys_semaphore_timedwait_signal_trap \
		iokit_registry_root iokit_entry_create iokit_entry_attach \
		iokit_entry_set_location iokit_entry_set_plane_name \
		iokit_entry_set_property iokit_entry_hide_property \
		iokit_entry_detach \
		iokit_entry_set_userclient iokit_registry_reset \
		iokit_entry_id iokit_entry_publish \
		iokit_value_dict iokit_value_array iokit_value_string \
		iokit_value_symbol iokit_value_data iokit_value_number \
		iokit_value_bool iokit_value_hold iokit_value_rele \
		iokit_value_dict_set iokit_value_array_add \
		iokit_value_dict_get iokit_value_cstr \
		mach_dobj_port_alloc mach_dobj_copyout_send mach_dobj_lookup \
		mach_dobj_senders mach_dobj_port_destroy mach_dobj_drain \
		iokit_connect_trap

.include <bsd.kmod.mk>
