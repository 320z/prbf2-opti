#ifdef PR_OPTI_WITH_INST_PROBE

#include "ra_internal.h"

#include <algorithm>
#include <cstdio>

namespace propti::ra {

static bool g_instProbeEnabled = false;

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
    uint64_t nearTierABatches = 0;
    uint64_t nearTierASavedGe2 = 0;
    uint64_t nearTierASavedGe4 = 0;
    uint64_t nearTierBBatches = 0;
    uint64_t nearTierBSavedGe2 = 0;
    uint64_t nearTierBSavedGe4 = 0;
    uint64_t nearTierCBatches = 0;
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

static std::unordered_map<std::string, InstProbeEntry> g_instProbeMap;
static std::vector<uint64_t> g_probeKeysA;
static std::vector<uint64_t> g_probeKeysB;
static std::vector<uint64_t> g_probeKeysC;

void initInstProbe() {
    char probeEnv[16] = {};
    if (GetEnvironmentVariableA("PR_OPTI_INST_PROBE", probeEnv, sizeof(probeEnv)) > 0 &&
        probeEnv[0] == '1') {
        g_instProbeEnabled = true;
    }
}

bool isInstProbeEnabled() noexcept {
    return g_instProbeEnabled;
}

static inline const char* metaDebugName(const std::vector<DirectOpMeta>& metas, uint32_t idx, const char* fallback) {
    if (idx < metas.size() && metas[idx].debugName[0]) {
        return metas[idx].debugName;
    }
    return fallback;
}

void populatePlanProbeSummary(PassPlan& plan,
                              const std::string& shaderName,
                              uint32_t vsVer,
                              uint32_t psVer) {
    plan.shaderName = shaderName;
    plan.vsVersion = vsVer;
    plan.psVersion = psVer;
    if (!g_instProbeEnabled) return;

    std::string s;
    auto appendOps = [&](const std::vector<DirectOp>& ops,
                         const std::vector<DirectOpMeta>& metas,
                         const char* prefix) {
        for (const auto& op : ops) {
            if (!s.empty()) s += ",";
            char obuf[112];
            if (op.kind == HolderKind::FusedMat4Pair) {
                std::snprintf(obuf, sizeof(obuf), "%s%s+M2(V:c%d[%u+%u],P:%d/%d)",
                              prefix, metaDebugName(metas, op.metaIdx, "M1"),
                              op.vsReg, op.vsCount, op.u.fused.vsCount2,
                              op.psReg, op.u.fused.psReg2);
            } else if (op.kind == HolderKind::Texture || op.kind == HolderKind::EngineTexture) {
                std::snprintf(obuf, sizeof(obuf), "%s%s(T:s%d)",
                              prefix, metaDebugName(metas, op.metaIdx, "tex"), op.u.samplerStage);
            } else if (op.kind == HolderKind::RenderStateBool || op.kind == HolderKind::RenderStateInt) {
                std::snprintf(obuf, sizeof(obuf), "%s%s(RS:%u)",
                              prefix, metaDebugName(metas, op.metaIdx, "rs"), op.u.rs.rsD3dState);
            } else {
                std::snprintf(obuf, sizeof(obuf), "%s%s(V:%d[%u],P:%d[%u])",
                              prefix, metaDebugName(metas, op.metaIdx, "op"),
                              op.vsReg, op.vsCount, op.psReg, op.psCount);
            }
            s += obuf;
        }
    };
    appendOps(plan.directConstOps, plan.directConstMetas, "");
    appendOps(plan.instanceFallbackOps, plan.instanceFallbackMetas, "FB:");
    plan.instOpSummary = std::move(s);
}

static inline uint64_t fnvMixBytes(uint64_t h, const void* ptr, size_t n) {
    const auto* p = static_cast<const uint8_t*>(ptr);
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static inline uint64_t fnvMixU64(uint64_t h, uint64_t v) {
    return fnvMixBytes(h, &v, sizeof(v));
}

static void probeComputeEntryKeys(const PassPlan* plan,
                                  RenderQueueEntryRaw* e,
                                  uint64_t& outKeyA,
                                  uint64_t& outKeyB,
                                  uint64_t& outKeyC,
                                  uint64_t* perPsHashes,
                                  size_t maxPsHashes,
                                  size_t& outPsCount) {
    using namespace proffsets::renddx9;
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
        getGlobalConstBlock(g_raShaderConstantsPtr),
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
                hB = fnvMixU64(hB, static_cast<uint64_t>(op.u.samplerStage));
                hB = fnvMixU64(hB, reinterpret_cast<uintptr_t>(tex));
                break;
            }
            case HolderKind::EngineTexture: {
                const uint8_t* engTex = *reinterpret_cast<const uint8_t* const*>(payload);
                void* tex = engTex ? *reinterpret_cast<void* const*>(engTex + kEngineTex_BaseTexOff) : nullptr;
                hB = fnvMixU64(hB, static_cast<uint64_t>(op.u.samplerStage));
                hB = fnvMixU64(hB, reinterpret_cast<uintptr_t>(tex));
                break;
            }
            case HolderKind::RenderStateBool: {
                uint64_t v = (*payload != 0) ? 1u : 0u;
                hB = fnvMixU64(hB, (static_cast<uint64_t>(op.u.rs.rsD3dState) << 8) | v);
                break;
            }
            case HolderKind::RenderStateInt: {
                uint64_t v = static_cast<uint32_t>(*reinterpret_cast<const int32_t*>(payload));
                hB = fnvMixU64(hB, (static_cast<uint64_t>(op.u.rs.rsD3dState) << 32) | v);
                break;
            }
            case HolderKind::FusedMat4Pair: {
                if (op.psReg >= 0) {
                    uint64_t ph = fnvMixBytes(kBasis, payload, 64);
                    hA = fnvMixU64(hA, ph);
                    if (outPsCount < maxPsHashes) perPsHashes[outPsCount++] = ph;
                }
                if (op.u.fused.psReg2 >= 0) {
                    uint8_t* block2 = blocks[op.u.fused.blockIdx2];
                    uint64_t ph = block2 ? fnvMixBytes(kBasis, block2 + op.u.fused.byteOffset2 + 4, 64) : 0ULL;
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
                    const uint8_t* first = *reinterpret_cast<const uint8_t* const*>(holder + kParamBytes_FirstOff);
                    const uint8_t* last  = *reinterpret_cast<const uint8_t* const*>(holder + kParamBytes_LastOff);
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

static InstProbeEntry& probeGetOrInitEntry(const PassPlan* plan, IDirect3DDevice9* dev) {
    auto& st = g_instProbeMap[plan->shaderName];
    if (st.shaderName.empty()) {
        st.shaderName = plan->shaderName;
        st.vsVersion = plan->vsVersion;
        st.psVersion = plan->psVersion;
        st.instOpSummary = plan->instOpSummary;
        for (const DirectOp& op : plan->directConstOps) {
            if (op.kind == HolderKind::FusedMat4Pair) {
                const char* nm = metaDebugName(plan->directConstMetas, op.metaIdx, nullptr);
                if (op.psReg >= 0) st.psOpNames.emplace_back(nm ? nm : "mat1");
                if (op.u.fused.psReg2 >= 0) st.psOpNames.emplace_back(std::string(nm ? nm : "mat") + "_2");
            } else if (op.psReg >= 0) {
                st.psOpNames.emplace_back(metaDebugName(plan->directConstMetas, op.metaIdx, "psOp"));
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

void logInstProbeStats(LogFn logFn) {
    if (!logFn || !g_instProbeEnabled || g_instProbeMap.empty()) return;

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

} // namespace propti::ra

#endif // PR_OPTI_WITH_INST_PROBE
