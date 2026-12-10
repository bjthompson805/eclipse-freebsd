# Build on the Mac (FreeBSD): make; make install (to /usr/local/sbin).
# n1wifi.h is a copy of freebsd/src/sys/arm64/apple/apple_n1_wifi.h.

PROG=	n1wifi
MAN=
LDADD=	-lcrypto
BINDIR?=	/usr/local/sbin
WARNS?=	6

.include <bsd.prog.mk>
