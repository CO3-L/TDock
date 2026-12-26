#pragma once

#include "Win11ArtService.h"
#include "Win11ClickLayer.h"
#include "Win11CrossFadeEffect.h"
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.UI.Xaml.Media.Imaging.h>
#include <cstring>

#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Numerics.h>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <optional>
#include <string>
#include <vector>
#include <winrt/Windows.UI.Composition.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Automation.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Hosting.h>
#include <winrt/Windows.UI.Xaml.Media.h>

namespace TDockWin11::xaml {

using namespace winrt::Windows::Foundation::Numerics;
using namespace winrt::Windows::UI::Composition;
using namespace winrt::Windows::UI::Xaml;
using namespace winrt::Windows::UI::Xaml::Automation;
using namespace winrt::Windows::UI::Xaml::Controls;
using namespace winrt::Windows::UI::Xaml::Hosting;
using namespace winrt::Windows::UI::Xaml::Media;

inline FrameworkElement FindDescendantByName(const DependencyObject& root, std::wstring_view targetName, int maxDepth = 6) {
    if (!root || maxDepth < 0) return nullptr;
    const int count = VisualTreeHelper::GetChildrenCount(root);
    for (int i = 0; i < count; ++i) {
        auto child = VisualTreeHelper::GetChild(root, i);
        if (!child) continue;
        if (auto fe = child.try_as<FrameworkElement>()) {
            if (fe.Name() == targetName) return fe;
        }
        if (auto found = FindDescendantByName(child, targetName, maxDepth - 1)) return found;
    }
    return nullptr;
}

struct Backplate {
    winrt::weak_ref<FrameworkElement> element;
    bool hiddenByUs = false;
    CompositionClip savedClip{nullptr};
};

// A transparent background also takes pointer input. If the decoration may
// be the only hit target, leave it native rather than clipping the target.
inline bool AncestorHasHitTestBackground(const FrameworkElement& btn, const FrameworkElement& panel) {
    if (!btn || !panel || !btn.IsHitTestVisible() || !panel.IsHitTestVisible()) return false;
    bool covered = false;
    for (DependencyObject node = panel; node; node = VisualTreeHelper::GetParent(node)) {
        if (auto e = node.try_as<FrameworkElement>()) {
            if (!e.IsHitTestVisible() || e.Visibility() != Visibility::Visible) return false;
            if (!covered && e.ActualWidth() >= panel.ActualWidth() && e.ActualHeight() >= panel.ActualHeight()) {
                if (auto p = e.try_as<Panel>()) covered = !!p.Background();
                else if (auto b = e.try_as<Border>()) covered = !!b.Background();
                else if (auto c = e.try_as<Control>()) covered = !!c.Background();
            }
            if (e == btn) return covered;
        }
    }
    return false;
}

inline void CollectBackplateBorders(const DependencyObject& root, void* iconAbi,
                                    std::vector<Backplate>& out, int maxDepth = 4) {
    if (!root || maxDepth < 0) return;
    const int count = VisualTreeHelper::GetChildrenCount(root);
    for (int i = 0; i < count; ++i) {
        auto child = VisualTreeHelper::GetChild(root, i);
        if (!child) continue;
        if (auto fe = child.try_as<FrameworkElement>()) {
            void* abi = winrt::get_abi(fe);
            if (iconAbi && abi == iconAbi) continue;
            const auto name = fe.Name();
            // Windows 11 also inserts an unnamed, empty Border beside
            // BackgroundElement. Never hide a badge or a Border hosting content.
            const bool emptyPlate = name.empty() && fe.try_as<Border>() &&
                                    VisualTreeHelper::GetChildrenCount(fe) == 0 &&
                                    fe.ActualWidth() >= 32.0 && fe.ActualHeight() >= 32.0;
            if (name == L"BackgroundElement" || emptyPlate) {
                const bool exists = std::any_of(out.begin(), out.end(), [abi](const Backplate& b) {
                    auto existing = b.element.get();
                    return existing && winrt::get_abi(existing) == abi;
                });
                if (!exists) out.push_back({winrt::make_weak(fe)});
                continue;  // Don't recurse inside a backplate Border.
            }
        }
        CollectBackplateBorders(child, iconAbi, out, maxDepth - 1);
    }
}

inline std::wstring TrimWide(std::wstring_view s) {
    size_t start = 0;
    while (start < s.size() && std::iswspace(s[start])) ++start;
    size_t end = s.size();
    while (end > start && std::iswspace(s[end - 1])) --end;
    return std::wstring(s.substr(start, end - start));
}

inline bool StartsWithInsensitive(std::wstring_view text, std::wstring_view prefix) {
    if (text.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::towlower(text[i]) != std::towlower(prefix[i])) return false;
    }
    return true;
}

inline std::wstring ExtractAppId(const FrameworkElement& btn, const FrameworkElement& panel) {
    std::wstring raw;
    try {
        raw = std::wstring(AutomationProperties::GetAutomationId(btn));
        if (raw.empty() && panel) {
            raw = std::wstring(AutomationProperties::GetAutomationId(panel));
        }
    } catch (...) {
    }
    std::wstring trimmed = TrimWide(raw);
    if (StartsWithInsensitive(trimmed, L"Appid:")) {
        trimmed = TrimWide(std::wstring_view(trimmed).substr(6));
    }
    return trimmed;
}

// UI-thread identities must outlive pointer reuse in ItemsRepeater and late async completions.
inline uint64_t NextIdentity() {
    static uint64_t next = 0;
    return ++next;
}

inline Raster CapturedIcon(const Imaging::RenderTargetBitmap& bitmap,
                           const winrt::Windows::Storage::Streams::IBuffer& bytes) {
    const int w = bitmap.PixelWidth(), h = bitmap.PixelHeight();
    if (w <= 0 || h <= 0 || w > 512 || h > 512 || bytes.Length() != w*h*sizeof(Pixel)) return {};
    Raster image{w, h, std::vector<Pixel>(static_cast<size_t>(w) * h)};
    std::memcpy(image.pixels.data(), bytes.data(), bytes.Length());
    return image;
}

inline CompositionSurfaceBrush SurfaceBrush(const Compositor& compositor, const ICompositionSurface& surface,
                                             bool snap) {
    auto brush = compositor.CreateSurfaceBrush(surface);
    brush.Stretch(CompositionStretch::Fill);
    brush.BitmapInterpolationMode(CompositionBitmapInterpolationMode::MagLinearMinLinearMipLinear);
    brush.SnapToPixels(snap);
    return brush;
}

struct ButtonTrack {
    uint64_t id = NextIdentity();
    TDockWin11::ButtonBounds bounds{};
    uint64_t lastLayout = 0;
    winrt::weak_ref<FrameworkElement> button;
    winrt::weak_ref<FrameworkElement> iconPanel;
    winrt::weak_ref<FrameworkElement> icon;
    std::vector<Backplate> backplates;
    InsetClip hideBackplateClip{nullptr};
    bool isExperienceButton = false;
    std::wstring elementName;
    std::wstring appId;

    // Only sample layout at rest. Never use a scaled icon for the next frame's hit test.
    double baseIconBtnX = 0, baseIconBtnY = 0;
    double baseIconPanelX = 0, baseIconPanelY = 0;
    double cachedIconW = 0, cachedIconH = 0;
    double geometryDpi = 0;

    Visual activeIcon{nullptr};
    float4x4 originalMatrix = float4x4::identity();
    bool matrixWritten = false;
    bool transferred = false;
    double backplateSuppressUntil = 0.0;
    TDockWin11::IconPose applied{};
    TDockWin11::HoverMotion motion{};
    double appliedLift = 0.0;
    CompositionVisualSurface nativeVisualSurface{nullptr};
    CompositionSurfaceBrush nativeSurfaceBrush{nullptr}, nativeFlightBrush{nullptr};
    CompositionSurfaceBrush hdSurfaceBrush{nullptr}, hdFlightBrush{nullptr};
    CompositionEffectBrush crossFadeBrush{nullptr}, flightEffect{nullptr};
    SpriteVisual compositeSprite{nullptr};
    bool crossFadeBound = false;
    float appliedWeight = 0.0f;
    uint64_t bindings = 0, flightReturns = 0;
    uint64_t hdGen = NextIdentity(), builtArtRevision = 0;
    CompositionDrawingSurface hdDrawingSurface{nullptr};
    Raster hdRaster{};
    LoadedImageSurface pendingSurface{nullptr};
    winrt::event_token hdLoadToken{};
    bool hdReady = false, hdStale = false;
    std::optional<int64_t> sourceChangedToken;
    // The delegate outlives the track if a recycled XAML node refuses unregistration.
    std::shared_ptr<int> sourceLifetime;
    std::optional<TDockWin11::ClickBounce> bounce;

    bool ResolveParts(const FrameworkElement& btn, bool experienceBtn, double dpi) {
        const auto existing = button.get();
        auto panel = iconPanel.get();
        auto ic = icon.get();
        if (!existing || existing != btn || !panel || !ic || !panel.IsLoaded() || !ic.IsLoaded() ||
            experienceBtn != isExperienceButton) {
            Detach();
            *this = ButtonTrack{};
            button = winrt::make_weak(btn);
            elementName = btn.Name();
            isExperienceButton = experienceBtn;
            panel = FindDescendantByName(btn, experienceBtn ? L"ExperienceToggleButtonRootPanel" : L"IconPanel", 3);
            if (!panel && experienceBtn) panel = FindDescendantByName(btn, L"IconPanel", 3);
            if (!panel) return false;
            ic = FindDescendantByName(panel, L"Icon", 4);
            if (!ic) return false;
            iconPanel = winrt::make_weak(panel);
            icon = winrt::make_weak(ic);
            if (!experienceBtn) {
                if (auto image = ic.try_as<Image>()) {
                    sourceLifetime = std::make_shared<int>(0);
                    sourceChangedToken = image.RegisterPropertyChangedCallback(Image::SourceProperty(),
                        [this, life = std::weak_ptr<int>(sourceLifetime)](auto const&, auto const&) noexcept {
                            if (life.lock()) InvalidateArtwork();
                        });
                }
            }
        }
        // A hidden plate can already be present when a later layout sizes the
        // actual hover plate. Re-scan on layout, never in the animation loop.
        CollectBackplateBorders(panel, winrt::get_abi(ic), backplates);

        const double iw = ic.ActualWidth(), ih = ic.ActualHeight();
        if (ic.Visibility() != Visibility::Visible || iw <= 0 || ih <= 0 || iw > 64 || ih > 64) return false;
        const auto currentId = experienceBtn ? std::wstring{} : ExtractAppId(btn, panel);
        if (currentId != appId || cachedIconW != iw || cachedIconH != ih || std::abs(geometryDpi - dpi) > 0.01) {
            Pause();
            ReleaseCompositeVisual();
            nativeSurfaceBrush = nativeFlightBrush = nullptr;
            nativeVisualSurface = nullptr;
            id = NextIdentity();
            appId = currentId;
            geometryDpi = dpi;
        }
        if (!crossFadeBound && !matrixWritten && !bounce) {
            auto pBtn = ic.TransformToVisual(btn).TransformPoint({0.0f, 0.0f});
            auto pPanel = ic.TransformToVisual(panel).TransformPoint({0.0f, 0.0f});
            // Immediately after Detach, TransformToVisual can still include the
            // preceding frame's parking translation. Bypass just the icon's
            // composition transform, keeping any transforms on its ancestors.
            if (pBtn.Y <= -ih) {
                auto parent = VisualTreeHelper::GetParent(ic).try_as<UIElement>();
                if (!parent) return false;
                const auto pos = ic.ActualOffset();
                pBtn = parent.TransformToVisual(btn).TransformPoint({pos.x, pos.y});
                pPanel = parent.TransformToVisual(panel).TransformPoint({pos.x, pos.y});
                if (pBtn.Y <= -ih) return false;
            }
            baseIconBtnX = pBtn.X;
            baseIconBtnY = pBtn.Y;
            baseIconPanelX = pPanel.X;
            baseIconPanelY = pPanel.Y;
            cachedIconW = iw;
            cachedIconH = ih;
        }
        if (!nativeVisualSurface) {
            try {
                auto visual = ElementCompositionPreview::GetElementVisual(ic);
                auto compositor = visual.Compositor();
                auto surface = compositor.CreateVisualSurface();
                // SourceSize is in the source visual's local DIP coordinates.
                surface.SourceSize({static_cast<float>(iw), static_cast<float>(ih)});
                surface.SourceVisual(visual);
                nativeFlightBrush = SurfaceBrush(compositor, surface, false);
                nativeSurfaceBrush = SurfaceBrush(compositor, surface, true);
                nativeVisualSurface = surface;
            } catch (...) {}  // A short in-bar hop is still possible.
        }
        return true;
    }

    // Explorer owns Opacity, including state transitions while the plate is
    // hidden. Borrow only Clip and relinquish it if Explorer replaces ours.
    void SetBackplatesSuppressed(bool suppress) noexcept {
        std::optional<bool> safe;
        for (auto& bg : backplates) {
            if (bg.hiddenByUs == suppress) continue;
            try {
                auto element = bg.element.get();
                if (!element) {
                    bg.hiddenByUs = false;
                    bg.savedClip = nullptr;
                    continue;
                }
                auto vis = ElementCompositionPreview::GetElementVisual(element);
                if (suppress) {
                    if (!vis.IsVisible()) continue;
                    if (!safe) safe = AncestorHasHitTestBackground(button.get(), iconPanel.get());
                    if (!*safe) continue;
                    if (!hideBackplateClip)
                        hideBackplateClip = vis.Compositor().CreateInsetClip(4096.f, 4096.f, 4096.f, 4096.f);
                    auto original = vis.Clip();
                    vis.Clip(hideBackplateClip);
                    bg.savedClip = std::move(original);
                    bg.hiddenByUs = true;
                } else {
                    if (vis.Clip() == hideBackplateClip) vis.Clip(bg.savedClip);
                    bg.savedClip = nullptr;
                    bg.hiddenByUs = false;
                }
            } catch (...) {}
        }
    }

    bool HasSuppressedBackplates() const {
        for (const auto& bg : backplates) if (bg.hiddenByUs) return true;
        return false;
    }

    bool IsNativeFading() const noexcept {
        try {
            if (auto ic = icon.get()) return ElementCompositionPreview::GetElementVisual(ic).Opacity() < 0.99f;
        } catch (...) {}
        return true;
    }

    bool CanUseHd() const noexcept { return crossFadeBound && hdReady && !hdStale; }

    void ClearPendingLoad() noexcept {
        if (pendingSurface && hdLoadToken) {
            try { pendingSurface.LoadCompleted(hdLoadToken); } catch (...) {}
        }
        hdLoadToken = {};
        pendingSurface = nullptr;
    }

    // Metadata is read only by the optional HD checker. No per-frame IPC,
    // brush swap or dependency on the checker in the rendering path.
    void SetArtworkInfo(float3 info) noexcept {
        try {
            if (compositeSprite) compositeSprite.Properties().InsertVector3(kArtworkProperty, info);
        } catch (...) {} // observability may never prevent drawing
    }

    void InvalidateArtwork() noexcept {
        // In-flight RTB, worker and PNG callbacks must all lose ownership.
        hdGen = NextIdentity();
        builtArtRevision = 0;
        hdStale = true;
        hdReady = false;
        SetArtworkInfo({});
        ClearPendingLoad();
        appliedWeight = 0;
        try {
            if (crossFadeBrush) crossFadeBrush.Properties().InsertScalar(kWeightPath, 0.0f);
            if (flightEffect) flightEffect.Properties().InsertScalar(kWeightPath, 0.0f);
        } catch (...) { ReleaseCompositeVisual(); }
    }

    void ParkNative() {
        // Opacity=0 blanks the live source. Translation is outside the sampled
        // coordinate space and the button clip hides the original instance.
        const float outside = static_cast<float>(2.0 * (bounds.height + cachedIconH + std::max(0.0, baseIconBtnY)));
        activeIcon.TransformMatrix(originalMatrix * make_float4x4_translation(0, -outside, 0));
    }

    bool BindCrossFade(const CompositionEffectFactory& factory, const ICompositionSurface& surface,
                       float3 artwork = {}) noexcept {
        if (!factory || !surface || isExperienceButton || !nativeSurfaceBrush || !nativeFlightBrush ||
            transferred || bounce || matrixWritten || IsNativeFading()) return false;
        try {
            auto panel = iconPanel.get();
            auto ic = icon.get();
            if (!panel || !ic) return false;
            auto child = ElementCompositionPreview::GetElementChildVisual(panel);
            if (child != compositeSprite) return false;  // Never replace another owner's visual.
            auto visual = ElementCompositionPreview::GetElementVisual(ic);
            auto compositor = visual.Compositor();
            auto hd = SurfaceBrush(compositor, surface, true);
            auto flightHd = SurfaceBrush(compositor, surface, false);
            if (crossFadeBound) {
                crossFadeBrush.SetSourceParameter(L"source2", hd);
                flightEffect.SetSourceParameter(L"source2", flightHd);
            } else {
                crossFadeBrush = MakeCrossFadeBrush(factory, nativeSurfaceBrush, hd);
                flightEffect = MakeCrossFadeBrush(factory, nativeFlightBrush, flightHd);
                compositeSprite = compositor.CreateSpriteVisual();
                compositeSprite.Brush(crossFadeBrush);
                compositeSprite.Offset({float(baseIconPanelX), float(baseIconPanelY), 0});
                compositeSprite.Size({float(cachedIconW), float(cachedIconH)});
                compositeSprite.IsHitTestVisible(false);
                compositeSprite.IsVisible(true);
                originalMatrix = visual.TransformMatrix();
                activeIcon = visual;
                ElementCompositionPreview::SetElementChildVisual(panel, compositeSprite);
                ParkNative();
                crossFadeBound = true;
                ++bindings;
            }
            hdSurfaceBrush = hd;
            hdFlightBrush = flightHd;
            appliedWeight = 0;
            hdReady = true;
            hdStale = false;
            SetArtworkInfo(artwork);
            return true;
        } catch (...) {
            ReleaseCompositeVisual();
            return false;
        }
    }

    void ReleaseCompositeVisual() noexcept {
        hdGen = NextIdentity();
        ClearPendingLoad();
        try { if (activeIcon) activeIcon.TransformMatrix(originalMatrix); } catch (...) {}
        try { if (compositeSprite) compositeSprite.IsVisible(false); } catch (...) {}
        try {
            if (auto panel = iconPanel.get(); panel && compositeSprite &&
                ElementCompositionPreview::GetElementChildVisual(panel) == compositeSprite)
                ElementCompositionPreview::SetElementChildVisual(panel, nullptr);
        } catch (...) {}
        // Release references after the restoration. Do not Close a surface
        // still referenced by a compositor frame awaiting presentation.
        compositeSprite = nullptr;
        crossFadeBrush = flightEffect = nullptr;
        hdSurfaceBrush = hdFlightBrush = nullptr;
        hdDrawingSurface = nullptr;
        hdRaster = {};
        activeIcon = nullptr;
        crossFadeBound = hdReady = hdStale = transferred = matrixWritten = false;
        appliedWeight = 0;
        builtArtRevision = 0;
        applied = {};
        appliedLift = 0;
    }

    CompositionBrush FlightBrush(bool useHdFlight) const noexcept {
        if (useHdFlight && CanUseHd()) {
            if (appliedWeight >= 0.999f && hdFlightBrush) return hdFlightBrush;
            if (appliedWeight <= 0.001f) return nativeFlightBrush;
            try {
                // Keep the exact last submitted weight (including quantization)
                // across takeoff. Only the flight brushes disable pixel snapping.
                flightEffect.Properties().InsertScalar(kWeightPath, appliedWeight);
                return flightEffect;
            } catch (...) {}
        }
        return nativeFlightBrush;
    }

    bool TakeFlight() noexcept {
        if (!bounce || !bounce->layer) return false;
        if (transferred) return true;
        try {
            if (crossFadeBound) {
                compositeSprite.IsVisible(false);
            } else {
                if (!activeIcon) {
                    auto ic = icon.get();
                    if (!ic) return false;
                    activeIcon = ElementCompositionPreview::GetElementVisual(ic);
                    originalMatrix = activeIcon.TransformMatrix();
                }
                ParkNative();
            }
            transferred = matrixWritten = true;
            return true;
        } catch (...) { return false; }
    }

    bool ApplyTransform(TDockWin11::IconPose pose, double lift = 0) {
        const float weight = CanUseHd() ? CrossFadeWeight(pose.scale) : 0.0f;
        const bool changeWeight = weight != appliedWeight &&
            (weight == 0 || weight == 1 || std::abs(weight - appliedWeight) >= 0.002f);
        if (!transferred && !changeWeight &&
            std::abs(applied.scale - pose.scale) < 1e-5 &&
            std::abs(applied.shiftX - pose.shiftX) < 0.005 &&
            std::abs(appliedLift - lift) < 0.005) return false;
        try {
            const float s = static_cast<float>(pose.scale);
            const auto matrix = make_float4x4_scale(s, s, 1.0f, {static_cast<float>(cachedIconW * 0.5),
                                                                static_cast<float>(cachedIconH), 0.0f}) *
                                make_float4x4_translation(static_cast<float>(pose.shiftX), -static_cast<float>(lift), 0);
            if (crossFadeBound) {
                compositeSprite.TransformMatrix(matrix);
                if (changeWeight) {
                    crossFadeBrush.Properties().InsertScalar(kWeightPath, weight);
                    appliedWeight = weight;
                }
                if (transferred) {
                    compositeSprite.IsVisible(true);
                    ++flightReturns;
                }
            } else {
                if (!activeIcon) {
                    auto ic = icon.get();
                    if (!ic) return false;
                    activeIcon = ElementCompositionPreview::GetElementVisual(ic);
                    originalMatrix = activeIcon.TransformMatrix();
                }
                activeIcon.TransformMatrix(originalMatrix * matrix);
            }
            transferred = false;
            matrixWritten = true;
            applied = pose;
            appliedLift = lift;
            return true;
        } catch (...) {
            CancelBounce();
            ReleaseCompositeVisual();
            return false;
        }
    }

    void Rest() noexcept {
        try {
            if (crossFadeBound) {
                compositeSprite.TransformMatrix(float4x4::identity());
                crossFadeBrush.Properties().InsertScalar(kWeightPath, 0.0f);
                if (transferred) compositeSprite.IsVisible(true);
            } else if (activeIcon) {
                activeIcon.TransformMatrix(originalMatrix);
                activeIcon = nullptr;
            }
        } catch (...) { ReleaseCompositeVisual(); }
        transferred = matrixWritten = false;
        appliedWeight = 0;
        applied = {};
        appliedLift = 0;
    }

    void CancelBounce() noexcept {
        if (!bounce) return;
        bounce->Finish(BounceClockMs(), BounceResult::Cancelled);
        bounce.reset();
    }

    void Pause() noexcept {
        if (bounce && bounce->layer) bounce->layer->HideVisual();
        Rest();
        CancelBounce();
        motion = {};
        backplateSuppressUntil = 0.0;
        SetBackplatesSuppressed(false);
    }

    void Detach() noexcept {
        sourceLifetime.reset();
        if (sourceChangedToken) {
            try {
                if (auto ic = icon.get()) ic.UnregisterPropertyChangedCallback(Image::SourceProperty(), *sourceChangedToken);
            } catch (...) {}
            sourceChangedToken.reset();
        }
        Pause();
        ReleaseCompositeVisual();
        nativeSurfaceBrush = nativeFlightBrush = nullptr;
        nativeVisualSurface = nullptr;
        backplates.clear();
        hideBackplateClip = nullptr;
        button = {};
        iconPanel = {};
        icon = {};
    }
};

}  // namespace TDockWin11::xaml
