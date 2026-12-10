#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    int fd = open("/dev/dri/card0", O_RDWR);
    if (fd < 0 || drmSetMaster(fd) != 0) {
        perror("DRM master");
        return 1;
    }
    drmModeRes *resources = drmModeGetResources(fd);
    if (!resources || resources->count_connectors != 1 || resources->count_crtcs != 1)
        return 1;
    uint32_t connector_id = resources->connectors[0], crtc_id = resources->crtcs[0];
    drmModeConnector *connector = drmModeGetConnector(fd, connector_id);
    drmModeCrtc *original = drmModeGetCrtc(fd, crtc_id);
    if (!connector || !original || connector->connection != DRM_MODE_CONNECTED || connector->count_modes < 1)
        return 1;
    drmModeModeInfo *mode = &connector->modes[0];
    uint32_t handles[4] = {0}, pitches[4] = {0}, offsets[4] = {0}, fb = 0;
    uint64_t size, offset;
    printf("Allocating AR24 for %s\n", mode->name);
    if (drmModeCreateDumbBuffer(fd, mode->hdisplay, mode->vdisplay, 32, 0, handles, pitches, &size) ||
        drmModeMapDumbBuffer(fd, handles[0], &offset)) {
        perror("dumb buffer");
        return 1;
    }
    puts("Mapping dumb buffer into userspace");
    uint32_t *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, offset);
    if (pixels == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    puts("Writing mapped pixels");
    for (uint64_t i = 0; i < size / sizeof(*pixels); i++)
        pixels[i] = 0xff23435a;
    if (drmModeAddFB2(fd, mode->hdisplay, mode->vdisplay, DRM_FORMAT_ARGB8888, handles, pitches, offsets, &fb, 0)) {
        perror("add framebuffer");
        return 1;
    }
    printf("Setting CRTC %u on connector %u\n", crtc_id, connector_id);
    if (drmModeSetCrtc(fd, crtc_id, fb, 0, 0, &connector_id, 1, mode)) {
        perror("set CRTC");
        return 1;
    }
    puts("Scanout commit succeeded");
    sleep(1);
    if (original->mode_valid && drmModeSetCrtc(fd, crtc_id, original->buffer_id,
        original->x, original->y, &connector_id, 1, &original->mode))
        perror("restore CRTC");
    drmModeRmFB(fd, fb);
    munmap(pixels, size);
    drmModeDestroyDumbBuffer(fd, handles[0]);
    close(fd);
}
