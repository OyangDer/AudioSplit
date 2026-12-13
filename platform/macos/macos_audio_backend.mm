#import "macos_audio_backend.h"
#include "driver/output.h"

#import <CoreAudio/AudioHardwareTapping.h>
#import <CoreAudio/CATapDescription.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mach/mach_time.h>
#include <sstream>
#include <unistd.h>

namespace audiosplit {

namespace {

OSStatus ioProcTapTrampoline(AudioObjectID /*inDevice*/,
                             const AudioTimeStamp* /*inNow*/,
                             const AudioBufferList* inInputData,
                             const AudioTimeStamp* /*inInputTime*/,
                             AudioBufferList* /*outOutputData*/,
                             const AudioTimeStamp* /*outOutputTime*/,
                             void* inClientData) {
    auto* backend = static_cast<MacOSAudioBackend*>(inClientData);
    if (!backend) return noErr;
    return backend->handleAudioIO_Tap(inInputData);
}

OSStatus ioProcATrampoline(AudioObjectID /*inDevice*/,
                           const AudioTimeStamp* /*inNow*/,
                           const AudioBufferList* /*inInputData*/,
                           const AudioTimeStamp* /*inInputTime*/,
                           AudioBufferList* outOutputData,
                           const AudioTimeStamp* outOutputTime,
                           void* inClientData) {
    auto* backend = static_cast<MacOSAudioBackend*>(inClientData);
    if (!backend) return noErr;
    return backend->handleAudioIO_A(outOutputData, outOutputTime);
}

OSStatus ioProcBTrampoline(AudioObjectID /*inDevice*/,
                           const AudioTimeStamp* /*inNow*/,
                           const AudioBufferList* /*inInputData*/,
                           const AudioTimeStamp* /*inInputTime*/,
                           AudioBufferList* outOutputData,
                           const AudioTimeStamp* outOutputTime,
                           void* inClientData) {
    auto* backend = static_cast<MacOSAudioBackend*>(inClientData);
    if (!backend) return noErr;
    return backend->handleAudioIO_B(outOutputData, outOutputTime);
}

OSStatus deviceListListener(AudioObjectID /*inObjectID*/,
                            UInt32 /*inNumberAddresses*/,
                            const AudioObjectPropertyAddress* /*inAddresses*/,
                            void* inClientData) {
    auto* backend = static_cast<MacOSAudioBackend*>(inClientData);
    if (backend) {
        backend->notifyDevicesChanged();
    }
    return noErr;
}

std::string osStatusToString(OSStatus status) {
    char fourcc[5] = {0};
    UInt32 be = CFSwapInt32HostToBig(static_cast<UInt32>(status));
    std::memcpy(fourcc, &be, 4);
    bool printable = true;
    for (int i = 0; i < 4; ++i) {
        if (fourcc[i] < 32 || fourcc[i] > 126) printable = false;
    }
    std::ostringstream oss;
    oss << static_cast<int>(status);
    if (printable) {
        oss << " ('" << fourcc << "')";
    }
    return oss.str();
}

void writeStereoToBufferList(AudioBufferList* outOutputData,
                             const float* srcL,
                             const float* srcR,
                             size_t numFrames) {
    int globalCh = 0;
    for (UInt32 b = 0; b < outOutputData->mNumberBuffers; ++b) {
        AudioBuffer& buf = outOutputData->mBuffers[b];
        if (!buf.mData || buf.mNumberChannels == 0) continue;
        auto* dst = static_cast<float*>(buf.mData);
        const UInt32 chCount = buf.mNumberChannels;
        const size_t bufFrames = buf.mDataByteSize / (sizeof(float) * chCount);
        const size_t count = std::min(numFrames, bufFrames);
        std::memset(dst, 0, buf.mDataByteSize);

        for (UInt32 localCh = 0; localCh < chCount; ++localCh) {
            const int ch = globalCh + static_cast<int>(localCh);
            const float* src = (ch == 0) ? srcL : ((ch == 1) ? srcR : nullptr);
            if (!src) continue;
            for (size_t i = 0; i < count; ++i) {
                dst[i * chCount + localCh] = src[i];
            }
        }
        globalCh += static_cast<int>(chCount);
    }
}

} // namespace

MacOSAudioBackend::MacOSAudioBackend() {
    mach_timebase_info_data_t tb{};
    mach_timebase_info(&tb);
    timebaseNumer_ = tb.numer ? tb.numer : 1;
    timebaseDenom_ = tb.denom ? tb.denom : 1;

    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    if (AudioObjectAddPropertyListener(kAudioObjectSystemObject, &addr, deviceListListener, this) == noErr) {
        listenerInstalled_ = true;
        addr.mSelector = kAudioHardwarePropertyDefaultOutputDevice;
        AudioObjectAddPropertyListener(kAudioObjectSystemObject, &addr, deviceListListener, this);
    }
}

MacOSAudioBackend::~MacOSAudioBackend() {
    stop();
    if (listenerInstalled_) {
        AudioObjectPropertyAddress addr = {
            kAudioHardwarePropertyDevices,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        };
        AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &addr, deviceListListener, this);
        addr.mSelector = kAudioHardwarePropertyDefaultOutputDevice;
        AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &addr, deviceListListener, this);
        listenerInstalled_ = false;
    }
}

uint64_t MacOSAudioBackend::hostTicksToNs(uint64_t ticks) const {
    return (ticks * static_cast<uint64_t>(timebaseNumer_)) / static_cast<uint64_t>(timebaseDenom_);
}

void MacOSAudioBackend::setDevicesChangedCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lock(cbMutex_);
    devicesChangedCb_ = std::move(cb);
}

void MacOSAudioBackend::notifyDevicesChanged() {
    if (!suppressDeviceListener_.load()) devicesDirty_ = true;
}

// Serialize device notifications, automatic recovery, start and stop. Never
// enqueue a callback that could outlive the controller during teardown.
void MacOSAudioBackend::serviceDevices() {
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (dual_) {
            if (dual_->online()) {
                missedChecks_ = 0;
            } else if (++missedChecks_ >= 3) {
                statusMessage_ = "正在恢复双音响连接…";
                if (dual_->available() && findDeviceByUID(activeA_) &&
                    (activeB_.empty() || findDeviceByUID(activeB_))) {
                    const bool direct = !routing_.load();
                    const auto uidA = activeA_, uidB = activeB_;
                    std::string error;
                    for (int i = 0; i < 3; ++i) {
                        if (startLocked(uidA, uidB, engine_, error, direct, true)) break;
                        usleep(200000);
                    }
                    devicesDirty_ = true;
                }
            }
        }
    }
    if (!devicesDirty_.exchange(false)) return;
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(cbMutex_);
        cb = devicesChangedCb_;
    }
    if (cb) cb();
}

std::string MacOSAudioBackend::getDeviceStringProperty(AudioObjectID deviceID, AudioObjectPropertySelector sel) const {
    AudioObjectPropertyAddress addr = {
        sel,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    CFStringRef cfStr = nullptr;
    UInt32 size = sizeof(cfStr);
    if (AudioObjectGetPropertyData(deviceID, &addr, 0, nullptr, &size, &cfStr) != noErr || !cfStr) {
        return "";
    }
    NSString* ns = (__bridge_transfer NSString*)cfStr;
    const char* utf8 = [ns UTF8String];
    return utf8 ? std::string(utf8) : "";
}

int MacOSAudioBackend::getDeviceChannelCount(AudioObjectID deviceID, AudioObjectPropertyScope scope) const {
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyStreamConfiguration,
        scope,
        kAudioObjectPropertyElementMain
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(deviceID, &addr, 0, nullptr, &size) != noErr || size == 0) {
        return 0;
    }
    std::vector<uint8_t> buf(size);
    auto* abl = reinterpret_cast<AudioBufferList*>(buf.data());
    if (AudioObjectGetPropertyData(deviceID, &addr, 0, nullptr, &size, abl) != noErr) {
        return 0;
    }
    int total = 0;
    for (UInt32 i = 0; i < abl->mNumberBuffers; ++i) {
        total += static_cast<int>(abl->mBuffers[i].mNumberChannels);
    }
    return total;
}

double MacOSAudioBackend::getDeviceSampleRate(AudioObjectID deviceID) const {
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyNominalSampleRate,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    Float64 sr = 48000.0;
    UInt32 size = sizeof(sr);
    if (AudioObjectGetPropertyData(deviceID, &addr, 0, nullptr, &size, &sr) == noErr && sr > 0) {
        return static_cast<double>(sr);
    }
    return 48000.0;
}

int MacOSAudioBackend::getDeviceBufferFrameSize(AudioObjectID deviceID) const {
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyBufferFrameSize,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 frames = 512;
    UInt32 size = sizeof(frames);
    if (AudioObjectGetPropertyData(deviceID, &addr, 0, nullptr, &size, &frames) == noErr && frames > 0) {
        return static_cast<int>(frames);
    }
    return 512;
}

std::string MacOSAudioBackend::getDeviceTransport(AudioObjectID deviceID) const {
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyTransportType,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 transport = 0;
    UInt32 size = sizeof(transport);
    if (AudioObjectGetPropertyData(deviceID, &addr, 0, nullptr, &size, &transport) != noErr) {
        return "Unknown";
    }
    switch (transport) {
        case kAudioDeviceTransportTypeBuiltIn: return "Built-in";
        case kAudioDeviceTransportTypeUSB: return "USB";
        case kAudioDeviceTransportTypeBluetooth:
        case kAudioDeviceTransportTypeBluetoothLE: return "Bluetooth";
        case kAudioDeviceTransportTypeHDMI: return "HDMI";
        case kAudioDeviceTransportTypeDisplayPort: return "DisplayPort";
        case kAudioDeviceTransportTypeAirPlay: return "AirPlay";
        case kAudioDeviceTransportTypeVirtual: return "Virtual";
        case kAudioDeviceTransportTypeAggregate: return "Aggregate";
        default: return "Other";
    }
}

AudioObjectID MacOSAudioBackend::findDeviceByUID(const std::string& uid) const {
    if (uid.empty() || uid.rfind("com.audiosplit.", 0) == 0) return kAudioObjectUnknown;
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, nullptr, &size) != noErr || size == 0) {
        return kAudioObjectUnknown;
    }
    std::vector<AudioObjectID> devs(size / sizeof(AudioObjectID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &size, devs.data()) != noErr) {
        return kAudioObjectUnknown;
    }
    for (AudioObjectID dev : devs) {
        if (getDeviceStringProperty(dev, kAudioDevicePropertyDeviceUID) == uid) {
            return dev;
        }
    }
    return kAudioObjectUnknown;
}

std::vector<AudioDeviceInfo> MacOSAudioBackend::listOutputDevices() {
    std::vector<AudioDeviceInfo> result;

    AudioObjectID defaultOutID = kAudioObjectUnknown;
    {
        AudioObjectPropertyAddress defAddr = {
            kAudioHardwarePropertyDefaultOutputDevice,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        };
        UInt32 sz = sizeof(defaultOutID);
        AudioObjectGetPropertyData(kAudioObjectSystemObject, &defAddr, 0, nullptr, &sz, &defaultOutID);
    }

    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, nullptr, &size) != noErr || size == 0) {
        return result;
    }

    std::vector<AudioObjectID> devs(size / sizeof(AudioObjectID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &size, devs.data()) != noErr) {
        return result;
    }

    AudioObjectID ownTapAgg = kAudioObjectUnknown;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        ownTapAgg = tapAggID_;
    }

    for (AudioObjectID dev : devs) {
        if (dev == ownTapAgg) continue;
        int outCh = getDeviceChannelCount(dev, kAudioDevicePropertyScopeOutput);
        if (outCh <= 0) continue;

        std::string uid = getDeviceStringProperty(dev, kAudioDevicePropertyDeviceUID);
        std::string name = getDeviceStringProperty(dev, kAudioDevicePropertyDeviceNameCFString);
        if (uid.empty() || name.empty()) continue;
        if (uid.rfind("com.audiosplit.", 0) == 0) continue;

        AudioDeviceInfo info;
        info.uid = uid;
        info.name = name;
        info.transport = getDeviceTransport(dev);
        info.outputChannels = outCh;
        info.sampleRate = getDeviceSampleRate(dev);
        info.isDefaultOutput = (dev == defaultOutID);

        for (UInt32 ch : {0u, 1u}) {
            AudioObjectPropertyAddress volAddr = {
                kAudioDevicePropertyVolumeScalar,
                kAudioDevicePropertyScopeOutput,
                ch
            };
            if (AudioObjectHasProperty(dev, &volAddr)) {
                Float32 v = 1.0f;
                UInt32 vsz = sizeof(v);
                if (AudioObjectGetPropertyData(dev, &volAddr, 0, nullptr, &vsz, &v) == noErr) {
                    Boolean settable = false;
                    AudioObjectIsPropertySettable(dev, &volAddr, &settable);
                    info.hasHardwareVolume = (settable != 0);
                    info.hardwareVolume = std::clamp(static_cast<float>(v), 0.0f, 1.0f);
                    break;
                }
            }
        }
        {
            AudioObjectPropertyAddress muteAddr = {
                kAudioDevicePropertyMute,
                kAudioDevicePropertyScopeOutput,
                kAudioObjectPropertyElementMain
            };
            if (AudioObjectHasProperty(dev, &muteAddr)) {
                UInt32 m = 0;
                UInt32 msz = sizeof(m);
                if (AudioObjectGetPropertyData(dev, &muteAddr, 0, nullptr, &msz, &m) == noErr) {
                    info.hardwareMuted = (m != 0);
                }
            }
        }

        result.push_back(std::move(info));
    }

    return result;
}

bool MacOSAudioBackend::start(const std::string& deviceUidA,
                              const std::string& deviceUidB,
                              DSPEngine* engine,
                              std::string& outError) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return startLocked(deviceUidA, deviceUidB, engine, outError, dual_ && !dual_->selected(), false);
}

bool MacOSAudioBackend::startLocked(const std::string& deviceUidA, const std::string& deviceUidB,
                                    DSPEngine* engine, std::string& outError, bool keepDirect,
                                    bool recovering) {
    @autoreleasepool {
        stopLocked();
        missedChecks_ = 0;
        errorMessage_.clear();

        if (!engine) {
            outError = "内部错误：DSP 引擎为空";
            errorMessage_ = outError;
            return false;
        }

        std::string uidA = deviceUidA;
        std::string uidB = deviceUidB;
        if (uidA.empty() && !uidB.empty()) {
            uidA = uidB;
            uidB.clear();
        }
        if (uidA.empty()) {
            outError = "请至少选择一个输出音箱设备";
            errorMessage_ = outError;
            return false;
        }

        AudioObjectID devA = findDeviceByUID(uidA);
        if (devA == kAudioObjectUnknown) {
            outError = "未找到音箱 A 设备，请刷新设备列表后重新选择";
            errorMessage_ = outError;
            return false;
        }

        const bool sameDevice = uidB.empty() || (uidB == uidA);
        AudioObjectID devB = sameDevice ? devA : findDeviceByUID(uidB);
        if (!sameDevice && devB == kAudioObjectUnknown) {
            outError = "未找到音箱 B 设备，请检查 3.5mm 或 USB 连接";
            errorMessage_ = outError;
            return false;
        }

        auto dual = std::make_unique<DualOutput>();
        if (!dual->open(outError)) {
            if (dual->installed() || recovering) {
                if (!dual->installed()) outError = "双音响插件暂时不可用";
                errorMessage_ = outError;
                return false;
            }
            dual.reset(); // Existing driver-free installations retain the original global tap.
        }

        // 1. Resolve our own Process Object ID so global tap excludes our own audio output.
        NSMutableArray<NSNumber*>* excludedProcesses = [NSMutableArray array];
        {
            pid_t myPid = getpid();
            AudioObjectID myProcObj = kAudioObjectUnknown;
            UInt32 procSize = sizeof(myProcObj);
            AudioObjectPropertyAddress procAddr = {
                kAudioHardwarePropertyTranslatePIDToProcessObject,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMain
            };
            OSStatus procErr = AudioObjectGetPropertyData(
                kAudioObjectSystemObject, &procAddr, sizeof(myPid), &myPid, &procSize, &myProcObj);
            if (procErr == noErr && myProcObj != kAudioObjectUnknown) {
                [excludedProcesses addObject:@(myProcObj)];
            }
        }

        // A device-stream tap can zero the prefix of every 192-frame block on
        // this virtual clock. The stereo mixdown uses its own continuous timeline.
        // Never mute physical outputs in dual mode: the virtual sink is silent,
        // and the routing gate below discards the mix when a single output is selected.
        CATapDescription* tapDesc = [[CATapDescription alloc]
            initStereoGlobalTapButExcludeProcesses:excludedProcesses];
        tapDesc.name = dual ? @"AudioSplit Dual Tap" : @"AudioSplit Global Tap";
        tapDesc.UUID = [NSUUID UUID];
        tapDesc.privateTap = YES;
        tapDesc.muteBehavior = dual ? CATapUnmuted : CATapMutedWhenTapped;

        if (@available(macOS 26.0, *)) {
            NSString* bundleId = [[NSBundle mainBundle] bundleIdentifier];
            if (bundleId.length > 0) {
                tapDesc.bundleIDs = @[ bundleId ];
            }
        }

        if (dual && excludedProcesses.count == 0) {
            outError = errorMessage_ = "无法排除 AudioSplit 自身的输出，已停止分频以避免回授";
            return false;
        }
        AudioObjectID newTapID = kAudioObjectUnknown;
        OSStatus status = AudioHardwareCreateProcessTap(tapDesc, &newTapID);
        if (status != noErr || newTapID == kAudioObjectUnknown) {
            outError = "创建系统音频采集 Tap 失败（错误码 " + osStatusToString(status) +
                       "）。请在「系统设置 → 隐私与安全性 → 录屏与系统录音」中允许本应用，并重试。";
            errorMessage_ = outError;
            return false;
        }

        // 3. Stage 1: Create Tap-ONLY Private Aggregate Device (ZERO output subdevices!).
        // Isolating the Tap completely prevents music app pause/resume from ever disturbing Device A/B hardware clocks!
        NSString* tapUID = tapDesc.UUID.UUIDString;
        NSString* tapAggUID = [NSString stringWithFormat:@"com.audiosplit.tapagg.%@", [NSUUID UUID].UUIDString];

        NSDictionary* tapAggDesc = @{
            @kAudioAggregateDeviceNameKey : @"AudioSplit Tap Capture",
            @kAudioAggregateDeviceUIDKey : tapAggUID,
            @kAudioAggregateDeviceIsPrivateKey : @1,
            @kAudioAggregateDeviceTapAutoStartKey : @0,
            @kAudioAggregateDeviceTapListKey : @[
                @{
                    @kAudioSubTapUIDKey : tapUID,
                    @kAudioSubTapDriftCompensationKey : @1
                }
            ]
        };

        AudioObjectID newTapAggID = kAudioObjectUnknown;
        suppressDeviceListener_.store(true, std::memory_order_release);
        status = AudioHardwareCreateAggregateDevice((__bridge CFDictionaryRef)tapAggDesc, &newTapAggID);
        suppressDeviceListener_.store(false, std::memory_order_release);
        if (status != noErr || newTapAggID == kAudioObjectUnknown) {
            AudioHardwareDestroyProcessTap(newTapID);
            outError = "创建音频采集设备失败（错误码 " + osStatusToString(status) + "）";
            errorMessage_ = outError;
            return false;
        }

        // Request 512 frames. Core Audio may choose a different size for the tap.
        {
            UInt32 desiredFrames = 512;
            AudioObjectPropertyAddress bufAddr = {
                kAudioDevicePropertyBufferFrameSize,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMain
            };
            AudioObjectSetPropertyData(newTapAggID, &bufAddr, 0, nullptr, sizeof(desiredFrames), &desiredFrames);
            AudioObjectSetPropertyData(devA, &bufAddr, 0, nullptr, sizeof(desiredFrames), &desiredFrames);
            if (!sameDevice) {
                AudioObjectSetPropertyData(devB, &bufAddr, 0, nullptr, sizeof(desiredFrames), &desiredFrames);
            }
        }

        // Prefer a matching rate. CaptureReader also handles fixed-rate taps.
        Float64 targetRate = getDeviceSampleRate(devA);
        if (std::abs(getDeviceSampleRate(newTapAggID) - targetRate) > 1.0) {
            AudioObjectPropertyAddress rate = {kAudioDevicePropertyNominalSampleRate,
                                               kAudioObjectPropertyScopeGlobal, 0};
            AudioObjectSetPropertyData(newTapAggID, &rate, 0, nullptr, sizeof(targetRate), &targetRate);
        }

        engine_ = engine;
        sampleRateA_ = getDeviceSampleRate(devA);
        sampleRateB_ = sameDevice ? sampleRateA_ : getDeviceSampleRate(devB);
        bufferFrames_ = getDeviceBufferFrameSize(devA);
        singleDeviceMode_ = sameDevice;

        // Reset lock-free rings and HostTime PLL state
        tapRingL_.fill(0.0f);
        tapRingR_.fill(0.0f);
        tapWritePos_.store(0, std::memory_order_relaxed);
        captureReader_.reset();
        wasRoutingA_ = false;
        tapRatio_ = getDeviceSampleRate(newTapAggID) / sampleRateA_;

        ringBL_.fill(0.0f);
        ringBR_.fill(0.0f);
        anchorSeq_.store(0, std::memory_order_relaxed);
        anchorSampleIdx_ = 0;
        anchorHostNs_ = 0;
        validWriteEnd_ = 0;
        writeCursorA_ = 0;
        readPosB_ = 0.0;
        readBInitialized_ = false;
        readBWarmupCount_ = 0;

        engine_->prepare(sampleRateA_);

        AudioDeviceIOProcID newProcTap = nullptr;
        AudioDeviceIOProcID newProcA = nullptr;
        AudioDeviceIOProcID newProcB = nullptr;

        auto rollback = [&]() {
            running_.store(false, std::memory_order_release);
            if (!sameDevice && newProcB) {
                AudioDeviceStop(devB, newProcB);
                AudioDeviceDestroyIOProcID(devB, newProcB);
            }
            if (newProcA) {
                AudioDeviceStop(devA, newProcA);
                AudioDeviceDestroyIOProcID(devA, newProcA);
            }
            if (newProcTap) {
                AudioDeviceStop(newTapAggID, newProcTap);
                AudioDeviceDestroyIOProcID(newTapAggID, newProcTap);
            }
            suppressDeviceListener_.store(true, std::memory_order_release);
            AudioHardwareDestroyAggregateDevice(newTapAggID);
            suppressDeviceListener_.store(false, std::memory_order_release);
            AudioHardwareDestroyProcessTap(newTapID);
        };

        status = AudioDeviceCreateIOProcID(newTapAggID, ioProcTapTrampoline, this, &newProcTap);
        if (status == noErr) {
            status = AudioDeviceCreateIOProcID(devA, ioProcATrampoline, this, &newProcA);
        }
        if (status == noErr && !sameDevice) {
            status = AudioDeviceCreateIOProcID(devB, ioProcBTrampoline, this, &newProcB);
        }
        if (status != noErr) {
            rollback();
            outError = "注册独立音频实时回调失败（错误码 " + osStatusToString(status) + "）";
            errorMessage_ = outError;
            return false;
        }

        tapID_ = newTapID;
        tapAggID_ = newTapAggID;
        ioProcTap_ = newProcTap;
        deviceAID_ = devA;
        ioProcA_ = newProcA;
        deviceBID_ = sameDevice ? kAudioObjectUnknown : devB;
        ioProcB_ = newProcB;
        running_.store(true, std::memory_order_release);

        status = AudioDeviceStart(newTapAggID, newProcTap);
        if (status == noErr) status = AudioDeviceStart(devA, newProcA);
        if (status == noErr && !sameDevice) status = AudioDeviceStart(devB, newProcB);

        if (status != noErr) {
            rollback();
            tapID_ = kAudioObjectUnknown;
            tapAggID_ = kAudioObjectUnknown;
            ioProcTap_ = nullptr;
            deviceAID_ = kAudioObjectUnknown;
            ioProcA_ = nullptr;
            deviceBID_ = kAudioObjectUnknown;
            ioProcB_ = nullptr;
            outError = "启动音频流失败（错误码 " + osStatusToString(status) +
                       "）。请确认已在「系统设置 → 隐私与安全性 → 录屏与系统录音」授予权限。";
            errorMessage_ = outError;
            return false;
        }

        dual_ = std::move(dual);
        if (dual_ && !keepDirect && !dual_->select()) {
            stopLocked();
            outError = errorMessage_ = "无法切换到 AudioSplit 双音响，请检查系统输出设置";
            return false;
        }
        activeA_ = uidA;
        activeB_ = uidB;
        routing_ = !dual_ || dual_->selected();
        devicesDirty_ = true;
        statusMessage_ = dual_ ? "AudioSplit 双音响" : "全局分频（安装 AudioSplitOutput.pkg 可切换输出）";
        return true;
    }
}

void MacOSAudioBackend::stop() {
    std::lock_guard<std::mutex> lock(stateMutex_);
    stopLocked();
}

void MacOSAudioBackend::stopLocked() {
    routing_ = false;
    running_.store(false, std::memory_order_release);

    if (deviceBID_ != kAudioObjectUnknown && ioProcB_ != nullptr) {
        AudioDeviceStop(deviceBID_, ioProcB_);
        AudioDeviceDestroyIOProcID(deviceBID_, ioProcB_);
        ioProcB_ = nullptr;
        deviceBID_ = kAudioObjectUnknown;
    }
    if (deviceAID_ != kAudioObjectUnknown && ioProcA_ != nullptr) {
        AudioDeviceStop(deviceAID_, ioProcA_);
        AudioDeviceDestroyIOProcID(deviceAID_, ioProcA_);
        ioProcA_ = nullptr;
        deviceAID_ = kAudioObjectUnknown;
    }
    if (tapAggID_ != kAudioObjectUnknown && ioProcTap_ != nullptr) {
        AudioDeviceStop(tapAggID_, ioProcTap_);
        AudioDeviceDestroyIOProcID(tapAggID_, ioProcTap_);
        ioProcTap_ = nullptr;
    }
    if (tapAggID_ != kAudioObjectUnknown) {
        suppressDeviceListener_.store(true, std::memory_order_release);
        AudioHardwareDestroyAggregateDevice(tapAggID_);
        suppressDeviceListener_.store(false, std::memory_order_release);
        tapAggID_ = kAudioObjectUnknown;
    }
    if (tapID_ != kAudioObjectUnknown) {
        AudioHardwareDestroyProcessTap(tapID_);
        tapID_ = kAudioObjectUnknown;
    }

    dual_.reset();
    statusMessage_ = "已停止（系统音频直通）";
}

bool MacOSAudioBackend::syncMasterVolume(double& gainDb) {
    std::unique_lock<std::mutex> lock(stateMutex_, std::try_to_lock);
    if (!lock || !dual_) return false;

    if (missedChecks_ > 0) return false;
    bool selected = routing_.load();
    const bool changed = dual_->sync(gainDb, selected);
    if (routing_.exchange(selected) != selected) devicesDirty_ = true;
    statusMessage_ = !selected ? "单设备直通 · 可在系统声音中选回 AudioSplit 双音响"
        : singleDeviceMode_ ? "AudioSplit 双音响 · 单设备混合" : "AudioSplit 双音响 · 分频中";
    return changed;
}

bool MacOSAudioBackend::isRoutingTo(const std::array<std::string, 2>& devices) const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return AudioBackend::isRoutingTo(devices) && activeA_ == devices[0] && activeB_ == devices[1] &&
           findDeviceByUID(activeA_) == deviceAID_ && findDeviceByUID(activeB_) == deviceBID_;
}

bool MacOSAudioBackend::isRunning() const {
    return running_.load(std::memory_order_acquire);
}

EngineTelemetry MacOSAudioBackend::getTelemetry(const DSPEngine* engine) const {
    EngineTelemetry t;
    t.running = running_.load(std::memory_order_acquire);
    std::unique_lock<std::mutex> lock(stateMutex_, std::try_to_lock);
    if (lock.owns_lock()) {
        t.sampleRate = sampleRateA_;
        t.bufferFrames = bufferFrames_;
        t.statusMessage = statusMessage_;
        t.errorMessage = errorMessage_;
    } else {
        t.sampleRate = 48000.0;
        t.bufferFrames = 512;
        t.statusMessage = "正在初始化音频流...";
    }
    if (engine && isRouting()) {
        engine->readMeters(t.inputMeter, t.outputMeters);
    }
    return t;
}

// Stage 1: Isolated Tap Capture -> lock-free tapRing
OSStatus MacOSAudioBackend::handleAudioIO_Tap(const AudioBufferList* inInputData) {
    if (!isRouting() || !inInputData || inInputData->mNumberBuffers == 0) {
        return noErr;
    }

    size_t numFrames = 0;
    for (UInt32 b = 0; b < inInputData->mNumberBuffers; ++b) {
        const AudioBuffer& buf = inInputData->mBuffers[b];
        if (buf.mData && buf.mNumberChannels > 0 && buf.mDataByteSize > 0) {
            numFrames = buf.mDataByteSize / (sizeof(float) * buf.mNumberChannels);
            break;
        }
    }
    if (numFrames == 0) return noErr;
    if (numFrames > kMaxScratchFrames) numFrames = kMaxScratchFrames;

    const uint64_t wStart = tapWritePos_.load(std::memory_order_relaxed);
    int chIdx = 0;

    for (UInt32 b = 0; b < inInputData->mNumberBuffers && chIdx < 2; ++b) {
        const AudioBuffer& buf = inInputData->mBuffers[b];
        if (!buf.mData || buf.mNumberChannels == 0) continue;
        const auto* src = static_cast<const float*>(buf.mData);
        const size_t avail = buf.mDataByteSize / (sizeof(float) * buf.mNumberChannels);
        const size_t count = std::min(numFrames, avail);

        if (buf.mNumberChannels == 1) {
            auto& dstRing = (chIdx == 0) ? tapRingL_ : tapRingR_;
            for (size_t i = 0; i < count; ++i) {
                dstRing[(wStart + i) & kRingMask] = src[i];
            }
            ++chIdx;
        } else {
            const UInt32 stride = buf.mNumberChannels;
            for (size_t i = 0; i < count; ++i) {
                const size_t slot = (wStart + i) & kRingMask;
                tapRingL_[slot] = src[i * stride + 0];
                tapRingR_[slot] = src[i * stride + 1];
            }
            chIdx += 2;
        }
    }
    if (chIdx == 1) {
        for (size_t i = 0; i < numFrames; ++i) {
            const size_t slot = (wStart + i) & kRingMask;
            tapRingR_[slot] = tapRingL_[slot];
        }
    } else if (chIdx == 0) {
        for (size_t i = 0; i < numFrames; ++i) {
            const size_t slot = (wStart + i) & kRingMask;
            tapRingL_[slot] = 0.0f;
            tapRingR_[slot] = 0.0f;
        }
    }

    tapWritePos_.store(wStart + numFrames, std::memory_order_release);
    return noErr;
}

// Stage 2: Direct Hardware Device A -> pulls tapRing, runs DSP, outputs A, publishes pure hardware mHostTime for B
OSStatus MacOSAudioBackend::handleAudioIO_A(AudioBufferList* outOutputData,
                                            const AudioTimeStamp* outOutputTime) {
    if (!running_.load(std::memory_order_acquire) || !engine_ || !outOutputData || outOutputData->mNumberBuffers == 0) {
        return noErr;
    }

    size_t numFrames = 0;
    for (UInt32 b = 0; b < outOutputData->mNumberBuffers; ++b) {
        const AudioBuffer& buf = outOutputData->mBuffers[b];
        if (buf.mData && buf.mNumberChannels > 0 && buf.mDataByteSize > 0) {
            numFrames = buf.mDataByteSize / (sizeof(float) * buf.mNumberChannels);
            break;
        }
    }
    if (numFrames == 0) return noErr;
    if (numFrames > kMaxScratchFrames) numFrames = kMaxScratchFrames;

    if (!routing_.load(std::memory_order_acquire)) {
        for (UInt32 i = 0; i < outOutputData->mNumberBuffers; ++i) {
            auto& b = outOutputData->mBuffers[i];
            if (b.mData) std::memset(b.mData, 0, b.mDataByteSize);
        }
        if (wasRoutingA_) {
            wasRoutingA_ = false;
            engine_->reset();
            captureReader_.reset(tapWritePos_.load(std::memory_order_acquire));
            writeCursorA_ = 0;
            anchorSeq_.store(0, std::memory_order_release);
        }
        return noErr;
    }

    wasRoutingA_ = true;

    captureReader_.pull(tapRingL_, tapRingR_, tapWritePos_.load(std::memory_order_acquire),
                        inL_.data(), inR_.data(), numFrames, tapRatio_);

    // 2. Run lock-free real-time DSP engine
    engine_->process(inL_.data(),
                     inR_.data(),
                     outAL_.data(),
                     outAR_.data(),
                     outBL_.data(),
                     outBR_.data(),
                     numFrames);

    // 3. Output directly to pure hardware Device A
    if (singleDeviceMode_) {
        for (size_t i = 0; i < numFrames; ++i) {
            outAL_[i] = std::clamp(outAL_[i] + outBL_[i], -1.0f, 1.0f);
            outAR_[i] = std::clamp(outAR_[i] + outBR_[i], -1.0f, 1.0f);
        }
        writeStereoToBufferList(outOutputData, outAL_.data(), outAR_.data(), numFrames);
        return noErr;
    }

    writeStereoToBufferList(outOutputData, outAL_.data(), outAR_.data(), numFrames);

    // 4. Push Channel B into HostTime-stamped lock-free ring buffer using Device A's PURE hardware mHostTime
    const uint64_t startIdx = writeCursorA_;
    for (size_t i = 0; i < numFrames; ++i) {
        const size_t slot = (startIdx + i) & kRingMask;
        ringBL_[slot] = outBL_[i];
        ringBR_[slot] = outBR_[i];
    }
    writeCursorA_ = startIdx + numFrames;

    const uint64_t outHostTicks = (outOutputTime && (outOutputTime->mFlags & kAudioTimeStampHostTimeValid))
                                      ? outOutputTime->mHostTime
                                      : mach_absolute_time();
    const uint64_t outHostNs = hostTicksToNs(outHostTicks);

    const uint64_t seq = anchorSeq_.load(std::memory_order_relaxed);
    anchorSeq_.store(seq + 1, std::memory_order_release);
    anchorSampleIdx_ = startIdx;
    anchorHostNs_ = outHostNs;
    validWriteEnd_ = writeCursorA_;
    anchorSeq_.store(seq + 2, std::memory_order_release);

    return noErr;
}

// Stage 3: Direct Hardware Device B -> locked to Device A's pure hardware mHostTime
OSStatus MacOSAudioBackend::handleAudioIO_B(AudioBufferList* outOutputData,
                                            const AudioTimeStamp* outOutputTime) {
    if (!outOutputData || outOutputData->mNumberBuffers == 0) return noErr;

    size_t numFrames = 0;
    for (UInt32 b = 0; b < outOutputData->mNumberBuffers; ++b) {
        const AudioBuffer& buf = outOutputData->mBuffers[b];
        if (buf.mData && buf.mNumberChannels > 0 && buf.mDataByteSize > 0) {
            numFrames = buf.mDataByteSize / (sizeof(float) * buf.mNumberChannels);
            break;
        }
    }
    if (numFrames == 0) return noErr;
    if (numFrames > kMaxScratchFrames) numFrames = kMaxScratchFrames;

    if (!isRouting()) {
        readBInitialized_ = false;
        for (UInt32 b = 0; b < outOutputData->mNumberBuffers; ++b) {
            if (outOutputData->mBuffers[b].mData) {
                std::memset(outOutputData->mBuffers[b].mData, 0, outOutputData->mBuffers[b].mDataByteSize);
            }
        }
        return noErr;
    }

    uint64_t aIdx = 0, aHostNs = 0, writeEnd = 0;
    bool gotAnchor = false;
    for (int tries = 0; tries < 4; ++tries) {
        const uint64_t s1 = anchorSeq_.load(std::memory_order_acquire);
        if (s1 == 0 || (s1 & 1u) != 0) continue;
        aIdx = anchorSampleIdx_;
        aHostNs = anchorHostNs_;
        writeEnd = validWriteEnd_;
        const uint64_t s2 = anchorSeq_.load(std::memory_order_acquire);
        if (s1 == s2) {
            gotAnchor = true;
            break;
        }
    }

    if (!gotAnchor || writeEnd < 1024) {
        for (UInt32 b = 0; b < outOutputData->mNumberBuffers; ++b) {
            if (outOutputData->mBuffers[b].mData) {
                std::memset(outOutputData->mBuffers[b].mData, 0, outOutputData->mBuffers[b].mDataByteSize);
            }
        }
        return noErr;
    }

    const uint64_t bHostTicks = (outOutputTime && (outOutputTime->mFlags & kAudioTimeStampHostTimeValid))
                                    ? outOutputTime->mHostTime
                                    : mach_absolute_time();
    const uint64_t bHostNs = hostTicksToNs(bHostTicks);

    const double dtSec = (static_cast<double>(static_cast<int64_t>(bHostNs - aHostNs)) - kSyncOffsetMs * 1e6) * 1e-9;
    const double targetPos = static_cast<double>(aIdx) + dtSec * sampleRateA_;

    const double minSafePos = (writeEnd > (kRingCapacity - 2048)) ? static_cast<double>(writeEnd - (kRingCapacity - 2048)) : 0.0;
    const double maxSafePos = static_cast<double>(writeEnd) - static_cast<double>(numFrames) - 4.0;

    if (maxSafePos <= minSafePos) {
        for (UInt32 b = 0; b < outOutputData->mNumberBuffers; ++b) {
            if (outOutputData->mBuffers[b].mData) {
                std::memset(outOutputData->mBuffers[b].mData, 0, outOutputData->mBuffers[b].mDataByteSize);
            }
        }
        return noErr;
    }

    const double clampedTarget = std::clamp(targetPos, minSafePos, maxSafePos);

    if (!readBInitialized_ || readBWarmupCount_ < 5 || std::abs(clampedTarget - readPosB_) > 240.0) {
        readPosB_ = clampedTarget;
        readBInitialized_ = true;
        ++readBWarmupCount_;
    }

    const double errSamples = clampedTarget - readPosB_;
    const double baseRatio = sampleRateA_ / sampleRateB_;
    const double rateAdjust = std::clamp(errSamples * 0.00012, -0.002, 0.002);
    const double step = baseRatio * (1.0 + rateAdjust);

    int globalCh = 0;
    for (UInt32 b = 0; b < outOutputData->mNumberBuffers; ++b) {
        AudioBuffer& buf = outOutputData->mBuffers[b];
        if (!buf.mData || buf.mNumberChannels == 0) continue;
        auto* dst = static_cast<float*>(buf.mData);
        const UInt32 chCount = buf.mNumberChannels;
        const size_t bufFrames = buf.mDataByteSize / (sizeof(float) * chCount);
        const size_t count = std::min(numFrames, bufFrames);
        std::memset(dst, 0, buf.mDataByteSize);

        double p = readPosB_;
        for (size_t i = 0; i < count; ++i) {
            const uint64_t i0 = static_cast<uint64_t>(std::max(0.0, p));
            const double frac = p - static_cast<double>(i0);
            const size_t slot0 = i0 & kRingMask;
            const size_t slot1 = (i0 + 1) & kRingMask;
            const float sL = static_cast<float>(ringBL_[slot0] + (ringBL_[slot1] - ringBL_[slot0]) * frac);
            const float sR = static_cast<float>(ringBR_[slot0] + (ringBR_[slot1] - ringBR_[slot0]) * frac);

            for (UInt32 localCh = 0; localCh < chCount; ++localCh) {
                const int ch = globalCh + static_cast<int>(localCh);
                if (ch == 0) dst[i * chCount + localCh] = sL;
                else if (ch == 1) dst[i * chCount + localCh] = sR;
            }
            p += step;
        }
        globalCh += static_cast<int>(chCount);
    }

    readPosB_ += step * static_cast<double>(numFrames);
    return noErr;
}

bool MacOSAudioBackend::setDeviceHardwareVolume(const std::string& deviceUid, float scalarVolume) {
    AudioObjectID dev = findDeviceByUID(deviceUid);
    if (dev == kAudioObjectUnknown) return false;

    Float32 vol = std::clamp(scalarVolume, 0.0f, 1.0f);
    bool changed = false;

    if (vol > 0.0f) {
        for (UInt32 ch : {0u, 1u, 2u}) {
            AudioObjectPropertyAddress muteAddr = {
                kAudioDevicePropertyMute,
                kAudioDevicePropertyScopeOutput,
                ch
            };
            Boolean settable = false;
            if (AudioObjectHasProperty(dev, &muteAddr) &&
                AudioObjectIsPropertySettable(dev, &muteAddr, &settable) == noErr && settable) {
                UInt32 unmute = 0;
                AudioObjectSetPropertyData(dev, &muteAddr, 0, nullptr, sizeof(unmute), &unmute);
            }
        }
    }

    AudioObjectPropertyAddress masterVol = {
        kAudioDevicePropertyVolumeScalar,
        kAudioDevicePropertyScopeOutput,
        0
    };
    Boolean settable = false;
    if (AudioObjectHasProperty(dev, &masterVol) &&
        AudioObjectIsPropertySettable(dev, &masterVol, &settable) == noErr && settable) {
        if (AudioObjectSetPropertyData(dev, &masterVol, 0, nullptr, sizeof(vol), &vol) == noErr) {
            changed = true;
        }
    } else {
        for (UInt32 ch : {1u, 2u}) {
            AudioObjectPropertyAddress chVol = {
                kAudioDevicePropertyVolumeScalar,
                kAudioDevicePropertyScopeOutput,
                ch
            };
            Boolean chSettable = false;
            if (AudioObjectHasProperty(dev, &chVol) &&
                AudioObjectIsPropertySettable(dev, &chVol, &chSettable) == noErr && chSettable) {
                if (AudioObjectSetPropertyData(dev, &chVol, 0, nullptr, sizeof(vol), &vol) == noErr) {
                    changed = true;
                }
            }
        }
    }
    return changed;
}

std::unique_ptr<AudioBackend> createPlatformAudioBackend() {
    return std::make_unique<MacOSAudioBackend>();
}

} // namespace audiosplit
