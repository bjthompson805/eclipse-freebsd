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
void	iokit_entry_set_location(struct iokit_object *e, const char *loc);
/* Its name in one plane, if not its name (the device tree's "device-tree"). */
void	iokit_entry_set_plane_name(struct iokit_object *e, int plane,
	    const char *name);
/* takes the reference on v */
void	iokit_entry_set_property(struct iokit_object *e, const char *key,
	    struct iokit_value *v);
/*
 * e and everything below it in any plane leave the registry; the caller's
 * pointers to them are no longer good.
 */
void	iokit_entry_detach(struct iokit_object *e);
/* Drops every entry but the root (darwin.ko's unload). */
void	iokit_registry_reset(void);

#endif /* !_SYS_MACH_IOKIT_H_ */
