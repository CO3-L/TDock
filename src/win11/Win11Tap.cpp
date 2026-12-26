#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <ocidl.h>
#include <shcore.h>
#include <shlwapi.h>
#include <windows.ui.xaml.hosting.desktopwindowxamlsource.h>
#include <xamlom.h>

#include <winrt/base.h>
#include <winrt/Windows.Devices.Input.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Numerics.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Input.h>
#include <winrt/Windows.UI.Composition.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Automation.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Hosting.h>
#include <winrt/Windows.UI.Xaml.Input.h>
#include <winrt/Windows.UI.Xaml.Media.h>

#include "Win11ArtService.h"
#include "Win11ButtonTrack.h"
#include "Win11HoverMath.h"
#include "Win11MonitorMatch.h"
#include "Win11Protocol.h"
#include "Win11SurfaceDevice.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

using namespace winrt::Windows::Foundation;
using namespace winrt::Windows::Foundation::Numerics;
using namespace winrt::Windows::Storage::Streams;
using namespace winrt::Windows::System;
using namespace winrt::Windows::UI::Composition;
using namespace winrt::Windows::UI::Core;
using namespace winrt::Windows::UI::Xaml;
using namespace winrt::Windows::UI::Xaml::Automation;
using namespace winrt::Windows::UI::Xaml::Controls;
using namespace winrt::Windows::UI::Xaml::Hosting;
using namespace winrt::Windows::UI::Xaml::Input;
using namespace winrt::Windows::UI::Xaml::Media;

std::atomic<long> g_dllRefCount{0};

UINT ControlMessage() {
    static const UINT msg = RegisterWindowMessageW(TDockWin11::kControlMessageName);
    return msg;
}

double NowMs() { return TDockWin11::BounceClockMs(); }

// Owned by the taskbar UI thread, including the message-only reader. The
// compositor callback publishes just a timestamp on its own flight object.
TDockWin11::BounceHistory g_bounces;

void DebugLog(const wchar_t* msg) {
    OutputDebugStringW(msg);
    OutputDebugStringW(L"\n");
}

bool IsClass(HWND hwnd, PCWSTR expected) {
    wchar_t buf[64]{};
    return hwnd && GetClassNameW(hwnd, buf, ARRAYSIZE(buf)) && std::wcscmp(buf, expected) == 0;
}

bool IsOwnTrayWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    DWORD pid = 0;
    if (!GetWindowThreadProcessId(hwnd, &pid) || pid != GetCurrentProcessId()) return false;
    return IsClass(hwnd, L"Shell_TrayWnd") || IsClass(hwnd, L"Shell_SecondaryTrayWnd");
}

std::vector<TDockWin11::TrayCandidate> EnumOwnTrayCandidates() {
    std::vector<TDockWin11::TrayCandidate> result;
    const DWORD selfPid = GetCurrentProcessId();
    auto add = [&](HWND hwnd, bool primary) {
        if (!hwnd || !IsWindow(hwnd)) return;
        DWORD pid = 0;
        if (!GetWindowThreadProcessId(hwnd, &pid) || pid != selfPid) return;
        RECT r{};
        if (!GetWindowRect(hwnd, &r)) return;
        result.push_back({hwnd, r.right - r.left, r.bottom - r.top, primary});
    };
    add(FindWindowW(L"Shell_TrayWnd", nullptr), true);
    HWND sec = nullptr;
    while ((sec = FindWindowExW(nullptr, sec, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        add(sec, false);
    }
    return result;
}

std::vector<HWND> EnumVisibleOwnTrayHwnds() {
    std::vector<HWND> result;
    const DWORD selfPid = GetCurrentProcessId();
    auto add = [&](HWND hwnd) {
        if (!hwnd || !IsWindowVisible(hwnd)) return;
        DWORD pid = 0;
        if (!GetWindowThreadProcessId(hwnd, &pid) || pid != selfPid) return;
        result.push_back(hwnd);
    };
    add(FindWindowW(L"Shell_TrayWnd", nullptr));
    HWND sec = nullptr;
    while ((sec = FindWindowExW(nullptr, sec, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        add(sec);
    }
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}

bool IsTrayOnScreen(HWND trayHwnd, RECT& trayRect) {
    if (!trayHwnd || !IsWindowVisible(trayHwnd) || !GetWindowRect(trayHwnd, &trayRect) || IsRectEmpty(&trayRect)) {
        return false;
    }
    HMONITOR mon = MonitorFromWindow(trayHwnd, MONITOR_DEFAULTTONULL);
    MONITORINFO info{sizeof(info)};
    if (!mon || !GetMonitorInfoW(mon, &info)) return false;
    return trayRect.top < info.rcMonitor.bottom - 2 && trayRect.bottom > info.rcMonitor.top + 2;
}

bool IsPreviewOrTaskbarWindow(HWND hit, HWND trayHwnd) {
    if (!hit) return false;
    HWND root = GetAncestor(hit, GA_ROOT);
    if (root == trayHwnd) return true;
    if (GetWindowThreadProcessId(root, nullptr) != GetCurrentThreadId()) return false;
    return IsClass(root, L"TaskListThumbnailWnd") ||
           IsClass(root, L"TaskListOverlayWnd") ||
           IsClass(root, L"Xaml_WindowedPopupClass");
}

bool IsControllerRunning() {
    HANDLE mutex = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, TDockWin11::kControllerMutexName);
    if (!mutex) return false;
    const DWORD wait = WaitForSingleObject(mutex, 0);
    if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) ReleaseMutex(mutex);
    CloseHandle(mutex);
    return wait == WAIT_TIMEOUT;
}

using TDockWin11::xaml::ButtonTrack;
using TDockWin11::xaml::FindDescendantByName;

struct DiscoveredFrame {
    winrt::weak_ref<FrameworkElement> frame;
    HWND boundTrayHwnd = nullptr;
};

struct TaskbarInstance {
    uint64_t id = 0;
    winrt::weak_ref<FrameworkElement> frame;
    winrt::weak_ref<FrameworkElement> repeater;
    winrt::weak_ref<XamlRoot> xamlRoot;
    HWND boundTrayHwnd = nullptr;
    HWND trayHwnd = nullptr;
    bool unloaded = false;

    PointerEventHandler movedHandler{nullptr};
    PointerEventHandler exitedHandler{nullptr};
    PointerEventHandler pressedHandler{nullptr};
    PointerEventHandler releasedHandler{nullptr};
    PointerEventHandler canceledHandler{nullptr};
    winrt::event_token layoutToken{};
    winrt::event_token unloadedToken{};
    winrt::event_token xamlRootChangedToken{};
    bool handlersAttached = false;
    bool layoutDirty = true;

    TDockWin11::HoverRamp ramp{};
    double cursorX = 0.0;
    double wakeAt = 0, lastHitCheck = 0, upObserved = 0;
    bool trayHit = false;
    double lastPollX = 0.0;
    double lastPollY = 0.0;
    RECT lastTrayRect{};
    double lastDpiScale = 1.0;

    TDockWin11::ClickPress press{};
    double lastMotionAt = 0.0;
    bool trayVisible = false;
    bool lightTheme = false;
    bool lightThemeInitialized = false;
    double frameWidth = 0, frameHeight = 0;
    double lastLayoutRefreshAt = 0;
    int lastRepeaterChildren = -1;
    uint64_t layoutPasses = 0;

    // Destroy tracks (and release their layer leases) before the pool.
    std::array<TDockWin11::ClickLayer, TDockWin11::kMaxBounces> layers;
    CompositionEffectFactory crossFadeFactory{nullptr};
    bool layersPrepared = false;
    int layerCount = 0;
    std::unordered_map<void*, ButtonTrack> buttons;
    std::vector<void*> orderedButtons;
    std::vector<TDockWin11::ButtonBounds> orderedBounds;
    double spanLeft = 0.0;
    double spanRight = 0.0;

    double CurrentDpiScale() const {
        if (auto f = frame.get()) {
            if (auto root = f.XamlRoot()) {
                const double s = root.RasterizationScale();
                if (s > 0.0) return s;
            }
        }
        return lastDpiScale > 0.0 ? lastDpiScale : 1.0;
    }

    bool IsAlive() const {
        if (unloaded) return false;
        auto f = frame.get();
        if (!f || !f.IsLoaded()) return false;
        if (trayHwnd && !IsWindow(trayHwnd)) return false;
        return true;
    }

    void MatchTrayHwnd(const std::vector<HWND>& claimedTrays) {
        auto f = frame.get();
        if (!f) return;
        const HWND prevTray = trayHwnd;
        const double scale = CurrentDpiScale();
        const int expectedW = static_cast<int>(std::lround(f.ActualWidth() * scale));
        const int expectedH = static_cast<int>(std::lround(f.ActualHeight() * scale));

        const bool boundValid = boundTrayHwnd && IsOwnTrayWindow(boundTrayHwnd);
        const auto candidates = boundValid ? std::vector<TDockWin11::TrayCandidate>{} : EnumOwnTrayCandidates();
        trayHwnd = TDockWin11::SelectTrayWindow(boundTrayHwnd, boundValid, expectedW, expectedH,
                                                candidates, claimedTrays);
        if (trayHwnd != prevTray) layersPrepared = false;
    }

    void ClearButtons() {
        crossFadeFactory = nullptr;
        for (auto& [_, track] : buttons) {
            track.Detach();
        }
        buttons.clear();
        for (auto& layer : layers) layer.Close();
        layersPrepared = false;
        layerCount = 0;
        orderedButtons.clear();
        orderedBounds.clear();
        press = {};
        ramp.Reset();
        upObserved = wakeAt = lastHitCheck = 0;
        trayHit = false;
        lightThemeInitialized = false;
        spanLeft = spanRight = 0;
        lastLayoutRefreshAt = 0;
        lastRepeaterChildren = -1;
        layoutDirty = true;
    }

    void RefreshButtons(const std::vector<HWND>& claimedTrays) {
        auto f = frame.get();
        if (!f || !f.IsLoaded()) {
            ClearButtons();
            return;
        }
        auto rep = repeater.get();
        if (!rep || !rep.IsLoaded()) {
            rep = FindDescendantByName(f, L"TaskbarFrameRepeater", 4);
            if (!rep) {
                ClearButtons();
                return;
            }
            repeater = winrt::make_weak(rep);
        }

        const double dpi = CurrentDpiScale();
        if (std::abs(lastDpiScale - dpi) > 0.01 || frameWidth != f.ActualWidth() ||
            frameHeight != f.ActualHeight() || !IsWindow(trayHwnd)) {
            MatchTrayHwnd(claimedTrays);
            press = {};
        }
        frameWidth = f.ActualWidth();
        frameHeight = f.ActualHeight();
        lastDpiScale = dpi;
        ++layoutPasses;
        orderedButtons.clear();
        orderedBounds.clear();
        spanLeft = frameWidth;
        spanRight = 0;

        const int count = VisualTreeHelper::GetChildrenCount(rep);
        lastRepeaterChildren = count;
        for (int i = 0; i < count; ++i) {
            try {
                auto child = VisualTreeHelper::GetChild(rep, i);
                auto fe = child ? child.try_as<FrameworkElement>() : nullptr;
                if (!fe || fe.Visibility() != Visibility::Visible) continue;
                const auto cls = winrt::get_class_name(fe);
                const bool isStart = cls == L"Taskbar.ExperienceToggleButton" &&
                                     (fe.Name() == L"LaunchListButton" || fe.Name() == L"StartButton");
                if (!isStart && cls != L"Taskbar.TaskListButton") continue;

                const auto pos = fe.TransformToVisual(f).TransformPoint({0.0f, 0.0f});
                const TDockWin11::ButtonBounds bounds{pos.X, pos.Y, fe.ActualWidth(), fe.ActualHeight()};
                if (!bounds.VisibleIn(frameWidth, frameHeight) || (isStart && bounds.width > 64)) continue;

                void* key = winrt::get_abi(fe);
                auto& track = buttons[key];
                const bool resolved = track.ResolveParts(fe, isStart, dpi);
                if (!resolved) continue;
                track.bounds = bounds;
                track.lastLayout = layoutPasses;
                orderedButtons.push_back(key);
                orderedBounds.push_back(bounds);
                spanLeft = std::min(spanLeft, bounds.left);
                spanRight = std::max(spanRight, bounds.left + bounds.width);
            } catch (...) {
                // A template can disappear between LayoutUpdated and Rendering.
            }
        }
        if (orderedButtons.empty()) spanLeft = 0;
        for (auto it = buttons.begin(); it != buttons.end();) {
            if (it->second.lastLayout != layoutPasses) {
                it->second.Detach();
                it = buttons.erase(it);
            } else {
                ++it;
            }
        }
        layoutDirty = false;
        lastLayoutRefreshAt = NowMs();
    }

    ButtonTrack* HitTest(double x, double y) {
        if (x < 0 || x >= frameWidth || y < 0 || y >= frameHeight || x < spanLeft || x >= spanRight)
            return nullptr;
        for (auto& [_, track] : buttons) {
            if (track.bounds.Contains(x, y)) return &track;
        }
        return nullptr;
    }

    bool HoverRowContains(double x, double y) const {
        return TDockWin11::IsHoveringButtonRow(x, y, frameWidth, frameHeight, orderedBounds);
    }

    int BounceCount() const {
        return static_cast<int>(std::count_if(buttons.begin(), buttons.end(),
            [](const auto& entry) { return entry.second.bounce.has_value(); }));
    }

    void BeginClick(ButtonTrack& track, double now, int duration) {
        const bool wasActive = track.bounce.has_value();
        if (!wasActive && BounceCount() >= TDockWin11::kMaxBounces) return;
        auto& jump = wasActive ? *track.bounce : track.bounce.emplace();
        const double liveLift = wasActive ? jump.LiftForRepeat(now) : 0.0;
        if (wasActive) jump.Finish(now, TDockWin11::BounceResult::Restarted);
        jump.history = &g_bounces;
        jump.record = g_bounces.Begin(track.id, now, duration);
        g_bounces.Find(jump.record)->startLift = liveLift;
        jump.seenFrame = false;
        jump.firstFrameAt = 0;
        jump.startLift = liveLift;
        jump.currentLift = liveLift;
        jump.landingAt = jump.settleAt = 0;
        jump.started = jump.limited = false;
        // Preserve takeoff pose across mid-air repeats so the flight window never resizes mid-jump.
        if (!wasActive || !jump.layer) jump.takeoff = track.applied;
        jump.pickedAt = now;
        jump.durationMs = duration;
        jump.dpi = lastDpiScale;
    }

    void PrepareLayers() {
        if (layersPrepared && (!trayHwnd || (layerCount > 0 && layers[0].Owner() == trayHwnd))) return;
        try {
            auto f = frame.get();
            if (!f) return;
            auto compositor = ElementCompositionPreview::GetElementVisual(f).Compositor();
            int count = 0;
            for (auto& layer : layers) {
                if (layer.Busy()) {
                    ++count;
                    continue;
                }
                if (!layer.Prepare(compositor, trayHwnd)) break;
                ++count;
            }
            layerCount = count;
            layersPrepared = count > 0;
        } catch (...) {}
    }

    TDockWin11::FlightGeometry Geometry(const ButtonTrack& track) const {
        const auto& jump = *track.bounce;
        const auto& b = track.bounds;
        return TDockWin11::FlightGeometry::At(lastTrayRect, b.left + track.baseIconBtnX + track.cachedIconW * 0.5,
            b.top + track.baseIconBtnY + track.cachedIconH, track.cachedIconW, track.cachedIconH, jump.takeoff, jump.dpi);
    }

    void StartClick(ButtonTrack& track, const TDockWin11::FlightGeometry& g) {
        auto& jump = *track.bounce;
        if (jump.started) return;
        jump.started = true;
        // A running HD flight keeps its own pixels until landing. On a new
        // release, re-evaluate the source in case Explorer changed the icon.
        if (!jump.layer || (jump.source != TDockWin11::FlightSource::Native && !track.CanUseHd())) {
            auto brush = track.FlightBrush(true);
            jump.source = !brush ? TDockWin11::FlightSource::None
                : brush == track.hdFlightBrush ? TDockWin11::FlightSource::Hd
                : brush == track.flightEffect ? TDockWin11::FlightSource::Mixed
                : TDockWin11::FlightSource::Native;
            if (jump.layer && !jump.layer->ReplaceBrush(brush)) jump.layer.reset();
            if (!jump.layer) {
                for (auto& layer : layers) {
                    if (layer.Available() && layer.Bind(brush)) {
                        jump.layer.reset(&layer);
                        break;
                    }
                }
            }
        }
        if (!(jump.layer && jump.layer->Animate(g, jump.durationMs, jump.startLift) &&
              jump.layer->Position(g.bounds, true) && track.TakeFlight())) {
            jump.layer.reset();
            jump.limited = true;
        }
        jump.startedAt = NowMs();
        if (auto* row = g_bounces.Find(jump.record)) {
            row->submitted = jump.startedAt - jump.pickedAt;
            row->source = jump.layer ? jump.source : TDockWin11::FlightSource::None;
        }
    }

    void TryQueuedStart(uint64_t buttonId, uint64_t record) {
        if (layoutDirty || press.dragging || !trayVisible || !record) return;
        for (auto& [_, track] : buttons) {
            if (track.id != buttonId || !track.bounce || track.bounce->record != record ||
                track.bounce->started) continue;
            RECT tray{};
            if (!IsTrayOnScreen(trayHwnd, tray) || !EqualRect(&tray, &lastTrayRect) ||
                std::abs(track.bounce->dpi - lastDpiScale) > 0.01) return;
            StartClick(track, Geometry(track));
            return;
        }
    }

    double AdvanceClick(ButtonTrack& track, double now, TDockWin11::IconPose& pose) {
        auto& jump = *track.bounce;
        if (!trayVisible || press.dragging || std::abs(lastDpiScale - jump.dpi) > 0.01) {
            track.CancelBounce();
            return 0;
        }
        auto* row = g_bounces.Find(jump.record);
        if (row) row->Frame(now);
        if (!jump.seenFrame) {
            jump.firstFrameAt = now;
            jump.seenFrame = true;
        }
        const auto g = Geometry(track);
        if (!jump.started) StartClick(track, g);

        const double elapsed = std::max(0.0, now - jump.startedAt);
        const auto sample = TDockWin11::SampleClick(elapsed, jump.durationMs);
        if (sample.airborne) {
            pose = jump.takeoff;
            if (jump.layer && !jump.layer->Position(g.bounds)) {
                jump.layer.reset();
                jump.limited = true;
            }
            const double bottom = track.bounds.top + track.baseIconBtnY + track.cachedIconH;
            const double room = std::max(0.0, bottom - track.cachedIconH * pose.scale);
            const double peak = jump.limited ? std::min(room, TDockWin11::kClickHeightDip) : TDockWin11::kClickHeightDip;
            jump.currentLift = TDockWin11::FlightLift(elapsed, jump.durationMs, jump.startLift, peak);
            return jump.currentLift;
        }

        jump.currentLift = 0;
        if (jump.layer) {
            if (!jump.landingAt) {
                const bool watching = jump.layer->Watching();
                const double completedAt = jump.layer->CompletedAt();
                const bool complete = completedAt > 0;
                const double commitDelay = (jump.firstFrameAt > jump.startedAt)
                    ? (jump.firstFrameAt - jump.startedAt) : 0.0;
                if (TDockWin11::WaitForFlight(elapsed, jump.durationMs, watching, complete, commitDelay)) {
                    pose = jump.takeoff;
                    return 0;
                }
                if (row) {
                    row->signal = complete ? TDockWin11::LandingSignal::Completed :
                        watching ? TDockWin11::LandingSignal::Timeout : TDockWin11::LandingSignal::Clock;
                    if (complete) row->ready = completedAt - jump.pickedAt;
                }
                // Hide the flight sprite atomically in the SAME Compositor frame that restores
                // the in-bar icon AND immediately starts the smooth settle blend (zero pause!).
                jump.landingAt = now;
                jump.settleAt = now;
                jump.layer->HideVisual();
            } else {
                // One frame after HideVisual(), DWM has cleared the sprite; now SW_HIDE the popup.
                jump.layer.reset();
            }
        } else if (!jump.landingAt && row) {
            row->signal = TDockWin11::LandingSignal::InBar;
        }
        const double blend = jump.settleAt ?
            TDockWin11::SettleProgress(now, jump.startedAt, jump.settleAt, jump.durationMs) : sample.settle;
        if (blend >= 1) {
            if (jump.layer) jump.layer.reset();
            jump.Finish(now, TDockWin11::BounceResult::Done);
            track.bounce.reset();
            return 0;
        }
        pose = jump.takeoff.BlendTo(pose, blend);
        return 0;
    }

    bool PollCursor(double now) {
        RECT trayRect{};
        trayVisible = IsTrayOnScreen(trayHwnd, trayRect);
        POINT screen{};
        if (!trayVisible || !GetCursorPos(&screen)) {
            press = {};
            trayHit = false;
            return ramp.SetInside(false, now);
        }
        lastTrayRect = trayRect;
        lastPollX = (screen.x - trayRect.left) / lastDpiScale;
        lastPollY = (screen.y - trayRect.top) / lastDpiScale;
        if (press.buttonId) {
            if (GetAsyncKeyState(VK_LBUTTON) & 0x8000) {
                press.Move(lastPollX, lastPollY);
                upObserved = 0;
            } else if (!upObserved) {
                upObserved = now;
            } else if (now - upObserved > 120) {
                press = {};
                upObserved = 0;
            }
        }
        if (press.dragging || !HoverRowContains(lastPollX, lastPollY)) {
            trayHit = false;
            return ramp.SetInside(false, now);
        }
        if (!trayHit || now - lastHitCheck >= 80) {
            const HWND hit = WindowFromPoint(screen);
            trayHit = IsPreviewOrTaskbarWindow(hit, trayHwnd) ||
                std::any_of(layers.begin(), layers.end(), [hit](const auto& slot) { return slot.Owns(hit); });
            lastHitCheck = now;
        }
        if (!trayHit) return ramp.SetInside(false, now);
        const bool moved = std::abs(lastPollX - cursorX) > 0.01;
        cursorX = lastPollX;
        const double enterAt = wakeAt > 0 ? std::clamp(wakeAt, now - 20.0, now) : now;
        const bool changed = ramp.SetInside(true, enterAt) || moved;
        if (changed) lastMotionAt = now;
        return changed;
    }

    bool StepFrame(double now, bool transparentHover, const std::vector<HWND>& claimedTrays) {
        if (!frame.get()) {
            ClearButtons();
            return false;
        }
        // Coalesce noisy Explorer LayoutUpdated ticks during active animation (>= 80ms),
        // but refresh IMMEDIATELY if ItemsRepeater child count changed (app opened/closed).
        if (layoutDirty) {
            bool countChanged = orderedButtons.empty();
            if (!countChanged) {
                if (auto rep = repeater.get(); rep && rep.IsLoaded()) {
                    try {
                        countChanged = VisualTreeHelper::GetChildrenCount(rep) != lastRepeaterChildren;
                    } catch (...) {
                        countChanged = true;
                    }
                } else {
                    countChanged = true;
                }
            }
            if (countChanged || now - lastLayoutRefreshAt >= 80.0) {
                RefreshButtons(claimedTrays);
            }
        }
        PollCursor(now);
        wakeAt = 0;
        const double intensity = ramp.Advance(now);

        bool bouncing = false, following = false, backplateHolding = false;
        for (void* key : orderedButtons) {
            auto it = buttons.find(key);
            if (it == buttons.end()) continue;
            auto& track = it->second;
            const auto& b = track.bounds;

            const bool isHovered = ramp.cursorInside && b.Contains(cursorX, lastPollY);
            const bool suppressThis = transparentHover &&
                (isHovered || press.buttonId == track.id || track.bounce.has_value());
            if (suppressThis) {
                track.SetBackplatesSuppressed(true);
                track.backplateSuppressUntil = now + 220.0;
            } else if (track.HasSuppressedBackplates()) {
                if (!transparentHover || now >= track.backplateSuppressUntil) {
                    track.SetBackplatesSuppressed(false);
                    track.backplateSuppressUntil = 0.0;
                } else {
                    backplateHolding = true;
                }
            }

            const double peakScale = TDockWin11::PeakAlignedScale(track.cachedIconW, track.baseIconBtnY, lastDpiScale);
            const auto hover = TDockWin11::ComputeIconHover(b.left, track.baseIconBtnX, track.baseIconBtnY,
                track.cachedIconW, track.cachedIconH, cursorX, 1.0, b.width, peakScale);
            TDockWin11::IconPose pose{};
            if (ramp.cursorInside || intensity > 0) {
                auto wave = track.motion.Follow({hover.scale, hover.shiftX}, now);
                pose = TDockWin11::IconPose{}.BlendTo(wave, intensity);
                following |= track.motion.moving;
            } else {
                track.motion = {};
            }
            const double lift = track.bounce ? AdvanceClick(track, now, pose) : 0;
            if (track.bounce && track.bounce->layer && !track.bounce->landingAt) {
                bouncing = true;
                continue;
            }
            if (track.bounce || pose.scale > 1.0002 || std::abs(pose.shiftX) > 0.005) {
                if (track.ApplyTransform(pose, lift) && track.bounce && track.bounce->landingAt &&
                    track.bounce->layer) {
                    // Handoff time is submission of the in-bar pose, not a DWM scanout timestamp.
                    if (auto* row = g_bounces.Find(track.bounce->record)) row->returned = NowMs() - row->released;
                }
            } else if (track.matrixWritten || track.transferred) {
                track.Rest();
            }
            bouncing |= track.bounce.has_value();
        }
        return bouncing || following || backplateHolding || press.buttonId || ramp.IsTransitioning() ||
               (ramp.cursorInside && (now - lastMotionAt) < 50.0);
    }

    void RestoreAllBackplates() {
        for (auto& [_, track] : buttons) {
            track.SetBackplatesSuppressed(false);
            track.backplateSuppressUntil = 0.0;
        }
    }

    void DetachHandlers() {
        if (!handlersAttached) return;
        if (auto f = frame.get()) {
            try {
                if (movedHandler) f.RemoveHandler(UIElement::PointerMovedEvent(), winrt::box_value(movedHandler));
                if (exitedHandler) f.RemoveHandler(UIElement::PointerExitedEvent(), winrt::box_value(exitedHandler));
                if (pressedHandler) f.RemoveHandler(UIElement::PointerPressedEvent(), winrt::box_value(pressedHandler));
                if (releasedHandler) f.RemoveHandler(UIElement::PointerReleasedEvent(), winrt::box_value(releasedHandler));
                if (canceledHandler) f.RemoveHandler(UIElement::PointerCanceledEvent(), winrt::box_value(canceledHandler));
                if (layoutToken) f.LayoutUpdated(layoutToken);
                if (unloadedToken) f.Unloaded(unloadedToken);
            } catch (...) {}
        }
        if (auto root = xamlRoot.get()) {
            try {
                if (xamlRootChangedToken) root.Changed(xamlRootChangedToken);
            } catch (...) {}
        }
        movedHandler = nullptr;
        exitedHandler = nullptr;
        pressedHandler = nullptr;
        releasedHandler = nullptr;
        canceledHandler = nullptr;
        layoutToken = {};
        unloadedToken = {};
        xamlRootChangedToken = {};
        xamlRoot = nullptr;
        handlersAttached = false;
    }
};

class Win11HoverEngine {
public:
    static Win11HoverEngine& Instance() {
        static auto* instance = new Win11HoverEngine();
        return *instance;
    }

    void InitializeOnUiThread(std::vector<DiscoveredFrame> frames) {
        if (!m_dispatcherQueue) {
            m_dispatcherQueue = DispatcherQueue::GetForCurrentThread();
            TDockWin11::Win11ArtService::Instance().SetNotifyCallback([this, dq = m_dispatcherQueue]() {
                if (dq) dq.TryEnqueue(DispatcherQueuePriority::Low, [this]() {
                    if (m_enabled) PumpHdPipeline();
                });
            });
            m_surfaceDevice.SetDeviceReplacedCallback([this]() {
                if (m_attached && m_useHd) RedrawAllD2DSurfaces();
            });
        }
        RegisterFrames(std::move(frames));
        CreateControlWindow();
        StartTimers();
    }

    LRESULT HandleControlMessage(WPARAM cmd, LPARAM param) {
        if (cmd == TDockWin11::kCmdQuery) return TDockWin11::kBackendVersion;
        if (cmd == TDockWin11::kCmdReadBounce) return g_bounces.Read(static_cast<uint64_t>(param));
        if (cmd == TDockWin11::kCmdConfigure) {
            const bool animate = (param & TDockWin11::kFlagAnimate) != 0;
            const bool transparentHover = (param & TDockWin11::kFlagTransparentHover) != 0;
            const int duration = TDockWin11::UnpackDurationMs(param);
            if (!TDockWin11::IsClickDuration(duration)) return TDockWin11::kFailed;
            m_durationMs = duration;
            return Configure(animate, transparentHover, (param & TDockWin11::kFlagHd) != 0);
        }
        if (cmd == TDockWin11::kCmdDisable) {
            Disable();
            return TDockWin11::kStopped;
        }
        if (cmd == TDockWin11::kCmdHealth) {
            return CheckHealth();
        }
        return 0;
    }

private:
    Win11HoverEngine() = default;

    TaskbarInstance* FindTaskbar(uint64_t id) {
        for (auto& tb : m_taskbars) {
            if (tb->id == id) return tb.get();
        }
        return nullptr;
    }

    std::vector<HWND> ClaimedTraysExcept(uint64_t excludeId) const {
        std::vector<HWND> claimed;
        for (const auto& tb : m_taskbars) {
            if (tb->id != excludeId && tb->trayHwnd && IsWindow(tb->trayHwnd)) {
                claimed.push_back(tb->trayHwnd);
            }
        }
        return claimed;
    }

    bool PruneDeadTaskbars() {
        bool removed = false;
        for (auto it = m_taskbars.begin(); it != m_taskbars.end();) {
            if (!(*it)->IsAlive()) {
                (*it)->DetachHandlers();
                (*it)->ClearButtons();
                it = m_taskbars.erase(it);
                removed = true;
            } else {
                ++it;
            }
        }
        return removed;
    }

    void RegisterFrames(std::vector<DiscoveredFrame> frames) {
        PruneDeadTaskbars();
        m_lastDiscoveredTrays = EnumVisibleOwnTrayHwnds();
        m_lastDiscoveryUnloadedGen = m_unloadedGeneration;

        std::vector<HWND> claimed = ClaimedTraysExcept(0);
        bool addedAny = false;
        for (const auto& df : frames) {
            auto f = df.frame.get();
            if (!f || !f.IsLoaded()) continue;
            void* key = winrt::get_abi(f);

            TaskbarInstance* existing = nullptr;
            for (const auto& tb : m_taskbars) {
                auto ef = tb->frame.get();
                if (ef && winrt::get_abi(ef) == key) {
                    existing = tb.get();
                    break;
                }
            }
            if (existing) {
                if (df.boundTrayHwnd && IsOwnTrayWindow(df.boundTrayHwnd) &&
                    existing->boundTrayHwnd != df.boundTrayHwnd) {
                    existing->boundTrayHwnd = df.boundTrayHwnd;
                    existing->MatchTrayHwnd(ClaimedTraysExcept(existing->id));
                }
                continue;
            }

            auto inst = std::make_unique<TaskbarInstance>();
            inst->id = ++m_nextTaskbarId;
            inst->frame = df.frame;
            inst->boundTrayHwnd = df.boundTrayHwnd;
            inst->MatchTrayHwnd(claimed);
            if (inst->trayHwnd) claimed.push_back(inst->trayHwnd);

            if (m_enabled) {
                AttachFrameHandlers(*inst);
                inst->RefreshButtons(ClaimedTraysExcept(inst->id));
                inst->PrepareLayers();
            }
            m_taskbars.push_back(std::move(inst));
            addedAny = true;
        }
        if (m_enabled && addedAny && !m_renderingSubscribed) {
            PumpHdPipeline();
        }
    }

    LRESULT CheckHealth() {
        if (!m_enabled) return TDockWin11::kHealthStopped;
        if (PruneDeadTaskbars()) return TDockWin11::kHealthNeedsRediscovery;
        const auto currentTrays = EnumVisibleOwnTrayHwnds();
        if (TDockWin11::NeedsTrayRediscovery(m_taskbars.size(), m_unloadedGeneration,
                                             m_lastDiscoveryUnloadedGen, m_lastDiscoveredTrays, currentTrays)) {
            return TDockWin11::kHealthNeedsRediscovery;
        }
        return TDockWin11::kHealthOk;
    }

    LRESULT Configure(bool animate, bool transparentHover, bool hd) {
        PruneDeadTaskbars();
        if (!animate) {
            Pause();
            return TDockWin11::kStopped;
        }
        if (m_useHd && !hd) {
            for (auto& tb : m_taskbars) {
                for (auto& [_, track] : tb->buttons) track.ReleaseCompositeVisual();
                tb->layoutDirty = true;
            }
        }
        m_useHd = hd;
        m_transparentHover = transparentHover;
        if (m_taskbars.empty()) {
            return EnumVisibleOwnTrayHwnds().empty() ? TDockWin11::kUnsupported : TDockWin11::kNeedsRediscovery;
        }

        if (!m_enabled) {
            if (m_surfaceCleanupTimer) m_surfaceCleanupTimer.Stop();
            m_attached = m_enabled = true;
            for (auto& tb : m_taskbars) {
                AttachFrameHandlers(*tb);
                tb->RefreshButtons(ClaimedTraysExcept(tb->id));
                tb->PrepareLayers();
            }
            PumpHdPipeline();
            DebugLog(L"TDockWin11: hover and click animation enabled.");
        } else {
            for (auto& tb : m_taskbars) {
                if (!tb->handlersAttached) AttachFrameHandlers(*tb);
                if (!m_transparentHover) tb->RestoreAllBackplates();
            }
            if (!m_renderingSubscribed) PumpHdPipeline();
        }
        return TDockWin11::kActive;
    }

    void Pause() {
        if (!m_enabled) return;
        m_enabled = false;
        StopRendering();
        if (m_hoverWatchTimer) m_hoverWatchTimer.Stop();
        for (auto& tb : m_taskbars) {
            tb->ramp.Reset();
            tb->press = {};
            tb->trayHit = false;
            tb->upObserved = tb->wakeAt = tb->lastHitCheck = 0;
            for (auto& [_, track] : tb->buttons) {
                track.Pause();
                if (!track.hdReady && track.builtArtRevision) track.InvalidateArtwork();
            }
        }
    }

    void Disable() {
        m_attached = m_enabled = false;
        StopRendering();
        if (m_hoverWatchTimer) m_hoverWatchTimer.Stop();
        for (auto& tb : m_taskbars) {
            tb->DetachHandlers();
            tb->ClearButtons();
        }
        g_bounces = {};
        TDockWin11::Win11ArtService::Instance().Clear();
        // Defer releasing the D3D/D2D CompositionGraphicsDevice until after DWM presents
        // the restored native frame so disabling never blanks an active sprite.
        if (m_dispatcherQueue) {
            if (!m_surfaceCleanupTimer) {
                m_surfaceCleanupTimer = m_dispatcherQueue.CreateTimer();
                m_surfaceCleanupTimer.Interval(std::chrono::milliseconds(120));
                m_surfaceCleanupTimer.IsRepeating(false);
                m_surfaceCleanupTimer.Tick([this](auto const&, auto const&) {
                    if (!m_attached) m_surfaceDevice.Reset();
                });
            }
            m_surfaceCleanupTimer.Start();
        } else {
            m_surfaceDevice.Reset();
        }
        DebugLog(L"TDockWin11: disabled and all visuals restored.");
    }

    void RedrawAllD2DSurfaces() {
        for (auto& tb : m_taskbars) {
            for (auto& [_, track] : tb->buttons) {
                if (!track.hdDrawingSurface || !track.hdReady) continue;
                if (!m_surfaceDevice.RedrawRaster(track.hdDrawingSurface, track.hdRaster))
                    track.InvalidateArtwork();
            }
        }
    }

    struct ArtworkJob {
        uint64_t taskbar;
        void* button;
        uint64_t generation;
        int w, h, peakW, peakH;
        bool light, encodePng;
    };

    // Re-resolve the identities after every asynchronous boundary. A completion
    // during a sweep stays native until the next idle opportunity.
    ButtonTrack* IdleTrack(const ArtworkJob& job) {
        auto tb = FindTaskbar(job.taskbar);
        if (!tb || !m_enabled || !m_useHd || !tb->IsAlive()) return nullptr;
        auto it = tb->buttons.find(job.button);
        if (it == tb->buttons.end() || it->second.hdGen != job.generation) return nullptr;
        auto& track = it->second;
        if (track.bounce || track.matrixWritten || track.transferred || track.IsNativeFading() ||
            tb->ramp.cursorInside || tb->ramp.intensity > 0.0 || tb->press.buttonId ||
            tb->lightTheme != job.light) {
            track.builtArtRevision = 0;
            return nullptr;
        }
        return &track;
    }

    void PumpHdPipeline() {
        if (!m_enabled || !m_useHd || !m_dispatcherQueue || m_renderingSubscribed) return;
        const bool light = TDockWin11::SystemUsesLightTaskbarTheme();
        for (auto& tb : m_taskbars) {
            if (!tb->IsAlive() || tb->ramp.cursorInside || tb->ramp.intensity > 0.0 ||
                tb->BounceCount() || tb->press.buttonId) continue;
            if (tb->layoutDirty) tb->RefreshButtons(ClaimedTraysExcept(tb->id));
            if (tb->lightThemeInitialized && tb->lightTheme != light) {
                for (auto& [_, t] : tb->buttons) t.InvalidateArtwork();
            }
            tb->lightThemeInitialized = true;
            tb->lightTheme = light;
            const double dpi = tb->lastDpiScale;
            bool d2d = false;
            try {
                auto compositor = ElementCompositionPreview::GetElementVisual(tb->frame.get()).Compositor();
                if (!tb->crossFadeFactory)
                    tb->crossFadeFactory = TDockWin11::xaml::CreateCrossFadeFactory(compositor);
                d2d = m_surfaceDevice.EnsureReady(compositor);
            } catch (...) { continue; } // Unsupported effect: native hover and flight still work.
            for (void* key : tb->orderedButtons) {
                auto it = tb->buttons.find(key);
                if (it == tb->buttons.end()) continue;
                auto& t = it->second;
                if (t.isExperienceButton || t.hdReady || t.builtArtRevision || t.appId.empty() ||
                    !t.nativeSurfaceBrush || t.matrixWritten || t.IsNativeFading()) continue;
                bool loaded = false;
                auto art = TDockWin11::Win11ArtService::Instance().Request(t.appId, loaded);
                if (!loaded || !art || art->images.empty()) continue;
                auto ic = t.icon.get();
                if (!ic || !ic.IsLoaded()) continue;
                t.builtArtRevision = art->revision;
                ArtworkJob job{tb->id, key, t.hdGen,
                    static_cast<int>(std::lround(t.cachedIconW * dpi)),
                    static_cast<int>(std::lround(t.cachedIconH * dpi)),
                    TDockWin11::PeakPixelSize(t.cachedIconW, t.baseIconBtnY, dpi),
                    TDockWin11::PeakPixelSize(t.cachedIconH, t.baseIconBtnY, dpi),
                    light, !d2d};
                MatchHdIcon(job, std::move(art), ic, t.crossFadeBound, m_dispatcherQueue);
            }
        }
    }

    static bool IsRectEmptyInk(const TDockWin11::Raster& image) {
        RECT bounds = TDockWin11::detail::InkBounds(image);
        return IsRectEmpty(&bounds);
    }

    winrt::fire_and_forget MatchHdIcon(ArtworkJob job, std::shared_ptr<const TDockWin11::Artwork> art,
                                      FrameworkElement ic, bool parked, DispatcherQueue queue) {
        TDockWin11::Raster native;
        TDockWin11::ScreenPatch patch;
        try {
            if (!parked) {
                // The first capture is transparent and independent of desktop occlusion.
                Imaging::RenderTargetBitmap bitmap;
                co_await bitmap.RenderAsync(ic);
                auto bytes = co_await bitmap.GetPixelsAsync();
                native = TDockWin11::xaml::CapturedIcon(bitmap, bytes);
            } else if (auto image = ic.try_as<Image>()) {
                // A dynamic icon is already parked. Read a writable source
                // directly when possible, without ever moving the original back.
                if (auto bitmap = image.Source().try_as<Imaging::WriteableBitmap>()) {
                    const int w = bitmap.PixelWidth(), h = bitmap.PixelHeight();
                    auto bytes = bitmap.PixelBuffer();
                    if (w == job.w && h == job.h && bytes.Length() == w*h*sizeof(TDockWin11::Pixel)) {
                        native = {w, h, std::vector<TDockWin11::Pixel>(static_cast<size_t>(w)*h)};
                        std::memcpy(native.pixels.data(), bytes.data(), bytes.Length());
                    }
                }
            }
        } catch (...) {}
        try {
            if (!queue.HasThreadAccess()) co_return;
            ic = nullptr;
            auto* t = IdleTrack(job);
            if (!t) co_return;
            if (!native || native.width != job.w || native.height != job.h ||
                IsRectEmptyInk(native)) {
                native = {};
                auto* tb = FindTaskbar(job.taskbar);
                RECT tray{};
                if (IsTrayOnScreen(tb->trayHwnd, tray)) {
                    const auto dpi = tb->lastDpiScale;
                    LONG x = tray.left + std::lround((t->bounds.left + t->baseIconBtnX) * dpi);
                    LONG y = tray.top + std::lround((t->bounds.top + t->baseIconBtnY) * dpi);
                    TDockWin11::CaptureTaskbarIconPatch(tb->trayHwnd, {x,y,x+job.w,y+job.h}, patch);
                }
                // After Image.Source changes, never guess a replacement from
                // theme alone or from an occluded taskbar. Stay on live input.
                if (!patch && t->hdStale) {
                    t->builtArtRevision = 0;
                    co_return;
                }
            }
            co_await winrt::resume_background();
            TDockWin11::HdMatchResult match;
            if (native) {
                match = TDockWin11::BuildInkAlignedHdIcon(native, *art, job.peakW, job.peakH, job.encodePng, job.light);
            } else {
                match = TDockWin11::BuildScreenMatchedHdIcon(patch ? &patch : nullptr, job.light,
                    job.w, job.h, *art, job.peakW, job.peakH, job.encodePng);
            }
            if (!match.matched || !(co_await winrt::resume_foreground(queue, DispatcherQueuePriority::Low))) co_return;
            if (auto* current = IdleTrack(job)) UploadArtwork(job, *current, std::move(match));
        } catch (...) {}  // Missing or incompatible artwork leaves the live icon untouched.
    }

    void UploadArtwork(const ArtworkJob& job, ButtonTrack& track, TDockWin11::HdMatchResult match) {
        auto tb = FindTaskbar(job.taskbar);
        if (!tb || !tb->crossFadeFactory) return;
        const winrt::Windows::Foundation::Numerics::float3 artwork{
            float(match.sourceWidth), float(match.sourceHeight), match.sharpened ? 1.f : 0.f};
        if (match.raster && m_surfaceDevice.EnsureReady(tb->crossFadeFactory.Compositor())) {
            if (auto surface = m_surfaceDevice.UploadRaster(match.raster)) {
                if (track.BindCrossFade(tb->crossFadeFactory, surface, artwork)) {
                    track.hdDrawingSurface = surface;
                    track.hdRaster = std::move(match.raster);
                }
                return;
            }
        }
        if (match.pngBytes.empty() && !TDockWin11::EncodeRasterToPng(match.raster, match.pngBytes)) return;
        TDockWin11::detail::Com<IStream> memory(SHCreateMemStream(
            match.pngBytes.data(), static_cast<UINT>(match.pngBytes.size())));
        IRandomAccessStream stream{nullptr};
        if (!memory || FAILED(CreateRandomAccessStreamOverStream(memory.get(), BSOS_DEFAULT,
            winrt::guid_of<IRandomAccessStream>(), winrt::put_abi(stream)))) return;
        auto surface = LoadedImageSurface::StartLoadFromStream(stream);
        track.pendingSurface = surface;
        track.hdLoadToken = surface.LoadCompleted(
            [this, job, stream, artwork, queue = m_dispatcherQueue](LoadedImageSurface const& loaded,
                                                  LoadedImageSourceLoadCompletedEventArgs const& args) noexcept {
                try {
                    const bool success = args.Status() == LoadedImageSourceLoadStatus::Success;
                    queue.TryEnqueue([this, job, loaded, success, artwork]() noexcept {
                        try {
                            auto* bar = FindTaskbar(job.taskbar);
                            if (!bar) return;
                            auto it = bar->buttons.find(job.button);
                            if (it == bar->buttons.end() || it->second.hdGen != job.generation ||
                                it->second.pendingSurface != loaded) return;
                            it->second.ClearPendingLoad();
                            auto t = IdleTrack(job);
                            if (success && t && t->BindCrossFade(bar->crossFadeFactory, loaded, artwork)) {
                                t->hdDrawingSurface = nullptr;
                                t->hdRaster = {};
                            }
                        } catch (...) {}
                    });
                } catch (...) {}
            });
    }

    void AttachFrameHandlers(TaskbarInstance& tb) {
        if (tb.handlersAttached) return;
        auto f = tb.frame.get();
        if (!f) return;

        const uint64_t tbId = tb.id;
        tb.movedHandler = PointerEventHandler([this, tbId](auto const&, PointerRoutedEventArgs const& args) {
            if (!m_enabled) return;
            auto* inst = FindTaskbar(tbId);
            if (!inst) return;
            try {
                const auto p = args.GetCurrentPoint(inst->frame.get());
                const auto pt = p.Position();
                if (inst->press.buttonId && !inst->press.dragging &&
                    p.PointerId() == inst->press.pointerId && p.Properties().IsLeftButtonPressed()) {
                    inst->press.Move(pt.X, pt.Y);
                }
                // Suppress ONLY the hovered button's backplate right inside PointerMoved
                // (prevents 1-frame white hover box flash while preserving active pills at rest).
                if (m_transparentHover && !inst->press.dragging) {
                    if (auto* hovered = inst->HitTest(pt.X, pt.Y)) {
                        hovered->SetBackplatesSuppressed(true);
                        hovered->backplateSuppressUntil = NowMs() + 220.0;
                    }
                }
            } catch (...) {}
            if (!m_renderingSubscribed) {
                inst->wakeAt = NowMs();
                EnsureRendering();
            }
        });

        tb.exitedHandler = PointerEventHandler([this, tbId](auto const&, auto const&) {
            auto* inst = FindTaskbar(tbId);
            if (!inst) return;
            inst->trayHit = false;
            if (m_enabled && (inst->ramp.cursorInside || inst->ramp.intensity > 0)) EnsureRendering();
        });

        tb.pressedHandler = PointerEventHandler([this, tbId](auto const&, PointerRoutedEventArgs const& args) {
            if (!m_enabled) return;
            auto* inst = FindTaskbar(tbId);
            if (!inst) return;
            try {
                if (args.Pointer().PointerDeviceType() != winrt::Windows::Devices::Input::PointerDeviceType::Mouse)
                    return;
                auto point = args.GetCurrentPoint(inst->frame.get());
                if (point.Properties().PointerUpdateKind() != winrt::Windows::UI::Input::PointerUpdateKind::LeftButtonPressed)
                    return;
                if (inst->layoutDirty) inst->RefreshButtons(ClaimedTraysExcept(inst->id));
                inst->press = {};
                inst->upObserved = 0;
                auto pt = point.Position();
                auto* track = inst->HitTest(pt.X, pt.Y);
                if (!track) return;
                if (m_transparentHover) {
                    track->SetBackplatesSuppressed(true);
                    track->backplateSuppressUntil = NowMs() + 220.0;
                }
                const double scale = inst->lastDpiScale;
                const UINT dpi = static_cast<UINT>(std::lround(96.0 * scale));
                inst->press = {track->id, point.PointerId(), pt.X, pt.Y,
                    std::max(1, GetSystemMetricsForDpi(SM_CXDRAG, dpi)) / scale,
                    std::max(1, GetSystemMetricsForDpi(SM_CYDRAG, dpi)) / scale};
                EnsureRendering();
            } catch (...) { inst->press = {}; }
        });

        tb.releasedHandler = PointerEventHandler([this, tbId](auto const&, PointerRoutedEventArgs const& args) {
            auto* inst = FindTaskbar(tbId);
            if (!m_enabled || !inst || !inst->press.buttonId) return;
            try {
                auto point = args.GetCurrentPoint(inst->frame.get());
                if (inst->press.pointerId != point.PointerId() ||
                    point.Properties().PointerUpdateKind() != winrt::Windows::UI::Input::PointerUpdateKind::LeftButtonReleased)
                    return;
                if (inst->layoutDirty) inst->RefreshButtons(ClaimedTraysExcept(inst->id));
                inst->upObserved = 0;
                const auto pt = point.Position();
                auto* track = inst->HitTest(pt.X, pt.Y);
                if (m_transparentHover && track) {
                    track->SetBackplatesSuppressed(true);
                    track->backplateSuppressUntil = NowMs() + 220.0;
                }
                if (inst->press.Release(track ? track->id : 0, point.PointerId(), pt.X, pt.Y) && track) {
                    const double now = NowMs();
                    inst->BeginClick(*track, now, m_durationMs);
                    // Launch the DComp bounce IMMEDIATELY on PointerReleased (before Explorer's
                    // window-activation/launch work can stall the UI thread for 20-45ms!).
                    RECT tray{};
                    if (track->bounce && !inst->layoutDirty && IsTrayOnScreen(inst->trayHwnd, tray)) {
                        inst->lastTrayRect = tray;
                        inst->trayVisible = true;
                        inst->PrepareLayers();
                        inst->StartClick(*track, inst->Geometry(*track));
                    } else if (track->bounce && m_dispatcherQueue) {
                        m_dispatcherQueue.TryEnqueue(DispatcherQueuePriority::High,
                            [this, tbId, button = track->id, record = track->bounce->record]() {
                                if (!m_enabled) return;
                                try {
                                    if (auto* t = FindTaskbar(tbId)) t->TryQueuedStart(button, record);
                                } catch (...) {}
                            });
                    }
                }
                EnsureRendering();
            } catch (...) { inst->press = {}; }
        });

        tb.canceledHandler = PointerEventHandler([this, tbId](auto const&, PointerRoutedEventArgs const& args) {
            auto* inst = FindTaskbar(tbId);
            if (inst && inst->press.buttonId && inst->press.pointerId == args.Pointer().PointerId()) {
                inst->press = {};
                if (m_enabled) EnsureRendering();
            }
        });

        tb.handlersAttached = true;
        try {
            f.AddHandler(UIElement::PointerMovedEvent(), winrt::box_value(tb.movedHandler), true);
            f.AddHandler(UIElement::PointerExitedEvent(), winrt::box_value(tb.exitedHandler), true);
            f.AddHandler(UIElement::PointerPressedEvent(), winrt::box_value(tb.pressedHandler), true);
            f.AddHandler(UIElement::PointerReleasedEvent(), winrt::box_value(tb.releasedHandler), true);
            f.AddHandler(UIElement::PointerCanceledEvent(), winrt::box_value(tb.canceledHandler), true);
            tb.layoutToken = f.LayoutUpdated([this, tbId](auto const&, auto const&) {
                auto* inst = FindTaskbar(tbId);
                if (!inst) return;
                inst->layoutDirty = true;
                if (m_enabled && (inst->ramp.cursorInside || inst->ramp.intensity > 0.0)) EnsureRendering();
            });
            tb.unloadedToken = f.Unloaded([this, tbId](auto const&, auto const&) {
                if (auto* inst = FindTaskbar(tbId)) {
                    inst->unloaded = true;
                    inst->ClearButtons();
                    inst->DetachHandlers();
                }
                ++m_unloadedGeneration;
            });
            if (auto root = f.XamlRoot()) {
                tb.xamlRoot = winrt::make_weak(root);
                tb.xamlRootChangedToken = root.Changed([this, tbId](auto const&, auto const&) {
                    auto* inst = FindTaskbar(tbId);
                    if (!inst) return;
                    inst->layoutDirty = true;
                    if (!m_enabled) return;
                    if (inst->ramp.cursorInside || inst->ramp.intensity > 0.0) {
                        EnsureRendering();
                    } else if (m_dispatcherQueue) {
                        m_dispatcherQueue.TryEnqueue(DispatcherQueuePriority::Low, [this, tbId]() {
                            if (!m_enabled || m_renderingSubscribed) return;
                            if (auto* t = FindTaskbar(tbId); t && t->IsAlive() && t->layoutDirty) {
                                t->RefreshButtons(ClaimedTraysExcept(t->id));
                                PumpHdPipeline();
                            }
                        });
                    }
                });
            }
        } catch (...) {
            tb.DetachHandlers();
        }
    }

    void EnsureRendering() {
        if (m_renderingSubscribed) return;
        try {
            m_renderingToken = winrt::Windows::UI::Xaml::Media::CompositionTarget::Rendering(
                [this](auto const&, auto const&) { OnRenderFrame(); });
            m_renderingSubscribed = true;
        } catch (...) {}
    }

    void StopRendering() {
        if (!m_renderingSubscribed) return;
        try {
            winrt::Windows::UI::Xaml::Media::CompositionTarget::Rendering(m_renderingToken);
        } catch (...) {}
        m_renderingToken = {};
        m_renderingSubscribed = false;
    }

    void EnsureHoverWatch() {
        if (m_hoverWatchTimer && !m_hoverWatchTimer.IsRunning()) {
            m_hoverWatchTimer.Start();
        }
    }

    void OnRenderFrame() {
        if (!m_enabled) {
            StopRendering();
            return;
        }
        const double now = NowMs();
        bool keepRunning = false;
        bool anyHovered = false;
        for (auto& tb : m_taskbars) {
            if (!tb->IsAlive()) continue;
            try {
                keepRunning |= tb->StepFrame(now, m_transparentHover, ClaimedTraysExcept(tb->id));
                anyHovered |= tb->ramp.cursorInside || tb->ramp.intensity > 0.0;
            } catch (...) {
                tb->ClearButtons();
            }
        }
        if (!keepRunning) {
            StopRendering();
            if (anyHovered) EnsureHoverWatch();
            else PumpHdPipeline();
        }
        if (!anyHovered && m_hoverWatchTimer && m_hoverWatchTimer.IsRunning()) {
            m_hoverWatchTimer.Stop();
        }
    }

    void StartTimers() {
        if (!m_dispatcherQueue) return;
        if (!m_watchdogTimer) {
            m_watchdogTimer = m_dispatcherQueue.CreateTimer();
            m_watchdogTimer.Interval(std::chrono::seconds(1));
            m_watchdogTimer.IsRepeating(true);
            m_watchdogTimer.Tick([this](auto const&, auto const&) {
                if (!m_attached) return;
                if (!IsControllerRunning()) {
                    DebugLog(L"TDockWin11: controller mutex released; auto-restoring taskbar visuals.");
                    Disable();
                    return;
                }
                if (m_renderingSubscribed) return;
                PruneDeadTaskbars();
                if (!m_enabled) {
                    // Recycle or release stale button visuals even while animation is paused.
                    for (auto& tb : m_taskbars) {
                        if (tb->layoutDirty) tb->RefreshButtons(ClaimedTraysExcept(tb->id));
                    }
                    return;
                }
                bool anyHovered = false;
                for (auto& tb : m_taskbars) {
                    if (!tb->layersPrepared) tb->PrepareLayers();
                    if (tb->ramp.cursorInside || tb->ramp.intensity > 0.0) {
                        anyHovered = true;
                    } else {
                        if (tb->layoutDirty) tb->RefreshButtons(ClaimedTraysExcept(tb->id));
                        const double now = NowMs();
                        for (auto& [_, track] : tb->buttons) {
                            if (track.HasSuppressedBackplates() && now >= track.backplateSuppressUntil) {
                                track.SetBackplatesSuppressed(false);
                                track.backplateSuppressUntil = 0.0;
                            }
                        }
                    }
                }
                if (!anyHovered) PumpHdPipeline();
            });
            m_watchdogTimer.Start();
        }
        if (!m_hoverWatchTimer) {
            m_hoverWatchTimer = m_dispatcherQueue.CreateTimer();
            m_hoverWatchTimer.Interval(std::chrono::milliseconds(50));
            m_hoverWatchTimer.IsRepeating(true);
            m_hoverWatchTimer.Tick([this](auto const&, auto const&) {
                if (!m_enabled) {
                    m_hoverWatchTimer.Stop();
                    return;
                }
                if (m_renderingSubscribed) return;
                const double now = NowMs();
                bool anyHovered = false;
                bool needFrame = false;
                for (auto& tb : m_taskbars) {
                    if (!tb->IsAlive()) continue;
                    if (tb->ramp.cursorInside || tb->ramp.intensity > 0.0) {
                        if (tb->PollCursor(now) || tb->ramp.IsTransitioning()) needFrame = true;
                        anyHovered |= tb->ramp.cursorInside || tb->ramp.intensity > 0.0;
                    }
                }
                if (needFrame) EnsureRendering();
                if (!anyHovered) m_hoverWatchTimer.Stop();
            });
        }
    }

    void CreateControlWindow() {
        if (m_controlHwnd) return;
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<PCWSTR>(&ControlWndProc), &self);
        WNDCLASSW wc{};
        wc.lpfnWndProc = ControlWndProc;
        wc.hInstance = self ? self : GetModuleHandleW(nullptr);
        wc.lpszClassName = TDockWin11::kControlWindowClass;
        RegisterClassW(&wc);

        const std::wstring title = TDockWin11::ControlWindowTitle(GetCurrentProcessId());
        m_controlHwnd = CreateWindowExW(0, wc.lpszClassName, title.c_str(), 0,
                                        0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    }

    static LRESULT CALLBACK ControlWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg == ControlMessage() && msg != 0) {
            return Instance().HandleControlMessage(wParam, lParam);
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    TDockWin11::xaml::SurfaceDevice m_surfaceDevice;
    int m_durationMs = TDockWin11::kDefaultClickDuration;
    uint64_t m_nextTaskbarId = 0;
    uint64_t m_unloadedGeneration = 0;
    uint64_t m_lastDiscoveryUnloadedGen = 0;
    std::vector<HWND> m_lastDiscoveredTrays;
    DispatcherQueue m_dispatcherQueue{nullptr};
    DispatcherQueueTimer m_watchdogTimer{nullptr};
    DispatcherQueueTimer m_hoverWatchTimer{nullptr};
    DispatcherQueueTimer m_surfaceCleanupTimer{nullptr};
    HWND m_controlHwnd = nullptr;
    std::vector<std::unique_ptr<TaskbarInstance>> m_taskbars;
    winrt::event_token m_renderingToken{};
    bool m_renderingSubscribed = false;
    bool m_attached = false;  // Includes pause: the controller watchdog must still restore Explorer.
    bool m_enabled = false;
    bool m_transparentHover = true;
    bool m_useHd = false;
};

struct TapInitArgs {
    std::wstring readyEvent;
};

TapInitArgs ParseInitArgs(std::wstring_view raw) {
    TapInitArgs out{};
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t next = raw.find(L'|', pos);
        if (next == std::wstring_view::npos) next = raw.size();
        std::wstring_view token = raw.substr(pos, next - pos);
        size_t eq = token.find(L'=');
        if (eq != std::wstring_view::npos) {
            if (token.substr(0, eq) == L"event") out.readyEvent = std::wstring(token.substr(eq + 1));
        }
        pos = next + 1;
    }
    return out;
}

class Win11Tap final : public IObjectWithSite, public IVisualTreeServiceCallback2 {
public:
    Win11Tap() { g_dllRefCount.fetch_add(1, std::memory_order_relaxed); }
    ~Win11Tap() { g_dllRefCount.fetch_sub(1, std::memory_order_relaxed); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IObjectWithSite)) {
            *ppv = static_cast<IObjectWithSite*>(this);
        } else if (riid == __uuidof(IVisualTreeServiceCallback2)) {
            *ppv = static_cast<IVisualTreeServiceCallback2*>(this);
        } else if (riid == __uuidof(IVisualTreeServiceCallback)) {
            *ppv = static_cast<IVisualTreeServiceCallback*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const long count = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (count == 0) delete this;
        return static_cast<ULONG>(count);
    }

    HRESULT STDMETHODCALLTYPE SetSite(IUnknown* pUnkSite) override {
        if (!pUnkSite) {
            UnadviseIfNeeded();
            ReleaseDiagnosticsInterfaces();
            return S_OK;
        }

        // Pin the module in explorer.exe so COM callbacks cannot race with DLL unload.
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<PCWSTR>(&ControlMessage), &self);

        winrt::com_ptr<IUnknown> site;
        site.copy_from(pUnkSite);
        winrt::com_ptr<IXamlDiagnostics> diag;
        winrt::com_ptr<IVisualTreeService3> tree3;
        winrt::com_ptr<IVisualTreeService> tree;
        pUnkSite->QueryInterface(IID_PPV_ARGS(diag.put()));
        pUnkSite->QueryInterface(IID_PPV_ARGS(tree3.put()));
        if (!tree3) pUnkSite->QueryInterface(IID_PPV_ARGS(tree.put()));

        std::wstring rawInit;
        if (diag) {
            BSTR bstr = nullptr;
            if (SUCCEEDED(diag->GetInitializationData(&bstr)) && bstr) {
                rawInit.assign(bstr, SysStringLen(bstr));
                SysFreeString(bstr);
            }
        }
        const auto args = ParseInitArgs(rawInit);

        {
            std::lock_guard lock(m_mutex);
            m_site = site;
            m_diagnostics = diag;
            m_treeService = tree3 ? winrt::com_ptr<IVisualTreeService>(tree3) : tree;
            m_args = args;
        }

        if (!m_treeService || !m_diagnostics) {
            ReleaseDiagnosticsInterfaces();
            SignalReady();
            return S_OK;
        }

        winrt::com_ptr<Win11Tap> keepAlive;
        keepAlive.copy_from(this);
        std::thread([keepAlive = std::move(keepAlive)]() {
            keepAlive->BootstrapWorker();
        }).detach();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetSite(REFIID riid, void** ppvSite) override {
        if (!ppvSite) return E_POINTER;
        *ppvSite = nullptr;
        std::lock_guard lock(m_mutex);
        return m_site ? m_site->QueryInterface(riid, ppvSite) : E_FAIL;
    }

    HRESULT STDMETHODCALLTYPE OnVisualTreeChange(ParentChildRelation relation, VisualElement element,
                                                 VisualMutationType mutationType) override {
        if (mutationType != Add || m_initialized.load()) return S_OK;
        if (!element.Type) return S_OK;

        const uint64_t handle = static_cast<uint64_t>(element.Handle);
        const uint64_t parent = static_cast<uint64_t>(relation.Parent);
        {
            std::lock_guard lock(m_mutex);
            if (handle != 0 && parent != 0) m_parentOf[handle] = parent;
        }

        const std::wstring typeName(element.Type, SysStringLen(element.Type));

        // Capture DesktopWindowXamlSource -> host Shell_TrayWnd / Shell_SecondaryTrayWnd binding
        // so identical-resolution multi-monitor setups bind 1-to-1 with 100% precision.
        if (typeName == L"Windows.UI.Xaml.Hosting.DesktopWindowXamlSource") {
            winrt::com_ptr<IInspectable> insp;
            if (m_diagnostics && SUCCEEDED(m_diagnostics->GetIInspectableFromHandle(element.Handle, insp.put())) && insp) {
                HWND rootTray = nullptr;
                try {
                    if (auto native = insp.try_as<IDesktopWindowXamlSourceNative>()) {
                        HWND island = nullptr;
                        if (SUCCEEDED(native->get_WindowHandle(&island)) && island) {
                            HWND root = GetAncestor(island, GA_ROOT);
                            if (IsOwnTrayWindow(root)) rootTray = root;
                        }
                    }
                } catch (...) {}
                if (rootTray) {
                    winrt::weak_ref<UIElement> contentWeak;
                    try {
                        if (auto src = insp.try_as<DesktopWindowXamlSource>()) {
                            if (auto content = src.Content()) contentWeak = winrt::make_weak(content);
                        }
                    } catch (...) {}
                    std::lock_guard lock(m_mutex);
                    m_sourceTrayByHandle[handle] = rootTray;
                    m_sourceLinks.push_back({handle, rootTray, std::move(contentWeak)});
                }
            }
            return S_OK;
        }

        if (typeName.find(L"TaskbarFrame") == std::wstring::npos ||
            typeName.find(L"Repeater") != std::wstring::npos) {
            return S_OK;
        }

        winrt::com_ptr<IInspectable> insp;
        if (!m_diagnostics || FAILED(m_diagnostics->GetIInspectableFromHandle(element.Handle, insp.put())) || !insp) {
            return S_OK;
        }

        FrameworkElement fe{nullptr};
        try {
            fe = insp.try_as<FrameworkElement>();
        } catch (...) {
            return S_OK;
        }
        if (!fe) return S_OK;

        bool shouldSchedule = false;
        {
            std::lock_guard lock(m_mutex);
            if (std::find(m_handles.begin(), m_handles.end(), element.Handle) == m_handles.end()) {
                m_handles.push_back(element.Handle);
                m_rawFrames.push_back({handle, winrt::make_weak(fe)});
            }
            if (!m_scheduled) {
                m_scheduled = true;
                shouldSchedule = true;
            }
        }
        if (shouldSchedule) ScheduleInitOnUiThread(fe);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnElementStateChanged(InstanceHandle, VisualElementState, LPCWSTR) override {
        return S_OK;
    }

private:
    struct SourceLink {
        uint64_t handle = 0;
        HWND trayHwnd = nullptr;
        winrt::weak_ref<UIElement> content;
    };

    struct RawFrame {
        uint64_t handle = 0;
        winrt::weak_ref<FrameworkElement> frame;
    };

    void BootstrapWorker() {
        const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        winrt::com_ptr<IVisualTreeService> service;
        {
            std::lock_guard lock(m_mutex);
            service = m_treeService;
        }
        const HRESULT hrAdvise = service ? service->AdviseVisualTreeChange(this) : E_POINTER;
        if (SUCCEEDED(hrAdvise)) {
            {
                std::lock_guard lock(m_mutex);
                m_advised = true;
            }
            for (int i = 0; i < 24 && !m_initialized.load(); ++i) Sleep(50);
            if (!m_initialized.load()) {
                UnadviseIfNeeded();
                ReleaseDiagnosticsInterfaces();
                SignalReady();
            }
        } else {
            ReleaseDiagnosticsInterfaces();
            SignalReady();
        }
        if (SUCCEEDED(hrCom)) CoUninitialize();
    }

    void ReleaseDiagnosticsInterfaces() {
        std::lock_guard lock(m_mutex);
        m_treeService = nullptr;
        m_diagnostics = nullptr;
        m_site = nullptr;
        m_parentOf.clear();
        m_sourceTrayByHandle.clear();
        m_sourceLinks.clear();
        m_rawFrames.clear();
        m_handles.clear();
    }

    void UnadviseIfNeeded() {
        winrt::com_ptr<IVisualTreeService> service;
        bool was = false;
        {
            std::lock_guard lock(m_mutex);
            service = m_treeService;
            was = m_advised;
            m_advised = false;
        }
        if (was && service) service->UnadviseVisualTreeChange(this);
    }

    void ScheduleInitOnUiThread(const FrameworkElement& anchor) {
        winrt::com_ptr<Win11Tap> keepAlive;
        keepAlive.copy_from(this);

        auto startTimer = [keepAlive](const DispatcherQueue& dq) {
            auto timer = dq.CreateTimer();
            timer.Interval(std::chrono::milliseconds(150));
            timer.IsRepeating(false);
            timer.Tick([keepAlive, timer](auto const&, auto const&) {
                keepAlive->CompleteInitOnUiThread();
            });
            timer.Start();
        };

        try {
            if (auto dq = DispatcherQueue::GetForCurrentThread()) {
                dq.TryEnqueue([startTimer, dq]() { startTimer(dq); });
                return;
            }
            if (auto disp = anchor.Dispatcher()) {
                disp.RunAsync(CoreDispatcherPriority::Normal, [keepAlive, startTimer]() {
                    if (auto dq = DispatcherQueue::GetForCurrentThread()) startTimer(dq);
                    else keepAlive->CompleteInitOnUiThread();
                });
                return;
            }
        } catch (...) {}
        UnadviseIfNeeded();
        ReleaseDiagnosticsInterfaces();
        SignalReady();
    }

    void CompleteInitOnUiThread() {
        if (m_initialized.exchange(true)) return;
        UnadviseIfNeeded();

        std::vector<RawFrame> rawFrames;
        std::unordered_map<uint64_t, uint64_t> parentOf;
        std::unordered_map<uint64_t, HWND> sourceTrayByHandle;
        std::vector<SourceLink> sourceLinks;
        {
            std::lock_guard lock(m_mutex);
            rawFrames = std::move(m_rawFrames);
            parentOf = std::move(m_parentOf);
            sourceTrayByHandle = std::move(m_sourceTrayByHandle);
            sourceLinks = std::move(m_sourceLinks);
        }

        std::vector<DiscoveredFrame> discovered;
        discovered.reserve(rawFrames.size());
        for (auto& rf : rawFrames) {
            HWND boundTray = TDockWin11::ResolveTrayFromHandleChain(rf.handle, parentOf, sourceTrayByHandle);
            if (!boundTray) {
                try {
                    if (auto f = rf.frame.get()) {
                        if (auto root = f.XamlRoot()) {
                            for (const auto& link : sourceLinks) {
                                if (auto c = link.content.get(); c && c.XamlRoot() == root) {
                                    boundTray = link.trayHwnd;
                                    break;
                                }
                            }
                        }
                    }
                } catch (...) {}
            }
            discovered.push_back({std::move(rf.frame), boundTray});
        }

        Win11HoverEngine::Instance().InitializeOnUiThread(std::move(discovered));
        ReleaseDiagnosticsInterfaces();
        SignalReady();
    }

    void SignalReady() {
        std::wstring eventName;
        {
            std::lock_guard lock(m_mutex);
            eventName = m_args.readyEvent;
        }
        if (!eventName.empty()) {
            HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, eventName.c_str());
            if (ev) {
                SetEvent(ev);
                CloseHandle(ev);
            }
        }
    }

    std::atomic<long> m_refCount{1};
    std::mutex m_mutex;
    winrt::com_ptr<IUnknown> m_site;
    winrt::com_ptr<IXamlDiagnostics> m_diagnostics;
    winrt::com_ptr<IVisualTreeService> m_treeService;
    TapInitArgs m_args{};
    bool m_advised = false;
    bool m_scheduled = false;
    std::atomic<bool> m_initialized{false};
    std::vector<InstanceHandle> m_handles;
    std::vector<RawFrame> m_rawFrames;
    std::unordered_map<uint64_t, uint64_t> m_parentOf;
    std::unordered_map<uint64_t, HWND> m_sourceTrayByHandle;
    std::vector<SourceLink> m_sourceLinks;
};

class Win11TapFactory final : public IClassFactory {
public:
    Win11TapFactory() { g_dllRefCount.fetch_add(1, std::memory_order_relaxed); }
    ~Win11TapFactory() { g_dllRefCount.fetch_sub(1, std::memory_order_relaxed); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const long count = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (count == 0) delete this;
        return static_cast<ULONG>(count);
    }

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;
        auto* tap = new (std::nothrow) Win11Tap();
        if (!tap) return E_OUTOFMEMORY;
        const HRESULT hr = tap->QueryInterface(riid, ppvObject);
        tap->Release();
        return hr;
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        if (fLock) g_dllRefCount.fetch_add(1, std::memory_order_relaxed);
        else g_dllRefCount.fetch_sub(1, std::memory_order_relaxed);
        return S_OK;
    }

private:
    std::atomic<long> m_refCount{1};
};

}  // namespace

extern "C" uint32_t WINAPI TDockBackendVersion() {
    return static_cast<uint32_t>(TDockWin11::kBackendVersion);
}

extern "C" HRESULT STDMETHODCALLTYPE DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (!IsEqualCLSID(rclsid, TDockWin11::kTapClsid)) return CLASS_E_CLASSNOTAVAILABLE;
    auto* factory = new (std::nothrow) Win11TapFactory();
    if (!factory) return E_OUTOFMEMORY;
    const HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

extern "C" HRESULT STDMETHODCALLTYPE DllCanUnloadNow() {
    return g_dllRefCount.load(std::memory_order_acquire) == 0 ? S_OK : S_FALSE;
}
