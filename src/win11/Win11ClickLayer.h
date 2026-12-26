#pragma once

#include "Win11HoverMath.h"
#include "Win11BounceTiming.h"
#include "Win11Protocol.h"
#include <atomic>
#include <windows.h>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Numerics.h>
#include <winrt/Windows.UI.Composition.h>
#include <winrt/Windows.UI.Composition.Desktop.h>
#include <windows.ui.composition.interop.h>
#include <array>
#include <chrono>
#include <memory>
#include <utility>

namespace TDockWin11 {

namespace comp = winrt::Windows::UI::Composition;

inline double BounceClockMs() noexcept {
    static const double ticksPerMs = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart / 1000.0;
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t.QuadPart / ticksPerMs;
}

// One desktop target holds the entire moving glyph. No pixel row is shared
// with the XAML icon, even when Explorer animates its pressed state.
struct FlightGeometry {
    RECT bounds{};
    float width = 0, height = 0, x = 0, baseline = 0, peak = 0;

    static FlightGeometry At(RECT tray, double centerX, double bottom, double w, double h,
                             IconPose pose, double dpi) {
        const double width = w * pose.scale * dpi, height = h * pose.scale * dpi;
        const double left = (centerX + pose.shiftX) * dpi - width * 0.5;
        const double top = bottom * dpi - height;
        const double peak = kClickHeightDip * dpi;
        // Leave room for linear filtering on fractional-DPI monitors.
        const LONG x0 = static_cast<LONG>(std::floor(left)) - 1;
        const LONG x1 = static_cast<LONG>(std::ceil(left + width)) + 1;
        const LONG y0 = static_cast<LONG>(std::floor(top - peak)) - 1;
        const LONG y1 = static_cast<LONG>(std::ceil(bottom * dpi)) + 1;
        return {{tray.left + x0, tray.top + y0, tray.left + x1, tray.top + y1},
                static_cast<float>(width), static_cast<float>(height), static_cast<float>(left - x0),
                static_cast<float>(top - y0), static_cast<float>(peak)};
    }
};

// Bezier x(t)=t. The rise has y(t)=2t-t^2 and the descent y(t)=t^2,
// reproducing both parabolas without a position update from each XAML frame.
struct FlightKey {
    float progress;
    float lift;
    bool rising;
};
inline std::array<FlightKey, 5> FlightKeys(float start) {
    return {{{0, std::clamp(start, 0.0f, 1.0f), false}, {1.0f/3, 1, true},
             {2.0f/3, 0, false}, {5.0f/6, 0.28f, true}, {1, 0, false}}};
}

class ClickLayer {
public:
    ClickLayer() = default;
    ClickLayer(const ClickLayer&) = delete;
    ClickLayer& operator=(const ClickLayer&) = delete;
    ~ClickLayer() { Close(); }

    bool Prepare(const comp::Compositor& compositor, HWND owner = nullptr) noexcept {
        if (m_sprite && m_owner == owner && IsWindow(m_window)) return true;
        if (m_sprite) Close();
        try {
            WNDCLASSW wc{};
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<PCWSTR>(&WindowProc), &wc.hInstance);
            if (!wc.hInstance) return false;
            wc.lpszClassName = kFlightWindowClass;
            wc.lpfnWndProc = WindowProc;
            if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
            // WS_EX_LAYERED | WS_EX_TRANSPARENT makes the DComp popup 100% click-through
            // across all threads and processes (without WS_EX_LAYERED, WS_DISABLED causes
            // Win32 WindowFromPoint to hit this popup and swallow repeat clicks for ~650ms!).
            // Passing trayHwnd as owner keeps the popup above Shell_TrayWnd on activation.
            m_window = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT |
                                       WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName, nullptr,
                                       WS_POPUP | WS_DISABLED, 0, 0, 1, 1, owner, nullptr, wc.hInstance, nullptr);
            if (!m_window) return false;
            m_owner = owner;
            namespace abi = ABI::Windows::UI::Composition::Desktop;
            auto interop = compositor.as<abi::ICompositorDesktopInterop>();
            winrt::check_hresult(interop->CreateDesktopWindowTarget(m_window, TRUE,
                                 reinterpret_cast<abi::IDesktopWindowTarget**>(winrt::put_abi(m_target))));
            m_sprite = compositor.CreateSpriteVisual();
            m_sprite.IsHitTestVisible(false);
            m_sprite.IsVisible(false);
            auto root = compositor.CreateContainerVisual();
            root.IsHitTestVisible(false);
            root.Children().InsertAtTop(m_sprite);
            m_target.Root(root);
            m_up = compositor.CreateCubicBezierEasingFunction({1.0f/3, 2.0f/3}, {2.0f/3, 1});
            m_down = compositor.CreateCubicBezierEasingFunction({1.0f/3, 0}, {2.0f/3, 1.0f/3});
            return true;
        } catch (...) {
            Close();
            return false;
        }
    }

    bool Available() const { return m_sprite && !m_busy; }
    bool Busy() const noexcept { return m_busy; }
    bool Bind(const comp::CompositionBrush& brush) noexcept {
        if (!Available() || !brush) return false;
        try {
            m_sprite.Brush(brush);
            m_busy = true;
            return true;
        } catch (...) { return false; }
    }

    bool ReplaceBrush(const comp::CompositionBrush& brush) noexcept {
        if (!m_busy || !brush) return false;
        try {
            m_sprite.Brush(brush);
            return true;
        } catch (...) { return false; }
    }

    // Can also be submitted to a hidden target for an isolated compositor test.
    bool Animate(const FlightGeometry& g, int durationMs, double startLift) noexcept {
        if (!m_busy || !IsClickDuration(durationMs) || g.width <= 0 || g.height <= 0 || g.peak <= 0)
            return false;
        try {
            auto path = m_sprite.Compositor().CreateVector3KeyFrameAnimation();
            const auto keys = FlightKeys(static_cast<float>(startLift / kClickHeightDip));
            for (auto key : keys) {
                path.InsertKeyFrame(key.progress, {g.x, g.baseline - key.lift * g.peak, 0},
                                    key.rising ? m_up : m_down);
            }
            path.Duration(std::chrono::microseconds(std::lround(AirDurationMs(durationMs) * 1000.0)));
            path.StopBehavior(comp::AnimationStopBehavior::SetToFinalValue);
            // Terminate any previous Offset animation before opening a fresh ScopedBatch
            // so rapid repeat clicks never inherit a stale completion callback.
            ForgetCompletion();
            try { m_sprite.StopAnimation(L"Offset"); } catch (...) {}
            m_sprite.Size({g.width, g.height});
            m_sprite.Offset({g.x, g.baseline - static_cast<float>(startLift / kClickHeightDip) * g.peak, 0});
            m_sprite.IsVisible(true);
            try {
                auto done = std::make_shared<std::atomic<double>>(0.0);
                m_batch = m_sprite.Compositor().CreateScopedBatch(comp::CompositionBatchTypes::Animation);
                m_token = m_batch.Completed([done](auto const&, auto const&) noexcept {
                    done->store(BounceClockMs(), std::memory_order_release);
                });
                m_done = std::move(done);
            } catch (...) {
                EndBatch();
                ForgetCompletion();
            }
            try {
                m_sprite.StartAnimation(L"Offset", path);
            } catch (...) {
                EndBatch();
                ForgetCompletion();
                return false;
            }
            EndBatch();
            return true;
        } catch (...) { return false; }
    }

    bool Watching() const noexcept { return m_done != nullptr; }
    double CompletedAt() const noexcept { return m_done ? m_done->load(std::memory_order_acquire) : 0; }
    bool Complete() const noexcept { return CompletedAt() > 0; }
    bool SpriteVisible() const noexcept {
        try { return m_sprite && m_sprite.IsVisible(); } catch (...) { return false; }
    }
    HWND Owner() const noexcept { return m_owner; }
    HWND Window() const noexcept { return m_window; }

    // Hide the DComp sprite atomically in the same Compositor batch that restores the
    // in-bar icon (zero blink AND zero 1-frame double-alpha darkening), before SW_HIDE next frame.
    void HideVisual() noexcept {
        if (m_sprite) {
            try { m_sprite.IsVisible(false); } catch (...) {}
        }
    }

    bool Position(const RECT& r, bool ensureTopmost = false) noexcept {
        if (!m_busy || IsRectEmpty(&r)) return false;
        if (m_shown && !ensureTopmost && EqualRect(&r, &m_rect)) return true;
        if (!SetWindowPos(m_window, HWND_TOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top,
                          SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW | SWP_NOSENDCHANGING)) return false;
        m_shown = true;
        m_rect = r;
        return true;
    }

    bool Owns(HWND hit) const { return m_shown && hit == m_window; }

    void Release() noexcept {
        ForgetCompletion();
        HideVisual();
        if (m_shown) ShowWindow(m_window, SW_HIDE);
        if (m_busy) {
            try { m_sprite.StopAnimation(L"Offset"); } catch (...) {}
            try { m_sprite.Brush(nullptr); } catch (...) {}
        }
        m_busy = m_shown = false;
    }

    void Close() noexcept {
        Release();
        m_up = m_down = nullptr;
        m_sprite = nullptr;
        if (m_target) {
            try { m_target.Close(); } catch (...) {}
            m_target = nullptr;
        }
        if (m_window) DestroyWindow(std::exchange(m_window, nullptr));
        m_owner = nullptr;
    }

private:
    void ForgetCompletion() noexcept {
        if (m_batch && m_token) m_batch.Completed(m_token);
        m_token = {};
        m_batch = nullptr;
        m_done.reset();
    }

    void EndBatch() noexcept {
        if (m_batch) {
            try { m_batch.End(); } catch (...) { ForgetCompletion(); }
        }
    }

    static LRESULT CALLBACK WindowProc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCHITTEST) return HTTRANSPARENT;
        if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        return DefWindowProcW(window, msg, wp, lp);
    }

    HWND m_window = nullptr;
    HWND m_owner = nullptr;
    comp::Desktop::DesktopWindowTarget m_target{nullptr};
    comp::SpriteVisual m_sprite{nullptr};
    comp::CubicBezierEasingFunction m_up{nullptr}, m_down{nullptr};
    comp::CompositionScopedBatch m_batch{nullptr};
    winrt::event_token m_token{};
    std::shared_ptr<std::atomic<double>> m_done;
    RECT m_rect{};
    bool m_busy = false, m_shown = false;
};

struct ReturnLayer {
    void operator()(ClickLayer* layer) const noexcept { layer->Release(); }
};

struct ClickBounce {
    std::unique_ptr<ClickLayer, ReturnLayer> layer;
    IconPose takeoff;
    uint64_t record = 0;
    bool seenFrame = false;
    double pickedAt = 0, startedAt = 0, firstFrameAt = 0, startLift = 0, currentLift = 0;
    double landingAt = 0, settleAt = 0;
    int durationMs = kDefaultClickDuration;
    double dpi = 1.0;
    bool started = false;
    bool limited = false;
    FlightSource source = FlightSource::None;
    BounceHistory* history = nullptr;

    double LiftForRepeat(double now) const noexcept {
        if (!started || !layer || landingAt) return currentLift;
        if (layer->Complete()) return 0;
        const double t = FlightElapsed(now - startedAt, firstFrameAt - startedAt, seenFrame);
        return FlightLift(t, durationMs, startLift, kClickHeightDip);
    }

    void Finish(double now, BounceResult result) const noexcept {
        if (history) history->Finish(record, now, result);
    }
};

}  // namespace TDockWin11
