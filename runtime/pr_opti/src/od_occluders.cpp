#include "od_internal.h"

#include <cmath>

namespace propti::od {

std::vector<Plane3> g_flatPlanes;
std::vector<OccluderRange> g_flatRanges;
uint64_t g_statBuildCalls = 0;
uint64_t g_statOccludersBuilt = 0;
uint64_t g_statCullCalls = 0;
uint64_t g_statCullTested = 0;
uint64_t g_statCullHidden = 0;
uint64_t g_statMtCullDispatches = 0;
int64_t g_ticksBuildOcc = 0;
int64_t g_ticksCull = 0;

namespace {

std::vector<uint8_t> g_hiddenFlags;

inline void normalizeNormal(float& nx, float& ny, float& nz) {
    const float lenSq = nx * nx + ny * ny + nz * nz;
    constexpr float kEps = 1.1920928955078125e-7f;
    if (std::fabs(lenSq - 1.0f) < kEps) return;
    if (lenSq < kEps) {
        nx = ny = nz = 0.0f;
        return;
    }
    const float invLen = 1.0f / std::sqrt(lenSq);
    nx *= invLen;
    ny *= invLen;
    nz *= invLen;
}

// Unified O(1) sphere + OBB projected-radius (p-vertex) occluder containment test.
// Replaces the previous 3x O(8) corner loops across testObjectHidden, hookIsGeometryOccluded,
// and objectDrawerIsSphereBoxOccluded.
//
// BF2 Mat4 is row-major (row-vector * matrix):
//   row 0 = local X world basis (m[0], m[1], m[2])
//   row 1 = local Y world basis (m[4], m[5], m[6])
//   row 2 = local Z world basis (m[8], m[9], m[10])
//   row 3 = world translation   (m[12], m[13], m[14])
//
// For a local AABB with center lc and half-extents (hx, hy, hz), the maximum signed
// plane distance across all 8 transformed corners is:
//   max_corner(dot(c, n) + d) = (bc . n + d) + |ux . n|*|hx| + |uy . n|*|hy| + |uz . n|*|hz|
// Matching retail semantics, the box is hidden by plane pl iff max_corner <= 0.0f
// (written as !(bDist + rProj <= 0.0f) so NaN conservatively stays visible).
template <typename FetchBoxFn>
inline bool isObbOccludedByArena(float cx, float cy, float cz, float radius,
                                 bool precise,
                                 const Plane3* planes,
                                 const OccluderRange* ranges,
                                 size_t numOccluders,
                                 FetchBoxFn&& fetchBox) {
    const float negRadius = -radius;

    bool boxReady = false;
    bool hasBox = false;
    const float* m = nullptr;
    float bcx = 0.0f, bcy = 0.0f, bcz = 0.0f;
    float hx = 0.0f, hy = 0.0f, hz = 0.0f;

    for (size_t o = 0; o < numOccluders; ++o) {
        const Plane3* p = planes + ranges[o].start;
        const uint32_t pCount = ranges[o].count;
        bool hidden = true;

        for (uint32_t i = 0; i < pCount; ++i) {
            const Plane3& pl = p[i];
            const float dist = pl.nx * cx + pl.ny * cy + pl.nz * cz + pl.d;
            if (!precise) {
                if (dist > negRadius) {
                    hidden = false;
                    break;
                }
                continue;
            }
            if (dist > 0.0f) {
                hidden = false;
                break;
            }
            if (dist > negRadius) {
                if (!boxReady) {
                    const LocalBoundingBoxRaw* lb = nullptr;
                    const Mat4* world = nullptr;
                    hasBox = fetchBox(lb, world);
                    if (hasBox) {
                        m = world->m;
                        const float lcx = 0.5f * (lb->minPt.x + lb->maxPt.x);
                        const float lcy = 0.5f * (lb->minPt.y + lb->maxPt.y);
                        const float lcz = 0.5f * (lb->minPt.z + lb->maxPt.z);
                        hx = std::fabs(0.5f * (lb->maxPt.x - lb->minPt.x));
                        hy = std::fabs(0.5f * (lb->maxPt.y - lb->minPt.y));
                        hz = std::fabs(0.5f * (lb->maxPt.z - lb->minPt.z));
                        bcx = lcx * m[0] + lcy * m[4] + lcz * m[8]  + m[12];
                        bcy = lcx * m[1] + lcy * m[5] + lcz * m[9]  + m[13];
                        bcz = lcx * m[2] + lcy * m[6] + lcz * m[10] + m[14];
                    }
                    boxReady = true;
                }
                if (!hasBox) {
                    hidden = false;
                    break;
                }
                const float ax = m[0] * pl.nx + m[1] * pl.ny + m[2]  * pl.nz;
                const float ay = m[4] * pl.nx + m[5] * pl.ny + m[6]  * pl.nz;
                const float az = m[8] * pl.nx + m[9] * pl.ny + m[10] * pl.nz;
                const float rProj = std::fabs(ax) * hx + std::fabs(ay) * hy + std::fabs(az) * hz;
                const float bDist = pl.nx * bcx + pl.ny * bcy + pl.nz * bcz + pl.d;
                if (!(bDist + rProj <= 0.0f)) {
                    hidden = false;
                    break;
                }
            }
        }
        if (hidden) return true;
    }
    return false;
}

inline bool testObjectHidden(void* obj,
                             bool precise,
                             const Plane3* planes,
                             const OccluderRange* ranges,
                             size_t numOccluders) {
    const Vec3& centre = objectAbsolutePosition(obj);
    const float radius = objectVisualBoundingRadius(obj);
    void* const geom = precise ? objectGeometry(obj) : nullptr;
    return isObbOccludedByArena(
        centre.x, centre.y, centre.z, radius, precise, planes, ranges, numOccluders,
        [obj, geom](const LocalBoundingBoxRaw*& outLb, const Mat4*& outWorld) -> bool {
            if (!geom) return false;
            outLb = &geomLocalBounds(geom);
            outWorld = &objectAbsoluteTransformation(obj);
            return true;
        });
}

struct ParallelCullCtx {
    void** objects;
    uint8_t* hiddenFlags;
    const Plane3* planes;
    const OccluderRange* ranges;
    size_t numOccluders;
    bool precise;
};

void cullSliceWorker(uint32_t begin, uint32_t end, uint32_t /*workerIdx*/, void* rawCtx) {
    auto* ctx = static_cast<ParallelCullCtx*>(rawCtx);
    void** objs = ctx->objects;
    uint8_t* flags = ctx->hiddenFlags;
    const Plane3* planes = ctx->planes;
    const OccluderRange* ranges = ctx->ranges;
    const size_t numOcc = ctx->numOccluders;
    const bool precise = ctx->precise;

    for (uint32_t i = begin; i < end; ++i) {
        flags[i] = testObjectHidden(objs[i], precise, planes, ranges, numOcc) ? 1u : 0u;
    }
}

} // namespace

void reserveOccluderArenas() {
    g_flatPlanes.reserve(512);
    g_flatRanges.reserve(64);
    g_hiddenFlags.reserve(4096);
}

void resetOdOccluders() {
    g_flatPlanes.clear();
    g_flatRanges.clear();
}

// ---------------------------------------------------------------------------
// Flat occluder plane arena builder (zero heap allocs per occluder)
// ---------------------------------------------------------------------------

PR_HOOK_ALIGN void __attribute__((thiscall)) hookBuildOccluders(ObjectDrawerRaw* self, VC71Vector<void*>* objects) {
    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    ++g_statBuildCalls;
    g_flatPlanes.clear();
    g_flatRanges.clear();

    if (!self || !self->renderView || !objects || objects->empty()) {
        if (g_logEnabled) g_ticksBuildOcc += (qpcNow() - t0);
        return;
    }

    const Mat4* viewMat = viewGetMatrixPtr(self->renderView);
    if (!viewMat) return;

    const float camX = viewMat->m[12];
    const float camY = viewMat->m[13];
    const float camZ = viewMat->m[14];
    const float fwdX = viewMat->m[8];
    const float fwdY = viewMat->m[9];
    const float fwdZ = viewMat->m[10];

    const double maxDistSq = static_cast<double>(self->float64) * static_cast<double>(self->float64);
    const float angleThreshold = self->float6C;

    void** cur = objects->first;
    void** end = objects->last;

    for (; cur != end; ++cur) {
        if (cur + 4 < end && cur[4]) {
            _mm_prefetch(static_cast<const char*>(cur[4]), _MM_HINT_T0);
        }
        void* obj = *cur;
        if (!obj) continue;
        void* geom = objectGeometry(obj);
        if (!geom) continue;
        if (g_vtableStaticMesh && *reinterpret_cast<void**>(geom) != g_vtableStaticMesh) continue;

        const int recordCount = geomOccluderRecordCount(geom);
        if (recordCount <= 0) continue;

        const Vec3& pos = objectAbsolutePosition(obj);
        const double dx = static_cast<double>(pos.x) - camX;
        const double dy = static_cast<double>(pos.y) - camY;
        const double dz = static_cast<double>(pos.z) - camZ;
        if (dx * dx + dy * dy + dz * dz > maxDistSq) continue;

        for (int rIdx = 0; rIdx < recordCount; ++rIdx) {
            const StaticMeshOccluderRecordRaw* rec = geomOccluderRecord(geom, rIdx);
            if (!rec || rec->faces.empty() || !rec->edges) continue;

            const size_t faceCount = rec->faces.size();
            const size_t edgeCount = rec->edges->size();
            StaticMeshOccluderEdgeRaw* edges = rec->edges->first;
            const StaticMeshOccluderFaceRaw* faces = rec->faces.first;

            const uint32_t startPlane = static_cast<uint32_t>(g_flatPlanes.size());

            for (size_t fIdx = 0; fIdx < faceCount; ++fIdx) {
                const StaticMeshOccluderFaceRaw& face = faces[fIdx];
                const Plane3& plane = face.plane;
                const double dist = static_cast<double>(plane.nx) * camX +
                                    static_cast<double>(plane.ny) * camY +
                                    static_cast<double>(plane.nz) * camZ +
                                    plane.d;
                uint8_t selected = 0;
                if (!(dist <= 0.0)) {
                    const double facing = -static_cast<double>(fwdX) * plane.nx -
                                          static_cast<double>(fwdY) * plane.ny -
                                          static_cast<double>(fwdZ) * plane.nz;
                    if (facing > angleThreshold) {
                        g_flatPlanes.push_back(plane);
                        selected = 1;
                    }
                }
                if (face.edgeRefs && face.edgeRefs->first) {
                    const size_t refCount = face.edgeRefs->size();
                    const uint16_t* refs = face.edgeRefs->first;
                    for (size_t ri = 0; ri < refCount; ++ri) {
                        const uint16_t ref = refs[ri];
                        const uint32_t edgeIdx = ref & 0xFFu;
                        if (edgeIdx < edgeCount) {
                            edges[edgeIdx].marks[(ref >> 8) ? 0 : 1] = selected;
                        }
                    }
                }
            }

            if (g_flatPlanes.size() == startPlane) continue;

            const Vec3* points = rec->points.first;
            if (!points) continue;
            const size_t pointCount = (rec->points.last > rec->points.first)
                ? static_cast<size_t>(rec->points.last - rec->points.first)
                : 0u;
            for (size_t eIdx = 0; eIdx < edgeCount; ++eIdx) {
                const StaticMeshOccluderEdgeRaw& edge = edges[eIdx];
                if (static_cast<uint32_t>(edge.marks[0]) + edge.marks[1] != 1u) continue;
                if (edge.points[0] >= pointCount || edge.points[1] >= pointCount) continue;

                const Vec3& a = points[edge.points[0]];
                const Vec3& b = points[edge.points[1]];
                const double ax = static_cast<double>(a.x) - camX;
                const double ay = static_cast<double>(a.y) - camY;
                const double az = static_cast<double>(a.z) - camZ;
                const double ex = static_cast<double>(b.x) - a.x;
                const double ey = static_cast<double>(b.y) - a.y;
                const double ez = static_cast<double>(b.z) - a.z;

                Plane3 sil;
                sil.nx = static_cast<float>(ez * ay - ey * az);
                sil.ny = static_cast<float>(az * ex - ez * ax);
                sil.nz = static_cast<float>(ey * ax - ay * ex);
                normalizeNormal(sil.nx, sil.ny, sil.nz);
                if (edge.marks[0]) {
                    sil.nx = -sil.nx;
                    sil.ny = -sil.ny;
                    sil.nz = -sil.nz;
                }
                sil.d = static_cast<float>(-(static_cast<double>(sil.nx) * b.x +
                                             static_cast<double>(sil.ny) * b.y +
                                             static_cast<double>(sil.nz) * b.z));
                g_flatPlanes.push_back(sil);
            }

            const uint32_t count = static_cast<uint32_t>(g_flatPlanes.size()) - startPlane;
            g_flatRanges.push_back(OccluderRange{startPlane, count});
        }
    }

    g_statOccludersBuilt += g_flatRanges.size();
    if (g_logEnabled) g_ticksBuildOcc += (qpcNow() - t0);
}

// ---------------------------------------------------------------------------
// O(N) single-pass + Phase 2A parallel occluder culling
// ---------------------------------------------------------------------------

PR_HOOK_ALIGN void __attribute__((thiscall)) hookCullObjects(ObjectDrawerRaw* self, VC71Vector<void*>* set) {
    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    ++g_statCullCalls;
    if (!self || !set || set->empty()) return;

    const size_t numOcc = g_flatRanges.size();
    if (numOcc == 0) {
        if (g_logEnabled) g_ticksCull += (qpcNow() - t0);
        return; // Fast O(1) exit when no occluders exist this frame
    }

    void** first = set->first;
    const size_t count = set->size();
    g_statCullTested += count;

    const bool precise = self->byte68 != 0;
    const Plane3* planes = g_flatPlanes.data();
    const OccluderRange* ranges = g_flatRanges.data();

    uint32_t hiddenWithGeom = 0;
    size_t write = 0;

    if (g_mtCullPrep && g_pool && g_pool->active() && count >= 96) {
        ++g_statMtCullDispatches;
        g_hiddenFlags.resize(count);
        ParallelCullCtx ctx{first, g_hiddenFlags.data(), planes, ranges, numOcc, precise};
        g_pool->parallelFor(static_cast<uint32_t>(count), 64, &cullSliceWorker, &ctx);

        const uint8_t* flags = g_hiddenFlags.data();
        for (size_t i = 0; i < count; ++i) {
            if (flags[i]) {
                if (objectGeometry(first[i])) ++hiddenWithGeom;
            } else {
                first[write++] = first[i];
            }
        }
    } else {
        for (size_t i = 0; i < count; ++i) {
            void* obj = first[i];
            if (testObjectHidden(obj, precise, planes, ranges, numOcc)) {
                if (objectGeometry(obj)) ++hiddenWithGeom;
            } else {
                first[write++] = obj;
            }
        }
    }

    if (write != count && first == g_visDistCandFirst) {
        g_visDistCandValid = false;
    }
    g_statCullHidden += (count - write);
    set->last = first + write;
    self->dword7C += hiddenWithGeom;
    if (g_logEnabled) g_ticksCull += (qpcNow() - t0);
}

// ---------------------------------------------------------------------------
// isGeometryOccluded (+0x38) & isBoundsOccluded (+0x3C) using flat arena
// ---------------------------------------------------------------------------

PR_HOOK_ALIGN bool __attribute__((thiscall)) hookIsGeometryOccluded(ObjectDrawerRaw* self, void* geometry) {
    if (!self || !self->byte60 || !geometry || g_flatRanges.empty()) return false;

    const Mat4* transform = geomTransformation(geometry);
    const float radius = geomBoundingRadius(geometry);
    const bool precise = (self->byte68 != 0);

    const bool hidden = isObbOccludedByArena(
        transform->m[12], transform->m[13], transform->m[14], radius, precise,
        g_flatPlanes.data(), g_flatRanges.data(), g_flatRanges.size(),
        [geometry, transform](const LocalBoundingBoxRaw*& outLb, const Mat4*& outWorld) -> bool {
            outLb = &geomLocalBounds(geometry);
            outWorld = transform;
            return true;
        });
    if (hidden) {
        ++self->dword80;
        return true;
    }
    return false;
}

PR_HOOK_ALIGN bool __attribute__((thiscall)) hookIsBoundsOccluded(ObjectDrawerRaw* self, LocalBoundingBoxRaw* bounds) {
    if (!self || !self->byte60 || !bounds || g_flatRanges.empty()) return false;

    if (bounds->derivedDirty && g_meshBoundsFinalize) {
        g_meshBoundsFinalize(bounds);
    }

    const float cx = bounds->centre.x;
    const float cy = bounds->centre.y;
    const float cz = bounds->centre.z;
    const float negRadius = -bounds->radiusFromOrigin;

    const Plane3* planes = g_flatPlanes.data();
    const OccluderRange* ranges = g_flatRanges.data();
    const size_t numOcc = g_flatRanges.size();

    if (self->byte68) {
        const float minX = bounds->minPt.x, minY = bounds->minPt.y, minZ = bounds->minPt.z;
        const float maxX = bounds->maxPt.x, maxY = bounds->maxPt.y, maxZ = bounds->maxPt.z;
        for (size_t o = 0; o < numOcc; ++o) {
            const Plane3* p = planes + ranges[o].start;
            const uint32_t pCount = ranges[o].count;
            bool hidden = true;
            for (uint32_t i = 0; i < pCount; ++i) {
                const Plane3& pl = p[i];
                const float dist = pl.nx * cx + pl.ny * cy + pl.nz * cz + pl.d;
                if (dist > 0.0f) {
                    hidden = false;
                    break;
                }
                if (dist > negRadius) {
                    // O(1) AABB p-vertex test (most positive corner along plane normal).
                    const float px = (pl.nx >= 0.0f) ? maxX : minX;
                    const float py = (pl.ny >= 0.0f) ? maxY : minY;
                    const float pz = (pl.nz >= 0.0f) ? maxZ : minZ;
                    if (!(px * pl.nx + py * pl.ny + pz * pl.nz + pl.d <= 0.0f)) {
                        hidden = false;
                        break;
                    }
                }
            }
            if (hidden) {
                ++self->dword84;
                return true;
            }
        }
        return false;
    }

    for (size_t o = 0; o < numOcc; ++o) {
        const Plane3* p = planes + ranges[o].start;
        const uint32_t pCount = ranges[o].count;
        bool hidden = true;
        for (uint32_t i = 0; i < pCount; ++i) {
            const Plane3& pl = p[i];
            const float dist = pl.nx * cx + pl.ny * cy + pl.nz * cz + pl.d;
            if (dist > negRadius) {
                hidden = false;
                break;
            }
        }
        if (hidden) {
            ++self->dword84;
            return true;
        }
    }
    return false;
}

} // namespace propti::od

namespace propti {

bool objectDrawerHasOccluders() {
    return !od::g_flatRanges.empty();
}

bool objectDrawerIsSphereBoxOccluded(const float worldMat[16], const float boxMin[3], const float boxMax[3], float radius) {
    const size_t numOccluders = od::g_flatRanges.size();
    if (numOccluders == 0) return false;

    LocalBoundingBoxRaw lb{};
    Mat4 m{};
    return od::isObbOccludedByArena(
        worldMat[12], worldMat[13], worldMat[14], radius, true,
        od::g_flatPlanes.data(), od::g_flatRanges.data(), numOccluders,
        [&](const LocalBoundingBoxRaw*& outLb, const Mat4*& outWorld) -> bool {
            lb.minPt = {boxMin[0], boxMin[1], boxMin[2]};
            lb.maxPt = {boxMax[0], boxMax[1], boxMax[2]};
            std::memcpy(m.m, worldMat, sizeof(m.m));
            outLb = &lb;
            outWorld = &m;
            return true;
        });
}

} // namespace propti
