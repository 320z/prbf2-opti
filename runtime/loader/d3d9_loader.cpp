// Standalone zero-overhead d3d9.dll loader shim for pr_opti.dll & pr_qol.dll.
//
// Forwards all D3D9 exports directly to the real system d3d9.dll (no proxy
// wrapper objects, zero per-frame overhead). When hosted inside PRBF2.exe or
// BF2.exe, loads sibling pr_opti.dll and pr_qol.dll on Direct3DCreate9()
// (after RendDX9.dll is loaded), records load diagnostics + GPU adapter info
// to d3d9_loader.log, and invokes PrOpti_Init() / PrQol_Init(). Non-game
// processes (e.g. PRLauncher.exe) receive a pure silent passthrough.

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d9.h>

#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>

#ifndef PR_OPTI_VERSION_STR
#define PR_OPTI_VERSION_STR "1.4.1"
#endif
#ifndef PR_OPTI_GIT_SHA_STR
#define PR_OPTI_GIT_SHA_STR "unknown"
#endif

namespace {

constexpr size_t kPathCap = MAX_PATH * 2;

HMODULE g_selfModule = nullptr;
HMODULE g_realD3D9 = nullptr;
HMODULE g_optDll = nullptr;
HMODULE g_qolDll = nullptr;
INIT_ONCE g_logInitOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_realInitOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_optInitOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_qolInitOnce = INIT_ONCE_STATIC_INIT;
SRWLOCK g_logLock = SRWLOCK_INIT;
wchar_t g_logPathW[kPathCap] = {};
std::atomic<bool> g_gpuLogged{false};

using FnDirect3DCreate9 = IDirect3D9*(WINAPI*)(UINT);
using FnDirect3DCreate9Ex = HRESULT(WINAPI*)(UINT, IDirect3D9Ex**);
using FnD3DPERF_BeginEvent = int(WINAPI*)(D3DCOLOR, LPCWSTR);
using FnD3DPERF_EndEvent = int(WINAPI*)();
using FnD3DPERF_GetStatus = DWORD(WINAPI*)();
using FnD3DPERF_QueryRepeatFrame = BOOL(WINAPI*)();
using FnD3DPERF_SetMarker = void(WINAPI*)(D3DCOLOR, LPCWSTR);
using FnD3DPERF_SetOptions = void(WINAPI*)(DWORD);
using FnD3DPERF_SetRegion = void(WINAPI*)(D3DCOLOR, LPCWSTR);
using FnDebugSetMute = void(WINAPI*)();
using FnEnableMaxWinShim = int(WINAPI*)(UINT);
using FnPrOptiInit = int(WINAPI*)();
using FnPrOptiShutdown = void(WINAPI*)();

FnDirect3DCreate9 pDirect3DCreate9 = nullptr;
FnDirect3DCreate9Ex pDirect3DCreate9Ex = nullptr;
FnD3DPERF_BeginEvent pD3DPERF_BeginEvent = nullptr;
FnD3DPERF_EndEvent pD3DPERF_EndEvent = nullptr;
FnD3DPERF_GetStatus pD3DPERF_GetStatus = nullptr;
FnD3DPERF_QueryRepeatFrame pD3DPERF_QueryRepeatFrame = nullptr;
FnD3DPERF_SetMarker pD3DPERF_SetMarker = nullptr;
FnD3DPERF_SetOptions pD3DPERF_SetOptions = nullptr;
FnD3DPERF_SetRegion pD3DPERF_SetRegion = nullptr;
FnDebugSetMute pDebugSetMute = nullptr;
FnEnableMaxWinShim pEnableMaxWinShim = nullptr;

bool equalsIgnoreCaseW(const wchar_t* a, const wchar_t* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (std::towlower(*a) != std::towlower(*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == L'\0' && *b == L'\0';
}

void wideToUtf8Buf(const wchar_t* wide, char* out, size_t outCap) {
    if (!out || outCap == 0) return;
    out[0] = '\0';
    if (!wide || !wide[0]) return;
    int n = WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, static_cast<int>(outCap), nullptr, nullptr);
    if (n <= 0) out[0] = '\0';
}

bool getEnvW(const wchar_t* name, wchar_t* out, size_t outCap) {
    if (!name || !out || outCap == 0) return false;
    DWORD n = GetEnvironmentVariableW(name, out, static_cast<DWORD>(outCap));
    if (n == 0 || n >= outCap) {
        out[0] = L'\0';
        return false;
    }
    return true;
}

bool isTargetGameProcess() {
    wchar_t exePath[kPathCap] = {};
    DWORD n = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(kPathCap));
    if (n == 0 || n >= kPathCap) return false;
    const wchar_t* base = std::wcsrchr(exePath, L'\\');
    base = base ? (base + 1) : exePath;
    return equalsIgnoreCaseW(base, L"PRBF2.exe") || equalsIgnoreCaseW(base, L"BF2.exe");
}

bool getModuleDirW(HMODULE mod, wchar_t* out, size_t outCap) {
    if (!out || outCap == 0) return false;
    DWORD n = GetModuleFileNameW(mod, out, static_cast<DWORD>(outCap));
    if (n == 0 || n >= outCap) {
        if (outCap >= 2) {
            out[0] = L'.';
            out[1] = L'\0';
            return true;
        }
        out[0] = L'\0';
        return false;
    }
    wchar_t* slash = std::wcsrchr(out, L'\\');
    if (slash) *slash = L'\0';
    return true;
}

bool joinPathW(wchar_t* out, size_t outCap, const wchar_t* dir, const wchar_t* name) {
    if (!out || outCap == 0 || !dir || !name) return false;
    int n = std::swprintf(out, outCap, L"%ls\\%ls", dir, name);
    return n > 0 && static_cast<size_t>(n) < outCap;
}

bool ensureDirRecursiveW(const wchar_t* dir) {
    if (!dir || dir[0] == L'\0') return false;
    DWORD attrs = GetFileAttributesW(dir);
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) return true;

    wchar_t buf[kPathCap] = {};
    int len = std::swprintf(buf, kPathCap, L"%ls", dir);
    if (len <= 0 || static_cast<size_t>(len) >= kPathCap) return false;

    for (wchar_t* p = buf; *p; ++p) {
        if ((*p == L'\\' || *p == L'/') && p > buf) {
            if (p - buf == 2 && buf[1] == L':') continue;
            const wchar_t saved = *p;
            *p = L'\0';
            DWORD a = GetFileAttributesW(buf);
            if (a == INVALID_FILE_ATTRIBUTES) {
                CreateDirectoryW(buf, nullptr);
            }
            *p = saved;
        }
    }
    if (CreateDirectoryW(buf, nullptr)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}

bool tryOpenLogInDirW(const wchar_t* dir, bool rotate, wchar_t* outPath, size_t outCap) {
    if (!ensureDirRecursiveW(dir)) return false;
    wchar_t cur[kPathCap] = {};
    if (!joinPathW(cur, kPathCap, dir, L"d3d9_loader.log")) return false;
    if (rotate) {
        DWORD attrs = GetFileAttributesW(cur);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            wchar_t prev[kPathCap] = {};
            if (joinPathW(prev, kPathCap, dir, L"d3d9_loader.prev.log")) {
                MoveFileExW(cur, prev, MOVEFILE_REPLACE_EXISTING);
            }
        }
    }
    std::FILE* fp = _wfopen(cur, rotate ? L"wb" : L"ab");
    if (!fp) return false;
    std::fclose(fp);
    int n = std::swprintf(outPath, outCap, L"%ls", cur);
    return n > 0 && static_cast<size_t>(n) < outCap;
}

void loaderLog(const char* fmt, ...) {
    SYSTEMTIME st{};
    GetLocalTime(&st);

    AcquireSRWLockExclusive(&g_logLock);
    if (g_logPathW[0] != L'\0') {
        std::FILE* fp = _wfopen(g_logPathW, L"ab");
        if (fp) {
            std::fprintf(fp, "%04u-%02u-%02u %02u:%02u:%02u.%03u [d3d9_loader] ",
                         st.wYear, st.wMonth, st.wDay,
                         st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
            va_list ap;
            va_start(ap, fmt);
            std::vfprintf(fp, fmt, ap);
            va_end(ap);
            std::fprintf(fp, "\n");
            std::fclose(fp);
        }
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

BOOL CALLBACK initLogCallback(PINIT_ONCE, PVOID, PVOID*) {
    if (!isTargetGameProcess()) return TRUE;

    bool fallbackUsed = false;
    wchar_t benchOut[kPathCap] = {};
    if (getEnvW(L"PRBENCH_OUT_DIR", benchOut, kPathCap)) {
        AcquireSRWLockExclusive(&g_logLock);
        if (!joinPathW(g_logPathW, kPathCap, benchOut, L"d3d9_loader.log")) {
            g_logPathW[0] = L'\0';
        }
        ReleaseSRWLockExclusive(&g_logLock);
    } else {
        wchar_t modDir[kPathCap] = {};
        wchar_t chosen[kPathCap] = {};
        bool ok = false;
        if (getModuleDirW(g_selfModule, modDir, kPathCap)) {
            ok = tryOpenLogInDirW(modDir, true, chosen, kPathCap);
        }
        if (!ok) {
            wchar_t lad[kPathCap] = {};
            wchar_t fallbackDir[kPathCap] = {};
            if (getEnvW(L"LOCALAPPDATA", lad, kPathCap) &&
                joinPathW(fallbackDir, kPathCap, lad, L"PROpti\\logs")) {
                ok = tryOpenLogInDirW(fallbackDir, true, chosen, kPathCap);
                if (ok) fallbackUsed = true;
            }
        }
        if (!ok) {
            wchar_t tmp[kPathCap] = {};
            wchar_t fallbackDir[kPathCap] = {};
            if (getEnvW(L"TEMP", tmp, kPathCap) &&
                joinPathW(fallbackDir, kPathCap, tmp, L"PROpti\\logs")) {
                ok = tryOpenLogInDirW(fallbackDir, true, chosen, kPathCap);
                if (ok) fallbackUsed = true;
            }
        }
        if (ok) {
            AcquireSRWLockExclusive(&g_logLock);
            std::swprintf(g_logPathW, kPathCap, L"%ls", chosen);
            ReleaseSRWLockExclusive(&g_logLock);
        }
    }

    wchar_t exePathW[kPathCap] = {};
    GetModuleFileNameW(nullptr, exePathW, static_cast<DWORD>(kPathCap));
    const wchar_t* baseW = std::wcsrchr(exePathW, L'\\');
    baseW = baseW ? (baseW + 1) : exePathW;
    char baseUtf8[260] = {};
    wideToUtf8Buf(baseW, baseUtf8, sizeof(baseUtf8));
    loaderLog("init: version=%s git=%s pid=%lu host=%s",
              PR_OPTI_VERSION_STR, PR_OPTI_GIT_SHA_STR,
              static_cast<unsigned long>(GetCurrentProcessId()), baseUtf8);
    if (fallbackUsed) {
        char pathUtf8[kPathCap * 2] = {};
        wideToUtf8Buf(g_logPathW, pathUtf8, sizeof(pathUtf8));
        loaderLog("WARN: game folder not writable; writing loader log to fallback %s", pathUtf8);
    }
    return TRUE;
}

void ensureLogInit() {
    InitOnceExecuteOnce(&g_logInitOnce, initLogCallback, nullptr, nullptr);
}

void logGpuAdapterOnce(IDirect3D9* d3d) {
    if (!d3d || !isTargetGameProcess()) return;
    if (g_gpuLogged.exchange(true, std::memory_order_acq_rel)) return;
    D3DADAPTER_IDENTIFIER9 ident{};
    HRESULT hr = d3d->GetAdapterIdentifier(D3DADAPTER_DEFAULT, 0, &ident);
    if (SUCCEEDED(hr)) {
        const DWORD hi = static_cast<DWORD>(ident.DriverVersion.HighPart);
        const DWORD lo = static_cast<DWORD>(ident.DriverVersion.LowPart);
        loaderLog("gpu: desc=\"%s\" driver=\"%s\" ver=%u.%u.%u.%u vendor=0x%04lX device=0x%04lX",
                  ident.Description,
                  ident.Driver,
                  static_cast<unsigned>((hi >> 16) & 0xFFFFu),
                  static_cast<unsigned>(hi & 0xFFFFu),
                  static_cast<unsigned>((lo >> 16) & 0xFFFFu),
                  static_cast<unsigned>(lo & 0xFFFFu),
                  static_cast<unsigned long>(ident.VendorId),
                  static_cast<unsigned long>(ident.DeviceId));
    } else {
        loaderLog("gpu: GetAdapterIdentifier failed (hr=0x%08lX)", static_cast<unsigned long>(hr));
    }
}

BOOL CALLBACK initRealD3D9Callback(PINIT_ONCE, PVOID, PVOID*) {
    ensureLogInit();

    wchar_t overridePathW[kPathCap] = {};
    if (getEnvW(L"PR_OPTI_REAL_D3D9", overridePathW, kPathCap)) {
        char overrideUtf8[kPathCap * 2] = {};
        wideToUtf8Buf(overridePathW, overrideUtf8, sizeof(overrideUtf8));
        HMODULE m = LoadLibraryW(overridePathW);
        if (m && m != g_selfModule) {
            if (GetProcAddress(m, "Direct3DCreate9") != nullptr) {
                g_realD3D9 = m;
                loaderLog("real d3d9: loaded PR_OPTI_REAL_D3D9=\"%s\" (%p)", overrideUtf8, m);
            } else {
                loaderLog("WARN: PR_OPTI_REAL_D3D9=\"%s\" missing Direct3DCreate9; ignoring", overrideUtf8);
                FreeLibrary(m);
                g_realD3D9 = nullptr;
            }
        } else {
            loaderLog("WARN: failed loading PR_OPTI_REAL_D3D9=\"%s\" (err=%lu)",
                      overrideUtf8, static_cast<unsigned long>(GetLastError()));
        }
    }

    // Optional sibling chain target (e.g. DXVK/ReShade renamed to d3d9_chain.dll by PR Opti Manager).
    if (!g_realD3D9) {
        wchar_t modDir[kPathCap] = {};
        wchar_t chainPath[kPathCap] = {};
        if (getModuleDirW(g_selfModule, modDir, kPathCap) &&
            joinPathW(chainPath, kPathCap, modDir, L"d3d9_chain.dll")) {
            DWORD attrs = GetFileAttributesW(chainPath);
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                HMODULE m = LoadLibraryW(chainPath);
                if (m && m != g_selfModule) {
                    if (GetProcAddress(m, "Direct3DCreate9") != nullptr) {
                        g_realD3D9 = m;
                        loaderLog("real d3d9: chained sibling d3d9_chain.dll (%p)", m);
                    } else {
                        loaderLog("WARN: d3d9_chain.dll missing Direct3DCreate9 export; falling back to system d3d9.dll");
                        FreeLibrary(m);
                    }
                } else {
                    loaderLog("WARN: failed loading d3d9_chain.dll (err=%lu); falling back to system d3d9.dll",
                              static_cast<unsigned long>(GetLastError()));
                }
            }
        }
    }

    if (!g_realD3D9) {
        wchar_t sysDir[kPathCap] = {};
        wchar_t fullPath[kPathCap] = {};
        if (GetSystemDirectoryW(sysDir, static_cast<DWORD>(kPathCap)) > 0 &&
            joinPathW(fullPath, kPathCap, sysDir, L"d3d9.dll")) {
            char fullUtf8[kPathCap * 2] = {};
            wideToUtf8Buf(fullPath, fullUtf8, sizeof(fullUtf8));
            HMODULE m = LoadLibraryW(fullPath);
            if (m && m != g_selfModule) {
                g_realD3D9 = m;
                loaderLog("real d3d9: loaded system \"%s\" (%p)", fullUtf8, m);
            } else {
                loaderLog("ERROR: failed loading system \"%s\" (err=%lu)",
                          fullUtf8, static_cast<unsigned long>(GetLastError()));
            }
        }
    }

    if (!g_realD3D9) return FALSE;

    pDirect3DCreate9 = reinterpret_cast<FnDirect3DCreate9>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "Direct3DCreate9")));
    pDirect3DCreate9Ex = reinterpret_cast<FnDirect3DCreate9Ex>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "Direct3DCreate9Ex")));
    pD3DPERF_BeginEvent = reinterpret_cast<FnD3DPERF_BeginEvent>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "D3DPERF_BeginEvent")));
    pD3DPERF_EndEvent = reinterpret_cast<FnD3DPERF_EndEvent>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "D3DPERF_EndEvent")));
    pD3DPERF_GetStatus = reinterpret_cast<FnD3DPERF_GetStatus>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "D3DPERF_GetStatus")));
    pD3DPERF_QueryRepeatFrame = reinterpret_cast<FnD3DPERF_QueryRepeatFrame>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "D3DPERF_QueryRepeatFrame")));
    pD3DPERF_SetMarker = reinterpret_cast<FnD3DPERF_SetMarker>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "D3DPERF_SetMarker")));
    pD3DPERF_SetOptions = reinterpret_cast<FnD3DPERF_SetOptions>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "D3DPERF_SetOptions")));
    pD3DPERF_SetRegion = reinterpret_cast<FnD3DPERF_SetRegion>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "D3DPERF_SetRegion")));
    pDebugSetMute = reinterpret_cast<FnDebugSetMute>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "DebugSetMute")));
    pEnableMaxWinShim = reinterpret_cast<FnEnableMaxWinShim>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "Direct3D9EnableMaximizedWindowedModeShim")));
    return pDirect3DCreate9 != nullptr ? TRUE : FALSE;
}

bool ensureRealD3D9() {
    InitOnceExecuteOnce(&g_realInitOnce, initRealD3D9Callback, nullptr, nullptr);
    return pDirect3DCreate9 != nullptr;
}

void loadSiblingDll(const char* dllName, const wchar_t* dllNameW,
                    const char* disableEnv, const wchar_t* disableEnvW,
                    const wchar_t* pathEnvW, const char* initExport, HMODULE& outHandle) {
    if (!isTargetGameProcess()) return;
    ensureLogInit();

    wchar_t disabled[16] = {};
    if (getEnvW(disableEnvW, disabled, 16) && disabled[0] == L'1' && disabled[1] == L'\0') {
        loaderLog("%s: skipped (%s=1)", dllName, disableEnv);
        return;
    }

    wchar_t dllPathW[kPathCap] = {};
    if (!getEnvW(pathEnvW, dllPathW, kPathCap)) {
        wchar_t modDir[kPathCap] = {};
        if (!getModuleDirW(g_selfModule, modDir, kPathCap) ||
            !joinPathW(dllPathW, kPathCap, modDir, dllNameW)) {
            loaderLog("ERROR: failed resolving sibling path for %s", dllName);
            return;
        }
    }

    char dllPathUtf8[kPathCap * 2] = {};
    wideToUtf8Buf(dllPathW, dllPathUtf8, sizeof(dllPathUtf8));

    DWORD attrs = GetFileAttributesW(dllPathW);
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        loaderLog("%s: not present at \"%s\"", dllName, dllPathUtf8);
        return;
    }

    HMODULE m = LoadLibraryW(dllPathW);
    if (!m) {
        loaderLog("ERROR: LoadLibraryW(\"%s\") failed (err=%lu — check antivirus quarantine or 32-bit DLL integrity)",
                  dllPathUtf8, static_cast<unsigned long>(GetLastError()));
        return;
    }
    if (m == g_selfModule) {
        outHandle = nullptr;
        return;
    }
    outHandle = m;
    auto pInit = reinterpret_cast<FnPrOptiInit>(reinterpret_cast<void*>(GetProcAddress(outHandle, initExport)));
    if (pInit) {
        int rc = pInit();
        loaderLog("%s: loaded at %p, %s() -> %d", dllName, outHandle, initExport, rc);
    } else {
        loaderLog("ERROR: %s loaded at %p but missing %s export", dllName, outHandle, initExport);
    }
}

BOOL CALLBACK initOptDllCallback(PINIT_ONCE, PVOID, PVOID*) {
    loadSiblingDll("pr_opti.dll", L"pr_opti.dll", "PR_OPTI_DISABLE", L"PR_OPTI_DISABLE",
                   L"PR_OPTI_DLL", "PrOpti_Init", g_optDll);
    return TRUE;
}

void ensureOptDllLoaded() {
    InitOnceExecuteOnce(&g_optInitOnce, initOptDllCallback, nullptr, nullptr);
}

BOOL CALLBACK initQolDllCallback(PINIT_ONCE, PVOID, PVOID*) {
    loadSiblingDll("pr_qol.dll", L"pr_qol.dll", "PR_QOL_DISABLE", L"PR_QOL_DISABLE",
                   L"PR_QOL_DLL", "PrQol_Init", g_qolDll);
    return TRUE;
}

void ensureQolDllLoaded() {
    InitOnceExecuteOnce(&g_qolInitOnce, initQolDllCallback, nullptr, nullptr);
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_selfModule = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        if (lpvReserved == nullptr) {
            if (g_qolDll) {
                auto pShutdown = reinterpret_cast<FnPrOptiShutdown>(reinterpret_cast<void*>(GetProcAddress(g_qolDll, "PrQol_Shutdown")));
                if (pShutdown) pShutdown();
                g_qolDll = nullptr;
            }
            if (g_optDll) {
                auto pShutdown = reinterpret_cast<FnPrOptiShutdown>(reinterpret_cast<void*>(GetProcAddress(g_optDll, "PrOpti_Shutdown")));
                if (pShutdown) pShutdown();
                g_optDll = nullptr;
            }
        }
    }
    return TRUE;
}

#pragma GCC visibility push(default)
extern "C" {

IDirect3D9* WINAPI Direct3DCreate9(UINT SDKVersion) {
    if (!ensureRealD3D9()) return nullptr;
    ensureOptDllLoaded();
    ensureQolDllLoaded();
    IDirect3D9* d3d = pDirect3DCreate9(SDKVersion);
    logGpuAdapterOnce(d3d);
    return d3d;
}

HRESULT WINAPI Direct3DCreate9Ex(UINT SDKVersion, IDirect3D9Ex** ppD3D) {
    if (!ensureRealD3D9() || !pDirect3DCreate9Ex) return D3DERR_NOTAVAILABLE;
    ensureOptDllLoaded();
    ensureQolDllLoaded();
    HRESULT hr = pDirect3DCreate9Ex(SDKVersion, ppD3D);
    if (SUCCEEDED(hr) && ppD3D && *ppD3D) {
        logGpuAdapterOnce(*ppD3D);
    }
    return hr;
}

int WINAPI D3DPERF_BeginEvent(D3DCOLOR col, LPCWSTR wszName) {
    if (ensureRealD3D9() && pD3DPERF_BeginEvent) return pD3DPERF_BeginEvent(col, wszName);
    return 0;
}

int WINAPI D3DPERF_EndEvent() {
    if (ensureRealD3D9() && pD3DPERF_EndEvent) return pD3DPERF_EndEvent();
    return 0;
}

DWORD WINAPI D3DPERF_GetStatus() {
    if (ensureRealD3D9() && pD3DPERF_GetStatus) return pD3DPERF_GetStatus();
    return 0;
}

BOOL WINAPI D3DPERF_QueryRepeatFrame() {
    if (ensureRealD3D9() && pD3DPERF_QueryRepeatFrame) return pD3DPERF_QueryRepeatFrame();
    return FALSE;
}

void WINAPI D3DPERF_SetMarker(D3DCOLOR col, LPCWSTR wszName) {
    if (ensureRealD3D9() && pD3DPERF_SetMarker) pD3DPERF_SetMarker(col, wszName);
}

void WINAPI D3DPERF_SetOptions(DWORD dwOptions) {
    if (ensureRealD3D9() && pD3DPERF_SetOptions) pD3DPERF_SetOptions(dwOptions);
}

void WINAPI D3DPERF_SetRegion(D3DCOLOR col, LPCWSTR wszName) {
    if (ensureRealD3D9() && pD3DPERF_SetRegion) pD3DPERF_SetRegion(col, wszName);
}

void WINAPI DebugSetMute() {
    if (ensureRealD3D9() && pDebugSetMute) pDebugSetMute();
}

int WINAPI Direct3D9EnableMaximizedWindowedModeShim(UINT a) {
    if (ensureRealD3D9() && pEnableMaxWinShim) return pEnableMaxWinShim(a);
    return 0;
}

} // extern "C"
#pragma GCC visibility pop
