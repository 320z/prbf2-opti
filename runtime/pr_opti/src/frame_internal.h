#pragma once

#include <atomic>
#include <cstdint>

#include "frame_opt.h"
#include "pr_engine_abi.h"
#include "pr_math_sse.h"
#include "pr_patch.h"
#include "pr_vc71.h"

namespace propti::frame {

// ---------------------------------------------------------------------------
// Shared frame_opt state (hoisted once in installFrameOptHooks)
// ---------------------------------------------------------------------------
extern bool g_logEnabled;
extern int64_t g_qpcFreq;
extern double g_qpcFreqMs;
extern double g_qpcToMs;
extern int64_t g_geomStreamMinIntervalTicks;
extern void** g_psmGlobalPtr;

// ---------------------------------------------------------------------------
// Shared quaternion helpers (inline definitions for interp_skel_opt.cpp)
// ---------------------------------------------------------------------------
struct Quat {
    float x, y, z, w;
};

struct InterpEntryRaw {
    void* object;
    Mat4 transform;
};
static_assert(sizeof(InterpEntryRaw) == 68, "BF2FrameInterpolator::Entry is 68 bytes");

struct FrameInterpRaw {
    uint8_t enabled;                         // +0x00
    uint8_t pad01[3];
    int32_t ticks;                           // +0x04
    float fraction;                          // +0x08
    VC71Vector<void*> objects;               // +0x0C
    VC71Vector<InterpEntryRaw> entries;      // +0x1C
};
static_assert(offsetof(FrameInterpRaw, entries) == 0x1C, "FrameInterpRaw::entries offset");

struct SkeletonRaw;

// ---------------------------------------------------------------------------
// Telemetry snapshots (exact preservation of frame_opt log lines)
// ---------------------------------------------------------------------------
struct InterpSkelStats {
    uint64_t interpVisited = 0;
    uint64_t interpSkipSame = 0;
    uint64_t interpTransOnly = 0;
    uint64_t interpFullSlerp = 0;
    uint64_t interp3dTeleports = 0;
    uint64_t interpFastVertSaved = 0;
    uint32_t skelExecCalls = 0;
    uint32_t skelBones = 0;
    uint32_t skelConstSkip = 0;
    uint32_t skelNlerp = 0;
    uint32_t skelFullSlerp = 0;
};

struct SpriteStats {
    uint64_t prepCalls = 0;
    uint64_t emittersVis = 0;
    uint64_t particles = 0;
    int64_t ticksPrep = 0;
};

struct AnimLodStats {
    uint64_t soldRun = 0;
    uint64_t soldSkip = 0;
    uint64_t soldRagSkip = 0;
    uint64_t ragCalls = 0;
    uint64_t ragRunAwake = 0;
    uint64_t ragRunSleep = 0;
    uint64_t ragSkipAwake = 0;
    uint64_t ragSkipSleep = 0;
};

// ---------------------------------------------------------------------------
// interp_skel_opt.cpp
// ---------------------------------------------------------------------------
void initInterpSkel(uint8_t* exeBase);
PR_HOOK_ALIGN void __attribute__((thiscall)) hookFrameInterpObject(FrameInterpRaw* self, void* obj, float fraction);
PR_HOOK_ALIGN void __attribute__((thiscall)) hookSkeletonExecuteAnimations(SkeletonRaw* skel);
void setInterpGuards(bool enabled);
void resetInterpSkelCaches();
void shutdownInterpSkel();
InterpSkelStats getInterpSkelStats();

// ---------------------------------------------------------------------------
// sprite_opt.cpp
// ---------------------------------------------------------------------------
void initSpriteOpt(uint8_t* rendBase);
PR_HOOK_ALIGN void __attribute__((thiscall)) hookSpriteParticlePrep(
    void* rawSelf, void* view, VC71Vector<void*>* emitList, float frameDt, uint32_t flag1P);
SpriteStats getSpriteStats();

// ---------------------------------------------------------------------------
// anim_lod_opt.cpp
// ---------------------------------------------------------------------------
void initAnimLodOpt(uint8_t* exeBase);
PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoldierUpdateAnimSystems(void* soldier, float dt);
PR_HOOK_ALIGN void __attribute__((thiscall)) hookRagDollUpdateInstances(
    void* self, uint32_t sortFromViewerRaw, const Vec3* viewerPos, const Vec3* viewerDir, float dt);
void resetAnimLodCaches();
AnimLodStats getAnimLodStats();

} // namespace propti::frame
