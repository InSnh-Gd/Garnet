/*
 * garnet_census.h - Clean-room runtime Metal protocol conformance census helper.
 * Inactive unless GARNET_CENSUS=1 is explicitly set in the process environment.
 */
#ifndef GARNET_CENSUS_H
#define GARNET_CENSUS_H

#ifdef __OBJC__
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>

static inline void gm_census_check_class(Class cls, Protocol *proto) {
    const char *env = getenv("GARNET_CENSUS");
    if (!env || env[0] != '1' || !cls || !proto) return;
    unsigned int reqCount = 0;
    struct objc_method_description *reqs =
        protocol_copyMethodDescriptionList(proto, YES, YES, &reqCount);
    unsigned int missing = 0;
    for (unsigned int i = 0; i < reqCount; ++i) {
        if (!class_respondsToSelector(cls, reqs[i].name)) {
            fprintf(stderr, "[garnet-census] %s missing required %s::%s\n",
                    class_getName(cls), protocol_getName(proto), sel_getName(reqs[i].name));
            missing++;
        }
    }
    free(reqs);
    if (missing == 0u) {
        fprintf(stderr, "[garnet-census] %s conforms cleanly to %s (%u required selectors)\n",
                class_getName(cls), protocol_getName(proto), reqCount);
    }
}
#endif

#endif /* GARNET_CENSUS_H */
