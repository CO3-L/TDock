#pragma once

#include <windows.graphics.effects.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.Effects.h>
#include <winrt/Windows.UI.Composition.h>
#include <cwchar>

namespace TDockWin11::xaml {

namespace effectAbi = ABI::Windows::Graphics::Effects;
namespace effects = winrt::Windows::Graphics::Effects;
namespace composition = winrt::Windows::UI::Composition;

inline constexpr wchar_t kWeightPath[] = L"CrossFade.Weight";

// Only the descriptor is implemented here. Windows Composition owns the
// compiled Direct2D effect, its two source parameters and its animated weight.
struct CrossFadeEffectDesc : winrt::implements<CrossFadeEffectDesc, effects::IGraphicsEffect,
        effects::IGraphicsEffectSource, effectAbi::IGraphicsEffectD2D1Interop> {
    winrt::hstring Name() const { return name; }
    void Name(winrt::hstring const& value) { name = value; }

    HRESULT STDMETHODCALLTYPE GetEffectId(GUID* id) noexcept override {
        if (!id) return E_POINTER;
        *id = {0x12f575e8, 0x4db1, 0x485f, {0x9a, 0x84, 0x03, 0xa0, 0x7d, 0xd3, 0x82, 0x9f}};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetNamedPropertyMapping(LPCWSTR key, UINT* index,
            effectAbi::GRAPHICS_EFFECT_PROPERTY_MAPPING* mapping) noexcept override {
        if (!key || !index || !mapping) return E_POINTER;
        if (std::wcscmp(key, L"Weight")) return E_INVALIDARG;
        *index = 0;
        *mapping = effectAbi::GRAPHICS_EFFECT_PROPERTY_MAPPING_DIRECT;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPropertyCount(UINT* count) noexcept override {
        if (!count) return E_POINTER;
        *count = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetProperty(UINT index, ABI::Windows::Foundation::IPropertyValue** value) noexcept override {
        if (!value) return E_POINTER;
        *value = nullptr;
        if (index != 0) return E_INVALIDARG;
        try {
            auto weight = winrt::Windows::Foundation::PropertyValue::CreateSingle(0.0f)
                .as<winrt::Windows::Foundation::IPropertyValue>();
            *value = reinterpret_cast<ABI::Windows::Foundation::IPropertyValue*>(winrt::detach_abi(weight));
            return S_OK;
        } catch (...) { return winrt::to_hresult(); }
    }
    HRESULT STDMETHODCALLTYPE GetSourceCount(UINT* count) noexcept override {
        if (!count) return E_POINTER;
        *count = 2;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSource(UINT index, effectAbi::IGraphicsEffectSource** source) noexcept override {
        if (!source) return E_POINTER;
        *source = nullptr;
        if (index >= 2) return E_INVALIDARG;
        auto input = inputs[index];
        *source = reinterpret_cast<effectAbi::IGraphicsEffectSource*>(winrt::detach_abi(input));
        return S_OK;
    }
private:
    winrt::hstring name{L"CrossFade"};
    effects::IGraphicsEffectSource inputs[2]{
        composition::CompositionEffectSourceParameter{L"source1"},
        composition::CompositionEffectSourceParameter{L"source2"}
    };
};

inline composition::CompositionEffectFactory CreateCrossFadeFactory(const composition::Compositor& compositor) {
    return compositor.CreateEffectFactory(winrt::make<CrossFadeEffectDesc>(), {kWeightPath});
}

inline composition::CompositionEffectBrush MakeCrossFadeBrush(
        const composition::CompositionEffectFactory& factory,
        const composition::CompositionSurfaceBrush& native,
        const composition::CompositionSurfaceBrush& hd) {
    auto brush = factory.CreateBrush();
    brush.SetSourceParameter(L"source1", native);
    brush.SetSourceParameter(L"source2", hd);
    brush.Properties().InsertScalar(kWeightPath, 0.0f);
    return brush;
}

}  // namespace TDockWin11::xaml
