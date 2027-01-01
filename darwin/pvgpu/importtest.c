/*
 * importtest: does the host's EGL (Mesa asahi, what Hyprland samples with)
 * import the kind of dma-buf darwin-display-host gives the compositor, and read the
 * right pixels from it?  A native FreeBSD program, run with no compositor
 * involved, so a failure here cannot take the session down.
 *
 * Cases:
 *   gbm      a linear XRGB8888 gbm buffer object (Mesa's own allocation):
 *            the control, a linear import that should work
 *   userptr  16K-aligned anonymous memory made an agxdrm object with
 *            GEM_USERPTR and exported, as pvgpudisplay.c does with the
 *            guest's display surfaces
 *
 * Each case fills the pixels with a known pattern, imports the dma-buf with
 * eglCreateImageKHR (EGL_LINUX_DMA_BUF_EXT, modifier LINEAR), samples it
 * into a framebuffer and reads the result back.
 *
 * Build: sh importtest.sh.  Run: ./importtest [gbm|userptr] ...
 */

#include <sys/mman.h>

#include <errno.h>
#include <stdbool.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <gbm.h>
#include <xf86drm.h>
#include <drm_fourcc.h>

#include "asahi_drm.h"
#include "dma-buf.h"

#define W	1920
#define H	1080
#define STRIDE	(W * 4)
#define SIZE	((STRIDE * H + 0x3fff) & ~0x3fff)

static int drm_fd;
/*
 * A dma-buf must be exported read-write (as Mesa's are): its sync ioctls
 * refuse a read-only file (EBADF), and then Mesa drops every batch using
 * the buffer.  IMPORTTEST_RDONLY=1 exports read-only, to see that.
 */
static int export_flags = DRM_CLOEXEC | DRM_RDWR;
/*
 * The buffers' format: XRGB8888 (the display's), or with IMPORTTEST_ARGB=1
 * ARGB8888 (the pointer layer's; the pattern's alpha is opaque, so the
 * same pixels come back)
 */
static EGLint fourcc = DRM_FORMAT_XRGB8888;
static struct gbm_device *gbm;
static EGLDisplay dpy;
static PFNEGLCREATEIMAGEKHRPROC create_image;
static PFNEGLDESTROYIMAGEKHRPROC destroy_image;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target;

/* BGRA bytes in memory (XRGB8888): a color from the pixel's place */
static uint32_t
pattern(int x, int y)
{
	return (0xff000000u | (x & 0xff) << 16 | (y & 0xff) << 8 |
	    ((x ^ y) & 0xff));
}

static void
fill(uint8_t *p)
{
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++)
			*(uint32_t *)(p + y * STRIDE + x * 4) = pattern(x, y);
}

static int
setup(void)
{
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display;
	EGLConfig cfg;
	EGLContext ctx;
	EGLint n;
	static const EGLint ctx_attr[] = {
		EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE
	};

	drm_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	if (drm_fd < 0) {
		perror("renderD128");
		return (-1);
	}
	gbm = gbm_create_device(drm_fd);
	get_platform_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)
	    eglGetProcAddress("eglGetPlatformDisplayEXT");
	dpy = get_platform_display(EGL_PLATFORM_GBM_KHR, gbm, NULL);
	if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) {
		fprintf(stderr, "eglInitialize: 0x%x\n", eglGetError());
		return (-1);
	}
	printf("EGL: %s; %s\n", eglQueryString(dpy, EGL_VENDOR),
	    eglQueryString(dpy, EGL_VERSION));
	eglBindAPI(EGL_OPENGL_ES_API);
	cfg = NULL;
	(void)eglChooseConfig(dpy, (EGLint[]){ EGL_NONE }, &cfg, 1, &n);
	ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT,
	    ctx_attr);
	if (ctx == EGL_NO_CONTEXT ||
	    !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
		fprintf(stderr, "context: 0x%x\n", eglGetError());
		return (-1);
	}
	printf("GL: %s\n", glGetString(GL_RENDERER));
	create_image = (PFNEGLCREATEIMAGEKHRPROC)
	    eglGetProcAddress("eglCreateImageKHR");
	destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)
	    eglGetProcAddress("eglDestroyImageKHR");
	image_target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
	    eglGetProcAddress("glEGLImageTargetTexture2DOES");
	return (0);
}

static GLuint
program(void)
{
	static const char *vs =
	    "attribute vec2 p; varying vec2 t;\n"
	    "void main() { t = p * 0.5 + 0.5; gl_Position = vec4(p, 0, 1); }\n";
	static const char *fs =
	    "precision mediump float; uniform sampler2D s; varying vec2 t;\n"
	    "void main() { gl_FragColor = texture2D(s, t); }\n";
	GLuint prog = glCreateProgram();
	const char *src[2] = { vs, fs };
	GLenum kind[2] = { GL_VERTEX_SHADER, GL_FRAGMENT_SHADER };

	for (int i = 0; i < 2; i++) {
		GLuint sh = glCreateShader(kind[i]);

		glShaderSource(sh, 1, &src[i], NULL);
		glCompileShader(sh);
		glAttachShader(prog, sh);
	}
	glBindAttribLocation(prog, 0, "p");
	glLinkProgram(prog);
	return (prog);
}

/* import fd, sample it 1:1 into a W x H framebuffer, compare */
static int
check(const char *name, int fd)
{
	EGLint attr[] = {
		EGL_WIDTH, W, EGL_HEIGHT, H,
		EGL_LINUX_DRM_FOURCC_EXT, fourcc,
		EGL_DMA_BUF_PLANE0_FD_EXT, fd,
		EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
		EGL_DMA_BUF_PLANE0_PITCH_EXT, STRIDE,
		EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
		    (EGLint)(DRM_FORMAT_MOD_LINEAR & 0xffffffff),
		EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
		    (EGLint)(DRM_FORMAT_MOD_LINEAR >> 32),
		EGL_NONE
	};
	static const float quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	EGLImageKHR img;
	GLuint tex, rt, fb, prog;
	uint8_t *out;
	int bad = 0, first = -1;

	/* Mesa's implicit sync on a shared buffer (agx_batch.c): a sync
	 * file from the dma-buf, else a DMA_BUF_IOCTL_SYNC wait; if both
	 * fail it drops the batch */
	{
		struct dma_buf_export_sync_file es = {
			.flags = DMA_BUF_SYNC_RW, .fd = -1
		};
		struct dma_buf_sync ds = {
			.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW
		};

		printf("%s: EXPORT_SYNC_FILE: %s\n", name,
		    drmIoctl(fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &es) == 0 ?
		    "ok" : strerror(errno));
		if (es.fd >= 0)
			close(es.fd);
		printf("%s: DMA_BUF_IOCTL_SYNC: %s\n", name,
		    drmIoctl(fd, DMA_BUF_IOCTL_SYNC, &ds) == 0 ? "ok" :
		    strerror(errno));
		ds.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW;
		(void)drmIoctl(fd, DMA_BUF_IOCTL_SYNC, &ds);
	}
	/* the size Mesa's import binds (agx_bo_import: lseek) */
	printf("%s: dma-buf size 0x%jx\n", name,
	    (uintmax_t)lseek(fd, 0, SEEK_END));
	(void)lseek(fd, 0, SEEK_SET);
	img = create_image(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL,
	    attr);
	if (img == EGL_NO_IMAGE_KHR) {
		printf("%s: eglCreateImageKHR FAILED: 0x%x\n", name,
		    eglGetError());
		return (-1);
	}
	printf("%s: eglCreateImageKHR ok\n", name);
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	image_target(GL_TEXTURE_2D, img);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	if (glGetError() != GL_NO_ERROR)
		printf("%s: glEGLImageTargetTexture2DOES: GL error\n", name);

	glGenTextures(1, &rt);
	glBindTexture(GL_TEXTURE_2D, rt);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA,
	    GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &fb);
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
	    GL_TEXTURE_2D, rt, 0);
	glViewport(0, 0, W, H);
	prog = program();
	glUseProgram(prog);
	glUniform1i(glGetUniformLocation(prog, "s"), 0);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, tex);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
	glEnableVertexAttribArray(0);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

	out = malloc(STRIDE * H);
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, out);
	/* RGBA read back; the source's row y is the texture's row y */
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			uint32_t want = pattern(x, y);
			uint8_t *o = out + (y * W + x) * 4;

			if (o[0] != (want >> 16 & 0xff) ||
			    o[1] != (want >> 8 & 0xff) ||
			    o[2] != (want & 0xff)) {
				if (first < 0)
					first = y * W + x;
				bad++;
			}
		}
	if (bad == 0)
		printf("%s: sampled pixels all right\n", name);
	else {
		uint8_t *o = out + first * 4;

		printf("%s: %d pixels wrong; first (%d,%d) %02x%02x%02x, "
		    "wanted %06x\n", name, bad, first % W, first / W, o[0],
		    o[1], o[2], pattern(first % W, first / W) & 0xffffff);
	}
	printf("%s: GL error 0x%x\n", name, glGetError());
	if (getenv("IMPORTTEST_CLEAR") != NULL) {
		/* the GPU writes the imported image: the caller looks */
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
		    GL_TEXTURE_2D, tex, 0);
		printf("%s: imported image as a render target: 0x%x\n", name,
		    glCheckFramebufferStatus(GL_FRAMEBUFFER));
		glClearColor(1.0, 0.0, 0.0, 1.0);
		glClear(GL_COLOR_BUFFER_BIT);
		glFinish();
	}
	free(out);
	glDeleteFramebuffers(1, &fb);
	glDeleteTextures(1, &rt);
	glDeleteTextures(1, &tex);
	destroy_image(dpy, img);
	return (bad ? -1 : 0);
}

/*
 * A linear gbm buffer: on this EGL display's own device (the object is in
 * Mesa's table already, no real import), or on a gbm device of another DRM
 * file (as another process's buffer would be: Mesa's real import path).
 */
static int
case_gbm(const char *name, bool other)
{
	struct gbm_device *g = gbm;
	struct gbm_bo *bo;
	uint32_t stride;
	void *map = NULL;
	uint8_t *p;
	int fd, fd2 = -1, error;

	if (other) {
		fd2 = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
		g = gbm_create_device(fd2);
	}
	bo = gbm_bo_create_with_modifiers2(g, W, H, GBM_FORMAT_XRGB8888,
	    (uint64_t[]){ DRM_FORMAT_MOD_LINEAR }, 1, 0);
	if (bo == NULL) {
		printf("%s: gbm_bo_create: %s\n", name, strerror(errno));
		return (-1);
	}
	if (getenv("IMPORTTEST_DIRECT") != NULL) {
		/* the object's own mapping, not gbm's (maybe a staging copy) */
		struct drm_asahi_gem_mmap_offset mo = {
			.handle = gbm_bo_get_handle(bo).u32
		};

		if (drmIoctl(gbm_device_get_fd(g), DRM_IOCTL_ASAHI_GEM_MMAP_OFFSET,
		    &mo) != 0 || (p = mmap(NULL, STRIDE * H, PROT_READ |
		    PROT_WRITE, MAP_SHARED, gbm_device_get_fd(g), mo.offset)) ==
		    MAP_FAILED) {
			printf("%s: direct map: %s\n", name, strerror(errno));
			return (-1);
		}
		printf("%s: filled through the object's own mapping\n", name);
		fill(p);
		munmap(p, STRIDE * H);
	} else {
		p = gbm_bo_map(bo, 0, 0, W, H, GBM_BO_TRANSFER_WRITE, &stride,
		    &map);
		if (p == NULL || stride != STRIDE) {
			printf("%s: map: %p stride %u\n", name, (void *)p,
			    stride);
			gbm_bo_destroy(bo);
			return (-1);
		}
		fill(p);
		gbm_bo_unmap(bo, map);
	}
	fd = gbm_bo_get_fd(bo);
	error = check(name, fd);
	close(fd);
	gbm_bo_destroy(bo);
	if (other) {
		gbm_device_destroy(g);
		close(fd2);
	}
	return (error);
}

static int
case_userptr(void)
{
	struct drm_asahi_gem_userptr up;
	struct drm_gem_close gc;
	uint8_t *p;
	int fd, fd2, error;

	/* a DRM file of its own, as darwin-display-host's: on EGL's, the object's
	 * handle would be Mesa's import's too, closed twice */
	fd2 = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE |
	    MAP_ALIGNED(14), -1, 0);
	if (fd2 < 0 || p == MAP_FAILED) {
		perror("userptr: renderD128 or mmap");
		return (-1);
	}
	fill(p);
	memset(&up, 0, sizeof(up));
	up.userptr = (uintptr_t)p;
	up.size = SIZE;
	if (drmIoctl(fd2, DRM_IOCTL_ASAHI_GEM_USERPTR, &up) != 0) {
		printf("userptr: GEM_USERPTR: %s\n", strerror(errno));
		return (-1);
	}
	if (drmPrimeHandleToFD(fd2, up.handle, export_flags, &fd) != 0) {
		printf("userptr: export: %s\n", strerror(errno));
		return (-1);
	}
	error = check("userptr", fd);
	close(fd);
	gc = (struct drm_gem_close){ .handle = up.handle };
	(void)drmIoctl(fd2, DRM_IOCTL_GEM_CLOSE, &gc);
	close(fd2);
	munmap(p, SIZE);
	return (error);
}

/*
 * An ordinary agxdrm object made on a DRM file of its own (as another
 * process would), filled through its CPU mapping, exported: Mesa's real
 * import path (the object not in its table) without a userptr object.
 */
static int
case_gem(void)
{
	struct drm_asahi_gem_create gc;
	struct drm_asahi_gem_mmap_offset mo;
	struct drm_gem_close cl;
	uint8_t *p;
	int fd2, fd, error;

	fd2 = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	memset(&gc, 0, sizeof(gc));
	gc.size = SIZE;
	if (drmIoctl(fd2, DRM_IOCTL_ASAHI_GEM_CREATE, &gc) != 0) {
		printf("gem: GEM_CREATE: %s\n", strerror(errno));
		return (-1);
	}
	mo = (struct drm_asahi_gem_mmap_offset){ .handle = gc.handle };
	if (drmIoctl(fd2, DRM_IOCTL_ASAHI_GEM_MMAP_OFFSET, &mo) != 0) {
		printf("gem: MMAP_OFFSET: %s\n", strerror(errno));
		return (-1);
	}
	p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd2,
	    mo.offset);
	if (p == MAP_FAILED) {
		printf("gem: mmap: %s\n", strerror(errno));
		return (-1);
	}
	fill(p);
	munmap(p, SIZE);
	/* did the writes land in the object?  read them through a new map */
	p = mmap(NULL, SIZE, PROT_READ, MAP_SHARED, fd2, mo.offset);
	if (p != MAP_FAILED) {
		printf("gem: object's pixel (1,0) through a new map: %08x, "
		    "wanted %08x\n", *(uint32_t *)(p + 4), pattern(1, 0));
		munmap(p, SIZE);
	}
	if (drmPrimeHandleToFD(fd2, gc.handle, export_flags, &fd) != 0) {
		printf("gem: export: %s\n", strerror(errno));
		return (-1);
	}
	error = check("gem", fd);
	close(fd);
	p = mmap(NULL, SIZE, PROT_READ, MAP_SHARED, fd2, mo.offset);
	if (p != MAP_FAILED) {
		printf("gem: object's pixel (1,0) after the GPU's turn: %08x\n",
		    *(uint32_t *)(p + 4));
		munmap(p, SIZE);
	}
	cl = (struct drm_gem_close){ .handle = gc.handle };
	(void)drmIoctl(fd2, DRM_IOCTL_GEM_CLOSE, &cl);
	close(fd2);
	return (error);
}

int
main(int argc, char **argv)
{
	int failed = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (getenv("IMPORTTEST_RDONLY") != NULL)
		export_flags = DRM_CLOEXEC;
	if (getenv("IMPORTTEST_ARGB") != NULL)
		fourcc = DRM_FORMAT_ARGB8888;
	if (setup() != 0)
		return (2);
	if (argc < 2)
		argv = (char *[]){ argv[0], "gbm", "userptr", NULL };
	for (argv++; *argv != NULL; argv++) {
		if (strcmp(*argv, "gbm") == 0)
			failed |= case_gbm("gbm", false) != 0;
		else if (strcmp(*argv, "gbm2") == 0)
			failed |= case_gbm("gbm2", true) != 0;
		else if (strcmp(*argv, "gem") == 0)
			failed |= case_gem() != 0;
		else if (strcmp(*argv, "userptr") == 0)
			failed |= case_userptr() != 0;
		else {
			fprintf(stderr, "unknown case %s\n", *argv);
			return (2);
		}
	}
	return (failed);
}
