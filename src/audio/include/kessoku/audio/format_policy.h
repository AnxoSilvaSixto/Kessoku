#pragma once

#include "kessoku/audio/flac_format.h"
#include "kessoku/audio/wav_format.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace kessoku::audio {

// The two source containers the player accepts. Extension matching is
// lexical and case-insensitive; an unknown or missing extension is never
// defaulted to another codec.
enum class SourceFormat {
    Unknown,
    Wav,
    Flac
};

// One shared extension -> expected-format rule for the scanner, metadata
// reader, and Player. The path is only inspected lexically and is not opened.
SourceFormat ExpectedFormatFromExtension(std::wstring_view path) noexcept;

// Stable display name ("WAV", "FLAC", or "unknown") for messages.
const char* SourceFormatName(SourceFormat format) noexcept;

// Typed reason for a valid file whose layout has no exact exclusive-mode PCM
// container this player can play without conversion.
enum class UnsupportedReason {
    None,
    UnknownExtension,
    WavNonPcmFormat,
    WavExtensibleFormat,
    WavBitDepth,
    WavChannelCount,
    WavBlockAlignment,
    FlacBitDepth,
    FlacChannelCount,
    FlacUnknownLength,
    FlacLengthTooLarge
};

enum class SourceValidationStatus {
    Ok,
    Invalid,
    Unsupported
};

// Parsed, playable source parameters. `wavFormat` is populated for WAV and
// synthesized from the FLAC STREAMINFO fields for FLAC, so Player needs no
// second format-policy pass.
struct ValidatedSource {
    SourceFormat format = SourceFormat::Unknown;
    WavFormat wavFormat{};
    FlacFormat flacFormat{};
    uint32_t totalFrames = 0;
    uint64_t dataChunkOffset = 0;
    uint64_t dataChunkSize = 0;
};

struct SourceValidation {
    SourceValidationStatus status = SourceValidationStatus::Invalid;
    UnsupportedReason unsupported = UnsupportedReason::None;
    ValidatedSource source;
    // Non-empty for Invalid and Unsupported. Unsupported reasons name the
    // exact policy limit so scan issues can distinguish unsupported files
    // from corrupt ones.
    std::string reason;
};

// Single acceptance/classification policy shared by metadata reading and
// Player::Create. The handle must already be opened and containment-checked;
// every parser read stays bound to that handle. `expectedFormat` comes from
// ExpectedFormatFromExtension (a missing/unknown format is rejected).
SourceValidation ValidatePlayableSource(void* handle,
                                        SourceFormat expectedFormat);

} // namespace kessoku::audio
