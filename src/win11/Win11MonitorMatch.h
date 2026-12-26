#pragma once

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace TDockWin11 {

struct TrayCandidate {
    HWND hwnd = nullptr;
    int width = 0;
    int height = 0;
    bool primary = false;
};

// Resolve the exact tray HWND for a TaskbarFrame:
// 1. Prefer an exact bound HWND obtained from DesktopWindowXamlSource::IDesktopWindowXamlSourceNative.
// 2. Otherwise pick an unclaimed candidate matching the expected pixel dimensions (handles same-resolution
//    multi-monitor setups without assigning two TaskbarInstances to the primary tray).
// 3. Fall back to any unclaimed candidate, then any size-matched candidate, then primary.
inline HWND SelectTrayWindow(HWND boundTray, bool boundValid, int expectedW, int expectedH,
                             const std::vector<TrayCandidate>& candidates,
                             const std::vector<HWND>& claimed) {
    if (boundTray && boundValid) return boundTray;

    auto isClaimed = [&](HWND h) {
        return std::find(claimed.begin(), claimed.end(), h) != claimed.end();
    };
    auto sizeMatches = [&](const TrayCandidate& c) {
        return expectedW > 0 && expectedH > 0 &&
               std::abs(c.width - expectedW) <= 4 &&
               std::abs(c.height - expectedH) <= 4;
    };

    for (const auto& c : candidates) {
        if (c.hwnd && !isClaimed(c.hwnd) && sizeMatches(c)) return c.hwnd;
    }
    for (const auto& c : candidates) {
        if (c.hwnd && !isClaimed(c.hwnd)) return c.hwnd;
    }
    for (const auto& c : candidates) {
        if (c.hwnd && sizeMatches(c)) return c.hwnd;
    }
    for (const auto& c : candidates) {
        if (c.hwnd && c.primary) return c.hwnd;
    }
    return candidates.empty() ? nullptr : candidates.front().hwnd;
}

// Walk the VisualTree parent-handle chain from a TaskbarFrame handle up to its hosting
// DesktopWindowXamlSource handle to recover the exact tray HWND.
inline HWND ResolveTrayFromHandleChain(uint64_t frameHandle,
                                       const std::unordered_map<uint64_t, uint64_t>& parentOf,
                                       const std::unordered_map<uint64_t, HWND>& sourceTrayByHandle,
                                       int maxDepth = 24) {
    uint64_t cur = frameHandle;
    for (int depth = 0; depth < maxDepth; ++depth) {
        auto hit = sourceTrayByHandle.find(cur);
        if (hit != sourceTrayByHandle.end() && hit->second) return hit->second;
        auto parent = parentOf.find(cur);
        if (parent == parentOf.end() || parent->second == 0 || parent->second == cur) break;
        cur = parent->second;
    }
    return nullptr;
}

// Decide whether the controller should trigger a short XAML rediscovery pass:
// - A previously attached TaskbarFrame unloaded or died (unloadedGen != lastDiscoveryGen)
// - A new visible tray HWND (e.g. hot-plugged secondary monitor) appeared since last discovery
// - Zero active taskbars remain while at least one visible tray HWND exists
inline bool NeedsTrayRediscovery(size_t activeTaskbarCount,
                                 uint64_t unloadedGen,
                                 uint64_t lastDiscoveryGen,
                                 const std::vector<HWND>& lastDiscoveredTrays,
                                 const std::vector<HWND>& currentVisibleTrays) {
    if (unloadedGen != lastDiscoveryGen) return true;
    if (activeTaskbarCount == 0 && !currentVisibleTrays.empty()) return true;
    for (HWND h : currentVisibleTrays) {
        if (std::find(lastDiscoveredTrays.begin(), lastDiscoveredTrays.end(), h) == lastDiscoveredTrays.end()) {
            return true;
        }
    }
    return false;
}

}  // namespace TDockWin11
