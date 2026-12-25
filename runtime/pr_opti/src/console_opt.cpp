#include "console_opt.h"

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "tex_prefetch_opt.h"
#include "timing.h"

namespace propti {

namespace {

using FnExecLine = void(__thiscall*)(
    void* self, const VC71String* cmd, VC71String* out,
    bool outputToConsole, bool outputError, bool addToHistory,
    bool suppressEcho, bool fullAccess);

using FnHandleCmd = int(__thiscall*)(void* self, const VC71String* line, VC71String* out, int access);
using FnPushLevel = bool(__thiscall*)(void* self);
using FnPopLevel = bool(__thiscall*)(void* self);
using FnEvalCond = bool(__thiscall*)(
    void* self, const VC71String* a0, const VC71String* a1, const VC71String* a2,
    bool* outResult, VC71String* outErr);
using FnGetVar = bool(__thiscall*)(void* self, const VC71String* name, VC71String* outVal);
using FnEchoLine = void(__thiscall*)(void* self, const VC71String* msg);
using FnGetConsoleObj = void*(__thiscall*)(void* mgr, const VC71String* objName, const VC71String* methodName);
using FnStrCtor = void(__thiscall*)(VC71String* s);
using FnStrDtor = void(__thiscall*)(VC71String* s);
using FnStrAssignCStr = VC71String*(__thiscall*)(VC71String* s, const char* cstr);
using FnStrAppendStr = VC71String*(__thiscall*)(VC71String* s, const VC71String* other);

using FnCoGetInt = int(__thiscall*)(void* co);
using FnCoGetBool = bool(__thiscall*)(void* co);
using FnCoExecute = VC71String*(__thiscall*)(void* co, VC71String* retBuf, VC71String* args, int argCount);
using FnCmdHook = bool(__fastcall*)(const char* line, size_t len);

struct ScratchFrame {
    bool inited = false;
    VC71String args[13];
    VC71String singleLine;
    VC71String resStr;
    VC71String varName;
};

constexpr int kMaxRecDepth = 16;
ScratchFrame g_frames[kMaxRecDepth];
int g_recDepth = 0;

struct RecDepthGuard {
    int& depth;
    int idx;
    explicit RecDepthGuard(int& d) : depth(d), idx(d++) {}
    ~RecDepthGuard() { --depth; }
    RecDepthGuard(const RecDepthGuard&) = delete;
    RecDepthGuard& operator=(const RecDepthGuard&) = delete;
};

uintptr_t g_exeBase = 0;
FnExecLine g_origExecLine = nullptr;
FnHandleCmd g_fnHandleCmd = nullptr;
FnPushLevel g_fnPushLevel = nullptr;
FnPopLevel g_fnPopLevel = nullptr;
FnEvalCond g_fnEvalCond = nullptr;
FnGetVar g_fnGetVar = nullptr;
FnGetConsoleObj g_fnGetConsoleObj = nullptr;
FnStrCtor g_fnStrCtor = nullptr;
FnStrDtor g_fnStrDtor = nullptr;
FnStrAssignCStr g_fnStrAssignCStr = nullptr;
FnStrAppendStr g_fnStrAppendStr = nullptr;

// Multi-entry O(1) mirror of ConsoleObjects+0x0C (std::multimap<VC71String, ConsoleObject*, _stricmp>).
// Key is lowercased (objectName + methodName) with NO dot, matching retail ConsoleObjects.
struct CoKeyBucket {
    std::string lowerKey;
    std::vector<void*> objs;
};

bool g_installed = false;
bool g_logEnabled = false;
void* g_indexedMgr = nullptr;
void* g_indexedMapHead = nullptr;
uint32_t g_indexedMapSize = 0xFFFFFFFFu;
uint32_t g_indexRebuilds = 0;
std::unordered_map<uint64_t, std::vector<CoKeyBucket>> g_coIndex;

inline unsigned char toLowerAscii(char c) {
    unsigned char u = static_cast<unsigned char>(c);
    return (u >= 'A' && u <= 'Z') ? static_cast<unsigned char>(u - 'A' + 'a') : u;
}

inline uint64_t hashLower(const char* p, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; ++i) {
        h ^= toLowerAscii(p[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

inline uint64_t hashLowerConcat(const char* a, size_t na, const char* b, size_t nb) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < na; ++i) {
        h ^= toLowerAscii(a[i]);
        h *= 1099511628211ULL;
    }
    for (size_t i = 0; i < nb; ++i) {
        h ^= toLowerAscii(b[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

inline bool ieqConcat(const char* a, size_t na, const char* b, size_t nb, const std::string& lowerStr) {
    if (na + nb != lowerStr.size()) return false;
    for (size_t i = 0; i < na; ++i) {
        if (static_cast<char>(toLowerAscii(a[i])) != lowerStr[i]) return false;
    }
    for (size_t i = 0; i < nb; ++i) {
        if (static_cast<char>(toLowerAscii(b[i])) != lowerStr[na + i]) return false;
    }
    return true;
}

inline bool ieqLit(const char* p, size_t n, const char* lit, size_t litLen) {
    if (n != litLen) return false;
    for (size_t i = 0; i < n; ++i) {
        if (static_cast<char>(toLowerAscii(p[i])) != lit[i]) return false;
    }
    return true;
}

std::atomic<uint64_t> g_fastBlankRem{0};
std::atomic<uint64_t> g_fastCtrl{0};
std::atomic<uint64_t> g_fastUnknownCo{0};
std::atomic<uint64_t> g_fastExec{0};
std::atomic<uint64_t> g_cacheHits{0};
std::atomic<uint64_t> g_cacheMisses{0};
std::atomic<uint64_t> g_fallbacks{0};
std::atomic<uint64_t> g_fbDirectCmd{0};
std::atomic<uint64_t> g_fbFlag{0};
std::atomic<uint64_t> g_fbComp{0};
std::atomic<uint64_t> g_fbHook{0};
std::atomic<uint64_t> g_fbLevel{0};
std::atomic<uint64_t> g_fbLvlNull{0};
std::atomic<uint64_t> g_fbLvlWhile{0};
std::atomic<uint64_t> g_fbLvlIf{0};
std::atomic<uint64_t> g_fbNoDot{0};
std::atomic<uint64_t> g_fbNoDotIf{0};
std::atomic<uint64_t> g_fbNoDotRun{0};
std::atomic<uint64_t> g_fbNoDotVar{0};
std::atomic<uint64_t> g_fbVar{0};
std::atomic<uint64_t> g_fbCo{0};
std::atomic<uint64_t> g_fbOther{0};
std::atomic<int64_t> g_fastTicks{0};
std::atomic<int64_t> g_fbTicks{0};

void ensureFrameInit(ScratchFrame& f) {
    if (f.inited) return;
    for (int i = 0; i < 13; ++i) g_fnStrCtor(&f.args[i]);
    g_fnStrCtor(&f.singleLine);
    g_fnStrCtor(&f.resStr);
    g_fnStrCtor(&f.varName);
    f.inited = true;
}

inline void assignVc71(VC71String& dst, const char* data, size_t len) {
    if (len < 16u && dst.capacity < 16u) {
        if (len > 0) std::memcpy(dst.bx.buf, data, len);
        dst.bx.buf[len] = '\0';
        dst.size = static_cast<uint32_t>(len);
        return;
    }
    if (len < 1024u) {
        char tmp[1024];
        if (len > 0) std::memcpy(tmp, data, len);
        tmp[len] = '\0';
        g_fnStrAssignCStr(&dst, tmp);
    } else {
        std::string tmp(data, len);
        g_fnStrAssignCStr(&dst, tmp.c_str());
    }
}

inline void clearVc71(VC71String& dst) {
    if (dst.capacity < 16u) {
        dst.bx.buf[0] = '\0';
        dst.size = 0;
    } else if (dst.bx.ptr) {
        const_cast<char*>(dst.bx.ptr)[0] = '\0';
        dst.size = 0;
    }
}

inline bool isSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

inline bool ieqRem(const char* p, size_t len) {
    if (len < 3) return false;
    if ((p[0] | 0x20) != 'r' || (p[1] | 0x20) != 'e' || (p[2] | 0x20) != 'm') return false;
    return len == 3 || isSpace(p[3]);
}

// Rebuild flat O(1) multi-entry hash index from ConsoleObjects+0x0C RB-tree whenever size changes.
bool ensureConsoleObjIndex() {
    auto** mgrPtr = reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_ConsoleObjects);
    if (!mgrPtr || !*mgrPtr) return false;
    void* mgr = *mgrPtr;
    auto* mb = reinterpret_cast<uint8_t*>(mgr);
    void* head = *reinterpret_cast<void**>(mb + proffsets::exe::kConsoleObjects_MapHeadOff);
    uint32_t mapSize = *reinterpret_cast<uint32_t*>(mb + proffsets::exe::kConsoleObjects_MapSizeOff);
    if (mgr == g_indexedMgr && head == g_indexedMapHead && mapSize == g_indexedMapSize) {
        return true;
    }
    if (!head || mapSize > 200000u) return false;

    g_coIndex.clear();
    if (mapSize > 0) {
        g_coIndex.reserve(static_cast<size_t>(mapSize) * 2u);
    }

    // In-order iterative traversal of VC7.1 RB-tree:
    // node+0x00=_Left, +0x04=_Parent, +0x08=_Right, +0x0C=VC71String key, +0x28=ConsoleObject*, +0x2D=_Isnil
    std::vector<uint8_t*> stack;
    stack.reserve(64);
    auto* cur = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(head) + 0x04);
    uint32_t visited = 0;
    const uint32_t maxNodes = mapSize + 16u;

    while ((cur && cur[0x2D] == 0) || !stack.empty()) {
        while (cur && cur[0x2D] == 0) {
            if (++visited > maxNodes) {
                g_coIndex.clear();
                g_indexedMapSize = 0xFFFFFFFFu;
                return false;
            }
            stack.push_back(cur);
            cur = *reinterpret_cast<uint8_t**>(cur + 0x00);
        }
        cur = stack.back();
        stack.pop_back();

        const auto* keyStr = reinterpret_cast<const VC71String*>(cur + 0x0C);
        void* co = *reinterpret_cast<void**>(cur + 0x28);
        if (co && keyStr->size > 0 && keyStr->size < 512u) {
            const char* ks = keyStr->c_str();
            if (ks) {
                std::string lowerKey(keyStr->size, '\0');
                for (size_t i = 0; i < keyStr->size; ++i) {
                    lowerKey[i] = static_cast<char>(toLowerAscii(ks[i]));
                }
                uint64_t h = hashLower(lowerKey.data(), lowerKey.size());
                auto& bucketVec = g_coIndex[h];
                CoKeyBucket* target = nullptr;
                for (auto& b : bucketVec) {
                    if (b.lowerKey == lowerKey) {
                        target = &b;
                        break;
                    }
                }
                if (!target) {
                    bucketVec.push_back(CoKeyBucket{std::move(lowerKey), {}});
                    target = &bucketVec.back();
                }
                target->objs.push_back(co);
            }
        }

        cur = *reinterpret_cast<uint8_t**>(cur + 0x08);
    }

    g_indexedMgr = mgr;
    g_indexedMapHead = head;
    g_indexedMapSize = mapSize;
    ++g_indexRebuilds;
    return true;
}

void* findActiveInIndex(const char* obj, size_t objLen, const char* meth, size_t methLen) {
    uint64_t h = hashLowerConcat(obj, objLen, meth, methLen);
    auto it = g_coIndex.find(h);
    if (it == g_coIndex.end()) return nullptr;
    for (const auto& b : it->second) {
        if (!ieqConcat(obj, objLen, meth, methLen, b.lowerKey)) continue;
        for (void* co : b.objs) {
            void** coVt = *reinterpret_cast<void***>(co);
            auto fnIsActive = reinterpret_cast<FnCoGetBool>(coVt[0x2C / 4]);
            if (fnIsActive(co)) return co;
        }
        return nullptr;
    }
    return nullptr;
}

// Exact mirror of retail ConsoleObjects::getConsoleObject (PRBF2.exe 0x4C3D60).
void* lookupConsoleObjFast(const char* obj, size_t objLen, const char* meth, size_t methLen) {
    void* co = findActiveInIndex(obj, objLen, meth, methLen);
    if (co) return co;

    if (methLen > 3) {
        if (ieqLit(meth, 3, "get", 3)) {
            co = findActiveInIndex(obj, objLen, meth + 3, methLen - 3);
            if (co) {
                void** coVt = *reinterpret_cast<void***>(co);
                auto fnGetType = reinterpret_cast<FnCoGetInt>(coVt[0x10 / 4]);
                int t = fnGetType(co);
                if (t == 1 || t == 3) return co;
            }
        }
        if (ieqLit(meth, 3, "set", 3)) {
            co = findActiveInIndex(obj, objLen, meth + 3, methLen - 3);
            if (co) {
                void** coVt = *reinterpret_cast<void***>(co);
                auto fnGetType = reinterpret_cast<FnCoGetInt>(coVt[0x10 / 4]);
                int t = fnGetType(co);
                if (t == 1 || t == 2) return co;
            }
        }
    }
    return nullptr;
}

// Count simple whitespace-separated args after first token (returns -1 if quotes/special syntax).
int countSimpleArgs(const char* line, size_t len, size_t startPos) {
    size_t i = startPos;
    int count = 0;
    while (i < len) {
        while (i < len && isSpace(line[i])) ++i;
        if (i >= len) break;
        if (line[i] == '"') {
            ++i;
            while (i < len && line[i] != '"') {
                if (line[i] == '\\') return -1;
                ++i;
            }
            if (i >= len) return -1;
            ++i;
        } else {
            while (i < len && !isSpace(line[i])) ++i;
        }
        ++count;
    }
    return count;
}

// Evaluate `if` or `elseIf` condition args (1..3 tokens) via OldConsole::evalCondition (0x69CB00).
// Resolves v_* via OldConsole::getVar (0x69D440); falls back on c_* or complex escapes/errors.
bool tryEvalCondTokens(void* self, const char* line, size_t len, size_t startPos,
                       ScratchFrame& frame, bool& outCond) {
    if (!g_fnEvalCond || !g_fnGetVar) return false;
    struct Span { const char* p; size_t n; bool quoted; };
    Span spans[3];
    int argc = 0;
    size_t i = startPos;
    while (i < len) {
        while (i < len && isSpace(line[i])) ++i;
        if (i >= len) break;
        if (argc >= 3) return false;
        if (line[i] == '"') {
            ++i;
            const char* st = line + i;
            while (i < len && line[i] != '"') {
                if (line[i] == '\\') return false;
                ++i;
            }
            if (i >= len) return false;
            spans[argc++] = Span{st, static_cast<size_t>((line + i) - st), true};
            ++i;
        } else {
            const char* st = line + i;
            while (i < len && !isSpace(line[i])) {
                if (line[i] == '"') return false;
                ++i;
            }
            spans[argc++] = Span{st, static_cast<size_t>((line + i) - st), false};
        }
    }
    if (argc < 1 || argc > 3) return false;

    for (int a = 0; a < argc; ++a) {
        const auto& sp = spans[a];
        if (!sp.quoted && sp.n >= 2 && sp.p[1] == '_') {
            char c0 = static_cast<char>(toLowerAscii(sp.p[0]));
            if (c0 == 'c') return false; // let handleCommand resolve c_* constants
            if (c0 == 'v') {
                assignVc71(frame.varName, sp.p, sp.n);
                clearVc71(frame.args[a]);
                if (!g_fnGetVar(self, &frame.varName, &frame.args[a])) {
                    return false; // unknown var -> let handleCommand handle error
                }
                continue;
            }
        }
        assignVc71(frame.args[a], sp.p, sp.n);
    }
    for (int a = argc; a < 3; ++a) {
        clearVc71(frame.args[a]);
    }
    clearVc71(frame.resStr);
    bool condVal = false;
    if (!g_fnEvalCond(self, &frame.args[0], &frame.args[1], &frame.args[2], &condVal, &frame.resStr)) {
        return false;
    }
    outCond = condVal;
    return true;
}

// Try to execute a single trimmed line via the zero-alloc fast path (level is normal).
// Returns true if handled completely; false means caller must fall back to handleCommand/executeLine.
bool tryFastDispatchLine(
    void* self, const char* line, size_t len,
    VC71String* out, bool outputError, bool fullAccess, ScratchFrame& frame) {
    if (len == 0 || len >= 1020) return false;

    auto* selfBytes = reinterpret_cast<uint8_t*>(self);
    auto* lvl = reinterpret_cast<uint8_t*>(*reinterpret_cast<void**>(selfBytes + proffsets::exe::kOldConsole_CurLevelOff));
    const int32_t levelDepth = *reinterpret_cast<int32_t*>(selfBytes + proffsets::exe::kOldConsole_LevelDepthOff);

    // Parse first token
    size_t i = 0;
    while (i < len && !isSpace(line[i])) ++i;
    size_t tokLen = i;

    const char* dot = static_cast<const char*>(std::memchr(line, '.', tokLen));
    if (!dot || dot == line || dot == line + tokLen - 1) {
        // Fast-path common dot-less control-flow keywords (exact match to PRBF2.exe 0x69EE85..0x69F8E5)
        if (ieqLit(line, tokLen, "beginrem", 8)) {
            if (levelDepth > 0) {
                auto* remDepth = reinterpret_cast<int32_t*>(lvl + proffsets::exe::kConsoleLevel_RemDepthOff);
                if (*remDepth < 10) {
                    ++(*remDepth);
                    if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                    g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                    return true;
                }
            }
        } else if (ieqLit(line, tokLen, "beginnoexecution", 16)) {
            if (levelDepth > 0) {
                auto* noExec = reinterpret_cast<int32_t*>(lvl + proffsets::exe::kConsoleLevel_NoExecOff);
                if (*noExec < 10) {
                    ++(*noExec);
                    if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                    g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                    return true;
                }
            }
        } else if (ieqLit(line, tokLen, "return", 6)) {
            if (levelDepth > 0) {
                lvl[proffsets::exe::kConsoleLevel_ReturningOff] = 1;
                if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        } else if (ieqLit(line, tokLen, "endif", 5)) {
            if (lvl[proffsets::exe::kConsoleLevel_IfOpenOff] != 0 && countSimpleArgs(line, len, i) == 0) {
                g_fnPopLevel(self);
                if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        } else if (ieqLit(line, tokLen, "else", 4)) {
            if (lvl[proffsets::exe::kConsoleLevel_IfOpenOff] != 0 &&
                lvl[proffsets::exe::kConsoleLevel_HadElseOff] == 0 &&
                countSimpleArgs(line, len, i) == 0) {
                lvl[proffsets::exe::kConsoleLevel_ExecutingOff] = (lvl[proffsets::exe::kConsoleLevel_HadTrueOff] == 0) ? 1 : 0;
                lvl[proffsets::exe::kConsoleLevel_HadElseOff] = 1;
                if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        } else if (ieqLit(line, tokLen, "if", 2)) {
            if (g_fnPushLevel) {
                bool condVal = false;
                if (tryEvalCondTokens(self, line, len, i, frame, condVal)) {
                    if (g_fnPushLevel(self)) {
                        auto* newLvl = reinterpret_cast<uint8_t*>(
                            *reinterpret_cast<void**>(selfBytes + proffsets::exe::kOldConsole_CurLevelOff));
                        newLvl[proffsets::exe::kConsoleLevel_ExecutingOff] = condVal ? 1 : 0;
                        newLvl[proffsets::exe::kConsoleLevel_IfOpenOff] = 1;
                        newLvl[proffsets::exe::kConsoleLevel_HadTrueOff] = condVal ? 1 : 0;
                        if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                        g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                        return true;
                    }
                }
            }
        } else if (ieqLit(line, tokLen, "elseif", 6)) {
            if (lvl[proffsets::exe::kConsoleLevel_IfOpenOff] != 0 &&
                lvl[proffsets::exe::kConsoleLevel_HadElseOff] == 0) {
                if (lvl[proffsets::exe::kConsoleLevel_HadTrueOff] != 0) {
                    int argc = countSimpleArgs(line, len, i);
                    if (argc >= 1 && argc <= 3) {
                        lvl[proffsets::exe::kConsoleLevel_ExecutingOff] = 0;
                        if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                        g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                        return true;
                    }
                } else {
                    bool condVal = false;
                    if (tryEvalCondTokens(self, line, len, i, frame, condVal)) {
                        lvl[proffsets::exe::kConsoleLevel_ExecutingOff] = condVal ? 1 : 0;
                        lvl[proffsets::exe::kConsoleLevel_HadTrueOff] = condVal ? 1 : 0;
                        if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                        g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                        return true;
                    }
                }
            }
        }

        // Categorize remaining dot-less fallbacks for profiling visibility
        if (ieqLit(line, tokLen, "if", 2) || ieqLit(line, tokLen, "elseif", 6)) {
            g_fbNoDotIf.fetch_add(1, std::memory_order_relaxed);
        } else if (ieqLit(line, tokLen, "run", 3) || ieqLit(line, tokLen, "include", 7)) {
            g_fbNoDotRun.fetch_add(1, std::memory_order_relaxed);
        } else if (ieqLit(line, tokLen, "var", 3) || ieqLit(line, tokLen, "const", 5) ||
                   (tokLen >= 2 && line[1] == '_' && ((line[0] | 0x20) == 'v' || (line[0] | 0x20) == 'c'))) {
            g_fbNoDotVar.fetch_add(1, std::memory_order_relaxed);
        }
        g_fbNoDot.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    size_t objLen = static_cast<size_t>(dot - line);
    size_t methLen = tokLen - objLen - 1;
    if (std::memchr(line, '>', len) != nullptr) {
        g_fbOther.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // Tokenize remaining arguments (up to 13), rejecting v_/c_ variables & complex escapes
    struct Span { const char* p; size_t n; };
    Span argSpans[13];
    int argCount = 0;

    while (i < len) {
        while (i < len && isSpace(line[i])) ++i;
        if (i >= len) break;
        if (argCount >= 13) return false;

        if (line[i] == '"') {
            ++i;
            const char* start = line + i;
            while (i < len && line[i] != '"') {
                if (line[i] == '\\') return false;
                ++i;
            }
            if (i >= len) return false;
            size_t n = static_cast<size_t>((line + i) - start);
            ++i;
            argSpans[argCount++] = Span{start, n};
        } else {
            const char* start = line + i;
            while (i < len && !isSpace(line[i])) {
                if (line[i] == '"') return false;
                ++i;
            }
            size_t n = static_cast<size_t>((line + i) - start);
            if (n >= 2 && start[1] == '_' && ((start[0] | 0x20) == 'v' || (start[0] | 0x20) == 'c')) {
                g_fbVar.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            argSpans[argCount++] = Span{start, n};
        }
    }

    if (tokLen >= 256u) return false;

    // O(1) multi-entry ConsoleObjects hash index lookup (exact mirror of 0x4C3D60)
    if (!ensureConsoleObjIndex()) {
        g_cacheMisses.fetch_add(1, std::memory_order_relaxed);
        g_fbCo.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    void* co = lookupConsoleObjFast(line, objLen, dot + 1, methLen);
    g_cacheHits.fetch_add(1, std::memory_order_relaxed);

    if (!co) {
        // Retail handleCommand (0x69FCC5..0x69FD33) assigns "Unknown object or method!" and returns
        // rc=2 (error). In executeLine (0x6A1005..0x6A1025), rc=2 ONLY echoes when outputError!=0
        // (it does NOT check m_echo). OldConsole::run always passes outputError=false and discards `out`.
        if (!outputError) {
            if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
            g_fastUnknownCo.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        g_fbCo.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    void** coVt = *reinterpret_cast<void***>(co);

    // Access check (matches PRBF2.exe 0x69FCE5..0x69FD18)
    int callerAccess = (fullAccess || (selfBytes[proffsets::exe::kOldConsole_AccessOff] & 2)) ? 7 : 1;
    auto fnGetAccess = reinterpret_cast<FnCoGetInt>(coVt[0x14 / 4]);
    int objAccess = fnGetAccess(co);
    if (objAccess & 4) {
        if (selfBytes[proffsets::exe::kOldConsole_FromArchiveOff] == 0) { g_fbOther.fetch_add(1, std::memory_order_relaxed); return false; }
        if ((callerAccess & 2) == 0) { g_fbOther.fetch_add(1, std::memory_order_relaxed); return false; }
    } else if ((callerAccess & objAccess) == 0) {
        g_fbOther.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // Type & arg-count validation
    auto fnGetType = reinterpret_cast<FnCoGetInt>(coVt[0x10 / 4]);
    if (fnGetType(co) == 2 && argCount > 0) { g_fbOther.fetch_add(1, std::memory_order_relaxed); return false; }
    auto fnMinArgs = reinterpret_cast<FnCoGetInt>(coVt[0x24 / 4]);
    auto fnMaxArgs = reinterpret_cast<FnCoGetInt>(coVt[0x28 / 4]);
    if (argCount < fnMinArgs(co) || argCount > fnMaxArgs(co)) { g_fbOther.fetch_add(1, std::memory_order_relaxed); return false; }

    // Populate reusable VC7.1 argument strings & capture .wav/.ogg hints for L7v2 sound prefetch
    for (int a = 0; a < argCount; ++a) {
        const size_t an = argSpans[a].n;
        const char* ap = argSpans[a].p;
        if (an >= 5u && ap[an - 4] == '.') {
            unsigned char c1 = toLowerAscii(ap[an - 3]);
            unsigned char c2 = toLowerAscii(ap[an - 2]);
            unsigned char c3 = toLowerAscii(ap[an - 1]);
            if ((c1 == 'w' && c2 == 'a' && c3 == 'v') || (c1 == 'o' && c2 == 'g' && c3 == 'g')) {
                recordSoundPrefetchHint(ap, an);
                const auto* curDir = reinterpret_cast<const VC71String*>(
                    selfBytes + proffsets::exe::kOldConsole_CurDirOff);
                if (curDir->size > 0 && curDir->size < 256u) {
                    const char* cd = curDir->c_str();
                    if (cd && curDir->size + an + 2u < 512u) {
                        char joined[512];
                        std::memcpy(joined, cd, curDir->size);
                        size_t pos = curDir->size;
                        if (joined[pos - 1] != '/' && joined[pos - 1] != '\\') joined[pos++] = '/';
                        std::memcpy(joined + pos, ap, an);
                        recordSoundPrefetchHint(joined, pos + an);
                    }
                }
            }
        }
        assignVc71(frame.args[a], ap, an);
    }

    // Set active console global (matches PRBF2.exe 0x69FF98) and invoke ConsoleObject::execute
    *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_ActiveConsole) = self;
    VC71String retBuf{};
    auto fnExec = reinterpret_cast<FnCoExecute>(coVt[0x54 / 4]);
    fnExec(co, &retBuf, frame.args, argCount);

    if (fullAccess) {
        ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
    }
    if (retBuf.size > 0 && out) {
        g_fnStrAppendStr(out, &retBuf);
    }
    if (retBuf.capacity >= 16u) {
        g_fnStrDtor(&retBuf);
    }

    g_fastExec.fetch_add(1, std::memory_order_relaxed);
    return true;
}

inline bool startsWithRcon(const char* p, size_t len) {
    return len >= 5 &&
           toLowerAscii(p[0]) == 'r' && toLowerAscii(p[1]) == 'c' &&
           toLowerAscii(p[2]) == 'o' && toLowerAscii(p[3]) == 'n' && p[4] == ' ';
}

void __fastcall hookExecuteLine(
    void* self, void* /*edx*/, const VC71String* cmd, VC71String* out,
    bool outputToConsole, bool outputError, bool addToHistory,
    bool suppressEcho, bool fullAccess) {
    if (!cmd || outputToConsole || addToHistory || g_recDepth >= kMaxRecDepth) {
        g_fbFlag.fetch_add(1, std::memory_order_relaxed);
        g_fallbacks.fetch_add(1, std::memory_order_relaxed);
        const int64_t t0 = g_logEnabled ? qpcNow() : 0;
        g_origExecLine(self, cmd, out, outputToConsole, outputError, addToHistory, suppressEcho, fullAccess);
        if (g_logEnabled) g_fbTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
        return;
    }

    auto* selfBytes = reinterpret_cast<uint8_t*>(self);
    if (*reinterpret_cast<void**>(selfBytes + proffsets::exe::kOldConsole_CompilerOff) != nullptr) {
        g_fbComp.fetch_add(1, std::memory_order_relaxed);
        g_fallbacks.fetch_add(1, std::memory_order_relaxed);
        const int64_t t0 = g_logEnabled ? qpcNow() : 0;
        g_origExecLine(self, cmd, out, outputToConsole, outputError, addToHistory, suppressEcho, fullAccess);
        if (g_logEnabled) g_fbTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
        return;
    }
    auto cmdHook = reinterpret_cast<FnCmdHook>(
        *reinterpret_cast<void**>(selfBytes + proffsets::exe::kOldConsole_CmdHookOff));

    const char* data = cmd->c_str();
    size_t totalLen = cmd->size;
    if (!data || totalLen == 0) return;

    RecDepthGuard depthGuard(g_recDepth);
    ScratchFrame& frame = g_frames[depthGuard.idx];
    ensureFrameInit(frame);

    const bool canDirectHandleCmd = !outputError;
    const int callerAccess =
        (fullAccess || (selfBytes[proffsets::exe::kOldConsole_AccessOff] & 2)) ? 7 : 1;

    size_t pos = 0;
    while (pos < totalLen) {
        size_t nl = pos;
        while (nl < totalLen && data[nl] != '\n') ++nl;
        size_t lineStart = pos;
        size_t lineEnd = nl;
        pos = (nl < totalLen) ? (nl + 1) : totalLen;

        // Trim leading/trailing whitespace & CR
        while (lineStart < lineEnd && (data[lineStart] == ' ' || data[lineStart] == '\t' || data[lineStart] == '\r')) {
            ++lineStart;
        }
        while (lineEnd > lineStart && (data[lineEnd - 1] == ' ' || data[lineEnd - 1] == '\t' || data[lineEnd - 1] == '\r')) {
            --lineEnd;
        }

        size_t len = lineEnd - lineStart;
        if (len == 0) {
            g_fastBlankRem.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        const char* lp = data + lineStart;

        // Retail handleCommand invokes m_handleCommandHook(rawLine, rawLen) first (e.g. rhooks.dll)
        if (cmdHook && len < 1020u) {
            char hookBuf[1024];
            std::memcpy(hookBuf, lp, len);
            hookBuf[len] = '\0';
            if (cmdHook(hookBuf, len)) {
                g_fbHook.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
        }

        // Retail handleCommand (0x69EE91) ALWAYS skips `rem ...` first, regardless of level state!
        if (ieqRem(lp, len)) {
            if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
            g_fastBlankRem.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        void* lvl = *reinterpret_cast<void**>(selfBytes + proffsets::exe::kOldConsole_CurLevelOff);
        if (lvl) {
            auto* lb = reinterpret_cast<uint8_t*>(lvl);
            if (lb[proffsets::exe::kConsoleLevel_ReturningOff] != 0) {
                if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                g_fastBlankRem.fetch_add(1, std::memory_order_relaxed);
                continue;
            }

            auto* remDepth = reinterpret_cast<int32_t*>(lb + proffsets::exe::kConsoleLevel_RemDepthOff);
            auto* noExec = reinterpret_cast<int32_t*>(lb + proffsets::exe::kConsoleLevel_NoExecOff);
            const bool whileRec = lb[proffsets::exe::kConsoleLevel_WhileRecOff] != 0;
            const bool ifSkipping = (lb[proffsets::exe::kConsoleLevel_IfOpenOff] != 0 &&
                                     lb[proffsets::exe::kConsoleLevel_ExecutingOff] == 0);

            if (*remDepth == 0 && *noExec == 0 && !whileRec && !ifSkipping) {
                const int64_t t0 = g_logEnabled ? qpcNow() : 0;
                if (tryFastDispatchLine(self, lp, len, out, outputError, fullAccess, frame)) {
                    if (g_logEnabled) g_fastTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
                    continue;
                }
            } else {
                // Non-normal level state: handle block boundaries directly in C++!
                size_t kwLen = 0;
                while (kwLen < len && !isSpace(lp[kwLen])) ++kwLen;
                const int32_t levelDepth = *reinterpret_cast<int32_t*>(selfBytes + proffsets::exe::kOldConsole_LevelDepthOff);

                if (*remDepth > 0) {
                    if (ieqLit(lp, kwLen, "endrem", 6)) {
                        --(*remDepth);
                        if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                        g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    if (ieqLit(lp, kwLen, "beginrem", 8)) {
                        if (levelDepth > 0 && *remDepth < 10) {
                            ++(*remDepth);
                            if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                            g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                    } else {
                        if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                        g_fastBlankRem.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                } else if (*noExec > 0) {
                    if (ieqLit(lp, kwLen, "endnoexecution", 14)) {
                        --(*noExec);
                        if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                        g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    if (ieqLit(lp, kwLen, "beginnoexecution", 16)) {
                        if (levelDepth > 0 && *noExec < 10) {
                            ++(*noExec);
                            if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                            g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                    } else if (ieqLit(lp, kwLen, "beginrem", 8)) {
                        if (levelDepth > 0 && *remDepth < 10) {
                            ++(*remDepth);
                            if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                            g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                    } else if (!ieqLit(lp, kwLen, "endrem", 6)) {
                        if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                        g_fastBlankRem.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                } else if (ifSkipping) {
                    // Exact match to PRBF2.exe 0x69EEBB..0x69F1DA
                    auto* nestedIf = reinterpret_cast<int32_t*>(lb + proffsets::exe::kConsoleLevel_NestedIfOff);
                    if (ieqLit(lp, kwLen, "beginrem", 8) && levelDepth > 0 && *remDepth < 10) {
                        ++(*remDepth);
                        if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                        g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    if (ieqLit(lp, kwLen, "beginnoexecution", 16) && levelDepth > 0 && *noExec < 10) {
                        ++(*noExec);
                        if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                        g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    if (ieqLit(lp, kwLen, "if", 2)) {
                        ++(*nestedIf);
                        if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                        g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    if (ieqLit(lp, kwLen, "endif", 5)) {
                        if (*nestedIf > 0) {
                            --(*nestedIf);
                            if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                            g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                        if (countSimpleArgs(lp, len, kwLen) == 0) {
                            g_fnPopLevel(self);
                            if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                            g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                    }
                    if (ieqLit(lp, kwLen, "else", 4)) {
                        if (*nestedIf == 0 && lb[proffsets::exe::kConsoleLevel_HadElseOff] == 0 &&
                            countSimpleArgs(lp, len, kwLen) == 0) {
                            lb[proffsets::exe::kConsoleLevel_ExecutingOff] =
                                (lb[proffsets::exe::kConsoleLevel_HadTrueOff] == 0) ? 1 : 0;
                            lb[proffsets::exe::kConsoleLevel_HadElseOff] = 1;
                            if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                            g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                            continue;
                        }
                    }
                    if (ieqLit(lp, kwLen, "elseif", 6)) {
                        if (*nestedIf == 0 && lb[proffsets::exe::kConsoleLevel_HadElseOff] == 0) {
                            if (lb[proffsets::exe::kConsoleLevel_HadTrueOff] != 0) {
                                int argc = countSimpleArgs(lp, len, kwLen);
                                if (argc >= 1 && argc <= 3) {
                                    lb[proffsets::exe::kConsoleLevel_ExecutingOff] = 0;
                                    if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                                    g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                                    continue;
                                }
                            } else {
                                bool condVal = false;
                                if (tryEvalCondTokens(self, lp, len, kwLen, frame, condVal)) {
                                    lb[proffsets::exe::kConsoleLevel_ExecutingOff] = condVal ? 1 : 0;
                                    lb[proffsets::exe::kConsoleLevel_HadTrueOff] = condVal ? 1 : 0;
                                    if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                                    g_fastCtrl.fetch_add(1, std::memory_order_relaxed);
                                    continue;
                                }
                            }
                        }
                    }
                    if (!ieqLit(lp, kwLen, "elseif", 6) && !ieqLit(lp, kwLen, "else", 4) &&
                        !ieqLit(lp, kwLen, "endif", 5) && !ieqLit(lp, kwLen, "endrem", 6) &&
                        !ieqLit(lp, kwLen, "endnoexecution", 14)) {
                        if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                        g_fastBlankRem.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    g_fbLvlIf.fetch_add(1, std::memory_order_relaxed);
                } else if (whileRec) {
                    g_fbLvlWhile.fetch_add(1, std::memory_order_relaxed);
                }
                g_fbLevel.fetch_add(1, std::memory_order_relaxed);
            }
        } else {
            g_fbLvlNull.fetch_add(1, std::memory_order_relaxed);
            g_fbLevel.fetch_add(1, std::memory_order_relaxed);
        }

        // Fall back to retail for this single line.
        // Fast fallback: invoke OldConsole::handleCommand directly (skips executeLine's 2 istringstreams!).
        g_fallbacks.fetch_add(1, std::memory_order_relaxed);
        const int64_t t0 = g_logEnabled ? qpcNow() : 0;
        if (canDirectHandleCmd && g_fnHandleCmd &&
            std::memchr(lp, '>', len) == nullptr && !startsWithRcon(lp, len)) {
            assignVc71(frame.singleLine, lp, len);
            clearVc71(frame.resStr);
            int rc = g_fnHandleCmd(self, &frame.singleLine, &frame.resStr, callerAccess);
            if (rc == 3 && !suppressEcho && selfBytes[proffsets::exe::kOldConsole_EchoOff] != 0 &&
                frame.resStr.size > 0) {
                void** selfVt = *reinterpret_cast<void***>(self);
                auto fnEcho = reinterpret_cast<FnEchoLine>(selfVt[0x10 / 4]);
                fnEcho(self, &frame.resStr);
            }
            if (fullAccess) {
                ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
            }
            if (frame.resStr.size > 0 && out) {
                g_fnStrAppendStr(out, &frame.resStr);
            }
            g_fbDirectCmd.fetch_add(1, std::memory_order_relaxed);
        } else {
            // Retail executeLine tests ios_base::eofbit after getline('\n'), so a trailing '\n' is mandatory!
            if (len + 1 < 1024u) {
                char lineBuf[1024];
                std::memcpy(lineBuf, lp, len);
                lineBuf[len] = '\n';
                lineBuf[len + 1] = '\0';
                assignVc71(frame.singleLine, lineBuf, len + 1);
            } else {
                std::string lineStr(lp, len);
                lineStr.push_back('\n');
                assignVc71(frame.singleLine, lineStr.c_str(), lineStr.size());
            }
            g_origExecLine(self, &frame.singleLine, out, outputToConsole, outputError, addToHistory, suppressEcho, fullAccess);
        }
        if (g_logEnabled) g_fbTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
    }
}

} // namespace

void invalidateConsoleCache() {
    g_coIndex.clear();
    g_indexedMgr = nullptr;
    g_indexedMapHead = nullptr;
    g_indexedMapSize = 0xFFFFFFFFu;
}

void installConsoleOptHooks(HMODULE exeMod, const Config& cfg, ConsoleOptLogFn logFn) {
    if (!cfg.optFastConsole || !exeMod || g_installed) return;

    g_logEnabled = cfg.logEnabled;
    g_exeBase = reinterpret_cast<uintptr_t>(exeMod);
    void** conGlobal = reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_OldConsole);
    if (!isReadable(conGlobal, sizeof(void*)) || !*conGlobal || !isReadable(*conGlobal, sizeof(void*))) {
        if (logFn) logFn("L6 fast_console: OldConsole singleton not ready");
        return;
    }

    auto readIat = [&](uintptr_t rva) -> void* {
        void** slot = reinterpret_cast<void**>(g_exeBase + rva);
        return isReadable(slot, sizeof(void*)) ? *slot : nullptr;
    };

    g_fnHandleCmd     = reinterpret_cast<FnHandleCmd>(g_exeBase + proffsets::exe::kFn_OldConsole_HandleCmd);
    g_fnPushLevel     = reinterpret_cast<FnPushLevel>(g_exeBase + proffsets::exe::kFn_OldConsole_PushLevel);
    g_fnPopLevel      = reinterpret_cast<FnPopLevel>(g_exeBase + proffsets::exe::kFn_OldConsole_PopLevel);
    g_fnEvalCond      = reinterpret_cast<FnEvalCond>(g_exeBase + proffsets::exe::kFn_OldConsole_EvalCond);
    g_fnGetVar        = reinterpret_cast<FnGetVar>(g_exeBase + proffsets::exe::kFn_OldConsole_GetVar);
    g_fnGetConsoleObj = reinterpret_cast<FnGetConsoleObj>(g_exeBase + proffsets::exe::kFn_ConsoleObj_Get);
    g_fnStrCtor       = reinterpret_cast<FnStrCtor>(readIat(proffsets::exe::kIat_Vc71Str_Ctor));
    g_fnStrDtor       = reinterpret_cast<FnStrDtor>(readIat(proffsets::exe::kIat_Vc71Str_Dtor));
    g_fnStrAssignCStr = reinterpret_cast<FnStrAssignCStr>(readIat(proffsets::exe::kIat_Vc71Str_AssignCStr));
    g_fnStrAppendStr  = reinterpret_cast<FnStrAppendStr>(readIat(proffsets::exe::kIat_Vc71Str_AppendStr));

    if (!g_fnStrCtor || !g_fnStrDtor || !g_fnStrAssignCStr || !g_fnStrAppendStr) {
        if (logFn) logFn("L6 fast_console: missing MSVCP71 IAT pointers");
        return;
    }

    void** vt = *reinterpret_cast<void***>(*conGlobal);
    void** expectedVt = reinterpret_cast<void**>(g_exeBase + proffsets::exe::kVtable_OldConsole);
    if (vt != expectedVt) {
        if (logFn) {
            logFn("L6 fast_console: OldConsole vtable mismatch (actual=%p expected=%p)",
                  vt, expectedVt);
        }
        return;
    }

    const int slot = proffsets::exe::kSlot_OldConsole_ExecLine;
    const uintptr_t expectedFn = g_exeBase + proffsets::exe::kFn_OldConsole_ExecuteLine;
    void* origExec = nullptr;
    if (!patchVtableSlot(vt, static_cast<size_t>(slot), expectedFn,
                         reinterpret_cast<const void*>(&hookExecuteLine),
                         &origExec, logFn, "OldConsole::executeLine")) {
        return;
    }
    g_origExecLine = reinterpret_cast<FnExecLine>(origExec);

    g_coIndex.reserve(4096);
    g_installed = true;
    if (logFn) {
        logFn("L6v2 fast_console installed on OldConsole::executeLine (orig=%p, handleCmd=%p)",
              reinterpret_cast<void*>(g_origExecLine), reinterpret_cast<void*>(g_fnHandleCmd));
    }
}

void logConsoleOptStats(ConsoleOptLogFn logFn) {
    if (!logFn || !g_installed) return;
    const int64_t freq = qpcFreq();
    const double toMs = freq > 0 ? (1000.0 / static_cast<double>(freq)) : 0.0;
    logFn("L6 fast_console stats: fastExec=%llu (%.1fms) ctrl=%llu unkCo=%llu blankRem=%llu fallbacks=%llu (direct=%llu, %.1fms) | idx(hits=%llu misses=%llu keys=%u reb=%u)",
          static_cast<unsigned long long>(g_fastExec.load(std::memory_order_relaxed)),
          static_cast<double>(g_fastTicks.load(std::memory_order_relaxed)) * toMs,
          static_cast<unsigned long long>(g_fastCtrl.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fastUnknownCo.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fastBlankRem.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fallbacks.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbDirectCmd.load(std::memory_order_relaxed)),
          static_cast<double>(g_fbTicks.load(std::memory_order_relaxed)) * toMs,
          static_cast<unsigned long long>(g_cacheHits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_cacheMisses.load(std::memory_order_relaxed)),
          static_cast<unsigned>(g_coIndex.size()),
          g_indexRebuilds);
    logFn("L6 fallback reasons: flag=%llu comp=%llu hook=%llu level=%llu(null=%llu,while=%llu,if=%llu) noDot=%llu(if=%llu,run=%llu,var=%llu) var=%llu co=%llu other=%llu",
          static_cast<unsigned long long>(g_fbFlag.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbComp.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbHook.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbLevel.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbLvlNull.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbLvlWhile.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbLvlIf.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbNoDot.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbNoDotIf.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbNoDotRun.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbNoDotVar.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbVar.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbCo.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbOther.load(std::memory_order_relaxed)));
}

} // namespace propti
