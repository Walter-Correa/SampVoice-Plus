#pragma once

#include "svplus/client/ActiveSpeakerQueue.hpp"
#include "svplus/client/Platform.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace svplus::client::audio {

struct RecentSpeakerInfo {
    std::uint16_t playerId{0};
    std::string   playerName{};
    std::string   streamName{};              // stream the player was last heard on (empty: unnamed)
    std::uint32_t streamColor{0xFFFFFFFFu};
    bool          speaking{false};           // in the active speaker list right now
    bool          blocked{false};
    bool          connected{true};           // false once the player id no longer carries this name
    std::chrono::steady_clock::time_point lastHeard{};
};

/// "Recently talked": the last players heard on the current server, newest first. Names are
/// captured while they speak, so a player who already left stays listed (and can still be
/// blocked or have the volume changed by name). The audio thread updates it; readers copy it
/// under the owner's lock.
class RecentSpeakerLog {
public:
    static constexpr std::size_t kMaxEntries = 10;
    static constexpr auto        kMaxAge     = std::chrono::minutes(10);

    void clear() noexcept {
        entries_.clear();
        if (!lastPublished_.empty()) {
            lastPublished_.clear();
            ++generation_;
        }
    }

    /// Feeds the current active speaker list. generation() changes whenever the list changes in
    /// a way a host would redraw (order, membership, speaking/blocked/connected/stream), not on
    /// every tick while someone keeps talking.
    void update(std::span<const ActiveSpeakerInfo> active,
                std::chrono::steady_clock::time_point now,
                const IGameState* gameState) {
        for (auto& e : entries_) {
            e.speaking = false;
        }
        // The active list is in start order, so the latest to start talking ends up on top.
        for (const ActiveSpeakerInfo& a : active) {
            // SA-MP names never contain spaces: skip the "Player <id>" placeholder used while a
            // name is unknown (it could not be blocked by name anyway).
            if (a.playerName.empty() || a.playerName.find(' ') != std::string::npos) {
                continue;
            }
            RecentSpeakerInfo info{};
            const auto found = std::find_if(entries_.begin(), entries_.end(), [&](const RecentSpeakerInfo& e) {
                return e.playerName == a.playerName;
            });
            if (found != entries_.end()) {
                info = std::move(*found);
                entries_.erase(found);
            }
            info.playerId    = a.playerId;
            info.playerName  = a.playerName;
            info.streamName  = a.streams.empty() ? a.streamName : a.streams.front().name;
            info.streamColor = a.streams.empty() ? a.streamColor : a.streams.front().color;
            info.blocked     = a.blocked;
            info.connected   = true;
            info.speaking    = true;
            info.lastHeard   = now;
            entries_.insert(entries_.begin(), std::move(info));
        }

        entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [&](const RecentSpeakerInfo& e) {
                           return !e.speaking && (now - e.lastHeard) > kMaxAge;
                       }),
                       entries_.end());
        if (entries_.size() > kMaxEntries) {
            entries_.resize(kMaxEntries);
        }

        if (gameState && (now - lastConnectedCheck_) >= std::chrono::seconds(1)) {
            lastConnectedCheck_ = now;
            for (auto& e : entries_) {
                if (!e.speaking) {
                    nameScratch_.clear();
                    gameState->copyCachedPlayerName(e.playerId, nameScratch_);
                    e.connected = (nameScratch_ == e.playerName);
                }
            }
        }

        if (!sameForDisplay(entries_, lastPublished_)) {
            lastPublished_ = entries_;
            ++generation_;
        }
    }

    [[nodiscard]] const std::vector<RecentSpeakerInfo>& entries() const noexcept { return entries_; }
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }

private:
    [[nodiscard]] static bool sameForDisplay(const std::vector<RecentSpeakerInfo>& a,
                                             const std::vector<RecentSpeakerInfo>& b) noexcept {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            const auto& x = a[i];
            const auto& y = b[i];
            if (x.playerId != y.playerId || x.playerName != y.playerName || x.streamName != y.streamName ||
                x.streamColor != y.streamColor || x.speaking != y.speaking || x.blocked != y.blocked ||
                x.connected != y.connected) {
                return false;
            }
        }
        return true;
    }

    std::vector<RecentSpeakerInfo>        entries_{};
    std::vector<RecentSpeakerInfo>        lastPublished_{};
    std::uint64_t                         generation_{1};
    std::chrono::steady_clock::time_point lastConnectedCheck_{};
    std::string                           nameScratch_{};
};

} // namespace svplus::client::audio
