#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace kessoku::audio {

struct WavFormat {
    uint32_t sampleRate;
    uint16_t bitsPerSample;
    uint16_t channelCount;
    uint32_t byteRate;
    uint16_t blockAlign;
};

// Specific reason ParseWavFile reports WavValidation::Unsupported, so the
// shared format policy can distinguish unsupported formats from corrupt ones.
enum class WavUnsupportedReason {
    None,
    NonPcmFormat,
    ExtensibleFormat,
    BitDepth,
    ChannelCount,
    BlockAlignment
};

struct WavFileInfo {
    WavFormat format;
    uint64_t dataOffset; // absolute offset of the first data byte
    uint64_t dataSize;   // declared size of the data chunk
    WavUnsupportedReason unsupported = WavUnsupportedReason::None;
};

// Result of the full structural validation used before a WAV file is listed
// or played. The split matters for error reporting: Malformed means the file
// is not a usable PCM WAV container, Unsupported means it is a valid PCM WAV
// whose layout has no exact exclusive-mode container (bit depth, channel
// count or block alignment), or a PCM-family container variant this player
// does not decode.
enum class WavValidation {
    Ok,
    Malformed,
    Unsupported
};

// Parse the 'fmt ' chunk from a WAV file and return its PCM format.
// Returns std::string with error message on failure (empty on success).
// Stops at the first valid fmt chunk; use ParseWavFile when the data chunk
// and its range must also be validated.
// Path wrapper for tests and callers that already established containment.
// Production code should pass an already-validated handle to the overload
// below.
std::string ParseWavFormatUnchecked(const std::wstring& path, WavFormat& out);

// Handle overloads. The handle must be open for reading and seekable; it is
// not closed. Use these when the caller has already opened and validated the
// file by handle (see core::FileHandle), so a path swap cannot redirect the
// parse to a different file.
std::string ParseWavFormat(void* handle, WavFormat& out);

// Byte value that represents digital silence in interleaved PCM: 0x80 for
// unsigned 8-bit samples, 0x00 for signed 16/24/32-bit containers. Used to
// pad the tail of a partially filled render buffer.
uint8_t PcmSilenceByte(uint16_t bitsPerSample);

// Validate a complete WAV file: RIFF/WAVE signature, a PCM fmt chunk with
// non-zero fields, consistent block alignment, a data chunk, and a declared
// data range that fits inside the file. Also rejects valid PCM layouts the
// player cannot map to an exact exclusive-mode container. This is the single
// validator shared by the library metadata reader (so unplayable files never
// reach the list) and Player::Create (so the two cannot disagree).
// On failure `error` explains the rejection; both failure kinds set it.
// Unchecked path wrapper for tests and callers that already established
// containment. Production code should pass an already-validated handle.
WavValidation ParseWavFileUnchecked(const std::wstring& path, WavFileInfo& out,
                                    std::string& error);

// Handle overload; same validation, reading only from `handle`.
WavValidation ParseWavFile(void* handle, WavFileInfo& out,
                           std::string& error);

} // namespace kessoku::audio
