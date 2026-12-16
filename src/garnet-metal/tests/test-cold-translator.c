// Test-only translation delay/refusal wrapper around the real ABI v4 translator.
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <time.h>
#include "garnet_m2vrt_bind.h"

static void *realLibrary;
static _Atomic unsigned calls;
static int slow, refuse;

void rdna4_cold_configure(const char *path, int delay, int reject) {
    realLibrary = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!realLibrary) { fprintf(stderr, "COLD_TRANSLATOR_LOAD_FAIL %s\n", dlerror()); abort(); }
    slow = delay;
    refuse = reject;
}

unsigned rdna4_cold_call_count(void) { return atomic_load(&calls); }

static int beforeTranslation(char *error, size_t length) {
    unsigned call = atomic_fetch_add(&calls, 1);
    if (slow && call == 0) {
        struct timespec left = {slow, 0};
        while (nanosleep(&left, &left) && errno == EINTR) { }
    }
    if (refuse && length) snprintf(error, length, "test translator refusal");
    return refuse;
}

uint32_t garnetx_abi_version(void) {
    uint32_t (*version)(void);
    *(void **)&version = dlsym(realLibrary, "garnetx_abi_version");
    if (!version) abort();
    return version();
}

void garnetx_v4_free(uint8_t *bytes, size_t length) {
    void (*release)(uint8_t *, size_t);
    *(void **)&release = dlsym(realLibrary, "garnetx_v4_free");
    if (!release) abort();
    release(bytes, length);
}

int garnetx_v4_profile_fingerprint(
    const rdna4x_v4_device_profile_t *profile, uint8_t outHash[32],
    char *error, size_t errorLength)
{
    int (*fn)(const rdna4x_v4_device_profile_t *, uint8_t *, char *, size_t);
    *(void **)&fn = dlsym(realLibrary, "garnetx_v4_profile_fingerprint");
    if (!fn) abort();
    return fn(profile, outHash, error, errorLength);
}

int garnetx_v4_translate_stage(
    const uint8_t *air, size_t airLen,
    const uint8_t *entryName, size_t entryNameLen,
    const rdna4x_v4_linked_t *linked, size_t nlinked,
    const rdna4x_v4_device_profile_t *profile,
    const rdna4x_v4_compile_options_t *opts,
    uint8_t **spv, size_t *spvLength,
    uint8_t **meta, size_t *metaLength,
    char *error, size_t errorLength)
{
    if (beforeTranslation(error, errorLength)) {
        if (spv) *spv = NULL;
        if (spvLength) *spvLength = 0;
        if (meta) *meta = NULL;
        if (metaLength) *metaLength = 0;
        return 1;
    }
    int (*fn)(const uint8_t *, size_t, const uint8_t *, size_t,
              const rdna4x_v4_linked_t *, size_t,
              const rdna4x_v4_device_profile_t *, const rdna4x_v4_compile_options_t *,
              uint8_t **, size_t *, uint8_t **, size_t *, char *, size_t);
    *(void **)&fn = dlsym(realLibrary, "garnetx_v4_translate_stage");
    if (!fn) abort();
    return fn(air, airLen, entryName, entryNameLen, linked, nlinked, profile, opts,
              spv, spvLength, meta, metaLength, error, errorLength);
}

int garnetx_v4_translate_render(
    const uint8_t *vAir, size_t vAirLen,
    const uint8_t *vName, size_t vNameLen,
    const uint8_t *fAir, size_t fAirLen,
    const uint8_t *fName, size_t fNameLen,
    const rdna4x_v4_device_profile_t *profile,
    const rdna4x_v4_compile_options_t *opts,
    uint8_t **vSpv, size_t *vSpvLen,
    uint8_t **fSpv, size_t *fSpvLen,
    uint8_t **meta, size_t *metaLen,
    char *error, size_t errorLength)
{
    if (beforeTranslation(error, errorLength)) {
        if (vSpv) *vSpv = NULL;
        if (vSpvLen) *vSpvLen = 0;
        if (fSpv) *fSpv = NULL;
        if (fSpvLen) *fSpvLen = 0;
        if (meta) *meta = NULL;
        if (metaLen) *metaLen = 0;
        return 1;
    }
    int (*fn)(const uint8_t *, size_t, const uint8_t *, size_t,
              const uint8_t *, size_t, const uint8_t *, size_t,
              const rdna4x_v4_device_profile_t *, const rdna4x_v4_compile_options_t *,
              uint8_t **, size_t *, uint8_t **, size_t *, uint8_t **, size_t *, char *, size_t);
    *(void **)&fn = dlsym(realLibrary, "garnetx_v4_translate_render");
    if (!fn) abort();
    return fn(vAir, vAirLen, vName, vNameLen, fAir, fAirLen, fName, fNameLen,
              profile, opts, vSpv, vSpvLen, fSpv, fSpvLen, meta, metaLen, error, errorLength);
}

int garnetx_v4_texture_word(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f, uint32_t *out) {
    int (*fn)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *);
    *(void **)&fn = dlsym(realLibrary, "garnetx_v4_texture_word");
    if (!fn) abort();
    return fn(a, b, c, d, e, f, out);
}

int garnetx_v4_sampler_word(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f,
                            uint32_t g, uint32_t h, uint32_t i, uint32_t j, uint32_t k, uint32_t l, uint32_t *out) {
    int (*fn)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
              uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *);
    *(void **)&fn = dlsym(realLibrary, "garnetx_v4_sampler_word");
    if (!fn) abort();
    return fn(a, b, c, d, e, f, g, h, i, j, k, l, out);
}

uint32_t garnetx_v4_bicubic_texels(uint32_t fmt, uint32_t swz) {
    uint32_t (*fn)(uint32_t, uint32_t);
    *(void **)&fn = dlsym(realLibrary, "garnetx_v4_bicubic_texels");
    return fn ? fn(fmt, swz) : RDNA4X_V4_BICUBIC_TEXELS_UNBOUND;
}

uint32_t garnetx_v4_int_channels(uint32_t fmt) {
    uint32_t (*fn)(uint32_t);
    *(void **)&fn = dlsym(realLibrary, "garnetx_v4_int_channels");
    return fn ? fn(fmt) : 0u;
}
