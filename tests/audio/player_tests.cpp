#include "kessoku/audio/player.h"
#include "kessoku/audio/flac_format.h"
#include "kessoku/audio/wav_format.h"
#include "kessoku/core/library_root.h"

#include "test_skip.h"

#include <windows.h>

#include <mmdeviceapi.h>
#include <audioclient.h>

#include <FLAC/stream_encoder.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

int gFailures = 0;

void Check(bool condition, const char* testName, const char* desc,
           int line) {
    if (!condition) {
        ++gFailures;
        fprintf(stderr, "FAIL: %s (%s) at line %d\n", testName, desc, line);
    } else {
        printf("PASS: %s (%s)\n", testName, desc);
    }
}

#define CHECK(cond, desc) Check((cond), __func__, (desc), __LINE__)

// True when Player::Create failed for an environment reason (no default
// device, device rejects this format in exclusive mode, or exclusive mode is
// busy/disallowed) rather than a product regression. Callers print an honest
// SKIP instead of failing the test. Any other code (notably AudioInitFailed
// and FormatNotSupported) is a genuine failure and must still hit CHECK. The
// code distinction comes from player.cpp: DeviceNotFound for enumerator/
// endpoint failures, DeviceFormatRejected for IsFormatSupported rejection,
// ExclusiveModeUnavailable via HResultToErrorCode for
// EXCLUSIVE_MODE_NOT_ALLOWED/DEVICE_IN_USE. First-party format validation
// keeps returning FormatNotSupported, so an over-rejecting regression fails
// the suite instead of silently skipping it.
bool IsEnvironmentSkipCode(kessoku::core::ErrorCode code) {
    return code == kessoku::core::ErrorCode::DeviceNotFound ||
           code == kessoku::core::ErrorCode::DeviceFormatRejected ||
           code == kessoku::core::ErrorCode::ExclusiveModeUnavailable;
}

// Minimal WAV file builder: creates a PCM WAV file with given parameters.
bool CreateTestWav(std::wstring_view path, uint32_t sampleRate,
                   uint16_t bitsPerSample, uint16_t channelCount,
                   uint32_t numFrames) {
    HANDLE hFile = CreateFileW(
        path.data(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    uint32_t bytesPerFrame = channelCount * (bitsPerSample / 8);
    uint32_t dataChunkSize = numFrames * bytesPerFrame;
    uint32_t chunkSize = 36 + dataChunkSize; // RIFF size

    // RIFF header
    char riffHeader[] = "RIFF";
    DWORD chunkSizeBytes = chunkSize;
    char waveHeader[] = "WAVE";
    WriteFile(hFile, riffHeader, 4, nullptr, nullptr);
    WriteFile(hFile, &chunkSizeBytes, 4, nullptr, nullptr);
    WriteFile(hFile, waveHeader, 4, nullptr, nullptr);

    // fmt chunk
    char fmtId[] = "fmt ";
    uint32_t fmtSize = 16;
    uint16_t audioFormat = 1; // PCM
    WriteFile(hFile, fmtId, 4, nullptr, nullptr);
    WriteFile(hFile, &fmtSize, 4, nullptr, nullptr);
    WriteFile(hFile, &audioFormat, 2, nullptr, nullptr);
    WriteFile(hFile, &channelCount, 2, nullptr, nullptr);
    WriteFile(hFile, &sampleRate, 4, nullptr, nullptr);
    uint32_t byteRate = sampleRate * bytesPerFrame;
    WriteFile(hFile, &byteRate, 4, nullptr, nullptr);
    uint16_t blockAlign = static_cast<uint16_t>(bytesPerFrame);
    WriteFile(hFile, &blockAlign, 2, nullptr, nullptr);
    WriteFile(hFile, &bitsPerSample, 2, nullptr, nullptr);

    // data chunk header
    char dataId[] = "data";
    WriteFile(hFile, dataId, 4, nullptr, nullptr);
    WriteFile(hFile, &dataChunkSize, 4, nullptr, nullptr);

    // Write silence (zero bytes) for all frames
    std::vector<uint8_t> silence(bytesPerFrame, 0);
    for (uint32_t i = 0; i < numFrames; ++i) {
        WriteFile(hFile, silence.data(), bytesPerFrame, nullptr, nullptr);
    }

    CloseHandle(hFile);
    return true;
}

// Overwrite `size` bytes at an absolute file offset. Used to rewrite chunk
// IDs in a generated fixture without rebuilding the whole file.
bool OverwriteFileBytes(std::wstring_view path, uint64_t offset,
                        const void* data, size_t size) {
    HANDLE hFile = CreateFileW(std::wstring(path).c_str(),
                               GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    bool ok = SetFilePointerEx(hFile, pos, nullptr, FILE_BEGIN) != 0;
    DWORD written = 0;
    ok = ok && WriteFile(hFile, data, static_cast<DWORD>(size), &written,
                         nullptr) != 0 &&
         written == size;
    CloseHandle(hFile);
    return ok;
}

// Create a temp WAV file and return its path.
std::wstring CreateTempWav(std::wstring_view prefix, uint32_t sampleRate,
                           uint16_t bitsPerSample, uint16_t channels,
                           uint32_t frames) {
    wchar_t buf[MAX_PATH]{};
    DWORD len = GetTempPathW(MAX_PATH, buf);
    if (len == 0 || len > MAX_PATH) return {};

    std::wstring tempDir = std::wstring(buf) + std::wstring(prefix);
    if (!CreateDirectoryW(tempDir.c_str(), nullptr) &&
        GetLastError() != ERROR_ALREADY_EXISTS) {
        return {};
    }

    std::wstring name = tempDir + L"\\test.wav";
    if (CreateTestWav(name, sampleRate, bitsPerSample, channels, frames)) {
        return name;
    }
    return {};
}

// Clean up a temp WAV file and its parent directory.
void CleanupTempWav(std::wstring_view path) {
    DeleteFileW(path.data());
    std::wstring dir = std::wstring(path).substr(
        0, std::wstring(path).find_last_of(L'\\'));
    RemoveDirectoryW(dir.c_str());
}

// Minimal FLAC file builder using libFLAC: encodes a linear ramp
// (value = baseValue + frameIndex * step, same in every channel) with the
// given parameters. Silence when baseValue == step == 0. The caller must
// keep values inside the bit depth's range. Returns false if the encoder
// rejects the parameters.
bool CreateTestFlac(std::wstring_view path, uint32_t sampleRate,
                    uint32_t bitsPerSample, uint32_t channelCount,
                    uint32_t numFrames, FLAC__int32 baseValue = 0,
                    FLAC__int32 step = 0) {
    FILE* file = nullptr;
    if (_wfopen_s(&file, std::wstring(path).c_str(), L"w+b") != 0 ||
        file == nullptr) {
        return false;
    }

    FLAC__StreamEncoder* encoder = FLAC__stream_encoder_new();
    if (encoder == nullptr) {
        fclose(file);
        return false;
    }

    bool ok = true;
    ok = ok && FLAC__stream_encoder_set_channels(encoder, channelCount) != 0;
    ok = ok &&
         FLAC__stream_encoder_set_bits_per_sample(encoder, bitsPerSample) != 0;
    ok = ok && FLAC__stream_encoder_set_sample_rate(encoder, sampleRate) != 0;
    ok = ok && FLAC__stream_encoder_set_total_samples_estimate(
                     encoder, numFrames) != 0;
    ok = ok && FLAC__stream_encoder_set_compression_level(encoder, 0) != 0;
    if (ok) {
        // On success the encoder owns `file` and closes it on finish().
        ok = FLAC__stream_encoder_init_FILE(encoder, file, nullptr,
                                            nullptr) ==
             FLAC__STREAM_ENCODER_INIT_STATUS_OK;
    }
    if (ok && numFrames > 0) {
        std::vector<FLAC__int32> frame(
            static_cast<size_t>(channelCount) * 4096, 0);
        uint32_t remaining = numFrames;
        uint32_t frameIndex = 0;
        while (ok && remaining > 0) {
            uint32_t chunk = remaining > 4096 ? 4096 : remaining;
            for (uint32_t i = 0; i < chunk; ++i) {
                FLAC__int32 value =
                    baseValue +
                    static_cast<FLAC__int32>(frameIndex + i) * step;
                for (uint32_t c = 0; c < channelCount; ++c) {
                    frame[static_cast<size_t>(i) * channelCount + c] = value;
                }
            }
            ok = FLAC__stream_encoder_process_interleaved(
                     encoder, frame.data(), chunk) != 0;
            frameIndex += chunk;
            remaining -= chunk;
        }
    }
    if (ok) {
        ok = FLAC__stream_encoder_finish(encoder) != 0;
    }
    FLAC__stream_encoder_delete(encoder);
    if (!ok) {
        // Init or encode failed: the encoder never took ownership.
        fclose(file);
        DeleteFileW(std::wstring(path).c_str());
    }
    return ok;
}

// Create a temp FLAC file and return its path.
std::wstring CreateTempFlac(std::wstring_view prefix, uint32_t sampleRate,
                            uint32_t bitsPerSample, uint32_t channels,
                            uint32_t frames, FLAC__int32 baseValue = 0,
                            FLAC__int32 step = 0) {
    wchar_t buf[MAX_PATH]{};
    DWORD len = GetTempPathW(MAX_PATH, buf);
    if (len == 0 || len > MAX_PATH) return {};

    std::wstring tempDir = std::wstring(buf) + std::wstring(prefix);
    if (!CreateDirectoryW(tempDir.c_str(), nullptr) &&
        GetLastError() != ERROR_ALREADY_EXISTS) {
        return {};
    }

    std::wstring name = tempDir + L"\\test.flac";
    if (CreateTestFlac(name, sampleRate, bitsPerSample, channels, frames,
                       baseValue, step)) {
        return name;
    }
    return {};
}

// Clean up a temp FLAC file and its parent directory.
void CleanupTempFlac(std::wstring_view path) {
    DeleteFileW(path.data());
    std::wstring dir = std::wstring(path).substr(
        0, std::wstring(path).find_last_of(L'\\'));
    RemoveDirectoryW(dir.c_str());
}

// Query the exclusive-mode event-driven buffer size for a PCM format,
// mirroring Player::Create negotiation (IsFormatSupported ->
// GetDevicePeriod -> Initialize -> GetBufferSize, with the
// BUFFER_SIZE_NOT_ALIGNED retry). Returns false when there is no usable
// device/format (caller must SKIP, not FAIL). Releases everything it
// acquires and balances CoInitializeEx. Never assumes a buffer size.
bool QueryExclusiveBufferFramesOnThread(uint32_t sampleRate,
                                        uint16_t bitsPerSample,
                                        uint16_t channelCount,
                                        UINT32& outFrames) {
    outFrames = 0;

    const HRESULT initHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initHr)) {
        return false;
    }
    // S_FALSE means COM was already initialized on this thread with the same
    // model, but that call still has to be balanced, so ownership is
    // SUCCEEDED(), not S_OK.
    const bool ownsInit = SUCCEEDED(initHr);
    HRESULT hr = S_OK;

    IMMDeviceEnumerator* pEnumerator = nullptr;
    IMMDevice* pDevice = nullptr;
    IAudioClient* pAudioClient = nullptr;

    auto cleanup = [&] {
        if (pAudioClient != nullptr) {
            pAudioClient->Release();
            pAudioClient = nullptr;
        }
        if (pDevice != nullptr) {
            pDevice->Release();
            pDevice = nullptr;
        }
        if (pEnumerator != nullptr) {
            pEnumerator->Release();
            pEnumerator = nullptr;
        }
        if (ownsInit) {
            CoUninitialize();
        }
    };

    hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator),
        reinterpret_cast<void**>(&pEnumerator));
    if (FAILED(hr) || pEnumerator == nullptr) {
        cleanup();
        return false;
    }

    hr = pEnumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &pDevice);
    if (FAILED(hr) || pDevice == nullptr) {
        cleanup();
        return false;
    }

    hr = pDevice->Activate(
        __uuidof(IAudioClient), CLSCTX_ALL, nullptr,
        reinterpret_cast<void**>(&pAudioClient));
    if (FAILED(hr) || pAudioClient == nullptr) {
        cleanup();
        return false;
    }

    WAVEFORMATEXTENSIBLE wfx{};
    wfx.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wfx.Format.nChannels = channelCount;
    wfx.Format.nSamplesPerSec = sampleRate;
    wfx.Format.wBitsPerSample = bitsPerSample;
    wfx.Format.nBlockAlign =
        static_cast<WORD>(channelCount * (bitsPerSample / 8));
    wfx.Format.nAvgBytesPerSec =
        wfx.Format.nSamplesPerSec * wfx.Format.nBlockAlign;
    wfx.Format.cbSize = 22;
    wfx.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    wfx.dwChannelMask =
        (channelCount == 1) ? KSAUDIO_SPEAKER_MONO : KSAUDIO_SPEAKER_STEREO;
    wfx.Samples.wValidBitsPerSample = bitsPerSample;

    WAVEFORMATEX* pClosest = nullptr;
    hr = pAudioClient->IsFormatSupported(
        AUDCLNT_SHAREMODE_EXCLUSIVE,
        reinterpret_cast<WAVEFORMATEX*>(&wfx), &pClosest);
    if (pClosest != nullptr) {
        CoTaskMemFree(pClosest);
        pClosest = nullptr;
    }
    if (hr != S_OK) {
        cleanup();
        return false;
    }

    // Same request as Player: one default device period.
    REFERENCE_TIME hnsBufferDuration = 0;
    hr = pAudioClient->GetDevicePeriod(&hnsBufferDuration, nullptr);
    if (FAILED(hr)) {
        cleanup();
        return false;
    }

    hr = pAudioClient->Initialize(
        AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
        hnsBufferDuration, hnsBufferDuration,
        reinterpret_cast<WAVEFORMATEX*>(&wfx), nullptr);

    if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
        // The device reports the aligned size through GetBufferSize. Retry
        // Initialize on the same client, as Microsoft's exclusive-mode
        // sample does: no COM re-init and no re-Activate are needed.
        UINT32 alignedFrames = 0;
        hr = pAudioClient->GetBufferSize(&alignedFrames);
        if (FAILED(hr) || alignedFrames == 0) {
            cleanup();
            return false;
        }
        hnsBufferDuration = static_cast<REFERENCE_TIME>(std::llround(
            10000.0 * 1000.0 / static_cast<double>(sampleRate) *
            static_cast<double>(alignedFrames)));
        hr = pAudioClient->Initialize(
            AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
            hnsBufferDuration, hnsBufferDuration,
            reinterpret_cast<WAVEFORMATEX*>(&wfx), nullptr);
    }

    if (FAILED(hr)) {
        cleanup();
        return false;
    }

    UINT32 bufferFrames = 0;
    hr = pAudioClient->GetBufferSize(&bufferFrames);
    cleanup();
    if (FAILED(hr) || bufferFrames == 0) {
        return false;
    }
    outFrames = bufferFrames;
    return true;
}

// Run the probe on a throwaway thread with its own apartment. On the
// caller's thread the init/uninit bookkeeping depended on the test runner's
// apartment: RPC_E_CHANGED_MODE was rewritten to S_OK, so an init this
// function did not own could be released by CoUninitialize.
bool QueryExclusiveBufferFrames(uint32_t sampleRate, uint16_t bitsPerSample,
                                uint16_t channelCount, UINT32& outFrames) {
    outFrames = 0;
    bool ok = false;
    std::thread probe([&] {
        ok = QueryExclusiveBufferFramesOnThread(sampleRate, bitsPerSample,
                                                channelCount, outFrames);
    });
    probe.join();
    return ok;
}

// Test 2c: RIFF puts no size cap on non-fmt chunks. Encoders routinely emit
// a LIST/JUNK/id3 chunk before fmt, and rejecting it by an arbitrary 1MB
// sanity limit refuses a perfectly valid WAV.
void RunBigLeadingChunkTest() {
    wchar_t buf[MAX_PATH]{};
    DWORD len = GetTempPathW(MAX_PATH, buf);
    if (len == 0 || len > MAX_PATH) {
        return;
    }
    std::wstring tempDir = std::wstring(buf) + L"\\kessoku_test_player2c_";
    std::wstring name = tempDir + L"\\big_junk.wav";
    if (!CreateDirectoryW(tempDir.c_str(), nullptr) &&
        GetLastError() != ERROR_ALREADY_EXISTS) {
        return;
    }

    HANDLE hFile = CreateFileW(
        name.data(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        RemoveDirectoryW(tempDir.c_str());
        return;
    }

    char riffId[] = "RIFF";
    uint32_t riffSize = 0xFFFFFFFF; // not validated by parse
    char waveId[] = "WAVE";
    WriteFile(hFile, riffId, 4, nullptr, nullptr);
    WriteFile(hFile, &riffSize, 4, nullptr, nullptr);
    WriteFile(hFile, waveId, 4, nullptr, nullptr);

    // 1MB + 1 payload bytes (odd) plus its pad byte.
    const uint32_t junkSize = 1024 * 1024 + 1;
    char junkId[] = "JUNK";
    WriteFile(hFile, junkId, 4, nullptr, nullptr);
    WriteFile(hFile, &junkSize, 4, nullptr, nullptr);
    std::vector<uint8_t> junk(junkSize + 1, 0);
    WriteFile(hFile, junk.data(), static_cast<DWORD>(junk.size()), nullptr,
              nullptr);

    char fmtId[] = "fmt ";
    uint32_t fmtSize = 16;
    uint16_t audioFormat = 1;
    uint16_t channels = 2;
    uint32_t sampleRate = 44100;
    uint32_t byteRate = 176400;
    uint16_t blockAlign = 4;
    uint16_t bitsPerSample = 16;
    WriteFile(hFile, fmtId, 4, nullptr, nullptr);
    WriteFile(hFile, &fmtSize, 4, nullptr, nullptr);
    WriteFile(hFile, &audioFormat, 2, nullptr, nullptr);
    WriteFile(hFile, &channels, 2, nullptr, nullptr);
    WriteFile(hFile, &sampleRate, 4, nullptr, nullptr);
    WriteFile(hFile, &byteRate, 4, nullptr, nullptr);
    WriteFile(hFile, &blockAlign, 2, nullptr, nullptr);
    WriteFile(hFile, &bitsPerSample, 2, nullptr, nullptr);
    CloseHandle(hFile);

    kessoku::audio::WavFormat fmt{};
    std::string err = kessoku::audio::ParseWavFormatUnchecked(name, fmt);
    CHECK(err.empty(), "WAV with a >1MB leading chunk parses");
    CHECK(fmt.sampleRate == 44100 && fmt.channelCount == 2 &&
              fmt.bitsPerSample == 16,
          "WAV format fields after a >1MB leading chunk");

    DeleteFileW(name.data());
    RemoveDirectoryW(tempDir.c_str());
}

// Test 25: FindDataChunk applied an arbitrary 100MB "sanity" cap to every
// chunk, including 'data'. A 16-bit/44.1kHz stereo WAV passes 100MB after
// ~10 minutes, and 24-bit/96kHz after ~3 minutes, so the cap rejected
// ordinary music files before any audio setup.
void RunLargeDataChunkTest() {
    wchar_t buf[MAX_PATH]{};
    DWORD len = GetTempPathW(MAX_PATH, buf);
    if (len == 0 || len > MAX_PATH) {
        return;
    }
    std::wstring tempDir = std::wstring(buf) + L"\\kessoku_test_player25_";
    if (!CreateDirectoryW(tempDir.c_str(), nullptr) &&
        GetLastError() != ERROR_ALREADY_EXISTS) {
        return;
    }
    std::wstring wavPath = tempDir + L"\\long.wav";

    const uint32_t bytesPerFrame = 2 * 2; // 16-bit, 2ch
    const uint32_t dataChunkSize = 100u * 1024u * 1024u + 4u;
    const uint32_t expectedFrames = dataChunkSize / bytesPerFrame;

    HANDLE hFile = CreateFileW(
        wavPath.data(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile != INVALID_HANDLE_VALUE) {
        const uint32_t riffSize = 36u + dataChunkSize;

        char riffId[] = "RIFF";
        char waveId[] = "WAVE";
        WriteFile(hFile, riffId, 4, nullptr, nullptr);
        WriteFile(hFile, &riffSize, 4, nullptr, nullptr);
        WriteFile(hFile, waveId, 4, nullptr, nullptr);

        char fmtId[] = "fmt ";
        uint32_t fmtSize = 16;
        uint16_t audioFormat = 1;
        uint16_t channels = 2;
        uint32_t sampleRate = 44100;
        uint32_t byteRate = sampleRate * bytesPerFrame;
        uint16_t blockAlign = static_cast<uint16_t>(bytesPerFrame);
        uint16_t bitsPerSample = 16;
        WriteFile(hFile, fmtId, 4, nullptr, nullptr);
        WriteFile(hFile, &fmtSize, 4, nullptr, nullptr);
        WriteFile(hFile, &audioFormat, 2, nullptr, nullptr);
        WriteFile(hFile, &channels, 2, nullptr, nullptr);
        WriteFile(hFile, &sampleRate, 4, nullptr, nullptr);
        WriteFile(hFile, &byteRate, 4, nullptr, nullptr);
        WriteFile(hFile, &blockAlign, 2, nullptr, nullptr);
        WriteFile(hFile, &bitsPerSample, 2, nullptr, nullptr);

        char dataId[] = "data";
        WriteFile(hFile, dataId, 4, nullptr, nullptr);
        WriteFile(hFile, &dataChunkSize, 4, nullptr, nullptr);

        // Extend to the declared size without writing 100MB of zeros: the
        // parser and Create() only read headers, and NTFS serves the
        // unwritten tail as zeros.
        LARGE_INTEGER finalSize;
        finalSize.QuadPart = 44 + static_cast<LONGLONG>(dataChunkSize);
        SetFilePointerEx(hFile, finalSize, nullptr, FILE_BEGIN);
        SetEndOfFile(hFile);
        CloseHandle(hFile);
    }
    CHECK(!wavPath.empty(), "Create >100MB-data-chunk WAV fixture");

    if (!wavPath.empty()) {
        auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
        if (result.IsErr() &&
            IsEnvironmentSkipCode(result.GetError().code)) {
            ReportSkip("SKIP: large-data-chunk test "
                   "(no compatible exclusive-mode audio device)\n");
        } else {
            CHECK(result.IsOk(),
                  "Player::Create accepts a data chunk over 100MB");
        }
        if (result.IsOk()) {
            CHECK(result.Value().GetTotalFrames() == expectedFrames,
                  "Total frames match the >100MB data chunk");
            (void)result.Value().Stop();
        }

        DeleteFileW(wavPath.data());
        RemoveDirectoryW(tempDir.c_str());
    }
}

// Test 26: a PCM WAV whose block alignment disagrees with its channel and
// bit-depth fields cannot be read at the derived sample stride. Playing it
// would emit misaligned samples, so Create() must reject it instead.
void RunBlockAlignMismatchTest() {
    wchar_t buf[MAX_PATH]{};
    DWORD len = GetTempPathW(MAX_PATH, buf);
    if (len == 0 || len > MAX_PATH) {
        return;
    }
    std::wstring tempDir = std::wstring(buf) + L"\\kessoku_test_player26_";
    if (!CreateDirectoryW(tempDir.c_str(), nullptr) &&
        GetLastError() != ERROR_ALREADY_EXISTS) {
        return;
    }
    std::wstring wavPath = tempDir + L"\\bad_align.wav";

    HANDLE hFile = CreateFileW(
        wavPath.data(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile != INVALID_HANDLE_VALUE) {
        const uint16_t channels = 2;
        const uint16_t bitsPerSample = 16;
        const uint16_t declaredBlockAlign = 8; // correct value is 4
        const uint32_t sampleRate = 44100;
        const uint32_t dataChunkSize = 3200;
        const uint32_t riffSize = 36u + dataChunkSize;

        char riffId[] = "RIFF";
        char waveId[] = "WAVE";
        WriteFile(hFile, riffId, 4, nullptr, nullptr);
        WriteFile(hFile, &riffSize, 4, nullptr, nullptr);
        WriteFile(hFile, waveId, 4, nullptr, nullptr);

        char fmtId[] = "fmt ";
        uint32_t fmtSize = 16;
        uint16_t audioFormat = 1;
        uint32_t byteRate = sampleRate * declaredBlockAlign;
        WriteFile(hFile, fmtId, 4, nullptr, nullptr);
        WriteFile(hFile, &fmtSize, 4, nullptr, nullptr);
        WriteFile(hFile, &audioFormat, 2, nullptr, nullptr);
        WriteFile(hFile, &channels, 2, nullptr, nullptr);
        WriteFile(hFile, &sampleRate, 4, nullptr, nullptr);
        WriteFile(hFile, &byteRate, 4, nullptr, nullptr);
        WriteFile(hFile, &declaredBlockAlign, 2, nullptr, nullptr);
        WriteFile(hFile, &bitsPerSample, 2, nullptr, nullptr);

        char dataId[] = "data";
        WriteFile(hFile, dataId, 4, nullptr, nullptr);
        WriteFile(hFile, &dataChunkSize, 4, nullptr, nullptr);
        std::vector<uint8_t> payload(dataChunkSize, 0);
        WriteFile(hFile, payload.data(), dataChunkSize, nullptr, nullptr);
        CloseHandle(hFile);
    }
    CHECK(!wavPath.empty(), "Create mismatched-blockAlign WAV fixture");

    if (!wavPath.empty()) {
        auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
        CHECK(result.IsErr(),
              "Player::Create rejects a mismatched WAV blockAlign");
        if (result.IsErr()) {
            CHECK(result.GetError().code ==
                      kessoku::core::ErrorCode::FormatNotSupported,
                  "Mismatched blockAlign is FormatNotSupported");
        }

        DeleteFileW(wavPath.data());
        RemoveDirectoryW(tempDir.c_str());
    }
}

// Test 27: Create() must not uninitialize a COM apartment it did not
// initialize. On a thread already initialized as MTA, the internal
// CoInitializeEx() returns RPC_E_CHANGED_MODE without incrementing the
// thread's init count. Stop() must leave that apartment initialized; an
// unconditional CoUninitialize() would consume the caller's own init and
// unbalance the caller's matching CoUninitialize().
void RunComApartmentOwnershipTest() {
    std::wstring wavPath = CreateTempWav(
        L"\\kessoku_test_player27_", 44100, 16, 2, 44100);
    CHECK(!wavPath.empty(), "Create temp WAV for COM ownership test");
    if (wavPath.empty()) {
        return;
    }

    // Requires COM uninitialized on this thread so the MTA init succeeds
    // outright; otherwise the precondition cannot be established.
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (hr != S_OK) {
        ReportSkip("SKIP: COM ownership test "
               "(thread already COM-initialized)\n");
        CleanupTempWav(wavPath);
        return;
    }

    auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
    if (result.IsErr()) {
        if (IsEnvironmentSkipCode(result.GetError().code)) {
            ReportSkip("SKIP: COM ownership test "
                   "(no compatible exclusive-mode audio device)\n");
        } else {
            CHECK(result.IsOk(),
                  "Player::Create succeeds on an MTA-initialized thread");
        }
    } else {
        auto& player = result.Value();
        CHECK(player.Stop().IsOk(),
              "Stop succeeds for a Player created on an MTA thread");

        APTTYPE apartmentType = APTTYPE_CURRENT;
        APTTYPEQUALIFIER qualifier = APTTYPEQUALIFIER_NONE;
        CHECK(SUCCEEDED(CoGetApartmentType(&apartmentType, &qualifier)),
              "Stop() leaves the caller-owned COM apartment initialized");
    }

    // Balance only if COM is still initialized: the buggy path has already
    // consumed this thread's init, and a second CoUninitialize() would be
    // equally unbalanced.
    APTTYPE apartmentType = APTTYPE_CURRENT;
    APTTYPEQUALIFIER qualifier = APTTYPEQUALIFIER_NONE;
    if (SUCCEEDED(CoGetApartmentType(&apartmentType, &qualifier))) {
        CoUninitialize();
    }

    CleanupTempWav(wavPath);
}

// Test 28: a FLAC whose STREAMINFO claims more samples than the stream
// actually contains must stop at the real end of stream. The decoder reaches
// a clean EOS while currentFrame_ < totalFrames_; treating that as "more data
// coming" leaves the render loop writing silence in Playing forever.
//
// Patch selected bits in the packed STREAMINFO field. Layout: "fLaC",
// block header (1 byte type + 3-byte length), then STREAMINFO. The packed
// sample-rate/channels/depth/total-samples field starts 10 bytes into
// STREAMINFO, so it occupies file offsets 18..25 (big-endian) and splits
// into 20 bits sample rate, 3 bits channels-1, 5 bits depth-1, 36 bits
// total samples.
bool PatchFlacPackedField(std::wstring_view path, uint64_t mask,
                          uint64_t value) {
    HANDLE hFile = CreateFileW(path.data(), GENERIC_READ | GENERIC_WRITE, 0,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                               nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    constexpr DWORD kPackedFieldOffset = 18;

    uint8_t header[kPackedFieldOffset + 8]{};
    DWORD bytesRead = 0;
    bool ok = false;
    if (ReadFile(hFile, header, sizeof(header), &bytesRead, nullptr) &&
        bytesRead == sizeof(header) &&
        std::memcmp(header, "fLaC", 4) == 0 &&
        (static_cast<unsigned>(header[4]) & 0x7Fu) == 0 /* STREAMINFO */) {
        uint64_t packed = 0;
        for (DWORD i = 0; i < 8; ++i) {
            packed = (packed << uint64_t{8}) |
                     static_cast<uint64_t>(header[kPackedFieldOffset + i]);
        }
        packed = (packed & ~mask) | (value & mask);

        uint8_t patched[8]{};
        for (int i = 7; i >= 0; --i) {
            patched[i] = static_cast<uint8_t>(packed & uint64_t{0xFF});
            packed >>= uint64_t{8};
        }

        LARGE_INTEGER offset;
        offset.QuadPart = kPackedFieldOffset;
        ok = SetFilePointerEx(hFile, offset, nullptr, FILE_BEGIN) != 0 &&
             WriteFile(hFile, patched, sizeof(patched), nullptr, nullptr) != 0;
    }

    CloseHandle(hFile);
    return ok;
}

bool PatchFlacTotalSamples(std::wstring_view path, uint64_t totalSamples) {
    return PatchFlacPackedField(path, 0xFFFFFFFFFULL /* low 36 bits */,
                                totalSamples);
}

// STREAMINFO stores depth-1 in bits 36..40 of the packed field.
bool PatchFlacBitsPerSample(std::wstring_view path, uint32_t bitsPerSample) {
    if (bitsPerSample < 1 || bitsPerSample > 32) {
        return false;
    }
    return PatchFlacPackedField(
        path, uint64_t{0x1F} << 36,
        static_cast<uint64_t>(bitsPerSample - 1) << 36);
}

void RunPrematureFlacEndTest() {
    std::wstring flacPath = CreateTempFlac(
        L"\\kessoku_test_player28_", 44100, 16, 2, 44100);
    CHECK(!flacPath.empty(), "Create temp FLAC for premature-end test");
    if (flacPath.empty()) {
        return;
    }

    const bool patched = PatchFlacTotalSamples(flacPath, 88200);
    CHECK(patched, "Patch FLAC STREAMINFO total samples");

    if (patched) {
        auto result = kessoku::audio::Player::CreateUnchecked(flacPath);
        if (result.IsErr() &&
            IsEnvironmentSkipCode(result.GetError().code)) {
            ReportSkip("SKIP: premature FLAC end test "
                   "(no compatible exclusive-mode audio device)\n");
        } else {
            CHECK(result.IsOk(),
                  "Player::Create succeeds for patched FLAC");
        }

        if (result.IsOk()) {
            auto& player = result.Value();
            auto playStatus = player.Play();
            CHECK(playStatus.IsOk(), "Play() for premature-end FLAC");

            // One second of real audio against a two-second declared total.
            // With the defect the render loop never leaves Playing.
            bool leftPlaying = false;
            for (int i = 0; i < 100; ++i) {
                if (player.GetState() !=
                    kessoku::audio::PlaybackState::Playing) {
                    leftPlaying = true;
                    break;
                }
                Sleep(50);
            }
            CHECK(leftPlaying,
                  "Player leaves Playing after the real FLAC end");
            if (leftPlaying) {
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Stopped,
                      "Premature FLAC end lands in Stopped");
            }
            (void)player.Stop();
        }

        CleanupTempFlac(flacPath);
    }
}

// Test 29: a WAV truncated after Create() must end playback instead of
// spinning in Playing. Create() validates the data chunk against the file
// size, but the file can shrink before Play() opens it. ReadFile at EOF
// succeeds with zero bytes, which ReadFrames reported as "no frames" without
// flagging an error, so more stayed true and the render loop waited forever
// for samples that no longer exist.
bool TruncateFile(std::wstring_view path, uint64_t newSize) {
    // Share read/write/delete so a file already open by the player or the
    // FLAC decoder can be truncated underneath it (Test 34 relies on this).
    HANDLE hFile = CreateFileW(path.data(), GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE |
                                   FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                               nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER pos;
    pos.QuadPart = static_cast<LONGLONG>(newSize);
    const bool ok = SetFilePointerEx(hFile, pos, nullptr, FILE_BEGIN) != 0 &&
                    SetEndOfFile(hFile) != 0;
    CloseHandle(hFile);
    return ok;
}

// Truncate a file to half its current size, keeping its leading bytes
// (for FLAC: STREAMINFO plus part of the audio). Returns false when the
// file is too small to make the split meaningful or cannot be truncated.
bool TruncateFileToHalf(std::wstring_view path) {
    uint64_t size = 0;
    HANDLE hFile = CreateFileW(path.data(), GENERIC_READ, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                               nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER fileSize;
    const bool sized = GetFileSizeEx(hFile, &fileSize) != 0;
    CloseHandle(hFile);
    if (!sized) {
        return false;
    }
    size = static_cast<uint64_t>(fileSize.QuadPart);
    return size > 1024 && TruncateFile(path, size / 2);
}

void RunWavTruncatedAfterCreateTest() {
    std::wstring wavPath = CreateTempWav(
        L"\\kessoku_test_player29_", 44100, 16, 2, 44100);
    CHECK(!wavPath.empty(),
          "Create temp WAV for post-create truncation test");
    if (wavPath.empty()) {
        return;
    }

    auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
    if (result.IsErr() && IsEnvironmentSkipCode(result.GetError().code)) {
        ReportSkip("SKIP: post-create truncation test "
               "(no compatible exclusive-mode audio device)\n");
    } else {
        CHECK(result.IsOk(), "Player::Create succeeds before truncation");
    }

    if (result.IsOk()) {
        auto& player = result.Value();
        // Keep the RIFF/fmt/data headers (44 bytes) and drop every sample;
        // Create() has already validated the now-stale data chunk size.
        const bool truncated = TruncateFile(wavPath, 44);
        CHECK(truncated, "Truncate WAV after Create()");

        auto playStatus = player.Play();
        CHECK(playStatus.IsOk(), "Play() for post-create truncated WAV");

        bool leftPlaying = false;
        for (int i = 0; i < 60; ++i) {
            if (player.GetState() !=
                kessoku::audio::PlaybackState::Playing) {
                leftPlaying = true;
                break;
            }
            Sleep(50);
        }
        CHECK(leftPlaying,
              "Player leaves Playing after post-create WAV truncation");
        if (leftPlaying) {
            CHECK(player.GetState() ==
                      kessoku::audio::PlaybackState::Stopped,
                  "Truncated WAV lands in Stopped");
            CHECK(!player.GetLastStreamError().empty(),
                  "Truncated WAV reports a stream error");
        }
        (void)player.Stop();
    }

    CleanupTempWav(wavPath);
}

// Test 35: a FLAC truncated after Create() must fail the render-thread open
// deterministically and report the cause. Before the stream-error channel,
// the render thread closed the decoder, latched Stopped, and the UI showed
// "Finished" exactly as if the track had played to its end.
void RunFlacTruncatedBeforePlayTest() {
    std::wstring flacPath = CreateTempFlac(
        L"\\kessoku_test_player35_", 44100, 16, 2, 44100);
    CHECK(!flacPath.empty(), "Create temp FLAC for pre-play truncation test");
    if (flacPath.empty()) {
        return;
    }

    auto result = kessoku::audio::Player::CreateUnchecked(flacPath);
    if (result.IsErr() && IsEnvironmentSkipCode(result.GetError().code)) {
        ReportSkip("SKIP: pre-play FLAC truncation test "
                   "(no compatible exclusive-mode audio device)\n");
    } else {
        CHECK(result.IsOk(), "Player::Create succeeds before FLAC truncation");
    }

    if (result.IsOk()) {
        auto& player = result.Value();
        // Keep only the fLaC marker: Create() has already parsed STREAMINFO
        // from the original file, but the render-thread decoder cannot.
        const bool truncated = TruncateFile(flacPath, 4);
        CHECK(truncated, "Truncate FLAC after Create()");

        auto playStatus = player.Play();
        CHECK(playStatus.IsOk(), "Play() for pre-play truncated FLAC");

        bool leftPlaying = false;
        for (int i = 0; i < 60; ++i) {
            if (player.GetState() !=
                kessoku::audio::PlaybackState::Playing) {
                leftPlaying = true;
                break;
            }
            Sleep(50);
        }
        CHECK(leftPlaying,
              "Player leaves Playing after the FLAC open failure");
        if (leftPlaying) {
            CHECK(player.GetState() ==
                      kessoku::audio::PlaybackState::Stopped,
                  "Pre-play truncated FLAC lands in Stopped");
            CHECK(!player.GetLastStreamError().empty(),
                  "FLAC open failure reaches GetLastStreamError()");
        }
        (void)player.Stop();
    }

    CleanupTempFlac(flacPath);
}

// Test 30: seeking to the end of a FLAC must succeed. libFLAC rejects
// seek_absolute(sample >= total_samples), but totalFrames is a legitimate
// end position: the seek bar's maximum maps to exactly GetTotalFrames(),
// and no frame is decoded there. Without this, dragging the thumb fully
// right reports "seek failed" and leaves the transport paused, while the
// same position on a WAV is accepted.
void RunFlacSeekToEndTest() {
    std::wstring flacPath = CreateTempFlac(
        L"\\kessoku_test_player30_", 44100, 16, 2, 4410);
    CHECK(!flacPath.empty(), "Create temp FLAC for seek-to-end test");
    if (flacPath.empty()) {
        return;
    }

    auto result = kessoku::audio::Player::CreateUnchecked(flacPath);
    if (result.IsErr() && IsEnvironmentSkipCode(result.GetError().code)) {
        ReportSkip("SKIP: FLAC seek-to-end test "
               "(no compatible exclusive-mode audio device)\n");
    } else {
        CHECK(result.IsOk(), "Player::Create for FLAC seek-to-end test");
    }

    if (result.IsOk()) {
        auto& player = result.Value();
        CHECK(player.Play().IsOk(), "Play() for FLAC seek-to-end test");
        Sleep(50);

        const uint32_t total = player.GetTotalFrames();
        CHECK(total > 0, "FLAC total frames is non-zero");

        CHECK(player.Pause().IsOk(), "Pause() before FLAC seek-to-end");
        CHECK(player.GetState() == kessoku::audio::PlaybackState::Paused,
              "FLAC state is Paused before seek-to-end");

        auto seekStatus = player.Seek(total);
        CHECK(seekStatus.IsOk(), "FLAC Seek(totalFrames) succeeds");
        CHECK(player.GetPosition() == total,
              "FLAC position is totalFrames after seek-to-end");
        CHECK(player.GetState() == kessoku::audio::PlaybackState::Paused,
              "FLAC state stays Paused after seek-to-end");

        (void)player.Stop();
    }

    CleanupTempFlac(flacPath);
}

// Test 31: Pause() racing natural end-of-stream must not leave a dead
// paused render thread. Regression: RenderIteration() released renderMutex_
// before the render thread latched Stopped. A Pause() blocked on that mutex
// during the final render pass could publish Paused after the last buffer
// was written; the render thread then observed Paused, skipped its exit
// transition, and ended. Resume() flipped the state back to Playing, but no
// thread existed to fill the buffer again. This is a one-sided guard:
// hitting the interleaving depends on scheduling, but a reported failure is
// always a real dead render thread.
void RunPauseAtEndOfStreamTest() {
    std::wstring wavPath = CreateTempWav(
        L"\\kessoku_test_player31_", 44100, 16, 2, 4410); // 0.1 s
    CHECK(!wavPath.empty(), "Create temp WAV for pause-at-EOS test");
    if (wavPath.empty()) {
        return;
    }

    bool skip = false;
    for (int attempt = 0; attempt < 8 && !skip; ++attempt) {
        auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
        if (result.IsErr()) {
            if (IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: pause-at-EOS test "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(), "Player::Create for pause-at-EOS test");
            }
            break;
        }

        auto player = std::move(result.Value());
        if (!player.Play().IsOk()) {
            CHECK(false, "Play() for pause-at-EOS test");
            (void)player.Stop();
            break;
        }

        const uint32_t total = player.GetTotalFrames();
        bool paused = false;

        // Pause once the last ~1024 frames remain. Pause() either wins
        // (state Paused) or loses to end-of-stream (Err with the state
        // already Stopped).
        while (!skip) {
            const auto state = player.GetState();
            if (state == kessoku::audio::PlaybackState::Stopped) {
                break;
            }
            if (state == kessoku::audio::PlaybackState::DeviceLost) {
                ReportSkip("SKIP: pause-at-EOS test (device lost)\n");
                skip = true;
                break;
            }
            if (state != kessoku::audio::PlaybackState::Playing) {
                CHECK(false, "Unexpected state before pause at EOS");
                break;
            }
            if (total > 1024 && player.GetPosition() < total - 1024) {
                Sleep(1);
                continue;
            }

            auto pauseStatus = player.Pause();
            if (pauseStatus.IsOk()) {
                paused = true;
                break;
            }
            if (player.GetState() == kessoku::audio::PlaybackState::Stopped) {
                break;
            }
            if (player.GetState() ==
                kessoku::audio::PlaybackState::DeviceLost) {
                ReportSkip("SKIP: pause-at-EOS test (device lost)\n");
                skip = true;
                break;
            }
            CHECK(false, "Pause() near EOS fails unexpectedly");
            break;
        }

        if (paused) {
            CHECK(player.GetState() == kessoku::audio::PlaybackState::Paused,
                  "State is Paused after pause near EOS");
            CHECK(player.Resume().IsOk(), "Resume() after pause near EOS");

            // At most ~1024 frames remain, so a live render thread reaches
            // Stopped well inside this window. The dead render thread left
            // by the old race stays Playing.
            bool stopped = false;
            for (int i = 0; i < 100; ++i) {
                const auto state = player.GetState();
                if (state == kessoku::audio::PlaybackState::Stopped) {
                    stopped = true;
                    break;
                }
                if (state == kessoku::audio::PlaybackState::DeviceLost) {
                    ReportSkip("SKIP: pause-at-EOS test (device lost)\n");
                    skip = true;
                    break;
                }
                Sleep(20);
            }
            CHECK(stopped || skip,
                  "Track reaches Stopped after Resume near EOS");
        }

        (void)player.Stop();
    }

    CleanupTempWav(wavPath);
}

// Test 32: a failed FLAC seek must not move the reported position. libFLAC
// flushes the decoder to an indeterminate file position when seek_absolute()
// fails, so publishing the requested target in currentFrame_ would make
// GetPosition() disagree with the audio a later Resume() decodes (or with
// the clean end-of-stream the flushed decoder hits). The player must restore
// the last known-good frame instead and report failure with the position
// unchanged.
void RunFlacSeekFailureTest() {
    std::wstring flacPath = CreateTempFlac(
        L"\\kessoku_test_player32_", 44100, 16, 2, 441000);
    CHECK(!flacPath.empty(), "Create temp FLAC for seek-failure test");
    if (flacPath.empty()) {
        return;
    }

    // Keep STREAMINFO (still declaring 441000 samples) and roughly half the
    // audio. Seeking to sample 400000 then has no frame to land on inside
    // the surviving data and fails deterministically.
    CHECK(TruncateFileToHalf(flacPath),
          "Truncate FLAC after its STREAMINFO block");

    auto result = kessoku::audio::Player::CreateUnchecked(flacPath);
    if (result.IsErr() && IsEnvironmentSkipCode(result.GetError().code)) {
        ReportSkip("SKIP: FLAC seek-failure test "
               "(no compatible exclusive-mode audio device)\n");
    } else {
        CHECK(result.IsOk(), "Player::Create for FLAC seek-failure test");
    }

    if (result.IsOk()) {
        auto& player = result.Value();
        CHECK(player.Play().IsOk(), "Play() for FLAC seek-failure test");
        Sleep(50);
        CHECK(player.Pause().IsOk(), "Pause() before failed FLAC seek");

        const uint32_t total = player.GetTotalFrames();
        const uint32_t posBefore = player.GetPosition();
        CHECK(total == 441000, "STREAMINFO total survives truncation");
        CHECK(posBefore < 400000, "Playback position is before the cut");

        auto seekStatus = player.Seek(400000);
        CHECK(seekStatus.IsErr(), "Seek past the truncated audio fails");
        CHECK(player.GetPosition() == posBefore,
              "Failed seek leaves the reported position unchanged");
        CHECK(player.GetState() == kessoku::audio::PlaybackState::Paused,
              "Player stays Paused after a failed seek");

        // Restoring the reported number is not enough: the decoder itself
        // must be back at posBefore, so playback has to advance from there.
        CHECK(player.Resume().IsOk(), "Resume() after failed FLAC seek");
        bool advanced = false;
        for (int i = 0; i < 80; ++i) {
            if (player.GetState() != kessoku::audio::PlaybackState::Playing) {
                break;
            }
            if (player.GetPosition() > posBefore) {
                advanced = true;
                break;
            }
            Sleep(25);
        }
        CHECK(advanced, "Playback advances from the restored position");

        (void)player.Stop();
    }

    CleanupTempFlac(flacPath);
}

// Test 33: FlacReader::Open must report a failed start-position seek. Its
// documented contract is "position at startSample ... returns an error
// message on failure", but a failed seek_absolute() only flushed the decoder
// and then returned success. A caller would read audio from an unspecified
// point while believing playback starts at startSample. Device-free: this
// exercises the decoder contract directly.
void RunFlacReaderOpenSeekFailureTest() {
    std::wstring flacPath = CreateTempFlac(
        L"\\kessoku_test_player33_", 44100, 16, 2, 441000);
    CHECK(!flacPath.empty(), "Create temp FLAC for reader-open seek test");
    if (flacPath.empty()) {
        return;
    }

    CHECK(TruncateFileToHalf(flacPath),
          "Truncate FLAC for reader-open seek test");

    kessoku::audio::FlacFormat fmt{};
    CHECK(kessoku::audio::ParseFlacFormatUnchecked(flacPath, fmt).empty(),
          "STREAMINFO still parses after truncation");

    kessoku::audio::FlacReader reader;
    CHECK(reader.OpenUnchecked(flacPath, fmt, 0).empty(),
          "FlacReader::Open at stream start succeeds");
    CHECK(reader.IsOpen(), "FlacReader is open after a start-position open");
    reader.Close();

    kessoku::audio::FlacReader failingReader;
    const std::string err = failingReader.OpenUnchecked(flacPath, fmt, 400000);
    CHECK(!err.empty(),
          "FlacReader::Open reports an unreachable start sample");
    CHECK(!failingReader.IsOpen(),
          "Failed start-position open leaves the reader closed");

    CleanupTempFlac(flacPath);
}

// Test 34: when a failed FLAC seek cannot restore the previous frame either,
// the player must end the stream rather than leave a Paused player that
// would resume at an unknown position. Truncating the file down to metadata
// after Pause() makes both the requested sample and the previous sample
// unreachable, forcing the terminal branch of the seek-failure recovery.
void RunFlacSeekRestoreFailureTest() {
    std::wstring flacPath = CreateTempFlac(
        L"\\kessoku_test_player34_", 44100, 16, 2, 441000);
    CHECK(!flacPath.empty(), "Create temp FLAC for seek-restore test");
    if (flacPath.empty()) {
        return;
    }

    auto result = kessoku::audio::Player::CreateUnchecked(flacPath);
    if (result.IsErr() && IsEnvironmentSkipCode(result.GetError().code)) {
        ReportSkip("SKIP: FLAC seek-restore test "
               "(no compatible exclusive-mode audio device)\n");
    } else {
        CHECK(result.IsOk(), "Player::Create for FLAC seek-restore test");
    }

    if (result.IsOk()) {
        auto& player = result.Value();
        CHECK(player.Play().IsOk(), "Play() for FLAC seek-restore test");
        Sleep(50);
        CHECK(player.Pause().IsOk(), "Pause() before seek-restore test");
        const uint32_t posBefore = player.GetPosition();
        CHECK(posBefore < 400000, "Position is before the requested seek");

        // FLAC metadata starts with 'fLaC' + a 4-byte block header + the
        // 34-byte STREAMINFO payload. Dropping every audio frame afterwards
        // leaves both the requested sample and posBefore unreachable.
        CHECK(TruncateFile(flacPath, 42),
              "Truncate FLAC down to its metadata");

        auto seekStatus = player.Seek(400000);
        CHECK(seekStatus.IsErr(), "Seek fails with no audio left");
        CHECK(player.GetPosition() == posBefore,
              "Position stays unchanged when restore also fails");
        CHECK(player.GetState() == kessoku::audio::PlaybackState::Stopped,
              "Unrestorable seek ends the stream instead of Pausing");

        (void)player.Stop();
    }

    CleanupTempFlac(flacPath);
}

// Deterministic file-I/O fault injection for the F-04 failure paths. These
// need an exclusive-mode device for Player::Create, but no real disk error:
// the hook is installed only after playback is paused, so the fixture itself
// always opens and seeks normally.
int gSeekHookCalls = 0;

bool FailFirstSeekHook(void* handle, int64_t distance,
                       uint32_t moveMethod) {
    ++gSeekHookCalls;
    if (gSeekHookCalls == 1) {
        return false;
    }
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(distance);
    return SetFilePointerEx(static_cast<HANDLE>(handle), position, nullptr,
                            static_cast<DWORD>(moveMethod)) != FALSE;
}

bool FailEverySeekHook(void*, int64_t, uint32_t) { return false; }

bool FailEveryReadHook(void*, void*, uint32_t, uint32_t* bytesRead) {
    if (bytesRead != nullptr) {
        *bytesRead = 0;
    }
    return false;
}

int32_t DeviceInvalidatedGetBufferHook(void*, uint32_t, void** data) {
    if (data != nullptr) {
        *data = nullptr;
    }
    return static_cast<int32_t>(AUDCLNT_E_DEVICE_INVALIDATED);
}

int32_t FailStopAudioClientHook(void*) {
    return static_cast<int32_t>(E_FAIL);
}

// Pass-through hooks that record when audio data was last queued and when the
// client was stopped. Written by the render thread, read after it finished.
std::atomic<int64_t> gLastDataReleaseTicks{0};
std::atomic<int64_t> gStopTicks{0};
std::atomic<uint32_t> gLastReleaseFlags{0};

int64_t NowTicks() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

int32_t RecordReleaseBufferHook(void* renderClient, uint32_t frames,
                                uint32_t flags) {
    if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) == 0) {
        gLastDataReleaseTicks = NowTicks();
    }
    gLastReleaseFlags = flags;
    return static_cast<int32_t>(
        static_cast<IAudioRenderClient*>(renderClient)
            ->ReleaseBuffer(frames, flags));
}

int32_t RecordStopAudioClientHook(void* audioClient) {
    gStopTicks = NowTicks();
    return static_cast<int32_t>(
        static_cast<IAudioClient*>(audioClient)->Stop());
}

// Test 39: at the end of a track the endpoint still holds the last buffer
// queued plus the one playing. Stop() must wait for both, with silence queued
// behind the data, or the end of the track is never heard.
void RunEndOfStreamDrainTest() {
    using kessoku::audio::PlaybackState;
    using kessoku::audio::StopReason;
    using kessoku::audio::detail::PlayerIoHooks;
    using kessoku::audio::detail::SetPlayerIoHooksForTest;

    UINT32 bufFrames = 0;
    if (!QueryExclusiveBufferFrames(44100, 16, 2, bufFrames) ||
        bufFrames == 0) {
        ReportSkip("SKIP: end-of-stream drain test "
                   "(no compatible exclusive-mode audio device)\n");
        return;
    }

    std::wstring wavPath = CreateTempWav(L"\\kessoku_test_player40_", 44100,
                                         16, 2, bufFrames * 4 + bufFrames / 2);
    CHECK(!wavPath.empty(), "Create temp WAV for drain test");
    if (wavPath.empty()) {
        return;
    }
    auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
    if (result.IsErr() && IsEnvironmentSkipCode(result.GetError().code)) {
        ReportSkip("SKIP: end-of-stream drain test "
                   "(no compatible exclusive-mode audio device)\n");
    } else {
        CHECK(result.IsOk(), "Player::Create for drain test");
    }
    if (result.IsOk()) {
        auto player = std::move(result.Value());
        gLastDataReleaseTicks = 0;
        gStopTicks = 0;
        PlayerIoHooks hooks{};
        hooks.releaseBuffer = RecordReleaseBufferHook;
        hooks.stopAudioClient = RecordStopAudioClientHook;
        SetPlayerIoHooksForTest(&hooks);
        CHECK(player.Play().IsOk(), "Play() for drain test");
        for (int i = 0; i < 100; ++i) {
            if (player.GetState() == PlaybackState::Stopped) {
                break;
            }
            Sleep(50);
        }
        SetPlayerIoHooksForTest(nullptr);
        CHECK(player.GetStopReason() == StopReason::CleanEndOfStream,
              "Drain fixture ends cleanly");
        CHECK(gLastReleaseFlags.load() == AUDCLNT_BUFFERFLAGS_SILENT,
              "Silence is queued behind the last data buffer");

        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        const double waitedMs =
            static_cast<double>(gStopTicks.load() -
                                gLastDataReleaseTicks.load()) *
            1000.0 / static_cast<double>(frequency.QuadPart);
        const double bufferMs = bufFrames * 1000.0 / 44100.0;
        printf("[info] Test39 buffer=%.1f ms, stop %.1f ms after last data\n",
               bufferMs, waitedMs);
        // Data queued right after a buffer event finishes two buffers later.
        CHECK(waitedMs >= 1.5 * bufferMs,
              "Stop waits for the queued audio to play");

        (void)player.Stop();
    }
    CleanupTempWav(wavPath);
}

// Test 40: a seek restarts the stream from the render thread. Right after
// Play(), mid-stream or while paused, it must not make that thread fail.
void RunSeekRestartTest() {
    using kessoku::audio::PlaybackState;
    using kessoku::audio::StopReason;
    std::wstring wavPath =
        CreateTempWav(L"\\kessoku_test_player41_", 44100, 16, 2, 8820);
    CHECK(!wavPath.empty(), "Create temp WAV for seek test");
    if (wavPath.empty()) {
        return;
    }
    // 20 runs seek right after Play(); 10 more seek mid-stream, every other
    // one of those while paused.
    for (int run = 0; run < 30; ++run) {
        auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
        if (result.IsErr()) {
            if (IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: seek test "
                           "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(false, "Player::Create for seek test");
            }
            break;
        }
        auto player = std::move(result.Value());
        CHECK(player.Play().IsOk(), "Play() for seek test");
        const bool midStream = run >= 20;
        const bool paused = midStream && run % 2 == 1;
        if (midStream) {
            Sleep(30);
        }
        if (paused) {
            CHECK(player.Pause().IsOk(), "Pause() before a mid-stream seek");
        }
        CHECK(player.Seek(1000).IsOk(), "Seek() during the stream");
        if (paused) {
            CHECK(player.Resume().IsOk(), "Resume() after a paused seek");
        }
        for (int i = 0; i < 200; ++i) {
            if (player.GetState() == PlaybackState::Stopped) {
                break;
            }
            Sleep(5);
        }
        CHECK(player.GetStopReason() == StopReason::CleanEndOfStream,
              "A seek still ends cleanly");
        (void)player.Stop();
    }
    CleanupTempWav(wavPath);
}

void RunPlayerIoFailureTests() {
    using kessoku::audio::detail::PlayerIoHooks;
    using kessoku::audio::detail::SetPlayerIoHooksForTest;
    using kessoku::audio::PlaybackState;
    using kessoku::audio::StopReason;

    // WAV seek: a failed target seek must leave the reported position
    // unchanged; when even the restore seek fails, the stream must end with
    // an explicit source error rather than look like a clean finish.
    {
        std::wstring wavPath = CreateTempWav(
            L"\\kessoku_test_player36_", 44100, 16, 2, 441000);
        CHECK(!wavPath.empty(), "Create temp WAV for seek-fault test");
        if (!wavPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: WAV seek-fault test "
                           "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(), "Player::Create for WAV seek-fault test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());
                CHECK(player.Play().IsOk(), "Play() for WAV seek-fault test");
                Sleep(100);
                CHECK(player.Pause().IsOk(), "Pause() before WAV seek fault");
                const uint32_t posBefore = player.GetPosition();

                PlayerIoHooks hooks{};
                hooks.seek = FailFirstSeekHook;
                gSeekHookCalls = 0;
                SetPlayerIoHooksForTest(&hooks);
                const auto failedSeek = player.Seek(200000);
                SetPlayerIoHooksForTest(nullptr);
                CHECK(failedSeek.IsErr(), "WAV Seek reports a failed seek");
                CHECK(player.GetPosition() == posBefore,
                      "Failed WAV seek leaves the position unchanged");
                CHECK(player.GetState() == PlaybackState::Paused,
                      "Recoverable WAV seek failure stays Paused");

                hooks.seek = FailEverySeekHook;
                SetPlayerIoHooksForTest(&hooks);
                const auto unrestorableSeek = player.Seek(300000);
                SetPlayerIoHooksForTest(nullptr);
                CHECK(unrestorableSeek.IsErr(),
                      "Unrestorable WAV seek reports failure");
                CHECK(player.GetPosition() == posBefore,
                      "Unrestorable WAV seek keeps the old position");
                CHECK(player.GetState() == PlaybackState::Stopped,
                      "Unrestorable WAV seek ends the stream");
                CHECK(player.GetStopReason() == StopReason::SourceError,
                      "Unrestorable WAV seek records SourceError");
                CHECK(!player.GetLastStreamError().empty(),
                      "Unrestorable WAV seek records a diagnosable error");

                (void)player.Stop();
            }

            CleanupTempWav(wavPath);
        }
    }

    // WAV read: a render-thread read failure must stop the stream with a
    // source error, not spin or report a clean end.
    {
        std::wstring wavPath = CreateTempWav(
            L"\\kessoku_test_player37_", 44100, 16, 2, 441000);
        CHECK(!wavPath.empty(), "Create temp WAV for read-fault test");
        if (!wavPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: WAV read-fault test "
                           "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(), "Player::Create for WAV read-fault test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());
                CHECK(player.Play().IsOk(), "Play() for WAV read-fault test");
                Sleep(100);

                PlayerIoHooks hooks{};
                hooks.read = FailEveryReadHook;
                SetPlayerIoHooksForTest(&hooks);
                bool stopped = false;
                for (int i = 0; i < 100; ++i) {
                    if (player.GetState() == PlaybackState::Stopped) {
                        stopped = true;
                        break;
                    }
                    Sleep(50);
                }
                SetPlayerIoHooksForTest(nullptr);
                CHECK(stopped, "WAV read failure ends playback");
                CHECK(player.GetStopReason() == StopReason::SourceError,
                      "WAV read failure records SourceError");
                CHECK(!player.GetLastStreamError().empty(),
                      "WAV read failure records a diagnosable error");

                (void)player.Stop();
            }

            CleanupTempWav(wavPath);
        }
    }

    // Clean end: only a natural end-of-stream may report CleanEndOfStream.
    {
        std::wstring wavPath = CreateTempWav(
            L"\\kessoku_test_player38_", 44100, 16, 2, 100);
        CHECK(!wavPath.empty(), "Create temp WAV for clean-end test");
        if (!wavPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: WAV clean-end reason test "
                           "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(), "Player::Create for clean-end test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());
                CHECK(player.Play().IsOk(), "Play() for clean-end test");
                bool stopped = false;
                for (int i = 0; i < 100; ++i) {
                    if (player.GetState() == PlaybackState::Stopped) {
                        stopped = true;
                        break;
                    }
                    Sleep(50);
                }
                CHECK(stopped, "Short WAV reaches Stopped");
                CHECK(player.GetStopReason() == StopReason::CleanEndOfStream,
                      "Natural end records CleanEndOfStream");
                CHECK(player.GetLastStreamError().empty(),
                      "Clean end has no stream error");

                (void)player.Stop();
            }

            CleanupTempWav(wavPath);
        }
    }

    // Finish-tail stop failure: a failed IAudioClient::Stop during the
    // end-of-stream drain must not be reported as a clean finish.
    {
        std::wstring wavPath = CreateTempWav(
            L"\\kessoku_test_player39_", 44100, 16, 2, 100);
        CHECK(!wavPath.empty(), "Create temp WAV for stop-fault test");
        if (!wavPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: finish stop-fault test "
                           "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(), "Player::Create for stop-fault test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());
                PlayerIoHooks hooks{};
                hooks.stopAudioClient = FailStopAudioClientHook;
                SetPlayerIoHooksForTest(&hooks);
                CHECK(player.Play().IsOk(), "Play() for stop-fault test");
                bool stopped = false;
                for (int i = 0; i < 100; ++i) {
                    if (player.GetState() == PlaybackState::Stopped) {
                        stopped = true;
                        break;
                    }
                    Sleep(50);
                }
                SetPlayerIoHooksForTest(nullptr);
                CHECK(stopped, "Stop-fault WAV reaches Stopped");
                CHECK(player.GetStopReason() == StopReason::SourceError,
                      "Failed finish Stop records SourceError");
                CHECK(!player.GetLastStreamError().empty(),
                      "Failed finish Stop records a diagnosable error");

                (void)player.Stop();
            }

            CleanupTempWav(wavPath);
        }
    }
}

// Device-free validation: Player::Create must reject malformed or
// unsupported input before touching audio hardware, so these cases behave
// identically on a machine with no output device.
void RunInvalidInputTests() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetTempPathW(MAX_PATH, buf);
    if (len == 0 || len > MAX_PATH) {
        ReportSkip("SKIP: invalid-input tests (no temp path)\n");
        return;
    }
    const std::wstring dir =
        std::wstring(buf) + L"\\kessoku_test_player_invalid_";
    if (!CreateDirectoryW(dir.c_str(), nullptr) &&
        GetLastError() != ERROR_ALREADY_EXISTS) {
        ReportSkip("SKIP: invalid-input tests (could not create temp directory)\n");
        return;
    }

    const auto expectCreateError =
        [](std::wstring_view path, kessoku::core::ErrorCode code,
           const char* desc) {
            auto result = kessoku::audio::Player::CreateUnchecked(path);
            CHECK(result.IsErr() && result.GetError().code == code, desc);
        };

    // Missing, empty, and non-file paths fail while opening, never during
    // device negotiation, and report the open failure the handle layer
    // classified rather than a format-parse error.
    expectCreateError(L"", kessoku::core::ErrorCode::NotFound,
                      "empty WAV path is rejected");
    expectCreateError(dir + L"\\missing.wav",
                      kessoku::core::ErrorCode::NotFound,
                      "missing WAV path is rejected");
    expectCreateError(dir + L"\\missing.flac",
                      kessoku::core::ErrorCode::NotFound,
                      "missing FLAC path is rejected");

    const std::wstring directoryPath = dir + L"\\as_file.wav";
    std::wstring directoryCreated = directoryPath;
    if (CreateDirectoryW(directoryCreated.c_str(), nullptr) ||
        GetLastError() == ERROR_ALREADY_EXISTS) {
        expectCreateError(directoryPath,
                          kessoku::core::ErrorCode::AccessDenied,
                          "directory at a .wav path is rejected");
        RemoveDirectoryW(directoryCreated.c_str());
    }

    // Random bytes must fail in the format parser.
    const std::wstring randomWav = dir + L"\\random.wav";
    const std::wstring randomFlac = dir + L"\\random.flac";
    {
        HANDLE hFile = CreateFileW(
            randomWav.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        bool wrote = false;
        if (hFile != INVALID_HANDLE_VALUE) {
            std::vector<uint8_t> bytes(1024);
            for (size_t i = 0; i < bytes.size(); ++i) {
                bytes[i] = static_cast<uint8_t>(i * 37u + 11u);
            }
            DWORD written = 0;
            wrote = WriteFile(hFile, bytes.data(),
                              static_cast<DWORD>(bytes.size()), &written,
                              nullptr) != 0 &&
                    written == bytes.size();
            CloseHandle(hFile);
        }
        CHECK(wrote, "write random WAV fixture for Player::Create");
        if (wrote) {
            expectCreateError(randomWav,
                              kessoku::core::ErrorCode::AudioInitFailed,
                              "random bytes at a .wav path are rejected");
        }

        HANDLE hFlac = CreateFileW(
            randomFlac.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        wrote = false;
        if (hFlac != INVALID_HANDLE_VALUE) {
            std::vector<uint8_t> bytes(1024);
            for (size_t i = 0; i < bytes.size(); ++i) {
                bytes[i] = static_cast<uint8_t>(i * 53u + 7u);
            }
            DWORD written = 0;
            wrote = WriteFile(hFlac, bytes.data(),
                              static_cast<DWORD>(bytes.size()), &written,
                              nullptr) != 0 &&
                    written == bytes.size();
            CloseHandle(hFlac);
        }
        CHECK(wrote, "write random FLAC fixture for Player::Create");
        if (wrote) {
            expectCreateError(randomFlac,
                              kessoku::core::ErrorCode::AudioInitFailed,
                              "random bytes at a .flac path are rejected");
        }
    }

    // Structurally valid WAV with zero format fields fails before hardware.
    const std::wstring zeroRateWav = dir + L"\\zero_rate.wav";
    CHECK(CreateTestWav(zeroRateWav, 0, 16, 2, 0),
          "write WAV with a zero sample rate");
    expectCreateError(zeroRateWav,
                      kessoku::core::ErrorCode::AudioInitFailed,
                      "Player::Create rejects a zero WAV sample rate");
    DeleteFileW(zeroRateWav.c_str());

    const std::wstring zeroChannelsWav = dir + L"\\zero_channels.wav";
    CHECK(CreateTestWav(zeroChannelsWav, 44100, 16, 0, 0),
          "write WAV with zero channels");
    expectCreateError(zeroChannelsWav,
                      kessoku::core::ErrorCode::AudioInitFailed,
                      "Player::Create rejects zero WAV channels");
    DeleteFileW(zeroChannelsWav.c_str());

    // PCM bit depths without an exact exclusive-mode container are a format
    // error, not a device error.
    const std::wstring depthWav = dir + L"\\depth20.wav";
    CHECK(CreateTestWav(depthWav, 44100, 20, 2, 0),
          "write 20-bit WAV");
    expectCreateError(depthWav,
                      kessoku::core::ErrorCode::FormatNotSupported,
                      "Player::Create rejects a 20-bit WAV");
    DeleteFileW(depthWav.c_str());

    const std::wstring depthFlac = dir + L"\\depth12.flac";
    CHECK(CreateTestFlac(depthFlac, 44100, 12, 1, 100),
          "write 12-bit FLAC");
    expectCreateError(depthFlac,
                      kessoku::core::ErrorCode::FormatNotSupported,
                      "Player::Create rejects a 12-bit FLAC");
    DeleteFileW(depthFlac.c_str());

    // FLAC itself permits 4-bit samples, but there is no 4-bit PCM wire
    // container; Player must reject it before device negotiation. libFLAC's
    // encoder refuses 4-bit output under its streamable-subset default, so
    // patch STREAMINFO on a valid file instead.
    const std::wstring depth4Flac = dir + L"\\depth4.flac";
    CHECK(CreateTestFlac(depth4Flac, 44100, 16, 1, 100),
          "write FLAC for the 4-bit depth patch");
    CHECK(PatchFlacBitsPerSample(depth4Flac, 4),
          "patch FLAC STREAMINFO to 4 bits per sample");
    expectCreateError(depth4Flac,
                      kessoku::core::ErrorCode::FormatNotSupported,
                      "Player::Create rejects a 4-bit FLAC");
    DeleteFileW(depth4Flac.c_str());

    // More than eight channels is outside the exclusive-mode PCM layout
    // Player builds, so it is a format error rather than a device probe.
    const std::wstring nineChannelWav = dir + L"\\channels9.wav";
    CHECK(CreateTestWav(nineChannelWav, 44100, 16, 9, 0),
          "write 9-channel WAV");
    expectCreateError(nineChannelWav,
                      kessoku::core::ErrorCode::FormatNotSupported,
                      "Player::Create rejects a 9-channel WAV");
    DeleteFileW(nineChannelWav.c_str());

    // A structurally valid fmt chunk with no data chunk cannot play; the
    // data-chunk lookup fails before hardware is opened.
    const std::wstring noDataWav = dir + L"\\no_data.wav";
    CHECK(CreateTestWav(noDataWav, 44100, 16, 2, 0),
          "write WAV fixture for the missing data chunk");
    CHECK(OverwriteFileBytes(noDataWav, 36, "JUNK", 4),
          "relabel the empty data chunk as JUNK");
    expectCreateError(noDataWav,
                      kessoku::core::ErrorCode::AudioInitFailed,
                      "Player::Create rejects a WAV without a data chunk");
    DeleteFileW(noDataWav.c_str());

    // A FLAC whose STREAMINFO has no total sample count cannot be played
    // (position/duration would be unknown), so it fails before hardware.
    const std::wstring unknownLengthFlac = dir + L"\\unknown_length.flac";
    CHECK(CreateTestFlac(unknownLengthFlac, 44100, 16, 2, 0),
          "write FLAC with unknown total samples");
    expectCreateError(unknownLengthFlac,
                      kessoku::core::ErrorCode::FormatNotSupported,
                      "Player::Create rejects unknown-length FLAC explicitly");
    DeleteFileW(unknownLengthFlac.c_str());

    // A corrupt STREAMINFO can claim more 36-bit samples than the uint32_t
    // frame counter can represent; that must fail before hardware too.
    const std::wstring overflowFlac = dir + L"\\overflow_total.flac";
    CHECK(CreateTestFlac(overflowFlac, 44100, 16, 2, 100),
          "write FLAC for total-sample overflow test");
    CHECK(PatchFlacTotalSamples(overflowFlac, 0xFFFFFFFFFULL),
          "patch FLAC total samples above uint32_t");
    expectCreateError(overflowFlac,
                      kessoku::core::ErrorCode::FormatNotSupported,
                      "Player::Create rejects FLAC total samples above 32 bits");
    DeleteFileW(overflowFlac.c_str());

    // Uppercase extension must select the FLAC parser too, not fall through
    // to the WAV path.
    const std::wstring upperGarbage = dir + L"\\GARBAGE.FLAC";
    {
        HANDLE hFile = CreateFileW(
            upperGarbage.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        bool wrote = false;
        if (hFile != INVALID_HANDLE_VALUE) {
            const char bytes[] = "not a flac file";
            DWORD written = 0;
            wrote = WriteFile(hFile, bytes, sizeof(bytes) - 1, &written,
                              nullptr) != 0 &&
                    written == sizeof(bytes) - 1;
            CloseHandle(hFile);
        }
        CHECK(wrote, "write garbage uppercase .FLAC fixture");
        if (wrote) {
            expectCreateError(upperGarbage,
                              kessoku::core::ErrorCode::AudioInitFailed,
                              "uppercase .FLAC garbage takes the FLAC path");
        }
    }
    DeleteFileW(upperGarbage.c_str());

    // Handle-bound containment: Player::Create(root, path) opens the file
    // once, resolves the final path from that handle, and parses from the
    // same handle. Rejection therefore happens before COM/device setup and
    // runs without audio hardware.
    const std::wstring rootDir = dir + L"\\library_root";
    const std::wstring outsideWav = dir + L"\\outside_valid.wav";
    if (CreateDirectoryW(rootDir.c_str(), nullptr) ||
        GetLastError() == ERROR_ALREADY_EXISTS) {
        CHECK(CreateTestWav(outsideWav, 44100, 16, 2, 10),
              "write valid WAV outside the library root");
        auto rootResult = kessoku::core::LibraryRoot::Create(rootDir);
        CHECK(rootResult.IsOk(), "LibraryRoot created for player test");
        if (rootResult.IsOk()) {
            auto outside = kessoku::audio::Player::Create(
                rootResult.Value(), outsideWav);
            Check(outside.IsErr() &&
                      outside.GetError().code ==
                          kessoku::core::ErrorCode::InvalidPath,
                  "Player::Create(root, path) rejects a file outside root",
                  __func__, __LINE__);

            // A reparse point inside the root that resolves outside must
            // fail the handle's final-path check, not just the spelling.
            const std::wstring linkPath = rootDir + L"\\outside_link.wav";
            if (CreateSymbolicLinkW(
                    linkPath.c_str(), outsideWav.c_str(),
                    SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
                auto linked = kessoku::audio::Player::Create(
                    rootResult.Value(), linkPath);
                Check(linked.IsErr() &&
                          linked.GetError().code ==
                              kessoku::core::ErrorCode::InvalidPath,
                      "Player::Create(root, path) rejects an outside symlink",
                      __func__, __LINE__);
                DeleteFileW(linkPath.c_str());
            } else {
                ReportSkip("SKIP: player symlink containment "
                       "(requires Dev Mode or elevation)\n");
            }

            // The same overload accepts an inside file; past format parsing
            // the result depends on the machine's exclusive-mode device.
            const std::wstring insideWav = rootDir + L"\\inside.wav";
            CHECK(CreateTestWav(insideWav, 44100, 16, 2, 10),
                  "write valid WAV inside the library root");
            auto inside = kessoku::audio::Player::Create(
                rootResult.Value(), insideWav);
            if (inside.IsErr() &&
                IsEnvironmentSkipCode(inside.GetError().code)) {
                ReportSkip("SKIP: player root-overload playback "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                Check(inside.IsOk(),
                      "Player::Create(root, path) accepts an inside file",
                      __func__, __LINE__);
                if (inside.IsOk()) {
                    (void)inside.Value().Stop();
                }
            }
        }
        DeleteFileW(outsideWav.c_str());
    } else {
        ReportSkip("SKIP: player containment tests "
               "(could not create directory)\n");
    }

    RemoveDirectoryW(dir.c_str());
}

} // namespace

int main() {
    std::wprintf(L"=== Player Tests ===\n\n");

    RunInvalidInputTests();
    printf("\n");

    // --- Test 1: Create Player from a valid WAV file ---
    {
        std::wstring wavPath = CreateTempWav(
            L"\\kessoku_test_player1_", 44100, 16, 2, 44100); // 1 second
        CHECK(!wavPath.empty(), "Create temp WAV file");

        if (!wavPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: WAV lifecycle test "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(),
                      "Player::Create succeeds for valid WAV");
            }

            if (result.IsOk()) {
                auto& player = result.Value();
                CHECK(player.GetSampleRate() == 44100,
                      "Sample rate matches WAV file");
                CHECK(player.GetTotalFrames() == 44100,
                      "Total frames matches WAV file");
                CHECK(player.GetPosition() == 0,
                      "Initial position is 0");
                CHECK(player.GetState() == kessoku::audio::PlaybackState::Stopped,
                      "Initial state is Stopped");

                (void)player.Stop();
            }

            CleanupTempWav(wavPath);
        }
    }

    // --- Test 2: WAV format parse rejects non-PCM ---
    {
        // Create a WAV with non-PCM format (MP3 = 0x55)
        wchar_t buf[MAX_PATH]{};
        DWORD len = GetTempPathW(MAX_PATH, buf);
        if (len > 0 && len <= MAX_PATH) {
            std::wstring tempDir = std::wstring(buf) + L"\\kessoku_test_player2_";
            std::wstring name = tempDir + L"\\test.wav";
            if (CreateDirectoryW(tempDir.c_str(), nullptr) ||
                GetLastError() == ERROR_ALREADY_EXISTS) {

                HANDLE hFile = CreateFileW(
                    name.data(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hFile != INVALID_HANDLE_VALUE) {
                    char riffHeader[] = "RIFF";
                    uint32_t chunkSize = 40;
                    char waveHeader[] = "WAVE";
                    WriteFile(hFile, riffHeader, 4, nullptr, nullptr);
                    WriteFile(hFile, &chunkSize, 4, nullptr, nullptr);
                    WriteFile(hFile, waveHeader, 4, nullptr, nullptr);

                    char fmtId[] = "fmt ";
                    uint32_t fmtSize = 16;
                    uint16_t audioFormat = 0x55; // non-PCM
                    WriteFile(hFile, fmtId, 4, nullptr, nullptr);
                    WriteFile(hFile, &fmtSize, 4, nullptr, nullptr);
                    WriteFile(hFile, &audioFormat, 2, nullptr, nullptr);
                    uint16_t channels = 2;
                    WriteFile(hFile, &channels, 2, nullptr, nullptr);
                    uint32_t sampleRate = 44100;
                    WriteFile(hFile, &sampleRate, 4, nullptr, nullptr);
                    uint32_t byteRate = 176400;
                    WriteFile(hFile, &byteRate, 4, nullptr, nullptr);
                    uint16_t blockAlign = 4;
                    WriteFile(hFile, &blockAlign, 2, nullptr, nullptr);
                    uint16_t bitsPerSample = 16;
                    WriteFile(hFile, &bitsPerSample, 2, nullptr, nullptr);

                    char dataId[] = "data";
                    uint32_t dataSize = 0;
                    WriteFile(hFile, dataId, 4, nullptr, nullptr);
                    WriteFile(hFile, &dataSize, 4, nullptr, nullptr);

                    CloseHandle(hFile);

                    kessoku::audio::WavFormat fmt;
                    std::string err =
                        kessoku::audio::ParseWavFormatUnchecked(name, fmt);
                    CHECK(!err.empty(), "Non-PCM WAV format rejected");

                    DeleteFileW(name.data());
                    RemoveDirectoryW(tempDir.c_str());
                }
            }
        }
    }

    // --- Test 2b: odd-sized RIFF chunks are padded before the next header ---
    {
        wchar_t buf[MAX_PATH]{};
        DWORD len = GetTempPathW(MAX_PATH, buf);
        if (len > 0 && len <= MAX_PATH) {
            std::wstring tempDir =
                std::wstring(buf) + L"\\kessoku_test_player2b_";
            std::wstring name = tempDir + L"\\odd_chunk.wav";
            if (CreateDirectoryW(tempDir.c_str(), nullptr) ||
                GetLastError() == ERROR_ALREADY_EXISTS) {
                HANDLE hFile = CreateFileW(
                    name.data(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hFile != INVALID_HANDLE_VALUE) {
                    char riffId[] = "RIFF";
                    uint32_t riffSize = 4 + (8 + 4) + (8 + 16);
                    char waveId[] = "WAVE";
                    WriteFile(hFile, riffId, 4, nullptr, nullptr);
                    WriteFile(hFile, &riffSize, 4, nullptr, nullptr);
                    WriteFile(hFile, waveId, 4, nullptr, nullptr);

                    // Three payload bytes plus the mandatory pad byte.
                    char junkId[] = "JUNK";
                    uint32_t junkSize = 3;
                    char junkPayload[] = { 'x', 'y', 'z', 0 };
                    WriteFile(hFile, junkId, 4, nullptr, nullptr);
                    WriteFile(hFile, &junkSize, 4, nullptr, nullptr);
                    WriteFile(hFile, junkPayload, 4, nullptr, nullptr);

                    char fmtId[] = "fmt ";
                    uint32_t fmtSize = 16;
                    uint16_t audioFormat = 1;
                    uint16_t channels = 2;
                    uint32_t sampleRate = 44100;
                    uint32_t byteRate = 176400;
                    uint16_t blockAlign = 4;
                    uint16_t bitsPerSample = 16;
                    WriteFile(hFile, fmtId, 4, nullptr, nullptr);
                    WriteFile(hFile, &fmtSize, 4, nullptr, nullptr);
                    WriteFile(hFile, &audioFormat, 2, nullptr, nullptr);
                    WriteFile(hFile, &channels, 2, nullptr, nullptr);
                    WriteFile(hFile, &sampleRate, 4, nullptr, nullptr);
                    WriteFile(hFile, &byteRate, 4, nullptr, nullptr);
                    WriteFile(hFile, &blockAlign, 2, nullptr, nullptr);
                    WriteFile(hFile, &bitsPerSample, 2, nullptr, nullptr);
                    CloseHandle(hFile);

                    kessoku::audio::WavFormat fmt{};
                    std::string err =
                        kessoku::audio::ParseWavFormatUnchecked(name, fmt);
                    CHECK(err.empty(),
                          "WAV with odd-sized leading chunk parses");
                    CHECK(fmt.sampleRate == 44100 && fmt.channelCount == 2 &&
                              fmt.bitsPerSample == 16,
                          "WAV format fields after an odd-sized chunk");

                    DeleteFileW(name.data());
                    RemoveDirectoryW(tempDir.c_str());
                }
            }
        }
    }

    // --- Test 2c: a leading non-fmt chunk larger than 1MB is legal ---
    RunBigLeadingChunkTest();

    // --- Test 3: Play → Pause → Resume → Stop state transitions ---
    {
        std::wstring wavPath = CreateTempWav(
            L"\\kessoku_test_player3_", 22050, 16, 1, 22050); // 1 second mono
        CHECK(!wavPath.empty(), "Create temp WAV for state test");

        if (!wavPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: WAV state test "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(), "Player::Create for state test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());

                // Initial state: Stopped
                CHECK(player.GetState() == kessoku::audio::PlaybackState::Stopped,
                      "Initial state is Stopped");

                // Play
                auto playStatus = player.Play();
                CHECK(playStatus.IsOk(), "Play() succeeds");

                // Give it a moment to start
                Sleep(100);

                // State should be Playing
                CHECK(player.GetState() == kessoku::audio::PlaybackState::Playing,
                      "State is Playing after Play()");

                // Pause
                auto pauseStatus = player.Pause();
                CHECK(pauseStatus.IsOk(), "Pause() succeeds");
                CHECK(player.GetState() == kessoku::audio::PlaybackState::Paused,
                      "State is Paused after Pause()");

                // Resume
                auto resumeStatus = player.Resume();
                CHECK(resumeStatus.IsOk(), "Resume() succeeds");
                CHECK(player.GetState() == kessoku::audio::PlaybackState::Playing,
                      "State is Playing after Resume()");

                // Stop
                auto stopStatus = player.Stop();
                CHECK(stopStatus.IsOk(), "Stop() succeeds");
                CHECK(player.GetState() == kessoku::audio::PlaybackState::Stopped,
                      "State is Stopped after Stop()");
            }

            CleanupTempWav(wavPath);
        }
    }

    // --- Test 4: GetPosition reports non-zero during playback ---
    {
        std::wstring wavPath = CreateTempWav(
            L"\\kessoku_test_player4_", 44100, 16, 2, 44100);
        CHECK(!wavPath.empty(), "Create temp WAV for position test");

        if (!wavPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: WAV position test "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(), "Player::Create for position test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());

                auto playStatus = player.Play();
                CHECK(playStatus.IsOk(), "Play() for position test");

                // Wait for some playback
                Sleep(200);

                uint32_t pos = player.GetPosition();
                CHECK(pos > 0, "Position is non-zero during playback");
                CHECK(pos <= 44100, "Position is within total frames");

                (void)player.Stop();
            }

            CleanupTempWav(wavPath);
        }
    }

    // --- Test 5: Seek repositions playback ---
    {
        std::wstring wavPath = CreateTempWav(
            L"\\kessoku_test_player5_", 44100, 16, 2, 44100);
        CHECK(!wavPath.empty(), "Create temp WAV for seek test");

        if (!wavPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: WAV seek test "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(), "Player::Create for seek test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());

                auto playStatus = player.Play();
                CHECK(playStatus.IsOk(), "Play() for seek test");

                Sleep(100);

                uint32_t posBefore = player.GetPosition();
                CHECK(posBefore <= 44100,
                      "Position before seek is within total frames");

                // Seek to frame 10000
                auto seekStatus = player.Seek(10000);
                CHECK(seekStatus.IsOk(), "Seek() succeeds");
                // Seek() auto-resumes when called while Playing, so the
                // render thread may legitimately advance past the target
                // before this read. Exactness is asserted by the paused-seek
                // tests; here only the reposition itself is required.
                const uint32_t posAfterSeek = player.GetPosition();
                CHECK(posAfterSeek >= 10000,
                      "Position is at least 10000 after Seek(10000)");
                CHECK(posAfterSeek < player.GetTotalFrames(),
                      "Position is within total frames after Seek(10000)");

                (void)player.Stop();
            }

            CleanupTempWav(wavPath);
        }
    }

    // --- Test 6: Device loss state transition ---
    // Deterministic seam: inject AUDCLNT_E_DEVICE_INVALIDATED from
    // IAudioRenderClient::GetBuffer on the render thread, which is the same
    // code path real endpoint invalidation takes. No hardware manipulation.
    {
        std::wstring wavPath = CreateTempWav(
            L"\\kessoku_test_player6_", 44100, 16, 2, 44100);
        CHECK(!wavPath.empty(), "Create temp WAV for device loss test");

        if (!wavPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: device-loss test "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(), "Player::Create for device loss test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());

                kessoku::audio::detail::PlayerIoHooks hooks{};
                hooks.getBuffer = DeviceInvalidatedGetBufferHook;
                kessoku::audio::detail::SetPlayerIoHooksForTest(&hooks);
                CHECK(player.Play().IsOk(),
                      "Play() for device loss test");
                bool lost = false;
                for (int i = 0; i < 100; ++i) {
                    if (player.GetState() ==
                        kessoku::audio::PlaybackState::DeviceLost) {
                        lost = true;
                        break;
                    }
                    Sleep(50);
                }
                kessoku::audio::detail::SetPlayerIoHooksForTest(nullptr);
                CHECK(lost, "Device invalidation reaches DeviceLost state");
                CHECK(player.GetStopReason() ==
                          kessoku::audio::StopReason::DeviceLost,
                      "Device invalidation records DeviceLost stop reason");

                CHECK(player.Stop().IsOk(),
                      "Stop() after device loss cleans up");
                CHECK(player.GetStopReason() ==
                          kessoku::audio::StopReason::DeviceLost,
                      "Stop() preserves the DeviceLost stop reason");
            }

            CleanupTempWav(wavPath);
        }
    }

    // --- Test 7: Stop is idempotent ---
    {
        std::wstring wavPath = CreateTempWav(
            L"\\kessoku_test_player7_", 44100, 16, 2, 44100);
        CHECK(!wavPath.empty(), "Create temp WAV for idempotent stop test");

        if (!wavPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: idempotent-stop test "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(),
                      "Player::Create for idempotent stop test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());

                // Stop when already stopped should succeed
                auto stopStatus1 = player.Stop();
                CHECK(stopStatus1.IsOk(), "Stop() when already stopped succeeds");

                // Another stop should also succeed
                auto stopStatus2 = player.Stop();
                CHECK(stopStatus2.IsOk(), "Second Stop() succeeds");

                CHECK(player.GetState() == kessoku::audio::PlaybackState::Stopped,
                      "State remains Stopped after double Stop()");

                // Stop() released the exclusive stream, so restarting this
                // Player must fail cleanly rather than touch released state.
                CHECK(player.Play().IsErr(), "Play() after Stop() returns Err");
            }

            CleanupTempWav(wavPath);
        }
    }

    // --- Test 8: Invalid WAV path returns Err ---
    {
        auto result = kessoku::audio::Player::CreateUnchecked(
            L"C:\\this\\path\\does\\not\\exist\\file.wav");
        CHECK(result.IsErr(), "Player::Create fails for nonexistent file");

        if (result.IsErr()) {
            CHECK(result.GetError().code ==
                      kessoku::core::ErrorCode::NotFound,
                  "Nonexistent path reports NotFound");
        }
    }

    // --- Test 9: FLAC STREAMINFO probe extracts the file format ---
    {
        std::wstring flacPath = CreateTempFlac(
            L"\\kessoku_test_flac9_", 44100, 16, 2, 44100); // 1 second
        CHECK(!flacPath.empty(), "Create temp FLAC file");

        if (!flacPath.empty()) {
            kessoku::audio::FlacFormat fmt;
            std::string err =
                kessoku::audio::ParseFlacFormatUnchecked(flacPath, fmt);
            CHECK(err.empty(), "ParseFlacFormat succeeds for valid FLAC");
            CHECK(fmt.sampleRate == 44100,
                  "FLAC sample rate matches STREAMINFO");
            CHECK(fmt.channelCount == 2,
                  "FLAC channel count matches STREAMINFO");
            CHECK(fmt.bitsPerSample == 16,
                  "FLAC bit depth matches STREAMINFO");
            CHECK(fmt.totalSamples == 44100,
                  "FLAC total samples matches STREAMINFO");

            CleanupTempFlac(flacPath);
        }
    }

    // --- Test 10: FLAC frame packing is exact for 8/16/24/32-bit ---
    {
        // Stereo 16-bit: known samples, interleaved little-endian.
        {
            const int32_t left[] = {0x0102, -2};
            const int32_t right[] = {0x0304, 0x7FFF};
            const int32_t* channels[] = {left, right};
            std::vector<uint8_t> out;
            bool ok = kessoku::audio::AppendFlacFramePcm(out, channels, 2, 2,
                                                        16);
            CHECK(ok, "Pack 16-bit stereo frame");
            const uint8_t expected[] = {0x02, 0x01, 0x04, 0x03,
                                        0xFE, 0xFF, 0xFF, 0x7F};
            CHECK(out.size() == sizeof(expected),
                  "16-bit stereo packed size");
            CHECK(std::memcmp(out.data(), expected, sizeof(expected)) == 0,
                  "16-bit stereo packed bytes exact");
        }
        // Mono 8-bit: signed FLAC samples map to unsigned PCM.
        {
            const int32_t mono[] = {-128, 0, 127};
            const int32_t* channels[] = {mono};
            std::vector<uint8_t> out;
            bool ok = kessoku::audio::AppendFlacFramePcm(out, channels, 1, 3,
                                                        8);
            CHECK(ok, "Pack 8-bit mono frame");
            const uint8_t expected[] = {0x00, 0x80, 0xFF};
            CHECK(out.size() == sizeof(expected), "8-bit mono packed size");
            CHECK(std::memcmp(out.data(), expected, sizeof(expected)) == 0,
                  "8-bit mono packed bytes exact");
        }
        // Stereo 24-bit: low 3 bytes, little-endian.
        {
            const int32_t left[] = {0x010203};
            const int32_t right[] = {-1};
            const int32_t* channels[] = {left, right};
            std::vector<uint8_t> out;
            bool ok = kessoku::audio::AppendFlacFramePcm(out, channels, 2, 1,
                                                        24);
            CHECK(ok, "Pack 24-bit stereo frame");
            const uint8_t expected[] = {0x03, 0x02, 0x01, 0xFF, 0xFF, 0xFF};
            CHECK(out.size() == sizeof(expected),
                  "24-bit stereo packed size");
            CHECK(std::memcmp(out.data(), expected, sizeof(expected)) == 0,
                  "24-bit stereo packed bytes exact");
        }
        // Mono 32-bit: full word, little-endian.
        {
            const int32_t mono[] = {0x01020304};
            const int32_t* channels[] = {mono};
            std::vector<uint8_t> out;
            bool ok = kessoku::audio::AppendFlacFramePcm(out, channels, 1, 1,
                                                        32);
            CHECK(ok, "Pack 32-bit mono frame");
            const uint8_t expected[] = {0x04, 0x03, 0x02, 0x01};
            CHECK(out.size() == sizeof(expected),
                  "32-bit mono packed size");
            CHECK(std::memcmp(out.data(), expected, sizeof(expected)) == 0,
                  "32-bit mono packed bytes exact");
        }
        // Unsupported depth is rejected, never converted.
        {
            const int32_t mono[] = {0};
            const int32_t* channels[] = {mono};
            std::vector<uint8_t> out;
            CHECK(!kessoku::audio::AppendFlacFramePcm(out, channels, 1, 1,
                                                     12),
                  "Pack rejects 12-bit depth");
            CHECK(out.empty(), "Rejected pack appends nothing");
        }
    }

    // --- Test 11: Corrupted/truncated FLAC fails cleanly at Create() ---
    {
        wchar_t buf[MAX_PATH]{};
        DWORD len = GetTempPathW(MAX_PATH, buf);
        if (len > 0 && len <= MAX_PATH) {
            std::wstring tempDir =
                std::wstring(buf) + L"\\kessoku_test_flac11_";
            if (CreateDirectoryW(tempDir.c_str(), nullptr) ||
                GetLastError() == ERROR_ALREADY_EXISTS) {
                // Case A: garbage bytes with a .flac extension.
                std::wstring garbage = tempDir + L"\\garbage.flac";
                HANDLE hFile = CreateFileW(
                    garbage.data(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hFile != INVALID_HANDLE_VALUE) {
                    const char junk[] = "this is not a FLAC file at all";
                    WriteFile(hFile, junk, sizeof(junk) - 1, nullptr,
                              nullptr);
                    CloseHandle(hFile);

                    auto result =
                        kessoku::audio::Player::CreateUnchecked(garbage);
                    CHECK(result.IsErr(),
                          "Player::Create fails for garbage FLAC");

                    DeleteFileW(garbage.data());
                }

                // Case B: valid FLAC marker but truncated inside STREAMINFO.
                // 32 bytes is past the "fLaC" marker and block header but
                // short of the 34-byte STREAMINFO payload, so Create fails
                // at format parsing on every machine. Truncating later in
                // the stream would only fail during decoding, which depends
                // on whether exclusive-mode hardware accepted the format.
                std::wstring full = tempDir + L"\\full.flac";
                if (CreateTestFlac(full, 44100, 16, 2, 44100)) {
                    std::wstring truncated = tempDir + L"\\truncated.flac";
                    HANDLE hSrc = CreateFileW(
                        full.data(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                    HANDLE hDst = CreateFileW(
                        truncated.data(), GENERIC_WRITE, 0, nullptr,
                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (hSrc != INVALID_HANDLE_VALUE &&
                        hDst != INVALID_HANDLE_VALUE) {
                        uint8_t head[32]{};
                        DWORD bytesRead = 0;
                        if (ReadFile(hSrc, head, sizeof(head), &bytesRead,
                                     nullptr) &&
                            bytesRead > 0) {
                            WriteFile(hDst, head, bytesRead, nullptr,
                                      nullptr);
                        }
                    }
                    if (hSrc != INVALID_HANDLE_VALUE) CloseHandle(hSrc);
                    if (hDst != INVALID_HANDLE_VALUE) CloseHandle(hDst);

                    auto result =
                        kessoku::audio::Player::CreateUnchecked(truncated);
                    CHECK(result.IsErr(),
                          "Player::Create fails for truncated FLAC");

                    DeleteFileW(truncated.data());
                    DeleteFileW(full.data());
                }
                RemoveDirectoryW(tempDir.c_str());
            }
        }
    }

    // --- Test 12: FLAC bit depth without an exact PCM container is
    // --- FormatNotSupported (no conversion, no fallback) ---
    {
        std::wstring flacPath = CreateTempFlac(
            L"\\kessoku_test_flac12_", 44100, 12, 2, 4410);
        CHECK(!flacPath.empty(), "Create 12-bit temp FLAC file");

        if (!flacPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(flacPath);
            CHECK(result.IsErr(),
                  "Player::Create fails for 12-bit FLAC");
            if (result.IsErr()) {
                CHECK(result.GetError().code ==
                          kessoku::core::ErrorCode::FormatNotSupported,
                      "Error code is FormatNotSupported");
            }

            CleanupTempFlac(flacPath);
        }
    }

    // --- Test 13: Create Player from a valid FLAC file ---
    {
        std::wstring flacPath = CreateTempFlac(
            L"\\kessoku_test_flac13_", 44100, 16, 2, 44100); // 1 second
        CHECK(!flacPath.empty(), "Create temp FLAC for lifecycle test");

        if (!flacPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(flacPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: FLAC lifecycle test "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(),
                      "Player::Create succeeds for valid FLAC");
            }

            if (result.IsOk()) {
                auto& player = result.Value();
                CHECK(player.GetSampleRate() == 44100,
                      "FLAC sample rate matches file");
                CHECK(player.GetTotalFrames() == 44100,
                      "FLAC total frames matches file");
                CHECK(player.GetPosition() == 0,
                      "FLAC initial position is 0");
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Stopped,
                      "FLAC initial state is Stopped");

                (void)player.Stop();
            }

            CleanupTempFlac(flacPath);
        }
    }

    // --- Test 14: FLAC Play -> Pause -> Resume -> Stop ---
    {
        std::wstring flacPath = CreateTempFlac(
            L"\\kessoku_test_flac14_", 22050, 16, 1, 22050); // 1 second mono
        CHECK(!flacPath.empty(), "Create temp FLAC for state test");

        if (!flacPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(flacPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: FLAC state test "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(), "Player::Create for FLAC state test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());

                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Stopped,
                      "FLAC initial state is Stopped");

                auto playStatus = player.Play();
                CHECK(playStatus.IsOk(), "FLAC Play() succeeds");

                Sleep(100);

                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Playing,
                      "FLAC state is Playing after Play()");

                auto pauseStatus = player.Pause();
                CHECK(pauseStatus.IsOk(), "FLAC Pause() succeeds");
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Paused,
                      "FLAC state is Paused after Pause()");

                auto resumeStatus = player.Resume();
                CHECK(resumeStatus.IsOk(), "FLAC Resume() succeeds");
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Playing,
                      "FLAC state is Playing after Resume()");

                auto stopStatus = player.Stop();
                CHECK(stopStatus.IsOk(), "FLAC Stop() succeeds");
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Stopped,
                      "FLAC state is Stopped after Stop()");
            }

            CleanupTempFlac(flacPath);
        }
    }

    // --- Test 15: FLAC Seek repositions playback ---
    {
        std::wstring flacPath = CreateTempFlac(
            L"\\kessoku_test_flac15_", 44100, 16, 2, 44100);
        CHECK(!flacPath.empty(), "Create temp FLAC for seek test");

        if (!flacPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(flacPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: FLAC seek test "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(), "Player::Create for FLAC seek test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());

                auto playStatus = player.Play();
                CHECK(playStatus.IsOk(), "Play() for FLAC seek test");

                Sleep(100);

                uint32_t posBefore = player.GetPosition();
                CHECK(posBefore <= 44100,
                      "FLAC position before seek is within total frames");

                auto seekStatus = player.Seek(10000);
                CHECK(seekStatus.IsOk(), "FLAC Seek() succeeds");
                // Same async-advance allowance as the WAV seek test above.
                const uint32_t posAfterSeek = player.GetPosition();
                CHECK(posAfterSeek >= 10000,
                      "FLAC position is at least 10000 after Seek(10000)");
                CHECK(posAfterSeek < player.GetTotalFrames(),
                      "FLAC position is within total frames after Seek(10000)");

                (void)player.Stop();
            }

            CleanupTempFlac(flacPath);
        }
    }

    // --- Test 16: FlacReader decodes bit-exact PCM with seek (no device) ---
    {
        // 9000 mono frames span several FLAC blocks, so sub-block reads
        // exercise the FIFO bridging. Ramp values stay inside int16 range.
        const uint32_t kFrames = 9000;
        const FLAC__int32 kBase = -9000;
        const FLAC__int32 kStep = 2;
        std::wstring flacPath = CreateTempFlac(
            L"\\kessoku_test_flac16_", 44100, 16, 1, kFrames, kBase, kStep);
        CHECK(!flacPath.empty(), "Create ramp FLAC file");

        if (!flacPath.empty()) {
            kessoku::audio::FlacFormat fmt;
            CHECK(kessoku::audio::ParseFlacFormatUnchecked(flacPath, fmt)
                      .empty(),
                  "Probe ramp FLAC file");

            auto expectedBytes = [&](uint32_t first, uint32_t count) {
                std::vector<uint8_t> bytes;
                bytes.reserve(static_cast<size_t>(count) * 2);
                for (uint32_t i = 0; i < count; ++i) {
                    FLAC__int32 v =
                        kBase + static_cast<FLAC__int32>(first + i) * kStep;
                    const auto sample = static_cast<uint32_t>(v);
                    bytes.push_back(static_cast<uint8_t>(sample & 0xFFU));
                    bytes.push_back(
                        static_cast<uint8_t>((sample >> 8U) & 0xFFU));
                }
                return bytes;
            };

            kessoku::audio::FlacReader reader;
            CHECK(reader.OpenUnchecked(flacPath, fmt, 0).empty(),
                  "FlacReader::Open succeeds");
            CHECK(reader.IsOpen(), "FlacReader is open");

            std::vector<uint8_t> decoded;
            decoded.reserve(static_cast<size_t>(kFrames) * 2);
            std::vector<uint8_t> chunk(static_cast<size_t>(1000) * 2);
            uint32_t totalRead = 0;
            for (int n = 0; n < 9; ++n) {
                uint32_t got = reader.ReadFrames(chunk.data(), 1000);
                CHECK(got == 1000, "Read 1000 frames per call");
                decoded.insert(decoded.end(), chunk.begin(),
                               chunk.begin() +
                                   static_cast<std::ptrdiff_t>(got) * 2);
                totalRead += got;
            }
            CHECK(totalRead == kFrames, "Read all frames");
            CHECK(reader.ReadFrames(chunk.data(), 1000) == 0,
                  "Read past end returns 0");
            CHECK(!reader.HadError(), "No decode error");
            CHECK(decoded == expectedBytes(0, kFrames),
                  "Decoded PCM is bit-exact");

            CHECK(reader.Seek(500), "FlacReader::Seek(500) succeeds");
            uint32_t got = reader.ReadFrames(chunk.data(), 100);
            CHECK(got == 100, "Read 100 frames after seek");
            CHECK(std::memcmp(chunk.data(),
                              expectedBytes(500, 100).data(), 200) == 0,
                  "Seek(500) position is sample-accurate");

            CHECK(reader.Seek(0), "FlacReader::Seek(0) succeeds");
            got = reader.ReadFrames(chunk.data(), 10);
            CHECK(got == 10, "Read 10 frames after re-seek");
            CHECK(std::memcmp(chunk.data(), expectedBytes(0, 10).data(),
                              20) == 0,
                  "Seek(0) position is sample-accurate");

            reader.Close();
            CHECK(!reader.IsOpen(), "FlacReader closed");

            CleanupTempFlac(flacPath);
        }
    }

    // --- Test 17: Play() after natural end-of-stream without Stop() ---
    // Regression: the finished render thread stays joinable, so a second
    // Play() must join it before spawning a replacement instead of
    // move-assigning over it (std::terminate).
    {
        // 0.1s fixture finishes quickly; polling avoids a racy fixed Sleep.
        std::wstring wavPath = CreateTempWav(
            L"\\kessoku_test_player17_", 44100, 16, 2, 4410);
        CHECK(!wavPath.empty(), "Create temp WAV for replay test");

        if (!wavPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: replay test "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(), "Player::Create for replay test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());

                CHECK(player.Play().IsOk(), "First Play() succeeds");

                bool finished = false;
                for (int i = 0; i < 100; ++i) {
                    if (player.GetState() ==
                        kessoku::audio::PlaybackState::Stopped) {
                        finished = true;
                        break;
                    }
                    Sleep(50);
                }
                CHECK(finished, "Track finishes naturally to Stopped");

                auto second = player.Play();
                CHECK(second.IsOk(),
                      "Second Play() after EOS succeeds (no terminate)");
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Playing,
                      "State is Playing after replay");

                for (int i = 0; i < 100; ++i) {
                    if (player.GetState() ==
                        kessoku::audio::PlaybackState::Stopped) {
                        break;
                    }
                    Sleep(50);
                }
                CHECK(player.GetStopReason() ==
                          kessoku::audio::StopReason::CleanEndOfStream,
                      "Replay reaches a clean end");

                (void)player.Stop();
            }

            CleanupTempWav(wavPath);
        }
    }

    // --- Test 18: Play() while Paused resumes without spawning ---
    // Regression: renderThread_ is joinable for the whole Paused interval,
    // so Play() must resume the existing thread (like Resume()) instead of
    // move-assigning a new one over it (std::terminate).
    {
        std::wstring wavPath = CreateTempWav(
            L"\\kessoku_test_player18_", 44100, 16, 2, 44100);
        CHECK(!wavPath.empty(), "Create temp WAV for paused-replay test");

        if (!wavPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: paused-replay test "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(),
                      "Player::Create for paused-replay test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());

                CHECK(player.Play().IsOk(), "Play() succeeds");
                Sleep(100);
                CHECK(player.Pause().IsOk(), "Pause() succeeds");
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Paused,
                      "State is Paused before second Play()");

                auto second = player.Play();
                CHECK(second.IsOk(),
                      "Play() while Paused succeeds (no terminate)");
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Playing,
                      "State is Playing after Play() while Paused");

                (void)player.Stop();
            }

            CleanupTempWav(wavPath);
        }
    }

    // --- Test 19: Pause past the 2s buffer-event timeout still resumes ---
    // Regression: the render thread's WaitForSingleObject(hEvent_, 2000)
    // timeout fired on any Pause() held >= 2s (Pause stops the client, so
    // the event never re-signals), declared DeviceLost, and the thread exit
    // unconditionally stored Stopped. Resume() then failed and Play()
    // restarted from frame 0. A 10s fixture guarantees no natural EOS
    // during the 3s paused hold.
    {
        std::wstring wavPath = CreateTempWav(
            L"\\kessoku_test_player19_", 44100, 16, 2, 441000);
        CHECK(!wavPath.empty(), "Create temp WAV for long-pause test");

        if (!wavPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: long-pause test "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(), "Player::Create for long-pause test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());

                CHECK(player.Play().IsOk(), "Play() succeeds");
                Sleep(200);
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Playing,
                      "State is Playing before pause");

                CHECK(player.Pause().IsOk(), "Pause() succeeds");
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Paused,
                      "State is Paused immediately after Pause()");
                const uint32_t pausedPos = player.GetPosition();

                Sleep(3000);

                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Paused,
                      "State is still Paused after 3s (no false DeviceLost/Stopped)");
                CHECK(player.GetPosition() == pausedPos,
                      "Position unchanged across 3s pause");

                auto resumeStatus = player.Resume();
                CHECK(resumeStatus.IsOk(),
                      "Resume() succeeds after 3s pause");
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Playing,
                      "State is Playing after Resume()");
                CHECK(player.GetPosition() >= pausedPos,
                      "Resume continues from paused position (no restart)");
                CHECK(player.GetPosition() != 0 || pausedPos == 0,
                      "Resume did not restart from frame 0");

                // Resuming must restart the buffer-event stream, not just
                // flip the state: the render thread only advances the
                // position when the audio engine signals its event, so a
                // state-only Resume() would leave playback silent forever.
                const uint32_t resumedPos = player.GetPosition();
                Sleep(1000);
                CHECK(player.GetPosition() > resumedPos,
                      "Position advances after Resume()");
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Playing,
                      "State is still Playing 1s after Resume()");

                (void)player.Stop();
            }

            CleanupTempWav(wavPath);
        }
    }

    // --- Test 20: Mid-stream FLAC decode error stops playback (hang fix) ---
    // A FLAC file with a corrupted frame mid-stream: the decoder hits bad
    // frame sync / CRC, sets error_, and ReadFrames returns 0. Without the
    // fix, currentFrame_ never advances and the render loop spins forever
    // writing silence. With the fix, HadError() is checked and playback
    // stops like natural EOS.
    {
        std::wstring flacPath = CreateTempFlac(
            L"\\kessoku_test_player20_", 44100, 16, 2, 10000);
        CHECK(!flacPath.empty(), "Create temp FLAC for decode-error test");

        if (!flacPath.empty()) {
            // Corrupt a frame in the middle of the file.
            // FLAC frame data starts after the metadata blocks. We corrupt
            // bytes around the middle of the file to trigger a decode error
            // after several good frames have been decoded.
            HANDLE hCorrupt = CreateFileW(
                flacPath.data(), GENERIC_READ | GENERIC_WRITE, 0,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hCorrupt != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER fileEnd;
                GetFileSizeEx(hCorrupt, &fileEnd);
                // Seek to roughly 60% into the file (past STREAMINFO + first
                // few frames, into the middle of frame data).
                LARGE_INTEGER seekPos;
                seekPos.QuadPart = fileEnd.QuadPart * 3 / 5;
                SetFilePointerEx(hCorrupt, seekPos, nullptr, FILE_BEGIN);
                // Overwrite 4 bytes with invalid frame sync pattern (0xFF 0xFB
                // is a sync pattern that won't match valid FLAC framing).
                unsigned char badBytes[] = { 0xFF, 0xFB, 0x00, 0x00 };
                DWORD written = 0;
                WriteFile(hCorrupt, badBytes, sizeof(badBytes), &written, nullptr);
                CloseHandle(hCorrupt);
            }

            auto result = kessoku::audio::Player::CreateUnchecked(flacPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: decode-error test "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(),
                      "Player::Create for decode-error test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());

                CHECK(player.Play().IsOk(), "Play() succeeds for corrupted FLAC");

                // Poll with a bounded deadline. Without the fix, this hangs
                // forever (test binary never exits). With the fix, the player
                // stops within a second or two.
                bool stopped = false;
                for (int i = 0; i < 40; ++i) {
                    if (player.GetState() ==
                        kessoku::audio::PlaybackState::Stopped) {
                        stopped = true;
                        break;
                    }
                    Sleep(250);
                }
                CHECK(stopped,
                      "Corrupted FLAC stops within deadline (not hang)");

                (void)player.Stop();
            }

            CleanupTempFlac(flacPath);
        }
    }

    // --- Test 21: Truncated WAV (overstated data chunk) fails Create() ---
    // A WAV file whose data-chunk header declares more samples than are
    // actually present in the file. Create() rejects it deterministically
    // with a clean error before any audio setup — no playback, no polling.
    // (Runtime detection is inherently ambiguous here: ReadFile past real
    // EOF returns TRUE with 0 bytes, indistinguishable from a short wait,
    // so the header must be validated up front.)
    {
        // Create a WAV with header declaring 441000 frames (10s) but only
        // write 4410 frames (0.1s) of actual data. The file is truncated.
        wchar_t buf[MAX_PATH]{};
        DWORD len = GetTempPathW(MAX_PATH, buf);
        std::wstring tempDir;
        if (len > 0 && len <= MAX_PATH) {
            tempDir = std::wstring(buf) + L"\\kessoku_test_player21_";
            if (!CreateDirectoryW(tempDir.c_str(), nullptr) &&
                GetLastError() != ERROR_ALREADY_EXISTS) {
                tempDir.clear();
            }
        }
        std::wstring wavPath;
        if (!tempDir.empty()) {
            wavPath = tempDir + L"\\test.wav";

            HANDLE hFile = CreateFileW(
                wavPath.data(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                uint32_t bytesPerFrame = 2 * 2; // 16-bit, 2ch
                uint32_t declaredDataSize = 441000 * bytesPerFrame; // 10s
                uint32_t chunkSize = 36 + declaredDataSize;

                char riffHeader[] = "RIFF";
                DWORD chunkSizeBytes = chunkSize;
                char waveHeader[] = "WAVE";
                WriteFile(hFile, riffHeader, 4, nullptr, nullptr);
                WriteFile(hFile, &chunkSizeBytes, 4, nullptr, nullptr);
                WriteFile(hFile, waveHeader, 4, nullptr, nullptr);

                char fmtId[] = "fmt ";
                uint32_t fmtSize = 16;
                uint16_t audioFormat = 1;
                WriteFile(hFile, fmtId, 4, nullptr, nullptr);
                WriteFile(hFile, &fmtSize, 4, nullptr, nullptr);
                WriteFile(hFile, &audioFormat, 2, nullptr, nullptr);
                uint16_t channels = 2;
                WriteFile(hFile, &channels, 2, nullptr, nullptr);
                uint32_t sampleRate = 44100;
                WriteFile(hFile, &sampleRate, 4, nullptr, nullptr);
                uint32_t byteRate = sampleRate * bytesPerFrame;
                WriteFile(hFile, &byteRate, 4, nullptr, nullptr);
                uint16_t blockAlign = 4;
                WriteFile(hFile, &blockAlign, 2, nullptr, nullptr);
                uint16_t bitsPerSample = 16;
                WriteFile(hFile, &bitsPerSample, 2, nullptr, nullptr);

                char dataId[] = "data";
                WriteFile(hFile, dataId, 4, nullptr, nullptr);
                WriteFile(hFile, &declaredDataSize, 4, nullptr, nullptr);

                // Only write 0.1s of actual data (4410 frames)
                std::vector<uint8_t> silence(bytesPerFrame, 0);
                for (uint32_t i = 0; i < 4410; ++i) {
                    WriteFile(hFile, silence.data(), bytesPerFrame, nullptr, nullptr);
                }

                CloseHandle(hFile);
            }
        }
        CHECK(!wavPath.empty(), "Create truncated WAV fixture");

        if (!wavPath.empty()) {
            // Deterministic rejection before any WASAPI setup: no device
            // needed, so no environment SKIP applies here.
            auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
            CHECK(result.IsErr(),
                  "Player::Create fails for truncated WAV");
            if (result.IsErr()) {
                CHECK(result.GetError().code ==
                          kessoku::core::ErrorCode::AudioInitFailed,
                      "Error code is AudioInitFailed");
            }

            DeleteFileW(wavPath.data());
            RemoveDirectoryW(tempDir.c_str());
        }
    }

    // --- Test 22: Final partial buffer releases the full buffer size ---
    // Regression: RenderIteration released framesRead (short count) to an
    // exclusive-mode, event-driven stream. Microsoft's ReleaseBuffer
    // contract rejects that with AUDCLNT_E_BUFFER_SIZE_ERROR: the client
    // must release exactly NumFramesRequested from the preceding GetBuffer
    // (the buffer is pre-silenced via memset; only the reported count was
    // wrong). Every track whose length is not an exact multiple of the
    // negotiated buffer lost its final sub-buffer silently. Position and
    // state cannot see that (position advances before ReleaseBuffer; failure
    // still lands in Stopped), but the stop reason can: a rejected release
    // records SourceError. Buffer size is queried the way Player itself does
    // (GetBufferSize); never hardcoded or assumed.
    {
        const uint32_t kRate = 44100;
        const uint16_t kBits = 16;
        const uint16_t kCh = 2;
        UINT32 bufFrames = 0;
        if (!QueryExclusiveBufferFrames(kRate, kBits, kCh, bufFrames) ||
            bufFrames == 0) {
            ReportSkip("SKIP: misaligned-tail test "
                   "(no compatible exclusive-mode audio device)\n");
        } else {
            printf("[info] Test22 exclusive buffer=%u frames\n", bufFrames);
            uint32_t tail = bufFrames / 2;
            if (tail == 0) {
                tail = 1;
            }
            const uint32_t total = bufFrames * 2 + tail;
            // Confirm misalignment rather than assuming a size.
            CHECK(total % bufFrames != 0,
                  "Fixture length is NOT a multiple of buffer size");
            printf("[info] Test22 misaligned fixture total=%u "
                   "(total%%buf=%u)\n",
                   total, total % bufFrames);

            // WAV case: misaligned length plays to natural EOS.
            {
                std::wstring wavPath = CreateTempWav(
                    L"\\kessoku_test_player22_wav_", kRate, kBits, kCh,
                    total);
                CHECK(!wavPath.empty(),
                      "Create misaligned WAV fixture");

                if (!wavPath.empty()) {
                    auto result =
                        kessoku::audio::Player::CreateUnchecked(wavPath);
                    if (result.IsErr() &&
                        IsEnvironmentSkipCode(result.GetError().code)) {
                        ReportSkip("SKIP: misaligned-WAV test "
                               "(no compatible exclusive-mode audio device)\n");
                    } else {
                        CHECK(result.IsOk(),
                              "Player::Create for misaligned WAV test");
                    }

                    if (result.IsOk()) {
                        auto player = std::move(result.Value());

                        CHECK(player.Play().IsOk(),
                              "Play() succeeds for misaligned WAV");

                        bool finished = false;
                        for (int i = 0; i < 100; ++i) {
                            if (player.GetState() ==
                                kessoku::audio::PlaybackState::Stopped) {
                                finished = true;
                                break;
                            }
                            Sleep(50);
                        }
                        CHECK(finished,
                              "Misaligned WAV finishes naturally to Stopped");
                        CHECK(player.GetPosition() == total,
                              "Misaligned WAV position reaches total");
                        CHECK(player.GetStopReason() ==
                                  kessoku::audio::StopReason::CleanEndOfStream,
                              "Misaligned WAV ends cleanly");

                        (void)player.Stop();
                    }

                    CleanupTempWav(wavPath);
                }
            }

            // FLAC case: same misaligned length, decoded path.
            {
                std::wstring flacPath = CreateTempFlac(
                    L"\\kessoku_test_player22_flac_", kRate, kBits, kCh,
                    total);
                CHECK(!flacPath.empty(),
                      "Create misaligned FLAC fixture");

                if (!flacPath.empty()) {
                    auto result =
                        kessoku::audio::Player::CreateUnchecked(flacPath);
                    if (result.IsErr() &&
                        IsEnvironmentSkipCode(result.GetError().code)) {
                        ReportSkip("SKIP: misaligned-FLAC test "
                               "(no compatible exclusive-mode audio device)\n");
                    } else {
                        CHECK(result.IsOk(),
                              "Player::Create for misaligned FLAC test");
                    }

                    if (result.IsOk()) {
                        auto player = std::move(result.Value());

                        CHECK(player.Play().IsOk(),
                              "Play() succeeds for misaligned FLAC");

                        bool finished = false;
                        for (int i = 0; i < 100; ++i) {
                            if (player.GetState() ==
                                kessoku::audio::PlaybackState::Stopped) {
                                finished = true;
                                break;
                            }
                            Sleep(50);
                        }
                        CHECK(finished,
                              "Misaligned FLAC finishes naturally to Stopped");
                        CHECK(player.GetPosition() == total,
                              "Misaligned FLAC position reaches total");
                        CHECK(player.GetStopReason() ==
                                  kessoku::audio::StopReason::CleanEndOfStream,
                              "Misaligned FLAC ends cleanly");

                        (void)player.Stop();
                    }

                    CleanupTempFlac(flacPath);
                }
            }
        }
    }

    // --- Test 23: WAV Seek while Paused preserves Paused (no auto-resume) ---
    {
        std::wstring wavPath = CreateTempWav(
            L"\\kessoku_test_player23_", 44100, 16, 2, 44100);
        CHECK(!wavPath.empty(), "Create temp WAV for paused-seek test");

        if (!wavPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(wavPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: WAV paused-seek test "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(),
                      "Player::Create for WAV paused-seek test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());

                CHECK(player.Play().IsOk(), "Play() succeeds");
                Sleep(100);
                CHECK(player.Pause().IsOk(), "Pause() succeeds");
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Paused,
                      "State is Paused before Seek()");

                auto seekStatus = player.Seek(10000);
                CHECK(seekStatus.IsOk(), "Seek() while Paused succeeds");
                CHECK(player.GetPosition() == 10000,
                      "Position is 10000 after paused Seek(10000)");
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Paused,
                      "State stays Paused after Seek() (no auto-resume)");

                // Seek while Playing keeps playing (unchanged behavior).
                CHECK(player.Resume().IsOk() ||
                          player.GetState() ==
                              kessoku::audio::PlaybackState::Playing,
                      "Back to Playing for the second half");
                if (player.GetState() ==
                    kessoku::audio::PlaybackState::Paused) {
                    (void)player.Resume();
                }
                auto seekPlaying = player.Seek(20000);
                CHECK(seekPlaying.IsOk(), "Seek() while Playing succeeds");
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Playing,
                      "State stays Playing after Seek() while Playing");
                // Playing seeks may advance before the read; exactness while
                // paused is covered above and in the FLAC paused-seek test.
                const uint32_t posAfterPlayingSeek = player.GetPosition();
                CHECK(posAfterPlayingSeek >= 20000,
                      "Position is at least 20000 after Seek(20000)");
                CHECK(posAfterPlayingSeek < player.GetTotalFrames(),
                      "Position is within total frames after Seek(20000)");

                (void)player.Stop();
            }

            CleanupTempWav(wavPath);
        }
    }

    // --- Test 24: FLAC Seek while Paused preserves Paused (no auto-resume) ---
    {
        std::wstring flacPath = CreateTempFlac(
            L"\\kessoku_test_flac24_", 44100, 16, 2, 44100);
        CHECK(!flacPath.empty(), "Create temp FLAC for paused-seek test");

        if (!flacPath.empty()) {
            auto result = kessoku::audio::Player::CreateUnchecked(flacPath);
            if (result.IsErr() &&
                IsEnvironmentSkipCode(result.GetError().code)) {
                ReportSkip("SKIP: FLAC paused-seek test "
                       "(no compatible exclusive-mode audio device)\n");
            } else {
                CHECK(result.IsOk(),
                      "Player::Create for FLAC paused-seek test");
            }

            if (result.IsOk()) {
                auto player = std::move(result.Value());

                CHECK(player.Play().IsOk(), "FLAC Play() succeeds");
                Sleep(100);
                CHECK(player.Pause().IsOk(), "FLAC Pause() succeeds");
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Paused,
                      "FLAC state is Paused before Seek()");

                auto seekStatus = player.Seek(10000);
                CHECK(seekStatus.IsOk(), "FLAC Seek() while Paused succeeds");
                CHECK(player.GetPosition() == 10000,
                      "FLAC position is 10000 after paused Seek(10000)");
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Paused,
                      "FLAC state stays Paused after Seek()");

                if (player.GetState() ==
                    kessoku::audio::PlaybackState::Paused) {
                    (void)player.Resume();
                }
                auto seekPlaying = player.Seek(20000);
                CHECK(seekPlaying.IsOk(),
                      "FLAC Seek() while Playing succeeds");
                CHECK(player.GetState() ==
                          kessoku::audio::PlaybackState::Playing,
                      "FLAC state stays Playing after Seek() while Playing");

                (void)player.Stop();
            }

            CleanupTempFlac(flacPath);
        }
    }

    // --- Test 25: data chunk larger than 100MB is a valid WAV ---
    // Regression: FindDataChunk applied an arbitrary 100MB "sanity" cap to
    // every chunk, including 'data'. A 16-bit/44.1kHz stereo WAV passes
    // 100MB after ~10 minutes, and 24-bit/96kHz after ~3 minutes, so the cap
    // rejected ordinary music files before any audio setup.
    RunLargeDataChunkTest();

    // --- Test 26: mismatched WAV block alignment is rejected ---
    RunBlockAlignMismatchTest();

    // --- Test 27: Stop() must not consume a caller-owned COM apartment ---
    RunComApartmentOwnershipTest();

    // --- Test 28: playback stops at the real FLAC end even when STREAMINFO
    // --- declares more samples ---
    RunPrematureFlacEndTest();

    // --- Test 29: a WAV truncated after Create() ends instead of spinning ---
    RunWavTruncatedAfterCreateTest();

    // --- Test 30: seeking to the end of a FLAC succeeds ---
    RunFlacSeekToEndTest();

    // --- Test 31: Pause() racing natural end-of-stream must not leave a
    // --- dead paused render thread ---
    RunPauseAtEndOfStreamTest();

    // --- Test 32: a failed FLAC seek must leave the position unchanged ---
    RunFlacSeekFailureTest();

    // --- Test 33: FlacReader::Open reports a failed start-position seek ---
    RunFlacReaderOpenSeekFailureTest();

    // --- Test 34: an unrestorable failed seek ends the stream ---
    RunFlacSeekRestoreFailureTest();

    // --- Test 35: a FLAC truncated after Create() reports the open failure ---
    RunFlacTruncatedBeforePlayTest();

    // --- Tests 36-38: deterministic WAV seek/read fault injection and the
    // --- clean-end stop reason ---
    RunPlayerIoFailureTests();

    // --- Test 39: the end of a track is played before the client stops ---
    RunEndOfStreamDrainTest();

    // --- Test 40: seek restarts the stream cleanly ---
    RunSeekRestartTest();

    std::wprintf(L"\n=== Results: %d failures ===\n", gFailures);
    return SuiteExitCode(gFailures);
}
