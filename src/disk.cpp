#include "disk.h"

#include "app_support.h"
#include <winhttp.h>
#include <json.hpp>

#include <array>
#include <cwctype>

using nlohmann::json;

namespace {

constexpr std::wstring_view ApiBase = L"https://cloud-api.yandex.net/v1/disk/public/resources";
constexpr unsigned int PageSize = 100;

struct HttpsAddress {
    std::wstring host;
    INTERNET_PORT port;
    std::wstring target;
};

HttpsAddress ParseHttps(const std::wstring& url)
{
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwSchemeLength = parts.dwHostNameLength = parts.dwUrlPathLength = MAXDWORD;
    parts.dwExtraInfoLength = parts.dwUserNameLength = parts.dwPasswordLength = MAXDWORD;
    if (url.empty() || url.find_first_of(L"\r\n\t ") != std::wstring::npos ||
        !WinHttpCrackUrl(url.c_str(), 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS ||
        parts.dwHostNameLength == 0 || parts.dwUserNameLength != 0 || parts.dwPasswordLength != 0) {
        throw AppError{L"Укажите корректную HTTPS-ссылку."};
    }
    HttpsAddress result{std::wstring(parts.lpszHostName, parts.dwHostNameLength), parts.nPort, L"/"};
    if (parts.dwUrlPathLength) {
        result.target.assign(parts.lpszUrlPath, parts.dwUrlPathLength);
    }
    if (parts.dwExtraInfoLength) {
        result.target.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    }
    if (const auto fragment = result.target.find(L'#'); fragment != std::wstring::npos) {
        result.target.resize(fragment);
    }
    return result;
}

std::wstring Encode(const std::wstring& value)
{
    constexpr wchar_t hex[] = L"0123456789ABCDEF";
    std::wstring encoded;
    for (const unsigned char byte : ToUtf8(value)) {
        if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
            (byte >= '0' && byte <= '9') || byte == '-' || byte == '_' || byte == '.' || byte == '~') {
            encoded += static_cast<wchar_t>(byte);
        } else {
            encoded += L'%';
            encoded += hex[byte >> 4];
            encoded += hex[byte & 0x0f];
        }
    }
    return encoded;
}

class HttpHandle {
public:
    explicit HttpHandle(HINTERNET handle) : handle_(handle)
    {
        if (!handle_) {
            throw AppError{L"Не удалось подключиться к Яндекс Диску. " + WindowsError(GetLastError())};
        }
    }
    ~HttpHandle() { WinHttpCloseHandle(handle_); }
    HttpHandle(const HttpHandle&) = delete;
    HttpHandle& operator=(const HttpHandle&) = delete;
    operator HINTERNET() const { return handle_; }

private:
    HINTERNET handle_;
};

class HttpGet {
public:
    explicit HttpGet(const HttpsAddress& address);
    DWORD Read(void* data, DWORD capacity);

private:
    HttpHandle session_;
    HttpHandle connection_;
    HttpHandle request_;
};

HttpGet::HttpGet(const HttpsAddress& address)
    : session_(WinHttpOpen(L"YandexLoader/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)),
      connection_(WinHttpConnect(session_, address.host.c_str(), address.port, 0)),
      request_(WinHttpOpenRequest(connection_, L"GET", address.target.c_str(), nullptr,
          WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE))
{
    if (!WinHttpSetTimeouts(request_, 15000, 15000, 15000, 30000) ||
        !WinHttpSendRequest(request_, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request_, nullptr)) {
        throw AppError{L"Ошибка сетевого запроса. " + WindowsError(GetLastError())};
    }
    DWORD status = 0;
    DWORD length = sizeof(status);
    if (!WinHttpQueryHeaders(request_, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status, &length, WINHTTP_NO_HEADER_INDEX)) {
        throw AppError{L"Не удалось прочитать ответ Яндекс Диска. " + WindowsError(GetLastError())};
    }
    switch (status) {
    case 200:
        return;
    case 400:
    case 401:
    case 403:
    case 404:
    case 410:
        throw AppError{L"Ресурс недоступен. Проверьте публичную ссылку и разрешение на скачивание "
            L"(HTTP " + std::to_wstring(status) + L")."};
    case 429:
        throw AppError{L"Яндекс Диск временно ограничил запросы. Повторите попытку позже (HTTP 429)."};
    default:
        throw AppError{L"Яндекс Диск вернул ошибку HTTP " + std::to_wstring(status) + L"."};
    }
}

DWORD HttpGet::Read(void* data, DWORD capacity)
{
    DWORD received = 0;
    if (!WinHttpReadData(request_, data, capacity, &received)) {
        throw AppError{L"Передача прервана. " + WindowsError(GetLastError())};
    }
    return received;
}

std::string GetText(const std::wstring& url)
{
    HttpGet response(ParseHttps(url));
    std::array<char, 8192> chunk{};
    std::string data;
    while (const auto received = response.Read(chunk.data(), static_cast<DWORD>(chunk.size()))) {
        if (data.size() + received > 16 * 1024 * 1024) {
            throw AppError{L"Ответ Яндекс Диска слишком большой."};
        }
        data.append(chunk.data(), received);
    }
    return data;
}

bool IsLocalFileName(const std::wstring& name)
{
    if (name.empty() || name.back() == L'.' || name.back() == L' ' ||
        name.find_first_of(L"<>:\"/\\|?*") != std::wstring::npos) {
        return false;
    }
    for (const auto character : name) {
        if (character < 32) {
            return false;
        }
    }
    auto stem = name.substr(0, name.find(L'.'));
    while (!stem.empty() && stem.back() == L' ') {
        stem.pop_back();
    }
    for (auto& character : stem) {
        character = static_cast<wchar_t>(std::towupper(character));
    }
    if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL" ||
        stem == L"CONIN$" || stem == L"CONOUT$") {
        return false;
    }
    return stem.size() != 4 || (!stem.starts_with(L"COM") && !stem.starts_with(L"LPT")) ||
        std::wstring_view(L"123456789¹²³").find(stem.back()) == std::wstring_view::npos;
}

void CheckStop(std::stop_token stop)
{
    if (stop.stop_requested()) {
        throw AppError{L"Скачивание остановлено."};
    }
}

template <typename Read>
void SaveDownload(TemporaryFile& output, const std::filesystem::path& target, std::uint64_t size,
    std::stop_token stop, DownloadProgress* progress, Read read)
{
    std::array<char, 64 * 1024> buffer{};
    std::uint64_t transferred = 0;
    while (const auto received = read(buffer.data(), static_cast<DWORD>(buffer.size()))) {
        CheckStop(stop);
        if (received > size - transferred) {
            throw AppError{L"Размер файла изменился. Обновите список и повторите скачивание."};
        }
        output.Write(buffer.data(), received);
        transferred += received;
        if (progress) {
            progress->written.store(transferred, std::memory_order_relaxed);
        }
    }
    CheckStop(stop);
    if (transferred != size) {
        throw AppError{L"Получен неполный файл. Обновите список и повторите скачивание."};
    }
    if (progress) {
        progress->saving.store(true, std::memory_order_release);
    }
    output.Publish(target, false);
}

} // namespace

PublicFolder InspectPublicFolder(const std::wstring& url)
{
    return ReadPublicFolder(url, false, GetText);
}

PublicFolder ReadPublicFolder(const std::wstring& url)
{
    return ReadPublicFolder(url, true, GetText);
}

PublicFolder ReadPublicFolder(const std::wstring& url, bool includeFiles, const ReadResponse& read)
{
    ParseHttps(url);
    const std::wstring query = std::wstring(ApiBase) + L"?public_key=" + Encode(url);
    if (!includeFiles) {
        try {
            const auto folder = json::parse(read(query + L"&fields=type,name"));
            if (folder.at("type") != "dir") {
                throw AppError{L"Ссылка должна вести на папку Яндекс Диска."};
            }
            return {FromUtf8(folder.at("name").get<std::string>()), {}};
        } catch (const json::exception&) {
            throw AppError{L"Яндекс Диск вернул некорректные сведения о папке."};
        }
    }

    PublicFolder result;
    std::uint64_t offset = 0;
    try {
        while (true) {
            const auto folder = json::parse(read(query + L"&limit=" + std::to_wstring(PageSize)
                + L"&offset=" + std::to_wstring(offset)));
            if (folder.at("type") != "dir") {
                throw AppError{L"Ссылка должна вести на папку Яндекс Диска."};
            }
            if (offset == 0) {
                result.name = FromUtf8(folder.at("name").get<std::string>());
            }
            const auto& embedded = folder.at("_embedded");
            const auto& items = embedded.at("items").get_ref<const json::array_t&>();
            for (const auto& item : items) {
                if (item.at("type") == "file") {
                    result.files.push_back({FromUtf8(item.at("name").get<std::string>()),
                        FromUtf8(item.at("modified").get<std::string>()),
                        item.at("size").get<std::uint64_t>(),
                        FromUtf8(item.at("path").get<std::string>())});
                }
            }
            offset += items.size();
            if (items.empty() || offset >= embedded.at("total").get<std::uint64_t>()) {
                return result;
            }
        }
    } catch (const json::exception&) {
        throw AppError{L"Яндекс Диск вернул некорректный список файлов."};
    }
}

void DownloadDiskFile(const std::wstring& url, const DiskFile& file,
    const std::filesystem::path& destination, std::stop_token stop, DownloadProgress* progress)
{
    CheckStop(stop);
    if (!IsLocalFileName(file.name)) {
        throw AppError{L"Название файла недопустимо для Windows."};
    }
    std::error_code error;
    if (!destination.is_absolute() || !std::filesystem::is_directory(destination, error)) {
        throw AppError{L"Укажите существующую папку загрузки."};
    }
    const auto target = destination / file.name;
    if (GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES) {
        throw AppError{L"Файл с таким именем уже существует."};
    }
    TemporaryFile output(destination);
    try {
        const auto query = std::wstring(ApiBase) + L"/download?public_key=" + Encode(url)
            + L"&path=" + Encode(file.path);
        const auto link = json::parse(GetText(query));
        CheckStop(stop);
        HttpGet content(ParseHttps(FromUtf8(link.at("href").get<std::string>())));
        SaveDownload(output, target, file.size, stop, progress,
            [&content](void* data, DWORD capacity) { return content.Read(data, capacity); });
    } catch (const json::exception&) {
        throw AppError{L"Яндекс Диск не вернул ссылку для скачивания."};
    }
}
