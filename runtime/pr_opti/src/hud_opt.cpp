#include "hud_opt.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"

namespace propti {

namespace {

constexpr uint32_t kSlotEmpty     = 0xFFFFFFFFu;
constexpr uint32_t kSlotTombstone = 0xFFFFFFFEu;

inline uint32_t hashString32(std::string_view s) noexcept {
    const uint64_t h = fnv1a64(s.data(), s.size());
    return static_cast<uint32_t>(h ^ (h >> 32));
}

inline uint32_t hashTexKey32(void* ref2, std::string_view lowerName) noexcept {
    uint64_t h = fnv1a64(lowerName.data(), lowerName.size());
    h ^= static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ref2)) * 11400714819323198485ull;
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 27;
    return static_cast<uint32_t>(h ^ (h >> 32));
}

inline size_t nextPow2(size_t n) noexcept {
    size_t cap = 16u;
    while (cap < n) cap <<= 1u;
    return cap;
}

// ---------------------------------------------------------------------------
// Zero-alloc flat string arena + open-addressed FNV-1a table for NameTree
// ---------------------------------------------------------------------------
struct ContainerIndex {
    struct Slot {
        uint32_t hash   = 0u;
        uint32_t offset = kSlotEmpty;
        uint32_t len    = 0u;
        void*    value  = nullptr;
    };

    std::vector<Slot> slots;
    std::vector<char> arena;
    size_t count      = 0u;
    size_t tombstones = 0u;
    bool   dirty      = false;

    void clear() {
        for (Slot& s : slots) {
            s.offset = kSlotEmpty;
            s.value  = nullptr;
        }
        arena.clear();
        count = 0u;
        tombstones = 0u;
    }

    void rehash(size_t newCap) {
        newCap = nextPow2(newCap);
        std::vector<Slot> nextSlots(newCap);
        std::vector<char> nextArena;
        nextArena.reserve(arena.size());
        const size_t mask = newCap - 1u;

        for (const Slot& s : slots) {
            if (s.offset >= kSlotTombstone) continue;
            const uint32_t newOff = static_cast<uint32_t>(nextArena.size());
            nextArena.insert(nextArena.end(), arena.data() + s.offset, arena.data() + s.offset + s.len);
            size_t idx = s.hash & mask;
            while (nextSlots[idx].offset != kSlotEmpty) {
                idx = (idx + 1u) & mask;
            }
            nextSlots[idx] = Slot{s.hash, newOff, s.len, s.value};
        }
        slots.swap(nextSlots);
        arena.swap(nextArena);
        tombstones = 0u;
    }

    void* find(std::string_view key) const noexcept {
        if (slots.empty() || count == 0u) return nullptr;
        const uint32_t h = hashString32(key);
        const uint32_t len = static_cast<uint32_t>(key.size());
        const size_t mask = slots.size() - 1u;
        size_t idx = h & mask;
        for (;;) {
            const Slot& s = slots[idx];
            if (s.offset == kSlotEmpty) return nullptr;
            if (s.offset != kSlotTombstone && s.hash == h && s.len == len &&
                (len == 0u || std::memcmp(arena.data() + s.offset, key.data(), len) == 0)) {
                return s.value;
            }
            idx = (idx + 1u) & mask;
        }
    }

    void insert(std::string_view key, void* value) {
        if (slots.empty()) {
            rehash(16u);
        } else if ((count + tombstones + 1u) * 10u >= slots.size() * 7u) {
            const size_t target = (count * 2u < slots.size()) ? slots.size() : (slots.size() * 2u);
            rehash(target);
        }

        const uint32_t h = hashString32(key);
        const uint32_t len = static_cast<uint32_t>(key.size());
        const size_t mask = slots.size() - 1u;
        size_t idx = h & mask;
        size_t firstTomb = slots.size();

        for (;;) {
            Slot& s = slots[idx];
            if (s.offset == kSlotEmpty) {
                Slot& dst = (firstTomb < slots.size()) ? slots[firstTomb] : s;
                if (dst.offset == kSlotTombstone) --tombstones;
                const uint32_t off = static_cast<uint32_t>(arena.size());
                if (len > 0u) {
                    arena.insert(arena.end(), key.data(), key.data() + len);
                }
                dst = Slot{h, off, len, value};
                ++count;
                return;
            }
            if (s.offset == kSlotTombstone) {
                if (firstTomb == slots.size()) firstTomb = idx;
            } else if (s.hash == h && s.len == len &&
                       (len == 0u || std::memcmp(arena.data() + s.offset, key.data(), len) == 0)) {
                s.value = value;
                return;
            }
            idx = (idx + 1u) & mask;
        }
    }
};

// ---------------------------------------------------------------------------
// Zero-alloc flat open-addressed cache for Ref2System::loadTexture
// ---------------------------------------------------------------------------
struct Ref2TexCache {
    struct Slot {
        void*    ref2   = nullptr;
        uint32_t hash   = 0u;
        uint32_t offset = kSlotEmpty;
        uint32_t len    = 0u;
        uint32_t handle = 0u;
    };

    std::vector<Slot> slots;
    std::vector<char> arena;
    size_t count      = 0u;
    size_t tombstones = 0u;

    void resetAll() {
        for (Slot& s : slots) {
            s.ref2   = nullptr;
            s.offset = kSlotEmpty;
            s.handle = 0u;
        }
        arena.clear();
        count = 0u;
        tombstones = 0u;
    }

    void rehash(size_t newCap) {
        newCap = nextPow2(newCap);
        std::vector<Slot> nextSlots(newCap);
        std::vector<char> nextArena;
        nextArena.reserve(arena.size());
        const size_t mask = newCap - 1u;

        for (const Slot& s : slots) {
            if (s.offset >= kSlotTombstone) continue;
            const uint32_t newOff = static_cast<uint32_t>(nextArena.size());
            nextArena.insert(nextArena.end(), arena.data() + s.offset, arena.data() + s.offset + s.len);
            size_t idx = s.hash & mask;
            while (nextSlots[idx].offset != kSlotEmpty) {
                idx = (idx + 1u) & mask;
            }
            nextSlots[idx] = Slot{s.ref2, s.hash, newOff, s.len, s.handle};
        }
        slots.swap(nextSlots);
        arena.swap(nextArena);
        tombstones = 0u;
    }

    bool find(void* ref2, std::string_view lowerName, uint32_t& outHandle) const noexcept {
        if (slots.empty() || count == 0u) return false;
        const uint32_t h = hashTexKey32(ref2, lowerName);
        const uint32_t len = static_cast<uint32_t>(lowerName.size());
        const size_t mask = slots.size() - 1u;
        size_t idx = h & mask;
        for (;;) {
            const Slot& s = slots[idx];
            if (s.offset == kSlotEmpty) return false;
            if (s.offset != kSlotTombstone && s.ref2 == ref2 && s.hash == h && s.len == len &&
                (len == 0u || std::memcmp(arena.data() + s.offset, lowerName.data(), len) == 0)) {
                outHandle = s.handle;
                return true;
            }
            idx = (idx + 1u) & mask;
        }
    }

    void insert(void* ref2, std::string_view lowerName, uint32_t handle) {
        if (slots.empty()) {
            rehash(64u);
        } else if ((count + tombstones + 1u) * 10u >= slots.size() * 7u) {
            const size_t target = (count * 2u < slots.size()) ? slots.size() : (slots.size() * 2u);
            rehash(target);
        }

        const uint32_t h = hashTexKey32(ref2, lowerName);
        const uint32_t len = static_cast<uint32_t>(lowerName.size());
        const size_t mask = slots.size() - 1u;
        size_t idx = h & mask;
        size_t firstTomb = slots.size();

        for (;;) {
            Slot& s = slots[idx];
            if (s.offset == kSlotEmpty) {
                Slot& dst = (firstTomb < slots.size()) ? slots[firstTomb] : s;
                if (dst.offset == kSlotTombstone) --tombstones;
                const uint32_t off = static_cast<uint32_t>(arena.size());
                if (len > 0u) {
                    arena.insert(arena.end(), lowerName.data(), lowerName.data() + len);
                }
                dst = Slot{ref2, h, off, len, handle};
                ++count;
                return;
            }
            if (s.offset == kSlotTombstone) {
                if (firstTomb == slots.size()) firstTomb = idx;
            } else if (s.ref2 == ref2 && s.hash == h && s.len == len &&
                       (len == 0u || std::memcmp(arena.data() + s.offset, lowerName.data(), len) == 0)) {
                s.handle = handle;
                return;
            }
            idx = (idx + 1u) & mask;
        }
    }

    void eraseByHandle(void* ref2, uint32_t handle) noexcept {
        if (slots.empty() || count == 0u) return;
        for (Slot& s : slots) {
            if (s.offset < kSlotTombstone && s.ref2 == ref2 && s.handle == handle) {
                s.ref2   = nullptr;
                s.offset = kSlotTombstone;
                s.handle = 0u;
                --count;
                ++tombstones;
            }
        }
        if (count == 0u) resetAll();
    }

    void eraseByRef2(void* ref2) noexcept {
        if (slots.empty() || count == 0u) return;
        for (Slot& s : slots) {
            if (s.offset < kSlotTombstone && s.ref2 == ref2) {
                s.ref2   = nullptr;
                s.offset = kSlotTombstone;
                s.handle = 0u;
                --count;
                ++tombstones;
            }
        }
        if (count == 0u) resetAll();
    }
};

struct NameTreeNode {
    void** vptr;
    NameTreeNode* next;
};

struct NameTreeContainer {
    void** vptr;
    NameTreeNode* next;
    NameTreeNode* m_children;
    char* m_name;
};

struct NameTreeObjectEntry {
    void** vptr;
    NameTreeNode* next;
    void* m_object;
};

using FnOpNew = void*(__cdecl*)(size_t sz);
using FnObjGetName = const char*(__thiscall*)(void* obj);
using FnNodeGetName = const char*(__thiscall*)(NameTreeNode* node);
using FnNodeGetObject = void*(__thiscall*)(NameTreeNode* node);
using FnNodeIsContainer = bool(__thiscall*)(NameTreeNode* node);
using FnNodeInsert = bool(__thiscall*)(NameTreeNode* node, void* sys, void* obj, const char* container);
using FnNodeCreateContainer = NameTreeNode*(__thiscall*)(NameTreeNode* node, void* sys, const char* path);
using FnNodeEraseObj = bool(__thiscall*)(NameTreeNode* node, void* sys, void* obj);
using FnNodeEraseNode = bool(__thiscall*)(NameTreeNode* node, void* sys, NameTreeNode* target);
using FnNodeClose = bool(__thiscall*)(NameTreeNode* node, void* sys);
using FnNodeFindObj = void*(__thiscall*)(NameTreeNode* node, void* sys, const char* path);
using FnNodeDtor = void*(__thiscall*)(NameTreeNode* node, uint32_t flags);

using FnRef2LoadTex = uint32_t(__thiscall*)(void* sys, const char* name, bool menuPath);
using FnRef2ReleaseTex = void(__thiscall*)(void* sys, uint32_t handle);
using FnRef2Close = bool(__thiscall*)(void* sys);
using FnRef2PreRender = void(__thiscall*)(void* sys);
using FnRef2PostRender = void(__thiscall*)(void* sys);
using FnRef2Helper = void(__thiscall*)(void* sys);
using FnVoidNoArg = void(__thiscall*)(void* obj);
using FnVoidOneArg = void(__thiscall*)(void* obj, void* arg);
using FnClassMgrGet = void*(__thiscall*)(void* cm, void* strObj);
using FnVc71StrCtorCStr = void*(__thiscall*)(void* strObj, const char* cstr);
using FnVc71StrDtor = void(__thiscall*)(void* strObj);
using FnSplitRender = void(__thiscall*)(void* self, void* a0, void* a1, void* a2, void* a3, void* ctx);
using FnSplitUpdate = uint8_t(__thiscall*)(void* self, void* a0, void* a1, void* a2, float dt);

uintptr_t g_exeBase = 0;
void* g_entryVptr = nullptr;
FnOpNew g_fnOpNew = nullptr;

FnNodeDtor g_origContainerDtor = nullptr;
FnNodeDtor g_origRootDtor = nullptr;
FnNodeInsert g_origInsert = nullptr;
FnNodeEraseObj g_origEraseObj = nullptr;
FnNodeEraseNode g_origEraseNode = nullptr;
FnNodeClose g_origContainerClose = nullptr;
FnNodeClose g_origRootClose = nullptr;
FnNodeFindObj g_origFindObj = nullptr;

FnRef2LoadTex g_origLoadTex = nullptr;
FnRef2ReleaseTex g_origReleaseTex = nullptr;
FnRef2Close g_origRef2Close = nullptr;

// Wave 8C H2-H4 state
FnRef2PreRender g_origRef2PreRender = nullptr;
FnRef2PostRender g_origRef2PostRender = nullptr;
FnRef2Helper g_fnPreRenderHelper1 = nullptr;
FnRef2Helper g_fnPreRenderHelper2 = nullptr;
void* g_cachedQuadDrawer = nullptr;

FnSplitRender g_origSplitRender = nullptr;
FnSplitUpdate g_origSplitUpdate = nullptr;
void* g_vtBf2Split = nullptr;
void* g_vtSplit = nullptr;
void* g_vtBf2Cull = nullptr;
void* g_vtCull = nullptr;
void* g_vtShowCond = nullptr;
void* g_vtHudInfoLayer = nullptr;

bool g_installed = false;
bool g_l8Installed = false;
bool g_hInstalled = false;
std::unordered_map<void*, ContainerIndex> g_containers;
Ref2TexCache g_texCache;

uint64_t g_inserts = 0;
uint64_t g_findHits = 0;
uint64_t g_findMisses = 0;
uint64_t g_texHits = 0;
uint64_t g_texMisses = 0;

uint64_t g_hudQuadCacheHit = 0;
uint64_t g_hudBoolSkip = 0;
uint64_t g_hudUpdCullSkip = 0;
uint64_t g_hudRndCullSkip = 0;

inline bool patchSlotExpected(void** slot, void* expected, void* replacement, void** outOrig) {
    return patchVtableSlotAt(slot, reinterpret_cast<uintptr_t>(expected), replacement, outOrig);
}

inline const char* findSep(const char* p) {
    if (!p) return nullptr;
    for (; *p; ++p) {
        if (*p == '/' || *p == '\\') return p;
    }
    return nullptr;
}

inline const char* getObjectName(void* obj) {
    void** vt = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<FnObjGetName>(vt[0x18 / 4])(obj);
}

inline void* getNodeObject(NameTreeNode* n) {
    return reinterpret_cast<FnNodeGetObject>(n->vptr[0x0C / 4])(n);
}

inline bool isNodeContainer(NameTreeNode* n) {
    return reinterpret_cast<FnNodeIsContainer>(n->vptr[0x14 / 4])(n);
}

void rebuildIndex(NameTreeContainer* self, ContainerIndex& idx) {
    idx.clear();
    idx.dirty = false;
    for (NameTreeNode* cur = self->m_children; cur; cur = cur->next) {
        void* obj = getNodeObject(cur);
        if (obj) {
            const char* nm = getObjectName(obj);
            if (nm) idx.insert(std::string_view(nm), obj);
        }
    }
}

ContainerIndex& getOrBuildIndex(NameTreeContainer* self) {
    auto it = g_containers.find(self);
    if (it == g_containers.end()) {
        auto res = g_containers.emplace(self, ContainerIndex{});
        rebuildIndex(self, res.first->second);
        return res.first->second;
    }
    if (it->second.dirty) {
        rebuildIndex(self, it->second);
    }
    return it->second;
}

PR_HOOK_ALIGN bool __fastcall hookInsert(NameTreeContainer* self, void* /*edx*/, void* sys, void* obj, const char* container) {
    if (!obj) return false;
    const char* name = getObjectName(obj);
    if (!name) return false;

    if (container && *container) {
        auto fnCreate = reinterpret_cast<FnNodeCreateContainer>(self->vptr[0x2C / 4]);
        NameTreeNode* sub = fnCreate(reinterpret_cast<NameTreeNode*>(self), sys, container);
        if (!sub) return false;
        auto fnIns = reinterpret_cast<FnNodeInsert>(sub->vptr[0x28 / 4]);
        return fnIns(sub, sys, obj, nullptr);
    }

    ContainerIndex& idx = getOrBuildIndex(self);

    // Keep sub-containers at the front of m_children (matches createContainer invariant),
    // then prepend the new NameTreeObjectEntry in O(1).
    NameTreeNode* prev = nullptr;
    NameTreeNode* cur = self->m_children;
    while (cur && !getNodeObject(cur)) {
        prev = cur;
        cur = cur->next;
    }

    auto* entry = static_cast<NameTreeObjectEntry*>(g_fnOpNew(sizeof(NameTreeObjectEntry)));
    if (!entry) return false;
    entry->vptr = reinterpret_cast<void**>(g_entryVptr);
    entry->next = cur;
    entry->m_object = obj;

    if (prev) {
        prev->next = reinterpret_cast<NameTreeNode*>(entry);
    } else {
        self->m_children = reinterpret_cast<NameTreeNode*>(entry);
    }

    idx.insert(std::string_view(name), obj);
    ++g_inserts;
    return true;
}

void* searchChildren(NameTreeContainer* self, void* sys, const char* path) {
    const char* sep = findSep(path);
    if (!sep) {
        ContainerIndex& idx = getOrBuildIndex(self);
        void* found = idx.find(std::string_view(path));
        if (found) {
            ++g_findHits;
            return found;
        }
        ++g_findMisses;
        return nullptr;
    }

    // Path contains a container separator: check leading sub-containers only
    for (NameTreeNode* cur = self->m_children; cur && !getNodeObject(cur); cur = cur->next) {
        if (isNodeContainer(cur)) {
            auto fnFind = reinterpret_cast<FnNodeFindObj>(cur->vptr[0x40 / 4]);
            void* found = fnFind(cur, sys, path);
            if (found) return found;
        }
    }
    ++g_findMisses;
    return nullptr;
}

PR_HOOK_ALIGN void* __fastcall hookFindObject(NameTreeContainer* self, void* /*edx*/, void* sys, const char* path) {
    if (!path) return nullptr;
    if (self->m_children) {
        if (!self->m_name) {
            void* obj = searchChildren(self, sys, path);
            if (obj) return obj;
        } else {
            const char* sep = findSep(path);
            if (sep) {
                size_t prefixLen = static_cast<size_t>(sep - path);
                if (std::strlen(self->m_name) == prefixLen &&
                    std::memcmp(self->m_name, path, prefixLen) == 0) {
                    void* obj = searchChildren(self, sys, sep + 1);
                    if (obj) return obj;
                }
            }
        }
    }
    if (self->next) {
        auto fnFind = reinterpret_cast<FnNodeFindObj>(self->next->vptr[0x40 / 4]);
        return fnFind(self->next, sys, path);
    }
    return nullptr;
}

PR_HOOK_ALIGN bool __fastcall hookEraseObject(NameTreeContainer* self, void* /*edx*/, void* sys, void* obj) {
    bool ok = g_origEraseObj(reinterpret_cast<NameTreeNode*>(self), sys, obj);
    if (ok) {
        auto it = g_containers.find(self);
        if (it != g_containers.end()) it->second.dirty = true;
    }
    return ok;
}

PR_HOOK_ALIGN bool __fastcall hookEraseNode(NameTreeContainer* self, void* /*edx*/, void* sys, NameTreeNode* target) {
    bool ok = g_origEraseNode(reinterpret_cast<NameTreeNode*>(self), sys, target);
    if (ok) {
        auto it = g_containers.find(self);
        if (it != g_containers.end()) it->second.dirty = true;
    }
    return ok;
}

PR_HOOK_ALIGN bool __fastcall hookContainerClose(NameTreeContainer* self, void* /*edx*/, void* sys) {
    g_containers.erase(self);
    return g_origContainerClose(reinterpret_cast<NameTreeNode*>(self), sys);
}

PR_HOOK_ALIGN bool __fastcall hookRootClose(NameTreeContainer* self, void* /*edx*/, void* sys) {
    g_containers.erase(self);
    return g_origRootClose(reinterpret_cast<NameTreeNode*>(self), sys);
}

PR_HOOK_ALIGN void* __fastcall hookContainerDtor(NameTreeContainer* self, void* /*edx*/, uint32_t flags) {
    g_containers.erase(self);
    return g_origContainerDtor(reinterpret_cast<NameTreeNode*>(self), flags);
}

PR_HOOK_ALIGN void* __fastcall hookRootDtor(NameTreeContainer* self, void* /*edx*/, uint32_t flags) {
    g_containers.erase(self);
    return g_origRootDtor(reinterpret_cast<NameTreeNode*>(self), flags);
}

PR_HOOK_ALIGN uint32_t __fastcall hookLoadTexture(void* self, void* /*edx*/, const char* name, bool menuPath) {
    if (name && *name) {
        const size_t len = std::strlen(name);
        char lowBuf[256];
        std::string heapKey;
        std::string_view keyView;
        if (len <= sizeof(lowBuf)) {
            for (size_t i = 0u; i < len; ++i) {
                lowBuf[i] = static_cast<char>(toLowerAscii(static_cast<unsigned char>(name[i])));
            }
            keyView = std::string_view(lowBuf, len);
        } else {
            heapKey.resize(len);
            for (size_t i = 0u; i < len; ++i) {
                heapKey[i] = static_cast<char>(toLowerAscii(static_cast<unsigned char>(name[i])));
            }
            keyView = heapKey;
        }

        uint32_t cached = 0u;
        if (g_texCache.find(self, keyView, cached)) {
            ++g_texHits;
            return cached;
        }
        const uint32_t h = g_origLoadTex(self, name, menuPath);
        ++g_texMisses;
        if (h != 0u) {
            g_texCache.insert(self, keyView, h);
        }
        return h;
    }
    return g_origLoadTex(self, name, menuPath);
}

PR_HOOK_ALIGN void __fastcall hookReleaseTexture(void* self, void* /*edx*/, uint32_t handle) {
    g_texCache.eraseByHandle(self, handle);
    g_origReleaseTex(self, handle);
}

PR_HOOK_ALIGN bool __fastcall hookRef2Close(void* self, void* /*edx*/) {
    g_cachedQuadDrawer = nullptr;
    g_texCache.eraseByRef2(self);
    return g_origRef2Close(self);
}

// ---------------------------------------------------------------------------
// H2: Cache QuadDrawer* across Ref2System::preRender / postRender
// ---------------------------------------------------------------------------
void* resolveQuadDrawer() {
    if (g_cachedQuadDrawer) {
        ++g_hudQuadCacheHit;
        return g_cachedQuadDrawer;
    }
    void* cm = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_ClassManager);
    if (!cm) return nullptr;

    auto ctorCStr = *reinterpret_cast<FnVc71StrCtorCStr*>(g_exeBase + proffsets::exe::kIat_Vc71Str_CtorCStr);
    auto dtorStr = *reinterpret_cast<FnVc71StrDtor*>(g_exeBase + proffsets::exe::kIat_Vc71Str_Dtor);
    if (!ctorCStr || !dtorStr) return nullptr;

    alignas(4) uint8_t strBuf[0x1C] = {};
    ctorCStr(strBuf, reinterpret_cast<const char*>(g_exeBase + proffsets::exe::kStr_QuadDrawer));
    void** cmVt = *reinterpret_cast<void***>(cm);
    void* qd = reinterpret_cast<FnClassMgrGet>(cmVt[0x48 / 4])(cm, strBuf);
    dtorStr(strBuf);
    g_cachedQuadDrawer = qd;
    return qd;
}

PR_HOOK_ALIGN void __fastcall hookRef2PreRender(void* self, void* /*edx*/) {
    if (g_fnPreRenderHelper1) g_fnPreRenderHelper1(self);
    if (g_fnPreRenderHelper2) g_fnPreRenderHelper2(self);

    const auto* base = reinterpret_cast<const uint8_t*>(self);
    void* mgr = *reinterpret_cast<void* const*>(base + 0x680);
    if (mgr) {
        void** mgrVt = *reinterpret_cast<void***>(mgr);
        void* arg = *reinterpret_cast<void* const*>(base + 0x678);
        reinterpret_cast<FnVoidOneArg>(mgrVt[0x44 / 4])(mgr, arg);
    }

    void* qd = resolveQuadDrawer();
    if (qd) {
        void** qdVt = *reinterpret_cast<void***>(qd);
        reinterpret_cast<FnVoidNoArg>(qdVt[0x14 / 4])(qd);
        reinterpret_cast<FnVoidNoArg>(qdVt[0x18 / 4])(qd);
    }
}

PR_HOOK_ALIGN void __fastcall hookRef2PostRender(void* self, void* /*edx*/) {
    void* qd = resolveQuadDrawer();
    if (qd) {
        void** qdVt = *reinterpret_cast<void***>(qd);
        reinterpret_cast<FnVoidNoArg>(qdVt[0x10 / 4])(qd);
        reinterpret_cast<FnVoidNoArg>(qdVt[0x1C / 4])(qd);
    }

    const auto* base = reinterpret_cast<const uint8_t*>(self);
    void* mgr = *reinterpret_cast<void* const*>(base + 0x680);
    if (mgr) {
        void** mgrVt = *reinterpret_cast<void***>(mgr);
        void* arg = *reinterpret_cast<void* const*>(base + 0x67C);
        reinterpret_cast<FnVoidOneArg>(mgrVt[0x44 / 4])(mgr, arg);
    }
}

// ---------------------------------------------------------------------------
// H3: Eliminate 4x/f std::string + std::map::find in BF2HudManager::update
// ---------------------------------------------------------------------------
template <size_t FieldOffset>
PR_HOOK_ALIGN uint8_t __cdecl fastGetHudBool() {
    void* layer = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_HudInfoLayer);
    if (!layer || *reinterpret_cast<void**>(layer) != g_vtHudInfoLayer) {
        return 0u;
    }
    ++g_hudBoolSkip;
    return *(reinterpret_cast<const uint8_t*>(layer) + FieldOffset);
}

// ---------------------------------------------------------------------------
// H4: Iterative SplitNode/Bf2SplitNode walker + inline CullNode/ShowCond fast skip
// ---------------------------------------------------------------------------
PR_HOOK_ALIGN void __fastcall hookSplitNodeRender(void* self, void* /*edx*/,
                                    void* a0, void* a1, void* a2, void* a3, void* ctx) {
    void* stack[128];
    int top = 0;
    uint32_t rndCullSkip = 0;
    if (self) stack[top++] = self;

    while (top > 0) {
        void* node = stack[--top];
        void** vptr = *reinterpret_cast<void***>(node);

        if (vptr == g_vtBf2Split || vptr == g_vtSplit) {
            void* c1 = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(node) + 0x04);
            void* c2 = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(node) + 0x08);
            if (top + 2 > 128) {
                g_origSplitRender(node, a0, a1, a2, a3, ctx);
                continue;
            }
            // Push c1 first, then c2 so c2 pops and visits first (matches SplitNode::render 0x008358F0).
            if (c1) stack[top++] = c1;
            if (c2) stack[top++] = c2;
        } else if (vptr == g_vtBf2Cull || vptr == g_vtCull) {
            const auto* nb = reinterpret_cast<const uint8_t*>(node);
            void* ch = *reinterpret_cast<void* const*>(nb + 0x04);
            float alpha = *reinterpret_cast<const float*>(nb + 0x14);
            if (!ch || alpha <= 0.0f) {
                ++rndCullSkip;
                continue;
            }
            if (alpha >= 1.0f && top < 128) {
                stack[top++] = ch;
                continue;
            }
            reinterpret_cast<FnSplitRender>(vptr[0x54 / 4])(node, a0, a1, a2, a3, ctx);
        } else {
            reinterpret_cast<FnSplitRender>(vptr[0x54 / 4])(node, a0, a1, a2, a3, ctx);
        }
    }
    g_hudRndCullSkip += rndCullSkip;
}

PR_HOOK_ALIGN uint8_t __fastcall hookSplitNodeUpdate(void* self, void* /*edx*/,
                                       void* a0, void* a1, void* a2, float dt) {
    void* stack[128];
    int top = 0;
    uint32_t updCullSkip = 0;
    if (self) stack[top++] = self;

    while (top > 0) {
        void* node = stack[--top];
        void** vptr = *reinterpret_cast<void***>(node);

        if (vptr == g_vtBf2Split || vptr == g_vtSplit) {
            void* c1 = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(node) + 0x04);
            void* c2 = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(node) + 0x08);
            if (top + 2 > 128) {
                if (!g_origSplitUpdate(node, a0, a1, a2, dt)) {
                    g_hudUpdCullSkip += updCullSkip;
                    return 0u;
                }
                continue;
            }
            // Push c1 first, then c2 so c2 pops and visits first (matches SplitNode::update 0x00835940).
            if (c1) stack[top++] = c1;
            if (c2) stack[top++] = c2;
        } else if (vptr == g_vtBf2Cull || vptr == g_vtCull) {
            const auto* nb = reinterpret_cast<const uint8_t*>(node);
            void* ch = *reinterpret_cast<void* const*>(nb + 0x04);
            if (!ch) {
                ++updCullSkip;
                continue;
            }
            void* cond = *reinterpret_cast<void* const*>(nb + 0x08);
            float alpha = *reinterpret_cast<const float*>(nb + 0x14);
            if (cond && *reinterpret_cast<void**>(cond) == g_vtShowCond) {
                const uint8_t* bp = *reinterpret_cast<const uint8_t* const*>(
                    reinterpret_cast<const uint8_t*>(cond) + 0x08);
                bool condTrue = (bp && *bp == 1u);
                bool isBf2 = (vptr == g_vtBf2Cull);
                uint32_t prevVis = isBf2 ? *reinterpret_cast<const uint32_t*>(nb + 0x1C) : 0u;
                if (!condTrue && alpha == 0.0f && prevVis == 0u) {
                    ++updCullSkip;
                    continue;
                }
            }
            if (!reinterpret_cast<FnSplitUpdate>(vptr[0x58 / 4])(node, a0, a1, a2, dt)) {
                g_hudUpdCullSkip += updCullSkip;
                return 0u;
            }
        } else {
            if (!reinterpret_cast<FnSplitUpdate>(vptr[0x58 / 4])(node, a0, a1, a2, dt)) {
                g_hudUpdCullSkip += updCullSkip;
                return 0u;
            }
        }
    }
    g_hudUpdCullSkip += updCullSkip;
    return 1u;
}

} // namespace

bool installHudOptHooks(HMODULE exeMod, const Config& cfg, HudOptLogFn logFn) {
    if (!exeMod || (!cfg.optFastHudInit && !cfg.optFastHudRender)) return false;

    g_exeBase = reinterpret_cast<uintptr_t>(exeMod);

    int ok = 0;
    int texOk = 0;
    bool closeHooked = false;

    if (patchSlotExpected(reinterpret_cast<void**>(g_exeBase + proffsets::exe::kVtableSlot_Ref2_Close),
                          reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_Ref2_Close),
                          reinterpret_cast<void*>(&hookRef2Close),
                          reinterpret_cast<void**>(&g_origRef2Close))) {
        closeHooked = true;
        ++texOk;
    }

    if (cfg.optFastHudInit) {
        g_entryVptr = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kVtable_NameTreeObjEntry);
        g_fnOpNew = reinterpret_cast<FnOpNew>(g_exeBase + proffsets::exe::kFn_MemeOpNew);

        void** vtCont = reinterpret_cast<void**>(g_exeBase + proffsets::exe::kVtable_NameTreeContainer);
        void** vtRoot = reinterpret_cast<void**>(g_exeBase + proffsets::exe::kVtable_NameTreeRoot);

        void* expContDtor  = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_NameTreeContainer_Dtor);
        void* expRootDtor  = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_NameTreeRoot_Dtor);
        void* expInsert    = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_NameTree_Insert);
        void* expEraseObj  = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_NameTree_EraseObject);
        void* expEraseNode = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_NameTree_EraseNode);
        void* expContClose = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_NameTreeContainer_Close);
        void* expRootClose = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_NameTreeRoot_Close);
        void* expFindObj   = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_NameTree_FindObject);

        if (patchSlotExpected(&vtCont[0],  expContDtor,  reinterpret_cast<void*>(&hookContainerDtor),  reinterpret_cast<void**>(&g_origContainerDtor))) ++ok;
        if (patchSlotExpected(&vtCont[10], expInsert,    reinterpret_cast<void*>(&hookInsert),         reinterpret_cast<void**>(&g_origInsert))) ++ok;
        if (patchSlotExpected(&vtCont[12], expEraseObj,  reinterpret_cast<void*>(&hookEraseObject),    reinterpret_cast<void**>(&g_origEraseObj))) ++ok;
        if (patchSlotExpected(&vtCont[13], expEraseNode, reinterpret_cast<void*>(&hookEraseNode),      reinterpret_cast<void**>(&g_origEraseNode))) ++ok;
        if (patchSlotExpected(&vtCont[15], expContClose, reinterpret_cast<void*>(&hookContainerClose), reinterpret_cast<void**>(&g_origContainerClose))) ++ok;
        if (patchSlotExpected(&vtCont[16], expFindObj,   reinterpret_cast<void*>(&hookFindObject),     reinterpret_cast<void**>(&g_origFindObj))) ++ok;

        void* dummy = nullptr;
        if (patchSlotExpected(&vtRoot[0],  expRootDtor,  reinterpret_cast<void*>(&hookRootDtor),  reinterpret_cast<void**>(&g_origRootDtor))) ++ok;
        if (patchSlotExpected(&vtRoot[10], expInsert,    reinterpret_cast<void*>(&hookInsert),    &dummy)) ++ok;
        if (patchSlotExpected(&vtRoot[12], expEraseObj,  reinterpret_cast<void*>(&hookEraseObject), &dummy)) ++ok;
        if (patchSlotExpected(&vtRoot[13], expEraseNode, reinterpret_cast<void*>(&hookEraseNode), &dummy)) ++ok;
        if (patchSlotExpected(&vtRoot[15], expRootClose, reinterpret_cast<void*>(&hookRootClose), reinterpret_cast<void**>(&g_origRootClose))) ++ok;
        if (patchSlotExpected(&vtRoot[16], expFindObj,   reinterpret_cast<void*>(&hookFindObject), &dummy)) ++ok;

        if (patchSlotExpected(reinterpret_cast<void**>(g_exeBase + proffsets::exe::kVtableSlot_Ref2_LoadTex),
                              reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_Ref2_LoadTex),
                              reinterpret_cast<void*>(&hookLoadTexture),
                              reinterpret_cast<void**>(&g_origLoadTex))) ++texOk;
        if (patchSlotExpected(reinterpret_cast<void**>(g_exeBase + proffsets::exe::kVtableSlot_Ref2_ReleaseTex),
                              reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_Ref2_ReleaseTex),
                              reinterpret_cast<void*>(&hookReleaseTexture),
                              reinterpret_cast<void**>(&g_origReleaseTex))) ++texOk;

        g_l8Installed = (ok == 12);
        if (logFn) {
            logFn("L8 fast_hud_init installed: NameTree=%d/12 Ref2Tex=%d/3", ok, texOk);
        }
    }

    if (cfg.optFastHudRender) {
        auto* vtRef2 = reinterpret_cast<uint8_t*>(g_exeBase + proffsets::exe::kVtable_Ref2System);
        g_fnPreRenderHelper1 = reinterpret_cast<FnRef2Helper>(g_exeBase + proffsets::exe::kFn_Ref2_PreRenderHelper1);
        g_fnPreRenderHelper2 = reinterpret_cast<FnRef2Helper>(g_exeBase + proffsets::exe::kFn_Ref2_PreRenderHelper2);

        // H2: Ref2System::preRender / postRender QuadDrawer* cache
        int h2Ok = 0;
        if (closeHooked) {
            if (patchSlotExpected(reinterpret_cast<void**>(vtRef2 + 0xB0),
                                  reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_Ref2_PreRender),
                                  reinterpret_cast<void*>(&hookRef2PreRender),
                                  reinterpret_cast<void**>(&g_origRef2PreRender))) ++h2Ok;
            if (patchSlotExpected(reinterpret_cast<void**>(vtRef2 + 0xB4),
                                  reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_Ref2_PostRender),
                                  reinterpret_cast<void*>(&hookRef2PostRender),
                                  reinterpret_cast<void**>(&g_origRef2PostRender))) ++h2Ok;
        }

        // H3: 4x/f HudVariables::getBool direct field reads
        g_vtHudInfoLayer = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kVtable_HudInfoLayer);
        static const uint8_t kH3Site1[33] = {
            0x8b, 0x86, 0x04, 0x01, 0x00, 0x00, 0x8b, 0x18, 0x83, 0xec, 0x1c, 0x8b, 0xcc,
            0x68, 0xf8, 0xf3, 0x89, 0x00, 0xff, 0x15, 0x6c, 0xf4, 0x87, 0x00, 0x8b, 0x8e,
            0x04, 0x01, 0x00, 0x00, 0xff, 0x53, 0x10
        };
        static const uint8_t kH3Site2[33] = {
            0x8b, 0x96, 0x04, 0x01, 0x00, 0x00, 0x8b, 0x1a, 0x83, 0xec, 0x1c, 0x8b, 0xcc,
            0x68, 0xd0, 0xf3, 0x89, 0x00, 0xff, 0x15, 0x6c, 0xf4, 0x87, 0x00, 0x8b, 0x8e,
            0x04, 0x01, 0x00, 0x00, 0xff, 0x53, 0x10
        };
        static const uint8_t kH3Site3[33] = {
            0x8b, 0x8e, 0x04, 0x01, 0x00, 0x00, 0x8b, 0x19, 0x83, 0xec, 0x1c, 0x8b, 0xcc,
            0x68, 0xac, 0xf3, 0x89, 0x00, 0xff, 0x15, 0x6c, 0xf4, 0x87, 0x00, 0x8b, 0x8e,
            0x04, 0x01, 0x00, 0x00, 0xff, 0x53, 0x10
        };
        static const uint8_t kH3Site4[33] = {
            0x8b, 0x8e, 0x04, 0x01, 0x00, 0x00, 0x8b, 0x39, 0x83, 0xec, 0x1c, 0x8b, 0xcc,
            0x68, 0xac, 0xf3, 0x89, 0x00, 0xff, 0x15, 0x6c, 0xf4, 0x87, 0x00, 0x8b, 0x8e,
            0x04, 0x01, 0x00, 0x00, 0xff, 0x57, 0x10
        };

        int h3Ok = 0;
        if (patchBytesToCall(reinterpret_cast<uint8_t*>(g_exeBase + proffsets::exe::kPatch_HudMgr_BoolSite1),
                             kH3Site1, sizeof(kH3Site1),
                             reinterpret_cast<const void*>(&fastGetHudBool<0x1B7>),
                             logFn, "HudMgr::boolSite1")) ++h3Ok;
        if (patchBytesToCall(reinterpret_cast<uint8_t*>(g_exeBase + proffsets::exe::kPatch_HudMgr_BoolSite2),
                             kH3Site2, sizeof(kH3Site2),
                             reinterpret_cast<const void*>(&fastGetHudBool<0x1B8>),
                             logFn, "HudMgr::boolSite2")) ++h3Ok;
        if (patchBytesToCall(reinterpret_cast<uint8_t*>(g_exeBase + proffsets::exe::kPatch_HudMgr_BoolSite3),
                             kH3Site3, sizeof(kH3Site3),
                             reinterpret_cast<const void*>(&fastGetHudBool<0x1C4>),
                             logFn, "HudMgr::boolSite3")) ++h3Ok;
        if (patchBytesToCall(reinterpret_cast<uint8_t*>(g_exeBase + proffsets::exe::kPatch_HudMgr_BoolSite4),
                             kH3Site4, sizeof(kH3Site4),
                             reinterpret_cast<const void*>(&fastGetHudBool<0x1C4>),
                             logFn, "HudMgr::boolSite4")) ++h3Ok;

        // H4: Iterative Bf2SplitNode/SplitNode walker + inline CullNode/ShowCond fast skip
        g_vtBf2Split = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kVtable_Bf2SplitNode);
        g_vtSplit = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kVtable_SplitNode);
        g_vtBf2Cull = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kVtable_Bf2CullNode);
        g_vtCull = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kVtable_CullNode);
        g_vtShowCond = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kVtable_ShowCond);

        auto* vtBf2SplitB = reinterpret_cast<uint8_t*>(g_vtBf2Split);
        auto* vtSplitB = reinterpret_cast<uint8_t*>(g_vtSplit);
        void* dummy = nullptr;

        int h4Ok = 0;
        void* expSplitRender = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_SplitNode_Render);
        void* expSplitUpdate = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_SplitNode_Update);
        if (patchSlotExpected(reinterpret_cast<void**>(vtBf2SplitB + 0x54), expSplitRender,
                              reinterpret_cast<void*>(&hookSplitNodeRender),
                              reinterpret_cast<void**>(&g_origSplitRender))) ++h4Ok;
        if (patchSlotExpected(reinterpret_cast<void**>(vtBf2SplitB + 0x58), expSplitUpdate,
                              reinterpret_cast<void*>(&hookSplitNodeUpdate),
                              reinterpret_cast<void**>(&g_origSplitUpdate))) ++h4Ok;
        if (patchSlotExpected(reinterpret_cast<void**>(vtSplitB + 0x54), expSplitRender,
                              reinterpret_cast<void*>(&hookSplitNodeRender), &dummy)) ++h4Ok;
        if (patchSlotExpected(reinterpret_cast<void**>(vtSplitB + 0x58), expSplitUpdate,
                              reinterpret_cast<void*>(&hookSplitNodeUpdate), &dummy)) ++h4Ok;

        g_hInstalled = (h2Ok > 0 || h3Ok > 0 || h4Ok > 0);
        if (logFn) {
            logFn("hud_render installed: H2=%d/2(close=%d) H3=%d/4 H4=%d/4",
                  h2Ok, closeHooked ? 1 : 0, h3Ok, h4Ok);
        }
    }

    g_installed = g_l8Installed || g_hInstalled;
    return g_installed;
}

void logHudOptStats(HudOptLogFn logFn) {
    if (!logFn || !g_installed) return;
    if (g_l8Installed) {
        logFn("L8 fast_hud_init stats: inserts=%llu find(hits=%llu misses=%llu) ref2Tex(hits=%llu misses=%llu)",
              static_cast<unsigned long long>(g_inserts),
              static_cast<unsigned long long>(g_findHits),
              static_cast<unsigned long long>(g_findMisses),
              static_cast<unsigned long long>(g_texHits),
              static_cast<unsigned long long>(g_texMisses));
    }
    if (g_hInstalled) {
        logFn("hud_render: quadHit=%llu boolSkip=%llu updCullSkip=%llu rndCullSkip=%llu",
              static_cast<unsigned long long>(g_hudQuadCacheHit),
              static_cast<unsigned long long>(g_hudBoolSkip),
              static_cast<unsigned long long>(g_hudUpdCullSkip),
              static_cast<unsigned long long>(g_hudRndCullSkip));
    }
}

} // namespace propti
