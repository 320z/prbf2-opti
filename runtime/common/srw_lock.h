#pragma once

#include <windows.h>

namespace propti {

struct SrwSharedGuard {
    SRWLOCK* lock = nullptr;
    explicit SrwSharedGuard(SRWLOCK* l) noexcept : lock(l) {
        if (lock) AcquireSRWLockShared(lock);
    }
    explicit SrwSharedGuard(SRWLOCK& l) noexcept : lock(&l) {
        AcquireSRWLockShared(lock);
    }
    void release() noexcept {
        if (lock) {
            ReleaseSRWLockShared(lock);
            lock = nullptr;
        }
    }
    ~SrwSharedGuard() noexcept {
        if (lock) ReleaseSRWLockShared(lock);
    }
    SrwSharedGuard(const SrwSharedGuard&) = delete;
    SrwSharedGuard& operator=(const SrwSharedGuard&) = delete;
};

struct SrwExclusiveGuard {
    SRWLOCK* lock = nullptr;
    explicit SrwExclusiveGuard(SRWLOCK* l) noexcept : lock(l) {
        if (lock) AcquireSRWLockExclusive(lock);
    }
    explicit SrwExclusiveGuard(SRWLOCK& l) noexcept : lock(&l) {
        AcquireSRWLockExclusive(lock);
    }
    void release() noexcept {
        if (lock) {
            ReleaseSRWLockExclusive(lock);
            lock = nullptr;
        }
    }
    ~SrwExclusiveGuard() noexcept {
        if (lock) ReleaseSRWLockExclusive(lock);
    }
    SrwExclusiveGuard(const SrwExclusiveGuard&) = delete;
    SrwExclusiveGuard& operator=(const SrwExclusiveGuard&) = delete;
};

} // namespace propti
