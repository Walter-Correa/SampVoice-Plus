#pragma once

#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace svplus::client::platform {

struct ReleaseVersion {
    int major{0};
    int minor{0};
    int patch{0};

    [[nodiscard]] std::string toString() const;
};

/// Parses "1.7.0" or "v1.7.0"; anything after the patch number (such as "-rc1") is ignored.
[[nodiscard]] std::optional<ReleaseVersion> parseReleaseVersion(std::string_view text) noexcept;
/// < 0 when a is older than b, 0 when equal, > 0 when newer.
[[nodiscard]] int compareReleaseVersions(const ReleaseVersion& a, const ReleaseVersion& b) noexcept;
/// Version in a GitHub "Location" header such as ".../releases/tag/v1.7.0".
[[nodiscard]] std::optional<ReleaseVersion> parseReleaseTagUrl(std::string_view location) noexcept;

/// Asks GitHub once per game session, in the background, whether a newer SampVoice Plus was
/// released. Only the redirect of the public "latest release" page is read (no API, no data sent);
/// any failure (offline, firewall, old TLS) just leaves updateAvailable() false.
class UpdateChecker {
public:
    static constexpr const char*    kReleasePageUrl  = "https://github.com/Walter-Correa/SampVoice-Plus/releases/latest";
    static constexpr const wchar_t* kReleasePageUrlW = L"https://github.com/Walter-Correa/SampVoice-Plus/releases/latest";

    static UpdateChecker& instance() noexcept;

    /// Starts the check once per session (later calls do nothing).
    void start();
    [[nodiscard]] bool        updateAvailable() const noexcept { return available_.load(std::memory_order_acquire); }
    [[nodiscard]] std::string latestVersion() const;

    /// Opens the release page in the default browser and then minimizes the game window, so the
    /// browser is visible even from fullscreen. Runs on a short-lived thread (never blocks a frame).
    void openReleasePage(void* gameWindow);
    /// True after the last openReleasePage() could not start the browser.
    [[nodiscard]] bool openFailed() const noexcept { return openFailed_.load(std::memory_order_acquire); }

private:
    UpdateChecker() = default;
    void run();

    std::atomic<bool>  started_{false};
    std::atomic<bool>  available_{false};
    std::atomic<bool>  opening_{false};
    std::atomic<bool>  openFailed_{false};
    mutable std::mutex mutex_;
    std::string        latest_{};
};

} // namespace svplus::client::platform
