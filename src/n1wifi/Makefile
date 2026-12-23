# Build on the Mac (FreeBSD): make; make install (to /usr/local/sbin).
# The interface is the kernel's own header,
# freebsd/src/sys/arm64/apple/apple_n1_wifi.h.

PROG=	n1wifi
MAN=
CFLAGS+=	-I${.CURDIR}/../../freebsd/src/sys
LDADD=	-lcrypto
BINDIR?=	/usr/local/sbin
WARNS?=	6

.include <bsd.prog.mk>
