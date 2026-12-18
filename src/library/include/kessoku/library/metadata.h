#pragma once

#include "kessoku/core/library_root.h"
#include "kessoku/core/result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace TagLib {
class ByteVector;
}

namespace kessoku::library {

struct TrackMetadata {
    std::wstring title;
    std::wstring artist;
    std::wstring album;
    uint32_t trackNumber; // 0 means "not present"
};

// Read tags from a file whose containment the caller has already checked.
// The application must use the LibraryRoot overload below; this unchecked
// path overload exists for tests and benchmarks that own a known temp file.
core::Result<TrackMetadata> ReadTrackMetadataUnchecked(
    const std::filesystem::path& filePath);

// Read tags after verifying that the file resolves inside `root`. The file
// is opened once; the containment decision and every TagLib read are bound to
// that same handle, so a path swapped for a junction or symlink after the
// check cannot redirect metadata parsing.
core::Result<TrackMetadata> ReadTrackMetadata(
    const core::LibraryRoot& root,
    const std::filesystem::path& filePath);

namespace detail {

// Test seam: runs a handle through the same HandleStream the metadata reader
// uses and reports whether the stream latched an I/O/seek failure. Used to
// verify non-seekable handles fail closed without a production hook.
bool HandleStreamFailedForTest(void* handle);

// Test seam: reads up to `length` bytes at `offset` through HandleStream,
// exercising its read clamp and seek/failure latch.
TagLib::ByteVector ReadHandleStreamBlockForTest(void* handle, size_t length,
                                                uint64_t offset);

} // namespace detail

} // namespace kessoku::library
