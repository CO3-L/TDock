#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace TDockWin11 {

inline constexpr double AirDurationMs(int ms) { return ms * 540.0 / 660.0; }

// A completion signal takes precedence over the watchdog. Its allowance
// covers delayed XAML submission and is never added to a normal landing.
inline bool WaitForFlight(double elapsed, int duration, bool watching, bool complete,
                          double commitDelayMs = 0.0) {
    const double grace = std::clamp(110.0 + std::max(0.0, commitDelayMs), 110.0, 180.0);
    return watching && !complete && elapsed < AirDurationMs(duration) + grace;
}

// Estimate only the position for a repeat click. A delayed first Rendering
// event is a proxy for commit latency, not an exact DWM presentation time.
// Keep the watchdog on the original (uncorrected) wall clock.
inline double FlightElapsed(double elapsed, double firstFrameDelay, bool seenFrame) {
    if (!seenFrame) return 0;
    return std::max(0.0, elapsed - std::clamp(firstFrameDelay, 0.0, 70.0));
}

inline double SettleProgress(double now, double started, double handedBack, int duration) {
    const double remaining = started + duration - handedBack;
    // Preserve at least 3/4 of the usual 120/660 settle phase after a late frame.
    const double span = std::max(remaining, duration * 90.0 / 660.0);
    const double t = std::clamp((now - handedBack) / span, 0.0, 1.0);
    return t * t * (3 - 2 * t);
}

enum class LandingSignal { Pending, Completed, Timeout, Clock, InBar };
enum class BounceResult { Active, Done, Restarted, Cancelled };
enum class FlightSource { None, Native, Mixed, Hd };
enum class BounceField { Duration, Submitted, FirstFrame, Completion, Handoff, End, AirGap,
                         Signal, Result, Source, StartLift };

inline constexpr uint64_t BounceQuery(uint64_t seq, BounceField field) {
    return (seq << 4) | static_cast<uint64_t>(field);
}

// One row per release, independent of the optional hover trace. Values are
// offsets from release, except for absolute QPC timestamps used internally.
struct BounceRecord {
    uint64_t seq = 0, button = 0;
    int duration = 0;
    double released = 0, previousFrame = -1;
    double firstFrame = -1, submitted = -1, ready = -1, returned = -1, ended = -1;
    double maxAirGap = 0, maxLandingGap = 0, maxSettleGap = 0;
    int intervals = 0, over25 = 0;
    double startLift = 0;
    LandingSignal signal = LandingSignal::Pending;
    BounceResult result = BounceResult::Active;
    FlightSource source = FlightSource::None;

    void Frame(double now) {
        if (previousFrame < 0) firstFrame = std::max(0.0, now - released);
        else {
            const double gap = now - previousFrame;
            auto& peak = returned >= 0 ? maxSettleGap : (ready >= 0 ? maxLandingGap : maxAirGap);
            peak = std::max(peak, gap);
            ++intervals;
            if (gap > 25) ++over25;
        }
        previousFrame = now;
    }

    void Finish(double now, BounceResult outcome) {
        if (ended >= 0) return;
        ended = now - released;
        result = outcome;
    }
};

struct BounceHistory {
    static constexpr uint64_t Capacity = 64;
    std::array<BounceRecord, Capacity> rows{};
    uint64_t count = 0;

    uint64_t Begin(uint64_t button, double now, int duration) {
        auto& r = rows[count % rows.size()];
        r = {};
        r.seq = ++count;
        r.button = button;
        r.released = now;
        r.duration = duration;
        return count;
    }
    BounceRecord* Find(uint64_t seq) {
        if (!seq || seq > count || count - seq >= rows.size()) return nullptr;
        return &rows[(seq - 1) % rows.size()];
    }
    void Finish(uint64_t seq, double now, BounceResult outcome) {
        if (auto* r = Find(seq)) {
            r->Finish(now, outcome);
        }
    }
    // A read is one scalar in the message result, never a remote pointer.
    // Query 0 returns the last sequence number. -1 means unavailable.
    int64_t Read(uint64_t query) {
        if (!query) return static_cast<int64_t>(count);
        auto* r = Find(query >> 4);
        if (!r) return -1;
        auto tenths = [](double x) -> int64_t { return x < 0 ? -1 : static_cast<int64_t>(x * 10 + .5); };
        switch (static_cast<BounceField>(query & 15)) {
        case BounceField::Duration: return r->duration;
        case BounceField::Submitted: return tenths(r->submitted);
        case BounceField::FirstFrame: return tenths(r->firstFrame);
        case BounceField::Completion: return tenths(r->ready);
        case BounceField::Handoff: return tenths(r->returned);
        case BounceField::End: return tenths(r->ended);
        case BounceField::AirGap: return tenths(r->maxAirGap);
        case BounceField::Signal: return static_cast<int>(r->signal);
        case BounceField::Result: return static_cast<int>(r->result);
        case BounceField::Source: return static_cast<int>(r->source);
        case BounceField::StartLift: return tenths(r->startLift);
        default: return -1;
        }
    }

    uint64_t First() const { return count > rows.size() ? count - rows.size() + 1 : 1; }
};

}  // namespace TDockWin11
