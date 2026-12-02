// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Minimal POSIX host-test runner entry for portable Garnet kernel modules.

#include <IOKit/IOLib.h>
#include <IOKit/IOReturn.h>
#include <stdio.h>

int main(void) {
    void *buf = IOMalloc(256u);
    if (!buf) {
        fprintf(stderr, "hosttest: IOMalloc failed\n");
        return 1;
    }
    bzero(buf, 256u);
    IOFree(buf, 256u);
    OSSynchronizeIO();
    if (kIOReturnSuccess != 0) {
        fprintf(stderr, "hosttest: kIOReturnSuccess mismatch\n");
        return 1;
    }
    printf("hosttest: PASS\n");
    return 0;
}
