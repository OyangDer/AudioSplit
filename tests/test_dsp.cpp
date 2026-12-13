#include "../core/capture_reader.h"
#include "../core/dsp_engine.h"
#include "../core/preset_store.h"

#include <cassert>
#include <cmath>
#include <iostream>
#include <vector>

using namespace audiosplit;

namespace {

double measureSineGainDb(DSPEngine& engine, int outputChannel, double sampleRate, double freqHz) {
    engine.reset();
    const size_t totalFrames = static_cast<size_t>(sampleRate * 0.6); // 600 ms settle + measure
    const size_t blockSize = 256;
    std::vector<float> inL(blockSize), inR(blockSize);
    std::vector<float> outAL(blockSize), outAR(blockSize), outBL(blockSize), outBR(blockSize);

    double phase = 0.0;
    const double dPhase = 2.0 * kPi * freqHz / sampleRate;

    double inEnergy = 0.0;
    double outEnergy = 0.0;

    for (size_t offset = 0; offset < totalFrames; offset += blockSize) {
        for (size_t i = 0; i < blockSize; ++i) {
            float s = static_cast<float>(0.5 * std::sin(phase));
            phase += dPhase;
            inL[i] = s;
            inR[i] = s;
        }
        engine.process(inL.data(), inR.data(), outAL.data(), outAR.data(), outBL.data(), outBR.data(), blockSize);

        // Measure last 250 ms after filter & gain ramp settle
        if (offset >= totalFrames / 2) {
            const float* out = (outputChannel == 0) ? outAL.data() : outBL.data();
            for (size_t i = 0; i < blockSize; ++i) {
                inEnergy += static_cast<double>(inL[i]) * inL[i];
                outEnergy += static_cast<double>(out[i]) * out[i];
            }
        }
    }

    const double ratio = std::sqrt((outEnergy + 1e-18) / (inEnergy + 1e-18));
    return 20.0 * std::log10(ratio);
}

void testSubwooferCrossover() {
    DSPEngine engine;
    const double sr = 48000.0;
    engine.prepare(sr);

    // Pure LR4 90 Hz LPF + Peaking EQ verification
    RoutingConfig cfg;
    cfg.masterEnabled = true;
    cfg.channels[0].enabled = true;
    cfg.channels[1].enabled = true;
    cfg.channels[1].lpf = {true, 90.0, FilterSlope::Slope24};
    cfg.channels[1].eq[0] = {true, 60.0, -6.0, 2.5};
    engine.updateConfig(cfg);

    // Channel A should pass 40 Hz and 2000 Hz flat (~0 dB)
    double a40 = measureSineGainDb(engine, 0, sr, 40.0);
    double a2k = measureSineGainDb(engine, 0, sr, 2000.0);
    std::cout << "[Sub Mode] Ch A (Full-Range): 40Hz=" << a40 << " dB, 2kHz=" << a2k << " dB\n";
    assert(std::abs(a40) < 0.2);
    assert(std::abs(a2k) < 0.2);

    // Channel B: 60Hz has -6 dB De-Boom EQ cut; 1 kHz strongly rejected (<-80 dB)
    double b60 = measureSineGainDb(engine, 1, sr, 60.0);
    double b1k = measureSineGainDb(engine, 1, sr, 1000.0);
    std::cout << "[Sub Mode] Ch B (90Hz LR4 + -6dB@60Hz EQ): 60Hz=" << b60 << " dB, 1kHz=" << b1k << " dB\n";
    assert(b60 < -5.5 && b60 > -9.0);
    assert(b1k < -75.0);
}

void testTweeterSplitPreset() {
    DSPEngine engine;
    const double sr = 48000.0;
    engine.prepare(sr);

    auto presets = PresetStore::builtinPresets();
    Preset tweeter;
    for (const auto& p : presets) {
        if (p.id == "tweeter_split") tweeter = p;
    }

    RoutingConfig cfg;
    cfg.masterEnabled = true;
    cfg.channels = tweeter.channels;
    engine.updateConfig(cfg);

    // Ch A: HPF @ 2500 Hz -> 100 Hz strongly cut (<-50 dB), 8 kHz passes (~0 dB)
    double a100 = measureSineGainDb(engine, 0, sr, 100.0);
    double a8k = measureSineGainDb(engine, 0, sr, 8000.0);
    // Ch B: LPF @ 2500 Hz -> 100 Hz passes (~0 dB), 10 kHz strongly cut (<-20 dB)
    double b100 = measureSineGainDb(engine, 1, sr, 100.0);
    double b10k = measureSineGainDb(engine, 1, sr, 10000.0);

    std::cout << "[Tweeter Split] Ch A (2.5kHz HPF): 100Hz=" << a100 << " dB, 8kHz=" << a8k << " dB\n";
    std::cout << "[Tweeter Split] Ch B (2.5kHz LPF): 100Hz=" << b100 << " dB, 10kHz=" << b10k << " dB\n";
    assert(a100 < -50.0);
    assert(std::abs(a8k) < 0.5);
    assert(b100 > -1.0 && b100 < 5.0);
    assert(b10k < -40.0);
}

void testCaptureClockDrift() {
    for (double ratio : {1.0, 48000.0 / 44100, 0.5}) {
        for (double drift : {0.9998, 1.0002}) {
            CaptureReader reader;
            std::array<float, 32768> ring{};
            float left[512], right[512];
            uint64_t end = 0;
            float previous = 0;
            bool started = false;
            // 192-frame tap, 512-frame DAC. Alternate early and late callbacks.
            for (int tick = 1; tick <= 6000; ++tick) {
                const double due = tick * 512 * ratio * drift - (tick % 7 == 0 ? 192 : 0);
                while (end + 192 <= due) {
                    for (int i = 0; i < 192; ++i, ++end)
                        ring[end % ring.size()] = std::sin(0.05 * double(end));
                }
                const bool ok = reader.pull(ring, ring, end, left, right, 512, ratio);
                if (!started && !ok) continue;
                assert(ok);
                started = true;
                for (float sample : left) {
                    assert(std::abs(previous - sample) < 0.07);
                    previous = sample;
                }
            }
            assert(started);
            reader.reset(end);
            assert(!reader.pull(ring, ring, end, left, right, 512, ratio));
            for (float sample : left) assert(sample == 0);
        }
    }
    std::cout << "[Capture] 192/512 frames, clock drift, rate conversion and reset passed.\n";
}

void testLinkedLimiter() {
    DSPEngine engine;
    engine.prepare(48000);
    RoutingConfig config;
    config.channels[0].gainDb = 6;
    engine.updateConfig(config);
    constexpr size_t n = 512;
    float left[n], right[n], al[n], ar[n], bl[n], br[n];
    std::fill_n(left, n, 0.1f);
    std::fill_n(right, n, -0.05f);
    auto process = [&] { engine.process(left, right, al, ar, bl, br, n); };
    for (int i = 0; i < 20; ++i) process();
    assert(std::abs(al[0] - 0.199526f) < 0.0001f);
    left[10] = 1;
    process();
    assert(std::abs(al[10] - 0.97f) < 1e-5f);
    assert(std::abs(bl[10] * 1.99526f - al[10]) < 1e-4f);
    assert(std::abs(ar[10] + al[10] * 0.05f) < 1e-5f);
    assert(bl[11] < 0.06f);
    left[10] = 0.1f;
    for (int i = 0; i < 70; ++i) process();
    assert(std::abs(bl[0] - 0.1f) < 1e-4f);
    std::cout << "[Limiter] Unity below threshold, linked peak and release passed.\n";
}

void testPresetJsonRoundTrip() {
    AppState orig = PresetStore::createDefaultState();
    orig.config.deviceUids = {"USB-DAC-A", "BuiltIn-3.5mm"};
    orig.config.channels[1].delayMs = 14.5;
    orig.config.channels[1].phaseInvert = true;

    Preset custom = orig.presets[0];
    custom.id = "custom_night";
    custom.name = "深夜低音模式";
    custom.description = "低音衰减 -6dB";
    custom.builtin = false;
    custom.channels[1].gainDb = -6.0;
    orig.presets.push_back(custom);
    orig.activePresetId = "custom_night";

    std::string json = PresetStore::serializeAppState(orig);
    AppState parsed;
    bool ok = PresetStore::parseAppState(json, parsed);
    assert(ok);
    assert(parsed.activePresetId == "custom_night");
    assert(parsed.config.deviceUids[0] == "USB-DAC-A");
    assert(parsed.config.deviceUids[1] == "BuiltIn-3.5mm");
    assert(std::abs(parsed.config.channels[1].delayMs - 14.5) < 1e-3);
    assert(parsed.config.channels[1].phaseInvert == true);
    assert(parsed.presets.size() == orig.presets.size());
    assert(parsed.presets.back().name == "深夜低音模式");
    assert(std::abs(parsed.presets.back().channels[1].gainDb - (-6.0)) < 1e-3);
    std::cout << "[Preset JSON] UTF-8 round-trip passed!\n";
}

} // namespace

int main() {
    testCaptureClockDrift();
    testSubwooferCrossover();
    testTweeterSplitPreset();
    testLinkedLimiter();
    testPresetJsonRoundTrip();
    std::cout << "ALL DSP & PRESET TESTS PASSED.\n";
    return 0;
}
