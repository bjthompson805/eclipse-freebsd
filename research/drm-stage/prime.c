#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <stdio.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

int main(void)
{
    int display = open("/dev/dri/card0", O_RDWR);
    int render = open("/dev/dri/renderD128", O_RDWR);
    if (display < 0 || render < 0)
        return 1;
    struct gbm_device *gbm = gbm_create_device(render);
    if (!gbm)
        return 1;
    struct gbm_bo *bo = gbm_bo_create(gbm, 2880, 1800, GBM_FORMAT_ARGB8888,
        GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR);
    if (!bo)
        return 1;
    int prime = gbm_bo_get_fd(bo);
    uint32_t imported;
    errno = 0;
    int result = drmPrimeFDToHandle(display, prime, &imported);
    printf("AGX to Apple KMS: fd=%d ret=%d errno=%d\n", prime, result, errno);
    close(prime);
    gbm_bo_destroy(bo);
    gbm_device_destroy(gbm);
    uint32_t handle, pitch;
    uint64_t size;
    result = drmModeCreateDumbBuffer(display, 2880, 1800, 32, 0, &handle, &pitch, &size);
    if (result == 0) {
        prime = -1;
        int exported = drmPrimeHandleToFD(display, handle, DRM_CLOEXEC, &prime);
        result = exported == 0 ? drmPrimeFDToHandle(display, prime, &imported) : exported;
        printf("Apple KMS local: pitch=%u size=%llu fd=%d ret=%d\n",
            pitch, (unsigned long long)size, prime, result);
        if (prime >= 0)
            close(prime);
        drmModeDestroyDumbBuffer(display, handle);
    } else {
        printf("Apple KMS dumb allocation: ret=%d\n", result);
    }
}
