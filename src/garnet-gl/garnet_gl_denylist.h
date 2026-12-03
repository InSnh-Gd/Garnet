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

#define GARNET_GL_SYSTEM_DENYLIST_PATH \
    "/Library/Application Support/Garnet/opengl-denylist.json"
#define GARNET_GL_USER_DENYLIST_SUFFIX \
    "/Library/Application Support/Garnet/opengl-denylist.json"
#define GARNET_GL_DENYLIST_SCHEMA_VERSION 1
#define GARNET_GL_DENYLIST_MAX_FILE_BYTES (1024u * 1024u)

typedef struct garnet_gl_process_identity {
    const char *bundle_id;
    const char *executable_path;
    const char *basename;
} garnet_gl_process_identity;

typedef struct garnet_gl_env_overrides {
    const char *garnet_gl_fallback;
    const char *glfw_zink_egl;
    const char *denylist_path_override;
    const char *home_dir;
} garnet_gl_env_overrides;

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

/* Evaluate full fallback policy given explicit env overrides and process info:
 * returns true if GARNET_GL_FALLBACK=1, GLFW_ZINK_EGL=0, or any denylist file
 * (explicit override path, or system + user paths) matches proc.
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
