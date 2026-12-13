#include "dsp_engine.h"

#include <algorithm>
#include <cmath>

namespace audiosplit {

namespace {

inline double dbToLinear(double db) {
    if (db <= -80.0) return 0.0;
    return std::pow(10.0, db / 20.0);
}

inline bool filterEqual(const FilterBandConfig& a, const FilterBandConfig& b) {
    return a.enabled == b.enabled &&
           a.slope == b.slope &&
           std::abs(a.freqHz - b.freqHz) < 1e-4;
}

inline bool eqEqual(const EQBandConfig& a, const EQBandConfig& b) {
    return a.enabled == b.enabled &&
           std::abs(a.freqHz - b.freqHz) < 1e-4 &&
           std::abs(a.gainDb - b.gainDb) < 1e-4 &&
           std::abs(a.q - b.q) < 1e-4;
}

inline float smoothMeterDb(float prevDb, float newDb) {
    if (newDb > prevDb) {
        return prevDb + (newDb - prevDb) * 0.65f; // fast attack
    }
    return prevDb + (newDb - prevDb) * 0.18f; // smooth release
}

} // namespace

DSPEngine::DSPEngine() = default;

void DSPEngine::prepare(double sampleRate) {
    sampleRate_ = (sampleRate > 8000.0) ? sampleRate : 48000.0;
    reset();
    for (size_t i = 0; i < 2; ++i) {
        channels_[i].initialized = false;
        reconfigureFiltersIfNeeded(i, activeConfig_.channels[i]);
    }
}

void DSPEngine::reset() {
    limiterGain_ = 1.0;
    for (auto& ch : channels_) {
        ch.hpfL.reset();
        ch.hpfR.reset();
        ch.lpfL.reset();
        ch.lpfR.reset();
        for (size_t b = 0; b < 3; ++b) {
            ch.eqL[b].reset();
            ch.eqR[b].reset();
        }
        ch.delayL.reset();
        ch.delayR.reset();
    }
    oscPhase_ = 0.0;
    sweepPhase_ = 0.0;
    sweepTimeSec_ = 0.0;
    pinkB0_ = pinkB1_ = pinkB2_ = pinkB3_ = pinkB4_ = pinkB5_ = pinkB6_ = 0.0;
}

void DSPEngine::updateConfig(const RoutingConfig& config) {
    configQueue_.write(config);
}

void DSPEngine::reconfigureFiltersIfNeeded(size_t chIdx, const SpeakerChannelConfig& cfg) {
    auto& st = channels_[chIdx];
    const bool srChanged = std::abs(st.lastSampleRate - sampleRate_) > 1.0;

    if (!st.initialized || srChanged || !filterEqual(st.lastHpf, cfg.hpf)) {
        st.hpfL.configure(true, cfg.hpf.enabled, sampleRate_, cfg.hpf.freqHz, cfg.hpf.slope);
        st.hpfR.configure(true, cfg.hpf.enabled, sampleRate_, cfg.hpf.freqHz, cfg.hpf.slope);
        if (!st.initialized || srChanged || st.lastHpf.enabled != cfg.hpf.enabled || st.lastHpf.slope != cfg.hpf.slope) {
            st.hpfL.reset();
            st.hpfR.reset();
        }
        st.lastHpf = cfg.hpf;
    }

    if (!st.initialized || srChanged || !filterEqual(st.lastLpf, cfg.lpf)) {
        st.lpfL.configure(false, cfg.lpf.enabled, sampleRate_, cfg.lpf.freqHz, cfg.lpf.slope);
        st.lpfR.configure(false, cfg.lpf.enabled, sampleRate_, cfg.lpf.freqHz, cfg.lpf.slope);
        if (!st.initialized || srChanged || st.lastLpf.enabled != cfg.lpf.enabled || st.lastLpf.slope != cfg.lpf.slope) {
            st.lpfL.reset();
            st.lpfR.reset();
        }
        st.lastLpf = cfg.lpf;
    }

    for (size_t b = 0; b < 3; ++b) {
        if (!st.initialized || srChanged || !eqEqual(st.lastEq[b], cfg.eq[b])) {
            if (cfg.eq[b].enabled) {
                st.eqL[b].setPeakingEQ(sampleRate_, cfg.eq[b].freqHz, cfg.eq[b].gainDb, cfg.eq[b].q);
                st.eqR[b].setPeakingEQ(sampleRate_, cfg.eq[b].freqHz, cfg.eq[b].gainDb, cfg.eq[b].q);
            } else {
                st.eqL[b].setBypass();
                st.eqR[b].setBypass();
            }
            if (!st.initialized || srChanged || st.lastEq[b].enabled != cfg.eq[b].enabled) {
                st.eqL[b].reset();
                st.eqR[b].reset();
            }
            st.lastEq[b] = cfg.eq[b];
        }
    }

    st.lastSampleRate = sampleRate_;
    st.initialized = true;
}

float DSPEngine::generateTestSample(TestSignalMode mode) {
    switch (mode) {
        case TestSignalMode::Off:
            return 0.0f;
        case TestSignalMode::PinkNoise: {
            // Xorshift32 white noise in [-1, 1]
            uint32_t x = rngState_;
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            rngState_ = x;
            const double white = (static_cast<double>(x) / 2147483648.0) - 1.0;

            // Paul Kellet's refined pink noise filter
            pinkB0_ = 0.99886 * pinkB0_ + white * 0.0555179;
            pinkB1_ = 0.99332 * pinkB1_ + white * 0.0750759;
            pinkB2_ = 0.96900 * pinkB2_ + white * 0.1538520;
            pinkB3_ = 0.86650 * pinkB3_ + white * 0.3104856;
            pinkB4_ = 0.55000 * pinkB4_ + white * 0.5329522;
            pinkB5_ = -0.7616 * pinkB5_ - white * 0.0168980;
            const double pink = (pinkB0_ + pinkB1_ + pinkB2_ + pinkB3_ + pinkB4_ + pinkB5_ + pinkB6_ + white * 0.5362) * 0.11;
            pinkB6_ = white * 0.115926;
            return static_cast<float>(pink);
        }
        case TestSignalMode::Sine60Hz:
        case TestSignalMode::Sine100Hz:
        case TestSignalMode::Sine1kHz: {
            double freq = 60.0;
            if (mode == TestSignalMode::Sine100Hz) freq = 100.0;
            else if (mode == TestSignalMode::Sine1kHz) freq = 1000.0;
            const double sample = std::sin(oscPhase_);
            oscPhase_ += 2.0 * kPi * freq / sampleRate_;
            if (oscPhase_ >= 2.0 * kPi) oscPhase_ -= 2.0 * kPi;
            return static_cast<float>(sample);
        }
        case TestSignalMode::Sweep: {
            // 6-second logarithmic sweep from 25 Hz to 4000 Hz
            constexpr double fStart = 25.0;
            constexpr double fEnd = 4000.0;
            constexpr double duration = 6.0;
            const double t = sweepTimeSec_ / duration;
            const double freq = fStart * std::pow(fEnd / fStart, t);
            const double sample = std::sin(sweepPhase_);
            sweepPhase_ += 2.0 * kPi * freq / sampleRate_;
            if (sweepPhase_ >= 2.0 * kPi) sweepPhase_ -= 2.0 * kPi;
            sweepTimeSec_ += 1.0 / sampleRate_;
            if (sweepTimeSec_ >= duration) sweepTimeSec_ -= duration;
            return static_cast<float>(sample);
        }
        case TestSignalMode::AlignClick: {
            // Crisp alignment pulse every 0.55s: sharp 1.5kHz click + tight 100Hz body
            // makes delay offset immediately audible as a "double-click" until aligned.
            constexpr double period = 0.55;
            const double t = sweepTimeSec_;
            sweepTimeSec_ += 1.0 / sampleRate_;
            if (sweepTimeSec_ >= period) sweepTimeSec_ -= period;

            if (t < 0.020) {
                const double envClick = std::exp(-t / 0.0022);
                const double envBody = std::exp(-t / 0.0080);
                const double click = std::sin(2.0 * kPi * 1500.0 * t) * envClick * 0.75;
                const double body = std::sin(2.0 * kPi * 100.0 * t) * envBody * 0.65;
                return static_cast<float>(click + body);
            }
            return 0.0f;
        }
    }
    return 0.0f;
}

float DSPEngine::linearToDb(float v) {
    if (v <= 1e-5f) return -90.0f;
    return std::clamp(20.0f * std::log10(v), -90.0f, 6.0f);
}

void DSPEngine::process(const float* inL,
                        const float* inR,
                        float* outL0,
                        float* outR0,
                        float* outL1,
                        float* outR1,
                        size_t numFrames) {
    if (numFrames == 0) return;

    if (configQueue_.consume(activeConfig_)) {
        for (size_t i = 0; i < 2; ++i) {
            reconfigureFiltersIfNeeded(i, activeConfig_.channels[i]);
        }
    }

    const int calMode = cal_.mode.load(std::memory_order_acquire);
    if (calMode != 0) {
        const float amp = cal_.amplitude.load(std::memory_order_relaxed);
        const int mask = cal_.targetMask.load(std::memory_order_relaxed);
        const bool invertB = cal_.invertB.load(std::memory_order_relaxed);
        const double freq = cal_.freqHz.load(std::memory_order_relaxed);
        const double dA = std::clamp<double>(cal_.delayMsA.load(std::memory_order_relaxed), 0.0, 200.0) * 0.001 * sampleRate_;
        const double dB = std::clamp<double>(cal_.delayMsB.load(std::memory_order_relaxed), 0.0, 200.0) * 0.001 * sampleRate_;
        const uint32_t seq = cal_.chirpSequenceId.load(std::memory_order_acquire);
        if (seq != lastChirpSeq_) {
            lastChirpSeq_ = seq;
            chirpFramePos_ = 0;
        }

        const int64_t chirpLen = static_cast<int64_t>(0.050 * sampleRate_);  // 50 ms chirp
        const int64_t gapFrames = static_cast<int64_t>(0.500 * sampleRate_); // exact 500.0 ms spacing
        constexpr double f0 = 180.0;
        constexpr double f1 = 1400.0;
        const double dur = 0.050;

        for (size_t n = 0; n < numFrames; ++n) {
            float sA = 0.0f;
            float sB = 0.0f;
            if (calMode == 1) {
                const float s = static_cast<float>(std::sin(calPhase_) * amp);
                calPhase_ += 2.0 * kPi * freq / sampleRate_;
                if (calPhase_ >= 2.0 * kPi) calPhase_ -= 2.0 * kPi;
                if (mask & 1) sA = s;
                if (mask & 2) sB = invertB ? -s : s;
            } else if (calMode == 2 && chirpFramePos_ >= 0) {
                auto evalChirp = [&](int64_t idx) -> float {
                    if (idx < 0 || idx >= chirpLen) return 0.0f;
                    const double t = static_cast<double>(idx) / sampleRate_;
                    const double win = 0.5 * (1.0 - std::cos(2.0 * kPi * t / dur));
                    const double phase = 2.0 * kPi * (f0 * t + 0.5 * (f1 - f0) * t * t / dur);
                    return static_cast<float>(std::sin(phase) * win * amp);
                };
                sA = evalChirp(chirpFramePos_);
                sB = evalChirp(chirpFramePos_ - gapFrames);
                ++chirpFramePos_;
                if (chirpFramePos_ > gapFrames + chirpLen + 4800) {
                    chirpFramePos_ = -1;
                }
            }

            float yA = channels_[0].delayL.process(sA, dA);
            float yB = channels_[1].delayL.process(sB, dB);
            if (outL0) outL0[n] = yA;
            if (outR0) outR0[n] = yA;
            if (outL1) outL1[n] = yB;
            if (outR1) outR1[n] = yB;
        }
        return;
    }

    const bool anySolo = activeConfig_.channels[0].solo || activeConfig_.channels[1].solo;
    const double targetMasterGain = (activeConfig_.masterEnabled && activeConfig_.masterGainDb > -59.5)
                                        ? dbToLinear(activeConfig_.masterGainDb)
                                        : 0.0;
    const float testGain = static_cast<float>(dbToLinear(activeConfig_.testSignalGainDb));
    const bool useTestSignal = (activeConfig_.testSignal != TestSignalMode::Off);
    const bool bypass = activeConfig_.bypass;
    const bool abSoloMainPure = activeConfig_.abSoloMainPure;

    // Smoothing coefficients (~8-25 ms time constant)
    const double gainAlpha = 1.0 - std::exp(-1.0 / (0.008 * sampleRate_));
    const double releaseAlpha = 1.0 - std::exp(-1.0 / (0.080 * sampleRate_));
    const double delayAlpha = 1.0 - std::exp(-1.0 / (0.025 * sampleRate_));

    std::array<double, 2> targetChGain{};
    std::array<double, 2> targetDelaySamples{};

    for (size_t c = 0; c < 2; ++c) {
        const auto& cfg = activeConfig_.channels[c];
        const bool audible = abSoloMainPure ? (c == 0) : (cfg.enabled && !cfg.muted && (!anySolo || cfg.solo));
        const double sign = (!bypass && !abSoloMainPure && cfg.phaseInvert) ? -1.0 : 1.0;
        const double linGain = (cfg.gainDb <= -47.5) ? 0.0 : dbToLinear(cfg.gainDb);
        targetChGain[c] = audible ? (linGain * sign) : 0.0;
        targetDelaySamples[c] = std::clamp(cfg.delayMs, 0.0, 200.0) * 0.001 * sampleRate_;
    }

    double inSqL = 0.0, inSqR = 0.0;
    float inPkL = 0.0f, inPkR = 0.0f;

    std::array<double, 2> outSqL{0.0, 0.0};
    std::array<double, 2> outSqR{0.0, 0.0};
    std::array<float, 2> outPkL{0.0f, 0.0f};
    std::array<float, 2> outPkR{0.0f, 0.0f};

    float* outL[2] = {outL0, outL1};
    float* outR[2] = {outR0, outR1};

    for (size_t n = 0; n < numFrames; ++n) {
        currentMasterGain_ += (targetMasterGain - currentMasterGain_) * gainAlpha;

        float srcL = inL ? inL[n] : 0.0f;
        float srcR = inR ? inR[n] : 0.0f;

        if (useTestSignal) {
            const float ts = generateTestSample(activeConfig_.testSignal) * testGain;
            srcL = ts;
            srcR = ts;
        }

        inSqL += static_cast<double>(srcL) * srcL;
        inSqR += static_cast<double>(srcR) * srcR;
        inPkL = std::max(inPkL, std::abs(srcL));
        inPkR = std::max(inPkR, std::abs(srcR));

        double sampleL[2], sampleR[2];
        double peak = 0;
        for (size_t c = 0; c < 2; ++c) {
            auto& st = channels_[c];
            const auto& cfg = activeConfig_.channels[c];

            st.currentGain += (targetChGain[c] - st.currentGain) * gainAlpha;
            st.currentDelaySamples += (targetDelaySamples[c] - st.currentDelaySamples) * delayAlpha;

            double xL = srcL;
            double xR = srcR;

            if (!bypass && !abSoloMainPure) {
                switch (cfg.channelMode) {
                    case ChannelMode::Stereo:
                        break;
                    case ChannelMode::MonoSum: {
                        const double m = 0.5 * (xL + xR);
                        xL = m;
                        xR = m;
                        break;
                    }
                    case ChannelMode::LeftOnly:
                        xR = xL;
                        break;
                    case ChannelMode::RightOnly:
                        xL = xR;
                        break;
                }

                xL = st.hpfL.process(xL);
                xR = st.hpfR.process(xR);
                xL = st.lpfL.process(xL);
                xR = st.lpfR.process(xR);
                for (size_t b = 0; b < 3; ++b) {
                    if (cfg.eq[b].enabled) {
                        xL = st.eqL[b].process(xL);
                        xR = st.eqR[b].process(xR);
                    }
                }
            }

            const float delayedL = st.delayL.process(static_cast<float>(xL), st.currentDelaySamples);
            const float delayedR = st.delayR.process(static_cast<float>(xR), st.currentDelaySamples);

            sampleL[c] = delayedL * st.currentGain * currentMasterGain_;
            sampleR[c] = delayedR * st.currentGain * currentMasterGain_;
            peak = std::max({peak, std::abs(sampleL[c]), std::abs(sampleR[c])});
        }

        // One gain for both speakers and stereo sides preserves the crossover
        // balance. Instant attack, 80 ms release, no extra delay or makeup gain.
        constexpr double ceiling = 0.97;
        limiterGain_ += (1.0 - limiterGain_) * releaseAlpha;
        if (peak * limiterGain_ > ceiling) limiterGain_ = ceiling / peak;
        for (size_t c = 0; c < 2; ++c) {
            const float yL = static_cast<float>(sampleL[c] * limiterGain_);
            const float yR = static_cast<float>(sampleR[c] * limiterGain_);

            if (outL[c]) outL[c][n] = yL;
            if (outR[c]) outR[c][n] = yR;

            outSqL[c] += static_cast<double>(yL) * yL;
            outSqR[c] += static_cast<double>(yR) * yR;
            outPkL[c] = std::max(outPkL[c], std::abs(yL));
            outPkR[c] = std::max(outPkR[c], std::abs(yR));
        }
    }

    const float invN = 1.0f / static_cast<float>(numFrames);

    auto updateAtomicMeter = [](AtomicMeter& m, float rmsL, float rmsR, float pkL, float pkR) {
        m.rmsDbL.store(smoothMeterDb(m.rmsDbL.load(std::memory_order_relaxed), linearToDb(rmsL)), std::memory_order_relaxed);
        m.rmsDbR.store(smoothMeterDb(m.rmsDbR.load(std::memory_order_relaxed), linearToDb(rmsR)), std::memory_order_relaxed);
        m.peakDbL.store(smoothMeterDb(m.peakDbL.load(std::memory_order_relaxed), linearToDb(pkL)), std::memory_order_relaxed);
        m.peakDbR.store(smoothMeterDb(m.peakDbR.load(std::memory_order_relaxed), linearToDb(pkR)), std::memory_order_relaxed);
    };

    updateAtomicMeter(inputMeter_,
                      std::sqrt(static_cast<float>(inSqL) * invN),
                      std::sqrt(static_cast<float>(inSqR) * invN),
                      inPkL,
                      inPkR);

    for (size_t c = 0; c < 2; ++c) {
        updateAtomicMeter(outputMeters_[c],
                          std::sqrt(static_cast<float>(outSqL[c]) * invN),
                          std::sqrt(static_cast<float>(outSqR[c]) * invN),
                          outPkL[c],
                          outPkR[c]);
    }
}

void DSPEngine::readMeters(ChannelMeter& outInput, std::array<ChannelMeter, 2>& outOutputs) const {
    outInput.rmsDbL = inputMeter_.rmsDbL.load(std::memory_order_relaxed);
    outInput.rmsDbR = inputMeter_.rmsDbR.load(std::memory_order_relaxed);
    outInput.peakDbL = inputMeter_.peakDbL.load(std::memory_order_relaxed);
    outInput.peakDbR = inputMeter_.peakDbR.load(std::memory_order_relaxed);

    for (size_t c = 0; c < 2; ++c) {
        outOutputs[c].rmsDbL = outputMeters_[c].rmsDbL.load(std::memory_order_relaxed);
        outOutputs[c].rmsDbR = outputMeters_[c].rmsDbR.load(std::memory_order_relaxed);
        outOutputs[c].peakDbL = outputMeters_[c].peakDbL.load(std::memory_order_relaxed);
        outOutputs[c].peakDbR = outputMeters_[c].peakDbR.load(std::memory_order_relaxed);
    }
}

} // namespace audiosplit
