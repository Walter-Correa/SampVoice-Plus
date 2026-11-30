#pragma once

#include "svplus/client/CoreConfig.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace svplus::client::config {

inline constexpr std::uint32_t kDefaultMenuHotkey = svplus::client::kDefaultMenuHotkey;

// Default HUD positions normalized as [0..1] screen fractions (legacy SV bottom-left above radar;
// matches 1920x1080 pixels (291, 746) for mic icon and (42, 426) for speaker list).
inline constexpr float kDefaultMicroIconX   = 0.1516f;
inline constexpr float kDefaultMicroIconY   = 0.6907f;
inline constexpr float kDefaultSpeakerListX = 0.0219f;
inline constexpr float kDefaultSpeakerListY = 0.3944f;

inline constexpr float kMinMicroIconScale             = 0.5f;
inline constexpr float kDefaultMicroIconScale         = 1.25f;
inline constexpr float kMaxMicroIconScale             = 2.5f;

inline constexpr float kMinSpeakerIconScale           = 0.5f;
inline constexpr float kDefaultSpeakerIconScale       = 1.0f;
inline constexpr float kMaxSpeakerIconScale           = 2.5f;

inline constexpr float kMinSpeakerListScale           = 0.75f;
inline constexpr float kDefaultSpeakerListScale       = 1.0f;
inline constexpr float kMaxSpeakerListScale           = 2.0f;
inline constexpr int   kDefaultOverheadIconBgOpacity  = 55;
inline constexpr int   kDefaultOverheadIconHeight     = 0;
inline constexpr int   kDefaultSpeakerListBgOpacity   = 45;
inline constexpr int   kDefaultSpeakerListMax         = 5;
inline constexpr int   kDefaultChannelBoxBgOpacity    = 45;
inline constexpr int   kDefaultLocalVolume            = svplus::client::kDefaultLocalVolume;
inline constexpr int   kDefaultGlobalVolume           = svplus::client::kDefaultGlobalVolume;
inline constexpr int   kMaxChannelVolume              = svplus::client::kMaxChannelVolume;
inline constexpr std::uint32_t kDefaultDeafenHotkey   = 0;
inline constexpr int   kDefaultPlayerVolume           = svplus::client::kDefaultPlayerVolume;
inline constexpr int   kMaxPlayerVolume               = svplus::client::kMaxPlayerVolume;
inline constexpr int   kDefaultMicroGain              = svplus::client::kDefaultMicroGain;
inline constexpr int   kMaxMicroGain                  = svplus::client::kMaxMicroGain;

using TalkMode          = svplus::client::TalkMode;
using BlacklistScope    = svplus::client::BlacklistScope;
using BlacklistEntry    = svplus::client::BlacklistEntry;
using PlayerVolumeEntry = svplus::client::PlayerVolumeEntry;

/// Key that "Voice detection" holds on one server (each server has its own keys).
struct VoiceKeyEntry {
    std::string   serverName{};
    std::string   serverEndpoint{};
    std::uint8_t  vk{0};
};

/// Channels a voice key opened on one server, remembered across sessions (the server only tells
/// which channels a key opens when it is used).
struct VoiceKeyChannel {
    std::string   name{};
    std::uint32_t color{0};
    std::uint8_t  kind{0}; // 0 = global, 1 = positional
    bool operator==(const VoiceKeyChannel& other) const noexcept = default;
};
struct VoiceKeyChannels {
    std::string                  serverName{};
    std::string                  serverEndpoint{};
    std::uint8_t                 vk{0};
    bool                         noStream{false}; // used, opened no voice channel
    std::vector<VoiceKeyChannel> channels{};
};

struct ClientConfig : public svplus::client::CoreConfig {
    // UI & Localization
    std::string   language{"en"};
    float         menuX{-1.0f}; // Normalized [0..1] screen fraction (< 0 = centered on first open)
    float         menuY{-1.0f};
    float         menuW{-1.0f}; // Normalized [0..1] screen fraction (used only when menuSizeManual == true)
    float         menuH{-1.0f};
    bool          menuSizeManual{false};
    bool          checkUpdates{true}; // once per game session, ask GitHub whether a newer release exists

    bool          showSpeakerList{true};
    bool          speakerListHeader{true};
    bool          speakerListBg{true};
    int           speakerListBgOpacity{kDefaultSpeakerListBgOpacity}; // 0 .. 100
    int           speakerListMax{kDefaultSpeakerListMax};             // 1 .. 15
    float         speakerListScale{kDefaultSpeakerListScale};
    float         speakerListX{kDefaultSpeakerListX};
    float         speakerListY{kDefaultSpeakerListY};

    bool          showMicroIcon{true};
    float         microIconScale{kDefaultMicroIconScale};
    float         microIconX{kDefaultMicroIconX};
    float         microIconY{kDefaultMicroIconY};

    bool          showOverheadIcons{true};
    int           overheadIconBgOpacity{kDefaultOverheadIconBgOpacity}; // 0 .. 100
    int           overheadIconHeight{kDefaultOverheadIconHeight};       // 0 .. 60 px above nametag
    float         speakerIconScale{kDefaultSpeakerIconScale};
    // Channel box: the channels you are talking on, shown above the microphone icon while you talk
    bool          showChannelBox{false};
    int           channelBoxBgOpacity{kDefaultChannelBoxBgOpacity}; // 0 .. 100
    float         channelBoxScale{kDefaultSpeakerListScale};        // speaker list scale range
    float         channelBoxX{-1.0f};                               // < 0: above the microphone icon
    float         channelBoxY{-1.0f};

    // UI hotkey (deafen toggle) & INI preservation state
    std::uint32_t deafenHotkey{kDefaultDeafenHotkey}; // 0 = none

    std::vector<std::string> invalidBlacklistLines{};
    std::vector<std::string> invalidPlayerVolumeLines{};

    // Voice detection key per server ([voice_activation_key]). CoreConfig::voiceActivationKey holds
    // the connected server's entry (0 = none chosen: voice detection waits for a choice).
    std::vector<VoiceKeyEntry> voiceActivationKeys{};
    std::vector<std::string>   invalidVoiceKeyLines{};
    [[nodiscard]] std::uint8_t voiceActivationKeyFor(std::string_view serverEndpoint) const noexcept;
    /// Stores (vk != 0) or forgets (vk == 0) the key for a server. False when the endpoint is
    /// empty or nothing changed.
    bool setVoiceActivationKey(std::string_view serverName, std::string_view serverEndpoint, std::uint8_t vk);

    // Remembered channels per server and key ([voice_key_channels], up to 8 channels per key).
    std::vector<VoiceKeyChannels> voiceKeyChannels{};
    std::vector<std::string>      invalidVoiceKeyChannelLines{};
    [[nodiscard]] std::vector<VoiceKeyChannels> voiceKeyChannelsFor(std::string_view serverEndpoint) const;
    /// Replaces what a key opens on a server. False when the endpoint is empty or nothing changed.
    bool setVoiceKeyChannels(std::string_view serverName, std::string_view serverEndpoint, std::uint8_t vk,
                             bool noStream, const std::vector<VoiceKeyChannel>& channels);

    bool setPlayerVolumePct(std::string_view name,
                            std::string_view serverName,
                            std::string_view serverEndpoint,
                            int              volumePct,
                            bool             logChange = true,
                            bool             removeIfDefault = true);

    bool mutePlayer(std::string_view name,
                    std::string_view serverName,
                    std::string_view serverEndpoint,
                    BlacklistScope   scope);
    bool removeBlacklistEntry(std::string_view name, std::string_view originEndpoint);
    bool setBlacklistEntryScope(std::string_view name, std::string_view originEndpoint, BlacklistScope scope);
    std::size_t clearOriginServerBlacklist(std::string_view originEndpoint);
    bool refreshServerNameForEndpoint(std::string_view originEndpoint, std::string_view serverName);

    [[nodiscard]] bool loadFromFile(const std::filesystem::path& path);
    [[nodiscard]] bool saveToFile(const std::filesystem::path& path) const;

    void logLoadedSummary(const std::filesystem::path& path) const;
    void logConfigDiff(const ClientConfig& previous) const;
};

/// Human-readable name for a Win32 virtual key code (e.g. 0x7A -> "F11").
[[nodiscard]] std::string formatVirtualKeyName(std::uint32_t vk) noexcept;

/// Converts legacy pixel coordinates (`coord > 1.0f`) or sentinel (`coord < 0.0f`) to a [0..1]
/// screen fraction using `displayExtent`, setting `dirty = true` when migrated.
[[nodiscard]] float resolveHudAxisFraction(float& coord, float displayExtent, float defaultFraction, bool& dirty) noexcept;

} // namespace svplus::client::config
