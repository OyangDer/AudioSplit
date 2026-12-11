#pragma once

#include "../audio_backend.h"

namespace audiosplit {

// Windows Audio Backend Interface Stub (for future Windows 10/11 port).
//
// Recommended implementation strategy on Windows (zero virtual audio cable required):
//   1. Capture: WASAPI Process Loopback (Windows 10 Build 20348+ / Windows 11)
//      using ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK)
//      with PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE for GetCurrentProcessId().
//      (This mirrors macOS CATapDescription exclusive process tap — no feedback loop!)
//   2. Output A & B: Dual WASAPI Shared-Mode Render clients (IMMDeviceEnumerator)
//      fed via lock-free SPSC ring buffers with adaptive sample-rate/drift compensation
//      so a USB DAC and 3.5mm onboard audio stay phase-locked.
//   3. UI Shell: WebView2 hosting the exact same ui/ directory, bridging
//      window.chrome.webview.postMessage <-> AppController::handleUIMessage().
//
// Everything in core/ (biquad.h, dsp_engine.*, preset_store.*, app_controller.*)
// and ui/ (index.html, styles.css, app.js) compiles and runs unchanged on Windows.
class WindowsAudioBackend final : public AudioBackend {
public:
    WindowsAudioBackend() = default;
    ~WindowsAudioBackend() override = default;

    std::vector<AudioDeviceInfo> listOutputDevices() override;
    bool start(const std::string& deviceUidA,
               const std::string& deviceUidB,
               DSPEngine* engine,
               std::string& outError) override;
    void stop() override;
    bool isRunning() const override;
    EngineTelemetry getTelemetry(const DSPEngine* engine) const override;
    void setDevicesChangedCallback(std::function<void()> cb) override;
};

} // namespace audiosplit
