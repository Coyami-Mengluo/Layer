// Layer adapter for the guest's legacy gralloc 0 module. Preserve the guest's
// allocator and mapper ABI, but keep client targets in regular shared memory.
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

typedef struct Allocator Allocator;
typedef struct Module Module;
typedef int (*Allocate)(Allocator*, int, int, int, int, const void**, int*);

typedef struct {
    int (*open)(const Module*, const char*, Allocator**);
} Methods;

struct Module {
    uint32_t tag;
    uint16_t api, hal;
    const char *id, *name, *author;
    const Methods* methods;
    void* dso;
    uint64_t reserved[25];
    // Public gralloc_module_t callbacks, including its reserved slots.
    void (*mapper[12])(void);
};

struct Allocator {
    uint32_t tag, version;
    const Module* module;
    uint64_t reserved[12];
    int (*close)(Allocator*);
    Allocate allocate;
};

static const Module* backend;
static _Atomic(Allocate) allocate;

static int shared(Allocator* a, int w, int h, int format, int usage, const void** handle, int* stride) {
    // GRALLOC_USAGE_HW_FB instructs gralloc.default to open /dev/fb0.
    // The only framebuffer here belongs to the composer on /dev/dri/card0.
    return atomic_load(&allocate)(a, w, h, format, usage & ~0x1000, handle, stride);
}

static int open_allocator(const Module* module, const char* name, Allocator** out) {
    if (!backend || !name || strcmp(name, "gpu0"))
        return -ENODEV;
    int result = backend->methods->open(backend, name, out);
    if (result)
        return result;
    atomic_store(&allocate, (*out)->allocate);
    (*out)->allocate = shared;
    return 0;
}

static const Methods methods = {open_allocator};
__attribute__((visibility("default"))) Module HMI = {.id = "gralloc", .methods = &methods};

__attribute__((constructor)) static void load(void) {
    void* library = dlopen("/vendor/lib64/hw/gralloc.default.so", RTLD_NOW | RTLD_LOCAL);
    const Module* m = library ? dlsym(library, "HMI") : NULL;
    if (!m || m == &HMI || !m->id || strcmp(m->id, "gralloc") || !m->methods || !m->methods->open) {
        __android_log_print(ANDROID_LOG_ERROR, "LayerAlloc", "Guest gralloc unavailable: %s", dlerror());
        return;
    }
    backend = m;
    HMI = *m;
    HMI.methods = &methods;
    __android_log_print(ANDROID_LOG_INFO, "LayerAlloc", "Using shared client buffers");
}
