#include "tex_prefetch_opt.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "file_index_opt.h"
#include "load_opt.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "zlib.h"

namespace propti {

namespace {

constexpr size_t kMaxInflightBytes = 48u * 1024u * 1024u;
constexpr size_t kMaxRetainedCompBufBytes = 4u * 1024u * 1024u;
constexpr int kNumPrefetchWorkers = 4;
constexpr int kMaxPrefetchWorkers = 6;
constexpr size_t kMaxSoundHints = 8192u;
constexpr uint32_t kEmptySlot = 0xFFFFFFFFu;

// RAII uninitialized buffer (eliminates std::vector::resize zero-fill overhead on ZIP reads/inflates).
class RawBuffer {
public:
    RawBuffer() noexcept = default;
    ~RawBuffer() noexcept { reset(); }
    RawBuffer(const RawBuffer&) = delete;
    RawBuffer& operator=(const RawBuffer&) = delete;
    RawBuffer(RawBuffer&& o) noexcept : m_ptr(o.m_ptr), m_size(o.m_size), m_cap(o.m_cap) {
        o.m_ptr = nullptr;
        o.m_size = 0u;
        o.m_cap = 0u;
    }
    RawBuffer& operator=(RawBuffer&& o) noexcept {
        if (this != &o) {
            reset();
            m_ptr = o.m_ptr;
            m_size = o.m_size;
            m_cap = o.m_cap;
            o.m_ptr = nullptr;
            o.m_size = 0u;
            o.m_cap = 0u;
        }
        return *this;
    }

    bool allocExact(size_t n) noexcept {
        reset();
        if (n == 0u) return true;
        void* p = std::malloc(n);
        if (!p) return false;
        m_ptr = static_cast<uint8_t*>(p);
        m_size = n;
        m_cap = n;
        return true;
    }

    bool reserveDiscard(size_t n) noexcept {
        if (n <= m_cap) {
            m_size = n;
            return true;
        }
        reset();
        if (n == 0u) return true;
        void* p = std::malloc(n);
        if (!p) return false;
        m_ptr = static_cast<uint8_t*>(p);
        m_size = n;
        m_cap = n;
        return true;
    }

    void shrinkToMax(size_t maxCap) noexcept {
        if (m_cap > maxCap) {
            reset();
        }
    }

    void clear() noexcept { m_size = 0u; }

    void reset() noexcept {
        if (m_ptr) {
            std::free(m_ptr);
            m_ptr = nullptr;
        }
        m_size = 0u;
        m_cap = 0u;
    }

    uint8_t* data() noexcept { return m_ptr; }
    const uint8_t* data() const noexcept { return m_ptr; }
    size_t size() const noexcept { return m_size; }
    size_t capacity() const noexcept { return m_cap; }
    bool empty() const noexcept { return m_size == 0u; }

private:
    uint8_t* m_ptr = nullptr;
    size_t m_size = 0u;
    size_t m_cap = 0u;
};

// Single-arena open-addressed sound hint set (eliminates duplicate string storage).
struct SoundHintEntry {
    uint64_t hash = 0u;
    uint32_t off = 0u;
    uint16_t len = 0u;
    uint16_t pad = 0u;
};

struct SoundHintSlot {
    uint32_t hashTag = 0u;
    uint32_t entryIdx = kEmptySlot;
};

struct SoundHintSet {
    std::vector<char> arena;
    std::vector<SoundHintEntry> entries;
    std::vector<SoundHintSlot> slots;

    void clear() noexcept {
        arena.clear();
        entries.clear();
        slots.clear();
    }

    void swap(SoundHintSet& o) noexcept {
        arena.swap(o.arena);
        entries.swap(o.entries);
        slots.swap(o.slots);
    }

    size_t size() const noexcept { return entries.size(); }

    std::string_view get(size_t i) const noexcept {
        const SoundHintEntry& e = entries[i];
        return std::string_view(arena.data() + e.off, e.len);
    }

    uint64_t hashAt(size_t i) const noexcept {
        return entries[i].hash;
    }

    void grow() {
        const size_t newCap = slots.empty() ? 256u : (slots.size() * 2u);
        slots.assign(newCap, SoundHintSlot{});
        const uint32_t mask = static_cast<uint32_t>(newCap - 1u);
        for (uint32_t i = 0u; i < static_cast<uint32_t>(entries.size()); ++i) {
            const uint64_t h = entries[i].hash;
            const uint32_t tag = static_cast<uint32_t>(h ^ (h >> 32));
            uint32_t idx = static_cast<uint32_t>(h) & mask;
            while (slots[idx].entryIdx != kEmptySlot) idx = (idx + 1u) & mask;
            slots[idx] = SoundHintSlot{tag, i};
        }
    }

    void insert(std::string_view sv, uint64_t h) {
        if (entries.size() >= kMaxSoundHints || sv.empty() || sv.size() > 65535u) return;
        if (slots.empty() || entries.size() * 20u >= slots.size() * 13u) {
            grow();
        }
        const uint32_t tag = static_cast<uint32_t>(h ^ (h >> 32));
        const uint32_t mask = static_cast<uint32_t>(slots.size() - 1u);
        uint32_t idx = static_cast<uint32_t>(h) & mask;
        while (slots[idx].entryIdx != kEmptySlot) {
            if (slots[idx].hashTag == tag) {
                const SoundHintEntry& e = entries[slots[idx].entryIdx];
                if (e.hash == h && e.len == sv.size() &&
                    std::memcmp(arena.data() + e.off, sv.data(), e.len) == 0) {
                    return;
                }
            }
            idx = (idx + 1u) & mask;
        }
        const uint32_t off = static_cast<uint32_t>(arena.size());
        arena.insert(arena.end(), sv.data(), sv.data() + sv.size());
        const uint32_t ei = static_cast<uint32_t>(entries.size());
        entries.push_back(SoundHintEntry{h, off, static_cast<uint16_t>(sv.size()), 0u});
        slots[idx] = SoundHintSlot{tag, ei};
    }
};

struct PathToJobSlot {
    uint32_t hashTag = 0u;
    uint32_t jobIdx = kEmptySlot;
};

enum class JobState : uint8_t {
    Pending = 0,
    InProgress = 1,
    Ready = 2,
    Failed = 3,
    Taken = 4,
};

struct PrefetchSlot {
    JobState state = JobState::Pending;
    RawBuffer data;
};

enum class ActiveScope : uint8_t {
    None = 0,
    Sound = 1,
    Geom = 2,
    Tex = 3,
};

using FnSweep = void(__thiscall*)(void* texMgr);
using FnGeomLoadUsed = void(__thiscall*)(void* gtm);
using FnSoundHandleEvent = void(__thiscall*)(void* self, int cat, int id, void* a3, void* a4);

uintptr_t g_rendBase = 0;
FnSweep g_origSweepPostLoad = nullptr;
FnSweep g_origSweepPass2 = nullptr;
FnGeomLoadUsed g_origGeomLoadUsed = nullptr;
FnSoundHandleEvent g_origSoundHandleEvent = nullptr;

bool g_installed = false;
int g_configuredWorkers = kNumPrefetchWorkers;

std::atomic<bool> g_prefetchActive{false};
std::atomic<bool> g_cancel{false};
std::atomic<size_t> g_nextJobIdx{0};
std::atomic<uint8_t> g_activeScope{0};
std::atomic<uint32_t> g_activeRemaining{0};
std::atomic<uint32_t> g_handleEpoch{1};

CRITICAL_SECTION g_cs;
CONDITION_VARIABLE g_cvReady;
CONDITION_VARIABLE g_cvSpace;
CONDITION_VARIABLE g_cvWork;
CONDITION_VARIABLE g_cvDone;
bool g_syncInit = false;

// Persistent idle worker pool
HANDLE g_workerHandles[kMaxPrefetchWorkers] = {};
int g_startedWorkers = 0;
bool g_workersStarted = false;
bool g_shutdownRequested = false;
bool g_batchActive = false;
uint32_t g_batchSeq = 0u;
uint32_t g_scopeEpoch = 0u;
int g_workersRunning = 0;

// Sound path hints recorded by L6 during .con/.tweak loading before BfSound::handleEvent(5, 3)
SoundHintSet g_soundHints;

// Active scope state (pinned ArchiveSnapshot guarantees zero dangling entries while batch is active)
ArchiveSnapshot* g_activeSnapshot = nullptr;
std::vector<uint32_t> g_jobs;                 // ArchiveSnapshot::entries indices
std::vector<PathToJobSlot> g_pathToJobSlots;  // open-addressed hash table -> index into g_jobs/g_slots
std::vector<PrefetchSlot> g_slots;
size_t g_inflightBytes = 0u;

std::atomic<uint64_t> g_sweeps{0};
std::atomic<uint64_t> g_soundBatches{0};
std::atomic<uint64_t> g_geomBatches{0};
std::atomic<uint64_t> g_tex2Batches{0};
std::atomic<uint64_t> g_jobsQueued{0};
std::atomic<uint64_t> g_inflatedOk{0};
std::atomic<uint64_t> g_inflatedFail{0};
std::atomic<uint64_t> g_streamHits{0};
std::atomic<uint64_t> g_streamWaits{0};
std::atomic<uint64_t> g_bytesServed{0};
std::atomic<uint64_t> g_soundHits{0};
std::atomic<uint64_t> g_geomHits{0};
std::atomic<uint64_t> g_texHits{0};

void releaseInflightBytes(size_t n, uint32_t scopeEpoch) {
    if (n == 0u || !g_syncInit || !g_prefetchActive.load(std::memory_order_acquire)) return;
    EnterCriticalSection(&g_cs);
    if (g_prefetchActive.load(std::memory_order_acquire) && g_scopeEpoch == scopeEpoch) {
        if (g_inflightBytes >= n) g_inflightBytes -= n;
        else g_inflightBytes = 0u;
        WakeAllConditionVariable(&g_cvSpace);
    }
    LeaveCriticalSection(&g_cs);
}

// Lightweight INonlinearStream implementation matching PRBF2.exe vtable layout (+0x00 .. +0x38).
// Owned by engine callers; releases its buffer immediately on final release().
class PrefetchMemStream {
public:
    PrefetchMemStream(RawBuffer&& buf, uint32_t scopeEpoch) noexcept
        : m_vptr(kVtable),
          m_refCount(1),
          m_data(std::move(buf)),
          m_pos(0u),
          m_trackedBytes(m_data.size()),
          m_scopeEpoch(scopeEpoch) {}

    PR_HOOK_ALIGN static void __fastcall vAddRef(PrefetchMemStream* s, void*) {
        s->m_refCount.fetch_add(1, std::memory_order_relaxed);
    }
    PR_HOOK_ALIGN static int __fastcall vGetRef(PrefetchMemStream* s, void*) {
        return static_cast<int>(s->m_refCount.load(std::memory_order_acquire));
    }
    PR_HOOK_ALIGN static int __fastcall vRelease(PrefetchMemStream* s, void*) {
        LONG r = s->m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r <= 0) {
            const size_t bytes = s->m_trackedBytes;
            const uint32_t epoch = s->m_scopeEpoch;
            delete s;
            releaseInflightBytes(bytes, epoch);
            return 0;
        }
        return static_cast<int>(r);
    }
    PR_HOOK_ALIGN static void* __fastcall vQueryInterface(PrefetchMemStream* s, void*, uint32_t /*iid*/) {
        return s;
    }
    PR_HOOK_ALIGN static uint32_t __fastcall vRead(PrefetchMemStream* s, void*, void* dst, uint32_t n) {
        if (!dst || n == 0u || s->m_pos >= s->m_data.size()) return 0u;
        const size_t avail = s->m_data.size() - s->m_pos;
        const size_t toCopy = (n < avail) ? static_cast<size_t>(n) : avail;
        std::memcpy(dst, s->m_data.data() + s->m_pos, toCopy);
        s->m_pos += toCopy;
        return static_cast<uint32_t>(toCopy);
    }
    PR_HOOK_ALIGN static uint32_t __fastcall vWrite(PrefetchMemStream*, void*, const void*, uint32_t) {
        return 0u;
    }
    PR_HOOK_ALIGN static int __fastcall vSkip(PrefetchMemStream* s, void*, uint32_t n) {
        if (s->m_pos >= s->m_data.size()) return static_cast<int>(s->m_pos);
        const size_t avail = s->m_data.size() - s->m_pos;
        const size_t delta = (static_cast<size_t>(n) < avail) ? static_cast<size_t>(n) : avail;
        s->m_pos += delta;
        return static_cast<int>(s->m_pos);
    }
    PR_HOOK_ALIGN static int __fastcall vGetAvailableBytes(PrefetchMemStream* s, void*) {
        return static_cast<int>(s->m_data.size() - s->m_pos);
    }
    PR_HOOK_ALIGN static void* __fastcall vClone(PrefetchMemStream*, void*) {
        return nullptr;
    }
    PR_HOOK_ALIGN static bool __fastcall vCanRead(PrefetchMemStream*, void*) {
        return true;
    }
    PR_HOOK_ALIGN static bool __fastcall vCanWrite(PrefetchMemStream*, void*) {
        return false;
    }
    PR_HOOK_ALIGN static void __fastcall vFlushWrite(PrefetchMemStream*, void*) {}
    PR_HOOK_ALIGN static int __fastcall vSeek(PrefetchMemStream* s, void*, int origin, int offset) {
        int64_t base = 0;
        if (origin == 0) base = 0;
        else if (origin == 1) base = static_cast<int64_t>(s->m_pos);
        else if (origin == 2) base = static_cast<int64_t>(s->m_data.size());
        else return -1;
        int64_t target = base + static_cast<int64_t>(offset);
        if (target < 0) target = 0;
        if (target > static_cast<int64_t>(s->m_data.size())) target = static_cast<int64_t>(s->m_data.size());
        s->m_pos = static_cast<size_t>(target);
        return static_cast<int>(s->m_pos);
    }
    PR_HOOK_ALIGN static int __fastcall vGetPosition(PrefetchMemStream* s, void*) {
        return static_cast<int>(s->m_pos);
    }
    PR_HOOK_ALIGN static int __fastcall vGetSize(PrefetchMemStream* s, void*) {
        return static_cast<int>(s->m_data.size());
    }

private:
    static void* kVtable[15];

    void** m_vptr;
    std::atomic<LONG> m_refCount;
    RawBuffer m_data;
    size_t m_pos;
    size_t m_trackedBytes;
    uint32_t m_scopeEpoch;
};

void* PrefetchMemStream::kVtable[15] = {
    reinterpret_cast<void*>(&PrefetchMemStream::vAddRef),
    reinterpret_cast<void*>(&PrefetchMemStream::vGetRef),
    reinterpret_cast<void*>(&PrefetchMemStream::vRelease),
    reinterpret_cast<void*>(&PrefetchMemStream::vQueryInterface),
    reinterpret_cast<void*>(&PrefetchMemStream::vRead),
    reinterpret_cast<void*>(&PrefetchMemStream::vWrite),
    reinterpret_cast<void*>(&PrefetchMemStream::vSkip),
    reinterpret_cast<void*>(&PrefetchMemStream::vGetAvailableBytes),
    reinterpret_cast<void*>(&PrefetchMemStream::vClone),
    reinterpret_cast<void*>(&PrefetchMemStream::vCanRead),
    reinterpret_cast<void*>(&PrefetchMemStream::vCanWrite),
    reinterpret_cast<void*>(&PrefetchMemStream::vFlushWrite),
    reinterpret_cast<void*>(&PrefetchMemStream::vSeek),
    reinterpret_cast<void*>(&PrefetchMemStream::vGetPosition),
    reinterpret_cast<void*>(&PrefetchMemStream::vGetSize),
};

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

// Positional read via OVERLAPPED on synchronous handle (eliminates SetFilePointerEx syscall).
bool readAt(HANDLE h, uint64_t off, void* buf, uint32_t len) noexcept {
    uint8_t* dst = static_cast<uint8_t*>(buf);
    uint32_t rem = len;
    uint64_t curOff = off;
    while (rem > 0u) {
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(curOff & 0xFFFFFFFFull);
        ov.OffsetHigh = static_cast<DWORD>(curOff >> 32);
        DWORD got = 0u;
        if (!ReadFile(h, dst, rem, &got, &ov) || got == 0u) return false;
        dst += got;
        rem -= got;
        curOff += got;
    }
    return true;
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

    HANDLE getOrOpen(const ArchiveSnapshot* snap, uint16_t zipId) {
        if (zipId < kInlineMax) {
            HANDLE h = inlineH[zipId];
            if (h != INVALID_HANDLE_VALUE) return h;
            const std::string& path = snap->archives[zipId].zipPath;
            if (path.empty()) return INVALID_HANDLE_VALUE;
            h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) inlineH[zipId] = h;
            return h;
        }
        const size_t extIdx = static_cast<size_t>(zipId) - kInlineMax;
        if (extIdx >= extraH.size()) {
            extraH.resize(extIdx + 1u, INVALID_HANDLE_VALUE);
        }
        HANDLE h = extraH[extIdx];
        if (h != INVALID_HANDLE_VALUE) return h;
        const std::string& path = snap->archives[zipId].zipPath;
        if (path.empty()) return INVALID_HANDLE_VALUE;
        h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) extraH[extIdx] = h;
        return h;
    }

    void closeAll() noexcept {
        for (size_t i = 0u; i < kInlineMax; ++i) {
            if (inlineH[i] != INVALID_HANDLE_VALUE) {
                CloseHandle(inlineH[i]);
                inlineH[i] = INVALID_HANDLE_VALUE;
            }
        }
        for (HANDLE& h : extraH) {
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
                h = INVALID_HANDLE_VALUE;
            }
        }
        extraH.clear();
    }
};

// Parses a mounted ZIP's central directory lazily and writes offsets directly into
// matching entries inside the unified ArchiveSnapshot (zero duplicate string keys).
void parseZipCentralDirectoryIntoSnapshot(ArchiveSnapshot* snap, uint16_t zipId) {
    if (!snap || zipId >= snap->archives.size()) return;

    AcquireSRWLockExclusive(&snap->cdLock);
    ZipArchiveInfo& zinfo = snap->archives[zipId];
    if (zinfo.cdState != 0u) {
        ReleaseSRWLockExclusive(&snap->cdLock);
        return;
    }
    if (zinfo.zipPath.empty()) {
        zinfo.cdState = 2u;
        ReleaseSRWLockExclusive(&snap->cdLock);
        return;
    }

    HANDLE h = CreateFileA(zinfo.zipPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        zinfo.cdState = 2u;
        ReleaseSRWLockExclusive(&snap->cdLock);
        return;
    }

    LARGE_INTEGER fsize{};
    if (!GetFileSizeEx(h, &fsize) || fsize.QuadPart < 22) {
        CloseHandle(h);
        zinfo.cdState = 2u;
        ReleaseSRWLockExclusive(&snap->cdLock);
        return;
    }

    const uint64_t tailLen = (fsize.QuadPart > 65557) ? 65557u : static_cast<uint64_t>(fsize.QuadPart);
    const uint64_t tailOff = static_cast<uint64_t>(fsize.QuadPart) - tailLen;
    RawBuffer tail;
    if (!tail.allocExact(static_cast<size_t>(tailLen)) ||
        !readAt(h, tailOff, tail.data(), static_cast<uint32_t>(tailLen))) {
        CloseHandle(h);
        zinfo.cdState = 2u;
        ReleaseSRWLockExclusive(&snap->cdLock);
        return;
    }

    // Locate EOCD signature 0x06054B50 from end
    int64_t eocdIdx = -1;
    const uint8_t* td = tail.data();
    for (int64_t i = static_cast<int64_t>(tailLen) - 22; i >= 0; --i) {
        if (td[i] == 0x50 && td[i + 1] == 0x4B && td[i + 2] == 0x05 && td[i + 3] == 0x06) {
            const uint16_t commentLen = rd16(td + i + 20);
            if (static_cast<uint64_t>(i) + 22u + commentLen == tailLen) {
                eocdIdx = i;
                break;
            }
        }
    }
    if (eocdIdx < 0) {
        CloseHandle(h);
        zinfo.cdState = 2u;
        ReleaseSRWLockExclusive(&snap->cdLock);
        return;
    }

    const uint32_t cdSize = rd32(td + eocdIdx + 12);
    const uint32_t cdOff = rd32(td + eocdIdx + 16);
    if (cdSize == 0u || static_cast<uint64_t>(cdOff) + cdSize > static_cast<uint64_t>(fsize.QuadPart)) {
        CloseHandle(h);
        zinfo.cdState = 2u;
        ReleaseSRWLockExclusive(&snap->cdLock);
        return;
    }

    RawBuffer cd;
    if (!cd.allocExact(cdSize) || !readAt(h, cdOff, cd.data(), cdSize)) {
        CloseHandle(h);
        zinfo.cdState = 2u;
        ReleaseSRWLockExclusive(&snap->cdLock);
        return;
    }
    CloseHandle(h);

    const std::string_view mount = snap->mountPrefix(zinfo);
    char fullStack[1024];
    std::string fullHeap;
    const uint8_t* cdData = cd.data();
    size_t pos = 0u;
    while (pos + 46u <= cdSize) {
        if (rd32(cdData + pos) != 0x02014B50u) break;
        const uint16_t method = rd16(cdData + pos + 10);
        const uint32_t compSize = rd32(cdData + pos + 20);
        const uint32_t uncompSize = rd32(cdData + pos + 24);
        const uint16_t nameLen = rd16(cdData + pos + 28);
        const uint16_t extraLen = rd16(cdData + pos + 30);
        const uint16_t commentLen = rd16(cdData + pos + 32);
        const uint32_t localOff = rd32(cdData + pos + 42);
        if (pos + 46u + nameLen > cdSize) break;

        if (uncompSize > 0u && uncompSize <= 32u * 1024u * 1024u && (method == 0u || method == 8u)) {
            const size_t maxFull = mount.size() + static_cast<size_t>(nameLen) + 1u;
            char* fullBuf = fullStack;
            size_t fullCap = sizeof(fullStack);
            if (maxFull > fullCap) {
                fullHeap.resize(maxFull);
                fullBuf = fullHeap.data();
                fullCap = maxFull;
            }
            size_t fullLen = 0u;
            if (!mount.empty()) {
                std::memcpy(fullBuf, mount.data(), mount.size());
                fullLen = mount.size();
            }
            if (appendNormalizedArchiveEntry(fullBuf, fullCap, fullLen,
                                             reinterpret_cast<const char*>(cdData + pos + 46u), nameLen) &&
                fullLen > mount.size() && fullBuf[fullLen - 1u] != '/') {
                const std::string_view sv(fullBuf, fullLen);
                const uint64_t hash = fnv1a64(sv.data(), sv.size());
                ArchiveEntry* e = snap->findMutable(sv, hash);
                // Only update entries owned by this zipId (preserve first-wins mount shadowing).
                if (e && e->zipId == zipId) {
                    e->localHeaderOff = localOff;
                    e->compSize = compSize;
                    e->uncompSize = uncompSize;
                    e->method = method;
                }
            }
        }
        pos += 46u + nameLen + extraLen + commentLen;
    }

    zinfo.cdState = 1u;
    ReleaseSRWLockExclusive(&snap->cdLock);
}

bool inflateJob(const ArchiveSnapshot* snap, const ArchiveEntry& entry,
                WorkerHandles& handles, RawBuffer& compBuf, RawBuffer& outBuf,
                z_stream& zs, bool& zsOk) noexcept {
    if (entry.uncompSize == 0u || entry.uncompSize > 32u * 1024u * 1024u) return false;
    if (entry.method != 0u && entry.method != 8u) return false;

    HANDLE h = handles.getOrOpen(snap, entry.zipId);
    if (h == INVALID_HANDLE_VALUE) return false;

    uint8_t lfh[30];
    if (!readAt(h, entry.localHeaderOff, lfh, 30u)) return false;
    if (rd32(lfh) != 0x04034B50u) return false;
    const uint16_t nameLen = rd16(lfh + 26);
    const uint16_t extraLen = rd16(lfh + 28);
    const uint64_t dataOff = static_cast<uint64_t>(entry.localHeaderOff) + 30u + nameLen + extraLen;

    if (!outBuf.allocExact(entry.uncompSize)) return false;
    if (entry.method == 0u) {
        if (entry.compSize != entry.uncompSize) return false;
        return readAt(h, dataOff, outBuf.data(), entry.uncompSize);
    }

    if (entry.compSize == 0u || entry.compSize > 64u * 1024u * 1024u) return false;
    if (!compBuf.reserveDiscard(entry.compSize)) return false;
    if (!readAt(h, dataOff, compBuf.data(), entry.compSize)) return false;

    if (!zsOk) {
        zs = {};
        zsOk = (inflateInit2(&zs, -MAX_WBITS) == Z_OK);
        if (!zsOk) return false;
    } else if (inflateReset(&zs) != Z_OK) {
        inflateEnd(&zs);
        zs = {};
        zsOk = (inflateInit2(&zs, -MAX_WBITS) == Z_OK);
        if (!zsOk) return false;
    }

    zs.next_in = compBuf.data();
    zs.avail_in = entry.compSize;
    zs.next_out = outBuf.data();
    zs.avail_out = entry.uncompSize;

    const int rc = inflate(&zs, Z_FINISH);
    return (rc == Z_STREAM_END && zs.total_out == entry.uncompSize);
}

PR_HOOK_ALIGN DWORD WINAPI prefetchWorkerProc(LPVOID /*param*/) {
    WorkerHandles handles;
    uint32_t localHandleEpoch = g_handleEpoch.load(std::memory_order_acquire);
    uint32_t localBatchSeq = 0u;

    RawBuffer compBuf;
    compBuf.reserveDiscard(256u * 1024u);
    compBuf.clear();

    z_stream zs{};
    bool zsOk = (inflateInit2(&zs, -MAX_WBITS) == Z_OK);

    for (;;) {
        ArchiveSnapshot* snap = nullptr;
        uint32_t myBatchSeq = 0u;
        size_t jobCount = 0u;
        bool doCloseHandles = false;

        EnterCriticalSection(&g_cs);
        for (;;) {
            const uint32_t curHandleEpoch = g_handleEpoch.load(std::memory_order_acquire);
            if (curHandleEpoch != localHandleEpoch) {
                localHandleEpoch = curHandleEpoch;
                doCloseHandles = true;
                break;
            }
            if (g_shutdownRequested) {
                LeaveCriticalSection(&g_cs);
                handles.closeAll();
                if (zsOk) inflateEnd(&zs);
                return 0;
            }
            if (g_batchActive && g_batchSeq != localBatchSeq && !g_cancel.load(std::memory_order_relaxed)) {
                myBatchSeq = g_batchSeq;
                localBatchSeq = myBatchSeq;
                snap = g_activeSnapshot;
                jobCount = g_jobs.size();
                ++g_workersRunning;
                break;
            }
            SleepConditionVariableCS(&g_cvWork, &g_cs, INFINITE);
        }
        LeaveCriticalSection(&g_cs);

        if (doCloseHandles) {
            handles.closeAll();
            continue;
        }

        while (!g_cancel.load(std::memory_order_relaxed)) {
            const size_t idx = g_nextJobIdx.fetch_add(1u, std::memory_order_relaxed);
            if (idx >= jobCount) break;

            const uint32_t entryIdx = g_jobs[idx];
            const ArchiveEntry& entry = snap->entries[entryIdx];

            EnterCriticalSection(&g_cs);
            while (!g_cancel.load(std::memory_order_relaxed) &&
                   g_batchSeq == myBatchSeq &&
                   g_inflightBytes + entry.uncompSize > kMaxInflightBytes &&
                   g_inflightBytes > 0u) {
                SleepConditionVariableCS(&g_cvSpace, &g_cs, 20);
            }
            if (g_cancel.load(std::memory_order_relaxed) ||
                g_batchSeq != myBatchSeq ||
                g_slots[idx].state != JobState::Pending) {
                LeaveCriticalSection(&g_cs);
                continue;
            }
            g_slots[idx].state = JobState::InProgress;
            g_inflightBytes += entry.uncompSize;
            LeaveCriticalSection(&g_cs);

            RawBuffer outBuf;
            const bool ok = inflateJob(snap, entry, handles, compBuf, outBuf, zs, zsOk);
            compBuf.shrinkToMax(kMaxRetainedCompBufBytes);

            EnterCriticalSection(&g_cs);
            if (ok && !g_cancel.load(std::memory_order_relaxed) &&
                g_batchSeq == myBatchSeq &&
                g_slots[idx].state == JobState::InProgress) {
                g_slots[idx].data = std::move(outBuf);
                g_slots[idx].state = JobState::Ready;
                g_inflatedOk.fetch_add(1, std::memory_order_relaxed);
            } else {
                if (g_batchSeq == myBatchSeq && g_slots[idx].state == JobState::InProgress) {
                    g_slots[idx].state = JobState::Failed;
                    const uint32_t rem = g_activeRemaining.load(std::memory_order_relaxed);
                    if (rem > 0u) g_activeRemaining.store(rem - 1u, std::memory_order_relaxed);
                }
                if (g_inflightBytes >= entry.uncompSize) g_inflightBytes -= entry.uncompSize;
                else g_inflightBytes = 0u;
                WakeAllConditionVariable(&g_cvSpace);
                if (!ok) g_inflatedFail.fetch_add(1, std::memory_order_relaxed);
            }
            WakeAllConditionVariable(&g_cvReady);
            LeaveCriticalSection(&g_cs);
        }

        EnterCriticalSection(&g_cs);
        if (g_workersRunning > 0) --g_workersRunning;
        if (g_workersRunning == 0) WakeAllConditionVariable(&g_cvDone);
        LeaveCriticalSection(&g_cs);
    }
}

void ensureWorkersStarted() {
    if (g_workersStarted || g_shutdownRequested) return;
    int nw = g_configuredWorkers;
    if (nw < 1) nw = 1;
    if (nw > kMaxPrefetchWorkers) nw = kMaxPrefetchWorkers;
    int started = 0;
    for (int i = 0; i < nw; ++i) {
        HANDLE t = CreateThread(nullptr, 0, &prefetchWorkerProc, nullptr, 0, nullptr);
        if (t) g_workerHandles[started++] = t;
    }
    g_startedWorkers = started;
    g_workersStarted = (started > 0);
}

size_t nextPow2(size_t n) noexcept {
    size_t p = 1u;
    while (p < n) p <<= 1u;
    return p;
}

template <typename Fn>
void runPrefetchScope(ArchiveSnapshot* snap, const std::vector<uint32_t>& pending, ActiveScope scope, Fn&& body) {
    if (!snap || pending.size() < 8u || g_prefetchActive.load(std::memory_order_acquire)) {
        body();
        return;
    }

    // Lazily parse ZIP central directories once per referenced zipId directly into the unified snapshot.
    const size_t numZips = snap->archives.size();
    uint8_t seenStack[256];
    std::vector<uint8_t> seenHeap;
    uint8_t* seenZip = seenStack;
    if (numZips > sizeof(seenStack)) {
        seenHeap.assign(numZips, 0u);
        seenZip = seenHeap.data();
    } else if (numZips > 0u) {
        std::memset(seenStack, 0, numZips);
    }
    for (uint32_t entryIdx : pending) {
        const uint16_t zid = snap->entries[entryIdx].zipId;
        if (zid < numZips && !seenZip[zid]) {
            seenZip[zid] = 1u;
            parseZipCentralDirectoryIntoSnapshot(snap, zid);
        }
    }

    const size_t tblCap = nextPow2((pending.size() * 20u + 12u) / 13u + 16u);
    const uint32_t mask = static_cast<uint32_t>(tblCap - 1u);

    EnterCriticalSection(&g_cs);
    g_jobs.clear();
    g_jobs.reserve(pending.size());
    g_pathToJobSlots.assign(tblCap, PathToJobSlot{});

    for (uint32_t entryIdx : pending) {
        const ArchiveEntry& e = snap->entries[entryIdx];
        if (!e.hasCdMeta()) continue;
        const uint32_t tag = ArchiveSnapshot::hashTagOf(e.hash);
        uint32_t idx = static_cast<uint32_t>(e.hash) & mask;
        bool dup = false;
        while (g_pathToJobSlots[idx].jobIdx != kEmptySlot) {
            if (g_pathToJobSlots[idx].hashTag == tag &&
                g_jobs[g_pathToJobSlots[idx].jobIdx] == entryIdx) {
                dup = true;
                break;
            }
            idx = (idx + 1u) & mask;
        }
        if (dup) continue;
        const uint32_t jobIdx = static_cast<uint32_t>(g_jobs.size());
        g_jobs.push_back(entryIdx);
        g_pathToJobSlots[idx] = PathToJobSlot{tag, jobIdx};
    }

    const size_t jobCount = g_jobs.size();
    if (jobCount < 8u) {
        g_jobs.clear();
        g_pathToJobSlots.clear();
        LeaveCriticalSection(&g_cs);
        body();
        return;
    }

    ensureWorkersStarted();
    if (!g_workersStarted) {
        g_jobs.clear();
        g_pathToJobSlots.clear();
        LeaveCriticalSection(&g_cs);
        body();
        return;
    }

    g_slots.clear();
    g_slots.resize(jobCount);
    g_activeSnapshot = snap;
    g_inflightBytes = 0u;
    g_nextJobIdx.store(0u, std::memory_order_relaxed);
    g_activeRemaining.store(static_cast<uint32_t>(jobCount), std::memory_order_relaxed);
    g_cancel.store(false, std::memory_order_relaxed);
    ++g_batchSeq;
    ++g_scopeEpoch;
    g_batchActive = true;
    g_activeScope.store(static_cast<uint8_t>(scope), std::memory_order_relaxed);
    g_prefetchActive.store(true, std::memory_order_release);
    g_jobsQueued.fetch_add(jobCount, std::memory_order_relaxed);
    WakeAllConditionVariable(&g_cvWork);
    LeaveCriticalSection(&g_cs);

    // Run unmodified retail loader on the main thread
    body();

    // Cancel remaining jobs, wait for persistent workers to go idle, and drop unused buffers.
    g_prefetchActive.store(false, std::memory_order_release);
    g_activeScope.store(static_cast<uint8_t>(ActiveScope::None), std::memory_order_relaxed);
    g_cancel.store(true, std::memory_order_release);

    EnterCriticalSection(&g_cs);
    g_batchActive = false;
    WakeAllConditionVariable(&g_cvSpace);
    WakeAllConditionVariable(&g_cvReady);
    WakeAllConditionVariable(&g_cvWork);
    while (g_workersRunning > 0) {
        SleepConditionVariableCS(&g_cvDone, &g_cs, 20);
    }
    g_slots.clear();
    g_jobs.clear();
    g_pathToJobSlots.clear();
    g_activeSnapshot = nullptr;
    g_inflightBytes = 0u;
    g_activeRemaining.store(0u, std::memory_order_relaxed);
    LeaveCriticalSection(&g_cs);
}

// ---------------------------------------------------------------------------
// Scope 1: BfSound::handleEvent(5, 3) parallel .wav/.ogg prefetch
// ---------------------------------------------------------------------------
PR_HOOK_ALIGN void __fastcall hookSoundHandleEvent(void* self, void* /*edx*/, int cat, int id, void* a3, void* a4) {
    if (!g_origSoundHandleEvent) return;
    if (cat != 5 || id != 3 || g_prefetchActive.load(std::memory_order_acquire)) {
        g_origSoundHandleEvent(self, cat, id, a3, a4);
        return;
    }

    SoundHintSet hints;
    EnterCriticalSection(&g_cs);
    hints.swap(g_soundHints);
    LeaveCriticalSection(&g_cs);

    ArchiveSnapshot* snap = acquireArchiveSnapshot();
    std::vector<uint32_t> pending;
    if (snap && hints.size() > 0u) {
        pending.reserve(hints.size());
        for (size_t i = 0u; i < hints.size(); ++i) {
            const uint32_t ei = snap->findIndex(hints.get(i), hints.hashAt(i));
            if (ei != ArchiveHashSlot::kEmptySlot) {
                pending.push_back(ei);
            }
        }
    }

    if (pending.size() >= 8u) {
        g_soundBatches.fetch_add(1, std::memory_order_relaxed);
    }
    runPrefetchScope(snap, pending, ActiveScope::Sound, [&]() {
        g_origSoundHandleEvent(self, cat, id, a3, a4);
    });
    releaseArchiveSnapshot(snap);
}

// ---------------------------------------------------------------------------
// Scope 2: GeometryTemplateManager::loadUsedTemplates parallel mesh prefetch
// ---------------------------------------------------------------------------
PR_HOOK_ALIGN void __fastcall hookGeomLoadUsed(void* gtm, void* /*edx*/) {
    if (!gtm || !g_origGeomLoadUsed) return;
    if (g_prefetchActive.load(std::memory_order_acquire)) {
        g_origGeomLoadUsed(gtm);
        return;
    }

    auto* gtmBytes = reinterpret_cast<uint8_t*>(gtm);
    const auto* tmplMap = reinterpret_cast<const Vc71MapHead*>(gtmBytes + 0x08);
    if (!isReadable(tmplMap, sizeof(Vc71MapHead)) || tmplMap->size < 8u) {
        g_origGeomLoadUsed(gtm);
        return;
    }

    ArchiveSnapshot* snap = acquireArchiveSnapshot();
    if (!snap) {
        g_origGeomLoadUsed(gtm);
        return;
    }

    char meshSubdir[128] = "meshes/";
    size_t meshSubdirLen = 7u;
    if (g_rendBase) {
        const auto* subStr = reinterpret_cast<const VC71String*>(g_rendBase + proffsets::renddx9::kGlobal_MeshSubdirStr);
        const char* p = nullptr;
        size_t n = 0u;
        if (readVc71StringView(subStr, p, n) && n > 0u && n < sizeof(meshSubdir)) {
            std::memcpy(meshSubdir, p, n);
            meshSubdir[n] = '\0';
            meshSubdirLen = n;
        }
    }

    std::vector<uint32_t> pending;
    pending.reserve(tmplMap->size);

    char rawBase[1024];
    char normBase[1024];
    char cand[1056];

    walkVc71Tree(tmplMap, 65536u, [&](Vc71TreeNode* node) {
        auto* nb = reinterpret_cast<uint8_t*>(node);
        if (!isReadable(nb, 0x2C)) return;
        void* gt = *reinterpret_cast<void**>(nb + 0x28);
        if (!gt || !isReadable(gt, 0x50)) return;
        auto* gb = reinterpret_cast<uint8_t*>(gt);
        if (gb[0x04] == 0 || gb[0x4C] != 0) return; // !isUsed || isLoaded

        const auto* nameStr = reinterpret_cast<const VC71String*>(gb + 0x14);
        const auto* pathStr = reinterpret_cast<const VC71String*>(gb + 0x30);
        const char* gNamePtr = nullptr;
        size_t gNameLen = 0u;
        const char* gPathPtr = nullptr;
        size_t gPathLen = 0u;
        if (!readVc71StringView(nameStr, gNamePtr, gNameLen) || gNameLen == 0u) return;
        if (!readVc71StringView(pathStr, gPathPtr, gPathLen) || gPathLen == 0u) return;

        const size_t totalRaw = gPathLen + 1u + meshSubdirLen + 1u + gNameLen;
        if (totalRaw >= sizeof(rawBase)) return;
        size_t pos = 0u;
        std::memcpy(rawBase + pos, gPathPtr, gPathLen); pos += gPathLen;
        rawBase[pos++] = '/';
        std::memcpy(rawBase + pos, meshSubdir, meshSubdirLen); pos += meshSubdirLen;
        rawBase[pos++] = '/';
        std::memcpy(rawBase + pos, gNamePtr, gNameLen); pos += gNameLen;

        size_t normLen = 0u;
        if (!normalizeSlashLower(rawBase, pos, normBase, sizeof(normBase), normLen) || normLen == 0u) return;

        static const char* const kExts[3] = {".staticmesh", ".bundledmesh", ".skinnedmesh"};
        static const size_t kExtLens[3] = {11u, 12u, 12u};
        for (int k = 0; k < 3; ++k) {
            if (normLen + kExtLens[k] >= sizeof(cand)) continue;
            std::memcpy(cand, normBase, normLen);
            std::memcpy(cand + normLen, kExts[k], kExtLens[k]);
            const size_t candLen = normLen + kExtLens[k];
            const std::string_view sv(cand, candLen);
            const uint32_t ei = snap->findIndex(sv, fnv1a64(sv.data(), sv.size()));
            if (ei != ArchiveHashSlot::kEmptySlot) {
                pending.push_back(ei);
                break;
            }
        }
    });

    if (pending.size() >= 8u) {
        g_geomBatches.fetch_add(1, std::memory_order_relaxed);
    }
    runPrefetchScope(snap, pending, ActiveScope::Geom, [&]() {
        g_origGeomLoadUsed(gtm);
    });
    releaseArchiveSnapshot(snap);
}

// ---------------------------------------------------------------------------
// Scope 3 & 4: TextureManager::sweep(postLoad) & sweepPass2 parallel DDS prefetch
// ---------------------------------------------------------------------------
void collectTexSweepPending(ArchiveSnapshot* snap, void* texMgr, bool pass2, std::vector<uint32_t>& pending) {
    if (!snap) return;
    auto* tmBytes = reinterpret_cast<uint8_t*>(texMgr);
    const auto* texMap = reinterpret_cast<const Vc71MapHead*>(tmBytes + proffsets::renddx9::kTexMgr_TexturesOff);
    if (!isReadable(texMap, sizeof(Vc71MapHead)) || texMap->size < 8u) return;

    char suffix[128];
    size_t suffixLen = 0u;
    const auto* sufStr = reinterpret_cast<const VC71String*>(tmBytes + proffsets::renddx9::kTexMgr_FileSuffixOff);
    const char* sufPtr = nullptr;
    size_t sufRawLen = 0u;
    if (readVc71StringView(sufStr, sufPtr, sufRawLen) && sufRawLen > 0u && sufRawLen < sizeof(suffix)) {
        for (size_t i = 0u; i < sufRawLen; ++i) {
            suffix[i] = static_cast<char>(toLowerAscii(static_cast<unsigned char>(sufPtr[i])));
        }
        suffix[sufRawLen] = '\0';
        suffixLen = sufRawLen;
    }

    pending.reserve(texMap->size);
    char cand[512];
    char sufCand[656];

    walkVc71Tree(texMap, 65536u, [&](Vc71TreeNode* node) {
        auto* nb = reinterpret_cast<uint8_t*>(node);
        if (!isReadable(nb, 0x2C)) return;
        const auto* keyStr = reinterpret_cast<const VC71String*>(nb + 0x0C);
        void* tex = *reinterpret_cast<void**>(nb + 0x28);
        if (!tex || !isReadable(tex, 0x80)) return;
        auto* tb = reinterpret_cast<uint8_t*>(tex);

        if (!pass2) {
            const int32_t refCount = *reinterpret_cast<int32_t*>(tb + 0x04);
            void* baseTex = *reinterpret_cast<void**>(tb + 0x08);
            if (refCount <= 1 || baseTex != nullptr) return;
        } else {
            if (suffixLen == 0u && tb[0x78] == 0) return;
        }

        const char* keyPtr = nullptr;
        size_t keyLen = 0u;
        if (!readVc71StringView(keyStr, keyPtr, keyLen) || keyLen == 0u) return;

        size_t normLen = 0u;
        if (!normalizeSlashLower(keyPtr, keyLen, cand, sizeof(cand) - 4u, normLen) || normLen == 0u) return;

        const bool trySuf = pass2 ? (suffixLen > 0u) : (tb[0x78] != 0 && suffixLen > 0u);
        if (trySuf && normLen + 1u + suffixLen + 4u < sizeof(sufCand)) {
            std::memcpy(sufCand, cand, normLen);
            size_t sl = normLen;
            sufCand[sl++] = '_';
            std::memcpy(sufCand + sl, suffix, suffixLen);
            sl += suffixLen;
            std::memcpy(sufCand + sl, ".dds", 4u);
            sl += 4u;
            const std::string_view sv(sufCand, sl);
            const uint32_t ei = snap->findIndex(sv, fnv1a64(sv.data(), sv.size()));
            if (ei != ArchiveHashSlot::kEmptySlot) {
                pending.push_back(ei);
                return;
            }
            if (pass2 && tb[0x78] == 0) return;
        }

        std::memcpy(cand + normLen, ".dds", 4u);
        const size_t candLen = normLen + 4u;
        const std::string_view sv(cand, candLen);
        const uint32_t ei = snap->findIndex(sv, fnv1a64(sv.data(), sv.size()));
        if (ei != ArchiveHashSlot::kEmptySlot) {
            pending.push_back(ei);
        }
    });
}

PR_HOOK_ALIGN void __fastcall hookSweepPostLoad(void* texMgr, void* /*edx*/) {
    if (!texMgr || !g_origSweepPostLoad) return;
    ArchiveSnapshot* snap = acquireArchiveSnapshot();
    std::vector<uint32_t> pending;
    collectTexSweepPending(snap, texMgr, false, pending);
    if (pending.size() >= 8u) {
        g_sweeps.fetch_add(1, std::memory_order_relaxed);
    }
    runPrefetchScope(snap, pending, ActiveScope::Tex, [&]() {
        g_origSweepPostLoad(texMgr);
    });
    releaseArchiveSnapshot(snap);
    // Persist newly compiled L10 binary FX shaders right after level load finishes
    flushLoadOptCaches();
}

PR_HOOK_ALIGN void __fastcall hookSweepPass2(void* texMgr, void* /*edx*/) {
    if (!texMgr || !g_origSweepPass2) return;
    auto* tmBytes = reinterpret_cast<uint8_t*>(texMgr);
    if (tmBytes[proffsets::renddx9::kTexMgr_NeedPass2Off] == 0) {
        g_origSweepPass2(texMgr);
        return;
    }
    ArchiveSnapshot* snap = acquireArchiveSnapshot();
    std::vector<uint32_t> pending;
    collectTexSweepPending(snap, texMgr, true, pending);
    if (pending.size() >= 8u) {
        g_tex2Batches.fetch_add(1, std::memory_order_relaxed);
    }
    runPrefetchScope(snap, pending, ActiveScope::Tex, [&]() {
        g_origSweepPass2(texMgr);
    });
    releaseArchiveSnapshot(snap);
}

} // namespace

void recordSoundPrefetchHint(const char* path, size_t len) {
    if (!g_installed || !path || len < 5u || len > 512u) return;
    char normBuf[513];
    size_t normLen = 0u;
    if (!normalizeSlashLower(path, len, normBuf, sizeof(normBuf), normLen) || normLen == 0u) return;
    const std::string_view sv(normBuf, normLen);
    const uint64_t h = fnv1a64(sv.data(), sv.size());
    EnterCriticalSection(&g_cs);
    g_soundHints.insert(sv, h);
    LeaveCriticalSection(&g_cs);
}

void invalidatePrefetchCdCache() {
    if (!g_syncInit) return;
    g_handleEpoch.fetch_add(1u, std::memory_order_release);
    EnterCriticalSection(&g_cs);
    g_soundHints.clear();
    WakeAllConditionVariable(&g_cvWork);
    LeaveCriticalSection(&g_cs);
}

void shutdownTexPrefetch() {
    if (!g_syncInit) return;
    HANDLE toJoin[kMaxPrefetchWorkers] = {};
    int count = 0;

    g_prefetchActive.store(false, std::memory_order_release);
    g_cancel.store(true, std::memory_order_release);
    EnterCriticalSection(&g_cs);
    g_shutdownRequested = true;
    g_batchActive = false;
    if (g_workersStarted) {
        count = g_startedWorkers;
        for (int i = 0; i < count; ++i) {
            toJoin[i] = g_workerHandles[i];
            g_workerHandles[i] = nullptr;
        }
        g_startedWorkers = 0;
        g_workersStarted = false;
    }
    WakeAllConditionVariable(&g_cvSpace);
    WakeAllConditionVariable(&g_cvReady);
    WakeAllConditionVariable(&g_cvWork);
    LeaveCriticalSection(&g_cs);

    if (count > 0) {
        WaitForMultipleObjects(static_cast<DWORD>(count), toJoin, TRUE, INFINITE);
        for (int i = 0; i < count; ++i) {
            if (toJoin[i]) CloseHandle(toJoin[i]);
        }
    }
}

void* tryTakePrefetchedTextureStream(std::string_view normPath, uint64_t normHash) {
    // Lock-free fast rejection before touching g_cs
    if (!g_prefetchActive.load(std::memory_order_acquire)) return nullptr;
    if (g_activeRemaining.load(std::memory_order_relaxed) == 0u) return nullptr;
    if (normPath.size() < 5u) return nullptr;
    const char last = normPath.back();
    const uint8_t sc = g_activeScope.load(std::memory_order_relaxed);
    if (sc == static_cast<uint8_t>(ActiveScope::Tex)) {
        if (last != 's') return nullptr;
    } else if (sc == static_cast<uint8_t>(ActiveScope::Geom)) {
        if (last != 'h') return nullptr;
    } else if (sc == static_cast<uint8_t>(ActiveScope::Sound)) {
        if (last != 'v' && last != 'g') return nullptr;
    } else {
        return nullptr;
    }

    RawBuffer buf;
    uint32_t streamEpoch = 0u;
    EnterCriticalSection(&g_cs);
    if (!g_prefetchActive.load(std::memory_order_acquire) ||
        !g_activeSnapshot || g_pathToJobSlots.empty()) {
        LeaveCriticalSection(&g_cs);
        return nullptr;
    }

    const uint32_t mask = static_cast<uint32_t>(g_pathToJobSlots.size() - 1u);
    const uint32_t tag = ArchiveSnapshot::hashTagOf(normHash);
    uint32_t slotIdx = static_cast<uint32_t>(normHash) & mask;
    uint32_t jobIdx = kEmptySlot;
    for (;;) {
        const PathToJobSlot& ps = g_pathToJobSlots[slotIdx];
        if (ps.jobIdx == kEmptySlot) break;
        if (ps.hashTag == tag) {
            const ArchiveEntry& e = g_activeSnapshot->entries[g_jobs[ps.jobIdx]];
            if (e.hash == normHash && e.nameLen == normPath.size() &&
                std::memcmp(g_activeSnapshot->nameArena.data() + e.nameOff, normPath.data(), e.nameLen) == 0) {
                jobIdx = ps.jobIdx;
                break;
            }
        }
        slotIdx = (slotIdx + 1u) & mask;
    }

    if (jobIdx == kEmptySlot || jobIdx >= g_slots.size()) {
        LeaveCriticalSection(&g_cs);
        return nullptr;
    }

    const uint32_t myBatchSeq = g_batchSeq;
    streamEpoch = g_scopeEpoch;
    PrefetchSlot& slot = g_slots[jobIdx];
    if (slot.state == JobState::InProgress) {
        g_streamWaits.fetch_add(1, std::memory_order_relaxed);
        while (slot.state == JobState::InProgress &&
               g_batchSeq == myBatchSeq &&
               !g_cancel.load(std::memory_order_relaxed)) {
            SleepConditionVariableCS(&g_cvReady, &g_cs, 20);
        }
    }
    if (g_batchSeq == myBatchSeq) {
        if (slot.state == JobState::Ready) {
            buf = std::move(slot.data);
            slot.state = JobState::Taken;
            const uint32_t rem = g_activeRemaining.load(std::memory_order_relaxed);
            if (rem > 0u) g_activeRemaining.store(rem - 1u, std::memory_order_relaxed);
        } else if (slot.state == JobState::Pending) {
            // Main thread reached this entry before workers; mark Taken so workers skip it
            slot.state = JobState::Taken;
            const uint32_t rem = g_activeRemaining.load(std::memory_order_relaxed);
            if (rem > 0u) g_activeRemaining.store(rem - 1u, std::memory_order_relaxed);
        }
    }
    LeaveCriticalSection(&g_cs);

    if (buf.empty()) return nullptr;

    g_streamHits.fetch_add(1, std::memory_order_relaxed);
    g_bytesServed.fetch_add(buf.size(), std::memory_order_relaxed);
    if (sc == static_cast<uint8_t>(ActiveScope::Sound)) g_soundHits.fetch_add(1, std::memory_order_relaxed);
    else if (sc == static_cast<uint8_t>(ActiveScope::Geom)) g_geomHits.fetch_add(1, std::memory_order_relaxed);
    else if (sc == static_cast<uint8_t>(ActiveScope::Tex)) g_texHits.fetch_add(1, std::memory_order_relaxed);
    return new PrefetchMemStream(std::move(buf), streamEpoch);
}

bool installTexPrefetchHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, TexPrefetchLogFn logFn) {
    if (!cfg.optTexPrefetch || !cfg.optFastArchiveIndex || !rendMod || g_installed) return false;

    if (!g_syncInit) {
        InitializeCriticalSection(&g_cs);
        InitializeConditionVariable(&g_cvReady);
        InitializeConditionVariable(&g_cvSpace);
        InitializeConditionVariable(&g_cvWork);
        InitializeConditionVariable(&g_cvDone);
        g_syncInit = true;
    }
    g_configuredWorkers = (cfg.workerThreads > 0) ? cfg.workerThreads : kNumPrefetchWorkers;

    g_rendBase = reinterpret_cast<uintptr_t>(rendMod);
    uint8_t* callSite = reinterpret_cast<uint8_t*>(g_rendBase + proffsets::renddx9::kCallSite_TexSweepPostLoad);
    void* orig = nullptr;
    if (!patchRel32Call(callSite, 0u, reinterpret_cast<const void*>(&hookSweepPostLoad),
                        &orig, logFn, "L7 tex_prefetch")) {
        return false;
    }
    g_origSweepPostLoad = reinterpret_cast<FnSweep>(orig);

    // L7v2 Scope 4: TextureMgr::sweepPass2
    uint8_t* pass2Site = reinterpret_cast<uint8_t*>(g_rendBase + proffsets::renddx9::kCallSite_TexSweepPass2);
    void* origPass2 = nullptr;
    bool pass2Ok = patchRel32Call(pass2Site, g_rendBase + proffsets::renddx9::kFn_TexMgr_SweepPass2,
                                  reinterpret_cast<const void*>(&hookSweepPass2),
                                  &origPass2, logFn, "L7v2 sweepPass2");
    if (pass2Ok) g_origSweepPass2 = reinterpret_cast<FnSweep>(origPass2);

    // L7v2 Scope 2: GeometryTemplateManager::loadUsedTemplates (vtable slot 15 +0x3C)
    void** gtmVt = reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kVtable_GeomTmplMgr);
    void* origGeom = nullptr;
    bool geomOk = patchVtableSlot(gtmVt, 0x3C / 4, g_rendBase + proffsets::renddx9::kFn_GeomTmplMgr_LoadUsed,
                                  reinterpret_cast<const void*>(&hookGeomLoadUsed),
                                  &origGeom, logFn, "L7v2 geom_prefetch");
    if (geomOk) g_origGeomLoadUsed = reinterpret_cast<FnGeomLoadUsed>(origGeom);

    // L7v2 Scope 1: BfSound::handleEvent (vtable 0x93C000 slot 0; chain existing hook if load_profiler active)
    bool soundOk = false;
    if (exeMod) {
        uintptr_t exeBase = reinterpret_cast<uintptr_t>(exeMod);
        void** sndVt = reinterpret_cast<void**>(exeBase + proffsets::exe::kVtable_BF2Sound_Event);
        void* origSnd = nullptr;
        soundOk = patchVtableSlot(sndVt, 0, 0u,
                                  reinterpret_cast<const void*>(&hookSoundHandleEvent),
                                  &origSnd, logFn, "L7v2 sound_prefetch");
        if (soundOk) g_origSoundHandleEvent = reinterpret_cast<FnSoundHandleEvent>(origSnd);
    }

    g_installed = true;
    if (logFn) {
        logFn("L7v2 prefetch installed: tex=1(chained=%p) tex2=%d geom=%d sound=%d workers=%d cap=%uMB",
              orig, pass2Ok ? 1 : 0, geomOk ? 1 : 0, soundOk ? 1 : 0,
              g_configuredWorkers, static_cast<unsigned>(kMaxInflightBytes / (1024 * 1024)));
    }
    return true;
}

void logTexPrefetchStats(TexPrefetchLogFn logFn) {
    if (!logFn || !g_installed) return;
    logFn("L7v2 prefetch stats: batches(snd=%llu geom=%llu tex=%llu tex2=%llu) queued=%llu inflated(ok=%llu fail=%llu) served=%llu(snd=%llu geom=%llu tex=%llu) waits=%llu bytes=%.1fMB",
          static_cast<unsigned long long>(g_soundBatches.load()),
          static_cast<unsigned long long>(g_geomBatches.load()),
          static_cast<unsigned long long>(g_sweeps.load()),
          static_cast<unsigned long long>(g_tex2Batches.load()),
          static_cast<unsigned long long>(g_jobsQueued.load()),
          static_cast<unsigned long long>(g_inflatedOk.load()),
          static_cast<unsigned long long>(g_inflatedFail.load()),
          static_cast<unsigned long long>(g_streamHits.load()),
          static_cast<unsigned long long>(g_soundHits.load()),
          static_cast<unsigned long long>(g_geomHits.load()),
          static_cast<unsigned long long>(g_texHits.load()),
          static_cast<unsigned long long>(g_streamWaits.load()),
          static_cast<double>(g_bytesServed.load()) / (1024.0 * 1024.0));
}

} // namespace propti
