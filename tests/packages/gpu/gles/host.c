/* Stands for a program that draws with OpenGL ES: a context of its own, with a
 * program and buffers bound, of which it can tell whether they still are. */
#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>

enum { STORAGE = 0x90D2, STORAGE_BINDING = 0x90D3, STORAGE_START = 0x90D4, COPY_WRITE = 0x8F37, PROGRAM = 0x8B8D };

static void *display, *context;
static unsigned program, buffers[2];

static void *(*GetCurrentContext)(void);
static unsigned (*MakeCurrent)(void *, void *, void *, void *);
static void (*GetIntegerv)(unsigned, int *);
static void (*GetIntegeri_v)(unsigned, unsigned, int *);
static unsigned (*GetError)(void);
static void (*BindBuffer)(unsigned, unsigned);
static unsigned char (*IsBuffer)(unsigned);

static int start(void)
{
    void *egl = dlopen("libEGL.so.1", RTLD_NOW), *gl = dlopen("libGLESv2.so.2", RTLD_NOW);
    if (!egl || !gl) return 0;
    void *(*Platform)(unsigned, void *, const intptr_t *);
    unsigned (*Initialize)(void *, int *, int *), (*BindAPI)(unsigned);
    unsigned (*Choose)(void *, const int *, void **, int, int *);
    void *(*Create)(void *, void *, void *, const int *);
    void (*GenBuffers)(int, unsigned *);
    void (*BindRange)(unsigned, unsigned, unsigned, intptr_t, intptr_t), (*Data)(unsigned, intptr_t, const void *, unsigned);
    unsigned (*CreateProgramv)(unsigned, int, const char *const *);
    void (*UseProgram)(unsigned);
#define FIND(lib, f, name) if (!(*(void **)&f = dlsym(lib, name))) return 0
    FIND(egl, Platform, "eglGetPlatformDisplay"); FIND(egl, Initialize, "eglInitialize"); FIND(egl, BindAPI, "eglBindAPI");
    FIND(egl, Choose, "eglChooseConfig"); FIND(egl, Create, "eglCreateContext");
    FIND(egl, MakeCurrent, "eglMakeCurrent"); FIND(egl, GetCurrentContext, "eglGetCurrentContext");
    FIND(gl, GetIntegerv, "glGetIntegerv"); FIND(gl, GetIntegeri_v, "glGetIntegeri_v"); FIND(gl, IsBuffer, "glIsBuffer");
    FIND(gl, GetError, "glGetError");
    FIND(gl, GenBuffers, "glGenBuffers"); FIND(gl, BindBuffer, "glBindBuffer"); FIND(gl, BindRange, "glBindBufferRange");
    FIND(gl, Data, "glBufferData"); FIND(gl, CreateProgramv, "glCreateShaderProgramv"); FIND(gl, UseProgram, "glUseProgram");
#undef FIND
    display = Platform(0x31DD, NULL, NULL);                                       /* surfaceless */
    const int want[] = { 0x3033, 0, 0x3040, 0x40, 0x3038 }, version[] = { 0x3098, 3, 0x30FB, 1, 0x3038 };
    void *config;
    int n = 0;
    if (!display || !Initialize(display, NULL, NULL) || !BindAPI(0x30A0) || !Choose(display, want, &config, 1, &n) || n < 1) return 0;
    context = Create(display, config, NULL, version);
    if (!context || !MakeCurrent(display, NULL, NULL, context)) return 0;
    const char *text = "#version 310 es\nlayout(local_size_x = 1) in;\nvoid main() {}\n";
    program = CreateProgramv(0x91B9, 1, &text);                                   /* a compute shader */
    UseProgram(program);
    GenBuffers(2, buffers);
    for (int i = 0; i < 2; i++) { BindBuffer(STORAGE, buffers[i]); Data(STORAGE, 1024, NULL, 0x88EA); }
    BindRange(STORAGE, 0, buffers[1], 256, 512);
    BindBuffer(STORAGE, buffers[0]);
    BindBuffer(COPY_WRITE, buffers[1]);
    return 1;
}

int32_t host_begin(void)
{
    if (!context) return start();
    return MakeCurrent(display, NULL, NULL, context) != 0;
}

int32_t host_same(void)
{
    if (GetCurrentContext() != context) return 0;
    int now, first, from, generic, copy;
    GetIntegerv(PROGRAM, &now);
    GetIntegeri_v(STORAGE_BINDING, 0, &first);
    GetIntegeri_v(STORAGE_START, 0, &from);
    GetIntegerv(STORAGE_BINDING, &generic);
    GetIntegerv(COPY_WRITE, &copy);
    return (unsigned)now == program && (unsigned)first == buffers[1] && from == 256
        && (unsigned)generic == buffers[0] && (unsigned)copy == buffers[1];
}

void host_leave(void) { MakeCurrent(display, NULL, NULL, NULL); }

int32_t host_owns(uint32_t name) { return IsBuffer(name); }

/* Leave GL_INVALID_ENUM pending for the host, not the compute library. */
void host_set_error(void) { BindBuffer(0, 0); }
int32_t host_has_error(void) { return GetError() == 0x0500; }
