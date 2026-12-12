#include "Resampling.h"
#include <cstdio>

int main() {
    TDock::WeightCache cache;
    for (const int source : {1, 16, 24, 32, 48, 96, 128, 256, 512}) {
        for (int dest = 1; dest <= 192; ++dest) {
            const auto& x = cache.Get(source, dest);
            const auto& y = cache.Get(513 - source, 193 - dest);
            if (x != TDock::ResamplingWeights(source, dest) ||
                y != TDock::ResamplingWeights(513 - source, 193 - dest) ||
                &cache.Get(source, dest) != &x) return 1;
        }
    }
    std::puts("PASS: 1728 pairs of cached X/Y kernels, eviction and reuse");
}
