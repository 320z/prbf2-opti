#include "prefetch_mem_stream.h"

#include <cstring>

namespace propti {

PR_HOOK_ALIGN void __fastcall PrefetchMemStream::vAddRef(PrefetchMemStream* s, void*) {
    s->m_refCount.fetch_add(1, std::memory_order_relaxed);
}

PR_HOOK_ALIGN int __fastcall PrefetchMemStream::vGetRef(PrefetchMemStream* s, void*) {
    return static_cast<int>(s->m_refCount.load(std::memory_order_acquire));
}

PR_HOOK_ALIGN int __fastcall PrefetchMemStream::vRelease(PrefetchMemStream* s, void*) {
    LONG r = s->m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (r <= 0) {
        const size_t bytes = s->m_trackedBytes;
        delete s;
        releaseInflightBytes(bytes);
        return 0;
    }
    return static_cast<int>(r);
}

PR_HOOK_ALIGN void* __fastcall PrefetchMemStream::vQueryInterface(PrefetchMemStream* s, void*, uint32_t /*iid*/) {
    return s;
}

PR_HOOK_ALIGN uint32_t __fastcall PrefetchMemStream::vRead(PrefetchMemStream* s, void*, void* dst, uint32_t n) {
    if (!dst || n == 0u || s->m_pos >= s->m_data.size()) return 0u;
    const size_t avail = s->m_data.size() - s->m_pos;
    const size_t toCopy = (n < avail) ? static_cast<size_t>(n) : avail;
    std::memcpy(dst, s->m_data.data() + s->m_pos, toCopy);
    s->m_pos += toCopy;
    return static_cast<uint32_t>(toCopy);
}

PR_HOOK_ALIGN uint32_t __fastcall PrefetchMemStream::vWrite(PrefetchMemStream*, void*, const void*, uint32_t) {
    return 0u;
}

PR_HOOK_ALIGN int __fastcall PrefetchMemStream::vSkip(PrefetchMemStream* s, void*, uint32_t n) {
    if (s->m_pos >= s->m_data.size()) return static_cast<int>(s->m_pos);
    const size_t avail = s->m_data.size() - s->m_pos;
    const size_t delta = (static_cast<size_t>(n) < avail) ? static_cast<size_t>(n) : avail;
    s->m_pos += delta;
    return static_cast<int>(s->m_pos);
}

PR_HOOK_ALIGN int __fastcall PrefetchMemStream::vGetAvailableBytes(PrefetchMemStream* s, void*) {
    return static_cast<int>(s->m_data.size() - s->m_pos);
}

PR_HOOK_ALIGN void* __fastcall PrefetchMemStream::vClone(PrefetchMemStream*, void*) {
    return nullptr;
}

PR_HOOK_ALIGN bool __fastcall PrefetchMemStream::vCanRead(PrefetchMemStream*, void*) {
    return true;
}

PR_HOOK_ALIGN bool __fastcall PrefetchMemStream::vCanWrite(PrefetchMemStream*, void*) {
    return false;
}

PR_HOOK_ALIGN void __fastcall PrefetchMemStream::vFlushWrite(PrefetchMemStream*, void*) {}

PR_HOOK_ALIGN int __fastcall PrefetchMemStream::vSeek(PrefetchMemStream* s, void*, int origin, int offset) {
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

PR_HOOK_ALIGN int __fastcall PrefetchMemStream::vGetPosition(PrefetchMemStream* s, void*) {
    return static_cast<int>(s->m_pos);
}

PR_HOOK_ALIGN int __fastcall PrefetchMemStream::vGetSize(PrefetchMemStream* s, void*) {
    return static_cast<int>(s->m_data.size());
}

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

} // namespace propti
