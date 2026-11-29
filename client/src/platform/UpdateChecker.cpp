#include "platform/UpdateChecker.hpp"

#include <svplus/common/Logger.hpp>
#include <svplus/common/Version.hpp>

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <winhttp.h>

#include <chrono>
#include <cstdio>
#include <cwchar>
#include <thread>

#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4 // Windows 8.1+: system proxy settings
#endif
#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3 0x00002000
#endif

namespace svplus::client::platform {

namespace {

constexpr wchar_t kHost[] = L"github.com";
constexpr wchar_t kPath[] = L"/Walter-Correa/SampVoice-Plus/releases/latest";
// Starts after the game and the voice connection settled; one request per session.
constexpr auto kStartDelay = std::chrono::seconds(20);
constexpr int  kTimeoutMs  = 5000;

bool readNumber(std::string_view text, std::size_t& pos, int& out) noexcept {
    const std::size_t start = pos;
    int value = 0;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
        if (pos - start >= 4) {
            return false; // more than 9999: not a version
        }
        value = value * 10 + (text[pos] - '0');
        ++pos;
    }
    if (pos == start) {
        return false;
    }
    out = value;
    return true;
}

struct WinHttpHandle {
    HINTERNET h{nullptr};
    explicit WinHttpHandle(HINTERNET handle) noexcept : h(handle) {}
    ~WinHttpHandle() {
        if (h) {
            WinHttpCloseHandle(h);
        }
    }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
};

// Fills `location` with the redirect target of the "latest release" page. Returns false (and the
// Win32 error in `error`) when the request did not get a redirect.
bool fetchLatestReleaseLocation(std::string& location, DWORD& status, DWORD& error) {
    location.clear();
    status = 0;
    error = 0;
    wchar_t agent[64];
    std::swprintf(agent, sizeof(agent) / sizeof(agent[0]), L"SampVoicePlus/%hs", svplus::version::kString);

    WinHttpHandle session(WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                      WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.h) {
        // Windows 7 / 8 do not know the automatic proxy type.
        session.h = WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (!session.h) {
        error = GetLastError();
        return false;
    }
    // GitHub requires TLS 1.2; older Windows only offers it when asked (needs KB3140245 on 7).
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!WinHttpSetOption(session.h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols))) {
        protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        (void)WinHttpSetOption(session.h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
    }
    (void)WinHttpSetTimeouts(session.h, kTimeoutMs, kTimeoutMs, kTimeoutMs, kTimeoutMs);

    WinHttpHandle connection(WinHttpConnect(session.h, kHost, INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!connection.h) {
        error = GetLastError();
        return false;
    }
    WinHttpHandle request(WinHttpOpenRequest(connection.h, L"GET", kPath, nullptr, WINHTTP_NO_REFERER,
                                             WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!request.h) {
        error = GetLastError();
        return false;
    }
    DWORD noRedirects = WINHTTP_DISABLE_REDIRECTS;
    (void)WinHttpSetOption(request.h, WINHTTP_OPTION_DISABLE_FEATURE, &noRedirects, sizeof(noRedirects));

    if (!WinHttpSendRequest(request.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.h, nullptr)) {
        error = GetLastError();
        return false;
    }
    DWORD statusSize = sizeof(status);
    (void)WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                              WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX);
    wchar_t buffer[512]{};
    DWORD bufferSize = sizeof(buffer) - sizeof(wchar_t);
    if (!WinHttpQueryHeaders(request.h, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, buffer, &bufferSize,
                             WINHTTP_NO_HEADER_INDEX)) {
        error = GetLastError();
        return false;
    }
    for (const wchar_t* c = buffer; *c != L'\0'; ++c) {
        location.push_back((*c >= 0x20 && *c < 0x7F) ? static_cast<char>(*c) : '?');
    }
    return true;
}

} // namespace

std::string ReleaseVersion::toString() const {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d.%d.%d", major, minor, patch);
    return buf;
}

std::optional<ReleaseVersion> parseReleaseVersion(std::string_view text) noexcept {
    std::size_t pos = 0;
    if (pos < text.size() && (text[pos] == 'v' || text[pos] == 'V')) {
        ++pos;
    }
    ReleaseVersion v{};
    if (!readNumber(text, pos, v.major) || pos >= text.size() || text[pos] != '.') {
        return std::nullopt;
    }
    ++pos;
    if (!readNumber(text, pos, v.minor) || pos >= text.size() || text[pos] != '.') {
        return std::nullopt;
    }
    ++pos;
    if (!readNumber(text, pos, v.patch)) {
        return std::nullopt;
    }
    if (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
        return std::nullopt;
    }
    return v;
}

int compareReleaseVersions(const ReleaseVersion& a, const ReleaseVersion& b) noexcept {
    if (a.major != b.major) {
        return a.major < b.major ? -1 : 1;
    }
    if (a.minor != b.minor) {
        return a.minor < b.minor ? -1 : 1;
    }
    if (a.patch != b.patch) {
        return a.patch < b.patch ? -1 : 1;
    }
    return 0;
}

std::optional<ReleaseVersion> parseReleaseTagUrl(std::string_view location) noexcept {
    constexpr std::string_view kMarker = "/releases/tag/";
    const std::size_t at = location.find(kMarker);
    if (at == std::string_view::npos) {
        return std::nullopt;
    }
    std::string_view tag = location.substr(at + kMarker.size());
    const std::size_t end = tag.find_first_of("/?#");
    if (end != std::string_view::npos) {
        tag = tag.substr(0, end);
    }
    return parseReleaseVersion(tag);
}

UpdateChecker& UpdateChecker::instance() noexcept {
    static UpdateChecker s_instance;
    return s_instance;
}

void UpdateChecker::start() {
    if (started_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    // Detached: it only touches this static object, and it is ended with the process.
    std::thread([this] { run(); }).detach();
}

std::string UpdateChecker::latestVersion() const {
    std::lock_guard lock(mutex_);
    return latest_;
}

void UpdateChecker::run() {
    std::this_thread::sleep_for(kStartDelay);
    const ReleaseVersion installed{static_cast<int>(svplus::version::kMajor),
                                   static_cast<int>(svplus::version::kMinor),
                                   static_cast<int>(svplus::version::kPatch)};
    std::string location;
    DWORD status = 0;
    DWORD error = 0;
    const auto started = std::chrono::steady_clock::now();
    const bool fetched = fetchLatestReleaseLocation(location, status, error);
    const long long elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    if (!fetched) {
        SVPLUS_LOG_INF_CAT("update", "Update check skipped: no answer from GitHub (status=%lu, error=%lu, %lld ms)",
                           static_cast<unsigned long>(status), static_cast<unsigned long>(error), elapsedMs);
        return;
    }
    const auto latest = parseReleaseTagUrl(location);
    if (!latest) {
        SVPLUS_LOG_WRN_CAT("update", "Update check: unexpected release address '%s' (status=%lu)",
                           location.c_str(), static_cast<unsigned long>(status));
        return;
    }
    const std::string latestText = latest->toString();
    if (compareReleaseVersions(*latest, installed) > 0) {
        {
            std::lock_guard lock(mutex_);
            latest_ = latestText;
        }
        available_.store(true, std::memory_order_release);
        SVPLUS_LOG_INF_CAT("update", "Update available: SampVoice Plus %s (installed %s, %lld ms)",
                           latestText.c_str(), svplus::version::kString, elapsedMs);
    } else {
        SVPLUS_LOG_INF_CAT("update", "Up to date: latest release %s, installed %s (%lld ms)",
                           latestText.c_str(), svplus::version::kString, elapsedMs);
    }
}

void UpdateChecker::openReleasePage(void* gameWindow) {
    if (opening_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    openFailed_.store(false, std::memory_order_release);
    std::thread([this, gameWindow] {
        const HRESULT coInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        const auto result = reinterpret_cast<INT_PTR>(
            ShellExecuteW(nullptr, L"open", kReleasePageUrlW, nullptr, nullptr, SW_SHOWNORMAL));
        if (SUCCEEDED(coInit)) {
            CoUninitialize();
        }
        if (result > 32) {
            SVPLUS_LOG_INF_CAT("update", "Opened the release page in the browser; minimizing the game");
            if (gameWindow) {
                // Async: never waits on the game's message loop.
                ShowWindowAsync(static_cast<HWND>(gameWindow), SW_MINIMIZE);
            }
        } else {
            openFailed_.store(true, std::memory_order_release);
            SVPLUS_LOG_WRN_CAT("update", "Could not open the release page in the browser (code %lld)",
                               static_cast<long long>(result));
        }
        opening_.store(false, std::memory_order_release);
    }).detach();
}

} // namespace svplus::client::platform
