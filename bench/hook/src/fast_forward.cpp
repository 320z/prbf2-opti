#include "fast_forward.h"

#include <windows.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "metrics.h"
#include "pr_offsets.h"

namespace prbench {

namespace {

// Number of full-simulation L3 frames before full-render warmup begins (15s @ 60Hz = 450 ticks).
// Combined with the default 300-frame full-render warmup, this gives 20 full seconds (600 ticks)
// of 100% normal simulation before frame 1 is recorded so particles, smoke, physics, and
// short-TTL client objects settle identically to L3.
constexpr int kDefaultL4SettleFrames = 900;
constexpr int kL3HeartbeatInterval = 500;
constexpr int kL4HeartbeatInterval = 4000;
constexpr uint32_t kDefaultObjUpdateStride = 16;

// Function pointer typedefs matching verified PRBF2.exe / RendDX9.dll ABIs
using FnRendererRender      = void(__thiscall*)(void* thisPtr, double dt, int arg2);
using FnRagDollUpdate       = void(__thiscall*)(void* thisPtr, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4);
using FnBfSoundUpdateDemo   = void(__thiscall*)(void* thisPtr, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4);
using FnBfSoundUpdateLive   = void(__thiscall*)(void* thisPtr, uint32_t a1);
using FnFrameInterpUpdate   = void(__thiscall*)(void* thisPtr, int ticks);
using FnFrameInterpApply    = void(__thiscall*)(void* thisPtr, float alpha, float dt);
using FnFrameInterpPost     = void(__thiscall*)(void* thisPtr);
using FnPlayerFrameUpdate   = void(__thiscall*)(void* thisPtr, float dt);
using FnHudInfoUpdate       = void(__thiscall*)(void* thisPtr, float dt);
using FnPredictRemote       = uint8_t(__thiscall*)(void* thisPtr, float dt);
using FnWorldCollision      = void(__thiscall*)(void* thisPtr, float dt);
using FnTriggerMgrUpdate    = void(__thiscall*)(void* thisPtr, float dt);
using FnPhysNodeUpdate      = void(__thiscall*)(void* thisPtr, float dt, int a2, void* a3);
using FnObjMgrUpdateObjects = void(__thiscall*)(void* thisPtr, float dt, uint32_t type, uint32_t flags);
using FnObjMgrDestroyObjs   = void(__thiscall*)(void* thisPtr);
using FnObjMgrCheckMessages = void(__thiscall*)(void* thisPtr, float dt);
using FnGetPlayersList      = void*(__thiscall*)(void* thisPtr);

struct CallPatch {
    uint8_t* site = nullptr;
    int32_t origRel = 0;
    void* origFn = nullptr;
};

struct VtablePatch {
    void** slot = nullptr;
    void* origFn = nullptr;
};

MetricsTracker* g_metrics = nullptr;
bool g_active = false;
int g_ffLevel = 4;
int g_l4SettleFrames = kDefaultL4SettleFrames;
uint32_t g_objUpdateStride = kDefaultObjUpdateStride;
int g_skippedRenders = 0;
int g_heartbeatRenders = 0;

// Safety pairing flags for FrameInterp across activation & bulk->settle boundaries:
//   - g_fiInterpRanThisFrame starts true on activate() because activate() runs inside
//     onPostPresent() AFTER FrameInterp::interpolate() of the first 3D frame, so its
//     matching FrameInterp::postRender() MUST execute to restore matrices & clear m_saved.
//   - g_fiNeedsUpdate becomes true whenever FrameInterp::update() is skipped during bulk FF,
//     preventing FrameInterp::interpolate() from reading stale object pointers until a fresh
//     FrameInterp::update() has repopulated m_objects on the first sim tick of Settle.
bool g_fiInterpRanThisFrame = true;
bool g_fiNeedsUpdate = false;

// Counters for L4 diagnostics
uint32_t g_objUpdCalls = 0;
uint32_t g_objUpdSkipped = 0;
uint32_t g_physSkipped = 0;
uint32_t g_predSkipped = 0;
uint32_t g_collSkipped = 0;

// Helpers & saved patches
FnObjMgrCheckMessages g_fnObjMgrCheckMessages = nullptr;
void* g_objMgrPtr = nullptr;

// L3 patches
VtablePatch g_vpRender{};
CallPatch   g_cpRagDoll{};
VtablePatch g_vpSoundDemo{};
VtablePatch g_vpSoundLive{};

// L4 patches
CallPatch   g_cpFiUpdate{};
CallPatch   g_cpFiApply{};
CallPatch   g_cpFiPost{};
VtablePatch g_vpPlayerFrameUpd{};
VtablePatch g_vpHudInfoUpd{};
CallPatch   g_cpPredictRemote{};
CallPatch   g_cpWorldCollision{};
CallPatch   g_cpTriggerMgr{};
VtablePatch g_vpPhysUpdate{};
VtablePatch g_vpObjUpdateObjs{};

bool isReadableRange(const void* ptr, size_t len) {
    if (!ptr) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return (p + len) <= end;
}

void logFf(const char* fmt, ...) {
    if (!g_metrics) return;
    std::string p = g_metrics->config().outDir + "\\prbench.log";
    if (std::FILE* fp = std::fopen(p.c_str(), "ab")) {
        std::fprintf(fp, "[prbench][ff] ");
        va_list ap;
        va_start(ap, fmt);
        std::vfprintf(fp, fmt, ap);
        va_end(ap);
        std::fprintf(fp, "\n");
        std::fclose(fp);
    }
}

inline bool isFastForwarding() {
    return g_active && g_metrics && g_metrics->isFastForwarding();
}

inline bool isBulkSkipping() {
    return isFastForwarding() && g_ffLevel >= 4 && g_metrics->skipRenderRemaining() > g_l4SettleFrames;
}

int readEnvInt(const char* name, int fallback) {
    char buf[32]{};
    DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return fallback;
    char* end = nullptr;
    long v = std::strtol(buf, &end, 10);
    return (end != buf) ? static_cast<int>(v) : fallback;
}

bool installVtablePatch(void** slot, void* newFn, VtablePatch& out) {
    if (!slot || !isReadableRange(slot, sizeof(void*))) return false;
    void* orig = *slot;
    if (!orig) return false;
    DWORD oldProt = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) return false;
    out.slot = slot;
    out.origFn = orig;
    *slot = newFn;
    VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
    return true;
}

void restoreVtablePatch(VtablePatch& vp) {
    if (!vp.slot || !vp.origFn) return;
    DWORD oldProt = 0;
    if (VirtualProtect(vp.slot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
        *vp.slot = vp.origFn;
        VirtualProtect(vp.slot, sizeof(void*), oldProt, &oldProt);
    }
    vp.slot = nullptr;
    vp.origFn = nullptr;
}

bool installCallPatch(uintptr_t siteAddr, uintptr_t expectedTarget, void* newFn, CallPatch& out) {
    uint8_t* site = reinterpret_cast<uint8_t*>(siteAddr);
    if (!isReadableRange(site, 5) || site[0] != 0xE8) return false;
    int32_t origRel = 0;
    std::memcpy(&origRel, site + 1, 4);
    uintptr_t target = siteAddr + 5 + static_cast<intptr_t>(origRel);
    if (expectedTarget != 0 && target != expectedTarget) return false;
    DWORD oldProt = 0;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(newFn) - (siteAddr + 5));
    std::memcpy(site + 1, &newRel, 4);
    VirtualProtect(site, 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    out.site = site;
    out.origRel = origRel;
    out.origFn = reinterpret_cast<void*>(target);
    return true;
}

void restoreCallPatch(CallPatch& cp) {
    if (!cp.site) return;
    DWORD oldProt = 0;
    if (VirtualProtect(cp.site, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
        std::memcpy(cp.site + 1, &cp.origRel, 4);
        VirtualProtect(cp.site, 5, oldProt, &oldProt);
        FlushInstructionCache(GetCurrentProcess(), cp.site, 5);
    }
    cp.site = nullptr;
    cp.origRel = 0;
    cp.origFn = nullptr;
}

// ---------------------------------------------------------------------------
// L3 hooks (active for the entire skipRenderRemaining > 0 phase)
// ---------------------------------------------------------------------------

void __fastcall hookRendererRender(void* thisPtr, void* /*edx*/, double dt, int arg2) {
    if (isFastForwarding()) {
        const int rem = g_metrics->skipRenderRemaining();
        const int interval = (g_ffLevel >= 4 && rem > g_l4SettleFrames) ? kL4HeartbeatInterval : kL3HeartbeatInterval;
        if ((rem % interval) != 0) {
            g_skippedRenders++;
            g_metrics->onFastForwardSkippedFrame();
            return;
        }
        g_heartbeatRenders++;
    }
    if (g_vpRender.origFn) {
        reinterpret_cast<FnRendererRender>(g_vpRender.origFn)(thisPtr, dt, arg2);
    }
}

void __fastcall hookRagDollUpdate(void* thisPtr, void* /*edx*/, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4) {
    if (isFastForwarding()) return;
    if (g_cpRagDoll.origFn) {
        reinterpret_cast<FnRagDollUpdate>(g_cpRagDoll.origFn)(thisPtr, a1, a2, a3, a4);
    }
}

void __fastcall hookBfSoundUpdateDemo(void* thisPtr, void* /*edx*/, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4) {
    if (isFastForwarding()) return;
    if (g_vpSoundDemo.origFn) {
        reinterpret_cast<FnBfSoundUpdateDemo>(g_vpSoundDemo.origFn)(thisPtr, a1, a2, a3, a4);
    }
}

void __fastcall hookBfSoundUpdateLive(void* thisPtr, void* /*edx*/, uint32_t a1) {
    if (isFastForwarding()) return;
    if (g_vpSoundLive.origFn) {
        reinterpret_cast<FnBfSoundUpdateLive>(g_vpSoundLive.origFn)(thisPtr, a1);
    }
}

// ---------------------------------------------------------------------------
// L4 per-frame visual/interpolation/HUD hooks (active during Bulk Skip only)
// ---------------------------------------------------------------------------

void __fastcall hookFrameInterpUpdate(void* thisPtr, void* /*edx*/, int ticks) {
    if (isBulkSkipping()) {
        g_fiNeedsUpdate = true;
        return;
    }
    g_fiNeedsUpdate = false;
    if (g_cpFiUpdate.origFn) {
        reinterpret_cast<FnFrameInterpUpdate>(g_cpFiUpdate.origFn)(thisPtr, ticks);
    }
}

void __fastcall hookFrameInterpApply(void* thisPtr, void* /*edx*/, float alpha, float dt) {
    if (isBulkSkipping() || g_fiNeedsUpdate) {
        g_fiInterpRanThisFrame = false;
        return;
    }
    g_fiInterpRanThisFrame = true;
    if (g_cpFiApply.origFn) {
        reinterpret_cast<FnFrameInterpApply>(g_cpFiApply.origFn)(thisPtr, alpha, dt);
    }
}

void __fastcall hookFrameInterpPost(void* thisPtr, void* /*edx*/) {
    if (g_fiInterpRanThisFrame) {
        g_fiInterpRanThisFrame = false;
        if (g_cpFiPost.origFn) {
            reinterpret_cast<FnFrameInterpPost>(g_cpFiPost.origFn)(thisPtr);
        }
        return;
    }
    if (isBulkSkipping()) return;
    if (g_cpFiPost.origFn) {
        reinterpret_cast<FnFrameInterpPost>(g_cpFiPost.origFn)(thisPtr);
    }
}

void __fastcall hookPlayerFrameUpdate(void* thisPtr, void* /*edx*/, float dt) {
    if (isBulkSkipping()) return;
    if (g_vpPlayerFrameUpd.origFn) {
        reinterpret_cast<FnPlayerFrameUpdate>(g_vpPlayerFrameUpd.origFn)(thisPtr, dt);
    }
}

void __fastcall hookHudInfoUpdate(void* thisPtr, void* /*edx*/, float dt) {
    if (isBulkSkipping()) return;
    if (g_vpHudInfoUpd.origFn) {
        reinterpret_cast<FnHudInfoUpdate>(g_vpHudInfoUpd.origFn)(thisPtr, dt);
    }
}

// ---------------------------------------------------------------------------
// L4 per-tick non-authoritative demo sim hooks (active during Bulk Skip only)
// ---------------------------------------------------------------------------

uint8_t __fastcall hookPredictRemote(void* thisPtr, void* /*edx*/, float dt) {
    if (isBulkSkipping()) {
        g_predSkipped++;
        return 1;
    }
    if (g_cpPredictRemote.origFn) {
        return reinterpret_cast<FnPredictRemote>(g_cpPredictRemote.origFn)(thisPtr, dt);
    }
    return 1;
}

void __fastcall hookWorldCollision(void* thisPtr, void* /*edx*/, float dt) {
    if (isBulkSkipping()) {
        g_collSkipped++;
        return;
    }
    if (g_cpWorldCollision.origFn) {
        reinterpret_cast<FnWorldCollision>(g_cpWorldCollision.origFn)(thisPtr, dt);
    }
}

void __fastcall hookTriggerMgrUpdate(void* thisPtr, void* /*edx*/, float dt) {
    if (isBulkSkipping()) return;
    if (g_cpTriggerMgr.origFn) {
        reinterpret_cast<FnTriggerMgrUpdate>(g_cpTriggerMgr.origFn)(thisPtr, dt);
    }
}

void __fastcall hookPhysNodeUpdate(void* thisPtr, void* /*edx*/, float dt, int a2, void* a3) {
    if (isBulkSkipping()) {
        g_physSkipped++;
        return;
    }
    if (g_vpPhysUpdate.origFn) {
        reinterpret_cast<FnPhysNodeUpdate>(g_vpPhysUpdate.origFn)(thisPtr, dt, a2, a3);
    }
}

void __fastcall hookObjMgrUpdateObjects(void* thisPtr, void* /*edx*/, float dt, uint32_t type, uint32_t flags) {
    if (isBulkSkipping() && g_objUpdateStride > 1) {
        uint32_t c = g_objUpdCalls++;
        if ((c % g_objUpdateStride) != 0) {
            g_objUpdSkipped++;
            // Always drain deferred object destructions & messages so GhostManager deletions
            // never accumulate during long fast-forwards.
            void** omVt = *reinterpret_cast<void***>(thisPtr);
            if (omVt && isReadableRange(omVt + (0x98 / 4), sizeof(void*))) {
                reinterpret_cast<FnObjMgrDestroyObjs>(omVt[0x98 / 4])(thisPtr);
            }
            if (g_fnObjMgrCheckMessages) {
                g_fnObjMgrCheckMessages(thisPtr, dt);
            }
            return;
        }
    }
    if (g_vpObjUpdateObjs.origFn) {
        reinterpret_cast<FnObjMgrUpdateObjects>(g_vpObjUpdateObjs.origFn)(thisPtr, dt, type, flags);
    }
}

void* readGlobalPtr(uintptr_t base, uintptr_t rva) {
    void** addr = reinterpret_cast<void**>(base + rva);
    if (!isReadableRange(addr, sizeof(void*))) return nullptr;
    return *addr;
}

} // namespace

void FastForward::activate(MetricsTracker* metrics) {
    if (g_active || !metrics) return;
    g_metrics = metrics;

    g_ffLevel = readEnvInt("PRBENCH_FF_LEVEL", 4);
    int settle = readEnvInt("PRBENCH_FF_SETTLE_FRAMES", kDefaultL4SettleFrames);
    g_l4SettleFrames = (settle >= 0 && settle <= 10000) ? settle : kDefaultL4SettleFrames;
    int stride = readEnvInt("PRBENCH_FF_OBJ_STRIDE", static_cast<int>(kDefaultObjUpdateStride));
    g_objUpdateStride = (stride >= 1 && stride <= 256) ? static_cast<uint32_t>(stride) : kDefaultObjUpdateStride;

    if (g_ffLevel <= 0) {
        logFf("Fast-forward hooks disabled (PRBENCH_FF_LEVEL=%d)", g_ffLevel);
        return;
    }

    g_skippedRenders = 0;
    g_heartbeatRenders = 0;
    g_fiInterpRanThisFrame = true;
    g_fiNeedsUpdate = false;
    g_objUpdCalls = 0;
    g_objUpdSkipped = 0;
    g_physSkipped = 0;
    g_predSkipped = 0;
    g_collSkipped = 0;

    uintptr_t exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    uintptr_t rendBase = reinterpret_cast<uintptr_t>(GetModuleHandleA("RendDX9.dll"));
    namespace E = proffsets::exe;
    namespace R = proffsets::renddx9;

    int l3Hooked = 0;
    int l4Hooked = 0;

    // --- L3 hooks ---
    // 1. Renderer::render (RendDX9.dll .rdata vtable at kVtable_Renderer, slot 6)
    if (rendBase) {
        void** vtable = reinterpret_cast<void**>(rendBase + R::kVtable_Renderer);
        void** slot = &vtable[R::kSlot_Renderer_Render];
        if (installVtablePatch(slot, reinterpret_cast<void*>(&hookRendererRender), g_vpRender)) {
            ++l3Hooked;
        }
    }

    if (exeBase) {
        // 2. RagDollManager::update (PRBF2.exe direct call site)
        if (installCallPatch(exeBase + E::kCallSite_RagDollUpdate,
                             exeBase + E::kFn_RagDollUpdate,
                             reinterpret_cast<void*>(&hookRagDollUpdate), g_cpRagDoll)) {
            ++l3Hooked;
        }

        // 3 & 4. BfSound::updateDemo (slot 5) and BfSound::updateLive (slot 6)
        if (void* snd = readGlobalPtr(exeBase, E::kGlobal_BF2Sound)) {
            if (isReadableRange(snd, sizeof(void*))) {
                void** vt = *reinterpret_cast<void***>(snd);
                if (installVtablePatch(&vt[E::kSlot_BF2Sound_UpdateDemo],
                                       reinterpret_cast<void*>(&hookBfSoundUpdateDemo), g_vpSoundDemo)) {
                    ++l3Hooked;
                }
                if (installVtablePatch(&vt[E::kSlot_BF2Sound_UpdateLive],
                                       reinterpret_cast<void*>(&hookBfSoundUpdateLive), g_vpSoundLive)) {
                    ++l3Hooked;
                }
            }
        }

        // Record ObjectManager pointer for objMapSize parity diagnostics in both L3 and L4
        g_objMgrPtr = readGlobalPtr(exeBase, E::kGlobal_ObjectManager);

        // --- L4 hooks (only installed when PRBENCH_FF_LEVEL >= 4 and skip > settle window) ---
        if (g_ffLevel >= 4 && metrics->skipRenderRemaining() > g_l4SettleFrames) {
            g_fnObjMgrCheckMessages = reinterpret_cast<FnObjMgrCheckMessages>(exeBase + E::kFn_ObjMgr_CheckMessages);

            // FrameInterp::update / interpolate / postRender (call sites — compatible with sim_opt/frame_opt)
            if (installCallPatch(exeBase + E::kCallSite_FrameInterpUpdate,
                                 exeBase + E::kFn_FrameInterpUpdate,
                                 reinterpret_cast<void*>(&hookFrameInterpUpdate), g_cpFiUpdate)) {
                ++l4Hooked;
            }
            if (installCallPatch(exeBase + E::kCallSite_FrameInterpApply,
                                 exeBase + E::kFn_FrameInterpApply,
                                 reinterpret_cast<void*>(&hookFrameInterpApply), g_cpFiApply)) {
                ++l4Hooked;
            }
            if (installCallPatch(exeBase + E::kCallSite_FrameInterpPost,
                                 exeBase + E::kFn_FrameInterpPost,
                                 reinterpret_cast<void*>(&hookFrameInterpPost), g_cpFiPost)) {
                ++l4Hooked;
            }

            // ObjectManager::updateObjects (chained vtable slot; keep frameUpdates running
            // because PR GrapplingHookContainer performs detach/lifecycle cleanup in handleFrameUpdate)
            if (void* objMgr = g_objMgrPtr) {
                if (isReadableRange(objMgr, sizeof(void*))) {
                    void** vt = *reinterpret_cast<void***>(objMgr);
                    if (g_objUpdateStride > 1 &&
                        installVtablePatch(&vt[E::kSlot_ObjectMgr_UpdateObjects],
                                           reinterpret_cast<void*>(&hookObjMgrUpdateObjects), g_vpObjUpdateObjs)) {
                        ++l4Hooked;
                    }
                }
            }

            // Player::handleFrameUpdate via first live player vtable
            if (void* pm = readGlobalPtr(exeBase, E::kGlobal_PlayerManager)) {
                if (isReadableRange(pm, sizeof(void*))) {
                    void** pmVt = *reinterpret_cast<void***>(pm);
                    if (pmVt && isReadableRange(pmVt + 0x40 / 4, sizeof(void*))) {
                        void* listPtr = reinterpret_cast<FnGetPlayersList>(pmVt[0x40 / 4])(pm);
                        if (listPtr && isReadableRange(listPtr, 8)) {
                            void* head = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(listPtr) + 4);
                            if (head && isReadableRange(head, 12)) {
                                void* firstNode = *reinterpret_cast<void**>(head);
                                if (firstNode && firstNode != head && isReadableRange(firstNode, 12)) {
                                    void* firstPlayer = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(firstNode) + 8);
                                    if (firstPlayer && isReadableRange(firstPlayer, sizeof(void*))) {
                                        void** pVt = *reinterpret_cast<void***>(firstPlayer);
                                        if (installVtablePatch(&pVt[E::kSlot_Player_FrameUpdate],
                                                               reinterpret_cast<void*>(&hookPlayerFrameUpdate),
                                                               g_vpPlayerFrameUpd)) {
                                            ++l4Hooked;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // HudInformationLayer::update
            if (void* hudInfo = readGlobalPtr(exeBase, E::kGlobal_HudInfoLayer)) {
                if (isReadableRange(hudInfo, sizeof(void*))) {
                    void** vt = *reinterpret_cast<void***>(hudInfo);
                    if (installVtablePatch(&vt[E::kSlot_HudInfoLayer_Update],
                                           reinterpret_cast<void*>(&hookHudInfoUpdate), g_vpHudInfoUpd)) {
                        ++l4Hooked;
                    }
                }
            }

            // GameClient::stepWorld non-authoritative demo sim call sites
            if (installCallPatch(exeBase + E::kCallSite_PredictRemote,
                                 exeBase + E::kFn_PredictRemote,
                                 reinterpret_cast<void*>(&hookPredictRemote), g_cpPredictRemote)) {
                ++l4Hooked;
            }
            if (installCallPatch(exeBase + E::kCallSite_WorldCollision,
                                 exeBase + E::kFn_WorldCollision,
                                 reinterpret_cast<void*>(&hookWorldCollision), g_cpWorldCollision)) {
                ++l4Hooked;
            }
            if (installCallPatch(exeBase + E::kCallSite_TriggerMgr,
                                 exeBase + E::kFn_TriggerMgr,
                                 reinterpret_cast<void*>(&hookTriggerMgrUpdate), g_cpTriggerMgr)) {
                ++l4Hooked;
            }

            // PhysicsNodeManager::update (chained vtable slot — compatible with sim_opt)
            if (void* physMgr = readGlobalPtr(exeBase, E::kGlobal_PhysicsNodeManager)) {
                if (isReadableRange(physMgr, sizeof(void*))) {
                    void** vt = *reinterpret_cast<void***>(physMgr);
                    if (installVtablePatch(&vt[E::kSlot_PhysicsNodeMgr_Update],
                                           reinterpret_cast<void*>(&hookPhysNodeUpdate), g_vpPhysUpdate)) {
                        ++l4Hooked;
                    }
                }
            }
        }
    }

    g_active = (l3Hooked + l4Hooked) > 0;
    logFf("L%d fast-forward activated: l3=%d l4=%d hooks (skip=%d settle=%d objStride=%u)",
          (l4Hooked > 0) ? 4 : 3, l3Hooked, l4Hooked,
          metrics->skipRenderRemaining(), g_l4SettleFrames, g_objUpdateStride);
}

void FastForward::deactivate() {
    if (!g_active && !g_vpRender.slot && !g_cpRagDoll.site) {
        return;
    }
    g_active = false;

    // Restore L4 hooks first
    restoreCallPatch(g_cpFiUpdate);
    restoreCallPatch(g_cpFiApply);
    restoreCallPatch(g_cpFiPost);
    restoreVtablePatch(g_vpPlayerFrameUpd);
    restoreVtablePatch(g_vpHudInfoUpd);
    restoreCallPatch(g_cpPredictRemote);
    restoreCallPatch(g_cpWorldCollision);
    restoreCallPatch(g_cpTriggerMgr);
    restoreVtablePatch(g_vpPhysUpdate);
    restoreVtablePatch(g_vpObjUpdateObjs);

    // Restore L3 hooks
    restoreVtablePatch(g_vpRender);
    restoreCallPatch(g_cpRagDoll);
    restoreVtablePatch(g_vpSoundDemo);
    restoreVtablePatch(g_vpSoundLive);

    uint32_t objMapSize = 0;
    if (g_objMgrPtr && isReadableRange(reinterpret_cast<uint8_t*>(g_objMgrPtr) + 0x50, sizeof(uint32_t))) {
        objMapSize = *reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(g_objMgrPtr) + 0x50);
    }

    logFf("L%d fast-forward deactivated (skipped_renders=%d heartbeats=%d objUpdSkip=%u/%u physSkip=%u predSkip=%u collSkip=%u objMapSize=%u)",
          g_ffLevel, g_skippedRenders, g_heartbeatRenders,
          g_objUpdSkipped, g_objUpdCalls, g_physSkipped, g_predSkipped, g_collSkipped,
          objMapSize);

    g_objMgrPtr = nullptr;
    g_fnObjMgrCheckMessages = nullptr;
    g_metrics = nullptr;
}

bool FastForward::isActive() {
    return g_active;
}

int FastForward::level() {
    return g_ffLevel;
}

int FastForward::skippedRenderCount() {
    return g_skippedRenders;
}

} // namespace prbench
