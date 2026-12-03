// Background GitHub Releases auto-updater with verified download and self-replacement.
#include "app/auto_updater.h"
#include "app_version.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace sgt::host
{
namespace
{

namespace fs = std::filesystem;

constexpr const wchar_t* k_user_agent = L"SegaGTOnlineRecompilation/" SGT_VERSION_WIDE;
constexpr const wchar_t* k_default_release_api =
    L"https://api.github.com/repos/" SGT_GITHUB_REPO_WIDE L"/releases/latest";
constexpr const wchar_t* k_releases_page =
    L"https://github.com/" SGT_GITHUB_REPO_WIDE L"/releases";

std::atomic<bool> g_stop_updater{false};
std::thread g_updater_thread;

struct WinHttpHandle
{
    HINTERNET handle = nullptr;

    explicit WinHttpHandle(HINTERNET h = nullptr) : handle(h)
    {
    }

    ~WinHttpHandle()
    {
        if (handle)
        {
            WinHttpCloseHandle(handle);
        }
    }

    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
    operator HINTERNET() const
    {
        return handle;
    }
    explicit operator bool() const
    {
        return handle != nullptr;
    }
};

struct Version
{
    int major = 0;
    int minor = 0;
    int patch = 0;
    bool valid = false;
};

struct ReleaseInfo
{
    Version version;
    std::string tag;
    std::string body;
    std::string html_url;
    std::string asset_name;
    std::string asset_url;
    std::uint64_t asset_size = 0;
    std::string sha256_url;
};

std::wstring utf8_to_wide(const std::string& text)
{
    if (text.empty())
    {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0)
    {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed);
    return out;
}

std::string wide_to_utf8(const std::wstring& text)
{
    if (text.empty())
    {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
    {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed,
                        nullptr, nullptr);
    return out;
}

fs::path current_executable_path()
{
    wchar_t buffer[32768]{};
    const DWORD len = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    if (!len || len >= std::size(buffer))
    {
        return {};
    }
    return fs::path(std::wstring(buffer, len));
}

Version parse_version(const std::string& raw)
{
    Version v;
    std::size_t pos = 0;
    while (pos < raw.size() && (raw[pos] == 'v' || raw[pos] == 'V' || raw[pos] == ' '))
    {
        ++pos;
    }
    if (pos >= raw.size() || !std::isdigit(static_cast<unsigned char>(raw[pos])))
    {
        return v;
    }
    int parts[3] = {0, 0, 0};
    int count = 0;
    while (pos < raw.size() && count < 3)
    {
        if (!std::isdigit(static_cast<unsigned char>(raw[pos])))
        {
            break;
        }
        int value = 0;
        while (pos < raw.size() && std::isdigit(static_cast<unsigned char>(raw[pos])))
        {
            value = value * 10 + (raw[pos] - '0');
            ++pos;
        }
        parts[count++] = value;
        if (pos < raw.size() && raw[pos] == '.')
        {
            ++pos;
        }
        else
        {
            break;
        }
    }
    if (count >= 2)
    {
        v.major = parts[0];
        v.minor = parts[1];
        v.patch = parts[2];
        v.valid = true;
    }
    return v;
}

bool is_newer_version(const Version& remote)
{
    if (!remote.valid)
    {
        return false;
    }
    if (remote.major != SGT_VERSION_MAJOR)
    {
        return remote.major > SGT_VERSION_MAJOR;
    }
    if (remote.minor != SGT_VERSION_MINOR)
    {
        return remote.minor > SGT_VERSION_MINOR;
    }
    return remote.patch > SGT_VERSION_PATCH;
}

std::string format_version(const Version& v)
{
    if (v.patch > 0)
    {
        return std::to_string(v.major) + "." + std::to_string(v.minor) + "." + std::to_string(v.patch);
    }
    return std::to_string(v.major) + "." + std::to_string(v.minor);
}

// Minimal hardened JSON token helpers for parsing GitHub's /releases/latest response.
void skip_ws(const std::string& json, std::size_t& pos)
{
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos])))
    {
        ++pos;
    }
}

bool parse_json_string(const std::string& json, std::size_t& pos, std::string& out)
{
    skip_ws(json, pos);
    if (pos >= json.size() || json[pos] != '"')
    {
        return false;
    }
    ++pos;
    out.clear();
    while (pos < json.size())
    {
        const char ch = json[pos++];
        if (ch == '"')
        {
            return true;
        }
        if (ch == '\\' && pos < json.size())
        {
            const char esc = json[pos++];
            switch (esc)
            {
            case '"':  out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/':  out.push_back('/'); break;
            case 'b':  out.push_back('\b'); break;
            case 'f':  out.push_back('\f'); break;
            case 'n':  out.push_back('\n'); break;
            case 'r':  out.push_back('\r'); break;
            case 't':  out.push_back('\t'); break;
            case 'u':
                if (pos + 4 <= json.size())
                {
                    unsigned code = 0;
                    for (int i = 0; i < 4; ++i)
                    {
                        const char h = json[pos++];
                        code <<= 4;
                        if (h >= '0' && h <= '9') code |= unsigned(h - '0');
                        else if (h >= 'a' && h <= 'f') code |= unsigned(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') code |= unsigned(h - 'A' + 10);
                    }
                    if (code < 0x80)
                    {
                        out.push_back(static_cast<char>(code));
                    }
                    else if (code < 0x800)
                    {
                        out.push_back(static_cast<char>(0xC0 | (code >> 6)));
                        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                    }
                    else
                    {
                        out.push_back(static_cast<char>(0xE0 | (code >> 12)));
                        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                    }
                }
                break;
            default:
                out.push_back(esc);
                break;
            }
        }
        else
        {
            out.push_back(ch);
        }
    }
    return false;
}

bool skip_json_value(const std::string& json, std::size_t& pos)
{
    skip_ws(json, pos);
    if (pos >= json.size())
    {
        return false;
    }
    const char ch = json[pos];
    if (ch == '"')
    {
        std::string dummy;
        return parse_json_string(json, pos, dummy);
    }
    if (ch == '{' || ch == '[')
    {
        const char open = ch;
        const char close = (ch == '{') ? '}' : ']';
        int depth = 0;
        while (pos < json.size())
        {
            if (json[pos] == '"')
            {
                std::string dummy;
                if (!parse_json_string(json, pos, dummy))
                {
                    return false;
                }
                continue;
            }
            if (json[pos] == open)
            {
                ++depth;
            }
            else if (json[pos] == close)
            {
                if (--depth == 0)
                {
                    ++pos;
                    return true;
                }
            }
            ++pos;
        }
        return false;
    }
    while (pos < json.size() && json[pos] != ',' && json[pos] != '}' && json[pos] != ']' &&
           !std::isspace(static_cast<unsigned char>(json[pos])))
    {
        ++pos;
    }
    return true;
}

bool parse_json_uint64(const std::string& json, std::size_t& pos, std::uint64_t& out)
{
    skip_ws(json, pos);
    if (pos >= json.size() || !std::isdigit(static_cast<unsigned char>(json[pos])))
    {
        return false;
    }
    std::uint64_t value = 0;
    while (pos < json.size() && std::isdigit(static_cast<unsigned char>(json[pos])))
    {
        value = value * 10 + static_cast<std::uint64_t>(json[pos] - '0');
        ++pos;
    }
    out = value;
    return true;
}

bool ends_with_ci(const std::string& text, const std::string& suffix)
{
    if (text.size() < suffix.size())
    {
        return false;
    }
    const std::size_t offset = text.size() - suffix.size();
    for (std::size_t i = 0; i < suffix.size(); ++i)
    {
        if (std::tolower(static_cast<unsigned char>(text[offset + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i])))
        {
            return false;
        }
    }
    return true;
}

bool parse_release_json(const std::string& json, ReleaseInfo& info)
{
    std::size_t pos = 0;
    skip_ws(json, pos);
    if (pos >= json.size() || json[pos] != '{')
    {
        return false;
    }
    ++pos;
    while (pos < json.size())
    {
        skip_ws(json, pos);
        if (pos < json.size() && json[pos] == '}')
        {
            break;
        }
        std::string key;
        if (!parse_json_string(json, pos, key))
        {
            return false;
        }
        skip_ws(json, pos);
        if (pos >= json.size() || json[pos] != ':')
        {
            return false;
        }
        ++pos;
        skip_ws(json, pos);
        if (key == "tag_name")
        {
            parse_json_string(json, pos, info.tag);
        }
        else if (key == "body")
        {
            if (pos < json.size() && json[pos] == '"')
            {
                parse_json_string(json, pos, info.body);
            }
            else
            {
                skip_json_value(json, pos);
            }
        }
        else if (key == "html_url")
        {
            parse_json_string(json, pos, info.html_url);
        }
        else if (key == "assets" && pos < json.size() && json[pos] == '[')
        {
            ++pos;
            while (pos < json.size())
            {
                skip_ws(json, pos);
                if (pos < json.size() && json[pos] == ']')
                {
                    ++pos;
                    break;
                }
                if (pos >= json.size() || json[pos] != '{')
                {
                    break;
                }
                ++pos;
                std::string name;
                std::string url;
                std::uint64_t size = 0;
                while (pos < json.size())
                {
                    skip_ws(json, pos);
                    if (pos < json.size() && json[pos] == '}')
                    {
                        ++pos;
                        break;
                    }
                    std::string akey;
                    if (!parse_json_string(json, pos, akey))
                    {
                        break;
                    }
                    skip_ws(json, pos);
                    if (pos >= json.size() || json[pos] != ':')
                    {
                        break;
                    }
                    ++pos;
                    skip_ws(json, pos);
                    if (akey == "name")
                    {
                        parse_json_string(json, pos, name);
                    }
                    else if (akey == "browser_download_url")
                    {
                        parse_json_string(json, pos, url);
                    }
                    else if (akey == "size")
                    {
                        parse_json_uint64(json, pos, size);
                    }
                    else
                    {
                        skip_json_value(json, pos);
                    }
                    skip_ws(json, pos);
                    if (pos < json.size() && json[pos] == ',')
                    {
                        ++pos;
                    }
                }
                if (ends_with_ci(name, ".exe") && info.asset_url.empty())
                {
                    info.asset_name = name;
                    info.asset_url = url;
                    info.asset_size = size;
                }
                else if (ends_with_ci(name, "sha256sums.txt"))
                {
                    info.sha256_url = url;
                }
                skip_ws(json, pos);
                if (pos < json.size() && json[pos] == ',')
                {
                    ++pos;
                }
            }
        }
        else
        {
            if (!skip_json_value(json, pos))
            {
                return false;
            }
        }
        skip_ws(json, pos);
        if (pos < json.size() && json[pos] == ',')
        {
            ++pos;
        }
    }
    info.version = parse_version(info.tag);
    return info.version.valid && !info.asset_url.empty() && !info.asset_name.empty();
}

struct ParsedUrl
{
    std::wstring host;
    std::wstring path;
    INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
    bool https = true;
    bool valid = false;
};

ParsedUrl crack_url(const std::wstring& url)
{
    ParsedUrl out;
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = static_cast<DWORD>(-1);
    parts.dwUrlPathLength = static_cast<DWORD>(-1);
    parts.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &parts))
    {
        return out;
    }
    if (parts.nScheme != INTERNET_SCHEME_HTTPS && parts.nScheme != INTERNET_SCHEME_HTTP)
    {
        return out;
    }
    out.host.assign(parts.lpszHostName, parts.dwHostNameLength);
    out.path.assign(parts.lpszUrlPath, parts.dwUrlPathLength);
    if (parts.dwExtraInfoLength > 0)
    {
        out.path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    }
    if (out.path.empty())
    {
        out.path = L"/";
    }
    out.port = parts.nPort;
    out.https = (parts.nScheme == INTERNET_SCHEME_HTTPS);
    out.valid = true;
    return out;
}

bool http_get_text(const std::wstring& url, std::string& body, DWORD timeout_ms = 5000)
{
    const auto parsed = crack_url(url);
    if (!parsed.valid)
    {
        return false;
    }
    WinHttpHandle session(WinHttpOpen(k_user_agent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session)
    {
        return false;
    }
    WinHttpSetTimeouts(session, timeout_ms, timeout_ms, timeout_ms, timeout_ms);
    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(session, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));

    WinHttpHandle connection(WinHttpConnect(session, parsed.host.c_str(), parsed.port, 0));
    if (!connection)
    {
        return false;
    }
    const DWORD flags = parsed.https ? WINHTTP_FLAG_SECURE : 0;
    WinHttpHandle request(WinHttpOpenRequest(connection, L"GET", parsed.path.c_str(), nullptr,
                                             WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags));
    if (!request)
    {
        return false;
    }
    const wchar_t* headers = L"Accept: application/vnd.github+json\r\n";
    if (!WinHttpSendRequest(request, headers, static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request, nullptr))
    {
        return false;
    }
    DWORD status = 0;
    DWORD status_size = sizeof(status);
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size, WINHTTP_NO_HEADER_INDEX) ||
        status != 200)
    {
        return false;
    }
    body.clear();
    char chunk[16384];
    DWORD read = 0;
    while (!g_stop_updater.load(std::memory_order_relaxed))
    {
        if (!WinHttpReadData(request, chunk, sizeof(chunk), &read) || read == 0)
        {
            break;
        }
        body.append(chunk, read);
        if (body.size() > 2 * 1024 * 1024)
        {
            return false;
        }
    }
    return !body.empty();
}

bool compute_file_sha256_hex(const fs::path& file_path, std::string& hex_out)
{
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
    {
        return false;
    }
    struct Cleanup
    {
        BCRYPT_ALG_HANDLE a = nullptr;
        BCRYPT_HASH_HANDLE h = nullptr;
        ~Cleanup()
        {
            if (h) BCryptDestroyHash(h);
            if (a) BCryptCloseAlgorithmProvider(a, 0);
        }
    } cleanup{alg, nullptr};

    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) < 0)
    {
        return false;
    }
    cleanup.h = hash;

    std::ifstream in(file_path, std::ios::binary);
    if (!in)
    {
        return false;
    }
    std::vector<unsigned char> buffer(256 * 1024);
    while (in)
    {
        in.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        const auto got = static_cast<ULONG>(in.gcount());
        if (got > 0 && BCryptHashData(hash, buffer.data(), got, 0) < 0)
        {
            return false;
        }
    }
    unsigned char digest[32]{};
    if (BCryptFinishHash(hash, digest, sizeof(digest), 0) < 0)
    {
        return false;
    }
    static constexpr char k_hex[] = "0123456789abcdef";
    hex_out.clear();
    hex_out.reserve(64);
    for (unsigned char b : digest)
    {
        hex_out.push_back(k_hex[b >> 4]);
        hex_out.push_back(k_hex[b & 0xF]);
    }
    return true;
}

bool extract_expected_sha256(const std::string& sums_text, const std::string& filename, std::string& sha_out)
{
    std::istringstream in(sums_text);
    std::string line;
    while (std::getline(in, line))
    {
        if (line.size() < 66)
        {
            continue;
        }
        std::string candidate = line.substr(0, 64);
        bool hex_ok = true;
        for (char& ch : candidate)
        {
            if (!std::isxdigit(static_cast<unsigned char>(ch)))
            {
                hex_ok = false;
                break;
            }
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        if (!hex_ok)
        {
            continue;
        }
        if (line.find(filename) != std::string::npos)
        {
            sha_out = candidate;
            return true;
        }
    }
    return false;
}

std::wstring summarize_release_notes(const std::string& body)
{
    std::istringstream in(body);
    std::string line;
    std::vector<std::string> bullets;
    while (std::getline(in, line) && bullets.size() < 5)
    {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
        {
            line.pop_back();
        }
        std::size_t start = 0;
        while (start < line.size() && line[start] == ' ')
        {
            ++start;
        }
        if (start + 2 <= line.size() && (line[start] == '-' || line[start] == '*') && line[start + 1] == ' ')
        {
            std::string item = line.substr(start + 2);
            if (item.size() > 96)
            {
                item.resize(93);
                item += "...";
            }
            bullets.push_back(std::move(item));
        }
    }
    if (bullets.empty())
    {
        return {};
    }
    std::wstring out = L"\n\nWhat's new:\n";
    for (const auto& b : bullets)
    {
        out += L"  • ";
        out += utf8_to_wide(b);
        out += L"\n";
    }
    return out;
}

std::wstring format_megabytes(std::uint64_t bytes)
{
    wchar_t buf[64]{};
    const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
    swprintf_s(buf, L"%.1f MB", mb);
    return buf;
}

enum UpdatePromptButton : int
{
    k_btn_update_now = 2001,
    k_btn_update_later = 2002,
};

HRESULT CALLBACK prompt_callback(HWND hwnd, UINT msg, WPARAM /*wparam*/, LPARAM lparam, LONG_PTR /*ref*/)
{
    if (msg == TDN_CREATED)
    {
        SetForegroundWindow(hwnd);
        return S_OK;
    }
    if (msg == TDN_HYPERLINK_CLICKED)
    {
        const auto* url = reinterpret_cast<const wchar_t*>(lparam);
        if (url && url[0])
        {
            ShellExecuteW(hwnd, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
        }
        return S_OK;
    }
    return S_OK;
}

bool ask_user_to_update(const ReleaseInfo& release)
{
    const std::wstring remote_ver = utf8_to_wide(format_version(release.version));
    const std::wstring header = L"Update available: v" + remote_ver;
    const std::wstring notes = summarize_release_notes(release.body);
    const std::wstring content =
        L"You are running v" SGT_VERSION_WIDE L". A newer version is ready." + notes;

    std::wstring update_sub = L"Downloads v" + remote_ver;
    if (release.asset_size > 0)
    {
        update_sub += L" (" + format_megabytes(release.asset_size) + L")";
    }
    update_sub += L", updates in place, and relaunches";

    const std::wstring update_btn_text = L"Update Now\n" + update_sub;
    const std::wstring later_btn_text = L"Later\nKeep using v" SGT_VERSION_WIDE L" for now";

    const TASKDIALOG_BUTTON buttons[] = {
        {k_btn_update_now, update_btn_text.c_str()},
        {k_btn_update_later, later_btn_text.c_str()},
    };

    const std::wstring release_link = release.html_url.empty()
                                          ? std::wstring(k_releases_page)
                                          : utf8_to_wide(release.html_url);
    const std::wstring footer =
        L"<a href=\"" + release_link + L"\">View release notes on GitHub</a>";

    TASKDIALOGCONFIG config{};
    config.cbSize = sizeof(config);
    config.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ENABLE_HYPERLINKS | TDF_ALLOW_DIALOG_CANCELLATION |
                     TDF_SIZE_TO_CONTENT;
    config.pszWindowTitle = L"Sega GT Online - Update Available";
    config.pszMainIcon = TD_INFORMATION_ICON;
    config.pszMainInstruction = header.c_str();
    config.pszContent = content.c_str();
    config.cButtons = static_cast<UINT>(std::size(buttons));
    config.pButtons = buttons;
    config.nDefaultButton = k_btn_update_now;
    config.pszFooter = footer.c_str();
    config.pfCallback = prompt_callback;

    int chosen = k_btn_update_later;
    const HRESULT hr = TaskDialogIndirect(&config, &chosen, nullptr, nullptr);
    if (FAILED(hr))
    {
        const std::wstring fallback =
            L"A newer version of Sega GT Online (v" + remote_ver +
            L") is available.\n\nDownload and install it now?";
        return MessageBoxW(nullptr, fallback.c_str(), L"Sega GT Online - Update Available",
                           MB_YESNO | MB_ICONINFORMATION | MB_SETFOREGROUND) == IDYES;
    }
    return chosen == k_btn_update_now;
}

struct DownloadState
{
    ReleaseInfo release;
    fs::path temp_path;
    std::atomic<std::uint64_t> downloaded{0};
    std::atomic<std::uint64_t> total{0};
    std::atomic<bool> cancel{false};
    std::atomic<bool> done{false};
    std::atomic<bool> ok{false};
    std::wstring error;
};

void run_download_worker(DownloadState* state)
{
    const auto parsed = crack_url(utf8_to_wide(state->release.asset_url));
    if (!parsed.valid)
    {
        state->error = L"Invalid download URL.";
        state->done = true;
        return;
    }

    WinHttpHandle session(WinHttpOpen(k_user_agent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session)
    {
        state->error = L"Could not start network session.";
        state->done = true;
        return;
    }
    WinHttpSetTimeouts(session, 10000, 15000, 15000, 30000);
    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(session, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));

    WinHttpHandle connection(WinHttpConnect(session, parsed.host.c_str(), parsed.port, 0));
    if (!connection)
    {
        state->error = L"Could not connect to download server.";
        state->done = true;
        return;
    }
    const DWORD flags = parsed.https ? WINHTTP_FLAG_SECURE : 0;
    WinHttpHandle request(WinHttpOpenRequest(connection, L"GET", parsed.path.c_str(), nullptr,
                                             WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags));
    if (!request ||
        !WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request, nullptr))
    {
        state->error = L"Could not download the update from GitHub.";
        state->done = true;
        return;
    }
    DWORD status = 0;
    DWORD status_size = sizeof(status);
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size, WINHTTP_NO_HEADER_INDEX) ||
        status != 200)
    {
        state->error = L"Download server returned an error.";
        state->done = true;
        return;
    }

    std::uint64_t expected_total = state->release.asset_size;
    wchar_t len_buf[64]{};
    DWORD len_bytes = sizeof(len_buf);
    if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                            len_buf, &len_bytes, WINHTTP_NO_HEADER_INDEX))
    {
        const auto header_len = _wcstoui64(len_buf, nullptr, 10);
        if (header_len > 0)
        {
            expected_total = header_len;
        }
    }
    state->total.store(expected_total, std::memory_order_relaxed);

    std::ofstream out(state->temp_path, std::ios::binary | std::ios::trunc);
    if (!out)
    {
        state->error = L"Could not write the update file in the game folder.";
        state->done = true;
        return;
    }

    std::vector<char> buffer(128 * 1024);
    std::uint64_t received = 0;
    bool first_chunk = true;
    while (!state->cancel.load(std::memory_order_relaxed))
    {
        DWORD bytes_read = 0;
        if (!WinHttpReadData(request, buffer.data(), static_cast<DWORD>(buffer.size()), &bytes_read))
        {
            state->error = L"Connection interrupted while downloading.";
            break;
        }
        if (bytes_read == 0)
        {
            break;
        }
        if (first_chunk)
        {
            first_chunk = false;
            if (bytes_read < 2 || buffer[0] != 'M' || buffer[1] != 'Z')
            {
                state->error = L"Downloaded file is not a valid Windows executable.";
                break;
            }
        }
        out.write(buffer.data(), static_cast<std::streamsize>(bytes_read));
        if (!out)
        {
            state->error = L"Disk write failed while saving the update.";
            break;
        }
        received += bytes_read;
        state->downloaded.store(received, std::memory_order_relaxed);
    }
    out.close();

    if (state->cancel.load(std::memory_order_relaxed) || !state->error.empty())
    {
        std::error_code ec;
        fs::remove(state->temp_path, ec);
        state->done = true;
        return;
    }
    if (expected_total > 0 && received != expected_total)
    {
        std::error_code ec;
        fs::remove(state->temp_path, ec);
        state->error = L"Downloaded file size did not match the release.";
        state->done = true;
        return;
    }

    // Verify SHA-256 checksum if the release includes SHA256SUMS.txt.
    if (!state->release.sha256_url.empty())
    {
        std::string sums_text;
        std::string expected_sha;
        std::string actual_sha;
        if (http_get_text(utf8_to_wide(state->release.sha256_url), sums_text, 8000) &&
            extract_expected_sha256(sums_text, state->release.asset_name, expected_sha))
        {
            if (!compute_file_sha256_hex(state->temp_path, actual_sha) || actual_sha != expected_sha)
            {
                std::error_code ec;
                fs::remove(state->temp_path, ec);
                state->error = L"Downloaded update failed SHA-256 verification.";
                state->done = true;
                return;
            }
        }
    }

    state->ok = true;
    state->done = true;
}

HRESULT CALLBACK progress_callback(HWND hwnd, UINT msg, WPARAM wparam, LPARAM /*lparam*/, LONG_PTR ref)
{
    auto* state = reinterpret_cast<DownloadState*>(ref);
    if (!state)
    {
        return S_OK;
    }
    if (msg == TDN_CREATED)
    {
        SetForegroundWindow(hwnd);
        SendMessageW(hwnd, TDM_SET_PROGRESS_BAR_RANGE, 0, MAKELPARAM(0, 1000));
        return S_OK;
    }
    if (msg == TDN_BUTTON_CLICKED && wparam == IDCANCEL)
    {
        state->cancel = true;
        return S_OK;
    }
    if (msg == TDN_TIMER)
    {
        const auto got = state->downloaded.load(std::memory_order_relaxed);
        const auto total = state->total.load(std::memory_order_relaxed);
        if (total > 0)
        {
            const auto permille = static_cast<WPARAM>((std::min<std::uint64_t>)(1000, (got * 1000) / total));
            SendMessageW(hwnd, TDM_SET_PROGRESS_BAR_POS, permille, 0);
            const unsigned pct = static_cast<unsigned>((std::min<std::uint64_t>)(100, (got * 100) / total));
            const std::wstring status =
                format_megabytes(got) + L" / " + format_megabytes(total) + L" (" + std::to_wstring(pct) + L"%)";
            SendMessageW(hwnd, TDM_SET_ELEMENT_TEXT, TDE_CONTENT, reinterpret_cast<LPARAM>(status.c_str()));
        }
        else if (got > 0)
        {
            const std::wstring status = L"Downloaded " + format_megabytes(got) + L"...";
            SendMessageW(hwnd, TDM_SET_ELEMENT_TEXT, TDE_CONTENT, reinterpret_cast<LPARAM>(status.c_str()));
        }
        if (state->done.load(std::memory_order_acquire))
        {
            SendMessageW(hwnd, TDM_CLICK_BUTTON, IDOK, 0);
        }
    }
    return S_OK;
}

bool download_with_progress(const ReleaseInfo& release, const fs::path& temp_path, std::wstring& error_out)
{
    DownloadState state;
    state.release = release;
    state.temp_path = temp_path;
    state.total = release.asset_size;

    std::thread worker(run_download_worker, &state);

    const std::wstring header = L"Downloading Sega GT Online v" + utf8_to_wide(format_version(release.version)) + L"...";
    TASKDIALOGCONFIG config{};
    config.cbSize = sizeof(config);
    config.dwFlags = TDF_SHOW_PROGRESS_BAR | TDF_CALLBACK_TIMER | TDF_ALLOW_DIALOG_CANCELLATION;
    config.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    config.pszWindowTitle = L"Sega GT Online - Updating";
    config.pszMainInstruction = header.c_str();
    config.pszContent = L"Connecting to GitHub...";
    config.pfCallback = progress_callback;
    config.lpCallbackData = reinterpret_cast<LONG_PTR>(&state);

    if (FAILED(TaskDialogIndirect(&config, nullptr, nullptr, nullptr)))
    {
        // Headless/fallback wait if TaskDialog fails.
        while (!state.done.load(std::memory_order_acquire))
        {
            Sleep(50);
        }
    }
    if (!state.done.load(std::memory_order_acquire))
    {
        state.cancel = true;
    }
    worker.join();
    error_out = state.error;
    return state.ok.load(std::memory_order_acquire);
}

bool paths_equal_ci(const fs::path& a, const fs::path& b)
{
    return _wcsicmp(a.lexically_normal().c_str(), b.lexically_normal().c_str()) == 0;
}

void install_and_relaunch(const ReleaseInfo& release)
{
    const fs::path current_exe = current_executable_path();
    if (current_exe.empty())
    {
        return;
    }
    const fs::path dir = current_exe.parent_path();
    const std::wstring target_name = current_exe.filename().wstring();
    const fs::path final_exe = current_exe;
    const fs::path temp_exe = dir / (target_name + L".sgt_update.tmp");

    std::wstring error;
    if (!download_with_progress(release, temp_exe, error))
    {
        if (!error.empty())
        {
            MessageBoxW(nullptr, error.c_str(), L"Sega GT Online - Update Failed", MB_OK | MB_ICONWARNING);
        }
        return;
    }

    // Windows permits renaming a running executable so the new one can claim its exact filename,
    // preserving Steam shortcuts and any custom filename the player chose.
    const fs::path displaced = dir / (target_name + L".sgt_update.old");
    DeleteFileW(displaced.c_str());
    if (!MoveFileExW(current_exe.c_str(), displaced.c_str(), MOVEFILE_REPLACE_EXISTING))
    {
        DeleteFileW(temp_exe.c_str());
        MessageBoxW(nullptr, L"Could not replace the current executable.",
                    L"Sega GT Online - Update Failed", MB_OK | MB_ICONWARNING);
        return;
    }

    if (!MoveFileExW(temp_exe.c_str(), final_exe.c_str(), MOVEFILE_REPLACE_EXISTING))
    {
        MoveFileExW(displaced.c_str(), current_exe.c_str(), MOVEFILE_REPLACE_EXISTING);
        DeleteFileW(temp_exe.c_str());
        MessageBoxW(nullptr, L"Could not finalize the downloaded update.",
                    L"Sega GT Online - Update Failed", MB_OK | MB_ICONWARNING);
        return;
    }

    std::wstring cmdline = L"\"" + final_exe.wstring() + L"\" --cleanup-old \"" +
                           displaced.wstring() + L"\" --wait-pid " +
                           std::to_wstring(GetCurrentProcessId());
    std::vector<wchar_t> mutable_cmd(cmdline.begin(), cmdline.end());
    mutable_cmd.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(final_exe.c_str(), mutable_cmd.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        dir.c_str(), &si, &pi))
    {
        MessageBoxW(nullptr, L"The update was downloaded, but could not be started automatically.",
                    L"Sega GT Online - Update Ready", MB_OK | MB_ICONINFORMATION);
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    ExitProcess(0);
}

std::wstring release_api_url()
{
    wchar_t override_url[1024]{};
    const DWORD len = GetEnvironmentVariableW(L"SGT_UPDATE_URL", override_url,
                                              static_cast<DWORD>(std::size(override_url)));
    if (len > 0 && len < std::size(override_url))
    {
        const std::wstring custom(override_url, len);
        // Restrict local override strictly to localhost for offline testing.
        if (custom.rfind(L"http://127.0.0.1:", 0) == 0)
        {
            return custom;
        }
    }
    return k_default_release_api;
}

void update_check_worker()
{
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    try
    {
        std::string json;
        if (!g_stop_updater.load(std::memory_order_relaxed) && http_get_text(release_api_url(), json, 5000))
        {
            ReleaseInfo release;
            if (!g_stop_updater.load(std::memory_order_relaxed) &&
                parse_release_json(json, release) &&
                is_newer_version(release.version))
            {
                if (ask_user_to_update(release))
                {
                    install_and_relaunch(release);
                }
            }
        }
    }
    catch (...)
    {
        // Update checks must never crash or interrupt gameplay.
    }
    if (SUCCEEDED(com_hr))
    {
        CoUninitialize();
    }
}

} // namespace

void finish_pending_update_cleanup(int argc, wchar_t** argv)
{
    std::wstring old_path;
    DWORD wait_pid = 0;
    for (int i = 1; i < argc; ++i)
    {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--cleanup-old" && i + 1 < argc)
        {
            old_path = argv[++i];
        }
        else if (arg == L"--wait-pid" && i + 1 < argc)
        {
            wait_pid = wcstoul(argv[++i], nullptr, 10);
        }
    }

    if (wait_pid != 0)
    {
        if (HANDLE old_proc = OpenProcess(SYNCHRONIZE, FALSE, wait_pid))
        {
            WaitForSingleObject(old_proc, 10000);
            CloseHandle(old_proc);
        }
    }

    if (!old_path.empty())
    {
        const fs::path target(old_path);
        const fs::path self = current_executable_path();
        if (!self.empty() && !paths_equal_ci(target, self))
        {
            for (int attempt = 0; attempt < 25; ++attempt)
            {
                if (DeleteFileW(target.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND)
                {
                    break;
                }
                Sleep(150);
            }
        }
    }

    // Sweep any stale temporary or displaced update files in our folder.
    const fs::path self = current_executable_path();
    if (!self.empty())
    {
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(self.parent_path(), ec))
        {
            if (entry.is_regular_file(ec))
            {
                const std::string name = wide_to_utf8(entry.path().filename().wstring());
                if (ends_with_ci(name, ".sgt_update.tmp") || ends_with_ci(name, ".sgt_update.old"))
                {
                    fs::remove(entry.path(), ec);
                }
            }
        }
    }
}

void start_background_update_check()
{
    char suppress[16]{};
    const DWORD len = GetEnvironmentVariableA("SGT_NO_UPDATE_CHECK", suppress, DWORD(sizeof(suppress)));
    if (len > 0 && suppress[0] != '0')
    {
        return;
    }
    if (g_updater_thread.joinable())
    {
        return;
    }
    g_stop_updater.store(false, std::memory_order_relaxed);
    g_updater_thread = std::thread(update_check_worker);
}

void stop_background_update_check()
{
    g_stop_updater.store(true, std::memory_order_relaxed);
    if (g_updater_thread.joinable())
    {
        g_updater_thread.detach();
    }
}

} // namespace sgt::host
#else

#include "xbox/disc.h"
#include "xbox/runtime.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace sgt::host
{
namespace
{
namespace fs = std::filesystem;

std::atomic<bool> g_stop_updater{false};
std::thread g_updater_thread;

struct Version
{
    int major = 0, minor = 0, patch = 0;
    bool valid = false;
};

Version parse_version(std::string s)
{
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.erase(0, 1);
    Version v{};
    const int n = std::sscanf(s.c_str(), "%d.%d.%d", &v.major, &v.minor, &v.patch);
    v.valid = (n >= 2);
    return v;
}

bool is_newer(const Version& candidate, const Version& current)
{
    if (!candidate.valid || !current.valid) return false;
    if (candidate.major != current.major) return candidate.major > current.major;
    if (candidate.minor != current.minor) return candidate.minor > current.minor;
    return candidate.patch > current.patch;
}

fs::path current_executable_path()
{
    char buf[4096]{};
    const ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len <= 0) return {};
    buf[len] = '\0';
    return fs::path(buf);
}

std::string shell_single_quote(const std::string& s)
{
    std::string out = "'";
    for (char c : s)
    {
        if (c == '\'') out += "'\\''";
        else out.push_back(c);
    }
    out += "'";
    return out;
}

bool curl_get_string(const std::string& url, std::string& out)
{
    const std::string cmd = "curl -fsSL --connect-timeout 8 --max-time 20 -A " +
        shell_single_quote("SegaGTOnlineRecompilation/" SGT_VERSION_STRING) + " " +
        shell_single_quote(url) + " 2>/dev/null";
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) return false;
    char buf[4096];
    out.clear();
    while (size_t n = std::fread(buf, 1, sizeof(buf), pipe))
        out.append(buf, n);
    return pclose(pipe) == 0;
}

bool curl_download_file(const std::string& url, const fs::path& dest)
{
    const std::string cmd = "curl -fsSL --connect-timeout 10 --max-time 300 -A " +
        shell_single_quote("SegaGTOnlineRecompilation/" SGT_VERSION_STRING) + " -o " +
        shell_single_quote(dest.string()) + " " + shell_single_quote(url) + " 2>/dev/null";
    return std::system(cmd.c_str()) == 0;
}

std::string extract_json_string(const std::string& json, const std::string& key, size_t start = 0)
{
    const std::string needle = "\"" + key + "\"";
    size_t pos = json.find(needle, start);
    if (pos == std::string::npos) return {};
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return {};
    pos = json.find('"', pos + 1);
    if (pos == std::string::npos) return {};
    ++pos;
    std::string val;
    while (pos < json.size() && json[pos] != '"')
    {
        if (json[pos] == '\\' && pos + 1 < json.size())
        {
            ++pos;
            if (json[pos] == 'n') val.push_back('\n');
            else if (json[pos] == 'r') {}
            else val.push_back(json[pos]);
        }
        else
        {
            val.push_back(json[pos]);
        }
        ++pos;
    }
    return val;
}

void update_check_worker()
{
    if (g_stop_updater.load(std::memory_order_relaxed)) return;
    const std::string api_url = "https://api.github.com/repos/" SGT_GITHUB_REPO "/releases/latest";
    std::string json;
    if (!curl_get_string(api_url, json) || g_stop_updater.load(std::memory_order_relaxed))
        return;

    const std::string tag = extract_json_string(json, "tag_name");
    const Version latest = parse_version(tag);
    const Version current = parse_version(SGT_VERSION_STRING);
    if (!is_newer(latest, current))
        return;

    // Locate Linux standalone binary and SHA256SUMS.txt in the assets list
    std::string bin_url, bin_name, sha_url;
    size_t pos = json.find("\"assets\"");
    while (pos != std::string::npos)
    {
        size_t name_pos = json.find("\"name\"", pos);
        if (name_pos == std::string::npos) break;
        const std::string name = extract_json_string(json, "name", name_pos);
        const std::string url = extract_json_string(json, "browser_download_url", name_pos);
        if (!url.empty())
        {
            if (name == "sega_gt_online_linux" || name == "sega_gt_online-linux-x64")
            {
                bin_name = name;
                bin_url = url;
            }
            else if (name == "SHA256SUMS.txt")
            {
                sha_url = url;
            }
        }
        pos = name_pos + 6;
    }
    if (bin_url.empty() || g_stop_updater.load(std::memory_order_relaxed))
        return;

    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Update Now"},
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Later"},
    };
    const std::string msg = "A new version of Sega GT Online (" + tag + ") is available.\n"
                            "Current version: v" SGT_VERSION_STRING "\n\n"
                            "Download and install the update now?";
    SDL_MessageBoxData mb{};
    mb.flags = SDL_MESSAGEBOX_INFORMATION;
    mb.title = "Sega GT Online - Update Available";
    mb.message = msg.c_str();
    mb.numbuttons = 2;
    mb.buttons = buttons;
    int choice = 0;
    if (!SDL_ShowMessageBox(&mb, &choice) || choice != 1)
        return;

    const fs::path self = current_executable_path();
    if (self.empty()) return;
    const fs::path tmp = self.string() + ".sgt_update.tmp";
    if (!curl_download_file(bin_url, tmp))
    {
        std::error_code ec;
        fs::remove(tmp, ec);
        return;
    }

    if (!sha_url.empty())
    {
        std::string sums;
        if (curl_get_string(sha_url, sums))
        {
            std::string expected_hash;
            std::istringstream ss(sums);
            std::string hash, fname;
            while (ss >> hash >> fname)
            {
                if (!fname.empty() && fname[0] == '*') fname.erase(0, 1);
                if (fname == bin_name)
                {
                    expected_hash = hash;
                    for (char& c : expected_hash) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    break;
                }
            }
            if (!expected_hash.empty())
            {
                std::ifstream f(tmp, std::ios::binary);
                std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                if (sha256(data) != expected_hash)
                {
                    std::error_code ec;
                    fs::remove(tmp, ec);
                    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Sega GT Online - Update Failed",
                                             "Downloaded update failed SHA-256 verification.", nullptr);
                    return;
                }
            }
        }
    }

    chmod(tmp.c_str(), 0755);
    if (rename(tmp.c_str(), self.c_str()) == 0)
    {
        char* const argv[] = {const_cast<char*>(self.c_str()), nullptr};
        execv(self.c_str(), argv);
    }
    else
    {
        std::error_code ec;
        fs::remove(tmp, ec);
    }
}
} // namespace

void finish_pending_update_cleanup(int argc, char** argv)
{
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (std::strcmp(argv[i], "--cleanup-old") == 0)
        {
            std::error_code ec;
            fs::remove(argv[i + 1], ec);
        }
    }
    const fs::path self = current_executable_path();
    if (!self.empty())
    {
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(self.parent_path(), ec))
        {
            const std::string name = entry.path().filename().string();
            if (name.size() >= 15 &&
                (name.compare(name.size() - 15, 15, ".sgt_update.tmp") == 0 ||
                 name.compare(name.size() - 15, 15, ".sgt_update.old") == 0))
            {
                fs::remove(entry.path(), ec);
            }
        }
    }
}

void start_background_update_check()
{
    const char* env = std::getenv("SGT_NO_UPDATE_CHECK");
    if (env && env[0] && env[0] != '0') return;
    if (g_updater_thread.joinable()) return;
    g_stop_updater.store(false, std::memory_order_relaxed);
    g_updater_thread = std::thread(update_check_worker);
}

void stop_background_update_check()
{
    g_stop_updater.store(true, std::memory_order_relaxed);
    if (g_updater_thread.joinable())
        g_updater_thread.detach();
}

} // namespace sgt::host
#endif
