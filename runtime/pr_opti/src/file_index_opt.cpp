#include "file_index_opt.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "lifecycle.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "tex_prefetch_opt.h"

namespace propti {

namespace {

using FnOpen = void*(__thiscall*)(void* self, const VC71String* name, int mode, int access, uint32_t a6);
using FnFileExists = bool(__thiscall*)(void* self, const VC71String* name);
using FnGetFilePath = VC71String*(__thiscall*)(void* self, VC71String* outRet, const VC71String* inPath, bool ignoreArchives);
using FnDeleteFile = bool(__thiscall*)(void* self, const VC71String* name);
using FnMoveFile = bool(__thiscall*)(void* self, const VC71String* from, const VC71String* to);
using FnCopyFile = bool(__thiscall*)(void* self, const VC71String* from, const VC71String* to, bool overwrite);
using FnWriteFile = bool(__thiscall*)(void* self, const VC71String* name, const void* buf, uint32_t size, bool append);
using FnMountArchive = void*(__thiscall*)(void* self, const VC71String* arcName, const VC71String* mountPath, bool contentCheck);
using FnUnmountArchive = bool(__thiscall*)(void* self, const VC71String* name);
using FnUnmountAll = void(__thiscall*)(void* self);
using FnAddPath = void(__thiscall*)(void* self, const VC71String* path);
using FnRemovePath = void(__thiscall*)(void* self, const VC71String* path);
using FnRemoveAllPaths = void(__thiscall*)(void* self);
using FnStrCtor = void(__thiscall*)(VC71String* s);
using FnStrCtorCStr = void(__thiscall*)(VC71String* s, const char* cstr);

FnOpen g_origOpen = nullptr;
FnFileExists g_origFileExists = nullptr;
FnGetFilePath g_origGetFilePath = nullptr;
FnDeleteFile g_origDeleteFile = nullptr;
FnMoveFile g_origMoveFile = nullptr;
FnCopyFile g_origCopyFile = nullptr;
FnWriteFile g_origWriteFile = nullptr;
FnMountArchive g_origMountArchive = nullptr;
FnUnmountArchive g_origUnmountArchive = nullptr;
FnUnmountAll g_origUnmountAll = nullptr;
FnAddPath g_origAddPath = nullptr;
FnRemovePath g_origRemovePath = nullptr;
FnRemoveAllPaths g_origRemoveAllPaths = nullptr;
FnStrCtor g_fnStrCtor = nullptr;
FnStrCtorCStr g_fnStrCtorCStr = nullptr;

// Lock ordering: g_arcRwLock -> g_looseCs -> tex_prefetch_opt::g_cs
SRWLOCK g_arcRwLock = SRWLOCK_INIT;
CRITICAL_SECTION g_looseCs;
bool g_looseCsInit = false;
bool g_installed = false;
std::atomic<bool> g_indexDirty{true};
uint64_t g_looseEpoch = 0;

thread_local int t_arcSharedDepth = 0;
thread_local int t_arcExclDepth = 0;

struct ArcSharedGuard {
    bool acquired = false;
    ArcSharedGuard() noexcept {
        if (t_arcExclDepth == 0 && t_arcSharedDepth == 0) {
            AcquireSRWLockShared(&g_arcRwLock);
            acquired = true;
        }
        ++t_arcSharedDepth;
    }
    void release() noexcept {
        --t_arcSharedDepth;
        if (acquired) {
            ReleaseSRWLockShared(&g_arcRwLock);
            acquired = false;
        }
    }
    void reacquire() noexcept {
        if (t_arcExclDepth == 0 && t_arcSharedDepth == 0) {
            AcquireSRWLockShared(&g_arcRwLock);
            acquired = true;
        }
        ++t_arcSharedDepth;
    }
    ~ArcSharedGuard() noexcept {
        --t_arcSharedDepth;
        if (acquired) {
            ReleaseSRWLockShared(&g_arcRwLock);
        }
    }
    ArcSharedGuard(const ArcSharedGuard&) = delete;
    ArcSharedGuard& operator=(const ArcSharedGuard&) = delete;
};

struct ArcExclGuard {
    bool acquired = false;
    ArcExclGuard() noexcept {
        if (t_arcExclDepth == 0) {
            AcquireSRWLockExclusive(&g_arcRwLock);
            acquired = true;
        }
        ++t_arcExclDepth;
    }
    ~ArcExclGuard() noexcept {
        --t_arcExclDepth;
        if (acquired) {
            ReleaseSRWLockExclusive(&g_arcRwLock);
        }
    }
    ArcExclGuard(const ArcExclGuard&) = delete;
    ArcExclGuard& operator=(const ArcExclGuard&) = delete;
};

void* g_fileMgr = nullptr;
ArchiveSnapshot* g_snapshot = nullptr; // protected by g_arcRwLock

// Lazy loose-file caches (only touched on archive MISS or loose-only lookup)
std::unordered_set<std::string> g_looseMissCache;
std::unordered_map<std::string, std::string> g_looseHitCache;
std::unordered_set<std::string> g_looseOnlyMissCache;
std::unordered_map<std::string, std::string> g_looseOnlyHitCache;

std::atomic<uint64_t> g_rebuilds{0};
std::atomic<uint64_t> g_indexedEntries{0};
std::atomic<uint64_t> g_openArcHits{0};
std::atomic<uint64_t> g_openNegHits{0};
std::atomic<uint64_t> g_openFallbacks{0};
std::atomic<uint64_t> g_existsArcHits{0};
std::atomic<uint64_t> g_existsNegHits{0};
std::atomic<uint64_t> g_existsFallbacks{0};
std::atomic<uint64_t> g_pathArcHits{0};
std::atomic<uint64_t> g_pathLooseHits{0};
std::atomic<uint64_t> g_pathNegHits{0};
std::atomic<uint64_t> g_pathFallbacks{0};

struct NormPathBuf {
    char stack[1024];
    std::string heap;
    char* data = stack;
    size_t len = 0u;

    std::string_view view() const noexcept { return std::string_view(data, len); }
    const char* c_str() const noexcept { return data; }
};

bool readVc71StdString(const VC71String* s, std::string& out) {
    const char* p = nullptr;
    size_t len = 0u;
    if (!readVc71StringView(s, p, len)) return false;
    out.assign(p, len);
    return true;
}

// Normalize virtual path to lowercase forward-slash canonical form matching FileManager.
// Uses stack buffer for paths < 1024 bytes; falls back to heap only for >= 1024 bytes.
// Returns false if path is invalid/empty; sets canUseArchive=false for special prefixes.
bool normalizeVirtualPath(const char* raw, size_t len, NormPathBuf& out, bool& canUseArchive) {
    canUseArchive = true;
    out.data = out.stack;
    out.len = 0u;
    if (!raw || len == 0u || len > 4096u || !isReadable(raw, len)) return false;

    size_t cap = sizeof(out.stack);
    if (len >= cap) {
        out.heap.resize(len + 1u);
        out.data = out.heap.data();
        cap = len + 1u;
    }

    char* dst = out.data;
    size_t w = 0u;
    for (size_t i = 0u; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == '\\') c = '/';
        else c = toLowerAscii(c);
        if (c == '/' && w > 0u && dst[w - 1u] == '/') continue;
        if (w + 1u >= cap) return false;
        dst[w++] = static_cast<char>(c);
    }
    dst[w] = '\0';

    std::string_view sv(dst, w);

    // Special macros / absolute / drive-letter / bf2content paths: let original FileManager handle
    if (sv.find("@home@") != std::string_view::npos ||
        sv.find("@root@") != std::string_view::npos ||
        sv.find("bf2content") != std::string_view::npos ||
        sv.find(':') != std::string_view::npos) {
        canUseArchive = false;
        out.len = w;
        return true;
    }

    // Match FileManager::stripModPath: strip prefix before "shaders" when "mods/" is present
    if (sv.find("mods/") != std::string_view::npos) {
        const size_t s = sv.find("shaders");
        if (s != std::string_view::npos && s > 0u) {
            w -= s;
            std::memmove(dst, dst + s, w);
            dst[w] = '\0';
        }
    }

    // Strip leading "./" and "/"
    size_t start = 0u;
    while (start < w) {
        if (dst[start] == '/') {
            ++start;
        } else if (start + 1u < w && dst[start] == '.' && dst[start + 1u] == '/') {
            start += 2u;
        } else {
            break;
        }
    }
    if (start > 0u) {
        w -= start;
        std::memmove(dst, dst + start, w);
        dst[w] = '\0';
    }

    // Resolve ".." segments in-place (zero allocation for <= 64 segments)
    sv = std::string_view(dst, w);
    if (sv.find("..") != std::string_view::npos) {
        constexpr size_t kMaxInlineSegs = 64u;
        size_t segStartsInline[kMaxInlineSegs];
        size_t segLensInline[kMaxInlineSegs];
        size_t segCount = 0u;
        std::vector<size_t> segStartsHeap;
        std::vector<size_t> segLensHeap;
        size_t* segStarts = segStartsInline;
        size_t* segLens = segLensInline;
        size_t segCap = kMaxInlineSegs;

        size_t pos = 0u;
        while (pos < w) {
            const size_t slash = sv.find('/', pos);
            const size_t segEnd = (slash == std::string_view::npos) ? w : slash;
            const size_t segLen = segEnd - pos;
            if (segLen == 2u && dst[pos] == '.' && dst[pos + 1u] == '.') {
                if (segCount > 0u) {
                    --segCount;
                } else {
                    canUseArchive = false;
                    out.len = w;
                    return true;
                }
            } else if (segLen > 0u && !(segLen == 1u && dst[pos] == '.')) {
                if (segCount >= segCap) {
                    const size_t newCap = segCap * 2u;
                    if (segStarts == segStartsInline) {
                        segStartsHeap.assign(segStartsInline, segStartsInline + segCount);
                        segLensHeap.assign(segLensInline, segLensInline + segCount);
                    }
                    segStartsHeap.resize(newCap);
                    segLensHeap.resize(newCap);
                    segStarts = segStartsHeap.data();
                    segLens = segLensHeap.data();
                    segCap = newCap;
                }
                segStarts[segCount] = pos;
                segLens[segCount] = segLen;
                ++segCount;
            }
            if (slash == std::string_view::npos) break;
            pos = slash + 1u;
        }
        size_t nw = 0u;
        for (size_t i = 0u; i < segCount; ++i) {
            if (i > 0u) dst[nw++] = '/';
            if (nw != segStarts[i]) {
                std::memmove(dst + nw, dst + segStarts[i], segLens[i]);
            }
            nw += segLens[i];
        }
        w = nw;
        dst[w] = '\0';
    }

    out.len = w;
    return w > 0u;
}

size_t nextPow2(size_t n) noexcept {
    size_t p = 1u;
    while (p < n) p <<= 1u;
    return p;
}

void growSnapshotTable(ArchiveSnapshot& snap) {
    const size_t newCap = snap.slots.empty() ? 16384u : (snap.slots.size() * 2u);
    snap.slots.assign(newCap, ArchiveHashSlot{});
    const uint32_t mask = static_cast<uint32_t>(newCap - 1u);
    for (uint32_t i = 0u; i < static_cast<uint32_t>(snap.entries.size()); ++i) {
        const uint64_t h = snap.entries[i].hash;
        const uint32_t tag = ArchiveSnapshot::hashTagOf(h);
        uint32_t idx = static_cast<uint32_t>(h) & mask;
        while (snap.slots[idx].entryIdx != ArchiveHashSlot::kEmptySlot) {
            idx = (idx + 1u) & mask;
        }
        snap.slots[idx] = ArchiveHashSlot{tag, i};
    }
}

void clearLooseCaches() {
    EnterCriticalSection(&g_looseCs);
    g_looseMissCache.clear();
    g_looseHitCache.clear();
    g_looseOnlyMissCache.clear();
    g_looseOnlyHitCache.clear();
    ++g_looseEpoch;
    LeaveCriticalSection(&g_looseCs);
}

void releaseSnapshotInternal(ArchiveSnapshot* snap) noexcept {
    if (!snap) return;
    if (snap->refCount.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
        delete snap;
    }
}

// Must be called with g_arcRwLock held exclusively.
void rebuildIndexLocked(void* fileMgr) {
    if (!fileMgr || fileMgr != g_fileMgr) return;

    releaseSnapshotInternal(g_snapshot);
    g_snapshot = nullptr;
    clearLooseCaches();
    g_indexDirty.store(false, std::memory_order_release);
    g_rebuilds.fetch_add(1, std::memory_order_relaxed);

    auto* fmBytes = reinterpret_cast<uint8_t*>(fileMgr);
    const auto* archivesMap = reinterpret_cast<const Vc71MapHead*>(fmBytes + proffsets::exe::kFileMgr_ArchivesOff);
    if (!isReadable(archivesMap, sizeof(Vc71MapHead)) || archivesMap->size == 0u) {
        g_indexedEntries.store(0u, std::memory_order_relaxed);
        return;
    }

    // Pre-pass: estimate total entry count and archive count so hash table & arena allocate once.
    size_t estEntries = 0u;
    size_t estArchives = 0u;
    walkVc71Tree(archivesMap, 1024u, [&](Vc71TreeNode* mountNode) {
        auto* nodeBytes = reinterpret_cast<uint8_t*>(mountNode);
        const auto* vec = reinterpret_cast<const VC71Vector<void*>*>(nodeBytes + 0x28);
        if (!isReadable(vec, sizeof(VC71Vector<void*>)) || !vec->first || !vec->last || vec->last < vec->first) return;
        size_t nArcs = static_cast<size_t>(vec->last - vec->first);
        if (nArcs == 0u || nArcs > 256u || !isReadable(vec->first, nArcs * sizeof(void*))) return;
        for (size_t i = 0u; i < nArcs; ++i) {
            void* arc = vec->first[i];
            if (!arc || !isReadable(arc, proffsets::exe::kZipArchive_EntriesOff + sizeof(Vc71MapHead))) continue;
            const auto* entriesMap = reinterpret_cast<const Vc71MapHead*>(
                reinterpret_cast<uint8_t*>(arc) + proffsets::exe::kZipArchive_EntriesOff);
            if (isReadable(entriesMap, sizeof(Vc71MapHead)) && entriesMap->size <= 250000u) {
                estEntries += entriesMap->size;
                ++estArchives;
            }
        }
    });

    if (estEntries == 0u || estArchives == 0u) {
        g_indexedEntries.store(0u, std::memory_order_relaxed);
        return;
    }

    auto* snap = new ArchiveSnapshot();
    // Maintain load factor <= 0.65 (cap >= ceil(estEntries / 0.65)).
    const size_t minSlots = (estEntries * 20u + 12u) / 13u + 16u;
    const size_t slotCap = nextPow2(minSlots < 1024u ? 1024u : minSlots);
    snap->slots.assign(slotCap, ArchiveHashSlot{});
    snap->entries.reserve(estEntries);
    snap->archives.reserve(estArchives);
    snap->nameArena.reserve(estEntries * 52u + estArchives * 32u);

    char mountStack[512];
    char fullStack[1024];
    std::string fullHeap;

    walkVc71Tree(archivesMap, 1024u, [&](Vc71TreeNode* mountNode) {
        auto* nodeBytes = reinterpret_cast<uint8_t*>(mountNode);
        const auto* keyStr = reinterpret_cast<const VC71String*>(nodeBytes + 0x0C);
        const auto* vec = reinterpret_cast<const VC71Vector<void*>*>(nodeBytes + 0x28);

        const char* mountPtr = nullptr;
        size_t mountRawLen = 0u;
        if (!readVc71StringView(keyStr, mountPtr, mountRawLen)) return;
        if (!isReadable(vec, sizeof(VC71Vector<void*>)) || !vec->first || !vec->last || vec->last < vec->first) return;
        size_t nArcs = static_cast<size_t>(vec->last - vec->first);
        if (nArcs == 0u || nArcs > 256u || !isReadable(vec->first, nArcs * sizeof(void*))) return;

        // Normalize mount prefix: lowercase, '/' separator, strip leading '/', ensure trailing '/' if non-empty.
        if (mountRawLen + 2u > sizeof(mountStack)) return;
        size_t normMountLen = 0u;
        for (size_t i = 0u; i < mountRawLen; ++i) {
            unsigned char c = static_cast<unsigned char>(mountPtr[i]);
            if (c == '\\') c = '/';
            else c = toLowerAscii(c);
            if (normMountLen == 0u && c == '/') continue;
            if (c == '/' && normMountLen > 0u && mountStack[normMountLen - 1u] == '/') continue;
            mountStack[normMountLen++] = static_cast<char>(c);
        }
        if (normMountLen > 0u && mountStack[normMountLen - 1u] != '/') {
            mountStack[normMountLen++] = '/';
        }
        if (normMountLen > 65535u) return;
        mountStack[normMountLen] = '\0';

        for (size_t i = 0u; i < nArcs; ++i) {
            void* arc = vec->first[i];
            if (!arc || !isReadable(arc, proffsets::exe::kZipArchive_EntriesOff + sizeof(Vc71MapHead))) continue;
            if (snap->archives.size() >= 65535u) return;

            auto* arcBytes = reinterpret_cast<uint8_t*>(arc);
            const auto* entriesMap = reinterpret_cast<const Vc71MapHead*>(arcBytes + proffsets::exe::kZipArchive_EntriesOff);

            ZipArchiveInfo zinfo;
            zinfo.arc = arc;
            zinfo.mountOff = static_cast<uint32_t>(snap->nameArena.size());
            zinfo.mountLen = static_cast<uint16_t>(normMountLen);
            if (normMountLen > 0u) {
                snap->nameArena.insert(snap->nameArena.end(), mountStack, mountStack + normMountLen);
            }
            if (isReadable(arc, proffsets::exe::kZipArchive_FilenameOff + sizeof(VC71String))) {
                const auto* fnStr = reinterpret_cast<const VC71String*>(
                    arcBytes + proffsets::exe::kZipArchive_FilenameOff);
                readVc71StdString(fnStr, zinfo.zipPath);
            }
            const uint16_t zipId = static_cast<uint16_t>(snap->archives.size());
            snap->archives.push_back(std::move(zinfo));

            walkVc71Tree(entriesMap, 250000u, [&](Vc71TreeNode* entNode) {
                const auto* entStr = reinterpret_cast<const VC71String*>(reinterpret_cast<uint8_t*>(entNode) + 0x0C);
                const char* entPtr = nullptr;
                size_t entLen = 0u;
                if (!readVc71StringView(entStr, entPtr, entLen) || entLen == 0u) return;

                const size_t maxFull = normMountLen + entLen + 1u;
                char* fullBuf = fullStack;
                size_t fullCap = sizeof(fullStack);
                if (maxFull > fullCap) {
                    fullHeap.resize(maxFull);
                    fullBuf = fullHeap.data();
                    fullCap = maxFull;
                }
                size_t fullLen = 0u;
                if (normMountLen > 0u) {
                    std::memcpy(fullBuf, mountStack, normMountLen);
                    fullLen = normMountLen;
                }
                if (!appendNormalizedArchiveEntry(fullBuf, fullCap, fullLen, entPtr, entLen)) return;
                if (fullLen == 0u || fullLen > 65535u) return;

                // Maintain load factor <= 0.65 (entries * 20 >= slots * 13 => grow)
                if (snap->entries.size() * 20u >= snap->slots.size() * 13u) {
                    growSnapshotTable(*snap);
                }

                const uint64_t h = fnv1a64(fullBuf, fullLen);
                const uint32_t tag = ArchiveSnapshot::hashTagOf(h);
                const uint32_t mask = static_cast<uint32_t>(snap->slots.size() - 1u);
                uint32_t idx = static_cast<uint32_t>(h) & mask;
                while (snap->slots[idx].entryIdx != ArchiveHashSlot::kEmptySlot) {
                    const ArchiveHashSlot& existingSlot = snap->slots[idx];
                    if (existingSlot.hashTag == tag) {
                        const ArchiveEntry& existing = snap->entries[existingSlot.entryIdx];
                        if (existing.hash == h && existing.nameLen == fullLen &&
                            std::memcmp(snap->nameArena.data() + existing.nameOff, fullBuf, fullLen) == 0) {
                            return; // First mounted archive wins
                        }
                    }
                    idx = (idx + 1u) & mask;
                }

                if (snap->nameArena.size() > 0xFFFF0000u) return;
                const uint32_t nameOff = static_cast<uint32_t>(snap->nameArena.size());
                snap->nameArena.insert(snap->nameArena.end(), fullBuf, fullBuf + fullLen);

                const uint32_t newEntryIdx = static_cast<uint32_t>(snap->entries.size());
                ArchiveEntry e;
                e.hash = h;
                e.nameOff = nameOff;
                e.localHeaderOff = 0u;
                e.compSize = 0u;
                e.uncompSize = 0u;
                e.nameLen = static_cast<uint16_t>(fullLen);
                e.mountLen = static_cast<uint16_t>(normMountLen);
                e.zipId = zipId;
                e.method = ArchiveEntry::kMethodUnset;
                snap->entries.push_back(e);
                snap->slots[idx] = ArchiveHashSlot{tag, newEntryIdx};
            });
        }
    });

    g_indexedEntries.store(snap->entries.size(), std::memory_order_relaxed);
    g_snapshot = snap;
}

// Ensures g_snapshot is built while holding ArcSharedGuard (upgrades briefly if dirty).
ArchiveSnapshot* ensureSnapshotShared(void* fileMgr, ArcSharedGuard& guard) {
    if (g_indexDirty.load(std::memory_order_acquire)) {
        if (t_arcExclDepth == 0 && t_arcSharedDepth == 1) {
            guard.release();
            {
                ArcExclGuard excl;
                if (g_indexDirty.load(std::memory_order_acquire)) {
                    rebuildIndexLocked(fileMgr);
                }
            }
            guard.reacquire();
        } else {
            return nullptr;
        }
    }
    return g_indexDirty.load(std::memory_order_acquire) ? nullptr : g_snapshot;
}

void invalidateAll() {
    releaseSnapshotInternal(g_snapshot);
    g_snapshot = nullptr;
    g_indexDirty.store(true, std::memory_order_release);
    clearLooseCaches();
    invalidatePrefetchCdCache();
}

void invalidateLooseOnly() {
    clearLooseCaches();
}

PR_HOOK_ALIGN void* __fastcall hookOpen(void* self, void* /*edx*/, const VC71String* name, int mode, int access, uint32_t a6) {
    // BF2 IFileSystem::FILEMODE_READ == 2; access 1 or 2 are write modes.
    if (mode != 2 || access == 1 || access == 2 || !name) {
        invalidateLooseOnly();
        void* r = g_origOpen(self, name, mode, access, a6);
        invalidateLooseOnly();
        return r;
    }

    if (self != g_fileMgr || t_arcExclDepth > 0) {
        g_openFallbacks.fetch_add(1, std::memory_order_relaxed);
        return g_origOpen(self, name, mode, access, a6);
    }

    const char* raw = nullptr;
    size_t rawLen = 0u;
    if (!readVc71StringView(name, raw, rawLen)) {
        g_openFallbacks.fetch_add(1, std::memory_order_relaxed);
        return g_origOpen(self, name, mode, access, a6);
    }

    NormPathBuf norm;
    bool canArc = false;
    if (!normalizeVirtualPath(raw, rawLen, norm, canArc)) {
        g_openFallbacks.fetch_add(1, std::memory_order_relaxed);
        return g_origOpen(self, name, mode, access, a6);
    }

    const std::string_view normView = norm.view();
    uint64_t normHash = 0u;
    if (canArc) {
        normHash = fnv1a64(normView.data(), normView.size());
        if (void* prefetched = tryTakePrefetchedTextureStream(normView, normHash)) {
            *reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(self) + proffsets::exe::kFileMgr_LastFromArchiveOff) = 1;
            g_openArcHits.fetch_add(1, std::memory_order_relaxed);
            return prefetched;
        }
    }

    void* winnerArc = nullptr;
    {
        ArcSharedGuard arcGuard;
        ArchiveSnapshot* snap = ensureSnapshotShared(self, arcGuard);
        if (canArc && snap) {
            if (const ArchiveEntry* e = snap->find(normView, normHash)) {
                winnerArc = snap->archives[e->zipId].arc;
            }
        }
        if (winnerArc) {
            void** arcVt = *reinterpret_cast<void***>(winnerArc);
            auto arcOpen = reinterpret_cast<FnOpen>(arcVt[0x18 / 4]);
            void* stream = arcOpen(winnerArc, name, mode, access, a6);
            if (stream) {
                *reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(self) + proffsets::exe::kFileMgr_LastFromArchiveOff) = 1;
                g_openArcHits.fetch_add(1, std::memory_order_relaxed);
                return stream;
            }
        }
    }

    bool negHit = false;
    uint64_t epoch = 0u;
    std::string missKey;
    if (canArc) {
        missKey.assign(normView.data(), normView.size());
        EnterCriticalSection(&g_looseCs);
        epoch = g_looseEpoch;
        if (g_looseMissCache.find(missKey) != g_looseMissCache.end()) {
            negHit = true;
        }
        LeaveCriticalSection(&g_looseCs);
    }

    if (negHit) {
        *reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(self) + proffsets::exe::kFileMgr_LastFromArchiveOff) = 0;
        g_openNegHits.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }

    g_openFallbacks.fetch_add(1, std::memory_order_relaxed);
    void* res = g_origOpen(self, name, mode, access, a6);
    if (!res && canArc) {
        EnterCriticalSection(&g_looseCs);
        if (g_looseEpoch == epoch && g_looseMissCache.size() < 65536u) {
            g_looseMissCache.insert(std::move(missKey));
        }
        LeaveCriticalSection(&g_looseCs);
    }
    return res;
}

PR_HOOK_ALIGN bool __fastcall hookFileExists(void* self, void* /*edx*/, const VC71String* name) {
    if (!name) return g_origFileExists(self, name);
    if (self != g_fileMgr || t_arcExclDepth > 0) {
        g_existsFallbacks.fetch_add(1, std::memory_order_relaxed);
        return g_origFileExists(self, name);
    }

    const char* raw = nullptr;
    size_t rawLen = 0u;
    if (!readVc71StringView(name, raw, rawLen)) {
        g_existsFallbacks.fetch_add(1, std::memory_order_relaxed);
        return g_origFileExists(self, name);
    }

    NormPathBuf norm;
    bool canArc = false;
    if (!normalizeVirtualPath(raw, rawLen, norm, canArc)) {
        g_existsFallbacks.fetch_add(1, std::memory_order_relaxed);
        return g_origFileExists(self, name);
    }

    const std::string_view normView = norm.view();
    if (canArc) {
        const uint64_t normHash = fnv1a64(normView.data(), normView.size());
        ArcSharedGuard arcGuard;
        ArchiveSnapshot* snap = ensureSnapshotShared(self, arcGuard);
        if (snap && snap->find(normView, normHash) != nullptr) {
            g_existsArcHits.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }

    bool negHit = false;
    uint64_t epoch = 0u;
    std::string missKey;
    if (canArc) {
        missKey.assign(normView.data(), normView.size());
        EnterCriticalSection(&g_looseCs);
        epoch = g_looseEpoch;
        if (g_looseMissCache.find(missKey) != g_looseMissCache.end()) {
            negHit = true;
        }
        LeaveCriticalSection(&g_looseCs);
    }

    if (negHit) {
        g_existsNegHits.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    g_existsFallbacks.fetch_add(1, std::memory_order_relaxed);
    bool exists = g_origFileExists(self, name);
    if (!exists && canArc) {
        EnterCriticalSection(&g_looseCs);
        if (g_looseEpoch == epoch && g_looseMissCache.size() < 65536u) {
            g_looseMissCache.insert(std::move(missKey));
        }
        LeaveCriticalSection(&g_looseCs);
    }
    return exists;
}

PR_HOOK_ALIGN VC71String* __fastcall hookGetFilePath(
    void* self, void* /*edx*/, VC71String* outRet, const VC71String* inPath, bool ignoreArchives) {
    if (!outRet || !inPath || !g_fnStrCtor || !g_fnStrCtorCStr ||
        self != g_fileMgr || t_arcExclDepth > 0) {
        g_pathFallbacks.fetch_add(1, std::memory_order_relaxed);
        return g_origGetFilePath(self, outRet, inPath, ignoreArchives);
    }

    const char* raw = nullptr;
    size_t rawLen = 0u;
    if (!readVc71StringView(inPath, raw, rawLen)) {
        g_pathFallbacks.fetch_add(1, std::memory_order_relaxed);
        return g_origGetFilePath(self, outRet, inPath, ignoreArchives);
    }

    NormPathBuf norm;
    bool canArc = false;
    if (!normalizeVirtualPath(raw, rawLen, norm, canArc) || !canArc) {
        g_pathFallbacks.fetch_add(1, std::memory_order_relaxed);
        return g_origGetFilePath(self, outRet, inPath, ignoreArchives);
    }

    const std::string_view normView = norm.view();
    if (!ignoreArchives) {
        const uint64_t normHash = fnv1a64(normView.data(), normView.size());
        ArcSharedGuard arcGuard;
        ArchiveSnapshot* snap = ensureSnapshotShared(self, arcGuard);
        if (snap && snap->find(normView, normHash) != nullptr) {
            g_fnStrCtorCStr(outRet, norm.c_str());
            g_pathArcHits.fetch_add(1, std::memory_order_relaxed);
            return outRet;
        }
    }

    bool negHit = false;
    bool looseHit = false;
    std::string resolved;
    uint64_t epoch = 0u;
    std::string key(normView.data(), normView.size());
    {
        EnterCriticalSection(&g_looseCs);
        epoch = g_looseEpoch;
        if (ignoreArchives) {
            if (g_looseOnlyMissCache.find(key) != g_looseOnlyMissCache.end()) {
                negHit = true;
            } else {
                auto lit = g_looseOnlyHitCache.find(key);
                if (lit != g_looseOnlyHitCache.end()) {
                    resolved = lit->second;
                    looseHit = true;
                }
            }
        } else {
            if (g_looseMissCache.find(key) != g_looseMissCache.end()) {
                negHit = true;
            } else {
                auto lit = g_looseHitCache.find(key);
                if (lit != g_looseHitCache.end()) {
                    resolved = lit->second;
                    looseHit = true;
                }
            }
        }
        LeaveCriticalSection(&g_looseCs);
    }

    if (negHit) {
        g_fnStrCtor(outRet);
        g_pathNegHits.fetch_add(1, std::memory_order_relaxed);
        return outRet;
    }
    if (looseHit) {
        g_fnStrCtorCStr(outRet, resolved.c_str());
        g_pathLooseHits.fetch_add(1, std::memory_order_relaxed);
        return outRet;
    }

    g_pathFallbacks.fetch_add(1, std::memory_order_relaxed);
    VC71String* ret = g_origGetFilePath(self, outRet, inPath, ignoreArchives);
    if (ret && isReadable(ret, sizeof(VC71String))) {
        if (ret->size == 0u) {
            EnterCriticalSection(&g_looseCs);
            if (g_looseEpoch == epoch) {
                auto& missSet = ignoreArchives ? g_looseOnlyMissCache : g_looseMissCache;
                if (missSet.size() < 65536u) missSet.insert(std::move(key));
            }
            LeaveCriticalSection(&g_looseCs);
        } else if (ret->size < 1024u) {
            std::string diskPath;
            if (readVc71StdString(ret, diskPath) && !diskPath.empty()) {
                EnterCriticalSection(&g_looseCs);
                if (g_looseEpoch == epoch) {
                    auto& hitMap = ignoreArchives ? g_looseOnlyHitCache : g_looseHitCache;
                    if (hitMap.size() < 65536u) hitMap.emplace(std::move(key), std::move(diskPath));
                }
                LeaveCriticalSection(&g_looseCs);
            }
        }
    }
    return ret;
}

PR_HOOK_ALIGN bool __fastcall hookDeleteFile(void* self, void* /*edx*/, const VC71String* name) {
    invalidateLooseOnly();
    bool r = g_origDeleteFile(self, name);
    invalidateLooseOnly();
    return r;
}
PR_HOOK_ALIGN bool __fastcall hookMoveFile(void* self, void* /*edx*/, const VC71String* from, const VC71String* to) {
    invalidateLooseOnly();
    bool r = g_origMoveFile(self, from, to);
    invalidateLooseOnly();
    return r;
}
PR_HOOK_ALIGN bool __fastcall hookCopyFile(void* self, void* /*edx*/, const VC71String* from, const VC71String* to, bool overwrite) {
    invalidateLooseOnly();
    bool r = g_origCopyFile(self, from, to, overwrite);
    invalidateLooseOnly();
    return r;
}
PR_HOOK_ALIGN bool __fastcall hookWriteFile(void* self, void* /*edx*/, const VC71String* name, const void* buf, uint32_t sz, bool append) {
    invalidateLooseOnly();
    bool r = g_origWriteFile(self, name, buf, sz, append);
    invalidateLooseOnly();
    return r;
}
PR_HOOK_ALIGN void* __fastcall hookMountArchive(void* self, void* /*edx*/, const VC71String* arcName, const VC71String* mountPath, bool cc) {
    ArcExclGuard arcGuard;
    invalidateAll();
    void* r = g_origMountArchive(self, arcName, mountPath, cc);
    invalidateAll();
    return r;
}
PR_HOOK_ALIGN bool __fastcall hookUnmountArchive(void* self, void* /*edx*/, const VC71String* name) {
    ArcExclGuard arcGuard;
    invalidateAll();
    bool r = g_origUnmountArchive(self, name);
    invalidateAll();
    return r;
}
PR_HOOK_ALIGN void __fastcall hookUnmountAll(void* self, void* /*edx*/) {
    {
        ArcExclGuard arcGuard;
        invalidateAll();
        g_origUnmountAll(self);
        invalidateAll();
    }
    propti::notifyLevelReset();
}
PR_HOOK_ALIGN void __fastcall hookAddPath(void* self, void* /*edx*/, const VC71String* path) {
    g_origAddPath(self, path);
    invalidateLooseOnly();
}
PR_HOOK_ALIGN void __fastcall hookRemovePath(void* self, void* /*edx*/, const VC71String* path) {
    g_origRemovePath(self, path);
    invalidateLooseOnly();
}
PR_HOOK_ALIGN void __fastcall hookRemoveAllPaths(void* self, void* /*edx*/) {
    g_origRemoveAllPaths(self);
    invalidateLooseOnly();
}

} // namespace

void installFileIndexHooks(HMODULE exeMod, const Config& cfg, FileIndexLogFn logFn) {
    if (!cfg.optFastArchiveIndex || !exeMod || g_installed) return;

    if (!g_looseCsInit) {
        InitializeCriticalSection(&g_looseCs);
        g_looseCsInit = true;
    }

    uintptr_t exeBase = reinterpret_cast<uintptr_t>(exeMod);
    void** fmGlobal = reinterpret_cast<void**>(exeBase + proffsets::exe::kGlobal_FileManager);
    if (!isReadable(fmGlobal, sizeof(void*)) || !*fmGlobal || !isReadable(*fmGlobal, sizeof(void*))) {
        if (logFn) logFn("L5 fast_archive_index: FileManager singleton not ready");
        return;
    }
    g_fileMgr = *fmGlobal;
    void** vt = *reinterpret_cast<void***>(*fmGlobal);
    void** expectedVt = reinterpret_cast<void**>(exeBase + proffsets::exe::kVtable_FileManager);
    if (vt != expectedVt) {
        if (logFn) {
            logFn("L5 fast_archive_index: FileManager vtable mismatch (actual=%p expected=%p)",
                  vt, expectedVt);
        }
        return;
    }

    struct SlotSpec {
        int slot;
        uintptr_t expectedRva;
        const char* name;
        void* hookFn;
        void** outOrig;
    };
    using namespace proffsets::exe;
    const SlotSpec kSlots[12] = {
        {0x18 / 4, kFn_FileMgr_Open,           "Open",           reinterpret_cast<void*>(&hookOpen),           reinterpret_cast<void**>(&g_origOpen)},
        {0x1C / 4, kFn_FileMgr_FileExists,     "FileExists",     reinterpret_cast<void*>(&hookFileExists),     reinterpret_cast<void**>(&g_origFileExists)},
        {0x20 / 4, kFn_FileMgr_DeleteFile,     "DeleteFile",     reinterpret_cast<void*>(&hookDeleteFile),     reinterpret_cast<void**>(&g_origDeleteFile)},
        {0x24 / 4, kFn_FileMgr_MoveFile,       "MoveFile",       reinterpret_cast<void*>(&hookMoveFile),       reinterpret_cast<void**>(&g_origMoveFile)},
        {0x28 / 4, kFn_FileMgr_CopyFile,       "CopyFile",       reinterpret_cast<void*>(&hookCopyFile),       reinterpret_cast<void**>(&g_origCopyFile)},
        {0x30 / 4, kFn_FileMgr_WriteFile,      "WriteFile",      reinterpret_cast<void*>(&hookWriteFile),      reinterpret_cast<void**>(&g_origWriteFile)},
        {0x7C / 4, kFn_FileMgr_MountArchive,   "MountArchive",   reinterpret_cast<void*>(&hookMountArchive),   reinterpret_cast<void**>(&g_origMountArchive)},
        {0x80 / 4, kFn_FileMgr_UnmountArchive, "UnmountArchive", reinterpret_cast<void*>(&hookUnmountArchive), reinterpret_cast<void**>(&g_origUnmountArchive)},
        {0x84 / 4, kFn_FileMgr_UnmountAll,     "UnmountAll",     reinterpret_cast<void*>(&hookUnmountAll),     reinterpret_cast<void**>(&g_origUnmountAll)},
        {0x98 / 4, kFn_FileMgr_AddPath,        "AddPath",        reinterpret_cast<void*>(&hookAddPath),        reinterpret_cast<void**>(&g_origAddPath)},
        {0x9C / 4, kFn_FileMgr_RemovePath,     "RemovePath",     reinterpret_cast<void*>(&hookRemovePath),     reinterpret_cast<void**>(&g_origRemovePath)},
        {0xA0 / 4, kFn_FileMgr_RemoveAllPaths, "RemoveAllPaths", reinterpret_cast<void*>(&hookRemoveAllPaths), reinterpret_cast<void**>(&g_origRemoveAllPaths)},
    };

    // Phase 1: validate every slot against expected retail RVAs before modifying any slot.
    for (const auto& s : kSlots) {
        void* expectedFn = reinterpret_cast<void*>(exeBase + s.expectedRva);
        if (!isReadable(&vt[s.slot], sizeof(void*)) || vt[s.slot] != expectedFn) {
            if (logFn) {
                logFn("L5 fast_archive_index: slot %s[%d] mismatch (actual=%p expected=%p), aborting",
                      s.name, s.slot, isReadable(&vt[s.slot], sizeof(void*)) ? vt[s.slot] : nullptr, expectedFn);
            }
            return;
        }
    }

    auto readIat = [&](uintptr_t rva) -> void* {
        void** slot = reinterpret_cast<void**>(exeBase + rva);
        return isReadable(slot, sizeof(void*)) ? *slot : nullptr;
    };
    g_fnStrCtor       = reinterpret_cast<FnStrCtor>(readIat(proffsets::exe::kIat_Vc71Str_Ctor));
    g_fnStrCtorCStr   = reinterpret_cast<FnStrCtorCStr>(readIat(proffsets::exe::kIat_Vc71Str_CtorCStr));

    // Phase 2: patch all 12 core verified slots + L5v2 GetFilePath (+0xB0).
    int ok = 0;
    for (const auto& s : kSlots) {
        const uintptr_t expectedFn = exeBase + s.expectedRva;
        if (patchVtableSlot(vt, static_cast<size_t>(s.slot), expectedFn, s.hookFn, s.outOrig, logFn, s.name)) {
            ++ok;
        }
    }

    int extraOk = 0;
    if (g_fnStrCtor && g_fnStrCtorCStr) {
        if (patchVtableSlot(vt, 0xB0 / 4, exeBase + kFn_FileMgr_GetFilePath,
                            reinterpret_cast<const void*>(&hookGetFilePath),
                            reinterpret_cast<void**>(&g_origGetFilePath), logFn, "GetFilePath")) {
            ++extraOk;
        }
    }

    g_installed = (ok == 12);
    if (logFn) {
        logFn("L5 fast_archive_index installed: %d/12 core + %d/1 path slot (fm=%p vt=%p)",
              ok, extraOk, *fmGlobal, vt);
    }
}

ArchiveSnapshot* acquireArchiveSnapshot() {
    if (!g_installed || !g_fileMgr || t_arcExclDepth > 0) return nullptr;
    ArcSharedGuard arcGuard;
    ArchiveSnapshot* snap = ensureSnapshotShared(g_fileMgr, arcGuard);
    if (!snap) return nullptr;
    snap->refCount.fetch_add(1u, std::memory_order_relaxed);
    return snap;
}

void releaseArchiveSnapshot(ArchiveSnapshot* snap) noexcept {
    releaseSnapshotInternal(snap);
}

void logFileIndexStats(FileIndexLogFn logFn) {
    if (!logFn || !g_installed) return;
    logFn("L5 fast_archive_index stats: rebuilds=%llu indexed=%llu | open(arcHit=%llu negHit=%llu fb=%llu) | exists(arcHit=%llu negHit=%llu fb=%llu) | path(arc=%llu loose=%llu neg=%llu fb=%llu)",
          static_cast<unsigned long long>(g_rebuilds.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_indexedEntries.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_openArcHits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_openNegHits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_openFallbacks.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_existsArcHits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_existsNegHits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_existsFallbacks.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_pathArcHits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_pathLooseHits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_pathNegHits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_pathFallbacks.load(std::memory_order_relaxed)));
}

} // namespace propti
