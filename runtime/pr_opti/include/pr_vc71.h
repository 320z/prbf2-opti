#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include "pr_patch.h"

namespace propti {

// Retail VC7.1 std::vector layout (x86-32: 16 bytes with allocator pad at +0x00)
template <typename T>
struct VC71Vector {
    void* allocator; // +0x00
    T* first;        // +0x04
    T* last;         // +0x08
    T* end;          // +0x0C

    uint32_t size() const noexcept {
        return (first && last >= first) ? static_cast<uint32_t>(last - first) : 0u;
    }
    bool empty() const noexcept {
        return !first || last <= first;
    }
};
static_assert(sizeof(VC71Vector<void*>) == 0x10, "VC7.1 std::vector must be 16 bytes on x86-32");

// Retail VC7.1 std::string layout (x86-32: 0x1C / 28 bytes)
struct VC71String {
    uint32_t allocPad; // +0x00
    union {
        char buf[16];
        const char* ptr;
    } bx;              // +0x04
    uint32_t size;     // +0x14
    uint32_t capacity; // +0x18

    const char* c_str() const noexcept {
        return (capacity >= 16u) ? bx.ptr : bx.buf;
    }
};
static_assert(sizeof(VC71String) == 0x1C, "VC7.1 std::string must be 28 bytes on x86-32");

struct Vc71TreeNode {
    Vc71TreeNode* left;   // +0x00
    Vc71TreeNode* parent; // +0x04
    Vc71TreeNode* right;  // +0x08
};

struct Vc71MapHead {
    uint32_t compPad;    // +0x00
    Vc71TreeNode* head;  // +0x04
    uint32_t size;       // +0x08
};

inline size_t nextPow2(size_t n, size_t minCap = 1u) noexcept {
    size_t p = minCap ? minCap : 1u;
    while (p < n) p <<= 1u;
    return p;
}

inline unsigned char toLowerAscii(unsigned char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32u) : c;
}

inline bool ieqLit(const char* p, size_t n, const char* lit, size_t litLen) noexcept {
    if (n != litLen) return false;
    for (size_t i = 0; i < n; ++i) {
        if (static_cast<char>(toLowerAscii(static_cast<unsigned char>(p[i]))) != lit[i]) return false;
    }
    return true;
}

constexpr uint64_t kFnv1a64Offset = 14695981039346656037ull;
constexpr uint64_t kFnv1a64Prime  = 1099511628211ull;

inline uint64_t fnv1a64(const void* data, size_t len) noexcept {
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t h = kFnv1a64Offset;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(bytes[i]);
        h *= kFnv1a64Prime;
    }
    return h;
}

inline uint64_t fnv1a64(const char* data, size_t len) noexcept {
    return fnv1a64(static_cast<const void*>(data), len);
}

inline bool readVc71StringView(const VC71String* s, const char*& outPtr, size_t& outLen) noexcept {
    outPtr = nullptr;
    outLen = 0u;
    if (!s || !isReadable(s, sizeof(VC71String))) return false;
    const uint32_t sz = s->size;
    const uint32_t cap = s->capacity;
    if (cap > 65536u || sz > cap) return false;
    if (sz == 0u) return true;
    const char* p = s->c_str();
    if (!p || !isReadable(p, sz)) return false;
    outPtr = p;
    outLen = sz;
    return true;
}

inline bool readVc71String(const VC71String* s, char* out, size_t outCap) noexcept {
    if (!out || outCap == 0u) return false;
    const char* p = nullptr;
    size_t sz = 0u;
    if (!readVc71StringView(s, p, sz) || sz >= outCap) return false;
    if (sz > 0u) {
        std::memcpy(out, p, sz);
    }
    out[sz] = '\0';
    return true;
}

// Normalizes a virtual path into dst: backslashes -> '/', ASCII lowercase,
// collapses duplicate '/', strips leading '/' and "./" prefixes. Always null-terminates on success.
inline bool normalizeSlashLower(const char* src, size_t len, char* dst, size_t dstCap, size_t& outLen) noexcept {
    outLen = 0u;
    if (!dst || dstCap == 0u) return false;
    if (!src || len == 0u) {
        dst[0] = '\0';
        return true;
    }
    size_t i = 0u;
    while (i < len) {
        const char c = src[i];
        if (c == '/' || c == '\\') {
            ++i;
            continue;
        }
        if (c == '.' && i + 1u < len && (src[i + 1u] == '/' || src[i + 1u] == '\\')) {
            i += 2u;
            continue;
        }
        break;
    }
    size_t w = 0u;
    for (; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(src[i]);
        if (c == '\\') c = '/';
        else c = toLowerAscii(c);
        if (c == '/' && w > 0u && dst[w - 1u] == '/') continue;
        if (w + 1u >= dstCap) return false;
        dst[w++] = static_cast<char>(c);
    }
    dst[w] = '\0';
    outLen = w;
    return true;
}

// Appends a normalized archive entry name (backslashes -> '/', ASCII lowercase, collapses duplicate '/')
// onto dst[0..ioLen). Ensures both rebuildIndexLocked and ZIP CD matching use identical keys.
inline bool appendNormalizedArchiveEntry(char* dst, size_t dstCap, size_t& ioLen,
                                         const char* src, size_t srcLen) noexcept {
    if (!dst || dstCap == 0u || ioLen >= dstCap) return false;
    for (size_t i = 0u; i < srcLen; ++i) {
        unsigned char c = static_cast<unsigned char>(src[i]);
        if (c == '\\') c = '/';
        else c = toLowerAscii(c);
        if (c == '/' && ioLen > 0u && dst[ioLen - 1u] == '/') continue;
        if (ioLen + 1u >= dstCap) return false;
        dst[ioLen++] = static_cast<char>(c);
    }
    dst[ioLen] = '\0';
    return true;
}

template <typename Fn>
inline void walkVc71Tree(const Vc71MapHead* mapHead, uint32_t maxNodes, Fn&& cb) {
    if (!mapHead || !isReadable(mapHead, sizeof(Vc71MapHead))) return;
    if (!mapHead->head || mapHead->size == 0u || mapHead->size > maxNodes) return;
    Vc71TreeNode* head = mapHead->head;

    uintptr_t validBase = 0u;
    uintptr_t validEnd = 0u;
    auto isNodeReadable = [&](const void* ptr) noexcept -> bool {
        const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
        if (p >= validBase && p < validEnd && (validEnd - p) >= sizeof(Vc71TreeNode)) {
            return true;
        }
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
        if (mbi.State != MEM_COMMIT) return false;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        if (p < base) return false;
        const uintptr_t offset = p - base;
        if (offset >= mbi.RegionSize || sizeof(Vc71TreeNode) > (mbi.RegionSize - offset)) {
            return false;
        }
        if (mbi.RegionSize <= UINTPTR_MAX - base) {
            validBase = base;
            validEnd = base + mbi.RegionSize;
        }
        return true;
    };

    if (!isNodeReadable(head)) return;
    Vc71TreeNode* root = head->parent;
    if (!root || root == head) return;

    constexpr size_t kInlineCap = 64u;
    Vc71TreeNode* inlineStack[kInlineCap];
    struct HeapStackGuard {
        Vc71TreeNode** ptr = nullptr;
        ~HeapStackGuard() {
            if (ptr) std::free(ptr);
        }
    } heapGuard;
    Vc71TreeNode** stack = inlineStack;
    size_t stackCap = kInlineCap;
    size_t stackTop = 0u;

    Vc71TreeNode* cur = root;
    uint32_t visited = 0u;

    while ((cur && cur != head) || stackTop > 0u) {
        while (cur && cur != head) {
            if (visited >= maxNodes || !isNodeReadable(cur)) return;
            ++visited;
            if (stackTop >= stackCap) {
                const size_t newCap = stackCap * 2u;
                Vc71TreeNode** next = static_cast<Vc71TreeNode**>(
                    std::malloc(newCap * sizeof(Vc71TreeNode*)));
                if (!next) return;
                std::memcpy(next, stack, stackTop * sizeof(Vc71TreeNode*));
                if (heapGuard.ptr) std::free(heapGuard.ptr);
                heapGuard.ptr = next;
                stack = next;
                stackCap = newCap;
            }
            stack[stackTop++] = cur;
            cur = cur->left;
        }
        if (stackTop == 0u) break;
        cur = stack[--stackTop];
        cb(cur);
        cur = cur->right;
    }
}

// Standard VC7.1 RB-tree in-order successor (works with const/non-const node types).
template <typename Node, uint8_t Node::* NilField>
inline Node* vc71NextNode(Node* cur) noexcept {
    if (cur->right && !(cur->right->*NilField)) {
        cur = cur->right;
        while (cur->left && !(cur->left->*NilField)) cur = cur->left;
        return cur;
    }
    Node* p = cur->parent;
    while (p && !(p->*NilField) && cur == p->right) {
        cur = p;
        p = p->parent;
    }
    return p;
}

template <typename Node, uint8_t Node::* NilField>
inline const Node* vc71NextNode(const Node* cur) noexcept {
    if (cur->right && !(cur->right->*NilField)) {
        cur = cur->right;
        while (cur->left && !(cur->left->*NilField)) cur = cur->left;
        return cur;
    }
    const Node* p = cur->parent;
    while (p && !(p->*NilField) && cur == p->right) {
        cur = p;
        p = p->parent;
    }
    return p;
}

struct Vec3 {
    float x, y, z;
};
static_assert(sizeof(Vec3) == 12, "Vec3 must be 12 bytes");

struct Mat4 {
    float m[16];
};
static_assert(sizeof(Mat4) == 64, "Mat4 must be 64 bytes");

struct Plane3 {
    float nx, ny, nz, d;
};
static_assert(sizeof(Plane3) == 16, "Plane3 must be 16 bytes");

inline void** vtblOf(void* obj) noexcept {
    return *reinterpret_cast<void***>(obj);
}

inline void* const* vtblOf(const void* obj) noexcept {
    return *reinterpret_cast<void* const* const*>(obj);
}

} // namespace propti
