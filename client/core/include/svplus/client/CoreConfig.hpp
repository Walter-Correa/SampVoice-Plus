#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace svplus::client {

inline constexpr std::size_t   kMaxPlayerSlots       = 1004u;
inline constexpr std::uint32_t kDefaultMenuHotkey    = 0x7Au; // VK_F11
inline constexpr int           kDefaultLocalVolume   = 100;
inline constexpr int           kDefaultGlobalVolume  = 100;
inline constexpr int           kMaxChannelVolume     = 200;
inline constexpr int           kDefaultPlayerVolume  = 100;
inline constexpr int           kMaxPlayerVolume      = 200;
inline constexpr int           kDefaultMicroGain     = 100;
inline constexpr int           kMaxMicroGain         = 200;
inline constexpr int           kDefaultVoiceActivationSensitivity = 50;
inline constexpr int           kDefaultVoiceActivationHoldMs = 3000; // key held after the last word
inline constexpr int           kMinVoiceActivationHoldMs     = 1000;
inline constexpr int           kMaxVoiceActivationHoldMs     = 5000;
inline constexpr int           kDefaultPttReleaseDelayMs     = 500;  // a key let go by hand keeps talking this long
inline constexpr int           kMaxPttReleaseDelayMs         = 1000;

enum class TalkMode : std::uint8_t {
    PushToTalk      = 0,
    Toggle          = 1,
    VoiceActivation = 2, // speech holds an activation key down (where the server allows it)
};

enum class BlacklistScope : std::uint8_t {
    Server = 0, // Active only on origin server (serverEndpoint)
    All    = 1, // Active across all servers
};

struct BlacklistEntry {
    std::string    playerName{};
    std::string    serverName{};
    std::string    serverEndpoint{};
    BlacklistScope scope{BlacklistScope::Server};
};

struct PlayerVolumeEntry {
    std::string playerName{};
    std::string serverName{};
    std::string serverEndpoint{};
    int         volume{kDefaultPlayerVolume};
};

/// File-free portable configuration consumed by CaptureEngine, PlaybackEngine, and VoiceClient.
struct CoreConfig {
    std::uint32_t menuHotkey{kDefaultMenuHotkey};

    // Audio playback
    bool soundEnable{true};
    int  soundVolume{100};                  // 0 .. 100
    int  localVolume{kDefaultLocalVolume};  // 0 .. 200
    int  globalVolume{kDefaultGlobalVolume}; // 0 .. 200
    bool soundBalancer{false};              // compressor
    bool soundFilter{false};                // high-pass / speech clarity filter
    bool soundLoudGuard{true};              // loud voice protection (per-voice limiter)
    bool soundNoiseSuppress{true};          // RNNoise on incoming voices that carry background noise
    bool soundRealistic3d{false};           // headphone 3D: muffles voices behind and far away, wider panning

    // Microphone capture
    bool        microEnable{true};
    int         microGain{kDefaultMicroGain}; // 0 .. 200 (%)
    std::string microDevice{};
    bool        microNoiseSuppress{true};
    bool        microBeep{false};             // local beep when transmission starts / stops
    TalkMode    talkMode{TalkMode::PushToTalk};
    // TalkMode::VoiceActivation: 0 .. 100 (higher reacts to quieter speech), and the activation
    // key that speech holds down on this server (0 = none chosen: voice detection waits; it is
    // never picked automatically, since each server key opens a different channel)
    int          voiceActivationSensitivity{kDefaultVoiceActivationSensitivity};
    std::uint8_t voiceActivationKey{0};
    int          voiceActivationHoldMs{kDefaultVoiceActivationHoldMs}; // 1000 .. 5000
    // Push-to-talk release delay: a key let go by hand keeps transmitting this long, so the last
    // syllable is not cut (also for keys pressed by hand in voice detection; never for toggle)
    int          pttReleaseDelayMs{kDefaultPttReleaseDelayMs}; // 0 .. 1000

    // Voice effects: true plays other players without player voice effects or stream effects
    // (stream voice effect presets and DX8)
    bool        disableOthersVoiceEffects{false};

    // Scoped player block & per-player volume lists
    std::vector<BlacklistEntry> blacklistEntries{};
    std::uint32_t               muteGeneration{1};

    std::vector<PlayerVolumeEntry> playerVolumeEntries{};
    std::uint32_t                  volumeGeneration{1};

    [[nodiscard]] const BlacklistEntry* findOriginEntry(std::string_view name, std::string_view originEndpoint) const noexcept;
    [[nodiscard]] const BlacklistEntry* findBlockingEntry(std::string_view name, std::string_view activeServerEndpoint) const noexcept;
    [[nodiscard]] bool isPlayerMuted(std::string_view name, std::string_view activeServerEndpoint) const noexcept;
    [[nodiscard]] int  getPlayerVolumePct(std::string_view name, std::string_view activeServerEndpoint) const noexcept;
};

} // namespace svplus::client
