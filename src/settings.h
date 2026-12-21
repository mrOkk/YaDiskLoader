#pragma once

#include <filesystem>
#include <string>
#include <vector>

struct Source {
    std::wstring name;
    std::wstring url;
};

struct Settings {
    std::wstring downloadPath;
    std::vector<Source> sources;
};

Settings LoadSettings(const std::filesystem::path& file);
void SaveSettings(const std::filesystem::path& file, const Settings& settings);
