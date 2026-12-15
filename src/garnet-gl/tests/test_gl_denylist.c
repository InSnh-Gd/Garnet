/*
 * Copyright 2026 Garnet Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "../garnet_gl_denylist.h"
#include "../garnet_kopper_metal_pure.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef void (*garnet_gl_proc_fn)(void);
typedef garnet_gl_proc_fn (*garnet_gl_proc_resolver_fn)(const char *funcName);

extern garnet_gl_proc_fn garnet_glzink_resolve_with_ctx(
    const char *funcName,
    bool use_fallback,
    bool egl_ctx_active,
    bool native_ctx_active,
    garnet_gl_proc_resolver_fn egl_resolver,
    garnet_gl_proc_resolver_fn fallback_resolver);
extern garnet_gl_proc_fn garnet_glzink_resolve_with(
    const char *funcName,
    bool use_fallback,
    garnet_gl_proc_resolver_fn egl_resolver,
    garnet_gl_proc_resolver_fn fallback_resolver);
extern void garnet_glzink_set_test_resolvers(
    garnet_gl_proc_resolver_fn egl_resolver,
    garnet_gl_proc_resolver_fn fallback_resolver);
extern garnet_gl_proc_fn OSMesaGetProcAddress(const char *funcName);

static int g_passed = 0;
static int g_failed = 0;

#define EXPECT_TRUE(cond)                                                  \
    do {                                                                   \
        if (cond) {                                                        \
            g_passed++;                                                    \
        } else {                                                           \
            fprintf(stderr, "FAIL %s:%d: expected true: %s\n",             \
                    __FILE__, __LINE__, #cond);                            \
            g_failed++;                                                    \
        }                                                                  \
    } while (0)

#define EXPECT_FALSE(cond) EXPECT_TRUE(!(cond))
#define EXPECT_EQ_INT(a, b) EXPECT_TRUE((a) == (b))

static void dummy_egl_proc(void) {}
static void dummy_apple_proc(void) {}

static const char *g_last_egl_name = NULL;
static const char *g_last_apple_name = NULL;

static garnet_gl_proc_fn
mock_egl_resolver(const char *name)
{
    g_last_egl_name = name;
    return dummy_egl_proc;
}

static garnet_gl_proc_fn
mock_apple_resolver(const char *name)
{
    g_last_apple_name = name;
    return dummy_apple_proc;
}

static void
write_text_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    EXPECT_TRUE(f != NULL);
    if (!f)
        return;
    size_t n = strlen(text);
    EXPECT_TRUE(fwrite(text, 1, n, f) == n);
    fclose(f);
}

static void
test_denylist_json_matching(void)
{
    const char *valid_json =
        "{\n"
        "  \"version\": 1,\n"
        "  \"denied\": [\n"
        "    {\n"
        "      \"bundleId\": \"com.example.LegacyGL\",\n"
        "      \"executablePath\": \"/Applications/LegacyGL.app/Contents/MacOS/LegacyGL\",\n"
        "      \"basename\": \"LegacyGL\",\n"
        "      \"addedAt\": \"2026-12-02T00:00:00Z\",\n"
        "      \"extra\": { \"nested\": [1, 2.5, true, false, null] }\n"
        "    },\n"
        "    {\n"
        "      \"bundleId\": \"\",\n"
        "      \"executablePath\": \"/opt/custom/\\\"quoted\\\"/bin\\\\tool\",\n"
        "      \"basename\": \"\\u0041ppTool\",\n"
        "      \"addedAt\": \"2026-12-02T01:00:00Z\"\n"
        "    }\n"
        "  ]\n"
        "}\n";

    garnet_gl_process_identity by_bundle = {
        .bundle_id = "COM.EXAMPLE.LEGACYGL",
        .executable_path = "/tmp/other",
        .basename = "other",
    };
    EXPECT_TRUE(garnet_gl_denylist_match_json(valid_json, strlen(valid_json), &by_bundle));

    garnet_gl_process_identity by_path = {
        .bundle_id = NULL,
        .executable_path = "/Applications/LegacyGL.app/Contents/MacOS/LegacyGL",
        .basename = "different",
    };
    EXPECT_TRUE(garnet_gl_denylist_match_json(valid_json, strlen(valid_json), &by_path));

    garnet_gl_process_identity by_basename = {
        .bundle_id = "org.other.app",
        .executable_path = "/Users/test/LegacyGL",
        .basename = "LegacyGL",
    };
    EXPECT_TRUE(garnet_gl_denylist_match_json(valid_json, strlen(valid_json), &by_basename));

    garnet_gl_process_identity by_escaped_path = {
        .bundle_id = "",
        .executable_path = "/opt/custom/\"quoted\"/bin\\tool",
        .basename = "other",
    };
    EXPECT_TRUE(garnet_gl_denylist_match_json(valid_json, strlen(valid_json), &by_escaped_path));

    garnet_gl_process_identity by_unicode_basename = {
        .bundle_id = "",
        .executable_path = "/usr/bin/AppTool",
        .basename = "AppTool",
    };
    EXPECT_TRUE(garnet_gl_denylist_match_json(valid_json, strlen(valid_json), &by_unicode_basename));

    /* Empty bundleId in JSON must never match an empty/NULL process bundleId. */
    garnet_gl_process_identity non_match = {
        .bundle_id = "",
        .executable_path = "/Applications/Minecraft.app/Contents/MacOS/java",
        .basename = "java",
    };
    EXPECT_FALSE(garnet_gl_denylist_match_json(valid_json, strlen(valid_json), &non_match));
}

static void
test_denylist_json_edge_cases(void)
{
    garnet_gl_process_identity proc = {
        .bundle_id = "com.example.App",
        .executable_path = "/Applications/App",
        .basename = "App",
    };

    /* UTF-8 BOM accepted */
    const char bom_json[] =
        "\xEF\xBB\xBF{\"version\":1,\"denied\":[{\"basename\":\"App\"}]}";
    EXPECT_TRUE(garnet_gl_denylist_match_json(bom_json, sizeof(bom_json) - 1, &proc));

    /* Wrong schema version ignored (fail-open) */
    const char *wrong_ver =
        "{\"version\":2,\"denied\":[{\"basename\":\"App\"}]}";
    EXPECT_FALSE(garnet_gl_denylist_match_json(wrong_ver, strlen(wrong_ver), &proc));

    /* Malformed JSON fails open without crashing */
    const char *truncated = "{\"version\":1,\"denied\":[{\"basename\":\"App\"";
    EXPECT_FALSE(garnet_gl_denylist_match_json(truncated, strlen(truncated), &proc));

    const char *trailing = "{\"version\":1,\"denied\":[{\"basename\":\"App\"}]} garbage";
    EXPECT_FALSE(garnet_gl_denylist_match_json(trailing, strlen(trailing), &proc));

    /* Empty denied array */
    const char *empty = "{\"version\":1,\"denied\":[]}";
    EXPECT_FALSE(garnet_gl_denylist_match_json(empty, strlen(empty), &proc));

    /* Deep nesting fails open safely */
    char deep[256];
    memset(deep, '[', 80);
    memset(deep + 80, ']', 80);
    deep[160] = '\0';
    char deep_doc[512];
    snprintf(deep_doc, sizeof(deep_doc), "{\"version\":1,\"extra\":%s,\"denied\":[{\"basename\":\"App\"}]}", deep);
    EXPECT_FALSE(garnet_gl_denylist_match_json(deep_doc, strlen(deep_doc), &proc));

    /* Embedded NUL escape must not spoof prefix match */
    const char *nul_spoof =
        "{\"version\":1,\"denied\":[{\"basename\":\"App\\u0000evil\"}]}";
    EXPECT_FALSE(garnet_gl_denylist_match_json(nul_spoof, strlen(nul_spoof), &proc));

    /* Invalid surrogate pair / wrong types fail open */
    const char *bad_surrogate =
        "{\"version\":1,\"denied\":[{\"basename\":\"\\uD800\"}]}";
    EXPECT_FALSE(garnet_gl_denylist_match_json(bad_surrogate, strlen(bad_surrogate), &proc));
    const char *bad_denied_type =
        "{\"version\":1,\"denied\":{\"basename\":\"App\"}}";
    EXPECT_FALSE(garnet_gl_denylist_match_json(bad_denied_type, strlen(bad_denied_type), &proc));

    /* Long executablePath (> 1024 bytes) still matches cleanly */
    char long_path[2200];
    strcpy(long_path, "/opt");
    while (strlen(long_path) + 12 < 2000)
        strcat(long_path, "/nested_dir");
    strcat(long_path, "/LongTool");
    char long_doc[2560];
    snprintf(long_doc, sizeof(long_doc),
             "{\"version\":1,\"denied\":[{\"executablePath\":\"%s\"}]}", long_path);
    garnet_gl_process_identity long_proc = {
        .bundle_id = NULL,
        .executable_path = long_path,
        .basename = "other",
    };
    EXPECT_TRUE(garnet_gl_denylist_match_json(long_doc, strlen(long_doc), &long_proc));
}

static void
test_denylist_files_and_env(void)
{
    char tmpdir[] = "/tmp/garnet-gl-test-XXXXXX";
    char *dir = mkdtemp(tmpdir);
    EXPECT_TRUE(dir != NULL);
    if (!dir)
        return;

    char sys_file[512];
    char link_file[512];
    char user_dir1[512];
    char user_dir2[512];
    char user_dir3[512];
    char user_file[512];
    snprintf(sys_file, sizeof(sys_file), "%s/system-denylist.json", dir);
    snprintf(link_file, sizeof(link_file), "%s/link-denylist.json", dir);
    snprintf(user_dir1, sizeof(user_dir1), "%s/Library", dir);
    snprintf(user_dir2, sizeof(user_dir2), "%s/Library/Application Support", dir);
    snprintf(user_dir3, sizeof(user_dir3), "%s/Library/Application Support/Garnet", dir);
    snprintf(user_file, sizeof(user_file), "%s/Library/Application Support/Garnet/opengl-denylist.json", dir);

    write_text_file(sys_file,
        "{\"version\":1,\"denied\":[{\"basename\":\"DeniedSys\"}]}");
    EXPECT_TRUE(symlink(sys_file, link_file) == 0);

    EXPECT_TRUE(mkdir(user_dir1, 0700) == 0);
    EXPECT_TRUE(mkdir(user_dir2, 0700) == 0);
    EXPECT_TRUE(mkdir(user_dir3, 0700) == 0);
    write_text_file(user_file,
        "{\"version\":1,\"denied\":[{\"bundleId\":\"com.user.DeniedUser\"}]}");

    garnet_gl_process_identity sys_proc = {
        .bundle_id = "com.sys.app",
        .executable_path = "/usr/bin/DeniedSys",
        .basename = "DeniedSys",
    };
    garnet_gl_process_identity user_proc = {
        .bundle_id = "com.user.DeniedUser",
        .executable_path = "/usr/bin/UserApp",
        .basename = "UserApp",
    };
    garnet_gl_process_identity ok_proc = {
        .bundle_id = "com.mojang.minecraft",
        .executable_path = "/usr/bin/java",
        .basename = "java",
    };

    /* Regular file matches; symlink is rejected */
    EXPECT_TRUE(garnet_gl_denylist_match_file(sys_file, &sys_proc));
    EXPECT_FALSE(garnet_gl_denylist_match_file(link_file, &sys_proc));
    EXPECT_FALSE(garnet_gl_denylist_match_file(dir, &sys_proc));
    EXPECT_FALSE(garnet_gl_denylist_match_file("/nonexistent/garnet-denylist.json", &sys_proc));

    garnet_gl_env_overrides clean_env = {
        .garnet_gl_fallback = NULL,
        .glfw_zink_egl = NULL,
        .denylist_path_override = NULL,
        .home_dir = dir,
    };
    EXPECT_TRUE(garnet_gl_should_fallback_ex(&clean_env, &sys_proc, sys_file));
    EXPECT_TRUE(garnet_gl_should_fallback_ex(&clean_env, &user_proc, sys_file));
    EXPECT_FALSE(garnet_gl_should_fallback_ex(&clean_env, &ok_proc, sys_file));

    /* Env escape hatches */
    garnet_gl_env_overrides env_fb = clean_env;
    env_fb.garnet_gl_fallback = "1";
    EXPECT_TRUE(garnet_gl_should_fallback_ex(&env_fb, &ok_proc, sys_file));

    garnet_gl_env_overrides env_glfw0 = clean_env;
    env_glfw0.glfw_zink_egl = "0";
    EXPECT_TRUE(garnet_gl_should_fallback_ex(&env_glfw0, &ok_proc, sys_file));

    garnet_gl_env_overrides env_glfw1 = clean_env;
    env_glfw1.glfw_zink_egl = "1";
    env_glfw1.garnet_gl_fallback = "0";
    EXPECT_FALSE(garnet_gl_should_fallback_ex(&env_glfw1, &ok_proc, sys_file));

    /* Cleanup temp tree */
    unlink(link_file);
    unlink(sys_file);
    unlink(user_file);
    rmdir(user_dir3);
    rmdir(user_dir2);
    rmdir(user_dir1);
    rmdir(dir);
}

static void
test_libglzink_dispatch(void)
{
    g_last_egl_name = NULL;
    g_last_apple_name = NULL;

    EXPECT_TRUE(garnet_glzink_resolve_with(NULL, false, mock_egl_resolver, mock_apple_resolver) == NULL);
    EXPECT_TRUE(garnet_glzink_resolve_with("", false, mock_egl_resolver, mock_apple_resolver) == NULL);

    garnet_gl_proc_fn fn = garnet_glzink_resolve_with(
        "glDispatchCompute", false, mock_egl_resolver, mock_apple_resolver);
    EXPECT_TRUE(fn == dummy_egl_proc);
    EXPECT_TRUE(g_last_egl_name && strcmp(g_last_egl_name, "glDispatchCompute") == 0);
    EXPECT_TRUE(g_last_apple_name == NULL);

    fn = garnet_glzink_resolve_with(
        "glClear", true, mock_egl_resolver, mock_apple_resolver);
    EXPECT_TRUE(fn == dummy_apple_proc);
    EXPECT_TRUE(g_last_apple_name && strcmp(g_last_apple_name, "glClear") == 0);

    /* Active native CGL context with no active EGL context falls back transparently */
    g_last_egl_name = NULL;
    g_last_apple_name = NULL;
    fn = garnet_glzink_resolve_with_ctx(
        "glClearColor", false, false, true, mock_egl_resolver, mock_apple_resolver);
    EXPECT_TRUE(fn == dummy_apple_proc);
    EXPECT_TRUE(g_last_apple_name && strcmp(g_last_apple_name, "glClearColor") == 0);
    EXPECT_TRUE(g_last_egl_name == NULL);

    /* Inactive EGL + inactive native context still routes to EGL for pre-resolution */
    fn = garnet_glzink_resolve_with_ctx(
        "glGetString", false, false, false, mock_egl_resolver, mock_apple_resolver);
    EXPECT_TRUE(fn == dummy_egl_proc);
    EXPECT_TRUE(g_last_egl_name && strcmp(g_last_egl_name, "glGetString") == 0);

    /* Integration check via OSMesaGetProcAddress + env vars */
    garnet_glzink_set_test_resolvers(mock_egl_resolver, mock_apple_resolver);
    unsetenv("GARNET_GL_FALLBACK");
    unsetenv("GLFW_ZINK_EGL");
    setenv("GARNET_GL_DENYLIST_PATH", "/nonexistent/empty.json", 1);

    EXPECT_TRUE(OSMesaGetProcAddress("glBufferStorage") == dummy_egl_proc);

    setenv("GARNET_GL_FALLBACK", "1", 1);
    EXPECT_TRUE(OSMesaGetProcAddress("glClear") == dummy_apple_proc);
    unsetenv("GARNET_GL_FALLBACK");

    setenv("GLFW_ZINK_EGL", "0", 1);
    EXPECT_TRUE(OSMesaGetProcAddress("glViewport") == dummy_apple_proc);
    unsetenv("GLFW_ZINK_EGL");

    setenv("GARNET_GL_ZINK", "0", 1);
    EXPECT_TRUE(OSMesaGetProcAddress("glDrawArrays") == dummy_apple_proc);
    unsetenv("GARNET_GL_ZINK");
    unsetenv("GARNET_GL_DENYLIST_PATH");

    /* Default whitelist mode via OSMesaGetProcAddress falls back for non-whitelisted test binary */
    char rdir_tmpl[] = "/tmp/garnet-gl-zink-dispatch-XXXXXX";
    char *rdir = mkdtemp(rdir_tmpl);
    EXPECT_TRUE(rdir != NULL);
    if (rdir) {
        char routing_wl[512];
        char routing_dl[512];
        snprintf(routing_wl, sizeof(routing_wl), "%s/routing-wl.json", rdir);
        snprintf(routing_dl, sizeof(routing_dl), "%s/routing-dl.json", rdir);
        write_text_file(routing_wl,
            "{\"version\":2,\"enabled\":true,\"mode\":\"whitelist\",\"allowed\":[{\"basename\":\"test_gl_denylist\"}]}");
        write_text_file(routing_dl,
            "{\"version\":2,\"enabled\":true,\"mode\":\"whitelist\",\"allowed\":[]}");

        setenv("GARNET_GL_ROUTING_PATH", routing_wl, 1);
        EXPECT_TRUE(OSMesaGetProcAddress("glDispatchCompute") == dummy_egl_proc);
        setenv("GARNET_GL_ZINK", "0", 1);
        EXPECT_TRUE(OSMesaGetProcAddress("glDispatchCompute") == dummy_apple_proc);
        unsetenv("GARNET_GL_ZINK");

        setenv("GARNET_GL_ROUTING_PATH", routing_dl, 1);
        EXPECT_TRUE(OSMesaGetProcAddress("glDispatchCompute") == dummy_apple_proc);
        unsetenv("GARNET_GL_ROUTING_PATH");

        unlink(routing_wl);
        unlink(routing_dl);
        rmdir(rdir);
    }
}

static void
test_routing_v2_whitelist_and_compat(void)
{
    /* 1. Explicit LWJGL -Dorg.lwjgl.opengl.libname argument detection */
    EXPECT_TRUE(garnet_gl_has_explicit_lwjgl_zink_arg(
        "-Dorg.lwjgl.opengl.libname=/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/MacOS/GarnetZinkGLDriver"));
    EXPECT_TRUE(garnet_gl_has_explicit_lwjgl_zink_arg(
        "-Xmx8G -Dorg.lwjgl.opengl.libname=/Library/Vulkan/gl/libGLzink.dylib -XX:+UseG1GC"));
    EXPECT_TRUE(garnet_gl_has_explicit_lwjgl_zink_arg(
        "\"-Dorg.lwjgl.opengl.libname=/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/MacOS/GarnetZinkGLDriver\""));
    EXPECT_FALSE(garnet_gl_has_explicit_lwjgl_zink_arg(
        "-Dorg.lwjgl.opengl.libname=/System/Library/Frameworks/OpenGL.framework/OpenGL"));
    EXPECT_FALSE(garnet_gl_has_explicit_lwjgl_zink_arg("-Xmx4G -Dfile.encoding=UTF-8"));
    EXPECT_FALSE(garnet_gl_has_explicit_lwjgl_zink_arg(NULL));

    /* 2. Built-in whitelist targets (Minecraft/LWJGL + Blender) vs non-whitelisted apps */
    garnet_gl_process_identity prism = {
        .bundle_id = "org.prismlauncher.PrismLauncher",
        .executable_path = "/Applications/Prism Launcher.app/Contents/MacOS/prismlauncher",
        .basename = "prismlauncher",
    };
    garnet_gl_process_identity prism_upper = {
        .bundle_id = "ORG.PRISMLAUNCHER.Beta",
        .executable_path = "/Applications/Prism.app/Contents/MacOS/prism",
        .basename = "prism",
    };
    garnet_gl_process_identity prism_spoof = {
        .bundle_id = "org.prismlauncher2.Other",
        .executable_path = "/Applications/Other.app/Contents/MacOS/other",
        .basename = "other",
    };
    garnet_gl_process_identity mc_net = {
        .bundle_id = "net.minecraft.client",
        .executable_path = "/usr/bin/java",
        .basename = "java",
    };
    garnet_gl_process_identity mc_mojang = {
        .bundle_id = "com.mojang.minecraftlauncher",
        .executable_path = "/Applications/Minecraft.app/Contents/MacOS/launcher",
        .basename = "launcher",
    };
    garnet_gl_process_identity blender_app = {
        .bundle_id = "org.blenderfoundation.blender",
        .executable_path = "/Applications/Blender.app/Contents/MacOS/Blender",
        .basename = "Blender",
    };
    garnet_gl_process_identity blender_cli = {
        .bundle_id = NULL,
        .executable_path = "/Applications/Blender.app/Contents/MacOS/Blender",
        .basename = "Blender",
    };
    garnet_gl_process_identity java_plain = {
        .bundle_id = "net.java.openjdk.java",
        .executable_path = "/Library/Java/Home/bin/java",
        .basename = "java",
        .explicit_lwjgl_zink = false,
    };
    garnet_gl_process_identity java_explicit = {
        .bundle_id = "net.java.openjdk.java",
        .executable_path = "/Library/Java/Home/bin/java",
        .basename = "java",
        .explicit_lwjgl_zink = true,
    };
    garnet_gl_process_identity random_app = {
        .bundle_id = "com.example.RandomOpenGLApp",
        .executable_path = "/Applications/RandomOpenGLApp.app/Contents/MacOS/RandomOpenGLApp",
        .basename = "RandomOpenGLApp",
    };

    const char *zink_java_opts =
        "-Xmx4G -Dorg.lwjgl.opengl.libname=/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/MacOS/GarnetZinkGLDriver";

    EXPECT_TRUE(garnet_gl_is_builtin_whitelisted(&prism, NULL));
    EXPECT_TRUE(garnet_gl_is_builtin_whitelisted(&prism_upper, NULL));
    EXPECT_FALSE(garnet_gl_is_builtin_whitelisted(&prism_spoof, NULL));
    EXPECT_TRUE(garnet_gl_is_builtin_whitelisted(&mc_net, NULL));
    EXPECT_TRUE(garnet_gl_is_builtin_whitelisted(&mc_mojang, NULL));
    EXPECT_TRUE(garnet_gl_is_builtin_whitelisted(&blender_app, NULL));
    EXPECT_TRUE(garnet_gl_is_builtin_whitelisted(&blender_cli, NULL));
    EXPECT_FALSE(garnet_gl_is_builtin_whitelisted(&java_plain, NULL));
    EXPECT_TRUE(garnet_gl_is_builtin_whitelisted(&java_plain, zink_java_opts));
    EXPECT_TRUE(garnet_gl_is_builtin_whitelisted(&java_explicit, NULL));
    EXPECT_FALSE(garnet_gl_is_builtin_whitelisted(&random_app, NULL));
    /* Global JAVA_TOOL_OPTIONS must never whitelist non-Java native macOS apps */
    EXPECT_FALSE(garnet_gl_is_builtin_whitelisted(&random_app, zink_java_opts));

    /* 3. Default mode with zero config files on disk = whitelist */
    garnet_gl_env_overrides empty_env = {0};
    EXPECT_FALSE(garnet_gl_should_fallback_v2(&empty_env, &prism, "", ""));
    EXPECT_FALSE(garnet_gl_should_fallback_v2(&empty_env, &mc_net, "", ""));
    EXPECT_FALSE(garnet_gl_should_fallback_v2(&empty_env, &mc_mojang, "", ""));
    EXPECT_FALSE(garnet_gl_should_fallback_v2(&empty_env, &blender_app, "", ""));
    EXPECT_FALSE(garnet_gl_should_fallback_v2(&empty_env, &java_explicit, "", ""));
    EXPECT_TRUE(garnet_gl_should_fallback_v2(&empty_env, &java_plain, "", ""));
    EXPECT_TRUE(garnet_gl_should_fallback_v2(&empty_env, &random_app, "", ""));
    EXPECT_TRUE(garnet_gl_should_fallback_v2(&empty_env, NULL, "", ""));

    /* Kill-switches override built-in whitelist */
    garnet_gl_env_overrides ks_zink0 = { .garnet_gl_zink = "0" };
    garnet_gl_env_overrides ks_fb1 = { .garnet_gl_fallback = "1" };
    garnet_gl_env_overrides ks_glfw0 = { .glfw_zink_egl = "0" };
    EXPECT_TRUE(garnet_gl_should_fallback_v2(&ks_zink0, &blender_app, "", ""));
    EXPECT_TRUE(garnet_gl_should_fallback_v2(&ks_zink0, &prism, "", ""));
    EXPECT_TRUE(garnet_gl_should_fallback_v2(&ks_fb1, &blender_app, "", ""));
    EXPECT_TRUE(garnet_gl_should_fallback_v2(&ks_glfw0, &mc_net, "", ""));

    /* 4. Schema v2 JSON parsing (whitelist, denylist, wildcard, string entries, validation) */
    garnet_gl_routing_parse_result pr;
    const char *v2_wl_json =
        "{\n"
        "  \"version\": 2,\n"
        "  \"enabled\": true,\n"
        "  \"globalLWJGLEnabled\": false,\n"
        "  \"mode\": \"whitelist\",\n"
        "  \"allowed\": [\n"
        "    { \"bundleId\": \"com.example.CustomGL.*\" },\n"
        "    \"RandomOpenGLApp\"\n"
        "  ],\n"
        "  \"denied\": [\n"
        "    { \"bundleId\": \"org.blenderfoundation.blender\" }\n"
        "  ]\n"
        "}\n";
    garnet_gl_process_identity custom_wild = {
        .bundle_id = "com.example.CustomGL.Studio",
        .executable_path = "/Applications/Studio.app/Contents/MacOS/Studio",
        .basename = "Studio",
    };
    EXPECT_TRUE(garnet_gl_routing_parse_json(v2_wl_json, strlen(v2_wl_json), &custom_wild, &pr));
    EXPECT_TRUE(pr.valid && pr.version == 2 && pr.enabled && pr.mode == GARNET_GL_MODE_WHITELIST);
    EXPECT_TRUE(pr.allowed_matched && !pr.denied_matched);

    EXPECT_TRUE(garnet_gl_routing_parse_json(v2_wl_json, strlen(v2_wl_json), &random_app, &pr));
    EXPECT_TRUE(pr.valid && pr.allowed_matched && !pr.denied_matched);

    EXPECT_TRUE(garnet_gl_routing_parse_json(v2_wl_json, strlen(v2_wl_json), &blender_app, &pr));
    EXPECT_TRUE(pr.valid && !pr.allowed_matched && pr.denied_matched);

    /* Reject invalid mode, unsupported version, and bare "*" wildcard match */
    const char *bad_mode = "{\"version\":2,\"mode\":\"allowall\"}";
    EXPECT_FALSE(garnet_gl_routing_parse_json(bad_mode, strlen(bad_mode), &random_app, &pr));
    const char *bad_ver = "{\"version\":3,\"mode\":\"whitelist\"}";
    EXPECT_FALSE(garnet_gl_routing_parse_json(bad_ver, strlen(bad_ver), &random_app, &pr));
    const char *bare_star = "{\"version\":2,\"mode\":\"whitelist\",\"allowed\":[{\"bundleId\":\"*\"}]}";
    EXPECT_TRUE(garnet_gl_routing_parse_json(bare_star, strlen(bare_star), &random_app, &pr));
    EXPECT_FALSE(pr.allowed_matched);

    /* 5. File-backed v2 policy + legacy opengl-denylist.json fallback + symlink refusal */
    char tmpdir[] = "/tmp/garnet-gl-v2-test-XXXXXX";
    char *dir = mkdtemp(tmpdir);
    EXPECT_TRUE(dir != NULL);
    if (!dir)
        return;

    char sys_routing[512];
    char sys_denylist[512];
    char link_routing[512];
    char udir1[512], udir2[512], udir3[512], user_routing[512];
    snprintf(sys_routing, sizeof(sys_routing), "%s/opengl-routing.json", dir);
    snprintf(sys_denylist, sizeof(sys_denylist), "%s/opengl-denylist.json", dir);
    snprintf(link_routing, sizeof(link_routing), "%s/link-routing.json", dir);
    snprintf(udir1, sizeof(udir1), "%s/Library", dir);
    snprintf(udir2, sizeof(udir2), "%s/Library/Application Support", dir);
    snprintf(udir3, sizeof(udir3), "%s/Library/Application Support/Garnet", dir);
    snprintf(user_routing, sizeof(user_routing), "%s/Library/Application Support/Garnet/opengl-routing.json", dir);

    EXPECT_TRUE(mkdir(udir1, 0700) == 0);
    EXPECT_TRUE(mkdir(udir2, 0700) == 0);
    EXPECT_TRUE(mkdir(udir3, 0700) == 0);

    /* 5a. Legacy compat: NO v2 opengl-routing.json, ONLY legacy opengl-denylist.json -> denylist mode */
    write_text_file(sys_denylist,
        "{\"version\":1,\"denied\":[{\"bundleId\":\"com.example.BrokenLegacy\"}]}");
    garnet_gl_process_identity broken_legacy = {
        .bundle_id = "com.example.BrokenLegacy",
        .executable_path = "/Applications/Broken.app/Contents/MacOS/Broken",
        .basename = "Broken",
    };
    garnet_gl_env_overrides home_env = { .home_dir = dir };
    EXPECT_TRUE(garnet_gl_should_fallback_v2(&home_env, &broken_legacy, sys_routing, sys_denylist));
    EXPECT_FALSE(garnet_gl_should_fallback_v2(&home_env, &random_app, sys_routing, sys_denylist));

    /* Empty legacy denylist still engages legacy denylist mode */
    write_text_file(sys_denylist, "{\"version\":1,\"denied\":[]}");
    EXPECT_FALSE(garnet_gl_should_fallback_v2(&home_env, &random_app, sys_routing, sys_denylist));

    /* Legacy v1 opengl-routing.json with enabled=false forces fallback */
    write_text_file(sys_routing, "{\"version\":1,\"enabled\":false,\"globalLWJGLEnabled\":false}");
    EXPECT_TRUE(garnet_gl_should_fallback_v2(&home_env, &blender_app, sys_routing, sys_denylist));
    EXPECT_TRUE(garnet_gl_should_fallback_v2(&home_env, &random_app, sys_routing, sys_denylist));

    /* 5b. v2 opengl-routing.json in whitelist mode supersedes legacy denylist mode */
    write_text_file(sys_routing, v2_wl_json);
    EXPECT_FALSE(garnet_gl_should_fallback_v2(&home_env, &prism, sys_routing, sys_denylist));
    EXPECT_FALSE(garnet_gl_should_fallback_v2(&home_env, &custom_wild, sys_routing, sys_denylist));
    EXPECT_FALSE(garnet_gl_should_fallback_v2(&home_env, &random_app, sys_routing, sys_denylist));
    /* Explicit deny in v2 overrides built-in Blender whitelist */
    EXPECT_TRUE(garnet_gl_should_fallback_v2(&home_env, &blender_app, sys_routing, sys_denylist));
    /* Unlisted app falls back */
    EXPECT_TRUE(garnet_gl_should_fallback_v2(&home_env, &broken_legacy, sys_routing, sys_denylist));

    /* 5c. User v2 opengl-routing.json can add custom allowed apps or switch mode to denylist */
    write_text_file(user_routing,
        "{\"version\":2,\"enabled\":true,\"mode\":\"whitelist\",\"allowed\":[{\"bundleId\":\"com.example.BrokenLegacy\"}]}");
    EXPECT_FALSE(garnet_gl_should_fallback_v2(&home_env, &broken_legacy, sys_routing, sys_denylist));

    write_text_file(user_routing,
        "{\"version\":2,\"enabled\":true,\"mode\":\"denylist\",\"denied\":[{\"bundleId\":\"com.example.RandomOpenGLApp\"}]}");
    EXPECT_TRUE(garnet_gl_should_fallback_v2(&home_env, &random_app, sys_routing, sys_denylist));
    EXPECT_FALSE(garnet_gl_should_fallback_v2(&home_env, &broken_legacy, sys_routing, sys_denylist));

    /* 5d. Symlinked routing config override is refused and fails safe to built-in whitelist */
    EXPECT_TRUE(symlink(sys_routing, link_routing) == 0);
    garnet_gl_env_overrides sym_env = { .routing_path_override = link_routing };
    EXPECT_FALSE(garnet_gl_should_fallback_v2(&sym_env, &prism, "", ""));
    EXPECT_TRUE(garnet_gl_should_fallback_v2(&sym_env, &random_app, "", ""));

    /* 5e. GARNET_GL_ZINK=0 kills even user-whitelisted and denylist-mode apps */
    garnet_gl_env_overrides zink0_home = { .home_dir = dir, .garnet_gl_zink = "0" };
    EXPECT_TRUE(garnet_gl_should_fallback_v2(&zink0_home, &prism, sys_routing, sys_denylist));
    EXPECT_TRUE(garnet_gl_should_fallback_v2(&zink0_home, &broken_legacy, sys_routing, sys_denylist));

    unlink(link_routing);
    unlink(sys_routing);
    unlink(sys_denylist);
    unlink(user_routing);
    rmdir(udir3);
    rmdir(udir2);
    rmdir(udir1);
    rmdir(dir);
}

static void
test_kopper_metal_pure_helpers(void)
{
    int w = -1, h = -1;

    /* HiDPI 2x Retina scaling */
    garnet_kopper_metal_pixel_size(1280.0, 720.0, 2.0, &w, &h);
    EXPECT_EQ_INT(w, 2560);
    EXPECT_EQ_INT(h, 1440);

    /* Non-integer fractional scale rounding */
    garnet_kopper_metal_pixel_size(801.0, 601.0, 1.5, &w, &h);
    EXPECT_EQ_INT(w, 1202);
    EXPECT_EQ_INT(h, 902);

    /* Non-positive contentsScale falls back to 1.0 */
    garnet_kopper_metal_pixel_size(640.0, 480.0, 0.0, &w, &h);
    EXPECT_EQ_INT(w, 640);
    EXPECT_EQ_INT(h, 480);

    /* Sub-pixel positive bounds clamp to >= 1; zero bounds stay 0 */
    garnet_kopper_metal_pixel_size(0.2, 0.2, 1.0, &w, &h);
    EXPECT_EQ_INT(w, 1);
    EXPECT_EQ_INT(h, 1);
    garnet_kopper_metal_pixel_size(0.0, 0.0, 2.0, &w, &h);
    EXPECT_EQ_INT(w, 0);
    EXPECT_EQ_INT(h, 0);

    /* Non-finite and overflowing dimensions fail safely without UB */
    garnet_kopper_metal_pixel_size(NAN, INFINITY, NAN, &w, &h);
    EXPECT_EQ_INT(w, 0);
    EXPECT_EQ_INT(h, 0);
    garnet_kopper_metal_pixel_size(1e30, 100.0, 2.0, &w, &h);
    EXPECT_EQ_INT(w, INT_MAX);
    EXPECT_EQ_INT(h, 200);

    /* Opaque alpha policy */
    EXPECT_TRUE(garnet_kopper_metal_should_present_opaque(false, NULL, true, true));
    EXPECT_TRUE(garnet_kopper_metal_should_present_opaque(false, "1", true, true));
    EXPECT_FALSE(garnet_kopper_metal_should_present_opaque(false, "0", true, true));
    EXPECT_FALSE(garnet_kopper_metal_should_present_opaque(false, NULL, true, false));
    EXPECT_TRUE(garnet_kopper_metal_should_present_opaque(true, "0", true, false));

    /* Swap interval -> Vulkan present mode */
    uint32_t metal_modes = GARNET_PRESENT_BIT(GARNET_PRESENT_IMMEDIATE) |
                           GARNET_PRESENT_BIT(GARNET_PRESENT_FIFO);
    EXPECT_EQ_INT(garnet_kopper_metal_select_present_mode(metal_modes, 0),
                  GARNET_PRESENT_IMMEDIATE);
    EXPECT_EQ_INT(garnet_kopper_metal_select_present_mode(metal_modes, 1),
                  GARNET_PRESENT_FIFO);
    EXPECT_EQ_INT(garnet_kopper_metal_select_present_mode(
                      GARNET_PRESENT_BIT(GARNET_PRESENT_FIFO), 0),
                  GARNET_PRESENT_FIFO);

    /* Kopper storage layout invariant */
    EXPECT_TRUE(garnet_kopper_metal_storage_fits());
}

int
main(void)
{
    test_denylist_json_matching();
    test_denylist_json_edge_cases();
    test_denylist_files_and_env();
    test_libglzink_dispatch();
    test_routing_v2_whitelist_and_compat();
    test_kopper_metal_pure_helpers();

    printf("garnet-gl unit tests: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
