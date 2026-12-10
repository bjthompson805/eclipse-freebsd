#include <fcntl.h>
#include <stdio.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

int main(void)
{
    const int fd = open("/dev/dri/card0", O_RDWR);
    if (fd < 0 || drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1))
        return 1;
    drmModePlaneResPtr resources = drmModeGetPlaneResources(fd);
    if (!resources)
        return 1;
    for (unsigned i = 0; i < resources->count_planes; i++) {
        drmModePlanePtr plane = drmModeGetPlane(fd, resources->planes[i]);
        if (!plane)
            continue;
        printf("%u:", plane->plane_id);
        for (unsigned j = 0; j < plane->count_formats; j++) {
            const unsigned fourcc = plane->formats[j];
            printf(" %.4s", (const char *)&fourcc);
        }
        puts("");
        drmModeFreePlane(plane);
    }
    drmModeFreePlaneResources(resources);
}
