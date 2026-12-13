#include "preset_store.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <variant>

namespace audiosplit {

namespace {

// Minimal, zero-dependency, standards-compliant JSON value + recursive descent parser.
struct JsonValue;
using JsonObject = std::map<std::string, JsonValue>;
using JsonArray = std::vector<JsonValue>;

struct JsonValue {
    std::variant<std::nullptr_t, bool, double, std::string, JsonArray, JsonObject> data{nullptr};

    bool isNull() const { return std::holds_alternative<std::nullptr_t>(data); }
    bool isBool() const { return std::holds_alternative<bool>(data); }
    bool isNumber() const { return std::holds_alternative<double>(data); }
    bool isString() const { return std::holds_alternative<std::string>(data); }
    bool isArray() const { return std::holds_alternative<JsonArray>(data); }
    bool isObject() const { return std::holds_alternative<JsonObject>(data); }

    bool asBool(bool def = false) const { return isBool() ? std::get<bool>(data) : def; }
    double asDouble(double def = 0.0) const { return isNumber() ? std::get<double>(data) : def; }
    int asInt(int def = 0) const { return isNumber() ? static_cast<int>(std::llround(std::get<double>(data))) : def; }
    std::string asString(const std::string& def = "") const {
        return isString() ? std::get<std::string>(data) : def;
    }

    const JsonValue* get(const std::string& key) const {
        if (!isObject()) return nullptr;
        const auto& obj = std::get<JsonObject>(data);
        auto it = obj.find(key);
        return (it != obj.end()) ? &it->second : nullptr;
    }
};

class JsonParser {
public:
    explicit JsonParser(const std::string& src) : s_(src) {}

    bool parse(JsonValue& out) {
        skipWs();
        if (!parseValue(out)) return false;
        skipWs();
        return pos_ == s_.size();
    }

private:
    const std::string& s_;
    size_t pos_ = 0;

    void skipWs() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) {
            ++pos_;
        }
    }

    bool match(const char* lit) {
        size_t i = 0;
        while (lit[i] != '\0') {
            if (pos_ + i >= s_.size() || s_[pos_ + i] != lit[i]) return false;
            ++i;
        }
        pos_ += i;
        return true;
    }

    bool parseValue(JsonValue& out) {
        skipWs();
        if (pos_ >= s_.size()) return false;
        char c = s_[pos_];
        if (c == '{') return parseObject(out);
        if (c == '[') return parseArray(out);
        if (c == '"') {
            std::string str;
            if (!parseString(str)) return false;
            out.data = std::move(str);
            return true;
        }
        if (c == 't' && match("true")) {
            out.data = true;
            return true;
        }
        if (c == 'f' && match("false")) {
            out.data = false;
            return true;
        }
        if (c == 'n' && match("null")) {
            out.data = nullptr;
            return true;
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return parseNumber(out);
        }
        return false;
    }

    bool parseObject(JsonValue& out) {
        ++pos_; // '{'
        JsonObject obj;
        skipWs();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            out.data = std::move(obj);
            return true;
        }
        while (pos_ < s_.size()) {
            skipWs();
            std::string key;
            if (!parseString(key)) return false;
            skipWs();
            if (pos_ >= s_.size() || s_[pos_] != ':') return false;
            ++pos_;
            JsonValue val;
            if (!parseValue(val)) return false;
            obj[std::move(key)] = std::move(val);
            skipWs();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == '}') {
                ++pos_;
                out.data = std::move(obj);
                return true;
            }
            if (s_[pos_] != ',') return false;
            ++pos_;
        }
        return false;
    }

    bool parseArray(JsonValue& out) {
        ++pos_; // '['
        JsonArray arr;
        skipWs();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            out.data = std::move(arr);
            return true;
        }
        while (pos_ < s_.size()) {
            JsonValue val;
            if (!parseValue(val)) return false;
            arr.push_back(std::move(val));
            skipWs();
            if (pos_ >= s_.size()) return false;
            if (s_[pos_] == ']') {
                ++pos_;
                out.data = std::move(arr);
                return true;
            }
            if (s_[pos_] != ',') return false;
            ++pos_;
        }
        return false;
    }

    static void appendUtf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parseHex4(uint32_t& out) {
        if (pos_ + 4 > s_.size()) return false;
        uint32_t val = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s_[pos_++];
            val <<= 4;
            if (c >= '0' && c <= '9') val |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') val |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') val |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        out = val;
        return true;
    }

    bool parseString(std::string& out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                char esc = s_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parseHex4(cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 2 <= s_.size() &&
                            s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            uint32_t low = 0;
                            if (!parseHex4(low)) return false;
                            if (low >= 0xDC00 && low <= 0xDFFF) {
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                            }
                        }
                        appendUtf8(out, cp);
                        break;
                    }
                    default:
                        return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parseNumber(JsonValue& out) {
        const char* start = s_.c_str() + pos_;
        char* endPtr = nullptr;
        double val = std::strtod(start, &endPtr);
        if (endPtr == start) return false;
        pos_ = static_cast<size_t>(endPtr - s_.c_str());
        out.data = val;
        return true;
    }
};

FilterSlope intToSlope(int s) {
    if (s == 12) return FilterSlope::Slope12;
    if (s == 48) return FilterSlope::Slope48;
    return FilterSlope::Slope24;
}

ChannelMode intToChannelMode(int m) {
    switch (m) {
        case 1: return ChannelMode::MonoSum;
        case 2: return ChannelMode::LeftOnly;
        case 3: return ChannelMode::RightOnly;
        default: return ChannelMode::Stereo;
    }
}

TestSignalMode intToTestSignal(int m) {
    switch (m) {
        case 1: return TestSignalMode::PinkNoise;
        case 2: return TestSignalMode::Sine60Hz;
        case 3: return TestSignalMode::Sine100Hz;
        case 4: return TestSignalMode::Sine1kHz;
        case 5: return TestSignalMode::Sweep;
        case 6: return TestSignalMode::AlignClick;
        default: return TestSignalMode::Off;
    }
}

std::string fmtNum(double v) {
    if (!std::isfinite(v)) return "0";
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(3) << v;
    std::string s = oss.str();
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    if (s == "-0") s = "0";
    return s;
}

std::string serializeFilterBand(const FilterBandConfig& f) {
    std::ostringstream oss;
    oss << "{\"enabled\":" << (f.enabled ? "true" : "false")
        << ",\"freqHz\":" << fmtNum(f.freqHz)
        << ",\"slope\":" << static_cast<int>(f.slope)
        << "}";
    return oss.str();
}

std::string serializeEqBand(const EQBandConfig& e) {
    std::ostringstream oss;
    oss << "{\"enabled\":" << (e.enabled ? "true" : "false")
        << ",\"freqHz\":" << fmtNum(e.freqHz)
        << ",\"gainDb\":" << fmtNum(e.gainDb)
        << ",\"q\":" << fmtNum(e.q)
        << "}";
    return oss.str();
}

std::string serializeChannel(const SpeakerChannelConfig& ch) {
    std::ostringstream oss;
    oss << "{\"id\":\"" << PresetStore::escapeJsonString(ch.id) << "\""
        << ",\"label\":\"" << PresetStore::escapeJsonString(ch.label) << "\""
        << ",\"color\":\"" << PresetStore::escapeJsonString(ch.color) << "\""
        << ",\"enabled\":" << (ch.enabled ? "true" : "false")
        << ",\"muted\":" << (ch.muted ? "true" : "false")
        << ",\"solo\":" << (ch.solo ? "true" : "false")
        << ",\"hpf\":" << serializeFilterBand(ch.hpf)
        << ",\"lpf\":" << serializeFilterBand(ch.lpf)
        << ",\"eq\":[" << serializeEqBand(ch.eq[0]) << "," << serializeEqBand(ch.eq[1]) << "," << serializeEqBand(ch.eq[2]) << "]"
        << ",\"gainDb\":" << fmtNum(ch.gainDb)
        << ",\"phaseInvert\":" << (ch.phaseInvert ? "true" : "false")
        << ",\"delayMs\":" << fmtNum(ch.delayMs)
        << ",\"channelMode\":" << static_cast<int>(ch.channelMode)
        << "}";
    return oss.str();
}

std::string serializePreset(const Preset& p) {
    std::ostringstream oss;
    oss << "{\"id\":\"" << PresetStore::escapeJsonString(p.id) << "\""
        << ",\"name\":\"" << PresetStore::escapeJsonString(p.name) << "\""
        << ",\"description\":\"" << PresetStore::escapeJsonString(p.description) << "\""
        << ",\"builtin\":" << (p.builtin ? "true" : "false")
        << ",\"recallDelay\":" << (p.recallDelay ? "true" : "false")
        << ",\"linkCrossover\":" << (p.linkCrossover ? "true" : "false")
        << ",\"linkedFreqHz\":" << fmtNum(p.linkedFreqHz)
        << ",\"channels\":[" << serializeChannel(p.channels[0]) << "," << serializeChannel(p.channels[1]) << "]"
        << "}";
    return oss.str();
}

std::string serializeRouting(const RoutingConfig& c) {
    std::ostringstream oss;
    oss << "{\"masterEnabled\":" << (c.masterEnabled ? "true" : "false")
        << ",\"bypass\":" << (c.bypass ? "true" : "false")
        << ",\"abSoloMainPure\":" << (c.abSoloMainPure ? "true" : "false")
        << ",\"masterGainDb\":" << fmtNum(c.masterGainDb)
        << ",\"testSignal\":" << static_cast<int>(c.testSignal)
        << ",\"testSignalGainDb\":" << fmtNum(c.testSignalGainDb)
        << ",\"deviceUids\":[\"" << PresetStore::escapeJsonString(c.deviceUids[0]) << "\",\""
        << PresetStore::escapeJsonString(c.deviceUids[1]) << "\"]"
        << ",\"linkCrossover\":" << (c.linkCrossover ? "true" : "false")
        << ",\"linkedFreqHz\":" << fmtNum(c.linkedFreqHz)
        << ",\"channels\":[" << serializeChannel(c.channels[0]) << "," << serializeChannel(c.channels[1]) << "]"
        << "}";
    return oss.str();
}

std::string serializeMeter(const ChannelMeter& m) {
    std::ostringstream oss;
    oss << "{\"rmsDbL\":" << fmtNum(m.rmsDbL)
        << ",\"rmsDbR\":" << fmtNum(m.rmsDbR)
        << ",\"peakDbL\":" << fmtNum(m.peakDbL)
        << ",\"peakDbR\":" << fmtNum(m.peakDbR)
        << "}";
    return oss.str();
}

void readFilterBand(const JsonValue* j, FilterBandConfig& out) {
    if (!j || !j->isObject()) return;
    if (auto* v = j->get("enabled")) out.enabled = v->asBool(out.enabled);
    if (auto* v = j->get("freqHz")) out.freqHz = std::clamp(v->asDouble(out.freqHz), 20.0, 20000.0);
    if (auto* v = j->get("slope")) out.slope = intToSlope(v->asInt(static_cast<int>(out.slope)));
}

void readEqBand(const JsonValue* j, EQBandConfig& out) {
    if (!j || !j->isObject()) return;
    if (auto* v = j->get("enabled")) out.enabled = v->asBool(out.enabled);
    if (auto* v = j->get("freqHz")) out.freqHz = std::clamp(v->asDouble(out.freqHz), 20.0, 20000.0);
    if (auto* v = j->get("gainDb")) out.gainDb = std::clamp(v->asDouble(out.gainDb), -15.0, 15.0);
    if (auto* v = j->get("q")) out.q = std::clamp(v->asDouble(out.q), 0.3, 12.0);
}

void readChannel(const JsonValue* j, SpeakerChannelConfig& out) {
    if (!j || !j->isObject()) return;
    if (auto* v = j->get("id")) out.id = v->asString(out.id);
    if (auto* v = j->get("label")) out.label = v->asString(out.label);
    if (auto* v = j->get("color")) out.color = v->asString(out.color);
    if (auto* v = j->get("enabled")) out.enabled = v->asBool(out.enabled);
    if (auto* v = j->get("muted")) out.muted = v->asBool(out.muted);
    if (auto* v = j->get("solo")) out.solo = v->asBool(out.solo);
    readFilterBand(j->get("hpf"), out.hpf);
    readFilterBand(j->get("lpf"), out.lpf);
    if (auto* eqArr = j->get("eq"); eqArr && eqArr->isArray()) {
        const auto& vec = std::get<JsonArray>(eqArr->data);
        for (size_t i = 0; i < std::min<size_t>(3, vec.size()); ++i) {
            readEqBand(&vec[i], out.eq[i]);
        }
    }
    if (auto* v = j->get("gainDb")) out.gainDb = std::clamp(v->asDouble(out.gainDb), -48.0, 24.0);
    if (auto* v = j->get("phaseInvert")) out.phaseInvert = v->asBool(out.phaseInvert);
    if (auto* v = j->get("delayMs")) out.delayMs = std::clamp(v->asDouble(out.delayMs), 0.0, 200.0);
    if (auto* v = j->get("channelMode")) out.channelMode = intToChannelMode(v->asInt(static_cast<int>(out.channelMode)));
}

void readPresetFromJson(const JsonValue& j, Preset& p) {
    if (auto* v = j.get("id")) p.id = v->asString(p.id);
    if (auto* v = j.get("name")) p.name = v->asString(p.name);
    if (auto* v = j.get("description")) p.description = v->asString(p.description);
    if (auto* v = j.get("builtin")) p.builtin = v->asBool(false);
    if (auto* v = j.get("recallDelay")) p.recallDelay = v->asBool(false);
    if (auto* v = j.get("linkCrossover")) p.linkCrossover = v->asBool(false);
    if (auto* v = j.get("linkedFreqHz")) p.linkedFreqHz = std::clamp(v->asDouble(90.0), 20.0, 20000.0);
    if (auto* arr = j.get("channels"); arr && arr->isArray()) {
        const auto& vec = std::get<JsonArray>(arr->data);
        for (size_t i = 0; i < std::min<size_t>(2, vec.size()); ++i) {
            readChannel(&vec[i], p.channels[i]);
        }
    }
}

void readRoutingFromJson(const JsonValue& j, RoutingConfig& c) {
    if (auto* v = j.get("masterEnabled")) c.masterEnabled = v->asBool(c.masterEnabled);
    if (auto* v = j.get("bypass")) c.bypass = v->asBool(c.bypass);
    if (auto* v = j.get("abSoloMainPure")) c.abSoloMainPure = v->asBool(c.abSoloMainPure);
    if (auto* v = j.get("masterGainDb")) c.masterGainDb = std::clamp(v->asDouble(c.masterGainDb), -60.0, 12.0);
    if (auto* v = j.get("testSignal")) c.testSignal = intToTestSignal(v->asInt(static_cast<int>(c.testSignal)));
    if (auto* v = j.get("testSignalGainDb")) c.testSignalGainDb = std::clamp(v->asDouble(c.testSignalGainDb), -48.0, 0.0);
    if (auto* v = j.get("linkCrossover")) c.linkCrossover = v->asBool(c.linkCrossover);
    if (auto* v = j.get("linkedFreqHz")) c.linkedFreqHz = std::clamp(v->asDouble(c.linkedFreqHz), 20.0, 20000.0);
    if (auto* arr = j.get("deviceUids"); arr && arr->isArray()) {
        const auto& vec = std::get<JsonArray>(arr->data);
        for (size_t i = 0; i < std::min<size_t>(2, vec.size()); ++i) {
            c.deviceUids[i] = vec[i].asString(c.deviceUids[i]);
        }
    }
    if (auto* arr = j.get("channels"); arr && arr->isArray()) {
        const auto& vec = std::get<JsonArray>(arr->data);
        for (size_t i = 0; i < std::min<size_t>(2, vec.size()); ++i) {
            readChannel(&vec[i], c.channels[i]);
        }
    }
}

SpeakerChannelConfig makeBaseChannelA() {
    SpeakerChannelConfig ch;
    ch.id = "ch_a";
    ch.label = "通道 A · 主音箱";
    ch.color = "#5a82a6";
    ch.enabled = true;
    ch.channelMode = ChannelMode::Stereo;
    ch.hpf = {false, 90.0, FilterSlope::Slope24};
    ch.lpf = {false, 16000.0, FilterSlope::Slope24};
    return ch;
}

SpeakerChannelConfig makeBaseChannelB() {
    SpeakerChannelConfig ch;
    ch.id = "ch_b";
    ch.label = "通道 B · 低音炮";
    ch.color = "#c07b5d";
    ch.enabled = true;
    ch.channelMode = ChannelMode::MonoSum;
    ch.hpf = {false, 30.0, FilterSlope::Slope24};
    ch.lpf = {true, 90.0, FilterSlope::Slope24};
    return ch;
}

} // namespace

std::string PresetStore::escapeJsonString(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

std::vector<Preset> PresetStore::builtinPresets() {
    std::vector<Preset> list;

    // 0. Desktop Balanced 2.1 Target Curve (95 Hz LR4 crossover + desktop resonance control)
    {
        Preset p;
        p.id = "desktop_balanced_21";
        p.name = "✨ 桌面均衡 · 2.1 目标曲线";
        p.description = "桌面摆放推荐：95Hz LR4 互补分频自然隐身融合，适度削平 65Hz(-4.5dB) 桌面共振并补满 44Hz 深潜与 85Hz 鼓点弹性，清透人声";
        p.builtin = true;
        p.linkCrossover = true;
        p.linkedFreqHz = 95.0;

        p.channels[0] = makeBaseChannelA();
        p.channels[0].hpf = {true, 95.0, FilterSlope::Slope24};
        p.channels[0].lpf = {false, 16000.0, FilterSlope::Slope24};
        p.channels[0].eq[0] = {true, 130.0, -3.0, 2.0};
        p.channels[0].eq[1] = {true, 350.0, -2.5, 2.2};
        p.channels[0].eq[2] = {false, 2500.0, 0.0, 1.0};
        p.channels[0].gainDb = 0.0;
        p.channels[0].phaseInvert = false;
        p.channels[0].delayMs = 21.9;
        p.channels[0].channelMode = ChannelMode::Stereo;

        p.channels[1] = makeBaseChannelB();
        p.channels[1].hpf = {true, 28.0, FilterSlope::Slope24};
        p.channels[1].lpf = {true, 95.0, FilterSlope::Slope24};
        p.channels[1].eq[0] = {true, 65.0, -4.5, 2.0};
        p.channels[1].eq[1] = {true, 44.0, 5.5, 1.2};
        p.channels[1].eq[2] = {true, 85.0, 4.5, 1.5};
        p.channels[1].gainDb = 1.5;
        p.channels[1].phaseInvert = true;
        p.channels[1].delayMs = 0.0;
        p.channels[1].channelMode = ChannelMode::MonoSum;
        list.push_back(p);
    }

    // 1. Under-Desk Sub 2.1 Balanced (Stronger 63 Hz cavity boom suppression)
    {
        Preset p;
        p.id = "underdesk_balanced_21";
        p.name = "🎧 桌下炮位 · 2.1 均衡";
        p.description = "低音炮放桌下专用：95Hz 互补 LR4 分频，狠削 63Hz(-7dB) 桌底空腔轰鸣，平滑温暖低频架、清透自然人声";
        p.builtin = true;
        p.linkCrossover = true;
        p.linkedFreqHz = 95.0;

        p.channels[0] = makeBaseChannelA();
        p.channels[0].hpf = {true, 95.0, FilterSlope::Slope24};
        p.channels[0].lpf = {false, 16000.0, FilterSlope::Slope24};
        p.channels[0].eq[0] = {true, 125.0, -2.5, 1.8};
        p.channels[0].eq[1] = {true, 350.0, -2.5, 2.2};
        p.channels[0].eq[2] = {false, 2500.0, 0.0, 1.0};
        p.channels[0].gainDb = 0.0;
        p.channels[0].phaseInvert = false;
        p.channels[0].delayMs = 21.9;
        p.channels[0].channelMode = ChannelMode::Stereo;

        p.channels[1] = makeBaseChannelB();
        p.channels[1].hpf = {true, 28.0, FilterSlope::Slope24};
        p.channels[1].lpf = {true, 95.0, FilterSlope::Slope24};
        p.channels[1].eq[0] = {true, 63.0, -7.0, 2.1};
        p.channels[1].eq[1] = {true, 42.0, 6.0, 1.2};
        p.channels[1].eq[2] = {true, 95.0, 5.0, 1.5};
        p.channels[1].gainDb = 2.5;
        p.channels[1].phaseInvert = true;
        p.channels[1].delayMs = 0.0;
        p.channels[1].channelMode = ChannelMode::MonoSum;
        list.push_back(p);
    }

    // 2. Clean & Tight 2.1 Deep Sub
    {
        Preset p;
        p.id = "room_calibrated_21";
        p.name = "🎙 清爽深潜 · 2.1 紧致";
        p.description = "克制紧致的低频收束：大幅削弱 63Hz 房间驻波(-8dB)，补足 42Hz 干净超低频与 98Hz 弹性，保持主箱清爽听感同时下潜更深";
        p.builtin = true;
        p.linkCrossover = false;
        p.linkedFreqHz = 100.0;

        p.channels[0] = makeBaseChannelA();
        p.channels[0].hpf = {true, 60.0, FilterSlope::Slope24};
        p.channels[0].lpf = {false, 16000.0, FilterSlope::Slope24};
        p.channels[0].eq[0] = {true, 63.0, -4.0, 2.8};
        p.channels[0].eq[1] = {false, 110.0, 0.0, 1.4};
        p.channels[0].eq[2] = {false, 250.0, 0.0, 1.2};
        p.channels[0].gainDb = 0.0;
        p.channels[0].delayMs = 21.9;
        p.channels[0].channelMode = ChannelMode::Stereo;

        p.channels[1] = makeBaseChannelB();
        p.channels[1].hpf = {true, 28.0, FilterSlope::Slope24};
        p.channels[1].lpf = {true, 100.0, FilterSlope::Slope24};
        p.channels[1].eq[0] = {true, 63.0, -8.0, 2.2};
        p.channels[1].eq[1] = {true, 42.0, 4.5, 1.4};
        p.channels[1].eq[2] = {true, 98.0, 3.5, 1.8};
        p.channels[1].gainDb = -1.0;
        p.channels[1].phaseInvert = true;
        p.channels[1].delayMs = 0.0;
        p.channels[1].channelMode = ChannelMode::MonoSum;
        list.push_back(p);
    }

    // 3. Cinema / EDM / Hip-Hop Heavy Sub
    {
        Preset p;
        p.id = "room_edm_cinema";
        p.name = "🎬 影院 / 电音重低音";
        p.description = "大片/电音/说唱专用：微压主箱给低频让出动态余量，低音炮重点强化 42Hz 空气震动与 95Hz 鼓点爆发力，同时抑制 63Hz 轰鸣";
        p.builtin = true;
        p.linkCrossover = false;
        p.linkedFreqHz = 95.0;

        p.channels[0] = makeBaseChannelA();
        p.channels[0].hpf = {true, 65.0, FilterSlope::Slope24};
        p.channels[0].eq[0] = {true, 65.0, -3.5, 3.0};
        p.channels[0].gainDb = -2.5;
        p.channels[0].delayMs = 21.9;

        p.channels[1] = makeBaseChannelB();
        p.channels[1].hpf = {true, 26.0, FilterSlope::Slope12};
        p.channels[1].lpf = {true, 95.0, FilterSlope::Slope24};
        p.channels[1].eq[0] = {true, 63.0, -7.0, 2.1};
        p.channels[1].eq[1] = {true, 42.0, 7.5, 1.1};
        p.channels[1].eq[2] = {true, 95.0, 5.0, 1.5};
        p.channels[1].gainDb = 4.0;
        p.channels[1].phaseInvert = true;
        p.channels[1].delayMs = 0.0;
        p.channels[1].channelMode = ChannelMode::MonoSum;
        list.push_back(p);
    }

    // 4. Vocal / Acoustic / Jazz HiFi (Clean & Refined)
    {
        Preset p;
        p.id = "room_vocal_hifi";
        p.name = "🎵 人声 / 爵士 HiFi";
        p.description = "人声、民谣、古典与爵士：低音通道严格限制在 85Hz 以下只补极低频基座，完全不沾染中频人声，保留主箱纯净声场与结像";
        p.builtin = true;
        p.linkCrossover = false;
        p.linkedFreqHz = 85.0;

        p.channels[0] = makeBaseChannelA();
        p.channels[0].hpf = {true, 55.0, FilterSlope::Slope24};
        p.channels[0].eq[0] = {true, 65.0, -4.0, 3.0};
        p.channels[0].gainDb = 0.0;
        p.channels[0].delayMs = 21.9;

        p.channels[1] = makeBaseChannelB();
        p.channels[1].hpf = {true, 32.0, FilterSlope::Slope24};
        p.channels[1].lpf = {true, 85.0, FilterSlope::Slope24};
        p.channels[1].eq[0] = {true, 63.0, -7.5, 2.2};
        p.channels[1].eq[1] = {true, 44.0, 4.0, 1.2};
        p.channels[1].eq[2] = {true, 95.0, 3.0, 1.6};
        p.channels[1].gainDb = 0.5;
        p.channels[1].phaseInvert = true;
        p.channels[1].delayMs = 0.0;
        p.channels[1].channelMode = ChannelMode::MonoSum;
        list.push_back(p);
    }

    // 5. Warm Ambient Base (450Hz Gentle Stereo)
    {
        Preset p;
        p.id = "warm_ambient_base";
        p.name = "🌅 温润中低频底座 (450 Hz)";
        p.description = "轻松耐听的包围感：通道 B 450Hz 缓坡立体声保留温暖中低频肉感，同时抑制 63Hz/130Hz 常见房间驻波峰";
        p.builtin = true;
        p.linkCrossover = false;
        p.linkedFreqHz = 450.0;

        p.channels[0] = makeBaseChannelA();
        p.channels[0].eq[0] = {true, 65.0, -3.5, 3.0};
        p.channels[0].gainDb = 0.0;
        p.channels[0].delayMs = 21.9;

        p.channels[1] = makeBaseChannelB();
        p.channels[1].hpf = {true, 28.0, FilterSlope::Slope24};
        p.channels[1].lpf = {true, 450.0, FilterSlope::Slope12};
        p.channels[1].eq[0] = {true, 63.0, -7.0, 2.2};
        p.channels[1].eq[1] = {true, 44.0, 4.5, 1.2};
        p.channels[1].eq[2] = {true, 130.0, -4.5, 2.0};
        p.channels[1].gainDb = 0.0;
        p.channels[1].phaseInvert = true;
        p.channels[1].delayMs = 0.0;
        p.channels[1].channelMode = ChannelMode::Stereo;
        list.push_back(p);
    }

    // 6. Late-Night Soft Bass (No wall-shaking sub-48Hz rumble)
    {
        Preset p;
        p.id = "room_night_soft";
        p.name = "🌙 深夜轻低音 (不扰民)";
        p.description = "夜间小音量聆听：48Hz 高通切掉容易穿墙扰民的超低频，压低 63Hz 轰鸣，保留 85Hz 轻盈有弹性的低频轮廓";
        p.builtin = true;
        p.linkCrossover = false;
        p.linkedFreqHz = 115.0;

        p.channels[0] = makeBaseChannelA();
        p.channels[0].hpf = {true, 60.0, FilterSlope::Slope24};
        p.channels[0].eq[0] = {true, 65.0, -4.5, 2.8};
        p.channels[0].gainDb = 0.0;
        p.channels[0].delayMs = 21.9;

        p.channels[1] = makeBaseChannelB();
        p.channels[1].hpf = {true, 48.0, FilterSlope::Slope24};
        p.channels[1].lpf = {true, 115.0, FilterSlope::Slope24};
        p.channels[1].eq[0] = {true, 63.0, -6.5, 2.4};
        p.channels[1].eq[1] = {true, 95.0, 4.0, 1.6};
        p.channels[1].eq[2] = {true, 125.0, -3.5, 2.0};
        p.channels[1].gainDb = -1.5;
        p.channels[1].phaseInvert = true;
        p.channels[1].delayMs = 0.0;
        p.channels[1].channelMode = ChannelMode::MonoSum;
        list.push_back(p);
    }

    // 7. Tweeter split: Channel A highs + Channel B mid/low
    {
        Preset p;
        p.id = "tweeter_split";
        p.name = "✨ 高音 + 中低音二分频";
        p.description = "创意高/中低二分频：通道 A 专责 2.5kHz 以上高频细节，通道 B 承担 2.5kHz 以下中低频主声部";
        p.builtin = true;
        p.linkCrossover = true;
        p.linkedFreqHz = 2500.0;

        p.channels[0] = makeBaseChannelA();
        p.channels[0].hpf = {true, 2500.0, FilterSlope::Slope24};
        p.channels[0].lpf = {false, 16000.0, FilterSlope::Slope24};
        p.channels[0].delayMs = 21.9;
        p.channels[0].channelMode = ChannelMode::Stereo;

        p.channels[1] = makeBaseChannelB();
        p.channels[1].hpf = {true, 28.0, FilterSlope::Slope24};
        p.channels[1].lpf = {true, 2500.0, FilterSlope::Slope24};
        p.channels[1].eq[0] = {true, 63.0, -7.0, 2.2};
        p.channels[1].eq[1] = {true, 44.0, 4.0, 1.2};
        p.channels[1].eq[2] = {true, 95.0, 4.0, 1.6};
        p.channels[1].gainDb = 1.0;
        p.channels[1].phaseInvert = true;
        p.channels[1].delayMs = 0.0;
        p.channels[1].channelMode = ChannelMode::Stereo;
        list.push_back(p);
    }

    // 8. Full-range synced comparison
    {
        Preset p;
        p.id = "full_dual";
        p.name = "⚖️ 双通道全频同步";
        p.description = "两路音箱均全频发声并保持精准延迟同步与轻微低频去轰，方便与各分频预设 AB 对比";
        p.builtin = true;
        p.linkCrossover = false;
        p.linkedFreqHz = 105.0;

        p.channels[0] = makeBaseChannelA();
        p.channels[0].eq[0] = {true, 65.0, -3.5, 3.0};
        p.channels[0].delayMs = 21.9;

        p.channels[1] = makeBaseChannelB();
        p.channels[1].hpf.enabled = false;
        p.channels[1].lpf.enabled = false;
        p.channels[1].eq[0] = {true, 63.0, -6.0, 2.4};
        p.channels[1].phaseInvert = true;
        p.channels[1].delayMs = 0.0;
        p.channels[1].channelMode = ChannelMode::Stereo;
        list.push_back(p);
    }

    return list;
}

AppState PresetStore::createDefaultState() {
    AppState st;
    st.presets = builtinPresets();
    st.activePresetId = st.presets[0].id;
    st.config.masterEnabled = true;
    st.config.bypass = false;
    st.config.masterGainDb = 0.0;
    st.config.linkCrossover = st.presets[0].linkCrossover;
    st.config.linkedFreqHz = st.presets[0].linkedFreqHz;
    st.config.channels = st.presets[0].channels;
    return st;
}

std::string PresetStore::serializeAppState(const AppState& state) {
    std::ostringstream oss;
    oss << "{\"version\":1"
        << ",\"activePresetId\":\"" << escapeJsonString(state.activePresetId) << "\""
        << ",\"config\":" << serializeRouting(state.config)
        << ",\"presets\":[";
    for (size_t i = 0; i < state.presets.size(); ++i) {
        if (i > 0) oss << ",";
        oss << serializePreset(state.presets[i]);
    }
    oss << "]}";
    return oss.str();
}

std::string PresetStore::serializeDevices(const std::vector<AudioDeviceInfo>& devices) {
    std::ostringstream oss;
    oss << "[";
    for (size_t i = 0; i < devices.size(); ++i) {
        if (i > 0) oss << ",";
        const auto& d = devices[i];
        oss << "{\"uid\":\"" << escapeJsonString(d.uid) << "\""
            << ",\"name\":\"" << escapeJsonString(d.name) << "\""
            << ",\"transport\":\"" << escapeJsonString(d.transport) << "\""
            << ",\"outputChannels\":" << d.outputChannels
            << ",\"sampleRate\":" << fmtNum(d.sampleRate)
            << ",\"isDefaultOutput\":" << (d.isDefaultOutput ? "true" : "false")
            << ",\"hasHardwareVolume\":" << (d.hasHardwareVolume ? "true" : "false")
            << ",\"hardwareVolume\":" << fmtNum(d.hardwareVolume)
            << ",\"hardwareMuted\":" << (d.hardwareMuted ? "true" : "false")
            << "}";
    }
    oss << "]";
    return oss.str();
}

std::string PresetStore::serializeTelemetry(const EngineTelemetry& t) {
    std::ostringstream oss;
    oss << "{\"running\":" << (t.running ? "true" : "false")
        << ",\"sampleRate\":" << fmtNum(t.sampleRate)
        << ",\"bufferFrames\":" << t.bufferFrames
        << ",\"statusMessage\":\"" << escapeJsonString(t.statusMessage) << "\""
        << ",\"errorMessage\":\"" << escapeJsonString(t.errorMessage) << "\""
        << ",\"inputMeter\":" << serializeMeter(t.inputMeter)
        << ",\"outputMeters\":[" << serializeMeter(t.outputMeters[0]) << "," << serializeMeter(t.outputMeters[1]) << "]"
        << "}";
    return oss.str();
}

std::string PresetStore::serializeFullSnapshot(const AppState& state,
                                               const std::vector<AudioDeviceInfo>& devices,
                                               const EngineTelemetry& telemetry) {
    std::ostringstream oss;
    oss << "{\"state\":" << serializeAppState(state)
        << ",\"devices\":" << serializeDevices(devices)
        << ",\"telemetry\":" << serializeTelemetry(telemetry)
        << "}";
    return oss.str();
}

bool PresetStore::parseRoutingConfig(const std::string& json, RoutingConfig& inOutConfig) {
    JsonValue root;
    if (!JsonParser(json).parse(root) || !root.isObject()) return false;
    readRoutingFromJson(root, inOutConfig);
    return true;
}

bool PresetStore::parseCalibrationBatch(const std::string& json, std::array<std::string, 2>& devices,
                                        std::vector<Preset>& presets) {
    JsonValue root;
    if (!JsonParser(json).parse(root) || !root.isObject()) return false;
    const auto* items = root.get("presets");
    if (!items || !items->isArray()) return false;
    const auto& entries = std::get<JsonArray>(items->data);
    if (entries.empty() || entries.size() > 6) return false;
    RoutingConfig route;
    readRoutingFromJson(root, route);
    devices = route.deviceUids;
    presets.clear();
    for (const auto& entry : entries) {
        if (!entry.isObject()) return false;
        Preset p;
        readPresetFromJson(entry, p);
        if (p.name.find_first_not_of(" \t\n\r") == std::string::npos ||
            p.channels[0].id.empty() || p.channels[1].id.empty() ||
            p.channels[0].delayMs > 150 || p.channels[1].delayMs > 150) return false;
        p.builtin = false;
        p.recallDelay = true;
        presets.push_back(std::move(p));
    }
    return true;
}

bool PresetStore::parsePreset(const std::string& json, Preset& outPreset) {
    JsonValue root;
    if (!JsonParser(json).parse(root) || !root.isObject()) return false;
    outPreset.channels[0] = makeBaseChannelA();
    outPreset.channels[1] = makeBaseChannelB();
    readPresetFromJson(root, outPreset);
    return !outPreset.name.empty();
}

bool PresetStore::parseAppState(const std::string& json, AppState& outState) {
    JsonValue root;
    if (!JsonParser(json).parse(root) || !root.isObject()) return false;

    AppState st = createDefaultState();
    if (auto* v = root.get("activePresetId")) st.activePresetId = v->asString(st.activePresetId);
    if (auto* cfg = root.get("config"); cfg && cfg->isObject()) {
        readRoutingFromJson(*cfg, st.config);
    }

    // Merge builtins + saved custom presets (preserving custom edits and ensuring builtins exist)
    if (auto* arr = root.get("presets"); arr && arr->isArray()) {
        std::vector<Preset> loaded;
        const auto& vec = std::get<JsonArray>(arr->data);
        for (const auto& item : vec) {
            if (!item.isObject()) continue;
            Preset p;
            p.channels[0] = makeBaseChannelA();
            p.channels[1] = makeBaseChannelB();
            readPresetFromJson(item, p);
            if (!p.id.empty() && !p.name.empty()) {
                loaded.push_back(std::move(p));
            }
        }
        // Saved entries win by ID, including renamed or recalibrated built-ins.
        for (auto& preset : st.presets) {
            if (std::none_of(loaded.begin(), loaded.end(), [&](const Preset& p) { return p.id == preset.id; }))
                loaded.push_back(std::move(preset));
        }
        st.presets = std::move(loaded);
    }

    outState = std::move(st);
    return true;
}

bool PresetStore::loadFromFile(const std::string& path, AppState& outState) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return parseAppState(oss.str(), outState);
}

bool PresetStore::saveToFile(const std::string& path, const AppState& state) {
    // On POSIX replace the old file only after the new preset library is complete.
#ifdef _WIN32
    const auto& destination = path;
#else
    const auto destination = path + ".tmp";
#endif
    std::ofstream ofs(destination, std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs << serializeAppState(state);
    ofs.close();
#ifndef _WIN32
    if (!ofs.good() || std::rename(destination.c_str(), path.c_str()) != 0) {
        std::remove(destination.c_str());
        return false;
    }
#endif
    return ofs.good();
}

} // namespace audiosplit
