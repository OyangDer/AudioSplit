#pragma once

#include <algorithm>
#include <cmath>

namespace audiosplit {
inline constexpr char kOutputUID[] = "com.audiosplit.dual.output";
inline constexpr char kBoxUID[] = "com.audiosplit.dual.box";
inline constexpr double kOutputRate = 48000.0;

// Match the existing panel's loudness taper. The bottom detent is silence.
inline double volumeToDb(double value) {
    return value <= 0.01 ? -60.0 : 30.0 * std::log10(std::min(value, 1.0));
}

inline float dbToVolume(double db) {
    return db <= -59.5 ? 0.0f : static_cast<float>(std::pow(10.0, std::min(db, 0.0) / 30.0));
}
} // namespace audiosplit
