#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "Win11ArtService.h"

#include <windows.h>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <d3d11.h>
#include <d2d1_1.h>
#include <dxgi1_2.h>
#include <windows.ui.composition.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.UI.Composition.h>

#include <algorithm>
#include <cmath>
#include <functional>

namespace TDockWin11::xaml {

// Shared per-Compositor Direct3D11 + Direct2D1 CompositionGraphicsDevice.
// Uploads premultiplied 32bpp BGRA rasters synchronously (<0.05ms) to exact peak-pixel
// CompositionDrawingSurfaces (zero PNG encode, zero async LoadedImageSurface decode,
// SnapToPixels-ready). The XAML Start button stays native.
class SurfaceDevice {
public:
    SurfaceDevice() = default;
    SurfaceDevice(const SurfaceDevice&) = delete;
    SurfaceDevice& operator=(const SurfaceDevice&) = delete;
    ~SurfaceDevice() { Reset(); }

    void SetDeviceReplacedCallback(std::function<void()> callback) {
        m_onReplaced = std::move(callback);
    }

    bool EnsureReady(const winrt::Windows::UI::Composition::Compositor& compositor) noexcept {
        if (!compositor) return false;
        if (m_graphicsDevice && m_compositor == compositor) return true;
        Reset();
        try {
            if (!CreateD2DDevice()) return false;
            auto interop = compositor.as<ABI::Windows::UI::Composition::ICompositorInterop>();
            winrt::Windows::UI::Composition::CompositionGraphicsDevice gfx{nullptr};
            winrt::check_hresult(interop->CreateGraphicsDevice(
                m_d2dDevice.get(),
                reinterpret_cast<ABI::Windows::UI::Composition::ICompositionGraphicsDevice**>(winrt::put_abi(gfx))));
            m_compositor = compositor;
            m_graphicsDevice = std::move(gfx);
            m_replacedToken = m_graphicsDevice.RenderingDeviceReplaced(
                [this](auto const&, auto const&) { OnRenderingDeviceReplaced(); });
            return true;
        } catch (...) {
            Reset();
            return false;
        }
    }

    bool Ready() const noexcept { return m_graphicsDevice != nullptr; }

    // Upload a premultiplied PBGRA Raster verbatim onto an exact-size CompositionDrawingSurface.
    winrt::Windows::UI::Composition::CompositionDrawingSurface UploadRaster(const TDockWin11::Raster& raster) noexcept {
        if (!m_graphicsDevice || !raster) return nullptr;
        try {
            auto surface = m_graphicsDevice.CreateDrawingSurface(
                {static_cast<float>(raster.width), static_cast<float>(raster.height)},
                winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                winrt::Windows::Graphics::DirectX::DirectXAlphaMode::Premultiplied);
            if (!DrawRasterToSurface(surface, raster)) return nullptr;
            return surface;
        } catch (...) {
            return nullptr;
        }
    }

    // Re-upload into an existing surface (e.g. after GPU device lost / RenderingDeviceReplaced).
    bool RedrawRaster(const winrt::Windows::UI::Composition::CompositionDrawingSurface& surface,
                      const TDockWin11::Raster& raster) noexcept {
        if (!m_graphicsDevice || !surface || !raster) return false;
        try {
            return DrawRasterToSurface(surface, raster);
        } catch (...) {
            return false;
        }
    }

    // Simulate / trigger device replacement recovery (also used by automated tests).
    bool RecoverDevice() noexcept {
        if (!m_graphicsDevice) return false;
        try {
            if (!CreateD2DDevice()) return false;
            auto interop = m_graphicsDevice.as<ABI::Windows::UI::Composition::ICompositionGraphicsDeviceInterop>();
            winrt::check_hresult(interop->SetRenderingDevice(m_d2dDevice.get()));
            return true;
        } catch (...) {
            return false;
        }
    }

    void Reset() noexcept {
        if (m_graphicsDevice && m_replacedToken) {
            try { m_graphicsDevice.RenderingDeviceReplaced(m_replacedToken); } catch (...) {}
        }
        m_replacedToken = {};
        if (m_graphicsDevice) {
            try { m_graphicsDevice.Close(); } catch (...) {}
        }
        m_graphicsDevice = nullptr;
        m_compositor = nullptr;
        m_d2dDevice = nullptr;
        m_d2dFactory = nullptr;
        m_d3dDevice = nullptr;
    }

private:
    bool CreateD2DDevice() noexcept {
        m_d2dDevice = nullptr;
        m_d3dDevice = nullptr;
        try {
            constexpr D3D_FEATURE_LEVEL levels[] = {
                D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
                D3D_FEATURE_LEVEL_9_3, D3D_FEATURE_LEVEL_9_1
            };
            D3D_FEATURE_LEVEL chosen{};
            HRESULT hr = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels),
                D3D11_SDK_VERSION, m_d3dDevice.put(), &chosen, nullptr);
            if (FAILED(hr)) {
                hr = D3D11CreateDevice(
                    nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                    D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels),
                    D3D11_SDK_VERSION, m_d3dDevice.put(), &chosen, nullptr);
            }
            if (FAILED(hr) || !m_d3dDevice) return false;

            if (!m_d2dFactory) {
                winrt::check_hresult(D2D1CreateFactory(
                    D2D1_FACTORY_TYPE_SINGLE_THREADED,
                    __uuidof(ID2D1Factory1),
                    m_d2dFactory.put_void()));
            }
            auto dxgi = m_d3dDevice.as<IDXGIDevice>();
            winrt::check_hresult(m_d2dFactory->CreateDevice(dxgi.get(), m_d2dDevice.put()));
            return m_d2dDevice != nullptr;
        } catch (...) {
            m_d2dDevice = nullptr;
            m_d3dDevice = nullptr;
            return false;
        }
    }

    static bool DrawRasterToSurface(
        const winrt::Windows::UI::Composition::CompositionDrawingSurface& surface,
        const TDockWin11::Raster& raster) {
        auto interop = surface.as<ABI::Windows::UI::Composition::ICompositionDrawingSurfaceInterop>();
        winrt::com_ptr<ID2D1DeviceContext> dc;
        POINT off{};
        if (FAILED(interop->BeginDraw(nullptr, __uuidof(ID2D1DeviceContext), dc.put_void(), &off)) || !dc) {
            return false;
        }
        bool ok = false;
        try {
            const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            winrt::com_ptr<ID2D1Bitmap1> bmp;
            winrt::check_hresult(dc->CreateBitmap(
                D2D1::SizeU(static_cast<UINT32>(raster.width), static_cast<UINT32>(raster.height)),
                raster.pixels.data(),
                static_cast<UINT32>(raster.width * 4),
                &props,
                bmp.put()));
            dc->SetTransform(D2D1::Matrix3x2F::Identity());
            dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
            dc->DrawBitmap(
                bmp.get(),
                D2D1::RectF(static_cast<float>(off.x), static_cast<float>(off.y),
                            static_cast<float>(off.x + raster.width), static_cast<float>(off.y + raster.height)),
                1.0f,
                D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
            ok = true;
        } catch (...) {
            ok = false;
        }
        const HRESULT endHr = interop->EndDraw();
        return ok && SUCCEEDED(endHr);
    }

    void OnRenderingDeviceReplaced() {
        // SetRenderingDevice itself queues this event. Replacing a healthy
        // device here would continuously enqueue replacements and starve XAML.
        if (!m_graphicsDevice || !m_d3dDevice) return;
        if (FAILED(m_d3dDevice->GetDeviceRemovedReason())) {
            RecoverDevice(); // redraw once on the replacement's own notification
            return;
        }
        if (m_onReplaced) {
            try { m_onReplaced(); } catch (...) {}
        }
    }

    winrt::Windows::UI::Composition::Compositor m_compositor{nullptr};
    winrt::Windows::UI::Composition::CompositionGraphicsDevice m_graphicsDevice{nullptr};
    winrt::event_token m_replacedToken{};
    winrt::com_ptr<ID3D11Device> m_d3dDevice;
    winrt::com_ptr<ID2D1Factory1> m_d2dFactory;
    winrt::com_ptr<ID2D1Device> m_d2dDevice;
    std::function<void()> m_onReplaced;
};

}  // namespace TDockWin11::xaml
