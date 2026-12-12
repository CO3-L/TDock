#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

namespace TDock {

// Integrate the source pixels covered by each destination pixel when shrinking.
// For upscaling a small icon, use a four-sample cubic kernel in each direction.
using Weights = std::vector<std::vector<std::pair<int, double>>>;
inline Weights ResamplingWeights(int source, int destination) {
    Weights weights(destination);
    const double ratio = static_cast<double>(source) / destination;
    for (int i = 0; i < destination; ++i) {
        if (ratio >= 1) {
            double left = i * ratio, right = (i + 1) * ratio;
            for (int p = static_cast<int>(left); p < right && p < source; ++p) {
                double weight = (std::min(right, p+1.0) - std::max(left, static_cast<double>(p))) / ratio;
                if (weight > 0) weights[i].emplace_back(p, weight);
            }
        } else {
            double position = (i + 0.5) * ratio - 0.5;
            int start = static_cast<int>(std::floor(position));
            for (int p = start-1; p <= start+2; ++p) {
                double x = std::abs(position-p);
                double weight = x <= 1 ? (1.5*x-2.5)*x*x+1 : x < 2 ? ((-0.5*x+2.5)*x-4)*x+2 : 0;
                weights[i].emplace_back(std::clamp(p, 0, source-1), weight);
            }
        }
    }
    return weights;
}

// Owned by the taskbar animation. Consecutive lookups for X and Y must
// keep both references valid, even when the second one evicts an entry.
class WeightCache {
    struct Entry {
        int source = 0;
        int destination = 0;
        uint64_t used = 0;
        Weights weights;
    };
    std::array<Entry, 32> entries{};
    uint64_t clock = 0;
public:
    const Weights& Get(int source, int destination) {
        auto* oldest = &entries.front();
        for (auto& entry : entries) {
            if (entry.source == source && entry.destination == destination) {
                entry.used = ++clock;
                return entry.weights;
            }
            if (entry.used < oldest->used) oldest = &entry;
        }
        *oldest = {source, destination, ++clock, ResamplingWeights(source, destination)};
        return oldest->weights;
    }
};

}  // namespace TDock
