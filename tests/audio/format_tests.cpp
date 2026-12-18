#include "kessoku/audio/flac_format.h"
#include "kessoku/audio/format_policy.h"
#include "kessoku/audio/wav_format.h"
#include "kessoku/core/file_handle.h"
#include "kessoku/library/metadata.h"

#include "test_helpers.h"

#define NOMINMAX
#include <windows.h>

#include <FLAC/stream_encoder.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

int gFailures = 0;

void Check(bool condition, const char* desc) {
    if (!condition) {
        ++gFailures;
        fprintf(stderr, "FAIL: %s\n", desc);
    } else {
        printf("PASS: %s\n", desc);
    }
}

class TempDir {
public:
    explicit TempDir(std::wstring path) : path_(std::move(path)) {}
    ~TempDir() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::wstring& path() const { return path_; }
    bool valid() const { return !path_.empty(); }

private:
    std::wstring path_;
};

std::wstring CreateUniqueTempDir(std::wstring_view prefix) {
    std::error_code ec;
    const std::filesystem::path parent =
        std::filesystem::temp_directory_path(ec);
    if (ec) {
        return {};
    }

    for (int attempt = 0; attempt < 100; ++attempt) {
        std::wstring name(prefix);
        name += std::to_wstring(GetCurrentProcessId());
        name += L"_";
        name += std::to_wstring(attempt);
        std::filesystem::path candidate = parent / name;
        std::error_code createEc;
        if (std::filesystem::create_directory(candidate, createEc)) {
            return candidate.wstring();
        }
        if (createEc) {
            return {};
        }
    }
    return {};
}

void AppendTag(std::vector<uint8_t>& bytes, std::string_view tag) {
    bytes.insert(bytes.end(), tag.begin(), tag.end());
}

void AppendU16(std::vector<uint8_t>& bytes, uint16_t value) {
    bytes.push_back(static_cast<uint8_t>(value & 0xFF));
    bytes.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
}

void AppendU32(std::vector<uint8_t>& bytes, uint32_t value) {
    bytes.push_back(static_cast<uint8_t>(value & 0xFF));
    bytes.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
    bytes.push_back(static_cast<uint8_t>((value >> 16) & 0xFF));
    bytes.push_back(static_cast<uint8_t>((value >> 24) & 0xFF));
}

bool WriteBytes(const std::filesystem::path& path,
                const std::vector<uint8_t>& bytes) {
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.wstring().c_str(), L"wb") != 0 ||
        file == nullptr) {
        return false;
    }
    const size_t written = fwrite(bytes.data(), 1, bytes.size(), file);
    fclose(file);
    return written == bytes.size();
}

std::vector<uint8_t> MakeFmtPayload(uint16_t audioFormat, uint16_t channels,
                                    uint32_t sampleRate, uint16_t bits,
                                    uint32_t extraBytes = 0) {
    const uint16_t blockAlign =
        static_cast<uint16_t>(channels * (bits / 8));
    std::vector<uint8_t> payload;
    payload.reserve(static_cast<size_t>(16) + extraBytes);
    AppendU16(payload, audioFormat);
    AppendU16(payload, channels);
    AppendU32(payload, sampleRate);
    AppendU32(payload, sampleRate * blockAlign);
    AppendU16(payload, blockAlign);
    AppendU16(payload, bits);
    for (uint32_t i = 0; i < extraBytes; ++i) {
        payload.push_back(0);
    }
    return payload;
}

void AppendChunk(std::vector<uint8_t>& bytes, std::string_view id,
                 const std::vector<uint8_t>& payload) {
    AppendTag(bytes, id);
    AppendU32(bytes, static_cast<uint32_t>(payload.size()));
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    if ((payload.size() % 2) != 0) {
        bytes.push_back(0);
    }
}

std::vector<uint8_t> MakeWav(uint16_t audioFormat = 1,
                             uint16_t channels = 2,
                             uint32_t sampleRate = 44100,
                             uint16_t bits = 16,
                             uint32_t dataBytes = 16,
                             uint32_t fmtExtraBytes = 0) {
    std::vector<uint8_t> bytes;
    const std::vector<uint8_t> fmt =
        MakeFmtPayload(audioFormat, channels, sampleRate, bits,
                       fmtExtraBytes);
    const std::vector<uint8_t> data(dataBytes, 0);

    AppendTag(bytes, "RIFF");
    AppendU32(bytes, 4 + 8 + static_cast<uint32_t>(fmt.size()) +
                         8 + static_cast<uint32_t>(data.size()));
    AppendTag(bytes, "WAVE");
    AppendChunk(bytes, "fmt ", fmt);
    AppendChunk(bytes, "data", data);
    return bytes;
}

std::vector<uint8_t> MakeWavHeader() {
    std::vector<uint8_t> bytes;
    AppendTag(bytes, "RIFF");
    AppendU32(bytes, 0);
    AppendTag(bytes, "WAVE");
    return bytes;
}

std::string ParseWav(const std::wstring& path,
                     kessoku::audio::WavFormat& format) {
    return kessoku::audio::ParseWavFormatUnchecked(path, format);
}

void ExpectWavError(const std::wstring& path, const char* desc) {
    kessoku::audio::WavFormat format{};
    const std::string error = ParseWav(path, format);
    Check(!error.empty(), desc);
}

void ExpectFlacError(const std::wstring& path, const char* desc) {
    kessoku::audio::FlacFormat format{};
    const std::string error =
        kessoku::audio::ParseFlacFormatUnchecked(path, format);
    Check(!error.empty(), desc);
}

bool WriteFlac(const std::wstring& path, uint32_t frames,
               uint16_t bitsPerSample = 16) {
    FLAC__StreamEncoder* encoder = FLAC__stream_encoder_new();
    if (encoder == nullptr) {
        return false;
    }

    FLAC__stream_encoder_set_channels(encoder, 1);
    FLAC__stream_encoder_set_bits_per_sample(encoder, bitsPerSample);
    FLAC__stream_encoder_set_sample_rate(encoder, 44100);
    FLAC__stream_encoder_set_total_samples_estimate(encoder, frames);

    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"wb") != 0 || file == nullptr) {
        FLAC__stream_encoder_delete(encoder);
        return false;
    }

    if (FLAC__stream_encoder_init_FILE(encoder, file, nullptr, nullptr) !=
        FLAC__STREAM_ENCODER_INIT_STATUS_OK) {
        FLAC__stream_encoder_delete(encoder);
        fclose(file);
        return false;
    }

    std::vector<FLAC__int32> samples(frames, 0);
    const FLAC__int32* channels[1] = {samples.data()};
    const bool ok = frames == 0 ||
                    FLAC__stream_encoder_process(encoder, channels, frames) != 0;
    FLAC__stream_encoder_finish(encoder);
    FLAC__stream_encoder_delete(encoder);
    fclose(file);
    return ok;
}

std::vector<uint8_t> ReadBytes(const std::filesystem::path& path) {
    std::vector<uint8_t> bytes;
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.wstring().c_str(), L"rb") != 0 ||
        file == nullptr) {
        return bytes;
    }

    if (fseek(file, 0, SEEK_END) == 0) {
        const long size = ftell(file);
        if (size > 0 && fseek(file, 0, SEEK_SET) == 0) {
            bytes.resize(static_cast<size_t>(size));
            const size_t read = fread(bytes.data(), 1, bytes.size(), file);
            bytes.resize(read);
        }
    }
    fclose(file);
    return bytes;
}

// STREAMINFO is the first metadata block: "fLaC" (4 bytes), block header
// (4 bytes), then the 34-byte payload. The 8-byte packed field at payload
// offset 10 (file offset 18) holds 20 bits of sample rate, 3 bits of
// channels-1, 5 bits of bits-per-sample-1, and 36 bits of total samples.
// Replacing the top 20 bits changes only the sample rate.
bool PatchFlacSampleRate(const std::filesystem::path& path,
                         uint32_t sampleRate) {
    std::vector<uint8_t> bytes = ReadBytes(path);
    if (bytes.size() < 26 || std::memcmp(bytes.data(), "fLaC", 4) != 0 ||
        (bytes[4] & 0x7Fu) != 0 /* STREAMINFO */) {
        return false;
    }

    uint64_t packed = 0;
    for (size_t i = 0; i < 8; ++i) {
        packed = (packed << 8) | bytes[18 + i];
    }
    constexpr uint64_t kRateMask = 0xFFFFFULL << 44;
    packed = (packed & ~kRateMask) |
             ((static_cast<uint64_t>(sampleRate) & 0xFFFFFULL) << 44);
    for (int i = 7; i >= 0; --i) {
        bytes[18 + static_cast<size_t>(i)] =
            static_cast<uint8_t>(packed & 0xFFu);
        packed >>= 8;
    }
    return WriteBytes(path, bytes);
}

void TestWavParsing(const std::wstring& dir) {
    kessoku::audio::WavFormat format{};

    const std::wstring validPath = dir + L"\\valid.wav";
    Check(WriteBytes(validPath, MakeWav()), "write valid WAV fixture");
    Check(ParseWav(validPath, format).empty(), "valid WAV parses");
    Check(format.sampleRate == 44100, "valid WAV sample rate");
    Check(format.channelCount == 2, "valid WAV channel count");
    Check(format.bitsPerSample == 16, "valid WAV bit depth");
    Check(format.blockAlign == 4, "valid WAV block alignment");

    // 1.5: silence padding must use the PCM format's own zero level. For
    // unsigned 8-bit PCM that is 0x80, not the 0x00 used by signed depths.
    Check(kessoku::audio::PcmSilenceByte(8) == 0x80,
          "8-bit PCM silence byte is 0x80");
    Check(kessoku::audio::PcmSilenceByte(16) == 0x00,
          "16-bit PCM silence byte is 0x00");
    Check(kessoku::audio::PcmSilenceByte(24) == 0x00,
          "24-bit PCM silence byte is 0x00");
    Check(kessoku::audio::PcmSilenceByte(32) == 0x00,
          "32-bit PCM silence byte is 0x00");
    Check(format.byteRate == 176400, "valid WAV byte rate");

    const std::wstring extraFmtPath = dir + L"\\fmt_extra.wav";
    Check(WriteBytes(extraFmtPath, MakeWav(1, 1, 44100, 16, 0, 2)),
          "write WAV with extra fmt bytes");
    Check(ParseWav(extraFmtPath, format).empty(),
          "WAV fmt chunk larger than 16 bytes parses");

    const std::wstring oddJunkPath = dir + L"\\odd_junk.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        const std::vector<uint8_t> junk = {'x', 'y', 'z'};
        AppendChunk(bytes, "JUNK", junk);
        const std::vector<uint8_t> fmt = MakeFmtPayload(1, 1, 44100, 16);
        AppendChunk(bytes, "fmt ", fmt);
        const std::vector<uint8_t> data(8, 0);
        AppendChunk(bytes, "data", data);
        Check(WriteBytes(oddJunkPath, bytes), "write WAV with odd JUNK chunk");
    }
    Check(ParseWav(oddJunkPath, format).empty(),
          "WAV odd-sized leading chunk skips its pad byte");

    const std::wstring dataBeforeFmtPath = dir + L"\\data_before_fmt.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        const std::vector<uint8_t> data(8, 0);
        AppendChunk(bytes, "data", data);
        const std::vector<uint8_t> fmt = MakeFmtPayload(1, 2, 48000, 24);
        AppendChunk(bytes, "fmt ", fmt);
        Check(WriteBytes(dataBeforeFmtPath, bytes),
              "write WAV with data before fmt");
    }
    {
        kessoku::audio::WavFormat reordered{};
        Check(ParseWav(dataBeforeFmtPath, reordered).empty(),
              "WAV with data before fmt parses");
        Check(reordered.sampleRate == 48000 &&
                  reordered.channelCount == 2 &&
                  reordered.bitsPerSample == 24,
              "WAV format fields after a leading data chunk");
    }

    const std::wstring multipleFmtPath = dir + L"\\multiple_fmt.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        const std::vector<uint8_t> first = MakeFmtPayload(1, 1, 44100, 16);
        const std::vector<uint8_t> second = MakeFmtPayload(1, 2, 48000, 24);
        AppendChunk(bytes, "fmt ", first);
        AppendChunk(bytes, "fmt ", second);
        const std::vector<uint8_t> data(8, 0);
        AppendChunk(bytes, "data", data);
        Check(WriteBytes(multipleFmtPath, bytes),
              "write WAV with two fmt chunks");
    }
    {
        kessoku::audio::WavFormat firstWins{};
        Check(ParseWav(multipleFmtPath, firstWins).empty(),
              "WAV with two fmt chunks parses");
        Check(firstWins.sampleRate == 44100 &&
                  firstWins.channelCount == 1 &&
                  firstWins.bitsPerSample == 16,
              "WAV uses the first fmt chunk");
    }

    // RIFF chunk IDs are case-sensitive. An uppercase FMT chunk is not a
    // format chunk and must not be decoded as one.
    const std::wstring upperFmtOnlyPath = dir + L"\\upper_fmt_only.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        AppendChunk(bytes, "FMT ", MakeFmtPayload(1, 1, 48000, 24));
        AppendChunk(bytes, "data", std::vector<uint8_t>(8, 0));
        Check(WriteBytes(upperFmtOnlyPath, bytes),
              "write WAV with only an uppercase FMT chunk");
    }
    ExpectWavError(upperFmtOnlyPath,
                   "uppercase FMT chunk is not accepted as fmt");

    const std::wstring upperThenLowerFmtPath =
        dir + L"\\upper_then_lower_fmt.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        AppendChunk(bytes, "FMT ", MakeFmtPayload(1, 1, 48000, 24));
        AppendChunk(bytes, "fmt ", MakeFmtPayload(1, 2, 44100, 16));
        AppendChunk(bytes, "data", std::vector<uint8_t>(8, 0));
        Check(WriteBytes(upperThenLowerFmtPath, bytes),
              "write WAV with uppercase FMT then a real fmt chunk");
    }
    {
        kessoku::audio::WavFormat realFmt{};
        Check(ParseWav(upperThenLowerFmtPath, realFmt).empty(),
              "uppercase FMT chunk is skipped by its declared size");
        Check(realFmt.sampleRate == 44100 &&
                  realFmt.channelCount == 2 &&
                  realFmt.bitsPerSample == 16,
              "WAV uses the lowercase fmt chunk after uppercase FMT");
    }

    // A zero-size leading chunk has no payload and no pad byte; the parser
    // must advance to the next chunk instead of stalling or rejecting.
    const std::wstring emptyChunkPath = dir + L"\\empty_chunk.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        AppendChunk(bytes, "JUNK", {});
        AppendChunk(bytes, "fmt ", MakeFmtPayload(1, 2, 44100, 16));
        AppendChunk(bytes, "data", std::vector<uint8_t>(8, 0));
        Check(WriteBytes(emptyChunkPath, bytes),
              "write WAV with a zero-size leading chunk");
    }
    {
        kessoku::audio::WavFormat afterEmpty{};
        Check(ParseWav(emptyChunkPath, afterEmpty).empty(),
              "WAV with a zero-size leading chunk parses");
        Check(afterEmpty.sampleRate == 44100 &&
                  afterEmpty.channelCount == 2,
              "fmt chunk after a zero-size chunk is decoded");
    }

    // The 1 MB allocation cap is inclusive: exactly 1 MB is still read and
    // parsed, only a larger declaration is refused.
    const std::wstring fmtAtCapPath = dir + L"\\fmt_at_cap.wav";
    {
        std::vector<uint8_t> bigFmt = MakeFmtPayload(1, 2, 48000, 24);
        bigFmt.resize(1024 * 1024, 0);
        std::vector<uint8_t> bytes = MakeWavHeader();
        AppendChunk(bytes, "fmt ", bigFmt);
        AppendChunk(bytes, "data", std::vector<uint8_t>(8, 0));
        Check(WriteBytes(fmtAtCapPath, bytes),
              "write WAV with a 1 MB fmt chunk");
    }
    {
        kessoku::audio::WavFormat atCap{};
        Check(ParseWav(fmtAtCapPath, atCap).empty(),
              "WAV fmt chunk at the exact 1 MB cap parses");
        Check(atCap.sampleRate == 48000 &&
                  atCap.channelCount == 2 &&
                  atCap.bitsPerSample == 24,
              "fmt fields at the cap boundary are decoded");
    }

    const std::wstring emptyPath = dir + L"\\empty.wav";
    Check(WriteBytes(emptyPath, {}), "write empty WAV fixture");
    ExpectWavError(emptyPath, "empty WAV is rejected");

    const std::wstring headerOnlyPath = dir + L"\\header_only.wav";
    Check(WriteBytes(headerOnlyPath, MakeWavHeader()),
          "write header-only WAV fixture");
    ExpectWavError(headerOnlyPath, "WAV without chunks is rejected");

    const std::wstring badSignaturePath = dir + L"\\bad_signature.wav";
    {
        std::vector<uint8_t> bytes = MakeWav();
        bytes[0] = 'R';
        bytes[1] = 'I';
        bytes[2] = 'F';
        bytes[3] = 'X';
        Check(WriteBytes(badSignaturePath, bytes),
              "write WAV with bad RIFF signature");
    }
    ExpectWavError(badSignaturePath, "WAV with bad RIFF signature is rejected");

    const std::wstring fmtZeroPath = dir + L"\\fmt_zero.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        AppendTag(bytes, "fmt ");
        AppendU32(bytes, 0);
        Check(WriteBytes(fmtZeroPath, bytes), "write zero-size fmt WAV");
    }
    ExpectWavError(fmtZeroPath, "WAV with zero-size fmt chunk is rejected");

    const std::wstring fmtShortPath = dir + L"\\fmt_short.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        AppendTag(bytes, "fmt ");
        AppendU32(bytes, 15);
        bytes.resize(bytes.size() + 15, 0);
        Check(WriteBytes(fmtShortPath, bytes), "write short fmt WAV");
    }
    ExpectWavError(fmtShortPath, "WAV with fmt chunk under 16 bytes is rejected");

    const std::wstring fmtTruncatedPath = dir + L"\\fmt_truncated.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        AppendTag(bytes, "fmt ");
        AppendU32(bytes, 16);
        bytes.resize(bytes.size() + 8, 0);
        Check(WriteBytes(fmtTruncatedPath, bytes),
              "write truncated fmt WAV");
    }
    ExpectWavError(fmtTruncatedPath, "truncated fmt payload is rejected");

    const std::wstring fmtHugePath = dir + L"\\fmt_huge.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        AppendTag(bytes, "fmt ");
        AppendU32(bytes, 1024 * 1024 + 1);
        Check(WriteBytes(fmtHugePath, bytes), "write oversized fmt WAV");
    }
    ExpectWavError(fmtHugePath, "fmt chunk over 1 MB is rejected");

    const std::wstring nonPcmPath = dir + L"\\float.wav";
    Check(WriteBytes(nonPcmPath, MakeWav(3, 1, 44100, 32)),
          "write non-PCM WAV fixture");
    {
        kessoku::audio::WavFormat ignored{};
        const std::string error = ParseWav(nonPcmPath, ignored);
        Check(!error.empty(), "non-PCM WAV is rejected");
        Check(error.find("non-PCM") != std::string::npos,
              "non-PCM WAV error explains the format");
    }

    const std::wstring zeroFieldsPath = dir + L"\\zero_fields.wav";
    Check(WriteBytes(zeroFieldsPath, MakeWav(1, 0, 0, 0, 0)),
          "write WAV with zero format fields");
    ExpectWavError(zeroFieldsPath, "WAV with zero PCM fields is rejected");

    const std::wstring zeroRatePath = dir + L"\\zero_rate.wav";
    Check(WriteBytes(zeroRatePath, MakeWav(1, 2, 0, 16)),
          "write WAV with only a zero sample rate");
    ExpectWavError(zeroRatePath, "WAV with a zero sample rate is rejected");

    const std::wstring zeroChannelsPath = dir + L"\\zero_channels.wav";
    Check(WriteBytes(zeroChannelsPath, MakeWav(1, 0, 44100, 16)),
          "write WAV with only zero channels");
    ExpectWavError(zeroChannelsPath, "WAV with zero channels is rejected");

    const std::wstring zeroBitsPath = dir + L"\\zero_bits.wav";
    Check(WriteBytes(zeroBitsPath, MakeWav(1, 2, 44100, 0)),
          "write WAV with only a zero bit depth");
    ExpectWavError(zeroBitsPath, "WAV with a zero bit depth is rejected");

    const std::wstring extensiblePath = dir + L"\\extensible.wav";
    Check(WriteBytes(extensiblePath, MakeWav(0xFFFE, 2, 48000, 24)),
          "write WAVE_FORMAT_EXTENSIBLE fixture");
    {
        kessoku::audio::WavFormat ignored{};
        const std::string error = ParseWav(extensiblePath, ignored);
        Check(!error.empty(),
              "WAVE_FORMAT_EXTENSIBLE is rejected without decoding it");
        Check(error.find("EXTENSIBLE") != std::string::npos &&
                  error.find("only plain PCM WAV is supported") !=
                      std::string::npos,
              "extensible WAV error names the unsupported format specifically");
    }

    const std::wstring noFmtPath = dir + L"\\no_fmt.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        const std::vector<uint8_t> data(8, 0);
        AppendChunk(bytes, "data", data);
        Check(WriteBytes(noFmtPath, bytes), "write WAV without fmt chunk");
    }
    ExpectWavError(noFmtPath, "WAV without a fmt chunk is rejected");

    const std::wstring hugeChunkPath = dir + L"\\huge_chunk.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        AppendTag(bytes, "JUNK");
        AppendU32(bytes, 0xFFFFFFFFu);
        Check(WriteBytes(hugeChunkPath, bytes),
              "write WAV with an enormous leading chunk");
    }
    ExpectWavError(hugeChunkPath, "chunk extending past EOF is rejected");

    const std::wstring randomPath = dir + L"\\random.wav";
    {
        std::mt19937 rng(0xC0FFEEu);
        std::vector<uint8_t> bytes(512);
        for (uint8_t& byte : bytes) {
            byte = static_cast<uint8_t>(rng() & 0xFFu);
        }
        Check(WriteBytes(randomPath, bytes), "write random WAV fixture");
    }
    ExpectWavError(randomPath, "random bytes at a .wav path are rejected");

    const std::wstring zeroPath = dir + L"\\zero.wav";
    Check(WriteBytes(zeroPath, std::vector<uint8_t>(1024, 0)),
          "write all-zero WAV fixture");
    ExpectWavError(zeroPath, "all-zero WAV is rejected");
}

void TestFlacParsing(const std::wstring& dir) {
    const std::wstring validPath = dir + L"\\valid.flac";
    Check(WriteFlac(validPath, 44100), "write valid FLAC fixture");

    kessoku::audio::FlacFormat format{};
    Check(kessoku::audio::ParseFlacFormatUnchecked(validPath, format).empty(),
          "valid FLAC parses");
    Check(format.sampleRate == 44100, "valid FLAC sample rate");
    Check(format.channelCount == 1, "valid FLAC channel count");
    Check(format.bitsPerSample == 16, "valid FLAC bit depth");
    Check(format.totalSamples == 44100, "valid FLAC total samples");

    const std::wstring upperPath = dir + L"\\VALID.FLAC";
    {
        const std::vector<uint8_t> bytes = ReadBytes(validPath);
        Check(WriteBytes(upperPath, bytes), "write uppercase FLAC fixture");
    }
    kessoku::audio::FlacFormat upperFormat{};
    Check(kessoku::audio::ParseFlacFormatUnchecked(upperPath, upperFormat)
              .empty(),
          "FLAC parsing is extension-case insensitive");
    Check(upperFormat.totalSamples == 44100,
          "uppercase FLAC fixture has the right sample count");

    const std::wstring emptyPath = dir + L"\\empty.flac";
    Check(WriteBytes(emptyPath, {}), "write empty FLAC fixture");
    ExpectFlacError(emptyPath, "empty FLAC is rejected");

    const std::wstring magicPath = dir + L"\\magic_only.flac";
    Check(WriteBytes(magicPath, {'f', 'L', 'a', 'C'}),
          "write FLAC magic-only fixture");
    ExpectFlacError(magicPath, "FLAC magic without STREAMINFO is rejected");

    const std::wstring zeroRatePath = dir + L"\\zero_rate.flac";
    Check(WriteFlac(zeroRatePath, 44100),
          "write FLAC fixture for zero sample-rate patch");
    Check(PatchFlacSampleRate(zeroRatePath, 0),
          "patch FLAC STREAMINFO sample rate to zero");
    ExpectFlacError(zeroRatePath, "FLAC with a zero sample rate is rejected");

    const std::wstring maxRatePath = dir + L"\\max_rate.flac";
    Check(WriteFlac(maxRatePath, 44100),
          "write FLAC fixture for max sample-rate patch");
    Check(PatchFlacSampleRate(maxRatePath, 655350),
          "patch FLAC STREAMINFO sample rate to 655350");
    {
        kessoku::audio::FlacFormat maxFormat{};
        Check(kessoku::audio::ParseFlacFormatUnchecked(maxRatePath, maxFormat)
                  .empty(),
              "FLAC at the subset sample-rate maximum parses");
        Check(maxFormat.sampleRate == 655350,
              "patched subset maximum sample rate is preserved");
    }

    // STREAMINFO has a 20-bit sample-rate field; libFLAC treats the full
    // 1,048,575 Hz range as representable. Playback capability is decided by
    // exclusive-mode negotiation, not by the metadata parser clamping it.
    const std::wstring packedMaxRatePath = dir + L"\\packed_max_rate.flac";
    Check(WriteFlac(packedMaxRatePath, 44100),
          "write FLAC fixture for packed-max sample-rate patch");
    Check(PatchFlacSampleRate(packedMaxRatePath, 0xFFFFFu),
          "patch FLAC STREAMINFO sample rate to the 20-bit maximum");
    {
        kessoku::audio::FlacFormat packedFormat{};
        Check(kessoku::audio::ParseFlacFormatUnchecked(packedMaxRatePath,
                                                       packedFormat)
                  .empty(),
              "FLAC at the 20-bit sample-rate maximum parses");
        Check(packedFormat.sampleRate == 0xFFFFFu,
              "packed maximum sample rate is preserved without clamping");
    }

    const std::wstring truncatedPath = dir + L"\\truncated.flac";
    {
        std::vector<uint8_t> bytes = ReadBytes(validPath);
        if (bytes.size() > 20) {
            bytes.resize(20);
        }
        Check(WriteBytes(truncatedPath, bytes), "write truncated FLAC fixture");
    }
    {
        kessoku::audio::FlacFormat ignored{};
        Check(!kessoku::audio::ParseFlacFormatUnchecked(truncatedPath, ignored)
                   .empty(),
              "truncated FLAC is rejected");
    }

    const std::wstring randomPath = dir + L"\\random.flac";
    {
        std::mt19937 rng(0xBADC0DEu);
        std::vector<uint8_t> bytes(1024);
        for (uint8_t& byte : bytes) {
            byte = static_cast<uint8_t>(rng() & 0xFFu);
        }
        Check(WriteBytes(randomPath, bytes), "write random FLAC fixture");
    }
    {
        kessoku::audio::FlacFormat ignored{};
        Check(!kessoku::audio::ParseFlacFormatUnchecked(randomPath, ignored)
                   .empty(),
              "random bytes at a .flac path are rejected");
    }

    // 1.4: a mid-stream sample-rate change must be rejected, not played at
    // the opening rate. PushDecodedFrame is the synchronous libFLAC write
    // callback body, so a frame header with a different rate exercises the
    // same gate a real stream change does.
    {
        kessoku::audio::FlacReader reader;
        Check(reader.OpenUnchecked(validPath, format, 0).empty(),
              "FlacReader opens the valid fixture");
        int32_t sample = 0;
        const int32_t* channels[1] = {&sample};
        Check(reader.PushDecodedFrame(1, 16, 44100, 1, channels),
              "FLAC frame at the opening sample rate is accepted");
        Check(!reader.PushDecodedFrame(1, 16, 48000, 1, channels),
              "FLAC frame with a changed sample rate is rejected");
        reader.Close();
    }

    // A moved FlacReader must keep libFLAC's clientData pointed at the new
    // object. Before the box-and-rebind fix, the decoder still called into
    // the moved-from reader, so ReadFrames always saw an empty FIFO.
    {
        kessoku::audio::FlacReader reader;
        Check(reader.OpenUnchecked(validPath, format, 0).empty(),
              "FlacReader opens the valid fixture for the move test");
        kessoku::audio::FlacReader moved(std::move(reader));
        Check(moved.IsOpen(), "moved FlacReader still reports an open stream");

        const uint32_t maxFrames = 1024;
        std::vector<uint8_t> pcm(
            static_cast<size_t>(maxFrames) * format.channelCount *
            (format.bitsPerSample / 8));
        Check(moved.ReadFrames(pcm.data(), maxFrames) > 0,
              "moved FlacReader decodes through its rebound client data");
        moved.Close();
    }

    kessoku::audio::FlacFormat ignored{};
    Check(!kessoku::audio::ParseFlacFormatUnchecked(L"", ignored).empty(),
          "empty FLAC path is rejected");
    Check(!kessoku::audio::ParseFlacFormatUnchecked(
               dir + L"\\missing.flac", ignored)
               .empty(),
          "missing FLAC path is rejected");

    const std::wstring directoryPath = dir + L"\\directory.flac";
    std::error_code dirEc;
    std::filesystem::create_directory(directoryPath, dirEc);
    Check(!dirEc, "create directory named like a FLAC file");
    if (!dirEc) {
        Check(!kessoku::audio::ParseFlacFormatUnchecked(directoryPath,
                                                        ignored)
                   .empty(),
              "directory at a .flac path is rejected");
    }
}

void TestFormatPolicy(const std::wstring& dir) {
    using kessoku::audio::ExpectedFormatFromExtension;
    using kessoku::audio::SourceFormat;
    using kessoku::audio::SourceValidation;
    using kessoku::audio::SourceValidationStatus;
    using kessoku::audio::UnsupportedReason;
    using kessoku::audio::ValidatePlayableSource;

    const auto expectExt = [](std::wstring_view path, SourceFormat expected,
                              const char* desc) {
        Check(ExpectedFormatFromExtension(path) == expected, desc);
    };
    expectExt(L"music.wav", SourceFormat::Wav, ".wav is WAV");
    expectExt(L"music.WAV", SourceFormat::Wav, ".WAV is WAV");
    expectExt(L"music.flac", SourceFormat::Flac, ".flac is FLAC");
    expectExt(L"music.FlAc", SourceFormat::Flac, ".FlAc is FLAC");
    expectExt(L"C:\\dir.with.dot\\song.flac", SourceFormat::Flac,
              "dots in directories are ignored");
    expectExt(L"song.flac.wav", SourceFormat::Wav,
              "only the final extension selects the format");
    expectExt(L"song.wav.flac", SourceFormat::Flac,
              "only the final extension selects FLAC");
    expectExt(L"song", SourceFormat::Unknown, "missing extension is unknown");
    expectExt(L".flac", SourceFormat::Unknown,
              "a dotfile named .flac has no extension");
    expectExt(L".wav", SourceFormat::Unknown,
              "a dotfile named .wav has no extension");
    expectExt(L"song.", SourceFormat::Unknown,
              "a trailing dot is not a supported extension");
    expectExt(L"song.mp3", SourceFormat::Unknown,
              "an unknown extension is not defaulted to WAV");

    const auto validate = [](const std::wstring& path, SourceFormat format) {
        auto opened = kessoku::core::FileHandle::Open(path);
        if (opened.IsErr()) {
            SourceValidation failed;
            failed.reason = "fixture open failed";
            return failed;
        }
        return ValidatePlayableSource(opened.Value().get(), format);
    };

    const std::wstring validWav = dir + L"\\policy_valid.wav";
    Check(WriteBytes(validWav, MakeWav()), "write policy WAV fixture");
    {
        const SourceValidation valid = validate(validWav, SourceFormat::Wav);
        Check(valid.status == SourceValidationStatus::Ok,
              "shared policy accepts valid plain PCM WAV");
        Check(valid.source.format == SourceFormat::Wav &&
                  valid.source.totalFrames == 4,
              "shared policy reports the validated WAV frame count");
    }

    const std::wstring unknownExt = dir + L"\\policy_audio.bin";
    Check(WriteBytes(unknownExt, MakeWav()),
          "write valid WAV bytes with a .bin extension");
    {
        const SourceValidation rejected =
            validate(unknownExt, ExpectedFormatFromExtension(L"policy_audio.bin"));
        Check(rejected.status == SourceValidationStatus::Unsupported &&
                  rejected.unsupported == UnsupportedReason::UnknownExtension,
              "shared policy rejects an unknown extension explicitly");
        Check(!rejected.reason.empty(), "unknown extension has a reason");
    }

    const std::wstring missingExt = dir + L"\\policy_audio";
    Check(WriteBytes(missingExt, MakeWav()),
          "write valid WAV bytes without an extension");
    {
        const SourceValidation rejected =
            validate(missingExt, ExpectedFormatFromExtension(L"policy_audio"));
        Check(rejected.status == SourceValidationStatus::Unsupported &&
                  rejected.unsupported == UnsupportedReason::UnknownExtension,
              "shared policy rejects a missing extension explicitly");
    }

    const std::wstring validFlac = dir + L"\\policy_valid.flac";
    Check(WriteFlac(validFlac, 44100), "write policy FLAC fixture");
    {
        const SourceValidation valid =
            validate(validFlac, SourceFormat::Flac);
        Check(valid.status == SourceValidationStatus::Ok,
              "shared policy accepts a valid known-length FLAC");
        Check(valid.source.format == SourceFormat::Flac &&
                  valid.source.totalFrames == 44100,
              "shared policy reports validated FLAC frames");
    }

    const std::wstring extensible = dir + L"\\policy_extensible.wav";
    Check(WriteBytes(extensible, MakeWav(0xFFFE, 2, 48000, 24)),
          "write policy WAVE_FORMAT_EXTENSIBLE fixture");
    {
        const SourceValidation rejected =
            validate(extensible, SourceFormat::Wav);
        Check(rejected.status == SourceValidationStatus::Unsupported &&
                  rejected.unsupported ==
                      UnsupportedReason::WavExtensibleFormat,
              "shared policy reports WAVE_FORMAT_EXTENSIBLE as unsupported");
        Check(rejected.reason.find("EXTENSIBLE") != std::string::npos,
              "extensible rejection reason names the format");
    }

    const std::wstring nonPcm = dir + L"\\policy_float.wav";
    Check(WriteBytes(nonPcm, MakeWav(3, 2, 44100, 32)),
          "write policy non-PCM WAV fixture");
    {
        const SourceValidation rejected =
            validate(nonPcm, SourceFormat::Wav);
        Check(rejected.status == SourceValidationStatus::Unsupported &&
                  rejected.unsupported == UnsupportedReason::WavNonPcmFormat,
              "shared policy reports non-PCM WAV as unsupported");
    }

    const std::wstring twelveBit = dir + L"\\policy_12bit.wav";
    Check(WriteBytes(twelveBit, MakeWav(1, 2, 44100, 12)),
          "write policy 12-bit WAV fixture");
    {
        const SourceValidation rejected =
            validate(twelveBit, SourceFormat::Wav);
        Check(rejected.status == SourceValidationStatus::Unsupported &&
                  rejected.unsupported == UnsupportedReason::WavBitDepth,
              "shared policy reports an unsupported WAV bit depth");
    }

    const std::wstring twentyBitFlac = dir + L"\\policy_20bit.flac";
    Check(WriteFlac(twentyBitFlac, 4410, 20),
          "write policy 20-bit FLAC fixture");
    {
        const SourceValidation rejected =
            validate(twentyBitFlac, SourceFormat::Flac);
        Check(rejected.status == SourceValidationStatus::Unsupported &&
                  rejected.unsupported == UnsupportedReason::FlacBitDepth,
              "shared policy reports an unsupported FLAC bit depth");
    }

    const std::wstring unknownLengthFlac = dir + L"\\policy_unknown_length.flac";
    Check(WriteFlac(unknownLengthFlac, 0),
          "write policy unknown-length FLAC fixture");
    {
        const SourceValidation rejected =
            validate(unknownLengthFlac, SourceFormat::Flac);
        Check(rejected.status == SourceValidationStatus::Unsupported &&
                  rejected.unsupported == UnsupportedReason::FlacUnknownLength,
              "shared policy reports unknown-length FLAC as unsupported");
        Check(!rejected.reason.empty(),
              "unknown-length FLAC has an explicit reason");
    }

    const std::wstring malformed = dir + L"\\policy_malformed.wav";
    Check(WriteBytes(malformed, {'n', 'o', 't', ' ', 'a', ' ', 'w', 'a', 'v'}),
          "write policy malformed WAV fixture");
    {
        const SourceValidation rejected =
            validate(malformed, SourceFormat::Wav);
        Check(rejected.status == SourceValidationStatus::Invalid,
              "shared policy classifies malformed WAV as invalid, not unsupported");
        Check(!rejected.reason.empty(), "malformed WAV has a reason");
    }
}

void TestMetadataMismatches(const std::wstring& dir) {
    const std::wstring validWav = dir + L"\\valid.wav";
    const std::wstring validFlac = dir + L"\\valid.flac";

    auto wavResult = kessoku::library::ReadTrackMetadataUnchecked(
        std::filesystem::path(validWav));
    auto flacResult = kessoku::library::ReadTrackMetadataUnchecked(
        std::filesystem::path(validFlac));
    Check(wavResult.IsOk(), "valid WAV metadata read succeeds");
    Check(flacResult.IsOk(), "valid FLAC metadata read succeeds");

    const std::wstring wavAsFlac = dir + L"\\wav_as_flac.flac";
    Check(WriteBytes(wavAsFlac, ReadBytes(validWav)),
          "copy WAV bytes to a .flac path");
    auto wavAsFlacResult = kessoku::library::ReadTrackMetadataUnchecked(
        std::filesystem::path(wavAsFlac));
    Check(wavAsFlacResult.IsErr(),
          "WAV content at a .flac path is rejected");

    const std::wstring flacAsWav = dir + L"\\flac_as_wav.wav";
    Check(WriteBytes(flacAsWav, ReadBytes(validFlac)),
          "copy FLAC bytes to a .wav path");
    auto flacAsWavResult = kessoku::library::ReadTrackMetadataUnchecked(
        std::filesystem::path(flacAsWav));
    Check(flacAsWavResult.IsErr(),
          "FLAC content at a .wav path is rejected");

    // 2.1: libFLAC requires the fLaC marker at offset 0 or immediately after
    // an ID3v2 tag. TagLib scans for the marker, so without a first-party
    // check a .flac could list and then refuse to play.
    const std::wstring prefixedFlac = dir + L"\\marker_prefix.flac";
    {
        std::vector<uint8_t> bytes = ReadBytes(validFlac);
        std::vector<uint8_t> prefixed = {'J', 'U', 'N', 'K'};
        prefixed.insert(prefixed.end(), bytes.begin(), bytes.end());
        Check(WriteBytes(prefixedFlac, prefixed),
              "write FLAC with bytes before the stream marker");
    }
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(prefixedFlac))
              .IsErr(),
          "FLAC without the marker at offset 0 or after ID3 is rejected");

    const std::wstring id3PrefixedFlac = dir + L"\\id3_prefix.flac";
    {
        std::vector<uint8_t> bytes = ReadBytes(validFlac);
        // ID3v2.4 header with flags 0 and a zero-length tag payload.
        std::vector<uint8_t> prefixed = {'I', 'D', '3', 4, 0, 0,
                                         0, 0, 0, 0};
        prefixed.insert(prefixed.end(), bytes.begin(), bytes.end());
        Check(WriteBytes(id3PrefixedFlac, prefixed),
              "write FLAC after an empty ID3v2 tag");
    }
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(id3PrefixedFlac))
              .IsOk(),
          "FLAC after an ID3v2 tag reads metadata");

    // libFLAC can read STREAMINFO for a bit depth the player has no exact
    // PCM container for. Such a file must not be listed and then fail on the
    // first click; the library applies the same depth allow-list as
    // Player::Create.
    const std::wstring twentyBitFlac = dir + L"\\twenty_bit.flac";
    Check(WriteFlac(twentyBitFlac, 44100, 20),
          "write 20-bit FLAC fixture");
    {
        kessoku::audio::FlacFormat format{};
        Check(kessoku::audio::ParseFlacFormatUnchecked(twentyBitFlac, format)
                  .empty(),
              "20-bit FLAC STREAMINFO parses");
        Check(format.bitsPerSample == 20,
              "20-bit FLAC reports 20 bits per sample");
    }
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(twentyBitFlac))
              .IsErr(),
          "library rejects a 20-bit FLAC with no PCM container");

    const std::wstring twentyFourBitFlac = dir + L"\\twenty_four_bit.flac";
    Check(WriteFlac(twentyFourBitFlac, 44100, 24),
          "write 24-bit FLAC fixture");
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(twentyFourBitFlac))
              .IsOk(),
          "library accepts a 24-bit FLAC");

    const std::wstring zeroFlac = dir + L"\\zero.flac";
    const std::wstring zeroWav = dir + L"\\zero.wav";
    Check(WriteBytes(zeroFlac, {}), "write zero-byte .flac fixture");
    Check(WriteBytes(zeroWav, {}), "write zero-byte .wav fixture");
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(zeroFlac))
              .IsErr(),
          "zero-byte .flac metadata read fails cleanly");
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(zeroWav))
              .IsErr(),
          "zero-byte .wav metadata read fails cleanly");

    // A file can carry the RIFF/WAVE signature yet still have no fmt chunk or
    // any usable structure. Signature detection alone must not report success.
    const std::wstring signedWav = dir + L"\\signed_no_chunks.wav";
    Check(WriteBytes(signedWav, {'R', 'I', 'F', 'F', 4, 0, 0, 0,
                                 'W', 'A', 'V', 'E'}),
          "write RIFF/WAVE file without chunks");
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(signedWav))
              .IsErr(),
          "RIFF/WAVE signature without chunks is rejected");

    const std::wstring signedJunkWav = dir + L"\\signed_junk.wav";
    {
        std::vector<uint8_t> bytes;
        AppendTag(bytes, "RIFF");
        AppendU32(bytes, 0);
        AppendTag(bytes, "WAVE");
        AppendChunk(bytes, "JUNK", {'x', 'y', 'z', 'w'});
        Check(WriteBytes(signedJunkWav, bytes),
              "write RIFF/WAVE file with only a JUNK chunk");
    }
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(signedJunkWav))
              .IsErr(),
          "RIFF/WAVE without a fmt chunk is rejected");

    const std::wstring hugeFmtWav = dir + L"\\huge_fmt.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        AppendTag(bytes, "fmt ");
        AppendU32(bytes, 1024 * 1024 + 1);
        const std::vector<uint8_t> fmt = MakeFmtPayload(1, 2, 44100, 16);
        bytes.insert(bytes.end(), fmt.begin(), fmt.end());
        Check(WriteBytes(hugeFmtWav, bytes),
              "write WAV with an oversized fmt chunk declaration");
    }
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(hugeFmtWav))
              .IsErr(),
          "oversized fmt WAV metadata is rejected before TagLib");

    // Structural walking must survive leading chunks that are empty or have
    // an odd payload with the mandatory RIFF pad byte; the fmt chunk is still
    // found and TagLib can read the file.
    const std::wstring leadingJunkWav = dir + L"\\leading_junk.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        AppendChunk(bytes, "JUNK", {});
        AppendChunk(bytes, "LIST", {'x', 'y', 'z'});
        AppendChunk(bytes, "fmt ", MakeFmtPayload(1, 2, 44100, 16));
        AppendChunk(bytes, "data", std::vector<uint8_t>(16, 0));
        Check(WriteBytes(leadingJunkWav, bytes),
              "write WAV with empty and odd-sized leading chunks");
    }
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(leadingJunkWav))
              .IsOk(),
          "WAV with leading junk chunks reads metadata");

    // 2.2: the pre-TagLib validator must be as strict as the player, not
    // just check that a fmt chunk exists. Each of these files would list
    // and then fail at the first click before the shared validator.
    const std::wstring nonPcmWav = dir + L"\\meta_float.wav";
    Check(WriteBytes(nonPcmWav, MakeWav(3, 2, 44100, 32)),
          "write non-PCM WAV metadata fixture");
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(nonPcmWav))
              .IsErr(),
          "non-PCM WAV is rejected before listing");

    const std::wstring noDataWav = dir + L"\\meta_no_data.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        AppendChunk(bytes, "fmt ", MakeFmtPayload(1, 2, 44100, 16));
        Check(WriteBytes(noDataWav, bytes),
              "write WAV with fmt but no data chunk");
    }
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(noDataWav))
              .IsErr(),
          "WAV without a data chunk is rejected before listing");

    const std::wstring truncatedDataWav = dir + L"\\meta_truncated_data.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        AppendChunk(bytes, "fmt ", MakeFmtPayload(1, 2, 44100, 16));
        AppendTag(bytes, "data");
        AppendU32(bytes, 64); // declared payload, only 16 bytes written
        bytes.resize(bytes.size() + 16, 0);
        Check(WriteBytes(truncatedDataWav, bytes),
              "write WAV whose data range exceeds the file");
    }
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(truncatedDataWav))
              .IsErr(),
          "WAV with a data range past EOF is rejected before listing");

    const std::wstring twelveBitWav = dir + L"\\meta_12bit.wav";
    Check(WriteBytes(twelveBitWav, MakeWav(1, 2, 44100, 12)),
          "write 12-bit WAV metadata fixture");
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(twelveBitWav))
              .IsErr(),
          "WAV without an exact PCM container is rejected before listing");

    const std::wstring extraFmtWav = dir + L"\\fmt_extra.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        AppendChunk(bytes, "fmt ", MakeFmtPayload(1, 2, 44100, 16, 2));
        AppendChunk(bytes, "data", std::vector<uint8_t>(16, 0));
        Check(WriteBytes(extraFmtWav, bytes),
              "write WAV with an 18-byte fmt chunk");
    }
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(extraFmtWav))
              .IsOk(),
          "WAV with an 18-byte fmt chunk reads metadata");

    const std::wstring shortFmtWav = dir + L"\\fmt_short_payload.wav";
    {
        std::vector<uint8_t> bytes = MakeWavHeader();
        AppendTag(bytes, "fmt ");
        AppendU32(bytes, 16);
        bytes.resize(bytes.size() + 8, 0); // Only half the declared payload.
        Check(WriteBytes(shortFmtWav, bytes),
              "write WAV with a truncated fmt payload for metadata");
    }
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(shortFmtWav))
              .IsErr(),
          "truncated fmt WAV metadata is rejected before TagLib");

    // The pre-TagLib WAV check is extension-based, so it must be just as
    // strict for .WAV as for .wav.
    const std::wstring upperBadWav = dir + L"\\BAD.WAV";
    Check(WriteBytes(upperBadWav, {'n', 'o', 't', ' ', 'w', 'a', 'v', 'e'}),
          "write garbage uppercase .WAV fixture");
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(upperBadWav))
              .IsErr(),
          "uppercase .WAV garbage is rejected before TagLib");

    const std::wstring directoryWav = dir + L"\\directory.wav";
    std::error_code metadataDirEc;
    std::filesystem::create_directory(directoryWav, metadataDirEc);
    Check(!metadataDirEc, "create directory named like a WAV file");
    if (!metadataDirEc) {
        Check(kessoku::library::ReadTrackMetadataUnchecked(
                  std::filesystem::path(directoryWav))
                  .IsErr(),
              "directory at a .wav path is rejected");
    }

    const std::wstring missingWav = dir + L"\\missing.wav";
    Check(kessoku::library::ReadTrackMetadataUnchecked(
              std::filesystem::path(missingWav))
              .IsErr(),
          "missing .wav path is rejected");

    std::mt19937 rng(0x5EEDu);
    for (int i = 0; i < 32; ++i) {
        std::vector<uint8_t> bytes(static_cast<size_t>(i * 17 % 300));
        for (uint8_t& byte : bytes) {
            byte = static_cast<uint8_t>(rng() & 0xFFu);
        }
        const std::wstring path =
            dir + L"\\fuzz_" + std::to_wstring(i) + L".flac";
        if (!WriteBytes(path, bytes)) {
            Check(false, "write random metadata fuzz fixture");
            continue;
        }
        const auto result = kessoku::library::ReadTrackMetadataUnchecked(
            std::filesystem::path(path));
        if (result.IsOk()) {
            Check(false, "random metadata fuzz fixture is rejected");
        }
    }
    Check(true, "random metadata fuzz corpus completes without crashing");
}

void TestParserFuzz(const std::wstring& dir) {
    std::mt19937 rng(0xA11CEu);
    for (int i = 0; i < 64; ++i) {
        std::vector<uint8_t> bytes(static_cast<size_t>(i * 29 % 600));
        for (uint8_t& byte : bytes) {
            byte = static_cast<uint8_t>(rng() & 0xFFu);
        }

        const std::wstring wavPath =
            dir + L"\\fuzz_" + std::to_wstring(i) + L".wav";
        const std::wstring flacPath =
            dir + L"\\fuzz_" + std::to_wstring(i) + L".flac";
        if (!WriteBytes(wavPath, bytes) || !WriteBytes(flacPath, bytes)) {
            Check(false, "write parser fuzz fixture");
            continue;
        }

        kessoku::audio::WavFormat wavFormat{};
        kessoku::audio::FlacFormat flacFormat{};
        (void)ParseWav(wavPath, wavFormat);
        (void)kessoku::audio::ParseFlacFormatUnchecked(flacPath, flacFormat);
    }
    Check(true, "random parser fuzz corpus completes without crashing");
}

// A mutation may legitimately be accepted or rejected, but each result must
// stay inside its declared contract. Accepted values must describe a
// self-consistent format, and rejections must carry a reason.
bool WavInfoIsConsistent(const kessoku::audio::WavFileInfo& info,
                         size_t fileSize) {
    const auto& format = info.format;
    if (format.sampleRate == 0 || format.channelCount == 0 ||
        format.bitsPerSample == 0) {
        return false;
    }
    if (format.bitsPerSample != 8 && format.bitsPerSample != 16 &&
        format.bitsPerSample != 24 && format.bitsPerSample != 32) {
        return false;
    }
    if (format.channelCount > 8) {
        return false;
    }
    if (format.blockAlign !=
        format.channelCount * (format.bitsPerSample / 8)) {
        return false;
    }
    return info.dataOffset + info.dataSize <= fileSize;
}

bool FlacFormatIsConsistent(const kessoku::audio::FlacFormat& format) {
    return format.sampleRate != 0 && format.channelCount > 0 &&
           format.channelCount <= 8 && format.bitsPerSample >= 4 &&
           format.bitsPerSample <= 32;
}

// Deterministic truncation and single-byte mutation sweeps over structurally
// valid files. Random fuzz mostly fails at the signature check; these cases
// reach the chunk/STREAMINFO parsers with one plausible field corrupted.
void TestTruncationAndMutationSweep(const std::wstring& dir) {
    const std::vector<uint8_t> wavBytes = ReadBytes(dir + L"\\valid.wav");
    const std::vector<uint8_t> flacBytes = ReadBytes(dir + L"\\valid.flac");
    Check(!wavBytes.empty() && !flacBytes.empty(),
          "read valid fixtures for truncation sweep");
    if (wavBytes.empty() || flacBytes.empty()) {
        return;
    }

    const std::wstring wavSweepPath = dir + L"\\sweep.wav";
    const std::wstring flacSweepPath = dir + L"\\sweep.flac";

    bool sweepOk = true;
    for (size_t length = 0; length <= wavBytes.size(); ++length) {
        const std::vector<uint8_t> prefix(
            wavBytes.begin(),
            wavBytes.begin() + static_cast<ptrdiff_t>(length));
        if (!WriteBytes(wavSweepPath, prefix)) {
            sweepOk = false;
            break;
        }
        kessoku::audio::WavFormat format{};
        (void)ParseWav(wavSweepPath, format);
    }
    Check(sweepOk, "WAV truncation sweep completes without crashing");

    sweepOk = true;
    for (size_t length = 0; length <= flacBytes.size(); ++length) {
        const std::vector<uint8_t> prefix(
            flacBytes.begin(),
            flacBytes.begin() + static_cast<ptrdiff_t>(length));
        if (!WriteBytes(flacSweepPath, prefix)) {
            sweepOk = false;
            break;
        }
        kessoku::audio::FlacFormat format{};
        (void)kessoku::audio::ParseFlacFormatUnchecked(flacSweepPath, format);
    }
    Check(sweepOk, "FLAC truncation sweep completes without crashing");

    // Header mutation sweep. Every mutation must yield a classified result:
    // an accepted file with a self-consistent format, or a rejection with a
    // non-empty error. Mutating a fixed signature or chunk identifier can
    // only ever be a rejection, so those offsets are asserted explicitly.
    const uint8_t mutations[] = {0x00, 0x01, 0x7F, 0x80, 0xFE, 0xFF};
    constexpr size_t kMutationCount =
        sizeof(mutations) / sizeof(mutations[0]);

    bool mutationOk = true;
    size_t mutationsRun = 0;
    const size_t wavMutationBytes = std::min<size_t>(wavBytes.size(), 256);
    for (size_t offset = 0; offset < wavMutationBytes && mutationOk; ++offset) {
        for (const uint8_t mutation : mutations) {
            ++mutationsRun;
            std::vector<uint8_t> bytes = wavBytes;
            bytes[offset] = mutation;
            if (!WriteBytes(wavSweepPath, bytes)) {
                mutationOk = false;
                break;
            }

            const bool structuralId =
                offset < 4 || (offset >= 8 && offset < 16) ||
                (offset >= 36 && offset < 40);
            kessoku::audio::WavFileInfo info{};
            std::string error;
            const auto validation =
                kessoku::audio::ParseWavFileUnchecked(wavSweepPath, info,
                                                      error);

            if (structuralId) {
                if (validation == kessoku::audio::WavValidation::Ok) {
                    mutationOk = false;
                    break;
                }
            }
            if (validation == kessoku::audio::WavValidation::Ok) {
                if (!WavInfoIsConsistent(info, bytes.size())) {
                    mutationOk = false;
                    break;
                }
            } else if (error.empty()) {
                mutationOk = false;
                break;
            }
        }
    }
    Check(mutationOk,
          "WAV validator mutation sweep classifies every result");
    Check(mutationsRun == wavMutationBytes * kMutationCount,
          "WAV validator mutation sweep runs every planned mutation");

    mutationOk = true;
    mutationsRun = 0;
    const size_t flacMutationBytes = std::min<size_t>(flacBytes.size(), 256);
    for (size_t offset = 0; offset < flacMutationBytes && mutationOk;
         ++offset) {
        for (const uint8_t mutation : mutations) {
            ++mutationsRun;
            std::vector<uint8_t> bytes = flacBytes;
            bytes[offset] = mutation;
            if (!WriteBytes(flacSweepPath, bytes)) {
                mutationOk = false;
                break;
            }

            kessoku::audio::FlacFormat format{};
            const std::string error =
                kessoku::audio::ParseFlacFormatUnchecked(flacSweepPath, format);
            if (error.empty()) {
                if (offset < 4 || !FlacFormatIsConsistent(format)) {
                    mutationOk = false;
                    break;
                }
            }
        }
    }
    Check(mutationOk, "FLAC parser mutation sweep classifies every result");
    Check(mutationsRun == flacMutationBytes * kMutationCount,
          "FLAC parser mutation sweep runs every planned mutation");

    // Metadata readers must fail cleanly for mutated headers, and every
    // failure must carry an error message for the caller to surface. The
    // sweep covers the reserved and structural bytes plus the first metadata
    // block, where TagLib and the shared WAV validator do their work.
    mutationOk = true;
    mutationsRun = 0;
    const size_t wavMetadataBytes = std::min<size_t>(wavBytes.size(), 128);
    for (size_t offset = 0; offset < wavMetadataBytes && mutationOk;
         ++offset) {
        for (const uint8_t mutation : mutations) {
            ++mutationsRun;
            std::vector<uint8_t> bytes = wavBytes;
            bytes[offset] = mutation;
            if (!WriteBytes(wavSweepPath, bytes)) {
                mutationOk = false;
                break;
            }
            const auto result =
                kessoku::library::ReadTrackMetadataUnchecked(wavSweepPath);
            if (result.IsErr() && result.GetError().message.empty()) {
                mutationOk = false;
                break;
            }
            if (offset < 4 && result.IsOk()) {
                mutationOk = false;
                break;
            }
        }
    }
    Check(mutationOk,
          "WAV metadata mutation sweep rejects bad signatures with a reason");
    Check(mutationsRun == wavMetadataBytes * kMutationCount,
          "WAV metadata mutation sweep runs every planned mutation");

    mutationOk = true;
    mutationsRun = 0;
    const size_t flacMetadataBytes = std::min<size_t>(flacBytes.size(), 128);
    for (size_t offset = 0; offset < flacMetadataBytes && mutationOk;
         ++offset) {
        for (const uint8_t mutation : mutations) {
            ++mutationsRun;
            std::vector<uint8_t> bytes = flacBytes;
            bytes[offset] = mutation;
            if (!WriteBytes(flacSweepPath, bytes)) {
                mutationOk = false;
                break;
            }
            const auto result =
                kessoku::library::ReadTrackMetadataUnchecked(flacSweepPath);
            if (result.IsErr() && result.GetError().message.empty()) {
                mutationOk = false;
                break;
            }
            if (offset < 4 && result.IsOk()) {
                mutationOk = false;
                break;
            }
        }
    }
    Check(mutationOk,
          "FLAC metadata mutation sweep rejects bad signatures with a reason");
    Check(mutationsRun == flacMetadataBytes * kMutationCount,
          "FLAC metadata mutation sweep runs every planned mutation");
}

} // namespace

int main() {
    std::wprintf(L"=== Audio Format Robustness Tests ===\n\n");

    TempDir dir(CreateUniqueTempDir(L"kessoku_format_test_"));
    if (!dir.valid()) {
        fprintf(stderr, "FATAL: could not create format test directory\n");
        return 1;
    }

    TestWavParsing(dir.path());
    printf("\n");
    TestFlacParsing(dir.path());
    printf("\n");
    TestFormatPolicy(dir.path());
    printf("\n");
    TestMetadataMismatches(dir.path());
    printf("\n");
    TestParserFuzz(dir.path());
    printf("\n");
    TestTruncationAndMutationSweep(dir.path());
    printf("\n");

    std::wprintf(L"=== Results: %d failures ===\n", gFailures);
    return gFailures == 0 ? 0 : 1;
}
