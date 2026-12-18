// Layer single-display Android HWC2 module for the ARM64 software-rendered guest.
// SurfaceFlinger composes into gralloc.default ashmem. Only DRM-owned buffers
// are scanned out. The guest kernel performs the virtio-gpu transfer and flush.
#define _GNU_SOURCE
#include <android/log.h>
#include <drm/drm.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "LayerHwc", __VA_ARGS__)
typedef uint32_t U32;
typedef uint64_t Id;
typedef void (*Fn)(void);
typedef void (*Vsync)(void*, Id, int64_t);
typedef struct Display Display;
typedef struct Module Module;

typedef struct {
    int (*open)(const Module*, const char*, Display**);
} Methods;

// Stable LP64 hardware.h ABI. The NDK does not ship private HAL headers.
struct Module {
    U32 tag;
    uint16_t api, hal;
    const char *id, *name, *author;
    const Methods* methods;
    void* dso;
    Id reserved[25];
};

typedef struct {
    size_t count;
    const void* rects;
} Region;

typedef struct {
    uint8_t r, g, b, a;
} Color;

typedef struct {
    int32_t coords[4];
} Rect;

typedef struct {
    float coords[4];
} Crop;

enum {
    BAD_CONFIG = 1,
    BAD_DISPLAY,
    BAD_LAYER,
    BAD_PARAMETER,
    CHANGES,
    NO_RESOURCES,
    NOT_VALIDATED,
    UNSUPPORTED
};

enum { CLIENT = 1, LIMIT = 512, PERIOD = 16666666 };

typedef struct {
    U32 fb, pitch;
    size_t size;
    void* map;
} Frame;

typedef struct {
    void* pixels;
    _Bool full, uncropped, opaque, transformed;
} Plane;

struct Display {
    U32 tag, version;
    const Module* module;
    Id reserved[12];
    int (*close)(Display*);
    void (*capabilities)(Display*, U32*, int*);
    Fn (*function)(Display*, int);
    int fd;
    U32 connector;
    struct drm_mode_crtc crtc;
    Frame buffers[2];
    unsigned next, frames;
    uint8_t types[LIMIT];
    Plane planes[LIMIT];
    U32 direct;
    void* target;
    size_t length;
    pthread_t timer;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    Fn callback;
    void* token;
    int enabled, quit, modern;
};

static int allocate(Display* d, Frame* f) {
    struct drm_mode_create_dumb b = {
            .width = d->crtc.mode.hdisplay, .height = d->crtc.mode.vdisplay, .bpp = 32};
    if (ioctl(d->fd, DRM_IOCTL_MODE_CREATE_DUMB, &b))
        return -1;
    struct drm_mode_fb_cmd fb = {.width = b.width,
                                 .height = b.height,
                                 .pitch = b.pitch,
                                 .bpp = 32,
                                 .depth = 24,
                                 .handle = b.handle};
    if (ioctl(d->fd, DRM_IOCTL_MODE_ADDFB, &fb))
        return -1;
    struct drm_mode_map_dumb map = {.handle = b.handle};
    if (ioctl(d->fd, DRM_IOCTL_MODE_MAP_DUMB, &map))
        return -1;
    f->fb = fb.fb_id;
    f->pitch = b.pitch;
    f->size = b.size;
    f->map = mmap(NULL, b.size, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd, map.offset);
    return f->map == MAP_FAILED ? -1 : 0;
}

static int connect_panel(Display* d) {
    d->fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (d->fd < 0)
        return -1;
    U32 connectors[8], crtcs[8];
    struct drm_mode_card_res res = {.count_connectors = 8,
                                    .connector_id_ptr = (uintptr_t)connectors,
                                    .count_crtcs = 8,
                                    .crtc_id_ptr = (uintptr_t)crtcs};
    if (ioctl(d->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) || !res.count_connectors || !res.count_crtcs ||
        res.count_connectors > 8 || res.count_crtcs > 8)
        return -1;
    struct drm_mode_get_connector c = {.connector_id = connectors[0]};
    if (ioctl(d->fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) || !c.count_modes || c.count_modes > 64)
        return -1;
    struct drm_mode_modeinfo modes[64];
    c.modes_ptr = (uintptr_t)modes;
    c.count_encoders = 0;
    c.count_props = 0;
    if (ioctl(d->fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) || !c.count_modes || c.count_modes > 64)
        return -1;
    d->connector = connectors[0];
    d->crtc = (struct drm_mode_crtc){.set_connectors_ptr = (uintptr_t)&d->connector,
                                     .count_connectors = 1,
                                     .crtc_id = crtcs[0],
                                     .mode_valid = 1,
                                     .mode = modes[0]};
    for (U32 i = 0; i < c.count_modes; i++)
        if (modes[i].type & DRM_MODE_TYPE_PREFERRED) {
            d->crtc.mode = modes[i];
            break;
        }
    if (allocate(d, &d->buffers[0]) || allocate(d, &d->buffers[1]))
        return -1;
    // Leave the boot console visible until Android actually presents a frame.
    return 0;
}

static void release(Display* d) {
    if (d->target)
        munmap(d->target, d->length);
    for (U32 i = 1; i < LIMIT; i++)
        if (d->planes[i].pixels)
            munmap(d->planes[i].pixels, d->length);
    for (int i = 0; i < 2; i++)
        if (d->buffers[i].map && d->buffers[i].map != MAP_FAILED)
            munmap(d->buffers[i].map, d->buffers[i].size);
    if (d->fd >= 0)
        close(d->fd);
    free(d);
}

static int import_buffer(Display* d, const int* handle, int fence, void** slot, _Bool exact) {
    if (!handle || handle[0] != 12 || handle[1] < 1 || handle[3] < 0)
        return BAD_PARAMETER;
    int fd = handle[3];
    size_t length = (size_t)d->crtc.mode.hdisplay * d->crtc.mode.vdisplay * 4;
    struct stat st;
    if (fstat(fd, &st))
        return BAD_PARAMETER;
    // ashmem reports zero st_size on kernels using the character device.
    int64_t size = st.st_size;
    if (!size)
        size = ioctl(fd, _IO(0x77, 4)); // ASHMEM_GET_SIZE
    if (size < (int64_t)length || (exact && size != (int64_t)((length + 4095) & ~4095ul)))
        return BAD_PARAMETER;
    void* map = mmap(NULL, length, PROT_READ, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        LOG("target map failed %d", errno);
        return NO_RESOURCES;
    }
    if (fence >= 0) {
        struct pollfd p = {fence, POLLIN, 0};
        int result;
        do
            result = poll(&p, 1, 3000);
        while (result < 0 && errno == EINTR);
        if (result <= 0 || !(p.revents & POLLIN)) {
            munmap(map, length);
            return NO_RESOURCES;
        }
        close(fence);
    }
    if (*slot)
        munmap(*slot, d->length);
    *slot = map;
    d->length = length;
    return 0;
}

static int set_target(Display* d, Id id, const int* handle, int fence, int space, Region damage) {
    if (id)
        return BAD_DISPLAY;
    return import_buffer(d, handle, fence, &d->target, 0);
}

static int present(Display* d, Id id, int* fence) {
    if (id)
        return BAD_DISPLAY;
    *fence = -1;
    const U32* src = d->direct ? d->planes[d->direct].pixels : d->target;
    if (!src)
        return 0;
    Frame* f = &d->buffers[d->next];
    for (U32 y = 0; y < d->crtc.mode.vdisplay; y++) {
        U32* dst = (U32*)((uint8_t*)f->map + y * f->pitch);
        for (U32 x = 0; x < d->crtc.mode.hdisplay; x++) {
            U32 p = *src++;
            dst[x] = (p & 0xff00ff00u) | ((p & 255) << 16) | ((p >> 16) & 255);
        }
    }
    d->crtc.fb_id = f->fb;
    if (ioctl(d->fd, DRM_IOCTL_MODE_SETCRTC, &d->crtc)) {
        LOG("present failed %d", errno);
        return NO_RESOURCES;
    }
    d->next ^= 1;
    if (++d->frames <= 3)
        LOG("presented %u, direct layer %u", d->frames, d->direct);
    return 0;
}

static void* vsync_thread(void* arg) {
    Display* d = arg;
    pthread_mutex_lock(&d->lock);
    while (!d->quit) {
        if (!d->enabled || !d->callback) {
            pthread_cond_wait(&d->wake, &d->lock);
            continue;
        }
        pthread_mutex_unlock(&d->lock);
        nanosleep(&(struct timespec){0, PERIOD}, NULL);
        pthread_mutex_lock(&d->lock);
        if (d->enabled && d->callback && !d->quit) {
            struct timespec t;
            clock_gettime(CLOCK_MONOTONIC, &t);
            Fn cb = d->callback;
            void* token = d->token;
            int modern = d->modern;
            pthread_mutex_unlock(&d->lock);
            int64_t stamp = (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
            if (modern)
                ((void (*)(void*, Id, int64_t, U32))cb)(token, 0, stamp, PERIOD);
            else
                ((Vsync)cb)(token, 0, stamp);
            pthread_mutex_lock(&d->lock);
        }
    }
    pthread_mutex_unlock(&d->lock);
    return NULL;
}

static int callback(Display* d, int type, void* data, Fn fn) {
    if (type == 1 && fn)
        ((void (*)(void*, Id, int))fn)(data, 0, 1);
    if (type == 3 || type == 4) {
        pthread_mutex_lock(&d->lock);
        d->callback = fn;
        d->token = data;
        d->modern = type == 4;
        pthread_cond_signal(&d->wake);
        pthread_mutex_unlock(&d->lock);
    }
    return type < 1 || type > 6 ? BAD_PARAMETER : 0;
}

static int vsync(Display* d, Id id, int value) {
    if (id)
        return BAD_DISPLAY;
    pthread_mutex_lock(&d->lock);
    d->enabled = value == 1;
    pthread_cond_signal(&d->wake);
    pthread_mutex_unlock(&d->lock);
    return 0;
}

static int dispose(Display* d) {
    pthread_mutex_lock(&d->lock);
    d->quit = 1;
    pthread_cond_signal(&d->wake);
    pthread_mutex_unlock(&d->lock);
    pthread_join(d->timer, NULL);
    pthread_cond_destroy(&d->wake);
    pthread_mutex_destroy(&d->lock);
    release(d);
    return 0;
}

static void caps(Display* d, U32* n, int* out) {
    *n = 0;
}

static void dump(Display* d, U32* n, char* dst) {
    *n = 0;
}

static U32 max_virtual(Display* d) {
    return 0;
}

static int create_virtual(Display* d, U32 w, U32 h, int* fmt, Id* out) {
    return UNSUPPORTED;
}

static int destroy_virtual(Display* d, Id id) {
    return BAD_DISPLAY;
}

static int active(Display* d, Id id, U32* out) {
    *out = 0;
    return id ? BAD_DISPLAY : 0;
}

static int attribute(Display* d, Id id, U32 config, int attr, int* out) {
    if (id)
        return BAD_DISPLAY;
    if (config)
        return BAD_CONFIG;
    switch (attr) {
        case 1:
            *out = d->crtc.mode.hdisplay;
            break;
        case 2:
            *out = d->crtc.mode.vdisplay;
            break;
        case 3:
            *out = PERIOD;
            break;
        case 4:
        case 5:
            *out = 320000;
            break;
        case 6:
        case 7:
            *out = 0;
            break;
        default:
            return BAD_PARAMETER;
    }
    return 0;
}

static int supported(Display* d, Id id, U32 w, U32 h, int fmt, int space) {
    return !id && w == d->crtc.mode.hdisplay && h == d->crtc.mode.vdisplay && (fmt == 1 || fmt == 2)
                   ? 0
                   : UNSUPPORTED;
}

static int modes(Display* d, Id id, U32* n, int* list) {
    if (list && *n)
        *list = 0;
    *n = 1;
    return id ? BAD_DISPLAY : 0;
}

static int configs(Display* d, Id id, U32* n, U32* list) {
    if (list && *n)
        *list = 0;
    *n = 1;
    return id ? BAD_DISPLAY : 0;
}

static int name(Display* d, Id id, U32* n, char* out) {
    if (!out)
        *n = 5;
    else {
        if (*n > 5)
            *n = 5;
        memcpy(out, "Layer", *n);
    }
    return id ? BAD_DISPLAY : 0;
}

static int requests(Display* d, Id id, int* req, U32* n, Id* l, int* r) {
    *n = 0;
    *req = 0;
    return id ? BAD_DISPLAY : 0;
}

static int physical(Display* d, Id id, int* out) {
    *out = 1;
    return id ? BAD_DISPLAY : 0;
}

static int doze(Display* d, Id id, int* out) {
    *out = 0;
    return id ? BAD_DISPLAY : 0;
}

static int hdr(Display* d, Id id, U32* n, int* types, float* mx, float* av, float* mn) {
    *n = 0;
    *mx = *av = *mn = 0;
    return id ? BAD_DISPLAY : 0;
}

static int fences(Display* d, Id id, U32* n, Id* l, int* f) {
    *n = 0;
    return id ? BAD_DISPLAY : 0;
}

static int set_config(Display* d, Id id, U32 config) {
    return id ? BAD_DISPLAY : config ? BAD_CONFIG : 0;
}

static int set_mode(Display* d, Id id, int mode) {
    return id ? BAD_DISPLAY : mode ? UNSUPPORTED : 0;
}

static int transform(Display* d, Id id, const float* matrix, int hint) {
    return hint ? UNSUPPORTED : 0;
}

static int power(Display* d, Id id, int mode) {
    return id ? BAD_DISPLAY : mode == 0 || mode == 2 ? 0 : UNSUPPORTED;
}

static int output(Display* d, Id id, const int* buf, int fence) {
    return UNSUPPORTED;
}

static int create(Display* d, Id id, Id* out) {
    if (id)
        return BAD_DISPLAY;
    for (U32 i = 1; i < LIMIT; i++)
        if (!d->types[i]) {
            *out = i;
            d->types[i] = CLIENT;
            return 0;
        }
    return NO_RESOURCES;
}

static int layer(Display* d, Id id, Id l) {
    return id ? BAD_DISPLAY : l < LIMIT && d->types[l] ? 0 : BAD_LAYER;
}

static int destroy(Display* d, Id id, Id l) {
    int e = layer(d, id, l);
    if (!e) {
        if (d->planes[l].pixels)
            munmap(d->planes[l].pixels, d->length);
        d->planes[l] = (Plane){0};
        if (d->direct == l)
            d->direct = 0;
        d->types[l] = 0;
    }
    return e;
}

static int composition(Display* d, Id id, Id l, int type) {
    int e = layer(d, id, l);
    if (e)
        return e;
    if (type < 1 || type > 5)
        return UNSUPPORTED;
    d->types[l] = type;
    return 0;
}

static int changed(Display* d, Id id, U32* n, Id* ls, int* ts) {
    if (id)
        return BAD_DISPLAY;
    U32 count = 0;
    for (U32 i = 1; i < LIMIT; i++)
        if (d->types[i] > CLIENT && i != d->direct) {
            if (ls && ts) {
                if (count >= *n)
                    break;
                ls[count] = i;
                ts[count] = CLIENT;
            }
            count++;
        }
    *n = count;
    return 0;
}

static int validate(Display* d, Id id, U32* n, U32* r) {
    *r = 0;
    // Only the single uncropped, untransformed full-screen layer can bypass
    // RenderEngine. Everything else is composed by SurfaceFlinger.
    d->direct = 0;
    for (U32 i = 1; i < LIMIT; i++)
        if (d->types[i]) {
            Plane* p = &d->planes[i];
            if (d->direct || d->types[i] != 2 || !p->pixels || !p->full || !p->uncropped || !p->opaque ||
                p->transformed) {
                d->direct = 0;
                break;
            }
            d->direct = i;
        }
    int e = changed(d, id, n, NULL, NULL);
    return e ? e : *n ? CHANGES : 0;
}

static int accept(Display* d, Id id) {
    if (id)
        return BAD_DISPLAY;
    for (U32 i = 1; i < LIMIT; i++)
        if (d->types[i] && i != d->direct)
            d->types[i] = CLIENT;
    return 0;
}

static int buffer(Display* d, Id id, Id l, const int* buf, int fence) {
    int e = layer(d, id, l);
    if (e)
        return e;
    Plane* p = &d->planes[l];
    if (import_buffer(d, buf, fence, &p->pixels, 1)) {
        if (p->pixels)
            munmap(p->pixels, d->length);
        p->pixels = NULL;
        if (fence >= 0)
            close(fence);
    }
    return 0;
}

static int cursor(Display* d, Id id, Id l, int x, int y) {
    return UNSUPPORTED;
}

static int integer(Display* d, Id id, Id l, int v) {
    return layer(d, id, l);
}

static int color(Display* d, Id id, Id l, Color v) {
    return layer(d, id, l);
}

static int word(Display* d, Id id, Id l, U32 v) {
    return layer(d, id, l);
}

static int orientation(Display* d, Id id, Id l, int v) {
    int e = layer(d, id, l);
    if (!e)
        d->planes[l].transformed = v != 0;
    return e;
}

static int frame(Display* d, Id id, Id l, Rect v) {
    int e = layer(d, id, l);
    if (!e)
        d->planes[l].full = !v.coords[0] && !v.coords[1] && v.coords[2] == d->crtc.mode.hdisplay &&
                            v.coords[3] == d->crtc.mode.vdisplay;
    return e;
}

static int alpha(Display* d, Id id, Id l, float v) {
    int e = layer(d, id, l);
    if (!e)
        d->planes[l].opaque = v == 1.f;
    return e;
}

static int crop(Display* d, Id id, Id l, Crop v) {
    int e = layer(d, id, l);
    if (!e)
        d->planes[l].uncropped = v.coords[0] == 0 && v.coords[1] == 0 &&
                                 v.coords[2] == d->crtc.mode.hdisplay &&
                                 v.coords[3] == d->crtc.mode.vdisplay;
    return e;
}

static int region(Display* d, Id id, Id l, Region v) {
    return layer(d, id, l);
}

static int display_caps(Display* d, Id id, U32* n, int* out) {
    *n = 0;
    return id ? BAD_DISPLAY : 0;
}

static int intents(Display* d, Id id, int mode, U32* n, int* out) {
    return mode ? UNSUPPORTED : modes(d, id, n, out);
}

static int intent(Display* d, Id id, int mode, int value) {
    return value ? UNSUPPORTED : set_mode(d, id, mode);
}

static int matrix(Display* d, int space, float* out) {
    for (int i = 0; i < 16; i++)
        out[i] = i % 5 == 0;
    return 0;
}

static int identify(Display* d, Id id, uint8_t* port, U32* n, uint8_t* data) {
    return UNSUPPORTED;
}

static int brightness(Display* d, Id id, _Bool* out) {
    *out = 0;
    return id ? BAD_DISPLAY : 0;
}

static int set_brightness(Display* d, Id id, float value) {
    return id ? BAD_DISPLAY : UNSUPPORTED;
}

static Fn function(Display* d, int which) {
    // Indices are hwc2_function_descriptor_t values from hwcomposer2.h.
    static const Fn functions[] = {NULL,
                                   (Fn)accept,
                                   (Fn)create,
                                   (Fn)create_virtual,
                                   (Fn)destroy,
                                   (Fn)destroy_virtual,
                                   (Fn)dump,
                                   (Fn)active,
                                   (Fn)changed,
                                   (Fn)supported,
                                   (Fn)modes,
                                   (Fn)attribute,
                                   (Fn)configs,
                                   (Fn)name,
                                   (Fn)requests,
                                   (Fn)physical,
                                   (Fn)doze,
                                   (Fn)hdr,
                                   (Fn)max_virtual,
                                   (Fn)fences,
                                   (Fn)present,
                                   (Fn)callback,
                                   (Fn)set_config,
                                   (Fn)set_target,
                                   (Fn)set_mode,
                                   (Fn)transform,
                                   (Fn)cursor,
                                   (Fn)integer,
                                   (Fn)buffer,
                                   (Fn)color,
                                   (Fn)composition,
                                   (Fn)integer,
                                   (Fn)frame,
                                   (Fn)alpha,
                                   NULL,
                                   (Fn)crop,
                                   (Fn)region,
                                   (Fn)orientation,
                                   (Fn)region,
                                   (Fn)word,
                                   (Fn)output,
                                   (Fn)power,
                                   (Fn)vsync,
                                   (Fn)validate,
                                   [46] = (Fn)display_caps,
                                   [50] = (Fn)intents,
                                   [51] = (Fn)intent,
                                   [52] = (Fn)matrix,
                                   [53] = (Fn)identify,
                                   [54] = (Fn)display_caps,
                                   [60] = (Fn)brightness,
                                   [61] = (Fn)set_brightness};
    return (unsigned)which < sizeof(functions) / sizeof(*functions) ? functions[which] : NULL;
}

static int init(const Module* module, const char* id, Display** out) {
    Display* d = calloc(1, sizeof(*d));
    if (!d)
        return -ENOMEM;
    d->module = module;
    d->tag = 0x48574454;
    d->version = 0x02000001;
    d->close = dispose;
    d->capabilities = caps;
    d->function = function;
    if (connect_panel(d)) {
        LOG("DRM setup failed %d", errno);
        release(d);
        return -ENODEV;
    }
    LOG("DRM panel %ux%u", d->crtc.mode.hdisplay, d->crtc.mode.vdisplay);
    pthread_mutex_init(&d->lock, NULL);
    pthread_cond_init(&d->wake, NULL);
    if (pthread_create(&d->timer, NULL, vsync_thread, d)) {
        release(d);
        return -ENOMEM;
    }
    *out = d;
    return 0;
}

static const Methods methods = {init};
__attribute__((visibility("default"))) Module HMI = {.tag = 0x48574d54,
                                                     .api = 1,
                                                     .hal = 0x100,
                                                     .id = "hwcomposer",
                                                     .name = "Layer VirtIO compositor",
                                                     .author = "Layer",
                                                     .methods = &methods};
