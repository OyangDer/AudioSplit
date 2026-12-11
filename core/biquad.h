#pragma once

#include "types.h"
#include <array>
#include <cmath>
#include <algorithm>

namespace audiosplit {

constexpr double kPi = 3.14159265358979323846;

// Double-precision Direct Form II Transposed Biquad for high numerical stability
// even at sub-bass cutoffs (20-40 Hz) and high sample rates (96-192 kHz).
struct BiquadSection {
    double b0 = 1.0, b1 = 0.0, b2 = 0.0;
    double a1 = 0.0, a2 = 0.0;
    double z1 = 0.0, z2 = 0.0;

    void reset() {
        z1 = 0.0;
        z2 = 0.0;
    }

    void setBypass() {
        b0 = 1.0; b1 = 0.0; b2 = 0.0;
        a1 = 0.0; a2 = 0.0;
    }

    void setLowPass(double sampleRate, double freqHz, double q) {
        const double fc = std::clamp(freqHz, 15.0, sampleRate * 0.45);
        const double w0 = 2.0 * kPi * fc / sampleRate;
        const double cosW0 = std::cos(w0);
        const double sinW0 = std::sin(w0);
        const double alpha = sinW0 / (2.0 * q);

        const double a0 = 1.0 + alpha;
        b0 = ((1.0 - cosW0) * 0.5) / a0;
        b1 = (1.0 - cosW0) / a0;
        b2 = ((1.0 - cosW0) * 0.5) / a0;
        a1 = (-2.0 * cosW0) / a0;
        a2 = (1.0 - alpha) / a0;
    }

    void setHighPass(double sampleRate, double freqHz, double q) {
        const double fc = std::clamp(freqHz, 15.0, sampleRate * 0.45);
        const double w0 = 2.0 * kPi * fc / sampleRate;
        const double cosW0 = std::cos(w0);
        const double sinW0 = std::sin(w0);
        const double alpha = sinW0 / (2.0 * q);

        const double a0 = 1.0 + alpha;
        b0 = ((1.0 + cosW0) * 0.5) / a0;
        b1 = -(1.0 + cosW0) / a0;
        b2 = ((1.0 + cosW0) * 0.5) / a0;
        a1 = (-2.0 * cosW0) / a0;
        a2 = (1.0 - alpha) / a0;
    }

    void setPeakingEQ(double sampleRate, double freqHz, double gainDb, double q) {
        if (std::abs(gainDb) < 0.01) {
            setBypass();
            return;
        }
        const double fc = std::clamp(freqHz, 15.0, sampleRate * 0.45);
        const double safeQ = std::clamp(q, 0.3, 12.0);
        const double A = std::pow(10.0, gainDb / 40.0);
        const double w0 = 2.0 * kPi * fc / sampleRate;
        const double cosW0 = std::cos(w0);
        const double sinW0 = std::sin(w0);
        const double alpha = sinW0 / (2.0 * safeQ);

        const double a0 = 1.0 + alpha / A;
        b0 = (1.0 + alpha * A) / a0;
        b1 = (-2.0 * cosW0) / a0;
        b2 = (1.0 - alpha * A) / a0;
        a1 = (-2.0 * cosW0) / a0;
        a2 = (1.0 - alpha / A) / a0;
    }

    inline double process(double x) {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }

    double magnitudeAt(double sampleRate, double freqHz) const {
        const double w = 2.0 * kPi * freqHz / sampleRate;
        const double cw = std::cos(w);
        const double sw = std::sin(w);
        const double c2w = std::cos(2.0 * w);
        const double s2w = std::sin(2.0 * w);

        const double numRe = b0 + b1 * cw + b2 * c2w;
        const double numIm = -b1 * sw - b2 * s2w;
        const double denRe = 1.0 + a1 * cw + a2 * c2w;
        const double denIm = -a1 * sw - a2 * s2w;

        const double numMag2 = numRe * numRe + numIm * numIm;
        const double denMag2 = denRe * denRe + denIm * denIm;
        return (denMag2 > 1e-30) ? std::sqrt(numMag2 / denMag2) : 1.0;
    }
};

// Up to 4 cascaded biquads (supports 12 dB/oct BW2, 24 dB/oct LR4, 48 dB/oct LR8).
class CrossoverFilter {
public:
    void configure(bool isHighPass, bool enabled, double sampleRate, double freqHz, FilterSlope slope) {
        enabled_ = enabled;
        isHighPass_ = isHighPass;
        slope_ = slope;

        if (!enabled) {
            activeSections_ = 0;
            for (auto& s : sections_) s.setBypass();
            return;
        }

        auto applySection = [&](size_t idx, double q) {
            if (isHighPass) {
                sections_[idx].setHighPass(sampleRate, freqHz, q);
            } else {
                sections_[idx].setLowPass(sampleRate, freqHz, q);
            }
        };

        switch (slope) {
            case FilterSlope::Slope12: {
                // 2nd-order Butterworth
                activeSections_ = 1;
                applySection(0, 0.7071067811865476);
                break;
            }
            case FilterSlope::Slope24: {
                // 4th-order Linkwitz-Riley (two cascaded 2nd-order Butterworths)
                activeSections_ = 2;
                constexpr double q = 0.7071067811865476;
                applySection(0, q);
                applySection(1, q);
                break;
            }
            case FilterSlope::Slope48: {
                // 8th-order Linkwitz-Riley (two cascaded 4th-order Butterworths)
                activeSections_ = 4;
                constexpr double q1 = 0.5411961001461970; // 1 / (2*cos(3*pi/8))
                constexpr double q2 = 1.3065629648763766; // 1 / (2*cos(pi/8))
                applySection(0, q1);
                applySection(1, q2);
                applySection(2, q1);
                applySection(3, q2);
                break;
            }
        }
    }

    void reset() {
        for (auto& s : sections_) s.reset();
    }

    inline double process(double x) {
        if (!enabled_ || activeSections_ == 0) return x;
        double y = x;
        for (size_t i = 0; i < activeSections_; ++i) {
            y = sections_[i].process(y);
        }
        return y;
    }

    double magnitudeAt(double sampleRate, double freqHz) const {
        if (!enabled_ || activeSections_ == 0) return 1.0;
        double mag = 1.0;
        for (size_t i = 0; i < activeSections_; ++i) {
            mag *= sections_[i].magnitudeAt(sampleRate, freqHz);
        }
        return mag;
    }

private:
    bool enabled_ = false;
    bool isHighPass_ = false;
    FilterSlope slope_ = FilterSlope::Slope24;
    size_t activeSections_ = 0;
    std::array<BiquadSection, 4> sections_;
};

} // namespace audiosplit
