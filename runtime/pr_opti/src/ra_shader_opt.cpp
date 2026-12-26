#include "ra_shader_opt.h"

#include <d3d9.h>
#include <d3dx9effect.h>
#include <emmintrin.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "light_mgr_opt.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "ra_instancing.h"
#include "timing.h"

namespace propti {

namespace {

// ---------------------------------------------------------------------------
// Retail RendDX9.dll RaShader & RenderQueueEntry ABI structs
// ---------------------------------------------------------------------------

struct RaBoundParameterRaw {
    D3DXHANDLE handle;         // +0x00
    D3DXPARAMETER_DESC desc;   // +0x04 (44 bytes; desc.Name is at +0x04)
    int32_t offset;            // +0x30 registry index
    uint8_t nameStr[28];       // +0x34 VC7.1 std::string
};
static_assert(sizeof(RaBoundParameterRaw) == 0x50, "RaBoundParameter must be 80 bytes");
static_assert(offsetof(RaBoundParameterRaw, offset) == 0x30, "RaBoundParameter::offset at +0x30");

struct RaShaderRaw {
    void* vptr;                                        // +0x000
    void* queue;                                       // +0x004
    VC71Vector<RaBoundParameterRaw> instanceParams[5]; // +0x008..+0x057
    VC71Vector<RaBoundParameterRaw> globalParams[5];   // +0x058..+0x0A7
    VC71Vector<RaBoundParameterRaw> templateParams[5]; // +0x0A8..+0x0F7
    uint8_t pad0F8[0x20];                              // +0x0F8..+0x117
    VC71String name;                                   // +0x118..+0x133
    uint8_t pad134[0x18];                              // +0x134..+0x14B
    IDirect3DDevice9* device;                          // +0x14C
    uint8_t pad150[0x14];                              // +0x150..+0x163
    D3DXHANDLE activeTechnique;                        // +0x164
    D3DXHANDLE defaultTechnique;                       // +0x168
    ID3DXEffect* effect;                               // +0x16C
};
static_assert(offsetof(RaShaderRaw, instanceParams) == 0x008, "instanceParams offset");
static_assert(offsetof(RaShaderRaw, templateParams) == 0x0A8, "templateParams offset");
static_assert(offsetof(RaShaderRaw, name) == 0x118, "name offset");
static_assert(offsetof(RaShaderRaw, device) == 0x14C, "device offset");
static_assert(offsetof(RaShaderRaw, activeTechnique) == 0x164, "activeTechnique offset");
static_assert(offsetof(RaShaderRaw, effect) == 0x16C, "effect offset");

struct ParamBlockHeader {
    void* vptr;
    const VC71Vector<int32_t>* registry;
};

struct RenderQueueEntryRaw {
    void* material;                // +0x000
    void* materialParameters;      // +0x004
    uint8_t lighting[0xFC];        // +0x008..+0x103 (RaLightingParameters)
    VC71Vector<uint8_t> clipPlanes;// +0x104..+0x113 (lighting.tail0FC)
    uint32_t tail10C;              // +0x114
    void* objectParameters;        // +0x118
    uint8_t lightArray[0x1C];      // +0x11C (RaLightArrayParameters)
};
static_assert(offsetof(RenderQueueEntryRaw, materialParameters) == 0x004, "materialParameters offset");
static_assert(offsetof(RenderQueueEntryRaw, clipPlanes) == 0x104, "clipPlanes offset");
static_assert(offsetof(RenderQueueEntryRaw, objectParameters) == 0x118, "objectParameters offset");
static_assert(offsetof(RenderQueueEntryRaw, lightArray) == 0x11C, "lightArray offset");

// ---------------------------------------------------------------------------
// DX9 CTAB bytecode parser
// ---------------------------------------------------------------------------

struct CtabConstant {
    uint16_t regSet;     // 0=BOOL, 1=INT4, 2=FLOAT4, 3=SAMPLER
    uint16_t regIndex;
    uint16_t regCount;
    uint16_t klass;      // 0=SCALAR, 1=VECTOR, 2=MATRIX_ROWS, 3=MATRIX_COLUMNS, 4=OBJECT, 5=STRUCT
    uint16_t rows;
    uint16_t cols;
    uint16_t elements;
    uint16_t structMembers;
    std::string memberDebug; // e.g. "dir(1x3),color(1x4)"
    bool exclusive;      // true iff no other CTAB constant overlaps [regIndex, regIndex + regCount)
    uint16_t memberKlass;
    uint16_t memberRows;
    uint16_t memberCols;
    uint32_t memberElements;
};

std::string lowerAscii(const char* s) {
    std::string out;
    if (!s) return out;
    out.reserve(32);
    while (*s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*s))));
        ++s;
    }
    return out;
}

void parseShaderCtab(const DWORD* bytecode,
                     size_t dwordCount,
                     std::unordered_map<std::string, CtabConstant>& outMap,
                     bool& outHasPreshader) {
    outHasPreshader = false;
    if (!bytecode || dwordCount < 2) return;
    // Skip version token (bytecode[0])
    size_t i = 1;
    for (size_t guard = 0; guard < 16384 && i < dwordCount; ++guard) {
        DWORD tok = bytecode[i];
        if (tok == 0x0000FFFFu) break; // D3DSIO_END
        DWORD op = tok & 0xFFFFu;
        if (op == 0xFFFEu) { // D3DSIO_COMMENT
            DWORD commentDwords = (tok >> 16) & 0x7FFFu;
            if (commentDwords > dwordCount || i + 1 > dwordCount - commentDwords) break;
            if (commentDwords >= 1 && bytecode[i + 1] == 0x53455250u) { // 'PRES' (FX2.0 preshader)
                outHasPreshader = true;
            } else if (commentDwords >= 8 && bytecode[i + 1] == 0x42415443u) { // 'CTAB'
                const uint8_t* ctab = reinterpret_cast<const uint8_t*>(&bytecode[i + 2]);
                const size_t ctabLen = static_cast<size_t>(commentDwords - 1) * 4;
                if (ctabLen >= 28) {
                    uint32_t numConsts = 0, constInfoOff = 0;
                    std::memcpy(&numConsts, ctab + 12, 4);
                    std::memcpy(&constInfoOff, ctab + 16, 4);
                    if (numConsts <= 512 && constInfoOff < ctabLen &&
                        constInfoOff + static_cast<size_t>(numConsts) * 20 <= ctabLen) {
                        for (uint32_t ci = 0; ci < numConsts; ++ci) {
                            const uint8_t* entry = ctab + constInfoOff + ci * 20;
                            uint32_t nameOff = 0, typeOff = 0;
                            uint16_t regSet = 0, regIdx = 0, regCnt = 0;
                            std::memcpy(&nameOff, entry + 0, 4);
                            std::memcpy(&regSet, entry + 4, 2);
                            std::memcpy(&regIdx, entry + 6, 2);
                            std::memcpy(&regCnt, entry + 8, 2);
                            std::memcpy(&typeOff, entry + 12, 4);
                            if (nameOff >= ctabLen) continue;
                            const char* namePtr = reinterpret_cast<const char*>(ctab + nameOff);
                            size_t maxLen = ctabLen - nameOff;
                            size_t len = 0;
                            while (len < maxLen && namePtr[len] != '\0') ++len;
                            if (len == 0 || len == maxLen) continue;

                            uint16_t klass = 0, rows = 0, cols = 0, elements = 0, structMembers = 0;
                            uint16_t memberKlass = 0, memberRows = 0, memberCols = 0;
                            uint32_t memberElements = 0;
                            uint32_t memberInfoOff = 0;
                            std::string memberDebug;
                            if (typeOff <= ctabLen && ctabLen - typeOff >= 16) {
                                std::memcpy(&klass, ctab + typeOff, 2);
                                std::memcpy(&rows, ctab + typeOff + 4, 2);
                                std::memcpy(&cols, ctab + typeOff + 6, 2);
                                std::memcpy(&elements, ctab + typeOff + 8, 2);
                                std::memcpy(&structMembers, ctab + typeOff + 10, 2);
                                std::memcpy(&memberInfoOff, ctab + typeOff + 12, 4);
                                if (klass == 5 && structMembers > 0 && structMembers <= 16 &&
                                    memberInfoOff <= ctabLen &&
                                    ctabLen - memberInfoOff >= static_cast<size_t>(structMembers) * 8) {
                                    for (uint16_t mi = 0; mi < structMembers; ++mi) {
                                        uint32_t mNameOff = 0, mTypeOff = 0;
                                        std::memcpy(&mNameOff, ctab + memberInfoOff + mi * 8, 4);
                                        std::memcpy(&mTypeOff, ctab + memberInfoOff + mi * 8 + 4, 4);
                                        uint16_t mk = 0, mr = 0, mc = 0, me = 0;
                                        if (mTypeOff <= ctabLen && ctabLen - mTypeOff >= 8) {
                                            std::memcpy(&mk, ctab + mTypeOff + 0, 2);
                                            std::memcpy(&mr, ctab + mTypeOff + 4, 2);
                                            std::memcpy(&mc, ctab + mTypeOff + 6, 2);
                                            if (ctabLen - mTypeOff >= 10) {
                                                std::memcpy(&me, ctab + mTypeOff + 8, 2);
                                            }
                                        }
                                        if (mi == 0) {
                                            memberKlass = mk;
                                            memberRows = mr;
                                            memberCols = mc;
                                            memberElements = me;
                                        }
                                        if (mNameOff < ctabLen) {
                                            const char* mn = reinterpret_cast<const char*>(ctab + mNameOff);
                                            const size_t mMax = ctabLen - mNameOff;
                                            size_t mLen = 0;
                                            while (mLen < mMax && mn[mLen] != '\0') ++mLen;
                                            if (mLen == 0 || mLen == mMax) continue;
                                            if (!memberDebug.empty()) memberDebug += ",";
                                            char mbuf[64];
                                            std::snprintf(mbuf, sizeof(mbuf), "%.*s(%ux%u)",
                                                          static_cast<int>(mLen), mn, mr, mc);
                                            memberDebug += mbuf;
                                        }
                                    }
                                }
                            }
                            std::string key = lowerAscii(namePtr);
                            outMap[key] = CtabConstant{regSet, regIdx, regCnt, klass, rows, cols,
                                                       elements, structMembers, std::move(memberDebug), true,
                                                       memberKlass, memberRows, memberCols, memberElements};
                        }
                        // Mark register exclusivity across FLOAT4 registers (regSet == 2)
                        uint16_t regUse[256] = {};
                        for (const auto& kv : outMap) {
                            if (kv.second.regSet != 2) continue;
                            for (uint16_t r = 0; r < kv.second.regCount; ++r) {
                                uint32_t idx = static_cast<uint32_t>(kv.second.regIndex) + r;
                                if (idx < 256) ++regUse[idx];
                            }
                        }
                        for (auto& kv : outMap) {
                            if (kv.second.regSet != 2) continue;
                            for (uint16_t r = 0; r < kv.second.regCount; ++r) {
                                uint32_t idx = static_cast<uint32_t>(kv.second.regIndex) + r;
                                if (idx >= 256 || regUse[idx] != 1) {
                                    kv.second.exclusive = false;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            i += 1 + commentDwords;
        } else {
            break;
        }
    }
}

// ---------------------------------------------------------------------------
// Compiled direct-binding operations
// ---------------------------------------------------------------------------

enum class HolderKind : uint8_t {
    Unknown = 0,
    Vec4,
    Vec3,
    Vec2,
    Float,
    FloatSplat,
    Int,
    Bool,
    Mat4,
    FusedMat4Pair,
    MatrixPointerArray,
    Bytes,
    Texture,
    EngineTexture,
    LightRecordPtr,
    RenderStateBool,
    RenderStateInt,
    EffectFallback
};

struct DirectOp {
    uint8_t blockIdx;     // 0=material, 1=object, 2=constants, 3=lighting, 4=lightArray
    HolderKind kind;
    uint8_t vsTranspose;  // 1 if D3DXPC_MATRIX_COLUMNS in VS
    uint8_t psTranspose;  // 1 if D3DXPC_MATRIX_COLUMNS in PS
    uint8_t vsRegsPerMat; // MatrixPointerArray: float4 regs per matrix in VS (3 for 4x3 col-major, 4 for row-major)
    uint8_t psRegsPerMat; // MatrixPointerArray: float4 regs per matrix in PS
    uint8_t rsSlot;       // RenderState*: cache slot 0..3
    uint8_t rsD3dState;   // RenderState*: D3DRS_* enum value (14, 15, 24, 27)
    uint32_t byteOffset;  // offset of holder inside block (+4 is payload)
    int16_t vsReg;        // -1 if not bound in VS
    uint16_t vsCount;
    int16_t psReg;        // -1 if not bound in PS
    uint16_t psCount;
    int16_t samplerStage; // -1 if not a texture
    uint8_t dedupTag;     // 1=LightMapOffset, 2=Transparency, 3=OverGrowthAmbient, 4=PosUnpack, 5=NormalUnpack, 6=TexUnpack, 7=WindSpeed, 8=HemiMapSkyColor, 9=HeightOverTerrain, 10=InvHemiHeightScale, 11=StaticGloss
    uint8_t blockIdx2;    // FusedMat4Pair second matrix
    uint8_t vsTranspose2; // FusedMat4Pair second matrix
    uint8_t vsCount2;     // FusedMat4Pair second matrix
    uint8_t psTranspose2; // FusedMat4Pair second matrix
    int16_t psReg2;       // FusedMat4Pair second matrix (-1 if not bound in PS)
    uint16_t psCount2;    // FusedMat4Pair second matrix
    uint32_t byteOffset2; // FusedMat4Pair second matrix
    D3DXHANDLE fallbackHandle; // used only when kind == EffectFallback
    char debugName[48]{};      // bounded copy of bp.desc.Name for telemetry
};

enum class InstPackKind : uint8_t {
    Mat4T4,       // SSE transpose4x4 -> 4 float4s
    Mat4T3,       // SSE transpose4x3 -> 3 float4s
    Mat4Raw4,     // 4 float4s copy
    Mat4Raw3,     // 3 float4s copy
    Mat4RowT,     // single transposed column rowIdx -> 1 float4
    Mat4RowRaw,   // single raw row rowIdx -> 1 float4
    Vec4,         // 16B copy -> 1 float4
    FloatSplat,   // {f, f, f, f} -> 1 float4
    LightPos,     // {f[0], f[1], f[2], 0} -> 1 float4
    LightDir,     // {f[3], f[4], f[5], 0} -> 1 float4
    LightColor    // {f[6], f[7], f[8], f[9]} -> 1 float4
};

struct InstPackStep {
    InstPackKind kind;
    uint8_t blockIdx;
    uint8_t rowIdx;       // for Mat4Row*
    uint16_t dstFloats;   // float offset into per-instance record
    uint32_t byteOffset;  // holder offset inside block (+4 is payload)
};

struct InstVsRegSource {
    uint16_t vsReg = 0;
    InstPackKind kind = InstPackKind::Vec4;
    uint8_t blockIdx = 0;
    uint8_t rowIdx = 0;
    uint8_t transpose = 0;
    uint8_t matCount = 0; // total rows (3 or 4) for Mat4 coalescing
    uint32_t byteOffset = 0;
};

struct InstStmWorldPsFixup {
    bool active = false;
    uint8_t worldBlockIdx = 0;
    uint8_t worldPsTranspose = 1;
    int16_t worldPsReg = -1;
    uint16_t worldPsCount = 0;
    uint32_t worldByteOffset = 0;
    uint8_t lightsBlockIdx = 0;
    int16_t lightsPsReg = -1;
    uint16_t lightsPsCount = 0;
    uint32_t lightsByteOffset = 0;
};

struct PassPlan {
    RaShaderRaw* shader = nullptr;
    ID3DXEffect* effect = nullptr;
    bool canBypass = false;
    std::vector<DirectOp> templateFallbackOps; // ID3DXEffect fallback ops run during applyTemplate
    std::vector<DirectOp> instanceFallbackOps; // ID3DXEffect fallback ops run during applyInstance
    std::vector<DirectOp> directTemplateOps;   // Direct D3D9 template const/tex ops run AFTER preDrawApply() on material switch
    std::vector<DirectOp> directConstOps;      // Direct D3D9 instance const/tex ops run AFTER preDrawApply()
    bool hasTemplateBytesOp = false;
    bool hasConstBytesOp = false;
    bool instanceFallbackOnlyRs = false;       // true iff instanceFallbackOps contains only RenderStateBool/Int ops
    // Hardware instancing plan (Phase 1F)
    bool instEligible = false;
    bool instIsLeaf = false;
    std::vector<InstVsRegSource> instVsSources;
    std::vector<DirectOp> instBatchSharedOps;  // Texture, RenderState, and constant PS ops applied once per instanced batch
    InstStmWorldPsFixup instStmPsFixup;
    mutable InstancedVsProgram instProg;
    mutable std::vector<InstPackStep> instPackSteps;
    // Instancing sizing probe metadata (populated only when PR_OPTI_INST_PROBE=1)
    std::string shaderName;
    uint32_t vsVersion = 0;
    uint32_t psVersion = 0;
    std::string instOpSummary;
};

struct CachedMaterialDip {
    void* material = nullptr;
    int primitiveCount = 0;
    int startIndexBase = 0;
    int numVertices = 0;
    int minIndex = 0;
    int baseVertex = 0;
    int primType = 0;
};

// ---------------------------------------------------------------------------
// Global state & originals
// ---------------------------------------------------------------------------

using FnBegin            = uint32_t (__attribute__((thiscall)) *)(RaShaderRaw*, RenderQueueEntryRaw*);
using FnEnd              = void (__attribute__((thiscall)) *)(RaShaderRaw*);
using FnApplyInstance    = void (__attribute__((thiscall)) *)(RaShaderRaw*, RenderQueueEntryRaw*);
using FnApplyTemplate    = void (__attribute__((thiscall)) *)(RaShaderRaw*, RenderQueueEntryRaw*);
using FnDraw             = void (__attribute__((thiscall)) *)(RaShaderRaw*, RenderQueueEntryRaw*);
using FnBeginPass        = void (__attribute__((thiscall)) *)(RaShaderRaw*, uint32_t);
using FnEndPass          = void (__attribute__((thiscall)) *)(RaShaderRaw*);
using FnStateMgrPreDraw  = void (__attribute__((thiscall)) *)(void*);
using FnDrawWalkNear     = void (__attribute__((thiscall)) *)(void*);

using FnDrawWalkDefault  = void (__attribute__((thiscall)) *)(void*);

void** g_raShaderConstantsPtr = nullptr;
void** g_stateManagerPtr = nullptr;
void** g_effectManagerPtr = nullptr;
FnStateMgrPreDraw g_stateMgrPreDraw = nullptr;
FnBeginPass g_raBeginPass = nullptr;
FnEndPass g_raEndPass = nullptr;
FnDrawWalkNear g_origDrawWalkNear = nullptr;
FnDrawWalkDefault g_origDrawWalkDefault = nullptr;
bool g_profileEnabled = false;

FnBegin g_origBegin = nullptr;
FnEnd g_origEnd = nullptr;
FnApplyInstance g_origApplyInstance = nullptr;
FnApplyTemplate g_origApplyTemplate = nullptr;
FnDraw g_origDraw = nullptr;

// Holder vtable pointers (resolved against g_rendBase)
void* g_vtVec4 = nullptr;
void* g_vtTexture = nullptr;
void* g_vtFloat = nullptr;
void* g_vtVec3 = nullptr;
void* g_vtVec2 = nullptr;
void* g_vtInt = nullptr;
void* g_vtEngineTexture = nullptr;
void* g_vtBool = nullptr;
void* g_vtFloatSplat = nullptr;
void* g_vtMatrixPointerArray = nullptr;
void* g_vtMat4 = nullptr;
void* g_vtBytes = nullptr;
void* g_vtLightRecordPtr = nullptr;

std::unordered_map<uint64_t, PassPlan> g_planCache;
const PassPlan* g_activePlan = nullptr;
RaShaderRaw* g_pendingShader = nullptr;

// Per-pass direct & dedup caches (reset on begin/end)
IDirect3DBaseTexture9* g_lastTex[16] = {};
uint32_t g_lastTexValidMask = 0;
uint32_t g_directTexTouchedMask = 0;

bool g_effectDirty = true;
bool g_materialStateDirty = true;
bool g_templateDirectDirty = true;
bool g_inWalkNearBucket = false;
CachedMaterialDip g_cachedMat{};

// Direct constant dedup (cleared whenever ID3DXEffect::CommitChanges runs or on begin/end)
// Indexed by op.dedupTag (1..11); slot 0 unused.
alignas(16) uint32_t g_dedupVal[12][4] = {};
uint16_t g_dedupValidMask = 0;
float g_lastDirectLights[15] = {};
uint8_t g_lastDirectLightsRegs = 0;

// Static scratch buffers for FusedMat4Pair and UserData (main-thread only)
alignas(16) float g_fusedMatBuf[36] = {};
alignas(16) float g_userDataBuf[28 * 4] = {};

// Direct StateManager::SetRenderState cache (slots: 0=AlphaTest, 1=AlphaRef, 2=AlphaBlend, 3=ZWrite)
DWORD g_lastRsVal[4] = {};
bool g_lastRsValid[4] = {};

inline int64_t qpcNowRa() noexcept {
    return g_profileEnabled ? qpcNow() : 0;
}

inline void resetDirectCachesAfterPreDraw() {
    g_lastTexValidMask = 0;
    g_dedupValidMask = 0;
    g_lastDirectLightsRegs = 0;
    g_templateDirectDirty = true;
}

inline void resetAllPassCaches() {
    resetDirectCachesAfterPreDraw();
    std::memset(g_lastRsValid, 0, sizeof(g_lastRsValid));
    g_directTexTouchedMask = 0;
    g_effectDirty = false;
    g_materialStateDirty = true;
    g_templateDirectDirty = true;
}

// Telemetry
uint64_t g_statPlansCompiled = 0;
uint64_t g_statPlansBypassed = 0;
uint64_t g_statPlansFallback = 0;
uint64_t g_statPlansStm = 0;
uint64_t g_statBypassTemplate = 0;
uint64_t g_statBypassInstance = 0;
uint64_t g_statConstWrites = 0;
uint64_t g_statConstSkipped = 0;
uint64_t g_statTexWrites = 0;
uint64_t g_statTexSkipped = 0;
uint64_t g_statEffectFallbackOps = 0;
uint64_t g_statDeadParamsSkipped = 0;
uint64_t g_statCommitSkipped = 0;
uint64_t g_statPreDrawSkipped = 0;
uint64_t g_statCommitRun = 0;
uint64_t g_statWalkNearCalls = 0;
uint64_t g_statWalkNearEntries = 0;
uint64_t g_statWalkNearGroups = 0;
int64_t  g_ticksWalkNear = 0;
uint64_t g_statWalkDefCalls = 0;
uint64_t g_statWalkDefEntries = 0;
uint64_t g_statWalkDefShaderSwitches = 0;
uint64_t g_statWalkDefTmplSkipped = 0;
int64_t  g_ticksWalkDef = 0;
std::unordered_map<std::string, uint64_t> g_fallbackNameCounts;
std::vector<std::string> g_compiledPlanSummary;

inline HolderKind classifyHolderVtbl(void* vt) {
    if (vt == g_vtVec4) return HolderKind::Vec4;
    if (vt == g_vtMat4) return HolderKind::Mat4;
    if (vt == g_vtMatrixPointerArray) return HolderKind::MatrixPointerArray;
    if (vt == g_vtBytes) return HolderKind::Bytes;
    if (vt == g_vtTexture) return HolderKind::Texture;
    if (vt == g_vtEngineTexture) return HolderKind::EngineTexture;
    if (vt == g_vtLightRecordPtr) return HolderKind::LightRecordPtr;
    if (vt == g_vtFloat) return HolderKind::Float;
    if (vt == g_vtFloatSplat) return HolderKind::FloatSplat;
    if (vt == g_vtVec3) return HolderKind::Vec3;
    if (vt == g_vtVec2) return HolderKind::Vec2;
    if (vt == g_vtInt) return HolderKind::Int;
    if (vt == g_vtBool) return HolderKind::Bool;
    return HolderKind::Unknown;
}

inline void* getEntryBlock(RenderQueueEntryRaw* entry, uint8_t blockIdx) {
    switch (blockIdx) {
    case 0: return entry->materialParameters;
    case 1: return entry->objectParameters;
    case 2: return g_raShaderConstantsPtr ? *g_raShaderConstantsPtr : nullptr;
    case 3: return entry->lighting;
    case 4: return entry->lightArray;
    default: return nullptr;
    }
}

bool compileParamSet(RaShaderRaw* self,
                     RenderQueueEntryRaw* entry,
                     const VC71Vector<RaBoundParameterRaw> set[5],
                     const std::unordered_map<std::string, CtabConstant>& vsConsts,
                     const std::unordered_map<std::string, CtabConstant>& psConsts,
                     bool isStmShader,
                     bool isOgShader,
                     bool isBmShader,
                     bool isSmShader,
                     bool isWaterShader,
                     bool isRoadShader,
                     bool isInstanceSet,
                     std::vector<DirectOp>& outDirectOps,
                     std::vector<DirectOp>& outFallbackOps,
                     uint32_t& directCount,
                     uint32_t& fallbackCount) {
    // Shipped application order: 0 (material), 1 (object), 2 (constants), 4 (lightArray), 3 (lighting)
    static constexpr uint8_t kOrder[5] = {0, 1, 2, 4, 3};
    ID3DXEffect* effect = self->effect;
    D3DXHANDLE tech = self->activeTechnique;
    const bool isMeshShader = isStmShader || isOgShader || isBmShader || isSmShader;

    for (int oi = 0; oi < 5; ++oi) {
        const uint8_t bIdx = kOrder[oi];
        const VC71Vector<RaBoundParameterRaw>& vec = set[bIdx];
        const size_t n = vec.size();
        if (n == 0) continue;

        void* block = getEntryBlock(entry, bIdx);
        if (!block) return false;
        auto* hdr = reinterpret_cast<const ParamBlockHeader*>(block);
        if (!hdr->registry || !hdr->registry->first) return false;
        const int32_t* offsets = hdr->registry->first;
        const size_t offCount = hdr->registry->size();
        const uint8_t* blockBytes = static_cast<const uint8_t*>(block);

        for (size_t i = 0; i < n; ++i) {
            const RaBoundParameterRaw& bp = vec.first[i];
            if (!bp.handle) continue;

            // Skip parameters unused by this technique!
            if (!effect->IsParameterUsed(bp.handle, tech)) {
                ++g_statDeadParamsSkipped;
                continue;
            }

            if (bp.offset < 0 || static_cast<size_t>(bp.offset) >= offCount) return false;
            const int32_t byteOff = offsets[bp.offset];
            if (byteOff < 0) return false;

            void* holderVtbl = *reinterpret_cast<void* const*>(blockBytes + byteOff);
            HolderKind kind = classifyHolderVtbl(holderVtbl);
            const char* rawName = bp.desc.Name;

            DirectOp op{};
            op.blockIdx = bIdx;
            op.kind = kind;
            op.byteOffset = static_cast<uint32_t>(byteOff);
            op.vsReg = -1;
            op.psReg = -1;
            op.psReg2 = -1;
            op.samplerStage = -1;
            op.dedupTag = 0;
            op.fallbackHandle = bp.handle;
            if (rawName && rawName[0]) {
                std::strncpy(op.debugName, rawName, sizeof(op.debugName) - 1);
                op.debugName[sizeof(op.debugName) - 1] = '\0';
            } else {
                op.debugName[0] = '\0';
            }

            bool resolved = false;
            bool resolvedPreDrawRs = false;
            if (kind != HolderKind::Unknown && rawName && rawName[0]) {
                std::string lname = lowerAscii(rawName);

                // 0. Technique pass render-state bindings (AlphaTest, AlphaTestRef, AlphaBlendEnable, DepthWrite)
                //    Verified in retail RaShaderBM.fx, RaShaderSM.fx, RaShaderSTM.fx, RaShaderTrunkSTMDetail.fx.
                //    Must NOT exist in VS/PS CTAB (purely pass render state -> StateManager::SetRenderState).
                if (isMeshShader &&
                    vsConsts.find(lname) == vsConsts.end() &&
                    psConsts.find(lname) == psConsts.end()) {
                    if (kind == HolderKind::Bool && lname == "alphatest") {
                        op.kind = HolderKind::RenderStateBool;
                        op.rsSlot = 0;
                        op.rsD3dState = 15; // D3DRS_ALPHATESTENABLE
                        resolvedPreDrawRs = true;
                    } else if ((isBmShader || isSmShader) && kind == HolderKind::Int && lname == "alphatestref") {
                        op.kind = HolderKind::RenderStateInt;
                        op.rsSlot = 1;
                        op.rsD3dState = 24; // D3DRS_ALPHAREF
                        resolvedPreDrawRs = true;
                    } else if (isBmShader && kind == HolderKind::Bool && lname == "alphablendenable") {
                        op.kind = HolderKind::RenderStateBool;
                        op.rsSlot = 2;
                        op.rsD3dState = 27; // D3DRS_ALPHABLENDENABLE
                        resolvedPreDrawRs = true;
                    } else if (isBmShader && kind == HolderKind::Bool && lname == "depthwrite") {
                        op.kind = HolderKind::RenderStateBool;
                        op.rsSlot = 3;
                        op.rsD3dState = 14; // D3DRS_ZWRITEENABLE
                        resolvedPreDrawRs = true;
                    }
                }

                // Strictly allowlist verified preshader-free direct bindings:
                // - Mat4 on all shaders (World, WorldViewProjection, ShadowProjMat, etc.)
                // - MatrixPointerArray on RaShaderSM (MatBones) & RaShaderBM (GeomBones)
                // - LightMapOffset (Vec4), Transparency (FloatSplat/Vec4), LightMap (Texture), Lights (Light[1])
                //   on RaShaderSTM (verified preshader-free in retail RaShaderSTM.fx).
                // - OverGrowthAmbient (Vec4), Transparency (FloatSplat/Vec4), Lights (Light[1]), WindSpeed (Float)
                //   on OverGrowth shaders (leaf/leafog/trunkog/trunkstmbase/trunkstmdetail).
                // - HemiMapSkyColor (Vec4), HeightOverTerrain (Float), InvHemiHeightScale (Float), StaticGloss (Float/Vec4),
                //   Reflectivity (Float), Lights (Light[1]), Transparency (FloatSplat/Vec4), ObjectSpaceCamPos (Vec4)
                //   on RaShaderBM & RaShaderSM.
                // - Template textures (DiffuseMap/DetailMap/NormalMap/DirtMap/CrackMap/CrackNormalMap/GIMap/CubeMap)
                //   and unpack constants (PosUnpack/NormalUnpack/TexUnpack) on STM/OG/BM/SM shaders.
                if (!resolvedPreDrawRs && (isMeshShader || isWaterShader || isRoadShader) &&
                    (kind == HolderKind::Texture || kind == HolderKind::EngineTexture)) {
                    const char* sampName = nullptr;
                    if (isWaterShader) {
                        if (lname == "lightmap") sampName = "samplelightmap";
                        else if (lname == "cubemap") sampName = "samplecubemap";
                        else if (lname == "watermap") sampName = "samplewatermap";
                        else if (lname == "watermapframe0") sampName = "samplewatermap0";
                        else if (lname == "watermapframe1") sampName = "samplewatermap1";
                        else if (lname == "shadowmap") sampName = "sampleshadowmap";
                    } else if (isRoadShader) {
                        // Verified in retail RaShaderRoad.fx / RaShaderRoadDetail*.fx:
                        // InstanceParameters LightMap binds SampleAccumLightMap; TemplateParameters bind DiffuseMap/DetailMap.
                        if (isInstanceSet && lname == "lightmap") sampName = "sampleaccumlightmap";
                        else if (!isInstanceSet) {
                            if (lname == "diffusemap") sampName = "samplediffusemap";
                            else if (lname == "detailmap") sampName = "sampledetailmap";
                        }
                    } else if (isInstanceSet && isStmShader && kind == HolderKind::Texture && lname == "lightmap") {
                        sampName = "samplelightmap";
                    } else if (!isInstanceSet) {
                        if (lname == "diffusemap") sampName = "samplediffusemap";
                        else if (lname == "detailmap") sampName = "sampledetailmap";
                        else if (lname == "normalmap") sampName = "samplenormalmap";
                        else if (lname == "dirtmap") sampName = "sampledirtmap";
                        else if (lname == "crackmap") sampName = "samplecrackmap";
                        else if (lname == "cracknormalmap") sampName = "samplecracknormalmap";
                        else if (lname == "gimap") sampName = "samplegimap";
                        else if (lname == "cubemap") sampName = "samplecubemap";
                    }
                    if (sampName) {
                        auto itSamp = psConsts.find(sampName);
                        if (itSamp != psConsts.end() && itSamp->second.regSet == 3 && itSamp->second.regIndex < 16) {
                            op.samplerStage = static_cast<int16_t>(itSamp->second.regIndex);
                            resolved = true;
                        }
                    }
                } else if (!resolvedPreDrawRs && (isMeshShader || isWaterShader) && isInstanceSet &&
                           kind == HolderKind::LightRecordPtr && lname == "lights") {
                    // Verified in retail RaShaderSTM.fx, RaShaderBM.fx, RaShaderSM.fx & OverGrowth shaders:
                    //   struct Light { float3 pos; float3 dir; float4 color; float4 specularColor; float attenuation; };
                    auto checkLightStruct = [](const CtabConstant& c) -> bool {
                        return c.regSet == 2 && c.exclusive && c.klass == 5 &&
                               c.elements <= 1 && c.regCount >= 1 && c.regCount <= 5 &&
                               c.memberDebug == "pos(1x3),dir(1x3),color(1x4),specularColor(1x4),attenuation(1x1)";
                    };
                    bool okL = true;
                    bool foundL = false;
                    auto itVs = vsConsts.find("lights");
                    if (itVs != vsConsts.end()) {
                        if (!checkLightStruct(itVs->second)) {
                            okL = false;
                        } else {
                            op.vsReg = static_cast<int16_t>(itVs->second.regIndex);
                            op.vsCount = itVs->second.regCount;
                            foundL = true;
                        }
                    }
                    auto itPs = psConsts.find("lights");
                    if (okL && itPs != psConsts.end()) {
                        if (!checkLightStruct(itPs->second)) {
                            okL = false;
                        } else {
                            op.psReg = static_cast<int16_t>(itPs->second.regIndex);
                            op.psCount = itPs->second.regCount;
                            foundL = true;
                        }
                    }
                    if (okL && foundL) {
                        resolved = true;
                    }
                } else if (!resolvedPreDrawRs && isInstanceSet && kind == HolderKind::MatrixPointerArray &&
                           ((isSmShader && lname == "matbones") || (isBmShader && lname == "geombones"))) {
                    auto checkBoneArray = [](const CtabConstant& c, uint8_t& outTranspose, uint8_t& outRegsPerMat) -> bool {
                        if (c.regSet != 2 || !c.exclusive) return false;
                        if (c.klass != 2 && c.klass != 3) return false;
                        if (c.rows != 4 || (c.cols != 3 && c.cols != 4)) return false;
                        if (c.elements > 26) return false;
                        const uint8_t rpm = static_cast<uint8_t>((c.klass == 3) ? c.cols : c.rows);
                        const uint32_t maxElems = (c.elements > 0) ? c.elements : 1u;
                        if (c.regCount == 0 || c.regCount > maxElems * rpm) return false;
                        outTranspose = (c.klass == 3) ? 1u : 0u;
                        outRegsPerMat = rpm;
                        return true;
                    };
                    bool okB = true;
                    bool foundB = false;
                    auto itVs = vsConsts.find(lname);
                    if (itVs != vsConsts.end()) {
                        if (!checkBoneArray(itVs->second, op.vsTranspose, op.vsRegsPerMat)) {
                            okB = false;
                        } else {
                            op.vsReg = static_cast<int16_t>(itVs->second.regIndex);
                            op.vsCount = itVs->second.regCount;
                            foundB = true;
                        }
                    }
                    auto itPs = psConsts.find(lname);
                    if (okB && itPs != psConsts.end()) {
                        if (!checkBoneArray(itPs->second, op.psTranspose, op.psRegsPerMat)) {
                            okB = false;
                        } else {
                            op.psReg = static_cast<int16_t>(itPs->second.regIndex);
                            op.psCount = itPs->second.regCount;
                            foundB = true;
                        }
                    }
                    if (okB && foundB) {
                        resolved = true;
                    }
                } else if (!resolvedPreDrawRs && isBmShader && isInstanceSet &&
                           kind == HolderKind::Bytes && lname == "userdata") {
                    auto checkUserData = [](const CtabConstant& c) -> bool {
                        return c.regSet == 2 && c.exclusive && c.klass == 5 &&
                               c.structMembers == 1 && c.regCount == 28 &&
                               c.memberRows == 4 && c.memberCols == 4;
                    };
                    bool okU = true;
                    bool foundU = false;
                    auto itVs = vsConsts.find("userdata");
                    if (itVs != vsConsts.end()) {
                        if (!checkUserData(itVs->second)) {
                            okU = false;
                        } else {
                            op.vsReg = static_cast<int16_t>(itVs->second.regIndex);
                            op.vsCount = itVs->second.regCount;
                            op.vsTranspose = (itVs->second.memberKlass == 3u) ? 1u : 0u;
                            foundU = true;
                        }
                    }
                    auto itPs = psConsts.find("userdata");
                    if (okU && itPs != psConsts.end()) {
                        if (!checkUserData(itPs->second)) {
                            okU = false;
                        } else {
                            op.psReg = static_cast<int16_t>(itPs->second.regIndex);
                            op.psCount = itPs->second.regCount;
                            op.psTranspose = (itPs->second.memberKlass == 3u) ? 1u : 0u;
                            foundU = true;
                        }
                    }
                    if (okU && foundU) {
                        resolved = true;
                    }
                } else if (!resolvedPreDrawRs) {
                    const bool isAllowlistedFloat =
                        (kind == HolderKind::Mat4) ||
                        (isStmShader && isInstanceSet && kind == HolderKind::Vec4 && lname == "lightmapoffset") ||
                        (isOgShader  && isInstanceSet && kind == HolderKind::Vec4 && (lname == "overgrowthambient" || lname == "objectspacecampos")) ||
                        ((isBmShader || isSmShader) && isInstanceSet && kind == HolderKind::Vec4 && (lname == "hemimapskycolor" || lname == "objectspacecampos")) ||
                        ((isBmShader || isSmShader) && isInstanceSet && kind == HolderKind::Float && lname == "heightoverterrain") ||
                        (isMeshShader && isInstanceSet && (kind == HolderKind::FloatSplat || kind == HolderKind::Vec4) && lname == "transparency") ||
                        (isOgShader  && isInstanceSet && kind == HolderKind::Float && lname == "windspeed") ||
                        (isMeshShader && !isInstanceSet && kind == HolderKind::Vec4 && lname == "posunpack") ||
                        (isMeshShader && !isInstanceSet && kind == HolderKind::Vec2 && lname == "normalunpack") ||
                        (isMeshShader && !isInstanceSet && (kind == HolderKind::Float || kind == HolderKind::FloatSplat) && lname == "texunpack") ||
                        (isRoadShader && isInstanceSet && kind == HolderKind::Vec4 && lname == "posunpack") ||
                        (isRoadShader && isInstanceSet && (kind == HolderKind::Float || kind == HolderKind::FloatSplat) && lname == "texunpack") ||
                        (isBmShader  && !isInstanceSet && kind == HolderKind::Float && lname == "invhemiheightscale") ||
                        ((isBmShader || isSmShader) && !isInstanceSet && (kind == HolderKind::Float || kind == HolderKind::FloatSplat || kind == HolderKind::Vec4) && lname == "staticgloss") ||
                        ((isBmShader || isSmShader) && !isInstanceSet && kind == HolderKind::Float && lname == "reflectivity") ||
                        (isWaterShader && (kind == HolderKind::Vec4 || kind == HolderKind::Vec3) &&
                         (lname == "lightmapoffset" || lname == "specularcolor" || lname == "pointcolor" ||
                          lname == "watercolor" || lname == "waterscroll" || lname == "worldspacecampos")) ||
                        (isWaterShader && (kind == HolderKind::Float || kind == HolderKind::FloatSplat) &&
                         (lname == "specularpower" || lname == "watercycletime" || lname == "waterheight"));

                    if (isAllowlistedFloat) {
                        bool okReg = true;
                        bool foundAny = false;
                        auto checkConst = [&](const CtabConstant& c) -> bool {
                            if (c.regSet != 2 || !c.exclusive) return false;
                            if (kind == HolderKind::Mat4) {
                                return (c.klass == 2 || c.klass == 3) && c.regCount <= 4;
                            }
                            if (kind == HolderKind::Vec2) {
                                return c.klass == 1 && c.rows == 1 && c.cols == 2 && c.regCount == 1;
                            }
                            if (kind == HolderKind::Float) {
                                return (c.klass == 0 || c.klass == 1) && c.rows == 1 && (c.cols == 1 || c.cols == 4) && c.regCount == 1;
                            }
                            if (kind == HolderKind::FloatSplat) {
                                return (c.klass == 0 || c.klass == 1) && c.rows == 1 && (c.cols == 1 || c.cols == 4) && c.regCount == 1;
                            }
                            return (c.klass == 1 && c.rows == 1 && (c.cols == 3 || c.cols == 4) && c.regCount == 1);
                        };
                        auto itVs = vsConsts.find(lname);
                        if (itVs != vsConsts.end()) {
                            const auto& c = itVs->second;
                            if (!checkConst(c)) {
                                okReg = false;
                            } else {
                                op.vsReg = static_cast<int16_t>(c.regIndex);
                                op.vsCount = c.regCount;
                                op.vsTranspose = (c.klass == 3) ? 1u : 0u;
                                foundAny = true;
                            }
                        }
                        auto itPs = psConsts.find(lname);
                        if (okReg && itPs != psConsts.end()) {
                            const auto& c = itPs->second;
                            if (!checkConst(c)) {
                                okReg = false;
                            } else {
                                op.psReg = static_cast<int16_t>(c.regIndex);
                                op.psCount = c.regCount;
                                op.psTranspose = (c.klass == 3) ? 1u : 0u;
                                foundAny = true;
                            }
                        }
                        if (okReg && foundAny) {
                            if (lname == "lightmapoffset") op.dedupTag = 1;
                            else if (lname == "transparency") op.dedupTag = 2;
                            else if (lname == "overgrowthambient") op.dedupTag = 3;
                            else if (lname == "posunpack") op.dedupTag = 4;
                            else if (lname == "normalunpack") op.dedupTag = 5;
                            else if (lname == "texunpack") op.dedupTag = 6;
                            else if (lname == "windspeed") op.dedupTag = 7;
                            else if (lname == "hemimapskycolor") op.dedupTag = 8;
                            else if (lname == "heightoverterrain") op.dedupTag = 9;
                            else if (lname == "invhemiheightscale") op.dedupTag = 10;
                            else if (lname == "staticgloss") op.dedupTag = 11;
                            resolved = true;
                        }
                    }
                }
            }

            if (resolvedPreDrawRs) {
                // Direct StateManager::SetRenderState runs before preDrawApply (and before applyTransparentPassStates)
                ++directCount;
                outFallbackOps.push_back(op);
            } else if (resolved) {
                ++directCount;
                outDirectOps.push_back(op);
            } else {
                op.kind = HolderKind::EffectFallback;
                ++fallbackCount;
                outFallbackOps.push_back(op);
            }
        }
    }
    return true;
}

void parseLiveShaderCtab(IDirect3DDevice9* dev,
                         std::unordered_map<std::string, CtabConstant>& vsConsts,
                         std::unordered_map<std::string, CtabConstant>& psConsts,
                         bool& vsHasPres,
                         bool& psHasPres,
                         uint32_t* outVsVer = nullptr,
                         uint32_t* outPsVer = nullptr) {
    vsHasPres = false;
    psHasPres = false;
    if (outVsVer) *outVsVer = 0;
    if (outPsVer) *outPsVer = 0;
    // CRITICAL: ID3DXEffect::BeginPass(0) routes SetVertexShader/SetPixelShader through
    // StateManager's deferred mirror (+0x1E80 / +0x1E88), so the D3D9 device STILL holds the
    // PREVIOUS shader until StateManager::preDrawApply() runs! Read StateManager's mirror first!
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    bool releaseVs = false;
    bool releasePs = false;
    if (g_stateManagerPtr && *g_stateManagerPtr) {
        auto* smBase = static_cast<uint8_t*>(*g_stateManagerPtr);
        vs = *reinterpret_cast<IDirect3DVertexShader9**>(smBase + 0x1E80);
        ps = *reinterpret_cast<IDirect3DPixelShader9**>(smBase + 0x1E88);
    }
    if (!vs && SUCCEEDED(dev->GetVertexShader(&vs)) && vs) releaseVs = true;
    if (!ps && SUCCEEDED(dev->GetPixelShader(&ps)) && ps) releasePs = true;

    if (vs) {
        UINT sz = 0;
        if (SUCCEEDED(vs->GetFunction(nullptr, &sz)) && sz >= 16 && sz <= 256 * 1024) {
            std::vector<DWORD> buf((sz + 3) / 4);
            if (SUCCEEDED(vs->GetFunction(buf.data(), &sz))) {
                if (outVsVer) *outVsVer = buf[0];
                parseShaderCtab(buf.data(), buf.size(), vsConsts, vsHasPres);
            }
        }
        if (releaseVs) vs->Release();
    }
    if (ps) {
        UINT sz = 0;
        if (SUCCEEDED(ps->GetFunction(nullptr, &sz)) && sz >= 16 && sz <= 256 * 1024) {
            std::vector<DWORD> buf((sz + 3) / 4);
            if (SUCCEEDED(ps->GetFunction(buf.data(), &sz))) {
                if (outPsVer) *outPsVer = buf[0];
                parseShaderCtab(buf.data(), buf.size(), psConsts, psHasPres);
            }
        }
        if (releasePs) ps->Release();
    }
}

bool g_optInstancing = false;
bool g_instCapsChecked = false;
bool g_instCapsOk = false;
InstDeclCache g_instDeclCache;
InstanceBufferRing g_instVbRing;
uint64_t g_statInstShadersBuilt = 0;
uint64_t g_statInstShadersFailed = 0;
uint64_t g_statInstBatches = 0;
uint64_t g_statInstInstances = 0;
uint64_t g_statInstDrawsSaved = 0;
uint64_t g_statInstFallbacks = 0;

struct InstSortEntry {
    uint64_t key;
    uint32_t origIdx;
    RenderQueueEntryRaw* e;
};
struct InstBucketRange {
    uint32_t start = 0;
    uint32_t count = 0;
    bool eligible = false;
};
std::vector<InstSortEntry> g_instBucketBuf;
std::vector<InstBucketRange> g_instBucketRanges;

void buildInstancingPlan(PassPlan& plan,
                         const std::string& shaderName,
                         bool isStmShader,
                         uint32_t vsVer) {
    plan.instEligible = false;
    if (!g_optInstancing || !plan.canBypass || vsVer != 0xFFFE0300u) return;
    if (!plan.instanceFallbackOps.empty() && !plan.instanceFallbackOnlyRs) return;
    if (plan.hasConstBytesOp) return;

    const bool isPointLight = (shaderName.find("pointlight") != std::string::npos);
    const bool isShadowed   = (shaderName.find("shadow") != std::string::npos);
    if (isPointLight || isShadowed) return;

    const bool isLeaf  = (shaderName == "leaf");
    const bool isTrunk = (shaderName == "trunkstmdetail" || shaderName == "trunkstmbase");
    if (!isStmShader && !isLeaf && !isTrunk) return;

    plan.instIsLeaf = isLeaf;
    plan.instVsSources.clear();
    plan.instBatchSharedOps.clear();
    plan.instStmPsFixup = InstStmWorldPsFixup{};

    bool hasWorldPs = false;
    bool hasLightsPs = false;

    auto addMatVsRegs = [&](uint8_t blk, uint32_t byteOff, int16_t vsReg, uint16_t vsCnt, uint8_t vsTrans) {
        for (uint16_t r = 0; r < vsCnt; ++r) {
            InstVsRegSource src{};
            src.vsReg = static_cast<uint16_t>(vsReg + r);
            src.kind = vsTrans ? InstPackKind::Mat4RowT : InstPackKind::Mat4RowRaw;
            src.blockIdx = blk;
            src.rowIdx = static_cast<uint8_t>(r);
            src.transpose = vsTrans;
            src.matCount = static_cast<uint8_t>(vsCnt);
            src.byteOffset = byteOff;
            plan.instVsSources.push_back(src);
        }
    };

    for (const DirectOp& op : plan.directConstOps) {
        switch (op.kind) {
        case HolderKind::FusedMat4Pair: {
            if (op.vsReg < 0 || op.vsCount == 0 || op.vsCount2 == 0) return;
            addMatVsRegs(op.blockIdx, op.byteOffset, op.vsReg, op.vsCount, op.vsTranspose);
            addMatVsRegs(op.blockIdx2, op.byteOffset2,
                         static_cast<int16_t>(op.vsReg + op.vsCount), op.vsCount2, op.vsTranspose2);
            if (op.psReg >= 0) {
                if (!isStmShader || hasWorldPs || op.psCount < 3 || op.psCount > 4) return;
                hasWorldPs = true;
                plan.instStmPsFixup.worldBlockIdx = op.blockIdx;
                plan.instStmPsFixup.worldByteOffset = op.byteOffset;
                plan.instStmPsFixup.worldPsReg = op.psReg;
                plan.instStmPsFixup.worldPsCount = op.psCount;
                plan.instStmPsFixup.worldPsTranspose = op.psTranspose;
            }
            if (op.psReg2 >= 0) {
                if (!isStmShader || hasWorldPs || op.psCount2 < 3 || op.psCount2 > 4) return;
                hasWorldPs = true;
                plan.instStmPsFixup.worldBlockIdx = op.blockIdx2;
                plan.instStmPsFixup.worldByteOffset = op.byteOffset2;
                plan.instStmPsFixup.worldPsReg = op.psReg2;
                plan.instStmPsFixup.worldPsCount = op.psCount2;
                plan.instStmPsFixup.worldPsTranspose = op.psTranspose2;
            }
            break;
        }
        case HolderKind::Mat4: {
            if (op.vsReg >= 0 && op.vsCount > 0) {
                addMatVsRegs(op.blockIdx, op.byteOffset, op.vsReg, op.vsCount, op.vsTranspose);
            }
            if (op.psReg >= 0) {
                if (!isStmShader || hasWorldPs || op.psCount < 3 || op.psCount > 4) return;
                hasWorldPs = true;
                plan.instStmPsFixup.worldBlockIdx = op.blockIdx;
                plan.instStmPsFixup.worldByteOffset = op.byteOffset;
                plan.instStmPsFixup.worldPsReg = op.psReg;
                plan.instStmPsFixup.worldPsCount = op.psCount;
                plan.instStmPsFixup.worldPsTranspose = op.psTranspose;
            }
            break;
        }
        case HolderKind::Vec4: {
            if (op.vsReg >= 0 && op.psReg < 0) {
                InstVsRegSource src{};
                src.vsReg = static_cast<uint16_t>(op.vsReg);
                src.kind = InstPackKind::Vec4;
                src.blockIdx = op.blockIdx;
                src.byteOffset = op.byteOffset;
                plan.instVsSources.push_back(src);
            } else if (op.vsReg < 0 && op.psReg >= 0) {
                plan.instBatchSharedOps.push_back(op);
            } else {
                return;
            }
            break;
        }
        case HolderKind::Float:
        case HolderKind::FloatSplat: {
            if (op.vsReg >= 0 && op.psReg < 0) {
                InstVsRegSource src{};
                src.vsReg = static_cast<uint16_t>(op.vsReg);
                src.kind = InstPackKind::FloatSplat;
                src.blockIdx = op.blockIdx;
                src.byteOffset = op.byteOffset;
                plan.instVsSources.push_back(src);
            } else if (op.vsReg < 0 && op.psReg >= 0) {
                plan.instBatchSharedOps.push_back(op);
            } else {
                return;
            }
            break;
        }
        case HolderKind::LightRecordPtr: {
            if (op.vsReg >= 0) {
                if (op.vsCount >= 1) {
                    InstVsRegSource s{};
                    s.vsReg = static_cast<uint16_t>(op.vsReg + 0);
                    s.kind = InstPackKind::LightPos;
                    s.blockIdx = op.blockIdx;
                    s.byteOffset = op.byteOffset;
                    plan.instVsSources.push_back(s);
                }
                if (op.vsCount >= 2) {
                    InstVsRegSource s{};
                    s.vsReg = static_cast<uint16_t>(op.vsReg + 1);
                    s.kind = InstPackKind::LightDir;
                    s.blockIdx = op.blockIdx;
                    s.byteOffset = op.byteOffset;
                    plan.instVsSources.push_back(s);
                }
                if (op.vsCount >= 3) {
                    InstVsRegSource s{};
                    s.vsReg = static_cast<uint16_t>(op.vsReg + 2);
                    s.kind = InstPackKind::LightColor;
                    s.blockIdx = op.blockIdx;
                    s.byteOffset = op.byteOffset;
                    plan.instVsSources.push_back(s);
                }
            }
            if (op.psReg >= 0) {
                if (isStmShader) {
                    if (hasLightsPs || op.psCount < 3 || op.psCount > 5) return;
                    hasLightsPs = true;
                    plan.instStmPsFixup.lightsBlockIdx = op.blockIdx;
                    plan.instStmPsFixup.lightsByteOffset = op.byteOffset;
                    plan.instStmPsFixup.lightsPsReg = op.psReg;
                    plan.instStmPsFixup.lightsPsCount = op.psCount;
                } else if (isLeaf) {
                    // Non-pointlight PS_Leaf only reads Lights[0].color (c2), never object-space pos/dir.
                    plan.instBatchSharedOps.push_back(op);
                } else {
                    return;
                }
            }
            break;
        }
        case HolderKind::Texture:
        case HolderKind::EngineTexture: {
            plan.instBatchSharedOps.push_back(op);
            break;
        }
        default:
            return;
        }
    }

    if (hasWorldPs != hasLightsPs) return;
    if (hasWorldPs) {
        plan.instStmPsFixup.active = true;
    }
    if (plan.instVsSources.empty() || plan.instVsSources.size() > 12) return;
    plan.instEligible = true;
}

bool ensureInstancedProgram(const PassPlan* plan,
                            IDirect3DDevice9* dev,
                            IDirect3DVertexShader9* origVs) {
    if (plan->instProg.attempted) {
        return plan->instProg.valid && plan->instProg.origVs == origVs;
    }
    if (!g_instCapsChecked) {
        g_instCapsChecked = true;
        D3DCAPS9 caps{};
        if (SUCCEEDED(dev->GetDeviceCaps(&caps))) {
            g_instCapsOk = ((caps.VertexShaderVersion & 0xFFFFu) >= 0x0300u);
        }
    }
    if (!g_instCapsOk) {
        plan->instProg.attempted = true;
        return false;
    }

    uint16_t cand[16];
    const size_t nCand = std::min<size_t>(plan->instVsSources.size(), 16u);
    for (size_t i = 0; i < nCand; ++i) cand[i] = plan->instVsSources[i].vsReg;

    if (!buildInstancedVs(dev, origVs, cand, nCand, plan->instProg)) {
        ++g_statInstShadersFailed;
        return false;
    }

    // Compile coalesced SSE2 pack steps matching plan->instProg.slots
    plan->instPackSteps.clear();
    const auto& slots = plan->instProg.slots;
    const size_t nSlots = slots.size();

    auto findSrc = [&](uint16_t vsReg) -> const InstVsRegSource* {
        for (const auto& s : plan->instVsSources) {
            if (s.vsReg == vsReg) return &s;
        }
        return nullptr;
    };

    size_t k = 0;
    while (k < nSlots) {
        const InstVsRegSource* s0 = findSrc(slots[k].vsReg);
        if (!s0) {
            plan->instProg.release();
            plan->instProg.attempted = true;
            ++g_statInstShadersFailed;
            return false;
        }
        // Coalesce contiguous 3- or 4-row Mat4 reads into one SSE2 transpose/copy step
        if ((s0->kind == InstPackKind::Mat4RowT || s0->kind == InstPackKind::Mat4RowRaw) &&
            s0->rowIdx == 0 && (s0->matCount == 3 || s0->matCount == 4) &&
            k + s0->matCount <= nSlots) {
            bool contiguous = true;
            for (uint8_t r = 1; r < s0->matCount; ++r) {
                const InstVsRegSource* sr = findSrc(slots[k + r].vsReg);
                if (!sr || sr->kind != s0->kind || sr->blockIdx != s0->blockIdx ||
                    sr->byteOffset != s0->byteOffset || sr->rowIdx != r) {
                    contiguous = false;
                    break;
                }
            }
            if (contiguous) {
                InstPackStep st{};
                if (s0->kind == InstPackKind::Mat4RowT) {
                    st.kind = (s0->matCount == 4) ? InstPackKind::Mat4T4 : InstPackKind::Mat4T3;
                } else {
                    st.kind = (s0->matCount == 4) ? InstPackKind::Mat4Raw4 : InstPackKind::Mat4Raw3;
                }
                st.blockIdx = s0->blockIdx;
                st.byteOffset = s0->byteOffset;
                st.dstFloats = static_cast<uint16_t>(k * 4u);
                plan->instPackSteps.push_back(st);
                k += s0->matCount;
                continue;
            }
        }
        InstPackStep st{};
        st.kind = s0->kind;
        st.blockIdx = s0->blockIdx;
        st.rowIdx = s0->rowIdx;
        st.byteOffset = s0->byteOffset;
        st.dstFloats = static_cast<uint16_t>(k * 4u);
        plan->instPackSteps.push_back(st);
        ++k;
    }

    ++g_statInstShadersBuilt;
    return true;
}

inline void transpose4x4(const float src[16], float dst[16]);
inline void transpose4x3(const float src[16], float dst[12]);
void executeDirectOps(IDirect3DDevice9* dev,
                      ID3DXEffect* effect,
                      RenderQueueEntryRaw* entry,
                      const std::vector<DirectOp>& ops,
                      bool hasBytesOp);

inline uint64_t fastMixU64(uint64_t h, uint64_t v) {
    h ^= v;
    h *= 11400714819323198485ULL;
    return h ^ (h >> 33);
}

inline uint64_t computeInstBatchKey(const PassPlan* plan,
                                    RenderQueueEntryRaw* e,
                                    uint8_t* globalConstBlk) {
    uint64_t h = 0x9E3779B97F4A7C15ULL;
    uint8_t* const blocks[5] = {
        static_cast<uint8_t*>(e->materialParameters),
        static_cast<uint8_t*>(e->objectParameters),
        globalConstBlk,
        e->lighting,
        e->lightArray
    };

    for (const DirectOp& op : plan->instanceFallbackOps) {
        uint8_t* blk = blocks[op.blockIdx];
        if (!blk) continue;
        const uint8_t* payload = blk + op.byteOffset + 4;
        uint64_t v = (op.kind == HolderKind::RenderStateBool)
            ? ((*payload != 0) ? 1ULL : 0ULL)
            : static_cast<uint32_t>(*reinterpret_cast<const int32_t*>(payload));
        h = fastMixU64(h, (static_cast<uint64_t>(op.rsD3dState) << 32) | v);
    }

    for (const DirectOp& op : plan->instBatchSharedOps) {
        uint8_t* blk = blocks[op.blockIdx];
        if (!blk) continue;
        const uint8_t* payload = blk + op.byteOffset + 4;
        switch (op.kind) {
        case HolderKind::Texture: {
            void* tex = *reinterpret_cast<void* const*>(payload);
            h = fastMixU64(h, reinterpret_cast<uintptr_t>(tex));
            break;
        }
        case HolderKind::EngineTexture: {
            const uint8_t* engTex = *reinterpret_cast<const uint8_t* const*>(payload);
            void* tex = engTex ? *reinterpret_cast<void* const*>(engTex + 0x08) : nullptr;
            h = fastMixU64(h, reinterpret_cast<uintptr_t>(tex));
            break;
        }
        case HolderKind::Vec4: {
            uint64_t lo, hi;
            std::memcpy(&lo, payload, 8);
            std::memcpy(&hi, payload + 8, 8);
            h = fastMixU64(fastMixU64(h, lo), hi);
            break;
        }
        case HolderKind::Float:
        case HolderKind::FloatSplat: {
            uint32_t v;
            std::memcpy(&v, payload, 4);
            h = fastMixU64(h, v);
            break;
        }
        case HolderKind::LightRecordPtr: {
            const float* f = *reinterpret_cast<const float* const*>(payload);
            if (f) {
                uint64_t lo, hi;
                std::memcpy(&lo, f + 6, 8);
                std::memcpy(&hi, f + 8, 8);
                h = fastMixU64(fastMixU64(h, lo), hi);
            } else {
                h = fastMixU64(h, 0ULL);
            }
            break;
        }
        default:
            break;
        }
    }

    if (plan->instStmPsFixup.active) {
        uint8_t* blk = blocks[plan->instStmPsFixup.lightsBlockIdx];
        if (blk) {
            const float* f = *reinterpret_cast<const float* const*>(blk + plan->instStmPsFixup.lightsByteOffset + 4);
            if (f) {
                uint64_t lo, hi;
                std::memcpy(&lo, f + 6, 8);
                std::memcpy(&hi, f + 8, 8);
                h = fastMixU64(fastMixU64(h, lo), hi);
            } else {
                h = fastMixU64(h, 0ULL);
            }
        }
    }
    return h;
}

inline void uploadInstBatchSharedState(IDirect3DDevice9* dev,
                                       ID3DXEffect* eff,
                                       const PassPlan* plan,
                                       RenderQueueEntryRaw* e,
                                       bool& ioWorldPsUploaded,
                                       bool& ioLightsPsUploaded,
                                       uint32_t ioLastSunColor[4]) {
    if (!plan->instBatchSharedOps.empty()) {
        executeDirectOps(dev, eff, e, plan->instBatchSharedOps, false);
    }
    if (plan->instStmPsFixup.active) {
        const auto& fx = plan->instStmPsFixup;
        if (!ioWorldPsUploaded) {
            alignas(16) static constexpr float kIdentity4x4[16] = {
                1.0f, 0.0f, 0.0f, 0.0f,
                0.0f, 1.0f, 0.0f, 0.0f,
                0.0f, 0.0f, 1.0f, 0.0f,
                0.0f, 0.0f, 0.0f, 1.0f
            };
            dev->SetPixelShaderConstantF(static_cast<UINT>(fx.worldPsReg), kIdentity4x4, fx.worldPsCount);
            ++g_statConstWrites;
            ioWorldPsUploaded = true;
        }

        uint8_t* const blocks[5] = {
            static_cast<uint8_t*>(e->materialParameters),
            static_cast<uint8_t*>(e->objectParameters),
            g_raShaderConstantsPtr ? static_cast<uint8_t*>(*g_raShaderConstantsPtr) : nullptr,
            e->lighting,
            e->lightArray
        };
        uint8_t* wBlk = blocks[fx.worldBlockIdx];
        uint8_t* lBlk = blocks[fx.lightsBlockIdx];
        if (wBlk && lBlk) {
            const float* f = *reinterpret_cast<const float* const*>(lBlk + fx.lightsByteOffset + 4);
            if (f) {
                const uint32_t* cb = reinterpret_cast<const uint32_t*>(f + 6);
                const bool sameColor = ioLightsPsUploaded &&
                    (((cb[0] ^ ioLastSunColor[0]) | (cb[1] ^ ioLastSunColor[1]) |
                      (cb[2] ^ ioLastSunColor[2]) | (cb[3] ^ ioLastSunColor[3])) == 0u);
                if (!sameColor) {
                    const float* m = reinterpret_cast<const float*>(wBlk + fx.worldByteOffset + 4);
                    const float dx = f[3], dy = f[4], dz = f[5];
                    float wx, wy, wz;
                    if (fx.worldPsTranspose) {
                        wx = dx * m[0] + dy * m[4] + dz * m[8];
                        wy = dx * m[1] + dy * m[5] + dz * m[9];
                        wz = dx * m[2] + dy * m[6] + dz * m[10];
                    } else {
                        wx = dx * m[0] + dy * m[1] + dz * m[2];
                        wy = dx * m[4] + dy * m[5] + dz * m[6];
                        wz = dx * m[8] + dy * m[9] + dz * m[10];
                    }
                    alignas(16) float lregs[5][4] = {};
                    lregs[1][0] = wx;   lregs[1][1] = wy;   lregs[1][2] = wz;   lregs[1][3] = 0.0f;
                    lregs[2][0] = f[6]; lregs[2][1] = f[7]; lregs[2][2] = f[8]; lregs[2][3] = f[9];
                    if (fx.lightsPsCount >= 4) {
                        lregs[3][0] = f[10]; lregs[3][1] = f[11]; lregs[3][2] = f[12]; lregs[3][3] = f[13];
                    }
                    if (fx.lightsPsCount >= 5) {
                        lregs[4][0] = f[14];
                    }
                    dev->SetPixelShaderConstantF(static_cast<UINT>(fx.lightsPsReg), &lregs[0][0], fx.lightsPsCount);
                    ++g_statConstWrites;
                    ioLastSunColor[0] = cb[0]; ioLastSunColor[1] = cb[1];
                    ioLastSunColor[2] = cb[2]; ioLastSunColor[3] = cb[3];
                    ioLightsPsUploaded = true;
                    g_lastDirectLightsRegs = 0; // Synthetic world-space sun dir
                } else {
                    ++g_statConstSkipped;
                }
            }
        }
    }
}

inline void packInstancesToVb(float* dstBase,
                              uint32_t strideFloats,
                              const std::vector<InstPackStep>& steps,
                              const InstSortEntry* entries,
                              uint32_t count) {
    const InstPackStep* stepArr = steps.data();
    const size_t nSteps = steps.size();
    uint8_t* const globalConstBlk = g_raShaderConstantsPtr ? static_cast<uint8_t*>(*g_raShaderConstantsPtr) : nullptr;

    for (uint32_t i = 0; i < count; ++i) {
        if (i + 2u < count) {
            RenderQueueEntryRaw* ne = entries[i + 2u].e;
            __builtin_prefetch(ne, 0, 1);
            if (ne->objectParameters) __builtin_prefetch(ne->objectParameters, 0, 1);
        }
        RenderQueueEntryRaw* e = entries[i].e;
        uint8_t* const blocks[5] = {
            static_cast<uint8_t*>(e->materialParameters),
            static_cast<uint8_t*>(e->objectParameters),
            globalConstBlk,
            e->lighting,
            e->lightArray
        };
        float* const out = dstBase + static_cast<size_t>(i) * strideFloats;

        for (size_t s = 0; s < nSteps; ++s) {
            const InstPackStep& st = stepArr[s];
            uint8_t* blk = blocks[st.blockIdx];
            float* dst = out + st.dstFloats;
            if (!blk) {
                size_t zeroBytes = 16;
                switch (st.kind) {
                case InstPackKind::Mat4T4:
                case InstPackKind::Mat4Raw4:
                    zeroBytes = 64;
                    break;
                case InstPackKind::Mat4T3:
                case InstPackKind::Mat4Raw3:
                    zeroBytes = 48;
                    break;
                default:
                    zeroBytes = 16;
                    break;
                }
                std::memset(dst, 0, zeroBytes);
                continue;
            }
            const uint8_t* payload = blk + st.byteOffset + 4;
            switch (st.kind) {
            case InstPackKind::Mat4T4: {
                transpose4x4(reinterpret_cast<const float*>(payload), dst);
                break;
            }
            case InstPackKind::Mat4T3: {
                transpose4x3(reinterpret_cast<const float*>(payload), dst);
                break;
            }
            case InstPackKind::Mat4Raw4: {
                const float* m = reinterpret_cast<const float*>(payload);
                _mm_storeu_ps(dst + 0,  _mm_loadu_ps(m + 0));
                _mm_storeu_ps(dst + 4,  _mm_loadu_ps(m + 4));
                _mm_storeu_ps(dst + 8,  _mm_loadu_ps(m + 8));
                _mm_storeu_ps(dst + 12, _mm_loadu_ps(m + 12));
                break;
            }
            case InstPackKind::Mat4Raw3: {
                const float* m = reinterpret_cast<const float*>(payload);
                _mm_storeu_ps(dst + 0, _mm_loadu_ps(m + 0));
                _mm_storeu_ps(dst + 4, _mm_loadu_ps(m + 4));
                _mm_storeu_ps(dst + 8, _mm_loadu_ps(m + 8));
                break;
            }
            case InstPackKind::Mat4RowT: {
                const float* m = reinterpret_cast<const float*>(payload);
                const uint8_t r = st.rowIdx;
                _mm_storeu_ps(dst, _mm_set_ps(m[r + 12], m[r + 8], m[r + 4], m[r]));
                break;
            }
            case InstPackKind::Mat4RowRaw: {
                const float* m = reinterpret_cast<const float*>(payload) + static_cast<size_t>(st.rowIdx) * 4u;
                _mm_storeu_ps(dst, _mm_loadu_ps(m));
                break;
            }
            case InstPackKind::Vec4: {
                _mm_storeu_ps(dst, _mm_loadu_ps(reinterpret_cast<const float*>(payload)));
                break;
            }
            case InstPackKind::FloatSplat: {
                const float v = *reinterpret_cast<const float*>(payload);
                _mm_storeu_ps(dst, _mm_set1_ps(v));
                break;
            }
            case InstPackKind::LightPos: {
                const float* f = *reinterpret_cast<const float* const*>(payload);
                _mm_storeu_ps(dst, f ? _mm_set_ps(0.0f, f[2], f[1], f[0]) : _mm_setzero_ps());
                break;
            }
            case InstPackKind::LightDir: {
                const float* f = *reinterpret_cast<const float* const*>(payload);
                _mm_storeu_ps(dst, f ? _mm_set_ps(0.0f, f[5], f[4], f[3]) : _mm_setzero_ps());
                break;
            }
            case InstPackKind::LightColor: {
                const float* f = *reinterpret_cast<const float* const*>(payload);
                _mm_storeu_ps(dst, f ? _mm_loadu_ps(f + 6) : _mm_setzero_ps());
                break;
            }
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Opt-in Hardware Instancing Sizing Probe (PR_OPTI_INST_PROBE=1)
// ---------------------------------------------------------------------------

bool g_instProbeEnabled = false;

struct InstProbeEntry {
    std::string shaderName;
    uint32_t vsVersion = 0;
    uint32_t psVersion = 0;
    std::string instOpSummary;
    bool vdeclSampled = false;
    uint32_t vdeclElems = 0;
    uint32_t vdeclTexMask = 0;
    uint32_t vdeclStreamsMask = 0;
    uint32_t varyingPsMask = 0;
    std::vector<std::string> psOpNames;

    // drawWalkNear (opaque, order-independent sub-grouping within each material bucket)
    uint64_t nearEntries = 0;
    uint64_t nearBuckets = 0;
    uint64_t nearTris = 0;
    uint64_t nearTierABatches = 0; // exact VS-only instancing (same tex, RS, clip, tail, AND PS consts)
    uint64_t nearTierASavedGe2 = 0;
    uint64_t nearTierASavedGe4 = 0;
    uint64_t nearTierBBatches = 0; // same tex, RS, clip, tail (ignoring PS const diffs)
    uint64_t nearTierBSavedGe2 = 0;
    uint64_t nearTierBSavedGe4 = 0;
    uint64_t nearTierCBatches = 0; // same clip, tail (ignoring both PS consts AND tex/LM splits)
    uint64_t nearClipEntries = 0;
    uint64_t nearTailEntries = 0;
    uint32_t nearMaxBucket = 0;
    uint32_t nearMaxTierA = 0;

    // drawWalkDefault (order-preserving contiguous runs within same shader+mat+matParams)
    uint64_t defEntries = 0;
    uint64_t defRuns = 0;
    uint64_t defTierARuns = 0;
    uint64_t defTierASavedGe2 = 0;
    uint64_t defTierASavedGe4 = 0;
    uint64_t defTierBRuns = 0;
    uint64_t defTierBSavedGe2 = 0;
    uint64_t defTierBSavedGe4 = 0;
};

std::unordered_map<std::string, InstProbeEntry> g_instProbeMap;
std::vector<uint64_t> g_probeKeysA;
std::vector<uint64_t> g_probeKeysB;
std::vector<uint64_t> g_probeKeysC;

inline uint64_t fnvMixBytes(uint64_t h, const void* ptr, size_t n) {
    const auto* p = static_cast<const uint8_t*>(ptr);
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

inline uint64_t fnvMixU64(uint64_t h, uint64_t v) {
    return fnvMixBytes(h, &v, sizeof(v));
}

void probeComputeEntryKeys(const PassPlan* plan,
                           RenderQueueEntryRaw* e,
                           uint64_t& outKeyA,
                           uint64_t& outKeyB,
                           uint64_t& outKeyC,
                           uint64_t* perPsHashes,
                           size_t maxPsHashes,
                           size_t& outPsCount) {
    constexpr uint64_t kBasis = 14695981039346656037ULL;
    uint64_t hC = fnvMixU64(kBasis, e->tail10C);
    const size_t clipCnt = e->clipPlanes.size();
    hC = fnvMixU64(hC, static_cast<uint64_t>(clipCnt));
    if (clipCnt > 0 && e->clipPlanes.first) {
        hC = fnvMixBytes(hC, e->clipPlanes.first, clipCnt);
    }

    uint64_t hB = hC;
    uint64_t hA = kBasis;
    outPsCount = 0;

    uint8_t* const blocks[5] = {
        static_cast<uint8_t*>(e->materialParameters),
        static_cast<uint8_t*>(e->objectParameters),
        g_raShaderConstantsPtr ? static_cast<uint8_t*>(*g_raShaderConstantsPtr) : nullptr,
        e->lighting,
        e->lightArray
    };

    auto processOps = [&](const std::vector<DirectOp>& ops) {
        for (const DirectOp& op : ops) {
            uint8_t* block = blocks[op.blockIdx];
            if (!block) continue;
            const uint8_t* holder = block + op.byteOffset;
            const uint8_t* payload = holder + 4;

            switch (op.kind) {
            case HolderKind::Texture: {
                void* tex = *reinterpret_cast<void* const*>(payload);
                hB = fnvMixU64(hB, static_cast<uint64_t>(op.samplerStage));
                hB = fnvMixU64(hB, reinterpret_cast<uintptr_t>(tex));
                break;
            }
            case HolderKind::EngineTexture: {
                const uint8_t* engTex = *reinterpret_cast<const uint8_t* const*>(payload);
                void* tex = engTex ? *reinterpret_cast<void* const*>(engTex + 0x08) : nullptr;
                hB = fnvMixU64(hB, static_cast<uint64_t>(op.samplerStage));
                hB = fnvMixU64(hB, reinterpret_cast<uintptr_t>(tex));
                break;
            }
            case HolderKind::RenderStateBool: {
                uint64_t v = (*payload != 0) ? 1u : 0u;
                hB = fnvMixU64(hB, (static_cast<uint64_t>(op.rsD3dState) << 8) | v);
                break;
            }
            case HolderKind::RenderStateInt: {
                uint64_t v = static_cast<uint32_t>(*reinterpret_cast<const int32_t*>(payload));
                hB = fnvMixU64(hB, (static_cast<uint64_t>(op.rsD3dState) << 32) | v);
                break;
            }
            case HolderKind::FusedMat4Pair: {
                if (op.psReg >= 0) {
                    uint64_t ph = fnvMixBytes(kBasis, payload, 64);
                    hA = fnvMixU64(hA, ph);
                    if (outPsCount < maxPsHashes) perPsHashes[outPsCount++] = ph;
                }
                if (op.psReg2 >= 0) {
                    uint8_t* block2 = blocks[op.blockIdx2];
                    uint64_t ph = block2 ? fnvMixBytes(kBasis, block2 + op.byteOffset2 + 4, 64) : 0ULL;
                    hA = fnvMixU64(hA, ph);
                    if (outPsCount < maxPsHashes) perPsHashes[outPsCount++] = ph;
                }
                break;
            }
            case HolderKind::Mat4: {
                if (op.psReg >= 0) {
                    uint64_t ph = fnvMixBytes(kBasis, payload, 64);
                    hA = fnvMixU64(hA, ph);
                    if (outPsCount < maxPsHashes) perPsHashes[outPsCount++] = ph;
                }
                break;
            }
            case HolderKind::MatrixPointerArray: {
                if (op.psReg >= 0) {
                    uint64_t ph = fnvMixBytes(kBasis, payload, 8);
                    hA = fnvMixU64(hA, ph);
                    if (outPsCount < maxPsHashes) perPsHashes[outPsCount++] = ph;
                }
                break;
            }
            case HolderKind::Bytes: {
                if (op.psReg >= 0) {
                    const uint8_t* first = *reinterpret_cast<const uint8_t* const*>(holder + 0x08);
                    const uint8_t* last  = *reinterpret_cast<const uint8_t* const*>(holder + 0x0C);
                    uint64_t ph = (first && last > first)
                        ? fnvMixBytes(kBasis, first, static_cast<size_t>(last - first))
                        : 0ULL;
                    hA = fnvMixU64(hA, ph);
                    if (outPsCount < maxPsHashes) perPsHashes[outPsCount++] = ph;
                }
                break;
            }
            case HolderKind::Vec4: {
                if (op.psReg >= 0) {
                    uint64_t ph = fnvMixBytes(kBasis, payload, 16);
                    hA = fnvMixU64(hA, ph);
                    if (outPsCount < maxPsHashes) perPsHashes[outPsCount++] = ph;
                }
                break;
            }
            case HolderKind::Vec3: {
                if (op.psReg >= 0) {
                    uint64_t ph = fnvMixBytes(kBasis, payload, 12);
                    hA = fnvMixU64(hA, ph);
                    if (outPsCount < maxPsHashes) perPsHashes[outPsCount++] = ph;
                }
                break;
            }
            case HolderKind::Vec2: {
                if (op.psReg >= 0) {
                    uint64_t ph = fnvMixBytes(kBasis, payload, 8);
                    hA = fnvMixU64(hA, ph);
                    if (outPsCount < maxPsHashes) perPsHashes[outPsCount++] = ph;
                }
                break;
            }
            case HolderKind::Float:
            case HolderKind::FloatSplat:
            case HolderKind::Int: {
                if (op.psReg >= 0) {
                    uint64_t ph = fnvMixBytes(kBasis, payload, 4);
                    hA = fnvMixU64(hA, ph);
                    if (outPsCount < maxPsHashes) perPsHashes[outPsCount++] = ph;
                }
                break;
            }
            case HolderKind::Bool: {
                if (op.psReg >= 0) {
                    uint64_t ph = (*payload != 0) ? 1ULL : 2ULL;
                    hA = fnvMixU64(hA, ph);
                    if (outPsCount < maxPsHashes) perPsHashes[outPsCount++] = ph;
                }
                break;
            }
            case HolderKind::LightRecordPtr: {
                if (op.psReg >= 0) {
                    const float* f = *reinterpret_cast<const float* const*>(payload);
                    const uint32_t r = std::min<uint32_t>(op.psCount, 5u);
                    static constexpr uint8_t kLightFloats[6] = {0, 3, 6, 10, 14, 15};
                    uint64_t ph = (f && r > 0) ? fnvMixBytes(kBasis, f, static_cast<size_t>(kLightFloats[r]) * 4u) : 0ULL;
                    hA = fnvMixU64(hA, ph);
                    if (outPsCount < maxPsHashes) perPsHashes[outPsCount++] = ph;
                }
                break;
            }
            default:
                break;
            }
        }
    };
    processOps(plan->directConstOps);
    processOps(plan->instanceFallbackOps);

    outKeyC = hC;
    outKeyB = hB;
    outKeyA = fnvMixU64(hB, hA);
}

InstProbeEntry& probeGetOrInitEntry(const PassPlan* plan, IDirect3DDevice9* dev) {
    auto& st = g_instProbeMap[plan->shaderName];
    if (st.shaderName.empty()) {
        st.shaderName = plan->shaderName;
        st.vsVersion = plan->vsVersion;
        st.psVersion = plan->psVersion;
        st.instOpSummary = plan->instOpSummary;
        for (const DirectOp& op : plan->directConstOps) {
            if (op.kind == HolderKind::FusedMat4Pair) {
                if (op.psReg >= 0) st.psOpNames.emplace_back(op.debugName[0] ? op.debugName : "mat1");
                if (op.psReg2 >= 0) st.psOpNames.emplace_back(std::string(op.debugName[0] ? op.debugName : "mat") + "_2");
            } else if (op.psReg >= 0) {
                st.psOpNames.emplace_back(op.debugName[0] ? op.debugName : "psOp");
            }
        }
    }
    if (!st.vdeclSampled && dev) {
        IDirect3DVertexDeclaration9* vd = nullptr;
        if (SUCCEEDED(dev->GetVertexDeclaration(&vd)) && vd) {
            D3DVERTEXELEMENT9 elems[MAXD3DDECLLENGTH + 1];
            UINT num = 0;
            if (SUCCEEDED(vd->GetDeclaration(elems, &num)) && num > 0) {
                uint32_t cnt = 0, texMask = 0, strMask = 0;
                for (UINT k = 0; k < num; ++k) {
                    if (elems[k].Stream == 0xFF) break;
                    ++cnt;
                    if (elems[k].Stream < 16) strMask |= (1u << elems[k].Stream);
                    if (elems[k].Usage == D3DDECLUSAGE_TEXCOORD && elems[k].UsageIndex < 32) {
                        texMask |= (1u << elems[k].UsageIndex);
                    }
                }
                st.vdeclElems = cnt;
                st.vdeclTexMask = texMask;
                st.vdeclStreamsMask = strMask;
                st.vdeclSampled = true;
            }
            vd->Release();
        }
    }
    return st;
}

void probeAnalyzeWalkNearBucket(const PassPlan* plan,
                                IDirect3DDevice9* dev,
                                RenderQueueEntryRaw** items,
                                const uint32_t* nextArr,
                                uint32_t headIdx,
                                int primCount) {
    InstProbeEntry& st = probeGetOrInitEntry(plan, dev);
    g_probeKeysA.clear();
    g_probeKeysB.clear();
    g_probeKeysC.clear();

    uint64_t refPs[16] = {};
    size_t refPsCount = 0;
    bool first = true;
    uint32_t bSize = 0;

    for (uint32_t idx = headIdx; idx != 0xFFFFFFFFu; idx = nextArr[idx]) {
        RenderQueueEntryRaw* e = items[idx];
        ++bSize;
        if (!e->clipPlanes.empty()) ++st.nearClipEntries;
        if (e->tail10C != 0) ++st.nearTailEntries;

        uint64_t kA = 0, kB = 0, kC = 0;
        uint64_t curPs[16] = {};
        size_t curPsCnt = 0;
        probeComputeEntryKeys(plan, e, kA, kB, kC, curPs, 16, curPsCnt);
        g_probeKeysA.push_back(kA);
        g_probeKeysB.push_back(kB);
        g_probeKeysC.push_back(kC);

        if (first) {
            refPsCount = curPsCnt;
            for (size_t p = 0; p < curPsCnt; ++p) refPs[p] = curPs[p];
            first = false;
        } else {
            const size_t m = std::min(refPsCount, curPsCnt);
            for (size_t p = 0; p < m && p < 32; ++p) {
                if (curPs[p] != refPs[p]) st.varyingPsMask |= (1u << p);
            }
        }
    }

    st.nearEntries += bSize;
    ++st.nearBuckets;
    if (primCount > 0) st.nearTris += static_cast<uint64_t>(primCount) * bSize;
    if (bSize > st.nearMaxBucket) st.nearMaxBucket = bSize;

    auto tallyGroups = [](std::vector<uint64_t>& keys,
                          uint64_t& outBatches,
                          uint64_t* outSavedGe2,
                          uint64_t* outSavedGe4,
                          uint32_t* outMaxBatch) {
        if (keys.empty()) return;
        std::sort(keys.begin(), keys.end());
        size_t i = 0;
        while (i < keys.size()) {
            size_t j = i + 1;
            while (j < keys.size() && keys[j] == keys[i]) ++j;
            const uint32_t run = static_cast<uint32_t>(j - i);
            ++outBatches;
            if (outSavedGe2 && run >= 2) *outSavedGe2 += (run - 1);
            if (outSavedGe4 && run >= 4) *outSavedGe4 += (run - 1);
            if (outMaxBatch && run > *outMaxBatch) *outMaxBatch = run;
            i = j;
        }
    };

    tallyGroups(g_probeKeysA, st.nearTierABatches, &st.nearTierASavedGe2, &st.nearTierASavedGe4, &st.nearMaxTierA);
    tallyGroups(g_probeKeysB, st.nearTierBBatches, &st.nearTierBSavedGe2, &st.nearTierBSavedGe4, nullptr);
    tallyGroups(g_probeKeysC, st.nearTierCBatches, nullptr, nullptr, nullptr);
}

void probeAnalyzeWalkDefaultRun(const PassPlan* plan,
                                IDirect3DDevice9* dev,
                                RenderQueueEntryRaw* const* runPtr,
                                uint32_t runLen) {
    if (runLen == 0) return;
    InstProbeEntry& st = probeGetOrInitEntry(plan, dev);
    st.defEntries += runLen;
    ++st.defRuns;

    uint64_t prevA = 0, prevB = 0;
    uint32_t curRunA = 0, curRunB = 0;
    uint64_t refPs[16] = {};
    size_t refPsCount = 0;

    auto finishRun = [](uint32_t r, uint64_t& batches, uint64_t& ge2, uint64_t& ge4) {
        if (r == 0) return;
        ++batches;
        if (r >= 2) ge2 += (r - 1);
        if (r >= 4) ge4 += (r - 1);
    };

    for (uint32_t k = 0; k < runLen; ++k) {
        uint64_t kA = 0, kB = 0, kC = 0;
        uint64_t curPs[16] = {};
        size_t curPsCnt = 0;
        probeComputeEntryKeys(plan, runPtr[k], kA, kB, kC, curPs, 16, curPsCnt);

        if (k == 0) {
            prevA = kA; curRunA = 1;
            prevB = kB; curRunB = 1;
            refPsCount = curPsCnt;
            for (size_t p = 0; p < curPsCnt; ++p) refPs[p] = curPs[p];
        } else {
            const size_t m = std::min(refPsCount, curPsCnt);
            for (size_t p = 0; p < m && p < 32; ++p) {
                if (curPs[p] != refPs[p]) st.varyingPsMask |= (1u << p);
            }
            if (kA == prevA) {
                ++curRunA;
            } else {
                finishRun(curRunA, st.defTierARuns, st.defTierASavedGe2, st.defTierASavedGe4);
                prevA = kA; curRunA = 1;
            }
            if (kB == prevB) {
                ++curRunB;
            } else {
                finishRun(curRunB, st.defTierBRuns, st.defTierBSavedGe2, st.defTierBSavedGe4);
                prevB = kB; curRunB = 1;
            }
        }
    }
    finishRun(curRunA, st.defTierARuns, st.defTierASavedGe2, st.defTierASavedGe4);
    finishRun(curRunB, st.defTierBRuns, st.defTierBSavedGe2, st.defTierBSavedGe4);
}

const PassPlan* getOrCompilePlan(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    const uint64_t key = (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self)) << 32) |
                         static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self->activeTechnique));
    auto it = g_planCache.find(key);
    if (it != g_planCache.end() && it->second.effect == self->effect) {
        return &it->second;
    }

    PassPlan plan;
    plan.shader = self;
    plan.effect = self->effect;
    plan.canBypass = false;
    ++g_statPlansCompiled;

    std::string shaderName = lowerAscii(self->name.c_str());
    const bool isStmShader = (shaderName.rfind("stm", 0) == 0);
    // Verified preshader-free in retail RaShaderLeaf*.fx & RaShaderTrunk*.fx (shadowed/pointlight variants are pure #define wrappers):
    const bool isOgShader =
        (shaderName == "leaf" || shaderName == "leafog" || shaderName == "leafshadowed" ||
         shaderName == "leafpointlight" || shaderName == "leafpointlightshadowed" ||
         shaderName == "leafogshadowed" || shaderName == "trunkog" || shaderName == "trunkogshadowed" ||
         shaderName == "trunkstmbase" || shaderName == "trunkstmbaseshadowed" ||
         shaderName == "trunkstmdetail" || shaderName == "trunkstmdetailshadowed");
    const bool isBmShader =
        (shaderName.rfind("bm", 0) == 0 && shaderName != "bmadditive" && shaderName != "bmzonly");
    const bool isSmShader = (shaderName.rfind("sm", 0) == 0);
    const bool isWaterShader = (shaderName.rfind("water", 0) == 0);
    // Verified preshader-free in retail RaShaderRoad.fx / RaShaderRoadDetail.fx / RaShaderRoadDetailNoBlend.fx:
    const bool isRoadShader =
        (shaderName == "road" || shaderName == "roaddetail" || shaderName == "roaddetailnoblend");

    std::unordered_map<std::string, CtabConstant> vsConsts;
    std::unordered_map<std::string, CtabConstant> psConsts;
    bool vsHasPres = false, psHasPres = false;
    uint32_t vsVer = 0, psVer = 0;
    parseLiveShaderCtab(self->device, vsConsts, psConsts, vsHasPres, psHasPres, &vsVer, &psVer);
    plan.shaderName = shaderName;
    plan.vsVersion = vsVer;
    plan.psVersion = psVer;

    uint32_t directCnt = 0;
    uint32_t fallbackCnt = 0;
    if ((!vsConsts.empty() || !psConsts.empty()) && !vsHasPres && !psHasPres) {
        bool okT = compileParamSet(self, entry, self->templateParams, vsConsts, psConsts,
                                   isStmShader, isOgShader, isBmShader, isSmShader, isWaterShader, isRoadShader, false,
                                   plan.directTemplateOps, plan.templateFallbackOps, directCnt, fallbackCnt);
        bool okI = okT && compileParamSet(self, entry, self->instanceParams, vsConsts, psConsts,
                                          isStmShader, isOgShader, isBmShader, isSmShader, isWaterShader, isRoadShader, true,
                                          plan.directConstOps, plan.instanceFallbackOps, directCnt, fallbackCnt);
        if (okI && directCnt > 0) {
            plan.canBypass = true;
            // Fuse contiguous VS Mat4 constant uploads (e.g., c0[4] + c4[3] -> c0[7]),
            // even when non-adjacent, reversed, or also bound in PS (exclusive regs commute).
            if (plan.directConstOps.size() >= 2) {
                std::vector<bool> merged(plan.directConstOps.size(), false);
                std::vector<DirectOp> fused;
                fused.reserve(plan.directConstOps.size());
                for (size_t i = 0; i < plan.directConstOps.size(); ++i) {
                    if (merged[i]) continue;
                    const DirectOp& a = plan.directConstOps[i];
                    if (a.kind == HolderKind::Mat4 && a.vsReg >= 0 &&
                        a.vsCount >= 1 && a.vsCount <= 4) {
                        bool didMerge = false;
                        for (size_t j = i + 1; j < plan.directConstOps.size(); ++j) {
                            if (merged[j]) continue;
                            const DirectOp& b = plan.directConstOps[j];
                            if (b.kind != HolderKind::Mat4 || b.vsReg < 0 ||
                                b.vsCount < 1 || b.vsCount > 4 ||
                                (static_cast<uint32_t>(a.vsCount) + b.vsCount) > 8u) {
                                continue;
                            }
                            const bool ab = (b.vsReg == a.vsReg + static_cast<int16_t>(a.vsCount));
                            const bool ba = (a.vsReg == b.vsReg + static_cast<int16_t>(b.vsCount));
                            if (ab || ba) {
                                const DirectOp& lo = ab ? a : b;
                                const DirectOp& hi = ab ? b : a;
                                DirectOp fop = lo;
                                fop.kind = HolderKind::FusedMat4Pair;
                                fop.blockIdx2 = hi.blockIdx;
                                fop.vsTranspose2 = hi.vsTranspose;
                                fop.vsCount2 = static_cast<uint8_t>(hi.vsCount);
                                fop.psReg2 = hi.psReg;
                                fop.psCount2 = hi.psCount;
                                fop.psTranspose2 = hi.psTranspose;
                                fop.byteOffset2 = hi.byteOffset;
                                fused.push_back(fop);
                                merged[i] = true;
                                merged[j] = true;
                                didMerge = true;
                                break;
                            }
                        }
                        if (didMerge) continue;
                    }
                    fused.push_back(a);
                }
                plan.directConstOps.swap(fused);
            }
            for (const auto& op : plan.directTemplateOps) {
                if (op.kind == HolderKind::Bytes) { plan.hasTemplateBytesOp = true; break; }
            }
            for (const auto& op : plan.directConstOps) {
                if (op.kind == HolderKind::Bytes) { plan.hasConstBytesOp = true; break; }
            }
            plan.instanceFallbackOnlyRs = !plan.instanceFallbackOps.empty();
            for (const auto& op : plan.instanceFallbackOps) {
                if (op.kind != HolderKind::RenderStateBool && op.kind != HolderKind::RenderStateInt) {
                    plan.instanceFallbackOnlyRs = false;
                    break;
                }
            }
            buildInstancingPlan(plan, shaderName, isStmShader, vsVer);
            if (g_instProbeEnabled) {
                std::string s;
                auto appendOps = [&](const std::vector<DirectOp>& ops, const char* prefix) {
                    for (const auto& op : ops) {
                        if (!s.empty()) s += ",";
                        char obuf[112];
                        if (op.kind == HolderKind::FusedMat4Pair) {
                            std::snprintf(obuf, sizeof(obuf), "%s%s+M2(V:c%d[%u+%u],P:%d/%d)",
                                          prefix, op.debugName[0] ? op.debugName : "M1",
                                          op.vsReg, op.vsCount, op.vsCount2, op.psReg, op.psReg2);
                        } else if (op.kind == HolderKind::Texture || op.kind == HolderKind::EngineTexture) {
                            std::snprintf(obuf, sizeof(obuf), "%s%s(T:s%d)",
                                          prefix, op.debugName[0] ? op.debugName : "tex", op.samplerStage);
                        } else if (op.kind == HolderKind::RenderStateBool || op.kind == HolderKind::RenderStateInt) {
                            std::snprintf(obuf, sizeof(obuf), "%s%s(RS:%u)",
                                          prefix, op.debugName[0] ? op.debugName : "rs", op.rsD3dState);
                        } else {
                            std::snprintf(obuf, sizeof(obuf), "%s%s(V:%d[%u],P:%d[%u])",
                                          prefix, op.debugName[0] ? op.debugName : "op",
                                          op.vsReg, op.vsCount, op.psReg, op.psCount);
                        }
                        s += obuf;
                    }
                };
                appendOps(plan.directConstOps, "");
                appendOps(plan.instanceFallbackOps, "FB:");
                plan.instOpSummary = std::move(s);
            }
        } else {
            plan.directTemplateOps.clear();
            plan.directConstOps.clear();
            plan.templateFallbackOps.clear();
            plan.instanceFallbackOps.clear();
        }
    }

    if (plan.canBypass) {
        ++g_statPlansBypassed;
        if (isStmShader) ++g_statPlansStm;
    } else {
        ++g_statPlansFallback;
    }

    if (g_compiledPlanSummary.size() < 64) {
        std::string extra;
        if (g_compiledPlanSummary.size() < 12 && !plan.directConstOps.empty()) {
            extra += ",Ivs=";
            bool firstR = true;
            for (const auto& op : plan.directConstOps) {
                if (op.vsReg >= 0) {
                    const uint32_t cnt = (op.kind == HolderKind::FusedMat4Pair)
                        ? (static_cast<uint32_t>(op.vsCount) + op.vsCount2)
                        : static_cast<uint32_t>(op.vsCount);
                    char rbuf[32];
                    std::snprintf(rbuf, sizeof(rbuf), "%sc%d[%u]", firstR ? "" : "+", op.vsReg, cnt);
                    extra += rbuf;
                    firstR = false;
                }
            }
        }
        if (isBmShader || isSmShader) {
            const char* bKey = isBmShader ? "geombones" : "matbones";
            auto itBv = vsConsts.find(bKey);
            if (itBv != vsConsts.end()) {
                char bbuf[96];
                std::snprintf(bbuf, sizeof(bbuf), ",Bvs=c%u[%u](k%u,%ux%u,e%u)",
                              itBv->second.regIndex, itBv->second.regCount,
                              itBv->second.klass, itBv->second.rows, itBv->second.cols, itBv->second.elements);
                extra += bbuf;
            }
            auto itBp = psConsts.find(bKey);
            if (itBp != psConsts.end()) {
                char bbuf[96];
                std::snprintf(bbuf, sizeof(bbuf), ",Bps=c%u[%u](k%u,%ux%u,e%u)",
                              itBp->second.regIndex, itBp->second.regCount,
                              itBp->second.klass, itBp->second.rows, itBp->second.cols, itBp->second.elements);
                extra += bbuf;
            }
        }
        char buf[256];
        std::snprintf(buf, sizeof(buf), "%s(stm=%d,byp=%d,d=%u,f=%u%s)",
                      shaderName.c_str(), isStmShader ? 1 : 0, plan.canBypass ? 1 : 0,
                      directCnt, fallbackCnt, extra.c_str());
        g_compiledPlanSummary.emplace_back(buf);
    }

    if (it != g_planCache.end()) {
        it->second = std::move(plan);
        return &it->second;
    }
    auto res = g_planCache.emplace(key, std::move(plan));
    return &res.first->second;
}

inline void transpose4x4(const float src[16], float dst[16]) {
    __m128 r0 = _mm_loadu_ps(src + 0);
    __m128 r1 = _mm_loadu_ps(src + 4);
    __m128 r2 = _mm_loadu_ps(src + 8);
    __m128 r3 = _mm_loadu_ps(src + 12);
    _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
    _mm_storeu_ps(dst + 0, r0);
    _mm_storeu_ps(dst + 4, r1);
    _mm_storeu_ps(dst + 8, r2);
    _mm_storeu_ps(dst + 12, r3);
}

inline void transpose4x3(const float src[16], float dst[12]) {
    __m128 r0 = _mm_loadu_ps(src + 0);
    __m128 r1 = _mm_loadu_ps(src + 4);
    __m128 r2 = _mm_loadu_ps(src + 8);
    __m128 r3 = _mm_loadu_ps(src + 12);
    _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
    _mm_storeu_ps(dst + 0, r0);
    _mm_storeu_ps(dst + 4, r1);
    _mm_storeu_ps(dst + 8, r2);
}

inline void copyMat4Regs(float* dst, const float* src, uint32_t cnt) {
    _mm_store_ps(dst + 0, _mm_loadu_ps(src + 0));
    if (cnt >= 2u) _mm_store_ps(dst + 4, _mm_loadu_ps(src + 4));
    if (cnt >= 3u) _mm_store_ps(dst + 8, _mm_loadu_ps(src + 8));
    if (cnt >= 4u) _mm_store_ps(dst + 12, _mm_loadu_ps(src + 12));
}

// Main-thread-only static bone pack buffer (out of executeDirectOps stack frame).
alignas(16) float g_bonePackBuf[26 * 16];

[[gnu::noinline]] void executeBoneArrayOp(IDirect3DDevice9* dev,
                                          const DirectOp& op,
                                          const uint8_t* payload) {
    const float* const* ptrs = *reinterpret_cast<const float* const* const*>(payload);
    const uint32_t rawCount = *reinterpret_cast<const uint32_t*>(payload + 4);
    if (!ptrs || rawCount == 0) return;
    const uint32_t nMat = (rawCount <= 26u) ? rawCount : 26u;

    auto packBones = [](float* dst, const float* const* srcPtrs, uint32_t mats,
                        uint8_t transpose, uint8_t rpm, uint32_t maxRegs) -> uint32_t {
        uint32_t totalRegs = mats * static_cast<uint32_t>(rpm);
        if (totalRegs > maxRegs) totalRegs = maxRegs;
        const uint32_t neededMats = (totalRegs + rpm - 1u) / rpm;
        float* out = dst;
        if (transpose) {
            for (uint32_t k = 0; k < neededMats; ++k) {
                const float* m = srcPtrs[k];
                if (!m) {
                    std::memset(out, 0, static_cast<size_t>(rpm) * 16u);
                } else {
                    out[0] = m[0]; out[1] = m[4]; out[2]  = m[8];  out[3]  = m[12];
                    if (rpm >= 2) { out[4] = m[1]; out[5] = m[5]; out[6]  = m[9];  out[7]  = m[13]; }
                    if (rpm >= 3) { out[8] = m[2]; out[9] = m[6]; out[10] = m[10]; out[11] = m[14]; }
                    if (rpm >= 4) { out[12] = m[3]; out[13] = m[7]; out[14] = m[11]; out[15] = m[15]; }
                }
                out += static_cast<size_t>(rpm) * 4u;
            }
        } else {
            const size_t bytesPerMat = static_cast<size_t>(rpm) * 16u;
            for (uint32_t k = 0; k < neededMats; ++k) {
                const float* m = srcPtrs[k];
                if (!m) std::memset(out, 0, bytesPerMat);
                else    std::memcpy(out, m, bytesPerMat);
                out += static_cast<size_t>(rpm) * 4u;
            }
        }
        return totalRegs;
    };

    bool packedVs = false;
    if (op.vsReg >= 0 && op.vsCount > 0 && op.vsRegsPerMat > 0) {
        const uint32_t regs = packBones(g_bonePackBuf, ptrs, nMat, op.vsTranspose, op.vsRegsPerMat, op.vsCount);
        if (regs > 0) {
            dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), g_bonePackBuf, regs);
            ++g_statConstWrites;
        }
        packedVs = true;
    }
    if (op.psReg >= 0 && op.psCount > 0 && op.psRegsPerMat > 0) {
        uint32_t regs = 0;
        if (packedVs && op.psTranspose == op.vsTranspose && op.psRegsPerMat == op.vsRegsPerMat &&
            op.psCount <= op.vsCount) {
            regs = std::min<uint32_t>(nMat * static_cast<uint32_t>(op.psRegsPerMat), op.psCount);
        } else {
            regs = packBones(g_bonePackBuf, ptrs, nMat, op.psTranspose, op.psRegsPerMat, op.psCount);
        }
        if (regs > 0) {
            dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), g_bonePackBuf, regs);
            ++g_statConstWrites;
        }
    }
}

[[gnu::noinline]] void executeFallbackOp(ID3DXEffect* effect,
                                         const DirectOp& op,
                                         uint8_t* holder) {
    using ApplyFn = int (__attribute__((thiscall)) *)(void*, void*, D3DXHANDLE);
    void** vt = *reinterpret_cast<void***>(holder);
    reinterpret_cast<ApplyFn>(vt[0])(holder, effect, op.fallbackHandle);
    g_effectDirty = true;
    ++g_statEffectFallbackOps;
    if (op.debugName[0]) ++g_fallbackNameCounts[std::string(op.debugName)];
}

void executeDirectOps(IDirect3DDevice9* dev,
                      ID3DXEffect* effect,
                      RenderQueueEntryRaw* entry,
                      const std::vector<DirectOp>& ops,
                      bool hasBytesOp = false) {
    const size_t n = ops.size();
    if (n == 0) return;
    const DirectOp* arr = ops.data();

    uint8_t* const blocks[5] = {
        static_cast<uint8_t*>(entry->materialParameters),
        static_cast<uint8_t*>(entry->objectParameters),
        g_raShaderConstantsPtr ? static_cast<uint8_t*>(*g_raShaderConstantsPtr) : nullptr,
        entry->lighting,
        entry->lightArray
    };

    // Pre-pass: only for shaders containing HolderKind::Bytes ops, run any unaligned
    // fallbacks and CommitChanges() BEFORE issuing direct D3D9 uploads.
    if (hasBytesOp) {
        bool didBytesFallback = false;
        for (size_t i = 0; i < n; ++i) {
            const DirectOp& op = arr[i];
            if (op.kind != HolderKind::Bytes) continue;
            uint8_t* block = blocks[op.blockIdx];
            if (!block) continue;
            uint8_t* holder = block + op.byteOffset;
            const uint8_t* first = *reinterpret_cast<const uint8_t* const*>(holder + 0x08);
            const uint8_t* last  = *reinterpret_cast<const uint8_t* const*>(holder + 0x0C);
            if (!first || last <= first) continue;
            const uint32_t byteSize = static_cast<uint32_t>(last - first);
            const bool needTranspose = (op.vsReg >= 0 && op.vsTranspose) || (op.psReg >= 0 && op.psTranspose);
            if ((byteSize & 15u) != 0u || (needTranspose && (byteSize & 63u) != 0u)) {
                executeFallbackOp(effect, op, holder);
                didBytesFallback = true;
            }
        }
        if (didBytesFallback && effect) {
            effect->CommitChanges();
            g_effectDirty = false;
            resetDirectCachesAfterPreDraw();
        }
    }

    uint32_t localConstWrites = 0;
    uint32_t localConstSkipped = 0;
    uint32_t localTexWrites = 0;
    uint32_t localTexSkipped = 0;

    for (size_t i = 0; i < n; ++i) {
        const DirectOp& op = arr[i];
        uint8_t* block = blocks[op.blockIdx];
        if (!block) continue;
        uint8_t* holder = block + op.byteOffset;
        const uint8_t* payload = holder + 4;

        switch (op.kind) {
        case HolderKind::FusedMat4Pair: {
            uint8_t* block2 = blocks[op.blockIdx2];
            if (!block2) break;
            const float* m1 = reinterpret_cast<const float*>(payload);
            const float* m2 = reinterpret_cast<const float*>(block2 + op.byteOffset2 + 4);
            if (op.vsTranspose) {
                if (op.vsCount == 3) transpose4x3(m1, g_fusedMatBuf);
                else transpose4x4(m1, g_fusedMatBuf);
            } else {
                copyMat4Regs(g_fusedMatBuf, m1, op.vsCount);
            }
            float* dst2 = g_fusedMatBuf + static_cast<size_t>(op.vsCount) * 4u;
            const bool psReuseFullHi =
                (op.psReg2 >= 0 && op.psTranspose2 == op.vsTranspose2 &&
                 op.psCount2 == 4u && op.vsCount2 == 3u);
            const uint32_t hiWriteCnt = psReuseFullHi ? 4u : static_cast<uint32_t>(op.vsCount2);
            if (op.vsTranspose2) {
                if (hiWriteCnt == 3u) transpose4x3(m2, dst2);
                else transpose4x4(m2, dst2);
            } else {
                copyMat4Regs(dst2, m2, hiWriteCnt);
            }
            dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), g_fusedMatBuf,
                                          static_cast<UINT>(op.vsCount) + op.vsCount2);
            ++localConstWrites;
            if (op.psReg >= 0) {
                const float* psSrc = g_fusedMatBuf;
                alignas(16) float psTmp[16];
                if (op.psTranspose != op.vsTranspose || op.psCount > op.vsCount) {
                    if (op.psTranspose) {
                        if (op.psCount == 3) transpose4x3(m1, psTmp);
                        else transpose4x4(m1, psTmp);
                        psSrc = psTmp;
                    } else {
                        psSrc = m1;
                    }
                }
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), psSrc, op.psCount);
                ++localConstWrites;
            }
            if (op.psReg2 >= 0) {
                const float* psSrc2 = dst2;
                alignas(16) float psTmp2[16];
                if (!psReuseFullHi && (op.psTranspose2 != op.vsTranspose2 || op.psCount2 > op.vsCount2)) {
                    if (op.psTranspose2) {
                        if (op.psCount2 == 3) transpose4x3(m2, psTmp2);
                        else transpose4x4(m2, psTmp2);
                        psSrc2 = psTmp2;
                    } else {
                        psSrc2 = m2;
                    }
                }
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg2), psSrc2, op.psCount2);
                ++localConstWrites;
            }
            break;
        }
        case HolderKind::Mat4: {
            const float* m = reinterpret_cast<const float*>(payload);
            alignas(16) float transposed[16];
            bool hasTransposed = false;
            if (op.vsReg >= 0) {
                const float* src = m;
                if (op.vsTranspose) {
                    if (op.vsCount == 3 && !(op.psReg >= 0 && op.psTranspose && op.psCount > 3)) {
                        transpose4x3(m, transposed);
                    } else {
                        transpose4x4(m, transposed);
                    }
                    hasTransposed = true;
                    src = transposed;
                }
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), src, op.vsCount);
                ++localConstWrites;
            }
            if (op.psReg >= 0) {
                const float* src = m;
                if (op.psTranspose) {
                    if (!hasTransposed) transpose4x4(m, transposed);
                    src = transposed;
                }
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), src, op.psCount);
                ++localConstWrites;
            }
            break;
        }
        case HolderKind::MatrixPointerArray: {
            executeBoneArrayOp(dev, op, payload);
            break;
        }
        case HolderKind::Bytes: {
            const uint8_t* first = *reinterpret_cast<const uint8_t* const*>(holder + 0x08);
            const uint8_t* last  = *reinterpret_cast<const uint8_t* const*>(holder + 0x0C);
            if (!first || last <= first) break;
            const uint32_t byteSize = static_cast<uint32_t>(last - first);
            const bool needTranspose = (op.vsReg >= 0 && op.vsTranspose) || (op.psReg >= 0 && op.psTranspose);
            if ((byteSize & 15u) != 0u || (needTranspose && (byteSize & 63u) != 0u)) {
                // Already handled in pre-pass before any direct D3D9 uploads.
                break;
            }
            const uint32_t totalRegs = byteSize >> 4u;
            if (totalRegs == 0u) break;
            const float* rawSrc = reinterpret_cast<const float*>(first);
            bool hasTransposed = false;
            uint32_t transposedRegs = 0;
            if (op.vsReg >= 0) {
                const uint32_t regs = std::min<uint32_t>(totalRegs, op.vsCount);
                if (regs > 0u) {
                    const float* src = rawSrc;
                    if (op.vsTranspose) {
                        const uint32_t mats = regs >> 2u;
                        for (uint32_t m = 0; m < mats; ++m) {
                            transpose4x4(rawSrc + m * 16u, g_userDataBuf + m * 16u);
                        }
                        hasTransposed = true;
                        transposedRegs = regs;
                        src = g_userDataBuf;
                    }
                    dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), src, regs);
                    ++localConstWrites;
                }
            }
            if (op.psReg >= 0) {
                const uint32_t regs = std::min<uint32_t>(totalRegs, op.psCount);
                if (regs > 0u) {
                    const float* src = rawSrc;
                    if (op.psTranspose) {
                        if (!hasTransposed || regs > transposedRegs) {
                            const uint32_t mats = regs >> 2u;
                            for (uint32_t m = 0; m < mats; ++m) {
                                transpose4x4(rawSrc + m * 16u, g_userDataBuf + m * 16u);
                            }
                        }
                        src = g_userDataBuf;
                    }
                    dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), src, regs);
                    ++localConstWrites;
                }
            }
            break;
        }
        case HolderKind::RenderStateBool:
        case HolderKind::RenderStateInt: {
            const DWORD val = (op.kind == HolderKind::RenderStateBool)
                ? ((*payload != 0) ? 1u : 0u)
                : static_cast<DWORD>(*reinterpret_cast<const int32_t*>(payload));
            const uint8_t slot = op.rsSlot;
            if (g_lastRsValid[slot] && g_lastRsVal[slot] == val) {
                ++localConstSkipped;
                break;
            }
            if (g_stateManagerPtr && *g_stateManagerPtr) {
                using FnSetRS = HRESULT (__stdcall *)(void*, DWORD, DWORD);
                void* sm = *g_stateManagerPtr;
                void** vt = *reinterpret_cast<void***>(sm);
                reinterpret_cast<FnSetRS>(vt[0x1C / 4])(sm, static_cast<DWORD>(op.rsD3dState), val);
                g_lastRsVal[slot] = val;
                g_lastRsValid[slot] = true;
                g_materialStateDirty = true;
                ++localConstWrites;
            }
            break;
        }
        case HolderKind::Vec4: {
            const uint32_t* d = reinterpret_cast<const uint32_t*>(payload);
            const uint8_t tag = op.dedupTag;
            if (tag != 0) {
                const uint16_t bit = static_cast<uint16_t>(1u << tag);
                uint32_t* c = g_dedupVal[tag];
                if ((g_dedupValidMask & bit) &&
                    (((d[0] ^ c[0]) | (d[1] ^ c[1]) | (d[2] ^ c[2]) | (d[3] ^ c[3])) == 0u)) {
                    ++localConstSkipped;
                    break;
                }
                c[0] = d[0]; c[1] = d[1]; c[2] = d[2]; c[3] = d[3];
                g_dedupValidMask |= bit;
            }
            const float* v = reinterpret_cast<const float*>(payload);
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), v, 1);
                ++localConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), v, 1);
                ++localConstWrites;
            }
            break;
        }
        case HolderKind::Vec3: {
            const float* v = reinterpret_cast<const float*>(payload);
            alignas(16) float tmp[4] = {v[0], v[1], v[2], 0.0f};
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), tmp, 1);
                ++localConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                ++localConstWrites;
            }
            break;
        }
        case HolderKind::Vec2: {
            const uint32_t* d = reinterpret_cast<const uint32_t*>(payload);
            const uint8_t tag = op.dedupTag;
            if (tag != 0) {
                const uint16_t bit = static_cast<uint16_t>(1u << tag);
                uint32_t* c = g_dedupVal[tag];
                if ((g_dedupValidMask & bit) &&
                    (((d[0] ^ c[0]) | (d[1] ^ c[1]) | c[2] | c[3]) == 0u)) {
                    ++localConstSkipped;
                    break;
                }
                c[0] = d[0]; c[1] = d[1]; c[2] = 0u; c[3] = 0u;
                g_dedupValidMask |= bit;
            }
            const float* v = reinterpret_cast<const float*>(payload);
            alignas(16) float tmp[4] = {v[0], v[1], 0.0f, 0.0f};
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), tmp, 1);
                ++localConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                ++localConstWrites;
            }
            break;
        }
        case HolderKind::Float:
        case HolderKind::FloatSplat: {
            const uint32_t bits = *reinterpret_cast<const uint32_t*>(payload);
            const uint8_t tag = op.dedupTag;
            if (tag != 0) {
                const uint16_t bit = static_cast<uint16_t>(1u << tag);
                uint32_t* c = g_dedupVal[tag];
                if ((g_dedupValidMask & bit) &&
                    (((bits ^ c[0]) | (bits ^ c[1]) | (bits ^ c[2]) | (bits ^ c[3])) == 0u)) {
                    ++localConstSkipped;
                    break;
                }
                c[0] = c[1] = c[2] = c[3] = bits;
                g_dedupValidMask |= bit;
            }
            const float f = *reinterpret_cast<const float*>(payload);
            alignas(16) float tmp[4] = {f, f, f, f};
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), tmp, 1);
                ++localConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                ++localConstWrites;
            }
            break;
        }
        case HolderKind::Int: {
            const float f = static_cast<float>(*reinterpret_cast<const int32_t*>(payload));
            alignas(16) float tmp[4] = {f, f, f, f};
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), tmp, 1);
                ++localConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                ++localConstWrites;
            }
            break;
        }
        case HolderKind::Bool: {
            const float f = (*payload != 0) ? 1.0f : 0.0f;
            alignas(16) float tmp[4] = {f, f, f, f};
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), tmp, 1);
                ++localConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                ++localConstWrites;
            }
            break;
        }
        case HolderKind::Texture: {
            IDirect3DBaseTexture9* tex = *reinterpret_cast<IDirect3DBaseTexture9* const*>(payload);
            const uint32_t st = static_cast<uint32_t>(op.samplerStage);
            const uint32_t stBit = 1u << st;
            if (!(g_lastTexValidMask & stBit) && !(g_directTexTouchedMask & stBit) &&
                g_stateManagerPtr && *g_stateManagerPtr) {
                auto* smBase = static_cast<uint8_t*>(*g_stateManagerPtr);
                g_lastTex[st] = *reinterpret_cast<IDirect3DBaseTexture9**>(smBase + 0x1204 + 4 + st * 16);
                g_lastTexValidMask |= stBit;
            }
            if ((g_lastTexValidMask & stBit) && g_lastTex[st] == tex) {
                ++localTexSkipped;
            } else {
                dev->SetTexture(static_cast<DWORD>(st), tex);
                g_lastTex[st] = tex;
                g_lastTexValidMask |= stBit;
                g_directTexTouchedMask |= stBit;
                ++localTexWrites;
            }
            break;
        }
        case HolderKind::EngineTexture: {
            const uint8_t* engTex = *reinterpret_cast<const uint8_t* const*>(payload);
            if (!engTex) break; // Matches retail raApplyEngineTexture: no-op on null EngineTexture*
            // EngineTexture::baseTexture verified at +0x08 (0x10014B00: mov eax, [ecx+8]; ret)
            IDirect3DBaseTexture9* tex = *reinterpret_cast<IDirect3DBaseTexture9* const*>(engTex + 0x08);
            const uint32_t st = static_cast<uint32_t>(op.samplerStage);
            const uint32_t stBit = 1u << st;
            if (!(g_lastTexValidMask & stBit) && !(g_directTexTouchedMask & stBit) &&
                g_stateManagerPtr && *g_stateManagerPtr) {
                auto* smBase = static_cast<uint8_t*>(*g_stateManagerPtr);
                g_lastTex[st] = *reinterpret_cast<IDirect3DBaseTexture9**>(smBase + 0x1204 + 4 + st * 16);
                g_lastTexValidMask |= stBit;
            }
            if ((g_lastTexValidMask & stBit) && g_lastTex[st] == tex) {
                ++localTexSkipped;
            } else {
                dev->SetTexture(static_cast<DWORD>(st), tex);
                g_lastTex[st] = tex;
                g_lastTexValidMask |= stBit;
                g_directTexTouchedMask |= stBit;
                ++localTexWrites;
            }
            break;
        }
        case HolderKind::LightRecordPtr: {
            const float* f = *reinterpret_cast<const float* const*>(payload);
            if (!f || (op.vsReg < 0 && op.psReg < 0)) break;
            uint32_t maxRegs = 0;
            if (op.vsReg >= 0 && op.vsCount > maxRegs) maxRegs = op.vsCount;
            if (op.psReg >= 0 && op.psCount > maxRegs) maxRegs = op.psCount;
            if (maxRegs > 5u) maxRegs = 5u;
            if (maxRegs == 0u) break;
            static constexpr uint8_t kLightFloats[6] = {0, 3, 6, 10, 14, 15};
            const size_t cmpBytes = static_cast<size_t>(kLightFloats[maxRegs]) * sizeof(float);
            if (g_lastDirectLightsRegs >= maxRegs &&
                std::memcmp(g_lastDirectLights, f, cmpBytes) == 0) {
                ++localConstSkipped;
                break;
            }
            std::memcpy(g_lastDirectLights, f, cmpBytes);
            g_lastDirectLightsRegs = static_cast<uint8_t>(maxRegs);
            alignas(16) float regs[5][4];
            regs[0][0] = f[0]; regs[0][1] = f[1]; regs[0][2] = f[2]; regs[0][3] = 0.0f; // pos
            if (maxRegs >= 2u) {
                regs[1][0] = f[3]; regs[1][1] = f[4]; regs[1][2] = f[5]; regs[1][3] = 0.0f; // dir
            }
            if (maxRegs >= 3u) {
                regs[2][0] = f[6]; regs[2][1] = f[7]; regs[2][2] = f[8]; regs[2][3] = f[9]; // color
            }
            if (maxRegs >= 4u) {
                regs[3][0] = f[10]; regs[3][1] = f[11]; regs[3][2] = f[12]; regs[3][3] = f[13]; // specularColor
            }
            if (maxRegs >= 5u) {
                regs[4][0] = f[14]; regs[4][1] = 0.0f; regs[4][2] = 0.0f; regs[4][3] = 0.0f; // attenuation
            }
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), &regs[0][0], op.vsCount);
                ++localConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), &regs[0][0], op.psCount);
                ++localConstWrites;
            }
            break;
        }
        case HolderKind::EffectFallback: {
            executeFallbackOp(effect, op, holder);
            break;
        }
        default:
            break;
        }
    }

    g_statConstWrites += localConstWrites;
    g_statConstSkipped += localConstSkipped;
    g_statTexWrites += localTexWrites;
    g_statTexSkipped += localTexSkipped;
}

// ---------------------------------------------------------------------------
// Shared fast-path helpers
// ---------------------------------------------------------------------------

struct MaterialDipParams {
    int primitiveCount;
    int startIndexBase;
    int numVertices;
    int minIndex;
    int baseVertex;
    D3DPRIMITIVETYPE primType;
};

inline bool fetchMaterialDip(void* material, void** matVtbl, MaterialDipParams& out) {
    using IntSlotFn = int (__attribute__((thiscall)) *)(void*);
    out.primitiveCount = reinterpret_cast<IntSlotFn>(matVtbl[0x10 / 4])(material);
    if (out.primitiveCount <= 0) {
        out.primitiveCount = 0;
        return false;
    }
    out.startIndexBase = reinterpret_cast<IntSlotFn>(matVtbl[0x20 / 4])(material);
    out.numVertices    = reinterpret_cast<IntSlotFn>(matVtbl[0x08 / 4])(material);
    out.minIndex       = reinterpret_cast<IntSlotFn>(matVtbl[0x1C / 4])(material);
    out.baseVertex     = reinterpret_cast<IntSlotFn>(matVtbl[0x18 / 4])(material);
    out.primType       = static_cast<D3DPRIMITIVETYPE>(
        reinterpret_cast<IntSlotFn>(matVtbl[0x14 / 4])(material));
    return true;
}

inline void applyClipPlanes(IDirect3DDevice9* dev, const RenderQueueEntryRaw* e) {
    if (__builtin_expect(e->clipPlanes.first != e->clipPlanes.last, 0)) {
        const size_t planeCount = e->clipPlanes.size() / 16;
        const uint8_t* ptr = e->clipPlanes.first;
        for (size_t ci = 0; ci < planeCount; ++ci) {
            dev->SetClipPlane(static_cast<DWORD>(ci),
                              reinterpret_cast<const float*>(ptr + ci * 16));
        }
    }
}

inline bool flushPreDrawApply(void* sm, ID3DXEffect* eff) {
    bool committed = false;
    if (!g_effectDirty && g_effectManagerPtr && *g_effectManagerPtr) {
        auto* effMgr = static_cast<uint8_t*>(*g_effectManagerPtr);
        void*& activeEff = *reinterpret_cast<void**>(effMgr + 0xA0);
        if (activeEff == eff) {
            activeEff = nullptr;
            g_stateMgrPreDraw(sm);
            activeEff = eff;
            ++g_statCommitSkipped;
        } else {
            g_stateMgrPreDraw(sm);
            resetDirectCachesAfterPreDraw();
            ++g_statCommitRun;
            committed = true;
        }
    } else {
        g_stateMgrPreDraw(sm);
        g_effectDirty = false;
        resetDirectCachesAfterPreDraw();
        ++g_statCommitRun;
        committed = true;
    }
    g_materialStateDirty = false;
    return committed;
}

// ---------------------------------------------------------------------------
// RaShader vtable hooks
// ---------------------------------------------------------------------------

uint32_t __attribute__((thiscall)) hookRaShaderBegin(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    if (!g_lightMgrAttached) tryAttachLightManagerHook();
    g_activePlan = nullptr;
    g_pendingShader = nullptr;
    g_cachedMat.material = nullptr;
    resetAllPassCaches();

    uint32_t passes = g_origBegin(self, entry);
    if (passes == 1 && self && self->effect && self->activeTechnique && self->device) {
        const uint64_t key = (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self)) << 32) |
                             static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self->activeTechnique));
        auto it = g_planCache.find(key);
        if (it != g_planCache.end() && it->second.effect == self->effect) {
            g_activePlan = &it->second;
        } else {
            // Compile on first applyTemplate/applyInstance (after BeginPass(0) binds VS/PS!)
            g_pendingShader = self;
        }
    }
    return passes;
}

void __attribute__((thiscall)) hookRaShaderEnd(RaShaderRaw* self) {
    // Restore any texture stages bypassed directly onto D3D9 so StateManager's mirror stays 100% in sync.
    if (g_directTexTouchedMask != 0 && self && self->device && g_stateManagerPtr && *g_stateManagerPtr) {
        auto* smBase = static_cast<uint8_t*>(*g_stateManagerPtr);
        uint32_t mask = g_directTexTouchedMask;
        while (mask != 0) {
            const uint32_t st = static_cast<uint32_t>(__builtin_ctz(mask));
            mask &= (mask - 1u);
            auto* smTex = *reinterpret_cast<IDirect3DBaseTexture9**>(smBase + 0x1204 + 4 + st * 16);
            if (!(g_lastTexValidMask & (1u << st)) || g_lastTex[st] != smTex) {
                self->device->SetTexture(static_cast<DWORD>(st), smTex);
            }
        }
    }
    g_activePlan = nullptr;
    g_pendingShader = nullptr;
    g_cachedMat.material = nullptr;
    resetAllPassCaches();
    g_origEnd(self);
}

void __attribute__((thiscall)) hookRaShaderApplyTemplate(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    if (g_pendingShader == self && entry) {
        g_pendingShader = nullptr;
        g_activePlan = getOrCompilePlan(self, entry);
    }
    g_materialStateDirty = true;
    g_templateDirectDirty = true;
    if (g_activePlan && g_activePlan->canBypass && g_activePlan->shader == self && entry) {
        ++g_statBypassTemplate;
        if (!g_activePlan->templateFallbackOps.empty()) {
            executeDirectOps(self->device, self->effect, entry, g_activePlan->templateFallbackOps);
        }
        return;
    }
    g_effectDirty = true;
    g_origApplyTemplate(self, entry);
}

void __attribute__((thiscall)) hookRaShaderApplyInstance(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    if (g_pendingShader == self && entry) {
        g_pendingShader = nullptr;
        g_activePlan = getOrCompilePlan(self, entry);
    }
    if (g_activePlan && g_activePlan->canBypass && g_activePlan->shader == self && entry) {
        ++g_statBypassInstance;
        if (!g_activePlan->instanceFallbackOps.empty()) {
            executeDirectOps(self->device, self->effect, entry, g_activePlan->instanceFallbackOps);
        }

        // Preserve clip-plane upload from entry->lighting.tail0FC
        applyClipPlanes(self->device, entry);
        return;
    }
    g_origApplyInstance(self, entry);
}

void __attribute__((thiscall)) hookRaShaderDraw(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    if (!(g_activePlan && g_activePlan->canBypass && g_activePlan->shader == self && entry &&
          g_stateManagerPtr && *g_stateManagerPtr && g_stateMgrPreDraw)) {
        g_origDraw(self, entry);
        return;
    }

    void* material = entry->material;
    MaterialDipParams dip{};

    if (g_inWalkNearBucket && g_cachedMat.material == material) {
        if (!g_cachedMat.primitiveCount) return;
        dip.primitiveCount = g_cachedMat.primitiveCount;
        dip.startIndexBase = g_cachedMat.startIndexBase;
        dip.numVertices    = g_cachedMat.numVertices;
        dip.minIndex       = g_cachedMat.minIndex;
        dip.baseVertex     = g_cachedMat.baseVertex;
        dip.primType       = static_cast<D3DPRIMITIVETYPE>(g_cachedMat.primType);
    } else {
        void** slots = *static_cast<void***>(material);
        if (!fetchMaterialDip(material, slots, dip)) {
            if (g_inWalkNearBucket) {
                g_cachedMat.material = material;
                g_cachedMat.primitiveCount = 0;
            }
            return;
        }
        if (g_inWalkNearBucket) {
            g_cachedMat.material       = material;
            g_cachedMat.primitiveCount = dip.primitiveCount;
            g_cachedMat.startIndexBase = dip.startIndexBase;
            g_cachedMat.numVertices    = dip.numVertices;
            g_cachedMat.minIndex       = dip.minIndex;
            g_cachedMat.baseVertex     = dip.baseVertex;
            g_cachedMat.primType       = static_cast<int>(dip.primType);
        }
    }

    // 1. Flush StateManager (+ ID3DXEffect::CommitChanges()) ONLY when needed!
    //    Inside a same-material run, after draw #1 flushes streams/template/effect,
    //    draws #2..#N with !g_effectDirty && !g_materialStateDirty need NEITHER CommitChanges NOR preDrawApply!
    if (g_inWalkNearBucket && !g_effectDirty && !g_materialStateDirty) {
        ++g_statPreDrawSkipped;
        ++g_statCommitSkipped;
    } else {
        flushPreDrawApply(*g_stateManagerPtr, self->effect);
    }

    // 2. Upload direct template constants/textures on material switch (or after CommitChanges)
    if (g_templateDirectDirty) {
        if (!g_activePlan->directTemplateOps.empty()) {
            executeDirectOps(self->device, self->effect, entry, g_activePlan->directTemplateOps, g_activePlan->hasTemplateBytesOp);
        }
        g_templateDirectDirty = false;
    }

    // 3. Upload direct VS/PS instance float constants + LightMap texture AFTER preDrawApply()
    executeDirectOps(self->device, self->effect, entry, g_activePlan->directConstOps, g_activePlan->hasConstBytesOp);

    // 4. Issue DrawIndexedPrimitive directly.
    const int startIndex = dip.startIndexBase + static_cast<int>(entry->tail10C);
    self->device->DrawIndexedPrimitive(dip.primType, dip.baseVertex,
                                       static_cast<UINT>(dip.minIndex), static_cast<UINT>(dip.numVertices),
                                       static_cast<UINT>(startIndex), static_cast<UINT>(dip.primitiveCount));
}

// ---------------------------------------------------------------------------
// O(N) RenderQueue::drawWalkNear replacement (replaces retail O(N^2) material scan)
// ---------------------------------------------------------------------------

struct MatBucket {
    void* material;
    uint32_t head;
    uint32_t tail;
};

struct MatHashSlot {
    void* material;
    uint32_t bucketIdx;
    uint32_t gen;
};

constexpr uint32_t kWalkNearHashMask = 1023u;
MatHashSlot g_walkNearHash[kWalkNearHashMask + 1u];
uint32_t g_walkNearGen = 0;
std::vector<MatBucket> g_walkNearBuckets;
std::vector<uint32_t> g_walkNearNext;

struct WalkDefSortKey {
    uint8_t rank;
    uintptr_t sh;
    uintptr_t mat;
    uint32_t origIdx;
    RenderQueueEntryRaw* e;
};
std::vector<WalkDefSortKey> g_walkDefSortBuf;

inline bool canUseFastRaSlots(void** shVtbl, const RaShaderRaw* shader) {
    // Lazily resolve pr_qol.dll fast-loop bridge once on the first call.
    using FnPrQolGetRaFastLoopBridge =
        void (WINAPI *)(void** outApplyInst, void** outDraw,
                        const bool** outBmActive, const void* const** outBmShader);
    static bool s_qolBridgeResolved = false;
    static void* s_qolApplyInst = nullptr;
    static void* s_qolDraw = nullptr;
    static const bool* s_qolBmActive = nullptr;
    static const void* const* s_qolBmShader = nullptr;
    if (__builtin_expect(!s_qolBridgeResolved, 0)) {
        s_qolBridgeResolved = true;
        if (HMODULE qolMod = GetModuleHandleA("pr_qol.dll")) {
            auto getBridge = reinterpret_cast<FnPrQolGetRaFastLoopBridge>(
                reinterpret_cast<void*>(GetProcAddress(qolMod, "PrQol_GetRaFastLoopBridge")));
            if (getBridge) {
                getBridge(&s_qolApplyInst, &s_qolDraw, &s_qolBmActive, &s_qolBmShader);
            }
        }
    }
    if (shVtbl[0x10 / 4] == reinterpret_cast<void*>(&hookRaShaderApplyInstance) &&
        shVtbl[0x18 / 4] == reinterpret_cast<void*>(&hookRaShaderDraw)) {
        return true;
    }
    return (s_qolApplyInst && s_qolDraw && s_qolBmActive && s_qolBmShader &&
            shVtbl[0x10 / 4] == s_qolApplyInst &&
            shVtbl[0x18 / 4] == s_qolDraw &&
            !(*s_qolBmActive && *s_qolBmShader == shader));
}

void __attribute__((thiscall)) hookRenderQueueDrawWalkNear(void* rawSelf) {
    const int64_t t0 = qpcNowRa();
    auto* q = static_cast<uint8_t*>(rawSelf);
    if (!q || q[0x288] == 0) return; // !enabled

    auto& vec = *reinterpret_cast<VC71Vector<RenderQueueEntryRaw*>*>(q + 0x278);
    const uint32_t count = static_cast<uint32_t>(vec.size());
    if (count == 0) return;

    // Small queues (<= 8 entries): retail scan is <= 36 comparisons; skip hash setup.
    if (count <= 8 || !g_raBeginPass || !g_raEndPass) {
        g_origDrawWalkNear(rawSelf);
        g_ticksWalkNear += (qpcNowRa() - t0);
        return;
    }

    ++g_statWalkNearCalls;
    g_statWalkNearEntries += count;

    RenderQueueEntryRaw** items = vec.first;
    RenderQueueEntryRaw* firstNonNull = nullptr;
    for (uint32_t i = 0; i < count; ++i) {
        if (items[i]) { firstNonNull = items[i]; break; }
    }
    auto* shader = firstNonNull
        ? *reinterpret_cast<RaShaderRaw**>(reinterpret_cast<uint8_t*>(firstNonNull) + 0x138)
        : nullptr;
    if (!shader) {
        g_origDrawWalkNear(rawSelf);
        g_ticksWalkNear += (qpcNowRa() - t0);
        return;
    }

    // Build O(N) material buckets preserving exact first-seen material order & per-material entry order.
    if (++g_walkNearGen == 0) {
        std::memset(g_walkNearHash, 0, sizeof(g_walkNearHash));
        g_walkNearGen = 1;
    }
    const uint32_t gen = g_walkNearGen;
    g_walkNearBuckets.clear();
    if (g_walkNearNext.size() < count) g_walkNearNext.resize(count);
    uint32_t* const nextArr = g_walkNearNext.data();

    bool overflow = false;
    for (uint32_t i = 0; i < count; ++i) {
        if (i + 4u < count) {
            __builtin_prefetch(items[i + 4u], 0, 1);
        }
        RenderQueueEntryRaw* e = items[i];
        if (!e) continue;
        void* mat = e->material;
        uint32_t slot = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(mat) * 2654435761u) >> 22) & kWalkNearHashMask;
        uint32_t probed = 0;
        for (;;) {
            MatHashSlot& hs = g_walkNearHash[slot];
            if (hs.gen != gen) {
                const uint32_t bIdx = static_cast<uint32_t>(g_walkNearBuckets.size());
                hs.gen = gen;
                hs.material = mat;
                hs.bucketIdx = bIdx;
                g_walkNearBuckets.push_back(MatBucket{mat, i, i});
                break;
            }
            if (hs.material == mat) {
                MatBucket& b = g_walkNearBuckets[hs.bucketIdx];
                nextArr[b.tail] = i;
                b.tail = i;
                break;
            }
            slot = (slot + 1u) & kWalkNearHashMask;
            if (++probed > 256u) {
                overflow = true;
                break;
            }
        }
        if (overflow) break;
    }

    if (overflow) {
        g_origDrawWalkNear(rawSelf);
        g_ticksWalkNear += (qpcNowRa() - t0);
        return;
    }
    for (const auto& b : g_walkNearBuckets) {
        nextArr[b.tail] = 0xFFFFFFFFu;
    }

    // Store queue profiler at shader + 0x154 and begin pass 0 (exact match to 0x1003BD56..0x1003BD7F)
    *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(shader) + 0x154) = q + 0x10;
    void** shVtbl = *reinterpret_cast<void***>(shader);
    if (!reinterpret_cast<FnBegin>(shVtbl[0x08 / 4])(shader, firstNonNull)) {
        g_ticksWalkNear += (qpcNowRa() - t0);
        return;
    }
    g_raBeginPass(shader, 0);

    using FnApplyStreams = uint8_t (__attribute__((thiscall)) *)(void*, void*);
    const uint32_t numBuckets = static_cast<uint32_t>(g_walkNearBuckets.size());
    g_statWalkNearGroups += numBuckets;

    const bool fastRaSlotsOk =
        (g_stateManagerPtr && *g_stateManagerPtr && g_stateMgrPreDraw &&
         canUseFastRaSlots(*reinterpret_cast<void***>(shader), shader));

    // Phase 1F V2: Call-level batched hardware instancing (1 VB Lock/Unlock, 1 SetVertexShader,
    // deduped VDecl / StreamSourceFreq / World_PS / Lights_PS across ALL buckets in this drawWalkNear call).
    bool callInstActive = false;
    bool bucket0PreApplied = false;
    const PassPlan* callPlan = nullptr;
    IDirect3DVertexShader9* callOrigVs = nullptr;
    uint32_t callVbBaseOffset = 0;

    if (g_optInstancing && fastRaSlotsOk && !g_instProbeEnabled && count > numBuckets && numBuckets > 0) {
        const MatBucket& b0 = g_walkNearBuckets[0];
        void* mat0 = b0.material;
        void** mat0Vtbl = *reinterpret_cast<void***>(mat0);
        if (reinterpret_cast<FnApplyStreams>(mat0Vtbl[0x04 / 4])(mat0, shader) != 0) {
            bucket0PreApplied = true;
            g_materialStateDirty = true;
            g_cachedMat.material = nullptr;
            RenderQueueEntryRaw* fe0 = items[b0.head];
            shVtbl = *reinterpret_cast<void***>(shader);
            reinterpret_cast<FnApplyTemplate>(shVtbl[0x14 / 4])(shader, fe0);

            const PassPlan* plan0 = g_activePlan;
            if (plan0 && plan0->canBypass && plan0->shader == shader && plan0->instEligible &&
                (plan0->instanceFallbackOps.empty() || plan0->instanceFallbackOnlyRs)) {
                auto* smBase = static_cast<uint8_t*>(*g_stateManagerPtr);
                IDirect3DVertexShader9* origVs = *reinterpret_cast<IDirect3DVertexShader9**>(smBase + 0x1E80);
                IDirect3DDevice9* const dev = shader->device;
                if (origVs && ensureInstancedProgram(plan0, dev, origVs)) {
                    // Pre-scan all buckets into one flat array so we do ONE VB Lock/Unlock for the whole call.
                    g_instBucketBuf.clear();
                    g_instBucketRanges.resize(numBuckets);
                    uint32_t multiInstBuckets = 0;
                    uint8_t* const globalConstBlk =
                        g_raShaderConstantsPtr ? static_cast<uint8_t*>(*g_raShaderConstantsPtr) : nullptr;

                    for (uint32_t b = 0; b < numBuckets; ++b) {
                        const uint32_t startOff = static_cast<uint32_t>(g_instBucketBuf.size());
                        bool clipOrTail = false;
                        uint32_t ord = 0;
                        uint64_t k0 = 0;
                        bool allSameKey = true;

                        for (uint32_t k = g_walkNearBuckets[b].head; k != 0xFFFFFFFFu; ) {
                            const uint32_t nk = nextArr[k];
                            if (nk != 0xFFFFFFFFu) {
                                RenderQueueEntryRaw* ne = items[nk];
                                __builtin_prefetch(ne, 0, 1);
                                if (ne->objectParameters) __builtin_prefetch(ne->objectParameters, 0, 1);
                            }
                            RenderQueueEntryRaw* e = items[k];
                            if (!e->clipPlanes.empty() || e->tail10C != 0) {
                                clipOrTail = true;
                                break;
                            }
                            const uint64_t key = computeInstBatchKey(plan0, e, globalConstBlk);
                            if (ord == 0) k0 = key;
                            else if (key != k0) allSameKey = false;
                            g_instBucketBuf.push_back(InstSortEntry{key, ord++, e});
                            k = nk;
                        }

                        if (clipOrTail || ord == 0) {
                            g_instBucketBuf.resize(startOff);
                            g_instBucketRanges[b] = InstBucketRange{startOff, 0, false};
                        } else {
                            if (!allSameKey && ord >= 2u) {
                                std::sort(g_instBucketBuf.begin() + startOff,
                                          g_instBucketBuf.begin() + startOff + ord,
                                          [](const InstSortEntry& a, const InstSortEntry& c) {
                                              if (a.key != c.key) return a.key < c.key;
                                              return a.origIdx < c.origIdx;
                                          });
                            }
                            if (ord >= 2u) ++multiInstBuckets;
                            g_instBucketRanges[b] = InstBucketRange{startOff, ord, true};
                        }
                    }

                    const uint32_t totalPacked = static_cast<uint32_t>(g_instBucketBuf.size());
                    if (multiInstBuckets > 0 && totalPacked > 0) {
                        const uint32_t strideBytes = plan0->instProg.strideBytes;
                        const uint32_t totalBytes = totalPacked * strideBytes;
                        void* mapped = g_instVbRing.map(dev, totalBytes, callVbBaseOffset);
                        if (mapped) {
                            packInstancesToVb(static_cast<float*>(mapped), strideBytes / 4u,
                                              plan0->instPackSteps, g_instBucketBuf.data(), totalPacked);
                            g_instVbRing.unmap();
                            callInstActive = true;
                            callPlan = plan0;
                            callOrigVs = origVs;
                        } else {
                            ++g_statInstFallbacks;
                        }
                    }
                }
            }
        } else {
            // Bucket 0 stream-bind failed; let normal loop handle failedBucket = 0
            bucket0PreApplied = false;
        }
    }

    uint32_t failedBucket = numBuckets;
    if (callInstActive) {
        IDirect3DDevice9* const dev = shader->device;
        ID3DXEffect* const eff = shader->effect;
        auto* const smBase = static_cast<uint8_t*>(*g_stateManagerPtr);
        const uint32_t strideBytes = callPlan->instProg.strideBytes;

        bool instVsBound = false;
        IDirect3DVertexDeclaration9* lastBoundInstDecl = nullptr;
        IDirect3DVertexDeclaration9* lastOrigDecl = nullptr;
        uint8_t activeInstStream = 0xFF;
        uint32_t lastFreq0 = 0;
        bool stmWorldPsUploaded = false;
        bool stmLightsPsUploaded = false;
        uint32_t lastSunColor[4] = {};

        auto restoreInstState = [&]() {
            if (!instVsBound) return;
            if (lastFreq0 != 0) {
                dev->SetStreamSourceFreq(0, 1u);
                lastFreq0 = 0;
            }
            if (activeInstStream != 0xFF) {
                dev->SetStreamSourceFreq(activeInstStream, 1u);
                dev->SetStreamSource(activeInstStream, nullptr, 0, 0);
                activeInstStream = 0xFF;
            }
            if (lastOrigDecl) {
                dev->SetVertexDeclaration(lastOrigDecl);
            }
            dev->SetVertexShader(callOrigVs);
            instVsBound = false;
            lastBoundInstDecl = nullptr;
        };

        for (uint32_t b = 0; b < numBuckets; ++b) {
            const MatBucket& bucket = g_walkNearBuckets[b];
            void* mat = bucket.material;
            void** matVtbl = *reinterpret_cast<void***>(mat);
            RenderQueueEntryRaw* firstEntry = items[bucket.head];

            if (b > 0) {
                const bool applied = reinterpret_cast<FnApplyStreams>(matVtbl[0x04 / 4])(mat, shader) != 0;
                if (!applied) {
                    restoreInstState();
                    failedBucket = b;
                    break;
                }
                g_materialStateDirty = true;
                g_cachedMat.material = nullptr;
                shVtbl = *reinterpret_cast<void***>(shader);
                reinterpret_cast<FnApplyTemplate>(shVtbl[0x14 / 4])(shader, firstEntry);
            }

            const InstBucketRange& range = g_instBucketRanges[b];
            MaterialDipParams dip{};
            if (!fetchMaterialDip(mat, matVtbl, dip)) continue;

            if (range.eligible && g_activePlan == callPlan) {
                IDirect3DVertexDeclaration9* origDecl =
                    *reinterpret_cast<IDirect3DVertexDeclaration9**>(smBase + 0x1E78);
                uint8_t instStream = 0;
                IDirect3DVertexDeclaration9* instDecl = origDecl
                    ? g_instDeclCache.getOrCreate(dev, origDecl, callPlan->instProg, instStream)
                    : nullptr;

                if (instDecl) {
                    // If instStream changed, clear old stream freq & source BEFORE preDrawApply binds new streams.
                    if (activeInstStream != 0xFF && activeInstStream != instStream) {
                        dev->SetStreamSourceFreq(activeInstStream, 1u);
                        dev->SetStreamSource(activeInstStream, nullptr, 0, 0);
                        activeInstStream = 0xFF;
                    }

                    RenderQueueEntryRaw* rep0 = g_instBucketBuf[range.start].e;
                    if (!callPlan->instanceFallbackOps.empty()) {
                        executeDirectOps(dev, eff, rep0, callPlan->instanceFallbackOps);
                    }
                    // Suppress redundant StateManager::SetVertexDeclaration(origDecl) and SetVertexShader(origVs).
                    *reinterpret_cast<uint32_t*>(smBase + 0x1E7C) = 0u;
                    *reinterpret_cast<uint32_t*>(smBase + 0x1E84) = 0u;
                    if (flushPreDrawApply(*g_stateManagerPtr, eff)) {
                        stmWorldPsUploaded = false;
                        stmLightsPsUploaded = false;
                    }

                    if (g_templateDirectDirty) {
                        if (!callPlan->directTemplateOps.empty()) {
                            executeDirectOps(dev, eff, rep0, callPlan->directTemplateOps, callPlan->hasTemplateBytesOp);
                        }
                        g_templateDirectDirty = false;
                    }

                    lastOrigDecl = origDecl;
                    if (!instVsBound) {
                        dev->SetVertexShader(callPlan->instProg.instVs);
                        instVsBound = true;
                    }
                    if (instDecl != lastBoundInstDecl) {
                        dev->SetVertexDeclaration(instDecl);
                        lastBoundInstDecl = instDecl;
                    }
                    if (activeInstStream != instStream) {
                        dev->SetStreamSourceFreq(instStream, D3DSTREAMSOURCE_INSTANCEDATA | 1u);
                        activeInstStream = instStream;
                    }

                    const uint32_t rangeEnd = range.start + range.count;
                    uint32_t runStart = range.start;
                    while (runStart < rangeEnd) {
                        uint32_t runEnd = runStart + 1;
                        const uint64_t rKey = g_instBucketBuf[runStart].key;
                        while (runEnd < rangeEnd && g_instBucketBuf[runEnd].key == rKey) ++runEnd;
                        const uint32_t runLen = runEnd - runStart;
                        RenderQueueEntryRaw* rep = g_instBucketBuf[runStart].e;

                        if (runStart > range.start && !callPlan->instanceFallbackOps.empty()) {
                            executeDirectOps(dev, eff, rep, callPlan->instanceFallbackOps);
                            if (g_materialStateDirty) {
                                *reinterpret_cast<uint32_t*>(smBase + 0x1E7C) = 0u;
                                if (flushPreDrawApply(*g_stateManagerPtr, eff)) {
                                    stmWorldPsUploaded = false;
                                    stmLightsPsUploaded = false;
                                }
                            }
                        }

                        uploadInstBatchSharedState(dev, eff, callPlan, rep,
                                                   stmWorldPsUploaded, stmLightsPsUploaded, lastSunColor);

                        dev->SetStreamSource(instStream, g_instVbRing.vb,
                                             callVbBaseOffset + runStart * strideBytes, strideBytes);
                        if (runLen != lastFreq0) {
                            dev->SetStreamSourceFreq(0, D3DSTREAMSOURCE_INDEXEDDATA | runLen);
                            lastFreq0 = runLen;
                        }
                        dev->DrawIndexedPrimitive(dip.primType, dip.baseVertex,
                                                  static_cast<UINT>(dip.minIndex),
                                                  static_cast<UINT>(dip.numVertices),
                                                  static_cast<UINT>(dip.startIndexBase),
                                                  static_cast<UINT>(dip.primitiveCount));
                        ++g_statInstBatches;
                        g_statInstInstances += runLen;
                        if (runLen > 1u) g_statInstDrawsSaved += (runLen - 1u);
                        runStart = runEnd;
                    }

                    g_statBypassInstance += range.count;
                    if (range.count > 1u) {
                        g_statPreDrawSkipped += (range.count - 1u);
                        g_statCommitSkipped  += (range.count - 1u);
                    }
                    continue;
                }
            }

            // Rare ineligible bucket (e.g. clipPlanes / tail10C / decl miss): restore and run normal fast loop
            restoreInstState();
            stmWorldPsUploaded = false;
            stmLightsPsUploaded = false;
            uint32_t idx = bucket.head;
            uint64_t bucketCount = 0;
            const PassPlan* plan = g_activePlan;
            if (plan && plan->canBypass && plan->shader == shader &&
                (plan->instanceFallbackOps.empty() || plan->instanceFallbackOnlyRs)) {
                while (idx != 0xFFFFFFFFu) {
                    const uint32_t nextIdx = nextArr[idx];
                    RenderQueueEntryRaw* e = items[idx];
                    applyClipPlanes(dev, e);
                    if (!plan->instanceFallbackOps.empty()) {
                        executeDirectOps(dev, eff, e, plan->instanceFallbackOps);
                    }
                    if (bucketCount == 0 || g_materialStateDirty) {
                        flushPreDrawApply(*g_stateManagerPtr, eff);
                    }
                    if (g_templateDirectDirty) {
                        if (!plan->directTemplateOps.empty()) {
                            executeDirectOps(dev, eff, e, plan->directTemplateOps, plan->hasTemplateBytesOp);
                        }
                        g_templateDirectDirty = false;
                    }
                    executeDirectOps(dev, eff, e, plan->directConstOps, plan->hasConstBytesOp);
                    const int startIndex = dip.startIndexBase + static_cast<int>(e->tail10C);
                    dev->DrawIndexedPrimitive(dip.primType, dip.baseVertex,
                                              static_cast<UINT>(dip.minIndex), static_cast<UINT>(dip.numVertices),
                                              static_cast<UINT>(startIndex), static_cast<UINT>(dip.primitiveCount));
                    ++bucketCount;
                    idx = nextIdx;
                }
                g_statBypassInstance += bucketCount;
                if (bucketCount > 1) {
                    g_statPreDrawSkipped += (bucketCount - 1);
                    g_statCommitSkipped  += (bucketCount - 1);
                }
            } else {
                g_inWalkNearBucket = true;
                while (idx != 0xFFFFFFFFu) {
                    RenderQueueEntryRaw* e = items[idx];
                    reinterpret_cast<FnApplyInstance>(shVtbl[0x10 / 4])(shader, e);
                    reinterpret_cast<FnDraw>(shVtbl[0x18 / 4])(shader, e);
                    idx = nextArr[idx];
                }
                g_inWalkNearBucket = false;
                g_cachedMat.material = nullptr;
            }
        }

        restoreInstState();
    } else for (uint32_t b = 0; b < numBuckets; ++b) {
        const MatBucket& bucket = g_walkNearBuckets[b];
        void* mat = bucket.material;
        void** matVtbl = *reinterpret_cast<void***>(mat);
        RenderQueueEntryRaw* firstEntry = items[bucket.head];
        if (!(b == 0 && bucket0PreApplied)) {
            const bool applied = reinterpret_cast<FnApplyStreams>(matVtbl[0x04 / 4])(mat, shader) != 0;
            if (!applied) {
                // Ultra-rare stream-bind failure: end pass and let retail drawWalkNear handle remaining buckets.
                failedBucket = b;
                break;
            }
            g_materialStateDirty = true;
            g_cachedMat.material = nullptr;
            shVtbl = *reinterpret_cast<void***>(shader);
            reinterpret_cast<FnApplyTemplate>(shVtbl[0x14 / 4])(shader, firstEntry);
        }

        const PassPlan* plan = g_activePlan;
        const bool canFastLoop =
            (fastRaSlotsOk && plan && plan->canBypass && plan->shader == shader &&
             (plan->instanceFallbackOps.empty() || plan->instanceFallbackOnlyRs));

        if (canFastLoop) {
            // Fetch material DIP parameters ONCE for the entire bucket
            MaterialDipParams dip{};
            if (!fetchMaterialDip(mat, matVtbl, dip)) continue;

            IDirect3DDevice9* const dev = shader->device;
            ID3DXEffect* const eff = shader->effect;
            uint32_t idx = bucket.head;
            uint64_t bucketCount = 0;

            if (__builtin_expect(g_instProbeEnabled, 0)) {
                if (!plan->instanceFallbackOps.empty()) {
                    executeDirectOps(dev, eff, firstEntry, plan->instanceFallbackOps);
                }
                flushPreDrawApply(*g_stateManagerPtr, eff);
                probeAnalyzeWalkNearBucket(plan, dev, items, nextArr, bucket.head, dip.primitiveCount);
            }

            // Entry 0: flush StateManager::preDrawApply (skipping CommitChanges if !g_effectDirty) + template ops
            {
                RenderQueueEntryRaw* e = firstEntry;
                applyClipPlanes(dev, e);
                if (!plan->instanceFallbackOps.empty()) {
                    executeDirectOps(dev, eff, e, plan->instanceFallbackOps);
                }
                flushPreDrawApply(*g_stateManagerPtr, eff);

                if (g_templateDirectDirty) {
                    if (!plan->directTemplateOps.empty()) {
                        executeDirectOps(dev, eff, e, plan->directTemplateOps, plan->hasTemplateBytesOp);
                    }
                    g_templateDirectDirty = false;
                }
                executeDirectOps(dev, eff, e, plan->directConstOps, plan->hasConstBytesOp);

                const int startIndex = dip.startIndexBase + static_cast<int>(e->tail10C);
                dev->DrawIndexedPrimitive(dip.primType, dip.baseVertex,
                                          static_cast<UINT>(dip.minIndex), static_cast<UINT>(dip.numVertices),
                                          static_cast<UINT>(startIndex), static_cast<UINT>(dip.primitiveCount));
                ++bucketCount;
                idx = nextArr[idx];
            }

            // Entries 1..N: compact loop with zero virtual ApplyInstance/Draw calls and zero StateManager checks
            while (idx != 0xFFFFFFFFu) {
                const uint32_t nextIdx = nextArr[idx];
                RenderQueueEntryRaw* e = items[idx];
                if (nextIdx != 0xFFFFFFFFu) {
                    RenderQueueEntryRaw* ne = items[nextIdx];
                    __builtin_prefetch(ne, 0, 1);
                    if (ne->objectParameters) __builtin_prefetch(ne->objectParameters, 0, 1);
                }
                applyClipPlanes(dev, e);
                if (!plan->instanceFallbackOps.empty()) {
                    executeDirectOps(dev, eff, e, plan->instanceFallbackOps);
                    if (g_materialStateDirty) {
                        flushPreDrawApply(*g_stateManagerPtr, eff);
                    }
                }
                executeDirectOps(dev, eff, e, plan->directConstOps, plan->hasConstBytesOp);

                const int startIndex = dip.startIndexBase + static_cast<int>(e->tail10C);
                dev->DrawIndexedPrimitive(dip.primType, dip.baseVertex,
                                          static_cast<UINT>(dip.minIndex), static_cast<UINT>(dip.numVertices),
                                          static_cast<UINT>(startIndex), static_cast<UINT>(dip.primitiveCount));
                ++bucketCount;
                idx = nextIdx;
            }
            g_statBypassInstance += bucketCount;
            if (bucketCount > 1) {
                g_statPreDrawSkipped += (bucketCount - 1);
                g_statCommitSkipped  += (bucketCount - 1);
            }
        } else {
            if (__builtin_expect(g_instProbeEnabled && plan && plan->canBypass && plan->shader == shader, 0)) {
                MaterialDipParams dip{};
                fetchMaterialDip(mat, matVtbl, dip);
                // Ensure vertex declaration is applied before sampling once
                g_inWalkNearBucket = true;
                uint32_t idx = bucket.head;
                bool probed = false;
                while (idx != 0xFFFFFFFFu) {
                    RenderQueueEntryRaw* e = items[idx];
                    reinterpret_cast<FnApplyInstance>(shVtbl[0x10 / 4])(shader, e);
                    reinterpret_cast<FnDraw>(shVtbl[0x18 / 4])(shader, e);
                    if (!probed) {
                        probeAnalyzeWalkNearBucket(plan, shader->device, items, nextArr, bucket.head, dip.primitiveCount);
                        probed = true;
                    }
                    idx = nextArr[idx];
                }
                g_inWalkNearBucket = false;
                g_cachedMat.material = nullptr;
            } else {
                g_inWalkNearBucket = true;
                uint32_t idx = bucket.head;
                while (idx != 0xFFFFFFFFu) {
                    RenderQueueEntryRaw* e = items[idx];
                    reinterpret_cast<FnApplyInstance>(shVtbl[0x10 / 4])(shader, e);
                    reinterpret_cast<FnDraw>(shVtbl[0x18 / 4])(shader, e);
                    idx = nextArr[idx];
                }
                g_inWalkNearBucket = false;
                g_cachedMat.material = nullptr;
            }
        }
    }

    g_raEndPass(shader);
    shVtbl = *reinterpret_cast<void***>(shader);
    reinterpret_cast<FnEnd>(shVtbl[0x0C / 4])(shader);

    if (failedBucket < numBuckets) {
        // Reconstruct remaining un-drawn entries from buckets [failedBucket .. numBuckets-1]
        std::vector<RenderQueueEntryRaw*> rem;
        rem.reserve(count);
        for (uint32_t b = failedBucket; b < numBuckets; ++b) {
            uint32_t idx = g_walkNearBuckets[b].head;
            while (idx != 0xFFFFFFFFu) {
                rem.push_back(items[idx]);
                idx = nextArr[idx];
            }
        }
        const uint32_t w = static_cast<uint32_t>(rem.size());
        if (w > 0) {
            std::memcpy(items, rem.data(), w * sizeof(RenderQueueEntryRaw*));
            vec.last = vec.first + w;
            g_origDrawWalkNear(rawSelf);
        }
    }
    g_ticksWalkNear += (qpcNowRa() - t0);
}

inline void applyTransparentPassStates(void* sm) {
    // StateManager implements ID3DXEffectStateManager (COM __stdcall, slot +0x1C = SetRenderState)
    using FnSetRS = HRESULT (__stdcall *)(void*, DWORD, DWORD);
    void** vt = *reinterpret_cast<void***>(sm);
    auto setRS = reinterpret_cast<FnSetRS>(vt[0x1C / 4]);
    setRS(sm, 15, 1); // D3DRS_ALPHATESTENABLE = TRUE
    setRS(sm, 24, 0); // D3DRS_ALPHAREF = 0
    setRS(sm, 25, 5); // D3DRS_ALPHAFUNC = D3DCMP_GREATEREQUAL
    setRS(sm, 27, 1); // D3DRS_ALPHABLENDENABLE = TRUE
    setRS(sm, 19, 5); // D3DRS_SRCBLEND = D3DBLEND_SRCALPHA
    setRS(sm, 20, 6); // D3DRS_DESTBLEND = D3DBLEND_INVSRCALPHA
    std::memset(g_lastRsValid, 0, sizeof(g_lastRsValid));
}

void __attribute__((thiscall)) hookRenderQueueDrawWalkDefault(void* rawSelf) {
    auto* q = static_cast<uint8_t*>(rawSelf);
    if (!q || !g_raBeginPass || !g_raEndPass || !g_stateManagerPtr || !*g_stateManagerPtr) {
        g_origDrawWalkDefault(rawSelf);
        return;
    }

    auto& vec = *reinterpret_cast<VC71Vector<RenderQueueEntryRaw*>*>(q + 0x278);
    const uint32_t initialCount = static_cast<uint32_t>(vec.size());
    if (initialCount == 0) return;

    const int64_t t0 = qpcNowRa();
    ++g_statWalkDefCalls;
    g_statWalkDefEntries += initialCount;

    const uint32_t sharedKey = *reinterpret_cast<const uint32_t*>(q + 0x2AC);
    const bool transparentPass = (q[0x2A8] != 0);
    void* const sm = *g_stateManagerPtr;

    // For RSMTTransparency (transparentPass != 0, already sorted farther-first by retail flushWithArg),
    // coalesce distant (>= 48m) cross-fading entries into 24m depth slabs grouped by (shader, material).
    // Close objects (< 48m: glass/smoke/near foliage) stay in exact float-sorted back-to-front order!
    if (transparentPass && initialCount >= 16) {
        RenderQueueEntryRaw** items = vec.first;
        auto entryDist = [](const RenderQueueEntryRaw* e) -> float {
            const auto* op = static_cast<const uint8_t*>(e->objectParameters);
            return op ? *reinterpret_cast<const float*>(op + 0x220) : 0.0f;
        };
        auto shaderRank = [](const RenderQueueEntryRaw* e) -> uint8_t {
            const auto* sh = *reinterpret_cast<const RaShaderRaw* const*>(
                reinterpret_cast<const uint8_t*>(e) + 0x138);
            if (!sh) return 3;
            const char* nm = sh->name.c_str();
            if (!nm) return 3;
            // Draw trunks (0) before leaves (1) before everything else (2) within each distant slab
            if ((nm[0] == 't' || nm[0] == 'T') && (nm[1] == 'r' || nm[1] == 'R')) return 0;
            if ((nm[0] == 'l' || nm[0] == 'L') && (nm[1] == 'e' || nm[1] == 'E')) return 1;
            return 2;
        };

        uint32_t idx = 0;
        while (idx < initialCount) {
            const float d0 = entryDist(items[idx]);
            if (d0 < 48.0f) break; // Reached close transparent objects; keep exact order for remainder
            const int slab = static_cast<int>(d0 * (1.0f / 24.0f));
            uint32_t end = idx + 1;
            while (end < initialCount) {
                const float de = entryDist(items[end]);
                if (de < 48.0f || static_cast<int>(de * (1.0f / 24.0f)) != slab) break;
                ++end;
            }
            if (end - idx >= 2) {
                const uint32_t span = end - idx;
                g_walkDefSortBuf.resize(span);
                for (uint32_t k = 0; k < span; ++k) {
                    RenderQueueEntryRaw* e = items[idx + k];
                    const auto shAddr = *reinterpret_cast<const uintptr_t*>(
                        reinterpret_cast<const uint8_t*>(e) + 0x138);
                    g_walkDefSortBuf[k] = WalkDefSortKey{
                        shaderRank(e),
                        shAddr,
                        reinterpret_cast<uintptr_t>(e->material),
                        k,
                        e
                    };
                }
                std::sort(g_walkDefSortBuf.begin(), g_walkDefSortBuf.end(),
                          [](const WalkDefSortKey& a, const WalkDefSortKey& b) {
                              if (a.rank != b.rank) return a.rank < b.rank;
                              if (a.sh != b.sh) return a.sh < b.sh;
                              if (a.mat != b.mat) return a.mat < b.mat;
                              return a.origIdx < b.origIdx;
                          });
                for (uint32_t k = 0; k < span; ++k) {
                    items[idx + k] = g_walkDefSortBuf[k].e;
                }
            }
            idx = end;
        }
    }

    using FnApplyStreams = uint8_t (__attribute__((thiscall)) *)(void*, void*);

    RaShaderRaw* shader = nullptr;
    int begunPass = -1;
    int activePass = -1;
    uint32_t passCount = 0;
    void* lastMaterial = nullptr;
    void* lastMatParams = nullptr;
    uint32_t lastKey = 0;
    bool transparentStatesReady = false;

    for (uint32_t i = 0; ; ++i) {
        // Re-read size & pointer every iteration: a draw may append to this queue.
        if (i >= static_cast<uint32_t>(vec.size())) break;
        RenderQueueEntryRaw* e = vec.first[i];
        bool shaderChanged = false;

        auto* entryShader = *reinterpret_cast<RaShaderRaw**>(reinterpret_cast<uint8_t*>(e) + 0x138);
        uint32_t& entryKey = *reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(e) + 0x13C);
        if (sharedKey) entryKey = sharedKey;

        if (!(shader == entryShader && lastKey == entryKey)) {
            g_inWalkNearBucket = false;
            g_cachedMat.material = nullptr;
            if (shader) {
                if (activePass != -1) {
                    g_raEndPass(shader);
                    activePass = -1;
                }
                if (begunPass != -1) {
                    void** shVtbl = *reinterpret_cast<void***>(shader);
                    reinterpret_cast<FnEnd>(shVtbl[0x0C / 4])(shader);
                    begunPass = -1;
                }
            }
            shader = entryShader;
            lastKey = entryKey;
            lastMaterial = nullptr;
            lastMatParams = nullptr;
            transparentStatesReady = false;
            ++g_statWalkDefShaderSwitches;

            *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(shader) + 0x154) = q + 0x10;
            shaderChanged = true;
            void** shVtbl = *reinterpret_cast<void***>(shader);
            passCount = reinterpret_cast<FnBegin>(shVtbl[0x08 / 4])(shader, e);
            if (passCount) begunPass = 0;
        }

        if (passCount) {
            for (int pass = begunPass; pass < static_cast<int>(passCount); ++pass) {
                if (activePass != pass) {
                    if (activePass != -1) g_raEndPass(shader);
                    g_raBeginPass(shader, static_cast<uint32_t>(pass));
                    resetDirectCachesAfterPreDraw();
                    activePass = pass;
                    transparentStatesReady = false;
                    lastMaterial = nullptr;
                    lastMatParams = nullptr;
                }

                bool draw = false;
                bool sameMaterial = (!shaderChanged && lastMaterial == e->material);
                if (sameMaterial) {
                    draw = true;
                } else {
                    shaderChanged = false;
                    lastMatParams = nullptr;
                    g_cachedMat.material = nullptr;
                    void** matVtbl = *reinterpret_cast<void***>(e->material);
                    draw = (reinterpret_cast<FnApplyStreams>(matVtbl[0x04 / 4])(e->material, shader) != 0);
                    if (draw) {
                        lastMaterial = e->material;
                        g_materialStateDirty = true;
                    }
                }

                if (draw) {
                    void** shVtbl = *reinterpret_cast<void***>(shader);
                    if (sameMaterial && lastMatParams == e->materialParameters) {
                        ++g_statWalkDefTmplSkipped;
                    } else {
                        lastMatParams = e->materialParameters;
                        reinterpret_cast<FnApplyTemplate>(shVtbl[0x14 / 4])(shader, e);
                    }

                    const PassPlan* plan = g_activePlan;
                    if (passCount == 1 && plan && plan->canBypass && plan->shader == shader &&
                        plan->instanceFallbackOps.empty() && g_stateMgrPreDraw &&
                        canUseFastRaSlots(shVtbl, shader)) {
                        void** matVtbl = *reinterpret_cast<void***>(e->material);
                        MaterialDipParams dip{};
                        if (fetchMaterialDip(e->material, matVtbl, dip)) {
                            IDirect3DDevice9* const dev = shader->device;
                            ID3DXEffect* const eff = shader->effect;
                            void* const runMat = e->material;
                            void* const runMatParams = e->materialParameters;

                            auto emitFastEntry = [&](RenderQueueEntryRaw* fe, bool firstInRun) {
                                applyClipPlanes(dev, fe);
                                if (firstInRun) {
                                    if (transparentPass && (!transparentStatesReady || g_effectDirty)) {
                                        applyTransparentPassStates(sm);
                                        g_materialStateDirty = true;
                                        transparentStatesReady = true;
                                    }
                                    if (g_materialStateDirty) {
                                        flushPreDrawApply(sm, eff);
                                    } else {
                                        ++g_statPreDrawSkipped;
                                        ++g_statCommitSkipped;
                                    }
                                    if (g_templateDirectDirty) {
                                        if (!plan->directTemplateOps.empty()) {
                                            executeDirectOps(dev, eff, fe, plan->directTemplateOps, plan->hasTemplateBytesOp);
                                        }
                                        g_templateDirectDirty = false;
                                    }
                                } else {
                                    ++g_statPreDrawSkipped;
                                    ++g_statCommitSkipped;
                                }
                                executeDirectOps(dev, eff, fe, plan->directConstOps, plan->hasConstBytesOp);
                                const int startIndex = dip.startIndexBase + static_cast<int>(fe->tail10C);
                                dev->DrawIndexedPrimitive(dip.primType, dip.baseVertex,
                                                          static_cast<UINT>(dip.minIndex), static_cast<UINT>(dip.numVertices),
                                                          static_cast<UINT>(startIndex), static_cast<UINT>(dip.primitiveCount));
                            };

                            const uint32_t runStartIdx = i;
                            emitFastEntry(e, true);
                            uint64_t runCount = 1;
                            while (i + 1u < static_cast<uint32_t>(vec.size())) {
                                RenderQueueEntryRaw* ne = vec.first[i + 1u];
                                auto* nShader = *reinterpret_cast<RaShaderRaw**>(reinterpret_cast<uint8_t*>(ne) + 0x138);
                                uint32_t& nKey = *reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(ne) + 0x13C);
                                if (sharedKey) nKey = sharedKey;
                                if (nShader != shader || nKey != lastKey ||
                                    ne->material != runMat || ne->materialParameters != runMatParams) {
                                    break;
                                }
                                ++i;
                                ++g_statWalkDefTmplSkipped;
                                emitFastEntry(ne, false);
                                ++runCount;
                            }
                            if (__builtin_expect(g_instProbeEnabled, 0)) {
                                probeAnalyzeWalkDefaultRun(plan, dev, vec.first + runStartIdx,
                                                           static_cast<uint32_t>(runCount));
                            }
                            g_statBypassInstance += runCount;
                        }
                        continue;
                    }

                    reinterpret_cast<FnApplyInstance>(shVtbl[0x10 / 4])(shader, e);

                    if (transparentPass) {
                        if (!transparentStatesReady || g_effectDirty) {
                            applyTransparentPassStates(sm);
                            g_materialStateDirty = true;
                            transparentStatesReady = true;
                        }
                    }

                    g_inWalkNearBucket = (passCount == 1);
                    reinterpret_cast<FnDraw>(shVtbl[0x18 / 4])(shader, e);
                    g_inWalkNearBucket = false;
                }
            }
            begunPass = 0;
        }
    }

    g_inWalkNearBucket = false;
    g_cachedMat.material = nullptr;

    if (shader) {
        if (activePass != -1) g_raEndPass(shader);
        if (begunPass != -1) {
            void** shVtbl = *reinterpret_cast<void***>(shader);
            reinterpret_cast<FnEnd>(shVtbl[0x0C / 4])(shader);
        }
    }

    g_ticksWalkDef += (qpcNowRa() - t0);
}

} // namespace

bool installRaShaderHooks(HMODULE rendMod, const Config& cfg, LogFn logFn) {
    if (!rendMod || !cfg.optRaShader) return false;

    uint8_t* base = reinterpret_cast<uint8_t*>(rendMod);
    g_profileEnabled = cfg.logEnabled;
    g_raShaderConstantsPtr = reinterpret_cast<void**>(base + proffsets::renddx9::kGlobal_RaShaderConstants);
    g_stateManagerPtr = reinterpret_cast<void**>(base + proffsets::renddx9::kGlobal_StateManager);
    g_effectManagerPtr = reinterpret_cast<void**>(base + proffsets::renddx9::kGlobal_EffectManager);
    g_stateMgrPreDraw = reinterpret_cast<FnStateMgrPreDraw>(base + proffsets::renddx9::kFn_StateManagerPreDraw);
    g_raBeginPass = reinterpret_cast<FnBeginPass>(base + proffsets::renddx9::kFn_RaShader_BeginPass);
    g_raEndPass = reinterpret_cast<FnEndPass>(base + proffsets::renddx9::kFn_RaShader_EndPass);
    g_walkNearBuckets.reserve(512);
    g_walkNearNext.reserve(4096);

    using namespace proffsets::renddx9;
    g_vtVec4          = base + kVtable_RaParam_Vec4;
    g_vtTexture       = base + kVtable_RaParam_Texture;
    g_vtFloat         = base + kVtable_RaParam_Float;
    g_vtVec3          = base + kVtable_RaParam_Vec3;
    g_vtVec2          = base + kVtable_RaParam_Vec2;
    g_vtInt           = base + kVtable_RaParam_Int;
    g_vtEngineTexture = base + kVtable_RaParam_EngineTexture;
    g_vtBool               = base + kVtable_RaParam_Bool;
    g_vtFloatSplat         = base + kVtable_RaParam_FloatSplat;
    g_vtMatrixPointerArray = base + kVtable_RaParam_MatrixPointerArray;
    g_vtMat4               = base + kVtable_RaParam_Mat4;
    g_vtBytes              = base + kVtable_RaParam_Bytes;
    g_vtLightRecordPtr     = base + kVtable_RaParam_LightRecordPtr;

    int ok = 0;
    void* origBegin = nullptr;
    void* origEnd = nullptr;
    void* origInst = nullptr;
    void* origTmpl = nullptr;
    void* origDraw = nullptr;

    struct RaSlotSpec {
        int slotIdx;
        uintptr_t expectedFnRva;
        void* replacement;
        void** outOrig;
        const char* label;
    };
    const RaSlotSpec specs[5] = {
        {kSlot_RaShader_Begin,         kFn_RaShader_Begin,         reinterpret_cast<void*>(&hookRaShaderBegin),         &origBegin, "begin"},
        {kSlot_RaShader_End,           kFn_RaShader_End,           reinterpret_cast<void*>(&hookRaShaderEnd),           &origEnd,   "end"},
        {kSlot_RaShader_ApplyInstance, kFn_RaShader_ApplyInstance, reinterpret_cast<void*>(&hookRaShaderApplyInstance), &origInst,  "applyInstance"},
        {kSlot_RaShader_ApplyTemplate, kFn_RaShader_ApplyTemplate, reinterpret_cast<void*>(&hookRaShaderApplyTemplate), &origTmpl,  "applyTemplate"},
        {kSlot_RaShader_Draw,          kFn_RaShader_Draw,          reinterpret_cast<void*>(&hookRaShaderDraw),          &origDraw,  "draw"},
    };

    // Phase 1: validate all 5 vtable slots before patching any slot.
    void** raVtbl = reinterpret_cast<void**>(base + kVtable_RaShader);
    bool allValid = true;
    for (const auto& s : specs) {
        void* expectedFn = base + s.expectedFnRva;
        if (raVtbl[s.slotIdx] != expectedFn) {
            if (logFn) {
                logFn("skip RaShader vslot %s[%d]: actual %p != expected %p",
                      s.label, s.slotIdx, raVtbl[s.slotIdx], expectedFn);
            }
            allValid = false;
        }
    }

    // Phase 2: patch all 5 slots, rolling back on any failure.
    if (allValid) {
        for (int i = 0; i < 5; ++i) {
            const auto& s = specs[i];
            if (patchVtableSlot(raVtbl, static_cast<size_t>(s.slotIdx),
                                reinterpret_cast<uintptr_t>(base + s.expectedFnRva),
                                s.replacement, s.outOrig, logFn, s.label)) {
                ++ok;
            } else {
                for (int r = i - 1; r >= 0; --r) {
                    patchVtableSlotAt(&raVtbl[specs[r].slotIdx], 0, *specs[r].outOrig, nullptr);
                    *specs[r].outOrig = nullptr;
                }
                ok = 0;
                break;
            }
        }
    }

    g_origBegin = reinterpret_cast<FnBegin>(origBegin);
    g_origEnd = reinterpret_cast<FnEnd>(origEnd);
    g_origApplyInstance = reinterpret_cast<FnApplyInstance>(origInst);
    g_origApplyTemplate = reinterpret_cast<FnApplyTemplate>(origTmpl);
    g_origDraw = reinterpret_cast<FnDraw>(origDraw);

    void** rqVtbl = reinterpret_cast<void**>(base + kVtable_RenderQueue);
    void* origWalkNear = nullptr;
    bool okWalk = patchVtableSlot(rqVtbl, static_cast<size_t>(kSlot_RenderQueue_DrawWalkNear),
                                  reinterpret_cast<uintptr_t>(base + kFn_RenderQueue_DrawWalkNear),
                                  reinterpret_cast<const void*>(&hookRenderQueueDrawWalkNear),
                                  &origWalkNear, logFn, "RenderQueue::drawWalkNear");
    if (okWalk) {
        g_origDrawWalkNear = reinterpret_cast<FnDrawWalkNear>(origWalkNear);
    }

    void* origWalkDef = nullptr;
    bool okDef = patchVtableSlot(rqVtbl, static_cast<size_t>(kSlot_RenderQueue_DrawWalkDefault),
                                 reinterpret_cast<uintptr_t>(base + kFn_RenderQueue_DrawWalkDefault),
                                 reinterpret_cast<const void*>(&hookRenderQueueDrawWalkDefault),
                                 &origWalkDef, logFn, "RenderQueue::drawWalkDefault");
    if (okDef) {
        g_origDrawWalkDefault = reinterpret_cast<FnDrawWalkDefault>(origWalkDef);
    }

    g_optInstancing = cfg.optInstancing;

    char probeEnv[16] = {};
    if (GetEnvironmentVariableA("PR_OPTI_INST_PROBE", probeEnv, sizeof(probeEnv)) > 0 &&
        probeEnv[0] == '1') {
        g_instProbeEnabled = true;
    }

    if (logFn) {
        logFn("RaShader Phase 1C/1D/1E/1F hooks installed: %d/5 vtable slots, walkNear=%d walkDef=%d instancing=%d instProbe=%d",
              ok, okWalk ? 1 : 0, okDef ? 1 : 0, g_optInstancing ? 1 : 0, g_instProbeEnabled ? 1 : 0);
    }
    return ok == 5;
}

void resetRaShaderCaches() {
    for (auto& kv : g_planCache) {
        kv.second.instProg.release();
    }
    g_planCache.clear();
    g_instDeclCache.releaseAll();
    g_instVbRing.release();
    g_instCapsChecked = false;
    g_activePlan = nullptr;
    g_pendingShader = nullptr;
    g_cachedMat = CachedMaterialDip{};
    resetAllPassCaches();
}

void logRaShaderStats(LogFn logFn) {
    if (!logFn || g_statPlansCompiled == 0) return;
    const int64_t freq = qpcFreq();
    const double tickToMs = (freq > 0) ? (1000.0 / static_cast<double>(freq)) : 0.0;

    logFn("RaShader stats: plans=%llu (bypass=%llu stm=%llu fallback=%llu) "
          "tmplBypass=%llu instBypass=%llu constWrites=%llu constSkip=%llu texWrites=%llu texSkip=%llu "
          "effectFallbackOps=%llu deadSkip=%llu preDrawSkip=%llu commitSkip=%llu commitRun=%llu",
          static_cast<unsigned long long>(g_statPlansCompiled),
          static_cast<unsigned long long>(g_statPlansBypassed),
          static_cast<unsigned long long>(g_statPlansStm),
          static_cast<unsigned long long>(g_statPlansFallback),
          static_cast<unsigned long long>(g_statBypassTemplate),
          static_cast<unsigned long long>(g_statBypassInstance),
          static_cast<unsigned long long>(g_statConstWrites),
          static_cast<unsigned long long>(g_statConstSkipped),
          static_cast<unsigned long long>(g_statTexWrites),
          static_cast<unsigned long long>(g_statTexSkipped),
          static_cast<unsigned long long>(g_statEffectFallbackOps),
          static_cast<unsigned long long>(g_statDeadParamsSkipped),
          static_cast<unsigned long long>(g_statPreDrawSkipped),
          static_cast<unsigned long long>(g_statCommitSkipped),
          static_cast<unsigned long long>(g_statCommitRun));
    if (g_statWalkNearCalls > 0) {
        logFn("RenderQueue::drawWalkNear stats: calls=%llu entries=%llu groups=%llu (avgEntries=%.1f avgGroups=%.1f totalMs=%.2f)",
              static_cast<unsigned long long>(g_statWalkNearCalls),
              static_cast<unsigned long long>(g_statWalkNearEntries),
              static_cast<unsigned long long>(g_statWalkNearGroups),
              static_cast<double>(g_statWalkNearEntries) / static_cast<double>(g_statWalkNearCalls),
              static_cast<double>(g_statWalkNearGroups) / static_cast<double>(g_statWalkNearCalls),
              static_cast<double>(g_ticksWalkNear) * tickToMs);
    }
    if (g_statWalkDefCalls > 0) {
        logFn("RenderQueue::drawWalkDefault stats: calls=%llu entries=%llu switches=%llu tmplSkip=%llu (avgEntries=%.1f avgSw=%.1f totalMs=%.2f)",
              static_cast<unsigned long long>(g_statWalkDefCalls),
              static_cast<unsigned long long>(g_statWalkDefEntries),
              static_cast<unsigned long long>(g_statWalkDefShaderSwitches),
              static_cast<unsigned long long>(g_statWalkDefTmplSkipped),
              static_cast<double>(g_statWalkDefEntries) / static_cast<double>(g_statWalkDefCalls),
              static_cast<double>(g_statWalkDefShaderSwitches) / static_cast<double>(g_statWalkDefCalls),
              static_cast<double>(g_ticksWalkDef) * tickToMs);
    }
    if (g_statInstShadersBuilt > 0 || g_statInstShadersFailed > 0 || g_statInstBatches > 0) {
        logFn("RaShader Phase 1F instancing stats: vsBuilt=%llu vsFail=%llu batches=%llu instances=%llu drawsSaved=%llu fallbacks=%llu vbLocks=%llu vbDiscards=%llu",
              static_cast<unsigned long long>(g_statInstShadersBuilt),
              static_cast<unsigned long long>(g_statInstShadersFailed),
              static_cast<unsigned long long>(g_statInstBatches),
              static_cast<unsigned long long>(g_statInstInstances),
              static_cast<unsigned long long>(g_statInstDrawsSaved),
              static_cast<unsigned long long>(g_statInstFallbacks),
              static_cast<unsigned long long>(g_instVbRing.locks),
              static_cast<unsigned long long>(g_instVbRing.discards));
    }
    if (!g_compiledPlanSummary.empty()) {
        std::string line = "RaShader plans:";
        for (const auto& s : g_compiledPlanSummary) {
            line += " ";
            line += s;
        }
        logFn("%s", line.c_str());
    }
    if (g_instProbeEnabled && !g_instProbeMap.empty()) {
        std::vector<const InstProbeEntry*> rows;
        rows.reserve(g_instProbeMap.size());
        uint64_t totNearEnt = 0, totNearBkt = 0, totNearA = 0, totNearAGe2 = 0, totNearAGe4 = 0;
        uint64_t totNearB = 0, totNearBGe2 = 0, totNearBGe4 = 0, totNearC = 0;
        uint64_t totDefEnt = 0, totDefRuns = 0, totDefA = 0, totDefAGe2 = 0, totDefAGe4 = 0;
        uint64_t totDefB = 0, totDefBGe2 = 0, totDefBGe4 = 0;
        for (const auto& kv : g_instProbeMap) {
            const auto& r = kv.second;
            rows.push_back(&r);
            totNearEnt += r.nearEntries;
            totNearBkt += r.nearBuckets;
            totNearA += r.nearTierABatches;
            totNearAGe2 += r.nearTierASavedGe2;
            totNearAGe4 += r.nearTierASavedGe4;
            totNearB += r.nearTierBBatches;
            totNearBGe2 += r.nearTierBSavedGe2;
            totNearBGe4 += r.nearTierBSavedGe4;
            totNearC += r.nearTierCBatches;
            totDefEnt += r.defEntries;
            totDefRuns += r.defRuns;
            totDefA += r.defTierARuns;
            totDefAGe2 += r.defTierASavedGe2;
            totDefAGe4 += r.defTierASavedGe4;
            totDefB += r.defTierBRuns;
            totDefBGe2 += r.defTierBSavedGe2;
            totDefBGe4 += r.defTierBSavedGe4;
        }
        std::sort(rows.begin(), rows.end(), [](const InstProbeEntry* a, const InstProbeEntry* b) {
            return (a->nearEntries + a->defEntries) > (b->nearEntries + b->defEntries);
        });
        logFn("InstProbe TOTAL walkNear: entries=%llu buckets=%llu | TierA(VS-only)=%llu (save>=2:%llu %.1f%%, save>=4:%llu %.1f%%) | TierB(+PS)=%llu (save>=2:%llu %.1f%%, save>=4:%llu %.1f%%) | TierC(+Tex)=%llu (%.1f%%)",
              static_cast<unsigned long long>(totNearEnt),
              static_cast<unsigned long long>(totNearBkt),
              static_cast<unsigned long long>(totNearA),
              static_cast<unsigned long long>(totNearAGe2),
              totNearEnt ? (100.0 * totNearAGe2 / totNearEnt) : 0.0,
              static_cast<unsigned long long>(totNearAGe4),
              totNearEnt ? (100.0 * totNearAGe4 / totNearEnt) : 0.0,
              static_cast<unsigned long long>(totNearB),
              static_cast<unsigned long long>(totNearBGe2),
              totNearEnt ? (100.0 * totNearBGe2 / totNearEnt) : 0.0,
              static_cast<unsigned long long>(totNearBGe4),
              totNearEnt ? (100.0 * totNearBGe4 / totNearEnt) : 0.0,
              static_cast<unsigned long long>(totNearC),
              totNearEnt ? (100.0 * (totNearEnt - totNearC) / totNearEnt) : 0.0);
        logFn("InstProbe TOTAL walkDef: entries=%llu runs=%llu | TierA(VS-only)=%llu (save>=2:%llu %.1f%%, save>=4:%llu %.1f%%) | TierB(+PS)=%llu (save>=2:%llu %.1f%%, save>=4:%llu %.1f%%)",
              static_cast<unsigned long long>(totDefEnt),
              static_cast<unsigned long long>(totDefRuns),
              static_cast<unsigned long long>(totDefA),
              static_cast<unsigned long long>(totDefAGe2),
              totDefEnt ? (100.0 * totDefAGe2 / totDefEnt) : 0.0,
              static_cast<unsigned long long>(totDefAGe4),
              totDefEnt ? (100.0 * totDefAGe4 / totDefEnt) : 0.0,
              static_cast<unsigned long long>(totDefB),
              static_cast<unsigned long long>(totDefBGe2),
              totDefEnt ? (100.0 * totDefBGe2 / totDefEnt) : 0.0,
              static_cast<unsigned long long>(totDefBGe4),
              totDefEnt ? (100.0 * totDefBGe4 / totDefEnt) : 0.0);

        const size_t limit = std::min<size_t>(rows.size(), 18);
        for (size_t i = 0; i < limit; ++i) {
            const InstProbeEntry& r = *rows[i];
            std::string varPs;
            for (size_t p = 0; p < r.psOpNames.size() && p < 32; ++p) {
                if (r.varyingPsMask & (1u << p)) {
                    if (!varPs.empty()) varPs += ",";
                    varPs += r.psOpNames[p];
                }
            }
            const double avgTris = r.nearEntries ? (static_cast<double>(r.nearTris) / r.nearEntries) : 0.0;
            logFn("InstProbe[%zu] %s vs=%u.%u ps=%u.%u vdecl(el=%u,tc=0x%x,str=0x%x) | near=%llu(bkt=%llu,tris=%.0f,maxB=%u,maxA=%u) A_s2=%llu(%.1f%%) A_s4=%llu(%.1f%%) B_s2=%llu(%.1f%%) C_s=%llu(%.1f%%) clip=%llu tail=%llu | def=%llu A_s2=%llu B_s2=%llu | varPS=[%s] | ops=[%s]",
                  i, r.shaderName.c_str(),
                  (r.vsVersion >> 8) & 0xFFu, r.vsVersion & 0xFFu,
                  (r.psVersion >> 8) & 0xFFu, r.psVersion & 0xFFu,
                  r.vdeclElems, r.vdeclTexMask, r.vdeclStreamsMask,
                  static_cast<unsigned long long>(r.nearEntries),
                  static_cast<unsigned long long>(r.nearBuckets),
                  avgTris, r.nearMaxBucket, r.nearMaxTierA,
                  static_cast<unsigned long long>(r.nearTierASavedGe2),
                  r.nearEntries ? (100.0 * r.nearTierASavedGe2 / r.nearEntries) : 0.0,
                  static_cast<unsigned long long>(r.nearTierASavedGe4),
                  r.nearEntries ? (100.0 * r.nearTierASavedGe4 / r.nearEntries) : 0.0,
                  static_cast<unsigned long long>(r.nearTierBSavedGe2),
                  r.nearEntries ? (100.0 * r.nearTierBSavedGe2 / r.nearEntries) : 0.0,
                  static_cast<unsigned long long>(r.nearEntries - r.nearTierCBatches),
                  r.nearEntries ? (100.0 * (r.nearEntries - r.nearTierCBatches) / r.nearEntries) : 0.0,
                  static_cast<unsigned long long>(r.nearClipEntries),
                  static_cast<unsigned long long>(r.nearTailEntries),
                  static_cast<unsigned long long>(r.defEntries),
                  static_cast<unsigned long long>(r.defTierASavedGe2),
                  static_cast<unsigned long long>(r.defTierBSavedGe2),
                  varPs.c_str(),
                  r.instOpSummary.c_str());
        }
    }
    if (!g_fallbackNameCounts.empty()) {
        std::vector<std::pair<uint64_t, const char*>> top;
        top.reserve(g_fallbackNameCounts.size());
        for (const auto& kv : g_fallbackNameCounts) top.push_back({kv.second, kv.first.c_str()});
        std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::string line = "RaShader top fallback params:";
        const size_t lim = std::min<size_t>(top.size(), 10);
        for (size_t i = 0; i < lim; ++i) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), " %s=%llu", top[i].second, static_cast<unsigned long long>(top[i].first));
            line += buf;
        }
        logFn("%s", line.c_str());
    }
}

} // namespace propti
