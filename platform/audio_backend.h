#pragma once

#include "../core/dsp_engine.h"
#include "../core/types.h"
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace audiosplit {

// Cross-platform Audio I/O abstraction.
// macOS implementation: Core Audio Process Tap + Private Aggregate Device (platform/macos/)
// Windows implementation: WASAPI Process Loopback + Dual WASAPI Render (platform/windows/)
class AudioBackend {
public:
    virtual ~AudioBackend() = default;

    // Enumerate available audio output devices on the host OS.
    virtual std::vector<AudioDeviceInfo> listOutputDevices() = 0;

    // Start capturing system audio and routing processed dual-channel audio to the two selected devices.
    // If deviceUidA == deviceUidB (or one is empty), gracefully handles single-device / mixed output.
    virtual bool start(const std::string& deviceUidA,
                       const std::string& deviceUidB,
                       DSPEngine* engine,
                       std::string& outError) = 0;

    // Stop audio routing and release OS audio resources (immediately restoring normal system playback).
    virtual void stop() = 0;

    // Check whether the real-time audio engine is currently active.
    virtual bool isRunning() const = 0;

    // Return current engine telemetry (sample rate, buffer size, status/errors, meters).
    virtual EngineTelemetry getTelemetry(const DSPEngine* engine) const = 0;

    // Register a callback invoked when the OS detects audio devices being plugged/unplugged.
    virtual void setDevicesChangedCallback(std::function<void()> cb) = 0;

    // Periodic maintenance on the same serial queue as start/stop.
    virtual void serviceDevices() {}

    // Synchronize the virtual output on a control tick. True means the OS changed the gain.
    virtual bool syncMasterVolume(double& gainDb) { (void)gainDb; return false; }
    virtual bool isRouting() const { return isRunning(); }
    virtual bool isRoutingTo(const std::array<std::string, 2>& devices) const {
        return isRouting() && !devices[0].empty() && !devices[1].empty() && devices[0] != devices[1];
    }

    // Optional OS hardware volume control (0.0..1.0) & unmute for devices like 3.5mm Built-in Headphones.
    virtual bool setDeviceHardwareVolume(const std::string& deviceUid, float scalarVolume) {
        (void)deviceUid;
        (void)scalarVolume;
        return false;
    }
};

// Platform factory implemented by platform/macos/ or platform/windows/.
std::unique_ptr<AudioBackend> createPlatformAudioBackend();

} // namespace audiosplit
