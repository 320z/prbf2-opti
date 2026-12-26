#include "win_sandbox.h"

#include <psapi.h>
#include <shlobj.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace prbench {

namespace {

std::atomic<uint32_t> g_assertCount{0};
std::atomic<bool> g_dpiApplied{false};
std::string g_docsDirA;
std::wstring g_docsDirW;
DWORD g_lastHeartbeatTick = 0;
std::string g_lastHeartbeatPhase;

constexpr int kCsidlPersonal = 0x0005; // CSIDL_PERSONAL / CSIDL_MYDOCUMENTS

// FOLDERID_Documents = {FDD39AD0-238F-46AF-ADB4-6C85480369C7}
const GUID kFolderIdDocuments = {
    0xFDD39AD0, 0x238F, 0x46AF, {0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7}
};

using FnSHGetFolderPathA = HRESULT(WINAPI*)(HWND, int, HANDLE, DWORD, LPSTR);
using FnSHGetFolderPathW = HRESULT(WINAPI*)(HWND, int, HANDLE, DWORD, LPWSTR);
using FnSHGetSpecialFolderPathA = BOOL(WINAPI*)(HWND, LPSTR, int, BOOL);
using FnSHGetSpecialFolderPathW = BOOL(WINAPI*)(HWND, LPWSTR, int, BOOL);
using FnSHGetKnownFolderPath = HRESULT(WINAPI*)(const GUID*, DWORD, HANDLE, PWSTR*);

FnSHGetFolderPathA g_origSHGetFolderPathA = nullptr;
FnSHGetFolderPathW g_origSHGetFolderPathW = nullptr;
FnSHGetSpecialFolderPathA g_origSHGetSpecialFolderPathA = nullptr;
FnSHGetSpecialFolderPathW g_origSHGetSpecialFolderPathW = nullptr;
FnSHGetKnownFolderPath g_origSHGetKnownFolderPath = nullptr;

void createDirRecursiveA(const std::string& dir) {
    if (dir.empty()) return;
    std::string path = dir;
    for (char& c : path) {
        if (c == '/') c = '\\';
    }
    for (size_t i = 0; i < path.size(); ++i) {
        if (path[i] == '\\' && i > 0) {
            std::string sub = path.substr(0, i);
            if (!(sub.size() == 2 && sub[1] == ':')) {
                CreateDirectoryA(sub.c_str(), nullptr);
            }
        }
    }
    CreateDirectoryA(path.c_str(), nullptr);
}

bool isDocumentsCsidl(int csidl) {
    return (csidl & 0x00FF) == kCsidlPersonal;
}

HRESULT WINAPI hookSHGetFolderPathA(HWND hwnd, int csidl, HANDLE token, DWORD flags, LPSTR pszPath) {
    if (pszPath && !g_docsDirA.empty() && isDocumentsCsidl(csidl)) {
        createDirRecursiveA(g_docsDirA);
        std::strncpy(pszPath, g_docsDirA.c_str(), MAX_PATH - 1);
        pszPath[MAX_PATH - 1] = '\0';
        return S_OK;
    }
    if (g_origSHGetFolderPathA) {
        return g_origSHGetFolderPathA(hwnd, csidl, token, flags, pszPath);
    }
    return E_FAIL;
}

HRESULT WINAPI hookSHGetFolderPathW(HWND hwnd, int csidl, HANDLE token, DWORD flags, LPWSTR pszPath) {
    if (pszPath && !g_docsDirW.empty() && isDocumentsCsidl(csidl)) {
        createDirRecursiveA(g_docsDirA);
        wcsncpy(pszPath, g_docsDirW.c_str(), MAX_PATH - 1);
        pszPath[MAX_PATH - 1] = L'\0';
        return S_OK;
    }
    if (g_origSHGetFolderPathW) {
        return g_origSHGetFolderPathW(hwnd, csidl, token, flags, pszPath);
    }
    return E_FAIL;
}

BOOL WINAPI hookSHGetSpecialFolderPathA(HWND hwnd, LPSTR pszPath, int csidl, BOOL fCreate) {
    if (pszPath && !g_docsDirA.empty() && isDocumentsCsidl(csidl)) {
        createDirRecursiveA(g_docsDirA);
        std::strncpy(pszPath, g_docsDirA.c_str(), MAX_PATH - 1);
        pszPath[MAX_PATH - 1] = '\0';
        return TRUE;
    }
    if (g_origSHGetSpecialFolderPathA) {
        return g_origSHGetSpecialFolderPathA(hwnd, pszPath, csidl, fCreate);
    }
    return FALSE;
}

BOOL WINAPI hookSHGetSpecialFolderPathW(HWND hwnd, LPWSTR pszPath, int csidl, BOOL fCreate) {
    if (pszPath && !g_docsDirW.empty() && isDocumentsCsidl(csidl)) {
        createDirRecursiveA(g_docsDirA);
        wcsncpy(pszPath, g_docsDirW.c_str(), MAX_PATH - 1);
        pszPath[MAX_PATH - 1] = L'\0';
        return TRUE;
    }
    if (g_origSHGetSpecialFolderPathW) {
        return g_origSHGetSpecialFolderPathW(hwnd, pszPath, csidl, fCreate);
    }
    return FALSE;
}

HRESULT WINAPI hookSHGetKnownFolderPath(const GUID* rfid, DWORD flags, HANDLE token, PWSTR* ppszPath) {
    if (rfid && ppszPath && !g_docsDirW.empty() &&
        std::memcmp(rfid, &kFolderIdDocuments, sizeof(GUID)) == 0) {
        createDirRecursiveA(g_docsDirA);
        const size_t bytes = (g_docsDirW.size() + 1) * sizeof(wchar_t);
        PWSTR mem = static_cast<PWSTR>(CoTaskMemAlloc(bytes));
        if (!mem) return E_OUTOFMEMORY;
        std::memcpy(mem, g_docsDirW.c_str(), bytes);
        *ppszPath = mem;
        return S_OK;
    }
    if (g_origSHGetKnownFolderPath) {
        return g_origSHGetKnownFolderPath(rfid, flags, token, ppszPath);
    }
    return E_FAIL;
}

bool strEqualCaseInsensitive(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<char>(*b + 32) : *b;
        if (ca != cb) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

int patchModuleIat(HMODULE mod) {
    if (!mod) return 0;
    auto* base = reinterpret_cast<uint8_t*>(mod);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;

    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir.VirtualAddress == 0 || dir.Size == 0) return 0;

    int patched = 0;
    auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    for (; imp->Name != 0; ++imp) {
        const char* dllName = reinterpret_cast<const char*>(base + imp->Name);
        if (!strEqualCaseInsensitive(dllName, "shell32.dll") &&
            !strEqualCaseInsensitive(dllName, "shfolder.dll")) {
            continue;
        }
        if (imp->OriginalFirstThunk == 0 || imp->FirstThunk == 0) continue;

        auto* origThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk);
        auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);

        for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++iatThunk) {
            if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal)) continue;
            auto* byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
            const char* fnName = reinterpret_cast<const char*>(byName->Name);

            void* replacement = nullptr;
            void** origSlot = nullptr;

            if (std::strcmp(fnName, "SHGetFolderPathA") == 0) {
                replacement = reinterpret_cast<void*>(&hookSHGetFolderPathA);
                origSlot = reinterpret_cast<void**>(&g_origSHGetFolderPathA);
            } else if (std::strcmp(fnName, "SHGetFolderPathW") == 0) {
                replacement = reinterpret_cast<void*>(&hookSHGetFolderPathW);
                origSlot = reinterpret_cast<void**>(&g_origSHGetFolderPathW);
            } else if (std::strcmp(fnName, "SHGetSpecialFolderPathA") == 0) {
                replacement = reinterpret_cast<void*>(&hookSHGetSpecialFolderPathA);
                origSlot = reinterpret_cast<void**>(&g_origSHGetSpecialFolderPathA);
            } else if (std::strcmp(fnName, "SHGetSpecialFolderPathW") == 0) {
                replacement = reinterpret_cast<void*>(&hookSHGetSpecialFolderPathW);
                origSlot = reinterpret_cast<void**>(&g_origSHGetSpecialFolderPathW);
            } else if (std::strcmp(fnName, "SHGetKnownFolderPath") == 0) {
                replacement = reinterpret_cast<void*>(&hookSHGetKnownFolderPath);
                origSlot = reinterpret_cast<void**>(&g_origSHGetKnownFolderPath);
            } else {
                continue;
            }

            void* cur = reinterpret_cast<void*>(iatThunk->u1.Function);
            if (cur == replacement) continue;

            DWORD oldProt = 0;
            if (VirtualProtect(&iatThunk->u1.Function, sizeof(iatThunk->u1.Function),
                               PAGE_READWRITE, &oldProt)) {
                if (origSlot && *origSlot == nullptr) {
                    *origSlot = cur;
                }
                iatThunk->u1.Function = reinterpret_cast<ULONG_PTR>(replacement);
                VirtualProtect(&iatThunk->u1.Function, sizeof(iatThunk->u1.Function),
                               oldProt, &oldProt);
                ++patched;
            }
        }
    }
    return patched;
}

uint64_t currentUnixEpochMs() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER ui{};
    ui.LowPart = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    constexpr uint64_t kEpochDiff100ns = 116444736000000000ULL;
    if (ui.QuadPart < kEpochDiff100ns) return 0;
    return (ui.QuadPart - kEpochDiff100ns) / 10000ULL;
}

} // namespace

void applyDpiAwarenessFromEnv() {
    const char* v = std::getenv("PRBENCH_DPI_AWARE");
    if (!v || std::atoi(v) == 0) return;
    if (g_dpiApplied.exchange(true)) return;

    HMODULE user32 = GetModuleHandleA("user32.dll");
    if (!user32) user32 = LoadLibraryA("user32.dll");
    if (!user32) return;

    // Prefer Per-Monitor Aware V2 on Win10 1703+ (-4), falling back to SetProcessDPIAware()
    using FnSetDpiCtx = BOOL(WINAPI*)(HANDLE);
    auto pSetCtx = reinterpret_cast<FnSetDpiCtx>(
        reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDpiAwarenessContext")));
    if (pSetCtx) {
        if (pSetCtx(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4)))) {
            return;
        }
    }
    using FnSetDpiAware = BOOL(WINAPI*)();
    auto pSetAware = reinterpret_cast<FnSetDpiAware>(
        reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDPIAware")));
    if (pSetAware) {
        pSetAware();
    }
}

int installDocsRedirectFromEnv() {
    const char* envDir = std::getenv("PRBENCH_DOCS_DIR");
    if (!envDir || envDir[0] == '\0') return 0;

    if (g_docsDirA.empty()) {
        g_docsDirA = envDir;
        for (char& c : g_docsDirA) {
            if (c == '/') c = '\\';
        }
        while (g_docsDirA.size() > 3 && g_docsDirA.back() == '\\') {
            g_docsDirA.pop_back();
        }
        int wlen = MultiByteToWideChar(CP_UTF8, 0, g_docsDirA.c_str(), -1, nullptr, 0);
        if (wlen > 0) {
            g_docsDirW.resize(static_cast<size_t>(wlen - 1));
            MultiByteToWideChar(CP_UTF8, 0, g_docsDirA.c_str(), -1, &g_docsDirW[0], wlen);
        }
        createDirRecursiveA(g_docsDirA);
    }

    // Resolve original shell32 exports once as fallbacks
    HMODULE sh32 = GetModuleHandleA("shell32.dll");
    if (!sh32) sh32 = LoadLibraryA("shell32.dll");
    if (sh32) {
        if (!g_origSHGetFolderPathA)
            g_origSHGetFolderPathA = reinterpret_cast<FnSHGetFolderPathA>(reinterpret_cast<void*>(GetProcAddress(sh32, "SHGetFolderPathA")));
        if (!g_origSHGetFolderPathW)
            g_origSHGetFolderPathW = reinterpret_cast<FnSHGetFolderPathW>(reinterpret_cast<void*>(GetProcAddress(sh32, "SHGetFolderPathW")));
        if (!g_origSHGetSpecialFolderPathA)
            g_origSHGetSpecialFolderPathA = reinterpret_cast<FnSHGetSpecialFolderPathA>(reinterpret_cast<void*>(GetProcAddress(sh32, "SHGetSpecialFolderPathA")));
        if (!g_origSHGetSpecialFolderPathW)
            g_origSHGetSpecialFolderPathW = reinterpret_cast<FnSHGetSpecialFolderPathW>(reinterpret_cast<void*>(GetProcAddress(sh32, "SHGetSpecialFolderPathW")));
        if (!g_origSHGetKnownFolderPath)
            g_origSHGetKnownFolderPath = reinterpret_cast<FnSHGetKnownFolderPath>(reinterpret_cast<void*>(GetProcAddress(sh32, "SHGetKnownFolderPath")));
    }

    int total = 0;
    const char* targetModules[] = {
        nullptr, // main executable (PRBF2.exe)
        "RendDX9.dll",
        "BF2Audio.dll",
        "rhooks.dll",
        "pr_opti.dll",
        "pr_qol.dll",
    };
    for (const char* name : targetModules) {
        HMODULE m = GetModuleHandleA(name);
        if (m) {
            total += patchModuleIat(m);
        }
    }
    return total;
}

void applyBorderlessStyleIfRequested(HWND hwnd, UINT width, UINT height) {
    if (!hwnd || width == 0 || height == 0) return;
    const char* v = std::getenv("PRBENCH_BORDERLESS");
    if (!v || std::atoi(v) == 0) return;

    LONG style = GetWindowLongA(hwnd, GWL_STYLE);
    style &= ~(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_BORDER | WS_DLGFRAME);
    style |= WS_POPUP | WS_VISIBLE;
    SetWindowLongA(hwnd, GWL_STYLE, style);

    LONG exStyle = GetWindowLongA(hwnd, GWL_EXSTYLE);
    exStyle &= ~(WS_EX_DLGMODALFRAME | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE | WS_EX_WINDOWEDGE);
    SetWindowLongA(hwnd, GWL_EXSTYLE, exStyle);

    SetWindowPos(hwnd, HWND_TOP, 0, 0, static_cast<int>(width), static_cast<int>(height),
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
}

bool shouldForceVsyncOff() {
    const char* v = std::getenv("PRBENCH_FORCE_VSYNC_OFF");
    return v && std::atoi(v) != 0;
}

void incrementAssertCount() {
    g_assertCount.fetch_add(1, std::memory_order_relaxed);
}

uint32_t getAssertCount() {
    return g_assertCount.load(std::memory_order_relaxed);
}

void writePhaseHeartbeat(const std::string& outDir, const char* phase, int progress, int total, bool force) {
    if (outDir.empty() || !phase) return;
    const DWORD now = GetTickCount();
    if (!force && g_lastHeartbeatPhase == phase && (now - g_lastHeartbeatTick) < 1000u) {
        return;
    }
    g_lastHeartbeatTick = now;
    g_lastHeartbeatPhase = phase;

    std::string p = outDir + "\\prbench_phase.txt";
    if (std::FILE* fp = std::fopen(p.c_str(), "wb")) {
        std::fprintf(fp, "phase=%s progress=%d total=%d epoch_ms=%llu\n",
                     phase, progress, total,
                     static_cast<unsigned long long>(currentUnixEpochMs()));
        std::fclose(fp);
    }
}

ProcessMemSample sampleProcessMemory() {
    ProcessMemSample s{};
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(),
                             reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                             sizeof(pmc))) {
        s.workingSetMb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
        SIZE_T privBytes = pmc.PrivateUsage ? pmc.PrivateUsage : pmc.PagefileUsage;
        s.privateMb = static_cast<double>(privBytes) / (1024.0 * 1024.0);
    }
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        s.freeVaMb = static_cast<double>(ms.ullAvailVirtual) / (1024.0 * 1024.0);
    }
    return s;
}

} // namespace prbench
