<div align="center">

<img src="docs/assets/logo.svg" width="160" height="160" alt="UECapture Logo" />

# UECapture

**Universal Pure-C++ RE-UE4SS Mod for Deterministic Video & Sample-Exact Audio Capture in Unreal Engine (`UE 4.07 – 5.8+`)**

<p>
  <a href="README.md"><strong>English</strong></a> &nbsp;|&nbsp;
  <a href="README.zh-CN.md">简体中文</a>
</p>

<p>
  <img src="https://img.shields.io/badge/License-GPL--3.0-111111?style=flat-square&logo=gnu&logoColor=white" alt="GPL-3.0 License" />
  <img src="https://img.shields.io/badge/Platform-Windows%20x64-111111?style=flat-square" alt="Windows x64" />
  <img src="https://img.shields.io/badge/Engine-UE%204.07%20--%205.8%2B-111111?style=flat-square&logo=unrealengine&logoColor=white" alt="Unreal Engine 4.07 - 5.8+" />
  <img src="https://img.shields.io/badge/Loader-RE--UE4SS%20%2F%20Proxy%20DLL-111111?style=flat-square" alt="RE-UE4SS or Proxy DLL Loader" />
  <img src="https://img.shields.io/badge/Graphics-D3D12%20%2F%20D3D11%20Zero--Copy-111111?style=flat-square" alt="D3D12 / D3D11 Zero-Copy" />
</p>

</div>

---

> [!IMPORTANT]
> **In-Process Mod / DLL Loader Required**: **UECapture is an in-process pure C++ DLL (`Mods/UECapture/dlls/main.dll`)**, not a standalone desktop `.exe` recorder. It is **best loaded into the target Unreal Engine game via [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS)** (a **16-slot UE4SS v3 dev/experimental or v4.0+ build** is recommended for full `Level 2` slow-render, camera, and Sequencer control; official 10-slot UE4SS `v3.0.1` loads in `Level 1` SwapChain-only mode), **or via another custom plugin / proxy DLL with equivalent in-process loading capability** (since `main.dll` has no static `UE4SS.dll` import dependency and exports standalone C entry points `uecap_initialize` / `uecap_shutdown` / `uecap_command_json` / `uecap_notify_game_tick`). Once loaded, drive captures with `host/uecap_agent.py` or Named Pipe JSON RPC.

> **Capture native 4K (or higher) max-quality, arbitrary-FPS Unreal Engine footage even on a laptop or mid-range GPU — as long as your VRAM fits the scene — or accelerate lightweight batch captures at 3×–4× real-time speed.**

Unlike external screen recorders that passively sample whatever your GPU can render in real time, **UECapture** runs in-process inside UE4/UE5 games (typically via RE-UE4SS, or an equivalent custom loader / proxy DLL) to lock `1 GameThread Tick = 1 RHI Present = Exact Virtual Audio Samples`, turning shipped games into deterministic, offline-grade capture pipelines without source code or debug symbols.

---

## Table of Contents

- [Quick Start & Installation (RE-UE4SS / Custom Loader)](#quick-start--installation-re-ue4ss--custom-loader)
- [Core Capabilities & Highlights](#core-capabilities--highlights)
- [Architecture Overview](#architecture-overview)
- [Problems UECapture Solves](#problems-uecapture-solves)
- [Current Limitations & Unsolved Problems](#current-limitations--unsolved-problems)
- [Usage & Invocation Recipes](#usage--invocation-recipes)
- [Direct Named Pipe JSON RPC](#direct-named-pipe-json-rpc)
- [Building from Source & Verification](#building-from-source--verification)
- [License & Third-Party Notices](#license--third-party-notices)

---

## Quick Start & Installation (RE-UE4SS / Custom Loader)

### 1. Prerequisites
- **OS**: Windows 10/11 x64 (`Build 20348+` recommended for `Tier 3` Process-Tree Loopback)
- **In-Process Loader (RE-UE4SS Recommended, or Custom Plugin / Proxy DLL)**:
  - **Recommended (`Level 2`, full features)**: Install a 16-slot [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) v3 dev/experimental or **v4.0+** build into the target game — enables GameThread slow-render/fast-render lockstep, CVar control, HUD/fade toggles, Camera, and Sequencer reflection.
  - **Compatible fallback (`Level 1`, video/audio capture)**: Official 10-slot RE-UE4SS `v3.0.1` loads in `Level 1` mode (DXGI SwapChain video & audio capture without GameThread reflection).
  - **Alternative custom loader / proxy DLL**: Because `Mods/UECapture/dlls/main.dll` has no static `UE4SS.dll` import coupling, any custom in-process plugin or proxy DLL with equivalent loading capability can `LoadLibraryW` it and call `uecap_initialize` / `uecap_command_json` / `uecap_shutdown` (and optionally `uecap_notify_game_tick` if driving engine ticks externally).
- **Python**: Python `3.10+` (for `host/uecap_agent.py` CLI and `deploy.ps1` offline PE ABI preflight)
- **FFmpeg**: `ffmpeg.exe` and `ffprobe.exe` on `PATH` (or set `UECAP_FFMPEG_PATH` pointing to `ffmpeg.exe`) — used for audio muxing, non-NVENC fallback encoding, and output verification
- **GPU**: NVIDIA GPU with NVENC API 12.2+ for In-VRAM Zero-Copy (AMD/Intel/older drivers automatically fall back to AMF / QSV / Media Foundation / CPU)

### 2. Deploy UECapture into Your Game's UE4SS Folder

#### Option A — 1-Command Transactional Deployment (Recommended)
Run `deploy.ps1` pointing to either your game's root folder or its `ue4ss` directory:

```powershell
powershell -ExecutionPolicy Bypass -File .\deploy.ps1 -GameOrUe4ssDir "C:\Games\MyUE5Game"
```

What `deploy.ps1` does automatically:
1. Locates the game's `Binaries\Win64\ue4ss` (or flat `Binaries\Win64`) UE4SS installation.
2. Runs a **read-only offline PE ABI preflight** against the target `UE4SS.dll` (`uecap_verify_ue4ss_pe_abi`), reporting whether the host runs in `Level 2` (16-slot) or `Level 1` (10-slot) and refusing incompatible `UE4SS.dll` binaries unless `-Force` is specified.
3. Atomically copies `Mods\UECapture\dlls\main.dll` and `Mods\UECapture\enabled.txt` with rollback-safe backup.

#### Option B — Manual UE4SS Mod Placement
Copy the `Mods\UECapture\` folder from this repository into your game's UE4SS `Mods\` directory so the layout looks like:

```text
<GameRoot>\<Project>\Binaries\Win64\ue4ss\Mods\UECapture\
├── dlls\
│   └── main.dll
└── enabled.txt
```
*(For flat UE4SS installs where `UE4SS.dll` sits directly in `Binaries\Win64\`, place `UECapture\` under `Binaries\Win64\Mods\`.)*

### 3. Verify Mod Loading
Launch your game normally (with RE-UE4SS or your custom loader active), then run:

```powershell
python -X utf8 .\host\uecap_agent.py doctor
python -X utf8 .\host\uecap_agent.py status
```

If loaded cleanly, `status` returns live JSON showing `bridge_level` (`2` or `1`), active D3D12/D3D11 SwapChain resolution/format, and GPU capabilities.

---

## Core Capabilities & Highlights

<div align="center">
  <img src="docs/assets/time-dilation-en.svg" width="960" alt="UECapture Deterministic Slow-Render and Fast-Render Time Dilation" />
</div>

### 1. Deterministic Slow-Render & Fast-Render Time Dilation
- **Slow-Render (Offline-Grade Quality on Any Sufficient-VRAM GPU)**: Locks Unreal's simulation step (`GEngine->bUseFixedFrameRate` / `FixedFrameRate`) to your exact target framerate (e.g., `60`, `120`, or custom FPS) and enforces `1 GameTick = 1 RHI Present` through a bounded, zero-deadlock `GT ↔ RHI` catch-up gate plus `r.GTSyncType=1`. Even if a laptop GPU or mid-range card renders native 4K Cinematic / Lumen / Path-Traced frames at `5–15 FPS` in real time, the output video is a zero-drop, constant-framerate `60 FPS` or `120 FPS` master — **provided physical GPU VRAM can hold the target resolution and scene buffers**. High-end workstations can likewise push past real-time ceilings (e.g., supersampled 4K120 cinematics).
- **Fast-Render (Super-Realtime Batch Capture)**: On lightweight scenes, motion-reference datasets, or automated regression previews, set `super_realtime_mult` (up to `6.0×`, e.g., `3.0×` or `4.0×`) with VSync disabled to let the GPU render uncapped (`180–240+ FPS`) while stamping every frame at exact `1/60 s` intervals — finishing a 10-second 60 FPS video in ~`2.5–3.3` wall-clock seconds (video-only mode).

### 2. Sample-Exact Lockstep Audio (`virtual_wasapi`) & Honest Tier 1/2/3 Verification
- Ordinary `slomo` or slow-rendering either drops audio, stretches pitch, or drifts wildly out of sync. UECapture's `virtual_wasapi` engine intercepts `IAudioClient` / `IAudioRenderClient` in-process and drives audio synthesis from a deterministic virtual clock synchronized to each rendered video frame (e.g., exactly `800 samples/frame` at `48 kHz / 60 FPS`).
- **Honest Verification Tiers**:
  - **`Tier 1` (`tier1_verified_deterministic`)**: Verified single-stream WASAPI / Unreal `AudioMixerXAudio2` lockstep capture — zero dropped samples, normal pitch, zero cumulative drift across long slow-render takes, eligible for lossless/compressed `.mp4` / `.mkv` muxing (`--audio-delivery mux` or `both`), plus optional live hardware speaker monitoring (`--no-suppress-speakers`).
  - **`Tier 2` / `Tier 3` (`process_loopback`)**: When a title uses multi-stream middleware (such as Wwise/FMOD recreating streams mid-session) or runs in real-time mode, UECapture transparently reports the actual tier in `<output>.audio.json` and enforces `--audio-max-tier` / `--allow-unverified-audio-mux` rather than misreporting an unverified stream as `Tier 1`.

### 3. Single-Binary Zero-Coupling Pure C++ UE4SS Mod (`UE 4.07 – 5.8+`)
- One compiled DLL (`Mods/UECapture/dlls/main.dll`) requires **zero** game source code, **zero** `.pdb` symbols, and **zero** static `UE4SS.dll` / `d3d12.dll` / `dxgi.dll` import coupling.
- Dynamically probes `10..32` `CppUserModBase` vtable slots across RE-UE4SS v3 and v4 builds (`Level 2` on 16-slot hosts; safe automatic `Level 1` on 10-slot `v3.0.1` hosts).
- AVX2 pixel-packing kernels are compiled into an isolated translation unit behind runtime CPUID checks (`0` leaked VEX/EVEX instructions in non-AVX2 code).

### 4. In-VRAM D3D12/D3D11 NVENC Zero-Copy & Cross-Vendor Encoder Cascade
- **In-VRAM Zero-Copy (NVIDIA)**: Captures directly from the D3D12/D3D11 SwapChain backbuffer in GPU memory to NVENC (`AV1`, `HEVC 10-bit`, `H.264`, `4:2:0` / `4:4:4`) without CPU readback overhead, with automatic **DLSS Frame Generation (`Streamline`) / FSR3 dual-`DIRECT`-queue** late-attach detection.
- **True HDR10 vs. 10-Bit SDR Discrimination**: Verifies `IDXGISwapChain3::SetColorSpace1` and Unreal HDR CVars so 10-bit SDR (`R10G10B10A2_UNORM`) titles running on an HDR-enabled Windows desktop are not mis-tagged as dark `BT.2020 PQ` video, while genuine HDR10 (`--preserve-hdr10`) passes through cleanly.
- **Automatic Cross-Vendor Fallback Cascade**: Seamlessly falls back from in-VRAM NVENC → AMD AMF (`hevc_amf`/`h264_amf`) → Intel QSV → Windows Media Foundation → CPU `libx264`/`libx265` via FFmpeg.

### 5. Background Non-Intrusive Automation, Director Controls & Crash-Safe LIFO Restore
- **Background Capture Without Focus Stealing**: `host/uecap_agent.py --launch-mode background` + `--window-mode unocclude_bottom` keeps the game window unoccluded at the bottom of the Z-order without hijacking foreground focus, combined with `t.IdleWhenNotForeground=0` to prevent background frame throttling.
- **Reversible Camera & Sequencer Director API**: Lock tripods, smooth actor tracking, cubic Hermite keyframe paths, FOV/roll overrides, anti-cut suppression (`disable_camera_cuts`), and LevelSequence `[start, end)` / `on_new_play` range clipping (`camera-ctl` & `sequence-ctl`).
- **Strict LIFO State Restoration**: Every modified CVar, `r.SetRes` resolution, `FixedFrameRate`, `GlobalTimeDilation`, HUD visibility, camera fade, WASAPI mute state, and Sequencer range is restored in strict Last-In-First-Out order on session stop or `restore-all` (with deferred recovery across map travel).

---

## Architecture Overview

<div align="center">
  <img src="docs/assets/architecture-en.svg" width="960" alt="UECapture Architecture Diagram" />
</div>

### End-to-End Capture Session Lifecycle

```mermaid
sequenceDiagram
    autonumber
    participant Agent as uecap_agent.py / RPC Client
    participant Pipe as main.dll (Named Pipe)
    participant GT as GameThread (Level 2 Bridge)
    participant GPU as DXGI Hook & NVENC/FFmpeg
    participant Aud as virtual_wasapi / Loopback

    Agent->>Pipe: {"op":"start", fps, codec, engine_capture_options, capture_audio}
    Pipe->>GT: Enqueue Apply (FixedFrameRate, r.GTSyncType=1, CVars, Camera/Seq)
    GT-->>Pipe: Cross-frame WorldDeltaSeconds & HDR Ack
    Pipe->>Aud: Arm deterministic virtual clock (or Tier 3 loopback)
    loop Every Frame (1 GameTick = 1 RHI Present)
        GT->>GPU: Bounded GT↔RHI catch-up gate (prevents tick_delta=2)
        GPU->>GPU: In-VRAM Zero-Copy / Readback -> Encode Frame N
        GPU->>Aud: Step virtual clock by exact (sample_rate / fps) samples
    end
    Agent->>Pipe: {"op":"wait"} / {"op":"stop"}
    Pipe->>GPU: Drain encoder ring & close video container
    Pipe->>Aud: Flush WAV master & emit .audio.json (+ native mux if requested)
    Pipe->>GT: Strict LIFO Restore (CVars, FixedFrameRate, Camera, Seq, HUD)
    Pipe-->>Agent: Final telemetry JSON (frames, drops, tick_delta_mismatches, audio tier)
```

---

## Problems UECapture Solves

| Real-World Pain Point | Root Cause in Standard Recorders / Unreal | How UECapture Solves It |
| :--- | :--- | :--- |
| **4K Ultra / Path Tracing stutters & drops frames** | External recorders (OBS, ShadowPlay) sample wall-clock time; when the GPU renders at 12 FPS, recordings either duplicate frames or stutter. | Locks `GEngine->FixedFrameRate` + `GT ↔ RHI` 1:1 lockstep so every rendered frame is encoded cleanly at exact target CFR (`60`/`120` FPS). |
| **`slomo` ruins game audio pitch or breaks sync** | Unreal's real-time audio mixer drains against wall-clock WASAPI buffers, causing pitched-down, choppy, or silent soundtracks. | `virtual_wasapi` intercepts Win32 WASAPI inside the process and steps audio strictly per rendered frame (`Tier 1`, normal pitch, zero cumulative drift). |
| **UE 5.4+ mid-session `tick_delta=2` micro-skips** | Under 4K GPU saturation with `r.VSync=0` & `r.GTSyncType=0`, `r.OneFrameThreadLag=0` only waits on RenderThread, allowing RHIThread overlap where 2 GameTicks coalesce into 1 Present. | Layer-1 bounded zero-deadlock `NotifyGameTick ↔ OnPresent` catch-up gate + Layer-2 `r.GTSyncType=1` CVar guard (verified over multi-thousand-frame 4K60 runs). |
| **DLSS Frame Gen / FSR3 capture crashes or freezes** | Streamline (`sl.interposer`) & FSR3 introduce a second active `DIRECT` queue after late mod attach, breaking naive SwapChain queue assumptions. | Runtime multi-queue cadence proof detects dual-active `DIRECT` queues safely and avoids `DXGI_ERROR_DEVICE_REMOVED` across resizes and sessions. |
| **Dim/dark recordings on Windows HDR desktops** | Many games create `R10G10B10A2_UNORM` 10-bit SDR SwapChains while Windows HDR is enabled; blind format heuristics falsely tag them as HDR10 PQ. | Cross-checks explicit `IDXGISwapChain3::SetColorSpace1` + Unreal HDR CVars (`auto` default) with manual `--source-color-space` override. |
| **Background capture freezes or steals focus** | Minimizing/occluding a DXGI window triggers `DXGI_STATUS_OCCLUDED` and `t.IdleWhenNotForeground`, pausing rendering. | `--launch-mode background` + `--window-mode unocclude_bottom` + `t.IdleWhenNotForeground=0` keeps rendering alive without stealing user focus. |
| **Dirty game state left after recording or abort** | Manual console commands (`r.SetRes`, `FixedFrameRate`, HUD toggle, camera overrides) stay stuck after crashes or stops. | Strict cross-module LIFO undo stack restores all overrides automatically on stop, failure, hot-reload, or `restore-all`. |

---

## Current Limitations & Unsolved Problems

UECapture is built around **honest telemetry** rather than hiding edge cases. Please review what is **not** solved yet before deploying:

1. **Physical GPU VRAM Capacity Ceiling**:
   - Slow-render eliminates GPU *compute throughput (FPS)* bottlenecks, **not physical VRAM capacity limits**. If native 4K/8K textures, virtual shadow maps, Lumen, or Path Tracing G-Buffers exceed your GPU's VRAM and trigger OS paging stalls or `DXGI_ERROR_DEVICE_REMOVED`, UECapture cannot manufacture more VRAM (`--low-vram` reduces capture-side overhead, and `EngineGtController` dynamically caps `r.Streaming.PoolSize`, but the scene still must fit).
2. **Wwise / FMOD Multi-Stream Audio & Sub-100 ms Constant Pipeline Offset**:
   - Titles using third-party middleware (`Wwise` / `FMOD`) that open multiple concurrent audio endpoints or recreate streams mid-session cannot currently be stepped deterministically via single-stream `virtual_wasapi`. UECapture detects this automatically and downgrades honestly to **`Tier 2` / `Tier 3` (`process_loopback`)** rather than claiming `Tier 1`. (Use `--audio-max-tier tier2` or `tier3`, plus `--allow-unverified-audio-mux` if muxing is desired.)
   - Even on verified `Tier 1` `AudioMixerXAudio2` titles (which achieve `0` cumulative drift and exact sample counts across long slow-render clips), a **constant ~70–90 ms initial mixer buffer latency offset** relative to video can remain. Native C-ABI audio provider plugins (`uecap_audio_register_provider`) for `AudioMixer`, `Wwise`, and `FMOD` are planned to eliminate both limitations.
3. **Fast-Render (`super_realtime_mult > 1.0`) Is Video-Only**:
   - Deterministic audio requires `super_realtime_mult <= 1.0`. Combining deterministic audio with `super_realtime_mult > 1.0` is rejected up front (`deterministic_audio_conflicts_with_super_realtime_dilation`).
4. **Platform, Graphics API & Anti-Cheat Scope**:
   - **Windows 10/11 x64 only** (`Windows 10 Build 20348+` / Windows 11 required for `Tier 3` WASAPI Process-Tree Loopback).
   - **D3D11 and D3D12 only** (no Vulkan, OpenGL, Linux/Proton, or console support).
   - **Single-player / offline Unreal Engine titles permitting in-process mod or proxy-DLL loading** — do **not** use with online multiplayer games protected by kernel anti-cheat (EAC, BattlEye, Vanguard, etc.).
   - On official **10-slot UE4SS `v3.0.1`** (or when loaded by a proxy DLL without a UE4SS Level-2 reflection host), UECapture runs in **`Level 1`** (DXGI SwapChain capture works; `Level 2` built-in GameThread slow-render/camera/sequencer reflection requires a 16-slot UE4SS v3 dev/experimental or v4 build, or an external GameThread driver).
5. **Non-Engine Wall-Clock Game Timers**:
   - Rare game-specific systems that read OS wall clocks (`QueryPerformanceCounter` / `std::chrono::steady_clock`) directly instead of Unreal's `WorldDeltaSeconds` will advance at real wall-clock speed during slow-render.
6. **HUD / Custom Slate Overlays**:
   - Because UECapture records the final presented SwapChain backbuffer, `hide_hud: true` hides standard Unreal `AHUD` layers, whereas custom Slate/UMG overlays that bypass `AHUD::bShowHUD` remain visible unless toggled off in-game.

---

## Usage & Invocation Recipes

Once the game is running with `UECapture` loaded, drive everything through `host/uecap_agent.py` (auto-discovers the active game PID/pipe, or pass `--pid <PID>` / `--pipe \\.\pipe\ue4ss_capture_<PID>`).

### 1. Health Audit & Hardware Encoder Probe
```powershell
python -X utf8 .\host\uecap_agent.py doctor
python -X utf8 .\host\uecap_agent.py status
python -X utf8 .\host\uecap_agent.py probe
```

### 2. Flagship Slow-Render: Native 4K 60 FPS Ultra + Sample-Exact `Tier 1` Audio Mux
Ideal for laptops or mid-range GPUs capturing heavy 4K / Lumen / Path-Traced scenes with zero dropped frames and pitch-accurate audio:
```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\cinematic_4k60.mp4" `
  --fps 60 --duration 20 `
  --codec av1 --quality-mode master_uhq --cq 18 `
  --capture-audio --audio-mode deterministic --audio-delivery mux --audio-codec aac `
  --engine-opts-json '{"profile":"master_4k_native","fixed_fps":60,"hide_hud":true,"clear_camera_fade":"force_clear"}'
```
> **Tip**: Pass `--no-suppress-speakers` if you want to hear live monitoring audio during capture, or `--audio-delivery wav` (default) / `--audio-delivery both` with `--audio-codec flac` (`.mkv`) for uncompressed lossless archival.

### 3. Fast-Render: Super-Realtime 3× Batch Video Capture (Video-Only)
Uncaps lightweight scenes to finish a `600`-frame (`10 s @ 60 FPS`) clip in a fraction of wall-clock time:
```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\fast_batch_60fps.mp4" `
  --fps 60 --max-frames 600 `
  --codec hevc --quality-mode turbo_ull `
  --engine-opts-json '{"fixed_fps":60,"super_realtime":"on","super_realtime_mult":3.0,"vsync":0}'
```

### 4. Real-Time Zero-Copy Gameplay Capture (HDR10 Passthrough + Process Audio)
```powershell
python -X utf8 .\host\uecap_agent.py record `
  -o ".\captures\gameplay_hdr10.mp4" `
  --pacing realtime --fps 60 --duration 30 `
  --codec hevc --preserve-hdr10 `
  --capture-audio --audio-mode realtime --audio-delivery mux --audio-codec aac --allow-unverified-audio-mux
```

### 5. Non-Intrusive Background Launch & Unoccluded Capture
Launch a UE game directly in the background without stealing your active desktop focus:
```powershell
python -X utf8 .\host\uecap_agent.py `
  --launch-mode background --exe "C:\Games\MyUE5Game\MyGame\Binaries\Win64\MyGame-Win64-Shipping.exe" `
  --mute-until-record `
  record -o ".\captures\bg_take.mp4" `
  --window-mode unocclude_bottom --restore-window `
  --fps 60 --duration 15 --capture-audio --audio-delivery wav `
  --engine-opts-json '{"fixed_fps":60,"hide_hud":true}'
```

### 6. Camera Lock, Sequencer Range Clipping & Emergency State Restore
```powershell
# Lock a wide tripod camera and suppress cutscene camera cuts
python -X utf8 .\host\uecap_agent.py camera-ctl --json '{"mode":"tripod","fov":65,"disable_camera_cuts":true}'

# Clip transient LevelSequence playback to frames [30, 180) whenever a matching sequence starts
python -X utf8 .\host\uecap_agent.py sequence-ctl --json '[{"pattern":"BossIntro","start_frame":30,"end_frame":180,"on_new_play":true}]'

# Immediately restore all camera, sequencer, CVar, resolution, and FixedFrameRate overrides (LIFO)
python -X utf8 .\host\uecap_agent.py restore-all
```

---

## Direct Named Pipe JSON RPC

Any language (Python, C++, Rust, C#, Node.js) can control UECapture directly over the per-process Win32 Named Pipe `\\.\pipe\ue4ss_capture_<PID>` using newline-delimited UTF-8 JSON requests:

```python
import json

PIPE = r"\\.\pipe\ue4ss_capture_12345"  # Replace with target game PID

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

Core RPC operations: `status`, `probe_encoders`, `start`, `wait`, `stop`, `window_ctl`, `camera_ctl`, `camera_status`, `sequence_ctl`, `trigger_timeline`, `restore_camera`, `restore_all`, `audio_start`, `audio_stop`, `audio_status`.

---

## Building from Source & Verification

Requires Visual Studio 2022 / 2026+ (MSVC x64 C++20 toolset), CMake, Ninja, and Python 3.10+:

```powershell
# Build universal Release pure C++ UE4SS Mod (/MD, /W4 /WX) + test targets
.\build.ps1 -Config Release

# 1. Offline PE import/export, AVX2 VEX/EVEX isolation & UE4SS ABI gate
python -X utf8 .\tests\verify_pe_and_abi.py --expect-profile ue4ss_v3_msvc143_md

# 2. Pure C++ GameThread, Camera/Sequencer, and Deterministic Audio regression suites
.\build\bin\verify_game_thread_cpp.exe
.\build\bin\verify_deterministic_audio_cpp.exe

# 3. Host agent protocol & lifecycle control tests
python -X utf8 .\tests\verify_host_layer1.py
python -X utf8 .\tests\verify_capture_control.py
```

> To include your own machine-local `UE4SS.dll` binaries in `verify_pe_and_abi.py`, set `UECAP_LOCAL_UE4SS_REFS` (semicolon-separated `[label=]<path>:<expected_level>[:<expected_slots>]`) or pass `--require-ue4ss <path>:<level>[:<slots>]`.

---

## License & Third-Party Notices

- **License**: Distributed under the **GNU General Public License v3.0 (`GPL-3.0`)**. See [LICENSE](LICENSE) for full terms.
- **Third-Party Headers**: `native/third_party/nvEncodeAPI.h` is redistributed under NVIDIA Corporation's MIT license notice retained in the header.
- **Trademarks**: Built for interoperability with [RE-UE4SS](https://github.com/UE4SS-RE/RE-UE4SS) and [FFmpeg](https://ffmpeg.org/). Unreal® is a trademark or registered trademark of Epic Games, Inc. UECapture is an independent open-source project and is not affiliated with or endorsed by Epic Games, Inc.
