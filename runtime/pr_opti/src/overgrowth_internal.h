#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>
#include <vector>

#include "pr_engine_abi.h"
#include "pr_math_sse.h"
#include "pr_vc71.h"

namespace propti::og {

// ---------------------------------------------------------------------------
// Retail RendDX9.dll OverGrowth ABI structs (verified via disassembly 0x100CAD60)
// ---------------------------------------------------------------------------

struct OverGrowthInstanceRaw {
    int32_t geometryIndex;   // +0x00
    Mat4 transform;          // +0x04 (+0x34..+0x3C = translation)
    float scale;             // +0x44
    float cullRadius;        // +0x48
    float radiusToSame;      // +0x4C
    float radiusToOthers;    // +0x50
    float shadow;            // +0x54
    uint8_t generated;       // +0x58
    uint8_t pad59[3];        // +0x59..+0x5B
    float lodFadeState;      // +0x5C
};
static_assert(sizeof(OverGrowthInstanceRaw) == 0x60, "OverGrowthInstance is 0x60 bytes");

struct OverGrowthPatchRaw {
    Vec3 position;                                // +0x00
    VC71Vector<OverGrowthInstanceRaw> instances;  // +0x0C (+0x10=_First, +0x14=_Last)
    float coverage[16];                           // +0x1C
    LocalBoundingBoxRaw bounds;                   // +0x5C..+0x97
};
static_assert(sizeof(OverGrowthPatchRaw) == 0x98, "OverGrowthPatch is 0x98 bytes");

struct OverGrowthGeometryRecordRaw {
    VC71String name;         // +0x00 VC7.1 std::string (0x1C bytes)
    void* geometry;          // +0x1C
    uint32_t vertexCounts[2];// +0x20
    uint32_t indexCounts[2]; // +0x28
    void* objectTemplate;    // +0x30
    void* geometryTemplate;  // +0x34
    uint32_t poolUsed;       // +0x38
    VC71Vector<void*> pool;  // +0x3C
    float distanceScale;     // +0x4C
};
static_assert(sizeof(OverGrowthGeometryRecordRaw) == 0x50, "OverGrowthGeometryRecord is 0x50 bytes");

struct OverGrowthGeometryPairRaw {
    OverGrowthGeometryRecordRaw lod;   // +0x00
    OverGrowthGeometryRecordRaw full;  // +0x50
};
static_assert(sizeof(OverGrowthGeometryPairRaw) == 0xA0, "OverGrowthGeometryPair is 0xA0 bytes");

struct OverGrowthCellRaw {
    void* vptr;                                    // +0x00
    uint8_t visible;                               // +0x04
    uint8_t built;                                 // +0x05
    uint8_t empty;                                 // +0x06
    uint8_t pad07;                                 // +0x07
    Vec3 pos;                                      // +0x08
    float size;                                    // +0x14
    float fade;                                    // +0x18
    float distToCam;                               // +0x1C
    LocalBoundingBoxRaw bounds;                    // +0x20..+0x5B
    int32_t cellX;                                 // +0x5C
    int32_t cellZ;                                 // +0x60
    uint8_t hasCloseOverride;                      // +0x64
    uint8_t pad65[0x227];                          // +0x65..+0x28B
    VC71Vector<OverGrowthInstanceRaw*> lowLodInsts;// +0x28C..+0x29B
    uint8_t pad29C[4];                             // +0x29C..+0x29F
    OverGrowthPatchRaw* lastPatch;                 // +0x2A0
    void* batches[2];                              // +0x2A4 = m_meshA (non-tile_), +0x2A8 = m_meshB (tile_)
};
static_assert(offsetof(OverGrowthCellRaw, batches) == 0x2A4, "cell batches");
static_assert(offsetof(OverGrowthCellRaw, visible) == 0x04, "cell visible");
static_assert(offsetof(OverGrowthCellRaw, built) == 0x05, "cell built");
static_assert(offsetof(OverGrowthCellRaw, empty) == 0x06, "cell empty");
static_assert(offsetof(OverGrowthCellRaw, pos) == 0x08, "cell pos");
static_assert(offsetof(OverGrowthCellRaw, size) == 0x14, "cell size");
static_assert(offsetof(OverGrowthCellRaw, fade) == 0x18, "cell fade");
static_assert(offsetof(OverGrowthCellRaw, distToCam) == 0x1C, "cell distToCam");
static_assert(offsetof(OverGrowthCellRaw, bounds) == 0x20, "cell bounds");
static_assert(offsetof(OverGrowthCellRaw, cellX) == 0x5C, "cell cellX");
static_assert(offsetof(OverGrowthCellRaw, cellZ) == 0x60, "cell cellZ");
static_assert(offsetof(OverGrowthCellRaw, hasCloseOverride) == 0x64, "cell hasCloseOverride");
static_assert(offsetof(OverGrowthCellRaw, lowLodInsts) == 0x28C, "cell lowLodInsts");
static_assert(offsetof(OverGrowthCellRaw, lastPatch) == 0x2A0, "cell lastPatch");
static_assert(sizeof(OverGrowthCellRaw) == 0x2AC, "OverGrowthCell is 0x2AC bytes");

struct OverGrowthRaw {
    void* vptr;                                    // +0x00
    Vec3 cameraPosition;                           // +0x04
    int32_t gridSize;                              // +0x10
    float cellSize;                                // +0x14
    uint32_t randomSeed;                           // +0x18
    uint8_t enabled;                               // +0x1C
    uint8_t pad1D;                                 // +0x1D
    uint8_t initialized;                           // +0x1E
    uint8_t pad1F;                                 // +0x1F
    float viewDistanceFade;                        // +0x20
    float viewDistance;                            // +0x24
    float viewDistanceScale;                       // +0x28
    float heightFadeDivisor;                       // +0x2C
    float minHeightFade;                           // +0x30
    float nearFadeDistance;                        // +0x34
    uint8_t forceRebuild;                          // +0x38
    uint8_t pad39[0x13];                           // +0x39..+0x4B
    VC71Vector<OverGrowthGeometryPairRaw> geometries; // +0x4C (+0x50=_First)
    uint8_t pad5C[0x40];                           // +0x5C..+0x9B
    uint32_t pathLen;                              // +0x9C (m_path._Mysize)
    uint8_t padA0[0x0C];                           // +0xA0..+0xAB
    void* terrain;                                 // +0xAC
    uint8_t padB0[0x14];                           // +0xB0..+0xC3
    float closeDistance;                           // +0xC4
    float closeDistPercentage;                     // +0xC8
    float closeDistFade;                           // +0xCC
    uint32_t padD0;                                // +0xD0
    uint8_t drawNear;                              // +0xD4
    uint8_t updateBeforeRender;                    // +0xD5
    uint8_t padD6[2];                              // +0xD6..+0xD7
    int32_t patchCountX;                           // +0xD8
    int32_t patchCountZ;                           // +0xDC
    OverGrowthPatchRaw* patches;                   // +0xE0
    OverGrowthCellRaw** cells;                     // +0xE4
    uint8_t padE8[0x0C];                           // +0xE8..+0xF3
    float distScaleMul;                            // +0xF4
    float lodTimer;                                // +0xF8
};
static_assert(offsetof(OverGrowthRaw, cameraPosition) == 0x04, "cameraPosition");
static_assert(offsetof(OverGrowthRaw, gridSize) == 0x10, "gridSize");
static_assert(offsetof(OverGrowthRaw, initialized) == 0x1E, "initialized");
static_assert(offsetof(OverGrowthRaw, viewDistanceFade) == 0x20, "viewDistanceFade");
static_assert(offsetof(OverGrowthRaw, viewDistance) == 0x24, "viewDistance");
static_assert(offsetof(OverGrowthRaw, heightFadeDivisor) == 0x2C, "heightFadeDivisor");
static_assert(offsetof(OverGrowthRaw, minHeightFade) == 0x30, "minHeightFade");
static_assert(offsetof(OverGrowthRaw, nearFadeDistance) == 0x34, "nearFadeDistance");
static_assert(offsetof(OverGrowthRaw, forceRebuild) == 0x38, "forceRebuild");
static_assert(offsetof(OverGrowthRaw, geometries) == 0x4C, "geometries");
static_assert(offsetof(OverGrowthRaw, pathLen) == 0x9C, "pathLen");
static_assert(offsetof(OverGrowthRaw, terrain) == 0xAC, "terrain");
static_assert(offsetof(OverGrowthRaw, closeDistance) == 0xC4, "closeDistance");
static_assert(offsetof(OverGrowthRaw, drawNear) == 0xD4, "drawNear");
static_assert(offsetof(OverGrowthRaw, updateBeforeRender) == 0xD5, "updateBeforeRender");
static_assert(offsetof(OverGrowthRaw, patches) == 0xE0, "patches");
static_assert(offsetof(OverGrowthRaw, cells) == 0xE4, "cells");
static_assert(offsetof(OverGrowthRaw, distScaleMul) == 0xF4, "distScaleMul");
static_assert(offsetof(OverGrowthRaw, lodTimer) == 0xF8, "lodTimer");

struct OverGrowthBatchRaw {
    void* vptr;              // +0x00
    void* vb;                // +0x04 (IDirect3DVertexBuffer9*)
    void* ib;                // +0x08 (IDirect3DIndexBuffer9*)
    uint8_t pad0C[0x168];    // +0x0C..+0x173
    uint8_t isLocked;        // +0x174
    uint8_t pad175[3];       // +0x175..+0x177
    void* vbPtr;             // +0x178
    void* ibPtr;             // +0x17C
    uint8_t pad180[8];       // +0x180..+0x187
    int32_t curIdxCount;     // +0x188
    int32_t curVertCount;    // +0x18C
    int32_t maxVertCount;    // +0x190
    int32_t maxIdxCount;     // +0x194
};
static_assert(offsetof(OverGrowthBatchRaw, vb) == 0x04, "batch vb");
static_assert(offsetof(OverGrowthBatchRaw, ib) == 0x08, "batch ib");
static_assert(offsetof(OverGrowthBatchRaw, curIdxCount) == 0x188, "batch curIdxCount");
static_assert(offsetof(OverGrowthBatchRaw, curVertCount) == 0x18C, "batch curVertCount");
static_assert(offsetof(OverGrowthBatchRaw, maxVertCount) == 0x190, "batch maxVertCount");
static_assert(offsetof(OverGrowthBatchRaw, maxIdxCount) == 0x194, "batch maxIdxCount");

// ---------------------------------------------------------------------------
// Low-LOD packing & culling scratch structs
// ---------------------------------------------------------------------------

struct OgPackedVert {
    int16_t px, py, pz, shadow;
    uint8_t nz, ny, nx, pad;
    int16_t u, v;
};
static_assert(sizeof(OgPackedVert) == 16, "OgPackedVert is 16 bytes");

struct OgCachedSubmesh {
    const float* verts = nullptr;      // stride 0x20: pos(3), norm(3), uv(2)
    const uint16_t* indices = nullptr;
    int32_t vertCount = 0;
    int32_t idxCount = 0;
    float atlas[4] = {1.0f, 1.0f, 0.0f, 0.0f};
    uint8_t batchIdx = 0;
};

constexpr size_t kStaticMeshMaterialSize = 0x204u;

struct OgCachedLodGeom {
    void* lodGeom = nullptr;
    void* atlas = nullptr;
    bool resolved = false;
    bool valid = false;
    std::vector<OgCachedSubmesh> submeshes;
};

struct TypeCullMeta {
    float cullRadiusScale = 1.0f;
    float extraDist = 0.0f;
    float sqrtDistScale = 1.0f;
    float radius = 0.0f;
    LocalBoundingBoxRaw bounds{};
    bool valid = false;
};

struct alignas(64) LowLodJob {
    OverGrowthCellRaw* cell = nullptr;
    OverGrowthPatchRaw* patch = nullptr;
    uint32_t cellIdx = 0;
    float minMargin = 0.0f;
    uint8_t patchChanged = 0;
    uint8_t needsRebuild = 0;
    uint8_t invalidGeom = 0;
    std::vector<OverGrowthInstanceRaw*> newInsts;
};

struct LowLodCtx {
    LowLodJob* jobs;
    Vec3 camPos;
    const std::vector<TypeCullMeta>* typeMeta;
};

struct alignas(64) OgFastRebuildJob {
    LowLodJob* job = nullptr;
    Vec3 origin{};
    uint8_t useRetail = 0;
    uint8_t overflowed = 0;
    std::vector<OgPackedVert> verts[2];
    std::vector<uint16_t> idxs[2];
};

struct OgPackCtx {
    OgFastRebuildJob* jobs;
    const uint32_t* indices;
    const OgCachedLodGeom* lodGeoms;
    uint32_t typeCount;
};

// ---------------------------------------------------------------------------
// Function pointer types
// ---------------------------------------------------------------------------

using FnOgUpdate         = void (__attribute__((thiscall)) *)(OverGrowthRaw*, void*);
using FnOgResetPools     = void (__attribute__((thiscall)) *)(OverGrowthRaw*);
using FnOgAcquireGeom    = void* (__attribute__((thiscall)) *)(OverGrowthGeometryRecordRaw*, OverGrowthInstanceRaw*);
using FnOgSetDistFade    = void (__attribute__((thiscall)) *)(void*, float);
using FnAttachShadowRecv = void (__attribute__((thiscall)) *)(void*, void*);
using FnIsMultisample    = uint8_t (__attribute__((thiscall)) *)(void*);
using FnGeomDraw         = void (__attribute__((thiscall)) *)(void*, void*, void*, int);
using FnAtlasLookup      = const float* (__attribute__((thiscall)) *)(void*, const void*);
using FnStrCtorCstr      = void* (__attribute__((thiscall)) *)(void*, const char*);
using FnStrDtor          = void (__attribute__((thiscall)) *)(void*);
using FnD3DBufLock       = int32_t (__stdcall *)(void*, uint32_t, uint32_t, void**, uint32_t);
using FnD3DBufUnlock     = int32_t (__stdcall *)(void*);

// ---------------------------------------------------------------------------
// Shared low-LOD state (defined in overgrowth_lowlod.cpp)
// ---------------------------------------------------------------------------

extern FnAtlasLookup g_atlasLookup;
extern FnStrCtorCstr* g_iatStrCtorCstr;
extern FnStrDtor* g_iatStrDtor;
extern uint32_t g_geomFailStage;
extern std::vector<OgCachedLodGeom> g_cachedLodGeoms;

// ---------------------------------------------------------------------------
// Shared inline helpers
// ---------------------------------------------------------------------------

inline bool boxIntersectsSphere(const LocalBoundingBoxRaw& b, const Vec3& p, float radius) noexcept {
    float dist = 0.0f;
    if (p.x < b.minPt.x) { const float t = p.x - b.minPt.x; dist = t * t; }
    else if (p.x > b.maxPt.x) { const float t = p.x - b.maxPt.x; dist = t * t; }
    if (p.y < b.minPt.y) { const float t = p.y - b.minPt.y; dist += t * t; }
    else if (p.y > b.maxPt.y) { const float t = p.y - b.maxPt.y; dist += t * t; }
    if (p.z < b.minPt.z) { const float t = p.z - b.minPt.z; dist += t * t; }
    else if (p.z > b.maxPt.z) { const float t = p.z - b.maxPt.z; dist += t * t; }
    return dist <= radius * radius;
}

inline uint32_t floatBits(float v) noexcept {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

inline int16_t truncToI16(float v) noexcept {
    return static_cast<int16_t>(_mm_cvttss_si32(_mm_set_ss(v)));
}

inline uint8_t truncToU8(float v) noexcept {
    return static_cast<uint8_t>(_mm_cvttss_si32(_mm_set_ss(v)));
}

// Computes squared distance from camPos to inst and squared close-draw radius.
// Returns true iff inst is inside the close-draw threshold (matches retail: distSq / drawRadSq <= 1.0f;
// drawRad == 0 or underflow to 0 -> Inf/NaN -> false; negative drawRad squares positive).
inline bool evalInstanceCloseDist(const OverGrowthInstanceRaw* inst,
                                  const TypeCullMeta& tm,
                                  const Vec3& camPos,
                                  float& outDistSq,
                                  float& outDrawRadSq) noexcept {
    const float drawRad = tm.cullRadiusScale * inst->cullRadius + tm.extraDist;
    const float drawRadSq = drawRad * drawRad;
    const float dx = camPos.x - inst->transform.m[12];
    const float dy = camPos.y - inst->transform.m[13];
    const float dz = camPos.z - inst->transform.m[14];
    const float distSq = dx * dx + dy * dy + dz * dz;
    outDistSq = distSq;
    outDrawRadSq = drawRadSq;
    return (drawRadSq > 0.0f) && (distSq <= drawRadSq);
}

inline bool isInstanceInClose(const OverGrowthInstanceRaw* inst,
                              const TypeCullMeta& tm,
                              const Vec3& camPos) noexcept {
    float distSq = 0.0f, drawRadSq = 0.0f;
    return evalInstanceCloseDist(inst, tm, camPos, distSq, drawRadSq);
}

// ---------------------------------------------------------------------------
// Low-LOD subsystem entry points (implemented in overgrowth_lowlod.cpp)
// ---------------------------------------------------------------------------

const OgCachedLodGeom* ensureCachedLodGeom(const OverGrowthRaw* self, int32_t gIdx);
void packFastRebuildJob(OgFastRebuildJob& rj, const OgCachedLodGeom* lodGeoms, uint32_t typeCount);
void ogPackCellWorkerSlice(uint32_t begin, uint32_t end, uint32_t workerIdx, void* rawCtx);
bool uploadBatchBuffers(OverGrowthBatchRaw* batch,
                        const std::vector<OgPackedVert>& verts,
                        const std::vector<uint16_t>& idxs);
bool cellLowLodMatchesExact(const OverGrowthCellRaw* cell,
                            const OverGrowthPatchRaw* patch,
                            const Vec3& camPos,
                            const std::vector<TypeCullMeta>& typeMeta,
                            std::vector<OverGrowthInstanceRaw*>* outNewInsts = nullptr,
                            uint8_t* outInvalidGeom = nullptr,
                            float* outMinMargin = nullptr);
void lowLodEvalWorkerSlice(uint32_t begin, uint32_t end, uint32_t workerIdx, void* rawCtx);
void resetLowLodCaches();

} // namespace propti::og
