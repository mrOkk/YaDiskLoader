#include "app_support.h"
#include "disk.h"
#include "settings.h"
#include "ui_resource.h"

#include <commctrl.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {

using Microsoft::WRL::ComPtr;

constexpr int PathId = 101;
constexpr int BrowseId = 102;
constexpr int SourceId = 103;
constexpr int AddSourceId = 104;
constexpr int RefreshId = 105;
constexpr int FileListId = 106;
constexpr int DownloadStatusId = 107;
constexpr UINT WorkReady = WM_APP + 1;
constexpr UINT_PTR DownloadProgressTimer = 1;
constexpr UINT DownloadProgressIntervalMs = 100;
constexpr wchar_t SourceHint[] = L"Выберите или добавьте источник";

enum class Job { VerifySource, ListFiles, Download };
enum class DownloadStage { Preparing, Writing, Saving };

struct WorkResult {
    Job job;
    std::uint64_t generation = 0;
    PublicFolder folder;
    std::wstring value;
    std::wstring error;
};

struct Mailbox {
    std::mutex mutex;
    HWND window = nullptr;
    std::vector<WorkResult> results;
};

std::wstring ControlText(HWND control)
{
    std::wstring text(static_cast<size_t>(GetWindowTextLengthW(control)) + 1, L'\0');
    const int count = GetWindowTextW(control, text.data(), static_cast<int>(text.size()));
    text.resize(count);
    return text;
}

std::wstring FormatFileSize(std::uint64_t bytes)
{
    constexpr const wchar_t* units[] = {L" байт", L" КБ", L" МБ", L" ГБ", L" ТБ", L" ПБ", L" ЭБ"};
    std::uint64_t unitSize = 1;
    size_t unit = 0;
    while (unit + 1 < std::size(units) && bytes / unitSize >= 1000) {
        unitSize *= 1000;
        ++unit;
    }

    auto text = std::to_wstring(bytes / unitSize);
    if (unit != 0) {
        const auto hundredths = (bytes % unitSize) / (unitSize / 100);
        if (hundredths != 0) {
            text += L',';
            text += static_cast<wchar_t>(L'0' + hundredths / 10);
            if (hundredths % 10 != 0) {
                text += static_cast<wchar_t>(L'0' + hundredths % 10);
            }
        }
    }
    text += units[unit];
    return text;
}

int DownloadPercent(std::uint64_t written, std::uint64_t total)
{
    if (total == 0) {
        return 0;
    }
    int first = 0;
    int last = 99;
    while (first < last) {
        const int middle = (first + last + 1) / 2;
        const auto percent = static_cast<std::uint64_t>(middle);
        // ceil(total * percent / 100), without overflowing a 64-bit size.
        const auto threshold = (total / 100) * percent + ((total % 100) * percent + 99) / 100;
        if (written >= threshold) {
            first = middle;
        } else {
            last = middle - 1;
        }
    }
    return first;
}

void DrawDownloadProgress(HDC dc, RECT bounds, const std::wstring& status, int percent)
{
    const COLORREF white = RGB(255, 255, 255);
    const COLORREF blue = RGB(23, 100, 188);
    const COLORREF dark = RGB(25, 31, 40);
    const int saved = SaveDC(dc);
    const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    SetDCBrushColor(dc, RGB(188, 197, 208));
    FillRect(dc, &bounds, brush);
    InflateRect(&bounds, -1, -1);
    const int fillEdge = bounds.left +
        MulDiv(bounds.right - bounds.left, std::max(0, percent), 100);
    const RECT filled{bounds.left, bounds.top, fillEdge, bounds.bottom};
    SetDCBrushColor(dc, white);
    FillRect(dc, &bounds, brush);
    SetDCBrushColor(dc, blue);
    FillRect(dc, &filled, brush);

    constexpr int horizontalPadding = 6;
    constexpr UINT textFlags = DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX;
    RECT statusRect = bounds;
    InflateRect(&statusRect, -horizontalPadding, 0);
    RECT percentRect = statusRect;
    std::wstring percentText;
    if (percent >= 0) {
        percentText = std::to_wstring(percent) + L"%";
        SIZE reserved{};
        GetTextExtentPoint32W(dc, L"100%", 4, &reserved);
        percentRect.left = std::max(percentRect.left, percentRect.right - reserved.cx);
        statusRect.right = percentRect.left - horizontalPadding;
    }
    SetBkMode(dc, TRANSPARENT);
    const auto drawText = [&](int left, int right, COLORREF color) {
        if (left >= right) {
            return;
        }
        const int clip = SaveDC(dc);
        IntersectClipRect(dc, left, bounds.top, right, bounds.bottom);
        SetTextColor(dc, color);
        if (statusRect.right > statusRect.left) {
            DrawTextW(dc, status.c_str(), -1, &statusRect, textFlags | DT_END_ELLIPSIS);
        }
        if (!percentText.empty()) {
            DrawTextW(dc, percentText.c_str(), -1, &percentRect, textFlags | DT_RIGHT);
        }
        RestoreDC(dc, clip);
    };
    drawText(bounds.left, fillEdge, white);
    drawText(fillEdge, bounds.right, dark);
    RestoreDC(dc, saved);
}

void ShowError(HWND owner, const std::wstring& message)
{
    const HANDLE errorHandle = GetStdHandle(STD_ERROR_HANDLE);
    if (errorHandle && errorHandle != INVALID_HANDLE_VALUE) {
        const auto text = ToUtf8(message) + '\n';
        DWORD written = 0;
        WriteFile(errorHandle, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    }
    MessageBoxW(owner, message.c_str(), L"YandexLoader", MB_OK | MB_ICONERROR);
}

std::wstring WindowsDownloadsFolder()
{
    PWSTR path = nullptr;
    const HRESULT result = SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_DONT_VERIFY, nullptr, &path);
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> memory(path, CoTaskMemFree);
    return SUCCEEDED(result) && memory ? std::wstring(memory.get()) : std::wstring{};
}

std::optional<std::wstring> SelectFolder(HWND owner)
{
    ComPtr<IFileOpenDialog> dialog;
    HRESULT result = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(dialog.GetAddressOf()));
    FILEOPENDIALOGOPTIONS options{};
    if (FAILED(result) || FAILED(dialog->GetOptions(&options)) ||
        FAILED(dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST))) {
        throw AppError{L"Не удалось открыть диалог выбора папки."};
    }

    result = dialog->Show(owner);
    if (result == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        return std::nullopt;
    }

    ComPtr<IShellItem> folder;
    PWSTR path = nullptr;
    if (FAILED(result) || FAILED(dialog->GetResult(folder.GetAddressOf())) ||
        FAILED(folder->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
        throw AppError{L"Не удалось прочитать путь выбранной папки."};
    }
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> memory(path, CoTaskMemFree);
    return std::wstring(memory.get());
}

class MainWindow {
public:
    HWND window = nullptr;
    bool ready = false;

    LRESULT HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);
    void ConfirmPath(const std::wstring& path);
    INT_PTR HandleSourceDialog(HWND dialog, UINT message, WPARAM wParam);
    void DownloadRow(int row);

private:
    HWND pathLabel_ = nullptr;
    HWND path_ = nullptr;
    HWND browse_ = nullptr;
    HWND sources_ = nullptr;
    HWND addSource_ = nullptr;
    HWND refresh_ = nullptr;
    HWND fileList_ = nullptr;
    HWND listStatus_ = nullptr;
    HWND downloadStatus_ = nullptr;
    HWND sourceDialog_ = nullptr;
    std::filesystem::path configFile_;
    Settings settings_;
    std::wstring defaultDownloadPath_;
    int sourceIndex_ = -1;
    std::uint64_t verifyGeneration_ = 0;
    std::uint64_t listGeneration_ = 0;
    bool listing_ = false;
    bool downloading_ = false;
    bool closing_ = false;
    int downloadPercent_ = -1;
    std::uint64_t downloadSize_ = 0;
    DownloadStage downloadStage_ = DownloadStage::Preparing;
    std::wstring downloadName_;
    std::shared_ptr<DownloadProgress> downloadProgress_;
    std::stop_source downloadStop_;
    std::vector<DiskFile> files_;
    std::shared_ptr<Mailbox> mailbox_ = std::make_shared<Mailbox>();

    HWND AddControl(DWORD exStyle, const wchar_t* type, const wchar_t* title, DWORD style, int id);
    void CreateControls();
    void Layout(int width, int height);
    const std::wstring& DownloadPath() const;
    void FillSources();
    void SelectSource(int index);
    void RefreshFiles();
    void ShowFiles();
    void ReceiveWork();
    void CompleteVerification(const WorkResult& result);
    void SetDownloadStatus(const std::wstring& status, int percent = -1);
    void RefreshDownloadProgress();
    LRESULT NotifyFileList(NMHDR* notification);

    template <typename Work>
    void RunWork(WorkResult result, Work work)
    {
        std::thread([mailbox = mailbox_, result = std::move(result), work = std::move(work)]() mutable {
            try {
                work(result);
            } catch (const AppError& error) {
                result.error = error.message;
            } catch (const std::exception&) {
                result.error = L"Не удалось выполнить операцию.";
            }
            const std::lock_guard lock(mailbox->mutex);
            if (mailbox->window) {
                mailbox->results.push_back(std::move(result));
                if (!PostMessageW(mailbox->window, WorkReady, 0, 0)) {
                    mailbox->results.pop_back();
                }
            }
        }).detach();
    }
};

INT_PTR CALLBACK SourceDialogProcedure(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
    }
    if (auto* state = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(dialog, DWLP_USER))) {
        try {
            return state->HandleSourceDialog(dialog, message, wParam);
        } catch (const std::exception&) {
            SetDlgItemTextW(dialog, IDC_SOURCE_STATUS, L"Не удалось проверить ссылку.");
            EnableWindow(GetDlgItem(dialog, IDOK), TRUE);
            return TRUE;
        }
    }
    return FALSE;
}

LRESULT CALLBACK PathProcedure(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR data)
{
    if (message == WM_KEYDOWN && wParam == VK_RETURN) {
        reinterpret_cast<MainWindow*>(data)->ConfirmPath(ControlText(control));
        return 0;
    }
    if (message == WM_CHAR && wParam == VK_RETURN) {
        return 0;
    }
    if (message == WM_GETDLGCODE && lParam) {
        const auto* key = reinterpret_cast<const MSG*>(lParam);
        if (key->wParam == VK_RETURN && (key->message == WM_KEYDOWN || key->message == WM_CHAR)) {
            return DLGC_WANTMESSAGE;
        }
    }
    if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(control, PathProcedure, subclassId);
    }
    return DefSubclassProc(control, message, wParam, lParam);
}

LRESULT CALLBACK ListProcedure(HWND control, UINT message, WPARAM wParam, LPARAM lParam,
    UINT_PTR subclassId, DWORD_PTR data)
{
    if (message == WM_GETDLGCODE && lParam) {
        const auto* key = reinterpret_cast<const MSG*>(lParam);
        if (key->wParam == VK_RETURN && (key->message == WM_KEYDOWN || key->message == WM_CHAR)) {
            return DLGC_WANTMESSAGE;
        }
    }
    if (message == WM_KEYDOWN && wParam == VK_RETURN && !(lParam & (1L << 30))) {
        reinterpret_cast<MainWindow*>(data)->DownloadRow(ListView_GetNextItem(control, -1, LVNI_SELECTED));
        return 0;
    }
    if (message == WM_CHAR && wParam == VK_RETURN) {
        return 0;
    }
    if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(control, ListProcedure, subclassId);
    }
    return DefSubclassProc(control, message, wParam, lParam);
}

HWND MainWindow::AddControl(DWORD exStyle, const wchar_t* type, const wchar_t* title,
    DWORD style, int id)
{
    const HWND control = CreateWindowExW(exStyle, type, title, WS_CHILD | WS_VISIBLE | style,
        0, 0, 0, 0, window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
        GetModuleHandleW(nullptr), nullptr);
    if (!control) {
        throw AppError{L"Не удалось создать элементы окна."};
    }
    SendMessageW(control, WM_SETFONT,
        reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);
    return control;
}

void MainWindow::CreateControls()
{
    mailbox_->window = window;
    configFile_ = ExecutableFolder() / L"config.json";
    pathLabel_ = AddControl(0, L"STATIC", L"Папка загрузки", 0, 0);
    path_ = AddControl(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, PathId);
    browse_ = AddControl(0, L"BUTTON", L"Обзор…", WS_TABSTOP | BS_PUSHBUTTON, BrowseId);
    sources_ = AddControl(0, L"COMBOBOX", L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, SourceId);
    addSource_ = AddControl(0, L"BUTTON", L"+", WS_TABSTOP | BS_PUSHBUTTON, AddSourceId);
    refresh_ = AddControl(0, L"BUTTON", L"Обновить", WS_TABSTOP | BS_PUSHBUTTON, RefreshId);
    fileList_ = AddControl(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
        WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS, FileListId);
    listStatus_ = AddControl(0, L"STATIC", L"", SS_NOPREFIX, 0);
    downloadStatus_ = AddControl(0, L"STATIC", L"", SS_OWNERDRAW, DownloadStatusId);
    ListView_SetExtendedListViewStyle(fileList_, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    const wchar_t* titles[] = {L"Название", L"Дата изменения", L"Размер", L""};
    for (int index = 0; index < static_cast<int>(std::size(titles)); ++index) {
        LVCOLUMNW column{};
        column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        column.fmt = index == 2 ? LVCFMT_RIGHT : LVCFMT_LEFT;
        column.pszText = const_cast<wchar_t*>(titles[index]);
        column.cx = 100;
        ListView_InsertColumn(fileList_, index, &column);
    }
    SendMessageW(path_, EM_SETLIMITTEXT, 32767, 0);
    if (!SetWindowSubclass(path_, PathProcedure, 1, reinterpret_cast<DWORD_PTR>(this))) {
        throw AppError{L"Не удалось подключить обработчик пути."};
    }
    if (!SetWindowSubclass(fileList_, ListProcedure, 1, reinterpret_cast<DWORD_PTR>(this))) {
        throw AppError{L"Не удалось подключить обработчик списка файлов."};
    }
    try {
        settings_ = LoadSettings(configFile_);
    } catch (const AppError& error) {
        ShowError(window, error.message);
    }
    if (settings_.downloadPath.empty()) {
        defaultDownloadPath_ = WindowsDownloadsFolder();
    }
    SetWindowTextW(path_, DownloadPath().c_str());
    FillSources();
    EnableWindow(refresh_, FALSE);
}

const std::wstring& MainWindow::DownloadPath() const
{
    return settings_.downloadPath.empty() ? defaultDownloadPath_ : settings_.downloadPath;
}

void MainWindow::Layout(int width, int height)
{
    constexpr int margin = 12;
    constexpr int rowHeight = 28;
    constexpr int browseWidth = 90;
    const int buttonX = width - margin - browseWidth;
    MoveWindow(pathLabel_, margin, 12, 160, 18, TRUE);
    MoveWindow(path_, margin, 33, std::max(0, buttonX - margin - 8), rowHeight, TRUE);
    MoveWindow(browse_, buttonX, 33, browseWidth, rowHeight, TRUE);
    MoveWindow(sources_, margin, 72, std::max(0, buttonX - margin - 48), 250, TRUE);
    MoveWindow(addSource_, buttonX - 40, 72, 32, rowHeight, TRUE);
    MoveWindow(refresh_, buttonX, 72, browseWidth, rowHeight, TRUE);
    MoveWindow(fileList_, margin, 110, std::max(0, width - 2 * margin),
        std::max(0, height - 170), TRUE);
    MoveWindow(listStatus_, margin, height - 53, std::max(0, width - 2 * margin), 18, TRUE);
    MoveWindow(downloadStatus_, margin, height - 32, std::max(0, width - 2 * margin), 24, TRUE);
    ListView_SetColumnWidth(fileList_, 0, std::max(120, width - 2 * margin - 385));
    ListView_SetColumnWidth(fileList_, 1, 165);
    ListView_SetColumnWidth(fileList_, 2, 100);
    ListView_SetColumnWidth(fileList_, 3, 98);
}

void MainWindow::FillSources()
{
    SendMessageW(sources_, CB_RESETCONTENT, 0, 0);
    SendMessageW(sources_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(SourceHint));
    for (const auto& source : settings_.sources) {
        SendMessageW(sources_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(source.name.c_str()));
    }
    SendMessageW(sources_, CB_SETCURSEL, sourceIndex_ + 1, 0);
}

void MainWindow::SelectSource(int index)
{
    sourceIndex_ = index;
    files_.clear();
    ShowFiles();
    if (index >= 0) {
        RefreshFiles();
    } else {
        ++listGeneration_;
        listing_ = false;
        EnableWindow(refresh_, FALSE);
        SetWindowTextW(listStatus_, L"");
    }
}

void MainWindow::RefreshFiles()
{
    const auto url = settings_.sources.at(sourceIndex_).url;
    listing_ = true;
    EnableWindow(refresh_, FALSE);
    SetWindowTextW(listStatus_, L"Получаем список файлов…");
    try {
        RunWork({Job::ListFiles, ++listGeneration_, {}, {}, {}}, [url](WorkResult& result) {
            result.folder = ReadPublicFolder(url);
        });
    } catch (const std::exception&) {
        listing_ = false;
        EnableWindow(refresh_, TRUE);
        SetWindowTextW(listStatus_, L"Не удалось запустить обновление списка.");
    }
}

void MainWindow::ShowFiles()
{
    SendMessageW(fileList_, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(fileList_);
    for (size_t index = 0; index < files_.size(); ++index) {
        const auto& file = files_[index];
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = static_cast<int>(index);
        item.pszText = const_cast<wchar_t*>(file.name.c_str());
        const int row = ListView_InsertItem(fileList_, &item);
        if (row < 0) {
            break;
        }
        auto date = file.modified;
        std::replace(date.begin(), date.end(), L'T', L' ');
        auto size = FormatFileSize(file.size);
        ListView_SetItemText(fileList_, row, 1, date.data());
        ListView_SetItemText(fileList_, row, 2, size.data());
        wchar_t action[] = L"Скачать";
        ListView_SetItemText(fileList_, row, 3, action);
    }
    SendMessageW(fileList_, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(fileList_, nullptr, TRUE);
}

INT_PTR MainWindow::HandleSourceDialog(HWND dialog, UINT message, WPARAM wParam)
{
    if (message == WM_INITDIALOG) {
        sourceDialog_ = dialog;
        SendDlgItemMessageW(dialog, IDC_SOURCE_URL, EM_SETLIMITTEXT, 4096, 0);
        return TRUE;
    }
    if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wParam) == IDCANCEL)) {
        ++verifyGeneration_;
        sourceDialog_ = nullptr;
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    }
    if (message == WM_COMMAND && LOWORD(wParam) == IDOK && IsWindowEnabled(GetDlgItem(dialog, IDOK))) {
        auto url = ControlText(GetDlgItem(dialog, IDC_SOURCE_URL));
        const auto first = url.find_first_not_of(L" \t\r\n");
        if (first == std::wstring::npos) {
            SetDlgItemTextW(dialog, IDC_SOURCE_STATUS, L"Вставьте публичную ссылку на папку.");
            return TRUE;
        }
        url = url.substr(first, url.find_last_not_of(L" \t\r\n") - first + 1);
        EnableWindow(GetDlgItem(dialog, IDOK), FALSE);
        EnableWindow(GetDlgItem(dialog, IDC_SOURCE_URL), FALSE);
        SetDlgItemTextW(dialog, IDC_SOURCE_STATUS, L"Проверяем ссылку…");
        try {
            RunWork({Job::VerifySource, ++verifyGeneration_, {}, std::move(url), {}},
                [](WorkResult& result) { result.folder = InspectPublicFolder(result.value); });
        } catch (const std::exception&) {
            EnableWindow(GetDlgItem(dialog, IDC_SOURCE_URL), TRUE);
            throw;
        }
        return TRUE;
    }
    return FALSE;
}

void MainWindow::CompleteVerification(const WorkResult& result)
{
    if (!sourceDialog_ || result.generation != verifyGeneration_) {
        return;
    }
    try {
        if (!result.error.empty()) {
            throw AppError{result.error};
        }
        Settings updated = settings_;
        const auto source = std::find_if(updated.sources.begin(), updated.sources.end(),
            [&result](const Source& item) { return item.url == result.value; });
        int index = static_cast<int>(source - updated.sources.begin());
        if (source == updated.sources.end()) {
            updated.sources.push_back({result.folder.name, result.value});
        } else {
            source->name = result.folder.name;
        }
        SaveSettings(configFile_, updated);
        settings_ = std::move(updated);
        EndDialog(sourceDialog_, IDOK);
        sourceDialog_ = nullptr;
        sourceIndex_ = index;
        FillSources();
        SelectSource(index);
    } catch (const AppError& error) {
        SetDlgItemTextW(sourceDialog_, IDC_SOURCE_STATUS, error.message.c_str());
        const HWND edit = GetDlgItem(sourceDialog_, IDC_SOURCE_URL);
        EnableWindow(edit, TRUE);
        EnableWindow(GetDlgItem(sourceDialog_, IDOK), TRUE);
        SetFocus(edit);
    }
}

void MainWindow::ReceiveWork()
{
    std::vector<WorkResult> results;
    {
        const std::lock_guard lock(mailbox_->mutex);
        results.swap(mailbox_->results);
    }
    for (auto& result : results) {
        if (result.job == Job::VerifySource) {
            CompleteVerification(result);
        } else if (result.job == Job::Download) {
            KillTimer(window, DownloadProgressTimer);
            downloadProgress_.reset();
            downloading_ = false;
            if (closing_) {
                DestroyWindow(window);
                return;
            }
            InvalidateRect(fileList_, nullptr, FALSE);
            const auto status = result.error.empty()
                ? L"Скачан файл «" + result.value + L"»."
                : result.error;
            SetDownloadStatus(status, result.error.empty() ? 100 : -1);
        } else if (result.generation == listGeneration_) {
            listing_ = false;
            EnableWindow(refresh_, TRUE);
            if (!result.error.empty()) {
                SetWindowTextW(listStatus_, result.error.c_str());
                continue;
            }
            files_ = std::move(result.folder.files);
            ShowFiles();
            SetWindowTextW(listStatus_, files_.empty() ? L"В этой папке нет файлов." : L"");
        }
    }
}

void MainWindow::SetDownloadStatus(const std::wstring& status, int percent)
{
    downloadPercent_ = percent;
    SetWindowTextW(downloadStatus_, status.c_str());
    InvalidateRect(downloadStatus_, nullptr, FALSE);
}

void MainWindow::RefreshDownloadProgress()
{
    if (!downloadProgress_ || closing_) {
        return;
    }
    const auto saving = downloadProgress_->saving.load(std::memory_order_acquire);
    const auto written = downloadProgress_->written.load(std::memory_order_relaxed);
    const auto percent = DownloadPercent(written, downloadSize_);
    const auto stage = saving ? DownloadStage::Saving
        : written > 0 ? DownloadStage::Writing : DownloadStage::Preparing;
    if (stage != downloadStage_) {
        downloadStage_ = stage;
        const auto* label = saving ? L"Сохраняем «" : L"Скачиваем «";
        SetDownloadStatus(label + downloadName_ + L"»…", percent);
    } else if (percent != downloadPercent_) {
        downloadPercent_ = percent;
        InvalidateRect(downloadStatus_, nullptr, FALSE);
    }
}

void MainWindow::DownloadRow(int row)
{
    if (row < 0 || static_cast<size_t>(row) >= files_.size() || sourceIndex_ < 0 || downloading_) {
        return;
    }
    const auto enteredPath = ControlText(path_);
    if (enteredPath.empty() || enteredPath != DownloadPath()) {
        SetDownloadStatus(L"Укажите папку загрузки и подтвердите путь клавишей Enter.");
        SetFocus(path_);
        return;
    }
    try {
        const auto file = files_.at(row);
        const auto url = settings_.sources.at(sourceIndex_).url;
        auto name = file.name;
        const auto status = L"Подготовка скачивания «" + name + L"»…";
        const auto progress = std::make_shared<DownloadProgress>();
        downloadStop_ = std::stop_source();
        if (!SetTimer(window, DownloadProgressTimer, DownloadProgressIntervalMs, nullptr)) {
            SetDownloadStatus(L"Не удалось запустить скачивание.");
            return;
        }
        RunWork({Job::Download, 0, {}, name, {}},
            [url, file, enteredPath, progress, stop = downloadStop_.get_token()](WorkResult&) {
                DownloadDiskFile(url, file, std::filesystem::path(enteredPath), stop, progress.get());
            });
        downloadProgress_ = progress;
        downloadSize_ = file.size;
        downloadStage_ = DownloadStage::Preparing;
        downloadName_ = std::move(name);
        downloading_ = true;
        SetDownloadStatus(status, 0);
        InvalidateRect(fileList_, nullptr, FALSE);
    } catch (const std::exception&) {
        KillTimer(window, DownloadProgressTimer);
        SetDownloadStatus(L"Не удалось запустить скачивание.");
    }
}

LRESULT MainWindow::NotifyFileList(NMHDR* notification)
{
    if (notification->code == NM_CLICK) {
        const auto* click = reinterpret_cast<const NMITEMACTIVATE*>(notification);
        if (click->iSubItem == 3) {
            DownloadRow(click->iItem);
        }
        return 0;
    }
    if (notification->code != NM_CUSTOMDRAW) {
        return 0;
    }
    const auto* draw = reinterpret_cast<const NMLVCUSTOMDRAW*>(notification);
    switch (draw->nmcd.dwDrawStage) {
    case CDDS_PREPAINT:
        return CDRF_NOTIFYITEMDRAW;
    case CDDS_ITEMPREPAINT:
        return CDRF_NOTIFYSUBITEMDRAW;
    case CDDS_ITEMPREPAINT | CDDS_SUBITEM: {
        if (draw->iSubItem != 3) {
            return CDRF_DODEFAULT;
        }
        RECT button{};
        if (!ListView_GetSubItemRect(fileList_, static_cast<int>(draw->nmcd.dwItemSpec), 3,
                LVIR_BOUNDS, &button)) {
            return CDRF_DODEFAULT;
        }
        InflateRect(&button, -4, -1);
        auto dc = draw->nmcd.hdc;
        DrawFrameControl(dc, &button, DFC_BUTTON, DFCS_BUTTONPUSH | (downloading_ ? DFCS_INACTIVE : 0));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, GetSysColor(downloading_ ? COLOR_GRAYTEXT : COLOR_BTNTEXT));
        DrawTextW(dc, L"Скачать", -1, &button, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        return CDRF_SKIPDEFAULT;
    }
    default:
        return CDRF_DODEFAULT;
    }
}

void MainWindow::ConfirmPath(const std::wstring& path)
{
    try {
        const std::filesystem::path requested(path);
        std::error_code error;
        if (!requested.is_absolute() || !std::filesystem::is_directory(requested, error)) {
            throw AppError{L"Укажите полный путь к существующей папке загрузки."};
        }
        Settings updated = settings_;
        updated.downloadPath = path;
        SaveSettings(configFile_, updated);
        settings_ = std::move(updated);
        SetWindowTextW(path_, settings_.downloadPath.c_str());
    } catch (const AppError& error) {
        ShowError(window, error.message);
    }
}

LRESULT MainWindow::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case WM_CREATE:
        CreateControls();
        ready = true;
        return 0;
    case WM_SIZE:
        if (ready) {
            Layout(LOWORD(lParam), HIWORD(lParam));
        }
        return 0;
    case WM_GETMINMAXINFO:
        reinterpret_cast<MINMAXINFO*>(lParam)->ptMinTrackSize = {520, 320};
        return 0;
    case WM_DRAWITEM: {
        const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (item.CtlType == ODT_STATIC && item.CtlID == DownloadStatusId) {
            const auto font = SendMessageW(item.hwndItem, WM_GETFONT, 0, 0);
            const auto oldFont = font ? SelectObject(item.hDC, reinterpret_cast<HFONT>(font)) : nullptr;
            DrawDownloadProgress(item.hDC, item.rcItem, ControlText(item.hwndItem), downloadPercent_);
            if (oldFont) {
                SelectObject(item.hDC, oldFont);
            }
            return TRUE;
        }
        return FALSE;
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == BrowseId && HIWORD(wParam) == BN_CLICKED) {
            if (const auto folder = SelectFolder(window)) {
                ConfirmPath(*folder);
            }
        } else if (LOWORD(wParam) == AddSourceId && HIWORD(wParam) == BN_CLICKED) {
            if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_ADD_SOURCE),
                    window, SourceDialogProcedure, reinterpret_cast<LPARAM>(this)) == -1) {
                throw AppError{L"Не удалось открыть окно добавления источника."};
            }
        } else if (LOWORD(wParam) == SourceId && HIWORD(wParam) == CBN_SELCHANGE) {
            const auto selection = SendMessageW(sources_, CB_GETCURSEL, 0, 0);
            if (selection != CB_ERR && selection - 1 != sourceIndex_) {
                SelectSource(static_cast<int>(selection - 1));
            }
        } else if (LOWORD(wParam) == RefreshId && HIWORD(wParam) == BN_CLICKED && sourceIndex_ >= 0 && !listing_) {
            RefreshFiles();
        }
        return 0;
    case WorkReady:
        ReceiveWork();
        return 0;
    case WM_TIMER:
        if (wParam == DownloadProgressTimer) {
            RefreshDownloadProgress();
            return 0;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    case WM_NOTIFY: {
        auto* notification = reinterpret_cast<NMHDR*>(lParam);
        if (notification->hwndFrom == fileList_) {
            return NotifyFileList(notification);
        }
        return 0;
    }
    case WM_CLOSE:
        if (downloading_) {
            closing_ = true;
            downloadStop_.request_stop();
            EnableWindow(window, FALSE);
            SetDownloadStatus(L"Завершаем скачивание перед закрытием…", downloadPercent_);
            return 0;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    case WM_DESTROY:
        {
            const std::lock_guard lock(mailbox_->mutex);
            mailbox_->window = nullptr;
        }
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(window, message, wParam, lParam);
    }
}

LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* state = static_cast<MainWindow*>(create->lpCreateParams);
        state->window = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
    }
    if (auto* state = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(window, GWLP_USERDATA))) {
        try {
            return state->HandleMessage(message, wParam, lParam);
        } catch (const AppError& error) {
            ShowError(window, error.message);
        } catch (const std::exception&) {
            ShowError(window, L"Не удалось выполнить операцию.");
        }
        return message == WM_CREATE ? -1 : 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

int Run(HINSTANCE instance, int showCommand)
{
    const INITCOMMONCONTROLSEX controls{sizeof(INITCOMMONCONTROLSEX), ICC_LISTVIEW_CLASSES};
    if (!InitCommonControlsEx(&controls)) {
        ShowError(nullptr, L"Не удалось загрузить элементы управления Windows. " + WindowsError(GetLastError()));
        return 1;
    }
    MainWindow state;
    constexpr wchar_t windowClassName[] = L"YandexLoaderWindow";
    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = WindowProcedure;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    windowClass.lpszClassName = windowClassName;
    if (RegisterClassW(&windowClass) == 0) {
        ShowError(nullptr, L"Не удалось зарегистрировать окно. " + WindowsError(GetLastError()));
        return 1;
    }

    const HWND window = CreateWindowExW(
        0, windowClassName, L"YandexLoader", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 760, 480,
        nullptr, nullptr, instance, &state);
    if (!window) {
        ShowError(nullptr, L"Не удалось создать окно. " + WindowsError(GetLastError()));
        return 1;
    }
    ShowWindow(window, showCommand);

    MSG message{};
    BOOL result;
    while ((result = GetMessageW(&message, nullptr, 0, 0)) > 0) {
        if (!IsDialogMessageW(window, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    return result < 0 ? 1 : static_cast<int>(message.wParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand)
{
    const HRESULT initialization = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(initialization)) {
        ShowError(nullptr, L"Не удалось запустить компоненты Windows. " + WindowsError(initialization));
        return 1;
    }
    const int result = Run(instance, showCommand);
    CoUninitialize();
    return result;
}
