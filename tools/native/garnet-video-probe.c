#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../src/garnet/src/GarnetNativeABI.h"

static int dump_discovery(void) {
    io_service_t driver = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("GarnetDriver"));
    if (!driver) return 1;
    CFTypeRef property = IORegistryEntryCreateCFProperty(driver, CFSTR("Discovery,Binary"), kCFAllocatorDefault, 0);
    IOObjectRelease(driver);
    if (!property) {
        fputs("No discovery snapshot. Boot with garnet-vcn-discovery=1 to capture it.\n", stderr);
        return 1;
    }
    int result = 1;
    if (CFGetTypeID(property) == CFDataGetTypeID()) {
        CFDataRef data = property;
        const CFIndex bytes = CFDataGetLength(data);
        if (bytes > 0 && bytes <= (10 << 10))
            result = fwrite(CFDataGetBytePtr(data), 1, (size_t)bytes, stdout) != (size_t)bytes || fflush(stdout) != 0;
    }
    CFRelease(property);
    return result;
}

static int probe_app(void) {
    if (geteuid() < 501) {
        fputs("Run this probe as an ordinary macOS user.\n", stderr);
        return 1;
    }
    io_service_t accelerator = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("GarnetAccelerator"));
    if (!accelerator) return 1;
    io_connect_t client = MACH_PORT_NULL;
    kern_return_t status = IOServiceOpen(accelerator, mach_task_self(), RDNA4N_UC_TYPE, &client);
    IOObjectRelease(accelerator);
    printf("GRNT open: %#x\n", status);
    if (status != KERN_SUCCESS) return 1;

    int result = 1;
    const uint64_t hello[] = {RDNA4N_ABI_VERSION, RDNA4N_HELLO_F_MINOR};
    uint64_t reply[4] = {0};
    uint32_t count = 4;
    const size_t page = (size_t)getpagesize();
    void *memory = MAP_FAILED;
    status = IOConnectCallScalarMethod(client, RDNA4N_SEL_HELLO, hello, 2, reply, &count);
    printf("Hello: %#x ABI %u.%u\n", status, (uint32_t)reply[0] & 0xffff, (uint32_t)(reply[0] >> 16));
    if (status != KERN_SUCCESS || count != 4 || (reply[0] & 0xffff) != RDNA4N_ABI_VERSION ||
        (reply[0] >> 16) < RDNA4N_ABI_MINOR) goto done;

    struct rdna4n_info info = {0};
    size_t infoSize = sizeof(info);
    status = IOConnectCallStructMethod(client, RDNA4N_SEL_QUERYINFO, NULL, 0, &info, &infoSize);
    printf("QueryInfo: %#x APP=%d\n", status, !!(info.reserved[3] & RDNA4N_BUDGET_APP));
    if (status != KERN_SUCCESS || infoSize != sizeof(info) || !(info.reserved[3] & RDNA4N_BUDGET_APP)) goto done;

    const uint64_t regRequest[] = {0, 1, UINT32_MAX};
    uint32_t reg = 0;
    size_t regSize = sizeof(reg);
    status = IOConnectCallMethod(client, RDNA4N_SEL_READREGS, regRequest, 3, NULL, 0, NULL, NULL, &reg, &regSize);
    printf("ReadRegs: %#x\n", status);
    if (status != kIOReturnNotPrivileged) goto done;

    memory = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (memory == MAP_FAILED) { perror("mmap"); goto done; }
    *(volatile unsigned char *)memory = 1;
    const uint64_t import[] = {(uintptr_t)memory, page, 0, 0};
    count = 4;
    memset(reply, 0, sizeof(reply));
    status = IOConnectCallScalarMethod(client, RDNA4N_SEL_BO_IMPORT_HOST, import, 4, reply, &count);
    printf("BoImportHost: %#x placed=%#llx bytes=%llu\n", status, (unsigned long long)reply[3], (unsigned long long)reply[1]);
    if (status != KERN_SUCCESS || count != 4 || !reply[0] || reply[0] >= RDNA4N_MAX_BOS || reply[1] != page ||
        !(reply[3] & RDNA4N_PLACED_HOST_IMPORT)) goto done;
    status = IOConnectCallScalarMethod(client, RDNA4N_SEL_BOFREE, reply, 1, NULL, NULL);
    printf("BoFree: %#x\n", status);
    result = status != KERN_SUCCESS;
done:
    IOServiceClose(client);
    if (memory != MAP_FAILED) munmap(memory, page);
    return result;
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "discovery") == 0) return dump_discovery();
    if (argc == 2 && strcmp(argv[1], "app") == 0) return probe_app();
    fprintf(stderr, "usage: %s discovery|app\n", argv[0]);
    return 2;
}
