#include "../platform/macos/driver/output.h"
#include <CoreAudio/AudioServerPlugIn.h>
#include <cassert>
#include <cstdio>
#include <unistd.h>

extern "C" void* AudioSplitFactory(CFAllocatorRef, CFUUIDRef);
using Driver = AudioServerPlugInDriverRef;
using ID = AudioObjectID;
using Address = AudioObjectPropertyAddress;
Driver driver;
int changes = 0;

template<class T> T readProperty(ID object, UInt32 key, T initial = {}) {
    Address a{key, kAudioObjectPropertyScopeGlobal, 0};
    UInt32 size;
    assert((*driver)->HasProperty(driver, object, 1, &a));
    assert(!(*driver)->GetPropertyDataSize(driver, object, 1, &a, 0, nullptr, &size));
    assert(size == sizeof(T));
    assert(!(*driver)->GetPropertyData(driver, object, 1, &a, 0, nullptr, size, &size, &initial));
    return initial;
}

template<class T> void writeProperty(ID object, UInt32 key, T value) {
    Address a{key, kAudioObjectPropertyScopeGlobal, 0};
    assert(!(*driver)->SetPropertyData(driver, object, 1, &a, 0, nullptr, sizeof(T), &value));
}

int main() {
    AudioServerPlugInHostInterface host{};
    host.PropertiesChanged = [](AudioServerPlugInHostRef, ID, UInt32, const Address*) -> OSStatus {
        ++changes;
        return noErr;
    };
    driver = static_cast<Driver>(AudioSplitFactory(nullptr, kAudioServerPlugInTypeUUID));
    assert(driver && !(*driver)->Initialize(driver, &host));
    auto box = readProperty<ID>(1, kAudioPlugInPropertyBoxList);
    assert(!readProperty<UInt32>(box, kAudioBoxPropertyAcquired));
    writeProperty(box, kAudioBoxPropertyAcquired, 1u);
    assert(changes == 2);
    auto device = readProperty<ID>(1, kAudioPlugInPropertyDeviceList);
    auto stream = readProperty<ID>(device, kAudioDevicePropertyStreams);
    auto desc = readProperty<AudioStreamBasicDescription>(stream, kAudioStreamPropertyVirtualFormat);
    assert(desc.mChannelsPerFrame == 2 && desc.mSampleRate == 48000);
    struct Controls { ID volume, mute; };
    auto c = readProperty<Controls>(device, kAudioObjectPropertyControlList);
    writeProperty(c.volume, kAudioLevelControlPropertyScalarValue, 0.45f);
    float db = readProperty<float>(c.volume, kAudioLevelControlPropertyDecibelValue);
    assert(std::abs(db + 10.404f) < 0.01f);
    assert(std::abs(readProperty<float>(c.volume, kAudioLevelControlPropertyConvertDecibelsToScalar, db) - 0.45f) < 0.0001f);
    writeProperty(c.mute, kAudioBooleanControlPropertyValue, 1u);
    assert(readProperty<UInt32>(c.mute, kAudioBooleanControlPropertyValue));
    assert(readProperty<float>(c.volume, kAudioLevelControlPropertyScalarValue) == 0.45f);
    assert(!(*driver)->StartIO(driver, device, 1));
    Float64 s1, s2;
    UInt64 t1, t2, seed;
    (*driver)->GetZeroTimeStamp(driver, device, 1, &s1, &t1, &seed);
    usleep(25000);
    (*driver)->GetZeroTimeStamp(driver, device, 1, &s2, &t2, &seed);
    assert(s2 > s1 && t2 > t1 && std::fmod(s2 - s1, 512) == 0);
    assert(!(*driver)->StopIO(driver, device, 1));
    writeProperty(box, kAudioBoxPropertyAcquired, 0u);
    Address list{kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, 0};
    UInt32 size;
    assert(!(*driver)->GetPropertyDataSize(driver, 1, 1, &list, 0, nullptr, &size) && !size);
    puts("HAL publication, stereo format, volume, mute, clock and removal passed.");
}
