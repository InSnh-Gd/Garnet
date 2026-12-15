/*
 * Copyright 2026 Garnet Contributors
 *
 * SPDX-License-Identifier: MIT
 */

/* Ultra-thin OSMesaGetProcAddress shim (also packaged as GarnetZinkGLDriver)
 * for LWJGL 3 GL.java auto-detection. Routes desktop OpenGL 4.6 lookups to
 * Mesa Zink's eglGetProcAddress for whitelisted apps (opengl-routing.json v2,
 * default whitelist mode, with legacy opengl-denylist.json fallback) and falls
 * back transparently to Apple OpenGL.framework for non-whitelisted apps or
 * when GARNET_GL_ZINK=0, GARNET_GL_FALLBACK=1, or GLFW_ZINK_EGL=0 is set.
 */

#include "garnet_gl_denylist.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if !defined(GARNET_GLZINK_TEST_EXPORTS) && defined(__APPLE__)
#include <dlfcn.h>
#include <pthread.h>
#endif

typedef void (*garnet_gl_proc_fn)(void);
typedef garnet_gl_proc_fn (*garnet_gl_proc_resolver_fn)(const char *funcName);

#if defined(__GNUC__) || defined(__clang__)
#define GARNET_GL_EXPORT __attribute__((visibility("default")))
#else
#define GARNET_GL_EXPORT
#endif

garnet_gl_proc_fn
garnet_glzink_resolve_with_ctx(const char *funcName,
                               bool use_fallback,
                               bool egl_ctx_active,
                               bool native_ctx_active,
                               garnet_gl_proc_resolver_fn egl_resolver,
                               garnet_gl_proc_resolver_fn fallback_resolver)
{
    if (!funcName || funcName[0] == '\0')
        return NULL;
    if (use_fallback || (!egl_ctx_active && native_ctx_active))
        return fallback_resolver ? fallback_resolver(funcName) : NULL;
    return egl_resolver ? egl_resolver(funcName) : NULL;
}

garnet_gl_proc_fn
garnet_glzink_resolve_with(const char *funcName,
                           bool use_fallback,
                           garnet_gl_proc_resolver_fn egl_resolver,
                           garnet_gl_proc_resolver_fn fallback_resolver)
{
    return garnet_glzink_resolve_with_ctx(funcName, use_fallback,
                                          true, false,
                                          egl_resolver, fallback_resolver);
}

#if defined(GARNET_GLZINK_TEST_EXPORTS)
static garnet_gl_proc_resolver_fn g_test_egl_resolver = NULL;
static garnet_gl_proc_resolver_fn g_test_fallback_resolver = NULL;

void
garnet_glzink_set_test_resolvers(garnet_gl_proc_resolver_fn egl_resolver,
                                 garnet_gl_proc_resolver_fn fallback_resolver)
{
    g_test_egl_resolver = egl_resolver;
    g_test_fallback_resolver = fallback_resolver;
}

GARNET_GL_EXPORT garnet_gl_proc_fn
OSMesaGetProcAddress(const char *funcName)
{
    bool fallback = garnet_gl_should_fallback_current_process();
    return garnet_glzink_resolve_with(funcName, fallback,
                                      g_test_egl_resolver,
                                      g_test_fallback_resolver);
}
#elif defined(__APPLE__)
typedef void *EGLContext;
extern EGLContext eglGetCurrentContext(void);
extern garnet_gl_proc_fn eglGetProcAddress(const char *procname);

static pthread_once_t g_apple_gl_once = PTHREAD_ONCE_INIT;
static void *g_apple_gl_handle = NULL;
typedef void *(*garnet_cgl_get_current_fn)(void);
static garnet_cgl_get_current_fn g_cgl_get_current = NULL;

static void
load_apple_gl_once(void)
{
    g_apple_gl_handle = dlopen(
        "/System/Library/Frameworks/OpenGL.framework/OpenGL",
        RTLD_LAZY | RTLD_LOCAL);
}

static void
load_cgl_probe_once(void)
{
    g_cgl_get_current = (garnet_cgl_get_current_fn)(uintptr_t)
        dlsym(RTLD_DEFAULT, "CGLGetCurrentContext");
}

static bool
is_cgl_context_active(void)
{
    static pthread_once_t cgl_probe_once = PTHREAD_ONCE_INIT;
    pthread_once(&cgl_probe_once, load_cgl_probe_once);
    return g_cgl_get_current && g_cgl_get_current() != NULL;
}

static garnet_gl_proc_fn
resolve_apple_gl(const char *funcName)
{
    pthread_once(&g_apple_gl_once, load_apple_gl_once);
    if (!g_apple_gl_handle)
        return NULL;
    return (garnet_gl_proc_fn)(uintptr_t)dlsym(g_apple_gl_handle, funcName);
}

static garnet_gl_proc_fn
resolve_zink_egl(const char *funcName)
{
    return eglGetProcAddress(funcName);
}

static pthread_once_t g_fallback_once = PTHREAD_ONCE_INIT;
static bool g_fallback_active = false;

static void
init_fallback_once(void)
{
    g_fallback_active = garnet_gl_should_fallback_current_process();
}

GARNET_GL_EXPORT garnet_gl_proc_fn
OSMesaGetProcAddress(const char *funcName)
{
    pthread_once(&g_fallback_once, init_fallback_once);
    bool egl_active = false;
    bool native_active = false;
    if (!g_fallback_active) {
        egl_active = eglGetCurrentContext() != NULL;
        if (!egl_active)
            native_active = is_cgl_context_active();
    }
    return garnet_glzink_resolve_with_ctx(funcName, g_fallback_active,
                                          egl_active, native_active,
                                          resolve_zink_egl, resolve_apple_gl);
}
#endif
