/*
 * garnet_census.h - Runtime Metal protocol conformance census helper.
 * Inactive unless GARNET_CENSUS=1 is explicitly set in the process environment.
 */
#ifndef GARNET_CENSUS_H
#define GARNET_CENSUS_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* Returns true when an optional Metal protocol selector belongs to an Apple-GPU-only
 * capability family (TBDR tile shaders, imageblocks, residency sets, tensors, ASTC,
 * lossless texture compression flushes, virtual substreams, resource groups/cache hints,
 * or Apple motion estimation) that should not be flagged as a gap on discrete AMD GPUs.
 * Sparse-texture tile helpers (e.g. convertSparseTileRegions:, tileSizeWithSparsePageSize:)
 * remain audited (return false). */
static inline bool gm_census_optional_selector_ignored(const char *proto_name,
                                                       const char *sel_name) {
    (void)proto_name;
    if (!sel_name || !sel_name[0]) return true;

    static const char *const k_ignored_substrings[] = {
        /* TBDR tile shading (excludes sparse tile helpers like convertSparseTileRegions:) */
        "TileDescriptor",
        "TileRenderPipeline",
        "ThreadsPerTile",
        "setTile",
        "resetTileCondition",
        /* On-chip TBDR imageblocks */
        "Imageblock",
        "imageblock",
        /* Residency sets */
        "ResidencySet",
        "residencySet",
        /* Tensors */
        "Tensor",
        "tensor",
        /* Apple-GPU-only families & TBDR features */
        "ASTCPixelFormats",
        "TextureAccessCounters",
        "CompressedTextureReinterpretationFlush",
        "UncompressedToCompressedFlush",
        "newCompressedTextureView",
        "VirtualSubstream",
        "ComputeSubstreams",
        "setSubstream:",
        "substreamCount:",
        "ResourceGroup",
        "CacheHint",
        "MotionEstimationPipeline",
        "QuadDataSharing",
        "ClampToHalfBorder",
        "RGB10A2Gamma",
    };
    for (size_t i = 0u; i < sizeof(k_ignored_substrings) / sizeof(k_ignored_substrings[0]); ++i) {
        if (strstr(sel_name, k_ignored_substrings[i]) != NULL) return true;
    }
    if (strcmp(sel_name, "tileWidth") == 0 || strcmp(sel_name, "tileHeight") == 0) {
        return true;
    }
    return false;
}

#ifdef __OBJC__
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>

static inline void gm_census_check_class(Class cls, Protocol *proto) {
    const char *env = getenv("GARNET_CENSUS");
    if (!env || env[0] != '1' || !cls || !proto) return;

    const char *clsName = class_getName(cls);
    const char *protoName = protocol_getName(proto);

    unsigned int reqCount = 0u;
    struct objc_method_description *reqs =
        protocol_copyMethodDescriptionList(proto, YES, YES, &reqCount);
    unsigned int reqMissing = 0u;
    for (unsigned int i = 0u; i < reqCount; ++i) {
        if (!class_respondsToSelector(cls, reqs[i].name)) {
            fprintf(stderr, "[garnet-census] %s missing required %s::%s\n",
                    clsName, protoName, sel_getName(reqs[i].name));
            reqMissing++;
        }
    }
    free(reqs);

    unsigned int optCount = 0u;
    struct objc_method_description *opts =
        protocol_copyMethodDescriptionList(proto, NO, YES, &optCount);
    unsigned int optImpl = 0u;
    unsigned int optIgnored = 0u;
    unsigned int optMissing = 0u;
    for (unsigned int i = 0u; i < optCount; ++i) {
        if (class_respondsToSelector(cls, opts[i].name)) {
            optImpl++;
            continue;
        }
        const char *selName = sel_getName(opts[i].name);
        if (gm_census_optional_selector_ignored(protoName, selName)) {
            optIgnored++;
            continue;
        }
        fprintf(stderr, "[garnet-census] %s missing optional %s::%s\n",
                clsName, protoName, selName);
        optMissing++;
    }
    free(opts);

    if (reqMissing == 0u) {
        if (optCount > 0u) {
            fprintf(stderr,
                    "[garnet-census] %s conforms cleanly to %s (%u required; optional %u/%u implemented, %u ignored, %u missing)\n",
                    clsName, protoName, reqCount, optImpl, optCount, optIgnored, optMissing);
        } else {
            fprintf(stderr, "[garnet-census] %s conforms cleanly to %s (%u required selectors)\n",
                    clsName, protoName, reqCount);
        }
    }
}
#endif

#endif /* GARNET_CENSUS_H */
