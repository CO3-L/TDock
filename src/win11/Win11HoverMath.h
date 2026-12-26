#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace TDockWin11 {

inline constexpr double kMaxScale = 1.45;
inline constexpr double kRadiusDip = 100.0;
inline constexpr double kPeakRadiusDip = 8.0;
inline constexpr double kPeakBlendEndDip = 16.0;
inline constexpr double kNeighborTravelDip = 6.0;
inline constexpr double kEnterDurationMs = 85.0;
inline constexpr double kLeaveDurationMs = 125.0;
inline constexpr double kPeakNeighborFactor = 0.2862167011;  // max |t * (1 - t^2)^2|
inline constexpr double kAdjacentSeamMaxDip = 8.0;

inline float CrossFadeWeight(double scale) {
    constexpr double start = 1.03, end = 1.32;
    const double t = std::clamp((scale - start) / (end - start), 0.0, 1.0);
    return static_cast<float>(t * t * (3.0 - 2.0 * t));
}

// Untransformed XAML bounds, in frame DIPs. Shared seams belong to one button.
struct ButtonBounds {
    double left, top, width, height;

    bool VisibleIn(double frameW, double frameH) const {
        return width > 0 && height > 0 && frameW > 0 && frameH > 0 &&
               left < frameW && top < frameH && left + width > 0 && top + height > 0;
    }

    bool Contains(double x, double y) const {
        return x >= left && x < left + width && y >= top && y < top + height;
    }
};

// Hover stays active across buttons and narrow seams (<= 8 DIP, e.g. fractional-DPI
// rounding or divider spacing between icons), while rejecting search boxes and empty bar space.
inline bool IsHoveringButtonRow(double x, double y, double frameW, double frameH,
                                const std::vector<ButtonBounds>& buttons) {
    if (buttons.empty() || x < 0.0 || x >= frameW || y < 0.0 || y >= frameH) return false;
    bool hasLeftNeighbor = false;
    bool hasRightNeighbor = false;
    double nearestLeftEdge = -1e9;
    double nearestRightEdge = 1e9;
    for (const auto& b : buttons) {
        if (b.Contains(x, y)) return true;
        if (y < b.top || y >= b.top + b.height) continue;
        const double right = b.left + b.width;
        if (right <= x && right > nearestLeftEdge) {
            nearestLeftEdge = right;
            hasLeftNeighbor = true;
        } else if (b.left > x && b.left < nearestRightEdge) {
            nearestRightEdge = b.left;
            hasRightNeighbor = true;
        }
    }
    return hasLeftNeighbor && hasRightNeighbor && (nearestRightEdge - nearestLeftEdge) <= kAdjacentSeamMaxDip;
}

struct HoverRamp {
    double intensity = 0.0;
    double transitionStart = 0.0;
    double transitionIntensity = 0.0;
    bool cursorInside = false;

    double Sample(double nowMs) const {
        const double target = cursorInside ? 1.0 : 0.0;
        const double dur = cursorInside ? kEnterDurationMs : kLeaveDurationMs;
        const double remaining = 1.0 - std::clamp((nowMs - transitionStart) / dur, 0.0, 1.0);
        return std::lerp(target, transitionIntensity, remaining * remaining * remaining);
    }

    bool SetInside(bool inside, double nowMs) {
        if (inside == cursorInside) return false;
        transitionIntensity = Sample(nowMs);
        transitionStart = nowMs;
        cursorInside = inside;
        return true;
    }

    double Advance(double nowMs) {
        intensity = Sample(nowMs);
        return intensity;
    }

    bool IsTransitioning() const {
        return intensity != (cursorInside ? 1.0 : 0.0);
    }

    void Reset() {
        intensity = 0.0;
        transitionStart = 0.0;
        transitionIntensity = 0.0;
        cursorInside = false;
    }
};

struct IconHoverResult {
    double scale = 1.0;
    double shiftX = 0.0;
    double distance = 0.0;
    bool active = false;
};

// Choose the exact integer physical pixel size for peak magnification within the taskbar's top margin.
// Matching restPx parity whenever within +/-0.025 of kMaxScale lands both X and Y on exact integer
// device pixels at peak zoom (e.g. 44x44 at 1.25x DPI, 52x52 at 1.5x, 70x70 at 2.0x) for 1:1 sharpness.
inline int PeakPixelSize(double iconDip, double baseYDip, double dpi) {
    if (iconDip <= 0.0 || dpi <= 0.0) return 44;
    const int restPx = std::max(16, static_cast<int>(std::lround(iconDip * dpi)));
    const int maxPx = std::max(restPx, static_cast<int>(std::floor((iconDip + std::max(0.0, baseYDip)) * dpi)) - 1);
    int best = std::clamp(static_cast<int>(std::lround(restPx * kMaxScale)), restPx, maxPx);
    if ((best & 1) != (restPx & 1)) {
        const auto within = [&](int candidate) {
            return candidate >= restPx && candidate <= maxPx &&
                   std::abs(static_cast<double>(candidate) / restPx - kMaxScale) <= 0.025;
        };
        if (within(best + 1)) ++best;
        else if (within(best - 1)) --best;
    }
    return best;
}

inline double PeakAlignedScale(double iconDip, double baseYDip, double dpi) {
    if (iconDip <= 0.0 || dpi <= 0.0) return kMaxScale;
    const double peak = static_cast<double>(PeakPixelSize(iconDip, baseYDip, dpi));
    return std::max(1.0, peak / (iconDip * dpi));
}

// Pure layout-only hover calculation (no feedback from applied Scale or Translation).
inline IconHoverResult ComputeIconHover(double buttonLeftDip, double iconBaseXDip, double iconBaseYDip,
                                        double iconWidthDip, double iconHeightDip,
                                        double cursorXDip, double intensity, double buttonWidthDip,
                                        double maxScale = kMaxScale) {
    IconHoverResult out{};
    if (iconWidthDip <= 0.0 || iconHeightDip <= 0.0 || intensity <= 0.0) return out;

    const double iconCenterX = buttonLeftDip + iconBaseXDip + iconWidthDip * 0.5;
    const double distance = (iconCenterX - cursorXDip) / kRadiusDip;
    out.distance = distance;
    if (std::abs(distance) >= 1.0) return out;

    const double falloff = 1.0 - distance * distance;
    const double weight = falloff * falloff;
    const double zoom = (std::max(1.0, maxScale) - 1.0) * intensity;
    // As in Win10 AnimateIcon, keep the scaled icon and its displacement inside
    // its own button. The running indicator and the button clip stay untouched.
    const double center = iconBaseXDip + iconWidthDip * 0.5;
    const double horizontalSpace = 2.0 * std::min(center, buttonWidthDip - center);
    if (horizontalSpace + 0.001 < iconWidthDip || iconBaseYDip < 0.0) return out;
    // Only flatten the zoom. Keep the original horizontal wave, hit testing and
    // motion filter. Smoothstep also matches the outer curve's slope at 16 DIP.
    const double offset = std::abs(iconCenterX - cursorXDip);
    const double u = std::clamp((offset - kPeakRadiusDip) / (kPeakBlendEndDip - kPeakRadiusDip), 0.0, 1.0);
    const double zoomWeight = std::lerp(1.0, weight, u * u * (3.0 - 2.0 * u));
    out.scale = std::min({1.0 + zoom * zoomWeight, 1.0 + iconBaseYDip / iconHeightDip,
                          std::max(1.0, horizontalSpace / iconWidthDip)});

    const double travelLimit = std::min(kNeighborTravelDip, kRadiusDip * 0.07);
    const double shift = travelLimit * std::min(zoom / 0.30, intensity) * distance * weight / kPeakNeighborFactor;
    const double halfWidth = iconWidthDip * out.scale * 0.5;
    out.shiftX = std::clamp(shift, std::min(0.0, halfWidth - center),
                           std::max(0.0, buttonWidthDip - center - halfWidth));
    out.active = out.scale > 1.0005 || std::abs(out.shiftX) > 0.02;
    return out;
}

// Win10 TrackButtonPress/ReleaseButtonPress use the system drag rectangle.
// Once the pointer has crossed it, moving back never re-arms the press.
struct ClickPress {
    uint64_t buttonId = 0;
    uint32_t pointerId = 0;
    double x = 0, y = 0, dx = 0, dy = 0;
    bool dragging = false;

    void Move(double px, double py) {
        if (buttonId && (std::abs(px - x) > dx || std::abs(py - y) > dy)) dragging = true;
    }

    bool Release(uint64_t releasedId, uint32_t pointer, double px, double py) {
        if (!buttonId || pointerId != pointer) return false;
        Move(px, py);
        const bool clicked = !dragging && releasedId == buttonId;
        *this = {};
        return clicked;
    }
};

inline constexpr int kDefaultClickDuration = 720;
inline constexpr int kMinClickDuration = 300;
inline constexpr int kMaxClickDuration = 1200;
inline constexpr int kClickDurationStep = 10;
inline constexpr int kMaxBounces = 4;
inline constexpr double kClickHeightDip = 30.0;

inline bool IsClickDuration(int ms) {
    return ms >= kMinClickDuration && ms <= kMaxClickDuration && ms % kClickDurationStep == 0;
}

struct ClickSample {
    double lift;
    double settle;
    bool airborne;
};

// Same two parabolas and smoothstep handoff as TDockNative.cpp. The three
// phases scale together with the duration chosen at the moment of the click.
inline ClickSample SampleClick(double elapsedMs, int durationMs) {
    constexpr double hop = 360.0, rebound = 180.0, settle = 120.0;
    const double time = std::clamp(elapsedMs / durationMs, 0.0, 1.0) * (hop + rebound + settle);
    auto arc = [](double t) { return 4.0 * t * (1.0 - t); };
    if (time < hop) return {kClickHeightDip * arc(time / hop), 0.0, true};
    if (time < hop + rebound) return {kClickHeightDip * 0.28 * arc((time - hop) / rebound), 0.0, true};
    const double t = (time - hop - rebound) / settle;
    return {0.0, t * t * (3.0 - 2.0 * t), false};
}

// Restart a second click from the current height, even during the rebound.
// The overshoot-free parabola reaches the same apex as the initial jump.
inline double FlightLift(double elapsedMs, int durationMs, double startLift, double peak) {
    const auto sample = SampleClick(elapsedMs, durationMs);
    const double start = elapsedMs * 660 < 180 * durationMs ? std::clamp(startLift, 0.0, peak) : 0.0;
    return std::lerp(start, peak, sample.lift / kClickHeightDip);
}

struct IconPose {
    double scale = 1.0;
    double shiftX = 0.0;

    IconPose BlendTo(IconPose target, double t) const {
        return {std::lerp(scale, target.scale, t), std::lerp(shiftX, target.shiftX, t)};
    }
};

// Exact critically damped response to a new target. Use elapsed time so a
// delayed frame cannot destabilize the motion or queue stale mouse positions.
// Only the spatial wave is filtered. Entry/exit have their own envelope and
// clicks always use the current pointer and unmodified layout.
struct HoverMotion {
    IconPose value{};
    double scaleSpeed = 0, shiftSpeed = 0;
    double lastMs = -1;
    bool moving = false;

    IconPose Follow(IconPose target, double nowMs) {
        double dt = nowMs - lastMs;
        const bool reset = lastMs < 0 || dt < 0;
        // A stationary row unsubscribes from Rendering. The first movement
        // after that pause did not take the whole idle interval to occur.
        if (!moving && dt > 100) dt = 1000.0 / 60.0;
        lastMs = nowMs;
        if (reset) {
            value = target;
            scaleSpeed = shiftSpeed = 0;
            moving = false;
            return value;
        }
        constexpr double omega = 0.195;  // 83.5% in 1 frame (60Hz), 95% in ~24 ms — snappy Mac/Win10 feel, zero overshoot
        const double decay = std::exp(-omega * dt);
        auto step = [&](double& position, double& speed, double goal, double epsilon) {
            const double error = position - goal;
            const double c = speed + omega * error;
            position = goal + (error + c * dt) * decay;
            speed = (speed - omega * c * dt) * decay;
            if (std::abs(position - goal) < epsilon && std::abs(speed) < epsilon * omega) {
                position = goal;
                speed = 0;
            }
        };
        step(value.scale, scaleSpeed, target.scale, 0.0002);
        step(value.shiftX, shiftSpeed, target.shiftX, 0.005);
        moving = value.scale != target.scale || value.shiftX != target.shiftX || scaleSpeed || shiftSpeed;
        return value;
    }
};

}  // namespace TDockWin11
