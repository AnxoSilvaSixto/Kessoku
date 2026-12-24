#include "kessoku/core/library_root.h"

#include <windows.h>

#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace kessoku::core {

namespace {

constexpr DWORD kPathBufferSize = 32767;

std::wstring ResolveFinalPath(std::wstring_view path,
                              bool* isDirectory = nullptr) {
    std::wstring nullTerminated(path);
    HANDLE h = CreateFileW(
        nullTerminated.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr
    );

    if (h == INVALID_HANDLE_VALUE) {
        return {};
    }

    if (isDirectory != nullptr) {
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(h, &info)) {
            CloseHandle(h);
            return {};
        }
        *isDirectory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }

    // Not value-initialized, as in FileHandle::FinalPath: only the characters
    // the API reports are read, and this runs once per scanned file.
    std::array<WCHAR, kPathBufferSize> buf;
    DWORD result = GetFinalPathNameByHandleW(h, buf.data(),
                                              static_cast<DWORD>(buf.size()),
                                              FILE_NAME_NORMALIZED |
                                              VOLUME_NAME_DOS);
    CloseHandle(h);

    if (result == 0 || result >= buf.size()) {
        return {};
    }

    return std::wstring(buf.data(), result);
}

bool PathHasRootBoundary(std::wstring_view resolved,
                         std::wstring_view canonicalRoot) {
    if (resolved.size() == canonicalRoot.size()) {
        return true;
    }

    if (resolved.size() < canonicalRoot.size()) {
        return false;
    }

    // GetFinalPathNameByHandleW keeps the trailing separator on a volume root
    // ("C:\"), so everything below it is already inside the boundary.
    if (!canonicalRoot.empty() && canonicalRoot.back() == L'\\') {
        return true;
    }

    return resolved[canonicalRoot.size()] == L'\\';
}

bool StringStartsWithOrdinalIAscii(std::wstring_view haystack,
                                    std::wstring_view needle) {
    if (haystack.size() < needle.size()) {
        return false;
    }
    for (size_t i = 0; i < needle.size(); ++i) {
        wchar_t h = haystack[i];
        wchar_t n = needle[i];
        if (h >= L'A' && h <= L'Z') h = static_cast<wchar_t>(h - L'A' + L'a');
        if (n >= L'A' && n <= L'Z') n = static_cast<wchar_t>(n - L'A' + L'a');
        if (h != n) return false;
    }
    return true;
}

// Win32 accepts both separators. Classification treats them as equivalent
// without allocating a normalized copy of the path.
wchar_t SeparatorAt(std::wstring_view path, size_t index) noexcept {
    return path[index] == L'/' ? L'\\' : path[index];
}

// Case-insensitive ASCII prefix check with separator normalization. The
// needle is written with backslashes.
bool StartsWithSeparatorInsensitive(std::wstring_view haystack,
                                    std::wstring_view needle) noexcept {
    if (haystack.size() < needle.size()) {
        return false;
    }
    for (size_t i = 0; i < needle.size(); ++i) {
        wchar_t h = SeparatorAt(haystack, i);
        wchar_t n = needle[i];
        if (h >= L'A' && h <= L'Z') h = static_cast<wchar_t>(h - L'A' + L'a');
        if (n >= L'A' && n <= L'Z') n = static_cast<wchar_t>(n - L'A' + L'a');
        if (h != n) return false;
    }
    return true;
}

std::wstring DriveRootOf(std::wstring_view path) {
    std::wstring root;
    root.reserve(3);
    root.push_back(path[0]);
    root.push_back(L':');
    root.push_back(L'\\');
    return root;
}

std::uint32_t DefaultDriveTypeLookup(std::wstring_view driveRoot) {
    const std::wstring nullTerminated(driveRoot);
    return static_cast<std::uint32_t>(GetDriveTypeW(nullTerminated.c_str()));
}

enum class DriveKind {
    Local,
    Remote,
    Unsupported
};

DriveKind ClassifyDrive(std::uint32_t driveType) noexcept {
    switch (driveType) {
        case DRIVE_FIXED:
        case DRIVE_REMOVABLE:
            return DriveKind::Local;
        case DRIVE_REMOTE:
            return DriveKind::Remote;
        default:
            return DriveKind::Unsupported;
    }
}

} // namespace

PathNamespace ClassifyPathNamespace(std::wstring_view path) noexcept {
    if (path.empty() || path.find(L'\0') != std::wstring_view::npos) {
        return PathNamespace::Relative;
    }

    if (SeparatorAt(path, 0) == L'\\') {
        if (path.size() >= 2 && SeparatorAt(path, 1) == L'\\') {
            if (path.size() >= 4 && path[2] == L'?' &&
                SeparatorAt(path, 3) == L'\\') {
                if (StartsWithSeparatorInsensitive(path, LR"(\\?\UNC\)")) {
                    return PathNamespace::Unc;
                }
                return PathNamespace::Extended;
            }
            if (path.size() >= 4 && path[2] == L'.' &&
                SeparatorAt(path, 3) == L'\\') {
                return PathNamespace::Device;
            }
            return PathNamespace::Unc;
        }

        // \??\ is the NT object-manager namespace. Its UNC form is still a
        // network path; every other form names a device object.
        if (StartsWithSeparatorInsensitive(path, LR"(\??\)")) {
            if (StartsWithSeparatorInsensitive(path, LR"(\??\UNC\)")) {
                return PathNamespace::Unc;
            }
            return PathNamespace::Device;
        }
        return PathNamespace::Relative;
    }

    const wchar_t first = path[0];
    const bool driveLetter =
        (first >= L'A' && first <= L'Z') ||
        (first >= L'a' && first <= L'z');
    if (driveLetter && path.size() >= 3 && path[1] == L':' &&
        SeparatorAt(path, 2) == L'\\') {
        // A second colon would name an alternate data stream rather than a
        // file or directory in the library.
        for (size_t i = 3; i < path.size(); ++i) {
            if (path[i] == L':') {
                return PathNamespace::Relative;
            }
        }
        return PathNamespace::DriveAbsolute;
    }

    return PathNamespace::Relative;
}

// Network shares are outside this app's local-only scope. UNC roots
// (\\server\share) and their extended forms (\\?\UNC\server\share and
// \??\UNC\server\share) must be rejected before they can be normalized into
// a path the scanner would silently fail to walk.
bool IsNetworkPath(std::wstring_view path) noexcept {
    return ClassifyPathNamespace(path) == PathNamespace::Unc;
}

Result<LibraryRoot> LibraryRoot::Create(std::wstring_view selectedPath,
                                        DriveTypeLookup driveTypeLookup) {
    constexpr std::string_view kNetworkMessage =
        "Library folder must be local; network shares are not supported";
    constexpr std::string_view kUnsupportedNamespaceMessage =
        "Library folder must be a normal local drive path";

    switch (ClassifyPathNamespace(selectedPath)) {
        case PathNamespace::Unc:
            return kessoku::core::Result<LibraryRoot>::Err(
                ErrorCode::InvalidPath, kNetworkMessage);
        case PathNamespace::Extended:
        case PathNamespace::Device:
            return kessoku::core::Result<LibraryRoot>::Err(
                ErrorCode::InvalidPath, kUnsupportedNamespaceMessage);
        case PathNamespace::Relative:
            return kessoku::core::Result<LibraryRoot>::Err(
                ErrorCode::InvalidPath,
                "Library path must be an absolute local drive path");
        case PathNamespace::DriveAbsolute:
            break;
    }

    const DriveTypeLookup lookup =
        driveTypeLookup != nullptr ? driveTypeLookup : DefaultDriveTypeLookup;

    switch (ClassifyDrive(lookup(DriveRootOf(selectedPath)))) {
        case DriveKind::Remote:
            return kessoku::core::Result<LibraryRoot>::Err(
                ErrorCode::InvalidPath, kNetworkMessage);
        case DriveKind::Unsupported:
            return kessoku::core::Result<LibraryRoot>::Err(
                ErrorCode::InvalidPath,
                "Library folder is on an unsupported drive type");
        case DriveKind::Local:
            break;
    }

    bool isDirectory = false;
    std::wstring resolved = ResolveFinalPath(selectedPath, &isDirectory);

    if (resolved.empty()) {
        DWORD gle = GetLastError();
        if (gle == ERROR_ACCESS_DENIED || gle == ERROR_SHARING_VIOLATION) {
            return kessoku::core::Result<LibraryRoot>::Err(
                ErrorCode::AccessDenied,
                "Access denied to selected library path");
        }
        return kessoku::core::Result<LibraryRoot>::Err(
            ErrorCode::NotFound,
            "Library path not found or invalid");
    }

    if (!isDirectory) {
        return kessoku::core::Result<LibraryRoot>::Err(
            ErrorCode::InvalidPath,
            "Library path must be a directory");
    }

    // A mapped network drive can normalize to the share's extended UNC path.
    if (IsNetworkPath(resolved)) {
        return kessoku::core::Result<LibraryRoot>::Err(
            ErrorCode::InvalidPath, kNetworkMessage);
    }

    // Strip the \\?\ prefix that GetFinalPathNameByHandleW returns
    // with VOLUME_NAME_DOS. The remaining form must still be a normal
    // drive-letter path; \\?\GLOBALROOT and \\?\Volume{...} do not reduce to
    // one and are rejected here.
    constexpr std::wstring_view kPrefix = LR"(\\?\)";
    if (StringStartsWithOrdinalIAscii(resolved, kPrefix)) {
        resolved.erase(0, kPrefix.size());
    }

    if (ClassifyPathNamespace(resolved) != PathNamespace::DriveAbsolute) {
        return kessoku::core::Result<LibraryRoot>::Err(
            ErrorCode::InvalidPath, kUnsupportedNamespaceMessage);
    }

    switch (ClassifyDrive(lookup(DriveRootOf(resolved)))) {
        case DriveKind::Remote:
            return kessoku::core::Result<LibraryRoot>::Err(
                ErrorCode::InvalidPath, kNetworkMessage);
        case DriveKind::Unsupported:
            return kessoku::core::Result<LibraryRoot>::Err(
                ErrorCode::InvalidPath,
                "Library folder is on an unsupported drive type");
        case DriveKind::Local:
            break;
    }

    return kessoku::core::Result<LibraryRoot>::Ok(
        LibraryRoot{std::move(resolved)});
}

bool LibraryRoot::Contains(std::wstring_view candidate) const {
    // Reject namespaces that name devices or shares before opening them for
    // attribute resolution. The handle-bound check below remains the
    // authority for normal drive paths.
    if (ClassifyPathNamespace(candidate) != PathNamespace::DriveAbsolute) {
        return false;
    }

    std::wstring resolved = ResolveFinalPath(candidate);

    if (resolved.empty()) {
        return false;
    }

    return ContainsResolvedPath(resolved);
}

bool LibraryRoot::ContainsResolvedPath(std::wstring_view resolvedPath) const {
    std::wstring resolved(resolvedPath);

    // Strip the \\?\ prefix that GetFinalPathNameByHandleW returns with
    // VOLUME_NAME_DOS. A raw path may also carry it.
    constexpr std::wstring_view kPrefix = LR"(\\?\)";
    if (StringStartsWithOrdinalIAscii(resolved, kPrefix)) {
        resolved.erase(0, kPrefix.size());
    }

    // resolved must be at least as long as the root for the prefix
    // comparison and boundary check below to be safe.
    if (resolved.size() < canonicalPath_.size()) {
        return false;
    }

    // Ordinal, case-insensitive prefix check (compare only root-length
    // characters of the candidate against the full canonical root).
    if (CompareStringOrdinal(
            resolved.data(), static_cast<int>(canonicalPath_.size()),
            canonicalPath_.data(), static_cast<int>(canonicalPath_.size()),
            TRUE) != CSTR_EQUAL) {
        return false;
    }

    // Boundary check: either same length or next char is backslash.
    return PathHasRootBoundary(resolved, canonicalPath_);
}

} // namespace kessoku::core
