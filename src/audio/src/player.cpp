#include "kessoku/audio/player.h"
#include "kessoku/audio/flac_format.h"
#include "kessoku/audio/format_policy.h"
#include "kessoku/audio/wav_format.h"

#define NOMINMAX
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

namespace {

std::atomic<const kessoku::audio::detail::PlayerIoHooks*> gPlayerIoHooks{
    nullptr};

bool HookedSeek(void* handle, int64_t distance, uint32_t moveMethod) {
    const auto* hooks = gPlayerIoHooks.load(std::memory_order_acquire);
    if (hooks != nullptr && hooks->seek != nullptr) {
        return hooks->seek(handle, distance, moveMethod);
    }
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(distance);
    return SetFilePointerEx(static_cast<HANDLE>(handle), position, nullptr,
                            static_cast<DWORD>(moveMethod)) != FALSE;
}

bool HookedRead(void* handle, void* buffer, uint32_t bytes,
                uint32_t* bytesRead) {
    if (bytesRead != nullptr) {
        *bytesRead = 0;
    }
    const auto* hooks = gPlayerIoHooks.load(std::memory_order_acquire);
    if (hooks != nullptr && hooks->read != nullptr) {
        return hooks->read(handle, buffer, bytes, bytesRead);
    }
    DWORD read = 0;
    const BOOL ok = ReadFile(static_cast<HANDLE>(handle), buffer,
                             static_cast<DWORD>(bytes), &read, nullptr);
    if (bytesRead != nullptr) {
        *bytesRead = static_cast<uint32_t>(read);
    }
    return ok != FALSE;
}

HRESULT HookedGetBuffer(IAudioRenderClient* renderClient, UINT32 frames,
                        BYTE** data) {
    const auto* hooks = gPlayerIoHooks.load(std::memory_order_acquire);
    if (hooks != nullptr && hooks->getBuffer != nullptr) {
        return static_cast<HRESULT>(
            hooks->getBuffer(renderClient, frames,
                             reinterpret_cast<void**>(data)));
    }
    return renderClient->GetBuffer(frames, data);
}

HRESULT HookedReleaseBuffer(IAudioRenderClient* renderClient, UINT32 frames,
                            DWORD flags) {
    const auto* hooks = gPlayerIoHooks.load(std::memory_order_acquire);
    if (hooks != nullptr && hooks->releaseBuffer != nullptr) {
        return static_cast<HRESULT>(hooks->releaseBuffer(
            renderClient, frames, static_cast<uint32_t>(flags)));
    }
    return renderClient->ReleaseBuffer(frames, flags);
}

HRESULT HookedStopAudioClient(IAudioClient* audioClient) {
    const auto* hooks = gPlayerIoHooks.load(std::memory_order_acquire);
    if (hooks != nullptr && hooks->stopAudioClient != nullptr) {
        return static_cast<HRESULT>(
            hooks->stopAudioClient(audioClient));
    }
    return audioClient->Stop();
}

std::string FormatHResultText(HRESULT hr) {
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "0x%08lX",
             static_cast<unsigned long>(hr));
    return buffer;
}

kessoku::core::ErrorCode HResultToErrorCode(HRESULT hr) {
    switch (hr) {
        case AUDCLNT_E_UNSUPPORTED_FORMAT:
            return kessoku::core::ErrorCode::DeviceFormatRejected;
        case AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED:
        case AUDCLNT_E_DEVICE_IN_USE:
            return kessoku::core::ErrorCode::ExclusiveModeUnavailable;
        case AUDCLNT_E_DEVICE_INVALIDATED:
        case E_POINTER:
        case E_INVALIDARG:
        default:
            return kessoku::core::ErrorCode::AudioInitFailed;
    }
}

// True when an HRESULT means the endpoint is gone for good (unplugged,
// reconfigured, disabled, removed) or its service died. Both must land the
// player in DeviceLost, distinct from a clean Stopped exit. Sourced from
// Microsoft Learn "Recovering from an Invalid-Device Error" (INVALIDATED)
// and the IAudioClient::GetCurrentPadding remarks (SERVICE_NOT_RUNNING);
// RenderIteration already mapped INVALIDATED, this extends the same treatment
// to the service-death code on every IAudioClient call site that can report
// it, so a dead service cannot decay into Stopped or spin forever.
bool IsDeviceGone(HRESULT hr) {
    return hr == AUDCLNT_E_DEVICE_INVALIDATED ||
           hr == AUDCLNT_E_SERVICE_NOT_RUNNING;
}

// Registers the render thread with MMCSS. The audio engine boosts only its
// own transport threads; without this the exclusive-mode servicing thread
// competes at normal priority and a late wake is an underrun. "Pro Audio" is
// the documented class for a thread servicing a low-latency audio stream.
// Registration failure is non-fatal: playback continues with ordinary
// scheduling rather than refusing to play.
class MmcssRegistration {
public:
    MmcssRegistration() {
        handle_ = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex_);
    }
    ~MmcssRegistration() {
        if (handle_ != nullptr) {
            AvRevertMmThreadCharacteristics(handle_);
        }
    }
    MmcssRegistration(const MmcssRegistration&) = delete;
    MmcssRegistration& operator=(const MmcssRegistration&) = delete;

private:
    HANDLE handle_ = nullptr;
    DWORD taskIndex_ = 0;
};

// The WASAPI objects were activated in the UI thread's apartment, but the
// render thread is a separate thread and declares its own COM model. WASAPI
// interfaces are free-threaded, so the MTA is the documented choice for an
// audio worker. RPC_E_CHANGED_MODE means the thread already has an apartment;
// use it as-is and do not decrement it on exit.
class RenderThreadCom {
public:
    RenderThreadCom() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        owns_ = SUCCEEDED(hr);
    }
    ~RenderThreadCom() {
        if (owns_) {
            CoUninitialize();
        }
    }
    RenderThreadCom(const RenderThreadCom&) = delete;
    RenderThreadCom& operator=(const RenderThreadCom&) = delete;

private:
    bool owns_ = false;
};

WAVEFORMATEXTENSIBLE BuildWavExtensible(const kessoku::audio::WavFormat& fmt) {
    WAVEFORMATEXTENSIBLE wfx{};
    wfx.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wfx.Format.nChannels = fmt.channelCount;
    wfx.Format.nSamplesPerSec = fmt.sampleRate;
    wfx.Format.wBitsPerSample = fmt.bitsPerSample;
    wfx.Format.nBlockAlign =
        static_cast<WORD>(fmt.channelCount * (fmt.bitsPerSample / 8));
    wfx.Format.nAvgBytesPerSec = wfx.Format.nSamplesPerSec * wfx.Format.nBlockAlign;
    wfx.Format.cbSize = 22;

    wfx.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;

    // Channel mask follows the FLAC standard channel ordering (RFC 9639
    // section 9.1.3), which maps 1:1 onto WAVEFORMATEXTENSIBLE speaker
    // positions. The mask selects speaker assignment only; samples pass
    // through untouched. Bit count always equals nChannels, as required
    // by Microsoft's WAVEFORMATEXTENSIBLE docs (drivers reject mismatches).
    switch (fmt.channelCount) {
        case 1:
            wfx.dwChannelMask = KSAUDIO_SPEAKER_MONO;
            break;
        case 2:
            wfx.dwChannelMask = KSAUDIO_SPEAKER_STEREO;
            break;
        case 3:
            // L, R, C.
            wfx.dwChannelMask = KSAUDIO_SPEAKER_3POINT0;
            break;
        case 4:
            wfx.dwChannelMask = KSAUDIO_SPEAKER_QUAD;
            break;
        case 5:
            // FL, FR, FC, BL, BR. No KSAUDIO_SPEAKER_* constant matches
            // the FLAC 5-channel order (5POINT0 uses side instead of back),
            // so spell out the speaker bits explicitly.
            wfx.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT |
                                SPEAKER_FRONT_CENTER | SPEAKER_BACK_LEFT |
                                SPEAKER_BACK_RIGHT;
            break;
        case 6:
            wfx.dwChannelMask = KSAUDIO_SPEAKER_5POINT1;
            break;
        case 7:
            // FL, FR, FC, LFE, BC, SL, SR. No standard constant matches.
            wfx.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT |
                                SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY |
                                SPEAKER_BACK_CENTER | SPEAKER_SIDE_LEFT |
                                SPEAKER_SIDE_RIGHT;
            break;
        case 8:
            // FL, FR, FC, LFE, BL, BR, SL, SR. This is 7POINT1_SURROUND
            // (0x63F), not 7POINT1 (0xFF, wide with FLC/FRC).
            wfx.dwChannelMask = KSAUDIO_SPEAKER_7POINT1_SURROUND;
            break;
        default:
            // Unreachable: Create() rejects channel counts outside 1-8
            // before this runs. Zero (DIRECTOUT) keeps the format invalid
            // so device negotiation fails cleanly instead of mislabeling
            // channels with a stereo mask.
            wfx.dwChannelMask = KSAUDIO_SPEAKER_DIRECTOUT;
            break;
    }

    wfx.Samples.wValidBitsPerSample = fmt.bitsPerSample;
    return wfx;
}

} // namespace

namespace kessoku::audio {

namespace detail {

void SetPlayerIoHooksForTest(const PlayerIoHooks* hooks) noexcept {
    gPlayerIoHooks.store(hooks, std::memory_order_release);
}

} // namespace detail

void Player::AssertCallingThread() const noexcept {
    if (ownerThreadId_ == 0) {
        return;
    }
    assert(ownerThreadId_ == ::GetCurrentThreadId() &&
           "Player public API must be called from the thread that called "
           "Create()");
}

core::Result<Player> Player::CreateUnchecked(std::wstring_view wavPath) {
    return CreateImpl(wavPath, nullptr);
}

core::Result<Player> Player::Create(const core::LibraryRoot& root,
                                    std::wstring_view wavPath) {
    return CreateImpl(wavPath, &root);
}

core::Result<Player> Player::CreateImpl(std::wstring_view wavPath,
                                        const core::LibraryRoot* root) {
    const SourceFormat expectedFormat =
        ExpectedFormatFromExtension(wavPath);

    // Bind the containment decision and every later read to one handle.
    // OpenContained resolves the final path from the handle it just opened
    // and keeps that handle, so a junction or symlink swapped in after the
    // check cannot redirect parsing or playback.
    core::Result<core::FileHandle> opened =
        root != nullptr ? core::FileHandle::OpenContained(*root, wavPath)
                        : core::FileHandle::Open(wavPath);
    if (opened.IsErr()) {
        const core::Error& error = opened.GetError();
        // Containment failures, and the two open failures FileHandle::Open
        // already classifies, keep their code and message: a missing or
        // locked file is not a format problem. Everything else keeps the
        // pre-handle AudioInitFailed behavior rather than inventing a new
        // taxonomy for callers to learn.
        if (error.code == core::ErrorCode::InvalidPath ||
            error.code == core::ErrorCode::NotFound ||
            error.code == core::ErrorCode::AccessDenied) {
            return core::Result<Player>::Err(error.code, error.message);
        }
        return core::Result<Player>::Err(core::ErrorCode::AudioInitFailed,
                                         error.message);
    }
    core::FileHandle source = std::move(opened.Value());

    // Shared extension + content acceptance policy with the metadata reader.
    // Unknown/missing extensions are rejected explicitly instead of being
    // parsed as WAV; valid containers outside the exact exclusive-mode PCM
    // subset keep their typed unsupported reason and map to
    // FormatNotSupported, while malformed files map to AudioInitFailed.
    const SourceValidation validation =
        ValidatePlayableSource(source.get(), expectedFormat);
    if (validation.status == SourceValidationStatus::Unsupported) {
        return core::Result<Player>::Err(
            core::ErrorCode::FormatNotSupported, validation.reason);
    }
    if (validation.status != SourceValidationStatus::Ok) {
        return core::Result<Player>::Err(
            core::ErrorCode::AudioInitFailed, validation.reason);
    }
    const ValidatedSource& validated = validation.source;
    const WavFormat fileFormat = validated.wavFormat;
    const FlacFormat flacFormat = validated.flacFormat;
    const SourceKind sourceKind = validated.format == SourceFormat::Flac
                                      ? SourceKind::Flac
                                      : SourceKind::Wav;
    const char* formatKind = SourceFormatName(validated.format);
    const uint32_t totalFrames = validated.totalFrames;
    const uint64_t dataChunkOffset = validated.dataChunkOffset;
    const uint64_t dataChunkSize = validated.dataChunkSize;

    // Validate the decoded format before touching audio hardware. The shared
    // policy above already checked the container, layout, bit depth, channel
    // count, and data bounds through the same handle.
    uint32_t bytesPerFrame =
        fileFormat.channelCount * (fileFormat.bitsPerSample / 8);

    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    // A thread must balance every successful CoInitializeEx() with one
    // CoUninitialize(), including a call that returns S_FALSE (already
    // initialized with the same model). RPC_E_CHANGED_MODE means another
    // apartment already owns this thread: COM is usable, but that call did
    // not increment the count, so teardown must not decrement it.
    bool ownsComInit = SUCCEEDED(hr);
    if (hr == RPC_E_CHANGED_MODE) {
        hr = S_OK;
    }
    if (FAILED(hr)) {
        return core::Result<Player>::Err(
            core::ErrorCode::AudioInitFailed,
            "COM initialization failed");
    }
    const auto uninitIfOwned = [&ownsComInit] {
        if (ownsComInit) {
            CoUninitialize();
            ownsComInit = false;
        }
    };

    IMMDeviceEnumerator* pEnumerator = nullptr;
    hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr,
        CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
        reinterpret_cast<void**>(&pEnumerator));
    if (FAILED(hr) || pEnumerator == nullptr) {
        uninitIfOwned();
        return core::Result<Player>::Err(
            core::ErrorCode::DeviceNotFound,
            "Could not create device enumerator");
    }

    IMMDevice* pDevice = nullptr;
    hr = pEnumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &pDevice);
    if (FAILED(hr) || pDevice == nullptr) {
        pEnumerator->Release();
        uninitIfOwned();
        return core::Result<Player>::Err(
            core::ErrorCode::DeviceNotFound,
            "Could not get default render device");
    }

    IAudioClient* pAudioClient = nullptr;
    hr = pDevice->Activate(
        __uuidof(IAudioClient), CLSCTX_ALL, nullptr,
        reinterpret_cast<void**>(&pAudioClient));
    if (FAILED(hr) || pAudioClient == nullptr) {
        pDevice->Release();
        pEnumerator->Release();
        uninitIfOwned();
        return core::Result<Player>::Err(
            core::ErrorCode::AudioInitFailed,
            "Could not activate audio client");
    }

    WAVEFORMATEXTENSIBLE wfxExt = BuildWavExtensible(fileFormat);

    WAVEFORMATEX* pClosest = nullptr;
    hr = pAudioClient->IsFormatSupported(
        AUDCLNT_SHAREMODE_EXCLUSIVE,
        reinterpret_cast<WAVEFORMATEX*>(&wfxExt),
        &pClosest);

    if (pClosest) {
        CoTaskMemFree(pClosest);
        pClosest = nullptr;
    }

    // Some device/driver pairs accept 1-2 channel PCM only as a plain
    // WAVEFORMATEX descriptor. The samples are identical (same PCM tag, rate,
    // channels, bit depth and stride); only the header form differs, so this
    // is still exact exclusive-mode PCM with no shared-mode or conversion
    // path. Multi-channel formats need the extensible channel mask, so the
    // fallback is limited to mono/stereo.
    WAVEFORMATEX wfxPlain{};
    bool usePlainFormat = false;
    if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT && fileFormat.channelCount <= 2) {
        wfxPlain.wFormatTag = WAVE_FORMAT_PCM;
        wfxPlain.nChannels = fileFormat.channelCount;
        wfxPlain.nSamplesPerSec = fileFormat.sampleRate;
        wfxPlain.nAvgBytesPerSec = fileFormat.sampleRate * fileFormat.blockAlign;
        wfxPlain.nBlockAlign = fileFormat.blockAlign;
        wfxPlain.wBitsPerSample = fileFormat.bitsPerSample;
        wfxPlain.cbSize = 0;

        pClosest = nullptr;
        hr = pAudioClient->IsFormatSupported(
            AUDCLNT_SHAREMODE_EXCLUSIVE, &wfxPlain, &pClosest);
        if (pClosest) {
            CoTaskMemFree(pClosest);
            pClosest = nullptr;
        }
        usePlainFormat = (hr == S_OK);
    }

    WAVEFORMATEX* acceptedFormat =
        usePlainFormat ? &wfxPlain : reinterpret_cast<WAVEFORMATEX*>(&wfxExt);

    if (hr == S_OK) {
        // format supported
    } else if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT) {
        pAudioClient->Release();
        pDevice->Release();
        pEnumerator->Release();
        uninitIfOwned();
        return core::Result<Player>::Err(
            core::ErrorCode::DeviceFormatRejected,
            std::string("Device does not support this ") + formatKind +
                " format in exclusive mode");
    } else {
        pAudioClient->Release();
        pDevice->Release();
        pEnumerator->Release();
        uninitIfOwned();
        return core::Result<Player>::Err(
            HResultToErrorCode(hr),
            "IsFormatSupported failed: " + FormatHResultText(hr));
    }

    // The buffer is one default device period (the first out parameter),
    // which leaves more slack against underruns than the minimum period.
    REFERENCE_TIME hnsBufferDuration = 0;
    hr = pAudioClient->GetDevicePeriod(&hnsBufferDuration, nullptr);
    if (FAILED(hr) || hnsBufferDuration <= 0) {
        pAudioClient->Release();
        pDevice->Release();
        pEnumerator->Release();
        uninitIfOwned();
        return core::Result<Player>::Err(
            core::ErrorCode::AudioInitFailed,
            "Could not get device period");
    }

    hr = pAudioClient->Initialize(
        AUDCLNT_SHAREMODE_EXCLUSIVE,
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
        hnsBufferDuration,
        hnsBufferDuration,
        acceptedFormat,
        nullptr);

    if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
        UINT32 nFrames = 0;
        hr = pAudioClient->GetBufferSize(&nFrames);
        if (SUCCEEDED(hr)) {
            hnsBufferDuration = static_cast<REFERENCE_TIME>(std::llround(
                10000.0 * 1000.0 / static_cast<double>(fileFormat.sampleRate) *
                static_cast<double>(nFrames)));
        }
        pAudioClient->Release();
        pDevice->Release();
        pEnumerator->Release();
        uninitIfOwned();

        // Re-enter COM: the teardown above balanced the CoInitializeEx at
        // the top of Create(), so the re-created device objects below need
        // a fresh apartment (otherwise CoCreateInstance fails with
        // CO_E_NOTINITIALIZED and every device needing buffer-size
        // alignment becomes unusable). When the caller's apartment owns the
        // thread (RPC_E_CHANGED_MODE), nothing was balanced and the re-init
        // is not counted either.
        hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ownsComInit = SUCCEEDED(hr);
        if (hr == RPC_E_CHANGED_MODE) {
            hr = S_OK;
        }
        if (FAILED(hr)) {
            return core::Result<Player>::Err(
                core::ErrorCode::AudioInitFailed,
                "Re-init failed after buffer alignment");
        }

        hr = CoCreateInstance(
            __uuidof(MMDeviceEnumerator), nullptr,
            CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
            reinterpret_cast<void**>(&pEnumerator));
        if (FAILED(hr)) {
            uninitIfOwned();
            return core::Result<Player>::Err(
                core::ErrorCode::AudioInitFailed,
                "Re-init failed after buffer alignment");
        }

        hr = pEnumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &pDevice);
        if (FAILED(hr)) {
            pEnumerator->Release();
            uninitIfOwned();
            return core::Result<Player>::Err(
                core::ErrorCode::DeviceNotFound,
                "Could not get default render device (re-init)");
        }

        hr = pDevice->Activate(
            __uuidof(IAudioClient), CLSCTX_ALL, nullptr,
            reinterpret_cast<void**>(&pAudioClient));
        if (FAILED(hr)) {
            pDevice->Release();
            pEnumerator->Release();
            uninitIfOwned();
            return core::Result<Player>::Err(
                core::ErrorCode::AudioInitFailed,
                "Could not activate audio client (re-init)");
        }

        hr = pAudioClient->Initialize(
            AUDCLNT_SHAREMODE_EXCLUSIVE,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
            hnsBufferDuration,
            hnsBufferDuration,
            acceptedFormat,
            nullptr);
    }

    if (FAILED(hr)) {
        pAudioClient->Release();
        pDevice->Release();
        pEnumerator->Release();
        uninitIfOwned();
        return core::Result<Player>::Err(
            HResultToErrorCode(hr),
            "IAudioClient::Initialize failed: " + FormatHResultText(hr));
    }

    UINT32 bufferFrameCount = 0;
    hr = pAudioClient->GetBufferSize(&bufferFrameCount);
    if (FAILED(hr)) {
        pAudioClient->Release();
        pDevice->Release();
        pEnumerator->Release();
        uninitIfOwned();
        return core::Result<Player>::Err(
            core::ErrorCode::AudioInitFailed,
            "Could not get buffer size");
    }

    HANDLE hEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    HANDLE hWakeEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    if (hEvent == nullptr || hWakeEvent == nullptr) {
        if (hEvent != nullptr) CloseHandle(hEvent);
        if (hWakeEvent != nullptr) CloseHandle(hWakeEvent);
        pAudioClient->Release();
        pDevice->Release();
        pEnumerator->Release();
        uninitIfOwned();
        return core::Result<Player>::Err(
            core::ErrorCode::AudioInitFailed,
            "Could not create event handles");
    }

    hr = pAudioClient->SetEventHandle(hEvent);
    if (FAILED(hr)) {
        CloseHandle(hEvent);
        CloseHandle(hWakeEvent);
        pAudioClient->Release();
        pDevice->Release();
        pEnumerator->Release();
        uninitIfOwned();
        return core::Result<Player>::Err(
            core::ErrorCode::AudioInitFailed,
            "Could not set event handle");
    }

    IAudioRenderClient* pRenderClient = nullptr;
    hr = pAudioClient->GetService(
        __uuidof(IAudioRenderClient),
        reinterpret_cast<void**>(&pRenderClient));
    if (FAILED(hr) || pRenderClient == nullptr) {
        CloseHandle(hEvent);
        CloseHandle(hWakeEvent);
        pAudioClient->Release();
        pDevice->Release();
        pEnumerator->Release();
        uninitIfOwned();
        return core::Result<Player>::Err(
            core::ErrorCode::AudioInitFailed,
            "Could not get IAudioRenderClient");
    }

    // Data chunk offset/size (WAV) were validated above, before any audio
    // setup; FLAC total frames come from STREAMINFO and decoding starts at
    // the stream head.
    Player player(std::move(source), fileFormat, totalFrames, sourceKind,
                  flacFormat);
    player.pEnumerator_ = pEnumerator;
    player.pDevice_ = pDevice;
    player.pAudioClient_ = pAudioClient;
    player.pRenderClient_ = pRenderClient;
    player.hEvent_ = hEvent;
    player.hWakeEvent_ = hWakeEvent;
    player.bufferFrameCount_ = bufferFrameCount;
    player.bytesPerFrame_ = bytesPerFrame;
    player.silenceByte_ = PcmSilenceByte(fileFormat.bitsPerSample);
    player.dataChunkOffset_ = dataChunkOffset;
    player.dataChunkSize_ = dataChunkSize;
    player.ownsCom_ = ownsComInit;
    ownsComInit = false; // ownership transferred to the Player
    player.ownerThreadId_ = static_cast<uint32_t>(::GetCurrentThreadId());

    return core::Result<Player>::Ok(std::move(player));
}

core::Status Player::Play() {
    AssertCallingThread();

    // Stop() releases the exclusive-mode client, so this Player cannot be
    // restarted afterwards; callers must Create() a new one. Natural
    // end-of-stream also ends in Stopped but keeps these resources, so the
    // state check below cannot tell the two cases apart.
    if (pAudioClient_ == nullptr || pRenderClient_ == nullptr ||
        hEvent_ == nullptr || hWakeEvent_ == nullptr) {
        return core::Result<void>::Err(
            core::ErrorCode::AudioInitFailed,
            "Player resources released; create a new Player");
    }

    if (state_.load() != PlaybackState::Stopped &&
        state_.load() != PlaybackState::Paused) {
        return core::Result<void>::Err(
            core::ErrorCode::AudioInitFailed,
            "Player not in Stopped or Paused state");
    }

    if (state_.load() == PlaybackState::Paused) {
        // The render thread from the original Play() is still alive (and
        // joinable); resuming it has the same effect as Resume() without
        // move-assigning over a joinable std::thread (std::terminate).
        return Resume();
    }

    {
        std::lock_guard<std::mutex> lock(positionMutex_);
        currentFrame_ = 0;
        filePosition_ = 0;
    }

    // A new run starts with a clean error/reason slate; the previous failure
    // stays readable until this point so the UI can report it after the
    // state reaches Stopped.
    SetLastStreamError({});
    SetStopReason(StopReason::None);

    if (renderThread_.joinable()) {
        // Natural end-of-stream leaves a finished-but-joinable thread
        // behind with no Stop() in between. Join it before spawning the
        // replacement; move-assigning over a joinable thread terminates.
        renderThread_.join();
    }
    clientStarted_ = false;

    // Publish Playing before the new thread can observe state: the store is
    // sequenced before thread construction, and construction synchronizes
    // with the start of the new thread, so the thread can only ever observe
    // Playing (or a later transition) — never the stale Stopped that would
    // make it break immediately and leave Playing with a dead thread. A
    // throwing constructor restores Stopped and reports Err through the
    // normal Result channel so no exception escapes Play(). The
    // join-before-reassign logic above is unchanged.
    state_ = PlaybackState::Playing;
    try {
        renderThread_ = std::thread(&Player::RenderThreadEntry, this);
    } catch (const std::exception& ex) {
        state_ = PlaybackState::Stopped;
        return core::Result<void>::Err(
            core::ErrorCode::AudioInitFailed,
            std::string("Could not start render thread: ") + ex.what());
    } catch (...) {
        state_ = PlaybackState::Stopped;
        return core::Result<void>::Err(
            core::ErrorCode::AudioInitFailed,
            "Could not start render thread");
    }
    return core::Result<void>::Ok();
}

core::Status Player::Pause() {
    AssertCallingThread();
    if (state_.load() != PlaybackState::Playing) {
        return core::Result<void>::Err(
            core::ErrorCode::AudioInitFailed,
            "Player not in Playing state");
    }

    // Publish Paused and stop the client while no render pass can be in
    // flight. Taking renderMutex_ before Stop() puts the pause boundary
    // between iterations instead of in the middle of one, so no
    // GetBuffer/ReleaseBuffer can straddle the stopped stream.
    std::lock_guard<std::mutex> renderLock(renderMutex_);

    // Re-check under the lock: the render thread latches Stopped (or
    // DeviceLost) under this same lock when the stream ends. If it won that
    // race after the check above, publishing Paused here would leave a
    // paused player with no render thread, and Resume() could never revive
    // it: Start() would succeed and the state would read Playing while no
    // thread ever fills the buffer again.
    if (state_.load() != PlaybackState::Playing) {
        return core::Result<void>::Err(
            core::ErrorCode::AudioInitFailed,
            "Player not in Playing state");
    }
    state_ = PlaybackState::Paused;

    IAudioClient* pAc = reinterpret_cast<IAudioClient*>(pAudioClient_);
    HookedStopAudioClient(pAc);

    // Wake a thread that was blocked in the Playing wait so it observes
    // Paused promptly. This is the control event, never the audio engine's
    // buffer event.
    if (hWakeEvent_) {
        SetEvent(reinterpret_cast<HANDLE>(hWakeEvent_));
    }

    return core::Result<void>::Ok();
}

core::Status Player::Resume() {
    AssertCallingThread();
    if (state_.load() != PlaybackState::Paused) {
        return core::Result<void>::Err(
            core::ErrorCode::AudioInitFailed,
            "Player not in Paused state");
    }

    {
        std::lock_guard<std::mutex> renderLock(renderMutex_);
        // If the render thread has not started the client yet (a seek right
        // after Play()), leave that to it: the first buffer must be filled
        // first. Starting here would make its Start() fail.
        if (clientStarted_) {
            IAudioClient* pAc =
                reinterpret_cast<IAudioClient*>(pAudioClient_);
            const HRESULT hr = pAc->Start();
            if (FAILED(hr)) {
                if (IsDeviceGone(hr)) {
                    HandleDeviceLost();
                }
                return core::Result<void>::Err(
                    HResultToErrorCode(hr),
                    "IAudioClient::Start failed");
            }
        }
        // Do not overwrite a DeviceLost published by the paused poll.
        PlaybackState expected = PlaybackState::Paused;
        if (!state_.compare_exchange_strong(expected,
                                            PlaybackState::Playing)) {
            return core::Result<void>::Err(
                core::ErrorCode::AudioInitFailed,
                "Player not in Paused state");
        }
    }

    // Wake the render thread out of the Paused poll. Do NOT touch hEvent_:
    // if the engine signaled a buffer while paused (including around
    // Start()), that notification must stay pending so the next Playing
    // wait consumes it and fills the buffer. Setting the engine event here
    // instead could coalesce with that notification, leaving the stream
    // with an empty buffer and no further event — the post-Resume stall.
    if (hWakeEvent_) {
        SetEvent(reinterpret_cast<HANDLE>(hWakeEvent_));
    }
    return core::Result<void>::Ok();
}

core::Status Player::Seek(uint32_t frameOffset) {
    AssertCallingThread();
    if (state_.load() == PlaybackState::Stopped) {
        return core::Result<void>::Err(
            core::ErrorCode::AudioInitFailed,
            "Cannot seek while stopped");
    }

    if (sourceKind_ == SourceKind::Flac) {
        frameOffset = std::min(frameOffset, totalFrames_);

        // Pause, reposition, resume. The position update and decoder seek
        // hold positionMutex_ so a concurrent RenderIteration (which holds
        // the same mutex across its decode + currentFrame_ update) cannot
        // interleave and clobber the seek with a stale read-modify-write.
        // Lock order is always positionMutex_ -> FlacReader. While Paused
        // the render thread only polls (it never decodes), so repositioning
        // needs no Pause()/Resume() pair and the state stays Paused.
        const bool wasPaused = (state_.load() == PlaybackState::Paused);
        if (!wasPaused) {
            auto pauseStatus = Pause();
            if (pauseStatus.IsErr()) {
                return pauseStatus;
            }
        }
        {
            std::lock_guard<std::mutex> lock(positionMutex_);
            // libFLAC rejects seek_absolute(sample >= total_samples), but
            // totalFrames_ is a legitimate end position here: the seek bar's
            // maximum maps to it, and no frame is decoded there. The next
            // RenderIteration sees zero remaining and ends the stream, so
            // skip the decoder seek instead of turning "seek to end" into an
            // error. A later backwards seek repositions the decoder and
            // clears its buffer anyway.
            if (frameOffset < totalFrames_ && !flacReader_.Seek(frameOffset)) {
                // A failed seek leaves libFLAC flushed at an indeterminate
                // file position. Publishing frameOffset here would make
                // GetPosition() disagree with the audio decoded after a
                // later Resume(), so restore the last known-good frame
                // instead. FlacReader::Seek flushes on failure, which puts
                // the decoder back in a state seek_absolute accepts.
                if (!flacReader_.Seek(currentFrame_)) {
                    // Neither the target nor the previous frame is
                    // reachable: the decoder is unusable. End the stream
                    // with an explicit source error rather than leave a
                    // Paused player that would resume at an unknown
                    // position. Pause() already stopped the client, and the
                    // render thread exits its poll on the next state check;
                    // Stop() then joins it.
                    SetLastStreamError("FLAC seek failed; stream stopped");
                    SetStopReason(StopReason::SourceError);
                    state_ = PlaybackState::Stopped;
                    return core::Result<void>::Err(
                        core::ErrorCode::AudioInitFailed,
                        "FLAC seek failed; stream stopped");
                }
                // Decoder is back at the unchanged currentFrame_; the
                // stream stays paused so the caller can Resume() or Stop().
                return core::Result<void>::Err(
                    core::ErrorCode::AudioInitFailed,
                    "FLAC seek failed");
            }
            currentFrame_ = frameOffset;
        }
        clientStarted_ = false;  // flush audio queued before the seek
        if (!wasPaused) {
            auto resumeStatus = Resume();
            if (resumeStatus.IsErr()) {
                return resumeStatus;
            }
        }

        return core::Result<void>::Ok();
    }

    frameOffset = std::min(frameOffset, totalFrames_);

    // Pause, reposition, resume (same serialization as FLAC above).
    // Repositions the file handle as well: filePosition_ alone is not
    // enough because ReadFrames reads sequentially from the handle.
    // Same Paused shortcut as FLAC: the render thread is polling, not
    // reading, so skip Pause()/Resume() and stay Paused.
    const bool wasPaused = (state_.load() == PlaybackState::Paused);
    if (!wasPaused) {
        auto pauseStatus = Pause();
        if (pauseStatus.IsErr()) {
            return pauseStatus;
        }
    }
    {
        std::lock_guard<std::mutex> lock(positionMutex_);
        const uint64_t targetFilePosition =
            static_cast<uint64_t>(frameOffset) * bytesPerFrame_;
        if (hFile_) {
            // Perform the reposition before publishing either position
            // counter. A failed seek can leave the file pointer at an
            // unspecified offset; restore the last known-good frame, or end
            // the stream with a recorded source error if even that fails.
            const int64_t targetAbsolute = static_cast<int64_t>(
                dataChunkOffset_ + targetFilePosition);
            if (!HookedSeek(hFile_, targetAbsolute, FILE_BEGIN)) {
                const int64_t previousAbsolute = static_cast<int64_t>(
                    dataChunkOffset_ + filePosition_);
                if (!HookedSeek(hFile_, previousAbsolute, FILE_BEGIN)) {
                    SetLastStreamError("WAV seek failed; stream stopped");
                    SetStopReason(StopReason::SourceError);
                    state_ = PlaybackState::Stopped;
                    return core::Result<void>::Err(
                        core::ErrorCode::AudioInitFailed,
                        "WAV seek failed; stream stopped");
                }
                return core::Result<void>::Err(
                    core::ErrorCode::AudioInitFailed, "WAV seek failed");
            }
        }
        currentFrame_ = frameOffset;
        filePosition_ = targetFilePosition;
    }
    clientStarted_ = false;  // flush audio queued before the seek
    if (!wasPaused) {
        auto resumeStatus = Resume();
        if (resumeStatus.IsErr()) {
            return resumeStatus;
        }
    }

    return core::Result<void>::Ok();
}

core::Status Player::Stop() {
    AssertCallingThread();
    if (state_.load() != PlaybackState::Stopped) {
        IAudioClient* pAc = reinterpret_cast<IAudioClient*>(pAudioClient_);

        // Serialize the stop with any render iteration and its terminal
        // state transition (Pause/FinishStreamLocked use this same lock), so
        // an explicit Stop() cannot overwrite a clean-end or device-loss
        // reason published by the render thread, and pAc->Stop() cannot land
        // in the middle of a render pass. Join outside the lock: the render
        // thread takes renderMutex_ on its way out.
        {
            std::lock_guard<std::mutex> renderLock(renderMutex_);
            HookedStopAudioClient(pAc);

            // Make the Stop intent visible to the render thread before
            // joining. The thread tolerates an indefinite Paused wait
            // (client stopped, no event), so without this it cannot tell
            // "Stop() was called" from "intentional pause" and the join
            // would hang. Preserve a terminal reason the render thread
            // already published (CleanEndOfStream, DeviceLost, SourceError).
            const PlaybackState stopFrom = state_.load();
            if (stopFrom == PlaybackState::Playing ||
                stopFrom == PlaybackState::Paused) {
                SetStopReason(StopReason::StoppedByUser);
                state_.store(PlaybackState::Stopped);
            }
        }
        if (hWakeEvent_) {
            SetEvent(reinterpret_cast<HANDLE>(hWakeEvent_));
        }

        if (renderThread_.joinable()) {
            renderThread_.join();
        }
    } else if (renderThread_.joinable() &&
               renderThread_.get_id() != std::this_thread::get_id()) {
        // End-of-stream path: the render thread finished on its own and
        // left a joinable handle behind.
        renderThread_.join();
    }

    // Release everything held, whether playback ran or Create() only
    // negotiated the device. A successful Create() without Play() leaves
    // the exclusive stream initialized; releasing it here keeps Stop()
    // idempotent and lets a later Create() re-acquire the device.

    if (pRenderClient_) {
        reinterpret_cast<IAudioRenderClient*>(pRenderClient_)->Release();
        pRenderClient_ = nullptr;
    }
    if (pAudioClient_) {
        reinterpret_cast<IAudioClient*>(pAudioClient_)->Release();
        pAudioClient_ = nullptr;
    }
    if (pDevice_) {
        reinterpret_cast<IMMDevice*>(pDevice_)->Release();
        pDevice_ = nullptr;
    }
    if (pEnumerator_) {
        reinterpret_cast<IMMDeviceEnumerator*>(pEnumerator_)->Release();
        pEnumerator_ = nullptr;
    }

    if (hWakeEvent_) {
        CloseHandle(hWakeEvent_);
        hWakeEvent_ = nullptr;
    }

    if (hEvent_) {
        CloseHandle(hEvent_);
        hEvent_ = nullptr;
    }

    if (hFile_) {
        CloseHandle(hFile_);
        hFile_ = nullptr;
    }

    flacReader_.Close();

    if (ownsCom_) {
        CoUninitialize();
        ownsCom_ = false;
    }

    state_ = PlaybackState::Stopped;
    {
        std::lock_guard<std::mutex> lock(positionMutex_);
        currentFrame_ = 0;
        filePosition_ = 0;
    }
    return core::Result<void>::Ok();
}

PlaybackState Player::GetState() const noexcept {
    AssertCallingThread();
    return state_.load();
}

std::string Player::GetLastStreamError() const {
    AssertCallingThread();
    std::lock_guard<std::mutex> lock(streamErrorMutex_);
    return lastStreamError_;
}

void Player::SetLastStreamError(std::string message) {
    std::lock_guard<std::mutex> lock(streamErrorMutex_);
    lastStreamError_ = std::move(message);
}

StopReason Player::GetStopReason() const {
    AssertCallingThread();
    return stopReason_.load();
}

void Player::SetStopReason(StopReason reason) {
    stopReason_.store(reason);
}

uint32_t Player::GetPosition() const {
    AssertCallingThread();
    std::lock_guard<std::mutex> lock(positionMutex_);
    return currentFrame_;
}

uint32_t Player::GetTotalFrames() const noexcept {
    AssertCallingThread();
    return totalFrames_;
}

uint32_t Player::GetSampleRate() const noexcept {
    AssertCallingThread();
    return format_.sampleRate;
}

void Player::RenderThreadEntry() {
    // Both guards cover every early return below. COM ownership is declared
    // before any WASAPI call; MMCSS registration makes this the stream's
    // "Pro Audio" servicing thread for as long as it runs.
    RenderThreadCom com;
    MmcssRegistration mmcss;

    if (sourceKind_ == SourceKind::Flac) {
        const std::string openError = OpenFlacFile();
        if (!flacReader_.IsOpen()) {
            SetLastStreamError(openError.empty()
                                   ? "Could not open FLAC stream"
                                   : openError);
            SetStopReason(StopReason::SourceError);
            state_ = PlaybackState::Stopped;
            return;
        }
    } else {
        const std::string openError = OpenWavFile();
        if (!openError.empty()) {
            SetLastStreamError(openError);
            SetStopReason(StopReason::SourceError);
            state_ = PlaybackState::Stopped;
            return;
        }
    }

    IAudioClient* pAc = reinterpret_cast<IAudioClient*>(pAudioClient_);

    // hEvent_ is signaled by the audio engine when a buffer is ready (and
    // on device invalidation). hWakeEvent_ is this Player's private control
    // event for Pause()/Resume()/Stop(). They must stay separate: if the
    // Paused poll waited on hEvent_, it could consume a buffer
    // notification that arrives around Stop/Start, and an exclusive-mode
    // event-driven stream left with no notification and an empty buffer
    // never asks for data again (playback stalls after Resume()).
    HANDLE waitHandles[2] = {
        reinterpret_cast<HANDLE>(hEvent_),
        reinterpret_cast<HANDLE>(hWakeEvent_)};

    while (true) {
        const PlaybackState loopState = state_.load();
        if (loopState == PlaybackState::Stopped ||
            loopState == PlaybackState::DeviceLost) {
            break;
        }
        if (loopState == PlaybackState::Paused) {
            // Intentional pause: the client is stopped, so hEvent_ may or
            // may not have a notification pending. Do not consume it here;
            // leaving it pending is what lets Resume() restart the stream
            // without losing a buffer. Wait only on the control event, with
            // a timeout so unplug-while-paused still lands in DeviceLost.
            WaitForSingleObject(waitHandles[1], 100);
            UINT32 pad = 0;
            const HRESULT qhr = pAc->GetCurrentPadding(&pad);
            if (IsDeviceGone(qhr)) {
                HandleDeviceLost();
                break;
            }
            continue;
        }
        if (!clientStarted_) {
            if (!StartStream()) {
                break;
            }
            continue;
        }

        DWORD waitResult = WaitForMultipleObjects(2, waitHandles, FALSE, 2000);

        if (waitResult == WAIT_OBJECT_0 + 1) {
            // Control wake (Pause/Resume/Stop): re-check the state at the
            // top instead of touching the buffer.
            continue;
        }

        if (waitResult == WAIT_OBJECT_0) {
            // Pause()/Stop() may have raced with the signal; re-check
            // before touching the buffer so a pause is never rendered
            // past and a stop is never mistaken for data.
            const PlaybackState signaledState = state_.load();
            if (signaledState == PlaybackState::Paused) {
                // Pause() won the race after this auto-reset buffer event
                // was consumed. The notification is one-shot: the engine
                // will not signal again for this buffer, and a later
                // Resume() would start the client and then wait for a
                // buffer event that was already consumed here, leaving the
                // stream Playing with no render pass ever running again.
                // Put the notification back so the next Playing wait
                // services it. The paused poll never waits on hEvent_, so
                // it stays pending across the pause.
                SetEvent(reinterpret_cast<HANDLE>(hEvent_));
                continue;
            }
            if (signaledState == PlaybackState::Stopped ||
                signaledState == PlaybackState::DeviceLost) {
                break;
            }
            if (!RenderIteration()) {
                break;
            }
            if (state_.load() == PlaybackState::DeviceLost) {
                break;
            }
            continue;
        }

        // Timeout or wait failure: never assume loss. Pause() stops the
        // client (no more events) and sets Paused; Stop() stores Stopped
        // and signals the control event before joining. Re-check state
        // first.
        const PlaybackState timeoutState = state_.load();
        if (timeoutState == PlaybackState::Paused) {
            continue;
        }
        if (timeoutState == PlaybackState::Stopped ||
            timeoutState == PlaybackState::DeviceLost) {
            break;
        }
        // Still Playing: distinguish "we stopped the client ourselves"
        // from "the device is actually gone" with a non-destructive probe.
        // GetCurrentPadding reports a dead device or dead audio service via
        // IsDeviceGone (Microsoft Learn: Recovering from an Invalid-Device
        // Error + GetCurrentPadding remarks; RenderIteration treats the same
        // codes from GetBuffer / ReleaseBuffer as loss). Anything else is
        // scheduling jitter or a Stop() race whose state store lands on the
        // next iteration, so keep waiting instead of declaring loss.
        {
            UINT32 pad = 0;
            const HRESULT qhr = pAc->GetCurrentPadding(&pad);
            if (IsDeviceGone(qhr)) {
                HandleDeviceLost();
                break;
            }
        }
    }

    // Every exit above either preserved a terminal state already latched by
    // Stop()/Pause() (or the device-loss paths), or came from a
    // RenderIteration() that latched Stopped/DeviceLost itself while still
    // holding renderMutex_. Nothing is left to drain here.
}

Player::~Player() {
    AssertCallingThread();
    // Destructors cannot report failures; Stop() is best-effort cleanup here.
    (void)Stop();
}

std::string Player::OpenWavFile() {
    // Holds positionMutex_ across handle creation + seek so a concurrent
    // Seek() (same mutex) cannot reposition a half-opened handle or miss
    // the new filePosition_.
    std::lock_guard<std::mutex> lock(positionMutex_);
    if (hFile_) {
        CloseHandle(hFile_);
        hFile_ = nullptr;
    }

    void* newFile = nullptr;
    HANDLE duplicate = nullptr;
    if (source_.IsValid() &&
        DuplicateHandle(GetCurrentProcess(),
                        static_cast<HANDLE>(source_.get()),
                        GetCurrentProcess(), &duplicate, 0, FALSE,
                        DUPLICATE_SAME_ACCESS)) {
        newFile = duplicate;
    }

    if (newFile == nullptr) {
        hFile_ = nullptr;
        audioError_ = false;
        return "Could not open WAV file for playback";
    }
    hFile_ = newFile;
    audioError_ = false;

    // Seek to data chunk start + filePosition_. Both calls go through the
    // test hook seam; production uses SetFilePointerEx directly.
    if (!HookedSeek(hFile_, static_cast<int64_t>(dataChunkOffset_),
                    FILE_BEGIN) ||
        !HookedSeek(hFile_, static_cast<int64_t>(filePosition_),
                    FILE_CURRENT)) {
        // Reading from an unspecified position would play the wrong audio;
        // report it instead of letting the render loop treat it as data.
        CloseHandle(hFile_);
        hFile_ = nullptr;
        return "Could not seek WAV file for playback";
    }
    return {};
}

std::string Player::OpenFlacFile() {
    // Reads currentFrame_ under lock; holds the lock across Open so a
    // concurrent Seek() serializes after the open instead of seeking a
    // decoder that is about to be replaced. The caller reports the returned
    // message through GetLastStreamError() when Open fails.
    std::lock_guard<std::mutex> lock(positionMutex_);
    std::string error =
        flacReader_.Open(source_.get(), flacFormat_, currentFrame_);
    audioError_ = false;
    return error;
}

uint32_t Player::ReadFrames(uint8_t* buffer, uint32_t maxFrames) {
    // Caller (RenderIteration) holds positionMutex_. Must not lock here:
    // the same non-recursive mutex is already held. Serializes the
    // ReadFile + filePosition_ advance against Seek()'s reposition.
    if (!hFile_ || bytesPerFrame_ == 0) return 0;

    uint64_t remaining = dataChunkSize_ - filePosition_;
    uint32_t bytesAvailable = static_cast<uint32_t>(
        remaining > UINT32_MAX ? UINT32_MAX : remaining);
    uint32_t framesAvailable = bytesAvailable / bytesPerFrame_;
    uint32_t framesToRead = std::min(maxFrames, framesAvailable);

    if (framesToRead == 0) return 0;

    const uint32_t bytesRequested = framesToRead * bytesPerFrame_;
    uint32_t bytesRead = 0;
    if (!HookedRead(hFile_, buffer, bytesRequested, &bytesRead) ||
        bytesRead > bytesRequested) {
        audioError_ = true;
        return 0;
    }
    // A short read means the file ended before the data chunk Create()
    // validated (it shrank after that check). Reading on would replay
    // misaligned partial frames or, at a clean EOF, spin forever writing
    // silence while more stays true. Flag it like any other read failure.
    if (bytesRead != bytesRequested) {
        audioError_ = true;
    }

    filePosition_ += bytesRead;
    return bytesRead / bytesPerFrame_;
}

bool Player::StartStream() {
    // Fill the first buffer and start the client as one step, so Pause() and
    // Resume() can only land before the fill or after the start.
    std::lock_guard<std::mutex> renderLock(renderMutex_);
    if (state_.load() != PlaybackState::Playing) {
        return true;  // Pause()/Stop() came first; the loop re-checks.
    }
    // After a Seek() or a replay the client still holds queued buffers. Drop
    // them and any pending buffer signal: stale audio would play first, and a
    // GetBuffer() would fail with no free buffer.
    IAudioClient* pAc = reinterpret_cast<IAudioClient*>(pAudioClient_);
    pAc->Reset();
    ResetEvent(reinterpret_cast<HANDLE>(hEvent_));
    if (!RenderLocked()) {
        return false;  // ended (or failed) on the first fill; already latched
    }
    const HRESULT hr = pAc->Start();
    if (FAILED(hr)) {
        // A dead device or dead audio service at startup must stay
        // DeviceLost, distinct from a clean Stopped exit.
        if (IsDeviceGone(hr)) {
            HandleDeviceLost();
        } else {
            SetLastStreamError("Could not start audio playback: " +
                               FormatHResultText(hr));
            SetStopReason(StopReason::SourceError);
            state_ = PlaybackState::Stopped;
        }
        return false;
    }
    clientStarted_ = true;
    return true;
}

bool Player::RenderIteration() {
    std::lock_guard<std::mutex> renderLock(renderMutex_);
    if (!clientStarted_) {
        return true;  // a Seek() intervened; StartStream() refills first
    }
    return RenderLocked();
}

bool Player::RenderLocked() {
    // Pause() holds this same lock across its state store and Stop(), so an
    // iteration cannot start after Paused is published and cannot straddle
    // the stopped stream. Returning true keeps the caller's loop alive; it
    // observes Paused on its next top-of-loop check.
    if (state_.load() != PlaybackState::Playing) {
        return true;
    }

    IAudioRenderClient* pRC =
        reinterpret_cast<IAudioRenderClient*>(pRenderClient_);

    BYTE* pData = nullptr;
    HRESULT hr = HookedGetBuffer(pRC, bufferFrameCount_, &pData);
    if (FAILED(hr) || pData == nullptr) {
        const bool deviceGone = FAILED(hr) && IsDeviceGone(hr);
        if (!deviceGone) {
            SetLastStreamError(
                FAILED(hr)
                    ? "Could not get audio render buffer: " +
                          FormatHResultText(hr)
                    : "Could not get audio render buffer");
        }
        FinishStreamLocked(deviceGone, StopReason::SourceError);
        return false;
    }

    // Pre-fill the buffer with the format's silence value. Zero is silence
    // for signed 16/24/32-bit PCM but full negative in unsigned 8-bit PCM,
    // so an 8-bit tail padded with 0x00 would be a DC step for the rest of
    // the final partial period. Widen before multiplying so the byte count
    // cannot wrap in 32 bits.
    std::memset(pData, silenceByte_,
                static_cast<size_t>(bufferFrameCount_) * bytesPerFrame_);

    // Read frames from the source: WAV file bytes or decoded FLAC samples.
    // The remaining-count computation, decode, and currentFrame_ advance
    // hold positionMutex_ as one critical section so Seek() cannot slip a
    // store between the read and the += and lose either update.
    uint32_t framesRead = 0;
    bool more = false;
    bool streamFailed = false;
    {
        std::lock_guard<std::mutex> lock(positionMutex_);
        uint32_t remaining = (currentFrame_ < totalFrames_)
                                 ? (totalFrames_ - currentFrame_)
                                 : 0;
        uint32_t toRead = std::min(bufferFrameCount_, remaining);
        if (sourceKind_ == SourceKind::Flac) {
            framesRead = flacReader_.ReadFrames(pData, toRead);
        } else {
            framesRead = ReadFrames(pData, toRead);
        }

        currentFrame_ += framesRead;
        more = (currentFrame_ < totalFrames_);

        // Distinguish "stream ended" from "decode/read error": when
        // ReadFrames returns 0 without advancing currentFrame_, the
        // natural more = (currentFrame_ < totalFrames_) would still be
        // true and the render loop would spin forever writing silence.
        // That happens on a flagged read/decode error, and also when a
        // FLAC stream reaches a clean EOS before its STREAMINFO-declared
        // total_samples (overstated header / truncated frames). Treat both
        // as end-of-stream so the loop exits cleanly.
        const bool sourceEnded =
            sourceKind_ == SourceKind::Flac
                ? (flacReader_.HadError() || flacReader_.ReachedEnd())
                : audioError_;
        if (framesRead == 0 && sourceEnded) {
            more = false;
            streamFailed = sourceKind_ == SourceKind::Flac
                               ? flacReader_.HadError()
                               : audioError_;
        }
    }

    if (streamFailed) {
        SetLastStreamError(sourceKind_ == SourceKind::Flac
                               ? "FLAC decode failed"
                               : "Could not read WAV audio data");
    }

    DWORD flags = 0;
    if (framesRead == 0) {
        flags = AUDCLNT_BUFFERFLAGS_SILENT;
    }

    // Exclusive-mode, event-driven contract
    // (IAudioRenderClient::ReleaseBuffer): NumFramesWritten must equal
    // NumFramesRequested (bufferFrameCount_) from the preceding GetBuffer;
    // a short count fails with AUDCLNT_E_BUFFER_SIZE_ERROR. The buffer is
    // already pre-silenced via memset above, so releasing the full size
    // pads a partial tail with silence. flags is unchanged: SILENT exactly
    // when framesRead == 0.
    const UINT32 numFramesWritten = bufferFrameCount_;
    assert(numFramesWritten == bufferFrameCount_);
    assert(framesRead <= bufferFrameCount_);

    hr = HookedReleaseBuffer(pRC, numFramesWritten, flags);
    if (FAILED(hr)) {
        const bool deviceGone = IsDeviceGone(hr);
        if (!deviceGone) {
            SetLastStreamError("Could not release audio render buffer: " +
                               FormatHResultText(hr));
        }
        FinishStreamLocked(deviceGone, StopReason::SourceError);
        return false;
    }

    if (!more) {
        // End of stream. Drain and latch the terminal state while still
        // holding renderMutex_: Pause() publishes Paused under this same
        // lock, so it cannot land between this last render pass and the state
        // store. Otherwise a Pause() racing the end of the track could leave
        // the player Paused with no render thread and no way for Resume() to
        // restart the buffer-event stream.
        const HRESULT drainHr = static_cast<HRESULT>(DrainStreamLocked());
        const bool deviceGone = IsDeviceGone(drainHr);
        if (FAILED(drainHr) && !deviceGone) {
            SetLastStreamError("Could not start audio playback: " +
                               FormatHResultText(drainHr));
        }
        FinishStreamLocked(deviceGone, streamFailed || FAILED(drainHr)
                                           ? StopReason::SourceError
                                           : StopReason::CleanEndOfStream);
    }
    return more;
}

int32_t Player::DrainStreamLocked() {
    IAudioClient* pAc = reinterpret_cast<IAudioClient*>(pAudioClient_);
    IAudioRenderClient* pRC =
        reinterpret_cast<IAudioRenderClient*>(pRenderClient_);

    // A file no longer than one buffer ends on the first fill, before the
    // client was started.
    if (!clientStarted_) {
        const HRESULT startHr = pAc->Start();
        if (FAILED(startHr)) {
            return static_cast<int32_t>(startHr);
        }
        clientStarted_ = true;
    }

    // The endpoint still holds the buffer just released and the one it is
    // playing, so stopping now would cut off the end of the track. This is the
    // exclusive-mode pattern from Microsoft Learn ("Exclusive-Mode Streams"):
    // once the released buffer starts playing, queue silence behind it and
    // wait one buffer duration. The wait is bounded so a stalled device
    // cannot block Stop().
    WaitForSingleObject(reinterpret_cast<HANDLE>(hEvent_), 200);

    BYTE* pData = nullptr;
    HRESULT hr = HookedGetBuffer(pRC, bufferFrameCount_, &pData);
    if (SUCCEEDED(hr)) {
        hr = HookedReleaseBuffer(pRC, bufferFrameCount_,
                                 AUDCLNT_BUFFERFLAGS_SILENT);
    }
    if (IsDeviceGone(hr)) {
        return static_cast<int32_t>(hr);
    }

    const uint64_t bufferMs =
        (uint64_t{bufferFrameCount_} * 1000 + format_.sampleRate - 1) /
        format_.sampleRate;
    Sleep(static_cast<DWORD>(bufferMs));
    return S_OK;
}

void Player::FinishStreamLocked(bool deviceGone, StopReason reason) {
    if (deviceGone) {
        // Dead endpoint: do not call into it again, and keep DeviceLost
        // distinct from a clean end of stream.
        SetStopReason(StopReason::DeviceLost);
        state_ = PlaybackState::DeviceLost;
        return;
    }

    // Any queued audio was already drained by the caller. A concurrent Stop()
    // also stores Stopped and then joins this thread before releasing the
    // client, so the calls below remain safe and Stop() itself is idempotent.
    IAudioClient* pAc = reinterpret_cast<IAudioClient*>(pAudioClient_);
    HRESULT stopHr = E_FAIL;
    if (pAc != nullptr) {
        stopHr = HookedStopAudioClient(pAc);
    }
    if (pAc == nullptr || FAILED(stopHr)) {
        if (pAc != nullptr && IsDeviceGone(stopHr)) {
            SetStopReason(StopReason::DeviceLost);
            state_ = PlaybackState::DeviceLost;
            return;
        }
        SetLastStreamError(
            pAc == nullptr
                ? "Audio client unavailable while finishing stream"
                : "Could not stop audio stream: " +
                      FormatHResultText(stopHr));
        reason = StopReason::SourceError;
    }

    SetStopReason(reason);
    state_ = PlaybackState::Stopped;
}

void Player::HandleDeviceLost() {
    SetStopReason(StopReason::DeviceLost);
    state_ = PlaybackState::DeviceLost;
}

} // namespace kessoku::audio
