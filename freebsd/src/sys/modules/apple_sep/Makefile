.PATH: ${SRCTOP}/sys/arm64/apple

KMOD=	apple_sep
SRCS=	apple_sep.c
SRCS+=	bus_if.h device_if.h ofw_bus_if.h opt_platform.h

# darwin.ko's BootPolicy service looks it up (no module dependency).
EXPORT_SYMS=	apple_sep_pnon_call apple_sep_sks_op

.include <bsd.kmod.mk>
