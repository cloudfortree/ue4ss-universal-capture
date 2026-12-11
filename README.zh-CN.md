<div align="center">

<img src="docs/assets/logo.svg" width="160" height="160" alt="UECapture 图标" />

# UECapture

**面向虚幻引擎（`UE 4.07 – 5.8+`）的通用纯 C++ UE4SS 确定性变速录屏与逐帧锁步音频采集插件**

<p>
  <a href="README.md">English</a> &nbsp;|&nbsp;
  <a href="README.zh-CN.md"><strong>简体中文</strong></a>
</p>

<p>
  <img src="https://img.shields.io/badge/License-GPL--3.0-111111?style=flat-square&logo=gnu&logoColor=white" alt="GPL-3.0 协议" />
  <img src="https://img.shields.io/badge/Platform-Windows%20x64-111111?style=flat-square" alt="Windows x64" />
  <img src="https://img.shields.io/badge/Engine-UE%204.07%20--%205.8%2B-111111?style=flat-square&logo=unrealengine&logoColor=white" alt="Unreal Engine 4.07 - 5.8+" />
  <img src="https://img.shields.io/badge/Host-RE--UE4SS%20v3%20%2F%20v4-111111?style=flat-square" alt="RE-UE4SS v3 / v4" />
  <img src="https://img.shields.io/badge/Graphics-D3D12%20%2F%20D3D11%20Zero--Copy-111111?style=flat-square" alt="D3D12 / D3D11 显存零拷贝" />
</p>

</div>

---

> **让你的笔记本或中端显卡也能录出原生 4K（乃至更高规格）最高等级画质的任意帧数成片（只要显存足够）；也能在轻负载场景下以 3×–4× 超实时速度批量高速出片。**

**UECapture** 是一个单文件、零引擎头文件耦合的纯 C++ [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) 插件（`Mods/UECapture/dlls/main.dll`），配套 Python 自动化控制器（`host/uecap_agent.py`）与 Windows 命名管道 JSON RPC（`\\.\pipe\ue4ss_capture_<PID>`）。与只能被动跟随实时帧率抓屏的外部录屏工具不同，UECapture 深入虚幻进程内部，将 `1 次游戏主线程 Tick = 1 次 RHI Present = 精确虚拟音频样本` 严格锁步，无需游戏源码或 `.pdb` 符号即可让已发行的 UE4/UE5 作品具备离线渲染级别的录制与导演控制能力。

<div align="center">
  <img src="docs/assets/time-dilation-zh.svg" width="960" alt="UECapture 确定性慢渲染与快渲染变速管线" />
</div>

---

## 目录

- [核心能力与最大特色](#核心能力与最大特色)
- [系统架构一览](#系统架构一览)
- [解决了哪些痛点问题](#解决了哪些痛点问题)
- [尚未解决的问题与能力边界](#尚未解决的问题与能力边界)
- [快速部署与环境要求](#快速部署与环境要求)
- [典型调用方式与命令示例](#典型调用方式与命令示例)
- [直接通过命名管道 JSON RPC 调用](#直接通过命名管道-json-rpc-调用)
- [源码编译与离线门禁校验](#源码编译与离线门禁校验)
- [开源协议与第三方声明](#开源协议与第三方声明)

---

## 核心能力与最大特色

### 1. 确定性慢渲染与快渲染（将显卡算力与成片帧率彻底解耦）
- **慢渲染（离线级升格母带）**：通过 `GEngine->bUseFixedFrameRate` / `FixedFrameRate` 锁定固定仿真步长，配合有界零死锁 `GT ↔ RHI` 追赶门控与 `r.GTSyncType=1`，强制保证 `1 次逻辑 Tick = 1 次屏幕 Present`。即使轻薄本/游戏本或中端桌面显卡在开启原生 4K、影视级画质、Lumen 或路径追踪时实时帧率只有 `5–15 FPS`，依然能够输出 **0 丢帧、精确恒定帧率（CFR）的 60 FPS / 120 FPS 丝滑成片**——**前提是显卡物理显存足以容纳目标分辨率与场景渲染缓冲**；同样地，高端显卡也可借此突破实时极限（如录制超采样 4K 120 FPS 过场母带）。
- **快渲染（超实时批处理采集）**：面对轻负载镜头、动作素材库采集或批量回归预览，配置 `super_realtime_mult`（最高 `6.0×`，常用 `3.0×` / `4.0×`）并关闭垂直同步，可放开显卡满速跑出 `180–240+ FPS` 并逐帧按 `1/60 s` 严格打标，用约 `2.5–3.3` 秒现实时间高速录完 10 秒标准 60 FPS 视频（仅视频模式）。

### 2. `virtual_wasapi` 逐帧锁步音频与诚实分级校验（Tier 1 / 2 / 3）
- 传统慢放（`slomo`）或低帧率强录往往导致声音变调、断续、彻底无声或严重音画漂移。UECapture 的 `virtual_wasapi` 引擎在进程内拦截 `IAudioClient` / `IAudioRenderClient`，由绑定每一帧画面推进的虚拟时钟驱动音频合成（例如 `48 kHz / 60 FPS` 严格每帧步进 `800` 个音频样本）。
- **诚实分级报告（绝不造假）**：
  - **`Tier 1`（`tier1_verified_deterministic`）**：适用于走标准 WASAPI / 虚幻原生 `AudioMixerXAudio2` 的单流音频作品——长镜头慢渲染全程 0 丢样本、音调完全正常、0 累计漂移，支持直接无损/压缩封装进 `.mp4` / `.mkv`（`--audio-delivery mux` 或 `both`），且可通过 `--no-suppress-speakers` 保留录制期本机扬声器监听。
  - **`Tier 2` / `Tier 3`（`process_loopback`）**：当游戏使用多流音频中间件（如 Wwise / FMOD 录制中途重建流）或运行实时模式时，插件会在 `<output>.audio.json` 侧车中如实标明实际等级，并通过 `--audio-max-tier` 与 `--allow-unverified-audio-mux` 拦截越级混流，绝不把未验证音频伪装成 `Tier 1`。

### 3. 单文件零耦合纯 C++ UE4SS 插件（跨 `UE 4.07 – 5.8+`）
- 交付物仅为单个 `Mods/UECapture/dlls/main.dll`：不依赖游戏源码与 `.pdb`，静态/延迟导入表零耦合 `UE4SS.dll`、`d3d12.dll`、`dxgi.dll` 等运行库。
- 加载期与 `deploy.ps1` 离线预检阶段动态探测 RE-UE4SS 的 `10..32` 槽 `CppUserModBase` 虚表布局：
  - **16 槽 UE4SS 宿主**（v3 实验版/开发版、v4.0+）：运行完整 **`Level 2`** 模式（视频采集 + GameThread 变速渲染、CVar、HUD/淡出、镜头与 Sequencer 反射控制）。
  - **10 槽官方 UE4SS `v3.0.1` 宿主**：自动安全降级至 **`Level 1`** 模式（支持 DXGI SwapChain 实时音视频采集，跳过不兼容的反射调用，不崩溃）。
- AVX2 像素打包代码严格隔离在独立编译单元并由运行期 CPUID 守卫（非 AVX2 代码段 0 条 VEX/EVEX 泄漏指令）。

### 4. D3D12/D3D11 显存内 NVENC 零拷贝与全显卡回退链
- **显存内零拷贝（NVIDIA）**：直接从 D3D12/D3D11 SwapChain 后缓冲在显存内送入 NVENC（支持 `AV1`、`HEVC 10-bit`、`H.264`、`4:2:0` / `4:4:4`），免去 PCIe 回读 CPU 带宽开销；内置 **DLSS 帧生成（Streamline）与 FSR3 双 `DIRECT` 队列**晚注入自动鉴别机制。
- **HDR10 与 10-bit SDR 精准鉴别**：交叉验证 `IDXGISwapChain3::SetColorSpace1` 与虚幻 HDR CVar，防止在开启 Windows HDR 的桌面上把 10-bit SDR（`R10G10B10A2_UNORM`）画面误判为 HDR10 PQ 导致成片发灰发暗；真实 HDR10 场景可配合 `--preserve-hdr10` 原生直通 `BT.2020 PQ`。
- **全品牌显卡编码回退链**：自动按 `显存零拷贝 NVENC → AMD AMF → Intel QSV → Windows Media Foundation → CPU libx264/libx265` 逐级回退。

### 5. 后台无感录制、导演级镜头/序列控制与崩溃安全 LIFO 还原
- **不抢前台焦点的后台自动化**：`--launch-mode background` + `--window-mode unocclude_bottom` 将游戏窗口置于 Z 序底层保持非遮挡渲染而不抢占键鼠焦点，并自动配合 `t.IdleWhenNotForeground=0` 防止后台降帧。
- **可逆镜头与 Sequencer 控制**：支持固定三脚架、目标平滑跟随、三次 Hermite 关键帧轨道、FOV/Roll 覆写、防过场切镜（`disable_camera_cuts`），以及针对常驻/瞬态 `LevelSequence` 的 `[start_frame, end_frame)` 与 `on_new_play` 区间裁剪。
- **严格 LIFO 状态回滚**：停录、失败退出或执行 `restore-all` 时，按严格后进先出顺序还原所有 `CVar`、`r.SetRes` 分辨率、`FixedFrameRate`、`GlobalTimeDilation`、HUD 显示、镜头淡出、进程静音与序列区间修改（支持跨切图延迟排空还原）。

---

## 系统架构一览

<div align="center">
  <img src="docs/assets/architecture-zh.svg" width="960" alt="UECapture 系统架构图" />
</div>

### 完整录制会话生命周期

```mermaid
sequenceDiagram
    autonumber
    participant Agent as uecap_agent.py / 外部调用方
    participant Pipe as main.dll (命名管道服务)
    participant GT as 游戏主线程 (Level 2 桥接)
    participant GPU as DXGI 拦截与零拷贝编码
    participant Aud as virtual_wasapi / 进程回环

    Agent->>Pipe: {"op":"start", fps, codec, engine_capture_options, capture_audio}
    Pipe->>GT: 派发 Apply（FixedFrameRate、r.GTSyncType=1、CVar、镜头/序列）
    GT-->>Pipe: 跨帧回读验证 WorldDeltaSeconds 与色彩空间 Ack
    Pipe->>Aud: 挂载确定性虚拟音频时钟（或 Tier 3 进程内回环）
    loop 逐帧严格锁步（1 GameTick = 1 RHI Present）
        GT->>GPU: 有界 GT↔RHI 追赶门控（消除 tick_delta=2 合并跳帧）
        GPU->>GPU: 显存内零拷贝 / 回读管线 -> 编码第 N 帧
        GPU->>Aud: 按 (sample_rate / fps) 精确步进虚拟音频时钟
    end
    Agent->>Pipe: {"op":"wait"} / {"op":"stop"}
    Pipe->>GPU: 排空编码队列并封口视频文件
    Pipe->>Aud: 落盘 WAV 母带、写出 .audio.json（按需执行原生混流）
    Pipe->>GT: 严格 LIFO 还原所有 CVar / 帧率 / 分辨率 / 镜头 / 序列 / HUD
    Pipe-->>Agent: 返回终态遥测 JSON（帧数、丢帧、tick_delta 错配数、音频等级）
```

---

## 解决了哪些痛点问题

| 实际录制痛点 | 传统方案 / 虚幻引擎底层成因 | UECapture 的工程解法 |
| :--- | :--- | :--- |
| **原生 4K 最高画质录制卡顿、掉帧** | OBS / 显卡录屏按现实墙钟抓屏，GPU 实时只有 12 FPS 时成片必然重复帧或抽搐。 | 锁定 `FixedFrameRate` + `GT ↔ RHI` 1:1 锁步，无论实时跑 5 FPS 还是 15 FPS，成片均为 0 丢帧 60/120 FPS。 |
| **用 `slomo` 慢录导致声音变调、脱节或静音** | 游戏音频按现实系统时钟填充 WASAPI 缓冲，慢放时音画速率彻底失配。 | 进程内 `virtual_wasapi` 虚拟时钟按渲染帧数逐帧切片采样，慢渲染依然产出原速不变调的 `Tier 1` 同步音轨。 |
| **UE 5.4+ 满载录屏中段偶发跳帧（`tick_delta=2`）** | `r.VSync=0` 且 `r.GTSyncType=0` 时，仅靠 `r.OneFrameThreadLag=0` 只等 RenderThread，高负载尖峰下 RHIThread 滞后会把 2 个逻辑 Tick 合并成 1 次 Present。 | Layer-1 有界零死锁 `NotifyGameTick ↔ OnPresent` 追赶门控 + Layer-2 `r.GTSyncType=1` 录制期防护，长镜头满载 0 错配。 |
| **开启 DLSS 帧生成 / FSR3 后抓屏失败或掉驱动** | Streamline（`sl.interposer`）与 FSR3 会在晚注入时引入双活跃 `DIRECT` 队列，朴素抓屏钩子易误绑队列导致画面黑屏或 `DEVICE_REMOVED`。 | 运行期双队列节拍验证自动锁定真实呈现队列，兼容窗口尺寸变化与同进程多次连续重录。 |
| **Windows 开启 HDR 后 10-bit SDR 画面录暗发灰** | 许多游戏在 HDR 桌面下创建 `R10G10B10A2_UNORM` 但实际输出 SDR，仅按像素格式猜测会错误套用 PQ 曲线。 | 联动 `SetColorSpace1` 显式回执与虚幻 HDR CVar 交叉判定（默认 `auto`），必要时支持 `--source-color-space` 显式指定。 |
| **后台或最小化录制导致游戏停帧、抢占焦点** | 窗口被遮挡或最小化会触发 `DXGI_STATUS_OCCLUDED` 与引擎后台限帧。 | `--launch-mode background` + `--window-mode unocclude_bottom` + `t.IdleWhenNotForeground=0` 实现不抢焦点后台满速渲染。 |
| **停录或异常中断后游戏画质/镜头/静音残留污染** | 手动改分辨率、锁镜头、关 HUD 或静音后，异常退出会留下脏状态。 | 跨模块 LIFO 撤销栈在停录、出错、热重载或 `restore-all` 时自动按逆序完整还原宿主状态。 |

---

## 尚未解决的问题与能力边界

UECapture 坚持**诚实遥测、不掩盖边界**原则。正式使用前请了解当前尚未解决的问题与限制：

1. **物理显存（VRAM）容量硬上限**：
   - 慢渲染消除的是 GPU **算力吞吐（实时 FPS）**瓶颈，但**无法凭空变出显存**。如果原生 4K/8K 贴图、虚拟阴影贴图、Lumen 或路径追踪 G-Buffer 超过显卡物理显存导致系统内存换页卡死或触发 `DXGI_ERROR_DEVICE_REMOVED`，插件无法绕过硬件容量限制（`--low-vram` 与动态 `r.Streaming.PoolSize` 预算限制可尽量压缩录制端占用，但场景本身仍须放得进显存）。
2. **Wwise / FMOD 多流中间件音频与约 70–90 ms 固定管线偏移**：
   - 使用 `Wwise` / `FMOD` 且同时打开多条音频流或中途重建流的游戏，目前还无法仅凭单流 `virtual_wasapi` 实现全流确定性步进；UECapture 会自动识别并诚实降级为 **`Tier 2` / `Tier 3`（进程内回环）**（需显式传入 `--audio-max-tier tier2` 或 `tier3`，若需混流还需加 `--allow-unverified-audio-mux`），绝不虚报 `Tier 1`。
   - 即便是在已达 `Tier 1` 的虚幻原生 `AudioMixerXAudio2` 游戏中（长镜头 0 累计漂移、总样本数零误差），由于音频混音器初始缓冲管线延迟，音轨相对画面仍可能存在约 **70–90 ms 的固定常值偏移**。面向 `AudioMixer` / `Wwise` / `FMOD` 的原生 C-ABI Provider 体系（`uecap_audio_register_provider`）已预留接口，计划在后续阶段推进彻底解决。
3. **快渲染（`super_realtime_mult > 1.0`）仅支持纯视频**：
   - 确定性音频要求 `super_realtime_mult <= 1.0`；同时开启超实时快渲染与确定性音频会在启动期直接拒绝（`deterministic_audio_conflicts_with_super_realtime_dilation`）。
4. **平台、图形接口与反作弊限制**：
   - **仅支持 Windows 10/11 x64**（`Tier 3` 进程树回环需 `Windows 10 Build 20348+` 或 Windows 11）。
   - **仅支持 D3D11 / D3D12**，不支持 Vulkan、OpenGL、Linux/Proton 或主机平台。
   - **仅面向可合法加载 RE-UE4SS 的单机 / 离线虚幻作品**，**禁止**用于带内核反作弊（EAC / BattlEye / Vanguard 等）的联机网游。
   - 官方 **10 槽 UE4SS `v3.0.1`** 上插件会自动降级至 **`Level 1`**（仅保留 DXGI 视频采集；慢渲染、快渲染、镜头与序列控制等 `Level 2` 能力需使用 16 槽 UE4SS v3 实验/开发版或 v4 版本）。
5. **脱离引擎 `WorldDeltaSeconds` 的外部墙钟逻辑**：
   - 极少数游戏自定义逻辑若绕过虚幻引擎时间步长、直接读取操作系统 `QueryPerformanceCounter` / `steady_clock`，在慢渲染期间仍会按现实墙钟推进。
6. **UI / 自定义 Slate 浮层**：
   - 因采集点位于最终 SwapChain 后缓冲，`hide_hud: true` 可自动隐藏标准 `AHUD` 界面；但绕过 `AHUD::bShowHUD` 的自定义 Slate/UMG 界面仍会被录进画面，需通过游戏内置设置关闭。

---

## 快速部署与环境要求

### 环境要求
- **操作系统**：Windows 10/11 x64（建议 `Build 20348+`）
- **UE4SS 宿主**：目标游戏已安装 [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS)（推荐使用 **16 槽 UE4SS v3 实验版/开发版或 v4.0+** 以启用完整 `Level 2` 能力）
- **Python**：Python `3.10+`（用于 `host/uecap_agent.py` 控制端及 `deploy.ps1` 离线 ABI 预检）
- **FFmpeg**：将 `ffmpeg.exe` 与 `ffprobe.exe` 加入系统 `PATH`（或通过环境变量 `UECAP_FFMPEG_PATH` 指向 `ffmpeg.exe`）——用于音画混流、非 NVENC 编码回退与成片校验
- **显卡驱动**：NVIDIA 显卡建议支持 NVENC API 12.2+ 以启用显存零拷贝；AMD / Intel 显卡自动走 AMF / QSV / MF / CPU 回退链

### 一键事务化部署（`deploy.ps1`）

指向目标游戏根目录或 `ue4ss` 目录执行：

```powershell
powershell -ExecutionPolicy Bypass -File .\deploy.ps1 -GameOrUe4ssDir "C:\Games\MyUE5Game"
```

部署脚本会自动完成：
1. 自动定位游戏内的 `Binaries\Win64\ue4ss`（或扁平 `Binaries\Win64`）目录；
2. 对目标 `UE4SS.dll` 执行**只读离线 PE ABI 预检**（`uecap_verify_ue4ss_pe_abi`），提前确认目标将运行在 `Level 2`（16 槽）还是 `Level 1`（10 槽），遇不兼容宿主默认拒装（除非显式传入 `-Force`）；
3. 带回滚保护地原子部署 `Mods\UECapture\dlls\main.dll` 与 `Mods\UECapture\enabled.txt`。

---

## 典型调用方式与命令示例

启动已装载 `UECapture` 的游戏后，即可通过 `host/uecap_agent.py` 全权调度（默认自动发现游戏 PID 与命名管道，也可手动指定 `--pid <PID>` 或 `--pipe \\.\pipe\ue4ss_capture_<PID>`）。

### 1. 环境体检与硬件编码器探测
```powershell
python -X utf8 .\host\uecap_agent.py doctor
python -X utf8 .\host\uecap_agent.py status
python -X utf8 .\host\uecap_agent.py probe
```

### 2. 招牌慢渲染：原生 4K 60 FPS 最高画质 + `Tier 1` 同步音频直出成片
适合笔记本或中端显卡在重负载原生 4K / Lumen / 路径追踪下 0 丢帧录制并直接封装同步音轨：
```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\cinematic_4k60.mp4" `
  --fps 60 --duration 20 `
  --codec av1 --quality-mode master_uhq --cq 18 `
  --capture-audio --audio-mode deterministic --audio-delivery mux --audio-codec aac `
  --engine-opts-json '{"profile":"master_4k_native","fixed_fps":60,"hide_hud":true,"clear_camera_fade":"force_clear"}'
```
> **提示**：若希望录制时扬声器仍能听到实时声音，请加上 `--no-suppress-speakers`；若需要无损母带归档，可将 `--audio-delivery` 设为默认的 `wav` 或使用 `both` + `--audio-codec flac`（输出 `.mkv`）。

### 3. 快渲染：3 倍速超实时批量视频采集（仅视频）
在轻负载场景下放开显卡算力，用约 1/3 现实时间录完 `600` 帧（`10 秒 @ 60 FPS`）精确视频：
```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\fast_batch_60fps.mp4" `
  --fps 60 --max-frames 600 `
  --codec hevc --quality-mode turbo_ull `
  --engine-opts-json '{"fixed_fps":60,"super_realtime":"on","super_realtime_mult":3.0,"vsync":0}'
```

### 4. 实时游玩零拷贝录屏（HDR10 原生直通 + 进程音频）
```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\gameplay_hdr10.mp4" `
  --pacing realtime --fps 60 --duration 30 `
  --codec hevc --preserve-hdr10 `
  --capture-audio --audio-mode realtime --audio-delivery mux --audio-codec aac --allow-unverified-audio-mux
```

### 5. 后台无感拉起游戏并防遮挡录制（不抢占桌面焦点）
```powershell
python -X utf8 .\host\uecap_agent.py `
  --launch-mode background --exe "C:\Games\MyUE5Game\MyGame\Binaries\Win64\MyGame-Win64-Shipping.exe" `
  --mute-until-record `
  record -o ".\captures\bg_take.mp4" `
  --window-mode unocclude_bottom --restore-window `
  --fps 60 --duration 15 --capture-audio --audio-delivery wav `
  --engine-opts-json '{"fixed_fps":60,"hide_hud":true}'
```

### 6. 锁定机位、Sequencer 区间裁剪与一键还原
```powershell
# 锁定广角三脚架机位并拦截过场强制切镜
python -X utf8 .\host\uecap_agent.py camera-ctl --json '{"mode":"tripod","fov":65,"disable_camera_cuts":true}'

# 当匹配到名称含 BossIntro 的瞬态过场开始播放时，自动将其裁剪至 [30, 180) 帧区间
python -X utf8 .\host\uecap_agent.py sequence-ctl --json '[{"pattern":"BossIntro","start_frame":30,"end_frame":180,"on_new_play":true}]'

# 一键按 LIFO 顺序还原所有镜头、序列、CVar、分辨率与帧率修改
python -X utf8 .\host\uecap_agent.py restore-all
```

---

## 直接通过命名管道 JSON RPC 调用

任意编程语言（Python、C++、Rust、C#、Node.js）均可直接连接游戏进程对应的 Windows 命名管道 `\\.\pipe\ue4ss_capture_<PID>`，收发单行 UTF-8 JSON 消息：

```python
import json

PIPE = r"\\.\pipe\ue4ss_capture_12345"  # 替换为目标游戏 PID

def rpc(payload: dict) -> dict:
    with open(PIPE, "r+b", buffering=0) as f:
        f.write((json.dumps(payload) + "\n").encode("utf-8"))
        line = f.readline()
    return json.loads(line.decode("utf-8"))

print(rpc({"op": "status"}))
print(rpc({
    "op": "start",
    "output_path": r"C:\Captures\rpc_4k60.mp4",
    "fps": 60.0,
    "codec": "hevc",
    "pacing": "every_present",
    "max_frames": 300,
    "capture_audio": True,
    "audio_mode": "deterministic",
    "audio_delivery": "wav",
    "engine_capture_options": {"fixed_fps": 60.0, "hide_hud": True},
}))
print(rpc({"op": "wait", "timeout_ms": 60000}))
```

核心 RPC 指令包括：`status`、`probe_encoders`、`start`、`wait`、`stop`、`window_ctl`、`camera_ctl`、`camera_status`、`sequence_ctl`、`trigger_timeline`、`restore_camera`、`restore_all`、`audio_start`、`audio_stop`、`audio_status`。

---

## 源码编译与离线门禁校验

需准备 Visual Studio 2022 / 2026+（MSVC x64 C++20 工具链）、CMake、Ninja 与 Python 3.10+：

```powershell
# 编译通用 Release 纯 C++ UE4SS 插件（/MD, /W4 /WX）与离线测试集
.\build.ps1 -Config Release

# 1. 离线 PE 导入/导出表、AVX2 VEX/EVEX 隔离与 UE4SS ABI 门禁
python -X utf8 .\tests\verify_pe_and_abi.py --expect-profile ue4ss_v3_msvc143_md

# 2. 纯 C++ 游戏主线程、镜头序列与确定性音频回归测试
.\build\bin\verify_game_thread_cpp.exe
.\build\bin\verify_deterministic_audio_cpp.exe

# 3. 控制端协议与会话控制回归测试
python -X utf8 .\tests\verify_host_layer1.py
python -X utf8 .\tests\verify_capture_control.py
```

> 如需在 `verify_pe_and_abi.py` 中附加校验本机额外 `UE4SS.dll`，可设置环境变量 `UECAP_LOCAL_UE4SS_REFS`（分号分隔的 `[标签=]<路径>:<期望等级>[:<期望槽位>]`），或传入命令行参数 `--require-ue4ss <路径>:<等级>[:<槽位>]`。

---

## 开源协议与第三方声明

- **开源协议**：本项目基于 **GNU General Public License v3.0（`GPL-3.0`）** 开源，完整条款见 [LICENSE](LICENSE)。
- **第三方头文件**：`native/third_party/nvEncodeAPI.h` 保留 NVIDIA Corporation 原始 MIT 许可声明。
- **商标说明**：本项目面向 [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) 与 [FFmpeg](https://ffmpeg.org/) 生态提供互操作支持；Unreal® 为 Epic Games, Inc. 的注册商标，UECapture 为独立开源社区项目，与 Epic Games, Inc. 无任何隶属或官方背书关系。
