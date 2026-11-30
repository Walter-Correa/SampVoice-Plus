#include "svplus/client/VoiceClient.hpp"

#include "svplus/client/CaptureEngine.hpp"
#include "svplus/client/PlaybackEngine.hpp"
#include "svplus/client/Utf8Util.hpp"
#include "svplus/common/Crc32c.hpp"
#include "svplus/common/Logger.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace svplus::client::net {
namespace {

// Server bucket for PlusVoiceEffectSelect is 4/s (burst 4); stay just under it.
constexpr auto kVoiceFxSelectMinInterval = std::chrono::milliseconds(260);

std::int64_t steadyNowMs() noexcept {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

std::string formatEndpointHostPort(const std::string& host, const svplus::net::UdpEndpoint& ep) {
    if (!host.empty()) {
        return host + ":" + std::to_string(ep.portHost);
    }
    const auto* b = reinterpret_cast<const std::uint8_t*>(&ep.ipv4Net);
    char buf[48]{};
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u:%u",
                  static_cast<unsigned>(b[0]),
                  static_cast<unsigned>(b[1]),
                  static_cast<unsigned>(b[2]),
                  static_cast<unsigned>(b[3]),
                  static_cast<unsigned>(ep.portHost));
    return buf;
}

std::uint64_t steadyNowUs() noexcept {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(now).count());
}

std::string extractNullTerminatedString(const std::uint8_t* ptr, std::size_t maxLen) {
    if (!ptr || maxLen == 0) {
        return {};
    }
    const void* nul = std::memchr(ptr, '\0', maxLen);
    const std::size_t len = nul ? static_cast<std::size_t>(static_cast<const std::uint8_t*>(nul) - ptr) : maxLen;
    return std::string(reinterpret_cast<const char*>(ptr), len);
}

std::string decodeStreamName(const IGameState* gameState, const std::uint8_t* ptr, std::size_t maxLen) {
    const std::string raw = extractNullTerminatedString(ptr, maxLen);
    std::string out;
    if (gameState) {
        gameState->decodeLegacyText(raw, out);
    } else {
        util::ensureUtf8FallbackInto(raw, out);
    }
    return out;
}

constexpr std::uint64_t packEndpoint(const svplus::net::UdpEndpoint& ep) noexcept {
    return (static_cast<std::uint64_t>(ep.ipv4Net) << 16) | static_cast<std::uint64_t>(ep.portHost);
}

} // namespace

VoiceClient& VoiceClient::instance() noexcept {
    static auto* inst = new VoiceClient();
    return *inst;
}

void VoiceClient::setServerEndpointInfo(std::string_view host, std::uint32_t ipv4Net, std::uint16_t rakPort, bool microSentInHandshake) {
    handshakeMicroSent_.store(microSentInHandshake, std::memory_order_release);
    if (rakPort == 0 && host.empty()) {
        return;
    }
    std::lock_guard lock(endpointMutex_);
    if (!host.empty()) {
        serverHost_ = std::string(host);
    }
    if (ipv4Net != 0 && ipv4Net != 0xFFFFFFFFu) {
        serverIpv4Net_ = ipv4Net;
    }
    if (rakPort != 0) {
        rakPort_ = rakPort;
    }
}

void VoiceClient::startUdpLoop() {
    stopUdpLoop();
    if (!udpSocket_.Open({.recvBufferBytes = 512 * 1024, .sendBufferBytes = 512 * 1024, .nonBlocking = true, .reportConnReset = true})) {
        SVPLUS_LOG_ERR_CAT("net", "Failed to open client UDP voice socket");
        return;
    }
    if (!udpSocket_.Bind(0, 0)) {
        SVPLUS_LOG_ERR_CAT("net", "Failed to bind client UDP voice socket");
        udpSocket_.Close();
        return;
    }
    rxRunning_.store(true, std::memory_order_release);
    rxThread_ = std::thread(&VoiceClient::udpRxThreadFunc, this);
    SVPLUS_LOG_INF_CAT("net", "UDP voice socket bound and RX thread started");
    sendKeepAlive();
}

void VoiceClient::stopUdpLoop() noexcept {
    rxRunning_.store(false, std::memory_order_release);
    if (rxThread_.joinable()) {
        if (isProcessShuttingDown()) {
            rxThread_.detach();
        } else {
            rxThread_.join(); // Safe: WaitReadable wakes in <= 80 ms, then audio thread closes socket
        }
    }
    udpSocket_.Close();
}

void VoiceClient::udpRxThreadFunc() {
    std::array<std::uint8_t, protocol::kMaxUdpPacketSize> buf{};
    svplus::net::UdpEndpoint from{};

    while (rxRunning_.load(std::memory_order_acquire) && !isProcessShuttingDown()) {
        const int ready = udpSocket_.WaitReadable(80);
        if (ready < 0) {
            if (rxRunning_.load(std::memory_order_acquire) && !isProcessShuttingDown()) {
                lastUdpSocketErrMs_.store(steadyNowMs(), std::memory_order_release);
                // Drain pending ICMP socket error so WSAPoll does not busy-spin on POLLERR.
                udpSocket_.RecvFrom(buf.data(), buf.size(), from);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            continue;
        }
        if (ready == 0) {
            continue;
        }
        while (rxRunning_.load(std::memory_order_acquire) && !isProcessShuttingDown()) {
            const int recvd = udpSocket_.RecvFrom(buf.data(), buf.size(), from);
            if (recvd < 0) {
                lastUdpSocketErrMs_.store(steadyNowMs(), std::memory_order_release);
                break;
            }
            if (recvd == 0) {
                break;
            }

            // Strictly drop any UDP datagram not originating from the connected voice server endpoint
            const std::uint64_t expected = expectedSourcePacked_.load(std::memory_order_acquire);
            if (expected == 0 || packEndpoint(from) != expected) {
                continue;
            }

            if (static_cast<std::size_t>(recvd) < sizeof(protocol::VoicePacketHeader)) {
                continue;
            }

            protocol::VoicePacketHeader hdr{};
            std::memcpy(&hdr, buf.data(), sizeof(hdr));
            if (!crypto::VerifyVoiceHeaderHash(hdr)) {
                continue;
            }
            lastUdpRxMs_.store(steadyNowMs(), std::memory_order_release);
            if (hdr.packet != static_cast<std::uint32_t>(protocol::VoicePacketType::VoicePacket)) {
                continue;
            }
            if (hdr.length > protocol::kMaxVoicePayloadBytes ||
                static_cast<std::size_t>(recvd) < sizeof(hdr) + hdr.length) {
                continue;
            }

            QueuedVoicePacket item;
            item.streamId  = hdr.stream;
            item.speakerId = hdr.sender;
            item.seq       = hdr.packid;
            item.length    = hdr.length;
            if (hdr.length > 0) {
                std::memcpy(item.payload.data(), buf.data() + sizeof(hdr), hdr.length);
            }
            if (rxAudioQueue_.TryPush(item)) {
                rxVoicePackets_.fetch_add(1, std::memory_order_relaxed);
            } else {
                rxQueueDropped_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
}

void VoiceClient::sendKeepAlive() noexcept {
    const std::uint32_t key = serverKey_.load(std::memory_order_acquire);
    if (!key || !udpSocket_.IsOpen() || serverEndpoint_.portHost == 0 || serverEndpoint_.ipv4Net == 0) {
        return;
    }

    protocol::VoicePacketHeader hdr{};
    hdr.svrkey = key;
    hdr.packet = static_cast<std::uint32_t>(protocol::VoicePacketType::KeepAlive);
    hdr.hash   = crypto::ComputeVoiceHeaderHash(hdr);
    if (udpSocket_.SendTo(serverEndpoint_, &hdr, sizeof(hdr)) < 0) {
        lastUdpSocketErrMs_.store(steadyNowMs(), std::memory_order_release);
    }
    lastKeepAlive_ = std::chrono::steady_clock::now();
}

void VoiceClient::sendEncodedVoiceFrame(std::span<const std::uint8_t> opusPacket, std::uint32_t seq) {
    const std::uint32_t key = serverKey_.load(std::memory_order_acquire);
    if (!key || !udpSocket_.IsOpen() || serverEndpoint_.portHost == 0 || serverEndpoint_.ipv4Net == 0 ||
        opusPacket.size() > protocol::kMaxVoicePayloadBytes) {
        return;
    }

    std::array<std::uint8_t, protocol::kMaxUdpPacketSize> outBuf{};
    protocol::VoicePacketHeader hdr{};
    hdr.svrkey = key;
    hdr.packet = static_cast<std::uint32_t>(protocol::VoicePacketType::VoicePacket);
    hdr.stream = 0;
    hdr.sender = 0;
    hdr.length = static_cast<std::uint16_t>(opusPacket.size());
    hdr.packid = seq;
    hdr.hash   = crypto::ComputeVoiceHeaderHash(hdr);

    std::memcpy(outBuf.data(), &hdr, sizeof(hdr));
    if (!opusPacket.empty()) {
        std::memcpy(outBuf.data() + sizeof(hdr), opusPacket.data(), opusPacket.size());
    }
    if (udpSocket_.SendTo(serverEndpoint_, outBuf.data(), sizeof(hdr) + opusPacket.size()) > 0) {
        txVoicePackets_.fetch_add(1, std::memory_order_relaxed);
    }
}

void VoiceClient::sendKeyEvent(std::uint8_t vkCode, bool pressed) {
    if (!transport_) {
        return;
    }
    if (pressed) {
        // Remember the press so the next speaker stream update tells which streams this key opens.
        std::vector<std::uint32_t> baseline;
        if (const auto current = localSpeakerStreamsSnapshot()) {
            baseline.reserve(current->size());
            for (const auto& tag : *current) {
                baseline.push_back(tag.streamId);
            }
        }
        const bool muted = audio::CaptureEngine::instance().isServerMuted();
        {
            std::lock_guard lock(keyStreamsMutex_);
            pendingKey_         = vkCode;
            ++keyPressCounter_;
            pendingKeyTime_     = std::chrono::steady_clock::now();
            pendingKeyBaseline_ = std::move(baseline);
            pendingKeyLearned_  = false;
            pendingKeyMuted_    = muted;
        }
        const protocol::PressKeyPacket pkt{vkCode};
        (void)transport_->send(static_cast<std::uint16_t>(protocol::ControlPacketType::PressKey),
                               &pkt, sizeof(pkt));
    } else {
        const protocol::ReleaseKeyPacket pkt{vkCode};
        (void)transport_->send(static_cast<std::uint16_t>(protocol::ControlPacketType::ReleaseKey),
                               &pkt, sizeof(pkt));
    }
}

void VoiceClient::handleControlPacket(std::uint16_t packetId, const std::uint8_t* data, std::size_t size) {
    using CPT = protocol::ControlPacketType;
    auto& playback = audio::PlaybackEngine::instance();
    auto& capture  = audio::CaptureEngine::instance();

    switch (static_cast<CPT>(packetId)) {
        case CPT::ServerInfo: {
            if (size < sizeof(protocol::ServerInfoPacket)) break;
            protocol::ServerInfoPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));

            svplus::net::UdpEndpoint ep{};
            std::string hostLog;
            {
                std::lock_guard lock(endpointMutex_);
                hostLog = serverHost_;
                if (serverIpv4Net_ != 0 && serverIpv4Net_ != 0xFFFFFFFFu) {
                    ep.ipv4Net  = serverIpv4Net_;
                    ep.portHost = pkt.serverPort;
                } else if (!serverHost_.empty()) {
                    svplus::net::UdpEndpoint::FromString(serverHost_, pkt.serverPort, ep);
                }
                if (ep.ipv4Net != 0 && ep.portHost != 0) {
                    pendingEndpoint_  = ep;
                    pendingServerKey_ = pkt.serverKey;
                    hasPendingConnect_.store(true, std::memory_order_release);
                }
            }

            if (ep.ipv4Net != 0 && ep.portHost != 0) {
                pluginInitialized_.store(false, std::memory_order_release);
                serverIsPlus_.store(false, std::memory_order_release);
                clearServerOptionsAndVoiceStates();
                serverMicroSynced_ = false;
                clearLocalSpeakerStreams();
                capture.requestBitrate(protocol::kDefaultBitrate, false);
                serverUdpPort_.store(ep.portHost, std::memory_order_release);
                SVPLUS_LOG_INF_CAT("net", "Control[ServerInfo] endpoint=%s:%u key=0x%08X",
                                   hostLog.c_str(), static_cast<unsigned>(pkt.serverPort), pkt.serverKey);
            } else {
                SVPLUS_LOG_WRN_CAT("net", "Control[ServerInfo] received but server IPv4 is unavailable");
            }
            break;
        }
        case CPT::PluginInit: {
            if (size < sizeof(protocol::PluginInitPacket)) break;
            protocol::PluginInitPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            capture.setServerMuted(pkt.mute != 0);
            capture.requestBitrate(pkt.bitrate, true);
            pluginInitialized_.store(true, std::memory_order_release);
            SVPLUS_LOG_INF_CAT("net", "Control[PluginInit] bitrate=%u muted=%u",
                               pkt.bitrate, static_cast<unsigned>(pkt.mute));
            break;
        }
        case CPT::MuteEnable:
            capture.setServerMuted(true);
            SVPLUS_LOG_INF_CAT("net", "Control[MuteEnable]");
            break;
        case CPT::MuteDisable:
            capture.setServerMuted(false);
            muteEndsAtMs_.store(0, std::memory_order_release);
            muteTotalMs_.store(0, std::memory_order_release);
            SVPLUS_LOG_INF_CAT("net", "Control[MuteDisable]");
            break;
        case CPT::PlusMuteKeyLatch:
            capture.latchPressedKeysForMute();
            SVPLUS_LOG_INF_CAT("net", "Control[PlusMuteKeyLatch]");
            break;
        case CPT::StartRecord:
            capture.setServerRecordActive(true);
            SVPLUS_LOG_INF_CAT("net", "Control[StartRecord]");
            break;
        case CPT::StopRecord:
            capture.setServerRecordActive(false);
            SVPLUS_LOG_INF_CAT("net", "Control[StopRecord]");
            break;
        case CPT::AddKey: {
            if (size < sizeof(protocol::AddKeyPacket)) break;
            protocol::AddKeyPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            capture.addActivationKey(pkt.keyId);
            SVPLUS_LOG_INF_CAT("net", "Control[AddKey] vk=0x%02X", static_cast<unsigned>(pkt.keyId));
            break;
        }
        case CPT::RemoveKey: {
            if (size < sizeof(protocol::RemoveKeyPacket)) break;
            protocol::RemoveKeyPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            capture.removeActivationKey(pkt.keyId);
            forgetKeyStreams(pkt.keyId);
            SVPLUS_LOG_INF_CAT("net", "Control[RemoveKey] vk=0x%02X", static_cast<unsigned>(pkt.keyId));
            break;
        }
        case CPT::RemoveAllKeys:
            capture.clearActivationKeys();
            forgetKeyStreams(0u);
            SVPLUS_LOG_INF_CAT("net", "Control[RemoveAllKeys]");
            break;
        case CPT::CreateGStream: {
            if (size < sizeof(protocol::CreateGStreamPacket)) break;
            protocol::CreateGStreamPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            const std::string name = decodeStreamName(gameState_, data + sizeof(pkt), size - sizeof(pkt));
            playback.createStream(pkt.stream, audio::StreamKind::Global, 0, 0.0f, {}, pkt.color, name);
            break;
        }
        case CPT::CreateLPStream: {
            if (size < sizeof(protocol::CreateLPStreamPacket)) break;
            protocol::CreateLPStreamPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            const std::string name = decodeStreamName(gameState_, data + sizeof(pkt), size - sizeof(pkt));
            playback.createStream(pkt.stream, audio::StreamKind::LocalAtPoint, 0,
                                  pkt.distance, pkt.position, pkt.color, name);
            break;
        }
        case CPT::CreateLStreamAtVehicle:
        case CPT::CreateLStreamAtPlayer:
        case CPT::CreateLStreamAtObject: {
            if (size < sizeof(protocol::CreateLStreamAtPacket)) break;
            protocol::CreateLStreamAtPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            const std::string name = decodeStreamName(gameState_, data + sizeof(pkt), size - sizeof(pkt));
            audio::StreamKind kind = audio::StreamKind::LocalAtPlayer;
            if (static_cast<CPT>(packetId) == CPT::CreateLStreamAtVehicle) {
                kind = audio::StreamKind::LocalAtVehicle;
            } else if (static_cast<CPT>(packetId) == CPT::CreateLStreamAtObject) {
                kind = audio::StreamKind::LocalAtObject;
            }
            playback.createStream(pkt.stream, kind, pkt.target, pkt.distance, {}, pkt.color, name);
            break;
        }
        case CPT::UpdateLStreamDistance: {
            if (size < sizeof(protocol::UpdateLStreamDistancePacket)) break;
            protocol::UpdateLStreamDistancePacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            playback.updateStreamDistance(pkt.stream, pkt.distance);
            break;
        }
        case CPT::UpdateLPStreamPosition: {
            if (size < sizeof(protocol::UpdateLPStreamPositionPacket)) break;
            protocol::UpdateLPStreamPositionPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            playback.updateStreamPosition(pkt.stream, pkt.position);
            break;
        }
        case CPT::DeleteStream: {
            if (size < sizeof(protocol::DeleteStreamPacket)) break;
            protocol::DeleteStreamPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            playback.deleteStream(pkt.stream);
            break;
        }
        case CPT::SetStreamParameter: {
            if (size < sizeof(protocol::SetStreamParameterPacket)) break;
            protocol::SetStreamParameterPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            playback.setStreamParameter(pkt.stream, pkt.parameter, pkt.value);
            break;
        }
        case CPT::SlideStreamParameter: {
            if (size < sizeof(protocol::SlideStreamParameterPacket)) break;
            protocol::SlideStreamParameterPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            playback.slideStreamParameter(pkt.stream, pkt.parameter, pkt.startValue, pkt.endValue, pkt.timeMs);
            break;
        }
        case CPT::CreateEffect: {
            if (size < sizeof(protocol::CreateEffectPacket)) break;
            protocol::CreateEffectPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            audio::StreamEffectSpec spec;
            spec.effectId   = pkt.effect;
            spec.effectType = pkt.number;
            spec.priority   = pkt.priority;
            if (size > sizeof(pkt)) {
                spec.paramBytes.assign(data + sizeof(pkt), data + size);
            }
            playback.createEffect(pkt.stream, spec);
            break;
        }
        case CPT::DeleteEffect: {
            if (size < sizeof(protocol::DeleteEffectPacket)) break;
            protocol::DeleteEffectPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            playback.deleteEffect(pkt.stream, pkt.effect);
            break;
        }
        case CPT::PlusCapabilities: {
            if (size < sizeof(protocol::PlusCapabilitiesPacket)) break;
            protocol::PlusCapabilitiesPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            serverIsPlus_.store(true, std::memory_order_release);
            const bool acceptsLatency =
                (pkt.serverCapabilities & static_cast<std::uint32_t>(protocol::PlusCapabilityFlags::VoiceLatency)) != 0u;
            serverAcceptsVoiceLatency_.store(acceptsLatency, std::memory_order_release);
            voiceFxSupported_.store(
                (pkt.serverCapabilities & static_cast<std::uint32_t>(protocol::PlusCapabilityFlags::VoiceEffects)) != 0u,
                std::memory_order_release);
            SVPLUS_LOG_INF_CAT("net", "Control[PlusCapabilities] SampVoice Plus server (voice protocol v12) flags=0x%X frameMs=%u",
                               pkt.serverCapabilities, pkt.recommendedFrameMs);
            break;
        }
        case CPT::PlusTelemetryPong: {
            if (size < sizeof(protocol::PlusTelemetryPongPacket)) break;
            protocol::PlusTelemetryPongPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            const std::uint64_t nowUs = steadyNowUs();
            if (nowUs >= pkt.clientTimestampUs) {
                const float ms = static_cast<float>(nowUs - pkt.clientTimestampUs) / 1000.0f;
                rttMs_.store(ms, std::memory_order_release);
            }
            break;
        }
        case CPT::PlusListenerState: {
            if (size < sizeof(protocol::PlusListenerStatePacket)) break;
            protocol::PlusListenerStatePacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            const bool disabled = (pkt.enabled == 0);
            listenerDisabled_.store(disabled, std::memory_order_release);
            playback.setListenerDisabled(disabled);
            SVPLUS_LOG_INF_CAT("net", "Control[PlusListenerState] enabled=%d", disabled ? 0 : 1);
            break;
        }
        case CPT::PlusStreamIcon: {
            if (size < sizeof(protocol::PlusStreamIconPacket)) break;
            protocol::PlusStreamIconPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            playback.setStreamIcon(pkt.stream, static_cast<protocol::StreamIconId>(pkt.iconId));
            SVPLUS_LOG_INF_CAT("net", "Control[PlusStreamIcon] stream=0x%08X icon=%u",
                               pkt.stream, static_cast<unsigned>(pkt.iconId));
            break;
        }
        case CPT::PlusSpeakerStreams: {
            if (size < sizeof(protocol::PlusSpeakerStreamsPacket)) break;
            protocol::PlusSpeakerStreamsPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            std::vector<LocalSpeakerStreamTag> parsed;
            parsed.reserve(pkt.count);
            std::size_t off = sizeof(protocol::PlusSpeakerStreamsPacket);
            for (std::uint16_t i = 0; i < pkt.count; ++i) {
                if (off + sizeof(protocol::PlusSpeakerStreamEntryHeader) > size) {
                    break;
                }
                protocol::PlusSpeakerStreamEntryHeader eh{};
                std::memcpy(&eh, data + off, sizeof(eh));
                off += sizeof(eh);
                if (off + eh.nameLen > size) {
                    break;
                }
                std::string name = decodeStreamName(gameState_, data + off, eh.nameLen);
                off += eh.nameLen;
                parsed.push_back(LocalSpeakerStreamTag{eh.streamId, eh.color, std::move(name), eh.kind});
            }

            bool changed = false;
            {
                std::lock_guard lock(localSpeakerStreamsMutex_);
                if (!localSpeakerStreams_ || *localSpeakerStreams_ != parsed) {
                    localSpeakerStreams_ = std::make_shared<const std::vector<LocalSpeakerStreamTag>>(parsed);
                    changed = true;
                }
            }
            if (changed) {
                std::string desc;
                for (const auto& tag : parsed) {
                    if (tag.name.empty()) {
                        continue;
                    }
                    if (!desc.empty()) {
                        desc += ", ";
                    }
                    desc += "[" + tag.name + (tag.kind != 0 ? " (pos)]" : " (global)]");
                }
                if (desc.empty()) {
                    desc = parsed.empty() ? "(none)" : "(unnamed)";
                }
                SVPLUS_LOG_INF_CAT("net", "Local speaker streams: %s", desc.c_str());
            }
            learnKeyStreams(parsed);
            break;
        }
        case CPT::PlusServerOptions: {
            (void)applyPlusServerOptionsPayload(data, size);
            break;
        }
        case CPT::PlusPlayerVoiceState: {
            if (size < sizeof(protocol::PlusPlayerVoiceStatePacket)) break;
            if (!voiceStatusEnabled_.load(std::memory_order_acquire)) break;
            protocol::PlusPlayerVoiceStatePacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            std::size_t off = sizeof(protocol::PlusPlayerVoiceStatePacket);
            for (std::uint16_t i = 0; i < pkt.count; ++i) {
                if (off + sizeof(protocol::PlusPlayerVoiceStateEntry) > size) {
                    break;
                }
                protocol::PlusPlayerVoiceStateEntry entry{};
                std::memcpy(&entry, data + off, sizeof(entry));
                off += sizeof(entry);
                if (entry.playerId < playerVoiceStates_.size()) {
                    const std::uint8_t norm = (entry.state <= static_cast<std::uint8_t>(protocol::PlayerVoiceState::CannotHear))
                        ? entry.state
                        : 0u;
                    playerVoiceStates_[entry.playerId].store(norm, std::memory_order_release);
                }
            }
            break;
        }
        case CPT::PlusStreamInfo: {
            if (size < sizeof(protocol::PlusStreamInfoPacket)) break;
            protocol::PlusStreamInfoPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            const std::string name = decodeStreamName(gameState_, data + sizeof(pkt), size - sizeof(pkt));
            playback.updateStreamInfo(pkt.stream, pkt.color, name);
            {
                std::lock_guard lock(localSpeakerStreamsMutex_);
                if (localSpeakerStreams_) {
                    bool anyChanged = false;
                    for (const auto& tag : *localSpeakerStreams_) {
                        if (tag.streamId == pkt.stream && (tag.color != pkt.color || tag.name != name)) {
                            anyChanged = true;
                            break;
                        }
                    }
                    if (anyChanged) {
                        auto updated = std::make_shared<std::vector<LocalSpeakerStreamTag>>(*localSpeakerStreams_);
                        for (auto& tag : *updated) {
                            if (tag.streamId == pkt.stream) {
                                tag.color = pkt.color;
                                tag.name = name;
                            }
                        }
                        localSpeakerStreams_ = std::move(updated);
                    }
                }
            }
            SVPLUS_LOG_INF_CAT("net", "Control[PlusStreamInfo] stream=0x%08X color=0x%08X name='%s'",
                               pkt.stream, pkt.color, name.c_str());
            break;
        }
        case CPT::PlusVoiceEffectState: {
            if (size < sizeof(protocol::PlusVoiceEffectStatePacket)) break;
            protocol::PlusVoiceEffectStatePacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            const std::uint8_t current   = protocol::IsValidVoiceEffect(pkt.current) ? pkt.current : std::uint8_t{0};
            const std::uint8_t requested = protocol::IsValidVoiceEffect(pkt.requested) ? pkt.requested : std::uint8_t{0};
            voiceFxSupported_.store(true, std::memory_order_release);
            voiceFxAllowed_.store(pkt.allowed != 0, std::memory_order_release);
            voiceFxLocked_.store(pkt.locked != 0, std::memory_order_release);
            voiceFxCurrent_.store(current, std::memory_order_release);
            voiceFxRequested_.store(requested, std::memory_order_release);
            voiceFxMask_.store(pkt.allowedMask, std::memory_order_release);
            capture.setMonitorVoiceEffect(current);
            const bool firstState = !voiceFxStateReceived_.exchange(true, std::memory_order_acq_rel);
            SVPLUS_LOG_INF_CAT("net", "Control[PlusVoiceEffectState] allowed=%u locked=%u current=%s requested=%s mask=0x%08X",
                               static_cast<unsigned>(pkt.allowed != 0), static_cast<unsigned>(pkt.locked != 0),
                               audio::voiceFxKey(current), audio::voiceFxKey(requested), pkt.allowedMask);
            const std::uint8_t desired = voiceFxDesired_.load(std::memory_order_acquire);
            if (firstState) {
                // New voice session (reconnect within the same game session): send this session's choice.
                if (desired != requested) {
                    voiceFxSelectPending_.store(true, std::memory_order_release);
                }
            } else if (desired != requested && !voiceFxSelectPending_.load(std::memory_order_acquire)) {
                // After the first sync the server owns the choice: it answers every selection and resets
                // it to none when it blocks that effect (or all effects), so follow it (unless a newer
                // choice is still waiting to be sent).
                voiceFxDesired_.store(requested, std::memory_order_release);
                SVPLUS_LOG_INF_CAT("net", "Voice effect choice set by the server: %s -> %s",
                                   audio::voiceFxKey(desired), audio::voiceFxKey(requested));
            }
            break;
        }
        case CPT::PlusPlayerVoiceEffects: {
            if (size < sizeof(protocol::PlusPlayerVoiceEffectsPacket)) break;
            protocol::PlusPlayerVoiceEffectsPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            std::size_t off = sizeof(protocol::PlusPlayerVoiceEffectsPacket);
            for (std::uint16_t i = 0; i < pkt.count; ++i) {
                if (off + sizeof(protocol::PlusPlayerVoiceEffectEntry) > size) {
                    break;
                }
                protocol::PlusPlayerVoiceEffectEntry entry{};
                std::memcpy(&entry, data + off, sizeof(entry));
                off += sizeof(entry);
                playback.setPlayerVoiceEffect(entry.playerId, entry.effect);
            }
            if (pkt.count == 1u && size >= sizeof(pkt) + sizeof(protocol::PlusPlayerVoiceEffectEntry)) {
                protocol::PlusPlayerVoiceEffectEntry entry{};
                std::memcpy(&entry, data + sizeof(pkt), sizeof(entry));
                SVPLUS_LOG_INF_CAT("net", "Control[PlusPlayerVoiceEffects] player=%u effect=%s",
                                   static_cast<unsigned>(entry.playerId), audio::voiceFxKey(entry.effect));
            } else {
                SVPLUS_LOG_INF_CAT("net", "Control[PlusPlayerVoiceEffects] snapshot entries=%u",
                                   static_cast<unsigned>(pkt.count));
            }
            break;
        }
        case CPT::PlusStreamRadioClicks: {
            if (size < sizeof(protocol::PlusStreamRadioClicksPacket)) break;
            protocol::PlusStreamRadioClicksPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            playback.setStreamRadioClicks(pkt.stream, pkt.enabled != 0);
            SVPLUS_LOG_INF_CAT("net", "Control[PlusStreamRadioClicks] stream=0x%08X enabled=%u",
                               pkt.stream, static_cast<unsigned>(pkt.enabled != 0));
            break;
        }
        case CPT::PlusStreamVoiceEffect: {
            if (size < sizeof(protocol::PlusStreamVoiceEffectPacket)) break;
            protocol::PlusStreamVoiceEffectPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            if (!protocol::IsValidVoiceEffect(pkt.effect)) {
                SVPLUS_LOG_WRN_CAT("net", "Control[PlusStreamVoiceEffect] stream=0x%08X invalid effect=%u ignored",
                                   pkt.stream, static_cast<unsigned>(pkt.effect));
                break;
            }
            playback.setStreamVoiceEffect(pkt.stream, pkt.effect);
            SVPLUS_LOG_INF_CAT("net", "Control[PlusStreamVoiceEffect] stream=0x%08X effect=%s",
                               pkt.stream, audio::voiceFxKey(pkt.effect));
            break;
        }
        case CPT::PlusKeyBindings: {
            if (size < sizeof(protocol::PlusKeyBindingsPacket)) break;
            protocol::PlusKeyBindingsPacket hdr{};
            std::memcpy(&hdr, data, sizeof(hdr));
            const std::size_t need = sizeof(hdr) + std::size_t{hdr.count} * sizeof(protocol::PlusKeyBindingEntry);
            if (size < need) {
                SVPLUS_LOG_WRN_CAT("net", "Control[PlusKeyBindings] truncated (%zu bytes for %u bindings) ignored",
                                   size, static_cast<unsigned>(hdr.count));
                break;
            }
            std::vector<std::pair<std::uint8_t, std::uint32_t>> parsed;
            parsed.reserve(hdr.count);
            for (std::size_t i = 0; i < hdr.count; ++i) {
                protocol::PlusKeyBindingEntry entry{};
                std::memcpy(&entry, data + sizeof(hdr) + i * sizeof(entry), sizeof(entry));
                parsed.emplace_back(entry.key, entry.stream);
            }
            {
                std::lock_guard lock(keyStreamsMutex_);
                keyBindings_ = std::move(parsed);
            }
            keyStreamsGen_.fetch_add(1, std::memory_order_acq_rel);
            SVPLUS_LOG_INF_CAT("net", "Control[PlusKeyBindings] %u key binding(s)", static_cast<unsigned>(hdr.count));
            break;
        }
        case CPT::PlusTalkLimit: {
            if (size < sizeof(protocol::PlusTalkLimitPacket)) break;
            protocol::PlusTalkLimitPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            talkLimitMs_.store(pkt.maxTalkMs, std::memory_order_release);
            SVPLUS_LOG_INF_CAT("net", "Control[PlusTalkLimit] %u ms", pkt.maxTalkMs);
            break;
        }
        case CPT::PlusMuteInfo: {
            if (size < sizeof(protocol::PlusMuteInfoPacket)) break;
            protocol::PlusMuteInfoPacket pkt{};
            std::memcpy(&pkt, data, sizeof(pkt));
            muteTotalMs_.store(pkt.remainingMs, std::memory_order_release);
            muteEndsAtMs_.store(pkt.remainingMs > 0u ? steadyNowMs() + static_cast<std::int64_t>(pkt.remainingMs) : 0,
                                std::memory_order_release);
            SVPLUS_LOG_INF_CAT("net", "Control[PlusMuteInfo] %u ms", pkt.remainingMs);
            break;
        }
        default:
            break;
    }
}

std::uint32_t VoiceClient::muteRemainingMs() const noexcept {
    const std::int64_t endsAt = muteEndsAtMs_.load(std::memory_order_acquire);
    if (endsAt <= 0) {
        return 0u;
    }
    const std::int64_t left = endsAt - steadyNowMs();
    return left > 0 ? static_cast<std::uint32_t>(left) : 0u;
}

VoiceClient::VoiceEffectState VoiceClient::voiceEffectState() const noexcept {
    VoiceEffectState st{};
    st.supported   = voiceFxSupported_.load(std::memory_order_acquire) && pluginInitialized_.load(std::memory_order_acquire);
    st.allowed     = voiceFxAllowed_.load(std::memory_order_acquire);
    st.locked      = voiceFxLocked_.load(std::memory_order_acquire);
    st.current     = voiceFxCurrent_.load(std::memory_order_acquire);
    st.requested   = voiceFxRequested_.load(std::memory_order_acquire);
    st.allowedMask = voiceFxMask_.load(std::memory_order_acquire);
    return st;
}

void VoiceClient::setDesiredVoiceEffect(std::uint8_t effect) noexcept {
    const std::uint8_t sanitized = protocol::IsValidVoiceEffect(effect) ? effect : std::uint8_t{0};
    const std::uint8_t prev = voiceFxDesired_.exchange(sanitized, std::memory_order_acq_rel);
    if (prev != sanitized && voiceFxStateReceived_.load(std::memory_order_acquire)) {
        voiceFxSelectPending_.store(true, std::memory_order_release); // sent from tick()
    }
}

void VoiceClient::sendVoiceEffectSelect(std::uint8_t effect) noexcept {
    if (!transport_) {
        return;
    }
    const protocol::PlusVoiceEffectSelectPacket pkt{effect};
    (void)transport_->send(static_cast<std::uint16_t>(protocol::ControlPacketType::PlusVoiceEffectSelect),
                           &pkt, sizeof(pkt));
    SVPLUS_LOG_INF_CAT("net", "Voice effect selection sent: %s", audio::voiceFxKey(effect));
}

void VoiceClient::tick(const CoreConfig& cfg, bool sampConnected) {
    if (!sampConnected) {
        const bool hadSession =
            wasSampConnected_ ||
            pluginInitialized_.load(std::memory_order_acquire) ||
            serverKey_.load(std::memory_order_acquire) != 0 ||
            udpSocket_.IsOpen();
        wasSampConnected_ = false;
        sampConnectTime_  = {};
        diagnosticState_.store(VoiceDiagnosticState::Idle, std::memory_order_release);
        // Voice effects last for one game session: the next connection starts with none.
        voiceFxDesired_.store(0u, std::memory_order_release);
        voiceFxSelectPending_.store(false, std::memory_order_release);
        clearLocalSpeakerStreams();
        clearServerOptionsAndVoiceStates();
        if (hadSession) {
            resetSessionOnAudioThread();
        }
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    if (!gameResponding_ && lastTickTime_.time_since_epoch().count() != 0 && now > lastTickTime_) {
        // A frozen game cannot read the server's replies (they arrive with the game's own packets), so
        // the time it spends frozen does not count towards "UDP unreachable" / "UDP lost".
        const auto frozen = now - lastTickTime_;
        if (serverInfoTime_.time_since_epoch().count() != 0) {
            serverInfoTime_ += frozen;
        }
        if (udpDropStartTime_.time_since_epoch().count() != 0) {
            udpDropStartTime_ += frozen;
        }
    }
    lastTickTime_ = now;
    if (!wasSampConnected_) {
        wasSampConnected_    = true;
        sampConnectTime_     = now;
        serverInfoTime_      = {};
        keepAliveBackoffMs_  = 250;
    }

    // Voice effect selection: only the latest choice, spaced to the server's 4/s limit so none is dropped.
    if (voiceFxSelectPending_.load(std::memory_order_acquire) &&
        voiceFxStateReceived_.load(std::memory_order_acquire) &&
        (now - lastVoiceFxSelectSent_) >= kVoiceFxSelectMinInterval &&
        voiceFxSelectPending_.exchange(false, std::memory_order_acq_rel)) {
        lastVoiceFxSelectSent_ = now;
        sendVoiceEffectSelect(voiceFxDesired_.load(std::memory_order_acquire));
    }

    if (hasPendingConnect_.exchange(false, std::memory_order_acq_rel)) {
        svplus::net::UdpEndpoint ep{};
        std::uint32_t key = 0;
        {
            std::lock_guard lock(endpointMutex_);
            ep  = pendingEndpoint_;
            key = pendingServerKey_;
        }
        if (ep.ipv4Net != 0 && ep.portHost != 0 && key != 0) {
            serverEndpoint_     = ep;
            expectedSourcePacked_.store(packEndpoint(ep), std::memory_order_release);
            serverKey_.store(key, std::memory_order_release);
            serverUdpPort_.store(ep.portHost, std::memory_order_release);
            serverInfoTime_     = now;
            keepAliveBackoffMs_ = 250;
            startUdpLoop();
        }
    }

    auto& playback = audio::PlaybackEngine::instance();
    QueuedVoicePacket pkt;
    while (rxAudioQueue_.TryPop(pkt)) {
        if (pkt.length == 0) {
            playback.onSpeakerEnd(pkt.streamId, pkt.speakerId);
        } else {
            playback.onVoicePacket(
                pkt.streamId,
                pkt.speakerId,
                pkt.seq,
                std::span<const std::uint8_t>(pkt.payload.data(), pkt.length),
                cfg);
        }
    }

    const bool initDone = pluginInitialized_.load(std::memory_order_acquire);
    const std::uint32_t key = serverKey_.load(std::memory_order_acquire);
    if (key != 0) {
        if (!initDone) {
            // Exponential keep-alive retry during UDP hole-punching (250ms -> 500 -> 1000 -> 2000 -> 4000ms)
            if ((now - lastKeepAlive_) >= std::chrono::milliseconds(keepAliveBackoffMs_)) {
                sendKeepAlive();
                keepAliveBackoffMs_ = (std::min)(keepAliveBackoffMs_ * 2u, 4000u);
            }
        } else if ((now - lastKeepAlive_) >= std::chrono::milliseconds(1500)) {
            sendKeepAlive();
        }
    }

    // UDP reachability & mid-session outage monitoring
    if (key != 0 && serverEndpoint_.portHost != 0) {
        std::string hostCopy;
        {
            std::lock_guard lock(endpointMutex_);
            hostCopy = serverHost_;
        }
        const std::string epLabel = formatEndpointHostPort(hostCopy, serverEndpoint_);
        const std::int64_t nowMs = steadyNowMs();
        const std::int64_t lastRxMs = lastUdpRxMs_.load(std::memory_order_acquire);
        const std::int64_t lastErrMs = lastUdpSocketErrMs_.load(std::memory_order_acquire);
        const bool anyUdpAlive = initDone || (lastRxMs > 0);

        if (!udpHealthyOnce_) {
            if (anyUdpAlive) {
                udpHealthyOnce_ = true;
                if (initialUdpUnreachableErrLogged_) {
                    initialUdpUnreachableErrLogged_ = false;
                    SVPLUS_LOG_INF_CAT("net", "Voice server %s UDP connection established after earlier timeout", epLabel.c_str());
                }
            } else if (serverInfoTime_.time_since_epoch().count() != 0 &&
                       (now - serverInfoTime_) >= std::chrono::seconds(15) &&
                       !initialUdpUnreachableErrLogged_) {
                initialUdpUnreachableErrLogged_ = true;
                SVPLUS_LOG_ERR_CAT(
                    "net",
                    "Voice server %s unreachable over UDP after 15s (UDP port blocked on server or firewall)",
                    epLabel.c_str());
            }
        } else {
            const bool activeSocketError =
                (lastErrMs > 0) && (lastErrMs > lastRxMs) && ((nowMs - lastErrMs) <= 3500);
            const bool droppedNow = !initDone || activeSocketError;
            const bool linkLost = serverLinkLost_.load(std::memory_order_acquire);
            if (linkLost && !serverLinkLostLogged_) {
                serverLinkLostLogged_ = true;
                SVPLUS_LOG_INF_CAT("net", "SA-MP lost the connection to %s; voice resumes when it reconnects",
                                   epLabel.c_str());
            } else if (!linkLost) {
                serverLinkLostLogged_ = false;
            }
            if (droppedNow && udpDropStartTime_.time_since_epoch().count() != 0 &&
                (linkLost || (now - udpDropStartTime_) >= std::chrono::seconds(5))) {
                rttMs_.store(-1.0f, std::memory_order_release); // no answers: the last RTT is stale
            }
            if (droppedNow) {
                if (udpDropStartTime_.time_since_epoch().count() == 0) {
                    udpDropStartTime_ = now;
                } else if ((now - udpDropStartTime_) >= std::chrono::seconds(30) &&
                           !midSessionUdpDropErrLogged_ && !linkLost) {
                    midSessionUdpDropErrLogged_ = true;
                    // UDP already worked in this session, so a blocked port is unlikely: the server
                    // is most likely off or restarting (SA-MP keeps "reconnecting" without telling
                    // us), or the network dropped. A warning, so the log is not archived as an error.
                    SVPLUS_LOG_WRN_CAT(
                        "net",
                        "Voice server %s stopped answering for 30s (server offline or restarting, or network down); retrying",
                        epLabel.c_str());
                }
            } else {
                udpDropStartTime_ = {};
                if (midSessionUdpDropErrLogged_) {
                    midSessionUdpDropErrLogged_ = false;
                    SVPLUS_LOG_INF_CAT("net", "Voice server %s answering again over UDP", epLabel.c_str());
                }
            }
        }
    }

    if (serverIsPlus_.load(std::memory_order_acquire) &&
        (now - lastPingSent_) >= std::chrono::milliseconds(2000)) {
        lastPingSent_ = now;
        // OutgoingControlQueue keeps at most 1 ping queued and stamps clientTimestampUs on the game thread at TX.
        const protocol::PlusTelemetryPingPacket ping{0};
        if (transport_) {
            (void)transport_->send(
                static_cast<std::uint16_t>(protocol::ControlPacketType::PlusTelemetryPing),
                &ping,
                sizeof(ping));
        }

        if (serverAcceptsVoiceLatency_.load(std::memory_order_acquire)) {
            const float currentRtt = rttMs_.load(std::memory_order_acquire);
            if (currentRtt >= 0.0f && std::isfinite(currentRtt)) {
                const protocol::PlusVoiceLatencyPacket latPkt{
                    static_cast<std::uint32_t>(std::lround((std::max)(0.0f, currentRtt)))
                };
                if (transport_) {
                    (void)transport_->send(
                        static_cast<std::uint16_t>(protocol::ControlPacketType::PlusVoiceLatency),
                        &latPkt,
                        sizeof(latPkt));
                }
            }
        }
    }

    // Notify SampVoice Plus (v12+) servers whenever microphone availability changes after handshake.
    const auto& capture = audio::CaptureEngine::instance();
    const bool effectiveMicro = cfg.microEnable && capture.hasMicrophone();
    if (initDone && serverIsPlus_.load(std::memory_order_acquire)) {
        if (!serverMicroSynced_) {
            serverKnownMicro_ = handshakeMicroSent_.load(std::memory_order_acquire);
            serverMicroSynced_ = true;
        }
        if (effectiveMicro != serverKnownMicro_) {
            const protocol::PlusMicroStatePacket micPkt{effectiveMicro ? std::uint8_t{1} : std::uint8_t{0}};
            if (transport_ && transport_->send(
                    static_cast<std::uint16_t>(protocol::ControlPacketType::PlusMicroState),
                    &micPkt,
                    sizeof(micPkt))) {
                serverKnownMicro_ = effectiveMicro;
                SVPLUS_LOG_INF_CAT("net", "Sent Control[PlusMicroState] hasMicro=%d", effectiveMicro ? 1 : 0);
            }
        }
    }

    // Update 9-state F11 diagnostic telemetry
    VoiceDiagnosticState diag = VoiceDiagnosticState::Connecting;
    if (serverLinkLost_.load(std::memory_order_acquire)) {
        diag = VoiceDiagnosticState::ServerLinkLost;
    } else if (initDone) {
        if (capture.isServerMuted()) {
            diag = VoiceDiagnosticState::ConnectedMuted;
        } else if (listenerDisabled_.load(std::memory_order_acquire)) {
            diag = VoiceDiagnosticState::ListenerDisabled;
        } else if (!cfg.microEnable) {
            diag = VoiceDiagnosticState::ConnectedMicDisabled;
        } else if (!capture.hasMicrophone()) {
            diag = VoiceDiagnosticState::ConnectedNoMic;
        } else {
            diag = VoiceDiagnosticState::ConnectedOk;
        }
    } else if (key != 0) {
        // After UDP worked once in this session, a loss means the server or the network went
        // away, not a blocked port: show "Connecting" instead of the firewall hint.
        if (!udpHealthyOnce_ && serverInfoTime_.time_since_epoch().count() != 0 &&
            (now - serverInfoTime_) >= std::chrono::milliseconds(3500)) {
            diag = VoiceDiagnosticState::UdpBlocked;
        } else {
            diag = VoiceDiagnosticState::Connecting;
        }
    } else {
        if (sampConnectTime_.time_since_epoch().count() != 0 &&
            (now - sampConnectTime_) >= std::chrono::seconds(3)) {
            diag = VoiceDiagnosticState::NoVoiceServer;
        } else {
            diag = VoiceDiagnosticState::Connecting;
        }
    }
    diagnosticState_.store(diag, std::memory_order_release);
}

void VoiceClient::resetSessionOnAudioThread() {
    stopUdpLoop();
    if (transport_) {
        transport_->clearOutgoing();
    }
    lastPingSent_ = {};
    expectedSourcePacked_.store(0, std::memory_order_release);
    serverEndpoint_ = {};
    {
        std::lock_guard lock(endpointMutex_);
        pendingEndpoint_  = {};
        pendingServerKey_ = 0;
        serverIpv4Net_    = 0;
    }
    hasPendingConnect_.store(false, std::memory_order_release);
    serverKey_.store(0, std::memory_order_release);
    serverUdpPort_.store(0, std::memory_order_release);
    pluginInitialized_.store(false, std::memory_order_release);
    serverIsPlus_.store(false, std::memory_order_release);
    serverAcceptsVoiceLatency_.store(false, std::memory_order_release);
    talkLimitMs_.store(0, std::memory_order_release);
    muteEndsAtMs_.store(0, std::memory_order_release);
    muteTotalMs_.store(0, std::memory_order_release);
    clearServerOptionsAndVoiceStates();
    listenerDisabled_.store(false, std::memory_order_release);
    serverMicroSynced_ = false;
    serverKnownMicro_  = false;
    rttMs_.store(-1.0f, std::memory_order_release);
    diagnosticState_.store(VoiceDiagnosticState::Idle, std::memory_order_release);
    serverInfoTime_ = {};
    keepAliveBackoffMs_ = 250;
    lastUdpRxMs_.store(0, std::memory_order_release);
    lastUdpSocketErrMs_.store(0, std::memory_order_release);
    udpHealthyOnce_ = false;
    initialUdpUnreachableErrLogged_ = false;
    udpDropStartTime_ = {};
    midSessionUdpDropErrLogged_ = false;

    QueuedVoicePacket dummy;
    while (rxAudioQueue_.TryPop(dummy)) {}

    audio::CaptureEngine::instance().clearActivationKeys();
    audio::CaptureEngine::instance().setServerRecordActive(false);
    audio::CaptureEngine::instance().setServerMuted(false);
    audio::CaptureEngine::instance().requestBitrate(protocol::kDefaultBitrate, false);
    audio::PlaybackEngine::instance().resetAll();
    clearLocalSpeakerStreams();
}

bool VoiceClient::applyPlusServerOptionsPayload(const std::uint8_t* data, std::size_t size) noexcept {
    if (!data || size < 2u) {
        return false;
    }
    const bool voiceStatus     = (data[0] != 0);
    const bool nearbyList      = (data[1] != 0);
    const bool voiceOcclusion  = (size >= 4u) ? (data[3] != 0) : false;
    // 1.6.0+ servers send this player's talk modes in byte 4; older servers only allow or block
    // toggle (byte 2) and know nothing of voice detection, which then stays off.
    const std::uint8_t talkModes = (size >= 5u)
        ? protocol::SanitizeTalkModes(data[4])
        : static_cast<std::uint8_t>(protocol::kTalkModePress |
                                    (((size >= 3u) ? (data[2] != 0) : true) ? protocol::kTalkModeToggle : 0u));
    const bool allowToggleMode     = (talkModes & protocol::kTalkModeToggle) != 0u;
    const bool allowVoiceDetection = (talkModes & protocol::kTalkModeVoice) != 0u;

    const bool prevOcclusion = voiceOcclusion_.exchange(voiceOcclusion, std::memory_order_acq_rel);
    voiceStatusEnabled_.store(voiceStatus, std::memory_order_release);
    nearbyListEnabled_.store(nearbyList, std::memory_order_release);
    allowToggleMode_.store(allowToggleMode, std::memory_order_release);
    allowVoiceDetection_.store(allowVoiceDetection, std::memory_order_release);
    if (!voiceStatus) {
        for (auto& st : playerVoiceStates_) {
            st.store(0u, std::memory_order_release);
        }
    }
    SVPLUS_LOG_INF_CAT(
        "net",
        "Control[PlusServerOptions] voice_status=%d nearby_list=%d voice_occlusion=%d talk_modes=push%s%s",
        voiceStatus ? 1 : 0,
        nearbyList ? 1 : 0,
        voiceOcclusion ? 1 : 0,
        allowToggleMode ? "+toggle" : "",
        allowVoiceDetection ? "+voice" : "");
    if (!prevOcclusion && voiceOcclusion) {
        SVPLUS_LOG_INF_CAT("audio", "voice occlusion enabled by server");
    }
    return true;
}

void VoiceClient::clearServerOptionsAndVoiceStates() noexcept {
    voiceStatusEnabled_.store(false, std::memory_order_release);
    nearbyListEnabled_.store(false, std::memory_order_release);
    allowToggleMode_.store(true, std::memory_order_release);
    allowVoiceDetection_.store(false, std::memory_order_release);
    voiceOcclusion_.store(false, std::memory_order_release);
    for (auto& st : playerVoiceStates_) {
        st.store(0u, std::memory_order_release);
    }
    voiceFxSupported_.store(false, std::memory_order_release);
    voiceFxStateReceived_.store(false, std::memory_order_release);
    voiceFxSelectPending_.store(false, std::memory_order_release);
    voiceFxAllowed_.store(false, std::memory_order_release);
    voiceFxLocked_.store(false, std::memory_order_release);
    voiceFxCurrent_.store(0u, std::memory_order_release);
    voiceFxRequested_.store(0u, std::memory_order_release);
    voiceFxMask_.store(protocol::kVoiceEffectMaskAll, std::memory_order_release);
    audio::PlaybackEngine::instance().clearPlayerVoiceEffects();
    audio::CaptureEngine::instance().setMonitorVoiceEffect(0u);
}

void VoiceClient::clearLocalSpeakerStreams() {
    {
        std::lock_guard lock(localSpeakerStreamsMutex_);
        if (!localSpeakerStreams_ || !localSpeakerStreams_->empty()) {
            localSpeakerStreams_ = std::make_shared<const std::vector<LocalSpeakerStreamTag>>();
        }
    }
    // A new session (or none): what keys open belongs to the previous server. Remembered channels
    // are replaced by whoever owns them (the PC config or a launcher) when the server changes.
    {
        std::lock_guard lock(keyStreamsMutex_);
        keyStreams_.clear();
        keyBindings_.clear();
        pendingKey_ = 0;
        pendingKeyBaseline_.clear();
    }
    keyStreamsGen_.fetch_add(1, std::memory_order_acq_rel);
}

void VoiceClient::setRememberedKeyStreams(std::vector<KeyStreamInfo> remembered) {
    for (auto& info : remembered) {
        info.source = 2u;
        info.lastUse.assign(info.streams.size(), 0u);
    }
    {
        std::lock_guard lock(keyStreamsMutex_);
        rememberedKeyStreams_ = std::move(remembered);
    }
    keyStreamsGen_.fetch_add(1, std::memory_order_acq_rel);
}

namespace {

/// Learned channels are matched by what the player sees (name and type), not by stream id: scripts
/// often create a fresh stream per call or per interior with the same name.
[[nodiscard]] bool sameChannel(const LocalSpeakerStreamTag& a, const LocalSpeakerStreamTag& b) noexcept {
    return a.name == b.name && a.kind == b.kind;
}

} // namespace

void VoiceClient::forgetKeyStreams(std::uint8_t vk) noexcept {
    keyStreamsGen_.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard lock(keyStreamsMutex_);
    if (vk == 0u) {
        keyStreams_.clear();
        pendingKey_ = 0u;
        return;
    }
    keyStreams_.erase(std::remove_if(keyStreams_.begin(), keyStreams_.end(),
                                     [vk](const KeyStreamInfo& k) { return k.vk == vk; }),
                      keyStreams_.end());
    if (pendingKey_ == vk) {
        pendingKey_ = 0u;
    }
}

void VoiceClient::learnKeyStreams(const std::vector<LocalSpeakerStreamTag>& current) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(keyStreamsMutex_);
    // Keep learned colors current, and names too when a script renames the stream a key opened.
    for (auto& info : keyStreams_) {
        for (auto& learned : info.streams) {
            for (const auto& tag : current) {
                if (tag.streamId != learned.streamId) {
                    continue;
                }
                const bool nameTaken = std::any_of(info.streams.begin(), info.streams.end(),
                                                   [&](const LocalSpeakerStreamTag& s) {
                                                       return &s != &learned && sameChannel(s, tag);
                                                   });
                if (!nameTaken) {
                    learned = tag;
                }
            }
        }
    }
    if (pendingKey_ == 0u || (now - pendingKeyTime_) > kKeyLearnWindow) {
        return;
    }
    std::vector<LocalSpeakerStreamTag> added;
    for (const auto& tag : current) {
        if (std::find(pendingKeyBaseline_.begin(), pendingKeyBaseline_.end(), tag.streamId) ==
            pendingKeyBaseline_.end()) {
            added.push_back(tag);
        }
    }
    if (added.empty()) {
        return;
    }
    auto it = std::find_if(keyStreams_.begin(), keyStreams_.end(),
                           [&](const KeyStreamInfo& k) { return k.vk == pendingKey_; });
    if (it == keyStreams_.end()) {
        keyStreams_.push_back(KeyStreamInfo{pendingKey_, KeyStreamInfo::State::Unknown, {}, {}});
        it = keyStreams_.end() - 1;
    }
    pendingKeyLearned_ = true;
    for (const auto& tag : added) {
        pendingKeyBaseline_.push_back(tag.streamId);
        const auto known = std::find_if(it->streams.begin(), it->streams.end(),
                                        [&](const LocalSpeakerStreamTag& s) { return sameChannel(s, tag); });
        if (known != it->streams.end()) {
            const auto idx = static_cast<std::size_t>(known - it->streams.begin());
            *known = tag; // latest stream id and color
            it->lastUse[idx] = keyPressCounter_;
            continue;
        }
        if (it->streams.size() >= KeyStreamInfo::kMaxStreamsPerKey) {
            // Too many different channels on one key (a radio scanning frequencies): drop the
            // one opened longest ago.
            const auto oldest = std::min_element(it->lastUse.begin(), it->lastUse.end());
            const auto idx = static_cast<std::ptrdiff_t>(oldest - it->lastUse.begin());
            it->streams.erase(it->streams.begin() + idx);
            it->lastUse.erase(oldest);
        }
        it->streams.push_back(tag);
        it->lastUse.push_back(keyPressCounter_);
    }
    it->state = KeyStreamInfo::State::Streams;
    keyStreamsGen_.fetch_add(1, std::memory_order_acq_rel);
}

std::vector<KeyStreamInfo> VoiceClient::keyStreamsSnapshot() const {
    std::vector<KeyStreamInfo> merged;
    std::vector<std::pair<std::uint8_t, std::uint32_t>> bindings;
    std::vector<KeyStreamInfo> remembered;
    {
        std::lock_guard lock(keyStreamsMutex_);
        if (pendingKey_ != 0u && !pendingKeyLearned_ &&
            (std::chrono::steady_clock::now() - pendingKeyTime_) > kKeyLearnWindow) {
            // The press opened nothing (unless the server had us muted, which opens nothing either).
            if (!pendingKeyMuted_) {
                auto it = std::find_if(keyStreams_.begin(), keyStreams_.end(),
                                       [&](const KeyStreamInfo& k) { return k.vk == pendingKey_; });
                if (it == keyStreams_.end()) {
                    keyStreams_.push_back(KeyStreamInfo{pendingKey_, KeyStreamInfo::State::NoStream, {}, {}});
                } else if (it->state == KeyStreamInfo::State::Unknown) {
                    it->state = KeyStreamInfo::State::NoStream;
                }
                keyStreamsGen_.fetch_add(1, std::memory_order_acq_rel);
            }
            pendingKey_ = 0u;
        }
        merged = keyStreams_;
        bindings = keyBindings_;
        remembered = rememberedKeyStreams_;
    }
    const auto known = [&merged](std::uint8_t vk) {
        return std::any_of(merged.begin(), merged.end(), [vk](const KeyStreamInfo& k) {
            return k.vk == vk && k.state != KeyStreamInfo::State::Unknown;
        });
    };
    // Keys not used yet in this session: the server's bindings tell their channels before the
    // first press (streams this client does not know yet are skipped).
    if (!bindings.empty()) {
        auto& playback = audio::PlaybackEngine::instance();
        std::vector<KeyStreamInfo> bound;
        for (const auto& [vk, streamId] : bindings) {
            if (known(vk)) {
                continue;
            }
            const auto label = playback.streamLabel(streamId);
            if (!label) {
                continue;
            }
            auto it = std::find_if(bound.begin(), bound.end(), [key = vk](const KeyStreamInfo& k) { return k.vk == key; });
            if (it == bound.end()) {
                bound.push_back(KeyStreamInfo{vk, KeyStreamInfo::State::Streams, {}, {}, 1u});
                it = bound.end() - 1;
            }
            if (it->streams.size() < KeyStreamInfo::kMaxStreamsPerKey) {
                it->streams.push_back(LocalSpeakerStreamTag{streamId, label->color, label->name,
                                                            static_cast<std::uint8_t>(label->positional ? 1u : 0u)});
                it->lastUse.push_back(0u);
            }
        }
        for (auto& info : bound) {
            merged.erase(std::remove_if(merged.begin(), merged.end(),
                                        [&](const KeyStreamInfo& k) { return k.vk == info.vk; }),
                         merged.end());
            merged.push_back(std::move(info));
        }
    }
    // Then what was remembered for this server from earlier sessions.
    for (auto& info : remembered) {
        if (std::any_of(merged.begin(), merged.end(), [&](const KeyStreamInfo& k) {
                return k.vk == info.vk && k.state != KeyStreamInfo::State::Unknown;
            })) {
            continue;
        }
        merged.erase(std::remove_if(merged.begin(), merged.end(),
                                    [&](const KeyStreamInfo& k) { return k.vk == info.vk; }),
                     merged.end());
        merged.push_back(std::move(info));
    }
    return merged;
}

std::shared_ptr<const std::vector<LocalSpeakerStreamTag>> VoiceClient::localSpeakerStreamsSnapshot() const {
    std::lock_guard lock(localSpeakerStreamsMutex_);
    return localSpeakerStreams_;
}

void VoiceClient::shutdown() noexcept {
    if (isProcessShuttingDown()) {
        return;
    }
    resetSessionOnAudioThread();
    wasSampConnected_ = false;
    sampConnectTime_  = {};
    lastKeepAlive_    = {};
    {
        std::lock_guard lock(endpointMutex_);
        serverHost_.clear();
        rakPort_ = 0;
    }
    handshakeMicroSent_.store(true, std::memory_order_release);
    txVoicePackets_.store(0, std::memory_order_release);
    rxVoicePackets_.store(0, std::memory_order_release);
    rxQueueDropped_.store(0, std::memory_order_release);
    transport_ = nullptr;
    gameState_ = nullptr;
}

} // namespace svplus::client::net
