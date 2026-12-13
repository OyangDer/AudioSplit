#include "dual_output.h"
#include "driver/output.h"
#include <thread>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include <cstring>

namespace audiosplit {
namespace {
using ID = AudioObjectID;
using Address = AudioObjectPropertyAddress;
constexpr ID systemObject = kAudioObjectSystemObject;
constexpr auto global = kAudioObjectPropertyScopeGlobal;
constexpr auto output = kAudioDevicePropertyScopeOutput;
constexpr Address defaultOut{kAudioHardwarePropertyDefaultOutputDevice, global, 0};
constexpr Address acquired{kAudioBoxPropertyAcquired, global, 0};
constexpr Address volume{kAudioDevicePropertyVolumeScalar, output, 0};
constexpr Address mute{kAudioDevicePropertyMute, output, 0};

ID lookup(UInt32 key, const char* uid) {
    Address a{key, global, 0};
    CFStringRef s = CFStringCreateWithCString(nullptr, uid, kCFStringEncodingUTF8);
    ID id = 0;
    UInt32 size = sizeof(id);
    OSStatus err = AudioObjectGetPropertyData(systemObject, &a, sizeof(s), &s, &size, &id);
    CFRelease(s);
    return err ? 0 : id;
}

template<class T> bool get(ID id, const Address& a, T& value) {
    UInt32 size = sizeof(value);
    return AudioObjectGetPropertyData(id, &a, 0, nullptr, &size, &value) == noErr;
}

template<class T> bool set(ID id, const Address& a, T value) {
    return AudioObjectSetPropertyData(id, &a, 0, nullptr, sizeof(value), &value) == noErr;
}
// Keep the virtual clock running across player pauses and stream changes.
// This client contributes only silence to the virtual mix.
OSStatus keepClock(AudioObjectID, const AudioTimeStamp*, const AudioBufferList*,
                   const AudioTimeStamp*, AudioBufferList* out, const AudioTimeStamp*, void*) {
    if (out) {
        for (UInt32 i = 0; i < out->mNumberBuffers; ++i) {
            auto& buffer = out->mBuffers[i];
            if (buffer.mData) std::memset(buffer.mData, 0, buffer.mDataByteSize);
        }
    }
    return noErr;
}
} // namespace

bool DualOutput::open(std::string& error) {
    box_ = lookup(kAudioHardwarePropertyTranslateUIDToBox, kBoxUID);
    if (!box_) return false;
    // An advisory lock on the installed bundle is released even on process death.
    lockFd_ = ::open("/Library/Audio/Plug-Ins/HAL/AudioSplitOutput.driver", O_RDONLY | O_CLOEXEC);
    if (lockFd_ < 0 || flock(lockFd_, LOCK_EX | LOCK_NB) != 0) {
        error = "双音响插件被占用，请先关闭另一个 AudioSplit 实例";
        return false;
    }
    get(systemObject, defaultOut, restore_);
    acquired_ = set(box_, acquired, 1u);
    if (acquired_) {
        // Independent of the WebView, menu tracking, calibration and permission dialogs.
        queue_ = dispatch_queue_create("com.audiosplit.lease", DISPATCH_QUEUE_SERIAL);
        timer_ = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue_);
        dispatch_source_set_timer(timer_, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC),
                                  NSEC_PER_SEC, 50 * NSEC_PER_MSEC);
        const ID box = box_;
        dispatch_source_set_event_handler(timer_, ^{
            UInt32 held = 0;
            if (lookup(kAudioHardwarePropertyTranslateUIDToBox, kBoxUID) == box &&
                get(box, acquired, held) && held) set(box, acquired, 1u);
        });
        dispatch_resume(timer_);
        for (int i = 0; i < 100; ++i) {
            device_ = lookup(kAudioHardwarePropertyTranslateUIDToDevice, kOutputUID);
            Float32 scalar;
            UInt32 muted;
            if (device_ && get(device_, volume, scalar) && get(device_, mute, muted)) {
                set(device_, {kAudioDevicePropertyBufferFrameSize, global, 0}, 512u);
                if (AudioDeviceCreateIOProcID(device_, keepClock, nullptr, &clockProc_) == noErr &&
                    AudioDeviceStart(device_, clockProc_) == noErr) return true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    error = "无法启用 AudioSplit 双音响，请重新安装 AudioSplitOutput.pkg 后重试";
    return false;
}

DualOutput::~DualOutput() {
    if (!acquired_) {
        if (lockFd_ >= 0) close(lockFd_);
        return;
    }
    dispatch_source_cancel(timer_);
    dispatch_sync(queue_, ^{});
    if (restore_ && restore_ != device_ && selected()) set(systemObject, defaultOut, restore_);
    if (clockProc_) {
        AudioDeviceStop(device_, clockProc_);
        AudioDeviceDestroyIOProcID(device_, clockProc_);
    }
    if (lookup(kAudioHardwarePropertyTranslateUIDToBox, kBoxUID) == box_)
        set(box_, acquired, 0u);
    close(lockFd_);
}

bool DualOutput::selected() const {
    ID id = 0;
    return device_ && get(systemObject, defaultOut, id) && id == device_;
}

bool DualOutput::select() {
    if (!set(systemObject, defaultOut, device_)) return false;
    for (int i = 0; i < 50; ++i) {
        if (selected()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

bool DualOutput::available() const {
    return lookup(kAudioHardwarePropertyTranslateUIDToBox, kBoxUID) != 0;
}

bool DualOutput::online() const {
    UInt32 alive = 0;
    return device_ && get(device_, {kAudioDevicePropertyDeviceIsAlive, global, 0}, alive) && alive &&
           lookup(kAudioHardwarePropertyTranslateUIDToDevice, kOutputUID) == device_;
}

bool DualOutput::sync(double& db, bool& selected) {
    ID current = 0;
    if (!get(systemObject, defaultOut, current)) return false;
    if (!current) return false;
    if (current != device_) {
        // Do not mistake the automatic fallback on device loss for a user selection.
        if (!online()) return false;
        restore_ = current;
    }
    selected = current == device_;

    // Never read from or write to a physical device's gain. Preserve the
    // pre-mute scalar so the system mute key can restore it.
    if (db != lastDb_) {
        const bool silence = db <= -59.5;
        if (!silence && !set(device_, volume, dbToVolume(db))) return false;
        if (set(device_, mute, UInt32(silence))) lastDb_ = db;
        return false;
    }
    if (current != device_) return false;
    Float32 scalar;
    UInt32 muted;
    if (!get(device_, volume, scalar) || !get(device_, mute, muted)) return false;
    const double next = muted ? -60.0 : volumeToDb(scalar);
    if (std::abs(next - lastDb_) < 0.001) return false;
    db = lastDb_ = next;
    return true;
}
} // namespace audiosplit
