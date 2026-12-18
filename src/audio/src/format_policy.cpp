#include "kessoku/audio/format_policy.h"

#include <cwctype>
#include <limits>
#include <string>
#include <utility>

namespace kessoku::audio {

namespace {

bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) {
            return false;
        }
    }
    return true;
}

SourceValidation MakeInvalid(std::string reason) {
    SourceValidation result;
    result.status = SourceValidationStatus::Invalid;
    result.reason = std::move(reason);
    return result;
}

SourceValidation MakeUnsupported(UnsupportedReason reason,
                                 std::string message) {
    SourceValidation result;
    result.status = SourceValidationStatus::Unsupported;
    result.unsupported = reason;
    result.reason = std::move(message);
    return result;
}

SourceValidation ValidateWav(void* handle) {
    WavFileInfo info{};
    std::string error;
    const WavValidation validation = ParseWavFile(handle, info, error);
    if (validation == WavValidation::Malformed) {
        return MakeInvalid("WAV format parse failed: " + error);
    }
    if (validation == WavValidation::Unsupported) {
        UnsupportedReason reason = UnsupportedReason::WavNonPcmFormat;
        switch (info.unsupported) {
            case WavUnsupportedReason::NonPcmFormat:
                reason = UnsupportedReason::WavNonPcmFormat;
                break;
            case WavUnsupportedReason::ExtensibleFormat:
                reason = UnsupportedReason::WavExtensibleFormat;
                break;
            case WavUnsupportedReason::BitDepth:
                reason = UnsupportedReason::WavBitDepth;
                break;
            case WavUnsupportedReason::ChannelCount:
                reason = UnsupportedReason::WavChannelCount;
                break;
            case WavUnsupportedReason::BlockAlignment:
                reason = UnsupportedReason::WavBlockAlignment;
                break;
            case WavUnsupportedReason::None:
            default:
                break;
        }
        return MakeUnsupported(reason, error);
    }

    const uint32_t bytesPerFrame =
        info.format.channelCount * (info.format.bitsPerSample / 8);
    if (bytesPerFrame == 0) {
        return MakeInvalid("WAV format parse failed: invalid frame size");
    }

    SourceValidation result;
    result.status = SourceValidationStatus::Ok;
    result.source.format = SourceFormat::Wav;
    result.source.wavFormat = info.format;
    result.source.totalFrames = static_cast<uint32_t>(
        info.dataSize / static_cast<uint64_t>(bytesPerFrame));
    result.source.dataChunkOffset = info.dataOffset;
    result.source.dataChunkSize = info.dataSize;
    return result;
}

SourceValidation ValidateFlac(void* handle) {
    FlacFormat format{};
    const std::string parseError = ParseFlacFormat(handle, format);
    if (!parseError.empty()) {
        return MakeInvalid("FLAC format parse failed: " + parseError);
    }

    if (format.bitsPerSample != 8 && format.bitsPerSample != 16 &&
        format.bitsPerSample != 24 && format.bitsPerSample != 32) {
        return MakeUnsupported(
            UnsupportedReason::FlacBitDepth,
            "FLAC bit depth " + std::to_string(format.bitsPerSample) +
                " has no exact exclusive-mode PCM container");
    }
    if (format.channelCount == 0 || format.channelCount > 8) {
        return MakeUnsupported(
            UnsupportedReason::FlacChannelCount,
            "FLAC channel count " + std::to_string(format.channelCount) +
                " is not supported in exclusive mode");
    }
    if (format.totalSamples == 0) {
        return MakeUnsupported(
            UnsupportedReason::FlacUnknownLength,
            "FLAC total sample count is unknown; unknown-length FLAC is not "
            "supported");
    }
    if (format.totalSamples > std::numeric_limits<uint32_t>::max()) {
        return MakeUnsupported(
            UnsupportedReason::FlacLengthTooLarge,
            "FLAC total sample count exceeds the supported range");
    }

    SourceValidation result;
    result.status = SourceValidationStatus::Ok;
    result.source.format = SourceFormat::Flac;
    result.source.flacFormat = format;
    result.source.wavFormat.sampleRate = format.sampleRate;
    result.source.wavFormat.bitsPerSample =
        static_cast<uint16_t>(format.bitsPerSample);
    result.source.wavFormat.channelCount =
        static_cast<uint16_t>(format.channelCount);
    result.source.wavFormat.blockAlign = static_cast<uint16_t>(
        format.channelCount * (format.bitsPerSample / 8));
    result.source.wavFormat.byteRate =
        format.sampleRate * result.source.wavFormat.blockAlign;
    result.source.totalFrames = static_cast<uint32_t>(format.totalSamples);
    return result;
}

} // namespace

SourceFormat ExpectedFormatFromExtension(std::wstring_view path) noexcept {
    const size_t slash = path.find_last_of(L"\\/");
    const size_t dot = path.find_last_of(L'.');
    const size_t nameStart =
        slash == std::wstring_view::npos ? 0 : slash + 1;
    // A dot with no preceding character in the final component is a dotfile
    // name (.flac), not an extension; dots in directories or earlier name
    // components are ignored.
    if (dot == std::wstring_view::npos || dot < nameStart ||
        dot == nameStart) {
        return SourceFormat::Unknown;
    }
    const std::wstring_view ext = path.substr(dot);
    if (EqualsIgnoreCase(ext, L".wav")) {
        return SourceFormat::Wav;
    }
    if (EqualsIgnoreCase(ext, L".flac")) {
        return SourceFormat::Flac;
    }
    return SourceFormat::Unknown;
}

const char* SourceFormatName(SourceFormat format) noexcept {
    switch (format) {
        case SourceFormat::Wav:
            return "WAV";
        case SourceFormat::Flac:
            return "FLAC";
        case SourceFormat::Unknown:
        default:
            return "unknown";
    }
}

SourceValidation ValidatePlayableSource(void* handle,
                                        SourceFormat expectedFormat) {
    if (expectedFormat == SourceFormat::Wav) {
        return ValidateWav(handle);
    }
    if (expectedFormat == SourceFormat::Flac) {
        return ValidateFlac(handle);
    }
    return MakeUnsupported(
        UnsupportedReason::UnknownExtension,
        "Unsupported file type: only .flac and .wav files are supported");
}

} // namespace kessoku::audio
