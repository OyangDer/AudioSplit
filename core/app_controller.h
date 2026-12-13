#pragma once

#include "dsp_engine.h"
#include "preset_store.h"
#include "../platform/audio_backend.h"
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace audiosplit {

// Cross-platform application controller shared identically by macOS and Windows shells.
// Receives JSON messages from WebView (WKWebView / WebView2) and emits JSON snapshots/telemetry.
class AppController {
public:
    AppController(std::unique_ptr<AudioBackend> backend, std::string stateFilePath);
    ~AppController();

    void setSnapshotEmitter(std::function<void(const std::string& json)> emitter);
    void setTelemetryEmitter(std::function<void(const std::string& json)> emitter);

    // Handle an incoming action + payload JSON from the cross-platform Web UI.
    void handleUIMessage(const std::string& action, const std::string& payloadJson);

    // Periodic tick (e.g. 20 Hz from platform timer) to push live meters & status.
    void pollTelemetry();

    // Direct native menu bar / tray helpers.
    bool isEngineRunning() const;
    bool isRouting() const { return backend_ && backend_->isRouting(); }
    bool canMeasure(std::array<std::string, 2>* devices = nullptr) const;
    bool syncOutput();
    void serviceDevices() { if (backend_) backend_->serviceDevices(); }
    void toggleEngine();
    void stopEngine();
    // One explicit confirmation can save, apply, or do both in the same transaction.
    std::string confirmCalibration(const std::string& action, const std::string& payloadJson);
    void applyPresetById(const std::string& presetId);
    void refreshDevicesAndEmit();
    std::vector<std::pair<std::string, std::string>> listPresetSummaries() const;
    std::string activePresetId() const;
    double masterGainDb() const;
    void setMasterGainDb(double db);
    DSPEngine* engine() { return &engine_; }

private:
    void autoSelectDevicesIfNeeded();
    void persistState();
    void emitSnapshot();
    bool startEngineLocked(std::string& outError);
    static std::string extractJsonField(const std::string& json, const std::string& key);

    mutable std::mutex mutex_;
    std::unique_ptr<AudioBackend> backend_;
    DSPEngine engine_;
    AppState state_;
    std::vector<AudioDeviceInfo> devices_;
    std::string stateFilePath_;
    std::string lastError_;

    std::function<void(const std::string&)> snapshotEmitter_;
    std::function<void(const std::string&)> telemetryEmitter_;
};

} // namespace audiosplit
