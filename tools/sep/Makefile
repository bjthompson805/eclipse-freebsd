# sepctl(8), for apple_sep(4). Built on the Mac: make -C tools/sep

PROG=	sepctl
MAN=
LIBADD=	geom
# after the system headers: only <arm64/apple/apple_sep.h> comes from here
CFLAGS+= -idirafter ${.CURDIR}/../../freebsd/src/sys
WARNS?=	6

.include <bsd.prog.mk>
