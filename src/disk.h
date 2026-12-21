#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>
#include <vector>

struct DiskFile {
    std::wstring name;
    std::wstring modified;
    std::uint64_t size;
    std::wstring path;
};

struct PublicFolder {
    std::wstring name;
    std::vector<DiskFile> files;
};

struct DownloadProgress {
    std::atomic<std::uint64_t> written{0};
    std::atomic<bool> saving{false};
};

using ReadResponse = std::function<std::string(const std::wstring&)>;

PublicFolder InspectPublicFolder(const std::wstring& url);
PublicFolder ReadPublicFolder(const std::wstring& url);
PublicFolder ReadPublicFolder(const std::wstring& url, bool includeFiles, const ReadResponse& read);
void DownloadDiskFile(const std::wstring& url, const DiskFile& file,
    const std::filesystem::path& destination, std::stop_token stop, DownloadProgress* progress = nullptr);
