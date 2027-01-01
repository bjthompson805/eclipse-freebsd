

#include <sys/cdefs.h>
__FBSDID("$FreeBSD$");

#include <sys/types.h>
#include <sys/malloc.h>
#include <sys/param.h>
#include <sys/kernel.h>
#include <sys/systm.h>
#include <sys/signal.h>
#include <sys/proc.h>
#include <sys/eventhandler.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/pcpu.h>
#include <sys/resource.h>	/* read_cpu_time() */
#include <sys/smp.h>		/* mp_ncpus */
#include <sys/counter.h>
#include <sys/vmmeter.h>	/* vm_cnt, vm_free_count(), vm_wire_count() */

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/vm_kern.h>		/* kernel_map */
#include <vm/vm_extern.h>	/* vm_active_count(), vm_inactive_count() */

#include <sys/mach/mach_types.h>


#include <sys/mach/host_special_ports.h>
#include <sys/mach/host.h>
#include <sys/mach/host_notify.h>
#include <sys/mach/ipc/ipc_port.h>
#include <sys/mach/ipc/ipc_space.h>
#include <sys/mach/ipc/ipc_kmsg.h>
#include <sys/mach/ipc/ipc_mqueue.h>
#include <sys/mach/mach_host_server.h>

host_data_t	realhost;

/*
 * host_set/get_atm_diagnostic_flag (mach_host 225, 226), xnu host.c and
 * atm.c: the machine-wide diagnostic flags libtrace reads from the
 * commpage (atm_diagnostic_config), which diagnosticd sets when it starts
 * and exits without ("Unable to set global diagnostic flag").  The value
 * is kept here; darwin.ko, which owns the commpage, writes it there
 * through mach_darwin_atm_hook and refills it from here when it loads.
 * xnu wants an entitlement to set it, which nothing parses here: root
 * stands in (in a jail too: the commpage is the machine's, as on a Mac).
 */
uint32_t	mach_atm_diagnostic_config;
void		(*mach_darwin_atm_hook)(uint32_t config);

kern_return_t	host_set_atm_diagnostic_flag(host_t host, uint32_t flag);
kern_return_t	host_get_atm_diagnostic_flag(host_t host, uint32_t *flagp);

kern_return_t
host_set_atm_diagnostic_flag(host_t host, uint32_t flag)
{
	void (*hook)(uint32_t) = mach_darwin_atm_hook;

	if (host == HOST_NULL)
		return (KERN_INVALID_ARGUMENT);
	if (curthread->td_ucred->cr_uid != 0)
		return (KERN_NO_ACCESS);
	atomic_store_32(&mach_atm_diagnostic_config, flag);
	if (hook != NULL)
		hook(flag);
	return (KERN_SUCCESS);
}

kern_return_t
host_get_atm_diagnostic_flag(host_t host, uint32_t *flagp)
{

	if (host == HOST_NULL)
		return (KERN_INVALID_ARGUMENT);
	*flagp = atomic_load_32(&mach_atm_diagnostic_config);
	return (KERN_SUCCESS);
}

/* host_create_mach_voucher is in mach_voucher.c. */

/* host_get_clock_service is in mach_clock.c. */

/*
 * host_info / host_statistics (nextbsd-userland#93, group 6).
 *
 * Flavor codes and layouts are Apple's (userland include/mach/host_info.h
 * for HOST_VM_INFO; sys/mach/host_info.h for the rest).  As in XNU, a
 * count too short for a known flavor is KERN_FAILURE; an unknown flavor
 * is KERN_INVALID_ARGUMENT.
 */
CTASSERT(sizeof(struct host_basic_info) == 48);
CTASSERT(HOST_BASIC_INFO_COUNT == 12);
CTASSERT(HOST_SCHED_INFO_COUNT == 2);
CTASSERT(HOST_PRIORITY_INFO_COUNT == 8);
CTASSERT(HOST_VM_INFO_COUNT == 15);

int
host_info(
	host_t host,
	host_flavor_t flavor,
	host_info_t host_info_out,
	mach_msg_type_number_t *host_info_outCnt
)
{
	if (host == HOST_NULL || host_info_out == NULL ||
	    host_info_outCnt == NULL)
		return (KERN_INVALID_ARGUMENT);

	switch (flavor) {
	case HOST_BASIC_INFO: {
		host_basic_info_t bi = (host_basic_info_t)host_info_out;
		uint64_t mem = (uint64_t)ptoa((uint64_t)physmem);

		if (*host_info_outCnt < HOST_BASIC_INFO_OLD_COUNT)
			return (KERN_FAILURE);

		bi->max_cpus = mp_ncpus;
		bi->avail_cpus = mp_ncpus;
		bi->memory_size = (natural_t)MIN(mem, (uint64_t)0x80000000);
#if defined(__amd64__)
		bi->cpu_type = CPU_TYPE_X86_64;
		bi->cpu_subtype = CPU_SUBTYPE_X86_64_ALL;
#elif defined(__aarch64__)
		bi->cpu_type = CPU_TYPE_ARM64;
		bi->cpu_subtype = CPU_SUBTYPE_ARM64_ALL;
#else
		bi->cpu_type = 0;
		bi->cpu_subtype = 0;
#endif
		if (*host_info_outCnt < HOST_BASIC_INFO_COUNT) {
			*host_info_outCnt = HOST_BASIC_INFO_OLD_COUNT;
			break;
		}
		bi->cpu_threadtype = 0;		/* CPU_THREADTYPE_NONE */
		bi->physical_cpu = mp_ncpus;
		bi->physical_cpu_max = mp_ncpus;
		bi->logical_cpu = mp_ncpus;
		bi->logical_cpu_max = mp_ncpus;
		bi->max_mem = mem;
		*host_info_outCnt = HOST_BASIC_INFO_COUNT;
		break;
	}

	case HOST_SCHED_INFO: {
		host_sched_info_t si = (host_sched_info_t)host_info_out;
		integer_t tick_ms = (hz > 0 && hz <= 1000) ? 1000 / hz : 1;

		if (*host_info_outCnt < HOST_SCHED_INFO_COUNT)
			return (KERN_FAILURE);
		/* Both in milliseconds; FreeBSD's granularity is one tick. */
		si->min_timeout = tick_ms;
		si->min_quantum = tick_ms;
		*host_info_outCnt = HOST_SCHED_INFO_COUNT;
		break;
	}

	case HOST_PRIORITY_INFO: {
		host_priority_info_t pi = (host_priority_info_t)host_info_out;

		if (*host_info_outCnt < HOST_PRIORITY_INFO_COUNT)
			return (KERN_FAILURE);
		/*
		 * Mach priority space (0..127, higher is more urgent), the
		 * values XNU reports.  Callers interpret these as Mach
		 * priorities, not FreeBSD ones.
		 */
		pi->kernel_priority = 80;	/* MINPRI_KERNEL */
		pi->system_priority = 80;	/* MINPRI_KERNEL */
		pi->server_priority = 64;	/* MINPRI_RESERVED */
		pi->user_priority = 31;		/* BASEPRI_DEFAULT */
		pi->depress_priority = 0;	/* DEPRESSPRI */
		pi->idle_priority = 0;		/* IDLEPRI */
		pi->minimum_priority = 0;	/* MINPRI_USER */
		pi->maximum_priority = 79;	/* MAXPRI_RESERVED */
		*host_info_outCnt = HOST_PRIORITY_INFO_COUNT;
		break;
	}

	default:
		return (KERN_INVALID_ARGUMENT);
	}

	return (KERN_SUCCESS);
}

int
host_kernel_version(
	host_t host,
	kernel_version_t kernel_version
)
UNSUPPORTED;

int
host_page_size(
	host_t host,
	vm_size_t *out_page_size
)
UNSUPPORTED;

/*
 * CPU time since boot by state, in the SDK's order (mach/machine.h; the
 * header here has an older one) and xnu's unit, hundredths of a second.
 * Interrupt time is system time, as xnu counts it.
 */
#define	D_CPU_STATE_USER		0
#define	D_CPU_STATE_SYSTEM		1
#define	D_CPU_STATE_IDLE		2
#define	D_CPU_STATE_NICE		3
#define	D_CPU_STATE_MAX			4
#define	D_PROCESSOR_CPU_LOAD_INFO	2

static void
host_cpu_ticks(const long *cp_time, natural_t *ticks)
{
	uint64_t rate = stathz != 0 ? stathz : hz;

#define	TICKS(t)	((natural_t)((uint64_t)(t) * 100 / rate))
	ticks[D_CPU_STATE_USER] = TICKS(cp_time[CP_USER]);
	ticks[D_CPU_STATE_SYSTEM] = TICKS(cp_time[CP_SYS] + cp_time[CP_INTR]);
	ticks[D_CPU_STATE_IDLE] = TICKS(cp_time[CP_IDLE]);
	ticks[D_CPU_STATE_NICE] = TICKS(cp_time[CP_NICE]);
#undef TICKS
}

/*
 * host_processor_info: an array with an entry for each processor, returned
 * out of line (an M_MACH_VM buffer, which vm_map_copyin takes).  Activity
 * Monitor quits without PROCESSOR_CPU_LOAD_INFO.
 */
int
host_processor_info(
	host_t host,
	processor_flavor_t flavor,
	natural_t *out_processor_count,
	processor_info_array_t *out_processor_info,
	mach_msg_type_number_t *out_processor_infoCnt
)
{
	struct processor_basic_info *bi;
	vm_map_copy_t copy;
	natural_t *buf;
	size_t each;
	int cpu, n = 0;

	if (host == HOST_NULL)
		return (KERN_INVALID_ARGUMENT);
	switch (flavor) {
	case PROCESSOR_BASIC_INFO:
		each = PROCESSOR_BASIC_INFO_COUNT;
		break;
	case D_PROCESSOR_CPU_LOAD_INFO:
		each = D_CPU_STATE_MAX;
		break;
	default:
		return (KERN_INVALID_ARGUMENT);
	}
	buf = malloc(mp_ncpus * each * sizeof(natural_t), M_MACH_VM,
	    M_WAITOK | M_ZERO);
	CPU_FOREACH(cpu) {
		if (n == mp_ncpus)
			break;
		if (flavor == PROCESSOR_BASIC_INFO) {
			bi = (struct processor_basic_info *)(buf + n * each);
#if defined(__aarch64__)
			bi->cpu_type = CPU_TYPE_ARM64;
			bi->cpu_subtype = CPU_SUBTYPE_ARM64_ALL;
#endif
			bi->running = TRUE;
			bi->slot_num = n;
			bi->is_master = n == 0;
		} else
			host_cpu_ticks(pcpu_find(cpu)->pc_cp_time,
			    buf + n * each);
		n++;
	}
	if (vm_map_copyin(kernel_map, (vm_offset_t)buf,
	    n * each * sizeof(natural_t), FALSE, &copy) != KERN_SUCCESS)
		return (KERN_RESOURCE_SHORTAGE);
	*out_processor_count = n;
	*out_processor_info = (processor_info_array_t)copy;
	*out_processor_infoCnt = n * each;
	return (KERN_SUCCESS);
}

int
host_register_mach_voucher_attr_manager(
	host_t host,
	mach_voucher_attr_manager_t attr_manager,
	mach_voucher_attr_value_handle_t default_value,
	mach_voucher_attr_key_t *new_key,
	ipc_voucher_attr_control_t *new_attr_control
)
UNSUPPORTED;

int
host_register_well_known_mach_voucher_attr_manager(
	host_t host,
	mach_voucher_attr_manager_t attr_manager,
	mach_voucher_attr_value_handle_t default_value,
	mach_voucher_attr_key_t key,
	ipc_voucher_attr_control_t *new_attr_control
)
UNSUPPORTED;

/*
 * host_request_notification, as xnu's osfmk/kern/host_notify.c: for
 * HOST_NOTIFY_CALENDAR_CHANGE and HOST_NOTIFY_CALENDAR_SET, every caller's
 * send-once right is kept on that type's list (a port may be on it more
 * than once).  When settime() steps the wall clock (settimeofday(2),
 * clock_settime(2)), the time_set eventhandler (patches/0061) does what
 * xnu's clock_set_calendar_microtime does: posts host_calendar_changed
 * (950) to every CHANGE registration and host_calendar_set (951) to every
 * SET one, emptying both lists; libdispatch registers again on receipt.
 * The posts use MACH_SEND_ALWAYS on send-once rights, so they never
 * block, and a dead port just drops the message.
 *
 * libdispatch registers HOST_NOTIFY_CALENDAR_SET.  This took only CHANGE
 * once, and failing a request destroys its send-once right, which sends
 * the registrant a send-once notification: the Apple root's
 * UserEventAgent registers again on any message, ~28,000 times a second.
 *
 * xnu drops an entry when its port dies (a port request); here, a new
 * registration first drops the type's entries whose ports are dead, so
 * a list holds at most the live registrations plus the ones that died
 * since the last.
 */
struct host_notify_entry {
	TAILQ_ENTRY(host_notify_entry) link;
	ipc_port_t	port;			/* a send-once right */
};
TAILQ_HEAD(host_notify_list, host_notify_entry);

static MALLOC_DEFINE(M_MACH_HOST_NOTIFY, "mach host notify",
    "host_request_notification registrations");
static struct mtx host_calendar_mtx;
MTX_SYSINIT(host_calendar, &host_calendar_mtx, "mach host calendar notify",
    MTX_DEF);
static struct host_notify_list host_notify_queue[HOST_NOTIFY_TYPE_MAX + 1] = {
	TAILQ_HEAD_INITIALIZER(host_notify_queue[0]),
	TAILQ_HEAD_INITIALIZER(host_notify_queue[1]),
};
static const mach_msg_id_t host_notify_replyid[HOST_NOTIFY_TYPE_MAX + 1] = {
	HOST_CALENDAR_CHANGED_REPLYID,
	HOST_CALENDAR_SET_REPLYID,
};

typedef struct {
	mach_msg_header_t		hdr;
	mach_msg_format_0_trailer_t	trailer;
} host_calendar_changed_msg_t;

/* Moves list's entries whose ports are dead to dead. */
static void
host_notify_prune(struct host_notify_list *list, struct host_notify_list *dead)
{
	struct host_notify_entry *e, *next;
	boolean_t active;

	mtx_assert(&host_calendar_mtx, MA_OWNED);
	TAILQ_FOREACH_SAFE(e, list, link, next) {
		ip_lock(e->port);
		active = ip_active(e->port);
		ip_unlock(e->port);
		if (!active) {
			TAILQ_REMOVE(list, e, link);
			TAILQ_INSERT_TAIL(dead, e, link);
		}
	}
}

/* Releases the entries' rights and frees them. */
static void
host_notify_free(struct host_notify_list *list)
{
	struct host_notify_entry *e;

	while ((e = TAILQ_FIRST(list)) != NULL) {
		TAILQ_REMOVE(list, e, link);
		ipc_port_release_sonce(e->port);
		free(e, M_MACH_HOST_NOTIFY);
	}
}

int
host_request_notification(
	host_t host,
	host_flavor_t notify_type,
	mach_port_t notify_port
)
{
	struct host_notify_list dead = TAILQ_HEAD_INITIALIZER(dead);
	struct host_notify_entry *e;
	ipc_port_t port = (ipc_port_t)notify_port;
	boolean_t kernel_port;

	if (host == HOST_NULL)
		return (KERN_INVALID_ARGUMENT);
	if (!IP_VALID(port))
		return (KERN_INVALID_CAPABILITY);
	if (notify_type < 0 || notify_type > HOST_NOTIFY_TYPE_MAX)
		return (KERN_INVALID_ARGUMENT);
	/* A kernel-owned port would be dispatched to a kobject server. */
	ip_lock(port);
	kernel_port = (port->ip_receiver == ipc_space_kernel);
	ip_unlock(port);
	if (kernel_port)
		return (KERN_INVALID_CAPABILITY);

	/* Success consumes the send-once right (ipc_kobject_server). */
	e = malloc(sizeof(*e), M_MACH_HOST_NOTIFY, M_WAITOK);
	e->port = port;
	mtx_lock(&host_calendar_mtx);
	host_notify_prune(&host_notify_queue[notify_type], &dead);
	TAILQ_INSERT_TAIL(&host_notify_queue[notify_type], e, link);
	mtx_unlock(&host_calendar_mtx);
	host_notify_free(&dead);
	return (KERN_SUCCESS);
}

/* Posts msgh_id to every entry of list, consuming them. */
static void
host_notify_all(struct host_notify_list *list, mach_msg_id_t msgh_id)
{
	struct host_notify_entry *e;
	ipc_port_t port;
	ipc_kmsg_t kmsg;
	host_calendar_changed_msg_t *m;
	boolean_t kernel_port;

	while ((e = TAILQ_FIRST(list)) != NULL) {
		TAILQ_REMOVE(list, e, link);
		port = e->port;
		free(e, M_MACH_HOST_NOTIFY);

		ip_lock(port);
		kernel_port = (port->ip_receiver == ipc_space_kernel);
		ip_unlock(port);
		kmsg = IKM_NULL;
		if (!kernel_port)
			kmsg = ikm_alloc(sizeof *m);
		if (kmsg == IKM_NULL) {
			ipc_port_release_sonce(port);
			continue;
		}
		ikm_init(kmsg, sizeof *m);
		m = (host_calendar_changed_msg_t *)kmsg->ikm_header;

		m->hdr.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_PORT_SEND_ONCE,
		    0);
		m->hdr.msgh_local_port = MACH_PORT_NULL;
		m->hdr.msgh_remote_port = (mach_port_t)port; /* the send's */
		m->hdr.msgh_voucher_port = 0;
		m->hdr.msgh_id = msgh_id;
		m->hdr.msgh_size = (mach_msg_size_t)
		    (sizeof(*m) - sizeof(mach_msg_format_0_trailer_t));
		/* the whole trailer: ipc_mqueue_send_always sets it */
		ipc_mqueue_send_always(kmsg);
	}
}

static void
host_notify_calendar_change(void *arg __unused)
{
	struct host_notify_list lists[HOST_NOTIFY_TYPE_MAX + 1];
	int i;

	mtx_lock(&host_calendar_mtx);
	for (i = 0; i <= HOST_NOTIFY_TYPE_MAX; i++) {
		TAILQ_INIT(&lists[i]);
		TAILQ_CONCAT(&lists[i], &host_notify_queue[i], link);
	}
	mtx_unlock(&host_calendar_mtx);
	for (i = 0; i <= HOST_NOTIFY_TYPE_MAX; i++)
		host_notify_all(&lists[i], host_notify_replyid[i]);
}

static eventhandler_tag host_calendar_tag;

static void
host_calendar_sysinit(void *arg __unused)
{

	host_calendar_tag = EVENTHANDLER_REGISTER(time_set,
	    host_notify_calendar_change, NULL, EVENTHANDLER_PRI_ANY);
}
/* After SI_SUB_EVENTHANDLER; same slot as mach_busystate.c. */
SYSINIT(host_calendar, SI_SUB_KLD, SI_ORDER_ANY, host_calendar_sysinit, NULL);

/*
 * m5: compat/mach is a loadable module (mach.ko) and can be unloaded.
 * The entries go; their ports' references stay (ipc_init.c's
 * SYSUNINIT, same subsystem and order, may already have destroyed the
 * port zone; no process has Mach state by now).
 */
static void
host_calendar_sysuninit(void *arg __unused)
{
	struct host_notify_entry *e;
	int i;

	EVENTHANDLER_DEREGISTER(time_set, host_calendar_tag);
	mtx_lock(&host_calendar_mtx);
	for (i = 0; i <= HOST_NOTIFY_TYPE_MAX; i++)
		while ((e = TAILQ_FIRST(&host_notify_queue[i])) != NULL) {
			TAILQ_REMOVE(&host_notify_queue[i], e, link);
			free(e, M_MACH_HOST_NOTIFY);
		}
	mtx_unlock(&host_calendar_mtx);
}
SYSUNINIT(host_calendar, SI_SUB_KLD, SI_ORDER_ANY, host_calendar_sysuninit,
    NULL);

int
host_statistics(
	host_t host_priv,
	host_flavor_t flavor,
	host_info_t host_info_out,
	mach_msg_type_number_t *host_info_outCnt
)
{
	if (host_priv == HOST_NULL || host_info_out == NULL ||
	    host_info_outCnt == NULL)
		return (KERN_INVALID_ARGUMENT);

	switch (flavor) {
	case HOST_VM_INFO: {
		vm_statistics_t vs = (vm_statistics_t)host_info_out;
		mach_msg_type_number_t cnt = *host_info_outCnt;

		if (cnt < HOST_VM_INFO_REV0_COUNT)
			return (KERN_FAILURE);

		/* Page counts and event counters, truncated to 32 bits. */
		vs->free_count = (integer_t)vm_free_count();
		vs->active_count = (integer_t)vm_active_count();
		vs->inactive_count = (integer_t)vm_inactive_count();
		vs->wire_count = (integer_t)vm_wire_count();
		vs->zero_fill_count = (integer_t)VM_CNT_FETCH(v_zfod);
		vs->reactivations = (integer_t)VM_CNT_FETCH(v_reactivated);
		vs->pageins = (integer_t)(VM_CNT_FETCH(v_vnodepgsin) +
		    VM_CNT_FETCH(v_swappgsin));
		vs->pageouts = (integer_t)(VM_CNT_FETCH(v_vnodepgsout) +
		    VM_CNT_FETCH(v_swappgsout));
		vs->faults = (integer_t)VM_CNT_FETCH(v_vm_faults);
		vs->cow_faults = (integer_t)VM_CNT_FETCH(v_cow_faults);
		vs->lookups = 0;	/* no Mach object cache */
		vs->hits = 0;
		*host_info_outCnt = HOST_VM_INFO_REV0_COUNT;

		if (cnt < HOST_VM_INFO_REV1_COUNT)
			break;
		vs->purgeable_count = 0;	/* no purgeable memory */
		vs->purges = 0;
		*host_info_outCnt = HOST_VM_INFO_REV1_COUNT;

		if (cnt < HOST_VM_INFO_REV2_COUNT)
			break;
		vs->speculative_count = 0;
		*host_info_outCnt = HOST_VM_INFO_REV2_COUNT;
		break;
	}

	case HOST_CPU_LOAD_INFO: {
		long cp_time[CPUSTATES];

		if (*host_info_outCnt < D_CPU_STATE_MAX)
			return (KERN_FAILURE);
		read_cpu_time(cp_time);
		host_cpu_ticks(cp_time, (natural_t *)host_info_out);
		*host_info_outCnt = D_CPU_STATE_MAX;
		break;
	}

	default:
		return (KERN_INVALID_ARGUMENT);
	}

	return (KERN_SUCCESS);
}

/*
 * host_statistics64, as xnu osfmk/kern/host.c (vm_stats for HOST_VM_INFO64;
 * other flavors go to host_statistics). Fields FreeBSD has no counterpart
 * for are 0, my choice: lookups/hits (no Mach object cache), purgeable and
 * purges, speculative, the compressor's (FreeBSD has no compressed pager),
 * throttled, and the file-backed/anonymous split. The laundry queue (dirty
 * inactive pages) counts as inactive, where xnu keeps dirty pages too;
 * swapins/swapouts are the swap pager's page-ins and page-outs. The
 * HOST_EXTMOD_INFO64 counters are not kept: all 0.
 */
/* the SDK's values, printed by a Darwin program */
CTASSERT(sizeof(struct vm_statistics64) == 152);
CTASSERT(HOST_VM_INFO64_REV1_COUNT == 38);
CTASSERT(HOST_VM_INFO64_REV0_COUNT == 24);
CTASSERT(HOST_EXTMOD_INFO64_COUNT == 12);

int
host_statistics64(
	host_t host_priv,
	host_flavor_t flavor,
	host_info64_t host_info64_out,
	mach_msg_type_number_t *host_info64_outCnt
)
{
	if (host_priv == HOST_NULL)
		return (KERN_INVALID_HOST);
	if (host_info64_out == NULL || host_info64_outCnt == NULL)
		return (KERN_INVALID_ARGUMENT);

	switch (flavor) {
	case HOST_VM_INFO64: {
		vm_statistics64_t vs = (vm_statistics64_t)host_info64_out;
		mach_msg_type_number_t cnt = *host_info64_outCnt;

		if (cnt < HOST_VM_INFO64_REV0_COUNT)
			return (KERN_FAILURE);
		memset(vs, 0, cnt >= HOST_VM_INFO64_REV1_COUNT ?
		    sizeof(*vs) : HOST_VM_INFO64_REV0_COUNT * sizeof(integer_t));
		vs->free_count = vm_free_count();
		vs->active_count = vm_active_count();
		vs->inactive_count = vm_inactive_count() + vm_laundry_count();
		vs->wire_count = vm_wire_count();
		vs->zero_fill_count = VM_CNT_FETCH(v_zfod);
		vs->reactivations = VM_CNT_FETCH(v_reactivated);
		vs->pageins = VM_CNT_FETCH(v_vnodepgsin) +
		    VM_CNT_FETCH(v_swappgsin);
		vs->pageouts = VM_CNT_FETCH(v_vnodepgsout) +
		    VM_CNT_FETCH(v_swappgsout);
		vs->faults = VM_CNT_FETCH(v_vm_faults);
		vs->cow_faults = VM_CNT_FETCH(v_cow_faults);
		*host_info64_outCnt = HOST_VM_INFO64_REV0_COUNT;

		if (cnt < HOST_VM_INFO64_REV1_COUNT)
			break;
		vs->swapins = VM_CNT_FETCH(v_swappgsin);
		vs->swapouts = VM_CNT_FETCH(v_swappgsout);
		*host_info64_outCnt = HOST_VM_INFO64_REV1_COUNT;
		break;
	}

	case HOST_EXTMOD_INFO64:
		if (*host_info64_outCnt < HOST_EXTMOD_INFO64_COUNT)
			return (KERN_FAILURE);
		memset(host_info64_out, 0, sizeof(vm_extmod_statistics_data_t));
		*host_info64_outCnt = HOST_EXTMOD_INFO64_COUNT;
		break;

	default:
		return (host_statistics(host_priv, flavor,
		    (host_info_t)host_info64_out, host_info64_outCnt));
	}

	return (KERN_SUCCESS);
}

int
host_virtual_physical_table_info(
	host_t host,
	hash_info_bucket_array_t *info,
	mach_msg_type_number_t *infoCnt
)
UNSUPPORTED;

int
mach_memory_object_memory_entry(
	host_t host,
	boolean_t internal,
	vm_size_t size,
	vm_prot_t permission,
	memory_object_t pager,
	mach_port_t *entry_handle
)
UNSUPPORTED;

int
mach_memory_object_memory_entry_64(
	host_t host,
	boolean_t internal,
	memory_object_size_t size,
	vm_prot_t permission,
	memory_object_t pager,
	mach_port_t *entry_handle
)
UNSUPPORTED;

int
mach_zone_info(
	host_priv_t host,
	mach_zone_name_array_t *names,
	mach_msg_type_number_t *namesCnt,
	mach_zone_info_array_t *info,
	mach_msg_type_number_t *infoCnt
)
UNSUPPORTED;

int
processor_set_create(
	host_t host,
	processor_set_t *new_set,
	processor_set_name_t *new_name
)
UNSUPPORTED;


