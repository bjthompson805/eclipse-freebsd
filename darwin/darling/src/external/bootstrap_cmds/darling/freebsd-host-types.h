/*
 * migcom on a FreeBSD build host: FreeBSD's <sys/_types.h> is used as is, and
 * the bundled Mach headers (darling/include, searched after the system's) need
 * these Darwin types, which only Apple's <sys/_types.h> has.
 */
#ifndef DARLING_MIG_FREEBSD_HOST_TYPES_H
#define DARLING_MIG_FREEBSD_HOST_TYPES_H

typedef unsigned int		__darwin_natural_t;
typedef __darwin_natural_t	__darwin_mach_port_name_t;
typedef __darwin_mach_port_name_t __darwin_mach_port_t;
typedef unsigned char		__darwin_uuid_t[16];
typedef char			__darwin_uuid_string_t[37];

#endif
