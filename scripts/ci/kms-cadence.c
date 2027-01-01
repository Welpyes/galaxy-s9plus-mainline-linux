#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <libseat.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

/* Standalone KMS cadence diagnostic using two CPU-filled dumb buffers.
 * Adapted from the original Wavelight test to select each STAR2 KMS mode.
 */
struct saved_property { uint32_t object, property; uint64_t value; };
struct snapshot { struct saved_property *properties; size_t count; uint32_t *blobs; size_t blob_count; };
struct buffer { uint32_t handle, fb, pitch; uint64_t size; void *map; };
static volatile sig_atomic_t stopping;
static bool enabled, flip_done;
static uint64_t previous_event_ns, event_ns;
static uint32_t event_sequence;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + ts.tv_nsec;
}
static void stop(int signo) { (void)signo; stopping = 1; }
static void enable(struct libseat *seat, void *data) { (void)seat; (void)data; enabled = true; }
static void disable(struct libseat *seat, void *data) { (void)data; enabled = false; libseat_disable_seat(seat); }
static const struct libseat_seat_listener listener = { .enable_seat = enable, .disable_seat = disable };
static void page_flip(int fd, unsigned sequence, unsigned sec, unsigned usec, void *data) {
    (void)fd; (void)data;
    event_sequence = sequence;
    event_ns = (uint64_t)sec * UINT64_C(1000000000) + (uint64_t)usec * 1000;
    flip_done = true;
}
static uint32_t property_id(int fd, uint32_t object, uint32_t type, const char *name) {
    drmModeObjectProperties *properties = drmModeObjectGetProperties(fd, object, type);
    if (!properties) return 0;
    uint32_t found = 0;
    for (uint32_t i = 0; i < properties->count_props; i++) {
        drmModePropertyRes *property = drmModeGetProperty(fd, properties->props[i]);
        if (property && !strcmp(property->name, name)) found = property->prop_id;
        drmModeFreeProperty(property);
        if (found) break;
    }
    drmModeFreeObjectProperties(properties);
    return found;
}
static int add(int fd, drmModeAtomicReq *request, uint32_t object, uint32_t type, const char *name, uint64_t value) {
    uint32_t property = property_id(fd, object, type, name);
    if (!property) { fprintf(stderr, "Missing property %s on %u\n", name, object); return -1; }
    return drmModeAtomicAddProperty(request, object, property, value) < 0 ? -1 : 0;
}
static bool transient(const char *name) {
    return !strcmp(name, "DPMS") || !strcmp(name, "IN_FENCE_FD") || !strcmp(name, "OUT_FENCE_PTR")
        || !strcmp(name, "FB_DAMAGE_CLIPS") || !strcmp(name, "WRITEBACK_FB_ID") || !strcmp(name, "WRITEBACK_OUT_FENCE_PTR");
}
static int save_object(int fd, struct snapshot *saved, uint32_t object, uint32_t type) {
    drmModeObjectProperties *properties = drmModeObjectGetProperties(fd, object, type);
    if (!properties) return -1;
    int result = 0;
    for (uint32_t i = 0; i < properties->count_props; i++) {
        drmModePropertyRes *property = drmModeGetProperty(fd, properties->props[i]);
        if (!property) { result = -1; break; }
        if ((property->flags & DRM_MODE_PROP_IMMUTABLE) || transient(property->name)) { drmModeFreeProperty(property); continue; }
        uint64_t value = properties->prop_values[i];
        if ((property->flags & DRM_MODE_PROP_BLOB) && value) {
            drmModePropertyBlobRes *blob = drmModeGetPropertyBlob(fd, (uint32_t)value);
            uint32_t copy = 0;
            if (!blob || drmModeCreatePropertyBlob(fd, blob->data, blob->length, &copy)) {
                drmModeFreePropertyBlob(blob); drmModeFreeProperty(property); result = -1; break;
            }
            drmModeFreePropertyBlob(blob);
            uint32_t *blobs = realloc(saved->blobs, (saved->blob_count + 1) * sizeof(*blobs));
            if (!blobs) { drmModeDestroyPropertyBlob(fd, copy); drmModeFreeProperty(property); result = -1; break; }
            saved->blobs = blobs; saved->blobs[saved->blob_count++] = copy; value = copy;
        }
        struct saved_property *entries = realloc(saved->properties, (saved->count + 1) * sizeof(*entries));
        if (!entries) { drmModeFreeProperty(property); result = -1; break; }
        saved->properties = entries;
        saved->properties[saved->count++] = (struct saved_property){object, property->prop_id, value};
        drmModeFreeProperty(property);
    }
    drmModeFreeObjectProperties(properties);
    return result;
}
static int restore(int fd, struct snapshot *saved) {
    drmModeAtomicReq *request = drmModeAtomicAlloc();
    if (!request) return -1;
    int result = 0;
    for (size_t i = 0; i < saved->count; i++) {
        struct saved_property *property = &saved->properties[i];
        if (drmModeAtomicAddProperty(request, property->object, property->property, property->value) < 0) { result = -1; break; }
    }
    if (!result) result = drmModeAtomicCommit(fd, request, DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_ATOMIC_TEST_ONLY, NULL);
    if (!result) result = drmModeAtomicCommit(fd, request, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
    drmModeAtomicFree(request);
    return result;
}
static int allocate(int fd, uint32_t width, uint32_t height, struct buffer *buffer, unsigned color) {
    struct drm_mode_create_dumb create = {.width = width, .height = height, .bpp = 32};
    if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create)) return -1;
    buffer->handle = create.handle; buffer->pitch = create.pitch; buffer->size = create.size;
    uint32_t handles[4] = {buffer->handle}, pitches[4] = {buffer->pitch}, offsets[4] = {0};
    if (drmModeAddFB2(fd, width, height, DRM_FORMAT_XRGB8888, handles, pitches, offsets, &buffer->fb, 0)) return -1;
    struct drm_mode_map_dumb mapping = {.handle = buffer->handle};
    if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mapping)) return -1;
    buffer->map = mmap(NULL, buffer->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mapping.offset);
    if (buffer->map == MAP_FAILED) { buffer->map = NULL; return -1; }
    for (uint32_t y = 0; y < height; y++) {
        uint32_t *line = (uint32_t *)((char *)buffer->map + y * buffer->pitch);
        for (uint32_t x = 0; x < width; x++) line[x] = color ? 0x00102030 : 0x00203040;
    }
    return 0;
}
static void release_buffer(int fd, struct buffer *buffer) {
    if (buffer->map) munmap(buffer->map, buffer->size);
    if (buffer->fb) drmModeRmFB(fd, buffer->fb);
    if (buffer->handle) { struct drm_mode_destroy_dumb destroy = {.handle = buffer->handle}; drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy); }
}
int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/dev/dri/card2";
    char *end;
    unsigned long frames = 90, width = 720;
    if (argc > 4) goto usage;
    if (argc > 2) {
        errno = 0;
        frames = strtoul(argv[2], &end, 10);
        if (errno || !*argv[2] || *end || !frames || frames > 100000) goto usage;
    }
    if (argc > 3) {
        errno = 0;
        width = strtoul(argv[3], &end, 10);
        if (errno || !*argv[3] || *end) goto usage;
    }
    if (width != 720 && width != 1080 && width != 1440) goto usage;
    unsigned height = width == 720 ? 1480 : width == 1080 ? 2220 : 2960;
    int result = 1, fd = -1, device = -1;
    struct snapshot saved = {0}; struct buffer buffers[2] = {{0}};
    drmModeRes *resources = NULL; drmModePlaneRes *planes = NULL; drmModeConnector *connector = NULL;
    uint32_t crtc = 0, plane = 0, mode_blob = 0; unsigned crtc_index = 0;
    bool state_changed = false; drmModeModeInfo mode = {0};
    signal(SIGTERM, stop); signal(SIGINT, stop);
    struct libseat *seat = libseat_open_seat(&listener, NULL);
    if (!seat) { perror("libseat_open_seat"); return 1; }
    for (int tries = 0; !enabled && tries < 50; tries++) if (libseat_dispatch(seat, 100) < 0) goto cleanup;
    if (!enabled) { fprintf(stderr, "Seat not active\n"); goto cleanup; }
    device = libseat_open_device(seat, path, &fd);
    if (device < 0) { perror("libseat_open_device"); goto cleanup; }
    if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) || drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1)) { perror("atomic caps"); goto cleanup; }
    resources = drmModeGetResources(fd); planes = drmModeGetPlaneResources(fd);
    if (!resources || !planes) { perror("DRM resources"); goto cleanup; }
    for (int i = 0; i < resources->count_connectors; i++) {
        connector = drmModeGetConnector(fd, resources->connectors[i]);
        if (connector && connector->connection == DRM_MODE_CONNECTED && connector->count_modes) break;
        drmModeFreeConnector(connector); connector = NULL;
    }
    if (!connector) { fprintf(stderr, "No connected output\n"); goto cleanup; }
    for (int i = 0; i < connector->count_modes; i++)
        if (connector->modes[i].hdisplay == width && connector->modes[i].vdisplay == height)
            mode = connector->modes[i];
    if (!mode.hdisplay) { fprintf(stderr, "Requested %lux%u mode is unavailable\n", width, height); goto cleanup; }
    for (int e = 0; e < connector->count_encoders && !crtc; e++) {
        drmModeEncoder *encoder = drmModeGetEncoder(fd, connector->encoders[e]);
        if (!encoder) continue;
        for (int c = 0; c < resources->count_crtcs; c++) if (encoder->possible_crtcs & (1u << c)) { crtc = resources->crtcs[c]; crtc_index = (unsigned)c; break; }
        drmModeFreeEncoder(encoder);
    }
    for (uint32_t p = 0; p < planes->count_planes && !plane; p++) {
        drmModePlane *info = drmModeGetPlane(fd, planes->planes[p]);
        if (!info) continue;
        if (info->possible_crtcs & (1u << crtc_index)) {
            drmModeObjectProperties *properties = drmModeObjectGetProperties(fd, info->plane_id, DRM_MODE_OBJECT_PLANE);
            if (properties) for (uint32_t j = 0; j < properties->count_props; j++) {
                drmModePropertyRes *property = drmModeGetProperty(fd, properties->props[j]);
                if (property && !strcmp(property->name, "type") && properties->prop_values[j] == DRM_PLANE_TYPE_PRIMARY) plane = info->plane_id;
                drmModeFreeProperty(property);
            }
            drmModeFreeObjectProperties(properties);
        }
        drmModeFreePlane(info);
    }
    if (!crtc || !plane) { fprintf(stderr, "No CRTC/primary plane\n"); goto cleanup; }
    for (int i = 0; i < resources->count_connectors; i++) if (save_object(fd, &saved, resources->connectors[i], DRM_MODE_OBJECT_CONNECTOR)) goto cleanup;
    for (int i = 0; i < resources->count_crtcs; i++) if (save_object(fd, &saved, resources->crtcs[i], DRM_MODE_OBJECT_CRTC)) goto cleanup;
    for (uint32_t i = 0; i < planes->count_planes; i++) if (save_object(fd, &saved, planes->planes[i], DRM_MODE_OBJECT_PLANE)) goto cleanup;
    if (allocate(fd, mode.hdisplay, mode.vdisplay, &buffers[0], 0) || allocate(fd, mode.hdisplay, mode.vdisplay, &buffers[1], 1)) { perror("allocate dumb framebuffer"); goto cleanup; }
    if (drmModeCreatePropertyBlob(fd, &mode, sizeof(mode), &mode_blob)) goto cleanup;
    drmModeAtomicReq *initial = drmModeAtomicAlloc();
    if (!initial) goto cleanup;
    int failed = add(fd, initial, connector->connector_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", crtc)
        || add(fd, initial, crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", mode_blob) || add(fd, initial, crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", 1)
        || add(fd, initial, plane, DRM_MODE_OBJECT_PLANE, "CRTC_ID", crtc) || add(fd, initial, plane, DRM_MODE_OBJECT_PLANE, "FB_ID", buffers[0].fb)
        || add(fd, initial, plane, DRM_MODE_OBJECT_PLANE, "CRTC_X", 0) || add(fd, initial, plane, DRM_MODE_OBJECT_PLANE, "CRTC_Y", 0)
        || add(fd, initial, plane, DRM_MODE_OBJECT_PLANE, "CRTC_W", mode.hdisplay) || add(fd, initial, plane, DRM_MODE_OBJECT_PLANE, "CRTC_H", mode.vdisplay)
        || add(fd, initial, plane, DRM_MODE_OBJECT_PLANE, "SRC_X", 0) || add(fd, initial, plane, DRM_MODE_OBJECT_PLANE, "SRC_Y", 0)
        || add(fd, initial, plane, DRM_MODE_OBJECT_PLANE, "SRC_W", (uint64_t)mode.hdisplay << 16) || add(fd, initial, plane, DRM_MODE_OBJECT_PLANE, "SRC_H", (uint64_t)mode.vdisplay << 16);
    if (!failed) failed = drmModeAtomicCommit(fd, initial, DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_ATOMIC_TEST_ONLY, NULL);
    if (!failed) { state_changed = true; failed = drmModeAtomicCommit(fd, initial, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL); }
    drmModeAtomicFree(initial);
    if (failed) { perror("initial modeset"); goto cleanup; }
    printf("KMS_READY card=%s connector=%u crtc=%u plane=%u mode=%ux%u frames=%lu\n", path, connector->connector_id, crtc, plane, mode.hdisplay, mode.vdisplay, frames);
    drmEventContext events = {.version = 2, .page_flip_handler = page_flip};
    uint64_t start_sequence = 0, start_timestamp = 0, end_sequence = 0, end_timestamp = 0;
    if (drmCrtcGetSequence(fd, crtc, &start_sequence, &start_timestamp)) perror("initial CRTC sequence");
    uint64_t start = now_ns(); unsigned completed = 0;
    for (unsigned i = 0; i < frames && !stopping && enabled; i++) {
        drmModeAtomicReq *request = drmModeAtomicAlloc();
        if (!request || add(fd, request, plane, DRM_MODE_OBJECT_PLANE, "FB_ID", buffers[(i + 1) % 2].fb)) { drmModeAtomicFree(request); goto cleanup; }
        flip_done = false;
        uint64_t before = now_ns();
        int queued = drmModeAtomicCommit(fd, request, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, NULL);
        uint64_t queue_ns = now_ns() - before;
        drmModeAtomicFree(request);
        if (queued) { perror("atomic page flip"); goto cleanup; }
        while (!flip_done && !stopping && enabled) {
            struct pollfd pollfd = {.fd = fd, .events = POLLIN};
            int ready = poll(&pollfd, 1, 2000);
            if (ready < 0 && errno == EINTR) continue;
            if (ready <= 0 || !(pollfd.revents & POLLIN) || drmHandleEvent(fd, &events)) { fprintf(stderr, "Page-flip event failed or timed out\n"); goto cleanup; }
            libseat_dispatch(seat, 0);
        }
        if (flip_done) {
            printf("FLIP index=%u sequence=%u interval_ns=%" PRIu64 " queue_ns=%" PRIu64 " event_age_ns=%" PRIu64 "\n", i, event_sequence, previous_event_ns ? event_ns - previous_event_ns : 0, queue_ns, now_ns() - event_ns);
            previous_event_ns = event_ns; completed++;
        }
    }
    uint64_t elapsed = now_ns() - start;
    if (drmCrtcGetSequence(fd, crtc, &end_sequence, &end_timestamp)) perror("final CRTC sequence");
    printf("KMS_RESULT completed=%u elapsed_ns=%" PRIu64 " flips_hz=%.3f vblank_delta=%" PRIu64 " vblank_elapsed_ns=%" PRIu64 "\n", completed, elapsed, elapsed ? completed * 1e9 / elapsed : 0, end_sequence - start_sequence, end_timestamp - start_timestamp);
    result = 0;
cleanup:
    if (state_changed) {
        if (restore(fd, &saved)) { perror("restore saved DRM state"); result = 1; }
        else puts("KMS_RESTORED saved atomic state");
    }
    if (fd >= 0) {
        release_buffer(fd, &buffers[1]); release_buffer(fd, &buffers[0]);
        if (mode_blob) drmModeDestroyPropertyBlob(fd, mode_blob);
        for (size_t i = 0; i < saved.blob_count; i++) drmModeDestroyPropertyBlob(fd, saved.blobs[i]);
    }
    free(saved.blobs); free(saved.properties); drmModeFreeConnector(connector); drmModeFreePlaneResources(planes); drmModeFreeResources(resources);
    if (device >= 0) libseat_close_device(seat, device);
    libseat_close_seat(seat);
    return result;
usage:
    fprintf(stderr, "Usage %s [DRM device [frames 1..100000 [width 720|1080|1440]]]\n", argv[0]);
    return 2;
}
