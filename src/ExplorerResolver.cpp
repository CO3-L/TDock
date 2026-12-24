#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "ExplorerResolver.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>

#include "../third_party/minhook-1.3.4/src/hde/hde64.h"

namespace TDock {
namespace {

struct PeImage {
    const unsigned char* base = nullptr;
    const IMAGE_NT_HEADERS64* nt = nullptr;
    const IMAGE_SECTION_HEADER* sections = nullptr;
    WORD sectionCount = 0;
    DWORD imageSize = 0;

    bool Init(const void* module) {
        if (!module) return false;
        base = static_cast<const unsigned char*>(module);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return false;
        nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE ||
            nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
        imageSize = nt->OptionalHeader.SizeOfImage;
        if (!imageSize || static_cast<DWORD>(dos->e_lfanew) >= imageSize) return false;
        sectionCount = nt->FileHeader.NumberOfSections;
        sections = IMAGE_FIRST_SECTION(nt);
        return sectionCount > 0;
    }

    bool InImage(uint64_t rva, uint64_t size) const {
        return rva < imageSize && size <= imageSize - rva;
    }

    bool InSection(uint32_t rva, uint32_t size, DWORD requiredChars, DWORD forbiddenChars) const {
        if (!InImage(rva, size)) return false;
        for (WORD i = 0; i < sectionCount; ++i) {
            const auto& sec = sections[i];
            const DWORD span = sec.Misc.VirtualSize ? sec.Misc.VirtualSize : sec.SizeOfRawData;
            if (!span) continue;
            if (rva >= sec.VirtualAddress && rva - sec.VirtualAddress <= span &&
                size <= span - (rva - sec.VirtualAddress)) {
                return (sec.Characteristics & requiredChars) == requiredChars &&
                       (sec.Characteristics & forbiddenChars) == 0;
            }
        }
        return false;
    }

    bool IsExecutable(uint32_t rva, uint32_t size = 1) const {
        return InSection(rva, size, IMAGE_SCN_MEM_EXECUTE, 0);
    }

    bool IsReadOnlyData(uint32_t rva, uint32_t size) const {
        return InSection(rva, size, IMAGE_SCN_MEM_READ, IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE);
    }

    bool Directory(UINT index, DWORD& rva, DWORD& size) const {
        if (nt->OptionalHeader.NumberOfRvaAndSizes <= index) return false;
        const auto& dir = nt->OptionalHeader.DataDirectory[index];
        if (!dir.VirtualAddress || !dir.Size || !InImage(dir.VirtualAddress, dir.Size)) return false;
        rva = dir.VirtualAddress;
        size = dir.Size;
        return true;
    }

    bool IsChainedTo(const IMAGE_RUNTIME_FUNCTION_ENTRY& entry, DWORD primaryBegin) const {
        DWORD unwindRva = entry.UnwindData;
        for (int depth = 0; depth < 8; ++depth) {
            if (unwindRva & 1) {
                const DWORD targetRva = unwindRva & ~1u;
                if (!InImage(targetRva, sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY))) return false;
                IMAGE_RUNTIME_FUNCTION_ENTRY target{};
                std::memcpy(&target, base + targetRva, sizeof(target));
                if (target.BeginAddress == primaryBegin) return true;
                unwindRva = target.UnwindData;
                continue;
            }
            if (!InImage(unwindRva, 4)) return false;
            const uint8_t verFlags = base[unwindRva];
            const uint8_t flags = verFlags >> 3;
            constexpr uint8_t kUnwFlagChainInfo = 0x04;
            if (!(flags & kUnwFlagChainInfo)) return false;
            const uint8_t codeCount = base[unwindRva + 2];
            const uint32_t alignedCodes = (static_cast<uint32_t>(codeCount) + 1u) & ~1u;
            const uint64_t chainRva = static_cast<uint64_t>(unwindRva) + 4u + alignedCodes * 2u;
            if (!InImage(chainRva, sizeof(IMAGE_RUNTIME_FUNCTION_ENTRY))) return false;
            IMAGE_RUNTIME_FUNCTION_ENTRY chained{};
            std::memcpy(&chained, base + chainRva, sizeof(chained));
            if (chained.BeginAddress == primaryBegin) return true;
            unwindRva = chained.UnwindData;
        }
        return false;
    }

    bool LookupFunctionRange(uint32_t entryRva, uint32_t& beginRva, uint32_t& endRva) const {
        DWORD dirRva = 0, dirSize = 0;
        if (!Directory(IMAGE_DIRECTORY_ENTRY_EXCEPTION, dirRva, dirSize)) return false;
        const auto* entries = reinterpret_cast<const IMAGE_RUNTIME_FUNCTION_ENTRY*>(base + dirRva);
        const size_t count = dirSize / sizeof(*entries);
        size_t lo = 0, hi = count;
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            if (entries[mid].BeginAddress < entryRva) lo = mid + 1;
            else hi = mid;
        }
        if (lo >= count || entries[lo].BeginAddress != entryRva) return false;
        const DWORD begin = entries[lo].BeginAddress;
        DWORD end = entries[lo].EndAddress;
        for (size_t next = lo + 1; next < count; ++next) {
            if (entries[next].BeginAddress != end || entries[next].EndAddress <= end) break;
            if (!IsChainedTo(entries[next], begin)) break;
            end = entries[next].EndAddress;
        }
        if (end <= begin || !IsExecutable(begin, end - begin)) return false;
        beginRva = begin;
        endRva = end;
        return true;
    }

    bool MatchesAscii(uint32_t rva, const char* expected) const {
        const size_t len = std::strlen(expected);
        if (!InImage(rva, len + 1)) return false;
        return std::memcmp(base + rva, expected, len + 1) == 0;
    }

    uint32_t FindImportSlotRva(const char* name) const {
        // Check delay-loaded imports first (Explorer delay-loads GdiAlphaBlend via api-set).
        DWORD dirRva = 0, dirSize = 0;
        if (Directory(IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT, dirRva, dirSize)) {
            const size_t maxCount = dirSize / sizeof(IMAGE_DELAYLOAD_DESCRIPTOR);
            const auto* descriptors = reinterpret_cast<const IMAGE_DELAYLOAD_DESCRIPTOR*>(base + dirRva);
            for (size_t i = 0; i < maxCount; ++i) {
                const auto& desc = descriptors[i];
                if (!desc.DllNameRVA) break;
                if (!(desc.Attributes.AllAttributes & 1)) continue;  // Must be RVA-based.
                if (!desc.ImportNameTableRVA || !desc.ImportAddressTableRVA) continue;
                for (uint32_t slot = 0; ; ++slot) {
                    const uint64_t intEntryRva = static_cast<uint64_t>(desc.ImportNameTableRVA) + slot * sizeof(uint64_t);
                    const uint64_t iatEntryRva = static_cast<uint64_t>(desc.ImportAddressTableRVA) + slot * sizeof(uint64_t);
                    if (!InImage(intEntryRva, sizeof(uint64_t)) || !InImage(iatEntryRva, sizeof(uint64_t))) break;
                    uint64_t thunk = 0;
                    std::memcpy(&thunk, base + intEntryRva, sizeof(thunk));
                    if (!thunk) break;
                    if (thunk & IMAGE_ORDINAL_FLAG64) continue;
                    if (thunk <= 0xffffffffULL && MatchesAscii(static_cast<uint32_t>(thunk) + 2, name)) {
                        return static_cast<uint32_t>(iatEntryRva);
                    }
                }
            }
        }

        // Also check standard imports.
        if (Directory(IMAGE_DIRECTORY_ENTRY_IMPORT, dirRva, dirSize)) {
            const size_t maxCount = dirSize / sizeof(IMAGE_IMPORT_DESCRIPTOR);
            const auto* descriptors = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dirRva);
            for (size_t i = 0; i < maxCount; ++i) {
                const auto& desc = descriptors[i];
                if (!desc.Name) break;
                const uint32_t intRva = desc.OriginalFirstThunk ? desc.OriginalFirstThunk : desc.FirstThunk;
                if (!intRva || !desc.FirstThunk) continue;
                for (uint32_t slot = 0; ; ++slot) {
                    const uint64_t intEntryRva = static_cast<uint64_t>(intRva) + slot * sizeof(uint64_t);
                    const uint64_t iatEntryRva = static_cast<uint64_t>(desc.FirstThunk) + slot * sizeof(uint64_t);
                    if (!InImage(intEntryRva, sizeof(uint64_t)) || !InImage(iatEntryRva, sizeof(uint64_t))) break;
                    uint64_t thunk = 0;
                    std::memcpy(&thunk, base + intEntryRva, sizeof(thunk));
                    if (!thunk) break;
                    if (thunk & IMAGE_ORDINAL_FLAG64) continue;
                    if (thunk <= 0xffffffffULL && MatchesAscii(static_cast<uint32_t>(thunk) + 2, name)) {
                        return static_cast<uint32_t>(iatEntryRva);
                    }
                }
            }
        }
        return 0;
    }
};

struct ExplorerBuild {
    GUID pdb;
    DWORD imageSize;
    DWORD taskButtonVtable;
    DWORD taskGroupVtable;
    DWORD overlayDrawEntry;
};

constexpr ExplorerBuild kKnownExplorerBuilds[] = {
    // Explorer component 19041.7802, Windows 10 KB5126657.
    {{0xec4c6ac6, 0xd86e, 0xfce1, {0x95, 0x7e, 0x20, 0x81, 0x39, 0x6e, 0x1a, 0xe4}},
     0x5c9000, 0x36df78, 0x36dd88, 0x2af094},
    // Explorer component 19041.7844, Windows 10 KB5131096.
    {{0x42960a6a, 0xc0d6, 0xa6f4, {0x47, 0xcd, 0x2f, 0x10, 0xb5, 0x74, 0x80, 0xaf}},
     0x5ca000, 0x36ef78, 0x36ed88, 0x2af394},
    // Explorer component 19041.7940.
    {{0xbd61da29, 0x9426, 0xe991, {0xee, 0x3c, 0xc9, 0xd0, 0x82, 0x77, 0x54, 0x98}},
     0x5ca000, 0x36ef78, 0x36ed88, 0x2af404},
};

const ExplorerBuild* FindKnownBuild(const ExplorerIdentity& id) {
    if (id.age != 1) return nullptr;
    for (const auto& build : kKnownExplorerBuilds) {
        if (id.imageSize == build.imageSize && IsEqualGUID(id.pdb, build.pdb)) return &build;
    }
    return nullptr;
}

template <typename Callback>
bool WalkInstructions(const PeImage& pe, uint32_t beginRva, uint32_t endRva, Callback&& callback) {
    if (beginRva >= endRva || !pe.IsExecutable(beginRva, endRva - beginRva)) return false;
    uint32_t rva = beginRva;
    while (rva < endRva) {
        hde64s hs{};
        hde64_disasm(pe.base + rva, &hs);
        if (!hs.len || (hs.flags & F_ERROR) || rva + hs.len > endRva) break;
        if (!callback(rva, hs)) return true;
        rva += hs.len;
    }
    return true;
}

bool IsDirectCallTo(uint32_t rva, const hde64s& hs, uint32_t targetRva) {
    if (hs.opcode != 0xE8 || !(hs.flags & F_IMM32)) return false;
    const int64_t target = static_cast<int64_t>(rva) + hs.len + static_cast<int32_t>(hs.imm.imm32);
    return target == static_cast<int64_t>(targetRva);
}

bool FindDirectCall(const PeImage& pe, uint32_t beginRva, uint32_t endRva,
                    uint32_t targetRva, uint32_t* callRva = nullptr) {
    bool found = false;
    WalkInstructions(pe, beginRva, endRva, [&](uint32_t rva, const hde64s& hs) {
        if (IsDirectCallTo(rva, hs, targetRva)) {
            found = true;
            if (callRva) *callRva = rva;
            return false;
        }
        return true;
    });
    return found;
}

uint32_t FindUniqueIndirectCallAfter(const PeImage& pe, uint32_t beginRva, uint32_t endRva,
                                     uint32_t targetSlotRva) {
    if (!targetSlotRva) return 0;
    uint32_t matchReturnRva = 0;
    int matches = 0;
    WalkInstructions(pe, beginRva, endRva, [&](uint32_t rva, const hde64s& hs) {
        if (hs.opcode == 0xFF && (hs.flags & F_MODRM) && hs.modrm_mod == 0 &&
            hs.modrm_reg == 2 && hs.modrm_rm == 5 && (hs.flags & F_DISP32)) {
            const int64_t slot = static_cast<int64_t>(rva) + hs.len + static_cast<int32_t>(hs.disp.disp32);
            if (slot == static_cast<int64_t>(targetSlotRva)) {
                ++matches;
                matchReturnRva = rva + hs.len;
            }
        }
        return true;
    });
    return matches == 1 ? matchReturnRva : 0;
}

bool DecodeStackBaseDisplacement(const hde64s& hs, bool& isRsp, int32_t& disp) {
    if (!(hs.flags & F_MODRM) || hs.rex_b != 0) return false;
    if (hs.modrm_mod != 1 && hs.modrm_mod != 2) return false;
    if (hs.modrm_rm == 5) {
        isRsp = false;  // [rbp + disp]
    } else if (hs.modrm_rm == 4 && (hs.flags & F_SIB) && hs.sib_base == 4 && hs.sib_index == 4) {
        isRsp = true;   // [rsp + disp]
    } else {
        return false;
    }
    disp = (hs.modrm_mod == 1) ? static_cast<int8_t>(hs.disp.disp8) : static_cast<int32_t>(hs.disp.disp32);
    return true;
}

// Verify BUTTONRENDERINFO anchors (+0x108 itemIndex, +0x130 hoverOpacity, +0x138 tail flag)
// across Render, _DrawRegularButton, and _GetStatesFromRenderInfo before enabling layout-dependent hooks.
bool VerifyButtonRenderInfoLayout(const PeImage& pe,
                                  uint32_t renderBegin, uint32_t renderEnd,
                                  uint32_t drawBegin, uint32_t drawEnd,
                                  uint32_t statesBegin, uint32_t statesEnd) {
    if (!renderBegin || !drawBegin || !statesBegin) return false;

    // 1. _DrawRegularButton must call _GetStatesFromRenderInfo, read +0x108 near entry, and touch +0x138.
    bool drawCallsStates = false;
    bool drawReadsItemIndex = false;
    bool drawTouchesTailFlag = false;
    WalkInstructions(pe, drawBegin, drawEnd, [&](uint32_t rva, const hde64s& hs) {
        if (IsDirectCallTo(rva, hs, statesBegin)) drawCallsStates = true;
        if ((hs.flags & F_MODRM) && hs.modrm_mod == 2 && (hs.flags & F_DISP32)) {
            if (hs.disp.disp32 == 0x108 && rva - drawBegin < 256) drawReadsItemIndex = true;
            if (hs.disp.disp32 == 0x138) drawTouchesTailFlag = true;
        }
        return true;
    });
    if (!drawCallsStates || !drawReadsItemIndex || !drawTouchesTailFlag) return false;

    // 2. _GetStatesFromRenderInfo must inspect +0x108 (itemIndex) and compare dword ptr [reg+0x130], 0 (hoverOpacity).
    bool statesChecksItemIndex = false;
    bool statesChecksHoverOpacity = false;
    WalkInstructions(pe, statesBegin, statesEnd, [&](uint32_t, const hde64s& hs) {
        if ((hs.flags & F_MODRM) && hs.modrm_mod == 2 && (hs.flags & F_DISP32)) {
            if (hs.disp.disp32 == 0x108) statesChecksItemIndex = true;
            if (hs.opcode == 0x83 && hs.modrm_reg == 7 && hs.disp.disp32 == 0x130 &&
                (hs.flags & F_IMM8) && hs.imm.imm8 == 0) {
                statesChecksHoverOpacity = true;
            }
        }
        return true;
    });
    if (!statesChecksItemIndex || !statesChecksHoverOpacity) return false;

    // 3. Render must pass a stack BUTTONRENDERINFO (&r8) to _DrawRegularButton and initialize [base + 0x108] = -1.
    bool foundStructBase = false;
    bool baseIsRsp = false;
    int32_t structBaseOffset = 0;
    struct Recent { hde64s hs; };
    std::array<Recent, 6> history{};
    size_t historyCount = 0;
    WalkInstructions(pe, renderBegin, renderEnd, [&](uint32_t rva, const hde64s& hs) {
        if (IsDirectCallTo(rva, hs, drawBegin)) {
            const size_t check = std::min(historyCount, history.size());
            for (size_t back = 1; back <= check; ++back) {
                const auto& prev = history[(historyCount - back) % history.size()].hs;
                // lea r8, [rbp/rsp + disp]
                if (prev.opcode == 0x8D && prev.rex_w == 1 && prev.rex_r == 1 && prev.modrm_reg == 0) {
                    bool isRsp = false;
                    int32_t disp = 0;
                    if (DecodeStackBaseDisplacement(prev, isRsp, disp)) {
                        foundStructBase = true;
                        baseIsRsp = isRsp;
                        structBaseOffset = disp;
                        return false;
                    }
                }
            }
        }
        history[historyCount % history.size()] = {hs};
        ++historyCount;
        return true;
    });
    if (!foundStructBase) return false;

    bool initItemIndex = false;
    WalkInstructions(pe, renderBegin, renderEnd, [&](uint32_t, const hde64s& hs) {
        if (hs.opcode == 0xC7 && (hs.flags & F_MODRM) && hs.modrm_reg == 0 &&
            (hs.flags & F_IMM32) && hs.imm.imm32 == 0xffffffffu) {
            bool isRsp = false;
            int32_t disp = 0;
            if (DecodeStackBaseDisplacement(hs, isRsp, disp) &&
                isRsp == baseIsRsp && disp == structBaseOffset + 0x108) {
                initItemIndex = true;
                return false;
            }
        }
        return true;
    });
    return initItemIndex;
}

uint32_t FindCanAnimateCloseCaller(const PeImage& pe, uint32_t canAnimateRva,
                                   uint32_t removeBegin, uint32_t removeEnd) {
    constexpr unsigned char kCanAnimateEntry[] = {
        0x48, 0x8b, 0x89, 0x98, 0x04, 0x00, 0x00, 0x48, 0x85, 0xc9
    };
    if (!canAnimateRva || !removeBegin || !pe.IsExecutable(canAnimateRva, sizeof(kCanAnimateEntry))) return 0;
    if (std::memcmp(pe.base + canAnimateRva, kCanAnimateEntry, sizeof(kCanAnimateEntry)) != 0) return 0;

    std::array<hde64s, 5> prev{};
    size_t count = 0;
    uint32_t pendingCaller = 0;
    int afterCallCount = 0;
    uint32_t verifiedCaller = 0;

    WalkInstructions(pe, removeBegin, removeEnd, [&](uint32_t rva, const hde64s& hs) {
        if (pendingCaller) {
            ++afterCallCount;
            // Confirm `test eax, eax` follows soon after the CanAnimate call.
            if (hs.opcode == 0x85 && (hs.flags & F_MODRM) && hs.modrm == 0xC0) {
                verifiedCaller = pendingCaller;
                return false;
            }
            if (afterCallCount >= 3) pendingCaller = 0;
        }
        if (IsDirectCallTo(rva, hs, canAnimateRva) && count >= 1) {
            const auto& before = prev[(count - 1) % prev.size()];
            // Preceded immediately by `add rcx, 0x38` (48 83 c1 38).
            const bool hasOffset38 = before.rex_w == 1 && before.opcode == 0x83 &&
                                     (before.flags & F_MODRM) && before.modrm == 0xC1 &&
                                     (before.flags & F_IMM8) && before.imm.imm8 == 0x38;
            bool hasAnimType13 = false;
            const size_t lookback = std::min(count, prev.size());
            for (size_t back = 1; back <= lookback; ++back) {
                const auto& inst = prev[(count - back) % prev.size()];
                if ((inst.opcode == 0x8D && (inst.flags & F_MODRM) && inst.modrm_reg == 2 &&
                     (inst.flags & F_DISP8) && inst.disp.disp8 == 0x13) ||
                    (inst.opcode == 0xBA && (inst.flags & F_IMM32) && inst.imm.imm32 == 0x13)) {
                    hasAnimType13 = true;
                    break;
                }
            }
            if (hasOffset38 && hasAnimType13) {
                pendingCaller = rva + hs.len;
                afterCallCount = 0;
            }
        }
        prev[count % prev.size()] = hs;
        ++count;
        return true;
    });
    return verifiedCaller;
}

bool ReadSharedSymbolMap(ExplorerSymbolMap& map) {
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, kSymbolMappingName);
    if (!mapping) return false;
    const auto* view = static_cast<const volatile uint32_t*>(
        MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(ExplorerSymbolMap)));
    bool ok = false;
    if (view) {
        const uint32_t magicBefore = view[0];
        std::atomic_thread_fence(std::memory_order_acquire);
        if (magicBefore == kSymbolMappingMagic) {
            std::memcpy(&map, const_cast<const uint32_t*>(view), sizeof(map));
            std::atomic_thread_fence(std::memory_order_acquire);
            ok = view[0] == kSymbolMappingMagic &&
                 map.magic == kSymbolMappingMagic &&
                 map.version == kSymbolMappingVersion;
        }
        UnmapViewOfFile(const_cast<const uint32_t*>(view));
    }
    CloseHandle(mapping);
    return ok;
}

}  // namespace

bool ReadExplorerIdentity(const void* module, ExplorerIdentity& identity) {
    identity = {};
    PeImage pe;
    if (!pe.Init(module)) return false;

    DWORD dirRva = 0, dirSize = 0;
    if (!pe.Directory(IMAGE_DIRECTORY_ENTRY_DEBUG, dirRva, dirSize)) return false;
    const auto* entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(pe.base + dirRva);
    constexpr DWORD kRsds = 0x53445352;
    struct CodeViewId {
        DWORD signature;
        GUID guid;
        DWORD age;
    };
    static_assert(sizeof(CodeViewId) == 24);
    for (size_t i = 0; i < dirSize / sizeof(*entries); ++i) {
        const auto& entry = entries[i];
        if (entry.Type != IMAGE_DEBUG_TYPE_CODEVIEW || !entry.AddressOfRawData ||
            entry.SizeOfData < sizeof(CodeViewId) || !pe.InImage(entry.AddressOfRawData, entry.SizeOfData)) {
            continue;
        }
        CodeViewId id{};
        std::memcpy(&id, pe.base + entry.AddressOfRawData, sizeof(id));
        if (id.signature != kRsds) continue;
        identity.pdb = id.guid;
        identity.age = id.age;
        identity.imageSize = pe.imageSize;
        identity.timeDateStamp = pe.nt->FileHeader.TimeDateStamp;
        return true;
    }
    return false;
}

bool HasKnownExplorerBuild(const GUID& pdb, DWORD age, DWORD imageSize) {
    ExplorerIdentity id{pdb, age, imageSize, 0};
    return FindKnownBuild(id) != nullptr;
}

bool ResolveKnownExplorer(void* module, ResolvedExplorerMethods& out, uint64_t pointerBase) {
    out = {};
    ExplorerIdentity id{};
    if (!ReadExplorerIdentity(module, id)) return false;
    const auto* build = FindKnownBuild(id);
    if (!build) return false;

    PeImage pe;
    if (!pe.Init(module)) return false;
    auto* image = static_cast<unsigned char*>(module);
    if (!pointerBase) pointerBase = reinterpret_cast<uint64_t>(module);

    constexpr uint32_t kDrawRva = 0x480f0;      // CTaskBtnGroup::_DrawRegularButton
    constexpr uint32_t kRenderRva = 0x46b80;    // ITaskBtnGroup::Render
    constexpr uint32_t kGroupRva = 0x9d160;     // ITaskBtnGroup::GetGroup
    constexpr uint32_t kAppIdRva = 0x9ce30;     // ITaskGroup::GetAppID
    constexpr uint32_t kShortcutRva = 0x9cd90;  // ITaskGroup::GetShortcutIDList
    constexpr unsigned char kDrawPrologue[] = {
        0x48, 0x89, 0x5c, 0x24, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
    };
    if (!pe.IsExecutable(kDrawRva, sizeof(kDrawPrologue)) ||
        !pe.IsReadOnlyData(build->taskButtonVtable, 22 * sizeof(uint64_t)) ||
        !pe.IsReadOnlyData(build->taskGroupVtable, 30 * sizeof(uint64_t))) {
        return false;
    }
    const auto* buttonMethods = reinterpret_cast<const uint64_t*>(image + build->taskButtonVtable);
    const auto* groupMethods = reinterpret_cast<const uint64_t*>(image + build->taskGroupVtable);
    if (std::memcmp(image + kDrawRva, kDrawPrologue, sizeof(kDrawPrologue)) != 0 ||
        buttonMethods[6] != pointerBase + kGroupRva || buttonMethods[21] != pointerBase + kRenderRva ||
        groupMethods[19] != pointerBase + kAppIdRva || groupMethods[29] != pointerBase + kShortcutRva) {
        return false;
    }

    out.drawButton = image + kDrawRva;
    out.render = image + kRenderRva;
    out.getGroup = image + kGroupRva;
    out.getAppId = image + kAppIdRva;
    out.getShortcut = image + kShortcutRva;
    out.hasButtonBoundsLayout = true;
    out.fromKnownBuild = true;

    constexpr unsigned char kOverlayPrologue[] = {0x48, 0x8b, 0xc4, 0x48, 0x89, 0x58, 0x10};
    if (pe.IsExecutable(build->overlayDrawEntry, sizeof(kOverlayPrologue)) &&
        std::memcmp(image + build->overlayDrawEntry, kOverlayPrologue, sizeof(kOverlayPrologue)) == 0) {
        out.overlayDraw = image + build->overlayDrawEntry;
    }
    if (pe.IsExecutable(0x4a060)) {
        out.notificationBadgeCaller = image + 0x4a060;
    }

    // Verified button close hook (CTaskListWnd::CanAnimate / CTaskBtnGroup::RemoveTaskItem).
    constexpr uint32_t kCanAnimateRva = 0x6bb00;
    constexpr uint32_t kRemoveCallRva = 0x6b602;
    constexpr unsigned char kCanAnimateEntry[] = {0x48, 0x8b, 0x89, 0x98, 0x04, 0x00, 0x00, 0x48, 0x85, 0xc9};
    constexpr unsigned char kRemoveCall[] = {
        0x8d, 0x56, 0x13, 0x48, 0x8b, 0x4b, 0x18, 0x48, 0x83, 0xc1, 0x38, 0xe8, 0xee, 0x04, 0, 0,
        0x44, 0x8d, 0x76, 0x01, 0x85, 0xc0, 0x0f, 0x85
    };
    if (pe.IsExecutable(kCanAnimateRva, sizeof(kCanAnimateEntry)) &&
        pe.IsExecutable(kRemoveCallRva, sizeof(kRemoveCall)) &&
        std::memcmp(image + kCanAnimateRva, kCanAnimateEntry, sizeof(kCanAnimateEntry)) == 0 &&
        std::memcmp(image + kRemoveCallRva, kRemoveCall, sizeof(kRemoveCall)) == 0) {
        out.canAnimate = image + kCanAnimateRva;
        out.closeItemCaller = image + kRemoveCallRva + 16;
    }
    return true;
}

bool ResolveExplorerFromSymbolMap(void* module, const ExplorerSymbolMap& map,
                                  uint64_t pointerBase, ResolvedExplorerMethods& out) {
    out = {};
    if (map.magic != kSymbolMappingMagic || map.version != kSymbolMappingVersion) return false;
    ExplorerIdentity id{};
    if (!ReadExplorerIdentity(module, id)) return false;
    if (!IsEqualGUID(id.pdb, map.pdb) || id.age != map.age ||
        id.imageSize != map.imageSize || id.timeDateStamp != map.timeDateStamp) {
        return false;
    }

    PeImage pe;
    if (!pe.Init(module)) return false;
    auto* image = static_cast<unsigned char*>(module);

    // 1. Core required hook: CTaskBtnGroup::_DrawRegularButton must be a valid .pdata function.
    uint32_t drawBegin = 0, drawEnd = 0;
    if (!map.drawButtonRva || !pe.LookupFunctionRange(map.drawButtonRva, drawBegin, drawEnd)) return false;

    // If Render is available, require Render to directly call _DrawRegularButton as structural proof.
    uint32_t renderBegin = 0, renderEnd = 0;
    const bool hasRenderRange = map.renderRva && pe.LookupFunctionRange(map.renderRva, renderBegin, renderEnd);
    if (hasRenderRange && !FindDirectCall(pe, renderBegin, renderEnd, drawBegin)) return false;

    out.drawButton = image + drawBegin;

    // 2. Optional HD artwork hooks: verify vtable slots match the exact resolved symbols.
    if (hasRenderRange && map.getGroupRva && map.getAppIdRva && map.getShortcutRva &&
        map.taskButtonVtableRva && map.taskGroupVtableRva &&
        pe.IsExecutable(map.getGroupRva) && pe.IsExecutable(map.getAppIdRva) && pe.IsExecutable(map.getShortcutRva) &&
        pe.IsReadOnlyData(map.taskButtonVtableRva, 22 * sizeof(uint64_t)) &&
        pe.IsReadOnlyData(map.taskGroupVtableRva, 30 * sizeof(uint64_t))) {
        const auto* buttonMethods = reinterpret_cast<const uint64_t*>(image + map.taskButtonVtableRva);
        const auto* groupMethods = reinterpret_cast<const uint64_t*>(image + map.taskGroupVtableRva);
        if (buttonMethods[6] == pointerBase + map.getGroupRva &&
            buttonMethods[21] == pointerBase + map.renderRva &&
            groupMethods[19] == pointerBase + map.getAppIdRva &&
            groupMethods[29] == pointerBase + map.getShortcutRva) {
            out.render = image + map.renderRva;
            out.getGroup = image + map.getGroupRva;
            out.getAppId = image + map.getAppIdRva;
            out.getShortcut = image + map.getShortcutRva;
        }
    }

    // 3. Optional BUTTONRENDERINFO layout check (enables transparent hover, neighbor shift, and click bounce).
    uint32_t statesBegin = 0, statesEnd = 0;
    if (hasRenderRange && map.getStatesRva && pe.LookupFunctionRange(map.getStatesRva, statesBegin, statesEnd) &&
        VerifyButtonRenderInfoLayout(pe, renderBegin, renderEnd, drawBegin, drawEnd, statesBegin, statesEnd)) {
        out.hasButtonBoundsLayout = true;
    }

    // 4. Optional DrawIcon32bpp overlay hook and GdiAlphaBlend notification badge caller.
    uint32_t overlayBegin = 0, overlayEnd = 0;
    uint32_t overlayCallRva = 0;
    if (map.overlayDrawRva && pe.LookupFunctionRange(map.overlayDrawRva, overlayBegin, overlayEnd) &&
        FindDirectCall(pe, drawBegin, drawEnd, overlayBegin, &overlayCallRva)) {
        out.overlayDraw = image + overlayBegin;
        const uint32_t blendSlotRva = pe.FindImportSlotRva("GdiAlphaBlend");
        const uint32_t badgeCallerRva = FindUniqueIndirectCallAfter(pe, overlayCallRva + 5, drawEnd, blendSlotRva);
        if (badgeCallerRva) out.notificationBadgeCaller = image + badgeCallerRva;
    }

    // 5. Optional CanAnimate button-removal hook for smooth taskbar centering.
    uint32_t removeBegin = 0, removeEnd = 0;
    if (map.canAnimateRva && map.removeTaskItemRva &&
        pe.LookupFunctionRange(map.removeTaskItemRva, removeBegin, removeEnd)) {
        const uint32_t closeCallerRva = FindCanAnimateCloseCaller(pe, map.canAnimateRva, removeBegin, removeEnd);
        if (closeCallerRva) {
            out.canAnimate = image + map.canAnimateRva;
            out.closeItemCaller = image + closeCallerRva;
        }
    }

    return true;
}

bool ResolveExplorerMethods(void* module, ResolvedExplorerMethods& out) {
    if (ResolveKnownExplorer(module, out)) return true;

    ExplorerSymbolMap map{};
    if (!ReadSharedSymbolMap(map)) return false;
    return ResolveExplorerFromSymbolMap(module, map, reinterpret_cast<uint64_t>(module), out);
}

}  // namespace TDock
