#include "settings.h"

#include "app_support.h"
#include <json.hpp>

#include <fstream>
#include <system_error>

using nlohmann::json;

Settings LoadSettings(const std::filesystem::path& file)
{
    std::error_code error;
    const bool exists = std::filesystem::exists(file, error);
    if (error) {
        throw AppError{L"Не удалось проверить доступ к config.json."};
    }
    if (!exists) {
        return {};
    }
    std::ifstream input(file, std::ios::binary);
    if (!input) {
        throw AppError{L"Не удалось открыть config.json."};
    }
    try {
        const auto document = json::parse(input);
        Settings result;
        result.downloadPath = FromUtf8(document.at("downloadPath").get<std::string>());
        const auto& sources = document.at("sources").get_ref<const json::array_t&>();
        for (const auto& source : sources) {
            result.sources.push_back({
                FromUtf8(source.at("name").get<std::string>()),
                FromUtf8(source.at("url").get<std::string>())
            });
        }
        return result;
    } catch (const json::exception&) {
        throw AppError{L"Не удалось прочитать настройки. Проверьте формат config.json."};
    }
}

void SaveSettings(const std::filesystem::path& file, const Settings& settings)
{
    auto sources = json::array();
    for (const auto& source : settings.sources) {
        sources.push_back({{"name", ToUtf8(source.name)}, {"url", ToUtf8(source.url)}});
    }
    const json document = {{"downloadPath", ToUtf8(settings.downloadPath)}, {"sources", sources}};
    const auto content = document.dump(2) + '\n';
    if (content.size() > MAXDWORD) {
        throw AppError{L"Размер config.json превышает допустимый размер."};
    }
    TemporaryFile output(file.parent_path());
    output.Write(content.data(), static_cast<DWORD>(content.size()));
    output.Publish(file, true);
}
