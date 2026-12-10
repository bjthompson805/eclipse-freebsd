/*
 * egltest: Mesa's EGL and OpenGL (Mach-O, asahi gallium driver) in a Darwin
 * process on the M5, through darwin.ko's DRM pass-through.
 *
 *   surfaceless  EGL_PLATFORM_SURFACELESS_MESA: eglInitialize, a desktop
 *                OpenGL context (EGL_OPENGL_API) made current without a
 *                surface; GL_VENDOR/RENDERER/VERSION from libGL's entry points
 *                (the dispatch libEGL's context set); a 64x64 renderbuffer
 *                cleared to (0.25, 0.5, 0.75, 1), glReadPixels checked.
 *   wayland      EGL_PLATFORM_WAYLAND_KHR on the session's compositor:
 *                eglInitialize and a GLES2 config with a window bit
 *                (no window is opened).
 *
 * Build: sh egltest.sh. Run: ./egltest
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct wl_display;
extern struct wl_display *wl_display_connect(const char *name);
extern void wl_display_disconnect(struct wl_display *display);

static int passed, failed;

static void
expect(int ok, const char *what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (ok)
		passed++;
	else
		failed++;
}

static void
surfaceless(void)
{
	PFNEGLGETPLATFORMDISPLAYEXTPROC getPlatformDisplay =
	    (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
	expect(getPlatformDisplay != NULL, "eglGetProcAddress(eglGetPlatformDisplayEXT)");
	if (!getPlatformDisplay)
		return;
	EGLDisplay dpy = getPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
	EGLint major = 0, minor = 0;
	EGLBoolean init = dpy != EGL_NO_DISPLAY && eglInitialize(dpy, &major, &minor);
	printf("surfaceless: EGL %d.%d, error %#x\n", major, minor, eglGetError());
	expect(init, "surfaceless: eglInitialize");
	if (!init)
		return;
	printf("surfaceless: vendor %s, version %s\n", eglQueryString(dpy, EGL_VENDOR),
	    eglQueryString(dpy, EGL_VERSION));
	expect(eglBindAPI(EGL_OPENGL_API), "surfaceless: eglBindAPI(EGL_OPENGL_API)");
	const EGLint attribs[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE };
	EGLConfig config;
	EGLint n = 0;
	eglChooseConfig(dpy, attribs, &config, 1, &n);
	EGLContext ctx = eglCreateContext(dpy, n ? config : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, NULL);
	expect(ctx != EGL_NO_CONTEXT, "surfaceless: eglCreateContext (desktop GL)");
	if (ctx == EGL_NO_CONTEXT) {
		printf("  error %#x\n", eglGetError());
		return;
	}
	expect(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx), "surfaceless: eglMakeCurrent");
	const char *vendor = (const char *)glGetString(GL_VENDOR);
	const char *renderer = (const char *)glGetString(GL_RENDERER);
	const char *version = (const char *)glGetString(GL_VERSION);
	printf("GL_VENDOR %s\nGL_RENDERER %s\nGL_VERSION %s\n", vendor ? vendor : "(null)",
	    renderer ? renderer : "(null)", version ? version : "(null)");
	expect(renderer && strstr(renderer, "M5") != NULL, "surfaceless: GL_RENDERER names the M5");

	PFNGLGENFRAMEBUFFERSPROC genFramebuffers = (PFNGLGENFRAMEBUFFERSPROC)eglGetProcAddress("glGenFramebuffers");
	PFNGLBINDFRAMEBUFFERPROC bindFramebuffer = (PFNGLBINDFRAMEBUFFERPROC)eglGetProcAddress("glBindFramebuffer");
	PFNGLGENRENDERBUFFERSPROC genRenderbuffers = (PFNGLGENRENDERBUFFERSPROC)eglGetProcAddress("glGenRenderbuffers");
	PFNGLBINDRENDERBUFFERPROC bindRenderbuffer = (PFNGLBINDRENDERBUFFERPROC)eglGetProcAddress("glBindRenderbuffer");
	PFNGLRENDERBUFFERSTORAGEPROC renderbufferStorage = (PFNGLRENDERBUFFERSTORAGEPROC)eglGetProcAddress("glRenderbufferStorage");
	PFNGLFRAMEBUFFERRENDERBUFFERPROC framebufferRenderbuffer = (PFNGLFRAMEBUFFERRENDERBUFFERPROC)eglGetProcAddress("glFramebufferRenderbuffer");
	PFNGLCHECKFRAMEBUFFERSTATUSPROC checkFramebufferStatus = (PFNGLCHECKFRAMEBUFFERSTATUSPROC)eglGetProcAddress("glCheckFramebufferStatus");
	GLuint fb, rb;
	genFramebuffers(1, &fb);
	bindFramebuffer(GL_FRAMEBUFFER, fb);
	genRenderbuffers(1, &rb);
	bindRenderbuffer(GL_RENDERBUFFER, rb);
	renderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 64, 64);
	framebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
	expect(checkFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "surfaceless: framebuffer complete");
	glViewport(0, 0, 64, 64);
	glClearColor(0.25f, 0.5f, 0.75f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	static unsigned char pixels[64 * 64 * 4];
	memset(pixels, 0xcd, sizeof(pixels));
	glReadPixels(0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	unsigned bad = 0;
	for (unsigned i = 0; i < 64 * 64; i++) {
		const unsigned char *p = pixels + i * 4;
		bad += abs(p[0] - 64) > 1 || abs(p[1] - 128) > 1 || abs(p[2] - 191) > 1 || p[3] != 255;
	}
	printf("surfaceless: pixel 0 = %u %u %u %u, GL error %#x\n", pixels[0], pixels[1], pixels[2], pixels[3],
	    glGetError());
	expect(bad == 0, "surfaceless: glClear + glReadPixels");
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);
}

static void
wayland(void)
{
	struct wl_display *wl = wl_display_connect(NULL);
	expect(wl != NULL, "wayland: wl_display_connect");
	if (!wl)
		return;
	EGLDisplay dpy = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, wl, NULL);
	EGLint major = 0, minor = 0;
	EGLBoolean init = dpy != EGL_NO_DISPLAY && eglInitialize(dpy, &major, &minor);
	printf("wayland: EGL %d.%d, error %#x\n", major, minor, eglGetError());
	expect(init, "wayland: eglInitialize");
	if (init) {
		const EGLint attribs[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
			EGL_RED_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
		EGLConfig config;
		EGLint n = 0;
		eglChooseConfig(dpy, attribs, &config, 1, &n);
		expect(n > 0, "wayland: a GLES2 window config with alpha");
		eglTerminate(dpy);
	}
	wl_display_disconnect(wl);
}

int
main(void)
{
	surfaceless();
	wayland();
	printf("egltest: %d/%d passed\n", passed, passed + failed);
	return failed != 0;
}
