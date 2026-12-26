#pragma once

#include <windows.h>
#include <guiddef.h>
#include <cstdint>
#include <string>

namespace TDockWin11 {

// {031E208E-E1EB-43F6-803F-9FB2105580D7}
inline constexpr CLSID kTapClsid = {
    0x031e208e, 0xe1eb, 0x43f6, {0x80, 0x3f, 0x9f, 0xb2, 0x10, 0x55, 0x80, 0xd7}
};

inline constexpr wchar_t kControlMessageName[] = L"TDock.Win11.Control.v5";
inline constexpr wchar_t kControllerMutexName[] = L"Local\\TDock.Controller.v1";
inline constexpr wchar_t kControlWindowPrefix[] = L"TDock.Win11.Control.v5.Window.";
inline constexpr wchar_t kControlWindowClass[] = L"TDockWin11ControlClass_v5";
inline constexpr wchar_t kFlightWindowClass[] = L"TDockWin11FlightClass_v5";

// Read-only metadata on the attached HD sprite. x/y = source pixels, z = sharpened.
inline constexpr wchar_t kArtworkProperty[] = L"TDockR5Art";

inline constexpr WPARAM kCmdQuery = 2;
inline constexpr WPARAM kCmdDisable = 3;
inline constexpr WPARAM kCmdConfigure = 4;
inline constexpr WPARAM kCmdHealth = 5;
inline constexpr WPARAM kCmdReadBounce = 6;

inline constexpr LPARAM kFlagAnimate = 0x01;
inline constexpr LPARAM kFlagTransparentHover = 0x02;
inline constexpr LPARAM kFlagHd = 0x04;

inline constexpr LPARAM Configuration(bool animate, bool transparent, int durationMs, bool hd = true) {
    return (animate ? kFlagAnimate : 0) | (transparent ? kFlagTransparentHover : 0) |
           (hd ? kFlagHd : 0) | (static_cast<LPARAM>(static_cast<uint32_t>(durationMs)) << 8);
}

inline constexpr int UnpackDurationMs(LPARAM param) {
    return static_cast<int>((static_cast<uint64_t>(param) >> 8) & 0xFFFFu);
}

inline constexpr LRESULT kBackendVersion = 0x54441105;
inline constexpr LRESULT kActive = 0x54440001;
inline constexpr LRESULT kStopped = 0x54440002;
inline constexpr LRESULT kUnsupported = 0x54440003;
inline constexpr LRESULT kFailed = 0x54440004;
inline constexpr LRESULT kNeedsRediscovery = 0x54440008;

inline constexpr LRESULT kHealthStopped = 0x54442000;
inline constexpr LRESULT kHealthOk = 0x54442001;
inline constexpr LRESULT kHealthNeedsRediscovery = 0x54442002;

inline std::wstring ControlWindowTitle(DWORD explorerPid) {
    return std::wstring(kControlWindowPrefix) + std::to_wstring(explorerPid);
}

}  // namespace TDockWin11
