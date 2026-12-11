#pragma once

#include "ue_capture_audio_abi.h"

#include <windows.h>
#include <mmreg.h>
#include <cstdint>
#include <string>
#include <vector>

namespace uecap {

struct AudioPcmFormat {
    uint32_t sampleRate         = 0;
    uint16_t channels           = 0;
    uint16_t bitsPerSample      = 0; // Container width: 16, 24, 32, 64
    uint16_t validBitsPerSample = 0; // Active bit depth (e.g. 24 in 32-bit container)
    uint16_t blockAlign         = 0;
    uint32_t channelMask        = 0;
    bool     isFloat            = false;
    bool     useExtensible      = false;

    static bool FromWaveFormatEx(const WAVEFORMATEX* wf, AudioPcmFormat& outFmt, std::string& outErr);
    static bool FromAbiFormat(const uecap_audio_stream_format_t& abiFmt, AudioPcmFormat& outFmt, std::string& outErr);

    bool Validate(std::string& outErr) const;
    bool EqualsExact(const AudioPcmFormat& o) const;
    std::string EncodingName() const;
    std::string Describe() const;
    uint32_t    WavHeaderByteSize() const;
};

struct WavWriteMetrics {
    uint64_t framesWritten     = 0;
    uint64_t dataBytesWritten  = 0;
    uint64_t firstNonZeroFrame = UINT64_MAX;
    uint64_t firstNonZeroQpcUs = 0;
    double   peakDb            = -120.0;
    double   rmsDb             = -120.0;
    bool     rf64Promoted      = false;
};

// Streaming native `raw_master` RIFF/RF64 WAV writer supporting arbitrary uncompressed PCM & IEEE Float
// formats (including multichannel `WAVEFORMATEXTENSIBLE` 5.1/7.1 and 24-in-32 container bit depths).
// Automatically promotes in-place from `RIFF` + `JUNK` to EBU Tech 3306 `RF64` + `ds64` at >= 4 GiB.
class WavMasterWriter {
public:
    WavMasterWriter() = default;
    ~WavMasterWriter();

    WavMasterWriter(const WavMasterWriter&)            = delete;
    WavMasterWriter& operator=(const WavMasterWriter&) = delete;

    bool Open(const std::wstring& path, const AudioPcmFormat& fmt, std::string& outErr);
    bool WriteFrames(const void* pcmData, uint32_t frameCount, bool isSilentFlag, uint64_t qpcUs, std::string& outErr);
    bool WriteSilenceFrames(uint32_t frameCount, uint64_t qpcUs, std::string& outErr);
    // Truncates trailing surplus quantum samples in-place prior to Finalize() so exact S_R(N) duration is preserved.
    bool TruncateToFrames(uint64_t maxFrames, std::string& outErr);
    // Test helper: marks underlying file sparse and extends logical PCM payload size so >4 GiB RF64 promotion
    // can be verified in milliseconds without allocating gigabytes of physical disk blocks.
    bool AdvanceSparseBytesForTest(uint64_t extraZeroBytes, std::string& outErr);
    bool Finalize(std::string& outErr);
    void AbortAndClose();

    bool                  IsOpen() const { return m_file != INVALID_HANDLE_VALUE; }
    const std::wstring&   GetPath() const { return m_path; }
    const AudioPcmFormat& GetFormat() const { return m_fmt; }
    WavWriteMetrics       GetMetrics() const;

private:
    bool WritePlaceholderHeader(std::string& outErr);
    bool WriteFinalHeader(std::string& outErr);
    void AnalyzePcmMetrics(const uint8_t* bytes, uint32_t frameCount, uint64_t qpcUs);

    HANDLE               m_file               = INVALID_HANDLE_VALUE;
    std::wstring         m_path;
    AudioPcmFormat       m_fmt{};
    uint32_t             m_headerSize         = 80;
    uint64_t             m_framesWritten      = 0;
    uint64_t             m_dataBytesWritten   = 0;
    uint64_t             m_firstNonZeroFrame  = UINT64_MAX;
    uint64_t             m_firstNonZeroQpcUs  = 0;
    double               m_peakAbs            = 0.0;
    double               m_sumSq              = 0.0;
    uint64_t             m_totalSamples       = 0;
    bool                 m_rf64Promoted       = false;
    bool                 m_finalized          = false;
    std::vector<uint8_t> m_zeroScratch;
};

// Lightweight random-access RIFF / RF64 (>4 GiB safe) WAV track reader for bounded-memory chunked explicit_mix.
class WavTrackSliceReader {
public:
    WavTrackSliceReader() = default;
    ~WavTrackSliceReader();

    WavTrackSliceReader(const WavTrackSliceReader&)            = delete;
    WavTrackSliceReader& operator=(const WavTrackSliceReader&) = delete;

    bool Open(const std::wstring& path, std::string& outErr);
    void Close();

    bool ReadFramesAt(
        uint64_t              startFrame,
        uint32_t              frameCount,
        std::vector<uint8_t>& outBytes,
        uint32_t&             outFramesRead,
        std::string&          outErr) const;

    bool                  IsOpen() const { return m_file != INVALID_HANDLE_VALUE; }
    bool                  IsRf64() const { return m_isRf64; }
    const AudioPcmFormat& GetFormat() const { return m_fmt; }
    uint64_t              GetTotalFrames() const { return m_totalFrames; }
    uint64_t              GetDataFileOffset() const { return m_dataOffset; }
    uint64_t              GetDataBytes() const { return m_dataBytes; }

private:
    HANDLE         m_file        = INVALID_HANDLE_VALUE;
    AudioPcmFormat m_fmt{};
    bool           m_isRf64      = false;
    uint64_t       m_dataOffset  = 0;
    uint64_t       m_dataBytes   = 0;
    uint64_t       m_totalFrames = 0;
};

// Atomic UTF-8 text/JSON writer (`FlushFileBuffers` + `MoveFileExW(REPLACE_EXISTING | WRITE_THROUGH)`)
// for `.audio.json` evidence sidecars.
bool WriteAudioEvidenceSidecarAtomic(const std::wstring& path, const std::string& utf8Content, std::string& outErr);

} // namespace uecap
