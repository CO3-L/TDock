#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <shcore.h>
#include <shlwapi.h>
#include <winrt/base.h>
#include <winrt/Windows.Storage.Streams.h>

#include "Win11ArtService.h"
#include "Win11ClickLayer.h"
#include "Win11HoverMath.h"
#include "Win11MonitorMatch.h"
#include "Win11Protocol.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <thread>
#include <vector>

namespace {

bool Check(bool ok, const char* name) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", name);
        return false;
    }
    std::printf("PASS: %s\n", name);
    return true;
}

bool TestFixedPointStability() {
    // Exact button layout from real Win11 26100.9444 probe report.
    constexpr std::array<double, 5> kButtonLefts = {691.2, 735.2, 779.2, 823.2, 867.2};
    constexpr double kIconBaseX = 10.4;
    constexpr double kIconBaseY = 12.0;
    constexpr double kIconSize = 24.0;

    TDockWin11::HoverRamp ramp{};
    ramp.SetInside(true, 0.0);
    double intensity = ramp.Advance(100.0);
    if (!Check(std::abs(intensity - 1.0) < 1e-9, "ramp settles at 1.0 after 85ms")) return false;

    // Hover directly on B3 center and hold for 500 frames: zero drift, exact 1.45x peak.
    const double cursorX = kButtonLefts[2] + kIconBaseX + kIconSize * 0.5;
    std::array<TDockWin11::IconHoverResult, 5> first{};
    for (int frame = 0; frame < 500; ++frame) {
        for (size_t i = 0; i < kButtonLefts.size(); ++i) {
            const auto res = TDockWin11::ComputeIconHover(
                kButtonLefts[i], kIconBaseX, kIconBaseY, kIconSize, kIconSize, cursorX, intensity, 44.0);
            if (frame == 0) {
                first[i] = res;
            } else {
                if (res.scale != first[i].scale || res.shiftX != first[i].shiftX) {
                    return Check(false, "500-frame stationary hover has zero oscillation");
                }
            }
            // Must never clip above taskbar top (y = 0) and bottom remains at y = 36 (above RunningIndicator at y = 40).
            const double scaledTop = kIconBaseY - kIconSize * (res.scale - 1.0);
            if (scaledTop < 1.0 - 1e-6) {
                return Check(false, "scaled icon stays inside 48-dip taskbar top margin");
            }
        }
    }
    if (!Check(true, "500-frame stationary hover has zero oscillation")) return false;
    if (!Check(std::abs(first[2].scale - 1.45) < 1e-6 && std::abs(first[2].shiftX) < 1e-9,
               "hovered center icon reaches full 1.45x with zero shift")) return false;
    if (!Check(std::abs(first[1].scale - first[3].scale) < 1e-9 &&
               std::abs(first[1].shiftX + first[3].shiftX) < 1e-9 &&
               first[1].shiftX < -4.0 && first[3].shiftX > 4.0,
               "left and right neighbors shift symmetrically outward")) return false;
    return true;
}

bool TestSweepContinuityAndSmallIcons() {
    constexpr std::array<double, 5> kButtonLefts = {691.2, 735.2, 779.2, 823.2, 867.2};
    std::array<TDockWin11::IconHoverResult, 5> prev{};
    bool hasPrev = false;
    for (double x = 600.0; x <= 1000.0; x += 0.25) {
        for (size_t i = 0; i < kButtonLefts.size(); ++i) {
            const auto cur = TDockWin11::ComputeIconHover(kButtonLefts[i], 10.4, 12.0, 24.0, 24.0, x, 1.0, 44.0);
            if (std::abs(cur.shiftX) > TDockWin11::kNeighborTravelDip + 1e-6) {
                return Check(false, "neighbor shift stays bounded within 6 dip");
            }
            if (hasPrev) {
                if (std::abs(cur.scale - prev[i].scale) > 0.01 || std::abs(cur.shiftX - prev[i].shiftX) > 0.20) {
                    return Check(false, "continuous cursor sweep has no discontinuities");
                }
            }
            prev[i] = cur;
        }
        hasPrev = true;
    }
    if (!Check(true, "continuous 1600-step sweep is C0-smooth and bounded")) return false;

    // Simulate Win11 24H2 small taskbar buttons (16x16 icon, top=16 dip).
    const auto smallIcon = TDockWin11::ComputeIconHover(700.0, 8.0, 16.0, 16.0, 16.0, 716.0, 1.0, 32.0);
    if (!Check(std::abs(smallIcon.scale - 1.45) < 1e-6 && (16.0 - 16.0 * (smallIcon.scale - 1.0)) > 8.0,
               "Win11 24H2 small icon mode scales cleanly inside taskbar")) return false;

    const auto cramped = TDockWin11::ComputeIconHover(700.0, 10.4, 4.0, 24.0, 24.0, 722.4, 1.0, 44.0);
    if (!Check(std::abs(cramped.scale - (28.0 / 24.0)) < 1e-6,
               "Win10 vertical limit keeps the entire scaled icon above the indicator")) return false;
    for (double width : {26.0, 32.0, 40.0, 44.0, 44.8}) {
        const double left = (width - 24.0) * 0.5 + 0.4;
        for (double x = -100.0; x <= 140.0; x += 0.125) {
            const auto pose = TDockWin11::ComputeIconHover(0, left, 12, 24, 24, x, 1.0, width);
            const double center = left + 12 + pose.shiftX;
            if (center - 12 * pose.scale < -1e-6 || center + 12 * pose.scale > width + 1e-6)
                return Check(false, "icon bounds stay inside the button");
        }
    }
    if (!Check(true, "narrow buttons and fractional offsets stay within the native clip")) return false;

    // Exact physical peak pixel sizing across standard Windows DPI scales.
    const int p100 = TDockWin11::PeakPixelSize(24.0, 12.0, 1.0);
    const int p125 = TDockWin11::PeakPixelSize(24.0, 12.0, 1.25);
    const int p150 = TDockWin11::PeakPixelSize(24.0, 12.0, 1.5);
    const int p200 = TDockWin11::PeakPixelSize(24.0, 12.0, 2.0);
    const double s125 = TDockWin11::PeakAlignedScale(24.0, 12.0, 1.25);
    const auto peak125 = TDockWin11::ComputeIconHover(480.8, 10.4, 12.0, 24.0, 24.0, 480.8 + 10.4 + 12.0, 1.0, 44.0, s125);
    const double peakTopPx125 = (12.0 - 24.0 * (peak125.scale - 1.0)) * 1.25;
    const double peakLeftPx125 = (10.4 + 12.0 - 12.0 * peak125.scale) * 1.25;
    if (!Check(p100 == 35 && p125 == 44 && p150 == 52 && p200 == 70 &&
               std::abs(peakTopPx125 - 1.0) < 1e-6 && std::abs(peakLeftPx125 - 6.0) < 1e-6,
               "PeakPixelSize aligns peak zoom 1:1 to exact integer device pixels (44x44 @ 1.25x)")) return false;
    return true;
}

bool TestPlateau() {
    using namespace TDockWin11;
    bool exact = true, continuous = true, travel = true;
    for (const double dpi : {1., 1.25, 1.5, 1.75, 2.}) {
        const double peak = PeakAlignedScale(24,12,dpi);
        auto sample = [peak](double x) { return ComputeIconHover(0,10,12,24,24,22+x,1,44,peak); };
        for (int i = -1000; i <= 1000; ++i) {
            const double x = i/10.;
            const auto p = sample(x);
            const double d = -x/kRadiusDip;
            const double w = (1-d*d)*(1-d*d);
            const double outer = 1+(peak-1)*w;
            if (std::abs(x) <= 8) exact &= std::abs(p.scale*24*dpi-PeakPixelSize(24,12,dpi)) < 1e-6;
            if (std::abs(x) >= 16) exact &= std::abs(p.scale-outer) < 1e-9;
            continuous &= p.scale >= outer-1e-9 && p.scale <= peak+1e-9;
            travel &= std::abs(p.shiftX-kNeighborTravelDip*d*w/kPeakNeighborFactor)<1e-6;
        }
        constexpr double h = .0001;
        for (double x : {-16.,-8.,8.,16.}) {
            const double slopeL=(sample(x).scale-sample(x-h).scale)/h;
            const double slopeR=(sample(x+h).scale-sample(x).scale)/h;
            continuous &= std::abs(slopeL-slopeR) < 1e-6;
        }
    }
    return Check(exact,"8 DIP plateau has physical peak size, unchanged curve outside 16 DIP at five DPIs") &&
           Check(continuous,"plateau scale and slope meet at both boundaries without overshoot") &&
           Check(travel,"r4 horizontal wave is preserved through the peak");
}

bool TestRapidReentryRamp() {
    TDockWin11::HoverRamp ramp{};
    ramp.SetInside(true, 100.0);
    const double midIn = ramp.Advance(140.0);  // 40ms into 85ms enter ramp.
    ramp.SetInside(false, 140.0);
    const double atReverse1 = ramp.Advance(140.0);
    const double midOut = ramp.Advance(180.0);  // 40ms into leave ramp.
    ramp.SetInside(true, 180.0);
    const double atReverse2 = ramp.Advance(180.0);
    const double settledIn = ramp.Advance(270.0);
    ramp.SetInside(false, 300.0);
    const double settledOut = ramp.Advance(430.0);

    return Check(midIn > 0.5 && midIn < 1.0 &&
                 std::abs(atReverse1 - midIn) < 1e-9 &&
                 midOut < midIn && midOut > 0.0 &&
                 std::abs(atReverse2 - midOut) < 1e-9 &&
                 settledIn == 1.0 && settledOut == 0.0 && !ramp.IsTransitioning(),
                 "rapid enter/leave/re-enter ramp is continuous and settles cleanly");
}

bool TestControlProtocolRoundTrip() {
    const UINT msg = RegisterWindowMessageW(TDockWin11::kControlMessageName);
    if (!Check(msg != 0, "register Win11 control window message")) return false;

    std::atomic<HWND> target{nullptr};
    std::atomic<bool> ready{false};
    struct State {
        std::atomic<bool> enabled{false}, transparent{false}, hd{false};
        std::atomic<int> duration{0};
    } state;
    const std::wstring title = L"TDock.Win11.ProtocolTest." + std::to_wstring(GetCurrentProcessId());

    std::thread server([&] {
        WNDCLASSW wc{};
        wc.lpfnWndProc = [](HWND hwnd, UINT m, WPARAM w, LPARAM l) -> LRESULT {
            auto* st = reinterpret_cast<State*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            static const UINT ctrl = RegisterWindowMessageW(TDockWin11::kControlMessageName);
            if (m == ctrl && st) {
                if (w == TDockWin11::kCmdQuery) return TDockWin11::kBackendVersion;
                if (w == TDockWin11::kCmdConfigure) {
                    const bool anim = (l & TDockWin11::kFlagAnimate) != 0;
                    const int duration = TDockWin11::UnpackDurationMs(l);
                    if (!TDockWin11::IsClickDuration(duration)) return TDockWin11::kFailed;
                    st->duration = duration;
                    st->enabled = anim;
                    st->transparent = (l & TDockWin11::kFlagTransparentHover) != 0;
                    st->hd = (l & TDockWin11::kFlagHd) != 0;
                    return anim ? TDockWin11::kActive : TDockWin11::kStopped;
                }
                if (w == TDockWin11::kCmdDisable) {
                    st->enabled = false;
                    return TDockWin11::kStopped;
                }
            }
            if (m == WM_APP + 1) { PostQuitMessage(0); return 0; }
            return DefWindowProcW(hwnd, m, w, l);
        };
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"TDockWin11ProtocolTestClass";
        RegisterClassW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, title.c_str(), 0,
                                    0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&state));
        target.store(hwnd);
        ready.store(true);
        MSG m{};
        while (GetMessageW(&m, nullptr, 0, 0) > 0) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
    });

    while (!ready.load()) Sleep(5);
    HWND hwnd = target.load();
    auto send = [&](WPARAM w, LPARAM l, LRESULT& out) {
        DWORD_PTR res = 0;
        if (!SendMessageTimeoutW(hwnd, msg, w, l, SMTO_ABORTIFHUNG | SMTO_NORMAL, 1200, &res)) return false;
        out = static_cast<LRESULT>(res);
        return true;
    };

    LRESULT r = 0;
    bool ok = Check(send(TDockWin11::kCmdQuery, 0, r) && r == TDockWin11::kBackendVersion, "protocol version query") &&
              Check(send(TDockWin11::kCmdConfigure, TDockWin11::Configuration(true, true, 720), r) &&
                    r == TDockWin11::kActive && state.enabled && state.transparent && state.hd && state.duration == 720,
                    "default configuration requests CrossFade and transparent hover") &&
              Check(send(TDockWin11::kCmdConfigure, TDockWin11::Configuration(true, false, 1130, true), r) &&
                    r == TDockWin11::kActive && state.enabled && !state.transparent && state.hd && state.duration == 1130,
                    "duration and transparency leave HD available") &&
              Check(send(TDockWin11::kCmdConfigure, TDockWin11::Configuration(false, true, 715), r) &&
                    r == TDockWin11::kFailed && state.enabled && state.duration == 1130,
                    "invalid durations leave the previous configuration intact") &&
              Check(send(TDockWin11::kCmdConfigure, TDockWin11::Configuration(false, false, 720), r) &&
                    r == TDockWin11::kStopped && !state.enabled && state.hd,
                    "v3 pause retains HD resources") &&
              Check(send(TDockWin11::kCmdDisable, 0, r) && r == TDockWin11::kStopped && !state.enabled,
                    "protocol clean disable");

    PostMessageW(hwnd, WM_APP + 1, 0, 0);
    server.join();
    return ok;
}

bool TestPerButtonSpanHitTest() {
    using TDockWin11::ButtonBounds;
    const ButtonBounds start{424, 0, 44.8, 48}, app{692.8, 0, 44, 48}, next{736.8, 0, 44, 48};
    const ButtonBounds spaced{784.8, 0, 44, 48};  // 4 DIP seam between next (right=780.8) and spaced (left=784.8).
    const ButtonBounds recycled{-10044, -10032, 44, 32};
    const std::vector<ButtonBounds> row = {start, app, next, spaced};
    return Check(start.Contains(446, 24) && !start.Contains(469, 24) && !app.Contains(692, 24),
                 "Start is active but neither edge of the search box triggers hover") &&
           Check(!app.Contains(736.8, 24) && next.Contains(736.8, 24) && !next.Contains(736.8, 48),
                 "adjacent buttons share a seam without extending below the taskbar") &&
           Check(TDockWin11::IsHoveringButtonRow(782.8, 24, 1334.4, 48, row) &&
                 !TDockWin11::IsHoveringButtonRow(580.0, 24, 1334.4, 48, row) &&
                 !TDockWin11::IsHoveringButtonRow(420.0, 24, 1334.4, 48, row),
                 "narrow inter-button seam stays active while search box and outer empty tray stay inactive") &&
           Check(!recycled.VisibleIn(1334.4, 48) && app.VisibleIn(1334.4, 48),
                 "ItemsRepeater recycled buttons are excluded from the visible layout");
}

bool TestBounceTiming() {
    using namespace TDockWin11;
    for (int duration : {300, 720, 1200}) {
        const double air = AirDurationMs(duration);
        for (const auto [delay, grace] : {std::pair{0.,110.}, {35.,145.}, {70.,180.}, {300.,180.}}) {
            if (!WaitForFlight(air + grace - .01, duration, true, false, delay) ||
                WaitForFlight(air + grace, duration, true, false, delay) ||
                WaitForFlight(air + grace + 1, duration, true, false, delay) ||
                WaitForFlight(air, duration, true, true, delay) ||
                WaitForFlight(air + 12, duration, false, false, delay))
                return Check(false, "bounded completion follows the signal up to the hard deadline");
        }
        // A late callback followed by another delayed frame must not collapse
        // the blend to one abrupt step, even after the nominal end time.
        for (double late : {16.67, 40.16, 115.203, 200.0}) {
            const double returned = air + late;
            double last = -1;
            for (int t = 0; t <= duration; ++t) {
                const double progress = SettleProgress(returned + t, 0, returned, duration);
                if (progress < last || progress > 1 || (t == 0 && progress != 0) ||
                    (t <= 16 && progress >= 1) || (t == duration && progress != 1))
                    return Check(false, "late settle continuity");
                last = progress;
            }
        }
    }
    if (!Check(true, "completion signal has a time limit and late landings retain a smooth blend")) return false;
    if (!Check(WaitForFlight(617,720,true,false,35) && WaitForFlight(709,720,true,false,35) &&
               !WaitForFlight(710,720,true,true,35) && !WaitForFlight(770,720,true,false,300),
               "delayed second arc stays in flight until completion or bounded timeout")) return false;
    if (!Check(FlightElapsed(25,0,false)==0 && FlightElapsed(10,35,true)==0 &&
               FlightElapsed(620,300,true)==550 && FlightElapsed(620,-2,true)==620 &&
               FlightLift(FlightElapsed(620,70,true),720,0,30)>5 &&
               FlightLift(620,720,0,30)==0, "repeat click preserves rebound height after late first frame")) return false;
    BounceHistory history;
    const auto first = history.Begin(23, 1000, 720);
    auto& a = *history.Find(first);
    a.Frame(1040.1561);
    a.Frame(1072.1561);
    a.ready = 72.1561;
    a.Frame(1089.1561);
    a.returned = 89.1561;
    a.Frame(1204.3591);
    a.signal = LandingSignal::Completed;
    a.source = FlightSource::Hd;
    history.Finish(first, 1240, BounceResult::Done);
    history.Finish(first, 1300, BounceResult::Cancelled);
    auto read = [&](BounceField field) { return history.Read(BounceQuery(first,field)); };
    if (!Check(history.Read(0)==1 && read(BounceField::Completion)==722 && read(BounceField::Handoff)==892 &&
               read(BounceField::Signal)==int(LandingSignal::Completed) && read(BounceField::Result)==int(BounceResult::Done) &&
               read(BounceField::Source)==int(FlightSource::Hd) && read(BounceField::Submitted)==-1 &&
               history.Read(31)==-1, "bounce reader returns timing and outcome only for valid fields")) return false;
    if (!Check(std::abs(a.firstFrame - 40.1561) < 0.001 && a.intervals == 3 && a.over25 == 2 &&
               std::abs(a.maxAirGap - 32) < 0.001 && std::abs(a.maxLandingGap - 17) < 0.001 &&
               std::abs(a.maxSettleGap - 115.203) < 0.001 && a.ended == 240,
               "bounce diagnostics separate release, airborne, handoff and settling delays")) return false;
    for (int i = 0; i < 65; ++i) history.Begin(i, 2000 + i, 720);
    return Check(!history.Find(first) && read(BounceField::Signal)==-1 && history.First() == 3 && history.Find(66)->button == 64 &&
                 history.Find(66)->intervals == 0, "ring keeps 64 independent click records without stale entries");
}

bool TestClickMotion() {
    using namespace TDockWin11;
    const auto almostEqual = [](double a, double b) { return std::abs(a - b) < 1e-8; };
    if (!Check(kDefaultClickDuration == 720 && IsClickDuration(300) && IsClickDuration(1200) &&
               !IsClickDuration(298) && !IsClickDuration(721) && !IsClickDuration(1210),
               "duration limits match TDock Win10")) return false;
    for (int duration : {300, 720, 1200}) {
        auto at = [=](double ms) { return SampleClick(ms * duration / 660.0, duration); };
        if (!almostEqual(at(0).lift, 0) || !almostEqual(at(180).lift, 30) || !almostEqual(at(360).lift, 0) ||
            !almostEqual(at(450).lift, 8.4) || !almostEqual(at(540).lift, 0) || !almostEqual(at(600).settle, 0.5) ||
            !at(530).airborne || at(550).airborne || at(660).settle != 1.0)
            return Check(false, "Win10 click keyframes");
        for (int ms = 0; ms <= duration + 32; ++ms) {
            const auto sample = SampleClick(ms, duration);
            const IconPose pose = IconPose{1.45, 4.0}.BlendTo({}, sample.settle);
            if (sample.lift < 0 || sample.lift > 30 || sample.settle < 0 || sample.settle > 1 ||
                (sample.airborne && (pose.scale != 1.45 || pose.shiftX != 4.0)) ||
                (ms >= duration && (pose.scale != 1.0 || pose.shiftX != 0)))
                return Check(false, "mouse exit during flight lands at rest");
        }
    }
    if (!Check(true, "30 DIP jump, 8.4 DIP rebound, then smooth landing at all durations")) return false;

    for (int duration : {300, 720, 1200}) {
        for (int from = 0; from <= duration; ++from) {
            const double h = SampleClick(from, duration).lift;
            if (std::abs(FlightLift(0, duration, h, 30) - h) > 1e-6 ||
                std::abs(FlightLift(180.0 * duration / 660, duration, h, 30) - 30) > 1e-6 ||
                FlightLift(duration, duration, h, 30) != 0)
                return Check(false, "repeat continuity");
        }
    }
    if (!Check(true, "repeated clicks restart at the current height without a frame at rest")) return false;
    const ClickPress start{5, 13, 20, 20, 4, 4};
    auto press = start;
    press.Move(25, 20);
    if (!Check(!press.Release(5, 13, 20, 20), "dragging back to the pressed icon does not count as a click")) return false;
    press = start;
    if (!Check(!press.Release(7, 13, 21, 20), "release on a different button is ignored")) return false;
    press = start;
    if (!Check(!press.Release(5, 13, 20, 25), "release outside drag threshold is ignored without move events")) return false;
    press = start;
    if (!Check(!press.Release(5, 17, 20, 20) && press.Release(5, 13, 22, 20) &&
               !press.Release(5, 13, 22, 20), "only the original pointer can trigger one click")) return false;

    for (auto dpi : {1.0, 1.25, 1.5, 2.0}) {
        const auto g = FlightGeometry::At({-1668, 828, 0, 888}, 602.4, 36, 24, 24, {1.45, 0.3}, dpi);
        for (int i = 0; i <= 720; ++i) {
            const double lift = SampleClick(i, 720).lift;
            const double y = g.baseline - lift * dpi;
            if (y < 0 || y + g.height > g.bounds.bottom - g.bounds.top ||
                g.x < 0 || g.x + g.width > g.bounds.right - g.bounds.left ||
                std::abs(g.bounds.left + g.x + g.width / 2 - (-1668 + 602.7 * dpi)) > 0.001 ||
                std::abs(g.bounds.top + y + g.height - (828 + (36 - lift) * dpi)) > 0.001)
                return Check(false, "whole glyph bounds");
        }
    }
    if (!Check(true, "one target contains every row of the icon throughout flight at four DPIs")) return false;
    for (float start : {0.0f, 0.25f, 0.9f}) {
        const auto keys = FlightKeys(start);
        for (int i = 1; i < keys.size(); ++i) {
            const auto a = keys[i-1], b = keys[i];
            for (int n = 0; n <= 100; ++n) {
                const double u = n / 100.0;
                const double t = std::lerp(a.progress, b.progress, u);
                const double easing = b.rising ? 2*u - u*u : u*u;
                const double h = kClickHeightDip * std::lerp(a.lift, b.lift, easing);
                if (std::abs(h - FlightLift(t * 540, 660, start * kClickHeightDip, kClickHeightDip)) > 0.0001)
                    return Check(false, "compositor trajectory");
            }
        }
    }
    if (!Check(true, "compositor keyframes match the two Win10 parabolas including restarts")) return false;
    auto advance = [](int steps) {
        HoverMotion motion;
        motion.Follow({}, 0);
        for (int n = 1; n <= steps; ++n) motion.Follow({1.45, 4.0}, 50.0 * n / steps);
        return motion;
    };
    HoverMotion paused;
    paused.Follow({}, 0);
    const auto resumed = paused.Follow({1.45, 4.0}, 1200);
    if (!Check(resumed.scale > 1.35 && resumed.scale < 1.45,
               "first 60Hz movement after idle is snappy (>80% step) without jumping")) return false;
    auto a = advance(3), b = advance(6), c = advance(1);
    if (!Check(std::abs(a.value.scale - b.value.scale) < 1e-8 && std::abs(a.value.scale - c.value.scale) < 1e-8 &&
               a.value.scale > 1.445 && a.value.scale < 1.45,
               "snappy spring matches at 60 Hz, 120 Hz and after a delayed frame")) return false;
    for (int n = 1; n <= 100; ++n) {
        const auto p = a.Follow({1.0, -4.0}, 50.0 + n * 8);
        if (p.scale < 1 || p.scale > 1.45 || std::abs(p.shiftX) > 4) return Check(false, "spring overshoot");
    }
    return Check(!a.moving && a.value.scale == 1.0 && a.value.shiftX == -4.0,
                 "rapid reversal settles without overshoot or a persistent render loop");
}

bool TestCrossFadeMathAndArt() {
    using namespace TDockWin11;
    bool ok = Check(CrossFadeWeight(1) == 0 && CrossFadeWeight(1.03) == 0 &&
        CrossFadeWeight(1.32) == 1 && CrossFadeWeight(1.46) == 1 &&
        std::abs(CrossFadeWeight(1.175) - .5f) < 1e-6f, "CrossFade endpoints and midpoint");
    float previous = 0;
    for (int i = 0; i <= 500; ++i) {
        const float weight = CrossFadeWeight(1 + i * .001);
        if (weight < previous || weight > 1) return Check(false, "nonmonotonic CrossFade");
        previous = weight;
    }
    ok &= Check(CrossFadeWeight(1.0301) < 0.000001f && 1-CrossFadeWeight(1.3199) < .000001f,
                "CrossFade monotonicity and flat endpoint derivatives");
    auto make = [](int dim, RECT ink, Pixel color) {
        Raster r{dim, dim, std::vector<Pixel>(dim * dim)};
        for (int y = ink.top; y < ink.bottom; ++y)
            for (int x = ink.left; x < ink.right; ++x) r.pixels[y*dim+x] = color;
        return r;
    };
    const Pixel blue{200, 80, 10, 255}, wrong{0, 195, 255, 255};
    const auto native = make(30, {4, 2, 28, 26}, blue);
    Artwork art;
    art.images.push_back({make(80, {1,1,79,79}, wrong)});
    ok &= Check(!BuildInkAlignedHdIcon(native, art, 44, 44).matched,
                "wrong artwork cannot displace a live native icon");
    for (int pad : {0, 9, 20}) {
        art.images.resize(1);
        art.images.push_back({make(96, {pad,pad,96-pad,96-pad}, blue)});
        const auto match = BuildInkAlignedHdIcon(native, art, 44, 44);
        const RECT ink = detail::InkBounds(match.raster);
        ok &= Check(match.matched && match.sourceWidth == 96 && match.error == 0 &&
            ink.left == 6 && ink.top == 3 && ink.right == 41 && ink.bottom == 38 &&
            !match.raster.At(5, 3).alpha && match.raster.At(6, 3).alpha == 255,
            "optical padding maps to the same asymmetric 44px ink box");
    }
    const auto blank = make(30, {}, blue);
    ok &= Check(!BuildInkAlignedHdIcon(blank, art, 44, 44).matched &&
        !BuildInkAlignedHdIcon(native, Artwork{{{native}}}, 44, 44).matched &&
        AlphaSimilarityError(make(2,{0,0,2,2},{0,0,0,255}), make(2,{0,0,2,2},{0,0,0,63})) > 0.18,
        "transparent/undersized sources rejected and alpha contributes to matching");
    return ok;
}

bool TestSharpen() {
    using namespace TDockWin11;
    Raster bars{8, 5, std::vector<Pixel>(40)};
    constexpr uint8_t steps[8]{24,24,68,205,231,231,231,231};
    for (int i=0;i<40;++i) bars.pixels[i] = {steps[i%8],80,80,255};
    bool ok=Check(!detail::SharpenDownsample(bars,8,5,8,5) && !detail::SharpenDownsample(bars,6,4,8,5)
                  && bars.At(2,2).blue == 68, "1:1 and upsampled rasters bypass sharpening");
    ok &= Check(detail::SharpenDownsample(bars,64,40,8,5) && bars.At(2,2).blue < 68 &&
        bars.At(3,2).blue > 205 && bars.At(2,2).blue >= 24 && bars.At(3,2).blue <= 231 &&
        bars.At(4,2).green==80 && bars.At(4,2).blue==231, "3x3 clamped sharpening raises edge contrast without overshoot");

    Raster alpha{12,12,std::vector<Pixel>(144)};
    constexpr uint8_t levels[12]{0,4,8,16,20,48,64,100,164,236,255,255};
    for(int i=0; i<144; ++i) {
        auto a = levels[i%12];
        alpha.pixels[i]={a,0,a,a};
    }
    detail::SharpenDownsample(alpha,120,120,12,12);
    bool color = true;
    for (auto c : alpha.pixels) color &= c.blue == c.alpha && c.red == c.alpha && !c.green;
    ok &= Check(color && !alpha.At(0,0).alpha && alpha.At(2,0).alpha==8 &&
        std::abs(int(alpha.At(3,0).alpha)-16)<=1, "transparent gaps and soft shadows retain hue over black and white");

    // Antialiased circle with a feathered shadow, on transparent padding.
    Raster circle{44,44,std::vector<Pixel>(44*44)};
    for(int y=0; y<44; ++y) for(int x=0; x<44;++x) {
        const auto a=uint8_t(std::lround(255*std::clamp((18.5-std::hypot(x-21.5,y-21.5))*.65,0.,1.)));
        circle.pixels[y*44+x] = {a,uint8_t(a/2),uint8_t(a/4),a};
    }
    const auto before = circle;
    detail::SharpenDownsample(circle,256,256,44,44);
    bool valid = true;
    for(size_t i=0; i<circle.pixels.size(); ++i) {
        auto c=circle.pixels[i];
        valid &= c.blue == c.alpha && c.green <= c.alpha && c.red <= c.alpha &&
            std::abs(c.green-c.alpha*.5)<=1.1 && std::abs(c.red-c.alpha*.25)<=1.1 &&
            (before.pixels[i].alpha || !(c.red || c.green || c.blue || c.alpha));
    }
    ok &= Check(valid,"rounded edges remain premultiplied, with no colored fringe outside the silhouette");

    Raster original{30,30,std::vector<Pixel>(900)}, source{132,132,std::vector<Pixel>(132*132)};
    for(int y=0; y<132; ++y) for (int x=0; x<132; ++x)
        source.pixels[y*132+x] = {uint8_t(x<65 ? 30 : 210),70,80,255};
    detail::Resample(source,original.pixels.data(),30,30,30);
    const auto match=BuildInkAlignedHdIcon(original,Artwork{{{source,132,132}}},44,44,true);
    Raster expected{44,44,std::vector<Pixel>(44*44)};
    detail::Resample(source,expected.pixels.data(),44,44,44);
    auto unfiltered = expected.At(21,20);
    detail::SharpenDownsample(expected,132,132,44,44);
    ok &= Check(match.matched && match.sharpened && match.sourceWidth==132 && !match.pngBytes.empty() &&
        expected.At(21,20).blue != unfiltered.blue && match.raster.At(21,20).blue == expected.At(21,20).blue,
        "aligned HD pipeline filters once before encoding, leaving the source untouched");
    return ok;
}

bool TestPackageThemes(IWICImagingFactory* factory) {
    using namespace TDockWin11;
    namespace fs = std::filesystem;
    const auto root=fs::temp_directory_path() / (L"TDock-r6-test-"+std::to_wstring(GetCurrentProcessId())+
                                                L"-"+std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(root)) return false;
    const auto base = root / L"Contrast-Standard";
    const auto light = base / L"Theme-Light";
    const auto dark = base / L"Theme-Dark";
    fs::create_directories(light);
    fs::create_directories(dark);
    const auto a = light / L"Bag.targetsize-96_altform-unplated.png", b = dark / L"Bag.targetsize-128.png";
    auto save = [](const fs::path& p, int size, Pixel color) {
        Raster pixels{size,size,std::vector<Pixel>(size*size,color)};
        std::vector<uint8_t> bytes;
        if (!EncodeRasterToPng(pixels,bytes)) return false;
        std::ofstream file(p,std::ios::binary);
        return bool(file.write(reinterpret_cast<const char*>(bytes.data()),bytes.size()));
    };
    Artwork art;
    bool ok = save(a,96,{32,80,220,255}) && save(b,128,{52,80,220,255});
    detail::CollectPackageLogos(factory,light/L"Bag.png",art.images);
    Artwork fromDark;
    detail::CollectPackageLogos(factory,dark/L"Bag.png",fromDark.images);
    for (const auto& path : {a,b,light,dark,base,root}) fs::remove(path);
    Raster native{30,30,std::vector<Pixel>(900,Pixel{52,80,220,255})};
    auto day = BuildInkAlignedHdIcon(native,art,44,44,false,true);
    auto night = BuildInkAlignedHdIcon(native,art,44,44,false,false);
    auto fallback = BuildScreenMatchedHdIcon(nullptr,false,30,30,art,44,44,false);
    auto shell = ArtCandidate{Raster{160,160,std::vector<Pixel>(160*160,Pixel{200,0,0,255})},
                              160,160,ArtVariant::ShellIcon};
    fromDark.images.insert(fromDark.images.begin(),std::move(shell));
    auto lightFallback = BuildScreenMatchedHdIcon(nullptr,true,30,30,fromDark,44,44,false);
    ok &= Check(fromDark.images.size()==3 && lightFallback.matched && lightFallback.sourceWidth==96 &&
                lightFallback.raster.At(22,22).blue==32,
                "mixed-case theme directories and light unplated art outrank ShellIcon under occlusion");
    return Check(ok && art.images.size()==2 && day.matched && night.matched && day.sourceWidth==96 &&
                 night.sourceWidth==128 && day.raster.At(22,22).blue == 32 && night.raster.At(22,22).blue == 52 &&
                 fallback.matched && fallback.sharpened && fallback.sourceWidth ==128,
                 "theme subdirectories select the right source for native and screen matches in one cache");
}

bool TestHdIconPipelineAndShellArt() {
    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(hrCom)) return Check(false, "COM init for HD icon tests");

    // 1. KnownFolder GUID expansion (System32\notepad.exe).
    const std::wstring expanded = TDockWin11::detail::ExpandKnownFolderPath(
        L"{1AC14E77-02E7-4E5D-B744-2EB1AE5198B7}\\notepad.exe");
    bool ok = Check(expanded.size() > 15 && expanded.ends_with(L"\\notepad.exe") &&
                    (expanded[1] == L':'),
                    "KnownFolder GUID AppID expands to absolute path");

    // 2. Synthetic dark-variant vs light-variant HD candidates composited over a light taskbar patch (+1px shifted).
    auto makeIcon = [](uint8_t rBase, uint8_t gBase, uint8_t bBase) {
        TDockWin11::Raster r{128, 128, std::vector<TDockWin11::Pixel>(128 * 128, TDockWin11::Pixel{0, 0, 0, 0})};
        for (int y = 16; y < 112; ++y) {
            for (int x = 16; x < 112; ++x) {
                const uint8_t b = static_cast<uint8_t>(std::clamp(static_cast<int>(bBase) + (x - 16) / 4, 0, 255));
                const uint8_t g = gBase;
                const uint8_t red = static_cast<uint8_t>(std::clamp(static_cast<int>(rBase) + (y - 16) / 4, 0, 255));
                r.pixels[static_cast<size_t>(y) * 128 + x] = TDockWin11::Pixel{b, g, red, 255};
            }
        }
        return r;
    };

    const auto darkCand = TDockWin11::ArtCandidate{makeIcon(220, 220, 220), 96, 96, TDockWin11::ArtVariant::DarkUnplated};
    const auto lightCand = TDockWin11::ArtCandidate{makeIcon(20, 90, 200), 96, 96, TDockWin11::ArtVariant::LightUnplated};
    const auto wrongCand = TDockWin11::ArtCandidate{makeIcon(20, 220, 20), 96, 96, TDockWin11::ArtVariant::ShellIcon};

    // Synthesize a 30x30 on-screen capture of lightCand over a light taskbar bg (235, 235, 235) shifted by (+1, 0)px.
    TDockWin11::Raster down30{30, 30, std::vector<TDockWin11::Pixel>(30 * 30)};
    TDockWin11::detail::Resample(lightCand.canvas, down30.pixels.data(), 30, 30, 30);
    TDockWin11::ScreenPatch patch{};
    patch.width = 30;
    patch.height = 30;
    patch.bg = TDockWin11::Pixel{235, 235, 235, 255};
    patch.pixels.assign(30 * 30, patch.bg);
    for (int y = 0; y < 30; ++y) {
        for (int x = 0; x < 29; ++x) {
            const auto& c = down30.At(x, y);
            const int invA = 255 - c.alpha;
            patch.pixels[static_cast<size_t>(y) * 30 + (x + 1)] = TDockWin11::Pixel{
                static_cast<uint8_t>(std::min(255, static_cast<int>(c.blue) + (235 * invA + 127) / 255)),
                static_cast<uint8_t>(std::min(255, static_cast<int>(c.green) + (235 * invA + 127) / 255)),
                static_cast<uint8_t>(std::min(255, static_cast<int>(c.red) + (235 * invA + 127) / 255)),
                255
            };
        }
    }

    TDockWin11::Artwork multiArt{};
    multiArt.images = {darkCand, lightCand, wrongCand};
    const auto matched = TDockWin11::BuildScreenMatchedHdIconPng(&patch, true, 30, 30, multiArt, 44, 44);
    const bool validPngSig = matched.pngBytes.size() > 64 &&
                             matched.pngBytes[0] == 0x89 && matched.pngBytes[1] == 0x50 &&
                             matched.pngBytes[2] == 0x4E && matched.pngBytes[3] == 0x47;
    ok &= Check(matched.matched && matched.usedScreenVerify && validPngSig && matched.error < 0.05 &&
                matched.canvasWidth == 44 && matched.canvasHeight == 44 &&
                matched.raster.width == 44 && matched.raster.height == 44,
                "BuildScreenMatchedHdIcon picks matching light variant at exact 44x44 without clamping");

    // 2b. Dark UWP icon (Terminal-like): targetsize-256 has looser optical padding (76% ink) vs
    // tighter on-screen 30x30 icon (90% ink) over slightly shifted Mica dark taskbar background.
    {
        TDockWin11::Raster looseDark{256, 256, std::vector<TDockWin11::Pixel>(256 * 256, TDockWin11::Pixel{0, 0, 0, 0})};
        for (int y = 32; y < 224; ++y) {
            for (int x = 32; x < 224; ++x) {
                const bool glyph = (y > 90 && y < 170 && x > 64 && x < 140 && std::abs((y - 130) - (x - 80)) < 14);
                looseDark.pixels[static_cast<size_t>(y) * 256 + x] =
                    glyph ? TDockWin11::Pixel{235, 235, 235, 255} : TDockWin11::Pixel{48, 48, 48, 255};
            }
        }
        const TDockWin11::ArtCandidate termCand{looseDark, 192, 192, TDockWin11::ArtVariant::DarkUnplated};
        const TDockWin11::Raster tightRef = TDockWin11::detail::ReframeCandidateCanvas(termCand, 0.90);
        TDockWin11::Raster downTerm{30, 30, std::vector<TDockWin11::Pixel>(30 * 30)};
        TDockWin11::detail::Resample(tightRef, downTerm.pixels.data(), 30, 30, 30);
        TDockWin11::ScreenPatch termPatch{};
        termPatch.width = 30;
        termPatch.height = 30;
        termPatch.bg = TDockWin11::Pixel{28, 28, 28, 255};
        termPatch.pixels.resize(30 * 30);
        for (int i = 0; i < 900; ++i) {
            const auto& c = downTerm.pixels[i];
            const int invA = 255 - c.alpha;
            // Simulate +10 Mica background luminance variance behind the icon.
            termPatch.pixels[i] = TDockWin11::Pixel{
                static_cast<uint8_t>(std::min(255, static_cast<int>(c.blue) + (38 * invA + 127) / 255)),
                static_cast<uint8_t>(std::min(255, static_cast<int>(c.green) + (38 * invA + 127) / 255)),
                static_cast<uint8_t>(std::min(255, static_cast<int>(c.red) + (38 * invA + 127) / 255)),
                255
            };
        }
        TDockWin11::Artwork termArt{};
        termArt.images = {termCand};
        const auto termMatch = TDockWin11::BuildScreenMatchedHdIcon(&termPatch, false, 30, 30, termArt, 44, 44, false);
        ok &= Check(termMatch.matched && termMatch.raster.width == 44 && termMatch.pngBytes.empty() && termMatch.error < 0.08,
                    "Reframing matches dark Terminal-like UWP icon cleanly without PNG encode overhead");
    }

    // 3. Reject completely mismatched candidate on screen verify.
    TDockWin11::Artwork wrongArt{};
    wrongArt.images = {wrongCand};
    const auto rejected = TDockWin11::BuildScreenMatchedHdIconPng(&patch, true, 30, 30, wrongArt, 44, 44);
    ok &= Check(!rejected.matched && rejected.bestCandidateError >= 0.22,
                "BuildScreenMatchedHdIconPng rejects mismatched HD candidate safely");

    // 4. Occluded taskbar theme fallback (null ScreenPatch) still produces valid HD PNG.
    const auto fallback = TDockWin11::BuildScreenMatchedHdIconPng(nullptr, false, 30, 30, multiArt, 44, 44);
    ok &= Check(fallback.matched && !fallback.usedScreenVerify && fallback.pngBytes.size() > 64,
                "Occluded taskbar falls back cleanly to theme-matched HD variant");

    // 4b. Background thread with NO prior COM initialization still encodes PNG via ScopedComInit.
    {
        bool bgOk = false;
        std::thread worker([&]() {
            const auto bgMatch = TDockWin11::BuildScreenMatchedHdIconPng(&patch, true, 30, 30, multiArt, 44, 44);
            bgOk = bgMatch.matched && bgMatch.pngBytes.size() > 64 &&
                   bgMatch.pngBytes[0] == 0x89 && bgMatch.pngBytes[1] == 0x50;
        });
        worker.join();
        ok &= Check(bgOk, "EncodeRasterToPng succeeds on uninitialized background worker thread");
    }

    // 5. Verify SHCreateMemStream -> CreateRandomAccessStreamOverStream works cleanly for LoadedImageSurface.
    {
        IStream* rawMem = SHCreateMemStream(matched.pngBytes.data(), static_cast<UINT>(matched.pngBytes.size()));
        TDockWin11::detail::Com<IStream> memStream(rawMem);
        winrt::Windows::Storage::Streams::IRandomAccessStream ras{nullptr};
        const HRESULT hrRas = rawMem ? CreateRandomAccessStreamOverStream(
            memStream.get(), BSOS_DEFAULT,
            winrt::guid_of<winrt::Windows::Storage::Streams::IRandomAccessStream>(),
            winrt::put_abi(ras)) : E_FAIL;
        ok &= Check(SUCCEEDED(hrRas) && ras && ras.CanRead() && ras.Size() == matched.pngBytes.size(),
                    "SHCreateMemStream -> CreateRandomAccessStreamOverStream exposes full PNG stream");
    }

    // 6. Real Windows Shell AppsFolder icon load (File Explorer, Edge, Settings).
    IWICImagingFactory* rawFactory = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&rawFactory)))) {
        TDockWin11::detail::Com<IWICImagingFactory> factory(rawFactory);
        ok &= TestPackageThemes(factory.get());
        auto explorerArt = TDockWin11::detail::LoadArtForAppId(factory.get(), L"Microsoft.Windows.Explorer");
        ok &= Check(explorerArt && !explorerArt->images.empty() &&
                    explorerArt->images.front().inkWidth >= 64 && explorerArt->images.front().inkHeight >= 64,
                    "LoadArtForAppId retrieves real >=64px Shell HD icon for File Explorer");

        auto settingsArt = TDockWin11::detail::LoadArtForAppId(
            factory.get(), L"windows.immersivecontrolpanel_cw5n1h2txyewy!microsoft.windows.immersivecontrolpanel");
        ok &= Check(settingsArt && !settingsArt->images.empty() &&
                    std::max(settingsArt->images.front().inkWidth, settingsArt->images.front().inkHeight) >= 64,
                    "LoadArtForAppId retrieves real >=64px package/Shell HD icon for Settings");
    } else {
        ok &= Check(false, "WIC factory creation");
    }

    CoUninitialize();
    return ok;
}

bool TestMultiMonitorAndRediscovery() {
    using namespace TDockWin11;
    const HWND hPrimary = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1001));
    const HWND hSec1 = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x2002));
    const HWND hSec2 = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x3003));
    const std::vector<TrayCandidate> sameRes = {
        {hPrimary, 1920, 60, true},
        {hSec1, 1920, 60, false},
        {hSec2, 1920, 60, false},
    };

    bool ok = true;
    // 1. Exact DesktopWindowXamlSource-bound HWND always wins, even on identical-resolution monitors.
    ok &= Check(SelectTrayWindow(hSec2, true, 1920, 60, sameRes, {hPrimary}) == hSec2 &&
                SelectTrayWindow(hSec1, true, 1920, 60, sameRes, {hPrimary, hSec2}) == hSec1,
                "SelectTrayWindow prefers exact DesktopWindowXamlSource bound HWND on same-resolution displays");

    // 2. Without bound HWND, unclaimed exclusion prevents two taskbars from colliding onto primary tray.
    std::vector<HWND> claimed;
    const HWND first = SelectTrayWindow(nullptr, false, 1920, 60, sameRes, claimed);
    claimed.push_back(first);
    const HWND second = SelectTrayWindow(nullptr, false, 1920, 60, sameRes, claimed);
    claimed.push_back(second);
    const HWND third = SelectTrayWindow(nullptr, false, 1920, 60, sameRes, claimed);
    ok &= Check(first == hPrimary && second == hSec1 && third == hSec2,
                "SelectTrayWindow assigns distinct HWNDs across 3 identical-resolution monitors without collision");

    // 3. Parent handle chain resolves TaskbarFrame -> DesktopWindowXamlSource -> exact tray HWND.
    std::unordered_map<uint64_t, uint64_t> parentOf = {
        {101, 100}, {102, 101}, {103, 102},  // Primary island chain
        {201, 200}, {202, 201}, {203, 202},  // Secondary island chain
        {301, 302}, {302, 301}               // Cycle guard
    };
    std::unordered_map<uint64_t, HWND> sources = {{100, hPrimary}, {200, hSec1}};
    ok &= Check(ResolveTrayFromHandleChain(103, parentOf, sources) == hPrimary &&
                ResolveTrayFromHandleChain(203, parentOf, sources) == hSec1 &&
                ResolveTrayFromHandleChain(301, parentOf, sources) == nullptr &&
                ResolveTrayFromHandleChain(999, parentOf, sources) == nullptr,
                "ResolveTrayFromHandleChain maps each TaskbarFrame handle to its exact host tray HWND");

    // 4. Rediscovery triggers on Unloaded, hotplugged secondary monitor, or zero active taskbars,
    //    and stays quiet when steady.
    const std::vector<HWND> oneTray = {hPrimary};
    const std::vector<HWND> twoTrays = {hPrimary, hSec1};
    ok &= Check(!NeedsTrayRediscovery(1, 0, 0, oneTray, oneTray),
                "NeedsTrayRediscovery stays false in steady single-monitor state");
    ok &= Check(!NeedsTrayRediscovery(2, 1, 1, twoTrays, twoTrays),
                "NeedsTrayRediscovery stays false in steady dual-monitor state");
    ok &= Check(NeedsTrayRediscovery(1, 2, 1, oneTray, oneTray),
                "NeedsTrayRediscovery triggers after TaskbarFrame Unloaded (DPI/layout rebuild)");
    ok &= Check(NeedsTrayRediscovery(1, 0, 0, oneTray, twoTrays),
                "NeedsTrayRediscovery triggers when a new secondary monitor taskbar appears");
    ok &= Check(NeedsTrayRediscovery(0, 0, 0, oneTray, oneTray),
                "NeedsTrayRediscovery triggers when zero active taskbars remain while a tray is visible");
    return ok;
}

}  // namespace

bool TestXamlVisuals();

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (!TestFixedPointStability()) return 1;
    if (!TestSweepContinuityAndSmallIcons()) return 1;
    if (!TestPlateau() || !TestRapidReentryRamp()) return 1;
    if (!TestControlProtocolRoundTrip()) return 1;
    if (!TestPerButtonSpanHitTest()) return 1;
    if (!TestBounceTiming() || !TestClickMotion()) return 1;
    if (!TestMultiMonitorAndRediscovery()) return 1;
    if (!TestCrossFadeMathAndArt() || !TestSharpen() || !TestHdIconPipelineAndShellArt()) return 1;
    if (!TestXamlVisuals()) return 1;
    std::puts("ALL WIN11 TESTS PASSED.");
    return 0;
}
