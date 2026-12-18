#include "kessoku/library/scanner.h"

#include "kessoku/audio/format_policy.h"
#include "kessoku/core/utf8.h"

#include <windows.h>

#include <array>
#include <system_error>
#include <utility>

namespace kessoku::library {

namespace {

std::wstring GetErrorDescription(DWORD gle) {
    std::array<WCHAR, 512> buf{};
    DWORD result = FormatMessageW(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, gle, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        buf.data(), static_cast<DWORD>(buf.size()), nullptr);
    if (result == 0) {
        return L"Unknown error (" + std::to_wstring(gle) + L")";
    }
    while (result > 0 &&
           (buf[result - 1] == L'\r' || buf[result - 1] == L'\n' ||
            buf[result - 1] == L' ')) {
        --result;
    }
    std::wstring msg(buf.data(), result);
    std::wstring wideGLE = L" (error code " + std::to_wstring(gle) + L")";
    if (msg.size() + wideGLE.size() < buf.size()) {
        msg += wideGLE;
    }
    return msg;
}

// std::filesystem reports failures through std::error_code, which carries the
// Win32 error value in ec.value(). GetLastError() is unrelated at that point
// and must not be consulted.
std::string DescribeErrorCode(const std::error_code& ec) {
    return core::WideToUtf8(
        GetErrorDescription(static_cast<DWORD>(ec.value())));
}

struct ScanContext {
    const core::LibraryRoot& root;
    const ScanOptions& options;
    ScanResult& result;
    std::size_t filesFound = 0;
    std::size_t issues = 0;

    bool Cancelled() const noexcept {
        return options.cancel != nullptr &&
               options.cancel->load(std::memory_order_relaxed);
    }

    void ReportProgress() {
        if (options.onProgress) {
            options.onProgress(filesFound, issues);
        }
    }

    void AddIssue(const std::filesystem::path& path, std::string reason,
                  ScanIssueKind kind) {
        ++issues;
        result.skipped.push_back(
            SkippedEntry{path, std::move(reason), kind});
        ReportProgress();
    }
};

void ScanDirectory(const std::filesystem::path& dir, ScanContext& context,
                   bool isRoot) {
    if (context.Cancelled()) {
        context.result.cancelled = true;
        return;
    }

    std::error_code ec;
    std::filesystem::directory_iterator it(dir, ec);
    if (ec) {
        if (isRoot) {
            context.result.fatalError = DescribeErrorCode(ec);
        }
        context.AddIssue(dir, DescribeErrorCode(ec),
                         ScanIssueKind::DirectoryUnreadable);
        return;
    }

    const std::filesystem::directory_iterator end;
    while (it != end) {
        if (context.Cancelled()) {
            context.result.cancelled = true;
            return;
        }

        const std::filesystem::directory_entry entry = *it;

        std::error_code entryEc;
        bool isDir = entry.is_directory(entryEc);
        if (entryEc) {
            context.AddIssue(entry.path(), DescribeErrorCode(entryEc),
                             ScanIssueKind::EntryUnreadable);
        } else {
            entryEc.clear();
            bool isFile = entry.is_regular_file(entryEc);
            if (entryEc) {
                context.AddIssue(entry.path(), DescribeErrorCode(entryEc),
                                 ScanIssueKind::EntryUnreadable);
            } else if (isDir || isFile) {
                // GetFileAttributesW can fail even though the directory
                // entry itself was readable. Treat an unreadable attribute
                // as a skip: the earlier fail-open test treated it as "not a
                // reparse point" and recursed, so enumeration could leave
                // the root, contradicting the rule that every runtime path
                // is checked before any file operation.
                const DWORD attrs = GetFileAttributesW(entry.path().c_str());
                if (attrs == INVALID_FILE_ATTRIBUTES) {
                    context.AddIssue(
                        entry.path(),
                        core::WideToUtf8(
                            GetErrorDescription(GetLastError())),
                        ScanIssueKind::AttributesUnreadable);
                } else if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
                    // Directories: a junction or symlink may target another
                    // location entirely. Files: following one that targets
                    // another file in the library would list the same track
                    // twice. Skip reparse points uniformly.
                    context.AddIssue(entry.path(),
                                     "reparse point (not followed)",
                                     ScanIssueKind::ReparsePoint);
                } else if (isDir) {
                    ScanDirectory(entry.path(), context, false);
                    if (context.result.cancelled) {
                        return;
                    }
                } else {
                    if (kessoku::audio::ExpectedFormatFromExtension(
                            entry.path().wstring()) !=
                        kessoku::audio::SourceFormat::Unknown) {
                        if (context.root.Contains(entry.path().wstring())) {
                            context.result.files.push_back(entry.path());
                            ++context.filesFound;
                            context.ReportProgress();
                        } else {
                            context.AddIssue(
                                entry.path(),
                                "resolved outside library root",
                                ScanIssueKind::OutsideRoot);
                        }
                    }
                }
            }
        }

        // Advance with the error_code overload. The range-for form calls the
        // throwing operator++, which would escape Scan() on a mid-iteration
        // I/O error; the UI runs this on a worker thread, where an uncaught
        // exception must not terminate the process.
        std::error_code incrementEc;
        it.increment(incrementEc);
        if (incrementEc) {
            context.AddIssue(dir, DescribeErrorCode(incrementEc),
                             ScanIssueKind::IterationFailed);
            return;
        }
    }
}

} // namespace

ScanResult Scan(const core::LibraryRoot& root, const ScanOptions& options) {
    ScanResult result;
    if (options.cancel != nullptr &&
        options.cancel->load(std::memory_order_relaxed)) {
        result.cancelled = true;
        return result;
    }

    ScanContext context{root, options, result};
    ScanDirectory(root.path(), context, true);
    return result;
}

const char* DescribeScanIssueKind(ScanIssueKind kind) noexcept {
    switch (kind) {
        case ScanIssueKind::DirectoryUnreadable:
            return "Unreadable directory";
        case ScanIssueKind::EntryUnreadable:
            return "Unreadable entry";
        case ScanIssueKind::AttributesUnreadable:
            return "Unreadable attributes";
        case ScanIssueKind::ReparsePoint:
            return "Reparse point";
        case ScanIssueKind::OutsideRoot:
            return "Outside library root";
        case ScanIssueKind::IterationFailed:
            return "Directory iteration failed";
        case ScanIssueKind::MetadataUnreadable:
            return "Metadata unreadable";
        case ScanIssueKind::UnsupportedFormat:
            return "Unsupported format";
        case ScanIssueKind::Other:
        default:
            return "Scan issue";
    }
}

std::string FormatScanIssues(const std::vector<SkippedEntry>& issues,
                             std::size_t maxEntries) {
    std::string out;
    const std::size_t shown = issues.size() < maxEntries
                                  ? issues.size()
                                  : maxEntries;
    for (std::size_t i = 0; i < shown; ++i) {
        if (!out.empty()) {
            out += '\n';
        }
        const SkippedEntry& issue = issues[i];
        out += '[';
        out += DescribeScanIssueKind(issue.kind);
        out += "] ";
        out += core::WideToUtf8(issue.path.wstring());
        if (!issue.reason.empty()) {
            out += ": ";
            out += issue.reason;
        }
    }
    if (issues.size() > shown) {
        if (!out.empty()) {
            out += '\n';
        }
        out += "... and ";
        out += std::to_string(issues.size() - shown);
        out += " more issue(s)";
    }
    if (out.empty()) {
        out = "No scan issues.";
    }
    return out;
}

} // namespace kessoku::library
