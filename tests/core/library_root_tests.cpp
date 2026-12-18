#include "kessoku/core/file_handle.h"
#include "kessoku/core/library_root.h"

#include "test_skip.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

// Create a temporary directory under %TEMP% and return its path.
// Returns empty string on failure.
std::wstring CreateTempDir(std::wstring_view prefix) {
    std::wstring tempDir;
    wchar_t buf[MAX_PATH]{};
    DWORD len = GetTempPathW(MAX_PATH, buf);
    if (len == 0 || len > MAX_PATH) return {};

    tempDir = buf;
    tempDir += std::wstring(prefix);

    if (!CreateDirectoryW(tempDir.c_str(), nullptr)) {
        DWORD gle = GetLastError();
        if (gle == ERROR_ALREADY_EXISTS) {
            RemoveDirectoryW(tempDir.c_str());
            if (!CreateDirectoryW(tempDir.c_str(), nullptr)) return {};
        } else {
            return {};
        }
    }
    return tempDir;
}

// Create a file inside the given directory with the given name.
// Returns true on success.
bool CreateFileInDir(std::wstring_view dir, std::wstring_view filename,
                     std::wstring* outPath = nullptr) {
    std::wstring fullPath = std::wstring(dir) + L"\\" +
                            std::wstring(filename);
    HANDLE h = CreateFileW(fullPath.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    if (outPath) *outPath = fullPath;
    return true;
}

// Create a subdirectory inside the given directory.
bool CreateSubdir(std::wstring_view parent, std::wstring_view name) {
    std::wstring fullPath = std::wstring(parent) + L"\\" +
                            std::wstring(name);
    return CreateDirectoryW(fullPath.c_str(), nullptr) != FALSE ||
           GetLastError() == ERROR_ALREADY_EXISTS;
}

// Create a junction point at junctionPath pointing to targetPath.
// Uses mklink /J (cmd.exe built-in) — needs no elevation or Developer Mode.
bool CreateJunction(std::wstring_view junctionPath,
                    std::wstring_view targetPath) {
    std::wstring cmd = L"cmd /c mklink /J \"" +
                       std::wstring(junctionPath) + L"\" \"" +
                       std::wstring(targetPath) + L"\"";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    std::vector<WCHAR> cmdBuf(cmd.size() + 1);
    memcpy(cmdBuf.data(), cmd.c_str(), (cmd.size() + 1) * sizeof(WCHAR));

    BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr,
                             FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                             &si, &pi);
    if (ok) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD exitCode = 0;
        GetExitCodeProcess(pi.hProcess, &exitCode);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        return exitCode == 0;
    }
    return false;
}

// Create a symbolic link at symlinkPath pointing to targetPath.
// SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE opts into unprivileged
// creation, but Windows still requires Developer Mode or the
// SeCreateSymbolicLinkPrivilege; without one, creation fails and the caller
// reports a skip.
bool CreateSymlink(std::wstring_view symlinkPath,
                   std::wstring_view targetPath) {
    std::wstring sPath(symlinkPath);
    std::wstring tPath(targetPath);
    BOOL ok = CreateSymbolicLinkW(sPath.c_str(), tPath.c_str(),
                                  SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE);
    return ok != FALSE;
}

bool StringStartsWith(std::wstring_view haystack, std::wstring_view needle) {
    if (haystack.size() < needle.size()) return false;
    for (size_t i = 0; i < needle.size(); ++i) {
        if (haystack[i] != needle[i]) return false;
    }
    return true;
}

int gFailures = 0;

// Volatile so the optimizer cannot prove the intentionally throwing move
// constructor always throws and diagnose the Result code after it as
// unreachable.
volatile bool gThrowOnPayloadMove = true;

void Check(bool condition, const char* testName, const char* desc,
           int line) {
    if (!condition) {
        ++gFailures;
        fprintf(stderr, "FAIL: %s (%s) at line %d\n", testName, desc, line);
    } else {
        printf("PASS: %s (%s)\n", testName, desc);
    }
}

} // namespace

#define CHECK(cond, desc) Check((cond), __func__, (desc), __LINE__)

int main() {
    std::wprintf(L"=== LibraryRoot Tests ===\n\n");

    // --- Setup: create a temp library root with test structure ---
    std::wstring root = CreateTempDir(L"\\kessoku_test_root");
    if (root.empty()) {
        fprintf(stderr, "FATAL: Could not create temp root directory\n");
        return 1;
    }

    std::wstring nestedDir = root + L"\\nested";
    CreateSubdir(root, L"nested");

    std::wstring tempDir = root.substr(0, root.find_last_of(L'\\'));

    std::wstring rootFile = root + L"\\test.flac";
    std::wstring nestedFile = nestedDir + L"\\deep.flac";
    CreateFileInDir(root, L"test.flac");
    CreateFileInDir(nestedDir, L"deep.flac");

    // --- Create LibraryRoot ---
    auto result = kessoku::core::LibraryRoot::Create(root);
    if (!result.IsOk()) {
        fprintf(stderr, "FATAL: LibraryRoot::Create failed: %s\n",
                result.GetError().message.data());
        return 1;
    }
    auto& libRoot = result.Value();

    // (a) A file directly inside the root -> true
    CHECK(libRoot.Contains(rootFile), "file directly inside root");

    // (b) A file in a nested subdirectory inside the root -> true
    CHECK(libRoot.Contains(nestedFile), "file in nested subdir");

    // (b2) OpenContained binds the containment decision to the open handle.
    // A file inside the root is accepted, and the same handle reports the
    // resolved final path and size used for later reads.
    {
        auto inside = kessoku::core::FileHandle::OpenContained(libRoot,
                                                               rootFile);
        CHECK(inside.IsOk(), "OpenContained accepts a file inside root");
        if (inside.IsOk()) {
            CHECK(inside.Value().IsValid(), "accepted handle is valid");
            std::wstring finalPath;
            CHECK(inside.Value().FinalPath(finalPath),
                  "final path resolves from the open handle");
            CHECK(libRoot.ContainsResolvedPath(finalPath),
                  "resolved final path passes the root boundary");
            uint64_t size = 0;
            CHECK(inside.Value().Size(size) && size == 0,
                  "empty fixture file reports size 0");

            kessoku::core::FileHandle moved = std::move(inside.Value());
            CHECK(moved.IsValid() && !inside.Value().IsValid(),
                  "FileHandle move transfers ownership exactly once");
        }

        auto missing = kessoku::core::FileHandle::OpenContained(
            libRoot, root + L"\\missing.flac");
        CHECK(missing.IsErr(), "OpenContained fails closed on missing files");
    }

    // (b3) A resolved path is checked without reopening: the \\?\ form from
    // GetFinalPathNameByHandleW is normalized, and a sibling whose name has
    // the root as a string prefix is still outside the boundary.
    {
        const std::wstring canonicalRoot =
            std::filesystem::weakly_canonical(root).wstring();
        const std::wstring canonicalRootFile =
            std::filesystem::weakly_canonical(rootFile).wstring();
        CHECK(libRoot.ContainsResolvedPath(canonicalRootFile),
              "resolved path inside root is accepted directly");
        CHECK(libRoot.ContainsResolvedPath(L"\\\\?\\" + canonicalRootFile),
              "extended-length resolved path is normalized and accepted");
        CHECK(libRoot.ContainsResolvedPath(canonicalRoot),
              "resolved path equal to the root is accepted");
        CHECK(!libRoot.ContainsResolvedPath(canonicalRoot + L"Other\\file.flac"),
              "resolved sibling with the root as a string prefix is rejected");
        CHECK(!libRoot.ContainsResolvedPath(canonicalRoot + L"x\\file.flac"),
              "resolved path sharing the root name prefix is rejected");
        CHECK(!libRoot.ContainsResolvedPath(L""),
              "empty resolved path is rejected");
    }

    // (c) A ..-traversal path resolving outside the root -> false
    std::wstring outsideTraversal = root + L"\\..\\other_dir\\file.txt";
    CHECK(!libRoot.Contains(outsideTraversal), "..-traversal outside root");

    // (d) An absolute path on the same drive, outside the root -> false
    std::wstring siblingDir = tempDir + L"\\kessoku_sibling_dir";
    if (CreateDirectoryW(siblingDir.c_str(), nullptr) ||
        GetLastError() == ERROR_ALREADY_EXISTS) {
        std::wstring siblingFile = siblingDir + L"\\file.flac";
        CreateFileInDir(siblingDir, L"file.flac");
        CHECK(!libRoot.Contains(siblingFile),
              "absolute path on same drive, outside root");

        // The same containment rule applies to a handle opened for reading:
        // a valid file on the same drive but outside the root is rejected
        // with InvalidPath, not parsed.
        auto outsideHandle =
            kessoku::core::FileHandle::OpenContained(libRoot, siblingFile);
        Check(outsideHandle.IsErr() &&
                  outsideHandle.GetError().code ==
                      kessoku::core::ErrorCode::InvalidPath,
              "OpenContained rejects a file outside root", __func__,
              __LINE__);
        RemoveDirectoryW(siblingDir.c_str());
    } else {
        ReportSkip("SKIP: same-drive sibling test (could not create directory)\n");
    }

    // (e) A different-drive-letter-form path that does not exist on this
    // machine -> false via the not-found early return. NOTE: this does NOT
    // reach the drive-letter prefix comparison in Contains(): only C: exists
    // here (verified), so no existing file on another drive can be produced
    // deterministically with plain Win32 calls (a subst-mapped drive resolves
    // through to the underlying C: path in GetFinalPathNameByHandleW before
    // comparison — verified empirically — and mounting a real second volume
    // needs elevation). Named honestly instead of claiming drive-specific
    // logic ran; passes for the same reason as (k).
    std::wstring otherDriveRoot;
    if (StringStartsWith(root, L"C:\\")) {
        otherDriveRoot = L"D:\\Windows\\System32\\cmd.exe";
    } else {
        otherDriveRoot = L"C:\\Windows\\System32\\cmd.exe";
    }
    CHECK(!libRoot.Contains(otherDriveRoot),
          "nonexistent path in different-drive form -> false");

    // (f) A UNC-form path with no reachable share -> false via the not-found
    // early return. NOTE: same gap as (e) — no deterministic way to produce
    // an existing UNC path with plain Win32 calls (needs a real network
    // share), so UNC-specific comparison logic is not reached. Named honestly;
    // passes for the same reason as (k), not because UNC logic ran.
    std::wstring uncPath = L"\\\\server\\share\\file.flac";
    CHECK(!libRoot.Contains(uncPath), "nonexistent UNC-form path -> false");

    // The handle-bound path must refuse a UNC spelling before CreateFileW can
    // attempt network I/O, rather than after a share lookup fails.
    auto uncHandle =
        kessoku::core::FileHandle::OpenContained(libRoot, uncPath);
    CHECK(uncHandle.IsErr() &&
              uncHandle.GetError().code ==
                  kessoku::core::ErrorCode::InvalidPath,
          "OpenContained rejects a UNC path before opening it");

    // Forward-slash spellings reach CreateFileW as a share too, so the same
    // pre-filter has to catch them.
    auto forwardUncHandle = kessoku::core::FileHandle::OpenContained(
        libRoot, L"//server/share/file.flac");
    CHECK(forwardUncHandle.IsErr() &&
              forwardUncHandle.GetError().code ==
                  kessoku::core::ErrorCode::InvalidPath,
          "OpenContained rejects a forward-slash UNC path");

    // (g) A sibling whose name has the root's name as a string prefix -> false
    std::wstring rootBasename = root.substr(root.find_last_of(L'\\') + 1);
    std::wstring siblingWithPrefix = tempDir + L"\\" +
                                     std::wstring(rootBasename) + L"Other\\file.flac";
    std::wstring siblingPrefixDir = siblingWithPrefix.substr(
        0, siblingWithPrefix.find_last_of(L'\\'));
    if (CreateDirectoryW(siblingPrefixDir.c_str(), nullptr) ||
        GetLastError() == ERROR_ALREADY_EXISTS) {
        CreateFileInDir(siblingPrefixDir, L"file.flac");
        CHECK(!libRoot.Contains(siblingWithPrefix),
              "sibling with root name as string prefix");
        RemoveDirectoryW(siblingPrefixDir.c_str());
    }

    // (h) A directory junction inside the root pointing outside -> false
    std::wstring junctionPath = root + L"\\junction_to_outside";
    std::wstring junctionTarget = tempDir + L"\\kessoku_junction_target";
    if (CreateDirectoryW(junctionTarget.c_str(), nullptr) ||
        GetLastError() == ERROR_ALREADY_EXISTS) {
        CreateFileInDir(junctionTarget, L"outside.flac");

        bool junctionOk = CreateJunction(junctionPath, junctionTarget);
        if (junctionOk) {
            std::wstring viaJunction = junctionPath + L"\\outside.flac";
            CHECK(!libRoot.Contains(viaJunction),
                  "file reached through junction pointing outside");

            // A handle must reach the same conclusion without a second path
            // resolution: OpenContained resolves this file's final path from
            // the open handle and rejects it.
            auto junctionHandle =
                kessoku::core::FileHandle::OpenContained(libRoot, viaJunction);
            Check(junctionHandle.IsErr() &&
                      junctionHandle.GetError().code ==
                          kessoku::core::ErrorCode::InvalidPath,
                  "OpenContained rejects a file reached through an outside "
                  "junction", __func__, __LINE__);
            RemoveDirectoryW(junctionPath.c_str());
        } else {
            DWORD gle = GetLastError();
            if (gle == ERROR_PRIVILEGE_NOT_HELD) {
                // mklink /J normally needs neither elevation nor Developer
                // Mode, so this only records an environment refusal.
                ReportSkip("SKIP: junction test (environment refused mklink /J)\n");
            } else {
                ReportSkip("SKIP: could not create junction\n");
            }
        }
    }

    // (i) A file symlink inside the root pointing outside -> false
    std::wstring symlinkPath = root + L"\\symlink_to_outside.flac";
    std::wstring symlinkTarget = tempDir + L"\\kessoku_symlink_target.flac";
    CreateFileInDir(tempDir, L"kessoku_symlink_target.flac");
    bool symlinkOk = CreateSymlink(symlinkPath, symlinkTarget);
    if (symlinkOk) {
        CHECK(!libRoot.Contains(symlinkPath),
              "file symlink pointing outside root");
        auto symlinkHandle =
            kessoku::core::FileHandle::OpenContained(libRoot, symlinkPath);
        Check(symlinkHandle.IsErr() &&
                  symlinkHandle.GetError().code ==
                      kessoku::core::ErrorCode::InvalidPath,
              "OpenContained rejects a file symlink pointing outside root",
              __func__, __LINE__);
        DeleteFileW(symlinkPath.c_str());
    } else {
        ReportSkip("SKIP: could not create symlink (requires Dev Mode or elevation)\n");
    }

    // (j) A path that IS inside the root but with different letter casing -> true
    std::wstring upperFile = rootFile;
    for (auto& ch : upperFile) {
        if (ch >= L'a' && ch <= L'z') {
            ch = static_cast<wchar_t>(ch - L'a' + L'A');
        }
    }
    CHECK(libRoot.Contains(upperFile),
          "path inside root with different casing");

    // (k) A candidate path that does not exist -> false
    CHECK(!libRoot.Contains(L"C:\\this\\path\\does\\not\\exist.flac"),
          "nonexistent candidate path");

    // (l) The root path itself -> true
    CHECK(libRoot.Contains(root), "root path itself");

    // (m) Create() with a non-existent path -> Err
    auto errResult = kessoku::core::LibraryRoot::Create(
        L"C:\\this\\path\\does\\not\\exist\\at\\all");
    CHECK(errResult.IsErr(), "Create() with non-existent path returns Err");

    // (n) A root selected at a volume root ("C:\") must contain its
    // descendants. Its canonical form ends with a separator, so the boundary
    // check has to accept that trailing separator as the boundary itself.
    wchar_t windowsDir[MAX_PATH]{};
    UINT windowsLen = GetWindowsDirectoryW(windowsDir, MAX_PATH);
    if (windowsLen > 0 && windowsLen < MAX_PATH) {
        std::wstring volumeRoot(windowsDir, 2); // e.g. "C:"
        volumeRoot += L'\\';

        auto volumeResult = kessoku::core::LibraryRoot::Create(volumeRoot);
        CHECK(volumeResult.IsOk(), "Create() with a volume root succeeds");
        if (volumeResult.IsOk()) {
            CHECK(volumeResult.Value().Contains(windowsDir),
                  "directory directly under a volume root");
        }
    } else {
        ReportSkip("SKIP: volume-root containment test "
               "(GetWindowsDirectoryW failed)\n");
    }

    // (o) A UNC network share is rejected before any filesystem access; the
    // app is local-only, and a share root cannot be scanned like a local
    // folder. This test needs no reachable share.
    auto uncResult = kessoku::core::LibraryRoot::Create(
        L"\\\\server\\share\\music");
    CHECK(uncResult.IsErr() &&
          uncResult.GetError().code == kessoku::core::ErrorCode::InvalidPath,
          "Create() with a UNC share returns InvalidPath");

    // (o2) The same share with forward slashes must be rejected by the
    // pre-check, not after CreateFileW attempts a network open. This is the
    // spelling a path pasted or normalized by another tool can produce.
    auto forwardUncResult = kessoku::core::LibraryRoot::Create(
        L"//server/share/music");
    CHECK(forwardUncResult.IsErr() &&
              forwardUncResult.GetError().code ==
                  kessoku::core::ErrorCode::InvalidPath,
          "Create() with a forward-slash UNC share returns InvalidPath");

    // (o3) Mixed-separator extended UNC spelling.
    auto mixedExtendedUncResult = kessoku::core::LibraryRoot::Create(
        L"//?/UNC/server/share/music");
    CHECK(mixedExtendedUncResult.IsErr() &&
              mixedExtendedUncResult.GetError().code ==
                  kessoku::core::ErrorCode::InvalidPath,
          "Create() with a forward-slash extended UNC share returns "
          "InvalidPath");

    // (p) An empty path is not a usable library root.
    auto emptyResult = kessoku::core::LibraryRoot::Create(L"");
    CHECK(emptyResult.IsErr(), "Create() with an empty path returns Err");

    // Relative paths are not a usable library root: the app needs an absolute
    // boundary that does not depend on the process working directory. "."
    // exists and is a directory, so this fails only if Create() explicitly
    // rejects relative selections.
    auto relativeResult = kessoku::core::LibraryRoot::Create(L".");
    CHECK(relativeResult.IsErr() &&
              relativeResult.GetError().code ==
                  kessoku::core::ErrorCode::InvalidPath,
          "Create() rejects the existing relative path \".\"");

    // (q) A file is not a library root. CreateFileW accepts files with
    // FILE_FLAG_BACKUP_SEMANTICS, so Create() must explicitly reject them.
    auto fileRootResult = kessoku::core::LibraryRoot::Create(rootFile);
    CHECK(fileRootResult.IsErr() &&
          fileRootResult.GetError().code ==
              kessoku::core::ErrorCode::InvalidPath,
          "Create() with a file path returns InvalidPath");

    // (r) A trailing separator and forward slashes canonicalize to the same
    // root and still contain its descendants.
    auto trailingRoot = kessoku::core::LibraryRoot::Create(root + L"\\");
    CHECK(trailingRoot.IsOk(), "Create() accepts a trailing separator");
    if (trailingRoot.IsOk()) {
        CHECK(trailingRoot.Value().Contains(rootFile),
              "trailing-separator root contains its files");
    }

    // A dot-dot component that resolves back to the selected directory must
    // canonicalize to the same root, not store a path with ".." in it.
    auto dotDotRoot = kessoku::core::LibraryRoot::Create(
        root + L"\\nested\\..");
    CHECK(dotDotRoot.IsOk(), "Create() accepts a dot-dot path to the root");
    if (dotDotRoot.IsOk()) {
        CHECK(dotDotRoot.Value().Contains(rootFile),
              "dot-dot root contains its files");
    }

    std::wstring forwardRoot = root;
    std::replace(forwardRoot.begin(), forwardRoot.end(), L'\\', L'/');
    auto forwardResult = kessoku::core::LibraryRoot::Create(forwardRoot);
    CHECK(forwardResult.IsOk(), "Create() accepts forward-slash paths");
    if (forwardResult.IsOk()) {
        CHECK(forwardResult.Value().Contains(rootFile),
              "forward-slash root contains its files");
    }

    // (s) A dot-dot path that resolves back inside the root is still inside;
    // a dot-dot path that escapes it is not.
    CHECK(libRoot.Contains(root + L"\\nested\\..\\test.flac"),
          "dot-dot traversal that stays inside root is accepted");
    CHECK(!libRoot.Contains(root + L"\\nested\\..\\..\\escape.flac"),
          "dot-dot traversal that escapes root is rejected");

    // (t) Extended-length syntax is not a normal drive path. It is rejected
    // lexically before CreateFileW can open an extended/device namespace.
    const std::wstring canonicalRootFile =
        std::filesystem::weakly_canonical(rootFile).wstring();
    CHECK(!libRoot.Contains(L"\\\\?\\" + canonicalRootFile),
          "extended-length path is rejected by the lexical prefilter");

    // (u) Unicode names must not confuse the case-insensitive prefix check.
    std::wstring unicodeDir = root + L"\\m\u00FAsica";
    if (CreateSubdir(root, L"m\u00FAsica")) {
        std::wstring unicodeFile;
        if (CreateFileInDir(unicodeDir, L"caf\u00E9.flac", &unicodeFile)) {
            CHECK(libRoot.Contains(unicodeFile),
                  "Unicode path inside root is accepted");
        } else {
            ReportSkip("SKIP: Unicode file test (could not create file)\n");
        }
    } else {
        ReportSkip("SKIP: Unicode directory test (could not create directory)\n");
    }

    // (v) A junction inside the root pointing to another directory inside
    // the root resolves inside the boundary and is accepted by Contains().
    // (The scanner deliberately does not traverse reparse points at all.)
    std::wstring insideTarget = root + L"\\inside_target";
    std::wstring insideJunction = root + L"\\inside_link";
    if (CreateSubdir(root, L"inside_target")) {
        CreateFileInDir(insideTarget, L"inside.flac");
        if (CreateJunction(insideJunction, insideTarget)) {
            CHECK(libRoot.Contains(insideJunction + L"\\inside.flac"),
                  "junction inside root pointing inside is accepted");

            // Selecting the junction as the library root must canonicalize
            // to its target, and the resulting boundary must still contain
            // files reached through the target's real path.
            auto junctionRoot =
                kessoku::core::LibraryRoot::Create(insideJunction);
            CHECK(junctionRoot.IsOk(),
                  "Create() accepts a junction to an inside directory");
            if (junctionRoot.IsOk()) {
                CHECK(junctionRoot.Value().Contains(insideTarget +
                                                    L"\\inside.flac"),
                      "junction root contains its resolved target files");
            }
            RemoveDirectoryW(insideJunction.c_str());
        } else {
            ReportSkip("SKIP: inside-root junction test (could not create)\n");
        }
    }

    // (w) Empty and relative candidates have no resolved file inside the
    // root, so they must never be accepted by the boundary check.
    CHECK(!libRoot.Contains(L""), "empty candidate path is rejected");
    CHECK(!libRoot.Contains(L"relative.flac"),
          "relative candidate path is rejected");

    // (x) Win32 accepts forward slashes; the same file must stay inside.
    std::wstring forwardFile = rootFile;
    std::replace(forwardFile.begin(), forwardFile.end(), L'\\', L'/');
    CHECK(libRoot.Contains(forwardFile),
          "forward-slash path inside root is accepted");

    // (y) A candidate that is an ancestor of the root is outside the
    // boundary, even though its resolved name is a string prefix of the root.
    CHECK(!libRoot.Contains(tempDir), "ancestor directory of root is rejected");
    CHECK(!libRoot.Contains(root + L"\\.."),
          "dot-dot parent of root is rejected");

    // (z) Directories inside the root are inside the boundary; the root with
    // a trailing separator resolves to the root itself.
    CHECK(libRoot.Contains(root + L"\\nested"),
          "directory inside root is accepted");
    CHECK(libRoot.Contains(root + L"\\"),
          "root with trailing separator is accepted");

    // (aa) An extended-length local path is not a normal drive path. The
    // admission policy rejects the namespace before opening it; callers use
    // the drive-letter form the folder picker returns.
    const std::wstring canonicalRoot =
        std::filesystem::weakly_canonical(root).wstring();
    auto extendedResult =
        kessoku::core::LibraryRoot::Create(L"\\\\?\\" + canonicalRoot);
    CHECK(extendedResult.IsErr() &&
              extendedResult.GetError().code ==
                  kessoku::core::ErrorCode::InvalidPath,
          "Create() rejects an extended-length local path");

    // (ab) Extended UNC shares are network paths and must be rejected without
    // attempting a connection.
    auto extendedUncResult = kessoku::core::LibraryRoot::Create(
        L"\\\\?\\UNC\\server\\share\\music");
    CHECK(extendedUncResult.IsErr() &&
              extendedUncResult.GetError().code ==
                  kessoku::core::ErrorCode::InvalidPath,
          "Create() with an extended UNC share returns InvalidPath");

    // (ad) Namespace classification is lexical and table-driven, so every
    // device/namespace spelling the admission policy must refuse is covered
    // without needing the object to exist.
    {
        struct NamespaceCase {
            std::wstring_view path;
            kessoku::core::PathNamespace expected;
            const char* desc;
        };
        const NamespaceCase cases[] = {
            {L"C:\\music", kessoku::core::PathNamespace::DriveAbsolute,
             "drive path"},
            {L"c:/music", kessoku::core::PathNamespace::DriveAbsolute,
             "forward-slash drive path"},
            {L"\\\\server\\share", kessoku::core::PathNamespace::Unc,
             "UNC path"},
            {L"//server/share", kessoku::core::PathNamespace::Unc,
             "forward-slash UNC path"},
            {L"\\\\?\\UNC\\server\\share", kessoku::core::PathNamespace::Unc,
             "extended UNC path"},
            {L"\\??\\UNC\\server\\share", kessoku::core::PathNamespace::Unc,
             "NT UNC path"},
            {L"\\\\?\\C:\\music", kessoku::core::PathNamespace::Extended,
             "extended drive path"},
            {L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeShadowCopy1",
             kessoku::core::PathNamespace::Extended, "GLOBALROOT path"},
            {L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\music",
             kessoku::core::PathNamespace::Extended, "volume GUID path"},
            {L"\\\\.\\C:\\music", kessoku::core::PathNamespace::Device,
             "device path"},
            {L"\\??\\C:\\music", kessoku::core::PathNamespace::Device,
             "NT device path"},
            {L"C:music", kessoku::core::PathNamespace::Relative,
             "drive-relative path"},
            {L"\\music", kessoku::core::PathNamespace::Relative,
             "rooted path without a drive"},
            {L"music", kessoku::core::PathNamespace::Relative,
             "relative path"},
            {L"", kessoku::core::PathNamespace::Relative, "empty path"},
            {L"C:\\music\\file:stream", kessoku::core::PathNamespace::Relative,
             "alternate data stream"},
        };
        for (const auto& c : cases) {
            CHECK(kessoku::core::ClassifyPathNamespace(c.path) == c.expected,
                  c.desc);
        }

        const wchar_t embeddedNul[] = L"C:\\music\0hidden";
        CHECK(kessoku::core::ClassifyPathNamespace(
                  std::wstring_view(embeddedNul, 15)) ==
                  kessoku::core::PathNamespace::Relative,
              "embedded NUL is rejected");
    }

    // (ae) Device and extended namespaces are rejected before CreateFileW.
    {
        auto globalRootResult = kessoku::core::LibraryRoot::Create(
            L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeShadowCopy1");
        CHECK(globalRootResult.IsErr() &&
                  globalRootResult.GetError().code ==
                      kessoku::core::ErrorCode::InvalidPath,
              "Create() rejects a GLOBALROOT path");

        auto deviceResult =
            kessoku::core::LibraryRoot::Create(L"\\\\.\\C:\\");
        CHECK(deviceResult.IsErr() &&
                  deviceResult.GetError().code ==
                      kessoku::core::ErrorCode::InvalidPath,
              "Create() rejects a device namespace path");

        auto ntDeviceResult =
            kessoku::core::LibraryRoot::Create(L"\\??\\C:\\");
        CHECK(ntDeviceResult.IsErr() &&
                  ntDeviceResult.GetError().code ==
                      kessoku::core::ErrorCode::InvalidPath,
              "Create() rejects an NT device namespace path");

        auto adsResult =
            kessoku::core::LibraryRoot::Create(rootFile + L":stream");
        CHECK(adsResult.IsErr() &&
                  adsResult.GetError().code ==
                      kessoku::core::ErrorCode::InvalidPath,
              "Create() rejects an alternate data stream spelling");
    }

    // (af) The drive-type lookup is injected for tests: a mapped-remote or
    // unsupported drive is rejected before any open, and a local drive still
    // reaches the open and reports the path as missing.
    {
        const auto remoteLookup = [](std::wstring_view) -> std::uint32_t {
            return DRIVE_REMOTE;
        };
        auto remoteResult = kessoku::core::LibraryRoot::Create(
            L"Q:\\kessoku_nonexistent_root_9f3c", remoteLookup);
        CHECK(remoteResult.IsErr() &&
                  remoteResult.GetError().code ==
                      kessoku::core::ErrorCode::InvalidPath,
              "Create() rejects a mapped-remote drive before opening");

        const auto cdromLookup = [](std::wstring_view) -> std::uint32_t {
            return DRIVE_CDROM;
        };
        auto cdromResult = kessoku::core::LibraryRoot::Create(
            L"Q:\\kessoku_nonexistent_root_9f3c", cdromLookup);
        CHECK(cdromResult.IsErr() &&
                  cdromResult.GetError().code ==
                      kessoku::core::ErrorCode::InvalidPath,
              "Create() rejects an unsupported drive type before opening");

        const auto fixedLookup = [](std::wstring_view) -> std::uint32_t {
            return DRIVE_FIXED;
        };
        auto missingResult = kessoku::core::LibraryRoot::Create(
            L"Q:\\kessoku_nonexistent_root_9f3c", fixedLookup);
        CHECK(missingResult.IsErr() &&
                  missingResult.GetError().code ==
                      kessoku::core::ErrorCode::NotFound,
              "a local drive passes the drive-type gate and reaches the open");
    }

    // (ag) OpenContained refuses the same pre-open namespaces and alternate
    // data streams with InvalidPath, rather than opening a device object.
    {
        auto deviceHandle = kessoku::core::FileHandle::OpenContained(
            libRoot, L"\\\\.\\C:\\");
        CHECK(deviceHandle.IsErr() &&
                  deviceHandle.GetError().code ==
                      kessoku::core::ErrorCode::InvalidPath,
              "OpenContained rejects a device namespace path");

        auto extendedHandle = kessoku::core::FileHandle::OpenContained(
            libRoot,
            L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeShadowCopy1");
        CHECK(extendedHandle.IsErr() &&
                  extendedHandle.GetError().code ==
                      kessoku::core::ErrorCode::InvalidPath,
              "OpenContained rejects a GLOBALROOT path");

        auto adsHandle = kessoku::core::FileHandle::OpenContained(
            libRoot, rootFile + L":stream");
        CHECK(adsHandle.IsErr() &&
                  adsHandle.GetError().code ==
                      kessoku::core::ErrorCode::InvalidPath,
              "OpenContained rejects an alternate data stream spelling");
    }

    // (ah) Result<T> must survive a throwing payload constructor: its
    // destructor may only destroy storage that was actually constructed. A
    // bogus Error destruction here would read uninitialized string state and
    // crash under ASan.
    {
        struct ThrowingPayload {
            ThrowingPayload() = default;
            ThrowingPayload(ThrowingPayload&&) {
                if (gThrowOnPayloadMove) {
                    throw std::runtime_error("payload move failed");
                }
            }
        };
        static_assert(
            !std::is_nothrow_move_constructible_v<
                kessoku::core::Result<ThrowingPayload>>,
            "Result must not declare its move noexcept when T's move can throw");
        static_assert(
            std::is_nothrow_move_constructible_v<kessoku::core::Result<int>>,
            "Result move stays noexcept for nothrow-movable payloads");
        static_assert(
            std::is_nothrow_move_assignable_v<kessoku::core::Result<int>>,
            "Result move assignment stays noexcept for nothrow payloads");
        static_assert(
            std::is_nothrow_move_constructible_v<kessoku::core::Status>,
            "Status move stays noexcept");

        bool threw = false;
        try {
            (void)kessoku::core::Result<ThrowingPayload>::Ok(
                ThrowingPayload{});
        } catch (const std::runtime_error&) {
            threw = true;
        }
        CHECK(threw,
              "Result::Ok propagates a throwing payload constructor");

        gThrowOnPayloadMove = false;
        auto movable =
            kessoku::core::Result<ThrowingPayload>::Ok(ThrowingPayload{});
        gThrowOnPayloadMove = true;
        bool moveThrew = false;
        try {
            auto moved = std::move(movable);
            (void)moved;
        } catch (const std::runtime_error&) {
            moveThrew = true;
        }
        gThrowOnPayloadMove = false;
        CHECK(moveThrew,
              "moving a Result propagates a throwing payload move");

        // Variant-backed storage must switch alternatives correctly on move
        // assignment too.
        auto okValue = kessoku::core::Result<int>::Ok(7);
        auto errValue = kessoku::core::Result<int>::Err(
            kessoku::core::ErrorCode::InvalidPath, "bad path");
        okValue = std::move(errValue);
        CHECK(okValue.IsErr() &&
                  okValue.GetError().code ==
                      kessoku::core::ErrorCode::InvalidPath,
              "Result move assignment replaces Ok with Err");
        auto okAgain = kessoku::core::Result<int>::Ok(9);
        okValue = std::move(okAgain);
        CHECK(okValue.IsOk() && okValue.Value() == 9,
              "Result move assignment replaces Err with Ok");
    }

    // --- Cleanup ---
    std::error_code cleanupEc;
    std::filesystem::remove_all(root, cleanupEc);
    std::filesystem::remove_all(tempDir + L"\\kessoku_junction_target",
                                cleanupEc);
    DeleteFileW((tempDir + L"\\kessoku_symlink_target.flac").c_str());

    std::wprintf(L"\n=== Results: %d failures ===\n", gFailures);
    return SuiteExitCode(gFailures);
}
