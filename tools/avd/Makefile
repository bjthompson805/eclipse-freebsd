# avdtest, for apple_avd(4). Built on the Mac: make -C tools/avd
# Needs pkgconf, gstreamer1 and gstreamer1-plugins-bad (the H.265 parser).

PROG=	avdtest
MAN=
GST=	gstreamer-1.0 gstreamer-codecparsers-1.0
CFLAGS+=	${:!pkgconf --cflags ${GST}!}
# after the system headers: only <arm64/apple/...> comes from here
CFLAGS+=	-idirafter ${.CURDIR}/../../freebsd/src/sys
LDADD+=	${:!pkgconf --libs ${GST}!}
WARNS?=	2

.include <bsd.prog.mk>
