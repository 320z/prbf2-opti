#include "tex_prefetch_opt.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "file_index_opt.h"
#include "load_opt.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "zlib.h"

namespace propti {

namespace {

// Minimal ZIP central directory record for direct raw-DEFLATE / STORE extraction
struct ZipCdEntry {
    uint32_t localHeaderOffset = 0;
    uint32_t compSize = 0;
    uint32_t uncompSize = 0;
    uint16_t method = 0;
};

struct ZipCdCache {
    std::unordered_map<std::string, ZipCdEntry> entries;
};

struct PendingFile {
    std::string normPath;
    std::string zipPath;
    std::string entryName;
};

struct PrefetchJob {
    std::string normPath;
    std::string zipPath;
    uint32_t localHeaderOffset = 0;
    uint32_t compSize = 0;
    uint32_t uncompSize = 0;
    uint16_t method = 0;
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
    std::vector<uint8_t> data;
};

constexpr size_t kMaxInflightBytes = 48u * 1024u * 1024u;
constexpr int kNumPrefetchWorkers = 4;

using FnSweep = void(__thiscall*)(void* texMgr);
using FnGeomLoadUsed = void(__thiscall*)(void* gtm);
using FnSoundHandleEvent = void(__thiscall*)(void* self, int cat, int id, void* a3, void* a4);

uintptr_t g_rendBase = 0;
FnSweep g_origSweepPostLoad = nullptr;
FnSweep g_origSweepPass2 = nullptr;
FnGeomLoadUsed g_origGeomLoadUsed = nullptr;
FnSoundHandleEvent g_origSoundHandleEvent = nullptr;

bool g_installed = false;
int g_workerCount = kNumPrefetchWorkers;

std::atomic<bool> g_prefetchActive{false};
std::atomic<bool> g_cancel{false};
std::atomic<size_t> g_nextJobIdx{0};

CRITICAL_SECTION g_cs;
CONDITION_VARIABLE g_cvReady;
CONDITION_VARIABLE g_cvSpace;
bool g_syncInit = false;

// Persistent ZIP CD cache across sound/geom/tex/tex2 phases (cleared on archive mount/unmount/level reset)
std::unordered_map<std::string, ZipCdCache> g_zipCdCaches;
// Sound path hints recorded by L6 during .con/.tweak loading before BfSound::handleEvent(5, 3)
std::unordered_set<std::string> g_soundHintSet;
std::vector<std::string> g_soundHints;

std::vector<PrefetchJob> g_jobs;
std::unordered_map<std::string, size_t> g_pathToJob;
std::vector<PrefetchSlot> g_slots;
size_t g_inflightBytes = 0;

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

enum class ActiveScope : uint8_t {
    None = 0,
    Sound = 1,
    Geom = 2,
    Tex = 3,
};
std::atomic<uint8_t> g_activeScope{0};

bool readVc71StdString(const VC71String* s, std::string& out) {
    char buf[4097];
    if (!readVc71String(s, buf, sizeof(buf))) return false;
    out.assign(buf, s->size);
    return true;
}

void normalizeSlashLower(const char* src, size_t len, std::string& out) {
    out.clear();
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(src[i]);
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        if (c == '/' && !out.empty() && out.back() == '/') continue;
        out.push_back(static_cast<char>(c));
    }
    while (out.size() >= 2 && out[0] == '.' && out[1] == '/') out.erase(0, 2);
    while (!out.empty() && out[0] == '/') out.erase(0, 1);
}

void releaseInflightBytes(size_t n) {
    if (n == 0 || !g_syncInit || !g_prefetchActive.load(std::memory_order_acquire)) return;
    EnterCriticalSection(&g_cs);
    if (g_inflightBytes >= n) g_inflightBytes -= n;
    else g_inflightBytes = 0;
    WakeAllConditionVariable(&g_cvSpace);
    LeaveCriticalSection(&g_cs);
}

// Lightweight INonlinearStream implementation matching PRBF2.exe vtable layout (+0x00 .. +0x38).
// Owned by engine callers; releases its buffer immediately on final release().
class PrefetchMemStream {
public:
    explicit PrefetchMemStream(std::vector<uint8_t>&& buf)
        : m_vptr(kVtable),
          m_refCount(1),
          m_data(std::move(buf)),
          m_pos(0),
          m_trackedBytes(m_data.size()) {}

    PR_HOOK_ALIGN static void __fastcall vAddRef(PrefetchMemStream* s, void*) {
        s->m_refCount.fetch_add(1, std::memory_order_relaxed);
    }
    PR_HOOK_ALIGN static int __fastcall vGetRef(PrefetchMemStream* s, void*) {
        return static_cast<int>(s->m_refCount.load(std::memory_order_acquire));
    }
    PR_HOOK_ALIGN static int __fastcall vRelease(PrefetchMemStream* s, void*) {
        LONG r = s->m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r <= 0) {
            size_t bytes = s->m_trackedBytes;
            delete s;
            releaseInflightBytes(bytes);
            return 0;
        }
        return static_cast<int>(r);
    }
    PR_HOOK_ALIGN static void* __fastcall vQueryInterface(PrefetchMemStream* s, void*, uint32_t /*iid*/) {
        return s;
    }
    PR_HOOK_ALIGN static uint32_t __fastcall vRead(PrefetchMemStream* s, void*, void* dst, uint32_t n) {
        if (!dst || n == 0 || s->m_pos >= s->m_data.size()) return 0;
        size_t avail = s->m_data.size() - s->m_pos;
        size_t toCopy = (n < avail) ? static_cast<size_t>(n) : avail;
        std::memcpy(dst, s->m_data.data() + s->m_pos, toCopy);
        s->m_pos += toCopy;
        return static_cast<uint32_t>(toCopy);
    }
    PR_HOOK_ALIGN static uint32_t __fastcall vWrite(PrefetchMemStream*, void*, const void*, uint32_t) {
        return 0;
    }
    PR_HOOK_ALIGN static int __fastcall vSkip(PrefetchMemStream* s, void*, uint32_t n) {
        if (s->m_pos >= s->m_data.size()) return static_cast<int>(s->m_pos);
        size_t avail = s->m_data.size() - s->m_pos;
        size_t delta = (static_cast<size_t>(n) < avail) ? static_cast<size_t>(n) : avail;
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
    std::vector<uint8_t> m_data;
    size_t m_pos;
    size_t m_trackedBytes;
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

inline uint16_t rd16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, 2);
    return v;
}

inline uint32_t rd32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

bool readAt(HANDLE h, uint64_t off, void* buf, uint32_t len) {
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(off);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    uint8_t* dst = static_cast<uint8_t*>(buf);
    uint32_t rem = len;
    while (rem > 0) {
        DWORD got = 0;
        if (!ReadFile(h, dst, rem, &got, nullptr) || got == 0) return false;
        dst += got;
        rem -= got;
    }
    return true;
}

bool parseZipCentralDirectory(const std::string& zipPath, ZipCdCache& out) {
    HANDLE h = CreateFileA(zipPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fsize{};
    if (!GetFileSizeEx(h, &fsize) || fsize.QuadPart < 22) {
        CloseHandle(h);
        return false;
    }

    uint64_t tailLen = (fsize.QuadPart > 65557) ? 65557u : static_cast<uint64_t>(fsize.QuadPart);
    uint64_t tailOff = static_cast<uint64_t>(fsize.QuadPart) - tailLen;
    std::vector<uint8_t> tail(static_cast<size_t>(tailLen));
    if (!readAt(h, tailOff, tail.data(), static_cast<uint32_t>(tailLen))) {
        CloseHandle(h);
        return false;
    }

    // Locate EOCD signature 0x06054B50 from end
    int64_t eocdIdx = -1;
    for (int64_t i = static_cast<int64_t>(tailLen) - 22; i >= 0; --i) {
        if (tail[i] == 0x50 && tail[i + 1] == 0x4B && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
            uint16_t commentLen = rd16(tail.data() + i + 20);
            if (static_cast<uint64_t>(i) + 22u + commentLen == tailLen) {
                eocdIdx = i;
                break;
            }
        }
    }
    if (eocdIdx < 0) {
        CloseHandle(h);
        return false;
    }

    uint32_t cdSize = rd32(tail.data() + eocdIdx + 12);
    uint32_t cdOff = rd32(tail.data() + eocdIdx + 16);
    if (cdSize == 0 || static_cast<uint64_t>(cdOff) + cdSize > static_cast<uint64_t>(fsize.QuadPart)) {
        CloseHandle(h);
        return false;
    }

    std::vector<uint8_t> cd(cdSize);
    if (!readAt(h, cdOff, cd.data(), cdSize)) {
        CloseHandle(h);
        return false;
    }
    CloseHandle(h);

    size_t pos = 0;
    std::string name;
    while (pos + 46 <= cdSize) {
        if (rd32(cd.data() + pos) != 0x02014B50u) break;
        uint16_t method = rd16(cd.data() + pos + 10);
        uint32_t compSize = rd32(cd.data() + pos + 20);
        uint32_t uncompSize = rd32(cd.data() + pos + 24);
        uint16_t nameLen = rd16(cd.data() + pos + 28);
        uint16_t extraLen = rd16(cd.data() + pos + 30);
        uint16_t commentLen = rd16(cd.data() + pos + 32);
        uint32_t localOff = rd32(cd.data() + pos + 42);
        if (pos + 46 + nameLen > cdSize) break;

        if (uncompSize > 0 && uncompSize <= 32u * 1024u * 1024u && (method == 0 || method == 8)) {
            name.clear();
            name.reserve(nameLen);
            for (uint16_t k = 0; k < nameLen; ++k) {
                unsigned char c = cd[pos + 46 + k];
                if (c == '\\') c = '/';
                else if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
                name.push_back(static_cast<char>(c));
            }
            if (!name.empty() && name.back() != '/') {
                out.entries.emplace(std::move(name), ZipCdEntry{localOff, compSize, uncompSize, method});
            }
        }
        pos += 46u + nameLen + extraLen + commentLen;
    }
    return true;
}

bool inflateJob(const PrefetchJob& job, std::unordered_map<std::string, HANDLE>& handles,
                std::vector<uint8_t>& compBuf, std::vector<uint8_t>& outBuf) {
    if (job.uncompSize == 0 || job.uncompSize > 32u * 1024u * 1024u) return false;
    if (job.method != 0 && job.method != 8) return false;

    HANDLE h = INVALID_HANDLE_VALUE;
    auto hit = handles.find(job.zipPath);
    if (hit != handles.end()) {
        h = hit->second;
    } else {
        h = CreateFileA(job.zipPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        handles.emplace(job.zipPath, h);
    }

    uint8_t lfh[30];
    if (!readAt(h, job.localHeaderOffset, lfh, 30)) return false;
    if (rd32(lfh) != 0x04034B50u) return false;
    uint16_t nameLen = rd16(lfh + 26);
    uint16_t extraLen = rd16(lfh + 28);
    uint64_t dataOff = static_cast<uint64_t>(job.localHeaderOffset) + 30u + nameLen + extraLen;

    outBuf.resize(job.uncompSize);
    if (job.method == 0) {
        if (job.compSize != job.uncompSize) return false;
        return readAt(h, dataOff, outBuf.data(), job.uncompSize);
    }

    if (job.compSize == 0 || job.compSize > 64u * 1024u * 1024u) return false;
    compBuf.resize(job.compSize);
    if (!readAt(h, dataOff, compBuf.data(), job.compSize)) return false;

    z_stream zs{};
    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
    zs.next_in = compBuf.data();
    zs.avail_in = job.compSize;
    zs.next_out = outBuf.data();
    zs.avail_out = job.uncompSize;

    int rc = inflate(&zs, Z_FINISH);
    inflateEnd(&zs);
    return (rc == Z_STREAM_END && zs.total_out == job.uncompSize);
}

PR_HOOK_ALIGN DWORD WINAPI prefetchWorkerProc(LPVOID /*param*/) {
    std::unordered_map<std::string, HANDLE> handles;
    std::vector<uint8_t> compBuf;
    compBuf.reserve(256 * 1024);

    while (!g_cancel.load(std::memory_order_relaxed)) {
        size_t idx = g_nextJobIdx.fetch_add(1, std::memory_order_relaxed);
        if (idx >= g_jobs.size()) break;

        const PrefetchJob& job = g_jobs[idx];

        EnterCriticalSection(&g_cs);
        while (!g_cancel.load(std::memory_order_relaxed) &&
               g_inflightBytes + job.uncompSize > kMaxInflightBytes &&
               g_inflightBytes > 0) {
            SleepConditionVariableCS(&g_cvSpace, &g_cs, 20);
        }
        if (g_cancel.load(std::memory_order_relaxed) || g_slots[idx].state != JobState::Pending) {
            LeaveCriticalSection(&g_cs);
            continue;
        }
        g_slots[idx].state = JobState::InProgress;
        g_inflightBytes += job.uncompSize;
        LeaveCriticalSection(&g_cs);

        std::vector<uint8_t> outBuf;
        bool ok = inflateJob(job, handles, compBuf, outBuf);

        EnterCriticalSection(&g_cs);
        if (ok && !g_cancel.load(std::memory_order_relaxed) && g_slots[idx].state == JobState::InProgress) {
            g_slots[idx].data = std::move(outBuf);
            g_slots[idx].state = JobState::Ready;
            g_inflatedOk.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_slots[idx].state = JobState::Failed;
            if (g_inflightBytes >= job.uncompSize) g_inflightBytes -= job.uncompSize;
            else g_inflightBytes = 0;
            WakeAllConditionVariable(&g_cvSpace);
            if (!ok) g_inflatedFail.fetch_add(1, std::memory_order_relaxed);
        }
        WakeAllConditionVariable(&g_cvReady);
        LeaveCriticalSection(&g_cs);
    }

    for (auto& kv : handles) {
        if (kv.second != INVALID_HANDLE_VALUE) CloseHandle(kv.second);
    }
    return 0;
}

template <typename Fn>
void runPrefetchScope(const std::vector<PendingFile>& pending, ActiveScope scope, Fn&& body) {
    if (pending.size() < 8 || g_prefetchActive.load(std::memory_order_acquire)) {
        body();
        return;
    }

    // Ensure ZIP central directories are parsed once per unique archive (reused across phases)
    std::vector<std::string> missingZips;
    EnterCriticalSection(&g_cs);
    for (const auto& pf : pending) {
        if (g_zipCdCaches.find(pf.zipPath) == g_zipCdCaches.end()) {
            missingZips.push_back(pf.zipPath);
            g_zipCdCaches.emplace(pf.zipPath, ZipCdCache{});
        }
    }
    LeaveCriticalSection(&g_cs);

    for (const auto& zp : missingZips) {
        ZipCdCache parsed;
        parseZipCentralDirectory(zp, parsed);
        EnterCriticalSection(&g_cs);
        g_zipCdCaches[zp] = std::move(parsed);
        LeaveCriticalSection(&g_cs);
    }

    EnterCriticalSection(&g_cs);
    g_jobs.clear();
    g_pathToJob.clear();
    g_jobs.reserve(pending.size());
    g_pathToJob.reserve(pending.size() * 2);

    for (const auto& pf : pending) {
        if (g_pathToJob.find(pf.normPath) != g_pathToJob.end()) continue;
        auto cit = g_zipCdCaches.find(pf.zipPath);
        if (cit == g_zipCdCaches.end()) continue;
        auto eit = cit->second.entries.find(pf.entryName);
        if (eit == cit->second.entries.end()) continue;
        size_t idx = g_jobs.size();
        g_pathToJob.emplace(pf.normPath, idx);
        g_jobs.push_back(PrefetchJob{
            pf.normPath, pf.zipPath,
            eit->second.localHeaderOffset,
            eit->second.compSize,
            eit->second.uncompSize,
            eit->second.method
        });
    }
    size_t jobCount = g_jobs.size();
    LeaveCriticalSection(&g_cs);

    if (jobCount < 8) {
        EnterCriticalSection(&g_cs);
        g_jobs.clear();
        g_pathToJob.clear();
        LeaveCriticalSection(&g_cs);
        body();
        return;
    }

    g_slots.clear();
    g_slots.resize(jobCount);
    g_inflightBytes = 0;
    g_nextJobIdx.store(0, std::memory_order_relaxed);
    g_cancel.store(false, std::memory_order_relaxed);
    g_activeScope.store(static_cast<uint8_t>(scope), std::memory_order_relaxed);
    g_prefetchActive.store(true, std::memory_order_release);
    g_jobsQueued.fetch_add(jobCount, std::memory_order_relaxed);

    int nw = g_workerCount;
    if (nw < 1) nw = 1;
    if (nw > 6) nw = 6;
    HANDLE threads[6] = {};
    int started = 0;
    for (int i = 0; i < nw; ++i) {
        HANDLE t = CreateThread(nullptr, 0, &prefetchWorkerProc, nullptr, 0, nullptr);
        if (t) threads[started++] = t;
    }

    // Run unmodified retail loader on the main thread
    body();

    // Tear down workers and release any unused prefetched buffers (0 steady-state RAM)
    g_prefetchActive.store(false, std::memory_order_release);
    g_activeScope.store(static_cast<uint8_t>(ActiveScope::None), std::memory_order_relaxed);
    g_cancel.store(true, std::memory_order_release);
    EnterCriticalSection(&g_cs);
    WakeAllConditionVariable(&g_cvSpace);
    WakeAllConditionVariable(&g_cvReady);
    LeaveCriticalSection(&g_cs);

    if (started > 0) {
        WaitForMultipleObjects(static_cast<DWORD>(started), threads, TRUE, INFINITE);
        for (int i = 0; i < started; ++i) CloseHandle(threads[i]);
    }

    EnterCriticalSection(&g_cs);
    g_slots.clear();
    g_jobs.clear();
    g_pathToJob.clear();
    g_inflightBytes = 0;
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

    std::vector<std::string> hints;
    EnterCriticalSection(&g_cs);
    hints.swap(g_soundHints);
    g_soundHintSet.clear();
    LeaveCriticalSection(&g_cs);

    std::vector<PendingFile> pending;
    pending.reserve(hints.size());
    std::string zipPath;
    std::string entryName;
    for (const auto& h : hints) {
        if (lookupArchiveEntry(h, zipPath, entryName)) {
            pending.push_back(PendingFile{h, zipPath, entryName});
        }
    }

    if (pending.size() >= 8) {
        g_soundBatches.fetch_add(1, std::memory_order_relaxed);
    }
    runPrefetchScope(pending, ActiveScope::Sound, [&]() {
        g_origSoundHandleEvent(self, cat, id, a3, a4);
    });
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
    if (!isReadable(tmplMap, sizeof(Vc71MapHead)) || tmplMap->size < 8) {
        g_origGeomLoadUsed(gtm);
        return;
    }

    std::string meshSubdir = "meshes/";
    if (g_rendBase) {
        const auto* subStr = reinterpret_cast<const VC71String*>(g_rendBase + proffsets::renddx9::kGlobal_MeshSubdirStr);
        std::string tmp;
        if (isReadable(subStr, sizeof(VC71String)) && readVc71StdString(subStr, tmp) && !tmp.empty()) {
            meshSubdir = std::move(tmp);
        }
    }

    std::vector<PendingFile> pending;
    pending.reserve(tmplMap->size);

    std::string gName;
    std::string gPath;
    std::string rawBase;
    std::string normBase;
    std::string cand;
    std::string zipPath;
    std::string entryName;

    walkVc71Tree(tmplMap, 65536u, [&](Vc71TreeNode* node) {
        auto* nb = reinterpret_cast<uint8_t*>(node);
        if (!isReadable(nb, 0x2C)) return;
        void* gt = *reinterpret_cast<void**>(nb + 0x28);
        if (!gt || !isReadable(gt, 0x50)) return;
        auto* gb = reinterpret_cast<uint8_t*>(gt);
        if (gb[0x04] == 0 || gb[0x4C] != 0) return; // !isUsed || isLoaded

        const auto* nameStr = reinterpret_cast<const VC71String*>(gb + 0x14);
        const auto* pathStr = reinterpret_cast<const VC71String*>(gb + 0x30);
        if (!readVc71StdString(nameStr, gName) || gName.empty()) return;
        if (!readVc71StdString(pathStr, gPath) || gPath.empty()) return;

        rawBase.clear();
        rawBase.reserve(gPath.size() + meshSubdir.size() + gName.size() + 2);
        rawBase.append(gPath);
        rawBase.push_back('/');
        rawBase.append(meshSubdir);
        rawBase.push_back('/');
        rawBase.append(gName);
        normalizeSlashLower(rawBase.data(), rawBase.size(), normBase);

        static const char* kExts[3] = {".staticmesh", ".bundledmesh", ".skinnedmesh"};
        for (const char* ext : kExts) {
            cand = normBase;
            cand += ext;
            if (lookupArchiveEntry(cand, zipPath, entryName)) {
                pending.push_back(PendingFile{cand, zipPath, entryName});
                break;
            }
        }
    });

    if (pending.size() >= 8) {
        g_geomBatches.fetch_add(1, std::memory_order_relaxed);
    }
    runPrefetchScope(pending, ActiveScope::Geom, [&]() {
        g_origGeomLoadUsed(gtm);
    });
}

// ---------------------------------------------------------------------------
// Scope 3 & 4: TextureManager::sweep(postLoad) & sweepPass2 parallel DDS prefetch
// ---------------------------------------------------------------------------
void collectTexSweepPending(void* texMgr, bool pass2, std::vector<PendingFile>& pending) {
    auto* tmBytes = reinterpret_cast<uint8_t*>(texMgr);
    const auto* texMap = reinterpret_cast<const Vc71MapHead*>(tmBytes + proffsets::renddx9::kTexMgr_TexturesOff);
    if (!isReadable(texMap, sizeof(Vc71MapHead)) || texMap->size < 8) return;

    std::string suffix;
    const auto* sufStr = reinterpret_cast<const VC71String*>(tmBytes + proffsets::renddx9::kTexMgr_FileSuffixOff);
    if (isReadable(sufStr, sizeof(VC71String))) {
        readVc71StdString(sufStr, suffix);
    }

    pending.reserve(texMap->size);
    std::string key;
    std::string cand;
    std::string zipPath;
    std::string entryName;

    walkVc71Tree(texMap, 65536u, [&](Vc71TreeNode* node) {
        auto* nb = reinterpret_cast<uint8_t*>(node);
        if (!isReadable(nb, 0x2C)) return;
        const auto* keyStr = reinterpret_cast<const VC71String*>(nb + 0x0C);
        void* tex = *reinterpret_cast<void**>(nb + 0x28);
        if (!tex || !isReadable(tex, 0x80)) return;
        auto* tb = reinterpret_cast<uint8_t*>(tex);

        if (!pass2) {
            int32_t refCount = *reinterpret_cast<int32_t*>(tb + 0x04);
            void* baseTex = *reinterpret_cast<void**>(tb + 0x08);
            if (refCount <= 1 || baseTex != nullptr) return;
        } else {
            if (suffix.empty() && tb[0x78] == 0) return;
        }
        if (!readVc71StdString(keyStr, key) || key.empty()) return;

        normalizeSlashLower(key.data(), key.size(), cand);

        bool trySuf = pass2 ? !suffix.empty() : (tb[0x78] != 0 && !suffix.empty());
        if (trySuf) {
            std::string sufCand = cand + "_" + suffix + ".dds";
            for (char& ch : sufCand) {
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            }
            if (lookupArchiveEntry(sufCand, zipPath, entryName)) {
                pending.push_back(PendingFile{std::move(sufCand), zipPath, entryName});
                return;
            }
            if (pass2 && tb[0x78] == 0) return;
        }
        cand += ".dds";
        if (lookupArchiveEntry(cand, zipPath, entryName)) {
            pending.push_back(PendingFile{cand, zipPath, entryName});
        }
    });
}

PR_HOOK_ALIGN void __fastcall hookSweepPostLoad(void* texMgr, void* /*edx*/) {
    if (!texMgr || !g_origSweepPostLoad) return;
    std::vector<PendingFile> pending;
    collectTexSweepPending(texMgr, false, pending);
    if (pending.size() >= 8) {
        g_sweeps.fetch_add(1, std::memory_order_relaxed);
    }
    runPrefetchScope(pending, ActiveScope::Tex, [&]() {
        g_origSweepPostLoad(texMgr);
    });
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
    std::vector<PendingFile> pending;
    collectTexSweepPending(texMgr, true, pending);
    if (pending.size() >= 8) {
        g_tex2Batches.fetch_add(1, std::memory_order_relaxed);
    }
    runPrefetchScope(pending, ActiveScope::Tex, [&]() {
        g_origSweepPass2(texMgr);
    });
}

} // namespace

void recordSoundPrefetchHint(const char* path, size_t len) {
    if (!g_installed || !path || len < 5u || len > 512u) return;
    std::string norm;
    normalizeSlashLower(path, len, norm);
    if (norm.empty()) return;
    EnterCriticalSection(&g_cs);
    if (g_soundHints.size() < 8192u && g_soundHintSet.insert(norm).second) {
        g_soundHints.push_back(std::move(norm));
    }
    LeaveCriticalSection(&g_cs);
}

void invalidatePrefetchCdCache() {
    if (!g_syncInit) return;
    EnterCriticalSection(&g_cs);
    g_zipCdCaches.clear();
    g_soundHints.clear();
    g_soundHintSet.clear();
    LeaveCriticalSection(&g_cs);
}

void* tryTakePrefetchedTextureStream(const std::string& normPath) {
    if (!g_prefetchActive.load(std::memory_order_acquire)) return nullptr;

    std::vector<uint8_t> buf;
    EnterCriticalSection(&g_cs);
    if (!g_prefetchActive.load(std::memory_order_acquire)) {
        LeaveCriticalSection(&g_cs);
        return nullptr;
    }
    auto it = g_pathToJob.find(normPath);
    if (it == g_pathToJob.end() || it->second >= g_slots.size()) {
        LeaveCriticalSection(&g_cs);
        return nullptr;
    }
    size_t idx = it->second;
    PrefetchSlot& slot = g_slots[idx];
    if (slot.state == JobState::InProgress) {
        g_streamWaits.fetch_add(1, std::memory_order_relaxed);
        while (slot.state == JobState::InProgress && !g_cancel.load(std::memory_order_relaxed)) {
            SleepConditionVariableCS(&g_cvReady, &g_cs, 20);
        }
    }
    if (slot.state == JobState::Ready) {
        buf = std::move(slot.data);
        slot.state = JobState::Taken;
    } else if (slot.state == JobState::Pending) {
        // Main thread reached this entry before workers; mark Taken so workers skip it
        slot.state = JobState::Taken;
    }
    LeaveCriticalSection(&g_cs);

    if (buf.empty()) return nullptr;

    g_streamHits.fetch_add(1, std::memory_order_relaxed);
    g_bytesServed.fetch_add(buf.size(), std::memory_order_relaxed);
    const uint8_t sc = g_activeScope.load(std::memory_order_relaxed);
    if (sc == static_cast<uint8_t>(ActiveScope::Sound)) g_soundHits.fetch_add(1, std::memory_order_relaxed);
    else if (sc == static_cast<uint8_t>(ActiveScope::Geom)) g_geomHits.fetch_add(1, std::memory_order_relaxed);
    else if (sc == static_cast<uint8_t>(ActiveScope::Tex)) g_texHits.fetch_add(1, std::memory_order_relaxed);
    return new PrefetchMemStream(std::move(buf));
}

bool installTexPrefetchHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, TexPrefetchLogFn logFn) {
    if (!cfg.optTexPrefetch || !cfg.optFastArchiveIndex || !rendMod || g_installed) return false;

    if (!g_syncInit) {
        InitializeCriticalSection(&g_cs);
        InitializeConditionVariable(&g_cvReady);
        InitializeConditionVariable(&g_cvSpace);
        g_syncInit = true;
    }
    g_workerCount = (cfg.workerThreads > 0) ? cfg.workerThreads : kNumPrefetchWorkers;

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
              g_workerCount, static_cast<unsigned>(kMaxInflightBytes / (1024 * 1024)));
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
