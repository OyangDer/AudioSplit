#pragma once

#include "types.h"
#include <string>
#include <vector>

namespace audiosplit {

struct AppState {
    RoutingConfig config;
    std::string activePresetId = "sub_pure";
    std::vector<Preset> presets;
};

class PresetStore {
public:
    static std::vector<Preset> builtinPresets();
    static AppState createDefaultState();

    // Load/save state to a portable JSON file (works identically on macOS and Windows).
    static bool loadFromFile(const std::string& path, AppState& outState);
    static bool saveToFile(const std::string& path, const AppState& state);

    // JSON serialization for UI bridge and file persistence.
    static std::string serializeAppState(const AppState& state);
    static std::string serializeDevices(const std::vector<AudioDeviceInfo>& devices);
    static std::string serializeTelemetry(const EngineTelemetry& telemetry);
    static std::string serializeFullSnapshot(const AppState& state,
                                             const std::vector<AudioDeviceInfo>& devices,
                                             const EngineTelemetry& telemetry);

    // JSON parsing helpers for UI commands and preset import.
    static bool parseRoutingConfig(const std::string& json, RoutingConfig& inOutConfig);
    static bool parseCalibrationBatch(const std::string& json, std::array<std::string, 2>& devices, std::vector<Preset>& presets);
    static bool parsePreset(const std::string& json, Preset& outPreset);
    static bool parseAppState(const std::string& json, AppState& outState);
    static std::string escapeJsonString(const std::string& s);
};

} // namespace audiosplit
