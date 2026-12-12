#pragma once

#include <windows.h>
#include <cstdint>

namespace TDock {

constexpr wchar_t kSymbolMappingName[] = L"Local\\TDock.ExplorerSymbols.v1";
constexpr uint32_t kSymbolMappingMagic = 0x4D595354;  // "TSYM"
constexpr uint32_t kSymbolMappingVersion = 1;

struct ExplorerIdentity {
    GUID pdb{};
    DWORD age = 0;
    DWORD imageSize = 0;
    DWORD timeDateStamp = 0;
};

// Shared binary layout between TDock.exe (ExplorerSymbols.cs) and TDockNative.dll.
struct ExplorerSymbolMap {
    uint32_t magic = 0;
    uint32_t version = 0;
    GUID pdb{};
    uint32_t age = 0;
    uint32_t imageSize = 0;
    uint32_t timeDateStamp = 0;
    uint32_t drawButtonRva = 0;
    uint32_t renderRva = 0;
    uint32_t getGroupRva = 0;
    uint32_t getAppIdRva = 0;
    uint32_t getShortcutRva = 0;
    uint32_t taskButtonVtableRva = 0;
    uint32_t taskGroupVtableRva = 0;
    uint32_t overlayDrawRva = 0;
    uint32_t getStatesRva = 0;
    uint32_t canAnimateRva = 0;
    uint32_t removeTaskItemRva = 0;
    uint32_t reserved = 0;
};
static_assert(sizeof(ExplorerSymbolMap) == 84);

struct ResolvedExplorerMethods {
    void* drawButton = nullptr;
    void* render = nullptr;
    void* getGroup = nullptr;
    void* getAppId = nullptr;
    void* getShortcut = nullptr;
    void* overlayDraw = nullptr;
    const void* notificationBadgeCaller = nullptr;
    void* canAnimate = nullptr;
    const void* closeItemCaller = nullptr;
    bool hasButtonBoundsLayout = false;
    bool fromKnownBuild = false;
};

bool ReadExplorerIdentity(const void* module, ExplorerIdentity& identity);
bool HasKnownExplorerBuild(const GUID& pdb, DWORD age, DWORD imageSize);
bool ResolveKnownExplorer(void* module, ResolvedExplorerMethods& out,
                          uint64_t pointerBase = 0);
bool ResolveExplorerFromSymbolMap(void* module, const ExplorerSymbolMap& map,
                                  uint64_t pointerBase, ResolvedExplorerMethods& out);
bool ResolveExplorerMethods(void* module, ResolvedExplorerMethods& out);

}  // namespace TDock
