#pragma once

#include "kessoku/core/file_handle.h"
#include "kessoku/core/library_root.h"
#include "kessoku/core/result.h"
#include "kessoku/audio/flac_format.h"
#include "kessoku/audio/wav_format.h"

#include <atomic>
#include <cstdint>
#include <exception>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace kessoku::audio {

enum class PlaybackState {
    Stopped,
    Playing,
    Paused,
    DeviceLost
};

// Why playback left Playing/Paused for a terminal state. "Finished" is only
// truthful for CleanEndOfStream; every failure is distinguishable from a
// clean end without relying on an error string being non-empty.
enum class StopReason {
    None,
    CleanEndOfStream,
    StoppedByUser,
    SourceError,
    DeviceLost
};

enum class SourceKind {
    Wav,
    Flac
};

namespace detail {

// Minimal fault-injection seam for Player file I/O. Production code leaves
// this null and calls the Win32 APIs directly; tests install a hook solely to
// make SetFilePointerEx/ReadFile fail deterministically. Hooks are process-
// global and must be cleared before the test ends.
struct PlayerIoHooks {
    // Return false to simulate a failed seek at `distance` from `moveMethod`
    // (FILE_BEGIN/FILE_CURRENT/FILE_END).
    bool (*seek)(void* handle, int64_t distance, uint32_t moveMethod) = nullptr;
    // Return false to simulate an I/O failure; on success set *bytesRead.
    bool (*read)(void* handle, void* buffer, uint32_t bytes,
                 uint32_t* bytesRead) = nullptr;
    // Return an HRESULT (as int32_t) to simulate an exclusive-mode audio
    // client failure. `renderClient` is IAudioRenderClient* and
    // `audioClient` is IAudioClient*. Used by device-loss and finish-failure
    // tests; production never installs these.
    int32_t (*getBuffer)(void* renderClient, uint32_t frames,
                         void** data) = nullptr;
    int32_t (*releaseBuffer)(void* renderClient, uint32_t frames,
                             uint32_t flags) = nullptr;
    int32_t (*stopAudioClient)(void* audioClient) = nullptr;
};

void SetPlayerIoHooksForTest(const PlayerIoHooks* hooks) noexcept;

} // namespace detail

class Player {
public:
    Player(const Player&) = delete;
    Player& operator=(const Player&) = delete;
    Player& operator=(Player&&) = delete;

    Player(Player&& other) noexcept
        : pEnumerator_(other.pEnumerator_),
          pDevice_(other.pDevice_),
          pAudioClient_(other.pAudioClient_),
          pRenderClient_(other.pRenderClient_),
          hEvent_(other.hEvent_),
          hWakeEvent_(other.hWakeEvent_),
          renderThread_(std::move(other.renderThread_)),
          source_(std::move(other.source_)),
          hFile_(other.hFile_),
          dataChunkOffset_(other.dataChunkOffset_),
          dataChunkSize_(other.dataChunkSize_),
          filePosition_(other.filePosition_),
          format_(other.format_),
          flacFormat_(other.flacFormat_),
          sourceKind_(other.sourceKind_),
          flacReader_(std::move(other.flacReader_)),
          totalFrames_(other.totalFrames_),
          bufferFrameCount_(other.bufferFrameCount_),
          bytesPerFrame_(other.bytesPerFrame_),
          silenceByte_(other.silenceByte_),
          currentFrame_(other.currentFrame_),
          audioError_(other.audioError_),
          ownsCom_(other.ownsCom_),
          ownerThreadId_(other.ownerThreadId_),
          lastStreamError_(std::move(other.lastStreamError_)),
          stopReason_(other.stopReason_.load()),
          state_(other.state_.load()) {
        // A live render thread captured `&other` when Play() started it, so
        // transferring that thread to a new Player would leave it reading
        // the moved-from object. Only the pre-Play move performed between
        // Create() and the caller's storage is supported; moving a playing
        // Player is a programming error with no safe recovery, so fail
        // fast in every configuration instead of corrupting playback.
        if (renderThread_.joinable()) {
            std::terminate();
        }
        other.pEnumerator_ = nullptr;
        other.pDevice_ = nullptr;
        other.pAudioClient_ = nullptr;
        other.pRenderClient_ = nullptr;
        other.hEvent_ = nullptr;
        other.hWakeEvent_ = nullptr;
        other.hFile_ = nullptr;
        other.currentFrame_ = 0;
        other.ownsCom_ = false;
        other.ownerThreadId_ = 0;
        other.stopReason_.store(StopReason::None);
        other.state_.store(PlaybackState::Stopped);
    }

    // Initialize the player for a specific audio file (.wav or .flac).
    // Parses the file format, enumerates the default render device,
    // and negotiates exclusive-mode format support.
    // Does NOT start playback.
    // Unchecked: the caller must have established that the path is inside
    // the library root. Production code uses the LibraryRoot overload below;
    // this one exists for tests and benchmarks that own a known temp file.
    static core::Result<Player> CreateUnchecked(std::wstring_view wavPath);

    // Same as above, but require the file to resolve inside `root`. The file
    // is opened once and the containment decision is bound to that handle:
    // all parsing and playback reads use the same file object, so replacing
    // the path with a junction or symlink after the check cannot redirect
    // them. Returns InvalidPath when the file resolves outside the root.
    static core::Result<Player> Create(const core::LibraryRoot& root,
                                       std::wstring_view wavPath);

    // Start playback from the current position.
    core::Status Play();

    // Pause playback (stops feeding the buffer; stream remains open).
    core::Status Pause();

    // Resume playback after Pause.
    core::Status Resume();

    // Seek to a sample offset (in frames) from the start of the file.
    core::Status Seek(uint32_t frameOffset);

    // Stop playback and release all resources.
    core::Status Stop();

    // Get the current playback state.
    PlaybackState GetState() const noexcept;

    // Returns the render-thread source failure that stopped playback early
    // (the source could not be opened, or a read/decode failed mid-stream),
    // or an empty string when the last run ended cleanly or never failed.
    // Valid after GetState() reports Stopped and before Play() starts the
    // next run; Stop() does not clear it. Call from the owner thread.
    std::string GetLastStreamError() const;

    // Terminal reason for the last run. CleanEndOfStream is the only value
    // that maps to "Finished"; SourceError/DeviceLost are failures and
    // StoppedByUser records an explicit Stop().
    StopReason GetStopReason() const;

    // Get the current playback position in frames.
    uint32_t GetPosition() const;

    // Get the total duration in frames.
    uint32_t GetTotalFrames() const noexcept;

    // Get the sample rate.
    uint32_t GetSampleRate() const noexcept;

    ~Player();

private:
    explicit Player(core::FileHandle source, WavFormat format,
                    uint32_t totalFrames, SourceKind sourceKind,
                    FlacFormat flacFormat)
        : source_(std::move(source)),
          format_(format),
          flacFormat_(flacFormat),
          sourceKind_(sourceKind),
          totalFrames_(totalFrames),
          state_(PlaybackState::Stopped) {}

    // Shared implementation. `root` is null for the path-only overload.
    static core::Result<Player> CreateImpl(std::wstring_view wavPath,
                                           const core::LibraryRoot* root);

    // Internal: render thread entry point (called by std::thread).
    void RenderThreadEntry();

    // Record the render-thread failure that ended playback. Safe to call
    // from the render thread; GetLastStreamError() takes the same mutex.
    void SetLastStreamError(std::string message);
    void SetStopReason(StopReason reason);

    // Fill one buffer from the source and push it to the audio device.
    // Returns true if there is more data to play, false at end of file or on
    // a terminal buffer error. A false return latches Stopped or DeviceLost
    // while still holding renderMutex_, so a concurrent Pause() cannot
    // publish Paused after the last render pass (see FinishStreamLocked).
    bool RenderIteration();
    // Body of RenderIteration(); caller holds renderMutex_.
    bool RenderLocked();
    // Render-thread only: fill the first buffer and start the client.
    // Returns false when the thread should exit.
    bool StartStream();

    // Play out everything already queued on the endpoint, starting the client
    // first if the stream ended on the first fill. Caller holds renderMutex_.
    // Returns an HRESULT (as int32_t, like the test hooks): failure when the
    // client could not be started or the device went away.
    int32_t DrainStreamLocked();

    // Stop the client and latch the terminal state for a render-thread exit.
    // Caller holds renderMutex_, so this cannot interleave with Pause()
    // publishing Paused under the same lock. deviceGone selects DeviceLost
    // instead of Stopped; reason is recorded for non-device-loss exits
    // (CleanEndOfStream or SourceError).
    void FinishStreamLocked(bool deviceGone, StopReason reason);

    // Handle device invalidation: transition to DeviceLost state.
    void HandleDeviceLost();

    // Open the WAV file for reading from the beginning (or from seek position).
    // Returns an error message when the file could not be opened or
    // repositioned; empty on success.
    std::string OpenWavFile();

    // Read frames from the WAV file into a buffer.
    uint32_t ReadFrames(uint8_t* buffer, uint32_t maxFrames);

    // Open the FLAC stream for decoding from the current position.
    // Returns an error message when the stream could not be opened; empty
    // on success.
    std::string OpenFlacFile();

    // COM pointers
    void* pEnumerator_ = nullptr;
    void* pDevice_ = nullptr;
    void* pAudioClient_ = nullptr;
    void* pRenderClient_ = nullptr;

    // Event handle for event-driven buffering. Owned by the audio engine:
    // it signals when a buffer is ready, and device invalidation also
    // signals it (documented by Microsoft Learn "Recovering from an
    // Invalid-Device Error"). Never wait on it while Paused; see below.
    void* hEvent_ = nullptr;

    // Auto-reset control event, private to this Player. Pause()/Resume()/
    // Stop() signal it to wake the render thread promptly. Kept separate
    // from hEvent_ so a Paused poll cannot consume (and therefore lose) an
    // audio-engine buffer notification that arrives around Stop/Start.
    // Consuming that notification without filling the buffer can leave an
    // exclusive-mode event-driven stream with an empty buffer and no
    // further event, which stalls playback after Resume().
    void* hWakeEvent_ = nullptr;

    // Render thread
    std::thread renderThread_;

    // Validated source handle. Opened once by Create(); parsing and every
    // later playback open duplicate this same handle, never the path, so
    // the containment decision stays bound to the file object.
    core::FileHandle source_;

    // WAV file
    void* hFile_ = nullptr; // duplicated HANDLE to the WAV file
    uint64_t dataChunkOffset_ = 0;
    uint64_t dataChunkSize_ = 0;
    // Byte offset into the data chunk; mirrors currentFrame_ for WAV.
    // Guarded by positionMutex_ (see below).
    uint64_t filePosition_ = 0;

    WavFormat format_;
    FlacFormat flacFormat_;
    SourceKind sourceKind_ = SourceKind::Wav;
    FlacReader flacReader_;
    uint32_t totalFrames_;
    uint32_t bufferFrameCount_ = 0;
    uint32_t bytesPerFrame_ = 0;
    // Byte value that means digital silence in the negotiated PCM format:
    // 0x00 for signed 16/24/32-bit, 0x80 for unsigned 8-bit. Used to silence
    // the tail of a partially filled buffer.
    uint8_t silenceByte_ = 0;

    // Serializes a whole RenderIteration against Pause()/Seek(). Without it,
    // an iteration that passed the loop's Playing check before Pause() could
    // still advance currentFrame_ after Pause() returned, making the paused
    // position move. Lock order: renderMutex_ -> positionMutex_.
    std::mutex renderMutex_;
    // True once IAudioClient::Start() has succeeded for the queued audio.
    // False until then, and again after a Seek(), which makes StartStream()
    // flush and refill before restarting. Atomic because Seek() clears it
    // while the render thread is running.
    std::atomic<bool> clientStarted_{false};

    // Playback position, shared between the API thread (Play/Seek/Stop/
    // GetPosition) and the render thread (Open*/RenderIteration/ReadFrames).
    // Guarded by positionMutex_, which also serializes the WAV file handle
    // reposition in Seek() against reads in ReadFrames(). FlacReader has
    // its own internal lock for decoder state; lock order is always
    // positionMutex_ -> FlacReader, never the reverse.
    mutable std::mutex positionMutex_;
    // File read state (guarded by positionMutex_, NOT render-thread-only:
    // Seek() writes it from the API thread while RenderIteration() advances
    // it on the render thread).
    uint32_t currentFrame_ = 0;
    // Set to true when ReadFrames() (WAV) encounters a read failure or when
    // flacReader_.HadError() is true (checked in RenderIteration). Guards
    // against treating a mid-stream decode/read error as "more data coming"
    // and spinning forever writing silence. Render-thread-only; guarded by
    // positionMutex_ for consistency with the other fields in this block.
    bool audioError_ = false;

    // True while this instance owes CoUninitialize() for the apartment
    // entered during Create(). Guards Stop() idempotency: COM must be
    // uninitialized exactly once per successful Create().
    bool ownsCom_ = false;

    // Single-calling-thread contract: the ID (GetCurrentThreadId) of the
    // thread that called Create(), which owns every subsequent public-API
    // call (Play/Pause/Resume/Seek/Stop/GetState/...). The render thread
    // never calls the public API; it touches state_/positionMutex_ directly.
    // Why this exists: Play() stores Playing before constructing
    // renderThread_, so there is a window where state_ reads Playing while
    // renderThread_ is not yet joinable. A concurrent Stop() in that window
    // would find nothing to join and release COM interfaces the starting
    // render thread is about to use. Debug builds assert the caller matches;
    // genuine multi-threaded calling is not supported (no mutex by design).
    // 0 means "no affinity" (moved-from objects only).
    uint32_t ownerThreadId_ = 0;

    // Debug-only check that the caller runs on ownerThreadId_. No-op in
    // release (assert compiled out) and for moved-from objects (ID 0).
    void AssertCallingThread() const noexcept;

    // Set by the render thread when a source open/read/decode failure ends
    // playback; read by the owner thread after the state reaches Stopped.
    // Guarded by streamErrorMutex_ because the render thread writes it while
    // the owner thread polls. Play() clears it; Stop() deliberately does not,
    // so the UI can still report why the stream ended after cleanup.
    mutable std::mutex streamErrorMutex_;
    std::string lastStreamError_;
    // Terminal stop cause; atomic so GetStopReason() stays lock-free-safe
    // alongside the existing state_ reads. None until a run terminates.
    std::atomic<StopReason> stopReason_ = StopReason::None;
    // Read/written from both the API thread and the render thread without
    // any higher-level lock, so atomic. Load/store only; transitions are
    // independent (no read-modify-write), so no CAS loop is needed.
    std::atomic<PlaybackState> state_ = PlaybackState::Stopped;
};

} // namespace kessoku::audio
