/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Mach vouchers, as xnu-12377 has them: osfmk/ipc/ipc_voucher.c (the
 * vouchers, recipes, the user data manager, send and receive processing),
 * voucher/ipc_pthread_priority.c, bank/bank.c and ipc/ipc_importance.c
 * (their attribute managers), ipc/mach_kernelrpc.c (the traps).
 *
 * A voucher is an immutable set of attribute values, one per key; equal
 * sets are the same voucher (xnu's iv_dedup), and so are equal values
 * (xnu's ivace table). A voucher is made from a recipe array by
 * host_create_mach_voucher (host MIG 222, trap -70): COPY and REMOVE work on
 * the value slots, every other command goes to the key's manager with the
 * previous voucher's value for that key (or the value being built). The
 * mach_voucher subsystem (5400-5404) and trap -72 extract a value's content
 * or a recipe, or run a manager command. A voucher travels in a message's
 * header (msgh_voucher_port, MACH_MSGH_BITS_VOUCHER) as a send right: the
 * kernel checks it names a voucher, and gives it to the receiver only with
 * MACH_RCV_VOUCHER (ipc_kmsg.c calls in here).
 *
 * The managers, as their xnu sources answer, with what this kernel has:
 *  - user data (key 7): USER_DATA_STORE keeps the bytes (at most 16 KiB,
 *    empty is the default); REDEEM passes the previous value on; extracts
 *    as USER_DATA_STORE with the bytes. Commands fail.
 *  - pthread priority (key 4): PTHPRIORITY_CREATE keeps the priority,
 *    normalized as xnu's _pthread_priority_normalize_for_ipc (0 is the
 *    default); extracts as PTHPRIORITY_NULL with it. Commands fail.
 *  - importance (key 2): IMPORTANCE_SELF is the task; REDEEM passes the
 *    previous value on; extracts as "Importance for pid N". No importance
 *    is donated here (no boosts), so the only command, DROP_EXTERNAL, finds
 *    no inherited boost: KERN_INVALID_ARGUMENT, as xnu without one.
 *  - bank (key 3): BANK_CREATE is the "default task" value (the task that
 *    holds the voucher); a message's send turns it into the sender's task,
 *    or an account (holder, merchant, originator, proximate process) when
 *    the holder is another task (SEND_PREPROCESS); its receive, with
 *    MACH_RCV_VOUCHER, redeems it for the receiver (AUTO_REDEEM); REDEEM
 *    gives the task back its own value. The commands read the originator
 *    and proximate pids and the personas. My choices: there are no personas
 *    (PERSONA_ID_NONE everywhere, MODIFY_PERSONA is KERN_NO_ACCESS as for a
 *    task without the entitlement, no persona adoption); no task has the
 *    secure-originator entitlement, so the sender is the originator, as xnu
 *    without it; thread groups and energy accounting don't exist.
 * Keys 1 (ATM), 5, 6 and 8 have no manager (xnu-12377 registers none for
 * them on a release kernel): their slots stay at the default, and their
 * commands are KERN_INVALID_ARGUMENT, as xnu's.
 *
 * My choices where xnu-12377 leaves something unset: extracting the content
 * or recipe of a default value gives size 0; extract_all reports the bytes
 * used; importance's extraction reports its string's length.
 *
 * ipc_voucher_t is a port pointer in this tree's headers (a NextBSD
 * leftover); here it carries a struct mvoucher pointer.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/hash.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/queue.h>
#include <sys/refcount.h>
#include <sys/sx.h>

#include <sys/mach/mach_types.h>
#include <sys/mach/kern_return.h>
#include <sys/mach/host.h>
#include <sys/mach/mig_errors.h>
#include <sys/mach/notify.h>
#include <sys/mach/ndr.h>
#include <sys/mach/rpc.h>
#include <sys/mach/ipc/ipc_port.h>
#include <sys/mach/ipc/ipc_object.h>
#include <sys/mach/ipc/ipc_kmsg.h>
#include <sys/mach/ipc/ipc_space.h>
#include <sys/mach/ipc/ipc_voucher.h>
#include <sys/mach/ipc_kobject.h>
#include <sys/mach/ipc_tt.h>
#include <sys/mach/task.h>
#include <sys/mach/thread.h>

static MALLOC_DEFINE(M_MACH_VOUCHER, "mach_voucher", "Mach vouchers");

/* SDK mach/mach_voucher_types.h, bank_types.h, ipc_pthread_priority_types.h */
#define	MV_KEY_ALL		((uint32_t)~0)
#define	MV_KEY_IMPORTANCE	2
#define	MV_KEY_BANK		3
#define	MV_KEY_PTHPRIORITY	4
#define	MV_KEY_USER_DATA	7
#define	MV_NKEYS		8	/* keys 1-8, slots 0-7 */

#define	MV_NOOP			0
#define	MV_COPY			1
#define	MV_REMOVE		2
#define	MV_SET_VALUE_HANDLE	3
#define	MV_AUTO_REDEEM		4
#define	MV_SEND_PREPROCESS	5
#define	MV_REDEEM		10
#define	MV_IMPORTANCE_SELF	200
#define	MV_USER_DATA_STORE	211
#define	MV_BANK_NULL		601
#define	MV_BANK_CREATE		610
#define	MV_BANK_MODIFY_PERSONA	611
#define	MV_PTHPRIORITY_NULL	701
#define	MV_PTHPRIORITY_CREATE	710

#define	MV_BANK_ORIGINATOR_PID		1
#define	MV_BANK_PERSONA_TOKEN		2
#define	MV_BANK_PERSONA_ID		3
#define	MV_BANK_PERSONA_ADOPT_ANY	4
#define	MV_BANK_ORIGINATOR_PROXIMATE_PID 5
#define	MV_BANK_CONTENT_SIZE		500
#define	MV_PERSONA_ID_NONE		((uint32_t)-1)
#define	MV_IMPORTANCE_DROP_EXTERNAL	2

#define	MV_USER_DATA_MAX	(16 * 1024)
#define	MV_MAX_RAW_RECIPE_ARRAY	5120
#define	MV_MAX_CONTENT		4096

struct mv_recipe {		/* mach_voucher_attr_recipe_data_t */
	uint32_t	key;
	uint32_t	command;
	uint32_t	previous_voucher;	/* a port name */
	uint32_t	content_size;
	uint8_t		content[];
};

/* An attribute value, shared by every voucher with it. */
struct mv_value {
	LIST_ENTRY(mv_value) link;
	u_int		refs;		/* under mv_lock */
	uint32_t	key;
	uint32_t	hash;
	uint32_t	len;
	uint8_t		data[];
};

/* A task, as the bank and importance values name it. */
struct mv_task {
	int32_t		pid;
	uint32_t	pad;
	uint64_t	uniqueid;	/* mach_proc_uniqueid: this process */
};

/* Bank values */
#define	MV_BANK_DEFAULT_TASK	1	/* "the holder", until sent */
#define	MV_BANK_TASK		2
#define	MV_BANK_ACCOUNT		3
struct mv_bank {
	uint32_t	type;
	uint32_t	pad;
	struct mv_task	holder, merchant, originator, proximate;
};

struct mvoucher {
	LIST_ENTRY(mvoucher) link;
	volatile u_int	refs;
	uint32_t	hash;
	ipc_port_t	port;
	struct mv_value	*val[MV_NKEYS];
};

#define	MV(iv)	((struct mvoucher *)(void *)(iv))
#define	IV(mv)	((ipc_voucher_t)(void *)(mv))

#define	MV_HASH_SIZE	256
static LIST_HEAD(, mvoucher) mv_vouchers[MV_HASH_SIZE];
static LIST_HEAD(, mv_value) mv_values[MV_HASH_SIZE];
static struct sx mv_lock;	/* the tables, value references, ports */

boolean_t	ipc_voucher_notify_kobject(mach_msg_header_t *msg);
int32_t		mach_proc_idversion(struct proc *);
uint64_t	mach_proc_uniqueid(struct proc *);
int		mach_task_init_lazy(struct proc *p);	/* kern/task.c */

/* ---- values ---- */

static bool
mv_key_managed(uint32_t key)
{

	return (key == MV_KEY_IMPORTANCE || key == MV_KEY_BANK ||
	    key == MV_KEY_PTHPRIORITY || key == MV_KEY_USER_DATA);
}

/* xnu's iv_key_to_index: a slot, or -1 */
static int
mv_slot(uint32_t key)
{

	if (key == 0 || key > MV_NKEYS)
		return (-1);
	return ((int)key - 1);
}

/* The value with these bytes, referenced (mv_lock held). */
static struct mv_value *
mv_value_intern(uint32_t key, const void *data, uint32_t len)
{
	struct mv_value *v;
	uint32_t h;

	sx_assert(&mv_lock, SA_XLOCKED);
	h = hash32_buf(data, len, key);
	LIST_FOREACH(v, &mv_values[h % MV_HASH_SIZE], link) {
		if (v->key == key && v->hash == h && v->len == len &&
		    memcmp(v->data, data, len) == 0) {
			v->refs++;
			return (v);
		}
	}
	v = malloc(sizeof(*v) + len, M_MACH_VOUCHER, M_WAITOK);
	v->refs = 1;
	v->key = key;
	v->hash = h;
	v->len = len;
	memcpy(v->data, data, len);
	LIST_INSERT_HEAD(&mv_values[h % MV_HASH_SIZE], v, link);
	return (v);
}

static struct mv_value *
mv_value_ref(struct mv_value *v)
{

	sx_assert(&mv_lock, SA_XLOCKED);
	if (v != NULL)
		v->refs++;
	return (v);
}

static void
mv_value_rele(struct mv_value *v)
{

	sx_assert(&mv_lock, SA_XLOCKED);
	if (v == NULL || --v->refs > 0)
		return;
	LIST_REMOVE(v, link);
	free(v, M_MACH_VOUCHER);
}

static void
mv_task_self(struct mv_task *t)
{
	struct proc *p = curthread->td_proc;

	memset(t, 0, sizeof(*t));
	t->pid = p->p_pid;
	t->uniqueid = mach_proc_uniqueid(p);
}

static bool
mv_task_eq(const struct mv_task *a, const struct mv_task *b)
{

	return (a->pid == b->pid && a->uniqueid == b->uniqueid);
}

static struct mv_value *
mv_bank_value(const struct mv_bank *b)
{

	return (mv_value_intern(MV_KEY_BANK, b, sizeof(*b)));
}

/* A bank value as task or account; DEFAULT_TASK is the current task. */
static const struct mv_bank *
mv_bank_resolve(const struct mv_value *v, struct mv_bank *tmp)
{
	const struct mv_bank *b = (const struct mv_bank *)v->data;

	if (b->type != MV_BANK_DEFAULT_TASK)
		return (b);
	memset(tmp, 0, sizeof(*tmp));
	tmp->type = MV_BANK_TASK;
	mv_task_self(&tmp->holder);
	return (tmp);
}

/*
 * A bank account, or the holder's task value when every party is the
 * holder (bank_account_alloc_init's callers).
 */
static struct mv_value *
mv_bank_account(const struct mv_task *holder, const struct mv_task *merchant,
    const struct mv_task *originator, const struct mv_task *proximate,
    bool same_is_default_task)
{
	struct mv_bank b;

	memset(&b, 0, sizeof(b));
	if (mv_task_eq(holder, merchant) && mv_task_eq(holder, originator) &&
	    mv_task_eq(holder, proximate)) {
		b.type = same_is_default_task ? MV_BANK_DEFAULT_TASK :
		    MV_BANK_TASK;
		if (!same_is_default_task)
			b.holder = *holder;
		return (mv_bank_value(&b));
	}
	b.type = MV_BANK_ACCOUNT;
	b.holder = *holder;
	b.merchant = *merchant;
	b.originator = *originator;
	b.proximate = *proximate;
	return (mv_bank_value(&b));
}

/*
 * A manager's new value for a command (xnu's ivam_get_value): prev is the
 * previous voucher's value for the key, NULL for the default. NULL out is
 * the default.
 */
static kern_return_t
mv_get_value(uint32_t key, uint32_t cmd, struct mv_value *prev,
    const uint8_t *content, uint32_t size, struct mv_value **outp)
{
	struct mv_bank tmp, nb;
	const struct mv_bank *b;
	struct mv_task self, holder, originator, proximate;
	uint32_t pp;
	int relpri;

	*outp = NULL;
	switch (key) {
	case MV_KEY_USER_DATA:
		switch (cmd) {
		case MV_REDEEM:
			*outp = mv_value_ref(prev);
			return (KERN_SUCCESS);
		case MV_USER_DATA_STORE:
			if (size > MV_USER_DATA_MAX)
				return (KERN_RESOURCE_SHORTAGE);
			if (size != 0)
				*outp = mv_value_intern(key, content, size);
			return (KERN_SUCCESS);
		}
		return (KERN_INVALID_ARGUMENT);

	case MV_KEY_PTHPRIORITY:
		if (cmd != MV_PTHPRIORITY_CREATE || size != sizeof(pp))
			return (KERN_INVALID_ARGUMENT);
		memcpy(&pp, content, sizeof(pp));
		/* _pthread_priority_normalize_for_ipc */
		if ((pp & 0x22000000) == 0 && (pp & 0x00003f00) != 0) {
			relpri = (int8_t)(pp & 0xff) + 1;
			if (relpri > 0 || relpri < -15)
				pp |= 0xff;
			pp &= 0x003fff00 | 0xff;
		} else
			pp = 0;
		if (pp != 0)
			*outp = mv_value_intern(key, &pp, sizeof(pp));
		return (KERN_SUCCESS);

	case MV_KEY_IMPORTANCE:
		if (size != 0)
			return (KERN_INVALID_ARGUMENT);
		switch (cmd) {
		case MV_REDEEM:
			*outp = mv_value_ref(prev);
			return (KERN_SUCCESS);
		case MV_IMPORTANCE_SELF:
			mv_task_self(&self);
			*outp = mv_value_intern(key, &self, sizeof(self));
			return (KERN_SUCCESS);
		}
		return (KERN_INVALID_ARGUMENT);

	case MV_KEY_BANK:
		mv_task_self(&self);
		switch (cmd) {
		case MV_BANK_CREATE:
			memset(&nb, 0, sizeof(nb));
			nb.type = MV_BANK_DEFAULT_TASK;
			*outp = mv_bank_value(&nb);
			return (KERN_SUCCESS);
		case MV_BANK_MODIFY_PERSONA:
			if (prev != NULL && ((const struct mv_bank *)
			    prev->data)->type != MV_BANK_DEFAULT_TASK)
				return (KERN_NO_ACCESS);
			return (KERN_SUCCESS);
		case MV_SEND_PREPROCESS:
		case MV_AUTO_REDEEM:
			if (prev == NULL)
				return (KERN_SUCCESS);
			if (cmd == MV_AUTO_REDEEM && ((const struct mv_bank *)
			    prev->data)->type == MV_BANK_DEFAULT_TASK)
				return (KERN_SUCCESS);
			b = mv_bank_resolve(prev, &tmp);
			holder = b->holder;
			if (b->type == MV_BANK_TASK) {
				originator = holder;
				proximate = holder;
			} else {
				originator = b->originator;
				proximate = b->proximate;
			}
			if (cmd == MV_SEND_PREPROCESS) {
				/* no task holds the secure-originator entitlement */
				originator = self;
				proximate = self;
			}
			*outp = mv_bank_account(&holder, &self, &originator,
			    &proximate, cmd == MV_AUTO_REDEEM);
			return (KERN_SUCCESS);
		case MV_REDEEM:
			if (prev == NULL)
				return (KERN_SUCCESS);
			b = (const struct mv_bank *)prev->data;
			if (b->type == MV_BANK_DEFAULT_TASK) {
				*outp = mv_value_ref(prev);
				return (KERN_SUCCESS);
			}
			if (b->type == MV_BANK_TASK) {
				if (!mv_task_eq(&b->holder, &self))
					return (KERN_INVALID_CAPABILITY);
				memset(&nb, 0, sizeof(nb));
				nb.type = MV_BANK_DEFAULT_TASK;
				*outp = mv_bank_value(&nb);
				return (KERN_SUCCESS);
			}
			if (!mv_task_eq(&b->merchant, &self))
				return (KERN_INVALID_CAPABILITY);
			*outp = mv_value_ref(prev);
			return (KERN_SUCCESS);
		}
		return (KERN_INVALID_ARGUMENT);
	}
	return (KERN_INVALID_ARGUMENT);
}

/* A manager's content for a value (xnu's ivam_extract_content). */
static kern_return_t
mv_extract(uint32_t key, struct mv_value *v, uint32_t *cmdp, uint8_t *out,
    uint32_t *sizep)
{
	struct mv_bank tmp;
	const struct mv_bank *b;
	const struct mv_task *t;
	char buf[MV_BANK_CONTENT_SIZE];
	int n;

	switch (key) {
	case MV_KEY_USER_DATA:
		if (v->len > *sizep)
			return (KERN_NO_SPACE);
		memcpy(out, v->data, v->len);
		*cmdp = MV_USER_DATA_STORE;
		*sizep = v->len;
		return (KERN_SUCCESS);
	case MV_KEY_PTHPRIORITY:
		if (*sizep < sizeof(uint32_t)) {
			*sizep = 0;
			return (KERN_NO_SPACE);
		}
		memcpy(out, v->data, sizeof(uint32_t));
		*cmdp = MV_PTHPRIORITY_NULL;
		*sizep = sizeof(uint32_t);
		return (KERN_SUCCESS);
	case MV_KEY_IMPORTANCE:
		if (*sizep < 1)
			return (KERN_NO_SPACE);
		t = (const struct mv_task *)v->data;
		n = snprintf((char *)out, *sizep, "Importance for pid %d",
		    t->pid);
		*cmdp = MV_NOOP;
		*sizep = MIN((uint32_t)n + 1, *sizep);
		return (KERN_SUCCESS);
	case MV_KEY_BANK:
		if (*sizep < MV_BANK_CONTENT_SIZE) {
			*sizep = 0;
			return (KERN_NO_SPACE);
		}
		b = mv_bank_resolve(v, &tmp);
		if (b->type == MV_BANK_TASK)
			snprintf(buf, sizeof(buf),
			    " Bank Context for a pid %d\n", b->holder.pid);
		else
			snprintf(buf, sizeof(buf),
			    " Bank Account linking holder pid %d with merchant "
			    "pid %d, originator PID/persona: %d, %u and "
			    "proximate PID/persona: %d, %u\n", b->holder.pid,
			    b->merchant.pid, b->originator.pid,
			    MV_PERSONA_ID_NONE, b->proximate.pid,
			    MV_PERSONA_ID_NONE);
		memcpy(out, buf, strlen(buf) + 1);
		*cmdp = MV_BANK_NULL;
		*sizep = strlen(buf) + 1;
		return (KERN_SUCCESS);
	}
	return (KERN_INVALID_ARGUMENT);
}

/* xnu's struct proc_persona_info, for BANK_PERSONA_TOKEN */
struct mv_persona_info {
	uint64_t	unique_pid;
	int32_t		pid;
	uint32_t	flags;
	uint32_t	pidversion;
	uint32_t	persona_id;
	uint32_t	uid;
	uint32_t	gid;
	uint8_t		macho_uuid[16];
};

static void
mv_persona_info(const struct mv_task *t, struct mv_persona_info *pi)
{
	struct proc *p;

	memset(pi, 0, sizeof(*pi));
	pi->unique_pid = t->uniqueid;
	pi->pid = t->pid;
	pi->persona_id = MV_PERSONA_ID_NONE;
	if ((p = pfind(t->pid)) != NULL) {
		if (mach_proc_uniqueid(p) == t->uniqueid) {
			pi->pidversion = mach_proc_idversion(p);
			pi->uid = p->p_ucred->cr_uid;
			pi->gid = p->p_ucred->cr_gid;
		}
		PROC_UNLOCK(p);
	}
}

/* A manager command (xnu's ivam_command). */
static kern_return_t
mv_command(uint32_t key, struct mv_value *v, uint32_t cmd,
    const uint8_t *in, uint32_t insize, uint8_t *out, uint32_t *outsizep)
{
	struct mv_bank tmp;
	const struct mv_bank *b;
	struct mv_persona_info pi[2];
	int32_t pids[2];
	uint32_t u;

	switch (key) {
	case MV_KEY_USER_DATA:
	case MV_KEY_PTHPRIORITY:
		return (KERN_FAILURE);
	case MV_KEY_IMPORTANCE:
		if (insize != sizeof(uint32_t) ||
		    (*outsizep != 0 && *outsizep != sizeof(uint32_t)))
			return (KERN_INVALID_ARGUMENT);
		if (cmd != MV_IMPORTANCE_DROP_EXTERNAL)
			return (KERN_NOT_SUPPORTED);
		return (KERN_INVALID_ARGUMENT);	/* no inherited boost */
	case MV_KEY_BANK:
		break;
	default:
		return (KERN_INVALID_ARGUMENT);
	}

	b = v != NULL ? mv_bank_resolve(v, &tmp) : NULL;
	switch (cmd) {
	case MV_BANK_ORIGINATOR_PID:
		if (*outsizep < sizeof(int32_t))
			return (KERN_NO_SPACE);
		if (b == NULL)
			return (KERN_INVALID_VALUE);
		memcpy(out, &b->holder.pid, sizeof(int32_t));
		return (KERN_SUCCESS);
	case MV_BANK_PERSONA_TOKEN:
		if (*outsizep < sizeof(pi))
			return (KERN_NO_SPACE);
		if (b == NULL)
			return (KERN_INVALID_VALUE);
		if (b->type == MV_BANK_TASK)
			return (KERN_INVALID_OBJECT);
		mv_persona_info(&b->originator, &pi[0]);
		mv_persona_info(&b->proximate, &pi[1]);
		memcpy(out, pi, sizeof(pi));
		return (KERN_SUCCESS);
	case MV_BANK_PERSONA_ID:
		if (*outsizep < sizeof(uint32_t))
			return (KERN_NO_SPACE);
		if (b == NULL)
			return (KERN_INVALID_VALUE);
		u = MV_PERSONA_ID_NONE;
		memcpy(out, &u, sizeof(u));
		return (KERN_SUCCESS);
	case MV_BANK_PERSONA_ADOPT_ANY:
		if (*outsizep < sizeof(uint32_t))
			return (KERN_NO_SPACE);
		u = 0;		/* FALSE: no adoption */
		memcpy(out, &u, sizeof(u));
		return (KERN_SUCCESS);
	case MV_BANK_ORIGINATOR_PROXIMATE_PID:
		if (*outsizep < sizeof(pids))
			return (KERN_NO_SPACE);
		if (b == NULL)
			return (KERN_INVALID_VALUE);
		pids[0] = b->holder.pid;
		pids[1] = b->type == MV_BANK_ACCOUNT ? b->proximate.pid : -1;
		memcpy(out, pids, sizeof(pids));
		return (KERN_SUCCESS);
	}
	return (KERN_INVALID_ARGUMENT);
}

/* ---- vouchers ---- */

static uint32_t
mv_table_hash(struct mv_value *const *val)
{

	return (hash32_buf(val, sizeof(val[0]) * MV_NKEYS, 0));
}

/*
 * The voucher with these values (xnu's iv_dedup), referenced; the table's
 * value references go to it, or are dropped for an existing one.
 */
static struct mvoucher *
mv_dedup(struct mv_value **val)
{
	struct mvoucher *v;
	uint32_t h;
	int i;

	sx_assert(&mv_lock, SA_XLOCKED);
	h = mv_table_hash(val);
	LIST_FOREACH(v, &mv_vouchers[h % MV_HASH_SIZE], link) {
		if (v->hash == h &&
		    memcmp(v->val, val, sizeof(v->val)) == 0 &&
		    refcount_acquire_if_not_zero(&v->refs)) {
			for (i = 0; i < MV_NKEYS; i++)
				mv_value_rele(val[i]);
			return (v);
		}
	}
	v = malloc(sizeof(*v), M_MACH_VOUCHER, M_WAITOK | M_ZERO);
	refcount_init(&v->refs, 1);
	v->hash = h;
	memcpy(v->val, val, sizeof(v->val));
	LIST_INSERT_HEAD(&mv_vouchers[h % MV_HASH_SIZE], v, link);
	return (v);
}

void
ipc_voucher_reference(ipc_voucher_t iv)
{

	if (iv != IPC_VOUCHER_NULL)
		refcount_acquire(&MV(iv)->refs);
}

void
ipc_voucher_release(ipc_voucher_t iv)
{
	struct mvoucher *v = MV(iv);
	ipc_port_t port;
	int i;

	if (v == NULL || refcount_release_if_not_last(&v->refs))
		return;
	sx_xlock(&mv_lock);
	if (!refcount_release(&v->refs)) {
		sx_xunlock(&mv_lock);
		return;
	}
	LIST_REMOVE(v, link);
	for (i = 0; i < MV_NKEYS; i++)
		mv_value_rele(v->val[i]);
	port = v->port;
	sx_xunlock(&mv_lock);
	if (port != IP_NULL) {
		ipc_kobject_set(port, IKO_NULL, IKOT_NONE);
		ipc_port_dealloc_kernel(port);
	}
	free(v, M_MACH_VOUCHER);
}

/* MIG intran: a reference, or NULL */
ipc_voucher_t
convert_port_to_voucher(ipc_port_t port)
{
	struct mvoucher *v = NULL;

	if (IP_VALID(port)) {
		ip_lock(port);
		if (ip_active(port) && ip_kotype(port) == IKOT_VOUCHER) {
			/* a send right keeps it referenced */
			v = (struct mvoucher *)port->ip_kobject;
			refcount_acquire(&v->refs);
		}
		ip_unlock(port);
	}
	return (IV(v));
}

/* A send right's name in the current space to a voucher reference. */
ipc_voucher_t
convert_port_name_to_voucher(mach_port_name_t name)
{
	ipc_port_t port;
	struct mvoucher *v = NULL;
	task_t task;

	if (!MACH_PORT_NAME_VALID(name) ||
	    curthread->td_proc->p_machdata == NULL ||
	    (task = current_task()) == TASK_NULL)
		return (IPC_VOUCHER_NULL);
	if (ipc_port_translate_send(task->itk_space, name, &port) !=
	    KERN_SUCCESS)
		return (IPC_VOUCHER_NULL);
	/* port locked */
	if (ip_active(port) && ip_kotype(port) == IKOT_VOUCHER) {
		v = (struct mvoucher *)port->ip_kobject;
		refcount_acquire(&v->refs);
	}
	ip_unlock(port);
	return (IV(v));
}

/*
 * MIG outtran: consumes the reference, gives a naked send right. The port
 * is made with the first send right, whose no-senders notification gets a
 * reference (as task identity tokens, mach_task_ident.c).
 */
ipc_port_t
convert_voucher_to_port(ipc_voucher_t iv)
{
	struct mvoucher *v = MV(iv);
	ipc_port_t port, notify, previous;

	if (v == NULL)
		return (IP_NULL);
	sx_xlock(&mv_lock);
	if (v->port == IP_NULL) {
		port = ipc_port_alloc_kernel();
		if (port == IP_NULL) {
			sx_xunlock(&mv_lock);
			ipc_voucher_release(iv);
			return (IP_NULL);
		}
		ipc_kobject_set(port, (ipc_kobject_t)v, IKOT_VOUCHER);
		v->port = port;
	}
	port = v->port;
	sx_xunlock(&mv_lock);

	notify = ipc_port_make_sonce(port);
	ip_lock(port);
	port->ip_mscount++;
	port->ip_srights++;
	ip_reference(port);
	if (port->ip_srights == 1 && port->ip_nsrequest == IP_NULL) {
		ipc_port_nsrequest(port, port->ip_mscount, notify, &previous);
		/* port unlocked; the reference now belongs to the send rights */
	} else {
		ip_unlock(port);
		ipc_port_release_sonce(notify);
		ipc_voucher_release(iv);
	}
	return (port);
}

/* No-senders on a voucher's port: the reference given to it goes. */
boolean_t
ipc_voucher_notify_kobject(mach_msg_header_t *msg)
{
	ipc_port_t port = (ipc_port_t)msg->msgh_remote_port;
	struct mvoucher *v;

	if (msg->msgh_id != MACH_NOTIFY_NO_SENDERS)
		return (FALSE);
	ip_lock(port);
	if (!ip_active(port) || ip_kotype(port) != IKOT_VOUCHER) {
		ip_unlock(port);
		return (TRUE);
	}
	v = (struct mvoucher *)port->ip_kobject;
	ip_unlock(port);
	ipc_voucher_release(IV(v));
	return (TRUE);
}

/*
 * One recipe command on the voucher being built (xnu's
 * ipc_execute_voucher_recipe_command); prev is referenced or NULL.
 */
static kern_return_t
mv_execute(struct mv_value **val, uint32_t key, uint32_t cmd,
    struct mvoucher *prev, const uint8_t *content, uint32_t size)
{
	struct mv_value *nv, *pv;
	kern_return_t kr;
	int i, s;

	switch (cmd) {
	case MV_COPY:
	case MV_REMOVE:
		if (size > 0)
			return (KERN_INVALID_ARGUMENT);
		if (cmd == MV_COPY && prev == NULL)
			return (KERN_SUCCESS);
		for (i = 0; i < MV_NKEYS; i++) {
			if (key != MV_KEY_ALL && i != mv_slot(key))
				continue;
			if (cmd == MV_COPY) {
				nv = mv_value_ref(prev->val[i]);
				mv_value_rele(val[i]);
				val[i] = nv;
			} else if (prev == NULL || val[i] == prev->val[i]) {
				mv_value_rele(val[i]);
				val[i] = NULL;
			}
		}
		if (key != MV_KEY_ALL && mv_slot(key) < 0)
			return (KERN_INVALID_ARGUMENT);
		return (KERN_SUCCESS);
	case MV_SET_VALUE_HANDLE:	/* the manager's own key only */
		return (KERN_INVALID_CAPABILITY);
	case MV_REDEEM:
		if (key == MV_KEY_ALL) {
			for (i = 0; i < MV_NKEYS; i++) {
				if (!mv_key_managed(i + 1))
					continue;
				kr = mv_execute(val, i + 1, cmd, prev, content,
				    size);
				if (kr != KERN_SUCCESS)
					return (kr);
			}
			return (KERN_SUCCESS);
		}
		/* FALLTHROUGH */
	default:
		/* xnu's ipc_replace_voucher_value */
		s = mv_slot(key);
		if (s < 0 || !mv_key_managed(key))
			return (KERN_INVALID_ARGUMENT);
		pv = prev != NULL ? prev->val[s] : val[s];
		kr = mv_get_value(key, cmd, pv, content, size, &nv);
		if (kr != KERN_SUCCESS)
			return (kr);
		mv_value_rele(val[s]);
		val[s] = nv;
		return (KERN_SUCCESS);
	}
}

/*
 * A voucher from a recipe array in kernel memory, whose previous vouchers
 * are port names in the current space (xnu's
 * ipc_create_mach_voucher_internal with user recipes). An empty array is
 * the null voucher.
 */
static kern_return_t
mv_create(const uint8_t *recipes, size_t size, struct mvoucher *prev0,
    struct mvoucher **vp)
{
	struct mv_value *val[MV_NKEYS];
	const struct mv_recipe *r;
	struct mvoucher *prev;
	size_t used = 0;
	kern_return_t kr = KERN_SUCCESS;
	int i;

	*vp = NULL;
	if (size == 0)
		return (KERN_SUCCESS);
	memset(val, 0, sizeof(val));
	sx_xlock(&mv_lock);
	while (used < size) {
		if (size - used < sizeof(*r)) {
			kr = KERN_INVALID_ARGUMENT;
			break;
		}
		r = (const struct mv_recipe *)(recipes + used);
		if (size - used - sizeof(*r) < r->content_size) {
			kr = KERN_INVALID_ARGUMENT;
			break;
		}
		if (prev0 != NULL) {
			prev = prev0;	/* kernel recipe: given directly */
			refcount_acquire(&prev->refs);
		} else {
			prev = MV(convert_port_name_to_voucher(
			    r->previous_voucher));
			if (r->previous_voucher != MACH_PORT_NAME_NULL &&
			    prev == NULL) {
				kr = KERN_INVALID_CAPABILITY;
				break;
			}
		}
		used += sizeof(*r) + r->content_size;
		kr = mv_execute(val, r->key, r->command, prev, r->content,
		    r->content_size);
		if (prev != NULL && !refcount_release_if_not_last(&prev->refs)) {
			/* the last reference: release it unlocked */
			sx_xunlock(&mv_lock);
			ipc_voucher_release(IV(prev));
			sx_xlock(&mv_lock);
		}
		if (kr != KERN_SUCCESS)
			break;
	}
	if (kr == KERN_SUCCESS)
		*vp = mv_dedup(val);
	else
		for (i = 0; i < MV_NKEYS; i++)
			mv_value_rele(val[i]);
	sx_xunlock(&mv_lock);
	return (kr);
}

/* host MIG 222 (mach_host_server.c) */
kern_return_t	host_create_mach_voucher(host_t,
		    mach_voucher_attr_raw_recipe_array_t, mach_msg_type_number_t,
		    ipc_voucher_t *);

kern_return_t
host_create_mach_voucher(host_t host, mach_voucher_attr_raw_recipe_array_t
    recipes, mach_msg_type_number_t size, ipc_voucher_t *voucherp)
{
	struct mvoucher *v;
	kern_return_t kr;

	if (host == HOST_NULL)
		return (KERN_INVALID_ARGUMENT);
	kr = mv_create(recipes, size, NULL, &v);
	*voucherp = IV(v);
	return (kr);
}

/* ---- extraction and commands (the mach_voucher subsystem) ---- */

static kern_return_t
mv_extract_content(struct mvoucher *v, uint32_t key, uint8_t *out,
    uint32_t *sizep)
{
	uint32_t cmd;
	int s;

	if (v == NULL)
		return (KERN_INVALID_ARGUMENT);
	s = mv_slot(key);
	if (s < 0 || v->val[s] == NULL) {
		*sizep = 0;
		return (KERN_SUCCESS);
	}
	return (mv_extract(key, v->val[s], &cmd, out, sizep));
}

static kern_return_t
mv_extract_recipe(struct mvoucher *v, uint32_t key, uint8_t *out,
    uint32_t *sizep)
{
	struct mv_recipe *r = (struct mv_recipe *)out;
	uint32_t csize;
	kern_return_t kr;
	int s;

	if (v == NULL)
		return (KERN_INVALID_ARGUMENT);
	s = mv_slot(key);
	if (s < 0 || v->val[s] == NULL) {
		*sizep = 0;
		return (KERN_SUCCESS);
	}
	if (*sizep < sizeof(*r))
		return (KERN_NO_SPACE);
	r->key = key;
	r->command = MV_NOOP;
	r->previous_voucher = MACH_PORT_NAME_NULL;
	csize = *sizep - sizeof(*r);
	kr = mv_extract(key, v->val[s], &r->command, r->content, &csize);
	r->content_size = csize;
	if (kr == KERN_SUCCESS)
		*sizep = sizeof(*r) + csize;
	return (kr);
}

static kern_return_t
mv_extract_all(struct mvoucher *v, uint8_t *out, uint32_t *sizep)
{
	struct mv_recipe *r;
	uint32_t used = 0, csize;
	kern_return_t kr;
	int i;

	if (v == NULL)
		return (KERN_INVALID_ARGUMENT);
	for (i = 0; i < MV_NKEYS; i++) {
		if (v->val[i] == NULL)
			continue;
		if (*sizep - used < sizeof(*r))
			return (KERN_NO_SPACE);
		r = (struct mv_recipe *)(out + used);
		r->key = i + 1;
		r->command = MV_NOOP;
		r->previous_voucher = MACH_PORT_NAME_NULL;
		csize = *sizep - used - sizeof(*r);
		kr = mv_extract(i + 1, v->val[i], &r->command, r->content,
		    &csize);
		if (kr != KERN_SUCCESS)
			return (kr);
		r->content_size = csize;
		used += sizeof(*r) + csize;
	}
	*sizep = used;
	return (KERN_SUCCESS);
}

static kern_return_t
mv_attr_command(struct mvoucher *v, uint32_t key, uint32_t cmd,
    const uint8_t *in, uint32_t insize, uint8_t *out, uint32_t *outsizep)
{
	int s;

	if (v == NULL)
		return (KERN_INVALID_ARGUMENT);
	s = mv_slot(key);
	if (s < 0 || !mv_key_managed(key))
		return (KERN_INVALID_ARGUMENT);
	return (mv_command(key, v->val[s], cmd, in, insize, out, outsizep));
}

/*
 * The mach_voucher MIG subsystem (5400-5404), written in the generated
 * stubs' form (xnu's mach_voucher.defs): the request port is the voucher.
 */
#define	_WALIGN_(x)	(((x) + 3) & ~3)

#pragma pack(push, 4)
typedef struct {
	mach_msg_header_t Head;
	NDR_record_t NDR;
	uint32_t key;
	mach_msg_type_number_t outCnt;
} mv_req_extract_t;			/* 5400, 5401 */

typedef struct {
	mach_msg_header_t Head;
	NDR_record_t NDR;
	mach_msg_type_number_t outCnt;
} mv_req_extract_all_t;			/* 5402 */

typedef struct {
	mach_msg_header_t Head;
	NDR_record_t NDR;
	uint32_t key;
	uint32_t command;
	mach_msg_type_number_t inCnt;
	uint8_t in[MV_MAX_CONTENT];
	mach_msg_type_number_t outCnt;	/* after in[_WALIGN_(inCnt)] */
} mv_req_command_t;			/* 5403 */

typedef struct {
	mach_msg_header_t Head;
	NDR_record_t NDR;
	kern_return_t RetCode;
	mach_msg_type_number_t outCnt;
	uint8_t out[MV_MAX_RAW_RECIPE_ARRAY];
} mv_reply_t;
#pragma pack(pop)

static void
mv_reply_data(mach_msg_header_t *OutHeadP, size_t max, uint32_t cnt)
{
	mv_reply_t *OutP = (mv_reply_t *)OutHeadP;

	OutP->NDR = NDR_record;
	OutP->outCnt = cnt;
	OutP->Head.msgh_size = (mach_msg_size_t)(offsetof(mv_reply_t, out) +
	    _WALIGN_(MIN(cnt, max)));
}

static void
mv_reply_error(mach_msg_header_t *OutHeadP, kern_return_t kr)
{
	mig_reply_error_t *OutP = (mig_reply_error_t *)OutHeadP;

	OutP->NDR = NDR_record;
	OutP->RetCode = kr;
	OutP->Head.msgh_size = sizeof(*OutP);
}

static void
_Xmv_extract(mach_msg_header_t *InHeadP, mach_msg_header_t *OutHeadP)
{
	mv_req_extract_t *In0P = (mv_req_extract_t *)InHeadP;
	mv_reply_t *OutP = (mv_reply_t *)OutHeadP;
	ipc_voucher_t iv;
	uint32_t cnt;
	kern_return_t kr;

	if ((In0P->Head.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
	    In0P->Head.msgh_size != sizeof(*In0P)) {
		mv_reply_error(OutHeadP, MIG_BAD_ARGUMENTS);
		return;
	}
	cnt = MIN(In0P->outCnt, MV_MAX_CONTENT);
	iv = convert_port_to_voucher(In0P->Head.msgh_remote_port);
	if (In0P->Head.msgh_id == 5400)
		kr = mv_extract_content(MV(iv), In0P->key, OutP->out, &cnt);
	else
		kr = mv_extract_recipe(MV(iv), In0P->key, OutP->out, &cnt);
	ipc_voucher_release(iv);
	if (kr != KERN_SUCCESS) {
		mv_reply_error(OutHeadP, kr);
		return;
	}
	OutP->RetCode = KERN_SUCCESS;
	mv_reply_data(OutHeadP, MV_MAX_CONTENT, cnt);
}

static void
_Xmv_extract_all(mach_msg_header_t *InHeadP, mach_msg_header_t *OutHeadP)
{
	mv_req_extract_all_t *In0P = (mv_req_extract_all_t *)InHeadP;
	mv_reply_t *OutP = (mv_reply_t *)OutHeadP;
	ipc_voucher_t iv;
	uint32_t cnt;
	kern_return_t kr;

	if ((In0P->Head.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
	    In0P->Head.msgh_size != sizeof(*In0P)) {
		mv_reply_error(OutHeadP, MIG_BAD_ARGUMENTS);
		return;
	}
	cnt = MIN(In0P->outCnt, MV_MAX_RAW_RECIPE_ARRAY);
	iv = convert_port_to_voucher(In0P->Head.msgh_remote_port);
	kr = mv_extract_all(MV(iv), OutP->out, &cnt);
	ipc_voucher_release(iv);
	if (kr != KERN_SUCCESS) {
		mv_reply_error(OutHeadP, kr);
		return;
	}
	OutP->RetCode = KERN_SUCCESS;
	mv_reply_data(OutHeadP, MV_MAX_RAW_RECIPE_ARRAY, cnt);
}

static void
_Xmv_command(mach_msg_header_t *InHeadP, mach_msg_header_t *OutHeadP)
{
	mv_req_command_t *In0P = (mv_req_command_t *)InHeadP;
	mv_reply_t *OutP = (mv_reply_t *)OutHeadP;
	mach_msg_type_number_t outCnt;
	ipc_voucher_t iv;
	size_t fixed;
	uint32_t cnt;
	kern_return_t kr;

	fixed = offsetof(mv_req_command_t, in) + sizeof(outCnt);
	if ((In0P->Head.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
	    In0P->Head.msgh_size < fixed || In0P->inCnt > MV_MAX_CONTENT ||
	    In0P->Head.msgh_size != fixed + _WALIGN_(In0P->inCnt)) {
		mv_reply_error(OutHeadP, MIG_BAD_ARGUMENTS);
		return;
	}
	memcpy(&outCnt, In0P->in + _WALIGN_(In0P->inCnt), sizeof(outCnt));
	cnt = MIN(outCnt, MV_MAX_CONTENT);
	iv = convert_port_to_voucher(In0P->Head.msgh_remote_port);
	kr = mv_attr_command(MV(iv), In0P->key, In0P->command, In0P->in,
	    In0P->inCnt, OutP->out, &cnt);
	ipc_voucher_release(iv);
	if (kr != KERN_SUCCESS) {
		mv_reply_error(OutHeadP, kr);
		return;
	}
	OutP->RetCode = KERN_SUCCESS;
	mv_reply_data(OutHeadP, MV_MAX_CONTENT, cnt);
}

/* mach_voucher_debug_info: xnu's answer without MACH_VOUCHER_DEBUG */
static void
_Xmv_debug_info(mach_msg_header_t *InHeadP __unused,
    mach_msg_header_t *OutHeadP)
{

	mv_reply_error(OutHeadP, KERN_NOT_SUPPORTED);
}

mig_routine_t mach_voucher_server_routine(mach_msg_header_t *InHeadP);
boolean_t mach_voucher_server(mach_msg_header_t *InHeadP,
    mach_msg_header_t *OutHeadP);

const struct mach_voucher_subsystem {
	mig_server_routine_t	server;
	mach_msg_id_t		start;
	mach_msg_id_t		end;
	unsigned int		maxsize;
	vm_address_t		reserved;
	struct routine_descriptor routine[5];
} mach_voucher_subsystem = {
	mach_voucher_server_routine,
	5400,
	5405,
	(mach_msg_size_t)sizeof(mv_reply_t),
	(vm_address_t)0,
	{
		{ (mig_impl_routine_t)0, (mig_stub_routine_t)_Xmv_extract,
		  3, 0, (routine_arg_descriptor_t)0,
		  (mach_msg_size_t)sizeof(mv_reply_t) },
		{ (mig_impl_routine_t)0, (mig_stub_routine_t)_Xmv_extract,
		  3, 0, (routine_arg_descriptor_t)0,
		  (mach_msg_size_t)sizeof(mv_reply_t) },
		{ (mig_impl_routine_t)0, (mig_stub_routine_t)_Xmv_extract_all,
		  2, 0, (routine_arg_descriptor_t)0,
		  (mach_msg_size_t)sizeof(mv_reply_t) },
		{ (mig_impl_routine_t)0, (mig_stub_routine_t)_Xmv_command,
		  5, 0, (routine_arg_descriptor_t)0,
		  (mach_msg_size_t)sizeof(mv_reply_t) },
		{ (mig_impl_routine_t)0, (mig_stub_routine_t)_Xmv_debug_info,
		  3, 0, (routine_arg_descriptor_t)0,
		  (mach_msg_size_t)sizeof(mv_reply_t) },
	}
};

mig_routine_t
mach_voucher_server_routine(mach_msg_header_t *InHeadP)
{
	int id = InHeadP->msgh_id - 5400;

	if (id < 0 || id > 4)
		return (0);
	return (mach_voucher_subsystem.routine[id].stub_routine);
}

boolean_t
mach_voucher_server(mach_msg_header_t *InHeadP, mach_msg_header_t *OutHeadP)
{
	mig_routine_t routine;

	/* in the kernel the request is the remote port, the reply the local */
	OutHeadP->msgh_bits = MACH_MSGH_BITS(
	    MACH_MSGH_BITS_LOCAL(InHeadP->msgh_bits), 0);
	OutHeadP->msgh_remote_port = InHeadP->msgh_local_port;
	OutHeadP->msgh_size = (mach_msg_size_t)sizeof(mig_reply_error_t);
	OutHeadP->msgh_local_port = MACH_PORT_NULL;
	OutHeadP->msgh_id = InHeadP->msgh_id + 100;
	OutHeadP->msgh_reserved = 0;
	if ((routine = mach_voucher_server_routine(InHeadP)) == 0) {
		mv_reply_error(OutHeadP, MIG_BAD_ID);
		return (FALSE);
	}
	(*routine)(InHeadP, OutHeadP);
	return (TRUE);
}

/* ---- traps (darwin.ko's -70 and -72) ---- */

static bool
mv_mach_ready(struct thread *td)
{

	if (td->td_proc->p_machdata == NULL)
		mach_task_init_lazy(td->td_proc);
	return (td->td_proc->p_machdata != NULL && current_task() != TASK_NULL);
}

/* host_create_mach_voucher_trap(host, recipes, size, &voucher) */
int	mach_darwin_host_create_mach_voucher(struct thread *, void *);

int
mach_darwin_host_create_mach_voucher(struct thread *td, void *argp)
{
	register_t *a = argp;
	mach_port_name_t host = (mach_port_name_t)a[0], name;
	int size = (int)a[2];
	struct mvoucher *v;
	ipc_port_t port;
	uint8_t *buf;
	kern_return_t kr;
	int kotype;

	if (!mv_mach_ready(td) || !MACH_PORT_NAME_VALID(host) ||
	    ipc_port_translate_send(current_task()->itk_space, host, &port) !=
	    KERN_SUCCESS) {
		td->td_retval[0] = MACH_SEND_INVALID_DEST;
		return (0);
	}
	kotype = ip_kotype(port);
	ip_unlock(port);
	if (kotype != IKOT_HOST && kotype != IKOT_HOST_PRIV) {
		td->td_retval[0] = MACH_SEND_INVALID_DEST;
		return (0);
	}
	if (size < 0) {
		td->td_retval[0] = KERN_INVALID_ARGUMENT;
		return (0);
	}
	if (size > MV_MAX_RAW_RECIPE_ARRAY) {
		td->td_retval[0] = MIG_ARRAY_TOO_LARGE;
		return (0);
	}
	buf = malloc(MAX(size, 1), M_MACH_VOUCHER, M_WAITOK);
	if (copyin((void *)a[1], buf, size) != 0)
		kr = KERN_INVALID_ADDRESS;
	else
		kr = mv_create(buf, size, NULL, &v);
	free(buf, M_MACH_VOUCHER);
	if (kr == KERN_SUCCESS) {
		port = convert_voucher_to_port(IV(v));
		name = IP_VALID(port) ? ipc_port_copyout_send(port,
		    current_task()->itk_space) : MACH_PORT_NAME_NULL;
		if (copyout(&name, (void *)a[3], sizeof(name)) != 0)
			kr = KERN_INVALID_ADDRESS;
	}
	td->td_retval[0] = kr;
	return (0);
}

/* mach_voucher_extract_attr_recipe_trap(voucher, key, recipe, &size) */
int	mach_darwin_voucher_extract_attr_recipe(struct thread *, void *);

int
mach_darwin_voucher_extract_attr_recipe(struct thread *td, void *argp)
{
	register_t *a = argp;
	mach_msg_type_number_t sz, max;
	ipc_voucher_t iv;
	uint8_t *buf;
	kern_return_t kr;

	if (copyin((void *)a[3], &sz, sizeof(sz)) != 0) {
		td->td_retval[0] = KERN_INVALID_ADDRESS;
		return (0);
	}
	if (sz > MV_MAX_RAW_RECIPE_ARRAY) {
		td->td_retval[0] = MIG_ARRAY_TOO_LARGE;
		return (0);
	}
	if (!mv_mach_ready(td) || (iv = convert_port_name_to_voucher(
	    (mach_port_name_t)a[0])) == IPC_VOUCHER_NULL) {
		td->td_retval[0] = MACH_SEND_INVALID_DEST;
		return (0);
	}
	max = sz;
	buf = malloc(MAX(max, 1), M_MACH_VOUCHER, M_WAITOK);
	if (copyin((void *)a[2], buf, max) != 0)
		kr = KERN_INVALID_ADDRESS;
	else
		kr = mv_extract_recipe(MV(iv), (uint32_t)a[1], buf, &sz);
	if (kr == KERN_SUCCESS && sz > 0 && copyout(buf, (void *)a[2], sz))
		kr = KERN_INVALID_ADDRESS;
	if (kr == KERN_SUCCESS && copyout(&sz, (void *)a[3], sizeof(sz)))
		kr = KERN_INVALID_ADDRESS;
	free(buf, M_MACH_VOUCHER);
	ipc_voucher_release(iv);
	td->td_retval[0] = kr;
	return (0);
}

/* ---- messages (ipc_kmsg.c) ---- */

/*
 * xnu's ipc_voucher_send_preprocessing / receive_postprocessing: a new
 * voucher from the one a message carries, with the bank's SEND_PREPROCESS
 * or AUTO_REDEEM applied (the only manager that asks for either). The
 * message's send right is replaced. Not for the kernel's own messages.
 */
static void
mv_kmsg_process(ipc_kmsg_t kmsg, uint32_t cmd)
{
	struct {
		struct mv_recipe r[2];
	} recipe;
	ipc_port_t port = kmsg->ikm_voucher;
	struct mvoucher *v, *nv;
	struct mv_value *bank;
	kern_return_t kr;

	if (!IP_VALID(port) || curthread->td_proc == NULL ||
	    curthread->td_proc->p_machdata == NULL)
		return;
	v = MV(convert_port_to_voucher(port));
	if (v == NULL)
		return;
	/* a voucher's values don't change; the bank's default needs nothing */
	bank = v->val[mv_slot(MV_KEY_BANK)];
	if (bank == NULL) {
		ipc_voucher_release(IV(v));
		return;
	}
	/* copy everything, then the bank's command, from the voucher */
	memset(&recipe, 0, sizeof(recipe));
	recipe.r[0].key = MV_KEY_ALL;
	recipe.r[0].command = MV_COPY;
	recipe.r[1].key = MV_KEY_BANK;
	recipe.r[1].command = cmd;
	kr = mv_create((const uint8_t *)&recipe, sizeof(recipe), v, &nv);
	ipc_voucher_release(IV(v));
	if (kr != KERN_SUCCESS || nv == NULL)
		return;
	ipc_port_release_send(port);
	kmsg->ikm_voucher = convert_voucher_to_port(IV(nv));
}

void	mach_voucher_kmsg_send(ipc_kmsg_t kmsg);
void	mach_voucher_kmsg_receive(ipc_kmsg_t kmsg, mach_msg_option_t option);

void
mach_voucher_kmsg_send(ipc_kmsg_t kmsg)
{

	mv_kmsg_process(kmsg, MV_SEND_PREPROCESS);
}

void
mach_voucher_kmsg_receive(ipc_kmsg_t kmsg, mach_msg_option_t option)
{

	if (option & MACH_RCV_VOUCHER)
		mv_kmsg_process(kmsg, MV_AUTO_REDEEM);
}

/* ---- module ---- */

static void
mv_sysinit(void *arg __unused)
{
	int i;

	sx_init(&mv_lock, "mach vouchers");
	for (i = 0; i < MV_HASH_SIZE; i++) {
		LIST_INIT(&mv_vouchers[i]);
		LIST_INIT(&mv_values[i]);
	}
}

static void
mv_sysuninit(void *arg __unused)
{

	sx_destroy(&mv_lock);
}
SYSINIT(mach_voucher, SI_SUB_KLD, SI_ORDER_FIRST, mv_sysinit, NULL);
SYSUNINIT(mach_voucher, SI_SUB_KLD, SI_ORDER_FIRST, mv_sysuninit, NULL);
