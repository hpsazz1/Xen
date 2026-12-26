#ifndef XEN_COMMON_WINHTTP_CLIENT_H
#define XEN_COMMON_WINHTTP_CLIENT_H

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>

namespace xen::common::winhttp {

struct InternetHandle {
    HINTERNET value = nullptr;
    explicit InternetHandle(HINTERNET handle = nullptr) noexcept : value(handle) {}
    ~InternetHandle() {
        if (value) WinHttpCloseHandle(value);
    }
    InternetHandle(const InternetHandle&) = delete;
    InternetHandle& operator=(const InternetHandle&) = delete;
};

struct ParsedUrl {
    INTERNET_SCHEME scheme = INTERNET_SCHEME_HTTP;
    INTERNET_PORT port = 0;
    std::wstring host;
    std::wstring path;
};

inline std::string win32_error(const char* message) {
    char suffix[64]{};
    std::snprintf(suffix, sizeof(suffix), "（Win32错误 %lu）",
                  static_cast<unsigned long>(GetLastError()));
    return std::string(message) + suffix;
}

inline bool utf8_to_wide(std::string_view value, std::wstring& result, std::string& error) {
    result.clear();
    if (value.empty()) return true;
    if (value.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        error = "请求文本过长";
        return false;
    }
    const int length = static_cast<int>(value.size());
    const int count = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), length, nullptr, 0);
    if (count <= 0) {
        error = "请求文本不是有效的 UTF-8";
        return false;
    }
    result.resize(static_cast<std::size_t>(count));
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), length, result.data(), count) != count) {
        error = "请求文本转换失败";
        return false;
    }
    return true;
}

inline bool parse_http_url(std::string_view url, bool allow_https, bool require_root_only,
                           ParsedUrl& parsed, std::string& error) {
    std::wstring wide_url;
    if (!utf8_to_wide(url, wide_url, error)) return false;

    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = DWORD(-1);
    parts.dwUrlPathLength = DWORD(-1);
    parts.dwExtraInfoLength = DWORD(-1);
    parts.dwUserNameLength = DWORD(-1);
    parts.dwPasswordLength = DWORD(-1);
    if (!WinHttpCrackUrl(wide_url.c_str(), static_cast<DWORD>(wide_url.size()), 0, &parts)) {
        error = win32_error("HTTP 地址无法解析");
        return false;
    }
    const bool valid_scheme = parts.nScheme == INTERNET_SCHEME_HTTP ||
        (allow_https && parts.nScheme == INTERNET_SCHEME_HTTPS);
    const bool root_path = parts.dwUrlPathLength == 0 ||
        (parts.dwUrlPathLength == 1 && parts.lpszUrlPath && parts.lpszUrlPath[0] == L'/');
    if (!valid_scheme || parts.dwHostNameLength == 0 || parts.nPort == 0 ||
        parts.dwUserNameLength != 0 || parts.dwPasswordLength != 0 ||
        (require_root_only && (parts.dwExtraInfoLength != 0 || !root_path))) {
        error = "HTTP 地址格式无效";
        return false;
    }
    parsed.scheme = parts.nScheme;
    parsed.port = parts.nPort;
    parsed.host.assign(parts.lpszHostName, parts.dwHostNameLength);
    parsed.path.assign(parts.lpszUrlPath ? parts.lpszUrlPath : L"", parts.dwUrlPathLength);
    if (parts.lpszExtraInfo && parts.dwExtraInfoLength > 0) {
        parsed.path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    }
    return true;
}

inline bool disable_redirects_and_cookies(HINTERNET request, std::string& error) {
    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (!WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy,
                          sizeof(redirect_policy))) {
        error = win32_error("禁止 HTTP 重定向设置失败");
        return false;
    }
    DWORD disable_cookies = WINHTTP_DISABLE_COOKIES;
    WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &disable_cookies,
                     sizeof(disable_cookies));
    return true;
}

inline bool read_response_body(HINTERNET request, std::size_t max_bytes, bool fail_on_overflow,
                               std::string& body, std::string& error) {
    body.clear();
    for (;;) {
        if (!fail_on_overflow && body.size() >= max_bytes) break;
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request, &available)) {
            error = win32_error("读取 HTTP 响应失败");
            return false;
        }
        if (available == 0) break;
        const std::size_t chunk_limit = fail_on_overflow
            ? std::min<std::size_t>(available, 2048)
            : std::min<std::size_t>(available, max_bytes - body.size());
        if (chunk_limit == 0) break;
        const std::size_t offset = body.size();
        body.resize(offset + chunk_limit);
        DWORD received = 0;
        if (!WinHttpReadData(request, body.data() + offset, static_cast<DWORD>(chunk_limit), &received)) {
            body.resize(offset);
            error = win32_error("读取 HTTP 响应失败");
            return false;
        }
        body.resize(offset + received);
        if (fail_on_overflow && body.size() > max_bytes) {
            error = "HTTP 响应过大";
            return false;
        }
        if (received == 0) break;
    }
    return true;
}

} // namespace xen::common::winhttp

#endif // XEN_COMMON_WINHTTP_CLIENT_H
