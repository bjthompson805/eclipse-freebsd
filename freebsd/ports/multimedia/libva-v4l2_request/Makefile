# Eclipse FreeBSD's own port: FreeBSD has none.
PORTNAME=	libva-v4l2_request
PORTVERSION=	1.3.11.20261229
CATEGORIES=	multimedia

MAINTAINER=	eclipse-freebsd
COMMENT=	VA-API driver for Apple silicon's video decoder
WWW=		https://github.com/aurora-silicon/libva-v4l2_request

LICENSE=	GPLv3+
LICENSE_FILE=	${WRKSRC}/COPYING

LIB_DEPENDS=	libdrm.so:graphics/libdrm \
		libva.so:multimedia/libva

ONLY_FOR_ARCHS=		aarch64
ONLY_FOR_ARCHS_REASON=	it is for the video decoder of Apple silicon Macs

USES=		meson pkgconfig
USE_GITHUB=	yes
GH_ACCOUNT=	aurora-silicon
GH_TAGNAME=	d98f11e896eafda4c8decdaec0a5a4f8226050f7

# files/include: Linux's header names, for the kernel's own V4L2 headers
# (sys/arm64/apple/v4l2), which tools/pkg/build.sh puts there, too.
CFLAGS+=	-I${FILESDIR}/include -DENODATA=ENOATTR

# libva asks for a driver of the GPU's name, which is asahi here.
PLIST_FILES=	lib/dri/asahi_drv_video.so \
		lib/dri/v4l2_request_drv_video.so

# (the tests replace Linux's libc functions)
post-patch:
	@${REINPLACE_CMD} -e "/^subdir('tests')/d" ${WRKSRC}/meson.build

post-install:
	${LN} -sf v4l2_request_drv_video.so \
	    ${STAGEDIR}${PREFIX}/lib/dri/asahi_drv_video.so

.include <bsd.port.mk>
