// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
#ifndef GARNET_DALSHIM_IOKIT_IOLOCKS_H
#define GARNET_DALSHIM_IOKIT_IOLOCKS_H

#include <pthread.h>

struct IOLock {
    pthread_mutex_t mtx;
};

extern int gDalShimLockCount;
extern int gDalShimLockAllocFail;

inline IOLock *IOLockAlloc() {
    if (gDalShimLockAllocFail != 0) {
        return nullptr;
    }
    auto *lock = new IOLock{};
    pthread_mutex_init(&lock->mtx, nullptr);
    return lock;
}

inline void IOLockFree(IOLock *lock) {
    if (lock == nullptr) {
        return;
    }
    pthread_mutex_destroy(&lock->mtx);
    delete lock;
}

inline void IOLockLock(IOLock *lock) {
    pthread_mutex_lock(&lock->mtx);
    ++gDalShimLockCount;
}

inline bool IOLockTryLock(IOLock *lock) {
    if (pthread_mutex_trylock(&lock->mtx) != 0) {
        return false;
    }
    ++gDalShimLockCount;
    return true;
}

inline void IOLockUnlock(IOLock *lock) {
    pthread_mutex_unlock(&lock->mtx);
}

#endif
