/*
 * test-cienv.c - Clean-room C11 behavioral tests for CoreImage GPU env policy
 * (gm_cienv_apply / garnet_cienv.h).
 */
#include "garnet_cienv.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *ci_getenv(void *ctx, const char *name) {
    (void)ctx;
    return getenv(name);
}

static int ci_setenv(void *ctx, const char *name, const char *val, int overwrite) {
    (void)ctx;
    return setenv(name, val, overwrite);
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    gm_platform_ops_t plat = { .getenv_fn = ci_getenv, .setenv_fn = ci_setenv };

    unsetenv("CI_USE_METAL");
    setenv("UNRELATED_VAR", "keep_me", 1);

    /* Inactive GPU does not inject CoreImage env vars. */
    assert(gm_cienv_apply(&plat, false) == 0);
    assert(getenv("CI_USE_METAL") == NULL);

    /* Active GPU injects CI_USE_METAL=1 when absent without touching unrelated env vars. */
    assert(gm_cienv_apply(&plat, true) == 0);
    const char *v = getenv("CI_USE_METAL");
    assert(v != NULL && strcmp(v, "1") == 0);
    assert(strcmp(getenv("UNRELATED_VAR"), "keep_me") == 0);

    /* Explicit user override is preserved (never clobbered). */
    setenv("CI_USE_METAL", "0", 1);
    assert(gm_cienv_apply(&plat, true) == 0);
    assert(strcmp(getenv("CI_USE_METAL"), "0") == 0);

    unsetenv("CI_USE_METAL");
    unsetenv("UNRELATED_VAR");
    printf("PASS test-cienv\n");
    return 0;
}
