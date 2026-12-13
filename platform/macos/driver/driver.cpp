// Output-only HAL device. The app taps this stream before the final WriteMix.
// All filtering and gain live in the app, so neither is ever applied twice.
#include "output.h"
#include <CoreAudio/AudioServerPlugIn.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <atomic>
#include <cstring>

namespace {
using namespace audiosplit;
using Driver = AudioServerPlugInDriverRef;
using Address = AudioObjectPropertyAddress;
using ID = AudioObjectID;
using Client = const AudioServerPlugInClientInfo*;
using Cycle = const AudioServerPlugInIOCycleInfo*;
constexpr ID plugin = kAudioObjectPlugInObject, box = 2, device = 3, stream = 4, volume = 5, mute = 6;
constexpr UInt32 period = 512;
constexpr UInt32 global = kAudioObjectPropertyScopeGlobal;
constexpr UInt32 output = kAudioObjectPropertyScopeOutput;
constexpr AudioStreamBasicDescription format = {
    kOutputRate, kAudioFormatLinearPCM, kAudioFormatFlagsNativeFloatPacked, 8, 1, 8, 2, 32, 0
};
constexpr AudioValueRange rates{kOutputRate, kOutputRate};
AudioServerPlugInHostRef host;
std::atomic<ULONG> refs{1};
std::atomic<UInt32> clients{0}, muted{0}, active{1};
std::atomic<float> level{0.5f};
std::atomic<UInt64> origin{0}, lease{0};
double ticksPerFrame;
CFStringRef boxUID, deviceUID;

void changed(ID id, UInt32 selector, UInt32 second = 0) {
    Address addresses[] = {{selector, global, 0}, {second, global, 0}};
    host->PropertiesChanged(host, id, second ? 2 : 1, addresses);
}

void publish() {
    changed(plugin, kAudioPlugInPropertyDeviceList, kAudioObjectPropertyOwnedObjects);
    changed(box, kAudioBoxPropertyAcquired, kAudioBoxPropertyDeviceList);
}

// The app renews once per second. A crash must not leave a silent default device.
void acquire(bool on) {
    UInt64 token = on ? mach_absolute_time() : 0;
    if ((lease.exchange(token) != 0) != on) publish();
    if (on) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC),
                       dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            UInt64 expected = token;
            if (lease.compare_exchange_strong(expected, 0)) publish();
        });
    }
}

// A single property table serves HasProperty, size queries and reads.
struct Result {
    UInt32 capacity;
    UInt32* size;
    void* data;

    template<class T> OSStatus value(T v) const {
        *size = sizeof(v);
        if (!data) return noErr;
        if (capacity < sizeof(v)) return kAudioHardwareBadPropertySizeError;
        std::memcpy(data, &v, sizeof(v));
        return noErr;
    }
    OSStatus number(UInt32 v) const { return value(v); }
    OSStatus string(CFStringRef s) const {
        auto status = value(s);
        if (data && !status) CFRetain(s);
        return status;
    }
    OSStatus list(const ID* items = nullptr, UInt32 count = 0) const {
        if (data) count = std::min<UInt32>(count, capacity / sizeof(ID));
        *size = count * sizeof(ID);
        if (data && count) std::memcpy(data, items, *size);
        return noErr;
    }
};

OSStatus read(ID id, const Address* a, UInt32 qs, const void* q, Result r) {
    if (id < plugin || id > mute) return kAudioHardwareBadObjectError;
    const bool online = lease.load() != 0;
    constexpr ID objects[] = {box, device, stream, volume, mute};
    constexpr UInt32 classes[] = {0, kAudioPlugInClassID, kAudioBoxClassID, kAudioDeviceClassID,
        kAudioStreamClassID, kAudioVolumeControlClassID, kAudioMuteControlClassID};
    const bool hasOutput = a->mScope == global || a->mScope == output;
    const auto key = a->mSelector;
    switch (key) {
        case kAudioObjectPropertyBaseClass:
            return r.number(id == volume ? kAudioLevelControlClassID :
                            id == mute ? kAudioBooleanControlClassID : kAudioObjectClassID);
        case kAudioObjectPropertyClass: return r.number(classes[id]);
        case kAudioObjectPropertyOwner: return r.number(id == plugin ? 0 : id <= device ? plugin : device);
        case kAudioObjectPropertyManufacturer: return r.string(CFSTR("AudioSplit"));
        case kAudioObjectPropertyName:
            return r.string(id == volume ? CFSTR("Volume") : id == mute ? CFSTR("Mute") :
                            id == stream ? CFSTR("Stereo") : CFSTR("AudioSplit 双音响"));
        case kAudioObjectPropertyOwnedObjects:
            if (id == plugin) return r.list(objects, online ? 2 : 1);
            if (id == device && hasOutput) return r.list(objects + 2, 3);
            return r.list();
    }

    if (id == plugin) {
        switch (key) {
            case kAudioPlugInPropertyBundleID: return r.string(CFSTR("com.audiosplit.dual.driver"));
            case kAudioPlugInPropertyResourceBundle: return r.string(CFSTR(""));
            case kAudioPlugInPropertyBoxList: return r.list(objects, 1);
            case kAudioPlugInPropertyDeviceList: return r.list(objects + 1, online);
            case kAudioPlugInPropertyClockDeviceList: return r.list();
            case kAudioPlugInPropertyTranslateUIDToBox:
            case kAudioPlugInPropertyTranslateUIDToDevice: {
                CFStringRef uid = q && qs == sizeof(CFStringRef) ? *static_cast<const CFStringRef*>(q) : nullptr;
                const bool isBox = key == kAudioPlugInPropertyTranslateUIDToBox;
                if (!uid || !CFEqual(uid, isBox ? boxUID : deviceUID)) return r.number(0);
                return r.number(isBox ? box : online ? device : 0);
            }
        }
    } else if (id == box) {
        switch (key) {
            case kAudioBoxPropertyBoxUID: return r.string(boxUID);
            case kAudioObjectPropertyModelName: return r.string(CFSTR("AudioSplit"));
            case kAudioObjectPropertySerialNumber: return r.string(CFSTR("1"));
            case kAudioObjectPropertyFirmwareVersion: return r.string(CFSTR("1.0"));
            case kAudioBoxPropertyTransportType: return r.number(kAudioDeviceTransportTypeVirtual);
            case kAudioBoxPropertyHasAudio: return r.number(1);
            case kAudioObjectPropertyIdentify:
            case kAudioBoxPropertyHasVideo:
            case kAudioBoxPropertyHasMIDI:
            case kAudioBoxPropertyIsProtected:
            case kAudioBoxPropertyAcquisitionFailed: return r.number(0);
            case kAudioBoxPropertyAcquired: return r.number(online);
            case kAudioBoxPropertyDeviceList: return r.list(objects + 1, online);
            case kAudioBoxPropertyClockDeviceList: return r.list();
        }
    } else if (id == device) {
        switch (key) {
            case kAudioDevicePropertyDeviceUID: return r.string(deviceUID);
            case kAudioDevicePropertyModelUID: return r.string(CFSTR("com.audiosplit.dual.stereo"));
            case kAudioDevicePropertyTransportType: return r.number(kAudioDeviceTransportTypeVirtual);
            case kAudioDevicePropertyRelatedDevices: return r.list(objects + 1, 1);
            case kAudioDevicePropertyDeviceIsAlive: return r.number(online);
            case kAudioDevicePropertyDeviceIsRunning: return r.number(clients.load() != 0);
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: return r.number(hasOutput);
            case kAudioDevicePropertyClockDomain:
            case kAudioDevicePropertyIsHidden:
            case kAudioDevicePropertyLatency:
            case kAudioDevicePropertySafetyOffset: return r.number(0);
            case kAudioDevicePropertyStreams: return r.list(objects + 2, hasOutput);
            case kAudioObjectPropertyControlList: return r.list(objects + 3, hasOutput ? 2 : 0);
            case kAudioDevicePropertyNominalSampleRate: return r.value(kOutputRate);
            case kAudioDevicePropertyAvailableNominalSampleRates: return r.value(rates);
            case kAudioDevicePropertyZeroTimeStampPeriod: return r.number(period);
            case kAudioDevicePropertyPreferredChannelsForStereo: {
                constexpr UInt32 channels[] = {1, 2};
                if (hasOutput) return r.list(channels, 2);
                break;
            }
        }
    } else if (id == stream) {
        switch (key) {
            case kAudioStreamPropertyIsActive: return r.number(active.load());
            case kAudioStreamPropertyDirection:
            case kAudioStreamPropertyLatency: return r.number(0);
            case kAudioStreamPropertyTerminalType: return r.number(kAudioStreamTerminalTypeSpeaker);
            case kAudioStreamPropertyStartingChannel: return r.number(1);
            case kAudioStreamPropertyVirtualFormat:
            case kAudioStreamPropertyPhysicalFormat: return r.value(format);
            case kAudioStreamPropertyAvailableVirtualFormats:
            case kAudioStreamPropertyAvailablePhysicalFormats:
                return r.value(AudioStreamRangedDescription{format, rates});
        }
    } else {
        if (key == kAudioControlPropertyScope) return r.number(output);
        if (key == kAudioControlPropertyElement) return r.number(kAudioObjectPropertyElementMain);
        if (id == mute && key == kAudioBooleanControlPropertyValue) return r.number(muted.load());
        if (id == volume) {
            switch (key) {
                case kAudioLevelControlPropertyScalarValue: return r.value(level.load());
                case kAudioLevelControlPropertyDecibelValue: return r.value(float(volumeToDb(level.load())));
                case kAudioLevelControlPropertyDecibelRange: return r.value(AudioValueRange{-60, 0});
                case kAudioLevelControlPropertyConvertScalarToDecibels:
                case kAudioLevelControlPropertyConvertDecibelsToScalar: {
                    float x = 0;
                    if (r.data && r.capacity >= sizeof(x)) std::memcpy(&x, r.data, sizeof(x));
                    return r.value(key == kAudioLevelControlPropertyConvertScalarToDecibels ?
                                   float(volumeToDb(x)) : dbToVolume(x));
                }
            }
        }
    }
    return kAudioHardwareUnknownPropertyError;
}

Boolean has(Driver, ID id, pid_t, const Address* a) {
    UInt32 size;
    return read(id, a, 0, nullptr, {0, &size, nullptr}) == noErr;
}

OSStatus writable(Driver d, ID id, pid_t pid, const Address* a, Boolean* result) {
    if (!has(d, id, pid, a)) return kAudioHardwareUnknownPropertyError;
    const auto key = a->mSelector;
    *result = (id == box && key == kAudioBoxPropertyAcquired) ||
              (id == volume && (key == kAudioLevelControlPropertyScalarValue ||
                                key == kAudioLevelControlPropertyDecibelValue)) ||
              (id == mute && key == kAudioBooleanControlPropertyValue) ||
              (id == stream && key == kAudioStreamPropertyIsActive);
    return noErr;
}

OSStatus set(Driver d, ID id, pid_t pid, const Address* a, UInt32, const void*, UInt32 n, const void* data) {
    Boolean allowed = false;
    if (writable(d, id, pid, a, &allowed) || !allowed) return kAudioHardwareIllegalOperationError;
    if (n != 4 || !data) return kAudioHardwareBadPropertySizeError;
    if (id == volume) {
        float v;
        std::memcpy(&v, data, sizeof(v));
        if (!std::isfinite(v)) return kAudioHardwareIllegalOperationError;
        v = a->mSelector == kAudioLevelControlPropertyScalarValue ?
            std::clamp(v, 0.0f, 1.0f) : dbToVolume(v);
        if (level.exchange(v) != v)
            changed(volume, kAudioLevelControlPropertyScalarValue, kAudioLevelControlPropertyDecibelValue);
    } else {
        UInt32 v;
        std::memcpy(&v, data, sizeof(v));
        v = v != 0;
        if (id == box) acquire(v);
        else if ((id == mute ? muted : active).exchange(v) != v) changed(id, a->mSelector);
    }
    return noErr;
}

OSStatus initialize(Driver, AudioServerPlugInHostRef h) {
    host = h;
    mach_timebase_info_data_t tb{};
    mach_timebase_info(&tb);
    ticksPerFrame = 1e9 * tb.denom / tb.numer / kOutputRate;
    boxUID = CFStringCreateWithCString(nullptr, kBoxUID, kCFStringEncodingUTF8);
    deviceUID = CFStringCreateWithCString(nullptr, kOutputUID, kCFStringEncodingUTF8);
    return noErr;
}

OSStatus clockTime(Driver, ID, UInt32, Float64* sample, UInt64* time, UInt64* seed) {
    const UInt64 start = origin.load();
    const UInt64 elapsed = mach_absolute_time() - start;
    *sample = std::floor(elapsed / (period * ticksPerFrame)) * period;
    *time = start + UInt64(*sample * ticksPerFrame);
    *seed = 1;
    return noErr;
}

HRESULT query(void* driver, REFIID iid, LPVOID* result) {
    if (!result) return E_POINTER;
    *result = nullptr;
    CFUUIDRef uuid = CFUUIDCreateFromUUIDBytes(nullptr, iid);
    const bool supported = CFEqual(uuid, IUnknownUUID) || CFEqual(uuid, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(uuid);
    if (!supported) return E_NOINTERFACE;
    ++refs;
    *result = driver;
    return S_OK;
}

OSStatus client(Driver, ID, Client) { return noErr; }
OSStatus configuration(Driver, ID, UInt64, void*) { return noErr; }
OSStatus boundary(Driver, ID, UInt32, UInt32, UInt32, Cycle) { return noErr; }
AudioServerPlugInDriverInterface table = {
    nullptr, query,
    [](void*) -> ULONG { return ++refs; },
    [](void*) -> ULONG { return --refs; },
    initialize,
    [](Driver, CFDictionaryRef, Client, ID*) -> OSStatus { return kAudioHardwareUnsupportedOperationError; },
    [](Driver, ID) -> OSStatus { return kAudioHardwareUnsupportedOperationError; },
    client, client, configuration, configuration, has, writable,
    [](Driver, ID id, pid_t, const Address* a, UInt32 qs, const void* q, UInt32* size) {
        return read(id, a, qs, q, {0, size, nullptr});
    },
    [](Driver, ID id, pid_t, const Address* a, UInt32 qs, const void* q, UInt32 cap, UInt32* size, void* data) {
        return read(id, a, qs, q, {cap, size, data});
    },
    set,
    [](Driver, ID, UInt32) -> OSStatus {
        if (clients.fetch_add(1) == 0) origin = mach_absolute_time();
        return noErr;
    },
    [](Driver, ID, UInt32) -> OSStatus {
        if (clients.load()) --clients;
        return noErr;
    },
    clockTime,
    [](Driver, ID, UInt32, UInt32 op, Boolean* will, Boolean* inPlace) -> OSStatus {
        *will = op == kAudioServerPlugInIOOperationWriteMix;
        *inPlace = true;
        return noErr;
    },
    boundary,
    [](Driver, ID, ID, UInt32, UInt32, UInt32, Cycle, void*, void*) -> OSStatus { return noErr; },
    boundary
};
auto* interface = &table;
} // namespace

extern "C" void* AudioSplitFactory(CFAllocatorRef, CFUUIDRef type) {
    return CFEqual(type, kAudioServerPlugInTypeUUID) ? &interface : nullptr;
}
