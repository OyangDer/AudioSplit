#include "app_controller.h"

#include <algorithm>
#include <chrono>
#include <sstream>

namespace audiosplit {

namespace {

bool containsCaseInsensitive(const std::string& haystack, const std::string& needle) {
    std::string h = haystack;
    std::string n = needle;
    std::transform(h.begin(), h.end(), h.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return h.find(n) != std::string::npos;
}

std::string makeUniquePresetId() {
    auto now = std::chrono::system_clock::now().time_since_epoch();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    return "custom_" + std::to_string(ms);
}

} // namespace

AppController::AppController(std::unique_ptr<AudioBackend> backend, std::string stateFilePath)
    : backend_(std::move(backend)), stateFilePath_(std::move(stateFilePath)) {
    if (!PresetStore::loadFromFile(stateFilePath_, state_)) {
        state_ = PresetStore::createDefaultState();
    }
    if (backend_) {
        devices_ = backend_->listOutputDevices();
        autoSelectDevicesIfNeeded();
        backend_->setDevicesChangedCallback([this]() {
            refreshDevicesAndEmit();
        });
    }
    engine_.updateConfig(state_.config);
}

AppController::~AppController() {
    stopEngine();
}

void AppController::setSnapshotEmitter(std::function<void(const std::string& json)> emitter) {
    std::lock_guard<std::mutex> lock(mutex_);
    snapshotEmitter_ = std::move(emitter);
}

void AppController::setTelemetryEmitter(std::function<void(const std::string& json)> emitter) {
    std::lock_guard<std::mutex> lock(mutex_);
    telemetryEmitter_ = std::move(emitter);
}

void AppController::autoSelectDevicesIfNeeded() {
    auto uidExists = [&](const std::string& uid) {
        if (uid.empty()) return false;
        return std::any_of(devices_.begin(), devices_.end(), [&](const AudioDeviceInfo& d) {
            return d.uid == uid;
        });
    };

    // Slot A: prefer external USB DAC/audio device, otherwise system default output device
    if (!uidExists(state_.config.deviceUids[0])) {
        std::string pick;
        for (const auto& d : devices_) {
            if (d.transport == "USB") {
                pick = d.uid;
                break;
            }
        }
        if (pick.empty()) {
            for (const auto& d : devices_) {
                if (d.isDefaultOutput) {
                    pick = d.uid;
                    break;
                }
            }
        }
        if (pick.empty() && !devices_.empty()) {
            pick = devices_[0].uid;
        }
        state_.config.deviceUids[0] = pick;
    }

    // Slot B: prefer secondary wired analog/line-out output, avoiding high-latency Bluetooth when wired exists
    if (!uidExists(state_.config.deviceUids[1])) {
        std::string pick;
        for (const auto& d : devices_) {
            if (d.uid == state_.config.deviceUids[0]) continue;
            if (containsCaseInsensitive(d.name, "headphone") || containsCaseInsensitive(d.name, "耳机") ||
                containsCaseInsensitive(d.name, "line out")) {
                pick = d.uid;
                break;
            }
        }
        if (pick.empty()) {
            for (const auto& d : devices_) {
                if (d.uid == state_.config.deviceUids[0]) continue;
                if (d.transport != "Bluetooth") {
                    pick = d.uid;
                    break;
                }
            }
        }
        if (pick.empty()) {
            for (const auto& d : devices_) {
                if (d.uid != state_.config.deviceUids[0]) {
                    pick = d.uid;
                    break;
                }
            }
        }
        state_.config.deviceUids[1] = pick;
    }
}

void AppController::persistState() {
    if (!stateFilePath_.empty()) {
        PresetStore::saveToFile(stateFilePath_, state_);
    }
}

void AppController::emitSnapshot() {
    std::string payload;
    std::function<void(const std::string&)> emitter;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        EngineTelemetry t = backend_ ? backend_->getTelemetry(&engine_) : EngineTelemetry{};
        if (!lastError_.empty() && t.errorMessage.empty()) {
            t.errorMessage = lastError_;
        }
        payload = PresetStore::serializeFullSnapshot(state_, devices_, t);
        emitter = snapshotEmitter_;
    }
    if (emitter) emitter(payload);
}

bool AppController::startEngineLocked(std::string& outError) {
    // Kept for header compatibility; actual start runs without holding mutex_ (see toggleEngine/handleUIMessage).
    if (!backend_) {
        outError = "音频后端未初始化";
        return false;
    }
    lastError_.clear();
    engine_.updateConfig(state_.config);
    std::string uidA = state_.config.deviceUids[0];
    std::string uidB = state_.config.deviceUids[1];
    bool ok = backend_->start(uidA, uidB, &engine_, outError);
    if (!ok) {
        lastError_ = outError;
    }
    return ok;
}

bool AppController::isEngineRunning() const {
    return backend_ && backend_->isRunning();
}

void AppController::toggleEngine() {
    if (backend_ && backend_->isRunning()) {
        backend_->stop();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            lastError_.clear();
        }
    } else {
        std::string uidA, uidB;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            lastError_.clear();
            engine_.updateConfig(state_.config);
            uidA = state_.config.deviceUids[0];
            uidB = state_.config.deviceUids[1];
        }
        std::string err;
        bool ok = backend_ ? backend_->start(uidA, uidB, &engine_, err) : false;
        if (!ok) {
            std::lock_guard<std::mutex> lock(mutex_);
            lastError_ = err.empty() ? "音频后端未初始化" : err;
        }
    }
    emitSnapshot();
}

void AppController::stopEngine() {
    if (backend_) {
        backend_->stop();
    }
}

void AppController::applyPresetById(const std::string& presetId) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& p : state_.presets) {
            if (p.id == presetId) {
                // Always preserve calibrated hardware speaker delays across preset switches (delay is physical, not EQ).
                const double prevDelayA = state_.config.channels[0].delayMs;
                const double prevDelayB = state_.config.channels[1].delayMs;
                state_.activePresetId = p.id;
                state_.config.bypass = false;
                state_.config.abSoloMainPure = false;
                state_.config.linkCrossover = p.linkCrossover;
                state_.config.linkedFreqHz = p.linkedFreqHz;
                state_.config.channels = p.channels;
                if (prevDelayA > 0.05 || prevDelayB > 0.05) {
                    state_.config.channels[0].delayMs = prevDelayA;
                    state_.config.channels[1].delayMs = prevDelayB;
                }
                engine_.updateConfig(state_.config);
                persistState();
                break;
            }
        }
    }
    emitSnapshot();
}

void AppController::refreshDevicesAndEmit() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (backend_) {
            devices_ = backend_->listOutputDevices();
            autoSelectDevicesIfNeeded();
        }
    }
    emitSnapshot();
}

std::vector<std::pair<std::string, std::string>> AppController::listPresetSummaries() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::pair<std::string, std::string>> out;
    out.reserve(state_.presets.size());
    for (const auto& p : state_.presets) {
        out.emplace_back(p.id, p.name);
    }
    return out;
}

std::string AppController::activePresetId() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_.activePresetId;
}

double AppController::masterGainDb() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_.config.masterGainDb;
}

void AppController::setMasterGainDb(double db) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.config.masterGainDb = std::clamp(db, -60.0, 12.0);
        engine_.updateConfig(state_.config);
        persistState();
    }
    emitSnapshot();
}

bool AppController::syncOutput() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!backend_ || !backend_->syncMasterVolume(state_.config.masterGainDb)) return false;
    engine_.updateConfig(state_.config);
    persistState();
    return true;
}

void AppController::pollTelemetry() {
    std::string payload;
    std::function<void(const std::string&)> emitter;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!telemetryEmitter_) return;
        EngineTelemetry t = backend_ ? backend_->getTelemetry(&engine_) : EngineTelemetry{};
        if (!lastError_.empty() && t.errorMessage.empty()) {
            t.errorMessage = lastError_;
        }
        payload = PresetStore::serializeTelemetry(t);
        emitter = telemetryEmitter_;
    }
    if (emitter) emitter(payload);
}

std::string AppController::extractJsonField(const std::string& json, const std::string& key) {
    // Simple helper for extracting string fields like "id", "name", "description" from small command payloads.
    Preset tmp;
    if (key == "id" || key == "name" || key == "description") {
        // Parse via PresetStore::parsePreset with dummy name if needed
        std::string wrapped = json;
        if (PresetStore::parsePreset(wrapped, tmp)) {
            if (key == "id") return tmp.id;
            if (key == "name") return tmp.name;
            if (key == "description") return tmp.description;
        }
    }
    // Fallback string extraction
    std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return "";
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return "";
    size_t q1 = json.find('"', pos + 1);
    if (q1 == std::string::npos) return "";
    std::string out;
    for (size_t i = q1 + 1; i < json.size(); ++i) {
        if (json[i] == '\\' && i + 1 < json.size()) {
            out.push_back(json[++i]);
        } else if (json[i] == '"') {
            return out;
        } else {
            out.push_back(json[i]);
        }
    }
    return "";
}

void AppController::handleUIMessage(const std::string& action, const std::string& payloadJson) {
    if (action == "ready") {
        refreshDevicesAndEmit();
        return;
    }

    if (action == "refreshDevices") {
        refreshDevicesAndEmit();
        return;
    }

    if (action == "setDeviceVolume") {
        std::string uid = extractJsonField(payloadJson, "uid");
        // Parse numeric "volume" field from small payload
        float vol = -1.0f;
        size_t pos = payloadJson.find("\"volume\"");
        if (pos != std::string::npos) {
            size_t colon = payloadJson.find(':', pos);
            if (colon != std::string::npos) {
                vol = static_cast<float>(std::strtod(payloadJson.c_str() + colon + 1, nullptr));
            }
        }
        if (!uid.empty() && vol >= 0.0f && backend_) {
            backend_->setDeviceHardwareVolume(uid, vol);
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& d : devices_) {
                if (d.uid == uid) {
                    d.hardwareVolume = std::clamp(vol, 0.0f, 1.0f);
                    if (vol > 0.0f) d.hardwareMuted = false;
                }
            }
        }
        return;
    }

    if (action == "updateConfig") {
        std::lock_guard<std::mutex> lock(mutex_);
        if (PresetStore::parseRoutingConfig(payloadJson, state_.config)) {
            engine_.updateConfig(state_.config);
            persistState();
        }
        return;
    }

    if (action == "setDevices") {
        std::string uidA, uidB;
        bool wasRunning = backend_ && backend_->isRunning();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            PresetStore::parseRoutingConfig(payloadJson, state_.config);
            persistState();
            engine_.updateConfig(state_.config);
            uidA = state_.config.deviceUids[0];
            uidB = state_.config.deviceUids[1];
            lastError_.clear();
        }
        if (wasRunning && backend_) {
            std::string err;
            if (!backend_->start(uidA, uidB, &engine_, err)) {
                std::lock_guard<std::mutex> lock(mutex_);
                lastError_ = err;
            }
        }
        emitSnapshot();
        return;
    }

    if (action == "startEngine") {
        std::string uidA, uidB;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            lastError_.clear();
            engine_.updateConfig(state_.config);
            uidA = state_.config.deviceUids[0];
            uidB = state_.config.deviceUids[1];
        }
        std::string err;
        bool ok = backend_ ? backend_->start(uidA, uidB, &engine_, err) : false;
        if (!ok) {
            std::lock_guard<std::mutex> lock(mutex_);
            lastError_ = err.empty() ? "音频后端未初始化" : err;
        }
        emitSnapshot();
        return;
    }

    if (action == "stopEngine") {
        if (backend_) backend_->stop();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            lastError_.clear();
        }
        emitSnapshot();
        return;
    }

    if (action == "applyPreset") {
        std::string id = extractJsonField(payloadJson, "id");
        if (!id.empty()) {
            applyPresetById(id);
        }
        return;
    }

    if (action == "savePreset") {
        bool overwrite = (payloadJson.find("\"overwriteCurrent\":true") != std::string::npos);
        std::string id = extractJsonField(payloadJson, "id");
        std::string name = extractJsonField(payloadJson, "name");
        std::string desc = extractJsonField(payloadJson, "description");

        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (overwrite && !id.empty()) {
                for (auto& p : state_.presets) {
                    if (p.id == id) {
                        p.linkCrossover = state_.config.linkCrossover;
                        p.linkedFreqHz = state_.config.linkedFreqHz;
                        p.channels = state_.config.channels;
                        break;
                    }
                }
            } else if (!name.empty()) {
                Preset p;
                p.id = makeUniquePresetId();
                p.name = name;
                p.description = desc;
                p.builtin = false;
                p.linkCrossover = state_.config.linkCrossover;
                p.linkedFreqHz = state_.config.linkedFreqHz;
                p.channels = state_.config.channels;
                state_.activePresetId = p.id;
                state_.presets.push_back(std::move(p));
            }
            persistState();
        }
        emitSnapshot();
        return;
    }

    if (action == "deletePreset") {
        std::string id = extractJsonField(payloadJson, "id");
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = std::find_if(state_.presets.begin(), state_.presets.end(), [&](const Preset& p) {
                return p.id == id && !p.builtin;
            });
            if (it != state_.presets.end()) {
                state_.presets.erase(it);
                if (state_.activePresetId == id && !state_.presets.empty()) {
                    state_.activePresetId = state_.presets[0].id;
                }
                persistState();
            }
        }
        emitSnapshot();
        return;
    }

    if (action == "importPreset") {
        Preset imported;
        if (PresetStore::parsePreset(payloadJson, imported)) {
            std::lock_guard<std::mutex> lock(mutex_);
            imported.builtin = false;
            // Avoid ID collisions with built-ins
            bool exists = std::any_of(state_.presets.begin(), state_.presets.end(), [&](const Preset& p) {
                return p.id == imported.id;
            });
            if (imported.id.empty() || exists) {
                imported.id = makeUniquePresetId();
            }
            state_.activePresetId = imported.id;
            state_.config.linkCrossover = imported.linkCrossover;
            state_.config.linkedFreqHz = imported.linkedFreqHz;
            state_.config.channels = imported.channels;
            state_.presets.push_back(std::move(imported));
            engine_.updateConfig(state_.config);
            persistState();
        }
        emitSnapshot();
        return;
    }
}

} // namespace audiosplit
