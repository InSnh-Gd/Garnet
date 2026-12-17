/*
 * Copyright 2026 Garnet Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef GARNET_GL_DENYLIST_H
#define GARNET_GL_DENYLIST_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GARNET_GL_SYSTEM_ROUTING_PATH \
    "/Library/Application Support/Garnet/opengl-routing.json"
#define GARNET_GL_USER_ROUTING_SUFFIX \
    "/Library/Application Support/Garnet/opengl-routing.json"
#define GARNET_GL_SYSTEM_DENYLIST_PATH \
    "/Library/Application Support/Garnet/opengl-denylist.json"
#define GARNET_GL_USER_DENYLIST_SUFFIX \
    "/Library/Application Support/Garnet/opengl-denylist.json"
#define GARNET_GL_ZINK_BUNDLE_PATH \
    "/Library/GPUBundles/GarnetZinkGLDriver.bundle"
#define GARNET_GL_ZINK_BUNDLE_EXEC_PATH \
    "/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/MacOS/GarnetZinkGLDriver"
#define GARNET_GL_DENYLIST_SCHEMA_VERSION 1
#define GARNET_GL_ROUTING_SCHEMA_VERSION 2
#define GARNET_GL_DENYLIST_MAX_FILE_BYTES (1024u * 1024u)

typedef enum garnet_gl_routing_mode {
    GARNET_GL_MODE_WHITELIST = 0,
    GARNET_GL_MODE_DENYLIST = 1,
} garnet_gl_routing_mode;

typedef struct garnet_gl_process_identity {
    const char *bundle_id;
    const char *executable_path;
    const char *basename;
    bool explicit_lwjgl_zink;
} garnet_gl_process_identity;

typedef struct garnet_gl_env_overrides {
    const char *garnet_gl_fallback;
    const char *glfw_zink_egl;
    const char *denylist_path_override;
    const char *home_dir;
    const char *garnet_gl_zink;
    const char *routing_path_override;
    const char *java_tool_options;
} garnet_gl_env_overrides;

typedef struct garnet_gl_routing_parse_result {
    bool valid;
    bool has_version;
    int version;
    bool has_enabled;
    bool enabled;
    bool has_mode;
    garnet_gl_routing_mode mode;
    bool allowed_matched;
    bool denied_matched;
} garnet_gl_routing_parse_result;

/* Parse an opengl-denylist.json payload (schema version 1) and return true if
 * any entry in "denied" matches proc by bundleId, executablePath, or basename.
 * Malformed JSON or unsupported schema versions fail open (return false).
 */
bool garnet_gl_denylist_match_json(const char *json, size_t len,
                                   const garnet_gl_process_identity *proc);

/* Read and match a regular (non-symlink) opengl-denylist.json file.
 * Missing, symlinked, oversized, or unreadable files fail open (return false).
 */
bool garnet_gl_denylist_match_file(const char *path,
                                   const garnet_gl_process_identity *proc);

/* Return true if args_or_token contains -Dorg.lwjgl.opengl.libname=... naming
 * GarnetZinkGLDriver or libGLzink.
 */
bool garnet_gl_has_explicit_lwjgl_zink_arg(const char *args_or_token);

/* Return true if proc matches the built-in validated OpenGL 4.6 whitelist
 * (Minecraft/LWJGL launchers, Java processes explicitly loading
 * GarnetZinkGLDriver/libGLzink via -Dorg.lwjgl.opengl.libname, and Blender).
 */
bool garnet_gl_is_builtin_whitelisted(const garnet_gl_process_identity *proc,
                                      const char *java_tool_options);

/* Parse an opengl-routing.json payload (schema v2 whitelist/denylist, or v1
 * enabled flag) and evaluate proc against its "allowed" and "denied" entries.
 */
bool garnet_gl_routing_parse_json(const char *json, size_t len,
                                  const garnet_gl_process_identity *proc,
                                  garnet_gl_routing_parse_result *out);

/* Read and parse a regular (non-symlink) opengl-routing.json file. */
bool garnet_gl_routing_parse_file(const char *path,
                                  const garnet_gl_process_identity *proc,
                                  garnet_gl_routing_parse_result *out);

/* Evaluate v2 routing policy (default mode: whitelist) with backwards-compatible
 * legacy opengl-denylist.json fallback when no v2 opengl-routing.json exists.
 * Kill-switches GARNET_GL_ZINK=0, GARNET_GL_FALLBACK=1, and GLFW_ZINK_EGL=0
 * always force fallback to Apple OpenGL.framework.
 */
bool garnet_gl_should_fallback_v2(const garnet_gl_env_overrides *env,
                                  const garnet_gl_process_identity *proc,
                                  const char *system_routing_path,
                                  const char *system_denylist_path);

/* Backwards-compatible entry point evaluating fallback policy given explicit
 * env overrides, process info, and optional system denylist path.
 */
bool garnet_gl_should_fallback_ex(const garnet_gl_env_overrides *env,
                                  const garnet_gl_process_identity *proc,
                                  const char *system_denylist_path);

/* Query the current process identity and environment and return true if OpenGL
 * routing must fall back to Apple CGL / OpenGL.framework.
 */
bool garnet_gl_should_fallback_current_process(void);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_GL_DENYLIST_H */
