/*
 * Copyright 2026 Garnet Contributors
 *
 * SPDX-License-Identifier: MIT
 */

/* Standalone OpenGL 4.6 Core self-test over Mesa Zink EGL.
 * Modes:
 *   --offscreen  Surfaceless or pbuffer EGL context (default)
 *   --onscreen   Native macOS NSWindow + CAMetalLayer EGL window surface
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <ctype.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Minimal Khronos EGL / OpenGL 4.6 definitions so this builds without external
 * SDK headers on macOS or Linux.
 */
typedef int32_t EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLContext;
typedef void *EGLSurface;
typedef void *EGLNativeDisplayType;
typedef void *EGLNativeWindowType;
typedef intptr_t EGLAttrib;

#define EGL_FALSE 0
#define EGL_TRUE 1
#define EGL_DEFAULT_DISPLAY ((EGLNativeDisplayType)0)
#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_NONE 0x3038
#define EGL_RED_SIZE 0x3024
#define EGL_GREEN_SIZE 0x3023
#define EGL_BLUE_SIZE 0x3022
#define EGL_ALPHA_SIZE 0x3021
#define EGL_DEPTH_SIZE 0x3025
#define EGL_SURFACE_TYPE 0x3033
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_PBUFFER_BIT 0x0001
#define EGL_WINDOW_BIT 0x0004
#define EGL_OPENGL_BIT 0x0008
#define EGL_OPENGL_API 0x30A2
#define EGL_WIDTH 0x3057
#define EGL_HEIGHT 0x3056
#define EGL_CONTEXT_MAJOR_VERSION 0x3098
#define EGL_CONTEXT_MINOR_VERSION 0x30FB
#define EGL_CONTEXT_OPENGL_PROFILE_MASK 0x30FD
#define EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT 0x00000001
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef unsigned char GLubyte;
typedef char GLchar;
typedef float GLfloat;
typedef unsigned int GLbitfield;
typedef ptrdiff_t GLintptr;
typedef ptrdiff_t GLsizeiptr;

#define GL_NO_ERROR 0
#define GL_POINTS 0x0000
#define GL_COLOR_BUFFER_BIT 0x00004000
#define GL_RGBA 0x1908
#define GL_UNSIGNED_BYTE 0x1401
#define GL_VENDOR 0x1F00
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
#define GL_SHADING_LANGUAGE_VERSION 0x8B8C
#define GL_MAJOR_VERSION 0x821B
#define GL_MINOR_VERSION 0x821C
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_GEOMETRY_SHADER 0x8DD9
#define GL_COMPUTE_SHADER 0x91B9
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#define GL_DYNAMIC_COPY 0x88EA
#define GL_SHADER_STORAGE_BARRIER_BIT 0x00002000
#define GL_BUFFER_UPDATE_BARRIER_BIT 0x00000200
#define GL_FRAMEBUFFER 0x8D40
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_RENDERBUFFER 0x8D41
#define GL_RGBA8 0x8058

typedef void (*generic_proc_fn)(void);
typedef EGLDisplay (*pfn_eglGetDisplay)(EGLNativeDisplayType);
typedef EGLDisplay (*pfn_eglGetPlatformDisplay)(EGLenum, void *, const EGLAttrib *);
typedef EGLBoolean (*pfn_eglInitialize)(EGLDisplay, EGLint *, EGLint *);
typedef EGLBoolean (*pfn_eglTerminate)(EGLDisplay);
typedef EGLBoolean (*pfn_eglBindAPI)(EGLenum);
typedef EGLBoolean (*pfn_eglChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
typedef EGLContext (*pfn_eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
typedef EGLBoolean (*pfn_eglDestroyContext)(EGLDisplay, EGLContext);
typedef EGLSurface (*pfn_eglCreatePbufferSurface)(EGLDisplay, EGLConfig, const EGLint *);
typedef EGLSurface (*pfn_eglCreateWindowSurface)(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint *);
typedef EGLBoolean (*pfn_eglDestroySurface)(EGLDisplay, EGLSurface);
typedef EGLBoolean (*pfn_eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
typedef EGLBoolean (*pfn_eglSwapBuffers)(EGLDisplay, EGLSurface);
typedef EGLBoolean (*pfn_eglSwapInterval)(EGLDisplay, EGLint);
typedef EGLint (*pfn_eglGetError)(void);
typedef generic_proc_fn (*pfn_eglGetProcAddress)(const char *);

typedef GLenum (*pfn_glGetError)(void);
typedef const GLubyte *(*pfn_glGetString)(GLenum);
typedef void (*pfn_glGetIntegerv)(GLenum, GLint *);
typedef GLuint (*pfn_glCreateShader)(GLenum);
typedef void (*pfn_glShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
typedef void (*pfn_glCompileShader)(GLuint);
typedef void (*pfn_glGetShaderiv)(GLuint, GLenum, GLint *);
typedef void (*pfn_glGetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
typedef void (*pfn_glDeleteShader)(GLuint);
typedef GLuint (*pfn_glCreateProgram)(void);
typedef void (*pfn_glAttachShader)(GLuint, GLuint);
typedef void (*pfn_glLinkProgram)(GLuint);
typedef void (*pfn_glGetProgramiv)(GLuint, GLenum, GLint *);
typedef void (*pfn_glGetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
typedef void (*pfn_glUseProgram)(GLuint);
typedef void (*pfn_glDeleteProgram)(GLuint);
typedef void (*pfn_glGenBuffers)(GLsizei, GLuint *);
typedef void (*pfn_glDeleteBuffers)(GLsizei, const GLuint *);
typedef void (*pfn_glBindBuffer)(GLenum, GLuint);
typedef void (*pfn_glBindBufferBase)(GLenum, GLuint, GLuint);
typedef void (*pfn_glBufferData)(GLenum, GLsizeiptr, const void *, GLenum);
typedef void (*pfn_glGetBufferSubData)(GLenum, GLintptr, GLsizeiptr, void *);
typedef void (*pfn_glDispatchCompute)(GLuint, GLuint, GLuint);
typedef void (*pfn_glMemoryBarrier)(GLbitfield);
typedef void (*pfn_glGenVertexArrays)(GLsizei, GLuint *);
typedef void (*pfn_glDeleteVertexArrays)(GLsizei, const GLuint *);
typedef void (*pfn_glBindVertexArray)(GLuint);
typedef void (*pfn_glGenFramebuffers)(GLsizei, GLuint *);
typedef void (*pfn_glDeleteFramebuffers)(GLsizei, const GLuint *);
typedef void (*pfn_glBindFramebuffer)(GLenum, GLuint);
typedef GLenum (*pfn_glCheckFramebufferStatus)(GLenum);
typedef void (*pfn_glGenRenderbuffers)(GLsizei, GLuint *);
typedef void (*pfn_glDeleteRenderbuffers)(GLsizei, const GLuint *);
typedef void (*pfn_glBindRenderbuffer)(GLenum, GLuint);
typedef void (*pfn_glRenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei);
typedef void (*pfn_glFramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint);
typedef void (*pfn_glViewport)(GLint, GLint, GLsizei, GLsizei);
typedef void (*pfn_glClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (*pfn_glClear)(GLbitfield);
typedef void (*pfn_glDrawArrays)(GLenum, GLint, GLsizei);
typedef void (*pfn_glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
typedef void (*pfn_glFinish)(void);

typedef struct egl_api {
    void *handle;
    pfn_eglGetDisplay GetDisplay;
    pfn_eglGetPlatformDisplay GetPlatformDisplay;
    pfn_eglInitialize Initialize;
    pfn_eglTerminate Terminate;
    pfn_eglBindAPI BindAPI;
    pfn_eglChooseConfig ChooseConfig;
    pfn_eglCreateContext CreateContext;
    pfn_eglDestroyContext DestroyContext;
    pfn_eglCreatePbufferSurface CreatePbufferSurface;
    pfn_eglCreateWindowSurface CreateWindowSurface;
    pfn_eglDestroySurface DestroySurface;
    pfn_eglMakeCurrent MakeCurrent;
    pfn_eglSwapBuffers SwapBuffers;
    pfn_eglSwapInterval SwapInterval;
    pfn_eglGetError GetError;
    pfn_eglGetProcAddress GetProcAddress;
} egl_api;

typedef struct gl_api {
    pfn_glGetError GetError;
    pfn_glGetString GetString;
    pfn_glGetIntegerv GetIntegerv;
    pfn_glCreateShader CreateShader;
    pfn_glShaderSource ShaderSource;
    pfn_glCompileShader CompileShader;
    pfn_glGetShaderiv GetShaderiv;
    pfn_glGetShaderInfoLog GetShaderInfoLog;
    pfn_glDeleteShader DeleteShader;
    pfn_glCreateProgram CreateProgram;
    pfn_glAttachShader AttachShader;
    pfn_glLinkProgram LinkProgram;
    pfn_glGetProgramiv GetProgramiv;
    pfn_glGetProgramInfoLog GetProgramInfoLog;
    pfn_glUseProgram UseProgram;
    pfn_glDeleteProgram DeleteProgram;
    pfn_glGenBuffers GenBuffers;
    pfn_glDeleteBuffers DeleteBuffers;
    pfn_glBindBuffer BindBuffer;
    pfn_glBindBufferBase BindBufferBase;
    pfn_glBufferData BufferData;
    pfn_glGetBufferSubData GetBufferSubData;
    pfn_glDispatchCompute DispatchCompute;
    pfn_glMemoryBarrier MemoryBarrier;
    pfn_glGenVertexArrays GenVertexArrays;
    pfn_glDeleteVertexArrays DeleteVertexArrays;
    pfn_glBindVertexArray BindVertexArray;
    pfn_glGenFramebuffers GenFramebuffers;
    pfn_glDeleteFramebuffers DeleteFramebuffers;
    pfn_glBindFramebuffer BindFramebuffer;
    pfn_glCheckFramebufferStatus CheckFramebufferStatus;
    pfn_glGenRenderbuffers GenRenderbuffers;
    pfn_glDeleteRenderbuffers DeleteRenderbuffers;
    pfn_glBindRenderbuffer BindRenderbuffer;
    pfn_glRenderbufferStorage RenderbufferStorage;
    pfn_glFramebufferRenderbuffer FramebufferRenderbuffer;
    pfn_glViewport Viewport;
    pfn_glClearColor ClearColor;
    pfn_glClear Clear;
    pfn_glDrawArrays DrawArrays;
    pfn_glReadPixels ReadPixels;
    pfn_glFinish Finish;
} gl_api;

#ifdef __APPLE__
typedef struct garnet_macos_window garnet_macos_window;
extern garnet_macos_window *garnet_macos_window_create(int width, int height);
extern void *garnet_macos_window_layer(garnet_macos_window *win);
extern void garnet_macos_window_pump(garnet_macos_window *win);
extern void garnet_macos_window_destroy(garnet_macos_window *win);
#endif

static bool
contains_ascii_ci(const char *haystack, const char *needle)
{
    if (!haystack || !needle || needle[0] == '\0')
        return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p != '\0'; p++) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen)
            return true;
    }
    return false;
}

static bool
load_egl(egl_api *egl, const char *explicit_lib)
{
    const char *candidates[5];
    size_t n = 0;
    if (explicit_lib && explicit_lib[0] != '\0')
        candidates[n++] = explicit_lib;
#ifdef __APPLE__
    candidates[n++] = "@loader_path/libEGL.1.dylib";
    candidates[n++] = "/Library/Vulkan/gl/libEGL.1.dylib";
    candidates[n++] = "libEGL.1.dylib";
#else
    candidates[n++] = "libEGL.so.1";
    candidates[n++] = "libEGL.so";
#endif

    for (size_t i = 0; i < n; i++) {
        egl->handle = dlopen(candidates[i], RTLD_LAZY | RTLD_LOCAL);
        if (egl->handle)
            break;
    }
    if (!egl->handle) {
        fprintf(stderr, "garnet-gl-test: failed to load libEGL: %s\n", dlerror());
        return false;
    }

#define LOAD_EGL_SYM(field, name)                                         \
    do {                                                                  \
        egl->field = (pfn_##name)(uintptr_t)dlsym(egl->handle, #name);    \
        if (!egl->field) {                                                \
            fprintf(stderr, "garnet-gl-test: missing EGL symbol %s\n",    \
                    #name);                                               \
            return false;                                                 \
        }                                                                 \
    } while (0)

    LOAD_EGL_SYM(GetDisplay, eglGetDisplay);
    egl->GetPlatformDisplay =
        (pfn_eglGetPlatformDisplay)(uintptr_t)dlsym(egl->handle, "eglGetPlatformDisplay");
    LOAD_EGL_SYM(Initialize, eglInitialize);
    LOAD_EGL_SYM(Terminate, eglTerminate);
    LOAD_EGL_SYM(BindAPI, eglBindAPI);
    LOAD_EGL_SYM(ChooseConfig, eglChooseConfig);
    LOAD_EGL_SYM(CreateContext, eglCreateContext);
    LOAD_EGL_SYM(DestroyContext, eglDestroyContext);
    LOAD_EGL_SYM(CreatePbufferSurface, eglCreatePbufferSurface);
    LOAD_EGL_SYM(CreateWindowSurface, eglCreateWindowSurface);
    LOAD_EGL_SYM(DestroySurface, eglDestroySurface);
    LOAD_EGL_SYM(MakeCurrent, eglMakeCurrent);
    LOAD_EGL_SYM(SwapBuffers, eglSwapBuffers);
    LOAD_EGL_SYM(SwapInterval, eglSwapInterval);
    LOAD_EGL_SYM(GetError, eglGetError);
    LOAD_EGL_SYM(GetProcAddress, eglGetProcAddress);
#undef LOAD_EGL_SYM
    return true;
}

static bool
load_gl(gl_api *gl, pfn_eglGetProcAddress gpa)
{
#define LOAD_GL_SYM(field, name)                                     \
    do {                                                             \
        gl->field = (pfn_##name)(uintptr_t)gpa(#name);               \
        if (!gl->field) {                                            \
            fprintf(stderr, "garnet-gl-test: missing GL symbol %s\n",\
                    #name);                                          \
            return false;                                            \
        }                                                            \
    } while (0)

    LOAD_GL_SYM(GetError, glGetError);
    LOAD_GL_SYM(GetString, glGetString);
    LOAD_GL_SYM(GetIntegerv, glGetIntegerv);
    LOAD_GL_SYM(CreateShader, glCreateShader);
    LOAD_GL_SYM(ShaderSource, glShaderSource);
    LOAD_GL_SYM(CompileShader, glCompileShader);
    LOAD_GL_SYM(GetShaderiv, glGetShaderiv);
    LOAD_GL_SYM(GetShaderInfoLog, glGetShaderInfoLog);
    LOAD_GL_SYM(DeleteShader, glDeleteShader);
    LOAD_GL_SYM(CreateProgram, glCreateProgram);
    LOAD_GL_SYM(AttachShader, glAttachShader);
    LOAD_GL_SYM(LinkProgram, glLinkProgram);
    LOAD_GL_SYM(GetProgramiv, glGetProgramiv);
    LOAD_GL_SYM(GetProgramInfoLog, glGetProgramInfoLog);
    LOAD_GL_SYM(UseProgram, glUseProgram);
    LOAD_GL_SYM(DeleteProgram, glDeleteProgram);
    LOAD_GL_SYM(GenBuffers, glGenBuffers);
    LOAD_GL_SYM(DeleteBuffers, glDeleteBuffers);
    LOAD_GL_SYM(BindBuffer, glBindBuffer);
    LOAD_GL_SYM(BindBufferBase, glBindBufferBase);
    LOAD_GL_SYM(BufferData, glBufferData);
    LOAD_GL_SYM(GetBufferSubData, glGetBufferSubData);
    LOAD_GL_SYM(DispatchCompute, glDispatchCompute);
    LOAD_GL_SYM(MemoryBarrier, glMemoryBarrier);
    LOAD_GL_SYM(GenVertexArrays, glGenVertexArrays);
    LOAD_GL_SYM(DeleteVertexArrays, glDeleteVertexArrays);
    LOAD_GL_SYM(BindVertexArray, glBindVertexArray);
    LOAD_GL_SYM(GenFramebuffers, glGenFramebuffers);
    LOAD_GL_SYM(DeleteFramebuffers, glDeleteFramebuffers);
    LOAD_GL_SYM(BindFramebuffer, glBindFramebuffer);
    LOAD_GL_SYM(CheckFramebufferStatus, glCheckFramebufferStatus);
    LOAD_GL_SYM(GenRenderbuffers, glGenRenderbuffers);
    LOAD_GL_SYM(DeleteRenderbuffers, glDeleteRenderbuffers);
    LOAD_GL_SYM(BindRenderbuffer, glBindRenderbuffer);
    LOAD_GL_SYM(RenderbufferStorage, glRenderbufferStorage);
    LOAD_GL_SYM(FramebufferRenderbuffer, glFramebufferRenderbuffer);
    LOAD_GL_SYM(Viewport, glViewport);
    LOAD_GL_SYM(ClearColor, glClearColor);
    LOAD_GL_SYM(Clear, glClear);
    LOAD_GL_SYM(DrawArrays, glDrawArrays);
    LOAD_GL_SYM(ReadPixels, glReadPixels);
    LOAD_GL_SYM(Finish, glFinish);
#undef LOAD_GL_SYM
    return true;
}

static GLuint
compile_shader(const gl_api *gl, GLenum stage, const char *src)
{
    GLuint shader = gl->CreateShader(stage);
    if (!shader)
        return 0;
    gl->ShaderSource(shader, 1, &src, NULL);
    gl->CompileShader(shader);
    GLint ok = 0;
    gl->GetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        GLsizei len = 0;
        gl->GetShaderInfoLog(shader, (GLsizei)sizeof(log), &len, log);
        fprintf(stderr, "garnet-gl-test: shader compile failed (stage=0x%x): %s\n",
                stage, log);
        gl->DeleteShader(shader);
        return 0;
    }
    return shader;
}

static bool
run_compute_ssbo_test(const gl_api *gl)
{
    static const char *cs_src =
        "#version 430 core\n"
        "layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;\n"
        "layout(std430, binding = 0) buffer OutBuf {\n"
        "    uint values[];\n"
        "};\n"
        "void main() {\n"
        "    uint idx = gl_GlobalInvocationID.x;\n"
        "    values[idx] = (idx * 2654435761u) ^ 0xA5A55A5Au;\n"
        "}\n";

    enum { COUNT = 256 };
    GLuint cs = compile_shader(gl, GL_COMPUTE_SHADER, cs_src);
    if (!cs)
        return false;

    GLuint prog = gl->CreateProgram();
    gl->AttachShader(prog, cs);
    gl->LinkProgram(prog);
    gl->DeleteShader(cs);

    GLint ok = 0;
    gl->GetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        GLsizei len = 0;
        gl->GetProgramInfoLog(prog, (GLsizei)sizeof(log), &len, log);
        fprintf(stderr, "garnet-gl-test: compute program link failed: %s\n", log);
        gl->DeleteProgram(prog);
        return false;
    }

    uint32_t init_data[COUNT];
    uint32_t readback[COUNT];
    for (uint32_t i = 0; i < COUNT; i++) {
        init_data[i] = 0xDEADBEEFu;
        readback[i] = 0u;
    }

    GLuint ssbo = 0;
    gl->GenBuffers(1, &ssbo);
    gl->BindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
    gl->BufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)sizeof(init_data),
                   init_data, GL_DYNAMIC_COPY);
    gl->BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);

    gl->UseProgram(prog);
    gl->DispatchCompute(COUNT / 64u, 1u, 1u);
    gl->MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    gl->Finish();
    gl->GetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                         (GLsizeiptr)sizeof(readback), readback);

    gl->BindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
    gl->DeleteBuffers(1, &ssbo);
    gl->UseProgram(0);
    gl->DeleteProgram(prog);

    GLenum err = gl->GetError();
    if (err != GL_NO_ERROR) {
        fprintf(stderr, "garnet-gl-test: compute SSBO GL error 0x%x\n", err);
        return false;
    }

    for (uint32_t i = 0; i < COUNT; i++) {
        uint32_t expected = (i * 2654435761u) ^ 0xA5A55A5Au;
        if (readback[i] != expected) {
            fprintf(stderr,
                    "garnet-gl-test: SSBO mismatch at [%u]: got=0x%08x expected=0x%08x\n",
                    i, readback[i], expected);
            return false;
        }
    }

    return true;
}

static bool
run_geometry_shader_test(const gl_api *gl, bool draw_to_default_fb,
                         int fb_w, int fb_h)
{
    static const char *vs_src =
        "#version 450 core\n"
        "void main() {\n"
        "    gl_Position = vec4(0.0, 0.0, 0.0, 1.0);\n"
        "}\n";

    static const char *gs_src =
        "#version 450 core\n"
        "layout(points) in;\n"
        "layout(triangle_strip, max_vertices = 3) out;\n"
        "layout(location = 0) out vec4 gs_color;\n"
        "void main() {\n"
        "    vec4 col = vec4(64.0/255.0, 128.0/255.0, 191.0/255.0, 1.0);\n"
        "    gs_color = col; gl_Position = vec4(-1.0, -1.0, 0.0, 1.0); EmitVertex();\n"
        "    gs_color = col; gl_Position = vec4( 3.0, -1.0, 0.0, 1.0); EmitVertex();\n"
        "    gs_color = col; gl_Position = vec4(-1.0,  3.0, 0.0, 1.0); EmitVertex();\n"
        "    EndPrimitive();\n"
        "}\n";

    static const char *fs_src =
        "#version 450 core\n"
        "layout(location = 0) in vec4 gs_color;\n"
        "layout(location = 0) out vec4 frag_color;\n"
        "void main() {\n"
        "    frag_color = gs_color;\n"
        "}\n";

    GLuint vs = compile_shader(gl, GL_VERTEX_SHADER, vs_src);
    GLuint gs = compile_shader(gl, GL_GEOMETRY_SHADER, gs_src);
    GLuint fs = compile_shader(gl, GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !gs || !fs) {
        if (vs) gl->DeleteShader(vs);
        if (gs) gl->DeleteShader(gs);
        if (fs) gl->DeleteShader(fs);
        return false;
    }

    GLuint prog = gl->CreateProgram();
    gl->AttachShader(prog, vs);
    gl->AttachShader(prog, gs);
    gl->AttachShader(prog, fs);
    gl->LinkProgram(prog);
    gl->DeleteShader(vs);
    gl->DeleteShader(gs);
    gl->DeleteShader(fs);

    GLint ok = 0;
    gl->GetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        GLsizei len = 0;
        gl->GetProgramInfoLog(prog, (GLsizei)sizeof(log), &len, log);
        fprintf(stderr, "garnet-gl-test: geometry program link failed: %s\n", log);
        gl->DeleteProgram(prog);
        return false;
    }

    GLuint fbo = 0;
    GLuint rbo = 0;
    int w = draw_to_default_fb ? fb_w : 64;
    int h = draw_to_default_fb ? fb_h : 64;

    if (!draw_to_default_fb) {
        gl->GenFramebuffers(1, &fbo);
        gl->GenRenderbuffers(1, &rbo);
        gl->BindFramebuffer(GL_FRAMEBUFFER, fbo);
        gl->BindRenderbuffer(GL_RENDERBUFFER, rbo);
        gl->RenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
        gl->FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                    GL_RENDERBUFFER, rbo);
        if (gl->CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            fprintf(stderr, "garnet-gl-test: incomplete offscreen FBO\n");
            gl->DeleteRenderbuffers(1, &rbo);
            gl->DeleteFramebuffers(1, &fbo);
            gl->DeleteProgram(prog);
            return false;
        }
    } else {
        gl->BindFramebuffer(GL_FRAMEBUFFER, 0);
    }

    GLuint vao = 0;
    gl->GenVertexArrays(1, &vao);
    gl->BindVertexArray(vao);

    gl->Viewport(0, 0, w, h);
    gl->ClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    gl->Clear(GL_COLOR_BUFFER_BIT);

    gl->UseProgram(prog);
    gl->DrawArrays(GL_POINTS, 0, 1);
    gl->Finish();

    uint8_t pixel[4] = {0, 0, 0, 0};
    gl->ReadPixels(w / 2, h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);

    gl->BindVertexArray(0);
    gl->DeleteVertexArrays(1, &vao);
    gl->UseProgram(0);
    gl->DeleteProgram(prog);
    if (!draw_to_default_fb) {
        gl->BindFramebuffer(GL_FRAMEBUFFER, 0);
        gl->DeleteRenderbuffers(1, &rbo);
        gl->DeleteFramebuffers(1, &fbo);
    }

    GLenum err = gl->GetError();
    if (err != GL_NO_ERROR) {
        fprintf(stderr, "garnet-gl-test: geometry shader GL error 0x%x\n", err);
        return false;
    }

    int dr = abs((int)pixel[0] - 64);
    int dg = abs((int)pixel[1] - 128);
    int db = abs((int)pixel[2] - 191);
    if (dr > 1 || dg > 1 || db > 1) {
        fprintf(stderr,
                "garnet-gl-test: geometry shader pixel mismatch: got=(%u,%u,%u,%u) expected=(64,128,191,255)\n",
                pixel[0], pixel[1], pixel[2], pixel[3]);
        return false;
    }

    return true;
}

static void
usage(const char *argv0)
{
    fprintf(stderr,
            "Usage: %s [--offscreen | --onscreen] [--egl-lib PATH] [--frames N]\n",
            argv0);
}

int
main(int argc, char **argv)
{
    bool onscreen = false;
    const char *egl_lib = NULL;
    int swap_frames = 3;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--offscreen") == 0) {
            onscreen = false;
        } else if (strcmp(argv[i], "--onscreen") == 0) {
            onscreen = true;
        } else if (strcmp(argv[i], "--egl-lib") == 0 && i + 1 < argc) {
            egl_lib = argv[++i];
        } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            swap_frames = atoi(argv[++i]);
            if (swap_frames < 1)
                swap_frames = 1;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    egl_api egl;
    memset(&egl, 0, sizeof(egl));
    if (!load_egl(&egl, egl_lib))
        return 1;

    EGLDisplay dpy = EGL_NO_DISPLAY;
    bool using_surfaceless = false;
    if (!onscreen && egl.GetPlatformDisplay) {
        dpy = egl.GetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
        if (dpy != EGL_NO_DISPLAY)
            using_surfaceless = true;
    }
    if (dpy == EGL_NO_DISPLAY) {
        dpy = egl.GetDisplay(EGL_DEFAULT_DISPLAY);
        using_surfaceless = false;
    }
    if (dpy == EGL_NO_DISPLAY) {
        fprintf(stderr, "garnet-gl-test: eglGetDisplay failed\n");
        return 1;
    }

    EGLint egl_major = 0, egl_minor = 0;
    if (!egl.Initialize(dpy, &egl_major, &egl_minor)) {
        if (using_surfaceless) {
            dpy = egl.GetDisplay(EGL_DEFAULT_DISPLAY);
            using_surfaceless = false;
            if (dpy == EGL_NO_DISPLAY || !egl.Initialize(dpy, &egl_major, &egl_minor)) {
                fprintf(stderr, "garnet-gl-test: eglInitialize failed (0x%x)\n",
                        egl.GetError());
                return 1;
            }
        } else {
            fprintf(stderr, "garnet-gl-test: eglInitialize failed (0x%x)\n",
                    egl.GetError());
            return 1;
        }
    }

    if (!egl.BindAPI(EGL_OPENGL_API)) {
        fprintf(stderr, "garnet-gl-test: eglBindAPI(EGL_OPENGL_API) failed (0x%x)\n",
                egl.GetError());
        egl.Terminate(dpy);
        return 1;
    }

    const EGLint cfg_attribs[] = {
        EGL_SURFACE_TYPE, onscreen ? EGL_WINDOW_BIT : EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };

    EGLConfig config = NULL;
    EGLint num_configs = 0;
    if (!egl.ChooseConfig(dpy, cfg_attribs, &config, 1, &num_configs) || num_configs < 1) {
        fprintf(stderr, "garnet-gl-test: eglChooseConfig failed (num=%d, err=0x%x)\n",
                num_configs, egl.GetError());
        egl.Terminate(dpy);
        return 1;
    }

    const EGLint ctx_attribs[] = {
        EGL_CONTEXT_MAJOR_VERSION, 4,
        EGL_CONTEXT_MINOR_VERSION, 6,
        EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
        EGL_NONE,
    };

    EGLContext ctx = egl.CreateContext(dpy, config, EGL_NO_CONTEXT, ctx_attribs);
    if (ctx == EGL_NO_CONTEXT) {
        fprintf(stderr, "garnet-gl-test: eglCreateContext(GL 4.6 Core) failed (0x%x)\n",
                egl.GetError());
        egl.Terminate(dpy);
        return 1;
    }

    EGLSurface surf = EGL_NO_SURFACE;
    int win_w = 256;
    int win_h = 256;
#ifdef __APPLE__
    garnet_macos_window *win = NULL;
#endif

    if (onscreen) {
#ifdef __APPLE__
        win = garnet_macos_window_create(win_w, win_h);
        if (!win) {
            fprintf(stderr, "garnet-gl-test: failed to create NSWindow/CAMetalLayer\n");
            egl.DestroyContext(dpy, ctx);
            egl.Terminate(dpy);
            return 1;
        }
        surf = egl.CreateWindowSurface(dpy, config, garnet_macos_window_layer(win), NULL);
        if (surf == EGL_NO_SURFACE) {
            fprintf(stderr, "garnet-gl-test: eglCreateWindowSurface failed (0x%x)\n",
                    egl.GetError());
            garnet_macos_window_destroy(win);
            egl.DestroyContext(dpy, ctx);
            egl.Terminate(dpy);
            return 1;
        }
#else
        fprintf(stderr, "garnet-gl-test: --onscreen requires macOS Cocoa/CAMetalLayer\n");
        egl.DestroyContext(dpy, ctx);
        egl.Terminate(dpy);
        return 1;
#endif
    } else if (!using_surfaceless) {
        const EGLint pb_attribs[] = {
            EGL_WIDTH, win_w,
            EGL_HEIGHT, win_h,
            EGL_NONE,
        };
        surf = egl.CreatePbufferSurface(dpy, config, pb_attribs);
        if (surf == EGL_NO_SURFACE) {
            fprintf(stderr, "garnet-gl-test: eglCreatePbufferSurface failed (0x%x)\n",
                    egl.GetError());
            egl.DestroyContext(dpy, ctx);
            egl.Terminate(dpy);
            return 1;
        }
    }

    if (!egl.MakeCurrent(dpy, surf, surf, ctx)) {
        fprintf(stderr, "garnet-gl-test: eglMakeCurrent failed (0x%x)\n",
                egl.GetError());
        if (surf != EGL_NO_SURFACE)
            egl.DestroySurface(dpy, surf);
#ifdef __APPLE__
        if (win)
            garnet_macos_window_destroy(win);
#endif
        egl.DestroyContext(dpy, ctx);
        egl.Terminate(dpy);
        return 1;
    }

    gl_api gl;
    memset(&gl, 0, sizeof(gl));
    int status = 1;
    if (!load_gl(&gl, egl.GetProcAddress))
        goto cleanup;

    GLint gl_major = 0, gl_minor = 0;
    gl.GetIntegerv(GL_MAJOR_VERSION, &gl_major);
    gl.GetIntegerv(GL_MINOR_VERSION, &gl_minor);
    const char *version = (const char *)gl.GetString(GL_VERSION);
    const char *renderer = (const char *)gl.GetString(GL_RENDERER);
    const char *vendor = (const char *)gl.GetString(GL_VENDOR);
    const char *glsl = (const char *)gl.GetString(GL_SHADING_LANGUAGE_VERSION);

    printf("MODE=%s\n", onscreen ? "onscreen" : (using_surfaceless ? "offscreen-surfaceless" : "offscreen-pbuffer"));
    printf("EGL_VERSION=%d.%d\n", egl_major, egl_minor);
    printf("GL_VERSION=%s\n", version ? version : "(null)");
    printf("GL_MAJOR_MINOR=%d.%d\n", gl_major, gl_minor);
    printf("GL_VENDOR=%s\n", vendor ? vendor : "(null)");
    printf("GL_RENDERER=%s\n", renderer ? renderer : "(null)");
    printf("GLSL_VERSION=%s\n", glsl ? glsl : "(null)");

    if (gl_major < 4 || (gl_major == 4 && gl_minor < 6)) {
        fprintf(stderr, "garnet-gl-test: OpenGL version %d.%d < 4.6\n", gl_major, gl_minor);
        goto cleanup;
    }
    if (!contains_ascii_ci(renderer, "zink")) {
        fprintf(stderr, "garnet-gl-test: GL_RENDERER does not contain 'zink': %s\n",
                renderer ? renderer : "(null)");
        goto cleanup;
    }

    if (!run_compute_ssbo_test(&gl)) {
        printf("COMPUTE_SSBO=FAIL\n");
        goto cleanup;
    }
    printf("COMPUTE_SSBO=PASS\n");

    if (!run_geometry_shader_test(&gl, onscreen, win_w, win_h)) {
        printf("GEOMETRY_SHADER=FAIL\n");
        goto cleanup;
    }
    printf("GEOMETRY_SHADER=PASS\n");

    if (onscreen) {
        if (!egl.SwapInterval(dpy, 1)) {
            fprintf(stderr, "garnet-gl-test: eglSwapInterval(1) failed (0x%x)\n",
                    egl.GetError());
            goto cleanup;
        }
        for (int f = 0; f < swap_frames; f++) {
            if (f == swap_frames - 1)
                egl.SwapInterval(dpy, 0);
            if (!run_geometry_shader_test(&gl, true, win_w, win_h))
                goto cleanup;
            if (!egl.SwapBuffers(dpy, surf)) {
                fprintf(stderr, "garnet-gl-test: eglSwapBuffers failed (0x%x)\n",
                        egl.GetError());
                goto cleanup;
            }
#ifdef __APPLE__
            garnet_macos_window_pump(win);
#endif
        }
        printf("ONSCREEN_PRESENT=PASS\n");
    }

    printf("RESULT=PASS\n");
    status = 0;

cleanup:
    egl.MakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (surf != EGL_NO_SURFACE)
        egl.DestroySurface(dpy, surf);
#ifdef __APPLE__
    if (win)
        garnet_macos_window_destroy(win);
#endif
    egl.DestroyContext(dpy, ctx);
    egl.Terminate(dpy);
    dlclose(egl.handle);
    return status;
}
