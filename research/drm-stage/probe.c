#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <fcntl.h>
#include <gbm.h>
#include <stdio.h>
#include <xf86drm.h>

int main(void)
{
    PFNEGLQUERYDEVICESEXTPROC query = (void *)eglGetProcAddress("eglQueryDevicesEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC string = (void *)eglGetProcAddress("eglQueryDeviceStringEXT");
    EGLDeviceEXT devices[16];
    EGLint count = 0;
    query(16, devices, &count);
    for (int i = 0; i < count; i++) {
        const char *card = string(devices[i], EGL_DRM_DEVICE_FILE_EXT);
        const char *render = string(devices[i], EGL_DRM_RENDER_NODE_FILE_EXT);
        printf("EGL %d: card=%s render=%s extensions=%s\n", i,
            card ? card : "-", render ? render : "-", string(devices[i], EGL_EXTENSIONS));
    }
    const char *nodes[] = {"/dev/dri/card0", "/dev/dri/card1", "/dev/dri/renderD128"};
    for (int i = 0; i < 3; i++) {
        int fd = open(nodes[i], O_RDWR);
        drmDevicePtr drm = NULL;
        int ret = drmGetDevice(fd, &drm);
        drmVersionPtr version = drmGetVersion(fd);
        struct gbm_device *gbm = gbm_create_device(fd);
        struct gbm_bo *bo = gbm ? gbm_bo_create(gbm, 64, 64, GBM_FORMAT_XRGB8888,
            GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR) : NULL;
        printf("%s: drmGetDevice=%d driver=%s gbm=%s allocation=%s\n", nodes[i], ret,
            version ? version->name : "-", gbm ? gbm_device_get_backend_name(gbm) : "-",
            bo ? "yes" : "no");
        if (bo) gbm_bo_destroy(bo);
        if (gbm) gbm_device_destroy(gbm);
        if (version) drmFreeVersion(version);
        if (drm) drmFreeDevice(&drm);
    }
}
