#include "../core/app_controller.h"
#include "../core/measurement_grid.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <iostream>
#include <unistd.h>

using namespace audiosplit;
struct TestBackend : AudioBackend {
    bool running = true;
    bool isRunning() const override { return running; }
    std::vector<AudioDeviceInfo> listOutputDevices() override {
        AudioDeviceInfo a, b;
        a.uid = "a";
        b.uid = "b";
        return {a, b};
    }
    void stop() override { running = false; }
    bool start(const std::string&, const std::string&, DSPEngine*, std::string&) override {
        running = true;
        return true;
    }
    EngineTelemetry getTelemetry(const DSPEngine*) const override { return {}; }
    void setDevicesChangedCallback(std::function<void()>) override {}
};

int main() {
    // Both speakers and both polarity passes need the same low-frequency
    // prefix. Skipping 44/85 Hz used to leave desktop EQ centers unmeasured.
    const auto grid = measurementGrid(48000);
    for (const auto& sweep : {grid.main, grid.sub, grid.combined}) {
        assert(std::is_sorted(sweep.begin(), sweep.end()));
        assert(std::adjacent_find(sweep.begin(), sweep.end()) == sweep.end());
        assert(sweep.size() >= grid.combined.size());
        assert(std::equal(grid.combined.begin(), grid.combined.end(), sweep.begin()));
        for (double hz : {44., 65., 85., 95., 280.})
            assert(std::find(sweep.begin(), sweep.end(), hz) != sweep.end());
    }
    assert(grid.main.back() == 12000);
    assert(measurementGrid(16000).main.back() < 7200);
    char path[] = "/tmp/audiosplit-calibration-XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    const auto initial = PresetStore::createDefaultState();
    assert(PresetStore::saveToFile(path, initial));
    AppController c(std::make_unique<TestBackend>(), path);
    assert(c.canMeasure());
    c.setMasterGainDb(-14.0);
    const auto size = c.listPresetSummaries().size();
    const std::string settings = R"("masterGainDb":0,"deviceUids":["a","b"],"linkedFreqHz":95,
        "channels":[{"id":"ch_a","delayMs":19.8,"hpf":{"freqHz":95}},
                    {"id":"ch_b","delayMs":0,"phaseInvert":true,"lpf":{"freqHz":95}}]})";
    const auto apply = [&](const std::string& mode, std::string name, std::string id = "") {
        return c.confirmCalibration(mode, "{\"name\":\"" + name + "\",\"id\":\"" + id + "\"," + settings);
    };
    // Multiple saves from the same measurement must not switch the live preset.
    {
        AppState stored;
        assert(PresetStore::loadFromFile(path, stored));
        const auto live = stored.config;
        assert(apply("saveCalibrationOnly", "测麦 · 人声增强").empty());
        const auto savedId = c.listPresetSummaries().back().first;
        assert(apply("saveCalibrationOnly", "测麦 · 低音增强").empty());
        const auto bassId = c.listPresetSummaries().back().first;
        assert(savedId != bassId);
        assert(apply("overwriteCalibrationOnly", "书房人声", savedId).empty());
        assert(PresetStore::loadFromFile(path, stored));
        assert(stored.presets.size() == size + 3 && stored.presets[size].name == "书房人声");
        assert(!stored.presets.back().builtin && stored.presets.back().name == "测麦 · 人声增强（覆盖前）");
        c.handleUIMessage("deletePreset", "{\"id\":\"" + stored.presets.back().id + "\"}");
        assert(stored.presets[size].recallDelay && stored.presets[size].channels[0].delayMs == 19.8);
        assert(stored.activePresetId == initial.activePresetId && c.activePresetId() == initial.activePresetId);
        assert(stored.config.channels[0].delayMs == live.channels[0].delayMs);
        assert(stored.config.masterGainDb == live.masterGainDb);
        c.handleUIMessage("deletePreset", "{\"id\":\"" + savedId + "\"}");
        c.handleUIMessage("deletePreset", "{\"id\":\"" + bassId + "\"}");
    }
    assert(!apply("saveCalibration","  ").empty());
    assert(!apply("overwriteCalibration","新名字","missing").empty());
    assert(apply("applyCalibration","").empty());
    assert(c.activePresetId() == initial.activePresetId);
    assert(c.listPresetSummaries().size() == size);
    assert(c.masterGainDb() == -14.0);
    assert(apply("saveCalibration","书桌测麦").empty());
    const auto id = c.activePresetId();
    assert(id != initial.activePresetId);
    assert(c.listPresetSummaries().size() == size + 1);
    assert(!apply("saveCalibration","书桌测麦").empty());
    c.applyPresetById(initial.activePresetId);
    assert(apply("overwriteCalibration","书桌 · 夜间",id).empty());
    assert(c.activePresetId() == id);
    assert(c.listPresetSummaries().size() == size + 2);
    AppState state;
    assert(PresetStore::loadFromFile(path, state));
    assert(state.presets[size].name == "书桌 · 夜间" && state.presets[size].recallDelay);
    assert(state.presets.front().name == initial.presets.front().name);
    assert(state.config.channels[0].delayMs == 19.8);
    assert(state.config.masterGainDb == -14.0 && state.config.channels[1].phaseInvert);
    assert(apply("overwriteCalibration","桌面新版",initial.activePresetId).empty());
    assert(PresetStore::loadFromFile(path, state));
    assert(state.presets.front().builtin && state.presets.front().name == "桌面新版");
    c.handleUIMessage("updateConfig", R"({"channels":[{"delayMs":0},{"delayMs":6.1}]})");
    AppController reopened(std::make_unique<TestBackend>(), path);
    reopened.applyPresetById(initial.presets[1].id);
    assert(PresetStore::loadFromFile(path, state));
    assert(state.config.channels[1].delayMs == 6.1);
    reopened.applyPresetById(id);
    assert(PresetStore::loadFromFile(path, state));
    assert(state.config.channels[0].delayMs == 19.8 && state.config.channels[1].delayMs == 0);
    reopened.handleUIMessage("savePreset", "{\"overwriteCurrent\":true,\"name\":\"书房\",\"id\":\"" + id + "\"}");
    assert(PresetStore::loadFromFile(path, state));
    assert(state.presets[size].name == "书房" && state.presets[size].recallDelay);
    assert(state.presets.back().name == "书桌 · 夜间（覆盖前）");
    const auto batch = [&](std::string second) {
        const std::string json = R"({"deviceUids":["a","b"],"presets":[{"name":"哈曼",)" + settings
            + R"(,{"name":")" + second + R"(",)" + settings + "]}";
        return reopened.confirmCalibration("saveCalibrationBatch", json);
    };
    const auto before = reopened.listPresetSummaries();
    assert(!batch("书房").empty() && !batch("哈曼").empty());
    assert(reopened.listPresetSummaries() == before);
    assert(batch("高音增强").empty());
    assert(PresetStore::loadFromFile(path, state));
    assert(state.presets.size() == before.size() + 2);
    assert(state.presets.back().recallDelay && !state.presets.back().builtin);
    assert(state.presets.back().id != state.presets[before.size()].id);
    assert(state.activePresetId == id && state.config.masterGainDb == -14);
    reopened.handleUIMessage("setDevices", R"({"deviceUids":["a","a"]})");
    assert(!reopened.canMeasure());
    assert(!reopened.confirmCalibration("applyCalibration", "{" + settings).empty());

    // A regular file cannot contain a state directory. A failed save must not activate the preset.
    AppController blocked(std::make_unique<TestBackend>(), std::string(path) + "/state.json");
    const auto original = blocked.listPresetSummaries();
    assert(!blocked.confirmCalibration("saveCalibration", "{\"name\":\"拒绝写入\"," + settings).empty());
    assert(blocked.listPresetSummaries() == original && blocked.activePresetId() == initial.activePresetId);
    c.stopEngine();
    assert(!c.canMeasure());
    assert(!apply("saveCalibration","已停止").empty());
    std::remove(path);
    std::cout << "Calibration apply, save, overwrite, rename and persistence passed.\n";
}
