# MicInject

从指定的源麦克风（MIC）采集音频，经 **Microsoft APO（Audio Processing Object）** 注入到另一个目标麦克风；目标麦克风被任意应用（会议软件、录音机等）打开时，听到的是源麦克风的音频。采集与注入之间预留了可插拔的音频处理接口，默认透传，后续可接入模型实时翻译（ASR → 翻译 → TTS）等异步处理器。

```
源 MIC ──WASAPI 采集──▶ CanonicalConverter（float32 / 48 kHz / 立体声）
        ──▶ IAudioProcessor（可插拔；默认 PassThrough，可扩展 TranslateProcessor 等）
        ──▶ IAudioSink（RingSink → 共享环形缓冲；可选 WavSink 录制）
        ──▶ 共享内存 C:\ProgramData\MicInject\ring.bin
        ──▶ MicInjectApo.dll（注册为目标 MIC 的 Capture SFX APO，由 audiodg.exe 加载）
        ──▶ 目标 MIC 采集管线（应用听到注入后的音频）
```

- 采集器运行时：目标 MIC 输出注入流（源 MIC 或处理器输出）；
- 处理器/采集器暂时无新数据（如翻译模型思考中）：输出静音，不泄漏目标 MIC 原声；
- 采集器未运行或已退出（心跳超时 500 ms）：APO 透传目标 MIC 原声，对系统透明。

## 目录结构

```
APO/
├─ CMakeLists.txt              # 根 CMake 工程（MicInjectApo / MicInjector / MicInjectSelfTest）
├─ CMakePresets.json           # x64-debug / x64-release（VS 2022 生成器）
├─ include/
│  ├─ MicInjectShared.h        # 共享环形缓冲协议、路径、CLSID、共享内存创建/映射
│  ├─ MicInjectAudio.h         # WAVEFORMATEX 解析、样本读写、CanonicalConverter
│  └─ MicInjectPipeline.h      # IAudioSink / IAudioProcessor / 处理器工厂、TeeSink
├─ src/
│  ├─ apo/
│  │  ├─ MicInjectApo.h/.cpp       # APO COM 类（IAudioProcessingObject 等接口）
│  │  ├─ MicInjectApoDll.cpp       # 类工厂、DllRegisterServer/UnregisterServer
│  │  └─ MicInjectApo.def          # DLL 导出
│  └─ injector/
│     ├─ MicInjector.cpp           # CLI、设备枚举、WASAPI 采集、处理器链、状态输出
│     ├─ PassThroughProcessor.h/.cpp
│     ├─ RingSink.h/.cpp           # 环形缓冲写入 + 心跳
│     └─ WavSink.h/.cpp            # --record 落盘（48k 立体声 float32 WAV）
├─ tests/
│  └─ MicInjectSelfTest.cpp    # 离线自测（格式/环/扩展接口/APO 行为）
├─ scripts/
│  ├─ install-apo.ps1          # 管理员安装到目标 MIC
│  └─ uninstall-apo.ps1        # 管理员卸载并恢复原状态
└─ README.md
```

## 环境要求

- Windows 10/11 x64
- Visual Studio 2022（MSVC v143）+ Windows SDK 10.0.26100（仅用 SDK 用户态头文件，**不需要 WDK**）

## 构建（CMake）

```powershell
# 若 cmake 不在 PATH，使用 VS 自带 cmake（或打开 "Developer PowerShell for VS 2022"）
$cmake = "$env:ProgramFiles\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"

& $cmake --preset x64-release
& $cmake --build --preset x64-release
```

产物位于 `build\x64-release\bin\`：`MicInjectApo.dll`、`MicInjector.exe`、`MicInjectSelfTest.exe`。

- 也可直接用 Visual Studio "打开本地文件夹" 选择本目录，VS 会按 `CMakePresets.json` 加载为 CMake 工程；
- Debug 构建：`--preset x64-debug`；
- APO 目标使用静态 CRT（`/MT`）且禁用内嵌清单（`/MANIFEST:NO`），避免 audiodg 加载失败和 VC 运行时依赖。

## 离线自测

```powershell
$ctest = "$env:ProgramFiles\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\ctest.exe"
& $ctest --preset x64-release --output-on-failure
```

覆盖内容：

- 格式解析/样本读写/线性重采样（16k PCM16 → 48k、96k → 48k、24-bit、单声道复制等）；
- 环形缓冲写读、回绕、代际与单调写指针；
- 处理器扩展接口（工厂注册、透传、模拟异步突发处理器）；
- 直接 `LoadLibrary` + `DllGetClassObject` 加载 `MicInjectApo.dll`，验证 COM 接口、注册属性、格式协商、`LockForProcess`、`APOProcess`：
  - 注入 440 Hz 正弦 → 输出频率/幅度正确且不等于输入哨兵；
  - 欠载（心跳新鲜但无新帧）→ 输出静音而非透传，且不重播历史；
  - 心跳过期 → 精确透传输入（目标 MIC 原声）；
  - 16 kHz / PCM16 / 单声道、44.1 kHz / float32 / 立体声的运行时重采样与声道映射。

> 自测会临时使用真实的 `C:\ProgramData\MicInject\ring.bin`，结束后删除；请勿在注入器运行期间执行自测。

## 快速开始

### 1. 查看设备（无需管理员）

```powershell
.\build\x64-release\bin\MicInjector.exe --list
```

### 2. 安装 APO 到目标麦克风（需要管理员 PowerShell）

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install-apo.ps1 -Target "插孔麦克风 (Realtek(R) Audio)" -Dev
```

- `-Target`：目标麦克风名称（支持完整名称/唯一子串/`--list` 中的序号/端点 GUID）；
- `-Dev`：写入 `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Audio\DisableProtectedAudioDG = 1`（本地开发加载未签名 APO 所需，卸载时恢复原值/删除）；
- `-Effect SFX`（默认）或 `-Effect MFX`：个别设备采集管线若不加载 SFX，可改用 MFX 注册；
- `-BinDir`：产物目录（默认 `build\x64-release\bin`）；
- `-NoRestart`：不自动重启 Audiosrv。

脚本行为：停止 Audiosrv → 复制 `MicInjectApo.dll` 到 `%SystemRoot%\System32` → `regsvr32` 注册 COM 与 `AudioEngine\AudioProcessingObjects` → 备份端点原有值到 `%ProgramData%\MicInject\install-state.json` → 写入端点 `FxProperties` → 重启 Audiosrv。

写入的端点注册表键（`HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\Capture\{端点GUID}\FxProperties`）：

| 值名 | 含义 | 内容 |
|---|---|---|
| `{D04E05A6-594B-4FB6-A80D-01AF5EED7D1D},5` | PKEY_FX_StreamEffectClsid（SFX） | `{8F3A6C21-5B47-4D9E-A21C-7D640E9B3F51}` |
| `{D3993A3F-99C2-4402-B5EC-A92A0367664B},5` | PKEY_SFX_ProcessingModes_Supported_For_Streaming | Default / Movie / Communications / Speech |
| `{D04E05A6-...},6`、`{D3993A3F-...},6` | MFX 对应键（仅 `-Effect MFX`） | 同上 |

同时会清除端点"音频增强"禁用标记（Windows 11 存放在 `FxProperties` 的 `{1da5d803-d492-4edd-8c23-e0c0ffee7f0e},5`，旧版系统在 `Properties` 的同名值；原值均备份到 `install-state.json`，卸载时恢复）。该标记为 1 时音频引擎会跳过采集 SFX/MFX APO。

还会把端点 `Properties` 中的 `{8943b373-388c-4395-b557-bc6dbaffafdb},2`（`System.Devices.AudioDevice.RawProcessingSupported`）置为 `false`（原值备份、卸载恢复）。Chrome/Edge 的 WebRTC 在设备声明支持 RAW 处理时会以 `AUDCLNT_STREAMOPTIONS_RAW` 打开麦克风，直接绕过采集 APO；关闭该标记后浏览器采集会正常经过 MicInject。修改后需重启浏览器使其重新读取设备属性。

### 3. 运行注入器（普通权限即可）

```powershell
.\build\x64-release\bin\MicInjector.exe `
  --source "Microphone (Realtek(R) Audio)" `
  --target "插孔麦克风 (Realtek(R) Audio)" `
  --verbose
```

输出示例：

```
[stats] 已采集=142560帧(3.0s) RMS=0.0020 峰值=0.049 | 环=142560帧 | APO: 实例=1 状态=注入中 心跳=12ms 已消费=141120 欠载=0
```

确认：`APO 实例=1`、`APO 心跳` 持续更新、`状态=注入中`；此时在 Windows 声音设置或录音机中观察目标麦克风电平，应为源麦克风的声音。按 Ctrl+C 或 `--duration <秒>` 结束；结束后 APO 回到 `等待/透传`。

### 4. 卸载并恢复（管理员 PowerShell）

```powershell
powershell -ExecutionPolicy Bypass -File scripts\uninstall-apo.ps1
# 或只卸载指定设备：
powershell -ExecutionPolicy Bypass -File scripts\uninstall-apo.ps1 -Target "插孔麦克风 (Realtek(R) Audio)"
```

卸载会：恢复/移除端点 `FxProperties` 中被本 APO 修改的值与 `Disable_SysFx`、注销 COM 与 `AudioProcessingObjects`、删除 `System32\MicInjectApo.dll`、恢复 `DisableProtectedAudioDG`、清理环缓冲并重启 Audiosrv。`-Purge` 额外删除 `%ProgramData%\MicInject`（日志等）。

## MicInjector 命令行参考

| 参数 | 说明 |
|---|---|
| `--list` | 列出活动采集端点、混合格式、APO 挂载状态 |
| `--list-json <文件>` | 写 UTF-8 JSON 设备列表（供脚本解析） |
| `--source <名称\|序号\|GUID>` | 源麦克风（必填） |
| `--target <名称\|序号\|GUID>` | 目标麦克风：校验 APO 挂载状态并显示诊断（不改变注入链路） |
| `--processor <名称>` | 处理链名称，默认 `none`（透传）；扩展处理器在此选择 |
| `--processor-opt <k=v>` | 传给处理器的选项，可重复 |
| `--record <out.wav>` | 把实际注入流（48 kHz / 立体声 / float32）另存为 WAV |
| `--capture-only` | 只采集（可配合 `--record`），不写共享环形缓冲；用于单纯打开目标麦克风试听/录制其最终输出而不干扰正在运行的注入器 |
| `--duration <秒>` | 运行指定秒数后自动退出（默认 0 = 直到 Ctrl+C） |
| `--verbose` | 每 2 秒打印采集、RMS、环形缓冲、APO 状态 |

诊断字段（共享头）：`apoInstances`（加锁的 APO 实例数）、`apoState`（0 无实例 / 1 等待透传 / 2 注入中 / 3 欠载静音 / 4 错误）、`apoHeartbeatMs`（APO 最近处理时间）、`apoConsumedFrames`、`apoUnderruns`。

## 扩展：在采集与注入之间接入处理逻辑

接口定义在 `include/MicInjectPipeline.h`：

```cpp
struct AudioFormat { uint32_t sampleRate = 48000; uint16_t channels = 2; };

class IAudioSink {
public:
    virtual bool Write(const float* interleaved, uint32_t frames) = 0; // 线程安全
};

class IAudioProcessor {
public:
    virtual bool Start(const AudioFormat& fmt, IAudioSink* downstream,
                       const ProcessorOptions& opts, std::wstring* err) = 0;
    virtual void Push(const float* interleaved, uint32_t frames, int64_t ptsFrames) = 0; // 采集线程，禁止阻塞
    virtual void Flush() = 0; // 采集结束，冲刷尾部输出
    virtual void Stop() = 0;  // 停止并释放线程/模型
};
```

数据约定与契约：

- 数据流为 **48 kHz、立体声、float32 交错**（`AudioFormat`）；`ptsFrames` 为规范帧位置；
- `Push()` 在采集线程调用，**不能阻塞**（模型推理放到内部 worker 线程）；
- 处理器可**同步**输出（如透传），也可**异步、突发、变速**输出（如 ASR → 翻译 → TTS 完成后一次性写入）；下游 `TeeSink → RingSink` 线程安全；
- 心跳由注入器独立维持：处理器暂时无输出时心跳仍新鲜 → APO 输出**静音**（不会泄漏目标麦克风原声，也不会重播历史）；采集器退出后心跳过期 → APO 自动**透传**目标 MIC 原声；
- 处理器停止顺序：采集结束 → `Flush()` → `Stop()` → 关闭 RingSink/WavSink；`Flush()` 中应把缓冲的尾句推给下游并等待 worker 结束（在 `Stop()` 里 join）；
- 可用 `include/MicInjectAudio.h` 的 `CanonicalConverter` 把 TTS 输出（任意 PCM/float、声道、采样率）转回规范格式。

### 示例：注册一个实时翻译处理器（伪代码）

```cpp
#include "MicInjectPipeline.h"
#include "MicInjectAudio.h"

class TranslateProcessor final : public micinject::IAudioProcessor {
public:
    bool Start(const micinject::AudioFormat& fmt, micinject::IAudioSink* downstream,
               const micinject::ProcessorOptions& opts, std::wstring* err) override {
        downstream_ = downstream;
        worker_ = std::thread([this] { WorkerLoop(); });   // VAD/ASR/MT/TTS 都在 worker 线程
        return true;
    }
    void Push(const float* data, uint32_t frames, int64_t pts) override {
        // 仅入队，禁止阻塞采集线程
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.insert(queue_.end(), data, data + frames * 2);
    }
    void Flush() override { /* 通知 worker 冲刷尾句 */ }
    void Stop() override { /* 结束 worker 并 join */ downstream_ = nullptr; }
private:
    void WorkerLoop() {
        // 1. VAD 切句 -> ASR -> 翻译 -> TTS（输出可能是 24k 单声道等）
        // 2. 用 CanonicalConverter 把 TTS 音频转成 48k 立体声 float32
        // 3. downstream_->Write(ttsCanonical.data(), ttsFrames);  // 可突发写入
    }
    micinject::IAudioSink* downstream_ = nullptr;
    std::mutex mutex_;
    std::vector<float> queue_;
    std::thread worker_;
};

std::unique_ptr<micinject::IAudioProcessor> CreateTranslateProcessor() {
    return std::make_unique<TranslateProcessor>();
}

// 在 MicInjector 启动注册处（RegisterBuiltinProcessors 之后）：
// RegisterProcessor(L"translate", &CreateTranslateProcessor);
```

启用：`MicInjector.exe --source "<源>" --processor translate --processor-opt model=<路径> --verbose`。新增处理器源码加入 `CMakeLists.txt` 的 `MicInjector` 目标即可（自测可同样编译参与）。

## 工作原理

### 规范格式与环形缓冲

- 规范格式：`float32` 交错、2 声道、48000 Hz；
- 共享文件：`C:\ProgramData\MicInject\ring.bin`（文件后备映射，audiodg 在 session 0 也可按路径打开；目录 ACL 授予 SYSTEM / Administrators / LOCAL SERVICE / 交互用户完全控制）；
- 头部 4096 字节（`RingHeader`）：`magic/version/ringFrames(32768)/sampleRate/channels/generation`、`writePos`（单调帧计数，发布带内存屏障）、`heartbeatMs`、`producerFlags`、`sourceName`、APO 诊断字段；
- 数据区紧随头部：`RingHeader` 后为 32768 帧 × 2 声道 float；生产者单写覆盖，消费者按自身节奏读取近端数据；
- 消费者（APO）稳态保持约 30 ms 抖动缓冲；积压超过 0.5 s 追赶至最新位置；欠载停在写头输出静音，等待新帧到来后从写头继续（不重播历史）；采样率转换使用流式线性插值（48k→任意输出率），单帧向前看缺失时保持上一采样值。

### APO 行为

- `MicInjectApo.dll` 实现：`IAudioProcessingObject`、`IAudioProcessingObjectRT`、`IAudioProcessingObjectConfiguration`、`IAudioSystemEffects`（经 `IAudioSystemEffects2`）、`IUnknown`；按 COM 聚合实现非委托 `IUnknown`（audiodg 通过 `IClassFactory::CreateInstance(pUnkOuter, IID_IUnknown)` 聚合创建 APO，普通接口上的 `QueryInterface/AddRef/Release` 委托给外部 `pUnkOuter`）；
- 注册标志 `APO_FLAG_DEFAULT`（声道数/采样率/位深输入输出匹配），支持输出 float32 与 PCM16/24/32、1–8 声道、8k–192k；
- `Initialize` 兼容 `APOInitBaseStruct` / `APOInitSystemEffects` / `APOInitSystemEffects2` / `APOInitSystemEffects3`（含 discovery-only 调用）；
- `APOProcess` 实时路径：无堆分配、无锁；映射缺失时约每 300 ms 节流重试；日志仅写非实时事件（`Initialize`、`LockForProcess`、`UnlockForProcess`、环形缓冲挂接）到 `C:\ProgramData\MicInject\apo.log`；
- `DllRegisterServer` 写入 `HKLM\SOFTWARE\Classes\CLSID\{CLSID}\InprocServer32`（`ThreadingModel=Both`）与 `HKLM\SOFTWARE\Classes\AudioEngine\AudioProcessingObjects\{CLSID}`（属性与本机现有 APO 条目一致）。

### 状态与数据语义

| 条件 | APO 输出 | `apoState` |
|---|---|---|
| 采集器未运行 / 心跳超过 500 ms / 无环映射 | 透传输入（不修改） | 1 等待/透传 |
| 心跳新鲜，环形缓冲有新帧 | 注入流（重采样/声道映射/样本格式转换） | 2 注入中 |
| 心跳新鲜，但缓冲无新帧（含翻译模型停顿） | 静音（不泄漏目标麦克风原声） | 3 欠载 |
| 未锁定或无实例 | - | 0 无实例 |

## 排查

- **APO 未生效**：
  1. 看 `MicInjector --list` 中目标是否显示 `SFX=MicInject`（或 `MFX=MicInject`）；
  2. 看 `C:\ProgramData\MicInject\apo.log` 是否有 `Initialize OK` / `LockForProcess` / `Ring attached`；没有记录通常表示 audiodg 未加载 DLL（未签名且未设置 `DisableProtectedAudioDG=1`、服务未重启、DLL 路径/权限问题）；
  3. 确认端点 `FxProperties` 下的音频增强禁用标记 `{1da5d803-d492-4edd-8c23-e0c0ffee7f0e},5` 不存在或为 0（该值为 1 时引擎会跳过采集 APO；重新运行安装脚本会备份并清除）；
  4. **Chrome/Edge WebRTC 无效**：浏览器检测到设备 `RawProcessingSupported=true` 时会用 RAW 模式打开麦克风从而绕过 APO（`apo.log` 只有 `Initialize OK`、没有 `LockForProcess`）。安装脚本已把端点 `Properties` 的 `{8943b373-388c-4395-b557-bc6dbaffafdb},2` 置为 `false`；若仍无效请重启浏览器，或重新运行安装脚本后重启浏览器；
  5. 确认目标麦克风在应用中以"默认"处理模式使用（部分应用的"原始/Raw"模式会绕过 APO）；
  6. 某些设备的采集 SFX 链不生效时可重装为 MFX：`install-apo.ps1 -Target "<目标>" -Effect MFX -Dev`（先卸载或直接重装，卸载会清理两个键）；
  7. APO 连续失败 10 次会被系统在端点属性写 `PKEY_Endpoint_Disable_SysFx = 1` 禁用：重新运行安装脚本会清除该标记（原值备份），修复后再试；
  8. 修改注册表后需重启 Windows Audio 服务（脚本已做）或重启系统。
- **验证目标麦克风输出**：注入器运行时另开一个终端执行 `MicInjector.exe --source "<目标>" --capture-only --duration 4 --record out.wav --verbose`，打开目标麦克风并录制其实际输出用于与源端 RMS/峰值比对；`--capture-only` 不会写环形缓冲，不影响正在运行的注入器。
- **注入器报共享缓冲权限错误**：检查 `C:\ProgramData\MicInject` 的 ACL 是否包含 `LOCAL SERVICE` 完全控制（以管理员运行一次注入器或安装脚本即可重建）；`apo.log` 无法写入同样源于目录不存在或权限不足。
- **处理器相关**：欠载状态频繁 → 处理器输出节奏不足或模型延迟过高，查看 `--verbose` 中 `欠载` 计数；`--record out.wav` 可录制实际注入流用于离线核对。
- **自测失败**：确认不在注入器运行期间执行；查看 `apo.log` 尾部与自测输出行号。

## 签名、限制与注意事项

- **本地开发模式**：`MicInjectApo.dll` 未做 Authenticode/WHQL 签名，需 `DisableProtectedAudioDG=1`（`install-apo.ps1 -Dev`）才能在 audiodg 中加载；卸载脚本会恢复该键。
- **正式分发**：生产 APO 需走微软硬件开发者计划（attestation/WHQL 签名）并以组件化 APO INF（Windows 11 `Class=AudioProcessingObject`）部署；本项目的手工注册方式仅适合本机开发/验证。
- 安装期间目标端点原有的 SFX/MFX APO 会被替换（原值已备份、卸载恢复）；不同端点可分别安装，状态记录在 `install-state.json`。
- 多个应用同时采集目标麦克风时各自实例共享同一环形缓冲并按各自节奏独立消费（每个实例有独立游标和 30 ms 抖动缓冲），互不干扰。
- 采集器异常退出后最长 500 ms 内 APO 回到透传，不会持续屏蔽目标麦克风。

## 参考

- [Implementing Audio Processing Objects (Microsoft Learn)](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/implementing-audio-processing-objects)
- [Windows 11 APIs for Audio Processing Objects](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/windows-11-apis-for-audio-processing-objects)
- [PKEY_FX_StreamEffectClsid](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/pkey-fx-streameffectclsid)
- [PKEY_SFX_ProcessingModes_Supported_For_Streaming](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/pkey-sfx-processingmodes-supported-for-streaming)
- [Audio Processing Object Architecture](https://learn.microsoft.com/en-us/windows-hardware/drivers/audio/audio-processing-object-architecture)
- [Windows Audio Processing Objects (SwapAPO sample)](https://github.com/microsoft/Windows-driver-samples/tree/main/audio/sysvad)
