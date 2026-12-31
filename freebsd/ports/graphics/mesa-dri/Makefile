PORTNAME=	mesa-dri
PORTVERSION=	${MESAVERSION}
PORTREVISION=	1
CATEGORIES=	graphics

COMMENT=	OpenGL and Vulkan drivers for the M5 GPU (asahi, Honeykrisp)
WWW=		https://github.com/bjthompson805/eclipse-freebsd

LIB_DEPENDS+=	libgbm.so:graphics/mesa-libs
# The video decoder's VA-API driver, so that every desktop has it.
RUN_DEPENDS+=	${LOCALBASE}/lib/dri/v4l2_request_drv_video.so:multimedia/libva-v4l2_request

DESCR=		${.CURDIR}/pkg-descr

.include "${.CURDIR:H:H}/graphics/mesa-dri/Makefile.common"
