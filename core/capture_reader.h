#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace audiosplit {

// Consumer side of a stereo capture ring. Tap and DAC callbacks can have
// different block sizes, nominal rates and clock drift. Never drain the ring
// down to the last sample in normal operation.
class CaptureReader {
public:
    void reset(uint64_t end = 0) {
        pos_ = static_cast<double>(end);
        primed_ = false;
        error_ = fade_ = 0;
        lastL_ = lastR_ = 0;
    }

    template<size_t N>
    bool pull(const std::array<float, N>& left, const std::array<float, N>& right,
              uint64_t end, float* outL, float* outR, size_t frames, double ratio) {
        static_assert((N & (N - 1)) == 0);
        const double block = frames * ratio;
        const double target = block + std::max(1024.0, block);
        double available = double(end) - pos_;
        if (available > std::min<double>(N - 4, target + 4096)) {
            pos_ = double(end) - target;
            available = target;
            primed_ = false;
        }
        if (!primed_ && available >= target) {
            primed_ = true;
            error_ = 0;
            fade_ = 0;
        }
        // Filter callback jitter before applying a small change in read rate.
        // At matched nominal rates a stable fill level calls for no correction.
        error_ += std::min(1.0, frames / 24000.0) * (available - target - error_);
        const double step = ratio * (1.0 + std::clamp(error_ / 144000.0, -0.001, 0.001));
        if (!primed_ || available < frames * step + 3) {
            // On a real stall, ramp down and re-prime instead of hard zero-padding.
            for (size_t i = 0; i < frames; ++i) {
                fade_ = std::max(0.0, fade_ - 1.0 / 96);
                outL[i] = lastL_ * fade_;
                outR[i] = lastR_ * fade_;
            }
            primed_ = false;
            return false;
        }

        for (size_t i = 0; i < frames; ++i) {
            const auto n = static_cast<uint64_t>(pos_);
            const double t = pos_ - double(n);
            const auto interpolate = [&](const auto& ring) {
                const double a = ring[(n - 1) & (N - 1)], b = ring[n & (N - 1)];
                const double c = ring[(n + 1) & (N - 1)], d = ring[(n + 2) & (N - 1)];
                return float(b + 0.5 * t * ((c - a) + t * ((2*a - 5*b + 4*c - d) +
                             t * (3*(b - c) + d - a))));
            };
            lastL_ = interpolate(left);
            lastR_ = interpolate(right);
            fade_ = std::min(1.0, fade_ + 1.0 / 96);
            outL[i] = lastL_ * fade_;
            outR[i] = lastR_ * fade_;
            pos_ += step;
        }
        return true;
    }

private:
    double pos_ = 0, error_ = 0, fade_ = 0;
    float lastL_ = 0, lastR_ = 0;
    bool primed_ = false;
};

} // namespace audiosplit
