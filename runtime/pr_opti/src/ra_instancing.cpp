#include "ra_instancing.h"

#include <algorithm>
#include <cstring>

namespace propti {

namespace {

constexpr DWORD kVs30Version = 0xFFFE0300u;

inline uint32_t decodeRegType(DWORD token) {
    return ((token & D3DSP_REGTYPE_MASK) >> D3DSP_REGTYPE_SHIFT) |
           ((token & D3DSP_REGTYPE_MASK2) >> D3DSP_REGTYPE_SHIFT2);
}

inline uint32_t decodeRegNum(DWORD token) {
    return token & D3DSP_REGNUM_MASK;
}

inline bool opcodeHasNoDst(uint32_t op) {
    switch (op) {
    case D3DSIO_NOP:
    case D3DSIO_CALL:
    case D3DSIO_CALLNZ:
    case D3DSIO_LOOP:
    case D3DSIO_RET:
    case D3DSIO_ENDLOOP:
    case D3DSIO_LABEL:
    case D3DSIO_REP:
    case D3DSIO_ENDREP:
    case D3DSIO_IF:
    case D3DSIO_IFC:
    case D3DSIO_ELSE:
    case D3DSIO_ENDIF:
    case D3DSIO_BREAK:
    case D3DSIO_BREAKC:
    case D3DSIO_BREAKP:
        return true;
    default:
        return false;
    }
}

inline uint32_t matrixOpRows(uint32_t op) {
    switch (op) {
    case D3DSIO_M4x4: return 4u;
    case D3DSIO_M4x3: return 3u;
    case D3DSIO_M3x4: return 4u;
    case D3DSIO_M3x3: return 3u;
    case D3DSIO_M3x2: return 2u;
    default:          return 1u;
    }
}

} // namespace

bool buildInstancedVs(IDirect3DDevice9* dev,
                      IDirect3DVertexShader9* origVs,
                      const uint16_t* candidateCRegs,
                      size_t candidateCount,
                      InstancedVsProgram& out) {
    out.release();
    out.origVs = origVs;
    out.attempted = true;
    if (!dev || !origVs || !candidateCRegs || candidateCount == 0 || candidateCount > 12) {
        return false;
    }

    UINT byteSz = 0;
    if (FAILED(origVs->GetFunction(nullptr, &byteSz)) || byteSz < 16 || byteSz > 256 * 1024 || (byteSz & 3u) != 0) {
        return false;
    }
    const size_t dwordCount = byteSz / 4u;
    std::vector<DWORD> code(dwordCount);
    if (FAILED(origVs->GetFunction(code.data(), &byteSz))) {
        return false;
    }
    if (code[0] != kVs30Version) {
        return false;
    }

    // Build candidate lookup bitset
    bool isCandidate[256] = {};
    for (size_t i = 0; i < candidateCount; ++i) {
        if (candidateCRegs[i] < 256u) isCandidate[candidateCRegs[i]] = true;
    }

    uint32_t usedVRegMask = 0;
    uint32_t usedRRegMask = 0;
    uint32_t dclTexMask = 0;
    bool refCReg[256] = {};
    size_t lastDclEnd = 0;
    size_t firstExecIdx = 0;
    bool foundEnd = false;

    // Pass 1: validate instruction stream and collect used registers
    size_t idx = 1;
    while (idx < dwordCount) {
        const DWORD tok = code[idx];
        const uint32_t op = tok & D3DSI_OPCODE_MASK;
        if (op == D3DSIO_END) {
            foundEnd = true;
            break;
        }
        if (op == D3DSIO_COMMENT) {
            const size_t commentDwords = (tok >> D3DSI_COMMENTSIZE_SHIFT) & 0x7FFFu;
            if (idx + 1 + commentDwords > dwordCount) return false;
            idx += 1 + commentDwords;
            continue;
        }

        const size_t instLen = (tok & D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT;
        if (idx + 1 + instLen > dwordCount) return false;

        if (op == D3DSIO_DCL) {
            if (instLen != 2) return false;
            const DWORD usageTok = code[idx + 1];
            const DWORD dstTok = code[idx + 2];
            const uint32_t rt = decodeRegType(dstTok);
            const uint32_t rn = decodeRegNum(dstTok);
            if (rt == D3DSPR_INPUT) {
                if (rn < 16u) usedVRegMask |= (1u << rn);
                const uint32_t usage = (usageTok & D3DSP_DCL_USAGE_MASK) >> D3DSP_DCL_USAGE_SHIFT;
                const uint32_t uIdx = (usageTok & D3DSP_DCL_USAGEINDEX_MASK) >> D3DSP_DCL_USAGEINDEX_SHIFT;
                if (usage == D3DDECLUSAGE_TEXCOORD && uIdx < 16u) {
                    dclTexMask |= (1u << uIdx);
                }
            }
            lastDclEnd = idx + 1 + instLen;
            idx += 1 + instLen;
            continue;
        }

        if (op == D3DSIO_DEF || op == D3DSIO_DEFI || op == D3DSIO_DEFB) {
            // Immediate constant definition: do not scan raw payload DWORDs as tokens.
            // Also verify none of our candidate c-regs are defined as literals.
            if (op == D3DSIO_DEF && instLen >= 1) {
                const DWORD dstTok = code[idx + 1];
                if (decodeRegType(dstTok) == D3DSPR_CONST) {
                    const uint32_t rn = decodeRegNum(dstTok);
                    if (rn < 256u && isCandidate[rn]) return false;
                }
            }
            idx += 1 + instLen;
            continue;
        }

        if (firstExecIdx == 0) firstExecIdx = idx;

        const bool noDst = opcodeHasNoDst(op);
        const bool predicated = (tok & D3DSHADER_INSTRUCTION_PREDICATED) != 0;
        const uint32_t matRows = matrixOpRows(op);

        size_t p = 0;
        uint32_t srcOrdinal = 0;
        while (p < instLen) {
            const DWORD pt = code[idx + 1 + p];
            const uint32_t rt = decodeRegType(pt);
            const uint32_t rn = decodeRegNum(pt);
            const bool isDst = (!noDst && p == 0);
            const bool isRel = (pt & D3DVS_ADDRMODE_RELATIVE) != 0;

            if (rt == D3DSPR_TEMP) {
                if (rn < 32u) usedRRegMask |= (1u << rn);
            } else if (rt == D3DSPR_INPUT) {
                if (rn < 16u) usedVRegMask |= (1u << rn);
            } else if (rt == D3DSPR_CONST && !isDst) {
                if (isRel) {
                    // Reject any shader with relative constant indexing (e.g. bone arrays)
                    return false;
                }
                const uint32_t span = (matRows > 1u && srcOrdinal == 1u) ? matRows : 1u;
                for (uint32_t s = 0; s < span; ++s) {
                    if (rn + s < 256u) refCReg[rn + s] = true;
                }
            }

            if (!isDst && !(predicated && rt == D3DSPR_PREDICATE)) {
                ++srcOrdinal;
            }
            ++p;
            if (isRel) {
                // Skip following address-register token
                if (p >= instLen) return false;
                ++p;
            }
        }

        idx += 1 + instLen;
    }

    if (!foundEnd || firstExecIdx == 0) return false;

    // Collect referenced candidate registers preserving caller order
    std::vector<uint16_t> activeCRegs;
    activeCRegs.reserve(candidateCount);
    for (size_t i = 0; i < candidateCount; ++i) {
        const uint16_t r = candidateCRegs[i];
        if (r < 256u && refCReg[r]) {
            if (std::find(activeCRegs.begin(), activeCRegs.end(), r) == activeCRegs.end()) {
                activeCRegs.push_back(r);
            }
        }
    }
    const size_t needed = activeCRegs.size();
    if (needed == 0 || needed > 12) return false;

    // Allocate free v-registers (0..15)
    std::vector<uint8_t> freeV;
    freeV.reserve(needed);
    for (uint8_t v = 0; v < 16 && freeV.size() < needed; ++v) {
        if ((usedVRegMask & (1u << v)) == 0) freeV.push_back(v);
    }
    if (freeV.size() < needed) return false;

    // Allocate a CONTIGUOUS run of free r-registers (0..31) so even m4x4/m4x3/m3x3 remain valid.
    int baseR = -1;
    for (int start = 0; start + static_cast<int>(needed) <= 32; ++start) {
        bool ok = true;
        for (size_t k = 0; k < needed; ++k) {
            if (usedRRegMask & (1u << (start + k))) {
                ok = false;
                break;
            }
        }
        if (ok) {
            baseR = start;
            break;
        }
    }
    if (baseR < 0) return false;

    // Allocate free TEXCOORD usage indices from top down (15, 14, ...) to avoid stream-0 TEXCOORD0..4
    std::vector<uint8_t> freeTc;
    freeTc.reserve(needed);
    for (int tc = 15; tc >= 0 && freeTc.size() < needed; --tc) {
        if ((dclTexMask & (1u << tc)) == 0) freeTc.push_back(static_cast<uint8_t>(tc));
    }
    if (freeTc.size() < needed) return false;
    std::reverse(freeTc.begin(), freeTc.end());

    // Build remap table cReg -> rReg
    int16_t cToR[256];
    for (int i = 0; i < 256; ++i) cToR[i] = -1;

    out.slots.resize(needed);
    uint32_t tcMask = 0;
    for (size_t k = 0; k < needed; ++k) {
        out.slots[k].vsReg = activeCRegs[k];
        out.slots[k].vReg = freeV[k];
        out.slots[k].rReg = static_cast<uint8_t>(baseR + static_cast<int>(k));
        out.slots[k].tcIndex = freeTc[k];
        cToR[activeCRegs[k]] = static_cast<int16_t>(out.slots[k].rReg);
        tcMask |= (1u << freeTc[k]);
    }
    out.strideBytes = static_cast<uint32_t>(needed * 16u);
    out.usedTexCoordMask = tcMask;

    // Verify matrix op contiguity if any m4x4/m4x3/m3x3 references a remapped c-reg
    // (guaranteed whenever caller passed contiguous Mat4 registers in order).
    // Pass 2: emit rewritten vs_3_0 bytecode
    std::vector<DWORD> dst;
    dst.reserve(dwordCount + needed * 6u + 4u);
    dst.push_back(kVs30Version);

    bool dclsInserted = false;
    bool movsInserted = false;

    auto emitNewDcls = [&]() {
        if (dclsInserted) return;
        dclsInserted = true;
        for (const auto& sl : out.slots) {
            dst.push_back(D3DSIO_DCL | (2u << D3DSI_INSTLENGTH_SHIFT));
            dst.push_back(0x80000000u |
                          (static_cast<DWORD>(D3DDECLUSAGE_TEXCOORD) << D3DSP_DCL_USAGE_SHIFT) |
                          (static_cast<DWORD>(sl.tcIndex) << D3DSP_DCL_USAGEINDEX_SHIFT));
            dst.push_back(0x80000000u |
                          (static_cast<DWORD>(D3DSPR_INPUT) << D3DSP_REGTYPE_SHIFT) |
                          D3DSP_WRITEMASK_ALL |
                          static_cast<DWORD>(sl.vReg));
        }
    };

    auto emitInitMovs = [&]() {
        if (movsInserted) return;
        movsInserted = true;
        for (const auto& sl : out.slots) {
            dst.push_back(D3DSIO_MOV | (2u << D3DSI_INSTLENGTH_SHIFT));
            dst.push_back(0x80000000u |
                          (static_cast<DWORD>(D3DSPR_TEMP) << D3DSP_REGTYPE_SHIFT) |
                          D3DSP_WRITEMASK_ALL |
                          static_cast<DWORD>(sl.rReg));
            dst.push_back(0x80000000u |
                          (static_cast<DWORD>(D3DSPR_INPUT) << D3DSP_REGTYPE_SHIFT) |
                          D3DVS_NOSWIZZLE |
                          static_cast<DWORD>(sl.vReg));
        }
    };

    idx = 1;
    while (idx < dwordCount) {
        const DWORD tok = code[idx];
        const uint32_t op = tok & D3DSI_OPCODE_MASK;
        if (op == D3DSIO_END) {
            dst.push_back(tok);
            break;
        }
        if (op == D3DSIO_COMMENT) {
            // Strip comments (CTAB etc.) from synthetic instanced VS
            const size_t commentDwords = (tok >> D3DSI_COMMENTSIZE_SHIFT) & 0x7FFFu;
            idx += 1 + commentDwords;
            continue;
        }

        const size_t instLen = (tok & D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT;
        if (op == D3DSIO_DCL) {
            for (size_t k = 0; k <= instLen; ++k) dst.push_back(code[idx + k]);
            idx += 1 + instLen;
            if (idx == lastDclEnd) emitNewDcls();
            continue;
        }
        if (op == D3DSIO_DEF || op == D3DSIO_DEFI || op == D3DSIO_DEFB) {
            for (size_t k = 0; k <= instLen; ++k) dst.push_back(code[idx + k]);
            idx += 1 + instLen;
            continue;
        }

        if (!dclsInserted) emitNewDcls();
        if (!movsInserted) emitInitMovs();

        dst.push_back(tok);
        const bool noDst = opcodeHasNoDst(op);
        const bool predicated = (tok & D3DSHADER_INSTRUCTION_PREDICATED) != 0;
        const uint32_t matRows = matrixOpRows(op);

        size_t p = 0;
        uint32_t srcOrdinal = 0;
        while (p < instLen) {
            DWORD pt = code[idx + 1 + p];
            const uint32_t rt = decodeRegType(pt);
            const uint32_t rn = decodeRegNum(pt);
            const bool isDst = (!noDst && p == 0);
            const bool isRel = (pt & D3DVS_ADDRMODE_RELATIVE) != 0;

            if (rt == D3DSPR_CONST && !isDst && rn < 256u && cToR[rn] >= 0) {
                if (matRows > 1u && srcOrdinal == 1u) {
                    // Verify all matrix rows mapped contiguously
                    for (uint32_t s = 1; s < matRows; ++s) {
                        if (rn + s >= 256u || cToR[rn + s] != cToR[rn] + static_cast<int16_t>(s)) {
                            out.release();
                            out.attempted = true;
                            return false;
                        }
                    }
                }
                pt = (pt & ~(D3DSP_REGTYPE_MASK | D3DSP_REGTYPE_MASK2 | D3DSP_REGNUM_MASK)) |
                     (static_cast<DWORD>(D3DSPR_TEMP) << D3DSP_REGTYPE_SHIFT) |
                     static_cast<DWORD>(cToR[rn]);
            }
            dst.push_back(pt);

            if (!isDst && !(predicated && rt == D3DSPR_PREDICATE)) {
                ++srcOrdinal;
            }
            ++p;
            if (isRel) {
                dst.push_back(code[idx + 1 + p]);
                ++p;
            }
        }
        idx += 1 + instLen;
    }

    IDirect3DVertexShader9* created = nullptr;
    if (FAILED(dev->CreateVertexShader(dst.data(), &created)) || !created) {
        out.release();
        out.attempted = true;
        return false;
    }

    out.instVs = created;
    out.valid = true;
    return true;
}

IDirect3DVertexDeclaration9* InstDeclCache::getOrCreate(IDirect3DDevice9* dev,
                                                        IDirect3DVertexDeclaration9* origDecl,
                                                        const InstancedVsProgram& prog,
                                                        uint8_t& outInstStream) {
    if (!dev || !origDecl || !prog.valid || !prog.instVs) return nullptr;

    for (const auto& e : entries) {
        if (e.origDecl == origDecl && e.instVs == prog.instVs) {
            outInstStream = e.instStream;
            return e.instDecl;
        }
    }

    D3DVERTEXELEMENT9 elems[MAXD3DDECLLENGTH + 1];
    UINT num = 0;
    if (FAILED(origDecl->GetDeclaration(elems, &num)) || num == 0 || num > MAXD3DDECLLENGTH) {
        return nullptr;
    }

    uint32_t baseCount = 0;
    uint32_t usedStreams = 0;
    uint32_t usedTex = 0;
    for (UINT i = 0; i < num; ++i) {
        if (elems[i].Stream == 0xFF) break;
        ++baseCount;
        if (elems[i].Stream < 16) usedStreams |= (1u << elems[i].Stream);
        if (elems[i].Usage == D3DDECLUSAGE_TEXCOORD && elems[i].UsageIndex < 16) {
            usedTex |= (1u << elems[i].UsageIndex);
        }
    }

    if ((usedTex & prog.usedTexCoordMask) != 0) {
        return nullptr;
    }

    uint8_t instStream = 0xFF;
    for (uint8_t s = 1; s < 16; ++s) {
        if ((usedStreams & (1u << s)) == 0) {
            instStream = s;
            break;
        }
    }
    if (instStream == 0xFF) return nullptr;
    if (baseCount + prog.slots.size() + 1 > MAXD3DDECLLENGTH) return nullptr;

    D3DVERTEXELEMENT9 merged[MAXD3DDECLLENGTH + 1];
    std::memcpy(merged, elems, baseCount * sizeof(D3DVERTEXELEMENT9));
    uint32_t outIdx = baseCount;
    for (size_t k = 0; k < prog.slots.size(); ++k) {
        D3DVERTEXELEMENT9& ve = merged[outIdx++];
        ve.Stream = instStream;
        ve.Offset = static_cast<WORD>(k * 16u);
        ve.Type = D3DDECLTYPE_FLOAT4;
        ve.Method = D3DDECLMETHOD_DEFAULT;
        ve.Usage = D3DDECLUSAGE_TEXCOORD;
        ve.UsageIndex = prog.slots[k].tcIndex;
    }
    merged[outIdx++] = D3DDECL_END();

    IDirect3DVertexDeclaration9* created = nullptr;
    if (FAILED(dev->CreateVertexDeclaration(merged, &created)) || !created) {
        return nullptr;
    }

    entries.push_back(Entry{origDecl, prog.instVs, created, instStream});
    outInstStream = instStream;
    return created;
}

void InstDeclCache::releaseAll() {
    for (auto& e : entries) {
        if (e.instDecl) e.instDecl->Release();
    }
    entries.clear();
}

void* InstanceBufferRing::map(IDirect3DDevice9* dev, uint32_t bytes, uint32_t& outByteOffset) {
    if (!dev || bytes == 0 || bytes > kCapacityBytes) return nullptr;

    if (vb && ownerDev != dev) {
        release();
    }
    if (!vb) {
        if (FAILED(dev->CreateVertexBuffer(kCapacityBytes,
                                           D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY,
                                           0,
                                           D3DPOOL_DEFAULT,
                                           &vb,
                                           nullptr)) || !vb) {
            vb = nullptr;
            ownerDev = nullptr;
            return nullptr;
        }
        ownerDev = dev;
        writeOffset = 0;
    }

    writeOffset = (writeOffset + 15u) & ~15u;
    DWORD flags = D3DLOCK_NOOVERWRITE;
    if (writeOffset + bytes > kCapacityBytes) {
        writeOffset = 0;
        flags = D3DLOCK_DISCARD;
        ++discards;
    }

    void* ptr = nullptr;
    if (FAILED(vb->Lock(writeOffset, bytes, &ptr, flags)) || !ptr) {
        return nullptr;
    }
    outByteOffset = writeOffset;
    writeOffset += bytes;
    ++locks;
    return ptr;
}

void InstanceBufferRing::unmap() {
    if (vb) {
        vb->Unlock();
    }
}

void InstanceBufferRing::release() {
    if (vb) {
        vb->Release();
        vb = nullptr;
    }
    ownerDev = nullptr;
    writeOffset = 0;
}

} // namespace propti
