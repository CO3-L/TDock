#include "Win11ButtonTrack.h"
#include "Win11SurfaceDevice.h"
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.Xaml.Media.Imaging.h>
#include <windows.ui.xaml.hosting.desktopwindowxamlsource.h>
#include <cstdio>

namespace {
using namespace TDockWin11::xaml;

void Check(bool ok, const char* message) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", message);
    if (!ok) throw winrt::hresult_error(E_FAIL);
}

// Read only the small test patch on our no-activate island. This verifies the
// presented desktop pixels, not just the requested Composition property values.
void PumpFor(DWORD ms) {
    const auto end = GetTickCount64() + ms;
    do {
        MSG msg;
        while (GetTickCount64() < end && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(4);
    } while (GetTickCount64() < end);
}

template <typename Async> auto WaitUi(const Async& op) {
    const auto start = GetTickCount64();
    while (op.Status() == winrt::Windows::Foundation::AsyncStatus::Started) {
        if (GetTickCount64() - start > 4000) throw winrt::hresult_error(E_FAIL);
        PumpFor(5);
    }
    return op.GetResults();
}

TDockWin11::Raster ReadPatch(HWND host, int x, int y, int size) {
    PumpFor(115);
    POINT origin{x,y};
    ClientToScreen(host, &origin);
    HDC screen = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(screen);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = size;
    info.bmiHeader.biHeight = -size;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    auto old = SelectObject(dc, bmp);
    bool ok = bits && BitBlt(dc, 0, 0, size, size, screen, origin.x, origin.y, SRCCOPY | CAPTUREBLT);
    GdiFlush();
    TDockWin11::Raster r{size, size, std::vector<TDockWin11::Pixel>(size*size)};
    if (ok) std::memcpy(r.pixels.data(), bits, size * size * 4);
    SelectObject(dc, old);
    DeleteObject(bmp);
    DeleteDC(dc);
    ReleaseDC(nullptr, screen);
    winrt::check_bool(ok);
    return r;
}

double Diff(const TDockWin11::Raster& a, const TDockWin11::Raster& b, const char* label) {
    int total = 0, maximum = 0, different = 0;
    for (size_t i = 0; i < a.pixels.size(); ++i) {
        auto l = a.pixels[i], r = b.pixels[i];
        const int d[] = {std::abs(l.red - r.red), std::abs(l.blue - r.blue), std::abs(l.green - r.green)};
        total += d[0] + d[1] + d[2];
        maximum = std::max({maximum, d[0], d[1], d[2]});
        different += (d[0] || d[1] || d[2]);
    }
    double mean = total / (a.pixels.size() * 3.0);
    std::printf("%s: meanDiff=%.4f maxChDiff=%d diff=%zu/%zu\n",
                label, mean, maximum, size_t(different), a.pixels.size());
    return mean;
}

void TestPresentedCrossFade(const DesktopWindowXamlSource& source, HWND host) {
    Grid button, panel;
    button.Background(SolidColorBrush(winrt::Windows::UI::Colors::Black()));
    panel.Name(L"IconPanel");
    Image ic;
    ic.Name(L"Icon");
    ic.Width(24);
    ic.Height(24);
    ic.Stretch(Stretch::Fill);
    panel.Children().Append(ic);
    button.Children().Append(panel);
    source.Content(button);
    const int testX = std::max(0,(GetSystemMetrics(SM_CXSCREEN)-88)/2);
    const int testY = std::max(0,(GetSystemMetrics(SM_CYSCREEN)-96)/2);
    SetWindowPos(host, HWND_TOPMOST, testX, testY, 88, 96, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    PumpFor(125);
    const double dpi = button.XamlRoot().RasterizationScale();
    const int side = int(std::lround(24*dpi));
    auto makeBitmap = [side](bool green) {
        Imaging::WriteableBitmap bitmap(side, side);
        auto buffer = bitmap.PixelBuffer();
        auto pixels = reinterpret_cast<TDockWin11::Pixel*>(buffer.data());
        for (int y = 0; y < side; ++y) for (int x = 0; x < side; ++x) {
            const bool edge = x < 2 || y < 2 || x >= side - 2 || y >= side - 2;
            pixels[y*side+x] = edge ? TDockWin11::Pixel{} : green ? TDockWin11::Pixel{0,240,0,255} :
                TDockWin11::Pixel{static_cast<uint8_t>((x+y)%2*32), 0, 240, 255};
        }
        bitmap.Invalidate();
        return bitmap;
    };
    ic.Source(makeBitmap(false));
    button.UpdateLayout();
    auto visual = ElementCompositionPreview::GetElementVisual(ic);
    auto compositor = visual.Compositor();
    ElementCompositionPreview::GetElementVisual(button).Clip(compositor.CreateInsetClip());
    PumpFor(330);
    auto matrix = visual.TransformMatrix();
    ButtonTrack t;
    Check(t.ResolveParts(button, false, dpi) && t.sourceChangedToken.has_value(),
        "presented Image registers Source watcher");
    t.bounds = {0, 0, button.ActualWidth(), button.ActualHeight()};
    const int x = int(std::lround(t.baseIconBtnX*dpi)), y = int(std::lround(t.baseIconBtnY*dpi));
    const int peak = TDockWin11::PeakPixelSize(24, t.baseIconBtnY, dpi);
    const double scale = double(peak) / (24*dpi);
    std::printf("Desktop test dpi=%.2f native=%d peak=%d origin=%d,%d\n", dpi, side, peak, x, y);
    auto before = ReadPatch(host, x, y, side);
    const auto sample = before.At(side/2, side/2);
    std::printf("DWM reference center rgb=%d,%d,%d, window dpi=%u, size=%.2fx%.2f, visible=%d\n",
                sample.red, sample.green, sample.blue, GetDpiForWindow(host), button.ActualWidth(),
                button.ActualHeight(), IsWindowVisible(host));
    Check(sample.red > 210 && sample.green < 30, "native DWM sample is visible before comparison");
    Imaging::RenderTargetBitmap capture;
    WaitUi(capture.RenderAsync(ic));
    auto bytes = WaitUi(capture.GetPixelsAsync());
    auto raster = CapturedIcon(capture, bytes);
    Check(raster && raster.width == side && raster.height == side && raster.At(0,0).alpha == 0 &&
          raster.At(side/2,side/2).red > 210, "RenderTargetBitmap reads transparent BGRA icon at physical size");

    SurfaceDevice device;
    Check(device.EnsureReady(compositor), "DWM comparison graphics device ready");
    TDockWin11::Raster hd{peak, peak, std::vector<TDockWin11::Pixel>(peak*peak)};
    for (int j = 0; j < peak*peak; ++j)
        hd.pixels[j] = TDockWin11::Pixel{240, static_cast<uint8_t>(j%2*100), 0, 255};
    auto surface = device.UploadRaster(hd);
    auto factory = CreateCrossFadeFactory(compositor);
    Check(factory && surface && t.BindCrossFade(factory, surface, {256,256,1}) && t.bindings == 1 &&
          t.nativeVisualSurface.SourceSize().x == 24 && t.nativeSurfaceBrush.SnapToPixels(),
          "live native input and HD input bind to one effect at DIP size");
    const auto sprite = t.compositeSprite;
    float3 info{};
    Check(sprite.Properties().TryGetVector3(TDockWin11::kArtworkProperty,info) == CompositionGetValueStatus::Succeeded &&
          info.x == 256 && info.y == 256 && info.z == 1, "HD checker can read source size and filter state on the bound sprite");
    auto rest = ReadPatch(host, x, y, side);
    Check(Diff(before, rest, "DWM native vs Weight=0") < .5, "native appearance at weight zero");
    const auto base = t.baseIconBtnY;
    Check(t.ResolveParts(button, false, dpi) && t.baseIconBtnY == base && visual.TransformMatrix().m42 < -48,
          "parked source does not contaminate layout coordinates");
    t.ApplyTransform({1.175, 0});
    auto mixed = ReadPatch(host, x, y, side).At(side/2,side/2);
    std::printf("Midpoint rgb=%d,%d,%d\n", mixed.red, mixed.green, mixed.blue);
    Check(std::abs(mixed.red-120) < 10 && mixed.blue >= 110 && mixed.blue < 150,
          "DWM midpoint blends both inputs without double-opacity darkening");
    t.ApplyTransform({scale, 0});
    const int px = int(std::lround(x + (side-peak)*.5)), py = y + side-peak;
    auto full = ReadPatch(host, px, py, peak);
    Check(full.At(peak/2,peak/2).blue > 210 && full.At(peak/2,peak/2).red < 15,
          "peak zoom presents HD source");
    // The same transform and HD surface through a direct brush is the r1 reference.
    sprite.Brush(t.hdSurfaceBrush);
    auto direct = ReadPatch(host, px, py, peak);
    sprite.Brush(t.crossFadeBrush);
    Check(Diff(full, direct, "DWM peak vs direct HD") < 1.0, "peak preserves the direct HD brush detail");
    // Keep the same stripes and surface while varying only the physical
    // cursor distance. Avoid comparing clipped patches on very large DPIs.
    if (px >= 5 && py >= 0 && px+peak+5 <= 88 && py+peak <= 96 && !(peak&1)) {
        bool sharp = true;
        for (double dx : {-8.,-4.,0.,4.,8.}) {
            auto h=TDockWin11::ComputeIconHover(0,10,12,24,24,22+dx,1,44,scale);
            t.ApplyTransform({h.scale,h.shiftX});
            const auto offset=ReadPatch(host,px+int(std::lround(h.shiftX*dpi)),py,peak);
            // Measure stripe modulation independent of which pixel a half-pixel tie snaps to.
            for(int col=4; col<peak-5; ++col) {
                const auto p=offset.At(col,peak/2), q=offset.At(col+1,peak/2);
                sharp &= p.blue>225 && p.red<10 && std::abs(int(p.green)-q.green)>=98;
            }
        }
        Check(sharp,"DWM preserves 1px detail across the full plateau, including off-center horizontal travel");
    }
    // Sample native, transition, peak and pause on the actual compositor.
    bool visible=true;
    for(double dx : {-88.,-58.,-42.,-16.,-8.,0.,8.,16.,42.,58.,88.}) {
        auto h=TDockWin11::ComputeIconHover(0,10,12,24,24,22+dx,1,44,scale);
        t.ApplyTransform({h.scale,h.shiftX});
        auto p=ReadPatch(host,x,y,side).At(side/2,side/2);
        // Native blue alternates between 0 and 32, HD blue is 240.
        const double mix=t.appliedWeight;
        visible &= std::abs(p.red-240*(1-mix))<6 && p.blue>=240*mix-6 &&
                   p.blue<=240*mix+32*(1-mix)+6 && sprite.IsVisible() && sprite==t.compositeSprite;
    }
    Check(visible, "DWM sweep samples keep one visible icon without a white or blank sample");
    for(int repeat=0;repeat<4;++repeat) {
        t.ApplyTransform({scale,0});
        auto shown=ReadPatch(host,px,py,peak).At(peak/2,peak/2);
        t.Pause();
        auto paused=ReadPatch(host,x,y,side).At(side/2,side/2);
        if(shown.blue<225 || paused.red<225 || !sprite.IsVisible() || t.bindings!=1)
            throw winrt::hresult_error(E_FAIL);
    }
    Check(true, "DWM pause and resume cycles keep one sprite and the correct source at both endpoints");
    t.Pause();
    Check(t.bindings == 1 && t.compositeSprite == sprite && t.appliedWeight == 0 &&
          Diff(before, ReadPatch(host, x, y, side), "DWM paused vs native") < .5,
          "pause returns to native pixels without rebinding");
    t.ApplyTransform({1.175, 0});
    auto brush = t.FlightBrush(true);
    auto gen = t.hdGen;
    ic.Source(makeBitmap(true));
    t.ApplyTransform({scale, 0});
    float weight = -1;
    t.flightEffect.Properties().TryGetScalar(kWeightPath, weight);
    Check(t.hdStale && !t.CanUseHd() && !t.appliedWeight && !weight && gen != t.hdGen,
          "Source change invalidates pending work, hover and flight HD even at peak");
    Check(sprite.Properties().TryGetVector3(TDockWin11::kArtworkProperty, info) == CompositionGetValueStatus::Succeeded &&
          info.x == 0 && info.z == 0, "source changes also invalidate old HD diagnostics");
    auto fresh = ReadPatch(host, x, y, side).At(side/2,side/2);
    Check(fresh.green > 210 && fresh.blue < 20, "parked source follows live Image update on desktop");
    t.Rest();
    Check(t.BindCrossFade(factory, surface) && t.CanUseHd() && t.compositeSprite == sprite &&
          t.bindings == 1, "revalidated source2 updates without replacing the sprite");
    t.Detach();
    auto after = ReadPatch(host, x, y, side);
    gen = t.hdGen;
    ic.Source(makeBitmap(false));
    Check(after.At(side/2,side/2).green > 210 && visual.TransformMatrix() == matrix && gen == t.hdGen &&
          !ElementCompositionPreview::GetElementChildVisual(panel), "detach restores latest native source and revokes callback");
}

void TestPresentedBackplate(const DesktopWindowXamlSource& source, HWND host) {
    using winrt::Windows::UI::Colors;
    Grid root, button, panel;
    root.Background(SolidColorBrush(Colors::Black()));
    button.Width(44);
    button.Height(48);
    button.Background(SolidColorBrush(Colors::Transparent()));
    panel.Name(L"IconPanel");
    Border plate, icon;
    plate.Name(L"BackgroundElement");
    plate.Width(40);
    plate.Height(40);
    plate.Background(SolidColorBrush(Colors::White()));
    icon.Name(L"Icon");
    icon.Width(24);
    icon.Height(24);
    panel.Children().Append(plate);
    panel.Children().Append(icon);
    button.Children().Append(panel);
    root.Children().Append(button);
    source.Content(root);
    PumpFor(110);
    root.UpdateLayout();
    auto vis = ElementCompositionPreview::GetElementVisual(plate);
    const auto original = vis.Clip();
    ButtonTrack t;
    Check(t.ResolveParts(button, false, root.XamlRoot().RasterizationScale()),
          "presented 44x48 taskbar button includes a 40x40 activation plate");
    auto transition = [&](float from, float to) {
        auto anim = vis.Compositor().CreateScalarKeyFrameAnimation();
        anim.InsertKeyFrame(0, from);
        anim.InsertKeyFrame(1, to);
        anim.Duration(std::chrono::milliseconds(60));
        anim.StopBehavior(AnimationStopBehavior::SetToFinalValue);
        vis.StartAnimation(L"Opacity", anim);
        PumpFor(120);
    };
    auto sample = [&](int expected, const char* state) {
        const auto p = ReadPatch(host,42,46,4).At(2,2);
        std::printf("DWM plate %s rgb=%d,%d,%d\n",state,p.red,p.green,p.blue);
        return p.red==expected && p.green==expected && p.blue==expected;
    };
    vis.Opacity(0);
    t.SetBackplatesSuppressed(true);
    Check(t.HasSuppressedBackplates() && sample(0,"inactive"), "inactive plate accepts temporary clip");
    transition(0,1);
    t.SetBackplatesSuppressed(true);
    Check(sample(0,"activated under clip"), "activation completes invisibly behind the clip");
    bool hit = true;
    for (float x : {1.f, 5.f, 39.f, 43.f}) for (float y : {1.f, 6.f, 42.f, 47.f}) {
        auto point = button.TransformToVisual(root).TransformPoint({x,y});
        if (point.X<0 || point.X>=root.ActualWidth() || point.Y<0 || point.Y>=root.ActualHeight()) continue;
        bool found = false;
        for (const auto& el : VisualTreeHelper::FindElementsInHostCoordinates(point,root))
            if (el == button || el == panel) found = true;
        hit &= found;
    }
    Check(hit, "transparent button retains XAML corner and edge hits while the plate is clipped");
    t.SetBackplatesSuppressed(false);
    Check(vis.Clip()==original && sample(255,"pointer exit"), "pointer exit reveals newly active white plate");
    t.SetBackplatesSuppressed(true);
    transition(1,0);
    t.Pause();
    Check(vis.Clip()==original && sample(0,"deactivated and paused"), "pause preserves deactivation under clip");
    t.SetBackplatesSuppressed(true);
    transition(0,1);
    t.Pause();
    Check(vis.Clip()==original && sample(255,"activated and paused"), "pause reveals newly active white plate");
    vis.Opacity(0);
    t.SetBackplatesSuppressed(true);
    transition(0,1);
    t.Detach();
    Check(!t.hideBackplateClip && vis.Clip()==original && sample(255,"activated and detached"),
          "exit reveals the latest activation and releases the temporary clip");
}

void TestNativeImage(const DesktopWindowXamlSource& source) {
    Grid button, panel;
    panel.Name(L"IconPanel");
    Image icon;
    icon.Name(L"Icon");
    icon.Width(24);
    icon.Height(24);
    Imaging::WriteableBitmap first(30, 30), updated(30, 30);
    icon.Source(first);
    panel.Children().Append(icon);
    button.Children().Append(panel);
    source.Content(button);
    button.UpdateLayout();
    button.Measure({44, 48});
    button.Arrange({0, 0, 44, 48});

    const auto original = ElementCompositionPreview::GetElementVisual(icon);
    const auto matrix = original.TransformMatrix();
    ButtonTrack track;
    Check(track.ResolveParts(button, false, 1.25), "resolve a native 30px Image at 125% DPI");
    const auto brush = track.FlightBrush(false).as<CompositionSurfaceBrush>();
    const auto live = brush.Surface().as<CompositionVisualSurface>();
    Check(live.SourceVisual() == original, "bounce samples the same live visual as hover");

    const double peak = TDockWin11::PeakAlignedScale(24, 12, 1.25);
    for (int i = 0; i < 100; ++i) {
        if (i == 50) icon.Source(updated); // Explorer changes the running app's image.
        for (double scale : {1.005, 1.015, 1.02, peak, 1.01}) {
            track.ApplyTransform({scale, i % 2 ? 1.0 : -1.0});
            if (icon.Source() != (i < 50 ? first : updated) || original.Opacity() != 1.0f ||
                std::abs(original.TransformMatrix().m11 - scale) > 1e-5 ||
                track.crossFadeBound || ElementCompositionPreview::GetElementChildVisual(panel))
                throw winrt::hresult_error(E_FAIL);
        }
        track.Rest();
        if (original.TransformMatrix() != matrix) throw winrt::hresult_error(E_FAIL);
    }
    Check(!track.bindings && live.SourceVisual() == original && icon.Source() == updated,
          "100 native sweeps keep the live source, including an app icon update");
    track.ApplyTransform({peak, 0});
    track.Detach();
    Check(icon.Source() == updated && original.TransformMatrix() == matrix &&
          original.Opacity() == 1.0f && !ElementCompositionPreview::GetElementChildVisual(panel),
          "disabling mid-hover preserves the latest source and restores the original pose");
}

void TestButton(const DesktopWindowXamlSource& source, HWND hostHwnd) {
    Grid button, panel;
    panel.Name(L"IconPanel");
    button.Children().Append(panel);
    Border bg, hidden, delayedPlate, badge, icon, indicator;
    bg.Name(L"BackgroundElement");
    hidden.Width(40);
    hidden.Height(40);
    // Simulate an unnamed Border whose layout hasn't completed on the first pass (0x0 -> 40x40 later).
    delayedPlate.Width(0);
    delayedPlate.Height(0);
    badge.Width(8);
    badge.Height(8);
    icon.Name(L"Icon");
    icon.Width(24);
    icon.Height(24);
    icon.Background(SolidColorBrush(winrt::Windows::UI::Colors::Blue()));
    indicator.Name(L"RunningIndicator");
    indicator.Width(6);
    indicator.Height(3);
    for (const auto& child : {bg, hidden, delayedPlate, badge, icon, indicator}) panel.Children().Append(child);
    source.Content(button);
    PumpFor(65);
    button.UpdateLayout();
    button.Measure({44, 48});
    button.Arrange({0, 0, 44, 48});

    auto visual = ElementCompositionPreview::GetElementVisual(icon);
    auto bgVisual = ElementCompositionPreview::GetElementVisual(bg);
    auto hiddenVisual = ElementCompositionPreview::GetElementVisual(hidden);
    auto delayedVisual = ElementCompositionPreview::GetElementVisual(delayedPlate);
    auto indicatorVisual = ElementCompositionPreview::GetElementVisual(indicator);
    auto panelVisual = ElementCompositionPreview::GetElementVisual(panel);
    auto panelMatrix = panelVisual.TransformMatrix();
    auto indicatorMatrix = indicatorVisual.TransformMatrix();
    auto original = visual.TransformMatrix();
    visual.Opacity(0.8f);
    bgVisual.Opacity(0.6f);
    hiddenVisual.IsVisible(false);

    ButtonTrack track;
    std::printf("Island layout %.1fx%.1f, icon %.1fx%.1f\n", button.ActualWidth(), button.ActualHeight(),
                icon.ActualWidth(), icon.ActualHeight());
    Check(track.ResolveParts(button, false, 1.0) && track.cachedIconW == 24,
          "XAML Island resolves the 24 DIP icon inside IconPanel");

    const auto originalClip = bgVisual.Compositor().CreateInsetClip(1,1,1,1);
    bgVisual.Clip(originalClip);
    track.SetBackplatesSuppressed(true);
    Check(!track.HasSuppressedBackplates() && bgVisual.Clip()==originalClip && bgVisual.Opacity()==0.6f,
          "a plate that may be the sole hit target stays native");
    panel.Background(SolidColorBrush(winrt::Windows::UI::Colors::Transparent()));
    track.SetBackplatesSuppressed(true);
    Check(track.hideBackplateClip && bgVisual.Clip()==track.hideBackplateClip && bgVisual.IsVisible() &&
          bgVisual.Opacity()==0.6f && bg.IsHitTestVisible() && !hiddenVisual.IsVisible() &&
          !hiddenVisual.Clip() && !ElementCompositionPreview::GetElementVisual(badge).Clip() &&
          !indicatorVisual.Clip() && !visual.Clip(),
          "only visible backplates are clipped, with badge, indicator, icon and opacity preserved");
    bgVisual.Opacity(1.0f);
    track.SetBackplatesSuppressed(true);
    Check(bgVisual.Opacity()==1.0f && bgVisual.Clip()==track.hideBackplateClip,
          "hover respects Explorer opacity updates without re-locking them");

    // Delayed layout of unnamed 40x40 backplate Border gets picked up on next ResolveParts.
    delayedPlate.Width(40);
    delayedPlate.Height(40);
    button.UpdateLayout();
    PumpFor(45);
    button.Measure({44, 48});
    button.Arrange({0, 0, 44, 48});
    Check(track.ResolveParts(button, false, 1.0), "ResolveParts rescans delayed-layout backplates");
    track.SetBackplatesSuppressed(true);
    Check(delayedVisual.Clip()==track.hideBackplateClip && delayedVisual.Opacity()==1.0f,
          "delayed unnamed backplate reuses the suppression clip");

    track.SetBackplatesSuppressed(false);
    Check(bgVisual.IsVisible() && bgVisual.Opacity()==1.0f && !hiddenVisual.IsVisible() &&
          bgVisual.Clip()==originalClip && !delayedVisual.Clip() && delayedVisual.Opacity()==1.0f,
          "original clips and latest opacity survive hiding and release");
    track.SetBackplatesSuppressed(true);
    const auto newClip = bgVisual.Compositor().CreateInsetClip(2,2,2,2);
    bgVisual.Clip(newClip);
    track.SetBackplatesSuppressed(true);
    track.Pause();
    Check(bgVisual.Clip()==newClip && !delayedVisual.Clip() && !track.HasSuppressedBackplates(),
          "pause never overwrites a replacement clip supplied by Explorer");

    Check(track.ApplyTransform({1.4, 3}) && !track.ApplyTransform({1.4, 3}),
          "stationary hover does not submit redundant transforms");
    auto matrix = visual.TransformMatrix();
    Check(std::abs(matrix.m11 - 1.4f) < 1e-5 && std::abs(matrix.m41 + 1.8f) < 1e-5 &&
          std::abs(matrix.m42 + 9.6f) < 1e-5 && panelVisual.TransformMatrix() == panelMatrix &&
          indicatorVisual.TransformMatrix() == indicatorMatrix,
          "icon scales around its bottom while panel and indicator stay put");

    // Verify Direct2D CompositionGraphicsDevice upload and device-loss recovery.
    SurfaceDevice surfaceDevice;
    Check(surfaceDevice.EnsureReady(visual.Compositor()) && surfaceDevice.Ready(),
          "SurfaceDevice initializes D3D11 + D2D1 CompositionGraphicsDevice on XAML Island Compositor");
    TDockWin11::Raster sample44{44, 44, std::vector<TDockWin11::Pixel>(44 * 44, TDockWin11::Pixel{220, 120, 40, 255})};
    auto d2dSurf = surfaceDevice.UploadRaster(sample44);
    Check(d2dSurf && d2dSurf.SizeInt32().Width == 44 && d2dSurf.SizeInt32().Height == 44,
          "SurfaceDevice synchronously uploads the original 44x44 raster");
    int replacements = 0;
    bool redrawn = false;
    surfaceDevice.SetDeviceReplacedCallback([&] {
        ++replacements;
        redrawn = surfaceDevice.RedrawRaster(d2dSurf,sample44);
    });
    Check(surfaceDevice.RecoverDevice(), "SurfaceDevice can replace a rendering device");
    for(int j=0;j<60 && replacements==0;++j) PumpFor(10);
    PumpFor(65);
    surfaceDevice.SetDeviceReplacedCallback({});
    std::printf("RenderingDeviceReplaced callbacks=%d, redrawn=%d\n", replacements, int(redrawn));
    Check(replacements==1 && redrawn, "a single replacement redraws cached pixels once without creating another device");

    auto factory = CreateCrossFadeFactory(visual.Compositor());
    track.Rest();
    // The Start button must never use the bitmap pipeline or replace its player.
    {
        ButtonTrack start;
        Check(start.ResolveParts(button,true,1.0) && !start.BindCrossFade(factory,d2dSurf) &&
              !ElementCompositionPreview::GetElementChildVisual(panel) && !start.sourceChangedToken,
              "Start always keeps its native visual and rejects HD artwork");
        start.Detach();
    }
    Check(!track.BindCrossFade(factory, d2dSurf) && visual.Opacity() == 0.8f &&
          !ElementCompositionPreview::GetElementChildVisual(panel),
          "native fades defer binding without forcing opacity");
    visual.Opacity(1.0f);
    Check(track.BindCrossFade(factory, d2dSurf) && visual.TransformMatrix().m42 < -48 &&
          visual.Opacity() == 1 && !track.compositeSprite.IsHitTestVisible(),
          "single visible composite parks only the live source");
    auto sprite = track.compositeSprite;
    for (int i = 0; i < 100; ++i) {
        for (double zoom : {1.005,1.02,1.03,1.04,1.175,1.32,1.4667,1.2,1.005}) {
            track.ApplyTransform({zoom, i%2 ? 0.5 : -0.5});
            if (!sprite.IsVisible() || track.bindings != 1 || visual.Opacity() != 1 ||
                std::abs(track.appliedWeight - TDockWin11::CrossFadeWeight(zoom)) > .0021)
                throw winrt::hresult_error(E_FAIL);
        }
        track.Rest();
        if (!sprite.IsVisible() || track.appliedWeight || track.compositeSprite != sprite ||
            sprite.TransformMatrix() != float4x4::identity()) throw winrt::hresult_error(E_FAIL);
    }
    Check(track.bindings == 1, "100 hover/sweep/rest cycles keep a single visible sprite");
    const double peakScale=TDockWin11::PeakAlignedScale(24,12,1.25);
    Check(!track.appliedWeight && track.FlightBrush(true)==track.nativeFlightBrush,
          "weight zero selects the native flight texture");
    Check(track.ApplyTransform({peakScale-0.00018,0}) && track.ApplyTransform({peakScale,0}) &&
          sprite.TransformMatrix().m11==static_cast<float>(peakScale) && !track.ApplyTransform({peakScale,0}),
          "last 0.00018 scale step reaches exact 44px once and stops submitting");
    Check(track.appliedWeight==1 && track.FlightBrush(true)==track.hdFlightBrush &&
          track.FlightBrush(false)==track.nativeFlightBrush && sprite.Brush()==track.crossFadeBrush,
          "full weight selects the direct HD flight texture without changing the hover brush");
    const auto brushBefore=sprite.Brush();
    for(int j=0;j<20000;++j) {
        auto offset=std::abs(j%400-200)-100.0;
        const auto hover=TDockWin11::ComputeIconHover(0,10,12,24,24,22+offset,1,44,peakScale);
        track.ApplyTransform({hover.scale,hover.shiftX});
        if((j%127)==0) track.Pause();
        if(j%200==0) PumpFor(3);
        if(sprite.Brush()!=brushBefore || !sprite.IsVisible() || !track.hdSurfaceBrush.SnapToPixels() ||
            track.bindings!=1 || track.compositeSprite!=sprite || !track.CanUseHd() ||
            (j%127==0 && (track.appliedWeight!=0 || sprite.TransformMatrix()!=float4x4::identity())))
            throw winrt::hresult_error(E_FAIL);
    }
    Check(true,"20000 sweep positions and 158 pauses preserve the brush, visible sprite, and snap mode");
    track.ApplyTransform({1.175, 0});
    auto flight = track.FlightBrush(true);
    float inherited = -1;
    track.flightEffect.Properties().TryGetScalar(kWeightPath, inherited);
    Check(flight == track.flightEffect && std::abs(inherited - .5f) < 1e-5 &&
          !track.nativeFlightBrush.SnapToPixels() && !track.hdFlightBrush.SnapToPixels(),
          "subpixel flight inherits actual halfway mix");
    track.ApplyTransform({1.4, 3});

    // Test ClickLayer with owner=hostHwnd, HD flight, atomic HideVisual landing, and repeat bounce.
    TDockWin11::ClickLayer layer;
    const auto g = TDockWin11::FlightGeometry::At({0, 500, 1920, 560}, 702.4, 36, 24, 24, {1.4, 3}, 1.25);
    track.ApplyTransform({1.4, 3});
    Check(!track.TakeFlight() && sprite.IsVisible(), "a missing target leaves the in-bar HD glyph visible");
    Check(layer.Prepare(visual.Compositor(), hostHwnd) && layer.Owner() == hostHwnd &&
          !layer.Bind(nullptr) && layer.Bind(track.FlightBrush(true)),
          "owned desktop composition target accepts the HD icon brush");
    // Verify ClickLayer popup is 100% OS click-through (WS_EX_LAYERED | WS_EX_TRANSPARENT) so
    // rapid repeat clicks on a bouncing icon ALWAYS pass through to the taskbar button underneath!
    {
        const LONG_PTR exStyle = GetWindowLongPtrW(layer.Window(), GWL_EXSTYLE);
        RECT hostRect{};
        GetWindowRect(hostHwnd, &hostRect);
        const bool positioned = layer.Position(hostRect, true);
        const POINT mid{(hostRect.left + hostRect.right) / 2, (hostRect.top + hostRect.bottom) / 2};
        const HWND hit = WindowFromPoint(mid);
        Check((exStyle & WS_EX_LAYERED) != 0 && (exStyle & WS_EX_TRANSPARENT) != 0 &&
              positioned && hit != layer.Window(),
              "visible ClickLayer is 100% click-through and never swallows rapid repeat clicks");
    }
    track.bounce.emplace().layer.reset(&layer);
    Check(layer.Animate(g, 720, 0) && layer.SpriteVisible() &&
          track.TakeFlight() && !sprite.IsVisible() && visual.Opacity() == 1.0f,
          "HD flight hides in-bar sprites cleanly while flight sprite is visible");
    Check(layer.Watching(), "compositor scoped batch is tracking its own animation");

    auto& jump = *track.bounce;
    jump.started = true;
    jump.startedAt = 1000;
    jump.firstFrameAt = 1070;
    jump.startLift = 12;
    Check(jump.LiftForRepeat(1010) == 12, "repeat before the first frame keeps the previous takeoff height");
    jump.seenFrame = true;
    Check(jump.LiftForRepeat(1620)>5, "delayed second arc still has lift on a repeat after nominal landing");
    const double submittedAt = TDockWin11::BounceClockMs();
    Check(layer.Animate(g,300,12) && !layer.Complete(), "repeat creates an independent completion event");
    for(int i=0;i<200 && !layer.Complete();++i) PumpFor(6);
    const double completedAt = layer.CompletedAt();
    std::printf("DWM repeat completion after %.1f ms\n",completedAt-submittedAt);
    Check(completedAt-submittedAt >= TDockWin11::AirDurationMs(300)-20 && jump.LiftForRepeat(1620)==0,
          "fresh scoped batch completes after both arcs and subsequent repeat starts on the ground");

    // Atomic landing: HideVisual hides flight sprite in the same Compositor batch as ApplyTransform,
    // incrementing flightReturns (NOT bindings, which stays strictly 1!).
    layer.HideVisual();
    Check(!layer.SpriteVisible() && track.ApplyTransform({1.4, 3}) && !layer.Available() &&
          sprite.IsVisible() && sprite.TransformMatrix() == matrix &&
          track.bindings == 1 && track.flightReturns == 1,
          "atomic landing restores in-bar HD pose while keeping binds=1 and counting flightReturns=1");
    // Repeat click during landing re-shows flight sprite and takes flight again.
    Check(layer.Animate(g, 720, 0) && layer.SpriteVisible() && track.TakeFlight() && !sprite.IsVisible(),
          "repeat bounce during landing re-shows flight sprite cleanly");

    track.Pause();
    Check(layer.Available() && sprite.IsVisible() && track.appliedWeight == 0 &&
          track.bindings == 1 && track.crossFadeBound && !track.bounce,
          "pause mid-flight releases the popup and restores the native mix");
    track.Detach();
    Check(layer.Available() && !layer.Watching() && !layer.SpriteVisible() &&
          visual.TransformMatrix() == original && visual.Opacity() == 1.0f &&
          !ElementCompositionPreview::GetElementChildVisual(panel),
          "detach after pause releases slot and restores icon");

    // A same-frame detach and rebind can expose the last parked transform to XAML.
    Check(track.ResolveParts(button,false,1.0) && track.baseIconBtnY >= 0 &&
          track.baseIconBtnY+track.cachedIconH <= button.ActualHeight()+.01 &&
          track.baseIconPanelY >= 0, "immediate rebind resolves the layout origin, never the parked source");
    track.bounds={0,0,button.ActualWidth(),button.ActualHeight()};
    Check(layer.Bind(track.FlightBrush(false)),
          "native fallback binds CompositionVisualSurface brush to recycled target");
    track.bounce.emplace().layer.reset(&layer);
    track.ApplyTransform({1.4, 3});
    const bool launched=layer.Animate(g,300,12);
    const bool inFlight=launched && track.TakeFlight();
    std::printf("Native fallback launch=%d flight=%d baseY=%.2f boundH=%.2f iconH=%.2f visY=%.2f opacity=%.2f hit=%d panel=%d\n",
        int(launched),int(inFlight),track.baseIconBtnY,track.bounds.height,track.cachedIconH,
        double(visual.TransformMatrix().m42),double(visual.Opacity()),int(button.IsHitTestVisible()),
        int(panelVisual.TransformMatrix()==panelMatrix));
    Check(inFlight && visual.TransformMatrix().m42 < -48 &&
          visual.Opacity() == 1.0f && button.IsHitTestVisible() && panelVisual.TransformMatrix() == panelMatrix,
          "native handoff moves only the source instance beyond clip without blanking the brush");
    layer.HideVisual();
    Check(!layer.SpriteVisible() && track.ApplyTransform({1.4, 3}) && visual.TransformMatrix() == matrix,
          "native atomic handoff restores exact pose even when hover pose is unchanged");
    track.Detach();
    Check(layer.Available() && visual.TransformMatrix() == original && visual.Opacity() == 1.0f,
          "cancel mid-air restores original transform and opacity");
    layer.Close();
}
}  // namespace

bool TestXamlVisuals() {
    HWND host = nullptr;
    HWND host2 = nullptr;
    bool ok = false;
    try {
        winrt::init_apartment(winrt::apartment_type::single_threaded);
        host = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", nullptr, WS_POPUP | WS_CLIPCHILDREN, 0, 0, 88, 96,
                               nullptr, nullptr, nullptr, nullptr);
        host2 = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", nullptr, WS_POPUP | WS_CLIPCHILDREN, 120, 0, 88, 96,
                                nullptr, nullptr, nullptr, nullptr);
        winrt::check_bool(host && host2);

        DesktopWindowXamlSource source;
        auto native = source.as<IDesktopWindowXamlSourceNative>();
        winrt::check_hresult(native->AttachToWindow(host));
        HWND island = nullptr;
        winrt::check_hresult(native->get_WindowHandle(&island));
        winrt::check_bool(SetWindowPos(island, nullptr, 0, 0, 88, 96, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW));

        // Second identical-size XAML Island host (simulating same-resolution dual monitors).
        DesktopWindowXamlSource source2;
        auto native2 = source2.as<IDesktopWindowXamlSourceNative>();
        winrt::check_hresult(native2->AttachToWindow(host2));
        HWND island2 = nullptr;
        winrt::check_hresult(native2->get_WindowHandle(&island2));
        winrt::check_bool(SetWindowPos(island2, nullptr, 0, 0, 88, 96, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW));

        Grid dummy2;
        source2.Content(dummy2);
        dummy2.UpdateLayout();

        TestPresentedCrossFade(source, host);
        TestPresentedBackplate(source, host);
        TestNativeImage(source);
        TestButton(source, host);

        const HWND root1 = GetAncestor(island, GA_ROOT);
        const HWND root2 = GetAncestor(island2, GA_ROOT);
        Check(root1 == host && root2 == host2 && root1 != root2 &&
              source.Content().XamlRoot() != source2.Content().XamlRoot(),
              "dual identical-size DesktopWindowXamlSource islands bind 1-to-1 to distinct host HWNDs and XamlRoots");

        source2.Close();
        source.Close();
        ok = true;
    } catch (winrt::hresult_error const& e) {
        std::fprintf(stderr, "XAML test error: 0x%08lX %ls\n", static_cast<unsigned long>(e.code().value),
                     e.message().c_str());
    }
    if (host2) DestroyWindow(host2);
    if (host) DestroyWindow(host);
    return ok;
}
