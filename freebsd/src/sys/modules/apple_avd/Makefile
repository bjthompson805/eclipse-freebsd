.PATH: ${SRCTOP}/sys/arm64/apple ${SRCTOP}/sys/arm64/apple/avd

KMOD=	apple_avd
SRCS=	apple_avd.c avd-hevc.c avd-h264.c avd-h264-parse.c v4l2-h264.c avd_v4l2.c
SRCS+=	avd-vp9.c v4l2-vp9.c avd-av1.c avd-av1-entropymode.c
SRCS+=	bus_if.h device_if.h ofw_bus_if.h opt_platform.h vnode_if.h

# drm-kmod's avddmabuf.ko uses them
EXPORT_SYMS=	apple_avd_set_dmabuf avd_mem_hold avd_mem_rele

# (as they are upstream)
CWARNFLAGS.avd-hevc.c=	-Wno-cast-qual
CWARNFLAGS.v4l2-h264.c=	-Wno-cast-qual

.include <bsd.kmod.mk>
