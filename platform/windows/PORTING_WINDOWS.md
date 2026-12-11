# Windows 移植指南（Porting AudioSplit to Windows）

本项目已按跨平台架构严格分层，**`core/`、`ui/` 和 `platform/audio_backend.h` 约 90%+ 代码无需任何修改即可直接在 Windows (MSVC / Clang-cl / MinGW + CMake) 编译运行**：

| 目录 / 文件 | 复用率 | 说明 |
|---|---|---|
| `core/` (`types.h`, `biquad.h`, `dsp_engine.*`, `preset_store.*`, `app_controller.*`) | **100%** | 纯标准 C++17，零 macOS 依赖，包含 3 段 EQ、LR2/LR4/LR8 分频、三次插值延迟线与零依赖 JSON |
| `ui/` (`index.html`, `styles.css`, `app.js`, `logo.svg`) | **100%** | 已内置 `window.chrome.webview.postMessage` 桥接支持，开箱即用 |
| `platform/audio_backend.h` | **100%** | 统一音频后端抽象接口（含硬件音量读取与设置） |
| `platform/windows/` | 需实现 | 实现 `windows_audio_backend.cpp`、`room_calibrator_win.cpp`（可选）与 `main.cpp` (WebView2) |

---

## 移植步骤（建议用 CMake + MSVC + Edge WebView2 SDK）

### 1. 实现 `platform/windows/windows_audio_backend.cpp`
继承 `audiosplit::AudioBackend` 并实现工厂函数 `createPlatformAudioBackend()`：

1. **枚举设备 (`listOutputDevices`)**：
   - 使用 `IMMDeviceEnumerator::EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, ...)`；
   - 读取 `IMMDevice::GetId()` 作为 `uid`，`PKEY_Device_FriendlyName` 作为 `name`，`IAudioClient::GetMixFormat()` 作为 `sampleRate` / `channels`；
   - 通过 `IAudioEndpointVolume::GetMasterVolumeLevelScalar` & `GetMute` 填充 `hasHardwareVolume / hardwareVolume / hardwareMuted`；
   - 实现 `setDeviceHardwareVolume(uid, scalar)` 调用 `IAudioEndpointVolume::SetMasterVolumeLevelScalar`。

2. **三路隔离架构（强烈推荐复刻 macOS 端的验证架构）**：
   - **Stage 1（系统音频采集 → 无锁 `tapRing`）**：
     - Windows 10 (Build 20348+) / Windows 11 原生支持 **WASAPI Process Loopback**（`ActivateAudioInterfaceAsync` + `VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK` + `PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE` 排除自身 PID），无须任何虚拟声卡驱动；
     - 静音系统原直通输出：可将其他音频会话通过 `IAudioSessionManager2` + `ISimpleAudioVolume::SetMute(TRUE)` 临时静音（退出/停止时恢复），或配合虚拟默认端点使用。
   - **Stage 2（主输出通道 A → `IAudioClient` Shared Event-Driven）**：
     - 从 `tapRing` 拉取帧 → 调用 `engine_->process(...)` → `outA` 写入设备 A；
     - 将 `outB` 写入 `ringB`，并用 `IAudioClock::GetPosition(&pos, &qpcPosition)` 发布当前硬件输出时间戳锚点 `(anchorSampleIdx, anchorQpcNs, validWriteEnd)`（Seqlock 无锁发布，完全等价于 macOS 端的 `mHostTime`）。
   - **Stage 3（副输出通道 B → 独立 `IAudioClient` + QPC 纳秒锁相 PLL）**：
     - 读取设备 B 自身的 `qpcPosition`，计算 `dtSec = (bQpcNs - aQpcNs) - kSyncOffsetMs`；
     - 用比例微调步进（`±0.2%` 线性/三次插值重采样）持续锁定 `targetPos`，即可在 USB DAC 与主板 3.5mm 之间实现 `±0.02 ms` 级别零漂移同步。
   - > **硬件提示**：USB 音频设备优先使用 **UAC2 异步 USB DAC / 小尾巴**，避免廉价无异步反馈的 UAC1 音箱芯片内部 FIFO 慢漂。

### 2. 实现 `platform/windows/main.cpp`（Win32 + WebView2 + 系统托盘）
- 创建 Win32 窗口（亮色标题栏匹配丝绸白主题 `#f4f6f9`），将 `ui/logo.svg` 转为 `.ico` 作为窗口和托盘图标；
- 嵌入微软官方 **Edge WebView2**（`CreateCoreWebView2EnvironmentWithOptions`），加载 `ui/index.html`（可通过 `SetVirtualHostNameToFolderMapping` 映射本地 `ui/` 目录）；
- 消息桥接（与 `ui/app.js` 零改动对接）：
  - `WebView2 -> C++`：监听 `add_WebMessageReceived`，解析 `{ "action": "...", "payload": ... }` 后在后台工作线程分发给 `AppController::handleUIMessage(action, payloadJson)`；
  - `C++ -> WebView2`：在 `setSnapshotEmitter` / `setTelemetryEmitter` 中切回 UI 线程调用 `ExecuteScript` 触发 `window.__onAudioSplitSnapshot(...)` 和 `window.__onAudioSplitTelemetry(...)`；
  - 50 ms 定时器（`SetTimer`）调用 `_controller->pollTelemetry()` 驱动电平表刷新。
- 持久化路径：`%APPDATA%\AudioSplit\state.json`（与 macOS 导出的 JSON 预设 100% 互通）。
- 系统托盘（`Shell_NotifyIconW`）：右键菜单支持切换预设、启停引擎、显示主窗口与退出。

### 3. （可选）实现 Windows 麦克风声学校准
- 复刻 `platform/macos/room_calibrator.mm` 的纯算法部分（50 ms `180 → 1400 Hz` Chirp 首达波匹配滤波 + 21 频段正交 I/Q 锁相测频响），仅需将采集回调替换为 WASAPI `eCapture` 独占/共享录音流，通过 `engine_->calibration()` 控制信号注入，完成后向前端推送 `window.__onAudioSplitCalibration(...)` 即可。

### 4. 快速验证 Core 跨平台编译（Windows 上第一时间跑通单元测试）
```powershell
cl /std:c++17 /O2 /EHsc /utf-8 tests\test_dsp.cpp core\dsp_engine.cpp core\preset_store.cpp /Fe:test_dsp.exe
.\test_dsp.exe
```
看到 `ALL DSP & PRESET TESTS PASSED.` 即表示整个 C++17 DSP 与 JSON 内核已在 Windows 原生通过！
