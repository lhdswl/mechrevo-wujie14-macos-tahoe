/*
 * IOLocks.h — Host-only pthread_mutex_t shim for IOLock (TSan-instrumented).
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_HOST_SHIM_IOLOCKS_H
#define NINPIA_HOST_SHIM_IOLOCKS_H

#include <cstdlib>
#include <pthread.h>

struct IOLock {
    pthread_mutex_t mu;
};

static inline IOLock *IOLockAlloc() {
    IOLock *l = static_cast<IOLock *>(std::calloc(1u, sizeof(IOLock)));
    if (!l) return nullptr;
    if (pthread_mutex_init(&l->mu, nullptr) != 0) {
        std::free(l);
        return nullptr;
    }
    return l;
}

static inline void IOLockFree(IOLock *l) {
    if (!l) return;
    pthread_mutex_destroy(&l->mu);
    std::free(l);
}

static inline void IOLockLock(IOLock *l) {
    if (l) pthread_mutex_lock(&l->mu);
}

static inline void IOLockUnlock(IOLock *l) {
    if (l) pthread_mutex_unlock(&l->mu);
}

#endif /* NINPIA_HOST_SHIM_IOLOCKS_H */
