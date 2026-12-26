#include "net_qol.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

#include "pr_offsets.h"

namespace prqol {

namespace {

// Minimal Winsock & qWave constants/types so pr_qol.dll stays free of extra static imports
constexpr int kSolSocket = 0xFFFF;
constexpr int kSoSndBuf = 0x1001;
constexpr int kSoRcvBuf = 0x1002;
constexpr int kIpProtoIp = 0;
constexpr int kIpTos = 3;
constexpr int kDscpAf41Tos = 0x88; // DSCP AF41 (WMM AC_VI without strict EF throttling)
constexpr DWORD kSioUdpConnReset = 0x9800000Cu; // _WSAIOW(IOC_VENDOR, 12)
constexpr DWORD kSioUdpNetReset = 0x9800000Fu;  // _WSAIOW(IOC_VENDOR, 15)
constexpr uintptr_t kInvalidSocket = ~uintptr_t(0);

// qWave (qwave.dll) ABI definitions (Win Vista+)
struct QosVersion {
    USHORT majorVersion;
    USHORT minorVersion;
};
constexpr DWORD kQosTrafficTypeAudioVideo = 3; // DSCP 40 / WMM AC_VI (recommended for real-time games)
constexpr DWORD kQosNonAdaptiveFlow = 2;

using FnSetSockOpt = int(WINAPI*)(uintptr_t s, int level, int optname, const char* optval, int optlen);
using FnGetSockOpt = int(WINAPI*)(uintptr_t s, int level, int optname, char* optval, int* optlen);
using FnWsaIoctl = int(WINAPI*)(uintptr_t s, DWORD code, void* inBuf, DWORD inLen,
                                void* outBuf, DWORD outLen, DWORD* bytesRet,
                                void* overlapped, void* completion);
using FnQosCreateHandle = BOOL(WINAPI*)(const QosVersion* version, PHANDLE qosHandle);
using FnQosCloseHandle = BOOL(WINAPI*)(HANDLE qosHandle);
using FnQosAddSocketToFlow = BOOL(WINAPI*)(HANDLE qosHandle, uintptr_t socket, const void* destAddr,
                                           DWORD trafficType, DWORD flags, ULONG* flowId);
using FnQosRemoveSocketFromFlow = BOOL(WINAPI*)(HANDLE qosHandle, uintptr_t socket, ULONG flowId, DWORD flags);

struct QosFlowEntry {
    uintptr_t sock = 0;
    ULONG flowId = 0;
};

uintptr_t g_exeBase = 0;
QolConfig g_cfg{};
LogFn g_logFn = nullptr;

using FnSetConnectionType = void(__thiscall*)(void* thisPtr, int connType);
using FnUdpSocketCreate = bool(__thiscall*)(void* thisPtr, bool blocking);
using FnUdpSocketConnect = bool(__thiscall*)(void* thisPtr, const void* peerAddr, bool blocking);
using FnSoldierSetPredState = void(__thiscall*)(void* thisPtr, void* soldier,
                                                const void* update1, const void* update2, float fraction);
using FnSoldierPredict = void(__thiscall*)(void* netObjThis, float now);
using FnSoldierVoid = void(__thiscall*)(void* soldier);
using FnRotBundlePredict = void(__thiscall*)(void* netObjThis, float now);
using FnRotBundleSetState = void(__thiscall*)(void* bundle);
using FnSimpleObjPredict = void(__thiscall*)(void* netObjThis, float now);
using FnProjPredict = void(__thiscall*)(void* netObjThis, float now);
using FnSetSleepinessRec = void(__fastcall*)(void* obj, int sleepiness);
using FnQuatToMat = void(__thiscall*)(const void* quat, float* mat16);
using FnPhysNodeIsMobile = bool(__thiscall*)(void* node);
using FnPhysNodeGetInt = int(__thiscall*)(void* node);
using FnPhysNodeVoid = void(__thiscall*)(void* node);
using FnPhysNodeSetVec3 = void(__thiscall*)(void* node, const float* vec3);
using FnObjSetTransform = void(__thiscall*)(void* obj, const float* mat16);

FnSetConnectionType g_origSetConnType = nullptr;
FnUdpSocketCreate g_origUdpCreate = nullptr;
FnUdpSocketConnect g_origUdpConnect = nullptr;
FnSoldierSetPredState g_origSoldierSetPred = nullptr;
FnSoldierPredict g_origSoldierPredict = nullptr;
FnSoldierVoid g_fnSoldierUpdateTrans = nullptr;
FnSoldierVoid g_fnSoldierUpdateCam = nullptr;
FnRotBundlePredict g_origRotBundlePredict = nullptr;
FnRotBundleSetState g_fnRotBundleSetState = nullptr;
FnSimpleObjPredict g_origSimpleObjPredict = nullptr;
FnProjPredict g_origProjPredict = nullptr;
FnSetSleepinessRec g_fnSetSleepinessRec = nullptr;
FnQuatToMat g_fnQuatToMat = nullptr;

FnSetSockOpt g_fnSetSockOpt = nullptr;
FnGetSockOpt g_fnGetSockOpt = nullptr;
FnWsaIoctl g_fnWsaIoctl = nullptr;
INIT_ONCE g_winsockInitOnce = INIT_ONCE_STATIC_INIT;

SRWLOCK g_qosLock = SRWLOCK_INIT;
bool g_qosInitAttempted = false;
bool g_qosShutDown = false;
HMODULE g_qwaveMod = nullptr;
HANDLE g_qosHandle = nullptr;
FnQosCreateHandle g_fnQosCreateHandle = nullptr;
FnQosCloseHandle g_fnQosCloseHandle = nullptr;
FnQosAddSocketToFlow g_fnQosAddSocketToFlow = nullptr;
FnQosRemoveSocketFromFlow g_fnQosRemoveSocketFromFlow = nullptr;
constexpr size_t kMaxQosFlows = 16;
QosFlowEntry g_qosFlowsTable[kMaxQosFlows] = {};
size_t g_qosEvictCursor = 0;

std::atomic<uint32_t> g_setConnCalls{0};
std::atomic<int> g_lastAppliedType{-1};
std::atomic<uint32_t> g_lastAppliedInterp{0};
std::atomic<uint32_t> g_lastAppliedExtrap{0};
std::atomic<uint32_t> g_tunedSockets{0};
std::atomic<uint32_t> g_qosFlows{0};
std::atomic<uint32_t> g_qosFailures{0};
std::atomic<uint32_t> g_tosTaggedSockets{0};
std::atomic<uint64_t> g_remoteSoldierInterps{0};
std::atomic<uint64_t> g_remoteSoldierSeamWraps{0};
std::atomic<uint64_t> g_remoteSoldierExtraps{0};
std::atomic<uint64_t> g_remoteSoldierSinkClamps{0};
std::atomic<uint64_t> g_remoteSoldierUnderflows{0};
std::atomic<uint64_t> g_remoteSoldierYawClamps{0};
std::atomic<uint64_t> g_remoteTurretInterps{0};
std::atomic<uint64_t> g_remoteTurretExtraps{0};
std::atomic<uint64_t> g_remoteTurretSeamWraps{0};
std::atomic<uint64_t> g_vehicleInterps{0};
std::atomic<uint64_t> g_vehicleExtraps{0};
std::atomic<uint64_t> g_vehicleRotExtraps{0};
std::atomic<uint64_t> g_vehicleUnderflows{0};
std::atomic<uint64_t> g_vehicleVelClamps{0};
std::atomic<uint64_t> g_vehicleSettles{0};
std::atomic<uint64_t> g_projUnderflows{0};
std::atomic<uint64_t> g_projVelClamps{0};

BOOL CALLBACK resolveWinsockOnceCb(PINIT_ONCE, PVOID, PVOID*) {
    HMODULE ws2 = GetModuleHandleA("ws2_32.dll");
    if (!ws2) ws2 = LoadLibraryA("ws2_32.dll");
    if (ws2) {
        g_fnSetSockOpt = reinterpret_cast<FnSetSockOpt>(
            reinterpret_cast<void*>(GetProcAddress(ws2, "setsockopt")));
        g_fnGetSockOpt = reinterpret_cast<FnGetSockOpt>(
            reinterpret_cast<void*>(GetProcAddress(ws2, "getsockopt")));
        g_fnWsaIoctl = reinterpret_cast<FnWsaIoctl>(
            reinterpret_cast<void*>(GetProcAddress(ws2, "WSAIoctl")));
    }
    if (!g_fnSetSockOpt) {
        HMODULE ws1 = GetModuleHandleA("wsock32.dll");
        if (ws1) {
            g_fnSetSockOpt = reinterpret_cast<FnSetSockOpt>(
                reinterpret_cast<void*>(GetProcAddress(ws1, "setsockopt")));
            g_fnGetSockOpt = reinterpret_cast<FnGetSockOpt>(
                reinterpret_cast<void*>(GetProcAddress(ws1, "getsockopt")));
        }
    }
    return TRUE;
}

void resolveWinsockFns() {
    InitOnceExecuteOnce(&g_winsockInitOnce, resolveWinsockOnceCb, nullptr, nullptr);
}

void __fastcall hookSetConnectionType(void* thisPtr, void* /*edx*/, int connType) {
    uint8_t* netMgr = nullptr;
    bool havePrevInterp = false;
    uint32_t prevInterp = 0;
    bool havePrevExtrap = false;
    uint32_t prevExtrap = 0;
    if (g_exeBase) {
        netMgr = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_NetworkManager);
        if (netMgr && isReadable(netMgr + proffsets::exe::kNetMgr_InterpTimeOff, 8)) {
            uint32_t curInterp = *reinterpret_cast<uint32_t*>(netMgr + proffsets::exe::kNetMgr_InterpTimeOff);
            if (curInterp >= 50 && curInterp <= 200) {
                prevInterp = curInterp;
                havePrevInterp = true;
            }
            uint32_t curExtrap = *reinterpret_cast<uint32_t*>(netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff);
            if (curExtrap >= 50 && curExtrap <= 1200) {
                prevExtrap = curExtrap;
                havePrevExtrap = true;
            }
        }
    }

    int effectiveType = connType;
    if (g_cfg.forceLanRate && effectiveType >= 0 && effectiveType < 5) {
        effectiveType = 5; // Tier 5 (T1/LAN: 30Hz send, 20Hz recv, 640B cap)
    }

    g_origSetConnType(thisPtr, effectiveType);

    // Re-read NetworkManager* in case it was initialized during connection setup
    if (g_exeBase) {
        netMgr = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_NetworkManager);
    }
    uint32_t appliedInterp = 0;
    uint32_t appliedExtrap = 0;
    if (netMgr && isReadable(netMgr + proffsets::exe::kNetMgr_InterpTimeOff, 8)) {
        auto* pInterp = reinterpret_cast<uint32_t*>(netMgr + proffsets::exe::kNetMgr_InterpTimeOff);
        auto* pExtrap = reinterpret_cast<uint32_t*>(netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff);

        // Both visual interpolation and server-reported m_playerInterpolationTime read
        // NetworkManager::m_interpolationTime (+0x50), keeping client & server strictly matched.
        if (g_cfg.interpMs > 0) {
            appliedInterp = static_cast<uint32_t>(std::clamp(g_cfg.interpMs, 50, 200));
            *pInterp = appliedInterp;
        } else if (havePrevInterp) {
            appliedInterp = prevInterp;
            *pInterp = appliedInterp;
        } else {
            appliedInterp = *pInterp;
        }

        if (g_cfg.extrapMs > 0) {
            appliedExtrap = static_cast<uint32_t>(std::clamp(g_cfg.extrapMs, 50, 1200));
            *pExtrap = appliedExtrap;
        } else if (havePrevExtrap) {
            appliedExtrap = prevExtrap;
            *pExtrap = appliedExtrap;
        } else {
            appliedExtrap = *pExtrap;
        }

        g_lastAppliedInterp.store(appliedInterp, std::memory_order_relaxed);
        g_lastAppliedExtrap.store(appliedExtrap, std::memory_order_relaxed);
    }

    g_lastAppliedType.store(effectiveType, std::memory_order_relaxed);
    uint32_t n = g_setConnCalls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (g_logFn && n <= 8) {
        g_logFn("net_interp: setConnectionType(%d -> %d) interp=%ums extrap=%ums",
                connType, effectiveType, appliedInterp, appliedExtrap);
    }
}

// UDPSocket::create (0x006AD0C0): raise kernel UDP buffers (512KB recv / 256KB send) and
// disable SIO_UDP_CONNRESET & SIO_UDP_NETRESET to prevent spurious receive-loop aborts on
// ICMP Port Unreachable / TTL-expired / net-unreachable packets.
bool __fastcall hookUdpSocketCreate(void* thisPtr, void* /*edx*/, bool blocking) {
    const bool ok = g_origUdpCreate(thisPtr, blocking);
    if (!ok || !thisPtr) return ok;

    const uintptr_t sock = *reinterpret_cast<const uintptr_t*>(static_cast<const uint8_t*>(thisPtr) + 0x04);
    if (sock != kInvalidSocket && sock != 0) {
        resolveWinsockFns();
        int rcvApplied = -1;
        int sndApplied = -1;
        int rcvRc = -1;
        int sndRc = -1;
        if (g_fnSetSockOpt) {
            const int rcvBuf = 524288; // 512 KB
            const int sndBuf = 262144; // 256 KB
            rcvRc = g_fnSetSockOpt(sock, kSolSocket, kSoRcvBuf,
                                   reinterpret_cast<const char*>(&rcvBuf), sizeof(rcvBuf));
            sndRc = g_fnSetSockOpt(sock, kSolSocket, kSoSndBuf,
                                   reinterpret_cast<const char*>(&sndBuf), sizeof(sndBuf));
        }
        if (g_fnGetSockOpt) {
            int optLen = sizeof(rcvApplied);
            if (g_fnGetSockOpt(sock, kSolSocket, kSoRcvBuf,
                               reinterpret_cast<char*>(&rcvApplied), &optLen) != 0) {
                rcvApplied = -1;
            }
            optLen = sizeof(sndApplied);
            if (g_fnGetSockOpt(sock, kSolSocket, kSoSndBuf,
                               reinterpret_cast<char*>(&sndApplied), &optLen) != 0) {
                sndApplied = -1;
            }
        }
        int connResetRc = -1;
        int netResetRc = -1;
        if (g_fnWsaIoctl) {
            BOOL newBehavior = FALSE;
            DWORD bytesReturned = 0;
            connResetRc = g_fnWsaIoctl(sock, kSioUdpConnReset, &newBehavior, sizeof(newBehavior),
                                       nullptr, 0, &bytesReturned, nullptr, nullptr);
            netResetRc = g_fnWsaIoctl(sock, kSioUdpNetReset, &newBehavior, sizeof(newBehavior),
                                      nullptr, 0, &bytesReturned, nullptr, nullptr);
        }
        uint32_t n = g_tunedSockets.fetch_add(1, std::memory_order_relaxed) + 1;
        if (g_logFn && n <= 4) {
            g_logFn("net_socket_tuning: UDP socket #%u rcv=%dB(rc=%d) snd=%dB(rc=%d) connreset_rc=%d netreset_rc=%d",
                    n, rcvApplied, rcvRc, sndApplied, sndRc, connResetRc, netResetRc);
        }
    }
    return ok;
}

void ensureQwaveInitializedLocked() {
    if (g_qosInitAttempted || g_qosShutDown) return;
    g_qosInitAttempted = true;
    g_qwaveMod = LoadLibraryA("qwave.dll");
    if (!g_qwaveMod) {
        if (g_logFn) g_logFn("net_qos_priority: qwave.dll unavailable; will use IP_TOS fallback");
        return;
    }
    g_fnQosCreateHandle = reinterpret_cast<FnQosCreateHandle>(
        reinterpret_cast<void*>(GetProcAddress(g_qwaveMod, "QOSCreateHandle")));
    g_fnQosCloseHandle = reinterpret_cast<FnQosCloseHandle>(
        reinterpret_cast<void*>(GetProcAddress(g_qwaveMod, "QOSCloseHandle")));
    g_fnQosAddSocketToFlow = reinterpret_cast<FnQosAddSocketToFlow>(
        reinterpret_cast<void*>(GetProcAddress(g_qwaveMod, "QOSAddSocketToFlow")));
    g_fnQosRemoveSocketFromFlow = reinterpret_cast<FnQosRemoveSocketFromFlow>(
        reinterpret_cast<void*>(GetProcAddress(g_qwaveMod, "QOSRemoveSocketFromFlow")));
    if (g_fnQosCreateHandle) {
        QosVersion ver{1, 0};
        if (!g_fnQosCreateHandle(&ver, &g_qosHandle)) {
            g_qosHandle = nullptr;
            if (g_logFn) {
                g_logFn("net_qos_priority: QOSCreateHandle failed (err=%lu); will use IP_TOS fallback",
                        static_cast<unsigned long>(GetLastError()));
            }
        }
    }
}

void applyIpTosFallback(uintptr_t sock) {
    resolveWinsockFns();
    if (!g_fnSetSockOpt) return;
    const int tos = kDscpAf41Tos;
    if (g_fnSetSockOpt(sock, kIpProtoIp, kIpTos, reinterpret_cast<const char*>(&tos), sizeof(tos)) == 0) {
        uint32_t n = g_tosTaggedSockets.fetch_add(1, std::memory_order_relaxed) + 1;
        if (g_logFn && n <= 4) {
            g_logFn("net_qos_priority: applied IP_TOS=0x%02X (DSCP AF41) fallback on socket #%u", tos, n);
        }
    }
}

// UDPSocket::connect (0x006AD5C0): attach Windows qWave AudioVideo (WMM AC_VI / DSCP) flow
// (with flow tracking/cleanup and DestAddr=nullptr per Microsoft contract for connected UDP),
// falling back to IP_TOS=0x88 (DSCP AF41) on Wine/Linux or when qWave is unavailable.
bool __fastcall hookUdpSocketConnect(void* thisPtr, void* /*edx*/, const void* peerAddr, bool blocking) {
    const bool ok = g_origUdpConnect(thisPtr, peerAddr, blocking);
    if (!ok || !thisPtr) return ok;

    const auto* self = static_cast<const uint8_t*>(thisPtr);
    const uintptr_t sock = *reinterpret_cast<const uintptr_t*>(self + 0x04);
    const void* destSockAddr = self + 0x1A; // ISocket::Address m_peerAddress (16-byte sockaddr_in)
    if (sock == kInvalidSocket || sock == 0) return ok;

    bool attachedQwave = false;
    AcquireSRWLockExclusive(&g_qosLock);
    if (!g_qosShutDown) {
        ensureQwaveInitializedLocked();
        if (g_qosHandle && g_fnQosAddSocketToFlow) {
            // Remove any prior flow on this socket before re-adding
            for (auto& entry : g_qosFlowsTable) {
                if (entry.sock == sock && entry.flowId != 0) {
                    if (g_fnQosRemoveSocketFromFlow) {
                        g_fnQosRemoveSocketFromFlow(g_qosHandle, entry.sock, entry.flowId, 0);
                    }
                    entry.sock = 0;
                    entry.flowId = 0;
                    break;
                }
            }

            ULONG flowId = 0;
            BOOL added = g_fnQosAddSocketToFlow(g_qosHandle, sock, nullptr,
                                                kQosTrafficTypeAudioVideo, kQosNonAdaptiveFlow, &flowId);
            if (!added && GetLastError() == ERROR_INVALID_PARAMETER &&
                isReadable(destSockAddr, 16) &&
                *reinterpret_cast<const uint16_t*>(destSockAddr) == 2 /* AF_INET */) {
                added = g_fnQosAddSocketToFlow(g_qosHandle, sock, destSockAddr,
                                               kQosTrafficTypeAudioVideo, kQosNonAdaptiveFlow, &flowId);
            }
            if (added) {
                attachedQwave = true;
                bool stored = false;
                for (auto& entry : g_qosFlowsTable) {
                    if (entry.sock == 0) {
                        entry.sock = sock;
                        entry.flowId = flowId;
                        stored = true;
                        break;
                    }
                }
                if (!stored) {
                    auto& victim = g_qosFlowsTable[g_qosEvictCursor % kMaxQosFlows];
                    ++g_qosEvictCursor;
                    if (g_fnQosRemoveSocketFromFlow && victim.sock != 0 && victim.flowId != 0) {
                        g_fnQosRemoveSocketFromFlow(g_qosHandle, victim.sock, victim.flowId, 0);
                    }
                    victim.sock = sock;
                    victim.flowId = flowId;
                }
                uint32_t n = g_qosFlows.fetch_add(1, std::memory_order_relaxed) + 1;
                if (g_logFn && n <= 4) {
                    g_logFn("net_qos_priority: attached qWave AudioVideo flow #%u (flowId=%lu)",
                            n, static_cast<unsigned long>(flowId));
                }
            } else {
                uint32_t fails = g_qosFailures.fetch_add(1, std::memory_order_relaxed) + 1;
                if (g_logFn && fails <= 4) {
                    g_logFn("net_qos_priority: QOSAddSocketToFlow failed (err=%lu); trying IP_TOS fallback",
                            static_cast<unsigned long>(GetLastError()));
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&g_qosLock);

    if (!attachedQwave) {
        applyIpTosFallback(sock);
    }
    return ok;
}

inline bool isFiniteAngle(float a) {
    return std::isfinite(a) && std::fabs(a) <= 1e6f;
}

inline bool isFiniteVec3(const float* v) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]) &&
           std::fabs(v[0]) <= 1e6f && std::fabs(v[1]) <= 1e6f && std::fabs(v[2]) <= 1e6f;
}

inline float wrapAngle180(float a) {
    if (!isFiniteAngle(a)) return 0.0f;
    const float r = std::remainderf(a, 360.0f);
    return (r == -180.0f) ? 180.0f : r;
}

inline float wrapAngleDiff180(float d, bool& wrapped) {
    if (!isFiniteAngle(d)) return 0.0f;
    if (d > 180.0f || d < -180.0f) {
        wrapped = true;
        return wrapAngle180(d);
    }
    return d;
}

struct Quat4 {
    float x, y, z, w;
};

inline bool isFiniteQuat(const Quat4& q) {
    if (!std::isfinite(q.x) || !std::isfinite(q.y) || !std::isfinite(q.z) || !std::isfinite(q.w)) {
        return false;
    }
    const float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    return std::isfinite(n2) && n2 > 1e-6f && n2 < 1e4f;
}

inline Quat4 normalizeQuat(const Quat4& q) {
    const float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (!(n2 > 1e-12f)) return {0.0f, 0.0f, 0.0f, 1.0f};
    const float inv = 1.0f / std::sqrt(n2);
    return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
}

inline Quat4 slerpQuat(const Quat4& aIn, const Quat4& bIn, float t) {
    const Quat4 a = normalizeQuat(aIn);
    Quat4 b = normalizeQuat(bIn);
    float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (dot < 0.0f) {
        dot = -dot;
        b = {-b.x, -b.y, -b.z, -b.w};
    }
    if (1.0f - dot <= 1e-6f) {
        return normalizeQuat({
            a.x + (b.x - a.x) * t,
            a.y + (b.y - a.y) * t,
            a.z + (b.z - a.z) * t,
            a.w + (b.w - a.w) * t,
        });
    }
    const float c = std::clamp(dot, -1.0f, 1.0f);
    const float theta = std::acos(c);
    const float sinT = std::sin(theta);
    if (std::fabs(sinT) <= 1e-6f) return b;
    const float s0 = std::sin((1.0f - t) * theta) / sinT;
    const float s1 = std::sin(t * theta) / sinT;
    return normalizeQuat({
        a.x * s0 + b.x * s1,
        a.y * s0 + b.y * s1,
        a.z * s0 + b.z * s1,
        a.w * s0 + b.w * s1,
    });
}

// Geodesic shortest-arc extrapolation past b along a -> b by fraction `frac` >= 0.
// Caps extrapolated full rotation to maxFullAngleRad and ignores single-packet jumps > 90 deg.
inline Quat4 extrapolateQuat(const Quat4& aIn, const Quat4& bIn, float frac,
                             float maxFullAngleRad, bool& didRotate) {
    didRotate = false;
    const Quat4 bNorm = normalizeQuat(bIn);
    if (!(frac > 1e-4f)) return bNorm;
    const Quat4 a = normalizeQuat(aIn);
    Quat4 b = bNorm;
    float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (dot < 0.0f) {
        dot = -dot;
        b = {-b.x, -b.y, -b.z, -b.w};
    }
    if (1.0f - dot <= 1e-6f) {
        return b;
    }
    const float c = std::clamp(dot, 0.0f, 1.0f);
    const float halfAngle = std::acos(c);
    if (halfAngle > 0.785398f) { // > 90 deg full rotation in a single update (teleport/respawn)
        return b;
    }
    const float maxHalf = maxFullAngleRad * 0.5f;
    float effFrac = frac;
    if (halfAngle * effFrac > maxHalf) {
        effFrac = maxHalf / halfAngle;
    }
    const float sinT = std::sin(halfAngle);
    if (std::fabs(sinT) <= 1e-6f) return b;
    const float s0 = -std::sin(effFrac * halfAngle) / sinT;
    const float s1 = std::sin((1.0f + effFrac) * halfAngle) / sinT;
    didRotate = true;
    return normalizeQuat({
        a.x * s0 + b.x * s1,
        a.y * s0 + b.y * s1,
        a.z * s0 + b.z * s1,
        a.w * s0 + b.w * s1,
    });
}

inline void applyObjectTransform(uint8_t* obj, const Quat4& rot, const float pos[3]) {
    if (!obj || !g_fnQuatToMat) return;
    float mat[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };
    const Quat4 q = normalizeQuat(rot);
    g_fnQuatToMat(&q, mat);
    mat[12] = pos[0];
    mat[13] = pos[1];
    mat[14] = pos[2];
    mat[15] = 1.0f;

    auto** vt = *reinterpret_cast<void***>(obj);
    void* parent = *reinterpret_cast<void**>(obj + 0x28);
    if (parent) {
        reinterpret_cast<FnObjSetTransform>(vt[0xE8 / 4])(obj, mat);
    } else {
        reinterpret_cast<FnObjSetTransform>(vt[0x88 / 4])(obj, mat);
    }
}

// Compute a clamped `now` argument when predictTime = (now - interpMs) underflows the 4-slot ring's
// oldest sample (`tail`), preventing retail findEmbracingIndices() failure from snapping entities
// 100-200ms forward to `head`. Preserves retail's >= 500ms teleport gap check.
template <typename RecTimeFn>
bool computeUnderflowClampedNow(float now, uint32_t interpMs, uint32_t count,
                                uint32_t tail, uint32_t head, RecTimeFn recTime,
                                float& outClampedNow) {
    if (count < 2u || count > 4u || tail >= 4u || head >= 4u) return false;
    const float oldestTime = recTime(tail);
    const float newestTime = recTime(head);
    if (!std::isfinite(oldestTime) || !std::isfinite(newestTime)) return false;

    const double interpD = static_cast<double>(interpMs);
    const double predictTime = static_cast<double>(now) - interpD;
    if (!(predictTime < static_cast<double>(oldestTime))) return false;

    uint32_t nextK = 0;
    float nextTime = oldestTime;
    for (uint32_t k = 1; k < count; ++k) {
        const float tk = recTime((tail + k) & 3u);
        if (!std::isfinite(tk)) return false;
        if (tk > oldestTime) {
            nextK = k;
            nextTime = tk;
            break;
        }
    }
    if (nextK == 0) return false;
    const float span = nextTime - oldestTime;
    if (!(span > 0.0f && span < 500.0f)) return false;

    float clampedNow = static_cast<float>(static_cast<double>(oldestTime) + interpD);
    // Ensure float32 searchTime = float(double(clampedNow) - interpD) satisfies findEmbracingIndices
    // (>= oldestTime when k==1; strictly > oldestTime when k>1 to skip duplicate tail timestamps).
    for (int step = 0; step < 4; ++step) {
        const float searchT = static_cast<float>(static_cast<double>(clampedNow) - interpD);
        const bool ok = (nextK == 1u) ? (searchT >= oldestTime) : (searchT > oldestTime);
        if (ok) break;
        clampedNow = std::nextafterf(clampedNow, HUGE_VALF);
    }

    const double finalT = static_cast<double>(clampedNow) - interpD;
    const float finalSearch = static_cast<float>(finalT);
    const bool validSearch = (nextK == 1u) ? (finalSearch >= oldestTime) : (finalSearch > oldestTime);
    if (!std::isfinite(clampedNow) || !validSearch ||
        finalSearch > nextTime || finalT > static_cast<double>(newestTime)) {
        return false;
    }

    outClampedNow = clampedNow;
    return true;
}

// RotationalBundleNetworkable::predict (0x00631C80, thisPtr = INetworkableObject* subobject at +0x3C):
// Fixes TWO verified retail PRBF2.exe bugs:
//   1. Off-by-one ring index at 0x00631D5B & 0x00631DEC: `(m_tail + m_count - 1) & 3` ALWAYS
//      equals `m_head` (`m_next`), making `lastUpdateSpan == 0` and `rec - prev == 0` so remote
//      turret extrapolation is completely broken during jitter/packet loss. Fix uses `(m_head + 3) & 3`.
//   2. Interpolation wrongly applied ±360-deg angle wrap to angular velocity `speed`, while
//      extrapolation lacked ±360-deg shortest-arc wrap on `rotation`.
void __fastcall hookRotBundlePredict(void* netObjThis, void* /*edx*/, float now) {
    if (!netObjThis || !g_fnRotBundleSetState || !g_exeBase || !std::isfinite(now)) {
        if (g_origRotBundlePredict) g_origRotBundlePredict(netObjThis, now);
        return;
    }

    auto* esi = static_cast<uint8_t*>(netObjThis);
    // Verified retail offsets relative to INetworkableObject* (RotationalBundleNetworkable + 0x3C):
    //   -0x34 m_networkableInfo, -0x20 m_forceFullUpdate, -0x18 m_count,
    //   -0x14 m_head, -0x10 m_tail, -0x04 m_next, +0x08 m_object, +0x1C m_records (stride 0x30)
    if (*(esi - 0x20) != 0) { // m_forceFullUpdate
        *reinterpret_cast<uint32_t*>(esi - 0x04) = *reinterpret_cast<const uint32_t*>(esi - 0x14) & 3u;
        return;
    }

    void* netInfo = *reinterpret_cast<void**>(esi - 0x34);
    if (!netInfo) {
        if (g_origRotBundlePredict) g_origRotBundlePredict(netObjThis, now);
        return;
    }
    auto** infoVt = *reinterpret_cast<void***>(netInfo);
    using FnGetMode = uint32_t(__thiscall*)(void*);
    const uint32_t mode = reinterpret_cast<FnGetMode>(infoVt[0x24 / 4])(netInfo);
    if (mode != 1) {
        // Delegate PMNone (0) or other modes verbatim to retail
        if (g_origRotBundlePredict) g_origRotBundlePredict(netObjThis, now);
        return;
    }

    uint8_t* bundle = *reinterpret_cast<uint8_t**>(esi + 0x08);
    uint8_t* recordsBase = *reinterpret_cast<uint8_t**>(esi + 0x1C);
    uint8_t* netMgr = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_NetworkManager);
    if (!bundle || !recordsBase || !netMgr) {
        if (g_origRotBundlePredict) g_origRotBundlePredict(netObjThis, now);
        return;
    }

    const uint32_t head = *reinterpret_cast<const uint32_t*>(esi - 0x14) & 3u;
    *reinterpret_cast<uint32_t*>(esi - 0x04) = head; // m_next = m_head

    auto* rotDst = reinterpret_cast<float*>(bundle + 0x158);
    auto* spdDst = reinterpret_cast<float*>(bundle + 0x164);

    auto recPtr = [recordsBase](uint32_t idx) -> const uint8_t* {
        return recordsBase + static_cast<size_t>(idx & 3u) * 0x30u;
    };
    auto recTime = [&](uint32_t idx) -> float {
        return *reinterpret_cast<const float*>(recPtr(idx) + 0x00);
    };
    auto recSpd = [&](uint32_t idx) -> const float* {
        return reinterpret_cast<const float*>(recPtr(idx) + 0x08);
    };
    auto recRot = [&](uint32_t idx) -> const float* {
        return reinterpret_cast<const float*>(recPtr(idx) + 0x14);
    };

    const uint32_t count = *reinterpret_cast<const uint32_t*>(esi - 0x18);
    if (count == 0) return;
    const uint32_t tail = *reinterpret_cast<const uint32_t*>(esi - 0x10) & 3u;
    const float interpMs = static_cast<float>(*reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_InterpTimeOff));
    const float extrapMs = static_cast<float>(*reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff));

    const float predictTime = now - interpMs;
    const float newestTime = recTime(head);
    if (!std::isfinite(predictTime) || !std::isfinite(newestTime)) {
        return;
    }

    if (predictTime <= newestTime) {
        if (count > 1 && count <= 4) {
            const float oldestTime = recTime(tail);
            if (!std::isfinite(oldestTime)) return;
            if (predictTime < oldestTime) {
                // Clamp to oldest sample instead of snapping forward to head
                const float* rTail = recRot(tail);
                const float* sTail = recSpd(tail);
                if (isFiniteVec3(rTail) && isFiniteVec3(sTail)) {
                    for (int a = 0; a < 3; ++a) {
                        spdDst[a] = sTail[a];
                        rotDst[a] = rTail[a];
                    }
                    g_fnRotBundleSetState(bundle);
                    return;
                }
            } else {
                uint32_t lo = tail;
                uint32_t hi = tail;
                bool found = false;
                for (uint32_t i = 1; i < count; ++i) {
                    uint32_t idx = (tail + i) & 3u;
                    hi = idx;
                    const float ti = recTime(idx);
                    if (!std::isfinite(ti)) break;
                    if (ti >= predictTime) {
                        found = true;
                        break;
                    }
                    lo = idx;
                }
                if (found) {
                    const float t0 = recTime(lo);
                    const float t1 = recTime(hi);
                    const float span = t1 - t0;
                    const float* s0 = recSpd(lo);
                    const float* s1 = recSpd(hi);
                    const float* r0 = recRot(lo);
                    const float* r1 = recRot(hi);
                    if (std::isfinite(span) && span > 0.0f && span < 500.0f &&
                        isFiniteVec3(s0) && isFiniteVec3(s1) &&
                        isFiniteVec3(r0) && isFiniteVec3(r1)) {
                        const float frac = (span <= 1.0f) ? 1.0f : std::clamp((predictTime - t0) / span, 0.0f, 1.0f);
                        bool wrapped = false;
                        for (int a = 0; a < 3; ++a) {
                            spdDst[a] = s0[a] + (s1[a] - s0[a]) * frac;
                            const float diff = wrapAngleDiff180(r1[a] - r0[a], wrapped);
                            rotDst[a] = wrapAngle180(r0[a] + diff * frac);
                        }
                        g_fnRotBundleSetState(bundle);
                        g_remoteTurretInterps.fetch_add(1, std::memory_order_relaxed);
                        if (wrapped) g_remoteTurretSeamWraps.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                }
            }
        }
    } else {
        // Extrapolate smoothly within extrapMs using actual previous record (head + 3) & 3
        const float over = predictTime - newestTime;
        if (std::isfinite(over) && over <= extrapMs) {
            const float* rCur = recRot(head);
            const float* sCur = recSpd(head);
            if (!isFiniteVec3(rCur) || !isFiniteVec3(sCur)) return;
            if (count > 1 && count <= 4) {
                const uint32_t prevIdx = (head + 3u) & 3u;
                const float prevTime = recTime(prevIdx);
                const float span = newestTime - prevTime;
                const float* rPrev = recRot(prevIdx);
                const float* sPrev = recSpd(prevIdx);
                if (std::isfinite(prevTime) && std::isfinite(span) && span > 1.0f && span < 500.0f &&
                    isFiniteVec3(rPrev) && isFiniteVec3(sPrev)) {
                    const float rawFrac = over / span;
                    // Smoothly damp extrapolation beyond 1 update interval so turrets never overspin
                    const float frac = (rawFrac <= 1.0f)
                        ? rawFrac
                        : std::min(1.0f + (rawFrac - 1.0f) * 0.5f, 1.75f);
                    bool wrapped = false;
                    for (int a = 0; a < 3; ++a) {
                        // Avoid extrapolating through direction reversals
                        if (sCur[a] * sPrev[a] < 0.0f) {
                            spdDst[a] = sCur[a];
                        } else {
                            spdDst[a] = sCur[a] + (sCur[a] - sPrev[a]) * std::min(frac, 0.5f);
                        }
                        const float diff = wrapAngleDiff180(rCur[a] - rPrev[a], wrapped);
                        rotDst[a] = wrapAngle180(rCur[a] + diff * frac);
                    }
                    g_fnRotBundleSetState(bundle);
                    g_remoteTurretExtraps.fetch_add(1, std::memory_order_relaxed);
                    if (wrapped) g_remoteTurretSeamWraps.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            } else if (count == 1) {
                const float dtSec = std::min(over, 100.0f) * 0.001f;
                for (int a = 0; a < 3; ++a) {
                    spdDst[a] = sCur[a];
                    rotDst[a] = wrapAngle180(rCur[a] + sCur[a] * dtSec);
                }
                g_fnRotBundleSetState(bundle);
                g_remoteTurretExtraps.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    }

    // Fallback snap to latest record (identical to retail snap tail)
    const float* rSnap = recRot(head);
    const float* sSnap = recSpd(head);
    if (!isFiniteVec3(rSnap) || !isFiniteVec3(sSnap)) return;
    for (int a = 0; a < 3; ++a) {
        spdDst[a] = sSnap[a];
        rotDst[a] = rSnap[a];
    }
    g_fnRotBundleSetState(bundle);
}

// SoldierNetworkable::predict (0x0062D130, thisPtr = INetworkableObject* at +0x3C):
// Fixes THREE verified retail PRBF2.exe bugs:
//   1. Grounded floor-sink: server SoldierPhysicsNode integrates gravity into m_positionalSpeed.y
//      before SoldierResponsePhysics places the canceling upward impulse into m_localLinearSpeed.y
//      (omitted from ghost updates). Clamping newest->positionalSpeed.y >= 0 while grounded
//      (UPDATE+0x98 responseByteFA != 0) during extrapolation stops stationary remote soldiers from
//      sinking into building floors and snapping back up.
//   2. Ring-underflow forward warp: when predictTime < m_updates[m_tail].time (common under 30Hz /
//      packet bunching in a 4-slot ring), retail findEmbracingIndices() fails and snaps the soldier
//      100-200ms forward to m_head. Clamping `now` to the ring tail holds the oldest valid sample.
//   3. Unwrapped / bunched yawRate: retail computes (newest->facing - prev->facing) / (ringDt/1000)
//      without 360-deg wraparound or a minimum dt floor, spiking physics rotationalSpeed across seams.
void __fastcall hookSoldierPredict(void* netObjThis, void* /*edx*/, float now) {
    if (!g_origSoldierPredict) return;
    if (!netObjThis || !g_exeBase || !std::isfinite(now)) {
        g_origSoldierPredict(netObjThis, now);
        return;
    }

    auto* edi = static_cast<uint8_t*>(netObjThis);
    // Verified retail offsets relative to INetworkableObject* (0x0062D137..0x0062D26E):
    //   -0x20 m_forceFullUpdate, -0x18 m_count, -0x14 m_head, -0x10 m_tail,
    //   +0x08 m_object (Soldier*), +0x18 m_updates (stride 0xA0)
    if (*(edi - 0x20) != 0) {
        g_origSoldierPredict(netObjThis, now);
        return;
    }

    const uint32_t count = *reinterpret_cast<const uint32_t*>(edi - 0x18);
    const uint32_t head = *reinterpret_cast<const uint32_t*>(edi - 0x14);
    const uint32_t tail = *reinterpret_cast<const uint32_t*>(edi - 0x10);
    uint8_t* updates = *reinterpret_cast<uint8_t**>(edi + 0x18);
    uint8_t* netMgr = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_NetworkManager);
    if (!updates || head >= 4u || !netMgr) {
        g_origSoldierPredict(netObjThis, now);
        return;
    }

    auto recPtr = [updates](uint32_t idx) -> uint8_t* {
        return updates + static_cast<size_t>(idx & 3u) * 0xA0u;
    };
    auto recTime = [&](uint32_t idx) -> float {
        return *reinterpret_cast<const float*>(recPtr(idx) + 0x00);
    };

    uint8_t* newest = recPtr(head);
    const float newestTime = recTime(head);
    const uint32_t interpMsU32 = *reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_InterpTimeOff);
    const float extrapMs = static_cast<float>(*reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff));

    const double predictTime = static_cast<double>(now) - static_cast<double>(interpMsU32);
    float effectiveNow = now;
    bool clampedUnderflow = false;
    bool clampedSink = false;
    float* pVy = nullptr;
    float savedVy = 0.0f;

    if (std::isfinite(predictTime) && std::isfinite(newestTime)) {
        if (predictTime > static_cast<double>(newestTime)) {
            const double over = predictTime - static_cast<double>(newestTime);
            if (std::isfinite(over) && over <= static_cast<double>(extrapMs)) {
                g_remoteSoldierExtraps.fetch_add(1, std::memory_order_relaxed);
                const uint8_t grounded = *(newest + 0x98); // responseByteFA
                pVy = reinterpret_cast<float*>(newest + 0x18); // positionalSpeed.y
                savedVy = *pVy;
                if (grounded != 0 && std::isfinite(savedVy) && savedVy < 0.0f) {
                    *pVy = 0.0f;
                    clampedSink = true;
                }
            }
        } else if (count >= 2u && count <= 4u && tail < 4u) {
            float clampedNow = now;
            if (computeUnderflowClampedNow(now, interpMsU32, count, tail, head, recTime, clampedNow)) {
                effectiveNow = clampedNow;
                clampedUnderflow = true;
            }
        }
    }

    g_origSoldierPredict(netObjThis, effectiveNow);

    if (clampedSink && pVy) {
        *pVy = savedVy;
        g_remoteSoldierSinkClamps.fetch_add(1, std::memory_order_relaxed);
    }
    if (clampedUnderflow) {
        g_remoteSoldierUnderflows.fetch_add(1, std::memory_order_relaxed);
    }

    // Fix unwrapped 360-deg seam / sub-5ms packet-bunching spike in SoldierPhysicsNode::rotationalSpeed
    if (count >= 2u && count <= 4u) {
        const uint32_t prevIdx = (head + 3u) & 3u;
        const uint8_t* prev = recPtr(prevIdx);
        const float ringDt = newestTime - *reinterpret_cast<const float*>(prev + 0x00);
        const float newestFacing = *reinterpret_cast<const float*>(newest + 0x44);
        const float prevFacing = *reinterpret_cast<const float*>(prev + 0x44);
        if (std::isfinite(ringDt) && ringDt > 0.0f &&
            isFiniteAngle(newestFacing) && isFiniteAngle(prevFacing)) {
            const float rawDiff = newestFacing - prevFacing;
            if (std::fabs(rawDiff) > 180.0f || ringDt < 5.0f) {
                uint8_t* soldier = *reinterpret_cast<uint8_t**>(edi + 0x08);
                uint8_t* phys = soldier ? *reinterpret_cast<uint8_t**>(soldier + 0x44) : nullptr;
                if (phys) {
                    auto** physVt = *reinterpret_cast<void***>(phys);
                    if (reinterpret_cast<FnPhysNodeIsMobile>(physVt[0x130 / 4])(phys)) {
                        float yawRate = 0.0f;
                        if (ringDt >= 5.0f) {
                            yawRate = wrapAngle180(rawDiff) / (ringDt * 0.001f);
                        } else {
                            for (uint32_t step = 2; step < count; ++step) {
                                const uint8_t* cand = recPtr((head + 4u - step) & 3u);
                                const float span = newestTime - *reinterpret_cast<const float*>(cand + 0x00);
                                const float candFacing = *reinterpret_cast<const float*>(cand + 0x44);
                                if (std::isfinite(span) && span >= 5.0f && span < 500.0f &&
                                    isFiniteAngle(candFacing)) {
                                    yawRate = wrapAngle180(newestFacing - candFacing) / (span * 0.001f);
                                    break;
                                }
                            }
                        }
                        const float rotSpd[3] = {0.0f, yawRate, 0.0f};
                        reinterpret_cast<FnPhysNodeSetVec3>(physVt[0x68 / 4])(phys, rotSpd);
                        g_remoteSoldierYawClamps.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
    }
}

// SimpleObjectNetworkable::predict (0x0062F7D0, thisPtr = INetworkableObject* at +0x3C):
// Fixes FOUR verified retail PRBF2.exe bugs on remote vehicles & physics objects:
//   1. Ring-underflow forward warp: predictTime < m_records[m_tail].time fails findEmbracingIndices
//      and snaps forward 100-200ms to m_head. Fixed by clamping to the tail sample.
//   2. Unprotected finite-difference velocity: retail overwrites rec.vec38 using (rec - prev)/span
//      for ANY span > 0.0f, exploding velocity on sub-ms packet bunching or teleports. Fixed by
//      picking the newest prior ring slot with 5ms <= span < 500ms and rejecting >600 m/s teleports.
//   3. Missing rotational extrapolation: retail holds static rec.rotation during extrapolation. Fixed
//      with capped geodesic shortest-arc quaternion extrapolation along prevRec -> rec.
//   4. Missing post-extrapMs settle: retail returns without touching transform past extrapMs,
//      leaving stopped vehicles stranded at extrapolated overshoot. Fixed with a smooth 120ms cubic
//      settle back to confirmed server rec.position/rotation and a clean m_dword10 = 0 lock.
void __fastcall hookSimpleObjPredict(void* netObjThis, void* /*edx*/, float now) {
    if (!netObjThis || !g_exeBase || !g_fnQuatToMat || !g_fnSetSleepinessRec || !std::isfinite(now)) {
        if (g_origSimpleObjPredict) g_origSimpleObjPredict(netObjThis, now);
        return;
    }

    auto* esi = static_cast<uint8_t*>(netObjThis);
    // Verified retail offsets relative to INetworkableObject* (0x0062F7DB..0x0062FC74):
    //   -0x34 m_networkableInfo, -0x20 m_forceFullUpdate, -0x18 m_count,
    //   -0x14 m_head, -0x10 m_tail, -0x04 m_next,
    //   +0x08 m_object, +0x0C m_keepAwakeByte, +0x10 m_dword10,
    //   +0x18 m_predictTime, +0x1C m_records (stride 0xBC = 188B)
    const uint32_t head = *reinterpret_cast<const uint32_t*>(esi - 0x14) & 3u;
    *reinterpret_cast<uint32_t*>(esi - 0x04) = head; // m_next = m_head (always before gates)

    if (*(esi - 0x20) != 0) { // m_forceFullUpdate
        return;
    }

    uint8_t* obj = *reinterpret_cast<uint8_t**>(esi + 0x08);
    uint8_t* recordsBase = *reinterpret_cast<uint8_t**>(esi + 0x1C);
    void* netInfo = *reinterpret_cast<void**>(esi - 0x34);
    uint8_t* netMgr = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_NetworkManager);
    if (!obj || !recordsBase || !netInfo || !netMgr) {
        if (g_origSimpleObjPredict) g_origSimpleObjPredict(netObjThis, now);
        return;
    }

    auto** infoVt = *reinterpret_cast<void***>(netInfo);
    using FnGetMode = uint32_t(__thiscall*)(void*);
    uint32_t mode = reinterpret_cast<FnGetMode>(infoVt[0x24 / 4])(netInfo);
    const uint32_t globalMode = *reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_GlobalPredModeOff);
    if (mode == 1u && globalMode == 2u) {
        mode = 2u;
    }
    if (mode != 1u) {
        // Delegate PMNone (0) and disabled/other modes verbatim to retail
        if (g_origSimpleObjPredict) g_origSimpleObjPredict(netObjThis, now);
        return;
    }

    auto recPtr = [recordsBase](uint32_t idx) -> uint8_t* {
        return recordsBase + static_cast<size_t>(idx & 3u) * 0xBCu;
    };
    auto recTime = [&](uint32_t idx) -> float {
        return *reinterpret_cast<const float*>(recPtr(idx) + 0x00);
    };
    auto recPos = [&](uint32_t idx) -> const float* {
        return reinterpret_cast<const float*>(recPtr(idx) + 0x0C);
    };
    auto recRot = [&](uint32_t idx) -> Quat4 {
        return *reinterpret_cast<const Quat4*>(recPtr(idx) + 0x18);
    };

    uint8_t* rec = recPtr(head);
    uint8_t* comp = *reinterpret_cast<uint8_t**>(obj + 0x44);

    // Reconcile physics sleepiness identically to retail (0x0062F801..0x0062F85E)
    bool compMobile = false;
    void** compVt = nullptr;
    if (comp) {
        compVt = *reinterpret_cast<void***>(comp);
        compMobile = reinterpret_cast<FnPhysNodeIsMobile>(compVt[0x130 / 4])(comp);
        if (compMobile) {
            if (*(rec + 0x9C) != 0 || *(esi + 0x0C) != 0) {
                const int sleepiness = reinterpret_cast<FnPhysNodeGetInt>(compVt[0x124 / 4])(comp);
                if (sleepiness != -1) {
                    g_fnSetSleepinessRec(obj, -1);
                }
            } else {
                reinterpret_cast<FnPhysNodeVoid>(compVt[0x12C / 4])(comp);
            }
        }
    }

    const uint32_t count = *reinterpret_cast<const uint32_t*>(esi - 0x18);
    const uint32_t tail = *reinterpret_cast<const uint32_t*>(esi - 0x10) & 3u;
    const float interpMs = static_cast<float>(*reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_InterpTimeOff));
    const float extrapMs = static_cast<float>(*reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff));

    const float predictTime = now - interpMs;
    *reinterpret_cast<float*>(esi + 0x18) = predictTime; // m_predictTime

    const float newestTime = recTime(head);
    const float* newestPos = recPos(head);
    const Quat4 newestRot = recRot(head);
    if (!std::isfinite(predictTime) || !std::isfinite(newestTime) ||
        !isFiniteVec3(newestPos) || !isFiniteQuat(newestRot)) {
        return;
    }

    // Derive spike-guarded linear velocity & locate clean previous sample for rotational extrapolation
    float* velDst = reinterpret_cast<float*>(rec + 0x38);
    velDst[0] = 0.0f;
    velDst[1] = 0.0f;
    velDst[2] = 0.0f;

    bool haveValidPrev = false;
    uint32_t validPrevIdx = head;
    float validPrevSpan = 0.0f;
    constexpr float kMinVelSpanMs = 5.0f;
    constexpr float kMaxVehicleSpeedSq = 600.0f * 600.0f; // 600 m/s (>2x fastest jet; catches teleports)

    if (count > 1u && count <= 4u) {
        bool sawBunchedPrev = false;
        for (uint32_t step = 1; step < count; ++step) {
            const uint32_t candIdx = (head + 4u - step) & 3u;
            const float candTime = recTime(candIdx);
            const float span = newestTime - candTime;
            if (!std::isfinite(candTime) || !std::isfinite(span) || span < 0.0f) break;
            if (span > 0.0f && span < kMinVelSpanMs) {
                sawBunchedPrev = true;
                continue;
            }
            if (span >= kMinVelSpanMs && span < 500.0f) {
                const float* candPos = recPos(candIdx);
                const Quat4 candRot = recRot(candIdx);
                if (isFiniteVec3(candPos) && isFiniteQuat(candRot)) {
                    const float invSec = 1000.0f / span;
                    const float vx = (newestPos[0] - candPos[0]) * invSec;
                    const float vy = (newestPos[1] - candPos[1]) * invSec;
                    const float vz = (newestPos[2] - candPos[2]) * invSec;
                    const float v2 = vx * vx + vy * vy + vz * vz;
                    if (std::isfinite(v2) && v2 <= kMaxVehicleSpeedSq) {
                        velDst[0] = vx;
                        velDst[1] = vy;
                        velDst[2] = vz;
                        haveValidPrev = true;
                        validPrevIdx = candIdx;
                        validPrevSpan = span;
                    } else {
                        g_vehicleVelClamps.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                break;
            }
            if (span >= 500.0f) break;
        }
        if (sawBunchedPrev) {
            g_vehicleVelClamps.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // Mirror retail physics node motion updates (0x0062F961..0x0062FA3B)
    if (comp && compMobile) {
        const float zero[3] = {0.0f, 0.0f, 0.0f};
        reinterpret_cast<FnPhysNodeSetVec3>(compVt[0x64 / 4])(comp, velDst);
        reinterpret_cast<FnPhysNodeSetVec3>(compVt[0x74 / 4])(comp, zero);
        reinterpret_cast<FnPhysNodeSetVec3>(compVt[0x68 / 4])(comp, reinterpret_cast<const float*>(rec + 0x5C));
        reinterpret_cast<FnPhysNodeSetVec3>(compVt[0x78 / 4])(comp, zero);
        reinterpret_cast<FnPhysNodeSetVec3>(compVt[0x80 / 4])(comp, zero);
        reinterpret_cast<FnPhysNodeSetVec3>(compVt[0x7C / 4])(comp, zero);
    }

    if (predictTime <= newestTime) {
        if (count >= 2u && count <= 4u) {
            const float oldestTime = recTime(tail);
            if (std::isfinite(oldestTime)) {
                if (predictTime < oldestTime) {
                    // Ring-underflow tail clamp: hold freshest sample at oldestTime instead of warping to head
                    uint32_t clampIdx = tail;
                    for (uint32_t k = 1; k < count; ++k) {
                        const uint32_t idx = (tail + k) & 3u;
                        const float tk = recTime(idx);
                        if (std::isfinite(tk) && tk == oldestTime) {
                            clampIdx = idx;
                        } else {
                            break;
                        }
                    }
                    const float* cPos = recPos(clampIdx);
                    const Quat4 cRot = recRot(clampIdx);
                    if (isFiniteVec3(cPos) && isFiniteQuat(cRot)) {
                        applyObjectTransform(obj, cRot, cPos);
                        *reinterpret_cast<int32_t*>(esi + 0x10) = 2;
                        g_vehicleUnderflows.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                } else {
                    uint32_t lo = tail;
                    uint32_t hi = tail;
                    bool found = false;
                    for (uint32_t i = 1; i < count; ++i) {
                        const uint32_t idx = (tail + i) & 3u;
                        hi = idx;
                        const float ti = recTime(idx);
                        if (!std::isfinite(ti)) break;
                        if (ti > predictTime ||
                            (ti == predictTime && (recTime(lo) < predictTime || i + 1u >= count))) {
                            found = true;
                            break;
                        }
                        lo = idx;
                    }
                    if (found) {
                        const float t0 = recTime(lo);
                        const float t1 = recTime(hi);
                        const float span = t1 - t0;
                        const float* p0 = recPos(lo);
                        const float* p1 = recPos(hi);
                        const Quat4 q0 = recRot(lo);
                        const Quat4 q1 = recRot(hi);
                        if (std::isfinite(span) && span > 0.0f && span < 500.0f &&
                            isFiniteVec3(p0) && isFiniteVec3(p1) &&
                            isFiniteQuat(q0) && isFiniteQuat(q1)) {
                            const float frac = (span <= 1.0f)
                                ? 1.0f
                                : std::clamp((predictTime - t0) / span, 0.0f, 1.0f);
                            const Quat4 blended = slerpQuat(q0, q1, frac);
                            const float pos[3] = {
                                p0[0] + (p1[0] - p0[0]) * frac,
                                p0[1] + (p1[1] - p0[1]) * frac,
                                p0[2] + (p1[2] - p0[2]) * frac,
                            };
                            applyObjectTransform(obj, blended, pos);
                            *reinterpret_cast<int32_t*>(esi + 0x10) = 2;
                            g_vehicleInterps.fetch_add(1, std::memory_order_relaxed);
                            return;
                        }
                    }
                }
            }
        }
        // Fallback snap (count <= 1 or >= 500ms gap): exact retail snap
        applyObjectTransform(obj, newestRot, newestPos);
        *reinterpret_cast<int32_t*>(esi + 0x10) = 0;
        return;
    }

    // Extrapolation & clean post-extrapMs settle
    const float over = predictTime - newestTime;
    if (!std::isfinite(over)) return;

    const float baseSpan = haveValidPrev ? std::clamp(validPrevSpan, 33.0f, 100.0f) : 50.0f;
    auto dampedMs = [&](float dtMs) -> float {
        const float d = (dtMs <= baseSpan) ? dtMs : (baseSpan + (dtMs - baseSpan) * 0.5f);
        return std::min(d, extrapMs);
    };

    constexpr float kSettleMs = 120.0f;
    if (over <= extrapMs) {
        const float effMs = dampedMs(over);
        const float dtSec = effMs * 0.001f;
        const float pos[3] = {
            newestPos[0] + velDst[0] * dtSec,
            newestPos[1] + velDst[1] * dtSec,
            newestPos[2] + velDst[2] * dtSec,
        };
        Quat4 rot = newestRot;
        bool didRot = false;
        if (haveValidPrev && validPrevSpan >= kMinVelSpanMs) {
            const float rotFrac = std::min(effMs / validPrevSpan, 1.5f);
            rot = extrapolateQuat(recRot(validPrevIdx), newestRot, rotFrac, 0.45f, didRot);
        }
        applyObjectTransform(obj, rot, pos);
        *reinterpret_cast<int32_t*>(esi + 0x10) = 1;
        g_vehicleExtraps.fetch_add(1, std::memory_order_relaxed);
        if (didRot) g_vehicleRotExtraps.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    if (over < extrapMs + kSettleMs) {
        const float peakEffMs = dampedMs(extrapMs);
        const float u = std::clamp(1.0f - (over - extrapMs) / kSettleMs, 0.0f, 1.0f);
        const float smooth = u * u * (3.0f - 2.0f * u);
        const float effMs = peakEffMs * smooth;
        const float dtSec = effMs * 0.001f;
        const float pos[3] = {
            newestPos[0] + velDst[0] * dtSec,
            newestPos[1] + velDst[1] * dtSec,
            newestPos[2] + velDst[2] * dtSec,
        };
        Quat4 rot = newestRot;
        bool didRot = false;
        if (haveValidPrev && validPrevSpan >= kMinVelSpanMs) {
            const float rotFrac = std::min(effMs / validPrevSpan, 1.5f);
            rot = extrapolateQuat(recRot(validPrevIdx), newestRot, rotFrac, 0.45f, didRot);
        }
        applyObjectTransform(obj, rot, pos);
        *reinterpret_cast<int32_t*>(esi + 0x10) = 1;
        g_vehicleSettles.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    // Past extrapMs + kSettleMs: settle once onto exact server state so stopped vehicles do not
    // stay parked at overshoot, while avoiding redundant transform writes on idle/sleeping vehicles.
    auto* predState = reinterpret_cast<int32_t*>(esi + 0x10);
    if (*predState != 0) {
        applyObjectTransform(obj, newestRot, newestPos);
        *predState = 0;
        g_vehicleSettles.fetch_add(1, std::memory_order_relaxed);
    }
}

// GenericProjectileNetworkable::predict (0x00637120, thisPtr = INetworkableObject* at +0x3C):
// Fixes TWO runtime bugs (paired with 6-byte NOP at 0x00637691 removing bogus newest-prev<500 check):
//   1. Ring-underflow forward warp: clamps `now` to the oldest ring sample when predictTime < tail,
//      preventing 100-200ms forward warps on rockets, shells, grenades, and ATGMs while preserving
//      localProjectile blend initialization (`m_predictTime` at esi + 0x1C).
//   2. Sub-5ms packet-bunching velocity spike during extrapolation: substitutes the most recent
//      earlier ring sample with 5ms <= span < 500ms (or zeroes deltaTime) during g_origProjPredict
//      and restores `prev` immediately after.
void __fastcall hookProjectilePredict(void* netObjThis, void* /*edx*/, float now) {
    if (!g_origProjPredict) return;
    if (!netObjThis || !g_exeBase || !std::isfinite(now)) {
        g_origProjPredict(netObjThis, now);
        return;
    }

    auto* esi = static_cast<uint8_t*>(netObjThis);
    // Verified retail offsets relative to INetworkableObject* (0x0063712B..0x006376C5):
    //   -0x34 m_networkableInfo, -0x20 m_forceFullUpdate, -0x18 m_count,
    //   -0x14 m_head, -0x10 m_tail, +0x18 m_records (stride 0x50 = 80B), +0x1C m_predictTime
    if (*(esi - 0x20) != 0) {
        g_origProjPredict(netObjThis, now);
        return;
    }

    void* netInfo = *reinterpret_cast<void**>(esi - 0x34);
    uint8_t* records = *reinterpret_cast<uint8_t**>(esi + 0x18);
    uint8_t* netMgr = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_NetworkManager);
    const uint32_t count = *reinterpret_cast<const uint32_t*>(esi - 0x18);
    const uint32_t head = *reinterpret_cast<const uint32_t*>(esi - 0x14);
    const uint32_t tail = *reinterpret_cast<const uint32_t*>(esi - 0x10);
    if (!netInfo || !records || !netMgr || count < 2u || count > 4u || head >= 4u || tail >= 4u) {
        g_origProjPredict(netObjThis, now);
        return;
    }

    auto** infoVt = *reinterpret_cast<void***>(netInfo);
    using FnGetMode = uint32_t(__thiscall*)(void*);
    if (reinterpret_cast<FnGetMode>(infoVt[0x24 / 4])(netInfo) != 1u) {
        g_origProjPredict(netObjThis, now);
        return;
    }

    auto recPtr = [records](uint32_t idx) -> uint8_t* {
        return records + static_cast<size_t>(idx & 3u) * 0x50u;
    };
    auto recTime = [&](uint32_t idx) -> float {
        return *reinterpret_cast<const float*>(recPtr(idx) + 0x00);
    };

    const uint32_t interpMsU32 = *reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_InterpTimeOff);
    const float extrapMs = static_cast<float>(*reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff));
    const float newestTime = recTime(head);
    const double predictTime = static_cast<double>(now) - static_cast<double>(interpMsU32);

    if (std::isfinite(predictTime) && std::isfinite(newestTime)) {
        if (predictTime <= static_cast<double>(newestTime)) {
            float clampedNow = now;
            if (computeUnderflowClampedNow(now, interpMsU32, count, tail, head, recTime, clampedNow)) {
                auto* pPredictTime = reinterpret_cast<float*>(esi + 0x1C);
                const bool wasUninit = (*pPredictTime < 0.0f);
                g_origProjPredict(netObjThis, clampedNow);
                if (wasUninit && *pPredictTime == clampedNow) {
                    *pPredictTime = now;
                }
                g_projUnderflows.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        } else {
            const double over = predictTime - static_cast<double>(newestTime);
            if (std::isfinite(over) && over <= static_cast<double>(extrapMs)) {
                uint8_t* prev = recPtr((head + 3u) & 3u);
                const float prevTime = *reinterpret_cast<const float*>(prev + 0x00);
                const float rawSpan = newestTime - prevTime;
                if (std::isfinite(rawSpan) && rawSpan > 0.0f && rawSpan < 5.0f) {
                    float savedPos[3];
                    auto* prevPos = reinterpret_cast<float*>(prev + 0x08);
                    savedPos[0] = prevPos[0];
                    savedPos[1] = prevPos[1];
                    savedPos[2] = prevPos[2];

                    bool foundClean = false;
                    for (uint32_t step = 2; step < count; ++step) {
                        const uint8_t* cand = recPtr((head + 4u - step) & 3u);
                        const float candTime = *reinterpret_cast<const float*>(cand + 0x00);
                        const float span = newestTime - candTime;
                        const float* candPos = reinterpret_cast<const float*>(cand + 0x08);
                        if (std::isfinite(span) && span >= 5.0f && span < 500.0f && isFiniteVec3(candPos)) {
                            *reinterpret_cast<float*>(prev + 0x00) = candTime;
                            prevPos[0] = candPos[0];
                            prevPos[1] = candPos[1];
                            prevPos[2] = candPos[2];
                            foundClean = true;
                            break;
                        }
                    }
                    if (!foundClean) {
                        *reinterpret_cast<float*>(prev + 0x00) = newestTime; // zero velocity instead of 5000x spike
                    }

                    g_origProjPredict(netObjThis, now);

                    *reinterpret_cast<float*>(prev + 0x00) = prevTime;
                    prevPos[0] = savedPos[0];
                    prevPos[1] = savedPos[1];
                    prevPos[2] = savedPos[2];
                    g_projVelClamps.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
        }
    }

    g_origProjPredict(netObjThis, now);
}

// SoldierNetworkable::setPredictedState (0x0062CF90): retail overwrites remote soldier facing and
// look angles with un-interpolated update2 values and re-runs updateTransformation, snapping remote
// infantry at 20 Hz and discarding smooth yaw (while predict() also lacked 360-deg angle wrap).
void __fastcall hookSoldierSetPredState(void* thisPtr, void* /*edx*/, void* soldier,
                                        const void* update1, const void* update2, float fraction) {
    g_origSoldierSetPred(thisPtr, soldier, update1, update2, fraction);

    if (!soldier || !update1 || !update2 || !g_fnSoldierUpdateTrans || !g_fnSoldierUpdateCam) {
        return;
    }
    if (!(fraction >= 0.0f && fraction < 1.0f - 1e-6f)) {
        return;
    }

    const auto* u1 = static_cast<const uint8_t*>(update1);
    const auto* u2 = static_cast<const uint8_t*>(update2);
    auto* s = static_cast<uint8_t*>(soldier);

    // UPDATE offsets verified at 0x0062CFC5..0x0062CFE3:
    //   +0x44 facingDegrees       -> Soldier+0x224
    //   +0x48 lookLeftRightAngle  -> Soldier+0x240
    //   +0x50 lookUpDownAngle     -> Soldier+0x238
    const float f0 = *reinterpret_cast<const float*>(u1 + 0x44);
    const float f1 = *reinterpret_cast<const float*>(u2 + 0x44);
    const float lr0 = *reinterpret_cast<const float*>(u1 + 0x48);
    const float lr1 = *reinterpret_cast<const float*>(u2 + 0x48);
    const float ud0 = *reinterpret_cast<const float*>(u1 + 0x50);
    const float ud1 = *reinterpret_cast<const float*>(u2 + 0x50);

    if (!isFiniteAngle(f0) || !isFiniteAngle(f1) ||
        !isFiniteAngle(lr0) || !isFiniteAngle(lr1) ||
        !isFiniteAngle(ud0) || !isFiniteAngle(ud1)) {
        return;
    }

    if (f0 == f1 && lr0 == lr1 && ud0 == ud1) {
        return; // Unchanged pose; retail already applied exact angles
    }

    bool wrapped = false;
    const float diff = wrapAngleDiff180(f1 - f0, wrapped);
    *reinterpret_cast<float*>(s + 0x224) = wrapAngle180(f0 + diff * fraction);
    *reinterpret_cast<float*>(s + 0x240) = lr0 + (lr1 - lr0) * fraction;
    *reinterpret_cast<float*>(s + 0x238) = ud0 + (ud1 - ud0) * fraction;

    g_fnSoldierUpdateTrans(soldier);
    g_fnSoldierUpdateCam(soldier);

    g_remoteSoldierInterps.fetch_add(1, std::memory_order_relaxed);
    if (wrapped) {
        g_remoteSoldierSeamWraps.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace

void installNetQol(uintptr_t exeBase, const QolConfig& cfg, LogFn logFn) {
    g_exeBase = exeBase;
    g_cfg = cfg;
    g_logFn = logFn;

    if (cfg.netInterpFix) {
        // 0x004D3F00: 55 8B EC 51 53 8B 5D 08
        static const uint8_t kExpected[8] = {0x55, 0x8B, 0xEC, 0x51, 0x53, 0x8B, 0x5D, 0x08};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_GameClient_SetConnType);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookSetConnectionType),
                                    kExpected, sizeof(kExpected),
                                    reinterpret_cast<void**>(&g_origSetConnType));
        if (tramp) {
            if (logFn) {
                logFn("net_interp: installed at %p (force_lan=%d interp_ms=%d extrap_ms=%d)",
                      target, cfg.forceLanRate ? 1 : 0, cfg.interpMs, cfg.extrapMs);
            }
        } else {
            if (logFn) logFn("net_interp: prologue mismatch at %p", target);
        }
    }

    if (cfg.netSocketTuning) {
        // UDPSocket::create (0x006AD0C0): 55 8B EC 81 EC 08 01 00 00
        static const uint8_t kUdpExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x08, 0x01, 0x00, 0x00};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_UDPSocket_Create);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookUdpSocketCreate),
                                    kUdpExpected, sizeof(kUdpExpected),
                                    reinterpret_cast<void**>(&g_origUdpCreate));
        if (tramp) {
            if (logFn) logFn("net_socket_tuning: installed at %p", target);
        } else {
            if (logFn) logFn("net_socket_tuning: prologue mismatch at %p", target);
        }
    }

    if (cfg.netQosPriority) {
        // UDPSocket::connect (0x006AD5C0): 55 8B EC 56 6A 00
        static const uint8_t kConnExpected[6] = {0x55, 0x8B, 0xEC, 0x56, 0x6A, 0x00};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_UDPSocket_Connect);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookUdpSocketConnect),
                                    kConnExpected, sizeof(kConnExpected),
                                    reinterpret_cast<void**>(&g_origUdpConnect));
        if (tramp) {
            if (logFn) logFn("net_qos_priority: installed at %p (qWave AudioVideo + IP_TOS AF41 fallback)", target);
        } else {
            if (logFn) logFn("net_qos_priority: prologue mismatch at %p", target);
        }
    }

    if (cfg.fixRemoteSoldierInterp) {
        // Assign helper pointers BEFORE activating the detour
        g_fnSoldierUpdateTrans = reinterpret_cast<FnSoldierVoid>(
            exeBase + proffsets::exe::kFn_Soldier_UpdateTransform);
        g_fnSoldierUpdateCam = reinterpret_cast<FnSoldierVoid>(
            exeBase + proffsets::exe::kFn_Soldier_UpdateCamTransform);
        // SoldierNetworkable::setPredictedState (0x0062CF90): 55 8B EC 83 EC 08
        static const uint8_t kPredExpected[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_SoldierNet_SetPredState);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookSoldierSetPredState),
                                    kPredExpected, sizeof(kPredExpected),
                                    reinterpret_cast<void**>(&g_origSoldierSetPred));
        if (tramp) {
            if (logFn) logFn("fix_remote_soldier_interp: installed at %p", target);
        } else {
            if (logFn) logFn("fix_remote_soldier_interp: prologue mismatch at %p", target);
        }

        // SoldierNetworkable::predict (0x0062D130): 55 8B EC 83 EC 74
        static const uint8_t kSoldierPredExpected[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x74};
        void* predTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_SoldierNet_Predict);
        void* predTramp = installDetour(predTarget, reinterpret_cast<const void*>(&hookSoldierPredict),
                                        kSoldierPredExpected, sizeof(kSoldierPredExpected),
                                        reinterpret_cast<void**>(&g_origSoldierPredict));
        if (predTramp) {
            if (logFn) logFn("fix_remote_soldier_sink: installed at %p", predTarget);
        } else {
            if (logFn) logFn("fix_remote_soldier_sink: prologue mismatch at %p", predTarget);
        }
    }

    if (cfg.fixRemoteTurretInterp) {
        // Assign helper pointer BEFORE activating the detour
        g_fnRotBundleSetState = reinterpret_cast<FnRotBundleSetState>(
            exeBase + proffsets::exe::kFn_RotBundle_SetState);
        // RotationalBundleNetworkable::predict (0x00631C80): 55 8B EC 81 EC 90 00 00 00
        static const uint8_t kRotPredExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x90, 0x00, 0x00, 0x00};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_RotBundleNet_Predict);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookRotBundlePredict),
                                    kRotPredExpected, sizeof(kRotPredExpected),
                                    reinterpret_cast<void**>(&g_origRotBundlePredict));
        if (tramp) {
            if (logFn) logFn("fix_remote_turret_interp: installed at %p", target);
        } else {
            if (logFn) logFn("fix_remote_turret_interp: prologue mismatch at %p", target);
        }
    }

    if (cfg.fixRemoteVehicleInterp) {
        // Assign helper pointers BEFORE activating the detour
        g_fnSetSleepinessRec = reinterpret_cast<FnSetSleepinessRec>(
            exeBase + proffsets::exe::kFn_SetSleepinessRecursive);
        g_fnQuatToMat = reinterpret_cast<FnQuatToMat>(
            exeBase + proffsets::exe::kFn_Quat_ToMat);
        // SimpleObjectNetworkable::predict (0x0062F7D0): 55 8B EC 81 EC DC 00 00 00
        static const uint8_t kVehPredExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xDC, 0x00, 0x00, 0x00};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_SimpleObjNet_Predict);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookSimpleObjPredict),
                                    kVehPredExpected, sizeof(kVehPredExpected),
                                    reinterpret_cast<void**>(&g_origSimpleObjPredict));
        if (tramp) {
            if (logFn) logFn("fix_remote_vehicle_interp: installed at %p", target);
        } else {
            if (logFn) logFn("fix_remote_vehicle_interp: prologue mismatch at %p", target);
        }
    }

    if (cfg.fixRemoteProjectileInterp) {
        // Patch bogus pre-bracket newest-prev < 500ms check at 0x00637691 (0F 8A 14 01 00 00 -> 6x NOP)
        static const uint8_t kProjDtExpected[6] = {0x0F, 0x8A, 0x14, 0x01, 0x00, 0x00};
        static const uint8_t kProjDtNops[6] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
        void* dtSite = reinterpret_cast<void*>(exeBase + proffsets::exe::kPatch_ProjNet_PreBracketDt);
        const bool dtPatched =
            verifyBytes(dtSite, kProjDtExpected, sizeof(kProjDtExpected)) &&
            writeBytes(dtSite, kProjDtNops, sizeof(kProjDtNops));
        if (logFn) {
            logFn("fix_remote_projectile_interp: pre-bracket dt patch at %p %s",
                  dtSite, dtPatched ? "applied" : "skipped (bytes mismatch)");
        }

        // GenericProjectileNetworkable::predict (0x00637120): 55 8B EC 81 EC 14 01 00 00
        static const uint8_t kProjPredExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x14, 0x01, 0x00, 0x00};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_ProjNet_Predict);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookProjectilePredict),
                                    kProjPredExpected, sizeof(kProjPredExpected),
                                    reinterpret_cast<void**>(&g_origProjPredict));
        if (tramp) {
            if (logFn) logFn("fix_remote_projectile_interp: installed at %p", target);
        } else {
            if (logFn) logFn("fix_remote_projectile_interp: prologue mismatch at %p", target);
        }
    }
}

void shutdownNetQol(bool underLoaderLock) {
    AcquireSRWLockExclusive(&g_qosLock);
    g_qosShutDown = true;
    HANDLE handle = g_qosHandle;
    HMODULE mod = g_qwaveMod;
    FnQosRemoveSocketFromFlow fnRemove = g_fnQosRemoveSocketFromFlow;
    FnQosCloseHandle fnClose = g_fnQosCloseHandle;

    if (!underLoaderLock && handle) {
        for (auto& entry : g_qosFlowsTable) {
            if (entry.sock != 0 && entry.flowId != 0 && fnRemove) {
                fnRemove(handle, entry.sock, entry.flowId, 0);
            }
            entry.sock = 0;
            entry.flowId = 0;
        }
        if (fnClose) {
            fnClose(handle);
        }
    } else {
        for (auto& entry : g_qosFlowsTable) {
            entry.sock = 0;
            entry.flowId = 0;
        }
    }

    g_qosHandle = nullptr;
    g_fnQosCreateHandle = nullptr;
    g_fnQosCloseHandle = nullptr;
    g_fnQosAddSocketToFlow = nullptr;
    g_fnQosRemoveSocketFromFlow = nullptr;
    g_qwaveMod = nullptr;
    ReleaseSRWLockExclusive(&g_qosLock);

    if (!underLoaderLock && mod) {
        FreeLibrary(mod);
    }
}

void logNetQolStats(LogFn logFn) {
    if (!logFn) return;
    logFn("net_stats: setConnectionType_calls=%u last_type=%d interp=%ums extrap=%ums tuned_sockets=%u qos_flows=%u qos_failures=%u tos_tagged=%u remote_soldier_interps=%llu soldier_wraps=%llu soldier_extraps=%llu soldier_sink_clamps=%llu soldier_underflows=%llu soldier_yaw_clamps=%llu remote_turret_interps=%llu turret_extraps=%llu turret_wraps=%llu veh_interps=%llu veh_extraps=%llu veh_rot_extraps=%llu veh_underflows=%llu veh_vel_clamps=%llu veh_settles=%llu proj_underflows=%llu proj_vel_clamps=%llu",
          g_setConnCalls.load(std::memory_order_relaxed),
          g_lastAppliedType.load(std::memory_order_relaxed),
          g_lastAppliedInterp.load(std::memory_order_relaxed),
          g_lastAppliedExtrap.load(std::memory_order_relaxed),
          g_tunedSockets.load(std::memory_order_relaxed),
          g_qosFlows.load(std::memory_order_relaxed),
          g_qosFailures.load(std::memory_order_relaxed),
          g_tosTaggedSockets.load(std::memory_order_relaxed),
          static_cast<unsigned long long>(g_remoteSoldierInterps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteSoldierSeamWraps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteSoldierExtraps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteSoldierSinkClamps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteSoldierUnderflows.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteSoldierYawClamps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteTurretInterps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteTurretExtraps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteTurretSeamWraps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_vehicleInterps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_vehicleExtraps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_vehicleRotExtraps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_vehicleUnderflows.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_vehicleVelClamps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_vehicleSettles.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_projUnderflows.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_projVelClamps.load(std::memory_order_relaxed)));
}

} // namespace prqol
