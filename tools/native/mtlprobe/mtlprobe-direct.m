#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#import <time.h>

@interface NSObject (GarnetMetalInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

static id<MTLDevice> rdna4_direct_device(void) {
    static id<MTLDevice> device;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *path = getenv("RDNA4_METAL_BUNDLE");
        if (!path || path[0] != '/') {
            fprintf(stderr, "RDNA4_METAL_BUNDLE must name the verified bundle\n");
            return;
        }
        NSError *error = nil;
        NSBundle *bundle = [NSBundle bundleWithPath:@(path)];
        if (!bundle || ![bundle loadAndReturnError:&error]) {
            fprintf(stderr, "Bundle load failed: %s\n", error.description.UTF8String);
            return;
        }
        Class cls = [bundle classNamed:@"GarnetDevice"];
        if (!cls) {
            fprintf(stderr, "GarnetDevice class absent from bundle\n");
            return;
        }
        io_service_t accelerator = IOServiceGetMatchingService(kIOMainPortDefault,
                                      IOServiceMatching("GarnetAccelerator"));
        if (!accelerator) {
            fprintf(stderr, "GarnetAccelerator service absent\n");
            return;
        }
        device = [[cls alloc] initWithAcceleratorPort:accelerator];
        // Keep the service port alive for the device's entire process lifetime.
        if (!device) IOObjectRelease(accelerator);
        else fprintf(stderr, "Direct bundle device: %s (class %s)\n",
                     device.name.UTF8String, NSStringFromClass([device class]).UTF8String);
    });
    return device;
}

static NSArray<id<MTLDevice>> *rdna4_direct_devices(void) {
    id<MTLDevice> device = rdna4_direct_device();
    return device ? @[device] : @[];
}

#define MTLCopyAllDevices rdna4_direct_devices
#define MTLCreateSystemDefaultDevice rdna4_direct_device
#define main mtlprobe_orig_main
#include "mtlprobe.m"
#undef main

static uint64_t rdna4_mono_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int sc_compute(uint64_t rid, int haveRid) { return cmd_compute(rid, haveRid, NULL); }
static int sc_quad(uint64_t rid, int haveRid) { return cmd_quad(rid, haveRid, NULL); }
static int sc_sysdraw(uint64_t rid, int haveRid) { return cmd_sysdraw(rid, haveRid, NULL); }
static int sc_windowserver_lut(uint64_t rid, int haveRid) { return cmd_windowserver_lut(rid, haveRid); }

static int cmd_selfcheck(uint64_t rid, int haveRid) {
    static const struct {
        const char *name;
        int (*fn)(uint64_t, int);
    } checks[] = {
        { "compute", sc_compute },
        { "quad", sc_quad },
        { "sysdraw", sc_sysdraw },
        { "windowserver-lut", sc_windowserver_lut },
    };
    uint64_t totalStart = rdna4_mono_ms();
    int failed = 0;
    for (size_t i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
        uint64_t start = rdna4_mono_ms();
        int rc = 2;
        @autoreleasepool {
            rc = checks[i].fn(rid, haveRid);
        }
        uint64_t elapsed = rdna4_mono_ms() - start;
        printf("%s %s %llu\n", rc == 0 ? "PASS" : "FAIL", checks[i].name, (unsigned long long)elapsed);
        fflush(stdout);
        if (rc != 0) failed = 1;
    }
    uint64_t totalElapsed = rdna4_mono_ms() - totalStart;
    printf("TOTAL %llu\n", (unsigned long long)totalElapsed);
    fflush(stdout);
    return failed ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "selfcheck")) {
        uint64_t rid = 0;
        int haveRid = 0;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--registry-id") && i + 1 < argc) {
                rid = strtoull(argv[++i], NULL, 0);
                haveRid = 1;
            } else {
                fprintf(stderr, "unknown arg %s\n", argv[i]);
                return 64;
            }
        }
        return cmd_selfcheck(rid, haveRid);
    }
    return mtlprobe_orig_main(argc, argv);
}
