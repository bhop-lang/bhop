/* CUDA Driver ABI. Resolve the small synchronous interface at run time so
 * compiling and running CPU code does not require the NVIDIA SDK or driver. */
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <pthread.h>
#include <string.h>

#include "bhop_kernel_table.h"
extern const BhopKernelEntry *bhop_kernel_table(size_t *) __attribute__((weak));

typedef struct CUctx_st *Context;
typedef struct CUmod_st *Module;
typedef struct CUfunc_st *Function;
typedef struct CUstream_st *Stream;
typedef struct CUgraph_st *Graph;
typedef struct CUgraphNode_st *GraphNode;
typedef struct CUgraphExec_st *GraphExec;
typedef unsigned long long DevicePtr;

typedef struct {
    Function func;
    unsigned int gridDimX, gridDimY, gridDimZ;
    unsigned int blockDimX, blockDimY, blockDimZ;
    unsigned int sharedMemBytes;
    void **kernelParams;
    void **extra;
} KernelNodeParams;

typedef struct {
    void *lib;
    uint32_t sm;
    int device_id;
    int (*attribute)(int *, int, int);
    int (*function_attribute)(int *, int, Function);
    int (*init)(unsigned);
    int (*device_count)(int *);
    int (*device)(int *, int);
    int (*capability)(int *, int *, int);
    int (*create)(Context *, unsigned, int);
    int (*destroy)(Context);
    int (*push)(Context);
    int (*pop)(Context *);
    int (*release)(DevicePtr);
    int (*load)(Module *, const void *);
    int (*unload)(Module);
    int (*function)(Function *, Module, const char *);
    int (*alloc)(DevicePtr *, size_t);
    int (*zero)(DevicePtr, unsigned char, size_t);
    int (*upload)(DevicePtr, const void *, size_t);
    int (*download)(void *, DevicePtr, size_t);
    int (*upload_async)(DevicePtr, const void *, size_t, Stream);
    int (*download_async)(void *, DevicePtr, size_t, Stream);
    int (*copy_d2d)(DevicePtr, DevicePtr, size_t);
    int (*launch)(Function, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, Stream,
                  void **, void **);
    int (*sync)(void);
    /* Optional CUDA Stream & Graph APIs (CUDA 11.4+). */
    int (*stream_create)(Stream *, unsigned);
    int (*stream_destroy)(Stream);
    int (*stream_sync)(Stream);
    int (*memset_d32_async)(DevicePtr, unsigned int, size_t, Stream);
    int (*graph_create)(Graph *, unsigned);
    int (*graph_destroy)(Graph);
    int (*graph_add_kernel)(GraphNode *, Graph, const GraphNode *, size_t, const KernelNodeParams *);
    int (*graph_instantiate)(GraphExec *, Graph, unsigned long long);
    int (*graph_exec_destroy)(GraphExec);
    int (*graph_exec_set_params)(GraphExec, GraphNode, const KernelNodeParams *);
    int (*graph_launch)(GraphExec, Stream);
    int (*host_alloc)(void **, size_t);
    int (*host_free)(void *);
    int (*func_set_attr)(Function, int, int);
    int has_graphs;
} Driver;

static int open_driver(Driver *d, int ordinal, int *device)
{
    d->lib = dlopen("libcuda.so.1", RTLD_LOCAL | RTLD_NOW);
    if (!d->lib)
        return -1;
#define LOAD(field, name) \
    if (!(d->field = dlsym(d->lib, name))) \
    return -1
    LOAD(attribute, "cuDeviceGetAttribute");
    LOAD(function_attribute, "cuFuncGetAttribute");
    LOAD(init, "cuInit");
    LOAD(device_count, "cuDeviceGetCount");
    LOAD(device, "cuDeviceGet");
    LOAD(capability, "cuDeviceComputeCapability");
    LOAD(create, "cuCtxCreate_v2");
    LOAD(destroy, "cuCtxDestroy_v2");
    LOAD(push, "cuCtxPushCurrent_v2");
    LOAD(pop, "cuCtxPopCurrent_v2");
    LOAD(release, "cuMemFree_v2");
    LOAD(load, "cuModuleLoadData");
    LOAD(unload, "cuModuleUnload");
    LOAD(function, "cuModuleGetFunction");
    LOAD(alloc, "cuMemAlloc_v2");
    LOAD(zero, "cuMemsetD8_v2");
    LOAD(upload, "cuMemcpyHtoD_v2");
    LOAD(download, "cuMemcpyDtoH_v2");
    d->upload_async = dlsym(d->lib, "cuMemcpyHtoDAsync_v2");
    d->download_async = dlsym(d->lib, "cuMemcpyDtoHAsync_v2");
    LOAD(copy_d2d, "cuMemcpyDtoD_v2");
    LOAD(launch, "cuLaunchKernel");
    LOAD(sync, "cuCtxSynchronize");
#undef LOAD
    d->stream_create = dlsym(d->lib, "cuStreamCreate");
    d->stream_destroy = dlsym(d->lib, "cuStreamDestroy_v2");
    d->stream_sync = dlsym(d->lib, "cuStreamSynchronize");
    d->memset_d32_async = dlsym(d->lib, "cuMemsetD32Async");
    d->graph_create = dlsym(d->lib, "cuGraphCreate");
    d->graph_destroy = dlsym(d->lib, "cuGraphDestroy");
    d->graph_add_kernel = dlsym(d->lib, "cuGraphAddKernelNode");
    d->graph_instantiate = dlsym(d->lib, "cuGraphInstantiateWithFlags");
    d->graph_exec_destroy = dlsym(d->lib, "cuGraphExecDestroy");
    d->graph_exec_set_params = dlsym(d->lib, "cuGraphExecKernelNodeSetParams");
    d->graph_launch = dlsym(d->lib, "cuGraphLaunch");
    d->host_alloc = dlsym(d->lib, "cuMemAllocHost_v2");
    d->host_free = dlsym(d->lib, "cuMemFreeHost");
    d->func_set_attr = dlsym(d->lib, "cuFuncSetAttribute");
    d->has_graphs = d->stream_create && d->stream_destroy && d->stream_sync &&
                    d->graph_create && d->graph_destroy && d->graph_add_kernel &&
                    d->graph_instantiate && d->graph_exec_destroy &&
                    d->graph_exec_set_params && d->graph_launch;
    int major, minor;
    if (d->init(0) || d->device(device, ordinal) || d->capability(&major, &minor, *device))
        return -1;
    d->device_id = *device;
    d->sm = (uint32_t)(10 * major + minor);
    return major > 7 || (major == 7 && minor >= 5) ? 0 : -1;
}

int32_t bhop_ptx_available(void)
{
    Driver d = {0};
    int device;
    int rc = open_driver(&d, 0, &device);
    if (d.lib)
        dlclose(d.lib);
    return rc == 0;
}

uint32_t bhop_ptx_device_count(void)
{
    Driver d = {0};
    int device;
    int count = 0;
    if (open_driver(&d, 0, &device) == 0 && d.device_count(&count) == 0 && count > 0) {
        if (d.lib) dlclose(d.lib);
        return (uint32_t)count;
    }
    if (d.lib) dlclose(d.lib);
    return 0;
}

uint64_t bhop_ptx_device_memory(uint32_t ordinal)
{
    Driver d = {0};
    int device;
    if (open_driver(&d, (int)ordinal, &device) != 0) {
        if (d.lib) dlclose(d.lib);
        return 0;
    }
    int (*total_mem)(size_t *, int) = dlsym(d.lib, "cuDeviceTotalMem_v2");
    if (!total_mem) total_mem = dlsym(d.lib, "cuDeviceTotalMem");
    size_t bytes = 0;
    if (total_mem && total_mem(&bytes, device) == 0) {
        dlclose(d.lib);
        return (uint64_t)bytes;
    }
    dlclose(d.lib);
    return 0;
}

uint32_t bhop_ptx_device_sm_count(uint32_t ordinal)
{
    Driver d = {0};
    int device;
    if (open_driver(&d, (int)ordinal, &device) != 0) {
        if (d.lib) dlclose(d.lib);
        return 0;
    }
    int (*get_attr)(int *, int, int) = dlsym(d.lib, "cuDeviceGetAttribute");
    int sms = 0;
    /* CU_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT = 16 */
    if (get_attr && get_attr(&sms, 16, device) == 0 && sms > 0) {
        dlclose(d.lib);
        return (uint32_t)sms;
    }
    dlclose(d.lib);
    return 0;
}

static const BhopKernelEntry *lookup_for_sm(const uint8_t *name, size_t len, uint32_t device_sm)
{
    size_t n = 0;
    const BhopKernelEntry *entries = bhop_kernel_table ? bhop_kernel_table(&n) : NULL;
    const BhopKernelEntry *best_compat = NULL;
    for (size_t i = 0; i < n; i++) {
        const BhopKernelEntry *e = &entries[i];
        if (strcmp(e->target, "ptx") != 0 || strlen(e->name) != len || memcmp(e->name, name, len) != 0)
            continue;
        if (device_sm == 0)
            return e;
        if (e->target_flags & BHOP_KTARGET_FLAG_ARCH_EXACT) {
            if (e->target_version == device_sm)
                return e;
            continue;
        }
        if (e->target_version <= device_sm) {
            if (!best_compat || e->target_version > best_compat->target_version)
                best_compat = e;
        }
    }
    return best_compat;
}

static const BhopKernelEntry *lookup(const uint8_t *name, size_t len)
{
    return lookup_for_sm(name, len, 0);
}

int32_t bhop_ptx_has_kernel(const uint8_t *name, size_t len)
{
    return lookup(name, len) != NULL;
}

typedef struct Kernel {
    const BhopKernelEntry *entry;
    Function fn;
    uint32_t max_threads;
    uint32_t dyn_smem;
    struct Kernel *next;
} Kernel;

#define KCACHE_SIZE 256u

typedef struct {
    uint64_t hash;
    size_t name_len;
    const char *name;
    const BhopKernelEntry *entry;
    Function fn;
    uint32_t max_threads;
    uint32_t dyn_smem;
} KernelCacheSlot;

typedef struct {
    Function fn;
    uint32_t gx, gy, gz, bx, by, bz;
    uint32_t dyn_smem;
    size_t nbufs;
    size_t psize;
    size_t poff;
    uint32_t lx;
} GraphNodeMeta;

typedef struct {
    DevicePtr device;
    size_t capacity;
} Slot;

typedef struct OwnedRegion {
    struct OwnedRegion *next;
    Slot memory;
    size_t handle;
} OwnedRegion;

#define GRAPH_CACHE_SIZE 24
#define GRAPH_SEEN_SIZE 32

typedef struct {
    Graph graph;
    GraphExec exec;
    GraphNode *nodes;
    GraphNodeMeta *meta;
    DevicePtr *addrs;
    size_t *lens;
    uint8_t *params;
    size_t count;
    size_t bindings;
    size_t pbytes;
    DevicePtr status_dev;
    uint64_t sig;
    uint64_t lru;
} GraphEntry;

typedef struct {
    _Atomic size_t refs;
    OwnedRegion *owned;
    Slot *owned_arr;
    size_t owned_cap;
    size_t serial;
    Slot *resident;
    size_t resident_count;
    Driver d;
    Context ctx;
    Stream stream;
    pthread_mutex_t lock;
    Kernel *kernels;
    KernelCacheSlot kcache[KCACHE_SIZE];
    Slot *slots;
    size_t count;
    /* Multi-slot LRU CUDA Graph cache for interleaved decode/MTP/verify/rollback batches. */
    GraphEntry gcache[GRAPH_CACHE_SIZE];
    uint64_t graph_lru_clock;
    uint64_t graph_seen_sigs[GRAPH_SEEN_SIZE];
    unsigned graph_seen_idx;
    /* Reusable pinned host buffer for fast DMA uploads and downloads. */
    uint8_t *pinned;
    size_t pinned_cap;
} Session;

static uint8_t *ensure_pinned(Session *s, size_t need)
{
    if (!need || !s->d.host_alloc || !s->d.host_free) return NULL;
    if (s->pinned_cap >= need) return s->pinned;
    void *p = NULL;
    if (s->d.host_alloc(&p, need) != 0 || !p) return NULL;
    if (s->pinned) s->d.host_free(s->pinned);
    s->pinned = (uint8_t *)p;
    s->pinned_cap = need;
    return s->pinned;
}

static uint64_t fnv1a_name(const uint8_t *s, size_t n)
{
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)s[i];
        h *= 1099511628211ULL;
    }
    return h ? h : 1ULL;
}

static void graph_entry_reset(Session *s, GraphEntry *ge)
{
    if (ge->exec && s->d.graph_exec_destroy) {
        s->d.graph_exec_destroy(ge->exec);
        ge->exec = NULL;
    }
    if (ge->graph && s->d.graph_destroy) {
        s->d.graph_destroy(ge->graph);
        ge->graph = NULL;
    }
    free(ge->nodes); ge->nodes = NULL;
    free(ge->meta); ge->meta = NULL;
    free(ge->addrs); ge->addrs = NULL;
    free(ge->lens); ge->lens = NULL;
    free(ge->params); ge->params = NULL;
    ge->count = 0;
    ge->bindings = 0;
    ge->pbytes = 0;
    ge->status_dev = 0;
    ge->sig = 0;
    ge->lru = 0;
}

static void graph_reset(Session *s)
{
    for (size_t i = 0; i < GRAPH_CACHE_SIZE; i++)
        graph_entry_reset(s, &s->gcache[i]);
    memset(s->graph_seen_sigs, 0, sizeof s->graph_seen_sigs);
    s->graph_seen_idx = 0;
}

typedef struct {
    const void *input;
    void *output;
    size_t len;
    size_t region, offset;
    const Session *owner;
    size_t workspace;
} Transfer;

uint32_t bhop_ptx_compute_capability(const Session *s)
{
    return s ? s->d.sm : 0;
}

/* CUdevice_attribute numbers are stable CUDA driver ABI constants. */
int bhop_ptx_limits(Session *s, uint32_t limits[6])
{
    if (!s) return -3;
    const int attributes[] = {2, 3, 4, 1, 8, 10}; /* block x/y/z, threads, shared bytes, warp size */
    for (unsigned i = 0; i < 6; i++) {
        int value;
        int rc = s->d.attribute(&value, attributes[i], s->d.device_id);
        if (rc) return rc;
        limits[i] = (uint32_t)value;
    }
    return 0;
}

void bhop_ptx_close(Session *s)
{
    if (!s || atomic_fetch_sub(&s->refs, 1) != 1)
        return;
    if (s->ctx) {
        if (!s->d.push(s->ctx)) {
            graph_reset(s);
            if (s->stream && s->d.stream_destroy)
                s->d.stream_destroy(s->stream);
            Context popped;
            s->d.pop(&popped);
        }
        if (s->pinned && s->d.host_free) {
            s->d.host_free(s->pinned);
            s->pinned = NULL;
            s->pinned_cap = 0;
        }
        s->d.destroy(s->ctx);
    }
    if (s->d.lib)
        dlclose(s->d.lib);
    while (s->kernels) {
        Kernel *k = s->kernels;
        s->kernels = k->next;
        free(k);
    }
    pthread_mutex_destroy(&s->lock);
    free(s->owned_arr);
    free(s->resident);
    free(s->slots);
    free(s);
}

int32_t bhop_ptx_open_device(uint32_t ordinal, Session **out)
{
    Session *s = calloc(1, sizeof *s);
    if (!s)
        return 2;
    if (pthread_mutex_init(&s->lock, NULL)) {
        free(s);
        return 2;
    }
    int device;
    atomic_init(&s->refs, 1);
    int rc = open_driver(&s->d, (int)ordinal, &device);
    Context popped;
    if (!rc)
        rc = s->d.create(&s->ctx, 2u /* CU_CTX_SCHED_YIELD */, device);
    if (!rc && s->d.stream_create)
        (void)s->d.stream_create(&s->stream, 1u); /* CU_STREAM_NON_BLOCKING */
    if (!rc)
        rc = s->d.pop(&popped);
    if (rc)
        bhop_ptx_close(s);
    else
        *out = s;
    return rc;
}

int32_t bhop_ptx_open(Session **out)
{
    return bhop_ptx_open_device(0, out);
}

/* Session-owned allocations last until context teardown. Handles are one-based
 * indices; CUDA addresses never escape the driver. */
int32_t bhop_ptx_upload_static(Session *s, const void *data, size_t size, size_t *handle)
{
    if (!s || !size || !data)
        return -3;
    pthread_mutex_lock(&s->lock);
    int rc = s->d.push(s->ctx);
    if (!rc) {
        DevicePtr ptr = 0;
        rc = s->d.alloc(&ptr, size);
        /* Bound the driver's pageable-host staging during multi-GiB uploads. */
        const size_t chunk = 16 * 1024 * 1024;
        for (size_t off = 0; !rc && off < size;) {
            size_t bytes = size - off < chunk ? size - off : chunk;
            rc = s->d.upload(ptr + off, (const uint8_t *)data + off, bytes);
            off += bytes;
        }
        if (!rc) {
            Slot *slots = realloc(s->resident, (s->resident_count + 1) * sizeof *slots);
            if (!slots)
                rc = 2;
            else {
                s->resident = slots;
                slots[s->resident_count++] = (Slot){ptr, size};
                *handle = s->resident_count;
            }
        }
        if (rc && ptr)
            s->d.release(ptr);
        Context popped;
        int pop_rc = s->d.pop(&popped);
        if (!rc)
            rc = pop_rc;
    }
    pthread_mutex_unlock(&s->lock);
    return rc;
}

/* Mutable allocations retain the session and use unique handles. A binding
 * made before a buffer was dropped cannot alias a later allocation. */
int32_t bhop_ptx_zeros(Session *s, size_t size, size_t *handle)
{
    if (!s || !size)
        return -3;
    OwnedRegion *r = calloc(1, sizeof *r);
    if (!r)
        return 2;
    pthread_mutex_lock(&s->lock);
    int rc = s->serial >= SIZE_MAX / 2 ? -3 : s->d.push(s->ctx);
    if (!rc) {
        rc = s->d.alloc(&r->memory.device, size);
        if (!rc)
            rc = s->d.zero(r->memory.device, 0, size);
        if (rc && r->memory.device)
            s->d.release(r->memory.device);
        Context popped;
        int pop_rc = s->d.pop(&popped);
        if (!rc)
            rc = pop_rc;
    }
    if (!rc) {
        size_t idx = s->serial++;
        r->handle = SIZE_MAX - idx;
        r->memory.capacity = size;
        r->next = s->owned;
        s->owned = r;
        if (idx >= s->owned_cap) {
            size_t ncap = s->owned_cap ? s->owned_cap * 2 : 64;
            while (ncap <= idx) ncap *= 2;
            Slot *na = realloc(s->owned_arr, ncap * sizeof *na);
            if (na) {
                memset(na + s->owned_cap, 0, (ncap - s->owned_cap) * sizeof *na);
                s->owned_arr = na;
                s->owned_cap = ncap;
            }
        }
        if (idx < s->owned_cap)
            s->owned_arr[idx] = r->memory;
        *handle = r->handle;
        atomic_fetch_add(&s->refs, 1);
    }
    pthread_mutex_unlock(&s->lock);
    if (rc)
        free(r);
    return rc;
}

void bhop_ptx_drop_region(Session *s, size_t handle)
{
    pthread_mutex_lock(&s->lock);
    OwnedRegion **link = &s->owned;
    while (*link && (*link)->handle != handle)
        link = &(*link)->next;
    OwnedRegion *r = *link;
    if (r) {
        *link = r->next;
        size_t idx = SIZE_MAX - handle;
        if (idx < s->owned_cap)
            s->owned_arr[idx] = (Slot){0};
        if (!s->d.push(s->ctx)) {
            graph_reset(s);
            s->d.release(r->memory.device);
            Context popped;
            s->d.pop(&popped);
        }
    }
    pthread_mutex_unlock(&s->lock);
    if (r) {
        free(r);
        bhop_ptx_close(s);
    }
}

static const Slot *region_slot(Session *s, size_t handle)
{
    if (handle && handle <= s->resident_count)
        return &s->resident[handle - 1];
    size_t idx = SIZE_MAX - handle;
    if (idx < s->owned_cap && s->owned_arr[idx].device)
        return &s->owned_arr[idx];
    for (OwnedRegion *r = s->owned; r; r = r->next)
        if (r->handle == handle)
            return &r->memory;
    return NULL;
}

int32_t bhop_ptx_download_region(Session *s, size_t handle, size_t offset, void *dst, size_t len)
{
    if (!s) return -3;
    if (!len) return 0;
    if (!dst) return -3;
    pthread_mutex_lock(&s->lock);
    const Slot *slot = region_slot(s, handle);
    int rc = (!slot || offset > slot->capacity || len > slot->capacity - offset) ? -3 : s->d.push(s->ctx);
    if (!rc) {
        const size_t chunk = 16 * 1024 * 1024;
        for (size_t off = 0; !rc && off < len;) {
            size_t bytes = len - off < chunk ? len - off : chunk;
            rc = s->d.download((uint8_t *)dst + off, slot->device + offset + off, bytes);
            off += bytes;
        }
        Context popped;
        int pop_rc = s->d.pop(&popped);
        if (!rc) rc = pop_rc;
    }
    pthread_mutex_unlock(&s->lock);
    return rc;
}

int32_t bhop_ptx_upload_region(Session *s, size_t handle, size_t offset, const void *src, size_t len)
{
    if (!s) return -3;
    if (!len) return 0;
    if (!src) return -3;
    pthread_mutex_lock(&s->lock);
    const Slot *slot = region_slot(s, handle);
    int rc = (!slot || offset > slot->capacity || len > slot->capacity - offset) ? -3 : s->d.push(s->ctx);
    if (!rc) {
        const size_t chunk = 16 * 1024 * 1024;
        for (size_t off = 0; !rc && off < len;) {
            size_t bytes = len - off < chunk ? len - off : chunk;
            rc = s->d.upload(slot->device + offset + off, (const uint8_t *)src + off, bytes);
            off += bytes;
        }
        Context popped;
        int pop_rc = s->d.pop(&popped);
        if (!rc) rc = pop_rc;
    }
    pthread_mutex_unlock(&s->lock);
    return rc;
}

int32_t bhop_ptx_copy_region(Session *s, size_t dst_handle, size_t dst_off, size_t src_handle, size_t src_off, size_t len)
{
    if (!s) return -3;
    if (!len) return 0;
    pthread_mutex_lock(&s->lock);
    const Slot *dst = region_slot(s, dst_handle);
    const Slot *src = region_slot(s, src_handle);
    int rc = (!dst || !src || dst_off > dst->capacity || len > dst->capacity - dst_off ||
              src_off > src->capacity || len > src->capacity - src_off) ? -3 : s->d.push(s->ctx);
    if (!rc) {
        rc = s->d.copy_d2d(dst->device + dst_off, src->device + src_off, len);
        Context popped;
        int pop_rc = s->d.pop(&popped);
        if (!rc) rc = pop_rc;
    }
    pthread_mutex_unlock(&s->lock);
    return rc;
}

int32_t bhop_ptx_zero_region(Session *s, size_t handle, size_t offset, size_t len)
{
    if (!s) return -3;
    if (!len) return 0;
    pthread_mutex_lock(&s->lock);
    const Slot *slot = region_slot(s, handle);
    int rc = (!slot || offset > slot->capacity || len > slot->capacity - offset) ? -3 : s->d.push(s->ctx);
    if (!rc) {
        rc = s->d.zero(slot->device + offset, 0, len);
        Context popped;
        int pop_rc = s->d.pop(&popped);
        if (!rc) rc = pop_rc;
    }
    pthread_mutex_unlock(&s->lock);
    return rc;
}

static int kernel(Session *s, const BhopKernelEntry *e, Function *fn)
{
    for (Kernel *k = s->kernels; k; k = k->next)
        if (k->entry == e) {
            *fn = k->fn;
            return 0;
        }
    Kernel *k = calloc(1, sizeof *k);
    if (!k)
        return 2;
    Module mod;
    int rc = s->d.load(&mod, e->source);
    if (!rc) {
        size_t len = strlen(e->name);
        char *symbol = malloc(sizeof("bhop_") + len);
        if (!symbol) {
            rc = 2;
        } else {
            memcpy(symbol, "bhop_", 5);
            memcpy(symbol + 5, e->name, len + 1);
            rc = s->d.function(&k->fn, mod, symbol);
            free(symbol);
            if (rc == 500) /* CUDA_ERROR_NOT_FOUND: older embedded module */
                rc = s->d.function(&k->fn, mod, "bhop_entry");
        }
        if (rc)
            s->d.unload(mod);
    }
    if (rc) {
        free(k);
        return rc;
    }
    uint32_t dyn_smem = 0;
    if (e->source && strncmp(e->source, "// BHOP_DYN_SMEM: ", 18) == 0) {
        for (size_t i = 18; e->source[i] >= '0' && e->source[i] <= '9'; i++) {
            dyn_smem = dyn_smem * 10u + (uint32_t)(e->source[i] - '0');
        }
    }
    if (dyn_smem > 49152u && s->d.func_set_attr) {
        /* CU_FUNC_ATTRIBUTE_MAX_DYNAMIC_SHARED_MEMORY_SIZE = 8 */
        int arc = s->d.func_set_attr(k->fn, 8, (int)dyn_smem);
        if (arc) { free(k); return arc; }
    }
    k->dyn_smem = dyn_smem;
    k->entry = e;
    k->next = s->kernels;
    s->kernels = k;
    *fn = k->fn;
    return 0;
}

static uint32_t kernel_dyn_smem(const Session *s, const BhopKernelEntry *e)
{
    for (const Kernel *k = s->kernels; k; k = k->next) {
        if (k->entry == e) return k->dyn_smem;
    }
    return 0;
}

static int function_thread_limit(Session *s, const BhopKernelEntry *e, Function fn, uint32_t *limit)
{
    int value;
    int rc = s->d.function_attribute(&value, 0, fn); /* CU_FUNC_ATTRIBUTE_MAX_THREADS_PER_BLOCK */
    if (!rc) {
        *limit = (uint32_t)value;
        if (e->max_group_invocations && *limit > e->max_group_invocations)
            *limit = e->max_group_invocations;
    }
    return rc;
}

int bhop_ptx_kernel_limit(Session *s, const uint8_t *name, size_t len, uint32_t *limit)
{
    const BhopKernelEntry *e = lookup_for_sm(name, len, s ? s->d.sm : 0);
    if (!e) return -2;
    pthread_mutex_lock(&s->lock);
    int rc = s->d.push(s->ctx);
    if (!rc) {
        Function fn;
        rc = kernel(s, e, &fn);
        if (!rc) rc = function_thread_limit(s, e, fn, limit);
        Context popped;
        int pop_rc = s->d.pop(&popped);
        if (!rc) rc = pop_rc;
    }
    pthread_mutex_unlock(&s->lock);
    return rc;
}

static int reserve(Session *s, Slot *slot, size_t size)
{
    if (slot->capacity >= size)
        return 0;
    if (slot->device) {
        int rc = s->d.release(slot->device);
        if (rc)
            return rc;
        *slot = (Slot){0};
    }
    int rc = s->d.alloc(&slot->device, size);
    if (!rc)
        slot->capacity = size;
    return rc;
}

typedef struct {
    const uint8_t *name;
    size_t name_len;
    const Transfer *buf;
    size_t count;
    const void *params;
    size_t size;
    uint32_t x, y, z;
    uint32_t shape[3];
} Launch;

typedef struct {
    const BhopKernelEntry *entry;
    Function fn;
    uint32_t max_threads;
    uint32_t dyn_smem;
    size_t start;
} Prepared;

static const BhopKernelEntry *kcache_find_entry(const Session *s, const uint8_t *name, size_t len,
                                                Function *fn_out, uint32_t *mt_out, uint32_t *ds_out)
{
    uint64_t h = fnv1a_name(name, len);
    unsigned idx = (unsigned)(h & (KCACHE_SIZE - 1u));
    for (unsigned step = 0; step < KCACHE_SIZE; step++) {
        const KernelCacheSlot *c = &s->kcache[(idx + step) & (KCACHE_SIZE - 1u)];
        if (!c->hash) return NULL;
        if (c->hash == h && c->name_len == len && !memcmp(c->name, name, len)) {
            if (fn_out) *fn_out = c->fn;
            if (mt_out) *mt_out = c->max_threads;
            if (ds_out) *ds_out = c->dyn_smem;
            return c->entry;
        }
    }
    return NULL;
}

static void kcache_put(Session *s, const BhopKernelEntry *e, Function fn, uint32_t max_threads, uint32_t dyn_smem)
{
    size_t len = strlen(e->name);
    uint64_t h = fnv1a_name((const uint8_t *)e->name, len);
    unsigned idx = (unsigned)(h & (KCACHE_SIZE - 1u));
    for (unsigned step = 0; step < KCACHE_SIZE; step++) {
        KernelCacheSlot *c = &s->kcache[(idx + step) & (KCACHE_SIZE - 1u)];
        if (!c->hash || (c->hash == h && c->name_len == len && !memcmp(c->name, e->name, len))) {
            c->hash = h;
            c->name_len = len;
            c->name = e->name;
            c->entry = e;
            c->fn = fn;
            c->max_threads = max_threads;
            c->dyn_smem = dyn_smem;
            return;
        }
    }
}

static int validate_entry(const Launch *l, const BhopKernelEntry *e)
{
    if (!e)
        return -2;
    if (l->shape[0] && (e->grid_dims != 0 || !l->shape[1] || !l->shape[2])) return -3;
    if (l->count != e->num_buffers || l->size != e->args_size ||
        (e->grid_dims && e->grid_dims < 2 && l->y != 1) || (e->grid_dims && e->grid_dims < 3 && l->z != 1) || l->y > 65535 || l->z > 65535)
        return -3;
    return 0;
}

static int validate(const Launch *l, const BhopKernelEntry **entry)
{
    *entry = lookup(l->name, l->name_len);
    return validate_entry(l, *entry);
}

static int ensure_slots(Session *s, size_t count)
{
    if (count <= s->count)
        return 0;
    Slot *slots = realloc(s->slots, count * sizeof *slots);
    if (!slots)
        return 2;
    memset(slots + s->count, 0, (count - s->count) * sizeof *slots);
    s->slots = slots;
    s->count = count;
    return 0;
}

/* Place host bindings in distinct slots so every input can be uploaded before
 * issuing any kernels. Repeated workspace IDs denote the same device storage. */
static size_t slot_for(const Transfer *t, size_t binding)
{
    return t->workspace ? 2 * t->workspace - 1 : 2 * (binding + 1);
}

int32_t bhop_ptx_submit(Session *s, const Launch *launches, size_t count)
{
    if (!s || !count)
        return -3;
    Prepared *work = calloc(count, sizeof *work);
    if (!work)
        return 2;
    size_t bindings = 0, max_args = 0, scratch = 0, bytes = 0, in_bytes = 0, total_pbytes = 0;
    int rc = 0;
    pthread_mutex_lock(&s->lock);
    for (size_t j = 0; j < count; j++) {
        const Launch *l = &launches[j];
        const BhopKernelEntry *e = kcache_find_entry(s, l->name, l->name_len, &work[j].fn, &work[j].max_threads, &work[j].dyn_smem);
        if (!e) e = lookup_for_sm(l->name, l->name_len, s->d.sm);
        work[j].entry = e;
        if ((rc = validate_entry(l, e))) {
            pthread_mutex_unlock(&s->lock);
            goto cleanup;
        }
        work[j].start = bindings;
        if (l->count > SIZE_MAX - bindings) { rc = -3; pthread_mutex_unlock(&s->lock); goto cleanup; }
        bindings += l->count;
        total_pbytes += l->size;
        if (l->count > max_args)
            max_args = l->count;
        for (size_t i = 0; i < l->count; i++) {
            const Transfer *t = &l->buf[i];
            if (t->workspace > scratch)
                scratch = t->workspace;
            if (t->output) {
                if (t->len > SIZE_MAX - bytes) { rc = -3; pthread_mutex_unlock(&s->lock); goto cleanup; }
                bytes += t->len;
            }
            if (t->input && t->len) {
                if (t->len <= SIZE_MAX - in_bytes) in_bytes += t->len;
            }
        }
        // A zero-size grid is a no-op, including for its host outputs.
        if (!l->x || !l->y || !l->z) {
            if (count != 1) rc = -3;
            pthread_mutex_unlock(&s->lock);
            goto cleanup;
        }
    }
    if (scratch > bindings || bindings >= SIZE_MAX / sizeof(Slot) / 2) { rc = -3; pthread_mutex_unlock(&s->lock); goto cleanup; }
    if ((rc = s->d.push(s->ctx))) {
        pthread_mutex_unlock(&s->lock);
        goto cleanup;
    }
    void **args = calloc(2 * max_args + 3, sizeof *args);
    DevicePtr *address = calloc(bindings ? bindings : 1, sizeof *address);
    uint8_t *pinned_base = NULL;
    uint8_t *in_staging = NULL;
    uint8_t *staging = NULL;
    uint32_t *status_pinned = NULL;
    int staging_owned = 0;
    size_t need_pinned = 4;
    if (in_bytes <= SIZE_MAX - need_pinned) need_pinned += in_bytes;
    if (bytes <= SIZE_MAX - need_pinned) need_pinned += bytes;
    if (s->stream && s->d.upload_async && s->d.download_async) {
        pinned_base = ensure_pinned(s, need_pinned);
    }
    if (pinned_base) {
        status_pinned = (uint32_t *)pinned_base;
        in_staging = pinned_base + 4;
        staging = pinned_base + 4 + in_bytes;
    } else if (bytes) {
        staging = ensure_pinned(s, bytes);
        if (!staging) {
            staging = malloc(bytes);
            staging_owned = 1;
        }
    }
    size_t in_off = 0;
    int pending = 0;
    if (!args || !address || (bytes && !staging)) { rc = 2; goto done; }
    if ((rc = ensure_slots(s, 1 + 2 * bindings))) goto done;
    // A later consumer may request a longer view. Grow all workspace slots
    // before uploading their initial contents so earlier snapshots survive.
    for (size_t j = 0; j < count; j++) {
        for (size_t i = 0; i < launches[j].count; i++) {
            const Transfer *t = &launches[j].buf[i];
            if (t->workspace && t->offset > SIZE_MAX - t->len) { rc = -3; goto done; }
            if (t->workspace && (rc = reserve(s, &s->slots[slot_for(t, 0)], t->offset + t->len)))
                goto done;
        }
    }
    uint32_t status = 0;
    if ((rc = reserve(s, &s->slots[0], sizeof status))) goto done;
    if (s->stream && s->d.memset_d32_async) {
        if ((rc = s->d.memset_d32_async(s->slots[0].device, 0, 1, s->stream))) goto done;
    } else {
        if ((rc = s->d.upload(s->slots[0].device, &status, sizeof status))) goto done;
    }
    for (size_t j = 0; j < count; j++) {
        const Launch *l = &launches[j];
        if (!work[j].fn) {
            if ((rc = kernel(s, work[j].entry, &work[j].fn))) goto done;
            if ((rc = function_thread_limit(s, work[j].entry, work[j].fn, &work[j].max_threads))) goto done;
            work[j].dyn_smem = kernel_dyn_smem(s, work[j].entry);
            kcache_put(s, work[j].entry, work[j].fn, work[j].max_threads, work[j].dyn_smem);
        }
        if (l->shape[0]) {
            if (l->shape[0] > work[j].max_threads / l->shape[1] / l->shape[2]) { rc = -3; goto done; }
        }
        for (size_t i = 0; i < l->count; i++) {
            const Transfer *t = &l->buf[i];
            size_t k = work[j].start + i;
            if (t->region) {
                if (t->owner != s || t->input || t->output || t->workspace) {
                    rc = -3; goto done;
                }
                const Slot *r = region_slot(s, t->region);
                if (!r || t->offset > r->capacity || t->len > r->capacity - t->offset) {
                    rc = -3;
                    goto done;
                }
                address[k] = r->device + t->offset;
            } else {
                if (t->workspace && t->output) { rc = -3; goto done; }
                Slot *slot = &s->slots[slot_for(t, k)];
                if ((rc = reserve(s, slot, t->len))) goto done;
                if (t->input && t->len) {
                    DevicePtr dst_dev = slot->device + (t->workspace ? t->offset : 0);
                    if (in_staging && in_off + t->len <= in_bytes) {
                        uint8_t *pb = in_staging + in_off;
                        in_off += t->len;
                        memcpy(pb, t->input, t->len);
                        if ((rc = s->d.upload_async(dst_dev, pb, t->len, s->stream))) goto done;
                        pending = 1;
                    } else {
                        const void *src_ptr = t->input;
                        if (t->len >= 65536 && (!bytes || t->len <= s->pinned_cap)) {
                            uint8_t *pb = ensure_pinned(s, t->len);
                            if (pb) {
                                memcpy(pb, t->input, t->len);
                                src_ptr = pb;
                            }
                        }
                        if ((rc = s->d.upload(dst_dev, src_ptr, t->len))) goto done;
                    }
                }
                address[k] = slot->device + (t->workspace ? t->offset : 0);
            }
        }
    }
    int used_graph = 0;
    if (s->d.has_graphs && s->stream && count >= 16) {
        uint64_t sig = 14695981039346656037ULL;
        sig = (sig ^ (uint64_t)count) * 1099511628211ULL;
        sig = (sig ^ (uint64_t)bindings) * 1099511628211ULL;
        sig = (sig ^ (uint64_t)total_pbytes) * 1099511628211ULL;
        for (size_t j = 0; j < count; j++) {
            const Launch *l = &launches[j];
            const unsigned *sh = l->shape;
            unsigned gx = sh[0] ? l->x : 1 + (l->x - 1) / 128;
            unsigned bx = sh[0] ? sh[0] : 128, by = sh[0] ? sh[1] : 1, bz = sh[0] ? sh[2] : 1;
            sig = (sig ^ (uint64_t)(uintptr_t)work[j].fn) * 1099511628211ULL;
            sig = (sig ^ (((uint64_t)gx << 32) | l->y)) * 1099511628211ULL;
            sig = (sig ^ (((uint64_t)l->z << 32) | bx)) * 1099511628211ULL;
            sig = (sig ^ (((uint64_t)by << 32) | bz)) * 1099511628211ULL;
            sig = (sig ^ (((uint64_t)l->count << 32) | l->size)) * 1099511628211ULL;
        }
        if (!sig) sig = 1ULL;

        GraphEntry *hit = NULL;
        for (size_t ci = 0; ci < GRAPH_CACHE_SIZE; ci++) {
            GraphEntry *ge = &s->gcache[ci];
            if (!ge->exec || ge->sig != sig || ge->count != count ||
                ge->bindings != bindings || ge->pbytes != total_pbytes)
                continue;
            int exact = 1;
            for (size_t j = 0; j < count; j++) {
                const Launch *l = &launches[j];
                const unsigned *sh = l->shape;
                unsigned gx = sh[0] ? l->x : 1 + (l->x - 1) / 128;
                unsigned bx = sh[0] ? sh[0] : 128, by = sh[0] ? sh[1] : 1, bz = sh[0] ? sh[2] : 1;
                const GraphNodeMeta *m = &ge->meta[j];
                if (m->fn != work[j].fn || m->gx != gx || m->gy != l->y || m->gz != l->z ||
                    m->bx != bx || m->by != by || m->bz != bz || m->nbufs != l->count || m->psize != l->size) {
                    exact = 0;
                    break;
                }
            }
            if (exact) {
                hit = ge;
                break;
            }
        }
        if (hit) {
            int status_changed = (hit->status_dev != s->slots[0].device);
            int upd_ok = 1;
            for (size_t j = 0; j < count; j++) {
                const Launch *l = &launches[j];
                GraphNodeMeta *m = &hit->meta[j];
                size_t st = work[j].start;
                int changed = status_changed || (m->lx != l->x);
                if (!changed) {
                    for (size_t i = 0; i < l->count; i++) {
                        if (hit->addrs[st + i] != address[st + i] || hit->lens[st + i] != l->buf[i].len) {
                            changed = 1;
                            break;
                        }
                    }
                }
                if (!changed && l->size && memcmp(hit->params + m->poff, l->params, l->size) != 0)
                    changed = 1;
                if (changed) {
                    size_t n = 0;
                    for (size_t i = 0; i < l->count; i++) {
                        size_t k = st + i;
                        hit->addrs[k] = address[k];
                        hit->lens[k] = l->buf[i].len;
                        args[n++] = &address[k];
                        args[n++] = (void *)&l->buf[i].len;
                    }
                    if (l->size) {
                        memcpy(hit->params + m->poff, l->params, l->size);
                        args[n++] = (void *)l->params;
                    }
                    m->lx = l->x;
                    args[n++] = (void *)&l->x;
                    args[n++] = &s->slots[0].device;
                    KernelNodeParams knp = { m->fn, m->gx, m->gy, m->gz, m->bx, m->by, m->bz, m->dyn_smem, args, NULL };
                    if (s->d.graph_exec_set_params(hit->exec, hit->nodes[j], &knp)) {
                        upd_ok = 0;
                        break;
                    }
                }
            }
            if (upd_ok) {
                hit->status_dev = s->slots[0].device;
                hit->lru = ++s->graph_lru_clock;
                if (!(rc = s->d.graph_launch(hit->exec, s->stream))) {
                    used_graph = 1;
                    pending = 1;
                } else {
                    graph_entry_reset(s, hit);
                }
            } else {
                graph_entry_reset(s, hit);
            }
        }
        if (!used_graph && !rc) {
            /* Promote to a CUDA Graph once the same topology has been seen before
             * (2-hit promotion across an 8-entry seen-signature ring so interleaved
             * MTP / verify / rollback topologies all promote cleanly). */
            int seen = 0;
            for (size_t si = 0; si < GRAPH_SEEN_SIZE; si++) {
                if (s->graph_seen_sigs[si] == sig) {
                    seen = 1;
                    break;
                }
            }
            if (!seen) {
                s->graph_seen_sigs[s->graph_seen_idx & (GRAPH_SEEN_SIZE - 1)] = sig;
                s->graph_seen_idx++;
                goto skip_graph_build;
            }
            /* Pick an empty cache slot, or evict the least-recently-used entry. */
            GraphEntry *dst = &s->gcache[0];
            for (size_t ci = 0; ci < GRAPH_CACHE_SIZE; ci++) {
                if (!s->gcache[ci].exec) {
                    dst = &s->gcache[ci];
                    break;
                }
                if (s->gcache[ci].lru < dst->lru)
                    dst = &s->gcache[ci];
            }
            graph_entry_reset(s, dst);
            Graph g = NULL;
            GraphNode *nodes = calloc(count, sizeof *nodes);
            GraphNodeMeta *meta = calloc(count, sizeof *meta);
            DevicePtr *gaddrs = calloc(bindings ? bindings : 1, sizeof *gaddrs);
            size_t *glens = calloc(bindings ? bindings : 1, sizeof *glens);
            uint8_t *gparams = malloc(total_pbytes ? total_pbytes : 1);
            int grc = (nodes && meta && gaddrs && glens && gparams) ? s->d.graph_create(&g, 0) : -1;
            size_t poff = 0;
            for (size_t j = 0; !grc && j < count; j++) {
                const Launch *l = &launches[j];
                const unsigned *sh = l->shape;
                unsigned gx = sh[0] ? l->x : 1 + (l->x - 1) / 128;
                unsigned bx = sh[0] ? sh[0] : 128, by = sh[0] ? sh[1] : 1, bz = sh[0] ? sh[2] : 1;
                size_t n = 0, st = work[j].start;
                for (size_t i = 0; i < l->count; i++) {
                    size_t k = st + i;
                    gaddrs[k] = address[k];
                    glens[k] = l->buf[i].len;
                    args[n++] = &address[k];
                    args[n++] = (void *)&l->buf[i].len;
                }
                if (l->size) {
                    memcpy(gparams + poff, l->params, l->size);
                    args[n++] = (void *)l->params;
                }
                args[n++] = (void *)&l->x;
                args[n++] = &s->slots[0].device;
                meta[j] = (GraphNodeMeta){ work[j].fn, gx, l->y, l->z, bx, by, bz, work[j].dyn_smem, l->count, l->size, poff, l->x };
                poff += l->size;
                KernelNodeParams knp = { work[j].fn, gx, l->y, l->z, bx, by, bz, work[j].dyn_smem, args, NULL };
                grc = s->d.graph_add_kernel(&nodes[j], g, j ? &nodes[j - 1] : NULL, j ? 1 : 0, &knp);
            }
            GraphExec gexec = NULL;
            if (!grc) grc = s->d.graph_instantiate(&gexec, g, 0);
            if (!grc) {
                dst->graph = g;
                dst->exec = gexec;
                dst->nodes = nodes;
                dst->meta = meta;
                dst->addrs = gaddrs;
                dst->lens = glens;
                dst->params = gparams;
                dst->count = count;
                dst->bindings = bindings;
                dst->pbytes = total_pbytes;
                dst->status_dev = s->slots[0].device;
                dst->sig = sig;
                dst->lru = ++s->graph_lru_clock;
                if (!(rc = s->d.graph_launch(dst->exec, s->stream))) {
                    used_graph = 1;
                    pending = 1;
                } else {
                    graph_entry_reset(s, dst);
                }
            } else {
                if (gexec) s->d.graph_exec_destroy(gexec);
                if (g) s->d.graph_destroy(g);
                free(nodes); free(meta); free(gaddrs); free(glens); free(gparams);
            }
        }
        skip_graph_build:;
    }
    if (!used_graph && !rc) {
        for (size_t j = 0; j < count; j++) {
            const Launch *l = &launches[j];
            size_t n = 0;
            for (size_t i = 0; i < l->count; i++) {
                size_t k = work[j].start + i;
                const Transfer *t = &l->buf[i];
                args[n++] = &address[k];
                args[n++] = (void *)&t->len;
            }
            if (l->size) args[n++] = (void *)l->params;
            args[n++] = (void *)&l->x;
            args[n++] = &s->slots[0].device;
            const unsigned *shape = l->shape;
            unsigned gx = shape[0] ? l->x : 1 + (l->x - 1) / 128;
            if ((rc = s->d.launch(work[j].fn, gx, l->y, l->z, shape[0] ? shape[0] : 128,
                                  shape[0] ? shape[1] : 1, shape[0] ? shape[2] : 1, work[j].dyn_smem, s->stream, args, NULL)))
                goto done;
            pending = 1;
        }
    }
    if (pinned_base && s->stream && s->d.stream_sync && s->d.download_async) {
        if ((rc = s->d.download_async(status_pinned, s->slots[0].device, sizeof status, s->stream))) goto done;
        size_t off = 0;
        for (size_t j = 0; j < count; j++) {
            for (size_t i = 0; i < launches[j].count; i++) {
                const Transfer *t = &launches[j].buf[i];
                if (!t->output || !t->len) continue;
                if ((rc = s->d.download_async(staging + off, address[work[j].start + i], t->len, s->stream))) goto done;
                off += t->len;
            }
        }
        rc = s->d.stream_sync(s->stream);
        pending = 0;
        if (rc) goto done;
        if (*status_pinned) { rc = -4; goto done; }
        off = 0;
        for (size_t j = 0; j < count; j++) {
            for (size_t i = 0; i < launches[j].count; i++) {
                const Transfer *t = &launches[j].buf[i];
                if (!t->output || !t->len) continue;
                memcpy(t->output, staging + off, t->len);
                off += t->len;
            }
        }
    } else {
        rc = (s->stream && s->d.stream_sync) ? s->d.stream_sync(s->stream) : s->d.sync();
        pending = 0;
        if (rc) goto done;
        if ((rc = s->d.download(&status, s->slots[0].device, sizeof status))) goto done;
        if (status) { rc = -4; goto done; }
        // Publish outputs atomically, after all downloads succeed.
        for (int publish = 0; publish <= 1; publish++) {
            size_t off = 0;
            for (size_t j = 0; j < count; j++) {
                for (size_t i = 0; i < launches[j].count; i++) {
                    const Transfer *t = &launches[j].buf[i];
                    if (!t->output || !t->len) continue;
                    if (publish) memcpy(t->output, staging + off, t->len);
                    else if ((rc = s->d.download(staging + off, address[work[j].start + i], t->len))) goto done;
                    off += t->len;
                }
            }
        }
    }
done:
    if (pending) s->d.sync();
    if (staging_owned) free(staging);
    free(address);
    free(args);
    Context popped;
    int pop_rc = s->d.pop(&popped);
    if (!rc) rc = pop_rc;
    pthread_mutex_unlock(&s->lock);
cleanup:
    free(work);
    return rc;
}

int32_t bhop_ptx_run(Session *s, const uint8_t *name, size_t len, const Transfer *buf, size_t count,
                    const void *params, size_t size, uint32_t threads, uint32_t y, uint32_t z)
{
    Launch l = {name, len, buf, count, params, size, threads, y, z, {0}};
    if (s)
        return bhop_ptx_submit(s, &l, 1);
    const BhopKernelEntry *entry;
    int rc = validate(&l, &entry);
    if (rc || !threads || !y || !z)
        return rc;
    if ((rc = bhop_ptx_open(&s)))
        return rc;
    rc = bhop_ptx_submit(s, &l, 1);
    bhop_ptx_close(s);
    return rc;
}
