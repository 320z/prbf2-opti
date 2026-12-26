#pragma once

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "file_index_opt.h"
#include "prefetch_mem_stream.h"
#include "zlib.h"

namespace propti {

inline uint16_t rd16(const uint8_t* p) noexcept {
    uint16_t v;
    std::memcpy(&v, p, 2);
    return v;
}

inline uint32_t rd32(const uint8_t* p) noexcept {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

// Per-worker flat handle cache indexed by uint16_t zipId (64 inline slots, zero hash overhead).
struct WorkerHandles {
    static constexpr size_t kInlineMax = 64u;
    HANDLE inlineH[kInlineMax];
    std::vector<HANDLE> extraH;

    WorkerHandles() noexcept {
        for (size_t i = 0u; i < kInlineMax; ++i) inlineH[i] = INVALID_HANDLE_VALUE;
    }
    ~WorkerHandles() noexcept { closeAll(); }

    inline HANDLE getOrOpen(const ArchiveSnapshot* snap, uint16_t zipId) {
        if (zipId < kInlineMax) {
            HANDLE h = inlineH[zipId];
            if (h != INVALID_HANDLE_VALUE) return h;
        }
        return getOrOpenSlow(snap, zipId);
    }

    HANDLE getOrOpenSlow(const ArchiveSnapshot* snap, uint16_t zipId);
    void closeAll() noexcept;
};

// Positional read via OVERLAPPED on synchronous handle (eliminates SetFilePointerEx syscall).
bool readAt(HANDLE h, uint64_t off, void* buf, uint32_t len) noexcept;

// Parses a mounted ZIP's central directory lazily on workers with zero disk I/O under cdLock.
// Writes parsed offsets directly into matching entries inside the unified ArchiveSnapshot.
// cdState: 0 = unparsed, 1 = parsed, 2 = failed, 3 = parsing.
bool ensureZipCdParsed(ArchiveSnapshot* snap, uint16_t zipId, const std::atomic<bool>& cancelFlag);

// Reads and inflates a single ZIP entry into outBuf using per-worker handles and z_stream.
bool inflateJob(const ArchiveSnapshot* snap, const ArchiveEntry& entry,
                WorkerHandles& handles, RawBuffer& compBuf, RawBuffer& outBuf,
                z_stream& zs, bool& zsOk) noexcept;

} // namespace propti
