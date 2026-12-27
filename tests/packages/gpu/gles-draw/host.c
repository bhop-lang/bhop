/* Draws one triangle with two shaders into a picture, with an OpenGL ES context that has no window. */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>

enum { FRAGMENT = 0x8B30, VERTEX = 0x8B31, COMPILED = 0x8B81, LINKED = 0x8B82, TEXTURE = 0x0DE1, RGBA8 = 0x8058, RGBA = 0x1908,
       BYTES = 0x1401, FRAMEBUFFER = 0x8D40, COLOUR = 0x8CE0, WHOLE = 0x8CD5, TRIANGLES = 4 };

int draw(const char *vertex, const char *fragment, int wide, int high, uint8_t *pixels, const uint8_t *texels, const float *depths, const float *corners, int instances, int second)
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
    FIND(gl, void, Uniform4fv, (int, int, const float *), "glUniform4fv");
    FIND(gl, void, GenTextures, (int, unsigned *), "glGenTextures");
    FIND(gl, void, BindTexture, (unsigned, unsigned), "glBindTexture");
    FIND(gl, void, TexStorage, (unsigned, int, unsigned, int, int), "glTexStorage2D");
    FIND(gl, void, TexSub, (unsigned, int, int, int, int, int, unsigned, unsigned, const void *), "glTexSubImage2D");
    FIND(gl, void, TexStorage3, (unsigned, int, unsigned, int, int, int), "glTexStorage3D");
    FIND(gl, void, TexSub3, (unsigned, int, int, int, int, int, int, int, unsigned, unsigned, const void *), "glTexSubImage3D");
    FIND(gl, void, TexParameter, (unsigned, unsigned, int), "glTexParameteri");
    FIND(gl, void, ActiveTexture, (unsigned), "glActiveTexture");
    FIND(gl, void, GenBuffers, (int, unsigned *), "glGenBuffers");
    FIND(gl, void, BindBuffer, (unsigned, unsigned), "glBindBuffer");
    FIND(gl, void, BufferData, (unsigned, ptrdiff_t, const void *, unsigned), "glBufferData");
    FIND(gl, void, EnableAttribute, (unsigned), "glEnableVertexAttribArray");
    FIND(gl, void, Attribute, (unsigned, int, unsigned, unsigned char, int, const void *), "glVertexAttribPointer");
    FIND(gl, void, GenFramebuffers, (int, unsigned *), "glGenFramebuffers");
    FIND(gl, void, BindFramebuffer, (unsigned, unsigned), "glBindFramebuffer");
    FIND(gl, void, FramebufferTexture, (unsigned, unsigned, unsigned, unsigned, int), "glFramebufferTexture2D");
    FIND(gl, unsigned, CheckFramebuffer, (unsigned), "glCheckFramebufferStatus");
    FIND(gl, void, GenVertexArrays, (int, unsigned *), "glGenVertexArrays");
    FIND(gl, void, BindVertexArray, (unsigned), "glBindVertexArray");
    FIND(gl, void, Viewport, (int, int, int, int), "glViewport");
    FIND(gl, void, ClearColor, (float, float, float, float), "glClearColor");
    FIND(gl, void, Clear, (unsigned), "glClear");
    FIND(gl, void, DrawArrays, (unsigned, int, int), "glDrawArrays");
    FIND(gl, void, DrawInstances, (unsigned, int, int, int), "glDrawArraysInstanced");
    FIND(gl, void, DrawBuffers, (int, const unsigned *), "glDrawBuffers");
    FIND(gl, void, ReadBuffer, (unsigned), "glReadBuffer");
    FIND(gl, void, UniformMatrix, (int, int, unsigned char, const float *), "glUniformMatrix4fv");
    FIND(gl, void, ReadPixels, (int, int, int, int, unsigned, unsigned, void *), "glReadPixels");
    FIND(gl, void, TexStorageSamples, (unsigned, int, unsigned, int, int, unsigned char), "glTexStorage2DMultisample");
    FIND(gl, void, SampleMask, (unsigned, unsigned), "glSampleMaski");
    FIND(gl, void, Enable, (unsigned), "glEnable");
    FIND(gl, void, Disable, (unsigned), "glDisable");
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
    const float view[16] = { 2.0f / 64, 0, 0, 0, 0, 2.0f / 48, 0, 0, 0, 0, 0, 0, -1, -1, 0, 1 };
    UniformMatrix(Uniform(program, "u_view"), 1, 0, view);
    float tints[20];
    for (int i = 0; i < 5; i++) { tints[i * 4] = 0.2f * (float)i; tints[i * 4 + 1] = 1; tints[i * 4 + 2] = 0.5f; tints[i * 4 + 3] = 1 - 0.1f * (float)i; }
    Uniform4fv(Uniform(program, "u_tints[0]"), 5, tints);
    static const char *const names[4] = { "u_flat_one", "u_layers", "u_block", "u_depth" };
    static const unsigned kinds[4] = { TEXTURE, 0x8C1A, 0x806F, TEXTURE };
    for (int i = 0; i < 4; i++) {
        unsigned t;
        GenTextures(1, &t);
        ActiveTexture(0x84C0u + (unsigned)i);
        BindTexture(kinds[i], t);
        if (i == 0) { TexStorage(TEXTURE, 1, RGBA8, 8, 4); TexSub(TEXTURE, 0, 0, 0, 8, 4, RGBA, BYTES, texels); }
        else if (i == 3) { TexStorage(TEXTURE, 1, 0x8CAC, 8, 4); TexSub(TEXTURE, 0, 0, 0, 8, 4, 0x1902, 0x1406, depths); }
        else { TexStorage3(kinds[i], 1, RGBA8, 8, 4, 2); TexSub3(kinds[i], 0, 0, 0, 0, 8, 4, 2, RGBA, BYTES, texels); }
        TexParameter(kinds[i], 0x2801, 0x2601); /* linear */
        TexParameter(kinds[i], 0x2800, 0x2601);
        for (unsigned way = 0; way < 2; way++) TexParameter(kinds[i], 0x2802 + way, 0x2901); /* repeat */
        TexParameter(kinds[i], 0x8072, 0x2901);
        if (i == 3) { TexParameter(TEXTURE, 0x884C, 0x884E); TexParameter(TEXTURE, 0x884D, 0x0203); } /* compare, <= */
        Uniform1i(Uniform(program, names[i]), i);
    }
    if (Uniform(program, "u_many") >= 0) { /* each of four samples gets its own picture, through the sample mask */
        const char *texts[2] = {
            "#version 310 es\nvoid main() { gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0); }\n",
            "#version 310 es\nprecision highp float;\nuniform float u_k;\nlayout(location = 0) out vec4 o;\n"
            "void main() { o = vec4(floor(gl_FragCoord.xy) / vec2(8.0, 4.0), u_k / 4.0, 1.0 - u_k / 8.0); }\n" };
        unsigned fill = CreateProgram(), many, into, none;
        for (int i = 0; i < 2; i++) {
            unsigned shader = CreateShader(i ? FRAGMENT : VERTEX);
            ShaderSource(shader, 1, &texts[i], NULL);
            CompileShader(shader);
            AttachShader(fill, shader);
        }
        LinkProgram(fill);
        GetProgramiv(fill, LINKED, &fine);
        if (!fine) return 3;
        ActiveTexture(0x84C5);
        GenTextures(1, &many);
        BindTexture(0x9100, many); /* TEXTURE_2D_MULTISAMPLE */
        TexStorageSamples(0x9100, 4, RGBA8, 8, 4, 1);
        GenFramebuffers(1, &into);
        BindFramebuffer(FRAMEBUFFER, into);
        FramebufferTexture(FRAMEBUFFER, COLOUR, 0x9100, many, 0);
        if (CheckFramebuffer(FRAMEBUFFER) != WHOLE) return 4;
        GenVertexArrays(1, &none);
        BindVertexArray(none);
        Viewport(0, 0, 8, 4);
        UseProgram(fill);
        Enable(0x8E51); /* SAMPLE_MASK */
        for (int k = 0; k < 4; k++) { SampleMask(0, 1u << k); Uniform1f(Uniform(fill, "u_k"), (float)k); DrawArrays(TRIANGLES, 0, 3); }
        Disable(0x8E51);
        UseProgram(program);
        Uniform1i(Uniform(program, "u_many"), 5);
    }
    ActiveTexture(0x84C4);
    GenTextures(1, &picture);
    BindTexture(TEXTURE, picture);
    TexStorage(TEXTURE, 1, RGBA8, wide, high);
    GenFramebuffers(1, &frame);
    BindFramebuffer(FRAMEBUFFER, frame);
    FramebufferTexture(FRAMEBUFFER, COLOUR, TEXTURE, picture, 0);
    if (instances) {
        static const unsigned both[2] = { COLOUR, COLOUR + 1 };
        unsigned other;
        GenTextures(1, &other);
        BindTexture(TEXTURE, other);
        TexStorage(TEXTURE, 1, 0x8229, wide, high); /* R8 */
        FramebufferTexture(FRAMEBUFFER, COLOUR + 1, TEXTURE, other, 0);
        DrawBuffers(2, both);
        if (second) ReadBuffer(COLOUR + 1);
    }
    if (CheckFramebuffer(FRAMEBUFFER) != WHOLE) return 77;
    GenVertexArrays(1, &array);
    BindVertexArray(array);
    unsigned buffer;
    GenBuffers(1, &buffer);
    BindBuffer(0x8892, buffer);
    BufferData(0x8892, 21 * 4, corners, 0x88E4);
    static const int sizes[3] = { 2, 2, 3 }, starts[3] = { 0, 8, 16 };
    for (unsigned i = 0; i < 3; i++) { EnableAttribute(i); Attribute(i, sizes[i], 0x1406, 0, 28, (const char *)0 + starts[i]); }
    Viewport(0, 0, wide, high);
    ClearColor(0, 0, 0, 0);
    Clear(0x4000);
    if (instances) DrawInstances(5, 0, 4, instances); else DrawArrays(TRIANGLES, 0, 3);
    ReadPixels(0, 0, wide, high, RGBA, BYTES, pixels);
    return 0;
}
