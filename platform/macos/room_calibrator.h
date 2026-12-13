#pragma once

#include "../../core/dsp_engine.h"
#include <functional>
#include <string>

namespace audiosplit {

// Runs acoustic measurement using macOS built-in microphone and DSPEngine's CalibrationOverride.
// If quickDelayOnly is true, returns delay suggestions only. Full results include the measured response arrays.
void runMacOSRoomMeasurement(DSPEngine* engine,
                             const std::string& outputJsonPath,
                             std::array<std::string, 2> devices,
                             bool quickDelayOnly,
                             std::function<void(const std::string& statusJson)> progressCb);

} // namespace audiosplit
