# The video decoder's buffers (apple_avd, in the kernel's tree) as dma-bufs.
.include "../kconfig.mk"

SRCDIR=	${.CURDIR}

.PATH:	${SRCDIR}

KMOD=	avddmabuf

SRCS=	avd_dmabuf.c

SRCS+=	${LINUXKPI_GENSRCS} \
	device_if.h \
	bus_if.h \
	vnode_if.h

CLEANFILES+= ${KMOD}.ko.full ${KMOD}.ko.debug

.include <bsd.kmod.mk>

.include "../linuxkpi_version.mk"
.include "../compiler_flags.mk"

CFLAGS+= -I${.CURDIR:H}/linuxkpi/gplv2/include
CFLAGS+= -I${.CURDIR:H}/linuxkpi/bsd/include
CFLAGS+= -I${SYSDIR}/compat/linuxkpi/common/include
CFLAGS+= -I${SYSDIR}/compat/linuxkpi/dummy/include
CFLAGS+= -I${.CURDIR:H}/include
CFLAGS+= -I${.CURDIR:H}/include/uapi

CFLAGS+= '-DKBUILD_MODNAME="${KMOD}"'

CWARNFLAGS+= -Wno-cast-qual -Wno-gnu-pointer-arith
