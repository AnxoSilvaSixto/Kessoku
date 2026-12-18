#pragma once

#include "kessoku/core/library_root.h"

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace kessoku::library {

enum class ScanIssueKind {
    Other,
    DirectoryUnreadable,
    EntryUnreadable,
    AttributesUnreadable,
    ReparsePoint,
    OutsideRoot,
    IterationFailed,
    MetadataUnreadable,
    UnsupportedFormat,
};

struct SkippedEntry {
    std::filesystem::path path;
    std::string reason;
    ScanIssueKind kind = ScanIssueKind::Other;
};

// Compatibility name for callers that treat a skipped entry as a scan issue.
using ScanIssue = SkippedEntry;

struct ScanResult {
    std::vector<std::filesystem::path> files;
    std::vector<SkippedEntry> skipped;
    // True when the scan stopped because the caller requested cancellation.
    bool cancelled = false;
    // Non-empty when the selected root itself could not be enumerated.
    std::string fatalError;
};

struct ScanOptions {
    // Checked cooperatively between entries and directories.
    const std::atomic<bool>* cancel = nullptr;
    // Optional progress callback; called on the scanning thread after a file
    // or issue is recorded. It must be thread-safe and should not block.
    std::function<void(std::size_t filesFound, std::size_t issues)> onProgress;
};

ScanResult Scan(const core::LibraryRoot& root,
                const ScanOptions& options = {});

// Stable ASCII label for an issue kind, used in diagnostic details.
const char* DescribeScanIssueKind(ScanIssueKind kind) noexcept;

// Human-readable UTF-8 multi-line details for the scan issue list. Capped at
// maxEntries with a remaining count so a huge permission problem cannot make
// the details dialog unreadably long.
std::string FormatScanIssues(const std::vector<SkippedEntry>& issues,
                             std::size_t maxEntries = 30);

} // namespace kessoku::library
