# AudioSplit · 跨平台多音箱自由分频器

将任意两套桌面音频输出设备组合成精准时间对齐的 **2.1 低音炮系统** 或 **高/中/低自由分频系统**（支持 3 段参量 EQ、房间声学测麦校准、跨平台预设导入导出）。

现已完整实现 **macOS 14.2+ 原生版（免第三方虚拟声卡驱动）**，并采用核心与平台严格解耦的分层架构，可直接移植至 **Windows (WASAPI + WebView2)**。

## 核心特性
- **三路完全隔离 + 硬件纳秒锁相（macOS 14.2+）**：
  - Stage 1：独立 `Core Audio Process Tap` 采集系统音频（免虚拟声卡，无须 BlackHole/Loopback）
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
make test   # 运行跨平台 DSP 滤波器、延迟线与 JSON 预设单元测试
make run    # 编译签名 build/AudioSplit.app 并启动应用
```

> 首次点击「启动分频引擎」时，macOS 会弹出一次**「录屏与系统录音」**权限授权；点击测麦功能时会弹出**「麦克风」**权限授权。所有音频均仅在本机内存中实时处理，不保存或上传任何录音。

## 目录结构与 Windows 移植

- `core/` — **100% 跨平台 C++17 核心**（双精度 Biquad/LR4/LR8 滤波器、三次插值延迟线、无锁实时 DSP 引擎、零依赖 UTF-8 JSON 预设库、应用控制器）
- `ui/` — **100% 跨平台前端界面**（HTML/CSS/Canvas + `logo.svg`，内置 `WKWebView` 与 Windows `WebView2` 双桥接）
- `platform/audio_backend.h` — 跨平台音频后端抽象接口
- `platform/macos/` — macOS Core Audio Process Tap 实现、原生菜单栏窗口壳、麦克风校准器与 `AppIcon.icns`
- `platform/windows/` — Windows WASAPI 后端接口骨架与[详细 Windows 移植指南](platform/windows/PORTING_WINDOWS.md)
