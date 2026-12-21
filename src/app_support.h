#pragma once

#include <windows.h>

#include <filesystem>
#include <string>
#include <string_view>

struct AppError {
    std::wstring message;
};

std::wstring WindowsError(DWORD code);
std::string ToUtf8(std::wstring_view value);
std::wstring FromUtf8(std::string_view value);
std::filesystem::path ExecutableFolder();

class TemporaryFile {
public:
    explicit TemporaryFile(const std::filesystem::path& folder);
    ~TemporaryFile();
    TemporaryFile(const TemporaryFile&) = delete;
    TemporaryFile& operator=(const TemporaryFile&) = delete;

    void Write(const void* data, DWORD size);
    void Publish(const std::filesystem::path& target, bool replace);

private:
    std::filesystem::path path_;
    HANDLE file_ = INVALID_HANDLE_VALUE;
};
