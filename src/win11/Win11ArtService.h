#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <propsys.h>
#include <wincodec.h>
#include <shlwapi.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace TDockWin11 {

struct Pixel {
    uint8_t blue, green, red, alpha;
};
static_assert(sizeof(Pixel) == 4);

struct Raster {
    int width = 0;
    int height = 0;
    std::vector<Pixel> pixels;
    explicit operator bool() const { return width > 0 && height > 0 && pixels.size() == static_cast<size_t>(width) * height; }
    const Pixel& At(int x, int y) const { return pixels[static_cast<size_t>(y) * width + x]; }
};

enum class ArtVariant : int {
    DarkUnplated = 0,
    LightUnplated = 1,
    PackagePlain = 2,
    ShellIcon = 3,
};

enum class PackageTheme { Any, Light, Dark };

struct ArtCandidate {
    Raster canvas;      // Full original canvas preserving Win11 optical margins.
    int inkWidth = 0;   // Non-transparent ink width inside canvas.
    int inkHeight = 0;  // Non-transparent ink height inside canvas.
    ArtVariant variant = ArtVariant::ShellIcon;
    PackageTheme theme = PackageTheme::Any;

    bool SupportsTheme(bool light) const {
        return theme == PackageTheme::Any || theme == (light ? PackageTheme::Light : PackageTheme::Dark);
    }
};

struct Artwork {
    std::vector<ArtCandidate> images;
    uint64_t revision = 0;
};

struct ScreenPatch {
    int width = 0;
    int height = 0;
    Pixel bg{32, 32, 32, 255};
    std::vector<Pixel> pixels;  // Actual on-screen composited BGR pixels (alpha=255).
    explicit operator bool() const { return width > 0 && height > 0 && pixels.size() == static_cast<size_t>(width) * height; }
    const Pixel& At(int x, int y) const { return pixels[static_cast<size_t>(y) * width + x]; }
};

namespace detail {

struct ReleaseCom {
    void operator()(IUnknown* object) const { if (object) object->Release(); }
};
template <typename T>
using Com = std::unique_ptr<T, ReleaseCom>;

struct ScopedComInit {
    bool uninit = false;
    explicit ScopedComInit(DWORD coInit = COINIT_MULTITHREADED) noexcept {
        const HRESULT hr = CoInitializeEx(nullptr, coInit);
        uninit = SUCCEEDED(hr);
    }
    ~ScopedComInit() {
        if (uninit) CoUninitialize();
    }
    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;
};

struct FreeCoTaskMem {
    void operator()(void* value) const { CoTaskMemFree(value); }
};

inline RECT InkBounds(const Raster& image) {
    RECT ink{image.width, image.height, 0, 0};
    for (int y = 0; y < image.height; ++y) {
        for (int x = 0; x < image.width; ++x) {
            if (image.At(x, y).alpha <= 8) continue;
            ink.left = std::min(ink.left, static_cast<LONG>(x));
            ink.top = std::min(ink.top, static_cast<LONG>(y));
            ink.right = std::max(ink.right, static_cast<LONG>(x + 1));
            ink.bottom = std::max(ink.bottom, static_cast<LONG>(y + 1));
        }
    }
    return ink;
}

inline Raster Trim(const Raster& image) {
    RECT ink = InkBounds(image);
    if (IsRectEmpty(&ink)) return {};
    Raster result{ink.right - ink.left, ink.bottom - ink.top, {}};
    result.pixels.reserve(static_cast<size_t>(result.width) * result.height);
    for (LONG y = ink.top; y < ink.bottom; ++y) {
        const Pixel* row = &image.At(ink.left, y);
        result.pixels.insert(result.pixels.end(), row, row + result.width);
    }
    return result;
}

using Weights = std::vector<std::vector<std::pair<int, double>>>;

inline Weights ResamplingWeights(int source, int destination) {
    Weights weights(destination);
    const double ratio = static_cast<double>(source) / destination;
    for (int i = 0; i < destination; ++i) {
        if (ratio >= 1.0) {
            double left = i * ratio, right = (i + 1) * ratio;
            for (int p = static_cast<int>(left); p < right && p < source; ++p) {
                double weight = (std::min(right, p + 1.0) - std::max(left, static_cast<double>(p))) / ratio;
                if (weight > 0.0) weights[i].emplace_back(p, weight);
            }
        } else {
            double position = (i + 0.5) * ratio - 0.5;
            int start = static_cast<int>(std::floor(position));
            for (int p = start - 1; p <= start + 2; ++p) {
                double x = std::abs(position - p);
                double weight = x <= 1.0 ? (1.5 * x - 2.5) * x * x + 1.0
                              : x < 2.0 ? ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0
                              : 0.0;
                weights[i].emplace_back(std::clamp(p, 0, source - 1), weight);
            }
        }
    }
    return weights;
}

inline void Resample(const Raster& source, Pixel* output, int stride, int width, int height) {
    const auto horizontal = ResamplingWeights(source.width, width);
    const auto vertical = ResamplingWeights(source.height, height);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            double blue = 0, green = 0, red = 0, alpha = 0;
            for (const auto& [sy, wy] : vertical[y]) {
                for (const auto& [sx, wx] : horizontal[x]) {
                    const double weight = wx * wy;
                    const auto& pixel = source.At(sx, sy);
                    blue += pixel.blue * weight;
                    green += pixel.green * weight;
                    red += pixel.red * weight;
                    alpha += pixel.alpha * weight;
                }
            }
            const int opacity = std::clamp(static_cast<int>(std::lround(alpha)), 0, 255);
            auto channel = [opacity](double value) {
                return static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(value)), 0, opacity));
            };
            output[y * stride + x] = {channel(blue), channel(green), channel(red), static_cast<uint8_t>(opacity)};
        }
    }
}

// One pass on the final downsampled canvas, never on the live XAML input,
// the reference used for matching or the cached raster on a device redraw.
// In PBGRA, sum(channel) / sum(alpha) is the coverage-weighted straight
// colour. Transparent padding contributes to coverage but never to colour.
inline bool SharpenDownsample(Raster& canvas, int srcW, int srcH, int dstW, int dstH) {
    if (!canvas || srcW <= dstW || srcH <= dstH) return false;
    constexpr double rgbStrength = .60;
    constexpr double alphaStrength = .30;
    const Raster input = canvas; // every 3x3 neighbourhood reads the same original
    for (int y = 0; y < input.height; ++y) {
        for (int x = 0; x < input.width; ++x) {
            const Pixel c = input.At(x,y);
            auto& out = canvas.pixels[size_t(y)*input.width + x];
            if (!c.alpha) { out = {}; continue; }
            // Fade both terms through soft shadows. Protect very low alpha
            // from unpremultiplication noise and preserve the ink cutoff.
            if (c.alpha <= 8) continue;
            const double t = std::min(1.0, (c.alpha - 8.0) / (64.0 - 8.0));
            const double strength = t*t*(3.0-2.0*t);
            double sum[3]{}, lo[3]{1,1,1}, hi[3]{};
            int sumA = 0, n = 0, lowA = 255, highA = 0;
            for (int j = std::max(0,y-1); j <= std::min(y+1,input.height-1); ++j) {
                for (int i = std::max(0,x-1); i <= std::min(x+1,input.width-1); ++i) {
                    const auto& p = input.At(i,j);
                    const int a = p.alpha;
                    lowA = std::min(lowA, a);
                    highA = std::max(highA, a);
                    ++n;
                    if (!a) continue;
                    sumA += a;
                    const double bgr[] = {double(p.blue), double(p.green), double(p.red)};
                    for (int k=0; k<3; ++k) {
                        sum[k] += bgr[k];
                        const double color = bgr[k]/a;
                        lo[k] = std::min(lo[k], color);
                        hi[k] = std::max(hi[k], color);
                    }
                }
            }
            const double a = c.alpha + alphaStrength * strength * (c.alpha - double(sumA)/n);
            const auto opacity = static_cast<uint8_t>(std::clamp(int(std::lround(a)), lowA, highA));
            auto sharpen = [&](int k, uint8_t value) {
                const double old = double(value) / c.alpha;
                const double mean = sum[k]/sumA;
                // A one-byte PBGRA rounding difference becomes large after
                // division by partial coverage. When changing coverage, use
                // the weighted colour in that noise floor, not its residual.
                const double delta = old - mean;
                const double enhanced = opacity != c.alpha && std::abs(delta)*c.alpha <= 1.0
                    ? mean : old + rgbStrength * strength * delta;
                const double straight = std::clamp(enhanced, lo[k], hi[k]);
                return static_cast<uint8_t>(std::lround(straight * opacity));
            };
            out = {sharpen(0,c.blue), sharpen(1,c.green), sharpen(2,c.red), opacity};
        }
    }
    return true;
}

// Re-frame an icon's trimmed ink centered inside a square canvas at the given fill ratio.
inline Raster ReframeCandidateCanvas(const ArtCandidate& cand, double fillRatio = 0.90) {
    if (!cand.canvas) return {};
    const Raster trimmed = Trim(cand.canvas);
    if (!trimmed) return {};
    const int side = std::clamp(
        static_cast<int>(std::lround(std::max(trimmed.width, trimmed.height) / fillRatio)), 32, 512);
    Raster square{side, side, std::vector<Pixel>(static_cast<size_t>(side) * side, Pixel{0, 0, 0, 0})};
    const int ox = (side - trimmed.width) / 2;
    const int oy = (side - trimmed.height) / 2;
    for (int y = 0; y < trimmed.height; ++y) {
        std::copy_n(&trimmed.At(0, y), trimmed.width, &square.pixels[static_cast<size_t>(oy + y) * side + ox]);
    }
    return square;
}

// Keep original square canvas when the icon fills >= 65% of the frame (exact Win11 optical padding).
// Only re-frame padded legacy Win32 icons (e.g. a 48px icon centered inside a 128px shell bitmap).
inline Raster NormalizeCandidateCanvas(const ArtCandidate& cand) {
    if (!cand.canvas) return {};
    const int maxDim = std::max(cand.canvas.width, cand.canvas.height);
    const int maxInk = std::max(cand.inkWidth, cand.inkHeight);
    if (cand.canvas.width == cand.canvas.height && maxInk * 100 >= maxDim * 65) {
        return cand.canvas;
    }
    return ReframeCandidateCanvas(cand, 0.90);
}

// Compare a premultiplied candidate composited over screenPatch.bg against actual on-screen pixels,
// searching a +-1px subpixel alignment neighborhood so DPI rounding never causes false mismatches.
inline double ScreenCompositeError(const Raster& normalizedCanvas, const ScreenPatch& patch) {
    if (!normalizedCanvas || !patch) return 1.0;
    Raster down{patch.width, patch.height, std::vector<Pixel>(static_cast<size_t>(patch.width) * patch.height)};
    Resample(normalizedCanvas, down.pixels.data(), patch.width, patch.width, patch.height);

    double bestErr = 1.0;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            double diffSum = 0.0;
            int samples = 0;
            for (int y = 0; y < patch.height; ++y) {
                const int sy = y + dy;
                if (sy < 0 || sy >= patch.height) continue;
                for (int x = 0; x < patch.width; ++x) {
                    const int sx = x + dx;
                    if (sx < 0 || sx >= patch.width) continue;
                    const Pixel& c = down.At(x, y);
                    const Pixel& act = patch.At(sx, sy);
                    const int invA = 255 - c.alpha;
                    const int predB = std::min(255, static_cast<int>(c.blue) + (static_cast<int>(patch.bg.blue) * invA + 127) / 255);
                    const int predG = std::min(255, static_cast<int>(c.green) + (static_cast<int>(patch.bg.green) * invA + 127) / 255);
                    const int predR = std::min(255, static_cast<int>(c.red) + (static_cast<int>(patch.bg.red) * invA + 127) / 255);
                    diffSum += std::abs(predB - static_cast<int>(act.blue)) +
                               std::abs(predG - static_cast<int>(act.green)) +
                               std::abs(predR - static_cast<int>(act.red));
                    ++samples;
                }
            }
            if (samples > 0) {
                bestErr = std::min(bestErr, diffSum / (samples * 3.0 * 255.0));
            }
        }
    }
    return bestErr;
}

inline ArtCandidate ReadBitmapCandidate(IWICImagingFactory* factory, IWICBitmapSource* source, ArtVariant variant) {
    UINT width = 0, height = 0;
    if (FAILED(source->GetSize(&width, &height)) || !width || !height || width > 512 || height > 512) return {};
    IWICFormatConverter* raw = nullptr;
    if (FAILED(factory->CreateFormatConverter(&raw))) return {};
    Com<IWICFormatConverter> converter(raw);
    if (FAILED(converter->Initialize(source, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                     nullptr, 0, WICBitmapPaletteTypeCustom))) return {};
    Raster result{static_cast<int>(width), static_cast<int>(height),
                  std::vector<Pixel>(static_cast<size_t>(width) * height)};
    if (FAILED(converter->CopyPixels(nullptr, width * 4, width * height * 4,
                                     reinterpret_cast<BYTE*>(result.pixels.data())))) return {};
    const RECT ink = InkBounds(result);
    if (IsRectEmpty(&ink)) return {};
    return ArtCandidate{std::move(result), ink.right - ink.left, ink.bottom - ink.top, variant};
}

inline ArtCandidate ReadPngCandidate(IWICImagingFactory* factory, const std::filesystem::path& path, ArtVariant variant) {
    IWICBitmapDecoder* raw = nullptr;
    if (FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                   WICDecodeMetadataCacheOnDemand, &raw))) return {};
    Com<IWICBitmapDecoder> decoder(raw);
    IWICBitmapFrameDecode* frame = nullptr;
    if (FAILED(decoder->GetFrame(0, &frame))) return {};
    Com<IWICBitmapFrameDecode> source(frame);
    return ReadBitmapCandidate(factory, source.get(), variant);
}

inline ArtCandidate ReadShellImageCandidate(IWICImagingFactory* factory, IShellItem2* item) {
    IShellItemImageFactory* raw = nullptr;
    if (FAILED(item->QueryInterface(IID_PPV_ARGS(&raw)))) return {};
    Com<IShellItemImageFactory> images(raw);
    HBITMAP bitmap = nullptr;
    const auto flags = static_cast<SIIGBF>(SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK);
    if (FAILED(images->GetImage({256, 256}, flags, &bitmap)) || !bitmap) return {};
    IWICBitmap* decoded = nullptr;
    const HRESULT result = factory->CreateBitmapFromHBITMAP(bitmap, nullptr, WICBitmapUseAlpha, &decoded);
    ArtCandidate cand{};
    if (SUCCEEDED(result)) {
        Com<IWICBitmap> source(decoded);
        cand = ReadBitmapCandidate(factory, source.get(), ArtVariant::ShellIcon);
    }
    DeleteObject(bitmap);
    return cand;
}

inline std::wstring ItemProperty(IShellItem2* item, PCWSTR name) {
    PROPERTYKEY key{};
    PWSTR value = nullptr;
    if (FAILED(PSGetPropertyKeyFromName(name, &key)) || FAILED(item->GetString(key, &value)) || !value) return {};
    std::unique_ptr<wchar_t, FreeCoTaskMem> owned(value);
    return value;
}

inline void AddLogoVariants(IWICImagingFactory* factory, const std::filesystem::path& logo,
                            PackageTheme theme, std::vector<ArtCandidate>& images) {
    using std::filesystem::path;
    const auto folder = logo.parent_path();
    const size_t before = images.size();
    const auto pattern = folder / (logo.stem().wstring() + L".*.png");
    path best[3];
    int sizes[3]{};
    WIN32_FIND_DATAW data{};
    HANDLE search = FindFirstFileW(pattern.c_str(), &data);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring name(data.cFileName);
            CharLowerBuffW(name.data(), static_cast<DWORD>(name.size()));
            if (!name.ends_with(L".png")) continue;
            if (name.find(L"contrast-") != std::wstring_view::npos) continue;

            int variant = 2;
            if (name.find(L"altform-lightunplated") != std::wstring_view::npos) variant = 1;
            else if (name.find(L"altform-unplated") != std::wstring_view::npos) variant = 0;

            int size = 1;
            for (auto prefix : {std::wstring_view(L".targetsize-"), std::wstring_view(L"_targetsize-"),
                                std::wstring_view(L".scale-"), std::wstring_view(L"_scale-")}) {
                const size_t index = name.find(prefix);
                if (index != name.npos) {
                    size = _wtoi(data.cFileName + index + prefix.size());
                    if (prefix.find(L"scale-") != std::wstring_view::npos) size = size * 44 / 100;
                    break;
                }
            }
            if (size > sizes[variant]) {
                sizes[variant] = size;
                best[variant] = folder / data.cFileName;
            }
        } while (FindNextFileW(search, &data));
        FindClose(search);
    }

    constexpr ArtVariant kVariants[3] = {
        ArtVariant::DarkUnplated, ArtVariant::LightUnplated, ArtVariant::PackagePlain
    };
    for (int i = 0; i < 3; ++i) {
        if (best[i].empty()) continue;
        const auto variant = (theme == PackageTheme::Light && i == 0)
            ? ArtVariant::LightUnplated : kVariants[i];
        auto cand = ReadPngCandidate(factory, best[i], variant);
        cand.theme = theme;
        if (cand.canvas) images.push_back(std::move(cand));
    }
    if (images.size() == before) {
        auto cand = ReadPngCandidate(factory, logo, ArtVariant::PackagePlain);
        cand.theme = theme;
        if (cand.canvas) images.push_back(std::move(cand));
    }
}

// Both themes share an app-id cache. Keep the qualifier so a delayed match or
// a theme change cannot pick a resource from the opposite theme.
inline void CollectPackageLogos(IWICImagingFactory* factory, const std::filesystem::path& logo,
                                std::vector<ArtCandidate>& images) {
    auto folder = logo.parent_path();
    const auto inFolder = [&folder](const wchar_t* s) { return _wcsicmp(folder.filename().c_str(), s) == 0; };
    if (inFolder(L"theme-light") || inFolder(L"theme-dark")) folder = folder.parent_path();
    if (inFolder(L"contrast-standard")) folder = folder.parent_path();
    const auto name = logo.filename();
    AddLogoVariants(factory, folder / name, PackageTheme::Any, images);
    for (auto theme : {PackageTheme::Light, PackageTheme::Dark}) {
        const auto sub = theme == PackageTheme::Light ? L"theme-light" : L"theme-dark";
        AddLogoVariants(factory, folder / L"contrast-standard" / sub / name, theme, images);
        AddLogoVariants(factory, folder / sub / name, theme, images);
    }
}

inline void AddPackageImages(IWICImagingFactory* factory, IShellItem2* item, std::vector<ArtCandidate>& images) {
    using std::filesystem::path;
    const auto install = path(ItemProperty(item, L"System.AppUserModel.PackageInstallPath"));
    const auto relative = path(ItemProperty(item, L"System.Tile.SmallLogoPath"));
    if (!install.is_absolute() || relative.empty() || relative.has_root_path()) return;
    for (const auto& part : relative) if (part == L"..") return;
    CollectPackageLogos(factory, install / relative, images);
}

inline std::wstring ExpandKnownFolderPath(std::wstring_view appId) {
    if (appId.size() < 39 || appId[0] != L'{') return {};
    const size_t closeBrace = appId.find(L'}');
    if (closeBrace == std::wstring_view::npos || closeBrace + 1 >= appId.size() || appId[closeBrace + 1] != L'\\') {
        return {};
    }
    const std::wstring guidStr(appId.substr(0, closeBrace + 1));
    KNOWNFOLDERID folderId{};
    if (FAILED(CLSIDFromString(guidStr.c_str(), &folderId))) return {};
    PWSTR folderPath = nullptr;
    if (FAILED(SHGetKnownFolderPath(folderId, 0, nullptr, &folderPath)) || !folderPath) return {};
    std::unique_ptr<wchar_t, FreeCoTaskMem> owned(folderPath);
    return std::wstring(folderPath) + std::wstring(appId.substr(closeBrace + 1));
}

inline std::shared_ptr<Artwork> LoadArtForAppId(IWICImagingFactory* factory, const std::wstring& appId) {
    auto result = std::make_shared<Artwork>();
    if (appId.empty()) return result;

    // 1. Standard AppsFolder lookup (UWP, MSIX, Explorer, Edge, Start-menu registered Win32 apps).
    {
        IShellItem2* item = nullptr;
        const std::wstring appPath = L"shell:AppsFolder\\" + appId;
        if (SUCCEEDED(SHCreateItemFromParsingName(appPath.c_str(), nullptr, IID_PPV_ARGS(&item))) && item) {
            Com<IShellItem2> app(item);
            if (appId.find(L'!') != std::wstring::npos) {
                AddPackageImages(factory, app.get(), result->images);
            }
            if (auto cand = ReadShellImageCandidate(factory, app.get()); cand.canvas) {
                result->images.push_back(std::move(cand));
            }
        }
    }

    // 2. KnownFolder-prefixed Win32 AppID (e.g. "{GUID}\foo.exe").
    const std::wstring expanded = ExpandKnownFolderPath(appId);
    if (!expanded.empty()) {
        IShellItem2* item = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(expanded.c_str(), nullptr, IID_PPV_ARGS(&item))) && item) {
            Com<IShellItem2> file(item);
            if (auto cand = ReadShellImageCandidate(factory, file.get()); cand.canvas) {
                result->images.push_back(std::move(cand));
            }
        }
    }

    // 3. Direct filesystem path AppID (unpackaged portable Win32 exe, including %EnvVar% paths).
    std::wstring directPath = appId;
    if (directPath.find(L'%') != std::wstring::npos) {
        wchar_t expandedBuf[MAX_PATH * 2]{};
        const DWORD n = ExpandEnvironmentStringsW(directPath.c_str(), expandedBuf, ARRAYSIZE(expandedBuf));
        if (n > 0 && n < ARRAYSIZE(expandedBuf)) directPath = expandedBuf;
    }
    if (directPath.size() >= 3 &&
        ((directPath[1] == L':' && directPath[2] == L'\\') || (directPath[0] == L'\\' && directPath[1] == L'\\'))) {
        IShellItem2* item = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(directPath.c_str(), nullptr, IID_PPV_ARGS(&item))) && item) {
            Com<IShellItem2> file(item);
            if (auto cand = ReadShellImageCandidate(factory, file.get()); cand.canvas) {
                result->images.push_back(std::move(cand));
            }
        }
    }

    return result;
}

}  // namespace detail

inline bool SystemUsesLightTaskbarTheme() {
    DWORD val = 0;
    DWORD cb = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &cb) == ERROR_SUCCESS) {
        return val != 0;
    }
    return false;
}

// Fast synchronous (<0.2ms) GDI screen capture of a resting taskbar icon + its local background ring.
inline bool CaptureTaskbarIconPatch(HWND trayHwnd, RECT iconScreenRect, ScreenPatch& out) {
    out = {};
    const int iconW = iconScreenRect.right - iconScreenRect.left;
    const int iconH = iconScreenRect.bottom - iconScreenRect.top;
    if (!trayHwnd || iconW < 12 || iconH < 12 || iconW > 128 || iconH > 128) return false;

    const POINT probes[3] = {
        {(iconScreenRect.left + iconScreenRect.right) / 2, (iconScreenRect.top + iconScreenRect.bottom) / 2},
        {iconScreenRect.left + 2, iconScreenRect.top + 2},
        {iconScreenRect.right - 2, iconScreenRect.bottom - 2},
    };
    for (const auto& pt : probes) {
        HWND hit = WindowFromPoint(pt);
        if (!hit || GetAncestor(hit, GA_ROOT) != trayHwnd) return false;
    }

    constexpr int kPad = 4;
    const int capW = iconW + kPad * 2;
    const int capH = iconH + kPad * 2;

    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return false;
    HDC memDc = CreateCompatibleDC(screenDc);
    if (!memDc) {
        ReleaseDC(nullptr, screenDc);
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
    bmi.bmiHeader.biWidth = capW;
    bmi.bmiHeader.biHeight = -capH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (bmp && bits) {
        HGDIOBJ old = SelectObject(memDc, bmp);
        if (BitBlt(memDc, 0, 0, capW, capH, screenDc,
                   iconScreenRect.left - kPad, iconScreenRect.top - kPad, SRCCOPY)) {
            GdiFlush();
            const auto* src = static_cast<const Pixel*>(bits);

            // Sample background from top 2 rows directly above the icon (inside #BackgroundElement, outside #Icon).
            std::vector<uint8_t> bs, gs, rs;
            bs.reserve(static_cast<size_t>(iconW) * 2);
            gs.reserve(static_cast<size_t>(iconW) * 2);
            rs.reserve(static_cast<size_t>(iconW) * 2);
            for (int y = 0; y < 2; ++y) {
                for (int x = kPad; x < kPad + iconW; ++x) {
                    const Pixel& p = src[static_cast<size_t>(y) * capW + x];
                    bs.push_back(p.blue);
                    gs.push_back(p.green);
                    rs.push_back(p.red);
                }
            }
            if (!bs.empty()) {
                const size_t mid = bs.size() / 2;
                std::nth_element(bs.begin(), bs.begin() + mid, bs.end());
                std::nth_element(gs.begin(), gs.begin() + mid, gs.end());
                std::nth_element(rs.begin(), rs.begin() + mid, rs.end());
                out.bg = Pixel{bs[mid], gs[mid], rs[mid], 255};
                out.width = iconW;
                out.height = iconH;
                out.pixels.resize(static_cast<size_t>(iconW) * iconH);
                for (int y = 0; y < iconH; ++y) {
                    for (int x = 0; x < iconW; ++x) {
                        Pixel p = src[static_cast<size_t>(y + kPad) * capW + (x + kPad)];
                        p.alpha = 255;
                        out.pixels[static_cast<size_t>(y) * iconW + x] = p;
                    }
                }
                ok = true;
            }
        }
        SelectObject(memDc, old);
    }
    if (bmp) DeleteObject(bmp);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
    return ok;
}

struct HdMatchResult {
    bool matched = false;
    bool usedScreenVerify = false;
    bool sharpened = false;
    int sourceWidth = 0;
    int sourceHeight = 0;
    int canvasWidth = 0;
    int canvasHeight = 0;
    int candidateCount = 0;
    double error = 1.0;
    double bestCandidateError = 1.0;
    Raster raster;
    std::vector<uint8_t> pngBytes;
};

// Encode a 32bpp PBGRA raster into an in-memory straight-alpha PNG byte buffer for LoadedImageSurface.
inline bool EncodeRasterToPng(const Raster& pbgra, std::vector<uint8_t>& outPng) {
    outPng.clear();
    if (!pbgra) return false;

    detail::ScopedComInit comInit(COINIT_MULTITHREADED);

    std::vector<uint8_t> straight(static_cast<size_t>(pbgra.width) * pbgra.height * 4);
    for (size_t i = 0; i < pbgra.pixels.size(); ++i) {
        const auto& p = pbgra.pixels[i];
        uint8_t b = 0, g = 0, r = 0;
        if (p.alpha > 0) {
            b = static_cast<uint8_t>(std::min(255, (static_cast<int>(p.blue) * 255 + p.alpha / 2) / p.alpha));
            g = static_cast<uint8_t>(std::min(255, (static_cast<int>(p.green) * 255 + p.alpha / 2) / p.alpha));
            r = static_cast<uint8_t>(std::min(255, (static_cast<int>(p.red) * 255 + p.alpha / 2) / p.alpha));
        }
        straight[i * 4 + 0] = b;
        straight[i * 4 + 1] = g;
        straight[i * 4 + 2] = r;
        straight[i * 4 + 3] = p.alpha;
    }

    IWICImagingFactory* rawFactory = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&rawFactory)))) {
        return false;
    }
    detail::Com<IWICImagingFactory> factory(rawFactory);

    IStream* rawMem = nullptr;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &rawMem))) return false;
    detail::Com<IStream> memStream(rawMem);

    IWICStream* rawWicStream = nullptr;
    if (FAILED(factory->CreateStream(&rawWicStream))) return false;
    detail::Com<IWICStream> wicStream(rawWicStream);
    if (FAILED(wicStream->InitializeFromIStream(memStream.get()))) return false;

    IWICBitmapEncoder* rawEnc = nullptr;
    if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &rawEnc))) return false;
    detail::Com<IWICBitmapEncoder> encoder(rawEnc);
    if (FAILED(encoder->Initialize(wicStream.get(), WICBitmapEncoderNoCache))) return false;

    IWICBitmapFrameEncode* rawFrame = nullptr;
    if (FAILED(encoder->CreateNewFrame(&rawFrame, nullptr))) return false;
    detail::Com<IWICBitmapFrameEncode> frame(rawFrame);
    if (FAILED(frame->Initialize(nullptr))) return false;
    if (FAILED(frame->SetSize(static_cast<UINT>(pbgra.width), static_cast<UINT>(pbgra.height)))) return false;

    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&fmt))) return false;
    const UINT stride = static_cast<UINT>(pbgra.width * 4);
    if (FAILED(frame->WritePixels(static_cast<UINT>(pbgra.height), stride,
                                  static_cast<UINT>(straight.size()), straight.data()))) return false;
    if (FAILED(frame->Commit()) || FAILED(encoder->Commit())) return false;

    HGLOBAL hGlobal = nullptr;
    if (FAILED(GetHGlobalFromStream(memStream.get(), &hGlobal)) || !hGlobal) return false;
    STATSTG stat{};
    if (FAILED(memStream->Stat(&stat, STATFLAG_NONAME))) return false;
    const size_t len = static_cast<size_t>(stat.cbSize.QuadPart);
    if (!len) return false;
    const void* locked = GlobalLock(hGlobal);
    if (!locked) return false;
    outPng.assign(static_cast<const uint8_t*>(locked), static_cast<const uint8_t*>(locked) + len);
    GlobalUnlock(hGlobal);
    return true;
}

// Compare premultiplied channels, including coverage, independent of the
// taskbar color and of how much transparent padding each resource contains.
inline double AlphaSimilarityError(const Raster& native, const Raster& candidate) {
    if (!native || !candidate) return 1.0;
    constexpr int grid = 32;
    int difference = 0;
    for (int y = 0; y < grid; ++y) {
        for (int x = 0; x < grid; ++x) {
            const auto sample = [x, y](const Raster& r) -> const Pixel& {
                return r.At((2*x+1)*r.width/(2*grid), (2*y+1)*r.height/(2*grid));
            };
            const auto& a = sample(native);
            const auto& b = sample(candidate);
            difference += std::abs(a.blue - b.blue) + std::abs(a.green - b.green) +
                          std::abs(a.red - b.red) + std::abs(a.alpha - b.alpha);
        }
    }
    return difference / (grid * grid * 4.0 * 255.0);
}

inline HdMatchResult BuildInkAlignedHdIcon(const Raster& native, const Artwork& art,
                                         int peakW, int peakH, bool encodePng = false, bool lightTheme = false) {
    HdMatchResult out{};
    out.candidateCount = static_cast<int>(art.images.size());
    if (!native || peakW <= 0 || peakH <= 0 || peakW > 256 || peakH > 256) return out;
    const auto ink = detail::InkBounds(native);
    auto trimmed = detail::Trim(native);
    if (!trimmed) return out;
    Raster best;
    for (const auto& image : art.images) {
        if (!image.canvas || !image.SupportsTheme(lightTheme)) continue;
        auto candidate = detail::Trim(image.canvas);
        if (candidate.width <= trimmed.width || candidate.height <= trimmed.height) continue;
        double error = AlphaSimilarityError(trimmed, candidate);
        if (error > out.bestCandidateError ||
            (error == out.bestCandidateError && candidate.pixels.size() <= best.pixels.size())) continue;
        out.bestCandidateError = error;
        if (error > 0.24) continue;
        best = std::move(candidate);
        out.sourceWidth = image.canvas.width;
        out.sourceHeight = image.canvas.height;
    }
    if (!best) return out;

    // Match TDockNative's integer ink-box mapping before centering the
    // aspect-preserving fit. Resample just once into the final peak canvas.
    int left = MulDiv(ink.left, peakW, native.width);
    int top = MulDiv(ink.top, peakH, native.height);
    const int w = MulDiv(ink.right, peakW, native.width) - left;
    const int h = MulDiv(ink.bottom, peakH, native.height) - top;
    if (w <= 0 || h <= 0) return out;
    const double scale = std::min(double(w) / best.width, double(h) / best.height);
    const int fitW = std::clamp(static_cast<int>(std::lround(best.width * scale)), 1, w);
    const int fitH = std::clamp(static_cast<int>(std::lround(best.height * scale)), 1, h);
    left += (w - fitW) / 2;
    top += (h - fitH) / 2;
    Raster canvas{peakW, peakH, std::vector<Pixel>(static_cast<size_t>(peakW) * peakH)};
    detail::Resample(best, canvas.pixels.data() + top * peakW + left, peakW, fitW, fitH);
    out.sharpened = detail::SharpenDownsample(canvas, best.width, best.height, fitW, fitH);
    if (encodePng && !EncodeRasterToPng(canvas, out.pngBytes)) return out;
    out.matched = true;
    out.error = out.bestCandidateError;
    out.canvasWidth = peakW;
    out.canvasHeight = peakH;
    out.raster = std::move(canvas);
    return out;
}

// Match an HD candidate against the on-screen resting icon (when unobstructed) or theme preference,
// and resample ONCE directly onto the exact physical peak pixel canvas for 1:1 GPU upload.
inline HdMatchResult BuildScreenMatchedHdIcon(const ScreenPatch* screenPatch, bool lightTheme,
                                              int restingWPx, int restingHPx,
                                              const Artwork& artwork,
                                              int canvasW = 44, int canvasH = 44,
                                              bool encodePng = false) {
    HdMatchResult out{};
    out.candidateCount = static_cast<int>(artwork.images.size());
    if (artwork.images.empty()) return out;

    const int minHdInk = std::max(restingWPx, restingHPx);
    Raster bestNorm;
    const ArtCandidate* bestCand = nullptr;
    // Keep a strict 0.22 acceptance ceiling (rejects wrong icons cleanly) while evaluating
    // native + 90%/80% optical framing so UWP targetsize-256 vs targetsize-32 padding differences align.
    double bestError = 0.22;

    if (screenPatch && *screenPatch) {
        out.usedScreenVerify = true;
        auto tryFraming = [&](const ArtCandidate& cand, Raster framing) {
            if (!framing) return;
            const double err = detail::ScreenCompositeError(framing, *screenPatch);
            if (err < out.bestCandidateError) out.bestCandidateError = err;
            if (err < bestError) {
                bestError = err;
                bestCand = &cand;
                bestNorm = std::move(framing);
            }
        };
        for (const auto& cand : artwork.images) {
            if (!cand.canvas || !cand.SupportsTheme(lightTheme) ||
                std::max(cand.inkWidth, cand.inkHeight) <= minHdInk) continue;
            tryFraming(cand, detail::NormalizeCandidateCanvas(cand));
            const int maxDim = std::max(cand.canvas.width, cand.canvas.height);
            const int maxInk = std::max(cand.inkWidth, cand.inkHeight);
            if (cand.canvas.width == cand.canvas.height) {
                if (maxInk * 100 >= maxDim * 65 && maxInk * 100 < maxDim * 92) {
                    tryFraming(cand, detail::ReframeCandidateCanvas(cand, 0.90));
                }
                if (maxInk * 100 > maxDim * 85) {
                    tryFraming(cand, detail::ReframeCandidateCanvas(cand, 0.80));
                }
            }
        }
    } else {
        // Fallback when taskbar button is temporarily occluded: pick best theme-matching HD variant.
        auto variantRank = [lightTheme](ArtVariant v) {
            if (lightTheme) {
                switch (v) {
                    case ArtVariant::LightUnplated: return 0;
                    case ArtVariant::PackagePlain: return 1;
                    case ArtVariant::ShellIcon: return 2;
                    case ArtVariant::DarkUnplated: return 3;
                }
            } else {
                switch (v) {
                    case ArtVariant::DarkUnplated: return 0;
                    case ArtVariant::PackagePlain: return 1;
                    case ArtVariant::ShellIcon: return 2;
                    case ArtVariant::LightUnplated: return 3;
                }
            }
            return 4;
        };
        int bestRank = 99;
        for (const auto& cand : artwork.images) {
            if (!cand.canvas || !cand.SupportsTheme(lightTheme) ||
                std::max(cand.inkWidth, cand.inkHeight) <= minHdInk) continue;
            const int r = variantRank(cand.variant);
            if (r < bestRank) {
                Raster norm = detail::NormalizeCandidateCanvas(cand);
                if (!norm) continue;
                bestRank = r;
                bestCand = &cand;
                bestNorm = std::move(norm);
                bestError = 0.0;
            }
        }
    }

    if (!bestCand || !bestNorm) return out;

    canvasW = std::clamp(canvasW, 24, 256);
    canvasH = std::clamp(canvasH, 24, 256);
    Raster finalCanvas{canvasW, canvasH, std::vector<Pixel>(static_cast<size_t>(canvasW) * canvasH, Pixel{0, 0, 0, 0})};
    detail::Resample(bestNorm, finalCanvas.pixels.data(), canvasW, canvasW, canvasH);
    out.sharpened = detail::SharpenDownsample(finalCanvas, bestNorm.width, bestNorm.height, canvasW, canvasH);
    if (encodePng && !EncodeRasterToPng(finalCanvas, out.pngBytes)) return out;

    out.matched = true;
    out.sourceWidth = bestCand->canvas.width;
    out.sourceHeight = bestCand->canvas.height;
    out.canvasWidth = canvasW;
    out.canvasHeight = canvasH;
    out.error = bestError;
    out.raster = std::move(finalCanvas);
    return out;
}

inline HdMatchResult BuildScreenMatchedHdIconPng(const ScreenPatch* screenPatch, bool lightTheme,
                                                 int restingWPx, int restingHPx,
                                                 const Artwork& artwork,
                                                 int canvasW = 44, int canvasH = 44) {
    return BuildScreenMatchedHdIcon(screenPatch, lightTheme, restingWPx, restingHPx,
                                    artwork, canvasW, canvasH, true);
}

class Win11ArtService {
public:
    static Win11ArtService& Instance() {
        static auto* service = new Win11ArtService();
        return *service;
    }

    void SetNotifyCallback(std::function<void()> callback) {
        std::lock_guard lock(m_mutex);
        m_notify = std::move(callback);
    }

    std::shared_ptr<const Artwork> Request(const std::wstring& appId, bool& loaded) {
        loaded = false;
        if (appId.empty()) {
            loaded = true;
            return {};
        }
        std::lock_guard lock(m_mutex);
        EnsureWorkerLocked();
        auto it = m_cache.find(appId);
        if (it != m_cache.end()) {
            it->second.lastUsed = ++m_accessOrder;
            loaded = !it->second.loading;
            return it->second.artwork;
        }
        if (m_cache.size() >= kMaxEntries) EvictOldestLocked();
        m_cache.emplace(appId, CacheEntry{nullptr, ++m_accessOrder, 0, true});
        m_pending.push_back({appId, m_generation});
        m_wake.notify_one();
        return {};
    }

    void Clear() {
        std::lock_guard lock(m_mutex);
        ++m_generation;
        m_pending.clear();
        m_cache.clear();
        m_pixelBytes = 0;
    }

private:
    static constexpr size_t kMaxEntries = 128;
    static constexpr size_t kMaxBytes = 16 * 1024 * 1024;

    struct Pending {
        std::wstring appId;
        uint64_t generation = 0;
    };

    struct CacheEntry {
        std::shared_ptr<const Artwork> artwork;
        uint64_t lastUsed = 0;
        size_t pixelBytes = 0;
        bool loading = true;
    };

    Win11ArtService() = default;

    void EnsureWorkerLocked() {
        if (m_workerStarted) return;
        m_workerStarted = true;
        std::thread([this]() { WorkerLoop(); }).detach();
    }

    bool EvictOldestLocked() {
        auto oldest = m_cache.end();
        for (auto it = m_cache.begin(); it != m_cache.end(); ++it) {
            if (!it->second.loading && (oldest == m_cache.end() || it->second.lastUsed < oldest->second.lastUsed)) {
                oldest = it;
            }
        }
        if (oldest == m_cache.end()) return false;
        m_pixelBytes -= oldest->second.pixelBytes;
        m_cache.erase(oldest);
        return true;
    }

    void WorkerLoop() {
        if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return;
        IWICImagingFactory* raw = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&raw)))) {
            detail::Com<IWICImagingFactory> factory(raw);
            for (;;) {
                Pending req;
                {
                    std::unique_lock lock(m_mutex);
                    m_wake.wait(lock, [this]() { return !m_pending.empty(); });
                    req = std::move(m_pending.front());
                    m_pending.pop_front();
                }

                std::shared_ptr<Artwork> art;
                try {
                    art = detail::LoadArtForAppId(factory.get(), req.appId);
                } catch (...) {
                }

                std::function<void()> notify;
                {
                    std::lock_guard lock(m_mutex);
                    if (req.generation == m_generation) {
                        auto it = m_cache.find(req.appId);
                        if (it != m_cache.end() && it->second.loading) {
                            it->second.loading = false;
                            it->second.lastUsed = ++m_accessOrder;
                            if (art && !art->images.empty()) {
                                size_t bytes = 0;
                                for (const auto& img : art->images) {
                                    bytes += img.canvas.pixels.capacity() * sizeof(Pixel);
                                }
                                if (bytes <= kMaxBytes) {
                                    art->revision = it->second.lastUsed;
                                    it->second.pixelBytes = bytes;
                                    it->second.artwork = std::move(art);
                                    m_pixelBytes += bytes;
                                    while (m_pixelBytes > kMaxBytes && EvictOldestLocked()) {}
                                }
                            }
                            notify = m_notify;
                        }
                    }
                }
                if (notify) notify();
            }
        }
        CoUninitialize();
    }

    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::map<std::wstring, CacheEntry, std::less<>> m_cache;
    std::deque<Pending> m_pending;
    std::function<void()> m_notify;
    size_t m_pixelBytes = 0;
    uint64_t m_accessOrder = 0;
    uint64_t m_generation = 0;
    bool m_workerStarted = false;
};

}  // namespace TDockWin11
