.PATH: ${SRCTOP}/sys/arm64/apple ${SRCTOP}/sys/arm64/apple/avd

KMOD=	apple_avd
SRCS=	apple_avd.c avd-hevc.c
SRCS+=	bus_if.h device_if.h ofw_bus_if.h opt_platform.h

# (as it is upstream)
CWARNFLAGS.avd-hevc.c=	-Wno-cast-qual

.include <bsd.kmod.mk>
