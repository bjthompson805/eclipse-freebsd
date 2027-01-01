/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * mach.ko's IOKit (compat/mach/iokit.c, iokit_value.c): the registry and
 * its MIG interface, xnu's subsystem 2800 (device.defs), for Apple's
 * IOKit.framework.  mach.ko keeps the mechanism; darwin.ko builds this
 * Mac's registry content with the functions below.
 */

#ifndef _SYS_MACH_IOKIT_H_
#define	_SYS_MACH_IOKIT_H_

#include <sys/types.h>

/* ---- property values (libkern's OSObjects, as far as IOKit needs) ---- */

enum iokit_vtype {
	IOV_DICT = 1,		/* OSDictionary: keys are symbols */
	IOV_ARRAY,		/* OSArray */
	IOV_SET,		/* OSSet */
	IOV_NUMBER,		/* OSNumber: value and width in bits */
	IOV_SYMBOL,		/* OSSymbol */
	IOV_STRING,		/* OSString */
	IOV_DATA,		/* OSData */
	IOV_BOOL,		/* OSBoolean */
};

struct iokit_value {
	u_int		refs;
	uint8_t		type;		/* enum iokit_vtype */
	uint8_t		bits;		/* IOV_NUMBER: 8, 16, 32, 64 */
	uint32_t	count;		/* elements, pairs, or bytes */
	uint32_t	cap;		/* collections: allocated slots */
	union {
		uint64_t	num;
		bool		b;
		char		*str;	/* symbol, string: NUL-terminated */
		uint8_t		*data;
		/* array, set: count items; dict: count (key, value) pairs */
		struct iokit_value **items;
	};
};

struct iokit_value *iokit_value_dict(void);
struct iokit_value *iokit_value_array(void);
struct iokit_value *iokit_value_string(const char *s);
struct iokit_value *iokit_value_symbol(const char *s);
struct iokit_value *iokit_value_data(const void *p, size_t len);
struct iokit_value *iokit_value_number(uint64_t v, int bits);
struct iokit_value *iokit_value_bool(bool b);
struct iokit_value *iokit_value_hold(struct iokit_value *v);
void	iokit_value_rele(struct iokit_value *v);
/* both take the reference on v */
void	iokit_value_dict_set(struct iokit_value *d, const char *key,
	    struct iokit_value *v);
void	iokit_value_array_add(struct iokit_value *a, struct iokit_value *v);
/* key and its value leave d; false if d has no such key */
bool	iokit_value_dict_remove(struct iokit_value *d, const char *key);
struct iokit_value *iokit_value_dict_get(const struct iokit_value *d,
	    const char *key);
bool	iokit_value_equal(const struct iokit_value *a,
	    const struct iokit_value *b);
/* a string or symbol's text, or NULL */
const char *iokit_value_cstr(const struct iokit_value *v);

/*
 * libkern's binary serialization (OSSerializeBinary.cpp): out, in an
 * M_MACH_VM buffer (for vm_map_copyin); in, from a buffer.
 */
int	iokit_value_serialize(const struct iokit_value *v, char **bufp,
	    size_t *lenp);
struct iokit_value *iokit_value_unserialize(const void *buf, size_t len);
/* libkern's XML (OSSerialize), NUL-terminated, likewise in M_MACH_VM */
int	iokit_value_serialize_xml(const struct iokit_value *v, char **bufp,
	    size_t *lenp);

/* ---- the registry, for darwin.ko ---- */

#define	IOKIT_PLANE_SERVICE	0	/* "IOService" */
#define	IOKIT_PLANE_DEVICETREE	1	/* "IODeviceTree" */
#define	IOKIT_PLANE_POWER	2	/* "IOPower" */
#define	IOKIT_NPLANES		3

struct iokit_object;

/* The registry root ("Root", class IORegistryEntry); not held. */
struct iokit_object *iokit_registry_root(void);
/*
 * A new entry: classes is its class and superclasses, most derived first,
 * NUL-separated and ending in an empty string ("IOService\0IORegistryEntry\0"),
 * not copied (a constant); name is copied.  It starts in no plane.
 */
struct iokit_object *iokit_entry_create(const char *classes,
	    const char *name);
void	iokit_entry_attach(struct iokit_object *child,
	    struct iokit_object *parent, int plane);
/*
 * e, made after the registry was built, is attached and has its
 * properties: the matching notifications waiting for one like it get it
 * (IOService::registerService).
 */
void	iokit_entry_publish(struct iokit_object *e);
/* Its registry entry ID (IORegistryEntryGetRegistryEntryID's). */
uint64_t iokit_entry_id(const struct iokit_object *e);
void	iokit_entry_set_location(struct iokit_object *e, const char *loc);
/* Its name in one plane, if not its name (the device tree's "device-tree"). */
void	iokit_entry_set_plane_name(struct iokit_object *e, int plane,
	    const char *name);
/* takes the reference on v */
void	iokit_entry_set_property(struct iokit_object *e, const char *key,
	    struct iokit_value *v);
/*
 * Programs named comm (p_comm) don't see e's property key; all others do.
 * One such property per entry; both strings are kept, not copied
 * (constants).  A matching dictionary still compares it.  Before e is
 * attached.
 */
void	iokit_entry_hide_property(struct iokit_object *e, const char *key,
	    const char *comm);
/*
 * e takes IORegistryEntrySetCFProperties from root: each key of the
 * dictionary is set, as IODTNVRAM's setProperties (in memory only; its
 * IONVRAM-DELETE-PROPERTY removes the key it names).  Other entries
 * refuse (kIOReturnUnsupported).  Before e is attached.
 */
void	iokit_entry_set_writable(struct iokit_object *e);
/*
 * e and everything below it in any plane leave the registry; the caller's
 * pointers to them are no longer good.
 */
void	iokit_entry_detach(struct iokit_object *e);
/*
 * Drops every entry but the root (darwin.ko's unload), and closes every
 * connection to a user client darwin.ko provides.
 */
void	iokit_registry_reset(void);

/* ---- user clients, for darwin.ko ---- */

struct proc;
struct vm_object;

/*
 * One IOConnectCallMethod (io_connect_method), run in the caller's thread.
 * Inband structures are kernel copies; out-of-line ones are the caller's
 * addresses (IOKitLib passes structures over 4096 bytes that way), for
 * copyin and copyout.  The output counts come in as the room the caller
 * gave and go back as what the method wrote.
 */
struct iokit_call {
	uint32_t	selector;
	const uint64_t	*scalar_in;
	uint32_t	scalar_in_cnt;
	const void	*struct_in;
	uint32_t	struct_in_size;
	uint64_t	ool_in;
	uint64_t	ool_in_size;
	uint64_t	*scalar_out;
	uint32_t	scalar_out_cnt;
	void		*struct_out;
	uint32_t	struct_out_size;
	uint64_t	ool_out;
	uint64_t	ool_out_size;
	/*
	 * io_connect_async_method: the wake port's send right (an
	 * ipc_port_t; NULL for a synchronous call) and the reference
	 * (asyncRef) to send completions with.  The method may keep the
	 * right by setting wake to NULL; otherwise it is released after.
	 */
	void		*wake;
	const uint64_t	*ref;
	uint32_t	ref_cnt;
	/*
	 * io_connect_method_var_output (IOConnectCallMethod with a
	 * variable-size struct output): var_out_ok is set, and the method
	 * may answer an object in var_out (its reference passes to the
	 * caller; serialized, as xnu's structureVariableOutputData).
	 */
	bool		var_out_ok;
	struct iokit_value *var_out;
};

/*
 * A service's user client (IOService::newUserClient and the
 * IOUserClient it makes).  Each returns an IOReturn.
 */
struct iokit_uc_ops {
	/* IOServiceOpen: arg is iokit_entry_set_userclient's; *privp is
	   the new connection's */
	int	(*open)(void *arg, uint32_t type, struct proc *p,
		    void **privp);
	/* the connection is gone (its last right, or darwin.ko's unload) */
	void	(*close)(void *priv);
	int	(*method)(void *priv, struct iokit_call *call);
	/*
	 * clientMemoryForType: an object (with a reference for the caller)
	 * and the size to map; *protp may drop VM_PROT_WRITE.
	 */
	int	(*memory)(void *priv, uint32_t type, struct vm_object **objp,
		    uint64_t *sizep, int *protp);
	/*
	 * IOConnectTrap0-6 (getTargetAndTrapForIndex and the call): index
	 * and its six arguments, in the caller's thread; returns an IOReturn.
	 */
	int	(*trap)(void *priv, uint32_t index, const uint64_t *args);
	/*
	 * IOConnectSetNotificationPort: type, a send right of the user
	 * client's own (an ipc_port_t, or NULL: the port was taken away),
	 * which it releases with iokit_port_release(), and the reference.
	 * Optional; mach.ko keeps the connection's last port as well.
	 */
	void	(*notify_port)(void *priv, uint32_t type, void *port,
		    uint64_t reference);
};

/*
 * A header-only message, msgh_id id, to port (a send right the caller
 * keeps), as xnu's IODataQueue::sendDataAvailableNotification: not sent
 * when the port's queue is full (the receiver has one waiting already).
 * Returns 0, or a mach_msg_return_t.
 */
int	iokit_port_notify(void *port, int32_t id);
void	iokit_port_release(void *port);

/*
 * An async completion to port (a send right the caller keeps), as xnu's
 * IOUserClient::sendAsyncResult64: kOSNotificationMessageID,
 * OSNotificationHeader64 {size, kIOAsyncCompletionNotificationType, the
 * 8-word reference}, the result, then nargs (at most 16) u64 args.
 * IOKitLib's IODispatchCalloutFromMessage calls reference[1] (the
 * callout) with reference[2] (its refcon), the result and the args.  Not
 * sent when the port's queue is full.  Returns 0, or a mach_msg_return_t.
 */
int	iokit_port_async_result(void *port, const uint64_t *reference,
	    int32_t result, const uint64_t *args, unsigned nargs);

/*
 * iokit_user_client_trap (Mach trap 100, darwin.ko's table): the trap on
 * the connection connect names in the current task's space.
 */
int	iokit_connect_trap(uint32_t connect, uint32_t index,
	    const uint64_t *args);

/*
 * e's user client: IOServiceOpen of e calls ops->open.  cls is its
 * IOUserClientClass (copied).  The entry must not be in the registry yet.
 */
void	iokit_entry_set_userclient(struct iokit_object *e, const char *cls,
	    const struct iokit_uc_ops *ops, void *arg);

#endif /* !_SYS_MACH_IOKIT_H_ */
