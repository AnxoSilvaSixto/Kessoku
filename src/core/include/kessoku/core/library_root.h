#pragma once

#include "kessoku/core/result.h"
#include <cstdint>
#include <string>
#include <string_view>

namespace kessoku::core {

// Namespace of a path, decided lexically and without any filesystem I/O.
// Separators are normalized to backslashes first, so "//server/share" is
// Unc and "C:/music" is DriveAbsolute.
enum class PathNamespace {
    // A normal drive-letter absolute path: "C:\...".
    DriveAbsolute,
    // A UNC share: "\\server\share\...", "\\?\UNC\...", or "\??\UNC\...".
    Unc,
    // An extended-length path: "\\?\C:\...", "\\?\GLOBALROOT\...",
    // "\\?\Volume{...}".
    Extended,
    // A device or NT namespace path: "\\.\...", "\??\...".
    Device,
    // Relative, empty, malformed, or an alternate-data-stream spelling.
    Relative
};

PathNamespace ClassifyPathNamespace(std::wstring_view path) noexcept;

// True for UNC spellings (\\server\share, \\?\UNC\..., \??\UNC\...), with
// either separator. Used to reject a network path before CreateFileW can
// perform I/O on it; the post-open, handle-bound check remains authoritative.
bool IsNetworkPath(std::wstring_view path) noexcept;

// Injected for tests so mapped-remote and unsupported-drive rejection can be
// exercised without a real mapping. Receives the drive root, e.g. "C:\", and
// returns a Win32 DRIVE_* value. A null lookup uses GetDriveTypeW.
using DriveTypeLookup = std::uint32_t (*)(std::wstring_view driveRoot);

class LibraryRoot {
public:
    // Accepts only a normal local drive path. UNC shares, extended/device
    // namespaces, mapped-remote drives, and unsupported drive types are
    // rejected before any open can touch them. A selected reparse point is
    // allowed when its resolved target is a supported local directory; the
    // stored root is that resolved target, so containment follows it.
    static Result<LibraryRoot> Create(
        std::wstring_view selectedPath,
        DriveTypeLookup driveTypeLookup = nullptr);

    bool Contains(std::wstring_view candidate) const;

    // Check a path that has already been resolved from an open handle (for
    // example by GetFinalPathNameByHandleW). No filesystem operation runs
    // here, so callers can bind the containment decision to the same handle
    // they later read.
    bool ContainsResolvedPath(std::wstring_view resolvedPath) const;

    const std::wstring& path() const { return canonicalPath_; }

private:
    explicit LibraryRoot(std::wstring canonicalPath)
        : canonicalPath_(std::move(canonicalPath)) {}

    std::wstring canonicalPath_;
};

} // namespace kessoku::core
