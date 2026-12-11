#pragma once

#include <windows.h>
#include <atomic>
#include <stdint.h>
#include <string>
#include <mutex>

namespace uecap {

struct AudioCaptureStats {
    bool         active            = false;
    bool         ok                = false;
    uint32_t     targetPid         = 0;
    uint64_t     startQpcUs        = 0;
    uint64_t     firstPacketQpcUs   = 0;
    uint64_t     firstDevicePosition = 0;
    uint64_t     firstNonZeroQpcUs = 0;
    uint64_t     endQpcUs          = 0;
    uint64_t     framesWritten     = 0;
    double       durationSec       = 0.0;
    double       peakLinear        = 0.0;
    double       peakDb            = -120.0;
    double       rmsDb             = -120.0;
    std::wstring outputPath;
    std::string  lastError;
};

// Zero-Static-Import Windows 10/11 WASAPI Process-Tree Loopback Recorder:
//   - Dynamically resolves `ActivateAudioInterfaceAsync` from `System32\Mmdevapi.dll` and COM init from `System32\ole32.dll`
//     so `ue_capture.dll` keeps zero static `MMDEVAPI.dll` / `OLE32.dll` import dependencies.
//   - Captures ONLY the target game process tree (`PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE`), never desktop bleed!
//   - Pads idle silent packet gaps against hardware QPC so WAV sample offset stays 100% locked to wall-clock QPC.
class ProcessAudioRecorder {
public:
    ProcessAudioRecorder() = default;
    ~ProcessAudioRecorder();

    bool Start(uint32_t targetPid, const std::wstring& outWavPath, double maxDurationSec, std::string& outErr);
    bool Stop(uint32_t timeoutMs = 8000);
    AudioCaptureStats GetStats() const;
    void OverrideFinalStats(bool ok, const std::string& lastError, const std::wstring& outputPath);

    bool IsActive() const { return m_active.load(std::memory_order_acquire); }
    static uint64_t QpcUs();

private:
    static DWORD WINAPI CaptureThreadProc(LPVOID param);
    void RunCaptureLoop();

    std::mutex            m_lifecycle;
    bool StopLocked(uint32_t timeoutMs);
    mutable SRWLOCK       m_lock        = SRWLOCK_INIT;
    HANDLE                m_thread      = nullptr;
    HANDLE                m_readyEvt    = nullptr;
    HANDLE                m_stopEvt     = nullptr;
    std::atomic<bool>     m_active{ false };
    std::atomic<bool>     m_threadWedged{ false };
    uint32_t              m_targetPid   = 0;
    std::wstring          m_outWavPath;
    double                m_maxSec      = 600.0;
    bool                  m_startOk     = false;
    std::string           m_startErr;
    AudioCaptureStats     m_stats{};
};

} // namespace uecap
