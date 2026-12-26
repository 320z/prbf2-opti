#include "sim_opt.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>
#include <iterator>
#include <vector>

#include "frame_opt.h"
#include "lifecycle.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "timing.h"

namespace propti {

namespace {

struct RbNode {
    RbNode* left;
    RbNode* parent;
    RbNode* right;
    uint32_t key;
    void* value;
    uint8_t color;
    uint8_t isnil;
};

struct ListNode {
    ListNode* next;
    ListNode* prev;
    void* value;
};

inline void* getRootParentInline(void* obj) {
    void* cur = obj;
    for (;;) {
        void* p = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(cur) + 0x28);
        if (!p) return cur;
        cur = p;
    }
}

inline void copyMat4Sse(Mat4* dst, const Mat4* src) {
    const float* s = src->m;
    float* d = dst->m;
    __m128 r0 = _mm_loadu_ps(s + 0);
    __m128 r1 = _mm_loadu_ps(s + 4);
    __m128 r2 = _mm_loadu_ps(s + 8);
    __m128 r3 = _mm_loadu_ps(s + 12);
    _mm_storeu_ps(d + 0, r0);
    _mm_storeu_ps(d + 4, r1);
    _mm_storeu_ps(d + 8, r2);
    _mm_storeu_ps(d + 12, r3);
}

// ---------------------------------------------------------------------------
// Globals shared by Wave 5 sim optimizations
// ---------------------------------------------------------------------------
uint8_t* g_exeBase = nullptr;
uint8_t* g_rendBase = nullptr;
bool g_logEnabled = false;

// ===========================================================================
// 1. ObjectManager::updateObjects flat dense array + dormant EffectBundle skip
// ===========================================================================

using FnObjMgrUpdateObjects = void (__attribute__((thiscall)) *)(void*, float, uint32_t, uint32_t);
using FnObjMgrObjArg        = void (__attribute__((thiscall)) *)(void*, void*);
using FnObjMgrVoid          = void (__attribute__((thiscall)) *)(void*);
using FnObjMgrCheckMsgs     = void (__attribute__((thiscall)) *)(void*, float);
using FnGetTickCount        = uint32_t (__cdecl *)();
using FnVecResize           = void (__attribute__((thiscall)) *)(void*, uint32_t, uint32_t);

FnObjMgrUpdateObjects g_origUpdateObjects = nullptr;
FnObjMgrObjArg        g_origAddToUpdate = nullptr;
FnObjMgrObjArg        g_origRemFromUpdate = nullptr;
FnObjMgrObjArg        g_origUnregister = nullptr;
FnObjMgrVoid          g_origDeleteAllReg = nullptr;
FnObjMgrCheckMsgs     g_fnCheckMessages = nullptr;
FnGetTickCount        g_fnGetTickCount = nullptr;
FnVecResize           g_fnPtrVecResize = nullptr;

void* g_effectBundleVtbl = nullptr;
void* g_fnObjGetAbsPos = nullptr;
void** g_exeTerrainPtr = nullptr;
void** g_gameLogicPtr = nullptr;
float** g_cullUpdateFactorPtr = nullptr;
uint32_t* g_cidSoldierPtr = nullptr;
uint32_t g_cidEngine = 0;
uint32_t g_cidFireArm = 0;
uint32_t g_cidEffectBundle = 0;
uint32_t g_cidAirDraftEff = 0;
uint32_t g_cidWheelEff = 0;

struct HotUpdateEntry {
    void* obj;              // +0x00 (nullptr indicates tombstone)
    uint32_t id;            // +0x04
    uint32_t metaIdx;       // +0x08 (index into g_ebMeta, or 0xFFFFFFFFu for non-EBs)
    uint8_t isEb;           // +0x0C
    uint8_t freqType;       // +0x0D (cached getUpdateFrequencyType(); 0xFF = dynamic/vcall fallback)
    uint8_t isExemptFar;    // +0x0E
    uint8_t ebCanBeDormant; // +0x0F (mirrored from EbMeta for prefetch without cold load)
};
static_assert(sizeof(HotUpdateEntry) == 16, "HotUpdateEntry must be 16 bytes");

struct EbMeta {
    void* ebExpectedParent; // for EffectBundle reparent guard
    float ebWaterMin;       // tmpl +0x388 (valid when ebWaterMode == 2)
    float ebWaterMax;       // tmpl +0x38C
    float ebLastX;          // cached dry-land position
    float ebLastY;
    float ebLastZ;
    uint8_t ebCanBeDormant; // 0=never, 1=water disabled (waterMin<0), 2=water enabled + !tmpl[0x3F0]
    uint8_t ebParentIsSoldier;
    uint8_t ebWaterDryCached;
    uint8_t pad;
};

struct PendingMidAdd {
    uint32_t id;
    uint32_t seq;
    void* obj;
};

void* g_trackedObjMgr = nullptr;
std::vector<HotUpdateEntry> g_flatUpdate;
std::vector<HotUpdateEntry> g_mergeUpdateBuf;
std::vector<EbMeta> g_ebMeta;
std::vector<EbMeta> g_compactMetaBuf;
std::vector<uint32_t> g_nonEbIndices;
std::vector<PendingMidAdd> g_pendingMidAdds;
uint32_t g_pendingMidAddSeq = 0;
bool g_flatDirty = true;
bool g_nonEbDirty = false;
uint32_t g_flatLiveCount = 0;
uint32_t g_flatTombstones = 0;

// Telemetry
uint64_t g_statUpdTicks = 0;
uint64_t g_statUpdRebuilds = 0;
uint64_t g_statUpdIncAdd = 0;
uint64_t g_statUpdIncRem = 0;
uint64_t g_statUpdEbDormantSkip = 0;
uint64_t g_statUpdEbActiveCall = 0;
uint64_t g_statUpdEbActWater = 0;
uint64_t g_statUpdEbActKeep = 0;
uint64_t g_statUpdEbActTtl = 0;
uint64_t g_statUpdEbActInst = 0;
uint64_t g_statUpdEbActPlay = 0;
uint64_t g_statUpdOtherCall = 0;
uint64_t g_statUpdDistSkip = 0;
uint64_t g_statUpdFlag1Skip = 0;
int64_t  g_ticksUpdTotal = 0;

HotUpdateEntry buildFlatEntry(uint32_t id, void* obj, uint32_t reuseMetaIdx = 0xFFFFFFFFu) {
    HotUpdateEntry e{};
    e.obj = obj;
    e.id = id;
    e.metaIdx = 0xFFFFFFFFu;
    e.isEb = 0u;
    e.freqType = 0u;
    e.isExemptFar = 0u;
    e.ebCanBeDormant = 0u;

    void** oVt = vtblOf(obj);
    void* tmpl = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(obj) + 0x14);
    uint32_t cid = 0;
    if (tmpl) {
        using FnGetU32 = uint32_t (__attribute__((thiscall)) *)(void*);
        cid = reinterpret_cast<FnGetU32>(vtblOf(tmpl)[0x10 / 4])(tmpl);
    }

    e.isExemptFar = (cid == g_cidEngine || cid == g_cidFireArm || cid == g_cidEffectBundle ||
                     cid == g_cidAirDraftEff || cid == g_cidWheelEff) ? 1u : 0u;

    if (oVt == g_effectBundleVtbl && tmpl) {
        e.isEb = 1u;
        e.freqType = 0u;
        EbMeta meta{};
        // Water-depth trigger: tmpl->m_field2D8 (+0x388) < 0.0f disables water check;
        // when >= 0.0f and tmpl[0x3F0] == 0, dormant dry-land bundles can be skipped safely
        // by verifying waterDepth = g_terrain->getWaterLevel(pos) - pos.y outside [waterMin, waterMax]
        // (verified PRBF2.exe 0x006434DE..0x00643625).
        const auto* tmplBytes = static_cast<const uint8_t*>(tmpl);
        const float waterMin = *reinterpret_cast<const float*>(tmplBytes + 0x388);
        const float waterMax = *reinterpret_cast<const float*>(tmplBytes + 0x38C);
        const uint8_t hasTail3F0 = tmplBytes[0x3F0];
        if (waterMin < 0.0f || hasTail3F0 == 0) {
            meta.ebCanBeDormant = (waterMin < 0.0f) ? 1u : 2u;
            meta.ebWaterMin = waterMin;
            meta.ebWaterMax = waterMax;
            void* parent = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(obj) + 0x28);
            meta.ebExpectedParent = parent;
            if (meta.ebCanBeDormant == 2u && parent && g_cidSoldierPtr) {
                void* pTmpl = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(parent) + 0x14);
                if (pTmpl) {
                    using FnGetU32 = uint32_t (__attribute__((thiscall)) *)(void*);
                    if (reinterpret_cast<FnGetU32>(vtblOf(pTmpl)[0x10 / 4])(pTmpl) == *g_cidSoldierPtr) {
                        meta.ebParentIsSoldier = 1u;
                    }
                }
            }
        }
        e.ebCanBeDormant = meta.ebCanBeDormant;
        if (reuseMetaIdx != 0xFFFFFFFFu && reuseMetaIdx < g_ebMeta.size()) {
            g_ebMeta[reuseMetaIdx] = meta;
            e.metaIdx = reuseMetaIdx;
        } else {
            e.metaIdx = static_cast<uint32_t>(g_ebMeta.size());
            g_ebMeta.push_back(meta);
        }
    } else {
        using FnGetU32 = uint32_t (__attribute__((thiscall)) *)(void*);
        const uint32_t ft = reinterpret_cast<FnGetU32>(oVt[0xBC / 4])(obj);
        e.freqType = (ft < 255u) ? static_cast<uint8_t>(ft) : 0xFFu;
    }
    return e;
}

inline void rebuildNonEbIndices() {
    g_nonEbIndices.clear();
    const size_t n = g_flatUpdate.size();
    for (size_t i = 0; i < n; ++i) {
        if (g_flatUpdate[i].obj != nullptr && !g_flatUpdate[i].isEb) {
            g_nonEbIndices.push_back(static_cast<uint32_t>(i));
        }
    }
}

void rebuildFlatUpdate(void* objMgr) {
    g_trackedObjMgr = objMgr;
    g_flatUpdate.clear();
    g_ebMeta.clear();
    g_nonEbIndices.clear();
    const uint8_t* om = static_cast<const uint8_t*>(objMgr);
    RbNode* head = *reinterpret_cast<RbNode* const*>(om + 0x4C);
    const uint32_t mapSize = *reinterpret_cast<const uint32_t*>(om + 0x50);
    if (g_flatUpdate.capacity() < mapSize + 128u) {
        g_flatUpdate.reserve(mapSize + 256u);
    }
    if (g_ebMeta.capacity() < mapSize + 64u) {
        g_ebMeta.reserve(mapSize + 128u);
    }
    if (g_nonEbIndices.capacity() < (mapSize / 4u) + 64u) {
        g_nonEbIndices.reserve((mapSize / 4u) + 128u);
    }

    const uint32_t maxIter = std::min<uint32_t>(
        std::max<uint32_t>(mapSize * 2u + 64u, 4096u), 1048576u);
    uint32_t guard = 0u;
    RbNode* it = head ? head->left : nullptr;
    while (it && it != head && guard < maxIter) {
        ++guard;
        if (it->value) {
            const uint32_t idx = static_cast<uint32_t>(g_flatUpdate.size());
            HotUpdateEntry e = buildFlatEntry(it->key, it->value);
            if (!e.isEb) {
                g_nonEbIndices.push_back(idx);
            }
            g_flatUpdate.push_back(e);
        }
        if (!it->isnil) {
            if (it->right && !it->right->isnil) {
                it = it->right;
                while (it->left && !it->left->isnil && guard < maxIter) {
                    ++guard;
                    it = it->left;
                }
            } else {
                RbNode* par = it->parent;
                while (par && !par->isnil && it == par->right && guard < maxIter) {
                    ++guard;
                    it = par;
                    par = it->parent;
                }
                it = par;
            }
        } else {
            break;
        }
    }
    g_flatLiveCount = static_cast<uint32_t>(g_flatUpdate.size());
    g_flatTombstones = 0;
    g_pendingMidAdds.clear();
    g_pendingMidAddSeq = 0;
    g_flatDirty = false;
    g_nonEbDirty = false;
    ++g_statUpdRebuilds;
}

void compactFlatUpdate() {
    g_compactMetaBuf.clear();
    if (g_compactMetaBuf.capacity() < g_ebMeta.size()) {
        g_compactMetaBuf.reserve(g_ebMeta.size());
    }
    g_nonEbIndices.clear();
    size_t dst = 0;
    const size_t n = g_flatUpdate.size();
    for (size_t i = 0; i < n; ++i) {
        HotUpdateEntry& src = g_flatUpdate[i];
        if (src.obj != nullptr) {
            if (src.metaIdx != 0xFFFFFFFFu && src.metaIdx < g_ebMeta.size()) {
                const uint32_t newIdx = static_cast<uint32_t>(g_compactMetaBuf.size());
                g_compactMetaBuf.push_back(g_ebMeta[src.metaIdx]);
                src.metaIdx = newIdx;
            }
            if (!src.isEb) {
                g_nonEbIndices.push_back(static_cast<uint32_t>(dst));
            }
            if (dst != i) g_flatUpdate[dst] = src;
            ++dst;
        }
    }
    g_flatUpdate.resize(dst);
    g_ebMeta.swap(g_compactMetaBuf);
    g_flatLiveCount = static_cast<uint32_t>(dst);
    g_flatTombstones = 0;
    g_nonEbDirty = false;
}

inline void tombstoneById(uint32_t id) {
    auto it = std::lower_bound(g_flatUpdate.begin(), g_flatUpdate.end(), id,
                               [](const HotUpdateEntry& e, uint32_t key) { return e.id < key; });
    if (it != g_flatUpdate.end() && it->id == id && it->obj != nullptr) {
        it->obj = nullptr;
        if (g_flatLiveCount > 0) --g_flatLiveCount;
        ++g_flatTombstones;
        ++g_statUpdIncRem;
    }
}

inline bool isEffectBundleDormant(void* obj, EbMeta& e, uint32_t objFlags) {
    if (!e.ebCanBeDormant) {
        if (g_logEnabled) ++g_statUpdEbActWater;
        return false;
    }
    const auto* eb = static_cast<const uint8_t*>(obj);
    // Refresh cached parent / PCO metadata if EffectBundle was reparented (pooled objects reuse slots)
    void* curParent = *reinterpret_cast<void* const*>(eb + 0x28);
    if (curParent != e.ebExpectedParent) {
        e.ebExpectedParent = curParent;
        e.ebWaterDryCached = 0u;
        e.ebParentIsSoldier = 0u;
        if (e.ebCanBeDormant == 2u && curParent && g_cidSoldierPtr) {
            void* pTmpl = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(curParent) + 0x14);
            if (pTmpl) {
                using FnGetU32 = uint32_t (__attribute__((thiscall)) *)(void*);
                if (reinterpret_cast<FnGetU32>(vtblOf(pTmpl)[0x10 / 4])(pTmpl) == *g_cidSoldierPtr) {
                    e.ebParentIsSoldier = 1u;
                }
            }
        }
        return false; // run one retail tick on reparent transition, then resume fast-skipping
    }
    if (eb[0x15C] != 0) return false; // m_startOnNextUpdate
    if (eb[0x15D] == 0) { if (g_logEnabled) ++g_statUpdEbActKeep; return false; } // !m_keepUpdating
    if (*reinterpret_cast<const int32_t*>(eb + 0x160) != 0) { if (g_logEnabled) ++g_statUpdEbActPlay; return false; } // m_numEmittersPlaying
    if (*reinterpret_cast<const uint32_t*>(eb + 0x164) != 0xBF800000u) { if (g_logEnabled) ++g_statUpdEbActTtl; return false; } // m_timeToLive != -1.0f
    // m_instances VC7.1 vector (+0x170): _First at +0x174, _Last at +0x178
    if (*reinterpret_cast<void* const*>(eb + 0x174) != *reinterpret_cast<void* const*>(eb + 0x178)) { if (g_logEnabled) ++g_statUpdEbActInst; return false; }
    // m_startSound (+0x168): stopEffects() stops sound & clears m_effectsPlaying; only active when m_effectsPlaying != 0
    if (*reinterpret_cast<void* const*>(eb + 0x168) != nullptr && eb[0x15E] != 0) { if (g_logEnabled) ++g_statUpdEbActPlay; return false; }
    // Water-trigger enabled bundles (ebCanBeDormant == 2): dormant if !m_effectsPlaying AND outside water depth range
    if (e.ebCanBeDormant == 2u) {
        if (eb[0x15E] != 0) { if (g_logEnabled) ++g_statUpdEbActWater; return false; } // currently playing water effects
        if (e.ebParentIsSoldier && e.ebExpectedParent != nullptr &&
            *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(e.ebExpectedParent) + 0x28) != nullptr) {
            // Retail 0x643515..0x64351C: soldier inside vehicle skips water trigger -> no-op when !m_effectsPlaying
            return true;
        }
        const float* pos = nullptr;
        if ((objFlags & 0x00080000u) == 0 && g_fnObjGetAbsPos && vtblOf(obj)[0x68 / 4] == g_fnObjGetAbsPos) {
            pos = reinterpret_cast<const float*>(eb + 0xB8);
        } else {
            using FnGetPos = const float* (__attribute__((thiscall)) *)(void*);
            pos = reinterpret_cast<FnGetPos>(vtblOf(obj)[0x68 / 4])(obj);
        }
        const float px = pos[0], py = pos[1], pz = pos[2];
        if (e.ebWaterDryCached && px == e.ebLastX && py == e.ebLastY && pz == e.ebLastZ) {
            return true;
        }
        void* terrain = g_exeTerrainPtr ? *g_exeTerrainPtr : nullptr;
        if (!terrain) { if (g_logEnabled) ++g_statUpdEbActWater; return false; }
        using FnGetWaterLevel = float (__attribute__((thiscall)) *)(void*, const float*);
        const float waterLevel = reinterpret_cast<FnGetWaterLevel>(vtblOf(terrain)[0x94 / 4])(terrain, pos);
        const float depth = waterLevel - py;
        if (depth > 0.0f && depth >= e.ebWaterMin && depth <= e.ebWaterMax) {
            e.ebWaterDryCached = 0u;
            if (g_logEnabled) ++g_statUpdEbActWater;
            return false;
        }
        e.ebLastX = px;
        e.ebLastY = py;
        e.ebLastZ = pz;
        e.ebWaterDryCached = 1u;
        return true;
    }
    return true;
}

inline void insertSortedFlatEntry(uint32_t id, void* obj) {
    if (g_flatUpdate.empty() || id > g_flatUpdate.back().id) {
        const uint32_t idx = static_cast<uint32_t>(g_flatUpdate.size());
        HotUpdateEntry ne = buildFlatEntry(id, obj);
        if (!g_nonEbDirty && !ne.isEb) g_nonEbIndices.push_back(idx);
        g_flatUpdate.push_back(ne);
        ++g_flatLiveCount;
        ++g_statUpdIncAdd;
        return;
    }
    auto it = std::lower_bound(g_flatUpdate.begin(), g_flatUpdate.end(), id,
                               [](const HotUpdateEntry& e, uint32_t key) { return e.id < key; });
    if (it != g_flatUpdate.end() && it->id == id) {
        const uint32_t reuseMetaIdx = it->metaIdx;
        const bool wasLive = (it->obj != nullptr);
        const bool wasNonEb = (wasLive && !it->isEb);
        if (!wasLive) {
            ++g_flatLiveCount;
            if (g_flatTombstones > 0) --g_flatTombstones;
        }
        HotUpdateEntry ne = buildFlatEntry(id, obj, reuseMetaIdx);
        *it = ne;
        if (wasNonEb != (ne.isEb == 0u)) {
            g_nonEbDirty = true;
        }
        ++g_statUpdIncAdd;
    } else {
        g_flatUpdate.insert(it, buildFlatEntry(id, obj));
        ++g_flatLiveCount;
        g_nonEbDirty = true;
        ++g_statUpdIncAdd;
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookAddObjectToUpdate(void* objMgr, void* obj) {
    const uint32_t before = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(objMgr) + 0x50);
    g_origAddToUpdate(objMgr, obj);
    if (!obj || objMgr != g_trackedObjMgr || g_flatDirty) return;
    const uint32_t after = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(objMgr) + 0x50);
    if (after != before + 1u) {
        if (after != before) g_flatDirty = true;
        return;
    }

    const uint32_t id = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x10);
    const bool inLoop = (static_cast<const uint8_t*>(objMgr)[0x30] != 0);

    if (g_flatUpdate.empty() || id > g_flatUpdate.back().id) {
        const uint32_t idx = static_cast<uint32_t>(g_flatUpdate.size());
        HotUpdateEntry ne = buildFlatEntry(id, obj);
        if (!g_nonEbDirty && !ne.isEb) g_nonEbIndices.push_back(idx);
        g_flatUpdate.push_back(ne);
        ++g_flatLiveCount;
        ++g_statUpdIncAdd;
        return;
    }

    if (inLoop) {
        // Defer mid-update smaller-ID insert until end of tick (avoids full 2,300-node RB-tree rebuild!)
        g_pendingMidAdds.push_back(PendingMidAdd{id, g_pendingMidAddSeq++, obj});
        return;
    }

    insertSortedFlatEntry(id, obj);
}

inline void erasePendingMidAdd(uint32_t id) {
    if (g_pendingMidAdds.empty()) return;
    g_pendingMidAdds.erase(
        std::remove_if(g_pendingMidAdds.begin(), g_pendingMidAdds.end(),
                       [id](const PendingMidAdd& pa) { return pa.id == id; }),
        g_pendingMidAdds.end());
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookRemoveObjectFromUpdate(void* objMgr, void* obj) {
    const bool inLoop = (static_cast<const uint8_t*>(objMgr)[0x30] != 0);
    g_origRemFromUpdate(objMgr, obj);
    if (!obj || objMgr != g_trackedObjMgr || g_flatDirty) return;
    const uint32_t id = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x10);
    erasePendingMidAdd(id);
    if (inLoop) return;
    tombstoneById(id);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookUnregisterObject(void* objMgr, void* obj) {
    if (obj && objMgr == g_trackedObjMgr && !g_flatDirty) {
        const uint32_t id = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x10);
        erasePendingMidAdd(id);
        tombstoneById(id);
    }
    g_origUnregister(objMgr, obj);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookDeleteAllRegisteredObjects(void* objMgr) {
    g_flatUpdate.clear();
    g_ebMeta.clear();
    g_nonEbIndices.clear();
    g_pendingMidAdds.clear();
    g_pendingMidAddSeq = 0;
    g_flatLiveCount = 0;
    g_flatTombstones = 0;
    g_flatDirty = true;
    g_nonEbDirty = false;
    propti::notifyLevelReset();
    g_origDeleteAllReg(objMgr);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookUpdateObjects(void* objMgr, float dt, uint32_t type, uint32_t flags) {
    // Server path: always delegate verbatim to retail
    void* gameLogic = g_gameLogicPtr ? *g_gameLogicPtr : nullptr;
    if (gameLogic) {
        using FnIsServer = uint8_t (__attribute__((thiscall)) *)(void*);
        if (reinterpret_cast<FnIsServer>(vtblOf(gameLogic)[0x13C / 4])(gameLogic) != 0) {
            g_origUpdateObjects(objMgr, dt, type, flags);
            return;
        }
    }

    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    uint8_t* om = static_cast<uint8_t*>(objMgr);
    const uint32_t mapSize = *reinterpret_cast<const uint32_t*>(om + 0x50);

    if (objMgr != g_trackedObjMgr || g_flatDirty || mapSize != g_flatLiveCount) {
        rebuildFlatUpdate(objMgr);
    } else if (g_flatTombstones >= 128u) {
        compactFlatUpdate();
    }

    om[0x30] = 1; // m_isUpdatingObjects = true

    const uint32_t tick = g_fnGetTickCount();
    Mat4 camera = {{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1}};
    float viewDist = 0.0f;
    void** omVt = vtblOf(objMgr);
    using FnGetCam = void (__attribute__((thiscall)) *)(void*, Mat4*, void*, float*);
    reinterpret_cast<FnGetCam>(omVt[0x10C / 4])(objMgr, &camera, nullptr, &viewDist);

    const float factor = (g_cullUpdateFactorPtr && *g_cullUpdateFactorPtr) ? **g_cullUpdateFactorPtr : 0.5f;
    float radius = factor * viewDist;
    if (radius < 200.0f) radius = 200.0f;
    if (radius > 2000.0f) radius = 2000.0f;
    const float radiusSq = radius * radius;
    const float camX = camera.m[12];
    const float camY = camera.m[13];
    const float camZ = camera.m[14];

    uint32_t& clientUpdateTick = *reinterpret_cast<uint32_t*>(om + 0x13C);
    const bool is2HzSweep = (tick >= clientUpdateTick);

    using FnGetU32    = uint32_t (__attribute__((thiscall)) *)(void*);
    using FnGetPos    = const float* (__attribute__((thiscall)) *)(void*);
    using FnHandleUpd = void (__attribute__((thiscall)) *)(void*, float, uint32_t);

    uint64_t localEbSkip = 0;
    uint64_t localEbCall = 0;
    uint64_t localOtherCall = 0;
    uint64_t localDistSkip = 0;
    uint64_t localFlag1Skip = 0;

    auto processNonEb = [&](const HotUpdateEntry& e, void* obj, uint32_t objFlags) {
        const uint8_t freqType = e.freqType;
        const uint8_t isExemptFar = e.isExemptFar;
        void** oVt = vtblOf(obj);
        if (freqType != 0xFFu) {
            if (static_cast<uint32_t>(freqType) != type) return;
        } else if (reinterpret_cast<FnGetU32>(oVt[0xBC / 4])(obj) != type) {
            return;
        }

        bool shouldCall = (isExemptFar != 0u) || is2HzSweep;
        if (!shouldCall) {
            const float* p = nullptr;
            if ((objFlags & 0x00080000u) == 0u && g_fnObjGetAbsPos && oVt[0x68 / 4] == g_fnObjGetAbsPos) {
                p = reinterpret_cast<const float*>(static_cast<const uint8_t*>(obj) + 0xB8);
            } else {
                p = reinterpret_cast<FnGetPos>(oVt[0x68 / 4])(obj);
            }
            const float dx = camX - p[0];
            const float dy = camY - p[1];
            const float dz = camZ - p[2];
            shouldCall = (radiusSq > dx * dx + dy * dy + dz * dz);
        }

        if (shouldCall) {
            reinterpret_cast<FnHandleUpd>(oVt[0xAC / 4])(obj, dt, flags);
            ++localOtherCall;
        } else {
            ++localDistSkip;
        }
    };

    // Index loop tolerates O(1) push_back reallocation if handleUpdate spawns a new object.
    // For type != 0, iterate only g_nonEbIndices (~17% non-EB objects) since EffectBundles always have freqType == 0.
    if (type == 0u) {
        for (size_t i = 0; i < g_flatUpdate.size(); ++i) {
            if (i + 4 < g_flatUpdate.size()) {
                const HotUpdateEntry& pe = g_flatUpdate[i + 4];
                if (pe.obj) {
                    __builtin_prefetch(pe.obj, 0, 1);
                    if (pe.ebCanBeDormant) {
                        __builtin_prefetch(static_cast<const uint8_t*>(pe.obj) + 0x15C, 0, 1);
                    }
                }
            }

            const HotUpdateEntry& e = g_flatUpdate[i];
            void* obj = e.obj;
            if (!obj) continue;

            const uint32_t objFlags = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x04);
            if (objFlags & 1u) {
                ++localFlag1Skip;
                continue;
            }

            // Fast zero-vcall dormant EffectBundle skip (EffectBundle::getUpdateFrequencyType() is always 0)
            if (e.isEb) {
                const uint32_t metaIdx = e.metaIdx;
                if (metaIdx < g_ebMeta.size() && isEffectBundleDormant(obj, g_ebMeta[metaIdx], objFlags)) {
                    ++localEbSkip;
                    continue;
                }
                // EffectBundle is exempt from client distance culling -> dispatch directly
                reinterpret_cast<FnHandleUpd>(vtblOf(obj)[0xAC / 4])(obj, dt, flags);
                ++localEbCall;
                continue;
            }

            processNonEb(e, obj, objFlags);
        }
    } else {
        if (g_nonEbDirty) {
            rebuildNonEbIndices();
            g_nonEbDirty = false;
        }
        for (size_t k = 0; k < g_nonEbIndices.size(); ++k) {
            if (k + 4 < g_nonEbIndices.size()) {
                const uint32_t pIdx = g_nonEbIndices[k + 4];
                if (pIdx < g_flatUpdate.size()) {
                    void* prefObj = g_flatUpdate[pIdx].obj;
                    if (prefObj) __builtin_prefetch(prefObj, 0, 1);
                }
            }

            const uint32_t idx = g_nonEbIndices[k];
            if (idx >= g_flatUpdate.size()) continue;
            const HotUpdateEntry& e = g_flatUpdate[idx];
            void* obj = e.obj;
            if (!obj) continue;

            const uint32_t objFlags = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x04);
            if (objFlags & 1u) {
                ++localFlag1Skip;
                continue;
            }

            processNonEb(e, obj, objFlags);
        }
    }

    if (is2HzSweep) {
        clientUpdateTick = tick + 15u;
    }

    // Drain mid-loop smaller-ID adds before m_removeFromUpdateList (preserves add+remove in same tick!)
    om[0x30] = 0; // m_isUpdatingObjects = false
    if (!g_pendingMidAdds.empty()) {
        if (!g_flatDirty) {
            if (g_pendingMidAdds.size() == 1u) {
                insertSortedFlatEntry(g_pendingMidAdds[0].id, g_pendingMidAdds[0].obj);
            } else {
                // Batch-sort & merge in O(N + M) with zero temp heap allocation (seq preserves last-write-wins).
                std::sort(g_pendingMidAdds.begin(), g_pendingMidAdds.end(),
                          [](const PendingMidAdd& a, const PendingMidAdd& b) {
                              if (a.id != b.id) return a.id < b.id;
                              return a.seq < b.seq;
                          });
                // Deduplicate keeping latest obj per ID.
                size_t uniq = 0;
                for (size_t i = 0; i < g_pendingMidAdds.size(); ++i) {
                    if (uniq > 0 && g_pendingMidAdds[uniq - 1].id == g_pendingMidAdds[i].id) {
                        g_pendingMidAdds[uniq - 1].obj = g_pendingMidAdds[i].obj;
                    } else {
                        g_pendingMidAdds[uniq++] = g_pendingMidAdds[i];
                    }
                }
                g_pendingMidAdds.resize(uniq);

                g_mergeUpdateBuf.clear();
                if (g_mergeUpdateBuf.capacity() < g_flatUpdate.size() + uniq) {
                    g_mergeUpdateBuf.reserve(g_flatUpdate.size() + uniq + 64u);
                }

                size_t fi = 0, pi = 0;
                const size_t fn = g_flatUpdate.size();
                while (fi < fn && pi < uniq) {
                    const uint32_t fid = g_flatUpdate[fi].id;
                    const uint32_t pid = g_pendingMidAdds[pi].id;
                    if (fid < pid) {
                        g_mergeUpdateBuf.push_back(g_flatUpdate[fi++]);
                    } else if (fid == pid) {
                        const uint32_t reuseMetaIdx = g_flatUpdate[fi].metaIdx;
                        if (g_flatUpdate[fi].obj == nullptr) {
                            ++g_flatLiveCount;
                            if (g_flatTombstones > 0) --g_flatTombstones;
                        }
                        g_mergeUpdateBuf.push_back(buildFlatEntry(pid, g_pendingMidAdds[pi].obj, reuseMetaIdx));
                        ++g_statUpdIncAdd;
                        ++fi;
                        ++pi;
                    } else {
                        g_mergeUpdateBuf.push_back(buildFlatEntry(pid, g_pendingMidAdds[pi].obj));
                        ++g_flatLiveCount;
                        ++g_statUpdIncAdd;
                        ++pi;
                    }
                }
                while (fi < fn) g_mergeUpdateBuf.push_back(g_flatUpdate[fi++]);
                while (pi < uniq) {
                    g_mergeUpdateBuf.push_back(buildFlatEntry(g_pendingMidAdds[pi].id, g_pendingMidAdds[pi].obj));
                    ++g_flatLiveCount;
                    ++g_statUpdIncAdd;
                    ++pi;
                }
                g_flatUpdate.swap(g_mergeUpdateBuf);
                g_nonEbDirty = true;
            }
        }
        g_pendingMidAdds.clear();
        g_pendingMidAddSeq = 0;
    }
    void** remFirst = *reinterpret_cast<void***>(om + 0x38);
    void** remLast  = *reinterpret_cast<void***>(om + 0x3C);
    for (void** p = remFirst; p != remLast; ++p) {
        reinterpret_cast<FnObjMgrObjArg>(omVt[0xF4 / 4])(objMgr, *p);
    }
    g_fnPtrVecResize(om + 0x34, 0u, 0u);

    // destroyObjects() (+0x98) & checkMessages(dt)
    reinterpret_cast<FnObjMgrVoid>(omVt[0x98 / 4])(objMgr);
    g_fnCheckMessages(objMgr, dt);

    ++g_statUpdTicks;
    g_statUpdEbDormantSkip += localEbSkip;
    g_statUpdEbActiveCall  += localEbCall;
    g_statUpdOtherCall     += localOtherCall;
    g_statUpdDistSkip      += localDistSkip;
    g_statUpdFlag1Skip     += localFlag1Skip;
    if (g_logEnabled) g_ticksUpdTotal += (qpcNow() - t0);
}

// ===========================================================================
// 2. Option 4A: Flat-array PhysicsNodeManager::update
// ===========================================================================

using FnPhysNodeAddRem = void (__attribute__((thiscall)) *)(void*, void*);
using FnPhysNodeUpdate = void (__attribute__((thiscall)) *)(void*, float, int, void*);

FnPhysNodeAddRem g_origPhysAdd = nullptr;
FnPhysNodeAddRem g_origPhysRem = nullptr;
FnPhysNodeUpdate g_origPhysUpdate = nullptr;
void** g_basicPhysSysPtr = nullptr;

void* g_trackedPhysMgr = nullptr;
std::vector<void*> g_flatPhysNodes;
bool g_physDirty = true;
uint32_t g_physLiveCount = 0;
uint32_t g_physTombstones = 0;

uint64_t g_statPhysTicks = 0;
uint64_t g_statPhysRebuilds = 0;
uint64_t g_statPhysUpdated = 0;
uint64_t g_statPhysSkipped = 0;
int64_t  g_ticksPhysTotal = 0;

void rebuildFlatPhysNodes(void* mgr) {
    g_trackedPhysMgr = mgr;
    g_flatPhysNodes.clear();
    const uint8_t* m = static_cast<const uint8_t*>(mgr);
    ListNode* head = *reinterpret_cast<ListNode* const*>(m + 0x0C);
    const uint32_t sz = *reinterpret_cast<const uint32_t*>(m + 0x10);
    if (g_flatPhysNodes.capacity() < sz + 64u) {
        g_flatPhysNodes.reserve(sz + 128u);
    }
    // Store oldest-to-newest so push_back + reverse iteration preserves exact retail LIFO order in O(1).
    for (ListNode* cur = head->prev; cur != head; cur = cur->prev) {
        g_flatPhysNodes.push_back(cur->value);
    }
    g_physLiveCount = static_cast<uint32_t>(g_flatPhysNodes.size());
    g_physTombstones = 0;
    g_physDirty = false;
    ++g_statPhysRebuilds;
}

void compactFlatPhysNodes() {
    size_t dst = 0;
    const size_t n = g_flatPhysNodes.size();
    for (size_t i = 0; i < n; ++i) {
        if (g_flatPhysNodes[i] != nullptr) {
            g_flatPhysNodes[dst++] = g_flatPhysNodes[i];
        }
    }
    g_flatPhysNodes.resize(dst);
    g_physLiveCount = static_cast<uint32_t>(dst);
    g_physTombstones = 0;
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPhysAdd(void* mgr, void* node) {
    const uint32_t before = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mgr) + 0x10);
    g_origPhysAdd(mgr, node);
    if (mgr != g_trackedPhysMgr || g_physDirty) return;
    const uint32_t after = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mgr) + 0x10);
    if (after == before + 1u) {
        // PhysicsNodeManager::addPhysicsNode inserts at front of m_physicsNodeList;
        // push_back + reverse iteration in hookPhysUpdate preserves exact LIFO order in O(1).
        g_flatPhysNodes.push_back(node);
        ++g_physLiveCount;
    } else if (after != before) {
        g_physDirty = true;
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPhysRem(void* mgr, void* node) {
    const uint32_t before = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mgr) + 0x10);
    g_origPhysRem(mgr, node);
    if (mgr != g_trackedPhysMgr || g_physDirty) return;
    const uint32_t after = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mgr) + 0x10);
    if (after + 1u == before) {
        if (!node && g_physTombstones > 0) {
            g_physDirty = true;
            return;
        }
        for (size_t i = g_flatPhysNodes.size(); i-- > 0; ) {
            if (g_flatPhysNodes[i] == node) {
                g_flatPhysNodes[i] = nullptr;
                if (g_physLiveCount > 0) --g_physLiveCount;
                ++g_physTombstones;
                return;
            }
        }
        g_physDirty = true;
    } else if (after != before) {
        g_physDirty = true;
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPhysUpdate(void* mgr, float dt, int unused, void* singleNode) {
    // Server path: always delegate verbatim to retail
    void* gameLogic = g_gameLogicPtr ? *g_gameLogicPtr : nullptr;
    if (gameLogic) {
        using FnIsServer = uint8_t (__attribute__((thiscall)) *)(void*);
        if (reinterpret_cast<FnIsServer>(vtblOf(gameLogic)[0x13C / 4])(gameLogic) != 0) {
            g_origPhysUpdate(mgr, dt, unused, singleNode);
            return;
        }
    }

    if (singleNode != nullptr) {
        g_origPhysUpdate(mgr, dt, unused, singleNode);
        return;
    }

    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    uint8_t* m = static_cast<uint8_t*>(mgr);
    // ++m_updateCount (+0x14)
    *reinterpret_cast<uint32_t*>(m + 0x14) += 1u;
    // basicPhysicsSystem->update(dt) (slot +0x14)
    void* bps = g_basicPhysSysPtr ? *g_basicPhysSysPtr : nullptr;
    if (bps) {
        using FnBpsUpdate = void (__attribute__((thiscall)) *)(void*, float);
        reinterpret_cast<FnBpsUpdate>(vtblOf(bps)[0x14 / 4])(bps, dt);
    }

    const uint32_t listSize = *reinterpret_cast<const uint32_t*>(m + 0x10);
    if (mgr != g_trackedPhysMgr || g_physDirty || listSize != g_physLiveCount) {
        rebuildFlatPhysNodes(mgr);
    } else if (g_physTombstones >= 64u && g_physTombstones * 2u >= g_flatPhysNodes.size()) {
        compactFlatPhysNodes();
    }

    using FnGetObj  = void* (__attribute__((thiscall)) *)(void*);
    using FnGetBool = uint8_t (__attribute__((thiscall)) *)(void*);
    using FnUpdPhys = void (__attribute__((thiscall)) *)(void*, float);

    uint64_t updated = 0;
    uint64_t skipped = 0;
    for (size_t i = g_flatPhysNodes.size(); i-- > 0; ) {
        if (i >= 4u) {
            void* pNode = g_flatPhysNodes[i - 4u];
            if (pNode) __builtin_prefetch(pNode, 0, 1);
        }
        void* node = g_flatPhysNodes[i];
        if (!node) continue;
        void** nVt = vtblOf(node);
        void* obj = reinterpret_cast<FnGetObj>(nVt[0x28 / 4])(node);
        if (!obj) {
            ++skipped;
            continue;
        }
        void* root = getRootParentInline(obj);
        if ((*reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(root) + 0x04) & 1u) != 0) {
            ++skipped;
            continue;
        }
        if ((*reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x04) & 1u) != 0) {
            ++skipped;
            continue;
        }
        if (reinterpret_cast<FnGetBool>(nVt[0x100 / 4])(node) != 0) {
            ++skipped;
            continue;
        }
        if (reinterpret_cast<FnGetBool>(nVt[0x18 / 4])(node) != 1u) {
            ++skipped;
            continue;
        }
        reinterpret_cast<FnUpdPhys>(nVt[0xB8 / 4])(node, dt);
        ++updated;
    }

    ++g_statPhysTicks;
    g_statPhysUpdated += updated;
    g_statPhysSkipped += skipped;
    if (g_logEnabled) g_ticksPhysTotal += (qpcNow() - t0);
}

// ===========================================================================
// 3. Option 4B: Fast BF2FrameInterpolator::update + snapshotObject
// ===========================================================================

struct FrameInterpRaw {
    uint8_t enabled;             // +0x00
    uint8_t pad01[3];
    int32_t ticks;               // +0x04
    float fraction;              // +0x08
    VC71Vector<void*> objects;   // +0x0C
};

struct ExeFlagPredicator {
    void* vptr;
    uint32_t mask;
    uint32_t mode;
};

using FnExeOpNew = void* (__cdecl *)(size_t);
FnExeOpNew g_fnExeOpNew = nullptr;

void** g_playerMgrPtr = nullptr;
void** g_objectMgrPtr = nullptr;
void** g_rendererPtr = nullptr;
void*  g_exeFlagPredVtbl = nullptr;
uint32_t* g_cidCamPtr = nullptr;
uint32_t* g_cidFreeCamPtr = nullptr;
uint32_t* g_cidRotBundlePtr = nullptr;
uint32_t* g_iidIObjectPtr = nullptr;

uint64_t g_statFiUpdates = 0;
uint64_t g_statFiNodes = 0;
uint64_t g_statFiSnapshots = 0;
uint64_t g_statFiParentSoldiers = 0;
int64_t  g_ticksFiTotal = 0;
// Default false: pr_opti stays 100% vanilla retail unless pr_qol explicitly opts in
// via PrOpti_SetFrameInterpGuards(1) when fix_frame_interp_guards = 1.
std::atomic<bool> g_simFrameInterpGuards{false};

inline Mat4* ensureInterpMat(uint8_t* objBytes) {
    Mat4* dst = *reinterpret_cast<Mat4**>(objBytes + 0x08);
    if (!dst && g_fnExeOpNew) {
        dst = static_cast<Mat4*>(g_fnExeOpNew(sizeof(Mat4)));
        *reinterpret_cast<Mat4**>(objBytes + 0x08) = dst;
    }
    return dst;
}

void snapshotObjectFast(void* object, uint32_t cidCam, uint32_t cidFreeCam,
                        uint32_t cidRotBundle, uint32_t cidSoldier) {
    using FnGetPtr = void* (__attribute__((thiscall)) *)(void*);
    using FnGetMat = const Mat4* (__attribute__((thiscall)) *)(void*);

    for (void* cur = object; cur != nullptr; ) {
        ++g_statFiNodes;
        auto* ob = static_cast<uint8_t*>(cur);
        void** oVt = vtblOf(cur);
        void* child = reinterpret_cast<FnGetPtr>(oVt[0xEC / 4])(cur);
        void* sibling = *reinterpret_cast<void* const*>(ob + 0x2C);
        void* geom = *reinterpret_cast<void* const*>(ob + 0x38);
        void* tmpl = *reinterpret_cast<void* const*>(ob + 0x14);
        const TmplRotCacheEntry* tc = tmpl
            ? &lookupTmplRotCached(g_sharedTmplRotCache, tmpl, cidRotBundle)
            : nullptr;

        if (!child && !sibling && !geom) {
            if (!tc || (tc->classId != cidCam && tc->classId != cidFreeCam)) {
                return; // matches retail early return
            }
        }

        void* parent = *reinterpret_cast<void* const*>(ob + 0x28);
        if (parent) {
            if (tc) {
                const bool isParentSoldier = (cidSoldier != 0 && tc->classId == cidSoldier);
                if (tc->isRotBundle || isParentSoldier) {
                    if (Mat4* dst = ensureInterpMat(ob)) {
                        const Mat4* rel = reinterpret_cast<FnGetMat>(oVt[0xE4 / 4])(cur);
                        copyMat4Sse(dst, rel);
                        ++g_statFiSnapshots;
                        if (isParentSoldier) ++g_statFiParentSoldiers;
                    }
                }
            }
        } else {
            if (Mat4* dst = ensureInterpMat(ob)) {
                const Mat4* absMat = reinterpret_cast<FnGetMat>(oVt[0x80 / 4])(cur);
                copyMat4Sse(dst, absMat);
                ++g_statFiSnapshots;
            }
        }

        if (child) {
            snapshotObjectFast(child, cidCam, cidFreeCam, cidRotBundle, cidSoldier);
        }
        cur = sibling;
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookFrameInterpUpdate(FrameInterpRaw* self, int ticks) {
    if (!self || !self->enabled) return;

    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    self->ticks = ticks;
    g_fnPtrVecResize(&self->objects, 0u, 0u);

    using FnGetPtr = void* (__attribute__((thiscall)) *)(void*);
    using FnGetU32 = uint32_t (__attribute__((thiscall)) *)(void*);

    void* pm = g_playerMgrPtr ? *g_playerMgrPtr : nullptr;
    void* localPlayer = pm ? reinterpret_cast<FnGetPtr>(vtblOf(pm)[0x30 / 4])(pm) : nullptr;
    void* localVeh = localPlayer ? reinterpret_cast<FnGetPtr>(vtblOf(localPlayer)[0x44 / 4])(localPlayer) : nullptr;
    void* localVehicleRoot = localVeh ? getRootParentInline(localVeh) : nullptr;

    void* renderer = g_rendererPtr ? *g_rendererPtr : nullptr;
    void* view = renderer ? reinterpret_cast<FnGetPtr>(vtblOf(renderer)[0x48 / 4])(renderer) : nullptr;
    void* objMgr = g_objectMgrPtr ? *g_objectMgrPtr : nullptr;
    if (!view || !objMgr) return;

    ExeFlagPredicator pred{g_exeFlagPredVtbl, 0x0100000Au, 0u};
    void* frustum = reinterpret_cast<FnGetPtr>(vtblOf(view)[0x74 / 4])(view);
    using FnGetFromGrid = void (__attribute__((thiscall)) *)(void*, void*, void*, void*, uint8_t, float, float);
    reinterpret_cast<FnGetFromGrid>(vtblOf(objMgr)[0x40 / 4])(objMgr, frustum, &self->objects, &pred, 1u, 0.0f, 0.0f);

    const uint32_t cidCam = g_cidCamPtr ? *g_cidCamPtr : 0u;
    const uint32_t cidFreeCam = g_cidFreeCamPtr ? *g_cidFreeCamPtr : 0u;
    const uint32_t cidRotBundle = g_cidRotBundlePtr ? *g_cidRotBundlePtr : 0u;
    const bool useInterpGuards = g_simFrameInterpGuards.load(std::memory_order_relaxed);
    const uint32_t cidSoldier = (useInterpGuards && g_cidSoldierPtr) ? *g_cidSoldierPtr : 0u;

    for (void** it = self->objects.first; it != self->objects.last; ++it) {
        if (*it != localVehicleRoot) {
            snapshotObjectFast(*it, cidCam, cidFreeCam, cidRotBundle, cidSoldier);
        }
    }

    if (localPlayer) {
        bool isFreeCam = false;
        if (localVeh) {
            void* tmpl = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(localVeh) + 0x14);
            if (tmpl && reinterpret_cast<FnGetU32>(vtblOf(tmpl)[0x10 / 4])(tmpl) == cidFreeCam) {
                isFreeCam = true;
            }
        }
        if (isFreeCam) {
            void* cam = reinterpret_cast<FnGetPtr>(vtblOf(localPlayer)[0x17C / 4])(localPlayer);
            if (cam) {
                using FnQI = void* (__attribute__((thiscall)) *)(void*, uint32_t);
                const uint32_t iidObj = g_iidIObjectPtr ? *g_iidIObjectPtr : 0;
                void* camObj = reinterpret_cast<FnQI>(vtblOf(cam)[0x0C / 4])(cam, iidObj);
                if (camObj) snapshotObjectFast(camObj, cidCam, cidFreeCam, cidRotBundle, cidSoldier);
            }
        } else if (localVehicleRoot) {
            snapshotObjectFast(localVehicleRoot, cidCam, cidFreeCam, cidRotBundle, cidSoldier);
        }
    }

    ++g_statFiUpdates;
    if (g_logEnabled) g_ticksFiTotal += (qpcNow() - t0);
}

bool installFrameInterpUpdateDetour(uint8_t* exeBase, SimOptLogFn logFn) {
    static const uint8_t kExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x04, 0x01, 0x00, 0x00};
    return patchRel32Jump(exeBase + proffsets::exe::kFn_FrameInterpUpdate,
                          kExpected, sizeof(kExpected),
                          reinterpret_cast<const void*>(&hookFrameInterpUpdate),
                          logFn, "FrameInterp::update");
}

} // namespace

bool installSimOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, SimOptLogFn logFn) {
    if (!cfg.optSimOpt || !exeMod || !rendMod) return false;

    g_logEnabled = cfg.logEnabled;

    g_exeBase = reinterpret_cast<uint8_t*>(exeMod);
    g_rendBase = reinterpret_cast<uint8_t*>(rendMod);

    using namespace proffsets::exe;

    g_fnGetTickCount      = reinterpret_cast<FnGetTickCount>(g_exeBase + kFn_WorldPref_GetTickCount);
    g_fnCheckMessages     = reinterpret_cast<FnObjMgrCheckMsgs>(g_exeBase + kFn_ObjMgr_CheckMessages);
    g_fnPtrVecResize      = reinterpret_cast<FnVecResize>(g_exeBase + kFn_PtrVec_Resize);
    g_fnExeOpNew          = reinterpret_cast<FnExeOpNew>(g_exeBase + kFn_Exe_OpNew);

    g_effectBundleVtbl    = g_exeBase + kVtable_EffectBundle;
    g_fnObjGetAbsPos      = g_exeBase + kFn_Obj_GetAbsPos;
    g_exeTerrainPtr       = reinterpret_cast<void**>(g_exeBase + kGlobal_ExeTerrain);
    g_gameLogicPtr        = reinterpret_cast<void**>(g_exeBase + kGlobal_GameLogic);
    g_cullUpdateFactorPtr = reinterpret_cast<float**>(g_exeBase + kGlobal_CullUpdateFactor);
    g_cidSoldierPtr       = reinterpret_cast<uint32_t*>(g_exeBase + kGlobal_CID_SoldierTemplate);
    g_cidEngine           = *reinterpret_cast<const uint32_t*>(g_exeBase + kGlobal_CID_EngineTmpl);
    g_cidFireArm          = *reinterpret_cast<const uint32_t*>(g_exeBase + kGlobal_CID_GenericFireArmTmpl);
    g_cidEffectBundle     = *reinterpret_cast<const uint32_t*>(g_exeBase + kGlobal_CID_EffectBundleTmpl);
    g_cidAirDraftEff      = *reinterpret_cast<const uint32_t*>(g_exeBase + kGlobal_CID_AirDraftEffTmpl);
    g_cidWheelEff         = *reinterpret_cast<const uint32_t*>(g_exeBase + kGlobal_CID_WheelEffTmpl);
    g_basicPhysSysPtr     = reinterpret_cast<void**>(g_exeBase + kGlobal_BasicPhysicsSystem);

    g_playerMgrPtr        = reinterpret_cast<void**>(g_exeBase + kGlobal_PlayerManager);
    g_objectMgrPtr        = reinterpret_cast<void**>(g_exeBase + kGlobal_ObjectManager);
    g_rendererPtr         = reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_RendererBase);
    g_exeFlagPredVtbl     = g_exeBase + kVtable_ExeFlagPredicator;
    g_cidCamPtr           = reinterpret_cast<uint32_t*>(g_exeBase + kGlobal_CID_CameraTemplate);
    g_cidFreeCamPtr       = reinterpret_cast<uint32_t*>(g_exeBase + kGlobal_CID_FreeCamTemplate);
    g_cidRotBundlePtr     = reinterpret_cast<uint32_t*>(g_exeBase + kGlobal_CID_RotBundleTmpl);
    g_iidIObjectPtr       = reinterpret_cast<uint32_t*>(g_exeBase + kGlobal_IID_IObject);

    int omOk = 0;
    void* orig = nullptr;
    void** vtObjMgr = reinterpret_cast<void**>(g_exeBase + kVtable_ObjectManager);
    if (patchVtableSlotRva(vtObjMgr, kSlot_ObjMgr_AddToUpdate, g_exeBase, kFn_ObjMgr_AddToUpdate,
                           reinterpret_cast<const void*>(&hookAddObjectToUpdate), &orig, logFn, "ObjMgr::addToUpdate")) {
        g_origAddToUpdate = reinterpret_cast<FnObjMgrObjArg>(orig);
        ++omOk;
    }
    if (patchVtableSlotRva(vtObjMgr, kSlot_ObjMgr_RemFromUpdate, g_exeBase, kFn_ObjMgr_RemFromUpdate,
                           reinterpret_cast<const void*>(&hookRemoveObjectFromUpdate), &orig, logFn, "ObjMgr::remFromUpdate")) {
        g_origRemFromUpdate = reinterpret_cast<FnObjMgrObjArg>(orig);
        ++omOk;
    }
    if (patchVtableSlotRva(vtObjMgr, kSlot_ObjMgr_Unregister, g_exeBase, kFn_ObjMgr_Unregister,
                           reinterpret_cast<const void*>(&hookUnregisterObject), &orig, logFn, "ObjMgr::unregister")) {
        g_origUnregister = reinterpret_cast<FnObjMgrObjArg>(orig);
        ++omOk;
    }
    if (patchVtableSlotRva(vtObjMgr, kSlot_ObjMgr_DeleteAllReg, g_exeBase, kFn_ObjMgr_DeleteAllReg,
                           reinterpret_cast<const void*>(&hookDeleteAllRegisteredObjects), &orig, logFn, "ObjMgr::deleteAllReg")) {
        g_origDeleteAllReg = reinterpret_cast<FnObjMgrVoid>(orig);
        ++omOk;
    }
    if (omOk == 4 &&
        patchVtableSlotRva(vtObjMgr, kSlot_ObjectMgr_UpdateObjects, g_exeBase, kFn_ObjMgr_UpdateObjects,
                           reinterpret_cast<const void*>(&hookUpdateObjects), &orig, logFn, "ObjMgr::updateObjects")) {
        g_origUpdateObjects = reinterpret_cast<FnObjMgrUpdateObjects>(orig);
        ++omOk;
    }

    int pnOk = 0;
    void** vtPhysMgr = reinterpret_cast<void**>(g_exeBase + kVtable_PhysicsNodeMgr);
    if (patchVtableSlotRva(vtPhysMgr, kSlot_PhysNodeMgr_Add, g_exeBase, kFn_PhysNodeMgr_Add,
                           reinterpret_cast<const void*>(&hookPhysAdd), &orig, logFn, "PhysNodeMgr::add")) {
        g_origPhysAdd = reinterpret_cast<FnPhysNodeAddRem>(orig);
        ++pnOk;
    }
    if (patchVtableSlotRva(vtPhysMgr, kSlot_PhysNodeMgr_Remove, g_exeBase, kFn_PhysNodeMgr_Remove,
                           reinterpret_cast<const void*>(&hookPhysRem), &orig, logFn, "PhysNodeMgr::remove")) {
        g_origPhysRem = reinterpret_cast<FnPhysNodeAddRem>(orig);
        ++pnOk;
    }
    if (pnOk == 2 &&
        patchVtableSlotRva(vtPhysMgr, kSlot_PhysicsNodeMgr_Update, g_exeBase, kFn_PhysNodeMgr_Update,
                           reinterpret_cast<const void*>(&hookPhysUpdate), &orig, logFn, "PhysNodeMgr::update")) {
        g_origPhysUpdate = reinterpret_cast<FnPhysNodeUpdate>(orig);
        ++pnOk;
    }

    int fiOk = installFrameInterpUpdateDetour(g_exeBase, logFn) ? 1 : 0;

    if (logFn) {
        logFn("sim_opt Wave 5 hooks installed: objMgr=%d/5 physNode=%d/3 frameInterpUpd=%d/1",
              omOk, pnOk, fiOk);
    }
    return (omOk > 0 || pnOk > 0 || fiOk > 0);
}

void setSimFrameInterpGuards(bool enabled) {
    g_simFrameInterpGuards.store(enabled, std::memory_order_release);
}

void resetSimCaches() {
    std::fill(std::begin(g_sharedTmplRotCache), std::end(g_sharedTmplRotCache), TmplRotCacheEntry{});
    g_compactMetaBuf.clear();
    g_mergeUpdateBuf.clear();
    g_flatPhysNodes.clear();
    g_physLiveCount = 0;
    g_physTombstones = 0;
    g_physDirty = true;
    g_trackedPhysMgr = nullptr;
    g_flatDirty = true;
    g_nonEbDirty = false;
}

void logSimOptStats(SimOptLogFn logFn) {
    if (!logFn || (g_statUpdTicks == 0 && g_statPhysTicks == 0 && g_statFiUpdates == 0)) return;
    const double toMs = 1000.0 / static_cast<double>(qpcFreq());
    const double updMsPerTick = g_statUpdTicks ? (g_ticksUpdTotal * toMs / g_statUpdTicks) : 0.0;
    const double physMsPerTick = g_statPhysTicks ? (g_ticksPhysTotal * toMs / g_statPhysTicks) : 0.0;
    const double fiMsPerTick = g_statFiUpdates ? (g_ticksFiTotal * toMs / g_statFiUpdates) : 0.0;

    logFn("sim_opt updateObjects: ticks=%llu avg=%.3fms/t rebuilds=%llu incAdd=%llu incRem=%llu | ebDormantSkip=%.1f/t ebActiveCall=%.1f/t (water=%.1f keep=%.1f ttl=%.1f inst=%.1f play=%.1f) otherCall=%.1f/t distSkip=%.1f/t flag1Skip=%.1f/t",
          static_cast<unsigned long long>(g_statUpdTicks), updMsPerTick,
          static_cast<unsigned long long>(g_statUpdRebuilds),
          static_cast<unsigned long long>(g_statUpdIncAdd),
          static_cast<unsigned long long>(g_statUpdIncRem),
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbDormantSkip) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbActiveCall) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbActWater) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbActKeep) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbActTtl) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbActInst) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbActPlay) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdOtherCall) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdDistSkip) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdFlag1Skip) / g_statUpdTicks) : 0.0);
    logFn("sim_opt physNode: ticks=%llu avg=%.3fms/t rebuilds=%llu updated=%.1f/t skipped=%.1f/t | frameInterpUpd: ticks=%llu avg=%.3fms/t nodes=%.1f/t snaps=%.1f/t parentSoldiers=%llu",
          static_cast<unsigned long long>(g_statPhysTicks), physMsPerTick,
          static_cast<unsigned long long>(g_statPhysRebuilds),
          g_statPhysTicks ? (static_cast<double>(g_statPhysUpdated) / g_statPhysTicks) : 0.0,
          g_statPhysTicks ? (static_cast<double>(g_statPhysSkipped) / g_statPhysTicks) : 0.0,
          static_cast<unsigned long long>(g_statFiUpdates), fiMsPerTick,
          g_statFiUpdates ? (static_cast<double>(g_statFiNodes) / g_statFiUpdates) : 0.0,
          g_statFiUpdates ? (static_cast<double>(g_statFiSnapshots) / g_statFiUpdates) : 0.0,
          static_cast<unsigned long long>(g_statFiParentSoldiers));
}

} // namespace propti
