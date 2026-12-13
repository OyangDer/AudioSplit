#pragma once

#include <CoreAudio/CoreAudio.h>
#include <dispatch/dispatch.h>
#include <string>

namespace audiosplit {

// Control-thread owner of the public output. The private tap and hardware IOProcs
// are managed separately. Zero IDs mean no system changes are pending.
class DualOutput {
public:
    ~DualOutput();
    bool open(std::string& error);
    bool select();
    bool selected() const;
    bool sync(double& db, bool& selected);
    bool online() const;
    bool available() const;
    DualOutput() = default;
    DualOutput(const DualOutput&) = delete;
    DualOutput& operator=(const DualOutput&) = delete;
    bool installed() const { return box_ != 0; }

private:
    AudioObjectID box_ = 0;
    AudioObjectID device_ = 0;
    AudioObjectID restore_ = 0;
    AudioDeviceIOProcID clockProc_ = nullptr;
    bool acquired_ = false;
    double lastDb_ = 100; // First sync seeds the virtual device from the saved app gain.
    int lockFd_ = -1;
    dispatch_queue_t queue_ = nullptr;
    dispatch_source_t timer_ = nullptr;
};

} // namespace audiosplit
