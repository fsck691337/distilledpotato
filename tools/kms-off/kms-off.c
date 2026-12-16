// kms-off CARD: detach every framebuffer and disable every CRTC with one atomic commit, so a DRM module left
// holding a dead compositor's buffers can be unloaded.
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

static uint32_t prop_id(int fd, uint32_t obj, uint32_t type, const char *name) {
    drmModeObjectProperties *p = drmModeObjectGetProperties(fd, obj, type);
    uint32_t id = 0;
    if (!p) return 0;
    for (uint32_t i = 0; i < p->count_props && !id; i++) {
        drmModePropertyRes *r = drmModeGetProperty(fd, p->props[i]);
        if (r && !strcmp(r->name, name)) id = r->prop_id;
        drmModeFreeProperty(r);
    }
    drmModeFreeObjectProperties(p);
    return id;
}

int main(int argc, char **argv) {
    int fd = open(argc > 1 ? argv[1] : "/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) { perror("open"); return 1; }
    if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) || drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1)) { perror("caps"); return 1; }
    drmModeRes *res = drmModeGetResources(fd);
    drmModePlaneRes *planes = drmModeGetPlaneResources(fd);
    if (!res || !planes) { perror("resources"); return 1; }
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    for (uint32_t i = 0; i < planes->count_planes; i++) {
        uint32_t id = planes->planes[i];
        drmModeAtomicAddProperty(req, id, prop_id(fd, id, DRM_MODE_OBJECT_PLANE, "FB_ID"), 0);
        drmModeAtomicAddProperty(req, id, prop_id(fd, id, DRM_MODE_OBJECT_PLANE, "CRTC_ID"), 0);
    }
    for (int i = 0; i < res->count_connectors; i++) {
        uint32_t id = res->connectors[i];
        drmModeAtomicAddProperty(req, id, prop_id(fd, id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID"), 0);
    }
    for (int i = 0; i < res->count_crtcs; i++) {
        uint32_t id = res->crtcs[i];
        drmModeAtomicAddProperty(req, id, prop_id(fd, id, DRM_MODE_OBJECT_CRTC, "ACTIVE"), 0);
        drmModeAtomicAddProperty(req, id, prop_id(fd, id, DRM_MODE_OBJECT_CRTC, "MODE_ID"), 0);
    }
    int rc = drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
    if (rc) perror("atomic commit");
    printf("kms-off: commit rc %d\n", rc);
    return rc ? 2 : 0;
}
