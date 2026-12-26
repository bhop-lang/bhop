/* OpenGL ES 3.1 compute. EGL and GLES are resolved at run time, so that
 * compiling and running CPU code requires neither. A device has a context of
 * its own without a window, or borrows the one the calling thread draws with.
 * Every entry point leaves the thread's context and its bindings as they were. */
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bhop_kernel_table.h"
extern const BhopKernelEntry *bhop_kernel_table(size_t *) __attribute__((weak));

enum { OK, SIZE, MISSING, UNAVAILABLE, COMPILE, ELEMENT, CONTEXT, MEMORY, LIMIT };
enum { SLICES = 8, SCALARS = 12, WORDS = 36 };

enum {
    EGL_PLATFORM_SURFACELESS = 0x31DD, EGL_NONE = 0x3038, EGL_READ = 0x305A, EGL_DRAW = 0x3059,
    EGL_SURFACE_TYPE = 0x3033, EGL_RENDERABLE_TYPE = 0x3040, EGL_ES3_BIT = 0x40, EGL_ES_API = 0x30A0,
    EGL_MAJOR = 0x3098, EGL_MINOR = 0x30FB
};

enum {
    GL_FLOAT = 0x1406, GL_INT = 0x1404, GL_UNSIGNED_INT = 0x1405,
    GL_COMPUTE_SHADER = 0x91B9, GL_COMPILE_STATUS = 0x8B81, GL_LINK_STATUS = 0x8B82,
    GL_CURRENT_PROGRAM = 0x8B8D, GL_MAJOR_VERSION = 0x821B, GL_MINOR_VERSION = 0x821C,
    GL_STORAGE = 0x90D2, GL_STORAGE_BINDING = 0x90D3, GL_STORAGE_START = 0x90D4, GL_STORAGE_SIZE = 0x90D5,
    GL_MAX_BLOCKS = 0x90DB, GL_MAX_BINDINGS = 0x90DD, GL_MAX_BLOCK_SIZE = 0x90DE,
    GL_MAX_GROUPS = 0x91BE, GL_MAX_GROUP_SIZE = 0x91BF, GL_MAX_INVOCATIONS = 0x90EB, GL_MAX_SHARED = 0x8262,
    GL_COPY_WRITE = 0x8F37, GL_DYNAMIC_COPY = 0x88EA, GL_MAP_READ = 1,
    GL_BUFFER_VARIABLE = 0x92E5, GL_TYPE = 0x92FA, GL_BUFFER_SIZE = 0x8764,
    GL_BARRIER_STORAGE = 0x2000, GL_BARRIER_UPDATE = 0x200
};

typedef struct {
    atomic_uint refs;
    void *egl, *gles;
    void *display, *context;
    int own;                     /* the context is ours to destroy */
    unsigned status;             /* one word: what has trapped since the last check */
    int groups[3], blocks;
    int64_t block_size;
    char log[2048];

    void *(*GetProcAddress)(const char *);
    void *(*GetCurrentContext)(void);
    void *(*GetCurrentDisplay)(void);
    void *(*GetCurrentSurface)(int);
    unsigned (*MakeCurrent)(void *, void *, void *, void *);
    unsigned (*DestroyContext)(void *, void *);
    unsigned (*ReleaseThread)(void);

    void (*GetBufferParameteri64v)(unsigned, unsigned, int64_t *);
    void (*GetIntegerv)(unsigned, int *);
    void (*GetInteger64v)(unsigned, int64_t *);
    void (*GetIntegeri_v)(unsigned, unsigned, int *);
    void (*GetInteger64i_v)(unsigned, unsigned, int64_t *);
    void (*GenBuffers)(int, unsigned *);
    void (*DeleteBuffers)(int, const unsigned *);
    void (*BindBuffer)(unsigned, unsigned);
    void (*BindBufferBase)(unsigned, unsigned, unsigned);
    void (*BindBufferRange)(unsigned, unsigned, unsigned, intptr_t, intptr_t);
    void (*BufferData)(unsigned, intptr_t, const void *, unsigned);
    void (*BufferSubData)(unsigned, intptr_t, intptr_t, const void *);
    void *(*MapBufferRange)(unsigned, intptr_t, intptr_t, unsigned);
    unsigned char (*UnmapBuffer)(unsigned);
    unsigned (*CreateShader)(unsigned);
    void (*ShaderSource)(unsigned, int, const char *const *, const int *);
    void (*CompileShader)(unsigned);
    void (*GetShaderiv)(unsigned, unsigned, int *);
    void (*GetShaderInfoLog)(unsigned, int, int *, char *);
    void (*DeleteShader)(unsigned);
    unsigned (*CreateProgram)(void);
    void (*AttachShader)(unsigned, unsigned);
    void (*LinkProgram)(unsigned);
    void (*GetProgramiv)(unsigned, unsigned, int *);
    void (*GetProgramInfoLog)(unsigned, int, int *, char *);
    void (*DeleteProgram)(unsigned);
    void (*UseProgram)(unsigned);
    int (*GetUniformLocation)(unsigned, const char *);
    void (*Uniform4uiv)(int, int, const unsigned *);
    unsigned (*GetProgramResourceIndex)(unsigned, unsigned, const char *);
    void (*GetProgramResourceiv)(unsigned, unsigned, unsigned, int, const unsigned *, int, int *, int *);
    void (*DispatchCompute)(unsigned, unsigned, unsigned);
    void (*MemoryBarrier)(unsigned);
} Device;

typedef struct { Device *dev; unsigned program; int words; unsigned threads, slices, scalars, map; unsigned type[SLICES]; } Kernel;
typedef struct { Device *dev; unsigned name, type; size_t len; } Buffer;
typedef struct { void *display, *context, *draw, *read; int moved; } Before;
typedef struct { uint32_t count, nscalars; uint64_t scalars[SCALARS]; } Args;

/* A borrowed context must be current already: only its owner knows what else to restore. */
static int enter(Device *d, Before *b)
{
    b->moved = 0;
    b->context = d->GetCurrentContext();
    if (b->context == d->context) return OK;
    if (!d->own) return CONTEXT;
    b->display = d->GetCurrentDisplay();
    b->draw = d->GetCurrentSurface(EGL_DRAW);
    b->read = d->GetCurrentSurface(EGL_READ);
    if (!d->MakeCurrent(d->display, NULL, NULL, d->context)) return CONTEXT;
    b->moved = 1;
    return OK;
}

static void leave(Device *d, const Before *b)
{
    if (!b->moved) return;
    if (b->context) d->MakeCurrent(b->display, b->draw, b->read, b->context);
    else d->MakeCurrent(d->display, NULL, NULL, NULL);
}

static void drop(Device *d)
{
    if (atomic_fetch_sub(&d->refs, 1) != 1) return;
    Before b;
    if (d->status && enter(d, &b) == OK) {
        d->DeleteBuffers(1, &d->status);
        leave(d, &b);
    }
    if (d->own) d->DestroyContext(d->display, d->context);
    /* The libraries stay: a driver need not survive being unloaded. */
    free(d);
}

static int resolve(Device *d)
{
    d->egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    d->gles = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!d->egl || !d->gles) return UNAVAILABLE;
#define EGL(f) if (!(*(void **)&d->f = dlsym(d->egl, "egl" #f))) return UNAVAILABLE
#define GL(f) if (!(*(void **)&d->f = dlsym(d->gles, "gl" #f)) && !(*(void **)&d->f = d->GetProcAddress("gl" #f))) return UNAVAILABLE
    EGL(GetProcAddress); EGL(GetCurrentContext); EGL(GetCurrentDisplay); EGL(GetCurrentSurface);
    EGL(MakeCurrent); EGL(DestroyContext); EGL(ReleaseThread);
    GL(GetBufferParameteri64v); GL(GetIntegerv); GL(GetInteger64v); GL(GetIntegeri_v); GL(GetInteger64i_v);
    GL(GenBuffers); GL(DeleteBuffers); GL(BindBuffer); GL(BindBufferBase); GL(BindBufferRange);
    GL(BufferData); GL(BufferSubData); GL(MapBufferRange); GL(UnmapBuffer);
    GL(CreateShader); GL(ShaderSource); GL(CompileShader); GL(GetShaderiv); GL(GetShaderInfoLog); GL(DeleteShader);
    GL(CreateProgram); GL(AttachShader); GL(LinkProgram); GL(GetProgramiv); GL(GetProgramInfoLog); GL(DeleteProgram);
    GL(UseProgram); GL(GetUniformLocation); GL(Uniform4uiv);
    GL(GetProgramResourceIndex); GL(GetProgramResourceiv); GL(DispatchCompute); GL(MemoryBarrier);
#undef EGL
#undef GL
    return OK;
}

/* A new buffer of len words, with the generic binding left as it was; 0 without memory for it. */
static unsigned storage(Device *d, const void *data, size_t bytes)
{
    int bound = 0;
    unsigned name = 0;
    d->GetIntegerv(GL_COPY_WRITE, &bound);
    d->GenBuffers(1, &name);
    if (!name) return 0;
    d->BindBuffer(GL_COPY_WRITE, name);
    d->BufferData(GL_COPY_WRITE, (intptr_t)bytes, data, GL_DYNAMIC_COPY);
    /* A fresh buffer starts empty. Query its store instead of consuming the
     * host's pending errors with glGetError on a borrowed context. */
    int64_t allocated = 0;
    d->GetBufferParameteri64v(GL_COPY_WRITE, GL_BUFFER_SIZE, &allocated);
    if (allocated != (int64_t)bytes) { d->DeleteBuffers(1, &name); name = 0; }
    d->BindBuffer(GL_COPY_WRITE, (unsigned)bound);
    return name;
}

/* info: largest workgroup (3), invocations of one, shared bytes */
static int describe(Device *d, uint32_t info[5])
{
    int major = 0, minor = 0;
    d->GetIntegerv(GL_MAJOR_VERSION, &major);
    d->GetIntegerv(GL_MINOR_VERSION, &minor);
    if (major < 3 || (major == 3 && minor < 1)) return UNAVAILABLE;
    for (unsigned i = 0; i < 3; i++) {
        d->GetIntegeri_v(GL_MAX_GROUP_SIZE, i, (int *)&info[i]);
        d->GetIntegeri_v(GL_MAX_GROUPS, i, &d->groups[i]);
    }
    d->GetIntegerv(GL_MAX_INVOCATIONS, (int *)&info[3]);
    d->GetIntegerv(GL_MAX_SHARED, (int *)&info[4]);
    int bindings = 0;
    d->GetIntegerv(GL_MAX_BLOCKS, &d->blocks);
    d->GetIntegerv(GL_MAX_BINDINGS, &bindings);
    if (bindings < d->blocks) d->blocks = bindings;
    d->GetInteger64v(GL_MAX_BLOCK_SIZE, &d->block_size);
    const uint32_t none = 0;
    d->status = storage(d, &none, 4);
    return d->status ? OK : MEMORY;
}

static int own_context(Device *d)
{
    void *(*platform)(unsigned, void *, const intptr_t *) = NULL;
    unsigned (*initialize)(void *, int *, int *) = NULL;
    unsigned (*choose)(void *, const int *, void **, int, int *) = NULL;
    unsigned (*bind)(unsigned) = NULL;
    unsigned (*api)(void) = NULL;
    void *(*create)(void *, void *, void *, const int *) = NULL;
    *(void **)&platform = dlsym(d->egl, "eglGetPlatformDisplay");
    *(void **)&initialize = dlsym(d->egl, "eglInitialize");
    *(void **)&choose = dlsym(d->egl, "eglChooseConfig");
    *(void **)&bind = dlsym(d->egl, "eglBindAPI");
    *(void **)&api = dlsym(d->egl, "eglQueryAPI");
    *(void **)&create = dlsym(d->egl, "eglCreateContext");
    if (!platform || !initialize || !choose || !bind || !api || !create) return UNAVAILABLE;
    d->display = platform(EGL_PLATFORM_SURFACELESS, NULL, NULL);
    if (!d->display || !initialize(d->display, NULL, NULL)) return UNAVAILABLE;
    const int want[] = { EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_ES3_BIT, EGL_NONE };
    const int version[] = { EGL_MAJOR, 3, EGL_MINOR, 1, EGL_NONE };
    void *config = NULL;
    int n = 0;
    if (!choose(d->display, want, &config, 1, &n) || n < 1) return UNAVAILABLE;
    unsigned before = api();
    bind(EGL_ES_API);
    d->context = create(d->display, config, NULL, version);
    bind(before);
    d->own = d->context != NULL;
    return d->own ? OK : UNAVAILABLE;
}

int bhop_gles_open(int borrow, Device **out, uint32_t info[5])
{
    Device *d = calloc(1, sizeof *d);
    if (!d) return MEMORY;
    atomic_init(&d->refs, 1);
    int rc = resolve(d);
    if (rc != OK) { free(d); return rc; }
    if (borrow) {
        d->context = d->GetCurrentContext();
        rc = d->context ? OK : CONTEXT;
    } else rc = own_context(d);
    Before b;
    if (rc == OK && (rc = enter(d, &b)) == OK) {
        rc = describe(d, info);
        leave(d, &b);
    }
    if (rc != OK) { drop(d); return rc; }
    *out = d;
    return OK;
}

void bhop_gles_close(Device *d) { drop(d); }

const char *bhop_gles_log(Device *d) { return d->log; }

static const BhopKernelEntry *find(const char *name, size_t len)
{
    size_t n = 0;
    const BhopKernelEntry *table = bhop_kernel_table ? bhop_kernel_table(&n) : NULL, *e = NULL;
    for (size_t i = 0; i < n; i++)
        if (!strcmp(table[i].target, "gles") && strlen(table[i].name) == len && !memcmp(table[i].name, name, len)) e = &table[i];
    return e;
}

const char *bhop_gles_shader(const char *name, size_t len)
{
    const BhopKernelEntry *e = find(name, len);
    return e && !e->num_buffers ? e->source : NULL;
}

int bhop_gles_prepare(Device *d, const char *name, size_t len, const uint32_t shape[3], Kernel **out)
{
    const BhopKernelEntry *e = find(name, len);
    if (!e || !e->num_buffers) return MISSING; /* a shader that draws has none */
    if (e->num_buffers + 1 > (uint32_t)d->blocks) return LIMIT;
    const char *line = memchr(e->source, '\n', e->source_len);
    if (!line) return COMPILE;
    line++;
    char size[96];
    int size_len = snprintf(size, sizeof size, "#define TX %u\n#define TY %u\n#define TZ %u\n", shape[0], shape[1], shape[2]);
    const char *parts[3] = { e->source, size, line };
    const int lens[3] = { (int)(line - e->source), size_len, (int)(e->source_len - (size_t)(line - e->source)) };

    Kernel *k = calloc(1, sizeof *k);
    if (!k) return MEMORY;
    Before b;
    int rc = enter(d, &b);
    if (rc != OK) { free(k); return rc; }
    int fine = 0;
    d->log[0] = 0;
    unsigned shader = d->CreateShader(GL_COMPUTE_SHADER);
    if (!shader) { leave(d, &b); free(k); return MEMORY; }
    d->ShaderSource(shader, 3, parts, lens);
    d->CompileShader(shader);
    d->GetShaderiv(shader, GL_COMPILE_STATUS, &fine);
    if (!fine) d->GetShaderInfoLog(shader, sizeof d->log, NULL, d->log);
    if (fine) {
        k->program = d->CreateProgram();
        if (!k->program) {
            d->DeleteShader(shader);
            leave(d, &b);
            free(k);
            return MEMORY;
        }
        fine = 0;
        d->AttachShader(k->program, shader);
        d->LinkProgram(k->program);
        d->GetProgramiv(k->program, GL_LINK_STATUS, &fine);
        if (!fine) d->GetProgramInfoLog(k->program, sizeof d->log, NULL, d->log);
    }
    d->DeleteShader(shader);
    if (!fine) {
        d->DeleteProgram(k->program);
        leave(d, &b);
        free(k);
        return COMPILE;
    }
    k->words = d->GetUniformLocation(k->program, "words");
    for (unsigned i = 0; i < e->num_buffers; i++) {
        /* A slice that the kernel does not use has no type to compare. */
        char var[16];
        snprintf(var, sizeof var, "b%u[0]", i);
        unsigned at = d->GetProgramResourceIndex(k->program, GL_BUFFER_VARIABLE, var);
        const unsigned what = GL_TYPE;
        if (at != 0xFFFFFFFFu) d->GetProgramResourceiv(k->program, GL_BUFFER_VARIABLE, at, 1, &what, 1, NULL, (int *)&k->type[i]);
    }
    leave(d, &b);
    k->threads = shape[0] * shape[1] * shape[2];
    k->slices = e->num_buffers;
    k->scalars = e->args_size / 8;
    k->map = e->map_scalar == BHOP_MAP_U32 || e->map_scalar == BHOP_MAP_F32;
    k->dev = d;
    atomic_fetch_add(&d->refs, 1);
    *out = k;
    return OK;
}

void bhop_gles_release(Kernel *k)
{
    Before b;
    if (enter(k->dev, &b) == OK) { k->dev->DeleteProgram(k->program); leave(k->dev, &b); }
    drop(k->dev);
    free(k);
}

/* kind: 0 f32, 1 u32, 2 i32 */
int bhop_gles_buffer(Device *d, const void *data, size_t len, uint32_t kind, Buffer **out)
{
    if (!len || len > UINT32_MAX || len > (uint64_t)d->block_size / 4) return SIZE;
    Buffer *x = calloc(1, sizeof *x);
    void *zeros = data ? NULL : calloc(len, 4);
    if (!x || (!data && !zeros)) { free(x); free(zeros); return MEMORY; }
    Before b;
    int rc = enter(d, &b);
    if (rc == OK) {
        x->name = storage(d, data ? data : zeros, len * 4);
        if (!x->name) rc = MEMORY;
        leave(d, &b);
    }
    free(zeros);
    if (rc != OK) { free(x); return rc; }
    x->type = kind == 0 ? GL_FLOAT : kind == 1 ? GL_UNSIGNED_INT : GL_INT;
    x->len = len;
    x->dev = d;
    atomic_fetch_add(&d->refs, 1);
    *out = x;
    return OK;
}

void bhop_gles_free_buffer(Buffer *x)
{
    Before b;
    if (enter(x->dev, &b) == OK) { x->dev->DeleteBuffers(1, &x->name); leave(x->dev, &b); }
    drop(x->dev);
    free(x);
}

uint32_t bhop_gles_buffer_name(const Buffer *x) { return x->name; }

static int copy(Device *d, unsigned name, const void *from, void *to, size_t bytes)
{
    int bound = 0, rc = OK;
    d->GetIntegerv(GL_COPY_WRITE, &bound);
    d->BindBuffer(GL_COPY_WRITE, name);
    if (from) d->BufferSubData(GL_COPY_WRITE, 0, (intptr_t)bytes, from);
    else {
        void *p = d->MapBufferRange(GL_COPY_WRITE, 0, (intptr_t)bytes, GL_MAP_READ);
        if (p) {
            memcpy(to, p, bytes);
            if (!d->UnmapBuffer(GL_COPY_WRITE)) rc = MEMORY;
        } else rc = MEMORY;
    }
    d->BindBuffer(GL_COPY_WRITE, (unsigned)bound);
    return rc;
}

int bhop_gles_copy(Buffer *x, const void *from, void *to, size_t len)
{
    if (len != x->len) return SIZE;
    Before b;
    int rc = enter(x->dev, &b);
    if (rc != OK) return rc;
    rc = copy(x->dev, x->name, from, to, len * 4);
    leave(x->dev, &b);
    return rc;
}

/* What has trapped since the last call, after waiting for the work submitted so far. */
int bhop_gles_check(Device *d, uint32_t *traps)
{
    Before b;
    int rc = enter(d, &b);
    if (rc != OK) return rc;
    const uint32_t none = 0;
    rc = copy(d, d->status, NULL, traps, 4);
    if (rc == OK && *traps) rc = copy(d, d->status, &none, NULL, 4);
    leave(d, &b);
    return rc;
}

int bhop_gles_submit(Kernel *k, Buffer *const *slices, size_t n, const Args *args)
{
    Device *d = k->dev;
    if (n != k->slices || !args->count || args->nscalars != k->scalars) return SIZE;
    uint32_t words[WORDS] = { 0 };
    for (size_t i = 0; i < n; i++) {
        if (slices[i]->dev != d) return CONTEXT;
        if (k->type[i] && k->type[i] != slices[i]->type) return ELEMENT;
        for (size_t j = 0; j < i; j++) if (slices[j] == slices[i]) return SIZE;
        words[i] = (uint32_t)slices[i]->len;
    }
    if (k->map && args->count != slices[0]->len) return SIZE;
    for (unsigned i = 0; i < k->scalars; i++) {
        words[8 + 2 * i] = (uint32_t)args->scalars[i];
        words[9 + 2 * i] = (uint32_t)(args->scalars[i] >> 32);
    }
    uint32_t total = 1 + (args->count - 1) / k->threads;
    uint32_t x = total < (uint32_t)d->groups[0] ? total : (uint32_t)d->groups[0], y = 1 + (total - 1) / x;
    if (y > (uint32_t)d->groups[1]) return LIMIT;
    words[32] = args->count;
    words[33] = x;
    words[34] = 1 + (total - 1) % x; /* active groups in the last row */

    Before b;
    int rc = enter(d, &b);
    if (rc != OK) return rc;
    int program = 0, generic = 0, bound[SLICES + 1];
    int64_t start[SLICES + 1], size[SLICES + 1];
    if (!d->own) {
        d->GetIntegerv(GL_CURRENT_PROGRAM, &program);
        d->GetIntegerv(GL_STORAGE_BINDING, &generic);
        for (unsigned i = 0; i <= n; i++) {
            d->GetIntegeri_v(GL_STORAGE_BINDING, i, &bound[i]);
            d->GetInteger64i_v(GL_STORAGE_START, i, &start[i]);
            d->GetInteger64i_v(GL_STORAGE_SIZE, i, &size[i]);
        }
    }
    d->UseProgram(k->program);
    d->Uniform4uiv(k->words, WORDS / 4, words);
    for (unsigned i = 0; i < n; i++) d->BindBufferBase(GL_STORAGE, i, slices[i]->name);
    d->BindBufferBase(GL_STORAGE, (unsigned)n, d->status);
    d->DispatchCompute(x, y, 1);
    /* The next kernel, and copies from here. A host that draws from a buffer says what it reads it as. */
    d->MemoryBarrier(GL_BARRIER_STORAGE | GL_BARRIER_UPDATE);
    if (!d->own) {
        for (unsigned i = 0; i <= n; i++) {
            if (bound[i] && size[i]) d->BindBufferRange(GL_STORAGE, i, (unsigned)bound[i], (intptr_t)start[i], (intptr_t)size[i]);
            else d->BindBufferBase(GL_STORAGE, i, (unsigned)bound[i]);
        }
        d->BindBuffer(GL_STORAGE, (unsigned)generic);
        d->UseProgram((unsigned)program);
    }
    leave(d, &b);
    return OK;
}
