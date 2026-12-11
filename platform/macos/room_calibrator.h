#pragma once

#include "../../core/dsp_engine.h"
#include <functional>
#include <string>

namespace audiosplit {

// Runs acoustic measurement using macOS built-in microphone and DSPEngine's CalibrationOverride.
// If quickDelayOnly is true, only measures arrival delay (~2.5s) and triggers autoApply in status JSON.
void runMacOSRoomMeasurement(DSPEngine* engine,
                             const std::string& outputJsonPath,
                             bool quickDelayOnly,
                             std::function<void(const std::string& statusJson)> progressCb);

} // namespace audiosplit
