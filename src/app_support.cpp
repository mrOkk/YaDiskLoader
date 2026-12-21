#include "app_support.h"

#include <objbase.h>

#include <climits>

std::wstring WindowsError(DWORD code)
{
    wchar_t buffer[512]{};
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, buffer, static_cast<DWORD>(std::size(buffer)), nullptr);
    std::wstring message(buffer, length);
    while (!message.empty() && (message.back() == L'\r' || message.back() == L'\n')) {
        message.pop_back();
    }
    return message.empty() ? L"Код ошибки " + std::to_wstring(code) : message;
}

std::string ToUtf8(std::wstring_view value)
{
    if (value.empty()) {
        return {};
    }
    if (value.size() > INT_MAX) {
        throw AppError{L"Слишком длинная строка."};
    }
    const auto length = static_cast<int>(value.size());
    const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        value.data(), length, nullptr, 0, nullptr, nullptr);
    if (bytes == 0) {
        throw AppError{L"Недопустимая строка Unicode."};
    }
    std::string result(bytes, '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        value.data(), length, result.data(), bytes, nullptr, nullptr);
    return result;
}

std::wstring FromUtf8(std::string_view value)
{
    if (value.empty()) {
        return {};
    }
    if (value.size() > INT_MAX) {
        throw AppError{L"Слишком длинная строка."};
    }
    const auto length = static_cast<int>(value.size());
    const int characters = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), length, nullptr, 0);
    if (characters == 0) {
        throw AppError{L"Недопустимая строка UTF-8."};
    }
    std::wstring result(characters, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
        value.data(), length, result.data(), characters);
    return result;
}

std::filesystem::path ExecutableFolder()
{
    std::wstring path(32768, L'\0');
    const auto count = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (count == 0 || count == path.size()) {
        throw AppError{L"Не удалось определить папку программы."};
    }
    path.resize(count);
    return std::filesystem::path(path).parent_path();
}

TemporaryFile::TemporaryFile(const std::filesystem::path& folder)
{
    GUID id{};
    wchar_t name[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, static_cast<int>(std::size(name)))) {
        throw AppError{L"Не удалось сформировать имя временного файла."};
    }
    path_ = folder / (std::wstring(L".YandexLoader-") + name + L".tmp");
    file_ = CreateFileW(path_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file_ == INVALID_HANDLE_VALUE) {
        throw AppError{L"Не удалось записать файл в выбранную папку. " + WindowsError(GetLastError())};
    }
}

TemporaryFile::~TemporaryFile()
{
    if (file_ != INVALID_HANDLE_VALUE) {
        CloseHandle(file_);
    }
    if (!path_.empty()) {
        DeleteFileW(path_.c_str());
    }
}

void TemporaryFile::Write(const void* data, DWORD size)
{
    DWORD written = 0;
    if (!WriteFile(file_, data, size, &written, nullptr)) {
        throw AppError{L"Ошибка записи. " + WindowsError(GetLastError())};
    }
    if (written != size) {
        throw AppError{L"Не удалось полностью записать данные."};
    }
}

void TemporaryFile::Publish(const std::filesystem::path& target, bool replace)
{
    if (!FlushFileBuffers(file_)) {
        throw AppError{L"Не удалось завершить запись. " + WindowsError(GetLastError())};
    }
    CloseHandle(file_);
    file_ = INVALID_HANDLE_VALUE;

    DWORD flags = MOVEFILE_WRITE_THROUGH;
    if (replace) {
        flags |= MOVEFILE_REPLACE_EXISTING;
    }
    if (!MoveFileExW(path_.c_str(), target.c_str(), flags)) {
        const DWORD error = GetLastError();
        if (!replace && (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS)) {
            throw AppError{L"Файл с таким именем уже существует."};
        }
        throw AppError{L"Не удалось сохранить файл. " + WindowsError(error)};
    }
    path_.clear();
}
