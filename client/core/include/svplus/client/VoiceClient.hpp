#pragma once

#include "svplus/client/CoreConfig.hpp"
#include "svplus/client/Platform.hpp"
#include "svplus/common/LockFreeQueue.hpp"
#include "svplus/common/Protocol.hpp"
#include "svplus/common/UdpSocket.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace svplus::client::net {

struct LocalSpeakerStreamTag {
    std::uint32_t streamId{0};
    std::uint32_t color{0};
    std::string   name{};
    std::uint8_t  kind{0}; // 0 = global, 1 = positional (SL/DL)

    bool operator==(const LocalSpeakerStreamTag& other) const noexcept = default;
};

/// The voice channels a key opened in this session, learned from the speaker streams the server
/// reports right after each press. Works with SvBindKeyToStream and with scripts that attach the
/// speaker in OnPlayerActivationKeyPress. Channels add up per key by name and type (a key may open
/// a local chat, a phone call or an interior chat depending on where the player is); a key that
/// opened nothing is a key the server uses for something else (a menu, for example). Only keys the
/// server registered for this player are ever listed, and removing a key forgets what it opened.
struct KeyStreamInfo {
    enum class State : std::uint8_t {
        Unknown  = 0, // not pressed yet in this session
        NoStream = 1, // pressed, no voice stream opened
        Streams  = 2, // `streams` holds every channel it opened, in the order first seen
    };
    static constexpr std::size_t kMaxStreamsPerKey = 8; // the least recently opened goes first

    std::uint8_t                       vk{0};
    State                              state{State::Unknown};
    std::vector<LocalSpeakerStreamTag> streams{};
    std::vector<std::uint64_t>         lastUse{}; // per stream, press counter when last opened
    // Where it comes from: 0 = the key was used in this session, 1 = the server's SvBindKeyToStream
    // bindings, 2 = remembered from an earlier session (setRememberedKeyStreams).
    std::uint8_t                       source{0};
};

enum class VoiceDiagnosticState : std::uint8_t {
    Idle = 0,               // Not connected to SA-MP server
    Connecting,             // SA-MP connected; voice handshake in progress
    NoVoiceServer,          // Server did not respond to voice handshake (no plugin?)
    UdpBlocked,             // UDP never answered in this session (UDP port firewalled/NAT?)
    ConnectedMicDisabled,   // Voice connected, microphone disabled in settings
    ConnectedNoMic,         // Voice connected, no microphone enabled/available
    ConnectedMuted,         // Voice connected, muted by server
    ListenerDisabled,       // Voice connected, incoming listening disabled by server
    ConnectedOk,            // Voice connected and ready
    ServerLinkLost          // SA-MP lost the connection to the server and is reconnecting (PC)
};

class VoiceClient {
public:
    static VoiceClient& instance() noexcept;

    void setPlatform(IControlTransport* transport, const IGameState* gameState = nullptr) noexcept {
        transport_ = transport;
        gameState_ = gameState;
    }

    void setServerEndpointInfo(std::string_view host, std::uint32_t ipv4Net, std::uint16_t rakPort, bool microSentInHandshake);
    void handleControlPacket(std::uint16_t packetId, const std::uint8_t* data, std::size_t size);

    /// Thread-safe: called on the dedicated audio thread.
    void sendEncodedVoiceFrame(std::span<const std::uint8_t> opusPacket, std::uint32_t seq);
    void sendKeyEvent(std::uint8_t vkCode, bool pressed);

    /// Executed strictly on the dedicated audio thread (owns udpSocket_ start/stop/TX + RX queue drain).
    void tick(const CoreConfig& cfg, bool sampConnected);
    /// Must be called from the dedicated audio thread (or after audio thread exits).
    void shutdown() noexcept;

    [[nodiscard]] bool                 isVoiceConnected() const noexcept { return pluginInitialized_.load(std::memory_order_acquire); }
    [[nodiscard]] bool                 isServerPlus() const noexcept { return serverIsPlus_.load(std::memory_order_acquire); }
    [[nodiscard]] bool                 isVoiceStatusEnabled() const noexcept { return voiceStatusEnabled_.load(std::memory_order_acquire); }
    [[nodiscard]] bool                 isNearbyListEnabled() const noexcept { return nearbyListEnabled_.load(std::memory_order_acquire); }
    [[nodiscard]] bool                 isAllowToggleMode() const noexcept { return allowToggleMode_.load(std::memory_order_acquire); }
    /// Voice detection talk mode: only where a 1.6.0+ server allows it for this player.
    [[nodiscard]] bool                 isAllowVoiceDetection() const noexcept { return allowVoiceDetection_.load(std::memory_order_acquire); }
    [[nodiscard]] bool                 isVoiceOcclusionEnabled() const noexcept { return voiceOcclusion_.load(std::memory_order_acquire); }
    [[nodiscard]] bool                 isListenerDisabled() const noexcept { return listenerDisabled_.load(std::memory_order_acquire); }
    [[nodiscard]] bool                 acceptsVoiceLatency() const noexcept { return serverAcceptsVoiceLatency_.load(std::memory_order_acquire); }
    bool                               applyPlusServerOptionsPayload(const std::uint8_t* data, std::size_t size) noexcept;
    void                               clearServerOptionsAndVoiceStates() noexcept;
    [[nodiscard]] protocol::PlayerVoiceState playerVoiceState(std::uint16_t playerId) const noexcept {
        if (!voiceStatusEnabled_.load(std::memory_order_acquire) || playerId >= playerVoiceStates_.size()) {
            return protocol::PlayerVoiceState::Ok;
        }
        const std::uint8_t raw = playerVoiceStates_[playerId].load(std::memory_order_acquire);
        if (raw == static_cast<std::uint8_t>(protocol::PlayerVoiceState::NoMicro)) {
            return protocol::PlayerVoiceState::NoMicro;
        }
        if (raw == static_cast<std::uint8_t>(protocol::PlayerVoiceState::CannotHear)) {
            return protocol::PlayerVoiceState::CannotHear;
        }
        return protocol::PlayerVoiceState::Ok;
    }
    [[nodiscard]] float                rttMs() const noexcept { return rttMs_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint16_t        serverUdpPort() const noexcept { return serverUdpPort_.load(std::memory_order_acquire); }
    [[nodiscard]] VoiceDiagnosticState diagnosticState() const noexcept { return diagnosticState_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t        txVoicePackets() const noexcept { return txVoicePackets_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t        rxVoicePackets() const noexcept { return rxVoicePackets_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t        rxQueueDropped() const noexcept { return rxQueueDropped_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::shared_ptr<const std::vector<LocalSpeakerStreamTag>> localSpeakerStreamsSnapshot() const;
    /// Thread-safe. What each key opens: learned when used in this session, else the server's key
    /// bindings (PlusKeyBindings), else what was remembered for this server. Keys with none are absent.
    [[nodiscard]] std::vector<KeyStreamInfo> keyStreamsSnapshot() const;
    /// Thread-safe. Channels remembered for the connected server (PC config or an Android launcher);
    /// used for keys not used yet in this session. Replaced on every call (empty clears).
    void setRememberedKeyStreams(std::vector<KeyStreamInfo> remembered);
    /// Changes whenever keyStreamsSnapshot() may return something different.
    [[nodiscard]] std::uint64_t keyStreamsGeneration() const noexcept { return keyStreamsGen_.load(std::memory_order_acquire); }

    /// PC client (audio thread, before tick()): false while the game thread is frozen. Control packets
    /// are read on the game thread, so the voice handshake cannot finish then; the UDP timers pause
    /// instead of reporting a blocked port.
    void setGameResponding(bool responding) noexcept { gameResponding_ = responding; }
    /// PC client: SA-MP lost the connection to the server (server down or restarting, network drop)
    /// and keeps reconnecting without disconnecting; voice shows that instead of a UDP problem.
    void setServerLinkLost(bool lost) noexcept { serverLinkLost_.store(lost, std::memory_order_release); }
    [[nodiscard]] bool isServerLinkLost() const noexcept { return serverLinkLost_.load(std::memory_order_acquire); }
    /// SvSetPlayerMaxTalkTime cap sent by 1.8.0+ servers (0 = none or unknown).
    [[nodiscard]] std::uint32_t talkLimitMs() const noexcept { return talkLimitMs_.load(std::memory_order_acquire); }
    /// Time left in the current server mute (0 when not muted, untimed or unknown).
    [[nodiscard]] std::uint32_t muteRemainingMs() const noexcept;
    /// Full duration of the current timed server mute (0 when not muted, untimed or unknown).
    [[nodiscard]] std::uint32_t muteTotalMs() const noexcept { return muteTotalMs_.load(std::memory_order_acquire); }

    struct VoiceEffectState {
        bool          supported{false}; // Connected server replicates player voice effects (Plus 1.6.0+)
        bool          allowed{false};   // Server lets this player choose voice effects
        bool          locked{false};    // Server forced current; the player cannot change it
        std::uint8_t  current{0};       // Effect other players hear right now
        std::uint8_t  requested{0};     // Selection stored by the server for this player
        std::uint32_t allowedMask{protocol::kVoiceEffectMaskAll};
    };
    [[nodiscard]] VoiceEffectState voiceEffectState() const noexcept;

    /// Thread-safe. Stores the player's voice effect choice for this game session (never saved) and
    /// sends it to the server from tick(): only the latest choice, at most every 260 ms (the server
    /// accepts 4 per second), and again after a voice reconnect. The server resets it to none when it
    /// blocks that effect; the next PlusVoiceEffectState then updates this value.
    void setDesiredVoiceEffect(std::uint8_t effect) noexcept;
    [[nodiscard]] std::uint8_t desiredVoiceEffect() const noexcept { return voiceFxDesired_.load(std::memory_order_acquire); }

private:
    VoiceClient() = default;
    ~VoiceClient() = default;
    VoiceClient(const VoiceClient&) = delete;
    VoiceClient& operator=(const VoiceClient&) = delete;

    struct QueuedVoicePacket {
        std::uint32_t streamId{0};
        std::uint16_t speakerId{0};
        std::uint32_t seq{0};
        std::uint16_t length{0};
        std::array<std::uint8_t, protocol::kMaxVoicePayloadBytes> payload{};
    };

    void startUdpLoop();
    void stopUdpLoop() noexcept;
    void resetSessionOnAudioThread();
    void clearLocalSpeakerStreams();
    void learnKeyStreams(const std::vector<LocalSpeakerStreamTag>& current);
    void forgetKeyStreams(std::uint8_t vk) noexcept; // vk 0 = every key
    void udpRxThreadFunc();
    void sendKeepAlive() noexcept;
    void sendVoiceEffectSelect(std::uint8_t effect) noexcept;

    mutable std::mutex         endpointMutex_{};
    std::string                serverHost_{};
    std::uint32_t              serverIpv4Net_{0};
    std::uint16_t              rakPort_{0};

    // Pending UDP connect published on game thread -> applied cleanly on audio thread
    std::atomic<bool>          hasPendingConnect_{false};
    svplus::net::UdpEndpoint   pendingEndpoint_{};
    std::uint32_t              pendingServerKey_{0};

    // Owned exclusively by the dedicated audio thread (zero cross-thread socket open/close/send races)
    svplus::net::UdpEndpoint   serverEndpoint_{};
    std::atomic<std::uint64_t> expectedSourcePacked_{0};
    svplus::net::UdpSocket     udpSocket_{};
    std::thread                rxThread_{};
    std::atomic<bool>          rxRunning_{false};

    std::atomic<std::uint32_t>        serverKey_{0};
    std::atomic<std::uint16_t>        serverUdpPort_{0};
    std::atomic<bool>                 pluginInitialized_{false};
    std::atomic<bool>                 serverIsPlus_{false};
    std::atomic<bool>                 voiceStatusEnabled_{false};
    std::atomic<bool>                 nearbyListEnabled_{false};
    std::atomic<bool>                 allowToggleMode_{true};
    std::atomic<bool>                 allowVoiceDetection_{false};
    std::atomic<bool>                 voiceOcclusion_{false};
    std::atomic<bool>                 serverAcceptsVoiceLatency_{false};
    std::atomic<bool>                 listenerDisabled_{false};
    std::array<std::atomic<std::uint8_t>, 1004> playerVoiceStates_{};
    std::atomic<bool>                 voiceFxSupported_{false};
    std::atomic<bool>                 voiceFxStateReceived_{false};
    std::atomic<bool>                 voiceFxAllowed_{false};
    std::atomic<bool>                 voiceFxLocked_{false};
    std::atomic<std::uint8_t>         voiceFxCurrent_{0};
    std::atomic<std::uint8_t>         voiceFxRequested_{0};
    std::atomic<std::uint32_t>        voiceFxMask_{protocol::kVoiceEffectMaskAll};
    std::atomic<std::uint8_t>         voiceFxDesired_{0};
    std::atomic<bool>                 voiceFxSelectPending_{false};       // choice not yet sent
    std::chrono::steady_clock::time_point lastVoiceFxSelectSent_{};      // audio thread only
    std::atomic<bool>                 handshakeMicroSent_{true};
    std::atomic<float>                rttMs_{-1.0f};
    std::atomic<VoiceDiagnosticState> diagnosticState_{VoiceDiagnosticState::Idle};
    std::atomic<std::uint64_t>        txVoicePackets_{0};
    std::atomic<std::uint64_t>        rxVoicePackets_{0};
    std::atomic<std::uint64_t>        rxQueueDropped_{0};

    bool                                  serverMicroSynced_{false};
    bool                                  serverKnownMicro_{false};
    bool                                  wasSampConnected_{false};
    std::chrono::steady_clock::time_point sampConnectTime_{};
    std::chrono::steady_clock::time_point serverInfoTime_{};
    std::uint32_t                         keepAliveBackoffMs_{250};
    std::chrono::steady_clock::time_point lastKeepAlive_{};
    std::chrono::steady_clock::time_point lastPingSent_{};

    std::atomic<std::int64_t>             lastUdpRxMs_{0};
    std::atomic<std::int64_t>             lastUdpSocketErrMs_{0};
    bool                                  udpHealthyOnce_{false};
    bool                                  initialUdpUnreachableErrLogged_{false};
    std::chrono::steady_clock::time_point udpDropStartTime_{};
    bool                                  midSessionUdpDropErrLogged_{false};
    bool                                  gameResponding_{true};               // audio thread only
    std::atomic<bool>                     serverLinkLost_{false};
    std::atomic<std::uint32_t>            talkLimitMs_{0};
    std::atomic<std::int64_t>             muteEndsAtMs_{0}; // steady ms; 0 = no timed mute known
    std::atomic<std::uint32_t>            muteTotalMs_{0};
    bool                                  serverLinkLostLogged_{false};          // audio thread only
    std::chrono::steady_clock::time_point lastTickTime_{};                     // audio thread only

    // Key -> stream learning: the press waits up to kKeyLearnWindow for the server's speaker stream update.
    static constexpr auto kKeyLearnWindow = std::chrono::milliseconds(1200);
    mutable std::mutex                    keyStreamsMutex_{};
    mutable std::vector<KeyStreamInfo>    keyStreams_{};
    std::vector<std::pair<std::uint8_t, std::uint32_t>> keyBindings_{};   // from PlusKeyBindings (this session)
    std::vector<KeyStreamInfo>            rememberedKeyStreams_{};
    mutable std::atomic<std::uint64_t>    keyStreamsGen_{1};
    mutable std::uint8_t                  pendingKey_{0};
    std::chrono::steady_clock::time_point pendingKeyTime_{};
    std::vector<std::uint32_t>            pendingKeyBaseline_{};
    bool                                  pendingKeyLearned_{false};
    bool                                  pendingKeyMuted_{false};
    std::uint64_t                         keyPressCounter_{0};

    mutable std::mutex                                              localSpeakerStreamsMutex_{};
    std::shared_ptr<const std::vector<LocalSpeakerStreamTag>>       localSpeakerStreams_{
        std::make_shared<const std::vector<LocalSpeakerStreamTag>>()};

    svplus::concurrency::SpscQueue<QueuedVoicePacket> rxAudioQueue_{256};

    IControlTransport* transport_{nullptr};
    const IGameState*  gameState_{nullptr};
};

} // namespace svplus::client::net
