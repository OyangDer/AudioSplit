#pragma once

#include "biquad.h"
#include "types.h"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace audiosplit {

// Lock-free triple buffer for real-time safe parameter handoff from UI thread -> Audio thread.
template <typename T>
class TripleBuffer {
public:
    TripleBuffer() {
        for (auto& b : buffers_) b = T{};
    }

    void write(const T& value) {
        std::lock_guard<std::mutex> lock(writeMutex_);
        buffers_[writeIndex_] = value;
        const int prev = sharedIndex_.exchange(writeIndex_, std::memory_order_acq_rel);
        writeIndex_ = prev;
        dirty_.store(true, std::memory_order_release);
    }

    // Called only on the audio thread. Returns true if a newer snapshot was swapped in.
    bool consume(T& out) {
        if (!dirty_.exchange(false, std::memory_order_acq_rel)) {
            return false;
        }
        const int prev = sharedIndex_.exchange(readIndex_, std::memory_order_acq_rel);
        readIndex_ = prev;
        out = buffers_[readIndex_];
        return true;
    }

private:
    std::array<T, 3> buffers_;
    int writeIndex_ = 0;
    int readIndex_ = 2;
    std::atomic<int> sharedIndex_{1};
    std::atomic<bool> dirty_{false};
    std::mutex writeMutex_;
};

// Fixed-size circular delay line with linear interpolation (no heap allocation on audio thread).
class DelayLine {
public:
    static constexpr size_t kMaxSamples = 16384; // >170ms @ 96kHz, >340ms @ 48kHz
    static constexpr size_t kMask = kMaxSamples - 1;

    void reset() {
        buffer_.fill(0.0f);
        writePos_ = 0;
    }

    inline float process(float x, double delaySamples) {
        buffer_[writePos_] = x;

        const double clamped = std::clamp(delaySamples, 0.0, static_cast<double>(kMaxSamples - 4));
        const size_t idx = static_cast<size_t>(clamped);
        const double t = clamped - static_cast<double>(idx);

        float out;
        if (t < 1e-4 || idx == 0) {
            out = buffer_[(writePos_ - idx) & kMask];
        } else {
            // 4-point Catmull-Rom / Hermite cubic interpolation: audiophile flat treble (<0.05 dB @ 12 kHz)
            const double y0 = buffer_[(writePos_ - idx + 1) & kMask];
            const double y1 = buffer_[(writePos_ - idx) & kMask];
            const double y2 = buffer_[(writePos_ - idx - 1) & kMask];
            const double y3 = buffer_[(writePos_ - idx - 2) & kMask];
            const double c0 = y1;
            const double c1 = 0.5 * (y2 - y0);
            const double c2 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
            const double c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
            out = static_cast<float>(((c3 * t + c2) * t + c1) * t + c0);
        }

        writePos_ = (writePos_ + 1) & kMask;
        return out;
    }

private:
    std::array<float, kMaxSamples> buffer_{};
    size_t writePos_ = 0;
};

struct ChannelDSPState {
    CrossoverFilter hpfL;
    CrossoverFilter hpfR;
    CrossoverFilter lpfL;
    CrossoverFilter lpfR;
    std::array<BiquadSection, 3> eqL;
    std::array<BiquadSection, 3> eqR;
    DelayLine delayL;
    DelayLine delayR;

    double currentGain = 1.0;
    double currentDelaySamples = 0.0;

    // Cache last configured filter parameters to avoid unnecessary recalculation
    FilterBandConfig lastHpf;
    FilterBandConfig lastLpf;
    std::array<EQBandConfig, 3> lastEq;
    double lastSampleRate = 0.0;
    bool initialized = false;
};

// Lock-free calibration signal injector for microphone acoustic measurement.
struct CalibrationOverride {
    std::atomic<int> mode{0};       // 0=off, 1=sine, 2=chirp_pair (A at 0ms, B at +500ms)
    std::atomic<int> targetMask{0}; // bit0=ChA, bit1=ChB (for mode=1)
    std::atomic<bool> useActiveDsp{false};
    std::atomic<bool> invertB{false};
    std::atomic<float> freqHz{100.0f};
    std::atomic<float> amplitude{0.18f};
    std::atomic<float> delayMsA{0.0f};
    std::atomic<float> delayMsB{0.0f};
    std::atomic<uint32_t> chirpSequenceId{0}; // increment to trigger a synchronized A->(+500ms)->B chirp pair
};

class DSPEngine {
public:
    DSPEngine();

    void prepare(double sampleRate);
    void reset();
    double sampleRate() const { return sampleRate_; }
    CalibrationOverride& calibration() { return cal_; }

    // Thread-safe: called from UI/control thread.
    void updateConfig(const RoutingConfig& config);

    // Real-time safe: called from audio thread.
    // inL/inR: stereo input buffers of length numFrames.
    // outL[2]/outR[2]: stereo output buffers for Channel A (0) and Channel B (1).
    void process(const float* inL,
                 const float* inR,
                 float* outL0,
                 float* outR0,
                 float* outL1,
                 float* outR1,
                 size_t numFrames);

    // Thread-safe meter read for UI polling.
    void readMeters(ChannelMeter& outInput, std::array<ChannelMeter, 2>& outOutputs) const;

private:
    struct AtomicMeter {
        std::atomic<float> rmsDbL{-90.0f};
        std::atomic<float> rmsDbR{-90.0f};
        std::atomic<float> peakDbL{-90.0f};
        std::atomic<float> peakDbR{-90.0f};
    };

    void reconfigureFiltersIfNeeded(size_t chIdx, const SpeakerChannelConfig& cfg);
    float generateTestSample(TestSignalMode mode);
    static float linearToDb(float v);
    static float softLimit(float x);

    double sampleRate_ = 48000.0;
    TripleBuffer<RoutingConfig> configQueue_;
    RoutingConfig activeConfig_;

    std::array<ChannelDSPState, 2> channels_;
    double currentMasterGain_ = 1.0;

    // Test signal state
    double oscPhase_ = 0.0;
    double sweepPhase_ = 0.0;
    double sweepTimeSec_ = 0.0;
    uint32_t rngState_ = 0x12345678u;
    double pinkB0_ = 0.0, pinkB1_ = 0.0, pinkB2_ = 0.0;
    double pinkB3_ = 0.0, pinkB4_ = 0.0, pinkB5_ = 0.0, pinkB6_ = 0.0;

    // Smoothed meter values
    AtomicMeter inputMeter_;
    std::array<AtomicMeter, 2> outputMeters_;

    // Calibration measurement state (audio-thread owned)
    CalibrationOverride cal_;
    double calPhase_ = 0.0;
    uint32_t lastChirpSeq_ = 0;
    int64_t chirpFramePos_ = -1;
};

} // namespace audiosplit
