#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <atlbase.h>
#include <atlapp.h>
#include <atltypes.h>
#include <atlwin.h>
#include <atlctrls.h>
#include <atlctrlw.h>
#include <FLAC/format.h>
#include <taglib/tstring.h>
#include <kessoku/audio/player.h>
#include <kessoku/core/library_root.h>
#include <kessoku/core/utf8.h>
#include <kessoku/library/scanner.h>
#include <kessoku/library/metadata.h>

#include <shobjidl_core.h>

#include "transport_position.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(__AVX2__)
#include <intrin.h>
#endif

CAppModule _Module;

static constexpr UINT WM_SCAN_COMPLETE = WM_APP + 1;

// SetTimer ID/interval for position polling. The callback arrives as WM_TIMER
// through this window's own message queue, so every Player call it drives
// runs on the same (UI) thread that called Player::Create — the thread
// Player::AssertCallingThread() requires.
static constexpr UINT_PTR kPositionTimerId = 1;
static constexpr UINT kPositionTimerMs = 250;
static constexpr UINT_PTR kScanProgressTimerId = 2;
static constexpr UINT kScanProgressTimerMs = 100;

// Logical sizes (96 DPI); layout converts through Scale().
static constexpr int kTransportStripHeight = 84;
static constexpr int kTopBarHeight = 40;

enum ControlIds {
    IDC_PLAY_BUTTON = 101,
    IDC_SEEK_BAR = 102,
    IDC_STATUS_LABEL = 103,
    IDC_POSITION_LABEL = 104,
    IDC_FOLDER_LABEL = 105,
    IDC_CHANGE_FOLDER_BUTTON = 106,
    IDC_RESCAN_BUTTON = 107,
    IDC_CANCEL_SCAN_BUTTON = 108,
    IDC_ISSUES_BUTTON = 109,
};

struct LibraryScanCompletion {
    std::vector<std::pair<std::filesystem::path,
                          kessoku::library::TrackMetadata>> tracks;
    std::vector<kessoku::library::SkippedEntry> issues;
    bool cancelled = false;
    bool fatal = false;
    std::string fatalMessage;
};

// Owned by MainWindow for the lifetime of one scan. The worker never owns
// its completion delivery: it stores the report under completionMutex and
// posts only the generation number, so a queued message cannot leak or
// dangle after the window is gone. The jthread joins in this destructor.
struct ScanSession {
    std::uint64_t generation = 0;
    std::atomic<bool> cancel{false};
    std::atomic<std::size_t> filesFound{0};
    std::atomic<std::size_t> issuesFound{0};
    std::atomic<std::size_t> filesTotal{0};
    std::atomic<std::size_t> filesRead{0};
    std::atomic<bool> metadataPhase{false};
    std::atomic<bool> allocationFailed{false};
    std::mutex completionMutex;
    std::optional<LibraryScanCompletion> completion;
    std::jthread worker;

    ~ScanSession() {
        RequestCancel();
        // worker is destroyed before completion/cancel (reverse declaration
        // order): its destructor requests stop and joins.
    }

    void RequestCancel() noexcept {
        cancel.store(true, std::memory_order_relaxed);
        if (worker.joinable()) {
            worker.request_stop();
        }
    }

    void Join() {
        if (worker.joinable()) {
            worker.join();
        }
    }
};

namespace {

std::wstring WidenErrorMessage(const std::string& narrow) {
    std::wstring wide = kessoku::core::Utf8ToWide(narrow);
    if (wide.empty()) {
        return L"Unknown error";
    }
    return wide;
}

std::wstring FormatHResult(HRESULT hr) {
    std::array<WCHAR, 512> buffer{};
    DWORD length = ::FormatMessageW(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, static_cast<DWORD>(hr),
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), buffer.data(),
        static_cast<DWORD>(buffer.size()), nullptr);
    std::wstring text;
    if (length != 0) {
        while (length > 0 &&
               (buffer[length - 1] == L'\r' || buffer[length - 1] == L'\n' ||
                buffer[length - 1] == L' ')) {
            --length;
        }
        text.assign(buffer.data(), length);
    } else {
        text = L"Unknown error";
    }
    wchar_t code[16]{};
    swprintf_s(code, L"0x%08lX", static_cast<unsigned long>(hr));
    text += L" (";
    text += code;
    text += L")";
    return text;
}

enum class PickFolderStatus {
    Selected,
    Cancelled,
    Failed,
};

struct PickFolderResult {
    PickFolderStatus status = PickFolderStatus::Cancelled;
    std::wstring path;
    HRESULT error = S_OK;
};

PickFolderResult PickFolder(HWND owner) {
    PickFolderResult result;
    CComPtr<IFileOpenDialog> dialog;
    HRESULT hr = dialog.CoCreateInstance(CLSID_FileOpenDialog);
    if (FAILED(hr)) {
        result.status = PickFolderStatus::Failed;
        result.error = hr;
        return result;
    }

    DWORD options = 0;
    hr = dialog->GetOptions(&options);
    if (FAILED(hr)) {
        result.status = PickFolderStatus::Failed;
        result.error = hr;
        return result;
    }

    hr = dialog->SetOptions(
        options | static_cast<FILEOPENDIALOGOPTIONS>(FOS_PICKFOLDERS));
    if (FAILED(hr)) {
        result.status = PickFolderStatus::Failed;
        result.error = hr;
        return result;
    }

    hr = dialog->SetTitle(L"Select music library folder");
    if (FAILED(hr)) {
        result.status = PickFolderStatus::Failed;
        result.error = hr;
        return result;
    }

    hr = dialog->Show(owner);
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        result.status = PickFolderStatus::Cancelled;
        return result;
    }
    if (FAILED(hr)) {
        result.status = PickFolderStatus::Failed;
        result.error = hr;
        return result;
    }

    CComPtr<IShellItem> item;
    hr = dialog->GetResult(&item);
    if (FAILED(hr)) {
        result.status = PickFolderStatus::Failed;
        result.error = hr;
        return result;
    }

    PWSTR selectedPath = nullptr;
    hr = item->GetDisplayName(SIGDN_FILESYSPATH, &selectedPath);
    if (FAILED(hr) || selectedPath == nullptr) {
        if (selectedPath != nullptr) {
            ::CoTaskMemFree(selectedPath);
        }
        result.status = PickFolderStatus::Failed;
        result.error = FAILED(hr) ? hr : E_FAIL;
        return result;
    }

    result.status = PickFolderStatus::Selected;
    result.path.assign(selectedPath);
    ::CoTaskMemFree(selectedPath);
    return result;
}

void DeliverCompletion(HWND hwnd, std::uint64_t generation,
                       ScanSession& session,
                       LibraryScanCompletion completion) noexcept {
    try {
        std::lock_guard<std::mutex> lock(session.completionMutex);
        session.completion.emplace(std::move(completion));
    } catch (...) {
        session.allocationFailed.store(true, std::memory_order_release);
    }
    ::PostMessageW(hwnd, WM_SCAN_COMPLETE,
                   static_cast<WPARAM>(generation), 0);
}

void RunScanWorker(HWND hwnd, std::uint64_t generation,
                   kessoku::core::LibraryRoot root, ScanSession& session,
                   std::stop_token stop) noexcept {
    try {
        kessoku::library::ScanOptions options;
        options.cancel = &session.cancel;
        options.onProgress = [&session](std::size_t filesFound,
                                        std::size_t issues) {
            session.filesFound.store(filesFound, std::memory_order_relaxed);
            session.issuesFound.store(issues, std::memory_order_relaxed);
        };

        auto scanResult = kessoku::library::Scan(root, options);

        LibraryScanCompletion completion;
        completion.cancelled = scanResult.cancelled;
        completion.issues = std::move(scanResult.skipped);
        if (!scanResult.fatalError.empty()) {
            completion.fatal = true;
            completion.fatalMessage = std::move(scanResult.fatalError);
        }

        session.filesTotal.store(scanResult.files.size(),
                                 std::memory_order_relaxed);
        session.metadataPhase.store(true, std::memory_order_relaxed);

        if (!completion.cancelled) {
            std::sort(scanResult.files.begin(), scanResult.files.end());
            completion.tracks.reserve(scanResult.files.size());
            std::size_t readCount = 0;
            for (const auto& filePath : scanResult.files) {
                if (session.cancel.load(std::memory_order_relaxed) ||
                    stop.stop_requested()) {
                    completion.cancelled = true;
                    break;
                }
                auto metaResult =
                    kessoku::library::ReadTrackMetadata(root, filePath);
                ++readCount;
                session.filesRead.store(readCount, std::memory_order_relaxed);
                if (metaResult.IsOk()) {
                    completion.tracks.emplace_back(
                        filePath, std::move(metaResult.Value()));
                } else {
                    const auto& err = metaResult.GetError();
                    const auto kind =
                        err.code == kessoku::core::ErrorCode::FormatNotSupported
                            ? kessoku::library::ScanIssueKind::UnsupportedFormat
                            : kessoku::library::ScanIssueKind::MetadataUnreadable;
                    completion.issues.push_back(kessoku::library::SkippedEntry{
                        filePath, err.message, kind});
                    session.issuesFound.store(completion.issues.size(),
                                              std::memory_order_relaxed);
                }
            }
        }

        DeliverCompletion(hwnd, generation, session, std::move(completion));
    } catch (const std::exception& ex) {
        try {
            LibraryScanCompletion completion;
            completion.fatal = true;
            completion.fatalMessage = std::string("Scan failed: ") + ex.what();
            DeliverCompletion(hwnd, generation, session,
                              std::move(completion));
        } catch (...) {
            session.allocationFailed.store(true, std::memory_order_release);
            ::PostMessageW(hwnd, WM_SCAN_COMPLETE,
                           static_cast<WPARAM>(generation), 0);
        }
    } catch (...) {
        try {
            LibraryScanCompletion completion;
            completion.fatal = true;
            completion.fatalMessage =
                "Scan failed with an unexpected error.";
            DeliverCompletion(hwnd, generation, session,
                              std::move(completion));
        } catch (...) {
            session.allocationFailed.store(true, std::memory_order_release);
            ::PostMessageW(hwnd, WM_SCAN_COMPLETE,
                           static_cast<WPARAM>(generation), 0);
        }
    }
}

#if defined(__AVX2__)
// Release and RelWithDebInfo are compiled with /arch:AVX2 and the deployed
// dependency DLLs are built the same way, so a machine without AVX2 faults
// before the window appears. Check the CPU and the OS's YMM-state support
// up front and fail with a message instead. Debug and ASan builds do not
// define __AVX2__ and skip this check.
bool CpuSupportsAvx2() {
    int regs[4] = {};
    __cpuid(regs, 0);
    if (regs[0] < 7) {
        return false;
    }

    __cpuid(regs, 1);
    const bool osxsave = (regs[2] & (1 << 27)) != 0;
    const bool avx = (regs[2] & (1 << 28)) != 0;
    if (!osxsave || !avx) {
        return false;
    }

    // XCR0 bits 1 (SSE) and 2 (AVX): the OS saves XMM and YMM state.
    if ((_xgetbv(0) & 0x6) != 0x6) {
        return false;
    }

    __cpuidex(regs, 7, 0);
    return (regs[1] & (1 << 5)) != 0; // EBX bit 5: AVX2
}
#endif

} // namespace

class MainWindow : public CWindowImpl<MainWindow> {
public:
    BEGIN_MSG_MAP(MainWindow)
        MESSAGE_HANDLER(WM_CREATE, OnCreate)
        MESSAGE_HANDLER(WM_DESTROY, OnDestroy)
        MESSAGE_HANDLER(WM_SIZE, OnSize)
        MESSAGE_HANDLER(WM_DPICHANGED, OnDpiChanged)
        MESSAGE_HANDLER(WM_TIMER, OnTimer)
        MESSAGE_HANDLER(WM_COMMAND, OnCommand)
        MESSAGE_HANDLER(WM_NOTIFY, OnNotify)
        MESSAGE_HANDLER(WM_HSCROLL, OnHScroll)
        MESSAGE_HANDLER(WM_SCAN_COMPLETE, OnScanComplete)
    END_MSG_MAP()

    LRESULT OnCreate(UINT, WPARAM, LPARAM, BOOL&) {
        m_dpi = ::GetDpiForWindow(m_hWnd);
        if (m_dpi == 0) {
            m_dpi = 96;
        }

        RECT emptyRect = { 0, 0, 0, 0 };

        // Created in tab order: list, top-bar actions, transport.
        m_folderLabel.Create(*this, emptyRect, L"Library: (none)",
            WS_CHILD | WS_VISIBLE | SS_LEFT | SS_PATHELLIPSIS,
            0, IDC_FOLDER_LABEL);

        m_listView.Create(*this, emptyRect, nullptr,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL |
                LVS_SHOWSELALWAYS,
            WS_EX_CLIENTEDGE);
        ListView_SetExtendedListViewStyle(m_listView.m_hWnd,
                                          LVS_EX_FULLROWSELECT |
                                              LVS_EX_DOUBLEBUFFER);
        m_listView.SetWindowTextW(L"Library tracks");
        m_listView.InsertColumn(0, L"Title", LVCFMT_LEFT, 240);
        m_listView.InsertColumn(1, L"Artist", LVCFMT_LEFT, 150);
        m_listView.InsertColumn(2, L"Album", LVCFMT_LEFT, 150);
        m_listView.InsertColumn(3, L"Track#", LVCFMT_LEFT, 70);

        m_changeFolderButton.Create(*this, emptyRect, L"Change folder...",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            0, IDC_CHANGE_FOLDER_BUTTON);
        m_rescanButton.Create(*this, emptyRect, L"Rescan",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            0, IDC_RESCAN_BUTTON);
        m_cancelScanButton.Create(*this, emptyRect, L"Cancel",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            0, IDC_CANCEL_SCAN_BUTTON);
        m_issuesButton.Create(*this, emptyRect, L"Issues...",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            0, IDC_ISSUES_BUTTON);

        m_playButton.Create(*this, emptyRect, L"Play",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            0, IDC_PLAY_BUTTON);
        m_statusLabel.Create(*this, emptyRect, L"Ready",
            WS_CHILD | WS_VISIBLE | SS_LEFT | SS_ENDELLIPSIS,
            0, IDC_STATUS_LABEL);
        m_positionLabel.Create(*this, emptyRect, L"0:00",
            WS_CHILD | WS_VISIBLE | SS_RIGHT,
            0, IDC_POSITION_LABEL);
        m_seekBar.Create(*this, emptyRect, L"Playback position",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_HORZ | TBS_AUTOTICKS,
            0, IDC_SEEK_BAR);
        m_seekBar.SetWindowTextW(L"Playback position");
        m_seekBar.SetRange(0, kessoku::ui::kSeekScale);
        m_seekBar.SetLineSize(50);
        m_seekBar.SetPageSize(kessoku::ui::kSeekScale / 10);
        m_seekBar.SetPos(0);
        // No Player yet, and Seek() rejects Stopped anyway: keep the bar
        // disabled until a track is actually playing or paused.
        m_seekBar.EnableWindow(FALSE);

        // Establish an explicit tab order independent of creation/z-order:
        // list, folder actions, then transport. Moving each child to the
        // bottom in this order leaves the first control highest in Z-order,
        // which is the order IsDialogMessageW() traverses on Tab.
        const HWND tabOrder[] = {
            m_listView.m_hWnd, m_changeFolderButton.m_hWnd,
            m_rescanButton.m_hWnd, m_cancelScanButton.m_hWnd,
            m_issuesButton.m_hWnd, m_playButton.m_hWnd,
            m_seekBar.m_hWnd,
        };
        for (HWND control : tabOrder) {
            if (control != nullptr) {
                ::SetWindowPos(control, HWND_BOTTOM, 0, 0, 0, 0,
                               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
        }

        ApplyUiFont();
        UpdateColumnWidths();

        m_changeFolderButton.EnableWindow(FALSE);
        m_rescanButton.EnableWindow(FALSE);
        m_cancelScanButton.EnableWindow(FALSE);
        m_issuesButton.EnableWindow(FALSE);
        m_playButton.EnableWindow(FALSE);

        RECT clientRect{};
        GetClientRect(&clientRect);
        LayoutChildren(clientRect.right - clientRect.left,
                       clientRect.bottom - clientRect.top);

        ShowPlaceholder(L"Ready");
        return 0;
    }

    LRESULT OnSize(UINT, WPARAM, LPARAM lParam, BOOL&) {
        LayoutChildren(static_cast<int>(LOWORD(lParam)),
                       static_cast<int>(HIWORD(lParam)));
        return 0;
    }

    LRESULT OnDpiChanged(UINT, WPARAM wParam, LPARAM lParam, BOOL&) {
        const UINT newDpi = HIWORD(wParam);
        if (newDpi != 0) {
            m_dpi = newDpi;
        }
        ApplyUiFont();
        UpdateColumnWidths();

        const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
        if (suggested != nullptr) {
            SetWindowPos(nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left,
                         suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        } else {
            RECT clientRect{};
            GetClientRect(&clientRect);
            LayoutChildren(clientRect.right - clientRect.left,
                           clientRect.bottom - clientRect.top);
        }
        return 0;
    }

    LRESULT OnDestroy(UINT, WPARAM, LPARAM, BOOL&) {
        // Same thread that created any Player (the UI thread), so Stop() is
        // legal here. Release the exclusive stream and join the scan worker
        // before the process can exit.
        KillTimer(kPositionTimerId);
        KillTimer(kScanProgressTimerId);
        StopTrack();
        StopScan();
        if (m_font != nullptr) {
            ::DeleteObject(m_font);
            m_font = nullptr;
        }
        PostQuitMessage(0);
        return 0;
    }

    LRESULT OnTimer(UINT, WPARAM wParam, LPARAM, BOOL&) {
        if (wParam == kPositionTimerId) {
            PollPlayer();
        } else if (wParam == kScanProgressTimerId) {
            UpdateScanProgress();
        }
        return 0;
    }

    LRESULT OnCommand(UINT, WPARAM wParam, LPARAM, BOOL&) {
        const int controlId = LOWORD(wParam);
        const int notifyCode = HIWORD(wParam);
        if (notifyCode != BN_CLICKED) {
            return 0;
        }
        switch (controlId) {
            case IDC_PLAY_BUTTON:
                TogglePlayPause();
                break;
            case IDC_CHANGE_FOLDER_BUTTON:
                ChangeFolder();
                break;
            case IDC_RESCAN_BUTTON:
                Rescan();
                break;
            case IDC_CANCEL_SCAN_BUTTON:
                CancelActiveScan();
                break;
            case IDC_ISSUES_BUTTON:
                ShowScanIssues();
                break;
            default:
                break;
        }
        return 0;
    }

    LRESULT OnNotify(UINT, WPARAM, LPARAM lParam, BOOL&) {
        LPNMHDR header = reinterpret_cast<LPNMHDR>(lParam);
        if (header->hwndFrom != m_listView.m_hWnd) {
            return 0;
        }
        if (header->code == NM_DBLCLK) {
            PlaySelected();
            return 0;
        }
        if (header->code == LVN_KEYDOWN) {
            LPNMLVKEYDOWN keyDown = reinterpret_cast<LPNMLVKEYDOWN>(lParam);
            if (keyDown->wVKey == VK_RETURN) {
                PlaySelected();
                return 0;
            }
        }
        return 0;
    }

    LRESULT OnHScroll(UINT, WPARAM wParam, LPARAM lParam, BOOL&) {
        if (reinterpret_cast<HWND>(lParam) != m_seekBar.m_hWnd) {
            return 0;
        }
        int scrollCode = LOWORD(wParam);
        switch (scrollCode) {
        case TB_THUMBTRACK:
            // Hold programmatic updates until the drag finishes so the timer
            // doesn't fight the thumb. Only TB_THUMBTRACK carries the drag
            // position in HIWORD; every other code must use GetPos().
            m_scrubbing = true;
            SeekFromBar(static_cast<int>(HIWORD(wParam)));
            break;
        case TB_ENDTRACK:
            SeekFromBar(m_seekBar.GetPos());
            m_scrubbing = false;
            break;
        case TB_PAGEUP:
        case TB_PAGEDOWN:
        case TB_LINEUP:
        case TB_LINEDOWN:
        case TB_TOP:
        case TB_BOTTOM:
            SeekFromBar(m_seekBar.GetPos());
            break;
        default:
            break;
        }
        return 0;
    }

    LRESULT OnScanComplete(UINT, WPARAM wParam, LPARAM, BOOL&) {
        const std::uint64_t generation = static_cast<std::uint64_t>(wParam);
        if (!m_scanSession.has_value() ||
            m_scanSession->generation != generation) {
            return 0;
        }

        KillTimer(kScanProgressTimerId);
        m_scanSession->Join();

        std::optional<LibraryScanCompletion> completion;
        {
            std::lock_guard<std::mutex> lock(m_scanSession->completionMutex);
            if (m_scanSession->completion.has_value()) {
                completion.emplace(std::move(*m_scanSession->completion));
            }
        }
        const bool allocationFailed =
            m_scanSession->allocationFailed.load(std::memory_order_acquire);
        m_scanSession.reset();

        m_cancelScanButton.EnableWindow(FALSE);
        const bool hasRoot = m_libraryRoot.has_value();
        m_changeFolderButton.EnableWindow(hasRoot ? TRUE : FALSE);
        m_rescanButton.EnableWindow(hasRoot ? TRUE : FALSE);

        m_listView.DeleteAllItems();
        m_entries.clear();
        m_scanIssues.clear();
        m_scanFailed = false;
        m_scanCancelled = false;
        m_fatalMessage.clear();

        if (!completion.has_value()) {
            m_scanFailed = true;
            m_fatalMessage = allocationFailed
                                 ? "Scan failed: out of memory"
                                 : "Scan failed: no result was produced";
            ShowPlaceholder(L"Scan failed. See Issues for details.");
            m_statusLabel.SetWindowTextW(L"Scan failed.");
        } else {
            m_scanIssues = std::move(completion->issues);
            m_scanCancelled = completion->cancelled;
            m_scanFailed = completion->fatal;
            m_fatalMessage = std::move(completion->fatalMessage);

            if (m_scanCancelled) {
                ShowPlaceholder(
                    L"Scan cancelled. Press Rescan to try again.");
                m_statusLabel.SetWindowTextW(L"Scan cancelled.");
            } else if (m_scanFailed) {
                std::wstring placeholder = L"Scan failed: ";
                placeholder += WidenErrorMessage(m_fatalMessage);
                ShowPlaceholder(placeholder);
                m_statusLabel.SetWindowTextW(L"Scan failed.");
            } else if (completion->tracks.empty()) {
                if (!m_scanIssues.empty()) {
                    std::wstring placeholder =
                        L"No playable audio files found. See Issues for ";
                    placeholder += std::to_wstring(m_scanIssues.size());
                    placeholder += L" scan issue(s).";
                    ShowPlaceholder(placeholder);
                    m_statusLabel.SetWindowTextW(
                        L"No playable audio files.");
                } else {
                    ShowPlaceholder(L"No audio files found in this folder.");
                    m_statusLabel.SetWindowTextW(L"Ready");
                }
            } else {
                m_entries = std::move(completion->tracks);
                PopulateList();
                std::wstring status =
                    L"Ready - " + std::to_wstring(m_entries.size());
                status += (m_entries.size() == 1) ? L" track" : L" tracks";
                if (!m_scanIssues.empty()) {
                    status += L", " +
                              std::to_wstring(m_scanIssues.size()) +
                              L" scan issue(s)";
                }
                m_statusLabel.SetWindowTextW(status.c_str());
            }
        }

        const bool hasFatal =
            m_scanFailed && !m_fatalMessage.empty();
        const bool hasIssues = !m_scanIssues.empty() || hasFatal;
        m_issuesButton.EnableWindow(hasIssues ? TRUE : FALSE);
        std::wstring issuesText = L"Issues";
        if (hasIssues) {
            if (!m_scanIssues.empty()) {
                issuesText += L" (" +
                              std::to_wstring(m_scanIssues.size()) +
                              L")...";
            } else {
                issuesText += L" (fatal)...";
            }
        } else {
            issuesText += L"...";
        }
        m_issuesButton.SetWindowTextW(issuesText.c_str());

        UpdateTransportControls();
        UpdatePositionUI();
        return 0;
    }

    void SetLibraryRoot(kessoku::core::LibraryRoot root) {
        m_libraryRoot.emplace(std::move(root));
        UpdateFolderLabel();
        m_changeFolderButton.EnableWindow(TRUE);
        m_rescanButton.EnableWindow(TRUE);
    }

    void StartScan() {
        if (!m_libraryRoot.has_value()) {
            return;
        }

        StopTrack();
        StopScan();

        m_listView.DeleteAllItems();
        m_entries.clear();
        m_scanIssues.clear();
        m_scanFailed = false;
        m_scanCancelled = false;
        m_fatalMessage.clear();
        m_issuesButton.EnableWindow(FALSE);
        m_issuesButton.SetWindowTextW(L"Issues...");
        m_cancelScanButton.EnableWindow(TRUE);
        m_playButton.EnableWindow(FALSE);
        m_seekBar.EnableWindow(FALSE);
        m_statusLabel.SetWindowTextW(L"Scanning...");
        ShowPlaceholder(L"Scanning...");

        const std::uint64_t generation = ++m_nextScanGeneration;
        try {
            m_scanSession.emplace();
            m_scanSession->generation = generation;
            ScanSession* session = &*m_scanSession;
            kessoku::core::LibraryRoot root = *m_libraryRoot;
            session->worker = std::jthread(
                [hwnd = m_hWnd, generation, root = std::move(root),
                 session](std::stop_token stop) mutable {
                    RunScanWorker(hwnd, generation, std::move(root), *session,
                                  stop);
                });
        } catch (const std::exception&) {
            if (m_scanSession.has_value()) {
                m_scanSession.reset();
            }
            m_scanFailed = true;
            m_fatalMessage = "Scan failed: could not start scan worker";
            m_cancelScanButton.EnableWindow(FALSE);
            ShowPlaceholder(L"Scan failed. See Issues for details.");
            m_statusLabel.SetWindowTextW(L"Scan failed.");
            m_issuesButton.EnableWindow(TRUE);
            m_issuesButton.SetWindowTextW(L"Issues (fatal)...");
            UpdateTransportControls();
            return;
        }

        SetTimer(kScanProgressTimerId, kScanProgressTimerMs);
        UpdateScanProgress();
    }

private:
    int Scale(int logical) const noexcept {
        return ::MulDiv(logical, static_cast<int>(m_dpi), 96);
    }

    void ApplyUiFont() {
        NONCLIENTMETRICSW metrics{};
        metrics.cbSize = sizeof(metrics);
        if (!::SystemParametersInfoForDpi(
                SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0,
                m_dpi)) {
            if (!::SystemParametersInfoW(SPI_GETNONCLIENTMETRICS,
                                         sizeof(metrics), &metrics, 0)) {
                return;
            }
            if (m_dpi != 0 && m_dpi != 96) {
                metrics.lfMessageFont.lfHeight = ::MulDiv(
                    metrics.lfMessageFont.lfHeight,
                    static_cast<int>(m_dpi), 96);
            }
        }
        HFONT newFont = ::CreateFontIndirectW(&metrics.lfMessageFont);
        if (newFont == nullptr) {
            return;
        }
        const HWND controls[] = {
            m_folderLabel.m_hWnd, m_listView.m_hWnd,
            m_changeFolderButton.m_hWnd, m_rescanButton.m_hWnd,
            m_cancelScanButton.m_hWnd, m_issuesButton.m_hWnd,
            m_playButton.m_hWnd, m_statusLabel.m_hWnd,
            m_positionLabel.m_hWnd, m_seekBar.m_hWnd,
        };
        for (HWND control : controls) {
            if (control != nullptr) {
                ::SendMessageW(control, WM_SETFONT,
                               reinterpret_cast<WPARAM>(newFont), TRUE);
            }
        }
        if (m_font != nullptr) {
            ::DeleteObject(m_font);
        }
        m_font = newFont;
    }

    void UpdateColumnWidths() {
        if (!m_listView.IsWindow()) {
            return;
        }
        m_listView.SetColumnWidth(0, Scale(240));
        m_listView.SetColumnWidth(1, Scale(150));
        m_listView.SetColumnWidth(2, Scale(150));
        m_listView.SetColumnWidth(3, Scale(70));
    }

    void UpdateFolderLabel() {
        std::wstring text = L"Library: ";
        if (m_libraryRoot.has_value()) {
            text += m_libraryRoot->path();
        } else {
            text += L"(none)";
        }
        m_folderLabel.SetWindowTextW(text.c_str());
    }

    void LayoutChildren(int cx, int cy) {
        if (!m_listView.IsWindow()) {
            return;
        }
        const int margin = Scale(8);
        const int gap = Scale(8);
        const int topBar = Scale(kTopBarHeight);
        const int stripHeight = Scale(kTransportStripHeight);
        const int stripTop = (std::max)(topBar, cy - stripHeight);

        if (cx > 0 && cy > 0) {
            m_listView.MoveWindow(0, topBar, cx,
                                  (std::max)(0, stripTop - topBar));
        }

        const int buttonY = Scale(7);
        const int buttonHeight = Scale(26);
        int right = cx - margin;
        auto placeRight = [&](CWindow& control, int logicalWidth) {
            if (!control.IsWindow()) {
                return;
            }
            const int width = Scale(logicalWidth);
            const int left = right - width;
            control.MoveWindow(left, buttonY, width, buttonHeight);
            right = left - gap;
        };
        placeRight(m_issuesButton, 125);
        placeRight(m_cancelScanButton, 95);
        placeRight(m_rescanButton, 85);
        placeRight(m_changeFolderButton, 125);
        if (m_folderLabel.IsWindow()) {
            const int folderWidth = (std::max)(0, right - margin);
            m_folderLabel.MoveWindow(margin, Scale(9), folderWidth,
                                     Scale(22));
        }

        if (!m_playButton.IsWindow()) {
            return;
        }
        const int playWidth = Scale(88);
        const int playHeight = Scale(30);
        m_playButton.MoveWindow(margin, stripTop + Scale(10), playWidth,
                                playHeight);

        const int positionWidth = Scale(120);
        const int positionLeft = cx - margin - positionWidth;
        m_positionLabel.MoveWindow(positionLeft, stripTop + Scale(14),
                                   positionWidth, Scale(20));

        const int statusLeft = margin + playWidth + Scale(12);
        const int statusWidth =
            (std::max)(0, positionLeft - statusLeft - margin);
        m_statusLabel.MoveWindow(statusLeft, stripTop + Scale(14),
                                 statusWidth, Scale(20));

        const int seekTop = stripTop + Scale(46);
        m_seekBar.MoveWindow(margin, seekTop,
                             (std::max)(0, cx - 2 * margin), Scale(30));
    }

    void PopulateList() {
        for (size_t i = 0; i < m_entries.size(); ++i) {
            const auto& [filePath, track] = m_entries[i];
            std::wstring title = track.title;
            if (title.empty()) {
                title = filePath.stem().c_str();
            }

            int row = m_listView.InsertItem(static_cast<int>(i),
                                            title.c_str());
            if (!track.artist.empty()) {
                m_listView.SetItemText(row, 1, track.artist.c_str());
            }
            if (!track.album.empty()) {
                m_listView.SetItemText(row, 2, track.album.c_str());
            }
            if (track.trackNumber != 0) {
                m_listView.SetItemText(
                    row, 3,
                    std::to_wstring(track.trackNumber).c_str());
            }
        }
    }

    void ShowPlaceholder(const std::wstring& message) {
        m_listView.DeleteAllItems();
        m_entries.clear();
        int row = m_listView.InsertItem(0, message.c_str());
        m_listView.SetItemText(row, 1, L"");
        m_listView.SetItemText(row, 2, L"");
        m_listView.SetItemText(row, 3, L"");
        UpdateTransportControls();
    }

    void StopScan() {
        KillTimer(kScanProgressTimerId);
        if (m_scanSession.has_value()) {
            m_scanSession->RequestCancel();
            m_scanSession->Join();
            m_scanSession.reset();
        }
    }

    void CancelActiveScan() {
        if (!m_scanSession.has_value()) {
            return;
        }
        m_scanSession->RequestCancel();
        m_cancelScanButton.EnableWindow(FALSE);
        m_statusLabel.SetWindowTextW(L"Cancelling scan...");
    }

    void UpdateScanProgress() {
        if (!m_scanSession.has_value()) {
            KillTimer(kScanProgressTimerId);
            return;
        }
        const std::size_t files =
            m_scanSession->filesFound.load(std::memory_order_relaxed);
        const std::size_t issues =
            m_scanSession->issuesFound.load(std::memory_order_relaxed);
        std::wstring status;
        if (m_scanSession->metadataPhase.load(std::memory_order_relaxed)) {
            const std::size_t total =
                m_scanSession->filesTotal.load(std::memory_order_relaxed);
            const std::size_t read =
                m_scanSession->filesRead.load(std::memory_order_relaxed);
            status = L"Reading metadata " + std::to_wstring(read) + L" / " +
                     std::to_wstring(total);
        } else {
            status = L"Scanning... " + std::to_wstring(files) +
                     (files == 1 ? L" file" : L" files");
        }
        if (issues != 0) {
            status += L", " + std::to_wstring(issues) + L" issue(s)";
        }
        m_statusLabel.SetWindowTextW(status.c_str());
    }

    void ChangeFolder() {
        PickFolderResult picked = PickFolder(m_hWnd);
        if (picked.status == PickFolderStatus::Cancelled) {
            return;
        }
        if (picked.status == PickFolderStatus::Failed) {
            std::wstring message =
                L"Could not open the folder picker: " +
                FormatHResult(picked.error);
            ::MessageBoxW(m_hWnd, message.c_str(), L"Kessoku",
                          MB_OK | MB_ICONERROR);
            return;
        }
        ApplyFolder(picked.path);
    }

    void ApplyFolder(const std::wstring& folder) {
        auto rootResult = kessoku::core::LibraryRoot::Create(folder);
        if (!rootResult.IsOk()) {
            ::MessageBoxW(
                m_hWnd,
                WidenErrorMessage(rootResult.GetError().message).c_str(),
                L"Library folder error", MB_OK | MB_ICONERROR);
            m_statusLabel.SetWindowTextW(
                L"Could not use the selected folder.");
            return;
        }
        // Stop playback before the new scan replaces the list; the active
        // player holds an exclusive stream and file handle from this root.
        StopTrack();
        StopScan();
        m_libraryRoot.emplace(std::move(rootResult.Value()));
        UpdateFolderLabel();
        StartScan();
    }

    void Rescan() {
        if (!m_libraryRoot.has_value()) {
            ChangeFolder();
            return;
        }
        StartScan();
    }

    void ShowScanIssues() {
        if (m_scanIssues.empty() &&
            (!m_scanFailed || m_fatalMessage.empty())) {
            return;
        }
        std::string details;
        if (m_scanFailed && !m_fatalMessage.empty()) {
            details += "Fatal scan error: ";
            details += m_fatalMessage;
            details += "\n\n";
        }
        if (!m_scanIssues.empty()) {
            details += kessoku::library::FormatScanIssues(m_scanIssues, 30);
        } else if (m_scanFailed) {
            details += "No additional issue details were recorded.";
        }
        std::wstring title =
            L"Scan issues (" + std::to_wstring(m_scanIssues.size()) + L")";
        ::MessageBoxW(m_hWnd, WidenErrorMessage(details).c_str(),
                      title.c_str(), MB_OK | MB_ICONWARNING);
    }

    void PlaySelected() {
        int selected = m_listView.GetSelectedIndex();
        if (selected < 0) {
            m_statusLabel.SetWindowTextW(L"No track selected.");
            return;
        }
        StartTrack(static_cast<size_t>(selected));
    }

    void StartTrack(size_t index) {
        // The empty-state placeholder row has no backing entry; bounds-check
        // keeps it from ever reaching Player::Create.
        if (index >= m_entries.size()) {
            m_statusLabel.SetWindowTextW(L"No track selected.");
            return;
        }

        // Stop any active Player first: releases its exclusive stream and
        // joins its render thread before the new Create() acquires the
        // device. Everything here runs on the UI thread, the same thread
        // that created the old Player, so Stop() satisfies the
        // single-calling-thread contract.
        StopTrack();

        // Play-time containment is bound to the open file handle. Create()
        // opens the file once, resolves the final path from that handle, and
        // parses/reads from the same handle, so a junction or symlink
        // swapped in after the scan cannot redirect playback. A containment
        // failure comes back as InvalidPath and is reported like any other
        // Create() error; there is no separate check-then-open window.
        if (!m_libraryRoot.has_value()) {
            ::MessageBoxW(m_hWnd, L"The selected track cannot be played.",
                          L"Playback error", MB_OK | MB_ICONERROR);
            m_statusLabel.SetWindowTextW(L"Could not play selected track.");
            return;
        }

        auto result = kessoku::audio::Player::Create(
            *m_libraryRoot, m_entries[index].first.native());
        if (result.IsErr()) {
            const auto& err = result.GetError();
            ::MessageBoxW(m_hWnd, WidenErrorMessage(err.message).c_str(),
                          L"Playback error", MB_OK | MB_ICONERROR);
            m_statusLabel.SetWindowTextW(L"Could not play selected track.");
            return;
        }

        m_player.emplace(std::move(result.Value()));

        auto playStatus = m_player->Play();
        if (playStatus.IsErr()) {
            const auto& err = playStatus.GetError();
            ::MessageBoxW(m_hWnd, WidenErrorMessage(err.message).c_str(),
                          L"Playback error", MB_OK | MB_ICONERROR);
            (void)m_player->Stop();
            m_player.reset();
            m_statusLabel.SetWindowTextW(L"Could not play selected track.");
            UpdateTransportControls();
            return;
        }

        std::wstring status = L"Playing: ";
        status += m_entries[index].first.filename().c_str();
        m_statusLabel.SetWindowTextW(status.c_str());

        SetTimer(kPositionTimerId, kPositionTimerMs);
        UpdateTransportControls();
        UpdatePositionUI();
    }

    void TogglePlayPause() {
        if (!m_player.has_value()) {
            // Nothing to toggle: start the selected row, if any.
            PlaySelected();
            return;
        }

        auto state = m_player->GetState();
        if (state == kessoku::audio::PlaybackState::Playing) {
            auto status = m_player->Pause();
            if (status.IsErr()) {
                // Pause() can lose a race with natural end-of-stream: the
                // render thread latches Stopped under the same lock Pause()
                // takes before publishing Paused. That is a normal finish,
                // not a playback error.
                const auto postState = m_player->GetState();
                if (postState == kessoku::audio::PlaybackState::Stopped) {
                    PollPlayer();
                } else if (postState ==
                           kessoku::audio::PlaybackState::DeviceLost) {
                    OnDeviceLost();
                } else {
                    ::MessageBoxW(
                        m_hWnd,
                        WidenErrorMessage(status.GetError().message).c_str(),
                        L"Playback error", MB_OK | MB_ICONERROR);
                }
            } else {
                m_statusLabel.SetWindowTextW(L"Paused");
            }
        } else if (state == kessoku::audio::PlaybackState::Paused) {
            auto status = m_player->Resume();
            if (status.IsErr()) {
                ::MessageBoxW(
                    m_hWnd,
                    WidenErrorMessage(status.GetError().message).c_str(),
                    L"Playback error", MB_OK | MB_ICONERROR);
            } else {
                m_statusLabel.SetWindowTextW(L"Playing");
            }
        } else if (state == kessoku::audio::PlaybackState::Stopped) {
            // A source failure observed before the polling timer notices it
            // must go through the same failure-reporting path rather than
            // silently starting a fresh run. A clean end still supports the
            // quick replay-from-start path.
            if (m_player->GetStopReason() ==
                kessoku::audio::StopReason::SourceError) {
                PollPlayer();
                return;
            }
            // Replay the same track from the start. Normally PollPlayer
            // observes a natural end first and resets m_player, but the
            // button can win the race inside one 250ms tick, so handle an
            // engaged-but-Stopped Player here instead of assuming Paused.
            auto status = m_player->Play();
            if (status.IsErr()) {
                ::MessageBoxW(
                    m_hWnd,
                    WidenErrorMessage(status.GetError().message).c_str(),
                    L"Playback error", MB_OK | MB_ICONERROR);
            } else {
                m_statusLabel.SetWindowTextW(L"Playing");
                SetTimer(kPositionTimerId, kPositionTimerMs);
            }
        } else {
            OnDeviceLost();
            return;
        }
        UpdateTransportControls();
        UpdatePositionUI();
    }

    void PollPlayer() {
        if (!m_player.has_value()) {
            KillTimer(kPositionTimerId);
            return;
        }

        auto state = m_player->GetState();
        if (state == kessoku::audio::PlaybackState::DeviceLost) {
            OnDeviceLost();
            return;
        }
        if (state == kessoku::audio::PlaybackState::Stopped) {
            // Only reachable as a natural end of track or a render-thread
            // source failure: every UI-initiated Stop() goes through
            // StopTrack(), which resets m_player and kills the timer
            // synchronously. The explicit StopReason is authoritative:
            // "Finished" is shown only for CleanEndOfStream, never merely
            // because the error string happens to be empty.
            const kessoku::audio::StopReason reason =
                m_player->GetStopReason();
            const std::string streamError =
                m_player->GetLastStreamError();
            // Release the exclusive stream now rather than holding it while
            // idle, and do it before any dialog: MessageBoxW runs its own
            // message loop, so a live timer would call back in here and open
            // another dialog on every tick. StopTrack() also resets the
            // position display to the start.
            StopTrack();
            if (reason == kessoku::audio::StopReason::CleanEndOfStream) {
                m_statusLabel.SetWindowTextW(L"Finished");
            } else if (reason ==
                       kessoku::audio::StopReason::StoppedByUser) {
                m_statusLabel.SetWindowTextW(L"Stopped");
            } else if (reason == kessoku::audio::StopReason::DeviceLost) {
                m_statusLabel.SetWindowTextW(
                    L"Audio device lost - playback stopped.");
            } else {
                // SourceError (or an unset reason, fail closed): show the
                // recorded detail when present and never label it Finished.
                m_statusLabel.SetWindowTextW(L"Playback stopped.");
                const std::string detail =
                    streamError.empty()
                        ? std::string("Playback stopped due to a source "
                                      "error.")
                        : streamError;
                ::MessageBoxW(m_hWnd,
                              WidenErrorMessage(detail).c_str(),
                              L"Playback error", MB_OK | MB_ICONERROR);
            }
            return;
        }

        UpdateTransportControls();
        if (!m_scrubbing) {
            UpdatePositionUI();
        }
    }

    void OnDeviceLost() {
        // The Player already stopped itself cleanly (render thread exited,
        // state latched to DeviceLost). Release its handles, stop polling so
        // nothing keeps running unnoticed, and say so in the status line.
        // No re-enumeration/reactivation: explicitly deferred, out of scope.
        KillTimer(kPositionTimerId);
        if (m_player.has_value()) {
            (void)m_player->Stop();
            m_player.reset();
        }
        m_scrubbing = false;
        m_statusLabel.SetWindowTextW(
            L"Audio device lost - playback stopped.");
        ResetPositionUI();
        UpdateTransportControls();
    }

    void StopTrack() {
        if (m_player.has_value()) {
            (void)m_player->Stop();
            m_player.reset();
        }
        KillTimer(kPositionTimerId);
        m_scrubbing = false;
        ResetPositionUI();
        UpdateTransportControls();
    }

    void SeekFromBar(int barPos) {
        if (!m_player.has_value()) {
            return;
        }
        // Ignore seeks while Stopped instead of fighting Seek()'s Err return.
        if (m_player->GetState() == kessoku::audio::PlaybackState::Stopped) {
            return;
        }
        uint32_t total = m_player->GetTotalFrames();
        if (total == 0) {
            return;
        }
        uint32_t frame = kessoku::ui::BarToFrame(barPos, total);
        auto status = m_player->Seek(frame);
        if (status.IsErr()) {
            m_statusLabel.SetWindowTextW(L"Seek failed.");
            return;
        }
        UpdatePositionUI();
    }

    void UpdateTransportControls() {
        const bool hasPlayer = m_player.has_value();
        const bool scanning = m_scanSession.has_value();
        auto state = hasPlayer ? m_player->GetState()
                               : kessoku::audio::PlaybackState::Stopped;
        m_playButton.SetWindowTextW(
            (state == kessoku::audio::PlaybackState::Playing) ? L"Pause"
                                                             : L"Play");

        const bool canPlay =
            !scanning && (hasPlayer || !m_entries.empty());
        m_playButton.EnableWindow(canPlay ? TRUE : FALSE);

        bool seekable = !scanning && hasPlayer &&
            state != kessoku::audio::PlaybackState::Stopped &&
            state != kessoku::audio::PlaybackState::DeviceLost &&
            m_player->GetTotalFrames() != 0;
        m_seekBar.EnableWindow(seekable ? TRUE : FALSE);
    }

    void UpdatePositionUI() {
        if (!m_player.has_value()) {
            ResetPositionUI();
            return;
        }
        uint32_t position = m_player->GetPosition();
        uint32_t total = m_player->GetTotalFrames();
        uint32_t rate = m_player->GetSampleRate();
        std::wstring text =
            kessoku::ui::FormatTrackTime(position, rate) + L" / " +
            kessoku::ui::FormatTrackTime(total, rate);
        m_positionLabel.SetWindowTextW(text.c_str());
        m_seekBar.SetPos(kessoku::ui::PositionToBar(position, total));
    }

    void ResetPositionUI() {
        m_positionLabel.SetWindowTextW(L"0:00");
        if (m_seekBar.IsWindow()) {
            m_seekBar.SetPos(0);
        }
    }

    CStatic m_folderLabel;
    CListViewCtrl m_listView;
    CButton m_changeFolderButton;
    CButton m_rescanButton;
    CButton m_cancelScanButton;
    CButton m_issuesButton;
    CButton m_playButton;
    CTrackBarCtrl m_seekBar;
    CStatic m_statusLabel;
    CStatic m_positionLabel;

    // Backing store for the ListView rows, in row order (sorted by path, as
    // posted by the scan worker). A selected row resolves to
    // m_entries[row]. Paths originate from Scan() inside the library root, so
    // containment holds by construction; the index is bounds-checked at every
    // use.
    std::vector<std::pair<std::filesystem::path,
                          kessoku::library::TrackMetadata>> m_entries;

    // Zero or one Player, per the move-only contract. Created, driven
    // (Play/Pause/Resume/Seek/Stop/GetState/GetPosition/...), and destroyed
    // exclusively on this window's UI thread.
    std::optional<kessoku::audio::Player> m_player;

    // The validated library root from the successful folder pick. Repeated
    // scans reuse this same root; changing folders re-validates through
    // LibraryRoot::Create before replacing it.
    std::optional<kessoku::core::LibraryRoot> m_libraryRoot;

    // Active scan worker. Owned here and joined before destruction or a new
    // scan; completion carries only a generation number and lives in the
    // session under a mutex, so a message queued during teardown cannot own
    // or leak a heap payload.
    std::optional<ScanSession> m_scanSession;
    std::uint64_t m_nextScanGeneration = 0;

    std::vector<kessoku::library::SkippedEntry> m_scanIssues;
    bool m_scanFailed = false;
    bool m_scanCancelled = false;
    std::string m_fatalMessage;

    UINT m_dpi = 96;
    HFONT m_font = nullptr;

    // True between TB_THUMBTRACK and TB_ENDTRACK: PollPlayer skips
    // programmatic bar updates so the timer doesn't fight the drag.
    bool m_scrubbing = false;
};

namespace {

class MainMessageLoop final : public CMessageLoop {
public:
    explicit MainMessageLoop(HWND mainWindow) noexcept
        : mainWindow_(mainWindow) {
    }

    BOOL PreTranslateMessage(MSG* pMsg) override {
        if (mainWindow_ != nullptr && pMsg != nullptr &&
            pMsg->hwnd != nullptr &&
            (pMsg->hwnd == mainWindow_ ||
             ::IsChild(mainWindow_, pMsg->hwnd)) &&
            ::IsDialogMessageW(mainWindow_, pMsg)) {
            return TRUE;
        }
        return CMessageLoop::PreTranslateMessage(pMsg);
    }

private:
    HWND mainWindow_ = nullptr;
};

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int)
{
#if defined(__AVX2__)
    if (!CpuSupportsAvx2()) {
        ::MessageBoxW(nullptr,
                      L"Kessoku requires an AVX2-capable CPU with OS support "
                      L"for AVX state. This build cannot run on this machine.",
                      L"Kessoku", MB_OK | MB_ICONERROR);
        return 1;
    }
#endif

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    _Module.Init(nullptr, hInstance);
    AtlInitCommonControls(ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES |
                          ICC_STANDARD_CLASSES);

#if defined(_DEBUG)
    // Dependency bring-up probe: proves the linked FLAC/TagLib/ATL code runs,
    // not just compiles. Debug-only; release launches stay silent.
    OutputDebugStringA("Kessoku: FLAC version = ");
    OutputDebugStringA(FLAC__VERSION_STRING);
    OutputDebugStringA(FLAC__format_sample_rate_is_valid(44100) != 0 ? " (44100 valid)\n" : " (44100 invalid)\n");

    const TagLib::String tagString("taglib");
    OutputDebugStringW(tagString.toWString().c_str());
    OutputDebugStringA(": TagLib String constructed OK\n");

    OutputDebugStringA("kessoku_core: LibraryRoot type available\n");
    (void)kessoku::core::ErrorCode::Ok;
#endif

    MainWindow win;
    const UINT systemDpi = ::GetDpiForSystem();
    RECT rc = { 0, 0,
                ::MulDiv(960, static_cast<int>(systemDpi), 96),
                ::MulDiv(640, static_cast<int>(systemDpi), 96) };
    if (win.Create(nullptr, rc, L"Kessoku",
                   WS_OVERLAPPEDWINDOW | WS_VISIBLE) == nullptr) {
        _Module.Term();
        CoUninitialize();
        return 1;
    }

    int exitCode = 0;
    while (true) {
        PickFolderResult picked = PickFolder(win.m_hWnd);
        if (picked.status == PickFolderStatus::Cancelled) {
            // Startup cancel is a normal clean exit.
            if (win.IsWindow()) {
                win.DestroyWindow();
            }
            break;
        }
        if (picked.status == PickFolderStatus::Failed) {
            std::wstring message =
                L"Could not open the folder picker: " +
                FormatHResult(picked.error);
            ::MessageBoxW(win.m_hWnd, message.c_str(), L"Kessoku",
                          MB_OK | MB_ICONERROR);
            exitCode = 1;
            if (win.IsWindow()) {
                win.DestroyWindow();
            }
            break;
        }

        auto rootResult = kessoku::core::LibraryRoot::Create(picked.path);
        if (!rootResult.IsOk()) {
            ::MessageBoxW(
                win.m_hWnd,
                WidenErrorMessage(rootResult.GetError().message).c_str(),
                L"Library folder error", MB_OK | MB_ICONERROR);
            continue;
        }

        win.SetLibraryRoot(std::move(rootResult.Value()));
        win.StartScan();
        break;
    }

    if (win.IsWindow()) {
        MainMessageLoop loop(win.m_hWnd);
        _Module.AddMessageLoop(&loop);
        loop.Run();
        _Module.RemoveMessageLoop();
    }

    _Module.Term();
    CoUninitialize();
    return exitCode;
}
