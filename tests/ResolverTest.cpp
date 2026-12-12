#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "ExplorerResolver.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

namespace {

bool Check(bool condition, const char* name) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", name);
        return false;
    }
    std::printf("PASS: %s\n", name);
    return true;
}

bool LoadMappedPeImage(const wchar_t* path, std::vector<unsigned char>& image, uint64_t& preferredBase) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return false;
    const auto size = file.tellg();
    if (size < 0x200) return false;
    std::vector<unsigned char> raw(static_cast<size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(raw.data()), size)) return false;

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(raw.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > raw.size()) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(raw.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;

    preferredBase = nt->OptionalHeader.ImageBase;
    image.assign(nt->OptionalHeader.SizeOfImage, 0);
    const size_t headers = std::min<size_t>(nt->OptionalHeader.SizeOfHeaders, std::min(raw.size(), image.size()));
    std::memcpy(image.data(), raw.data(), headers);

    const auto* sections = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const auto& sec = sections[i];
        if (!sec.SizeOfRawData || sec.PointerToRawData >= raw.size() || sec.VirtualAddress >= image.size()) continue;
        const size_t copySize = std::min<size_t>(
            sec.SizeOfRawData,
            std::min(raw.size() - sec.PointerToRawData, image.size() - sec.VirtualAddress));
        std::memcpy(image.data() + sec.VirtualAddress, raw.data() + sec.PointerToRawData, copySize);
    }
    return true;
}

}  // namespace

int main() {
    wchar_t explorerPath[MAX_PATH]{};
    const UINT len = GetWindowsDirectoryW(explorerPath, ARRAYSIZE(explorerPath));
    if (!len || len + 14 >= ARRAYSIZE(explorerPath)) return 1;
    wcscat_s(explorerPath, L"\\explorer.exe");

    std::vector<unsigned char> image;
    uint64_t preferredBase = 0;
    if (!Check(LoadMappedPeImage(explorerPath, image, preferredBase), "map system explorer.exe")) return 1;

    TDock::ExplorerIdentity id{};
    if (!Check(TDock::ReadExplorerIdentity(image.data(), id), "read Explorer CodeView identity")) return 1;

    // Verify known-build resolution and compare against pure dynamic symbol resolution on 19041.7940.
    const bool knownBuild = TDock::HasKnownExplorerBuild(id.pdb, id.age, id.imageSize);
    if (knownBuild) {
        TDock::ResolvedExplorerMethods known{};
        if (!Check(TDock::ResolveKnownExplorer(image.data(), known, preferredBase), "resolve known Explorer build")) {
            return 1;
        }
        if (!Check(known.fromKnownBuild && known.hasButtonBoundsLayout && known.drawButton &&
                   known.render && known.getGroup && known.getAppId && known.getShortcut &&
                   known.overlayDraw && known.notificationBadgeCaller && known.canAnimate && known.closeItemCaller,
                   "known build resolves all entries")) {
            return 1;
        }

        // Feed the PDB RVAs into the dynamic symbol resolver (bypassing the known-build table).
        const auto rvaOf = [&](const void* ptr) -> uint32_t {
            return ptr ? static_cast<uint32_t>(static_cast<const unsigned char*>(ptr) - image.data()) : 0;
        };
        TDock::ExplorerSymbolMap map{};
        map.magic = TDock::kSymbolMappingMagic;
        map.version = TDock::kSymbolMappingVersion;
        map.pdb = id.pdb;
        map.age = id.age;
        map.imageSize = id.imageSize;
        map.timeDateStamp = id.timeDateStamp;
        map.drawButtonRva = rvaOf(known.drawButton);
        map.renderRva = rvaOf(known.render);
        map.getGroupRva = rvaOf(known.getGroup);
        map.getAppIdRva = rvaOf(known.getAppId);
        map.getShortcutRva = rvaOf(known.getShortcut);
        map.taskButtonVtableRva = id.imageSize == 0x5c9000 ? 0x36df78u : 0x36ef78u;
        map.taskGroupVtableRva = id.imageSize == 0x5c9000 ? 0x36dd88u : 0x36ed88u;
        map.overlayDrawRva = rvaOf(known.overlayDraw);
        map.getStatesRva = 0x7a1d0u;
        map.canAnimateRva = rvaOf(known.canAnimate);
        map.removeTaskItemRva = 0x6b5c0u;

        TDock::ResolvedExplorerMethods dynamic{};
        if (!Check(TDock::ResolveExplorerFromSymbolMap(image.data(), map, preferredBase, dynamic),
                   "dynamic symbol resolver accepts valid map")) {
            return 1;
        }
        if (!Check(!dynamic.fromKnownBuild, "dynamic.fromKnownBuild == false") ||
            !Check(dynamic.drawButton == known.drawButton, "dynamic.drawButton") ||
            !Check(dynamic.render == known.render, "dynamic.render") ||
            !Check(dynamic.getGroup == known.getGroup, "dynamic.getGroup") ||
            !Check(dynamic.getAppId == known.getAppId, "dynamic.getAppId") ||
            !Check(dynamic.getShortcut == known.getShortcut, "dynamic.getShortcut") ||
            !Check(dynamic.overlayDraw == known.overlayDraw, "dynamic.overlayDraw") ||
            !Check(dynamic.notificationBadgeCaller == known.notificationBadgeCaller, "dynamic.notificationBadgeCaller") ||
            !Check(dynamic.canAnimate == known.canAnimate, "dynamic.canAnimate") ||
            !Check(dynamic.closeItemCaller == known.closeItemCaller, "dynamic.closeItemCaller") ||
            !Check(dynamic.hasButtonBoundsLayout, "dynamic.hasButtonBoundsLayout")) {
            std::fprintf(stderr,
                "DEBUG: draw=%d render=%d group=%d appId=%d shortcut=%d overlay=%d badge=%d (dyn=0x%X kn=0x%X) canAnim=%d close=%d layout=%d\n",
                dynamic.drawButton == known.drawButton,
                dynamic.render == known.render,
                dynamic.getGroup == known.getGroup,
                dynamic.getAppId == known.getAppId,
                dynamic.getShortcut == known.getShortcut,
                dynamic.overlayDraw == known.overlayDraw,
                dynamic.notificationBadgeCaller == known.notificationBadgeCaller,
                rvaOf(dynamic.notificationBadgeCaller), rvaOf(known.notificationBadgeCaller),
                dynamic.canAnimate == known.canAnimate,
                dynamic.closeItemCaller == known.closeItemCaller,
                dynamic.hasButtonBoundsLayout);
            return 1;
        }

        // Negative test: mismatched GUID is rejected.
        TDock::ExplorerSymbolMap badGuid = map;
        badGuid.pdb.Data1 ^= 1;
        TDock::ResolvedExplorerMethods rejected{};
        if (!Check(!TDock::ResolveExplorerFromSymbolMap(image.data(), badGuid, preferredBase, rejected),
                   "reject mismatched PDB GUID")) {
            return 1;
        }

        // Negative test: mid-function drawButtonRva is rejected by .pdata check.
        TDock::ExplorerSymbolMap badDraw = map;
        badDraw.drawButtonRva += 4;
        if (!Check(!TDock::ResolveExplorerFromSymbolMap(image.data(), badDraw, preferredBase, rejected),
                   "reject non-entry drawButtonRva")) {
            return 1;
        }

        // Graceful degradation: missing _GetStatesFromRenderInfo disables layout mutations safely.
        TDock::ExplorerSymbolMap noStates = map;
        noStates.getStatesRva = 0;
        TDock::ResolvedExplorerMethods degraded{};
        if (!Check(TDock::ResolveExplorerFromSymbolMap(image.data(), noStates, preferredBase, degraded) &&
                   degraded.drawButton == known.drawButton && !degraded.hasButtonBoundsLayout,
                   "graceful fallback when BUTTONRENDERINFO layout cannot be verified")) {
            return 1;
        }

        // Graceful degradation: wrong vtable skips HD artwork hooks safely.
        TDock::ExplorerSymbolMap badVtable = map;
        badVtable.taskButtonVtableRva += 8;
        TDock::ResolvedExplorerMethods noArt{};
        if (!Check(TDock::ResolveExplorerFromSymbolMap(image.data(), badVtable, preferredBase, noArt) &&
                   noArt.drawButton == known.drawButton && !noArt.render && !noArt.getGroup,
                   "graceful fallback on mismatched vtable")) {
            return 1;
        }
    } else {
        std::printf("INFO: Current explorer.exe is not in the built-in known table; identity read verified.\n");
    }

    return 0;
}
