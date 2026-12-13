# AudioSplit · 跨平台多音箱自由分频器

将任意两套桌面音频输出设备组合成精准时间对齐的 **2.1 低音炮系统** 或 **高/中/低自由分频系统**（支持 3 段参量 EQ、房间声学测麦校准、跨平台预设导入导出）。

现已实现 **macOS 14.2+ 原生版**，并采用核心与平台严格解耦的分层架构，可直接移植至 **Windows (WASAPI + WebView2)**。

## 在 macOS 声音菜单里切换

安装一次本项目的 AudioSplitOutput 插件，启动分频引擎后，系统会选中 **AudioSplit 双音响**。在 App 内把 A、B 指向实际音箱。系统音量键、控制中心和 App 的整体音量联动，保留两路各自的增益、延迟和硬件音量设置。

- 在系统「声音 → 输出」选择耳机、USB 声卡或内置扬声器时，分频暂停，所选设备直接播放。选回 **AudioSplit 双音响** 即可恢复。播放器请使用系统默认输出，单独指定设备的播放器在双音响模式下可能同时走直通和系统混音。
- 停止引擎或退出 App 会撤销双音响输出，并在需要时恢复最近选择的单设备。仅关闭窗口会继续在菜单栏运行。
- 虚拟输出使用 48 kHz 双声道。立体声混音排除 AudioSplit 自身，进入缓冲后再送给 A/B 分频。App 在后台维持虚拟设备，异常退出后插件会在约 10 秒内撤销该设备。
- 未安装插件时保留原来的全局分频模式。此模式下要恢复单设备播放，请先停止引擎。

## 核心特性
- **三路完全隔离 + 硬件纳秒锁相（macOS 14.2+）**：
  - Stage 1：独立 `Core Audio Process Tap` 采集系统音频（无须 BlackHole/Loopback）
  - Stage 2 & 3：独立硬件 `IOProc` 分别直驱通道 A / 通道 B，通过 `mHostTime` 纳秒锁相环（PLL）消除双设备时钟漂移（实测锁相误差 `±0.015 ms`）
- **完全自由的双通道 DSP 分频与调音**：
  - 每路独立 **高通 (HPF)** & **低通 (LPF)**（支持 `12 dB/oct BW2`、`24 dB/oct Linkwitz-Riley LR4`、`48 dB/oct LR8`）
  - 每路 **3 段参量均衡器 (Parametric EQ)**（频率、增益、Q 值可调，抑制房间驻波峰与补谷）
  - 交互式 **20 Hz – 20 kHz 对数频响画布**：直接拖拽分频点，支持联动分频与一键互换 A/B 频段
  - 4 点 Hermite 三次插值小数延迟线（`0 – 150 ms`，`0.1 ms` 步进，无高频滚降）
  - **0% – 100% 心理声学非线性整体音量**（同步 macOS 顶部菜单栏滑块）、硬件输出音量控制、等响度「纯主箱 AB 对比」与直通对比
- **内置麦克风声学校准**：
  - **⚡ 2 秒极速对延迟**：发出一组 `180 → 1400 Hz` 线性扫频脉冲，首达波匹配滤波自动测出双箱真实物理延迟差并一键锁相
  - **🎙 完整房间测麦**：延迟测量 + 21 频段（32 Hz – 6 kHz）正交锁相扫频 + 0° / 180° 合声相位对比
- **跨平台预设系统**：内置 9 套通用分频预设，支持另存、覆盖、删除及 UTF-8 JSON 导入导出（macOS 与 Windows 通用）。

## 快速构建与运行（macOS）

```bash
make test   # 测试分频、采集缓冲、预设和 macOS 插件
make package  # 生成 build/AudioSplitOutput.pkg
open build/AudioSplitOutput.pkg  # 首次安装需要管理员授权，会短暂重启音频服务
make run    # 编译签名 build/AudioSplit.app 并启动应用
```

插件安装于 `/Library/Audio/Plug-Ins/HAL/AudioSplitOutput.driver`。如要卸载，退出 AudioSplit，在 Finder 中只将这个插件移到废纸篓，然后重启 Mac。

> 首次点击「启动分频引擎」时，macOS 会弹出一次**「录屏与系统录音」**权限授权；点击测麦功能时会弹出**「麦克风」**权限授权。所有音频均仅在本机内存中实时处理，不保存或上传任何录音。

## 目录结构与 Windows 移植

- `core/` — **100% 跨平台 C++17 核心**（双精度 Biquad/LR4/LR8 滤波器、三次插值延迟线、无锁实时 DSP 引擎、零依赖 UTF-8 JSON 预设库、应用控制器）
- `ui/` — **100% 跨平台前端界面**（HTML/CSS/Canvas + `logo.svg`，内置 `WKWebView` 与 Windows `WebView2` 双桥接）
- `platform/audio_backend.h` — 跨平台音频后端抽象接口
- `platform/macos/` — macOS Core Audio Process Tap 实现、原生菜单栏窗口壳、麦克风校准器与 `AppIcon.icns`
- `platform/windows/` — Windows WASAPI 后端接口骨架与[详细 Windows 移植指南](platform/windows/PORTING_WINDOWS.md)
