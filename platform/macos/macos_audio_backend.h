#pragma once

#include "../audio_backend.h"
#include "dual_output.h"
#include "../../core/capture_reader.h"
#include <CoreAudio/CoreAudio.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace audiosplit {

class MacOSAudioBackend final : public AudioBackend {
public:
    MacOSAudioBackend();
    ~MacOSAudioBackend() override;

    std::vector<AudioDeviceInfo> listOutputDevices() override;
    bool start(const std::string& deviceUidA,
               const std::string& deviceUidB,
               DSPEngine* engine,
               std::string& outError) override;
    void stop() override;
    bool isRunning() const override;
    EngineTelemetry getTelemetry(const DSPEngine* engine) const override;
    void setDevicesChangedCallback(std::function<void()> cb) override;
    void serviceDevices() override;
    bool syncMasterVolume(double& gainDb) override;
    bool isRouting() const override { return isRunning() && routing_.load(); }
    bool isRoutingTo(const std::array<std::string, 2>& devices) const override;
    bool setDeviceHardwareVolume(const std::string& deviceUid, float scalarVolume) override;

    // 3-Stage Isolated IOProc callbacks:
    //   1. Tap-only Aggregate Device captures system audio -> tapRing (completely isolated from output clocks!)
    //   2. Direct hardware Device A pulls tapRing, runs DSP, outputs A, and timestamps B -> ringB
    //   3. Direct hardware Device B reads ringB locked to Device A's pure hardware mHostTime
    OSStatus handleAudioIO_Tap(const AudioBufferList* inInputData);
    OSStatus handleAudioIO_A(AudioBufferList* outOutputData,
                             const AudioTimeStamp* outOutputTime);
    OSStatus handleAudioIO_B(AudioBufferList* outOutputData,
                             const AudioTimeStamp* outOutputTime);
    void notifyDevicesChanged();

private:
    static constexpr size_t kMaxScratchFrames = 8192;
    static constexpr size_t kRingCapacity = 32768; // ~682ms @ 48kHz (power of 2)
    static constexpr size_t kRingMask = kRingCapacity - 1;
    // Fixed nanosecond pipeline offset for Device B relative to Device A's pure hardware mHostTime.
    static constexpr double kSyncOffsetMs = 24.0;

    AudioObjectID findDeviceByUID(const std::string& uid) const;
    int getDeviceChannelCount(AudioObjectID deviceID, AudioObjectPropertyScope scope) const;
    double getDeviceSampleRate(AudioObjectID deviceID) const;
    int getDeviceBufferFrameSize(AudioObjectID deviceID) const;
    std::string getDeviceStringProperty(AudioObjectID deviceID, AudioObjectPropertySelector sel) const;
    std::string getDeviceTransport(AudioObjectID deviceID) const;
    uint64_t hostTicksToNs(uint64_t ticks) const;

    mutable std::mutex stateMutex_;
    mutable std::mutex cbMutex_;
    std::atomic<bool> running_{false};
    std::atomic<bool> routing_{false};
    std::unique_ptr<DualOutput> dual_;
    void stopLocked();
    bool startLocked(const std::string& uidA, const std::string& uidB, DSPEngine* engine,
                     std::string& error, bool keepDirect, bool recovering);
    std::string activeA_, activeB_;
    int missedChecks_ = 0;
    std::atomic<bool> devicesDirty_{false};
    std::atomic<bool> suppressDeviceListener_{false};
    DSPEngine* engine_ = nullptr;

    // Stage 1: Tap-Only Private Aggregate Device (NO output subdevices!)
    AudioObjectID tapID_ = kAudioObjectUnknown;
    AudioObjectID tapAggID_ = kAudioObjectUnknown;
    AudioDeviceIOProcID ioProcTap_ = nullptr;

    // Stage 2: Direct Hardware Device A
    AudioObjectID deviceAID_ = kAudioObjectUnknown;
    AudioDeviceIOProcID ioProcA_ = nullptr;

    // Stage 3: Direct Hardware Device B
    AudioObjectID deviceBID_ = kAudioObjectUnknown;
    AudioDeviceIOProcID ioProcB_ = nullptr;

    bool singleDeviceMode_ = false;
    double sampleRateA_ = 48000.0;
    double sampleRateB_ = 48000.0;
    int bufferFrames_ = 512;
    std::string statusMessage_ = "未启动";
    std::string errorMessage_;

    uint32_t timebaseNumer_ = 1;
    uint32_t timebaseDenom_ = 1;

    // Stage 1 -> Stage 2 lock-free SPSC ring buffer (Tap -> Device A)
    std::array<float, kRingCapacity> tapRingL_{};
    std::array<float, kRingCapacity> tapRingR_{};
    std::atomic<uint64_t> tapWritePos_{0};
    CaptureReader captureReader_;
    double tapRatio_ = 1.0;
    bool wasRoutingA_ = false;

    // Pre-allocated scratch buffers for IOProc A
    std::array<float, kMaxScratchFrames> inL_{};
    std::array<float, kMaxScratchFrames> inR_{};
    std::array<float, kMaxScratchFrames> outAL_{};
    std::array<float, kMaxScratchFrames> outAR_{};
    std::array<float, kMaxScratchFrames> outBL_{};
    std::array<float, kMaxScratchFrames> outBR_{};

    // Stage 2 -> Stage 3 HostTime-stamped lock-free ring buffer (Device A -> Device B)
    std::array<float, kRingCapacity> ringBL_{};
    std::array<float, kRingCapacity> ringBR_{};

    // Seqlock-protected timeline anchor written by pure hardware IOProc A, read by pure hardware IOProc B
    std::atomic<uint64_t> anchorSeq_{0};
    uint64_t anchorSampleIdx_ = 0;
    uint64_t anchorHostNs_ = 0;
    uint64_t validWriteEnd_ = 0;
    uint64_t writeCursorA_ = 0;

    // Audio-thread B owned HostTime PLL state
    double readPosB_ = 0.0;
    bool readBInitialized_ = false;
    uint32_t readBWarmupCount_ = 0;

    std::function<void()> devicesChangedCb_;
    bool listenerInstalled_ = false;
};

} // namespace audiosplit
