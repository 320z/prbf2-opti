#include "load_opt.h"

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fx_cache.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "timing.h"

namespace propti {

namespace {

uintptr_t g_exeBase = 0;
bool g_gsiPatched = false;
bool g_l2aApplied = false;
bool g_l2bApplied = false;
bool g_l2cApplied = false;
bool g_l9Applied = false;
bool g_l10aApplied = false;
bool g_l10bApplied = false;
bool g_l11Applied = false;

std::atomic<uint32_t> g_gsiFastCalls{0};
std::atomic<uint32_t> g_cfxDoubleReadSkips{0};
std::atomic<uint32_t> g_fxRealReads{0};

using FnReadEffectFile = uint32_t(__thiscall*)(void* thisPtr, const VC71String* path, uint8_t** outBuf);
FnReadEffectFile g_origReadEffectFile = nullptr;

// ---------------------------------------------------------------------------
// L1: Retail PRBF2.exe 0x005A07C0: GSIStartAvailableCheck(ecx = const char* gamename)
// ---------------------------------------------------------------------------
PR_HOOK_ALIGN void __fastcall fastGsiStartAvailableCheck(const char* gamename) {
    if (g_exeBase) {
        char* dst = reinterpret_cast<char*>(g_exeBase + proffsets::exe::kGlobal_GSIAvailGameName);
        if (gamename) {
            size_t i = 0;
            for (; i < 63 && gamename[i] != '\0'; ++i) {
                dst[i] = gamename[i];
            }
            dst[i] = '\0';
        } else {
            dst[0] = '\0';
        }
        *reinterpret_cast<uint32_t*>(g_exeBase + proffsets::exe::kGlobal_GSIAvailSock) = 0xFFFFFFFFu;
        *reinterpret_cast<uint32_t*>(g_exeBase + proffsets::exe::kGlobal_GSIAvailResult) = 1u;
    }
    g_gsiFastCalls.fetch_add(1, std::memory_order_relaxed);
}

bool installFastGameSpyCheck(uintptr_t exeBase, LoadOptLogFn logFn) {
    static const uint8_t kExpectedPrologue[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x44};
    uint8_t* fn = reinterpret_cast<uint8_t*>(exeBase + proffsets::exe::kFn_GSIStartAvailableCheck);
    if (!isReadable(fn, sizeof(kExpectedPrologue))) {
        if (logFn) logFn("L1 fast_gamespy_check: target %p unreadable", fn);
        return false;
    }
    if (std::memcmp(fn, kExpectedPrologue, sizeof(kExpectedPrologue)) != 0) {
        if (logFn) {
            logFn("L1 fast_gamespy_check: prologue mismatch at %p (%02X %02X %02X %02X %02X %02X)",
                  fn, fn[0], fn[1], fn[2], fn[3], fn[4], fn[5]);
        }
        return false;
    }

    if (!patchRel32Jump(fn, kExpectedPrologue, 5u,
                        reinterpret_cast<const void*>(&fastGsiStartAvailableCheck),
                        logFn, "L1 fast_gamespy_check")) {
        return false;
    }
    g_gsiPatched = true;
    if (logFn) {
        logFn("L1 fast_gamespy_check installed at %p -> %p",
              fn, reinterpret_cast<void*>(&fastGsiStartAvailableCheck));
    }
    return true;
}

// ---------------------------------------------------------------------------
// L2a: Clear RendDX9.dll first-load shader reload flag byte (ds:0x10238248).
// ---------------------------------------------------------------------------
bool applySkipFirstShaderReload(uintptr_t rendBase, LoadOptLogFn logFn) {
    uint8_t* flag = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kGlobal_FirstLevelShaderReload);
    if (!isReadable(flag, sizeof(uint32_t))) {
        if (logFn) logFn("L2a skip_first_shader_reload: target %p unreadable", flag);
        return false;
    }
    uint8_t prev = *flag;
    if (prev > 1u) {
        if (logFn) {
            logFn("L2a skip_first_shader_reload: unexpected value %u at %p, skipping",
                  static_cast<unsigned>(prev), flag);
        }
        return false;
    }
    *flag = 0;
    g_l2aApplied = true;
    if (logFn) logFn("L2a skip_first_shader_reload applied at %p (was %u -> 0)", flag, static_cast<unsigned>(prev));
    return true;
}

// ---------------------------------------------------------------------------
// L2b: Eliminate shipped .cfx double-read in EffectManager::compileEffect.
// ---------------------------------------------------------------------------
bool endsWithCfx(const VC71String* path) {
    if (!path || !isReadable(path, sizeof(VC71String)) || path->capacity > 65536u) return false;
    if (path->size < 4 || path->size > 4096) return false;
    const char* p = path->c_str();
    if (!p || !isReadable(p, path->size)) return false;
    size_t n = path->size;
    return p[n - 4] == '.' &&
           std::tolower(static_cast<unsigned char>(p[n - 3])) == 'c' &&
           std::tolower(static_cast<unsigned char>(p[n - 2])) == 'f' &&
           std::tolower(static_cast<unsigned char>(p[n - 1])) == 'x';
}

PR_HOOK_ALIGN uint32_t __fastcall hookCompileEffectReadFile(void* thisPtr, void* /*edx*/, const VC71String* path, uint8_t** outBuf) {
    if (endsWithCfx(path)) {
        if (outBuf) *outBuf = nullptr;
        g_cfxDoubleReadSkips.fetch_add(1, std::memory_order_relaxed);
        return 1u;
    }
    g_fxRealReads.fetch_add(1, std::memory_order_relaxed);
    return g_origReadEffectFile ? g_origReadEffectFile(thisPtr, path, outBuf) : 0u;
}

bool installSingleReadCfx(uintptr_t rendBase, LoadOptLogFn logFn) {
    uint8_t* site = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kCallSite_CompileEffect_Read);
    const uintptr_t expected = rendBase + proffsets::renddx9::kFn_EffectMgr_ReadEffectFile;
    void* orig = nullptr;
    if (!patchRel32Call(site, expected, reinterpret_cast<const void*>(&hookCompileEffectReadFile),
                        &orig, logFn, "L2b single_read_cfx")) {
        return false;
    }
    g_origReadEffectFile = reinterpret_cast<FnReadEffectFile>(orig);
    g_l2bApplied = true;
    if (logFn) logFn("L2b single_read_cfx installed at %p", site);
    return true;
}

// ---------------------------------------------------------------------------
// L2c: Default GSDeferredShaderPermutation to true (opt-in, off by default).
// ---------------------------------------------------------------------------
bool applyDeferredShaders(uintptr_t rendBase, LoadOptLogFn logFn) {
    struct PatchSite {
        uintptr_t rva;
        uint8_t expected[4];
        const char* label;
    };
    static const PatchSite kSites[2] = {
        {proffsets::renddx9::kPatch_DeferredShaderDef1, {0xC6, 0x45, 0x0F, 0x00}, "L2c deferred_shaders[1]"},
        {proffsets::renddx9::kPatch_DeferredShaderDef2, {0xC6, 0x45, 0x0B, 0x00}, "L2c deferred_shaders[2]"},
    };

    for (const auto& s : kSites) {
        uint8_t* p = reinterpret_cast<uint8_t*>(rendBase + s.rva);
        if (!isReadable(p, 4) || std::memcmp(p, s.expected, 4) != 0) {
            if (logFn) logFn("L2c deferred_shaders: byte mismatch at %p, aborting", p);
            return false;
        }
    }

    static const uint8_t kExpectedImm = 0x00;
    static const uint8_t kNewImm = 0x01;
    int patched = 0;
    for (const auto& s : kSites) {
        uint8_t* p = reinterpret_cast<uint8_t*>(rendBase + s.rva);
        if (patchBytes(p + 3, &kExpectedImm, &kNewImm, 1u, logFn, s.label)) {
            ++patched;
        } else if (logFn) {
            logFn("L2c deferred_shaders: failed to patch %s at %p (patched=%d/2)", s.label, p + 3, patched);
        }
    }
    g_l2cApplied = (patched == 2);
    if (logFn) logFn("L2c deferred_shaders patched %d/2 sites", patched);
    return g_l2cApplied;
}

// ---------------------------------------------------------------------------
// L9: Shorten RendDX9 CPU MHz RDTSC/QPC Sleep(1000) -> Sleep(20).
// Verified at RendDX9+0x00ED8F: 68 E8 03 00 00 (push 0x3E8) -> push 0x14 (20ms).
// ---------------------------------------------------------------------------
bool applyFastCpuProbe(uintptr_t rendBase, LoadOptLogFn logFn) {
    static const uint8_t kExpected[5] = {0x68, 0xE8, 0x03, 0x00, 0x00};
    uint8_t* p = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kPatch_CpuProbe_SleepMs);
    if (!isReadable(p, sizeof(kExpected)) || std::memcmp(p, kExpected, sizeof(kExpected)) != 0) {
        if (logFn) logFn("L9 fast_cpu_probe: byte mismatch at %p, skipping", p);
        return false;
    }
    static const uint8_t kNewMs[4] = {0x14, 0x00, 0x00, 0x00};
    if (!patchBytes(p + 1, kExpected + 1, kNewMs, sizeof(kNewMs), logFn, "L9 fast_cpu_probe")) {
        return false;
    }
    g_l9Applied = true;
    if (logFn) logFn("L9 fast_cpu_probe patched at %p (Sleep 1000ms -> 20ms)", p);
    return true;
}

// ---------------------------------------------------------------------------
// L10: Persistent binary FX cache for ShaderManager & DiceEffect .fx compiles.
// Caches official D3DX9 compiled binary effect blobs (ID3DXEffectCompiler::CompileEffect)
// keyed by 128-bit hash of (source + macros + flags + literal params) + #include hashes.
// ---------------------------------------------------------------------------
struct D3DXMacro {
    const char* Name;
    const char* Definition;
};

struct ID3DXBufferVtbl {
    HRESULT (__stdcall* QueryInterface)(void*, const void*, void**);
    ULONG   (__stdcall* AddRef)(void*);
    ULONG   (__stdcall* Release)(void*);
    void*   (__stdcall* GetBufferPointer)(void*);
    DWORD   (__stdcall* GetBufferSize)(void*);
};

struct ID3DXBufferMin {
    ID3DXBufferVtbl* lpVtbl;
};

struct ID3DXIncludeVtbl {
    HRESULT (__stdcall* Open)(void* self, int includeType, const char* pFileName,
                              const void* pParentData, const void** ppData, UINT* pBytes);
    HRESULT (__stdcall* Close)(void* self, const void* pData);
};

struct ID3DXIncludeMin {
    ID3DXIncludeVtbl* lpVtbl;
};

using FnD3DXCreateEffect = HRESULT(__stdcall*)(
    void* pDevice, const void* pSrcData, UINT SrcDataLen,
    const D3DXMacro* pDefines, void* pInclude, DWORD Flags,
    void* pPool, void** ppEffect, void** ppCompilationErrors);

using FnD3DXCreateEffectCompiler = HRESULT(__stdcall*)(
    const void* pSrcData, UINT SrcDataLen,
    const D3DXMacro* pDefines, void* pInclude, DWORD Flags,
    void** ppEffectCompiler, void** ppParseErrors);

using FnD3DXCreateBuffer = HRESULT(__stdcall*)(DWORD NumBytes, void** ppBuffer);

using FnCompGetParamByName = const char*(__stdcall*)(void* self, const char* hParent, const char* pName);
using FnCompSetInt = HRESULT(__stdcall*)(void* self, const char* hParam, int n);
using FnCompSetLiteral = HRESULT(__stdcall*)(void* self, const char* hParam, BOOL literal);
using FnCompCompileEffect = HRESULT(__stdcall*)(void* self, DWORD Flags, void** ppEffect, void** ppErrorMsgs);
using FnIUnknownRelease = ULONG(__stdcall*)(void* self);

FnD3DXCreateEffect g_origD3DXCreateEffect = nullptr;
FnD3DXCreateEffectCompiler g_origD3DXCreateEffectCompiler = nullptr;
FnD3DXCreateBuffer g_fnD3DXCreateBuffer = nullptr;

std::atomic<uint32_t> g_l10DiceHits{0};
std::atomic<uint32_t> g_l10DiceMisses{0};
std::atomic<uint32_t> g_l10MgrHits{0};
std::atomic<uint32_t> g_l10MgrMisses{0};
std::atomic<uint32_t> g_l10Fallbacks{0};
std::atomic<int64_t>  g_l10HitTicks{0};
std::atomic<int64_t>  g_l10MissTicks{0};

void hashDefines(StreamHash128& sh, const D3DXMacro* pDefines) {
    if (!pDefines) {
        sh.updateU32(0u);
        return;
    }
    uint32_t n = 0;
    while (n < 256u && isReadable(&pDefines[n], sizeof(D3DXMacro)) && pDefines[n].Name != nullptr) {
        sh.updateStr(pDefines[n].Name);
        sh.updateStr(pDefines[n].Definition);
        ++n;
    }
    sh.updateU32(n);
}

// Tracking ID3DXInclude proxy for Site 10B (captures every #include opened on miss)
struct TrackingInclude {
    ID3DXIncludeVtbl* lpVtbl;
    ID3DXIncludeMin* inner;
    std::vector<IncludeDep>* deps;

    PR_HOOK_ALIGN static HRESULT __stdcall vOpen(void* self, int includeType, const char* pFileName,
                                   const void* pParentData, const void** ppData, UINT* pBytes) {
        auto* t = static_cast<TrackingInclude*>(self);
        if (!t || !t->inner || !t->inner->lpVtbl || !t->inner->lpVtbl->Open) return E_FAIL;
        HRESULT hr = t->inner->lpVtbl->Open(t->inner, includeType, pFileName, pParentData, ppData, pBytes);
        if (SUCCEEDED(hr) && pFileName && ppData && *ppData && pBytes && *pBytes > 0) {
            uint64_t h = fnv1a64(*ppData, *pBytes);
            const std::string_view nameView(pFileName);
            if (t->deps) {
                bool found = false;
                for (const auto& d : *t->deps) {
                    if (d.includeType == includeType && d.name == nameView) {
                        found = true;
                        break;
                    }
                }
                if (!found && t->deps->size() < 64u) {
                    t->deps->push_back(IncludeDep{includeType, std::string(nameView), h});
                }
            }
            fxCacheSetSessionIncHash(includeType, nameView, true, h);
        }
        return hr;
    }

    PR_HOOK_ALIGN static HRESULT __stdcall vClose(void* self, const void* pData) {
        auto* t = static_cast<TrackingInclude*>(self);
        if (!t || !t->inner || !t->inner->lpVtbl || !t->inner->lpVtbl->Close) return E_FAIL;
        return t->inner->lpVtbl->Close(t->inner, pData);
    }
};

ID3DXIncludeVtbl g_trackingIncludeVtbl = {
    &TrackingInclude::vOpen,
    &TrackingInclude::vClose,
};

bool verifyIncludeDeps(void* pInclude, const std::vector<IncludeDep>& deps) {
    if (deps.empty()) return true;
    auto* inc = reinterpret_cast<ID3DXIncludeMin*>(pInclude);
    if (!inc || !inc->lpVtbl || !inc->lpVtbl->Open || !inc->lpVtbl->Close) return false;

    for (const auto& dep : deps) {
        bool knownOk = false;
        uint64_t knownHash = 0;

        const bool known = fxCacheGetSessionIncHash(dep.includeType, dep.name, knownOk, knownHash);

        if (!known) {
            const void* data = nullptr;
            UINT bytes = 0;
            HRESULT hr = inc->lpVtbl->Open(inc, dep.includeType, dep.name.c_str(), nullptr, &data, &bytes);
            if (SUCCEEDED(hr) && data && bytes > 0) {
                knownOk = true;
                knownHash = fnv1a64(data, bytes);
                inc->lpVtbl->Close(inc, data);
            } else {
                knownOk = false;
                knownHash = 0;
            }
            fxCacheSetSessionIncHash(dep.includeType, dep.name, knownOk, knownHash);
        }

        if (!knownOk || knownHash != dep.contentHash) return false;
    }
    return true;
}

// Site 10A: Deferred ID3DXEffectCompiler shim for DiceEffect::compile (RendDX9+0x01B2A1).
// Defers real D3DXCreateEffectCompiler until CompileEffect(), checking binary FX cache first!
struct RecordedParam {
    std::string name;
    bool hasLiteral = false;
    BOOL literalVal = FALSE;
    bool hasInt = false;
    int intVal = 0;
};

struct DeferredEffectCompilerShim {
    void** lpVtbl;
    std::atomic<LONG> refCount;
    std::vector<uint8_t> srcData;
    std::vector<std::pair<std::string, std::string>> defines;
    void* pInclude;
    DWORD createFlags;
    std::vector<RecordedParam> params;

    PR_HOOK_ALIGN static HRESULT __stdcall vStubNotImpl(void*) { return E_NOTIMPL; }

    PR_HOOK_ALIGN static HRESULT __stdcall vQueryInterface(void* self, const void*, void** ppv) {
        if (!ppv) return E_POINTER;
        *ppv = self;
        vAddRef(self);
        return S_OK;
    }

    PR_HOOK_ALIGN static ULONG __stdcall vAddRef(void* self) {
        auto* s = static_cast<DeferredEffectCompilerShim*>(self);
        return static_cast<ULONG>(s->refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    PR_HOOK_ALIGN static ULONG __stdcall vRelease(void* self) {
        auto* s = static_cast<DeferredEffectCompilerShim*>(self);
        LONG r = s->refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r <= 0) {
            delete s;
            return 0;
        }
        return static_cast<ULONG>(r);
    }

    // Slot 9 (+0x24): GetParameterByName(D3DXHANDLE hParameter, LPCSTR pName)
    PR_HOOK_ALIGN static const char* __stdcall vGetParameterByName(void* self, const char* /*hParent*/, const char* pName) {
        auto* s = static_cast<DeferredEffectCompilerShim*>(self);
        if (!pName) return nullptr;
        for (size_t i = 0; i < s->params.size(); ++i) {
            if (s->params[i].name == pName) {
                return reinterpret_cast<const char*>(static_cast<uintptr_t>(i + 1u));
            }
        }
        s->params.push_back(RecordedParam{std::string(pName), false, FALSE, false, 0});
        return reinterpret_cast<const char*>(static_cast<uintptr_t>(s->params.size()));
    }

    // Slot 26 (+0x68): SetInt(D3DXHANDLE hParameter, INT n)
    PR_HOOK_ALIGN static HRESULT __stdcall vSetInt(void* self, const char* hParam, int n) {
        auto* s = static_cast<DeferredEffectCompilerShim*>(self);
        uintptr_t idx = reinterpret_cast<uintptr_t>(hParam);
        if (idx == 0 || idx > s->params.size()) return S_OK;
        s->params[idx - 1u].hasInt = true;
        s->params[idx - 1u].intVal = n;
        return S_OK;
    }

    // Slot 57 (+0xE4): SetLiteral(D3DXHANDLE hParameter, BOOL Literal)
    PR_HOOK_ALIGN static HRESULT __stdcall vSetLiteral(void* self, const char* hParam, BOOL literal) {
        auto* s = static_cast<DeferredEffectCompilerShim*>(self);
        uintptr_t idx = reinterpret_cast<uintptr_t>(hParam);
        if (idx == 0 || idx > s->params.size()) return S_OK;
        s->params[idx - 1u].hasLiteral = true;
        s->params[idx - 1u].literalVal = literal;
        return S_OK;
    }

    // Slot 59 (+0xEC): CompileEffect(DWORD Flags, LPD3DXBUFFER* ppEffect, LPD3DXBUFFER* ppErrorMsgs)
    PR_HOOK_ALIGN static HRESULT __stdcall vCompileEffect(void* self, DWORD compileFlags, void** ppEffect, void** ppErrorMsgs) {
        auto* s = static_cast<DeferredEffectCompilerShim*>(self);
        if (ppEffect) *ppEffect = nullptr;
        if (ppErrorMsgs) *ppErrorMsgs = nullptr;

        const int64_t t0 = qpcNow();
        StreamHash128 sh;
        sh.updateU32(0x44494345u); // 'DICE'
        sh.updateU32(static_cast<uint32_t>(s->srcData.size()));
        if (!s->srcData.empty()) sh.update(s->srcData.data(), s->srcData.size());
        sh.updateU32(static_cast<uint32_t>(s->defines.size()));
        for (const auto& def : s->defines) {
            sh.updateStr(def.first.c_str());
            sh.updateStr(def.second.c_str());
        }
        sh.updateU32(s->createFlags);
        sh.updateU32(compileFlags);
        sh.updateU32(static_cast<uint32_t>(s->params.size()));
        for (const auto& p : s->params) {
            sh.updateStr(p.name.c_str());
            sh.updateU32(p.hasLiteral ? 1u : 0u);
            sh.updateU32(static_cast<uint32_t>(p.literalVal));
            sh.updateU32(p.hasInt ? 1u : 0u);
            sh.updateU32(static_cast<uint32_t>(p.intVal));
        }
        Hash128 key = sh.finish();

        // Check binary FX cache first (shared_ptr keeps immutable entry alive if overwritten)
        std::shared_ptr<const FxCacheEntry> cachedEntry = fxCacheLookup(key);

        bool staleHit = false;
        if (cachedEntry) {
            if (verifyIncludeDeps(s->pInclude, cachedEntry->deps)) {
                if (g_fnD3DXCreateBuffer && ppEffect) {
                    void* bufObj = nullptr;
                    if (SUCCEEDED(g_fnD3DXCreateBuffer(static_cast<DWORD>(cachedEntry->blob.size()), &bufObj)) && bufObj) {
                        auto* b = reinterpret_cast<ID3DXBufferMin*>(bufObj);
                        void* ptr = b->lpVtbl->GetBufferPointer(b);
                        if (ptr) {
                            std::memcpy(ptr, cachedEntry->blob.data(), cachedEntry->blob.size());
                            *ppEffect = bufObj;
                            g_l10DiceHits.fetch_add(1, std::memory_order_relaxed);
                            g_l10HitTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
                            return S_OK;
                        }
                        b->lpVtbl->Release(b);
                    }
                }
            } else {
                staleHit = true;
            }
        }

        // Cache miss: compile via real D3DXCreateEffectCompiler with TrackingInclude
        std::vector<D3DXMacro> macros;
        const D3DXMacro* macroPtr = nullptr;
        if (!s->defines.empty()) {
            macros.reserve(s->defines.size() + 1);
            for (const auto& d : s->defines) {
                macros.push_back(D3DXMacro{d.first.c_str(), d.second.c_str()});
            }
            macros.push_back(D3DXMacro{nullptr, nullptr});
            macroPtr = macros.data();
        }

        std::vector<IncludeDep> deps;
        TrackingInclude tracker{&g_trackingIncludeVtbl, reinterpret_cast<ID3DXIncludeMin*>(s->pInclude), &deps};
        void* includeArg = s->pInclude ? static_cast<void*>(&tracker) : nullptr;
        void* realComp = nullptr;
        HRESULT hr = g_origD3DXCreateEffectCompiler(
            s->srcData.data(), static_cast<UINT>(s->srcData.size()),
            macroPtr, includeArg, s->createFlags, &realComp, ppErrorMsgs);
        if (FAILED(hr) || !realComp) {
            g_l10Fallbacks.fetch_add(1, std::memory_order_relaxed);
            return hr;
        }

        void** compVt = *reinterpret_cast<void***>(realComp);
        auto fnGetParam = reinterpret_cast<FnCompGetParamByName>(compVt[0x24 / 4]);
        auto fnSetInt = reinterpret_cast<FnCompSetInt>(compVt[0x68 / 4]);
        auto fnSetLit = reinterpret_cast<FnCompSetLiteral>(compVt[0xE4 / 4]);
        auto fnCompile = reinterpret_cast<FnCompCompileEffect>(compVt[0xEC / 4]);
        auto fnRelease = reinterpret_cast<FnIUnknownRelease>(compVt[0x08 / 4]);

        for (const auto& p : s->params) {
            const char* h = fnGetParam(realComp, nullptr, p.name.c_str());
            if (p.hasLiteral) fnSetLit(realComp, h, p.literalVal);
            if (p.hasInt) fnSetInt(realComp, h, p.intVal);
        }

        hr = fnCompile(realComp, compileFlags, ppEffect, ppErrorMsgs);
        fnRelease(realComp);

        if (SUCCEEDED(hr) && ppEffect && *ppEffect) {
            auto* b = reinterpret_cast<ID3DXBufferMin*>(*ppEffect);
            void* ptr = b->lpVtbl->GetBufferPointer(b);
            DWORD sz = b->lpVtbl->GetBufferSize(b);
            if (ptr && sz >= 8u && sz <= 16u * 1024u * 1024u) {
                fxCacheStore(key, std::move(deps), ptr, sz, staleHit);
            }
        }
        g_l10DiceMisses.fetch_add(1, std::memory_order_relaxed);
        g_l10MissTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
        return hr;
    }

    static void* sVtable[64];
    static INIT_ONCE sVtableOnce;

    PR_HOOK_ALIGN static BOOL CALLBACK initVtableOnce(PINIT_ONCE, PVOID, PVOID*) {
        for (int i = 0; i < 64; ++i) {
            sVtable[i] = reinterpret_cast<void*>(&vStubNotImpl);
        }
        sVtable[0x00 / 4] = reinterpret_cast<void*>(&vQueryInterface);
        sVtable[0x04 / 4] = reinterpret_cast<void*>(&vAddRef);
        sVtable[0x08 / 4] = reinterpret_cast<void*>(&vRelease);
        sVtable[0x24 / 4] = reinterpret_cast<void*>(&vGetParameterByName);
        sVtable[0x68 / 4] = reinterpret_cast<void*>(&vSetInt);
        sVtable[0xE4 / 4] = reinterpret_cast<void*>(&vSetLiteral);
        sVtable[0xEC / 4] = reinterpret_cast<void*>(&vCompileEffect);
        return TRUE;
    }

    static void** getVtable() {
        InitOnceExecuteOnce(&sVtableOnce, &initVtableOnce, nullptr, nullptr);
        return sVtable;
    }
};

void* DeferredEffectCompilerShim::sVtable[64] = {};
INIT_ONCE DeferredEffectCompilerShim::sVtableOnce = INIT_ONCE_STATIC_INIT;

PR_HOOK_ALIGN HRESULT __stdcall hookDiceCreateEffectCompiler(
    const void* pSrcData, UINT SrcDataLen,
    const D3DXMacro* pDefines, void* pInclude, DWORD Flags,
    void** ppEffectCompiler, void** ppParseErrors) {
    if (!pSrcData || SrcDataLen == 0 || !ppEffectCompiler || !g_fnD3DXCreateBuffer) {
        return g_origD3DXCreateEffectCompiler(
            pSrcData, SrcDataLen, pDefines, pInclude, Flags, ppEffectCompiler, ppParseErrors);
    }
    if (ppParseErrors) *ppParseErrors = nullptr;
    auto* shim = new DeferredEffectCompilerShim();
    shim->lpVtbl = DeferredEffectCompilerShim::getVtable();
    shim->refCount.store(1, std::memory_order_relaxed);
    shim->srcData.assign(static_cast<const uint8_t*>(pSrcData),
                         static_cast<const uint8_t*>(pSrcData) + SrcDataLen);
    if (pDefines) {
        for (uint32_t i = 0; i < 256u && isReadable(&pDefines[i], sizeof(D3DXMacro)) && pDefines[i].Name; ++i) {
            shim->defines.emplace_back(
                std::string(pDefines[i].Name),
                pDefines[i].Definition ? std::string(pDefines[i].Definition) : std::string());
        }
    }
    shim->pInclude = pInclude;
    shim->createFlags = Flags;
    *ppEffectCompiler = shim;
    return S_OK;
}

LoadOptLogFn g_l10LogFn = nullptr;
std::atomic<uint32_t> g_l10DiagLogs{0};

// Site 10B: Cached ShaderManager::loadEffectFromFile -> D3DXCreateEffect (RendDX9+0x01E459).
PR_HOOK_ALIGN HRESULT __stdcall hookShaderMgrCreateEffect(
    void* pDevice, const void* pSrcData, UINT SrcDataLen,
    const D3DXMacro* pDefines, void* pInclude, DWORD Flags,
    void* pPool, void** ppEffect, void** ppCompilationErrors) {
    if (!pDevice || !pSrcData || SrcDataLen == 0 || !ppEffect) {
        return g_origD3DXCreateEffect(
            pDevice, pSrcData, SrcDataLen, pDefines, pInclude, Flags, pPool, ppEffect, ppCompilationErrors);
    }

    // Already a binary FX blob? (D3DX9 binary effect magic starts with 0xFEFF0901)
    if (SrcDataLen >= 4) {
        uint32_t sig = 0;
        std::memcpy(&sig, pSrcData, 4);
        if (sig == 0xFEFF0901u) {
            return g_origD3DXCreateEffect(
                pDevice, pSrcData, SrcDataLen, pDefines, pInclude, Flags, pPool, ppEffect, ppCompilationErrors);
        }
    }

    const int64_t t0 = qpcNow();
    StreamHash128 sh;
    sh.updateU32(0x534D4752u); // 'SMGR'
    sh.updateU32(SrcDataLen);
    sh.update(pSrcData, SrcDataLen);
    hashDefines(sh, pDefines);
    sh.updateU32(Flags);
    Hash128 key = sh.finish();

    // shared_ptr keeps immutable entry alive across concurrent stale overwrites
    std::shared_ptr<const FxCacheEntry> cachedEntry = fxCacheLookup(key);

    bool staleHit = false;
    if (cachedEntry) {
        if (verifyIncludeDeps(pInclude, cachedEntry->deps)) {
            HRESULT hr = g_origD3DXCreateEffect(
                pDevice, cachedEntry->blob.data(), static_cast<UINT>(cachedEntry->blob.size()),
                nullptr, nullptr, Flags, pPool, ppEffect, ppCompilationErrors);
            if (SUCCEEDED(hr) && *ppEffect) {
                g_l10MgrHits.fetch_add(1, std::memory_order_relaxed);
                g_l10HitTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
                return hr;
            }
            staleHit = true;
        } else {
            staleHit = true;
        }
    }

    // Cache miss: compile via D3DXCreateEffectCompiler + TrackingInclude so we get the binary blob
    if (g_origD3DXCreateEffectCompiler) {
        std::vector<IncludeDep> deps;
        TrackingInclude tracker{&g_trackingIncludeVtbl, reinterpret_cast<ID3DXIncludeMin*>(pInclude), &deps};
        void* includeArg = pInclude ? static_cast<void*>(&tracker) : nullptr;
        void* compiler = nullptr;
        void* compErr = nullptr;
        HRESULT hrC = g_origD3DXCreateEffectCompiler(
            pSrcData, SrcDataLen, pDefines, includeArg, Flags, &compiler, &compErr);
        if (FAILED(hrC) && g_l10LogFn && g_l10DiagLogs.fetch_add(1) < 5) {
            const char* em = (compErr && reinterpret_cast<ID3DXBufferMin*>(compErr)->lpVtbl->GetBufferPointer(compErr))
                ? static_cast<const char*>(reinterpret_cast<ID3DXBufferMin*>(compErr)->lpVtbl->GetBufferPointer(compErr))
                : "";
            g_l10LogFn("L10b diag: CreateEffectCompiler failed hr=0x%08X flags=0x%08X len=%u inc=%p err=%.120s",
                       static_cast<unsigned>(hrC), static_cast<unsigned>(Flags),
                       static_cast<unsigned>(SrcDataLen), pInclude, em);
        }
        if (compErr) {
            reinterpret_cast<ID3DXBufferMin*>(compErr)->lpVtbl->Release(compErr);
            compErr = nullptr;
        }
        if (SUCCEEDED(hrC) && compiler) {
            void** compVt = *reinterpret_cast<void***>(compiler);
            auto fnCompile = reinterpret_cast<FnCompCompileEffect>(compVt[0xEC / 4]);
            auto fnRelease = reinterpret_cast<FnIUnknownRelease>(compVt[0x08 / 4]);
            void* compiledBuf = nullptr;
            // Strip D3DXFX_NOT_CLONEABLE (0x800) and D3DXFX_LARGEADDRESSAWARE (0x20000)
            // which D3DXCreateEffect accepts but ID3DXEffectCompiler::CompileEffect rejects (X3116).
            const DWORD compileFlags = Flags & ~0x00020800u;
            HRESULT hrB = fnCompile(compiler, compileFlags, &compiledBuf, &compErr);
            if (FAILED(hrB) && g_l10LogFn && g_l10DiagLogs.fetch_add(1) < 5) {
                const char* em = (compErr && reinterpret_cast<ID3DXBufferMin*>(compErr)->lpVtbl->GetBufferPointer(compErr))
                    ? static_cast<const char*>(reinterpret_cast<ID3DXBufferMin*>(compErr)->lpVtbl->GetBufferPointer(compErr))
                    : "";
                g_l10LogFn("L10b diag: CompileEffect failed hr=0x%08X flags=0x%08X err=%.120s",
                           static_cast<unsigned>(hrB), static_cast<unsigned>(Flags), em);
            }
            fnRelease(compiler);
            if (compErr) {
                reinterpret_cast<ID3DXBufferMin*>(compErr)->lpVtbl->Release(compErr);
                compErr = nullptr;
            }
            if (SUCCEEDED(hrB) && compiledBuf) {
                auto* b = reinterpret_cast<ID3DXBufferMin*>(compiledBuf);
                void* ptr = b->lpVtbl->GetBufferPointer(b);
                DWORD sz = b->lpVtbl->GetBufferSize(b);
                if (ptr && sz >= 8u && sz <= 16u * 1024u * 1024u) {
                    HRESULT hrE = g_origD3DXCreateEffect(
                        pDevice, ptr, sz, nullptr, nullptr, Flags, pPool, ppEffect, ppCompilationErrors);
                    if (FAILED(hrE) && g_l10LogFn && g_l10DiagLogs.fetch_add(1) < 5) {
                        g_l10LogFn("L10b diag: CreateEffect(blob) failed hr=0x%08X sz=%u flags=0x%08X",
                                   static_cast<unsigned>(hrE), static_cast<unsigned>(sz), static_cast<unsigned>(Flags));
                    }
                    if (SUCCEEDED(hrE) && *ppEffect) {
                        fxCacheStore(key, std::move(deps), ptr, sz, staleHit);
                        b->lpVtbl->Release(b);
                        g_l10MgrMisses.fetch_add(1, std::memory_order_relaxed);
                        g_l10MissTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
                        return hrE;
                    }
                }
                b->lpVtbl->Release(b);
            }
        }
    }

    // Fallback to unmodified D3DXCreateEffect
    g_l10Fallbacks.fetch_add(1, std::memory_order_relaxed);
    HRESULT hr = g_origD3DXCreateEffect(
        pDevice, pSrcData, SrcDataLen, pDefines, pInclude, Flags, pPool, ppEffect, ppCompilationErrors);
    g_l10MissTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
    return hr;
}

bool installShaderFxCache(uintptr_t rendBase, const char* fallbackDir, LoadOptLogFn logFn) {
    g_l10LogFn = logFn;
    fxCacheInit(fallbackDir, logFn);

    g_fnD3DXCreateBuffer = reinterpret_cast<FnD3DXCreateBuffer>(
        rendBase + proffsets::renddx9::kThunk_D3DXCreateBuffer);
    g_origD3DXCreateEffectCompiler = reinterpret_cast<FnD3DXCreateEffectCompiler>(
        rendBase + proffsets::renddx9::kThunk_D3DXCreateEffectCompiler);
    g_origD3DXCreateEffect = reinterpret_cast<FnD3DXCreateEffect>(
        rendBase + proffsets::renddx9::kThunk_D3DXCreateEffect);

    // Site 10A: DiceEffect::compile -> D3DXCreateEffectCompiler
    uint8_t* site10a = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kCallSite_DiceEffect_CreateComp);
    const uintptr_t exp10a = rendBase + proffsets::renddx9::kThunk_D3DXCreateEffectCompiler;
    void* orig10a = nullptr;
    if (patchRel32Call(site10a, exp10a, reinterpret_cast<const void*>(&hookDiceCreateEffectCompiler),
                       &orig10a, logFn, "L10a dice_fx_cache")) {
        g_origD3DXCreateEffectCompiler = reinterpret_cast<FnD3DXCreateEffectCompiler>(orig10a);
        g_l10aApplied = true;
    }

    // Site 10B: ShaderManager::loadEffectFromFile -> D3DXCreateEffect
    uint8_t* site10b = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kCallSite_ShaderMgr_CreateEffect);
    const uintptr_t exp10b = rendBase + proffsets::renddx9::kThunk_D3DXCreateEffect;
    void* orig10b = nullptr;
    if (patchRel32Call(site10b, exp10b, reinterpret_cast<const void*>(&hookShaderMgrCreateEffect),
                       &orig10b, logFn, "L10b shadermgr_fx_cache")) {
        g_origD3DXCreateEffect = reinterpret_cast<FnD3DXCreateEffect>(orig10b);
        g_l10bApplied = true;
    }

    if (logFn) {
        logFn("L10 shader_fx_cache installed: dice=%d shadermgr=%d d3dx_ts=0x%08X path=%s",
              g_l10aApplied ? 1 : 0, g_l10bApplied ? 1 : 0,
              static_cast<unsigned>(fxCacheGetD3dxTimestamp()), fxCacheGetPath());
    }
    return g_l10aApplied || g_l10bApplied;
}

// ---------------------------------------------------------------------------
// L11: Fast Swiff/UI texture load (RendDX9+0x1BA720).
// Replaces non-Ex D3DXCreateTextureFromFileInMemory (which runs x87 RGBA32F
// D3DX_FILTER_TRIANGLE | D3DX_FILTER_DITHER + 11 CPU mip levels on 2D UI images)
// with D3DXCreateTextureFromFileInMemoryEx using MipLevels=1 (or D3DX_FROM_FILE
// for DDS with pre-baked mips) and D3DX_FILTER_LINEAR / D3DX_FILTER_NONE.
// ---------------------------------------------------------------------------
struct D3DXImageInfo {
    UINT Width;
    UINT Height;
    UINT Depth;
    UINT MipLevels;
    UINT Format;
    UINT ResourceType;
    UINT ImageFileFormat; // D3DXIFF_DDS == 4
};

using FnD3DXCreateTexFromMem = HRESULT(__stdcall*)(
    void* pDevice, const void* pSrcData, UINT SrcDataSize, void** ppTexture);

using FnD3DXCreateTexFromMemEx = HRESULT(__stdcall*)(
    void* pDevice, const void* pSrcData, UINT SrcDataSize,
    UINT Width, UINT Height, UINT MipLevels, DWORD Usage,
    UINT Format, UINT Pool, DWORD Filter, DWORD MipFilter,
    DWORD ColorKey, D3DXImageInfo* pSrcInfo, void* pPalette, void** ppTexture);

FnD3DXCreateTexFromMem g_origSwiffCreateTexFromMem = nullptr;
FnD3DXCreateTexFromMemEx g_fnCreateTexFromMemEx = nullptr;

std::atomic<uint32_t> g_l11FastCalls{0};
std::atomic<uint32_t> g_l11Fallbacks{0};
std::atomic<int64_t>  g_l11Ticks{0};

PR_HOOK_ALIGN HRESULT __stdcall hookSwiffCreateTexFromMem(
    void* pDevice, const void* pSrcData, UINT SrcDataSize, void** ppTexture) {
    const int64_t t0 = qpcNow();
    if (g_fnCreateTexFromMemEx && pDevice && pSrcData && SrcDataSize > 0 && ppTexture) {
        // Verified d3dx9.h constants:
        constexpr UINT kD3DXDefault        = 0xFFFFFFFFu; // (UINT)-1
        constexpr UINT kD3DXDefaultNonPow2 = 0xFFFFFFFEu; // (UINT)-2
        constexpr UINT kD3DXFromFile       = 0xFFFFFFFDu; // (UINT)-3
        constexpr DWORD kFilterNone   = 1u;
        constexpr DWORD kFilterLinear = 3u;
        constexpr UINT kPoolManaged   = 1u;
        constexpr uint32_t kDdsdMipMapCount = 0x20000u;

        // Direct DDS header inspection (522/523 flashmenu/*.png are actually DDS).
        UINT mips = 1u;
        const auto* src = static_cast<const uint8_t*>(pSrcData);
        if (SrcDataSize >= 128u && std::memcmp(src, "DDS ", 4) == 0) {
            uint32_t dwSize = 0u;
            uint32_t dwFlags = 0u;
            uint32_t dwMipMapCount = 0u;
            std::memcpy(&dwSize, src + 4, 4);
            std::memcpy(&dwFlags, src + 8, 4);
            std::memcpy(&dwMipMapCount, src + 28, 4);
            if (dwSize == 124u && (dwFlags & kDdsdMipMapCount) != 0u && dwMipMapCount > 1u) {
                mips = kD3DXFromFile;
            }
        }

        // Fast path: preserve non-pow2 dimensions & native format (avoids DXT5->RGBA32F->pow2->DXT5).
        HRESULT hr = g_fnCreateTexFromMemEx(
            pDevice, pSrcData, SrcDataSize,
            kD3DXDefaultNonPow2, kD3DXDefaultNonPow2, mips,
            0u, 0u /* D3DFMT_UNKNOWN */, kPoolManaged,
            kFilterNone, kFilterNone,
            0u, nullptr, nullptr, ppTexture);
        if (SUCCEEDED(hr) && *ppTexture) {
            g_l11FastCalls.fetch_add(1, std::memory_order_relaxed);
            g_l11Ticks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
            return hr;
        }

        // Fallback to pow2 dimensions + linear filter if device rejects non-pow2 textures.
        hr = g_fnCreateTexFromMemEx(
            pDevice, pSrcData, SrcDataSize,
            kD3DXDefault, kD3DXDefault, mips,
            0u, 0u /* D3DFMT_UNKNOWN */, kPoolManaged,
            kFilterLinear, kFilterNone,
            0u, nullptr, nullptr, ppTexture);
        if (SUCCEEDED(hr) && *ppTexture) {
            g_l11FastCalls.fetch_add(1, std::memory_order_relaxed);
            g_l11Ticks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
            return hr;
        }
    }

    g_l11Fallbacks.fetch_add(1, std::memory_order_relaxed);
    HRESULT hr = g_origSwiffCreateTexFromMem(pDevice, pSrcData, SrcDataSize, ppTexture);
    g_l11Ticks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
    return hr;
}

bool installFastUiTexLoad(uintptr_t rendBase, LoadOptLogFn logFn) {
    HMODULE d3dxMod = GetModuleHandleA("d3dx9_43.dll");
    if (!d3dxMod) {
        if (logFn) logFn("L11 fast_ui_tex_load: d3dx9_43.dll not loaded");
        return false;
    }
    g_fnCreateTexFromMemEx = reinterpret_cast<FnD3DXCreateTexFromMemEx>(
        reinterpret_cast<void*>(GetProcAddress(d3dxMod, "D3DXCreateTextureFromFileInMemoryEx")));
    if (!g_fnCreateTexFromMemEx) {
        if (logFn) logFn("L11 fast_ui_tex_load: D3DXCreateTextureFromFileInMemoryEx export missing");
        return false;
    }

    uint8_t* site = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kCallSite_Swiff_CreateTexFromMem);
    const uintptr_t expected = rendBase + proffsets::renddx9::kThunk_D3DXCreateTexFromMem;
    void* orig = nullptr;
    if (!patchRel32Call(site, expected, reinterpret_cast<const void*>(&hookSwiffCreateTexFromMem),
                        &orig, logFn, "L11 fast_ui_tex_load")) {
        return false;
    }
    g_origSwiffCreateTexFromMem = reinterpret_cast<FnD3DXCreateTexFromMem>(orig);
    g_l11Applied = true;
    if (logFn) logFn("L11 fast_ui_tex_load installed at %p", site);
    return true;
}

} // namespace

void installLoadOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg,
                         const char* cacheFallbackDir, LoadOptLogFn logFn) {
    g_exeBase = reinterpret_cast<uintptr_t>(exeMod);
    uintptr_t rendBase = reinterpret_cast<uintptr_t>(rendMod);

    if (cfg.optFastGameSpy && g_exeBase) {
        installFastGameSpyCheck(g_exeBase, logFn);
    }
    if (rendBase) {
        if (cfg.optSkipFirstShaderReload) {
            applySkipFirstShaderReload(rendBase, logFn);
        }
        if (cfg.optSingleReadCfx) {
            installSingleReadCfx(rendBase, logFn);
        }
        if (cfg.optDeferredShaders) {
            applyDeferredShaders(rendBase, logFn);
        }
        if (cfg.optFastCpuProbe) {
            applyFastCpuProbe(rendBase, logFn);
        }
        if (cfg.optShaderFxCache) {
            installShaderFxCache(rendBase, cacheFallbackDir, logFn);
        }
        if (cfg.optFastUiTexLoad) {
            installFastUiTexLoad(rendBase, logFn);
        }
    }
}

void resetLoadOptSessionCaches() {
    fxCacheResetSession();
}

void flushLoadOptCaches() {
    if (!g_l10aApplied && !g_l10bApplied) return;
    fxCacheFlush();
}

void logLoadOptStats(LoadOptLogFn logFn) {
    flushLoadOptCaches();
    if (!logFn) return;
    const int64_t freq = qpcFreq();
    const double toMs = freq > 0 ? (1000.0 / static_cast<double>(freq)) : 0.0;
    if (g_gsiPatched) {
        logFn("L1 fast_gamespy_check stats: bypassed_calls=%u",
              static_cast<unsigned>(g_gsiFastCalls.load(std::memory_order_relaxed)));
    }
    if (g_l2bApplied) {
        logFn("L2b single_read_cfx stats: cfx_double_read_skips=%u fx_reads=%u",
              static_cast<unsigned>(g_cfxDoubleReadSkips.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_fxRealReads.load(std::memory_order_relaxed)));
    }
    if (g_l10aApplied || g_l10bApplied) {
        size_t totalEntries = 0;
        size_t totalBytes = 0;
        uint32_t loadedEntries = 0;
        fxCacheGetStats(totalEntries, totalBytes, loadedEntries);
        logFn("L10 shader_fx_cache stats: loaded=%u entries=%u (%.1fKB) dice(hit=%u miss=%u) mgr(hit=%u miss=%u) fb=%u hitMs=%.1f missMs=%.1f",
              static_cast<unsigned>(loadedEntries),
              static_cast<unsigned>(totalEntries),
              static_cast<double>(totalBytes) / 1024.0,
              static_cast<unsigned>(g_l10DiceHits.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_l10DiceMisses.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_l10MgrHits.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_l10MgrMisses.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_l10Fallbacks.load(std::memory_order_relaxed)),
              static_cast<double>(g_l10HitTicks.load(std::memory_order_relaxed)) * toMs,
              static_cast<double>(g_l10MissTicks.load(std::memory_order_relaxed)) * toMs);
    }
    if (g_l11Applied) {
        logFn("L11 fast_ui_tex_load stats: fast=%u fb=%u totalMs=%.1f",
              static_cast<unsigned>(g_l11FastCalls.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_l11Fallbacks.load(std::memory_order_relaxed)),
              static_cast<double>(g_l11Ticks.load(std::memory_order_relaxed)) * toMs);
    }
}

} // namespace propti
