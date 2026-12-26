#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "config.h"

namespace propti {

using FileIndexLogFn = void (*)(const char* fmt, ...);

// Per-mounted ZIP archive metadata (stored once per archive, ~21 entries typical).
struct ZipArchiveInfo {
    void* arc = nullptr;
    uint32_t mountOff = 0;   // offset into ArchiveSnapshot::nameArena
    uint16_t mountLen = 0;   // length of normalized mount prefix (trailing '/' if non-empty)
    uint8_t cdState = 0;     // 0 = unparsed, 1 = parsed, 2 = failed
    uint8_t pad = 0;
    std::string zipPath;     // real OS path to the ZIP file
};

// Contiguous archive entry sharing string storage & lazy ZIP central-directory metadata.
// Zero tail padding (32 bytes, 8-byte aligned).
struct ArchiveEntry {
    static constexpr uint16_t kMethodUnset = 0xFFFFu;

    uint64_t hash = 0;
    uint32_t nameOff = 0;
    uint32_t localHeaderOff = 0;
    uint32_t compSize = 0;
    uint32_t uncompSize = 0;
    uint16_t nameLen = 0;
    uint16_t mountLen = 0;
    uint16_t zipId = 0;
    uint16_t method = kMethodUnset;

    bool hasCdMeta() const noexcept { return method != kMethodUnset; }
};
static_assert(sizeof(ArchiveEntry) == 32, "ArchiveEntry must be 32 bytes with zero padding");

struct ArchiveHashSlot {
    static constexpr uint32_t kEmptySlot = 0xFFFFFFFFu;

    uint32_t hashTag = 0;
    uint32_t entryIdx = kEmptySlot;
};
static_assert(sizeof(ArchiveHashSlot) == 8, "ArchiveHashSlot must be 8 bytes");

// Immutable ref-counted unified archive index snapshot rebuilt on mount/unmount.
// CD metadata fields (ZipArchiveInfo::cdState and ArchiveEntry::{localHeaderOff,compSize,uncompSize,method})
// are populated lazily under cdLock and are never read on hot FileManager lookup paths.
struct ArchiveSnapshot {
    std::atomic<uint32_t> refCount{1};
    SRWLOCK cdLock = SRWLOCK_INIT;
    std::vector<char> nameArena;
    std::vector<ArchiveEntry> entries;
    std::vector<ArchiveHashSlot> slots;
    std::vector<ZipArchiveInfo> archives;

    std::string_view entryName(const ArchiveEntry& e) const noexcept {
        return std::string_view(nameArena.data() + e.nameOff, e.nameLen);
    }
    std::string_view mountPrefix(const ZipArchiveInfo& z) const noexcept {
        return std::string_view(nameArena.data() + z.mountOff, z.mountLen);
    }

    static uint32_t hashTagOf(uint64_t h) noexcept {
        return static_cast<uint32_t>(h ^ (h >> 32));
    }

    uint32_t findIndex(std::string_view normPath, uint64_t h) const noexcept {
        if (slots.empty()) return ArchiveHashSlot::kEmptySlot;
        const uint32_t mask = static_cast<uint32_t>(slots.size() - 1u);
        const uint32_t tag = hashTagOf(h);
        uint32_t idx = static_cast<uint32_t>(h) & mask;
        for (;;) {
            const ArchiveHashSlot& s = slots[idx];
            if (s.entryIdx == ArchiveHashSlot::kEmptySlot) return ArchiveHashSlot::kEmptySlot;
            if (s.hashTag == tag) {
                const ArchiveEntry& e = entries[s.entryIdx];
                if (e.hash == h && e.nameLen == normPath.size() &&
                    (e.nameLen == 0u ||
                     std::memcmp(nameArena.data() + e.nameOff, normPath.data(), e.nameLen) == 0)) {
                    return s.entryIdx;
                }
            }
            idx = (idx + 1u) & mask;
        }
    }

    const ArchiveEntry* find(std::string_view normPath, uint64_t h) const noexcept {
        const uint32_t i = findIndex(normPath, h);
        return (i == ArchiveHashSlot::kEmptySlot) ? nullptr : &entries[i];
    }

    ArchiveEntry* findMutable(std::string_view normPath, uint64_t h) noexcept {
        const uint32_t i = findIndex(normPath, h);
        return (i == ArchiveHashSlot::kEmptySlot) ? nullptr : &entries[i];
    }
};

// L5: Unified O(1) archive hash index + negative loose-file cache for FileManager.
void installFileIndexHooks(HMODULE exeMod, const Config& cfg, FileIndexLogFn logFn);
void logFileIndexStats(FileIndexLogFn logFn);

// Acquires a retained reference to the current immutable ArchiveSnapshot (building it if dirty).
// Pair every non-null return with releaseArchiveSnapshot().
ArchiveSnapshot* acquireArchiveSnapshot();
void releaseArchiveSnapshot(ArchiveSnapshot* snap) noexcept;

} // namespace propti
