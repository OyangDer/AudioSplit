#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace audiosplit {

enum class FilterSlope : int {
    Slope12 = 12, // 2nd-order Butterworth (-3 dB at fc)
    Slope24 = 24, // 4th-order Linkwitz-Riley LR4 (-6 dB at fc, phase-coherent)
    Slope48 = 48  // 8th-order Linkwitz-Riley LR8 (-6 dB at fc, ultra-steep)
};

enum class ChannelMode : int {
    Stereo = 0,
    MonoSum = 1,
    LeftOnly = 2,
    RightOnly = 3
};

enum class TestSignalMode : int {
    Off = 0,
    PinkNoise = 1,
    Sine60Hz = 2,
    Sine100Hz = 3,
    Sine1kHz = 4,
    Sweep = 5,
    AlignClick = 6
};

struct FilterBandConfig {
    bool enabled = false;
    double freqHz = 90.0;
    FilterSlope slope = FilterSlope::Slope24;
};

struct EQBandConfig {
    bool enabled = false;
    double freqHz = 60.0;
    double gainDb = 0.0; // -15.0 to +15.0 dB
    double q = 1.8;      // 0.4 to 8.0
};

struct SpeakerChannelConfig {
    std::string id;        // e.g. "ch_a", "ch_b"
    std::string label;     // e.g. "通道 A · 主音箱", "通道 B · 低音炮"
    std::string color;     // hex color for UI visualization
    bool enabled = true;
    bool muted = false;
    bool solo = false;

    FilterBandConfig hpf{false, 90.0, FilterSlope::Slope24};
    FilterBandConfig lpf{false, 90.0, FilterSlope::Slope24};
    std::array<EQBandConfig, 3> eq{{
        {false, 60.0, 0.0, 2.0},
        {false, 110.0, 0.0, 1.4},
        {false, 250.0, 0.0, 1.2}
    }};

    double gainDb = 0.0;       // -48.0 to +24.0 dB
    bool phaseInvert = false;  // 0 deg / 180 deg
    double delayMs = 0.0;      // 0.0 to 100.0 ms
    ChannelMode channelMode = ChannelMode::Stereo;
};

struct Preset {
    std::string id;
    std::string name;
    std::string description;
    bool builtin = false;
    bool recallDelay = false; // Explicitly saved measurement, not a generic EQ preset.
    bool linkCrossover = false;
    double linkedFreqHz = 90.0;
    std::array<SpeakerChannelConfig, 2> channels;
};

struct AudioDeviceInfo {
    std::string uid;
    std::string name;
    std::string transport; // "USB", "Built-in", "Bluetooth", "Virtual", etc.
    int outputChannels = 0;
    double sampleRate = 48000.0;
    bool isDefaultOutput = false;
    bool hasHardwareVolume = false;
    float hardwareVolume = 1.0f; // 0.0 .. 1.0 scalar
    bool hardwareMuted = false;
};

struct RoutingConfig {
    bool masterEnabled = true;
    bool bypass = false;
    bool abSoloMainPure = false; // Instant volume-matched A/B: Speaker A pure full-range only, Speaker B muted
    double masterGainDb = 0.0;
    TestSignalMode testSignal = TestSignalMode::Off;
    double testSignalGainDb = -12.0;

    // Platform-specific device UIDs (stored separately from portable presets)
    std::array<std::string, 2> deviceUids;

    // Active DSP channel configurations
    bool linkCrossover = false;
    double linkedFreqHz = 90.0;
    std::array<SpeakerChannelConfig, 2> channels;
};

struct ChannelMeter {
    float rmsDbL = -90.0f;
    float rmsDbR = -90.0f;
    float peakDbL = -90.0f;
    float peakDbR = -90.0f;
};

struct EngineTelemetry {
    bool running = false;
    double sampleRate = 48000.0;
    int bufferFrames = 0;
    std::string statusMessage;
    std::string errorMessage;
    ChannelMeter inputMeter;
    std::array<ChannelMeter, 2> outputMeters;
};

} // namespace audiosplit
