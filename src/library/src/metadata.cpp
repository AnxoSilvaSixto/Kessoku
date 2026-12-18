#include "kessoku/library/metadata.h"

#include "kessoku/audio/flac_format.h"
#include "kessoku/audio/format_policy.h"
#include "kessoku/audio/wav_format.h"
#include "kessoku/core/error.h"
#include "kessoku/core/file_handle.h"
#include "kessoku/core/library_root.h"
#include "kessoku/core/utf8.h"

#include <taglib/flacfile.h>
#include <taglib/id3v2tag.h>
#include <taglib/tiostream.h>
#include <taglib/tpropertymap.h>
#include <taglib/tstring.h>
#include <taglib/wavfile.h>

#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <exception>
#include <limits>
#include <string>

namespace {

// TagLib stream backed by the already-opened, already-validated file handle.
// TagLib never takes ownership of an IOStream; the caller keeps this object
// alive for the whole file-object lifetime. All reads use the same handle the
// containment decision was made on, so a path swap after the check cannot
// redirect metadata parsing to another file.
class HandleStream final : public TagLib::IOStream {
public:
    HandleStream(void* handle, std::wstring name)
        : handle_(static_cast<HANDLE>(handle)), name_(std::move(name)) {
        seek(0, Beginning);
    }

    // True once any seek/tell/length/read operation failed. TagLib treats
    // streams as best-effort; the metadata reader checks this flag so a
    // failed reposition cannot silently parse a different byte range.
    bool Failed() const noexcept { return failed_; }

    TagLib::FileName name() const override {
        return TagLib::FileName(name_.c_str());
    }

    TagLib::ByteVector readBlock(size_t length) override {
        if (handle_ == nullptr || failed_ || length == 0) {
            return {};
        }

        // Mirror TagLib's FileStream: reads larger than its 1 KiB internal
        // buffer are clamped to the stream length before allocating. TagLib's
        // callers rely on that (ID3v2 passes a 28-bit tag size and FLAC a
        // 24-bit block length straight from the file), so a malformed header
        // must not turn a small file into a large zero-filled allocation.
        constexpr size_t kInternalBufferSize = 1024;
        if (length > kInternalBufferSize) {
            const TagLib::offset_t streamLength = this->length();
            if (streamLength >= 0 &&
                length > static_cast<size_t>(streamLength)) {
                length = static_cast<size_t>(streamLength);
            }
        }

        // ByteVector sizes are 32-bit; clamp before allocating so the read
        // loop cannot outrun the buffer on files larger than 4 GiB.
        constexpr size_t kMaxVectorSize =
            static_cast<size_t>(std::numeric_limits<unsigned int>::max());
        if (length > kMaxVectorSize) {
            length = kMaxVectorSize;
        }

        TagLib::ByteVector buffer(static_cast<unsigned int>(length));
        size_t total = 0;
        while (total < length) {
            const DWORD request = static_cast<DWORD>(
                std::min<size_t>(length - total, MAXDWORD));
            DWORD read = 0;
            if (!ReadFile(handle_, buffer.data() + total, request, &read,
                          nullptr)) {
                failed_ = true;
                return {};
            }
            if (read == 0) {
                break; // clean EOF
            }
            total += read;
        }
        buffer.resize(static_cast<unsigned int>(total));
        return buffer;
    }

    void writeBlock(const TagLib::ByteVector& /*data*/) override {}
    void insert(const TagLib::ByteVector& /*data*/, TagLib::offset_t /*start*/,
                size_t /*replace*/) override {}
    void removeBlock(TagLib::offset_t /*start*/, size_t /*length*/) override {}

    // Metadata reads never write; TagLib uses this only to decide whether a
    // save is possible, which this application never attempts.
    bool readOnly() const override { return true; }

    bool isOpen() const override { return handle_ != nullptr && !failed_; }

    void seek(TagLib::offset_t offset, Position p) override {
        if (failed_) {
            return;
        }
        if (handle_ == nullptr) {
            failed_ = true;
            return;
        }

        // Resolve the absolute target before touching the file pointer. TagLib
        // probes for trailing ID3v1/APE tags with seeks such as (-128, End)
        // even on files smaller than 128 bytes; a negative target is a benign
        // out-of-range probe (TagLib's own FileStream leaves the pointer
        // unchanged and continues), not a stream I/O failure. A real seek
        // failure from the OS still latches failed_ so parsing fails closed.
        LARGE_INTEGER target{};
        if (p == Beginning) {
            target.QuadPart = static_cast<LONGLONG>(offset);
        } else if (p == Current || p == End) {
            LARGE_INTEGER base{};
            if (p == Current) {
                LARGE_INTEGER zero{};
                if (!SetFilePointerEx(handle_, zero, &base, FILE_CURRENT)) {
                    failed_ = true;
                    return;
                }
            } else if (!GetFileSizeEx(handle_, &base) || base.QuadPart < 0) {
                failed_ = true;
                return;
            }
            if ((offset > 0 &&
                 base.QuadPart > std::numeric_limits<LONGLONG>::max() -
                                    static_cast<LONGLONG>(offset)) ||
                (offset < 0 &&
                 base.QuadPart < std::numeric_limits<LONGLONG>::min() -
                                    static_cast<LONGLONG>(offset))) {
                failed_ = true;
                return;
            }
            target.QuadPart =
                base.QuadPart + static_cast<LONGLONG>(offset);
        } else {
            failed_ = true;
            return;
        }

        if (target.QuadPart < 0) {
            return;
        }
        if (!SetFilePointerEx(handle_, target, nullptr, FILE_BEGIN)) {
            failed_ = true;
        }
    }

    TagLib::offset_t tell() const override {
        if (handle_ == nullptr || failed_) {
            return -1;
        }

        LARGE_INTEGER zero{};
        LARGE_INTEGER position{};
        if (!SetFilePointerEx(handle_, zero, &position, FILE_CURRENT)) {
            failed_ = true;
            return -1;
        }
        return static_cast<TagLib::offset_t>(position.QuadPart);
    }

    TagLib::offset_t length() override {
        if (handle_ == nullptr || failed_) {
            return 0;
        }

        LARGE_INTEGER size{};
        if (!GetFileSizeEx(handle_, &size) || size.QuadPart < 0) {
            failed_ = true;
            return 0;
        }
        return static_cast<TagLib::offset_t>(size.QuadPart);
    }

    void truncate(TagLib::offset_t /*length*/) override {}

private:
    HANDLE handle_ = nullptr;
    std::wstring name_;
    mutable bool failed_ = false;
};

std::wstring TagLibStringToWString(const TagLib::String& s) {
    return s.toWString();
}

uint32_t ParseTrackNumber(const TagLib::String& s) {
    // Track tags in the wild can carry a leading/trailing space or an
    // ID3v2-style "number/total" suffix. Accept those forms, but reject
    // anything else that is not a plain in-range unsigned number.
    std::wstring text = s.toWString();
    const size_t first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) {
        return 0;
    }
    const size_t last = text.find_last_not_of(L" \t\r\n");
    text = text.substr(first, last - first + 1);

    const size_t slash = text.find(L'/');
    if (slash != std::wstring::npos) {
        text = text.substr(0, slash);
        const size_t end = text.find_last_not_of(L" \t\r\n");
        if (end == std::wstring::npos) {
            return 0;
        }
        text.resize(end + 1);
    }

    if (text.empty() ||
        text.find_first_not_of(L"0123456789") != std::wstring::npos) {
        return 0;
    }

    errno = 0;
    wchar_t* end = nullptr;
    const unsigned long long value = std::wcstoull(text.c_str(), &end, 10);
    if (errno != 0 || end == text.c_str() || *end != L'\0' ||
        value == 0 || value > 0xFFFFFFFFULL) {
        return 0;
    }
    return static_cast<uint32_t>(value);
}

std::string UnreadableMessage(const std::filesystem::path& filePath) {
    return "Could not open or parse file: " +
           kessoku::core::WideToUtf8(filePath.wstring());
}

} // namespace

namespace kessoku::library::detail {

// Test seam: exercises the same stream implementation metadata parsing uses,
// so the read clamp and failure latch can be checked without a multi-hundred-
// megabyte fixture or a fake production hook.
TagLib::ByteVector ReadHandleStreamBlockForTest(void* handle, size_t length,
                                                uint64_t offset) {
    HandleStream stream(handle, L"");
    stream.seek(static_cast<TagLib::offset_t>(offset),
                HandleStream::Beginning);
    return stream.readBlock(length);
}

bool HandleStreamFailedForTest(void* handle) {
    HandleStream stream(handle, L"");
    (void)stream.readBlock(16);
    return stream.Failed();
}

} // namespace kessoku::library::detail

namespace kessoku::library {

namespace {

core::Result<TrackMetadata> ReadTrackMetadataCore(
    const std::filesystem::path& filePath,
    const core::LibraryRoot* root) {
    // Extension policy is shared with Player and the scanner; an unknown or
    // missing extension is rejected explicitly instead of falling through to
    // a WAV parse.
    const kessoku::audio::SourceFormat expectedFormat =
        kessoku::audio::ExpectedFormatFromExtension(filePath.wstring());
    if (expectedFormat == kessoku::audio::SourceFormat::Unknown) {
        return core::Result<TrackMetadata>::Err(
            core::ErrorCode::FormatNotSupported,
            "Unsupported file type: only .flac and .wav files are supported");
    }

    // One open, one containment decision, and every later read from that
    // same handle. When a root is supplied, OpenContained resolves the final
    // path from the handle it just opened; a junction or symlink swapped in
    // afterwards cannot redirect the parse.
    core::Result<core::FileHandle> opened =
        root != nullptr
            ? core::FileHandle::OpenContained(*root, filePath.wstring())
            : core::FileHandle::Open(filePath.wstring());
    if (opened.IsErr()) {
        const core::Error& error = opened.GetError();
        // Same rule as the player: containment and the open failures
        // FileHandle::Open already classifies keep their code, so one cause
        // does not have two taxonomies. Anything else collapses to the
        // library's single "unreadable" result.
        if (error.code == core::ErrorCode::InvalidPath ||
            error.code == core::ErrorCode::NotFound ||
            error.code == core::ErrorCode::AccessDenied) {
            return core::Result<TrackMetadata>::Err(error.code,
                                                    error.message);
        }
        return core::Result<TrackMetadata>::Err(
            core::ErrorCode::UnknownError, UnreadableMessage(filePath));
    }
    core::FileHandle source = std::move(opened.Value());

    // Validation and acceptance are the same shared policy Player::Create
    // uses, so a listed track cannot fail at the first click for a format
    // reason. Unsupported valid containers keep their specific reason and
    // FormatNotSupported code so the scan report can distinguish them from
    // corrupt files.
    kessoku::audio::SourceValidation validation =
        kessoku::audio::ValidatePlayableSource(source.get(), expectedFormat);
    if (validation.status == kessoku::audio::SourceValidationStatus::Unsupported) {
        return core::Result<TrackMetadata>::Err(
            core::ErrorCode::FormatNotSupported, validation.reason);
    }
    if (validation.status != kessoku::audio::SourceValidationStatus::Ok) {
        return core::Result<TrackMetadata>::Err(
            core::ErrorCode::UnknownError,
            UnreadableMessage(filePath) + ": " + validation.reason);
    }

    // TagLib reads through this stream, which seeks back to zero in its
    // constructor. The file objects below do not own the stream, so it must
    // outlive them: declaration order puts the stream first. A seek/read
    // failure latches in the stream and fails the parse below.
    HandleStream stream(source.get(), filePath.wstring());
    if (stream.Failed()) {
        return core::Result<TrackMetadata>::Err(
            core::ErrorCode::UnknownError, UnreadableMessage(filePath));
    }

    TrackMetadata meta{};

    if (expectedFormat == kessoku::audio::SourceFormat::Flac) {
        TagLib::FLAC::File flacFile(
            &stream,
            false // don't read audio properties - we only need tags
        );
        if (!flacFile.isValid() || stream.Failed()) {
            return core::Result<TrackMetadata>::Err(
                core::ErrorCode::UnknownError, UnreadableMessage(filePath));
        }

        TagLib::Tag* tag = flacFile.tag();
        if (tag) {
            if (!tag->title().isEmpty()) {
                meta.title = TagLibStringToWString(tag->title());
            }
            if (!tag->artist().isEmpty()) {
                meta.artist = TagLibStringToWString(tag->artist());
            }
            if (!tag->album().isEmpty()) {
                meta.album = TagLibStringToWString(tag->album());
            }

            // Tag::track() clamps or wraps malformed values (a negative tag
            // becomes 4294967293, an over-range one becomes INT_MAX). Parse
            // the raw property instead so out-of-range values become 0.
            TagLib::PropertyMap props = tag->properties();
            auto it = props.find("TRACKNUMBER");
            if (it != props.end() && !it->second.isEmpty()) {
                meta.trackNumber = ParseTrackNumber(it->second.front());
            }
        }
    } else {
        // WAV - the container and playable-format checks already ran above,
        // so this is only the parser type guard.
        TagLib::RIFF::WAV::File wavFile(
            &stream,
            false // don't read audio properties - we only need tags
        );
        if (!wavFile.isValid() || stream.Failed()) {
            return core::Result<TrackMetadata>::Err(
                core::ErrorCode::UnknownError, UnreadableMessage(filePath));
        }

        if (wavFile.hasID3v2Tag()) {
            TagLib::ID3v2::Tag* id3v2 = wavFile.ID3v2Tag();
            if (id3v2) {
                TagLib::PropertyMap props = id3v2->properties();

                auto it = props.find("TITLE");
                if (it != props.end() && !it->second.isEmpty()) {
                    meta.title = TagLibStringToWString(it->second.front());
                }

                it = props.find("ARTIST");
                if (it != props.end() && !it->second.isEmpty()) {
                    meta.artist = TagLibStringToWString(it->second.front());
                }

                it = props.find("ALBUM");
                if (it != props.end() && !it->second.isEmpty()) {
                    meta.album = TagLibStringToWString(it->second.front());
                }

                it = props.find("TRACKNUMBER");
                if (it != props.end() && !it->second.isEmpty()) {
                    meta.trackNumber = ParseTrackNumber(it->second.front());
                }
            }
        }
        // If no ID3v2 tag: meta stays at defaults (all fields empty/0).
        // We never read from InfoTag().
    }

    return core::Result<TrackMetadata>::Ok(std::move(meta));
}

// Per-file boundary: TagLib and the standard library can throw on malformed
// or hostile input (a declared tag size large enough to fail an allocation,
// for example). One unreadable file must not escape and fail the whole scan.
core::Result<TrackMetadata> ReadTrackMetadataImpl(
    const std::filesystem::path& filePath,
    const core::LibraryRoot* root) {
    try {
        return ReadTrackMetadataCore(filePath, root);
    } catch (const std::exception&) {
        return core::Result<TrackMetadata>::Err(
            core::ErrorCode::UnknownError, UnreadableMessage(filePath));
    } catch (...) {
        return core::Result<TrackMetadata>::Err(
            core::ErrorCode::UnknownError, UnreadableMessage(filePath));
    }
}

} // namespace

core::Result<TrackMetadata> ReadTrackMetadataUnchecked(
    const std::filesystem::path& filePath) {
    // Path-only overload for callers that already established containment
    // (tests and benchmarks reading a known temp file). The application uses
    // the LibraryRoot overload below so containment is checked on the same
    // handle that is parsed; try to do the same for new callers.
    return ReadTrackMetadataImpl(filePath, nullptr);
}

core::Result<TrackMetadata> ReadTrackMetadata(
    const core::LibraryRoot& root,
    const std::filesystem::path& filePath) {
    return ReadTrackMetadataImpl(filePath, &root);
}

} // namespace kessoku::library
