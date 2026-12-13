#import "room_calibrator.h"

#import <AVFoundation/AVFoundation.h>
#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>

#include "../../core/preset_store.h"
#include "../../core/measurement_grid.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace audiosplit {

namespace {

constexpr double kTwoPi = 2.0 * 3.14159265358979323846;

struct MicCapture {
    std::mutex mtx;
    std::vector<float> samples;
    double sampleRate = 48000.0;
    std::atomic<bool> recording{false};

    void clear() {
        std::lock_guard<std::mutex> lock(mtx);
        samples.clear();
    }

    std::vector<float> snapshot() {
        std::lock_guard<std::mutex> lock(mtx);
        return samples;
    }
};

// Direct Core Audio HAL input IOProc on Default Input Device (BuiltInMicrophoneDevice).
// Never creates a CADefaultDeviceAggregate and never touches output devices or changes their buffer sizes!
OSStatus micInputIOProc(AudioObjectID /*inDevice*/,
                        const AudioTimeStamp* /*inNow*/,
                        const AudioBufferList* inInputData,
                        const AudioTimeStamp* /*inInputTime*/,
                        AudioBufferList* /*outOutputData*/,
                        const AudioTimeStamp* /*inOutputTime*/,
                        void* inClientData) {
    auto* cap = static_cast<MicCapture*>(inClientData);
    if (!cap || !cap->recording.load(std::memory_order_acquire) || !inInputData || inInputData->mNumberBuffers == 0) {
        return noErr;
    }
    const AudioBuffer& buf = inInputData->mBuffers[0];
    if (!buf.mData || buf.mNumberChannels == 0 || buf.mDataByteSize == 0) return noErr;
    const auto* src = static_cast<const float*>(buf.mData);
    const UInt32 ch = buf.mNumberChannels;
    const size_t frames = buf.mDataByteSize / (sizeof(float) * ch);

    std::lock_guard<std::mutex> lock(cap->mtx);
    if (ch == 1) {
        cap->samples.insert(cap->samples.end(), src, src + frames);
    } else {
        cap->samples.reserve(cap->samples.size() + frames);
        for (size_t i = 0; i < frames; ++i) {
            cap->samples.push_back(src[i * ch]);
        }
    }
    return noErr;
}

// Hann-windowed synchronous I/Q lock-in detector at exact frequency freqHz (rejects room noise & harmonics).
double measureFreqDb(const std::vector<float>& buf, double sr, double freqHz, size_t skipSamples) {
    if (buf.size() <= skipSamples + 64) return -90.0;
    const size_t n = buf.size() - skipSamples;
    double sumCos = 0.0;
    double sumSin = 0.0;
    double winSum = 0.0;
    const double w = kTwoPi * freqHz / sr;

    for (size_t i = 0; i < n; ++i) {
        const double win = 0.5 * (1.0 - std::cos(kTwoPi * static_cast<double>(i) / static_cast<double>(n - 1)));
        const double x = static_cast<double>(buf[skipSamples + i]) * win;
        const double angle = w * static_cast<double>(i);
        sumCos += x * std::cos(angle);
        sumSin += x * std::sin(angle);
        winSum += win;
    }
    if (winSum <= 1e-9) return -90.0;
    const double amp = 2.0 * std::hypot(sumCos, sumSin) / winSum;
    if (amp <= 1e-7) return -90.0;
    return 20.0 * std::log10(amp);
}

// Matched-filter cross-correlation with first-arrival detection (ignores later room/desk reflection echoes!).
size_t findPeakIndex(const std::vector<float>& signal,
                     const std::vector<float>& refChirp,
                     size_t startIdx,
                     size_t endIdx,
                     double& outPeakVal) {
    outPeakVal = 0.0;
    if (signal.size() <= refChirp.size() || startIdx >= endIdx) return startIdx;
    const size_t maxIdx = std::min(endIdx, signal.size() - refChirp.size());
    if (startIdx >= maxIdx) return startIdx;
    const size_t len = maxIdx - startIdx;
    std::vector<double> env(len, 0.0);
    double globalMax = 0.0;
    size_t globalBest = 0;

    for (size_t k = 0; k < len; ++k) {
        const size_t i = startIdx + k;
        double corr = 0.0;
        for (size_t j = 0; j < refChirp.size(); ++j) {
            corr += static_cast<double>(signal[i + j]) * static_cast<double>(refChirp[j]);
        }
        const double ac = std::abs(corr);
        env[k] = ac;
        if (ac > globalMax) {
            globalMax = ac;
            globalBest = k;
        }
    }

    if (globalMax <= 1e-6) {
        outPeakVal = 0.0;
        return startIdx;
    }

    // First-arrival rule: find the earliest strong peak >= 55% of global max (the direct wave always arrives before room echoes).
    const double thresh = globalMax * 0.55;
    size_t firstCross = globalBest;
    for (size_t k = 0; k < len; ++k) {
        if (env[k] >= thresh) {
            firstCross = k;
            break;
        }
    }
    // Refine to local maximum within +4 ms (192 samples) of first crossing
    const size_t refineEnd = std::min(len, firstCross + 192);
    size_t bestLocal = firstCross;
    double bestLocalVal = env[firstCross];
    for (size_t k = firstCross; k < refineEnd; ++k) {
        if (env[k] > bestLocalVal) {
            bestLocalVal = env[k];
            bestLocal = k;
        }
    }

    outPeakVal = bestLocalVal;
    return startIdx + bestLocal;
}

std::string fmtVal(double v) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2) << v;
    return oss.str();
}

std::string makeStatusJson(bool running, int percent, const std::string& msg, bool done, bool ok, double recA = -1.0, double recB = -1.0, const std::string& measurement = "") {
    std::ostringstream oss;
    oss << "{\"running\":" << (running ? "true" : "false")
        << ",\"percent\":" << percent
        << ",\"message\":\"" << PresetStore::escapeJsonString(msg) << "\""
        << ",\"done\":" << (done ? "true" : "false")
        << ",\"ok\":" << (ok ? "true" : "false");
    if (!measurement.empty()) oss << ",\"measurement\":" << measurement;
    if (recA >= 0.0 && recB >= 0.0) {
        oss << ",\"recommendedDelayA\":" << fmtVal(recA)
            << ",\"recommendedDelayB\":" << fmtVal(recB);
    }
    oss << "}";
    return oss.str();
}

std::atomic<bool> gMeasuring{false};

} // namespace

void runMacOSRoomMeasurement(DSPEngine* engine,
                             const std::string& outputJsonPath,
                             std::array<std::string, 2> devices,
                             bool quickDelayOnly,
                             std::function<void(const std::string& statusJson)> progressCb) {
    if (!engine) {
        if (progressCb) progressCb(makeStatusJson(false, 0, "DSP 引擎未就绪", true, false));
        return;
    }
    if (gMeasuring.exchange(true)) {
        return;
    }

    auto emit = [progressCb](bool running, int pct, const std::string& msg, bool done = false, bool ok = true, double recA = -1.0, double recB = -1.0, const std::string& measurement = "") {
        if (progressCb) progressCb(makeStatusJson(running, pct, msg, done, ok, recA, recB, measurement));
    };

    emit(true, 5, quickDelayOnly ? "正在准备快速测量延迟…" : "正在请求麦克风权限...");

    NSString* nsOutputPath = [NSString stringWithUTF8String:outputJsonPath.c_str()];

    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL granted) {
        if (!granted) {
            gMeasuring.store(false);
            emit(false, 0, "未获得麦克风权限，请在「系统设置 → 隐私与安全性 → 麦克风」中允许 AudioSplit。", true, false);
            return;
        }

        std::string safeOutputPath = nsOutputPath ? std::string([nsOutputPath UTF8String]) : "";
        std::thread([engine, safeOutputPath, devices, quickDelayOnly, emit]() {
            @autoreleasepool {
                // Open Default Input Device directly via Core Audio HAL (zero interference with output devices!)
                AudioObjectID micDev = kAudioObjectUnknown;
                {
                    AudioObjectPropertyAddress addr = {
                        kAudioHardwarePropertyDefaultInputDevice,
                        kAudioObjectPropertyScopeGlobal,
                        kAudioObjectPropertyElementMain
                    };
                    UInt32 sz = sizeof(micDev);
                    AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &sz, &micDev);
                }
                if (micDev == kAudioObjectUnknown) {
                    gMeasuring.store(false);
                    emit(false, 0, "未找到可用麦克风设备", true, false);
                    return;
                }

                Float64 micSr = 48000.0;
                {
                    AudioObjectPropertyAddress srAddr = {
                        kAudioDevicePropertyNominalSampleRate,
                        kAudioObjectPropertyScopeGlobal,
                        kAudioObjectPropertyElementMain
                    };
                    UInt32 sz = sizeof(micSr);
                    AudioObjectGetPropertyData(micDev, &srAddr, 0, nullptr, &sz, &micSr);
                    if (micSr <= 0) micSr = 48000.0;
                }

                auto capture = std::make_shared<MicCapture>();
                capture->sampleRate = micSr;

                AudioDeviceIOProcID micProcID = nullptr;
                if (AudioDeviceCreateIOProcID(micDev, micInputIOProc, capture.get(), &micProcID) != noErr || !micProcID) {
                    gMeasuring.store(false);
                    emit(false, 0, "无法注册麦克风输入回调", true, false);
                    return;
                }
                if (AudioDeviceStart(micDev, micProcID) != noErr) {
                    AudioDeviceDestroyIOProcID(micDev, micProcID);
                    gMeasuring.store(false);
                    emit(false, 0, "无法启动麦克风输入流", true, false);
                    return;
                }

                auto& cal = engine->calibration();
                auto cleanup = [&]() {
                    cal.mode.store(0, std::memory_order_release);
                    cal.targetMask.store(0, std::memory_order_relaxed);
                    cal.delayMsA.store(0.0f, std::memory_order_relaxed);
                    cal.delayMsB.store(0.0f, std::memory_order_relaxed);
                    cal.invertB.store(false, std::memory_order_relaxed);
                    capture->recording.store(false, std::memory_order_release);
                    AudioDeviceStop(micDev, micProcID);
                    AudioDeviceDestroyIOProcID(micDev, micProcID);
                    gMeasuring.store(false);
                };

                // Build reference chirp matching DSPEngine (50ms, 180->1400 Hz — penetrates under-desk placement cleanly!)
                const size_t chirpLen = static_cast<size_t>(0.050 * micSr);
                std::vector<float> refChirp(chirpLen);
                for (size_t i = 0; i < chirpLen; ++i) {
                    const double t = static_cast<double>(i) / micSr;
                    const double win = 0.5 * (1.0 - std::cos(kTwoPi * t / 0.050));
                    const double ph = kTwoPi * (180.0 * t + 0.5 * (1400.0 - 180.0) * t * t / 0.050);
                    refChirp[i] = static_cast<float>(std::sin(ph) * win);
                }

                auto validCapture = [micSr](const std::vector<float>& samples, double minSeconds) {
                    return samples.size() >= minSeconds * micSr &&
                        std::all_of(samples.begin(), samples.end(), [](float x) {
                            return std::isfinite(x) && std::abs(x) < 0.999f;
                        });
                };

                // 0. Measure ambient noise floor (350ms)
                emit(true, 8, quickDelayOnly ? "测量延迟脉冲中（约 3 秒，请保持安静）..." : "测量环境底噪，请保持安静（约 22 秒）...");
                cal.mode.store(1, std::memory_order_release);
                cal.targetMask.store(0, std::memory_order_relaxed);
                cal.amplitude.store(0.20f, std::memory_order_relaxed);
                cal.delayMsA.store(0.0f, std::memory_order_relaxed);
                cal.delayMsB.store(0.0f, std::memory_order_relaxed);
                std::this_thread::sleep_for(std::chrono::milliseconds(180));

                double noiseFloorDb = -90.0;
                if (!quickDelayOnly) {
                    capture->clear();
                    capture->recording.store(true, std::memory_order_release);
                    std::this_thread::sleep_for(std::chrono::milliseconds(350));
                    capture->recording.store(false, std::memory_order_release);
                    auto noiseBuf = capture->snapshot();
                    if (!validCapture(noiseBuf, 0.2)) {
                        cleanup();
                        emit(false, 100, "麦克风底噪采集异常，请检查输入设备和电平后重测。", true, false);
                        return;
                    }
                    double noiseEnergy = 0.0;
                    for (float s : noiseBuf) noiseEnergy += static_cast<double>(s) * s;
                    noiseFloorDb = 20.0 * std::log10(std::sqrt(noiseEnergy / noiseBuf.size()) + 1e-7);
                }

                // 1. Measure exact arrival delay (3 chirp pairs: A at t=0, B at t=+500ms)
                emit(true, 18, "测量双通道音箱的精确到达延迟...");
                cal.mode.store(2, std::memory_order_release);
                cal.amplitude.store(0.26f, std::memory_order_relaxed);

                std::vector<double> deltaSamplesMs;
                std::ostringstream dbgLog;
                for (int trial = 0; trial < 3; ++trial) {
                    capture->clear();
                    capture->recording.store(true, std::memory_order_release);
                    std::this_thread::sleep_for(std::chrono::milliseconds(80));
                    cal.chirpSequenceId.fetch_add(1, std::memory_order_acq_rel);
                    std::this_thread::sleep_for(std::chrono::milliseconds(820));
                    capture->recording.store(false, std::memory_order_release);
                    auto rec = capture->snapshot();

                    if (!validCapture(rec, 0.75)) continue;
                    const size_t splitAEnd = std::min(rec.size(), static_cast<size_t>(0.42 * micSr));
                    double peakAVal = 0.0, peakBVal = 0.0;
                    size_t idxA = findPeakIndex(rec, refChirp, 0, splitAEnd, peakAVal);
                    size_t bWinStart = (idxA + static_cast<size_t>(0.34 * micSr) < rec.size())
                        ? (idxA + static_cast<size_t>(0.34 * micSr))
                        : splitAEnd;
                    size_t bWinEnd = std::min(rec.size(), idxA + static_cast<size_t>(0.68 * micSr));
                    size_t idxB = findPeakIndex(rec, refChirp, bWinStart, bWinEnd, peakBVal);

                    if (peakAVal > 0.01 && peakBVal > 0.01) {
                        double diffMs = (static_cast<double>(idxB) - static_cast<double>(idxA)) / micSr * 1000.0 - 500.0;
                        deltaSamplesMs.push_back(diffMs);
                        dbgLog << "trial" << trial << ": idxA=" << fmtVal(idxA / micSr * 1000.0)
                               << "ms(pk=" << fmtVal(peakAVal) << ") idxB=" << fmtVal(idxB / micSr * 1000.0)
                               << "ms(pk=" << fmtVal(peakBVal) << ") diff=" << fmtVal(diffMs) << "ms\n";
                    }
                }
                {
                    std::string logPath = safeOutputPath;
                    size_t slash = logPath.find_last_of('/');
                    if (slash != std::string::npos) {
                        logPath = logPath.substr(0, slash + 1) + "delay_trials.log";
                        std::ofstream lf(logPath, std::ios::app);
                        lf << "--- run ---\n" << dbgLog.str();
                    }
                }

                double medianDeltaMs = 0.0;
                if (!deltaSamplesMs.empty()) {
                    std::sort(deltaSamplesMs.begin(), deltaSamplesMs.end());
                    medianDeltaMs = deltaSamplesMs[deltaSamplesMs.size() / 2];
                }

                // A missing chirp must never turn into a recommendation to zero both delays.
                const auto consistent = std::count_if(deltaSamplesMs.begin(), deltaSamplesMs.end(),
                    [medianDeltaMs](double x) { return std::abs(x - medianDeltaMs) <= 0.5; });
                if (consistent < 2 || std::abs(medianDeltaMs) > 150) {
                    cleanup();
                    emit(false, 100, "两路脉冲不清晰或延迟不稳定，请检查音箱和麦克风后重测。", true, false);
                    return;
                }
                if (quickDelayOnly) {
                    const float recDelayA = (medianDeltaMs > 0.0) ? static_cast<float>(medianDeltaMs) : 0.0f;
                    const float recDelayB = (medianDeltaMs < 0.0) ? static_cast<float>(-medianDeltaMs) : 0.0f;
                    cleanup();
                    emit(false, 100, "延迟测量完成，等待确认。", true, true, recDelayA, recDelayB);
                    return;
                }

                const auto grid = measurementGrid(micSr);
                const auto& mainFreqs = grid.main;
                const auto& freqs = grid.sub;
                const auto& bassFreqs = grid.combined;
                bool invalidSweep = false;
                auto runSweep = [&](int targetMask, bool invertB, float dA, float dB, const std::vector<double>& fList, int pctStart, int pctEnd, const std::string& label) {
                    std::vector<double> res;
                    res.reserve(fList.size());
                    cal.mode.store(1, std::memory_order_release);
                    cal.targetMask.store(targetMask, std::memory_order_relaxed);
                    cal.invertB.store(invertB, std::memory_order_relaxed);
                    cal.delayMsA.store(dA, std::memory_order_relaxed);
                    cal.delayMsB.store(dB, std::memory_order_relaxed);
                    cal.amplitude.store(0.20f, std::memory_order_relaxed);

                    for (size_t i = 0; i < fList.size(); ++i) {
                        int pct = pctStart + static_cast<int>((pctEnd - pctStart) * static_cast<double>(i) / fList.size());
                        emit(true, pct, label + " (" + std::to_string(static_cast<int>(fList[i])) + " Hz)");
                        cal.freqHz.store(static_cast<float>(fList[i]), std::memory_order_relaxed);
                        std::this_thread::sleep_for(std::chrono::milliseconds(65));

                        capture->clear();
                        capture->recording.store(true, std::memory_order_release);
                        std::this_thread::sleep_for(std::chrono::milliseconds(135));
                        capture->recording.store(false, std::memory_order_release);
                        auto rec = capture->snapshot();
                        if (!validCapture(rec, 0.08)) invalidSweep = true;
                        res.push_back(measureFreqDb(rec, micSr, fList[i], 0));
                    }
                    cal.targetMask.store(0, std::memory_order_relaxed);
                    return res;
                };

                auto respA = runSweep(1, false, 0.0f, 0.0f, mainFreqs, 25, 56, "步骤 2/4：测量通道 A (主音箱) 原始频响");
                auto respB = runSweep(2, false, 0.0f, 0.0f, freqs, 56, 78, "步骤 3/4：测量通道 B (低音炮) 原始频响");

                const float recDelayA = (medianDeltaMs > 0.0) ? static_cast<float>(medianDeltaMs) : 0.0f;
                const float recDelayB = (medianDeltaMs < 0.0) ? static_cast<float>(-medianDeltaMs) : 0.0f;
                auto comb0 = runSweep(3, false, recDelayA, recDelayB, bassFreqs, 78, 89, "步骤 4/4：测量双箱 0° 合声相位");
                auto comb180 = runSweep(3, true, recDelayA, recDelayB, bassFreqs, 89, 98, "步骤 4/4：测量双箱 180° 反相合声");

                cleanup();
                if (invalidSweep) {
                    emit(false, 100, "麦克风采集不完整或出现削波，请检查输入电平后重测。", true, false);
                    return;
                }

                std::ostringstream js;
                js << "{\n";
                js << "  \"deviceUids\": [\"" << PresetStore::escapeJsonString(devices[0])
                   << "\", \"" << PresetStore::escapeJsonString(devices[1]) << "\"],\n";
                js << "  \"micSampleRate\": " << fmtVal(micSr) << ",\n";
                js << "  \"noiseFloorDb\": " << fmtVal(noiseFloorDb) << ",\n";
                js << "  \"deltaMs_B_minus_A\": " << fmtVal(medianDeltaMs) << ",\n";
                js << "  \"recommendedDelayA_ms\": " << fmtVal(recDelayA) << ",\n";
                js << "  \"recommendedDelayB_ms\": " << fmtVal(recDelayB) << ",\n";
                auto writeArr = [&](const char* key, const std::vector<double>& v, bool comma) {
                    js << "  \"" << key << "\": [";
                    for (size_t i = 0; i < v.size(); ++i) {
                        if (i > 0) js << ", ";
                        js << fmtVal(v[i]);
                    }
                    js << "]" << (comma ? "," : "") << "\n";
                };
                writeArr("deltaTrialsMs", deltaSamplesMs, true);
                writeArr("freqsHz", mainFreqs, true);
                writeArr("subFreqsHz", freqs, true);
                writeArr("speakerA_dB", respA, true);
                writeArr("speakerB_dB", respB, true);
                writeArr("bassFreqsHz", bassFreqs, true);
                writeArr("combined0deg_dB", comb0, true);
                writeArr("combined180deg_dB", comb180, false);
                js << "}\n";

                std::ofstream ofs(safeOutputPath, std::ios::trunc);
                ofs << js.str();
                ofs.close();

                if (!ofs.good()) {
                    emit(false, 100, "测量结束但写入报告文件失败：" + safeOutputPath, true, false);
                    return;
                }

                emit(false, 100, "完整测麦完成，等待确认。", true, true, recDelayA, recDelayB, js.str());
            }
        }).detach();
    }];
}

} // namespace audiosplit
