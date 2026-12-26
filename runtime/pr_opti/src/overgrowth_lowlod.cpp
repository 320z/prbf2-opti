#include "overgrowth_internal.h"

#include <cmath>
#include <cstring>

#include "pr_patch.h"

namespace propti::og {

FnAtlasLookup g_atlasLookup = nullptr;
FnStrCtorCstr* g_iatStrCtorCstr = nullptr;
FnStrDtor* g_iatStrDtor = nullptr;
uint32_t g_geomFailStage = 0;
std::vector<OgCachedLodGeom> g_cachedLodGeoms;

// Resolve per-(geometryIndex, submesh) atlas UV rect & batch index ONCE per map load,
// using RendDX9's own MSVCP71 std::string ctor/dtor and TextureAtlas::getRect (0x10015910).
const OgCachedLodGeom* ensureCachedLodGeom(const OverGrowthRaw* self, int32_t gIdx) {
    const uint32_t typeCount = static_cast<uint32_t>(self->geometries.size());
    if (static_cast<uint32_t>(gIdx) >= typeCount) return nullptr;
    if (g_cachedLodGeoms.size() < typeCount) {
        g_cachedLodGeoms.resize(typeCount);
    }
    OgCachedLodGeom& cache = g_cachedLodGeoms[gIdx];
    void* lodGeom = self->geometries.first[gIdx].lod.geometry;
    if (cache.resolved && cache.lodGeom == lodGeom) {
        return cache.valid ? &cache : nullptr;
    }

    cache.lodGeom = lodGeom;
    cache.resolved = true;
    cache.valid = false;
    cache.submeshes.clear();

    if (!lodGeom || !g_atlasLookup || !g_iatStrCtorCstr || !g_iatStrDtor) { g_geomFailStage = 1; return nullptr; }
    FnStrCtorCstr fnStrCtor = *g_iatStrCtorCstr;
    FnStrDtor fnStrDtor = *g_iatStrDtor;
    if (!fnStrCtor || !fnStrDtor) { g_geomFailStage = 2; return nullptr; }

    using FnGetPtr = void* (__attribute__((thiscall)) *)(void*);
    void* lodTmpl = reinterpret_cast<FnGetPtr>(vtblOf(lodGeom)[0x38 / 4])(lodGeom);
    if (!lodTmpl) { g_geomFailStage = 3; return nullptr; }
    const auto* lgb = static_cast<const uint8_t*>(lodTmpl);
    if (!isReadable(lgb + 0xD0, sizeof(void*))) { g_geomFailStage = 3; return nullptr; }
    const uint8_t* pD0 = *reinterpret_cast<const uint8_t* const*>(lgb + 0xD0);
    if (!pD0 || !isReadable(pD0 + 0x04, sizeof(void*))) { g_geomFailStage = 4; return nullptr; }
    const uint8_t* pD4 = *reinterpret_cast<const uint8_t* const*>(pD0 + 0x04);
    if (!pD4 || !isReadable(pD4 + 0x04, 8)) { g_geomFailStage = 5; return nullptr; }
    const uint8_t* matFirst = *reinterpret_cast<const uint8_t* const*>(pD4 + 0x04);
    const uint8_t* matLast  = *reinterpret_cast<const uint8_t* const*>(pD4 + 0x08);
    if (!matFirst || matLast < matFirst) { g_geomFailStage = 6; return nullptr; }

    const ptrdiff_t matBytes = matLast - matFirst;
    const size_t subCount = static_cast<size_t>(matBytes) / 0x204u;
    if (subCount == 0u || subCount > 64u) { g_geomFailStage = 7; return nullptr; }

    void* atlas = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(self) + 0xFC);
    cache.submeshes.reserve(subCount);

    for (size_t s = 0; s < subCount; ++s) {
        const uint8_t* mat = matFirst + s * 0x204u;
        if (!isReadable(mat, 0x1ECu)) { g_geomFailStage = 8; return nullptr; }

        OgCachedSubmesh sm{};
        sm.verts = *reinterpret_cast<const float* const*>(mat + 0x1DC);
        sm.indices = *reinterpret_cast<const uint16_t* const*>(mat + 0x1E0);
        sm.vertCount = *reinterpret_cast<const int32_t*>(mat + 0x1E4);
        sm.idxCount = *reinterpret_cast<const int32_t*>(mat + 0x1E8);
        if (sm.vertCount < 0 || sm.idxCount < 0) { g_geomFailStage = 9; return nullptr; }
        if (sm.vertCount > 0 && (!sm.verts || !isReadable(sm.verts, static_cast<size_t>(sm.vertCount) * 0x20u))) {
            g_geomFailStage = 10; return nullptr;
        }
        if (sm.idxCount > 0 && (!sm.indices || !isReadable(sm.indices, static_cast<size_t>(sm.idxCount) * 2u))) {
            g_geomFailStage = 11; return nullptr;
        }

        const uint8_t* m28 = *reinterpret_cast<const uint8_t* const*>(mat + 0x28);
        if (!m28 || !isReadable(m28 + 0x2C, sizeof(void*))) { g_geomFailStage = 12; return nullptr; }
        const uint8_t* m2c = *reinterpret_cast<const uint8_t* const*>(m28 + 0x2C);
        if (!m2c || !isReadable(m2c + 0x58, sizeof(VC71String))) { g_geomFailStage = 13; return nullptr; }

        // Read & normalize slashes -> '/', lowercase (matches 0x100753E0/0x10076120), check "tile_"
        char norm[260];
        if (!readVc71String(reinterpret_cast<const VC71String*>(m2c + 0x58), norm, sizeof(norm) - 5u)) {
            g_geomFailStage = 14; return nullptr;
        }
        size_t rawLen = 0;
        for (; norm[rawLen] != '\0'; ++rawLen) {
            char c = norm[rawLen];
            if (c == '\\') norm[rawLen] = '/';
            else if (c >= 'A' && c <= 'Z') norm[rawLen] = static_cast<char>(c + ('a' - 'A'));
        }
        sm.batchIdx = (std::strstr(norm, "tile_") != nullptr) ? 1u : 0u;

        // Strip extension after last '/' and append ".dds" for atlas lookup
        const char* slash = std::strrchr(norm, '/');
        const char* base = slash ? (slash + 1) : norm;
        const char* dot = std::strrchr(base, '.');
        char ddsKey[264];
        const size_t stemLen = dot ? static_cast<size_t>(dot - norm) : rawLen;
        std::memcpy(ddsKey, norm, stemLen);
        std::memcpy(ddsKey + stemLen, ".dds", 5);

        if (atlas) {
            alignas(8) uint8_t vcStr[32]{};
            fnStrCtor(vcStr, ddsKey);
            const float* rect = g_atlasLookup(atlas, vcStr);
            if (rect && isReadable(rect, 16)) {
                sm.atlas[0] = rect[0];
                sm.atlas[1] = rect[1];
                sm.atlas[2] = rect[2];
                sm.atlas[3] = rect[3];
            }
            fnStrDtor(vcStr);
        }

        cache.submeshes.push_back(sm);
    }

    cache.valid = true;
    return &cache;
}

void packFastRebuildJob(OgFastRebuildJob& rj, const OgCachedLodGeom* lodGeoms, uint32_t typeCount) {
    rj.overflowed = 0u;
    rj.verts[0].clear();
    rj.verts[1].clear();
    rj.idxs[0].clear();
    rj.idxs[1].clear();

    OverGrowthCellRaw* cell = rj.job->cell;
    auto* batchA = static_cast<OverGrowthBatchRaw*>(cell->batches[0]);
    auto* batchB = static_cast<OverGrowthBatchRaw*>(cell->batches[1]);
    if (!batchA || !batchB) {
        rj.useRetail = 1u;
        return;
    }

    const int32_t maxV[2] = {batchA->maxVertCount, batchB->maxVertCount};
    const int32_t maxI[2] = {batchA->maxIdxCount, batchB->maxIdxCount};
    if (maxV[0] < 0 || maxV[1] < 0 || maxI[0] < 0 || maxI[1] < 0) {
        rj.overflowed = 1u;
        return;
    }

    const auto& newInsts = rj.job->newInsts;

    // Pre-pass: validate geometry indices and accumulate exact vertex/index counts
    // so output buffers resize once outside the per-instance loop.
    size_t sumV[2] = {0u, 0u};
    size_t sumI[2] = {0u, 0u};
    for (const OverGrowthInstanceRaw* inst : newInsts) {
        const uint32_t gIdx = static_cast<uint32_t>(inst->geometryIndex);
        if (gIdx >= typeCount) {
            rj.useRetail = 1u;
            return;
        }
        const OgCachedLodGeom& lg = lodGeoms[gIdx];
        if (!lg.valid) {
            rj.useRetail = 1u;
            return;
        }
        for (const OgCachedSubmesh& sm : lg.submeshes) {
            const uint8_t b = sm.batchIdx;
            if (static_cast<size_t>(sm.vertCount) > static_cast<size_t>(maxV[b]) - sumV[b] ||
                static_cast<size_t>(sm.idxCount) > static_cast<size_t>(maxI[b]) - sumI[b]) {
                rj.overflowed = 1u;
                return;
            }
            sumV[b] += static_cast<size_t>(sm.vertCount);
            sumI[b] += static_cast<size_t>(sm.idxCount);
        }
    }

    rj.verts[0].resize(sumV[0]);
    rj.verts[1].resize(sumV[1]);
    rj.idxs[0].resize(sumI[0]);
    rj.idxs[1].resize(sumI[1]);

    const float ox = rj.origin.x;
    const float oy = rj.origin.y;
    const float oz = rj.origin.z;
    constexpr float kPosScale = 109.22333526611328f;
    constexpr float kUvScale = 32767.0f;
    constexpr float kNormScale = 127.5f;

    size_t curV[2] = {0u, 0u};
    size_t curI[2] = {0u, 0u};
    OgPackedVert* vBase[2] = {rj.verts[0].data(), rj.verts[1].data()};
    uint16_t* iBase[2] = {rj.idxs[0].data(), rj.idxs[1].data()};

    for (const OverGrowthInstanceRaw* inst : newInsts) {
        const OgCachedLodGeom& lg = lodGeoms[static_cast<uint32_t>(inst->geometryIndex)];

        // Scaled 3x3 basis + translation (matches 0x10077FA0)
        const float* srcM = inst->transform.m;
        const float sc = inst->scale;
        const float m00 = srcM[0] * sc, m01 = srcM[1] * sc, m02 = srcM[2] * sc;
        const float m10 = srcM[4] * sc, m11 = srcM[5] * sc, m12 = srcM[6] * sc;
        const float m20 = srcM[8] * sc, m21 = srcM[9] * sc, m22 = srcM[10] * sc;
        const float tx = srcM[12], ty = srcM[13], tz = srcM[14];
        const int16_t shadowI16 = truncToI16(inst->shadow * kUvScale);

        for (const OgCachedSubmesh& sm : lg.submeshes) {
            const uint8_t b = sm.batchIdx;
            const size_t baseV = curV[b];
            const size_t baseI = curI[b];

            if (sm.vertCount > 0) {
                OgPackedVert* dst = vBase[b] + baseV;
                const float* src = sm.verts;
                const float a0 = sm.atlas[0], a1 = sm.atlas[1], a2 = sm.atlas[2], a3 = sm.atlas[3];
                for (int32_t v = 0; v < sm.vertCount; ++v, src += 8) {
                    const float px = src[0], py = src[1], pz = src[2];
                    const float wx = px * m00 + py * m10 + pz * m20 + tx - ox;
                    const float wy = px * m01 + py * m11 + pz * m21 + ty - oy;
                    const float wz = px * m02 + py * m12 + pz * m22 + tz - oz;

                    const float su = clampFloat(src[6], -1.0f, 1.0f);
                    const float sv = clampFloat(src[7], -1.0f, 1.0f);

                    const float nx = src[3], ny = src[4], nz = src[5];
                    float wnx = nx * m00 + ny * m10 + nz * m20;
                    float wny = nx * m01 + ny * m11 + nz * m21;
                    float wnz = nx * m02 + ny * m12 + nz * m22;
                    const float nLenSq = wnx * wnx + wny * wny + wnz * wnz;
                    if (nLenSq > 1.0e-12f) {
                        const float invLen = 1.0f / std::sqrt(nLenSq);
                        wnx *= invLen;
                        wny *= invLen;
                        wnz *= invLen;
                    }

                    OgPackedVert& pv = dst[v];
                    pv.px = truncToI16(wx * kPosScale);
                    pv.py = truncToI16(wy * kPosScale);
                    pv.pz = truncToI16(wz * kPosScale);
                    pv.shadow = shadowI16;
                    pv.nz = truncToU8((wnz + 1.0f) * kNormScale);
                    pv.ny = truncToU8((wny + 1.0f) * kNormScale);
                    pv.nx = truncToU8((wnx + 1.0f) * kNormScale);
                    pv.pad = 0u;
                    pv.u = truncToI16((su * a0 + a2) * kUvScale);
                    pv.v = truncToI16((sv * a1 + a3) * kUvScale);
                }
                curV[b] = baseV + static_cast<size_t>(sm.vertCount);
            }

            if (sm.idxCount > 0) {
                if (baseV > 65535u) {
                    rj.overflowed = 1u;
                    return;
                }
                uint16_t* dstI = iBase[b] + baseI;
                const uint16_t* srcI = sm.indices;
                const uint16_t vOff = static_cast<uint16_t>(baseV);
                for (int32_t k = 0; k < sm.idxCount; ++k) {
                    dstI[k] = static_cast<uint16_t>(srcI[k] + vOff);
                }
                curI[b] = baseI + static_cast<size_t>(sm.idxCount);
            }
        }
    }
}

void ogPackCellWorkerSlice(uint32_t begin, uint32_t end, uint32_t /*workerIdx*/, void* rawCtx) {
    auto* ctx = static_cast<const OgPackCtx*>(rawCtx);
    for (uint32_t i = begin; i < end; ++i) {
        packFastRebuildJob(ctx->jobs[ctx->indices[i]], ctx->lodGeoms, ctx->typeCount);
    }
}

bool uploadBatchBuffers(OverGrowthBatchRaw* batch,
                        const std::vector<OgPackedVert>& verts,
                        const std::vector<uint16_t>& idxs) {
    if (!batch) return false;
    if (verts.empty() || idxs.empty()) {
        batch->curVertCount = 0;
        batch->curIdxCount = 0;
        return true;
    }
    if (!batch->vb || !batch->ib) return false;
    const uint32_t vCount = static_cast<uint32_t>(verts.size());
    const uint32_t iCount = static_cast<uint32_t>(idxs.size());
    if (static_cast<int32_t>(vCount) > batch->maxVertCount ||
        static_cast<int32_t>(iCount) > batch->maxIdxCount) {
        return false;
    }

    const uint32_t vBytes = vCount * sizeof(OgPackedVert);
    const uint32_t iBytes = iCount * sizeof(uint16_t);
    void* vbDst = nullptr;
    void* ibDst = nullptr;
    void** vbVt = vtblOf(batch->vb);
    void** ibVt = vtblOf(batch->ib);
    auto vbLock = reinterpret_cast<FnD3DBufLock>(vbVt[0x2C / 4]);
    auto vbUnlock = reinterpret_cast<FnD3DBufUnlock>(vbVt[0x30 / 4]);
    auto ibLock = reinterpret_cast<FnD3DBufLock>(ibVt[0x2C / 4]);
    auto ibUnlock = reinterpret_cast<FnD3DBufUnlock>(ibVt[0x30 / 4]);

    if (vbLock(batch->vb, 0u, vBytes, &vbDst, 0u) < 0 || !vbDst) {
        return false;
    }
    if (ibLock(batch->ib, 0u, iBytes, &ibDst, 0u) < 0 || !ibDst) {
        vbUnlock(batch->vb);
        return false;
    }

    std::memcpy(vbDst, verts.data(), vBytes);
    std::memcpy(ibDst, idxs.data(), iBytes);
    ibUnlock(batch->ib);
    vbUnlock(batch->vb);

    batch->curVertCount = static_cast<int32_t>(vCount);
    batch->curIdxCount = static_cast<int32_t>(iCount);
    return true;
}

// Exact read-only diff against cell->lowLodInsts to avoid retail updateCellLowLod's
// per-instance virtual call + x87 fdivp when membership and flags are unchanged.
// When outNewInsts is provided and a mismatch is found, populates *outNewInsts in the
// same single pass so the main thread never recomputes drawRadSq / distSq / inClose.
bool cellLowLodMatchesExact(const OverGrowthCellRaw* cell,
                            const OverGrowthPatchRaw* patch,
                            const Vec3& camPos,
                            const std::vector<TypeCullMeta>& typeMeta,
                            std::vector<OverGrowthInstanceRaw*>* outNewInsts,
                            uint8_t* outInvalidGeom) {
    if (outInvalidGeom) *outInvalidGeom = 0u;

    OverGrowthInstanceRaw* instBeg = patch->instances.first;
    OverGrowthInstanceRaw* instEnd = patch->instances.last;
    const size_t patchInstCount = instBeg ? static_cast<size_t>(instEnd - instBeg) : 0;

    OverGrowthInstanceRaw* const* lowBeg = cell->lowLodInsts.first;
    const size_t lowSize = cell->lowLodInsts.size();
    const uint32_t typeCount = static_cast<uint32_t>(typeMeta.size());

    size_t idx = 0;
    bool matched = true;
    for (size_t i = 0; i < patchInstCount; ++i) {
        OverGrowthInstanceRaw* inst = &instBeg[i];
        const uint32_t gIdx = static_cast<uint32_t>(inst->geometryIndex);
        if (gIdx >= typeCount) {
            if (outInvalidGeom) *outInvalidGeom = 1u;
            if (outNewInsts) outNewInsts->clear();
            return false;
        }
        const TypeCullMeta& tm = typeMeta[gIdx];
        const float drawRad = tm.cullRadiusScale * inst->cullRadius + tm.extraDist;
        const float drawRadSq = drawRad * drawRad;
        const float dx = camPos.x - inst->transform.m[12];
        const float dy = camPos.y - inst->transform.m[13];
        const float dz = camPos.z - inst->transform.m[14];
        const float distSq = dx * dx + dy * dy + dz * dz;
        // Matches retail: distSq / (drawRad * drawRad) <= 1.0f
        // (drawRad == 0 or underflow to 0 -> Inf/NaN -> false; negative drawRad squares positive).
        const bool inClose = (drawRadSq > 0.0f) && (distSq <= drawRadSq);

        if (matched) {
            if (idx < lowSize) {
                if (inClose) {
                    if (lowBeg[idx] == inst) {
                        if (!outNewInsts) return false;
                        matched = false;
                        outNewInsts->clear();
                        if (outNewInsts->capacity() < patchInstCount) {
                            outNewInsts->reserve(patchInstCount);
                        }
                        if (idx > 0u) outNewInsts->insert(outNewInsts->end(), lowBeg, lowBeg + idx);
                    }
                } else {
                    if (lowBeg[idx] != inst) {
                        if (!outNewInsts) return false;
                        matched = false;
                        outNewInsts->clear();
                        if (outNewInsts->capacity() < patchInstCount) {
                            outNewInsts->reserve(patchInstCount);
                        }
                        if (idx > 0u) outNewInsts->insert(outNewInsts->end(), lowBeg, lowBeg + idx);
                        outNewInsts->push_back(inst);
                    } else {
                        ++idx;
                    }
                }
            } else {
                if (!inClose) {
                    if (!outNewInsts) return false;
                    matched = false;
                    outNewInsts->clear();
                    if (outNewInsts->capacity() < patchInstCount) {
                        outNewInsts->reserve(patchInstCount);
                    }
                    if (idx > 0u) outNewInsts->insert(outNewInsts->end(), lowBeg, lowBeg + idx);
                    outNewInsts->push_back(inst);
                }
            }
        } else {
            if (!inClose) {
                outNewInsts->push_back(inst);
            }
        }
    }

    if (!matched) {
        return false;
    }

    const uint8_t expHasClose = (patchInstCount != lowSize) ? 1u : 0u;
    const uint8_t expEmpty = (lowSize == 0 || patchInstCount == 0) ? 1u : 0u;
    if (idx == lowSize && cell->hasCloseOverride == expHasClose && cell->empty == expEmpty) {
        return true;
    }
    if (outNewInsts) {
        if (idx > 0u) {
            outNewInsts->assign(lowBeg, lowBeg + idx);
        } else {
            outNewInsts->clear();
        }
    }
    return false;
}

static void buildLowLodInstsForChangedPatch(LowLodJob& job,
                                            const Vec3& camPos,
                                            const std::vector<TypeCullMeta>& typeMeta) {
    job.needsRebuild = 1u;
    job.invalidGeom = 0u;
    job.newInsts.clear();

    OverGrowthInstanceRaw* instBeg = job.patch->instances.first;
    const size_t patchInstCount = instBeg ? static_cast<size_t>(job.patch->instances.last - instBeg) : 0u;
    if (patchInstCount == 0u) return;

    const uint32_t typeCount = static_cast<uint32_t>(typeMeta.size());
    if (job.newInsts.capacity() < patchInstCount) {
        job.newInsts.reserve(patchInstCount);
    }
    for (size_t i = 0; i < patchInstCount; ++i) {
        OverGrowthInstanceRaw* inst = &instBeg[i];
        const uint32_t gIdx = static_cast<uint32_t>(inst->geometryIndex);
        if (gIdx >= typeCount) {
            job.invalidGeom = 1u;
            job.newInsts.clear();
            return;
        }
        const TypeCullMeta& tm = typeMeta[gIdx];
        const float drawRad = tm.cullRadiusScale * inst->cullRadius + tm.extraDist;
        const float drawRadSq = drawRad * drawRad;
        const float dx = camPos.x - inst->transform.m[12];
        const float dy = camPos.y - inst->transform.m[13];
        const float dz = camPos.z - inst->transform.m[14];
        const float distSq = dx * dx + dy * dy + dz * dz;
        const bool inClose = (drawRadSq > 0.0f) && (distSq <= drawRadSq);
        if (!inClose) {
            job.newInsts.push_back(inst);
        }
    }
}

void lowLodEvalWorkerSlice(uint32_t begin, uint32_t end, uint32_t /*workerIdx*/, void* rawCtx) {
    auto* ctx = static_cast<LowLodCtx*>(rawCtx);
    LowLodJob* jobs = ctx->jobs;
    const Vec3 camPos = ctx->camPos;
    const std::vector<TypeCullMeta>& typeMeta = *ctx->typeMeta;
    for (uint32_t i = begin; i < end; ++i) {
        LowLodJob& job = jobs[i];
        if (job.patchChanged) {
            buildLowLodInstsForChangedPatch(job, camPos, typeMeta);
        } else {
            job.invalidGeom = 0u;
            job.needsRebuild = cellLowLodMatchesExact(
                job.cell, job.patch, camPos, typeMeta, &job.newInsts, &job.invalidGeom) ? 0u : 1u;
        }
    }
}

void resetLowLodCaches() {
    g_cachedLodGeoms.clear();
}

} // namespace propti::og
