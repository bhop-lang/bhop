/* Draws one triangle with two shaders into a picture, with an OpenGL ES context that has no window. */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>

enum { FRAGMENT = 0x8B30, VERTEX = 0x8B31, COMPILED = 0x8B81, LINKED = 0x8B82, TEXTURE = 0x0DE1, RGBA8 = 0x8058, RGBA = 0x1908,
       BYTES = 0x1401, FRAMEBUFFER = 0x8D40, COLOUR = 0x8CE0, WHOLE = 0x8CD5, TRIANGLES = 4 };

int draw(const char *vertex, const char *fragment, int wide, int high, uint8_t *pixels)
{
    void *egl = dlopen("libEGL.so.1", RTLD_NOW), *gl = dlopen("libGLESv2.so.2", RTLD_NOW);
    if (!egl || !gl) return 77;
#define FIND(lib, type, name, args, symbol) type (*name) args = NULL; if (!(*(void **)&name = dlsym(lib, symbol))) return 77
    FIND(egl, void *, Platform, (unsigned, void *, const intptr_t *), "eglGetPlatformDisplay");
    FIND(egl, unsigned, Initialize, (void *, int *, int *), "eglInitialize");
    FIND(egl, unsigned, BindAPI, (unsigned), "eglBindAPI");
    FIND(egl, unsigned, Choose, (void *, const int *, void **, int, int *), "eglChooseConfig");
    FIND(egl, void *, Create, (void *, void *, void *, const int *), "eglCreateContext");
    FIND(egl, unsigned, MakeCurrent, (void *, void *, void *, void *), "eglMakeCurrent");
    FIND(gl, unsigned, CreateShader, (unsigned), "glCreateShader");
    FIND(gl, void, ShaderSource, (unsigned, int, const char *const *, const int *), "glShaderSource");
    FIND(gl, void, CompileShader, (unsigned), "glCompileShader");
    FIND(gl, void, GetShaderiv, (unsigned, unsigned, int *), "glGetShaderiv");
    FIND(gl, void, GetShaderInfoLog, (unsigned, int, int *, char *), "glGetShaderInfoLog");
    FIND(gl, unsigned, CreateProgram, (void), "glCreateProgram");
    FIND(gl, void, AttachShader, (unsigned, unsigned), "glAttachShader");
    FIND(gl, void, LinkProgram, (unsigned), "glLinkProgram");
    FIND(gl, void, GetProgramiv, (unsigned, unsigned, int *), "glGetProgramiv");
    FIND(gl, void, GetProgramInfoLog, (unsigned, int, int *, char *), "glGetProgramInfoLog");
    FIND(gl, void, UseProgram, (unsigned), "glUseProgram");
    FIND(gl, int, Uniform, (unsigned, const char *), "glGetUniformLocation");
    FIND(gl, void, Uniform1f, (int, float), "glUniform1f");
    FIND(gl, void, Uniform1i, (int, int), "glUniform1i");
    FIND(gl, void, Uniform2f, (int, float, float), "glUniform2f");
    FIND(gl, void, GenTextures, (int, unsigned *), "glGenTextures");
    FIND(gl, void, BindTexture, (unsigned, unsigned), "glBindTexture");
    FIND(gl, void, TexStorage, (unsigned, int, unsigned, int, int), "glTexStorage2D");
    FIND(gl, void, GenFramebuffers, (int, unsigned *), "glGenFramebuffers");
    FIND(gl, void, BindFramebuffer, (unsigned, unsigned), "glBindFramebuffer");
    FIND(gl, void, FramebufferTexture, (unsigned, unsigned, unsigned, unsigned, int), "glFramebufferTexture2D");
    FIND(gl, unsigned, CheckFramebuffer, (unsigned), "glCheckFramebufferStatus");
    FIND(gl, void, GenVertexArrays, (int, unsigned *), "glGenVertexArrays");
    FIND(gl, void, BindVertexArray, (unsigned), "glBindVertexArray");
    FIND(gl, void, Viewport, (int, int, int, int), "glViewport");
    FIND(gl, void, DrawArrays, (unsigned, int, int), "glDrawArrays");
    FIND(gl, void, ReadPixels, (int, int, int, int, unsigned, unsigned, void *), "glReadPixels");
#undef FIND
    static void *context;
    if (!context) {
        void *display = Platform(0x31DD, NULL, NULL), *config = NULL;
        const int want[] = { 0x3033, 0, 0x3040, 0x40, 0x3038 }, version[] = { 0x3098, 3, 0x30FB, 1, 0x3038 };
        int n = 0;
        if (!display || !Initialize(display, NULL, NULL) || !BindAPI(0x30A0) || !Choose(display, want, &config, 1, &n) || n < 1) return 77;
        context = Create(display, config, NULL, version);
        if (!context || !MakeCurrent(display, NULL, NULL, context)) return 77;
    }
    unsigned program = CreateProgram(), picture, frame, array;
    for (int i = 0; i < 2; i++) {
        unsigned shader = CreateShader(i ? FRAGMENT : VERTEX);
        const char *text = i ? fragment : vertex;
        int fine = 0;
        char log[2048] = "";
        ShaderSource(shader, 1, &text, NULL);
        CompileShader(shader);
        GetShaderiv(shader, COMPILED, &fine);
        if (!fine) { GetShaderInfoLog(shader, sizeof log, NULL, log); fprintf(stderr, "%s\n%s\n", log, text); return 1; }
        AttachShader(program, shader);
    }
    int fine = 0;
    char log[2048] = "";
    LinkProgram(program);
    GetProgramiv(program, LINKED, &fine);
    if (!fine) { GetProgramInfoLog(program, sizeof log, NULL, log); fprintf(stderr, "%s\n", log); return 2; }
    UseProgram(program);
    Uniform2f(Uniform(program, "u_stretch"), 0.9f, 0.8f);
    Uniform1f(Uniform(program, "u_bright"), 0.75f);
    Uniform1i(Uniform(program, "u_kinds"), 3);
    Uniform2f(Uniform(program, "u_middle"), 30.25f, 20.5f);
    Uniform1f(Uniform(program, "u_wide"), 5.0f);
    GenTextures(1, &picture);
    BindTexture(TEXTURE, picture);
    TexStorage(TEXTURE, 1, RGBA8, wide, high);
    GenFramebuffers(1, &frame);
    BindFramebuffer(FRAMEBUFFER, frame);
    FramebufferTexture(FRAMEBUFFER, COLOUR, TEXTURE, picture, 0);
    if (CheckFramebuffer(FRAMEBUFFER) != WHOLE) return 77;
    GenVertexArrays(1, &array);
    BindVertexArray(array);
    Viewport(0, 0, wide, high);
    DrawArrays(TRIANGLES, 0, 3);
    ReadPixels(0, 0, wide, high, RGBA, BYTES, pixels);
    return 0;
}
