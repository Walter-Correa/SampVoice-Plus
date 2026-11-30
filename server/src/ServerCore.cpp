/*
 * SampVoice Plus - Shared High-Performance Server Engine Implementation
 */

#include "svplus/server/ServerCore.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

#include "svplus/common/Crc32c.hpp"
#include "svplus/common/Logger.hpp"
#include "svplus/common/Version.hpp"

namespace svplus::server {

void ServerCore::DeferredDeleteSink::ScheduleOrSendDeleteStream(
    uint16_t playerId,
    uint32_t streamId,
    int64_t lastVoiceForwardNs,
    const ControlPacketBuffer& packetDelete,
    IServerAdapter& adapter,
    bool initialOutdated
) {
    if (playerId >= kMaxPlayers) {
        return;
    }

    const bool isPlus = store_.PlusFlags()[playerId].load(std::memory_order_acquire);
    if (isPlus) {
        (void)CancelPendingDeleteStream(playerId, streamId);
        adapter.SendControlPacket(playerId, packetDelete.Data(), packetDelete.Size());
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    const int64_t delayNs = std::chrono::duration_cast<std::chrono::nanoseconds>(kLegacyDeleteDelay).count();

    if (lastVoiceForwardNs <= 0 || nowNs < lastVoiceForwardNs || (nowNs - lastVoiceForwardNs) >= delayNs) {
        (void)CancelPendingDeleteStream(playerId, streamId);
        adapter.SendControlPacket(playerId, packetDelete.Data(), packetDelete.Size());
        return;
    }

    const int64_t remainingNs = delayNs - (nowNs - lastVoiceForwardNs);
    const auto sendAt = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::nanoseconds(remainingNs));

    ControlPacketBuffer evictedPacket;
    uint16_t evictedPlayer = protocol::kInvalidPlayerId;

    {
        std::lock_guard lock(mutex_);
        for (auto& entry : pending_) {
            if (entry.playerId == playerId && entry.streamId == streamId) {
                entry.sendAt = sendAt;
                entry.packetDelete = packetDelete;
                entry.outdated = entry.outdated || initialOutdated;
                return;
            }
        }

        if (perPlayerCount_[playerId] >= kMaxPendingDeletesPerPlayer) {
            auto earliest = pending_.end();
            for (auto it = pending_.begin(); it != pending_.end(); ++it) {
                if (it->playerId == playerId &&
                    (earliest == pending_.end() || it->sendAt < earliest->sendAt)) {
                    earliest = it;
                }
            }
            if (earliest != pending_.end()) {
                evictedPlayer = earliest->playerId;
                evictedPacket = std::move(earliest->packetDelete);
                *earliest = std::move(pending_.back());
                pending_.pop_back();
                --perPlayerCount_[playerId];
            }
        }

        pending_.push_back(PendingDeleteEntry{playerId, streamId, sendAt, packetDelete, initialOutdated});
        ++perPlayerCount_[playerId];
    }

    if (evictedPlayer != protocol::kInvalidPlayerId && adapter.IsPlayerConnected(evictedPlayer)) {
        adapter.SendControlPacket(evictedPlayer, evictedPacket.Data(), evictedPacket.Size());
    }
}

bool ServerCore::DeferredDeleteSink::CancelPendingDeleteStream(
    uint16_t playerId,
    uint32_t streamId,
    bool* outOutdated
) {
    if (outOutdated) {
        *outOutdated = false;
    }
    if (playerId >= kMaxPlayers) {
        return false;
    }
    std::lock_guard lock(mutex_);
    if (perPlayerCount_[playerId] == 0) {
        return false;
    }
    for (std::size_t i = 0; i < pending_.size(); ++i) {
        if (pending_[i].playerId == playerId && pending_[i].streamId == streamId) {
            if (outOutdated) {
                *outOutdated = pending_[i].outdated;
            }
            pending_[i] = std::move(pending_.back());
            pending_.pop_back();
            --perPlayerCount_[playerId];
            return true;
        }
    }
    return false;
}

void ServerCore::DeferredDeleteSink::MarkPendingDeletesOutdated(uint32_t streamId) {
    std::lock_guard lock(mutex_);
    for (auto& entry : pending_) {
        if (entry.streamId == streamId) {
            entry.outdated = true;
        }
    }
}

void ServerCore::DeferredDeleteSink::FlushDue(
    std::chrono::steady_clock::time_point now,
    IServerAdapter& adapter
) {
    dueScratch_.clear();
    {
        std::lock_guard lock(mutex_);
        if (pending_.empty()) {
            return;
        }
        std::size_t i = 0;
        while (i < pending_.size()) {
            if (pending_[i].sendAt <= now) {
                const uint16_t pid = pending_[i].playerId;
                if (pid < kMaxPlayers && perPlayerCount_[pid] > 0) {
                    --perPlayerCount_[pid];
                }
                dueScratch_.push_back(std::move(pending_[i]));
                pending_[i] = std::move(pending_.back());
                pending_.pop_back();
            } else {
                ++i;
            }
        }
    }

    for (const auto& entry : dueScratch_) {
        const auto* slot = store_.GetSlot(entry.playerId);
        if (slot &&
            slot->connected.load(std::memory_order_acquire) &&
            adapter.IsPlayerConnected(entry.playerId)) {
            adapter.SendControlPacket(entry.playerId, entry.packetDelete.Data(), entry.packetDelete.Size());
        }
    }
}

void ServerCore::DeferredDeleteSink::ScheduleOrRecreateStream(
    uint16_t playerId,
    uint32_t streamId,
    int64_t lastVoiceForwardNs
) {
    (void)lastVoiceForwardNs;
    if (playerId >= kMaxPlayers || streamId == 0) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(mutex_);
    for (const auto& entry : pendingRecreates_) {
        if (entry.playerId == playerId && entry.streamId == streamId) {
            return; // Preserve earliest request timestamp across repeat SetName/SetColor calls
        }
    }
    pendingRecreates_.push_back(PendingRecreateEntry{playerId, streamId, now, false, {}});
}

bool ServerCore::DeferredDeleteSink::CancelPendingRecreate(uint16_t playerId, uint32_t streamId) {
    std::lock_guard lock(mutex_);
    for (std::size_t i = 0; i < pendingRecreates_.size(); ++i) {
        if (pendingRecreates_[i].playerId == playerId && pendingRecreates_[i].streamId == streamId) {
            pendingRecreates_[i] = pendingRecreates_.back();
            pendingRecreates_.pop_back();
            return true;
        }
    }
    return false;
}

void ServerCore::DeferredDeleteSink::OnStreamListenerAttached(uint16_t playerId, uint32_t streamId) {
    store_.AttachListenerStream(playerId, streamId);
}

void ServerCore::DeferredDeleteSink::OnStreamListenerDetached(uint16_t playerId, uint32_t streamId) {
    store_.DetachListenerStream(playerId, streamId);
}

void ServerCore::DeferredDeleteSink::FlushDueRecreates(
    std::chrono::steady_clock::time_point now,
    IServerAdapter& adapter,
    memory::HandlePool<Stream>& streamPool,
    const std::array<std::atomic<bool>, kMaxPlayers>& plusFlags,
    const std::array<float, kMaxPlayers>& bestActiveDuckFactors
) {
    dueRecreatesScratch_.clear();
    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        now.time_since_epoch()).count();
    const int64_t silenceNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        kLegacyDeleteDelay).count();

    {
        std::lock_guard lock(mutex_);
        if (pendingRecreates_.empty()) {
            return;
        }
        std::size_t i = 0;
        while (i < pendingRecreates_.size()) {
            auto& entry = pendingRecreates_[i];
            const auto stream = streamPool.Get(entry.streamId);
            const auto* slot = store_.GetSlot(entry.playerId);
            if (!stream || !stream->HasListener(entry.playerId) ||
                !slot || !slot->connected.load(std::memory_order_acquire) ||
                !adapter.IsPlayerConnected(entry.playerId)) {
                if (stream) {
                    stream->SetListenerVoicePaused(entry.playerId, false);
                }
                pendingRecreates_[i] = pendingRecreates_.back();
                pendingRecreates_.pop_back();
                continue;
            }
            if (entry.paused) {
                if (now >= entry.resumeAt) {
                    dueRecreatesScratch_.push_back(entry);
                    pendingRecreates_[i] = pendingRecreates_.back();
                    pendingRecreates_.pop_back();
                } else {
                    ++i;
                }
                continue;
            }
            const int64_t lastVoiceNs = stream->LastVoiceForwardedNs();
            const bool quietNow = (lastVoiceNs <= 0) ||
                                  (nowNs >= lastVoiceNs && (nowNs - lastVoiceNs) >= silenceNs);
            const bool timedOut = (now - entry.firstRequestedAt) >= kMaxRecreateWait;
            if (quietNow) {
                dueRecreatesScratch_.push_back(entry);
                pendingRecreates_[i] = pendingRecreates_.back();
                pendingRecreates_.pop_back();
            } else if (timedOut) {
                const bool isPlus = (entry.playerId < kMaxPlayers) &&
                                    plusFlags[entry.playerId].load(std::memory_order_acquire);
                if (isPlus) {
                    dueRecreatesScratch_.push_back(entry);
                    pendingRecreates_[i] = pendingRecreates_.back();
                    pendingRecreates_.pop_back();
                } else {
                    // Wait 1000 ms with voice forwarding paused so v11 flushes its playback channel cleanly
                    entry.paused = true;
                    entry.resumeAt = now + kV11RecreatePause;
                    stream->SetListenerVoicePaused(entry.playerId, true);
                    ++i;
                }
            } else {
                ++i;
            }
        }
    }

    for (const auto& entry : dueRecreatesScratch_) {
        if (const auto stream = streamPool.Get(entry.streamId)) {
            const float duckFactor = (entry.playerId < kMaxPlayers)
                ? bestActiveDuckFactors[entry.playerId]
                : 1.0f;
            stream->SendRecreateToListener(entry.playerId, adapter, &plusFlags, this, duckFactor);
            stream->SetListenerVoicePaused(entry.playerId, false);
        }
    }
}

void ServerCore::DeferredDeleteSink::ClearPlayer(uint16_t playerId) {
    if (playerId >= kMaxPlayers) {
        return;
    }
    std::lock_guard lock(mutex_);
    if (perPlayerCount_[playerId] > 0) {
        std::size_t i = 0;
        while (i < pending_.size()) {
            if (pending_[i].playerId == playerId) {
                pending_[i] = std::move(pending_.back());
                pending_.pop_back();
            } else {
                ++i;
            }
        }
        perPlayerCount_[playerId] = 0;
    }
    std::size_t j = 0;
    while (j < pendingRecreates_.size()) {
        if (pendingRecreates_[j].playerId == playerId) {
            pendingRecreates_[j] = pendingRecreates_.back();
            pendingRecreates_.pop_back();
        } else {
            ++j;
        }
    }
}

void ServerCore::DeferredDeleteSink::ClearAll() {
    std::lock_guard lock(mutex_);
    pending_.clear();
    dueScratch_.clear();
    pendingRecreates_.clear();
    dueRecreatesScratch_.clear();
    perPlayerCount_.fill(0);
}

std::size_t ServerCore::DeferredDeleteSink::PendingDeleteCount() const {
    std::lock_guard lock(mutex_);
    return pending_.size();
}

std::size_t ServerCore::DeferredDeleteSink::PendingRecreateCount() const {
    std::lock_guard lock(mutex_);
    return pendingRecreates_.size();
}

ServerCore::ServerCore(IServerAdapter& adapter)
    : adapter_(adapter)
    , pairMuteMatrix_(std::make_unique<PairMuteRow[]>(kMaxPlayers)) {
    ClearAllPairMutes();
}

ServerCore::~ServerCore() {
    Stop();
}

bool ServerCore::Start(uint16_t udpPort, uint32_t workerThreadCount, uint32_t updateRateMs) {
    ServerStartOptions opts{};
    opts.udpPort = udpPort;
    opts.explicitPort = (udpPort != 0);
    opts.workerThreadCount = workerThreadCount;
    opts.updateRateMs = updateRateMs;
    opts.portOrigin = opts.explicitPort ? "explicit" : "default";
    return Start(opts);
}

bool ServerCore::Start(const ServerStartOptions& options) {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    uint32_t bindIpv4Net = 0;
    const std::string effectiveBindStr = options.bindIp.empty() ? "0.0.0.0" : options.bindIp;
    if (!options.bindIp.empty() && options.bindIp != "0.0.0.0") {
        net::UdpEndpoint bindEp{};
        if (!net::UdpEndpoint::FromString(options.bindIp, 0, bindEp)) {
            log::Logger::Log(
                log::Level::Error,
                "Invalid voice bind IPv4 address '%s'; refusing to start",
                options.bindIp.c_str()
            );
            return false;
        }
        bindIpv4Net = bindEp.ipv4Net;
    }

    net::UdpSocketOptions opts{};
    opts.nonBlocking = true;
    opts.reuseAddress = false;
    opts.exclusiveAddressUse = (options.udpPort != 0);
    opts.recvBufferBytes = 4 * 1024 * 1024;
    opts.sendBufferBytes = 4 * 1024 * 1024;

    if (!udpSocket_.Open(opts)) {
        log::Logger::Log(log::Level::Error, "Failed to open server UDP socket (err=%d)", udpSocket_.LastError());
        return false;
    }

    if (!udpSocket_.Bind(bindIpv4Net, options.udpPort)) {
        if (options.explicitPort && options.udpPort != 0) {
            log::Logger::Log(
                log::Level::Error,
                "Failed to bind explicit voice UDP port %hu on %s (err=%d); refusing random port fallback",
                options.udpPort,
                effectiveBindStr.c_str(),
                udpSocket_.LastError()
            );
        } else {
            log::Logger::Log(
                log::Level::Error,
                "Failed to bind voice UDP socket on %s:%hu (err=%d)",
                effectiveBindStr.c_str(),
                options.udpPort,
                udpSocket_.LastError()
            );
        }
        udpSocket_.Close();
        return false;
    }

    updateRate_ = std::chrono::milliseconds(options.updateRateMs > 0 ? options.updateRateMs : 30);
    legacyColorFormat_ = options.legacyColorFormat;
    voiceStatus_ = options.voiceStatus;
    nearbyList_ = options.nearbyList;
    voiceOcclusion_ = options.voiceOcclusion;
    voiceStateConnected_.fill(false);
    lastSentVoiceState_.fill(static_cast<uint8_t>(protocol::PlayerVoiceState::Ok));
    speaking_.fill(false);
    lastSpeakingTick_ = {};
    prioritizedStreams_.clear();
    bestActivePrio_.fill(0u);
    prevBestActivePrio_.fill(0u);
    bestActiveDuckPct_.fill(100u);
    prevBestActiveDuckPct_.fill(100u);
    bestActiveDuckFactor_.fill(1.0f);
    prioSeenFlags_.fill(0u);
    nowPrioListenersScratch_.clear();
    prevPrioListeners_.clear();
    activePrioSpeakersScratch_.clear();
    listenerDuckStreamIdsScratch_.clear();
    duckTransitionAt_.fill({});
    duckTransitionFrom_.fill(0.0f);
    duckTransitionTo_.fill(0.0f);
    duckTransitionDurationMs_.fill(0u);
    anyListenerDucked_ = false;
    forcePriorityRefresh_ = false;
    for (auto& v : keyBindings_) v.clear();
    for (auto& v : boundSpeakerStreams_) v.clear();
    for (auto& b : boundHeldKeys_) b.fill(0u);
    lastBindLimitWarnAt_.fill({});

    const uint32_t threads = (std::max)(1u, options.workerThreadCount);
    if (workerStatBlockCount_ != threads || !workerVoiceCounters_) {
        workerVoiceCounters_ = std::make_unique<WorkerVoiceCounters[]>(threads);
        workerStatBlockCount_ = threads;
    }
    ResetAllStatistics();
    startedAt_ = std::chrono::steady_clock::now();
    ClearAllPairMutes();
    lastSpatialTick_ = startedAt_;

    running_.store(true, std::memory_order_release);

    ioReaderThread_ = std::thread(&ServerCore::IoReaderLoop, this);
    workerThreads_.reserve(threads);
    for (uint32_t i = 0; i < threads; ++i) {
        workerThreads_.emplace_back(&ServerCore::WorkerLoop, this, static_cast<std::size_t>(i));
    }

    const uint16_t boundPort = udpSocket_.LocalPort();
    const bool hasCustomBind = (!effectiveBindStr.empty() && effectiveBindStr != "0.0.0.0");

    char cfgBuf[1024]{};
    std::snprintf(
        cfgBuf,
        sizeof(cfgBuf),
        "Effective config: port=%hu [%s] bind=%s [%s] threads=%u [%s] updaterate=%u ms [%s] legacy_color_format=%s [%s] voice_status=%s [%s] nearby_list=%s [%s] voice_occlusion=%s [%s]",
        boundPort,
        options.portOrigin.c_str(),
        effectiveBindStr.c_str(),
        options.bindOrigin.c_str(),
        threads,
        options.threadsOrigin.c_str(),
        static_cast<unsigned>(updateRate_.count()),
        options.rateOrigin.c_str(),
        legacyColorFormat_ ? "true" : "false",
        options.legacyColorOrigin.c_str(),
        voiceStatus_ ? "true" : "false",
        options.voiceStatusOrigin.c_str(),
        nearbyList_ ? "true" : "false",
        options.nearbyListOrigin.c_str(),
        voiceOcclusion_ ? "true" : "false",
        options.voiceOcclusionOrigin.c_str()
    );
    effectiveConfigLine_ = cfgBuf;
    effectiveConfigLogged_ = false;

    const std::string endpointText = hasCustomBind
        ? ("UDP " + effectiveBindStr + ":" + std::to_string(boundPort))
        : ("UDP port " + std::to_string(boundPort));
    if (options.explicitPort) {
        log::Logger::Log(
            log::Level::Info,
            "SampVoice Plus %s voice server running on %s",
            svplus::version::kString,
            endpointText.c_str()
        );
    } else {
        log::Logger::Log(
            log::Level::Warn,
            "SampVoice Plus %s voice server running on automatic %s (changes on every restart); set sampvoice.port to a fixed value and open it as UDP in your firewall",
            svplus::version::kString,
            endpointText.c_str()
        );
    }
    return true;
}

void ServerCore::Stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    workerWakeCv_.notify_all();

    if (ioReaderThread_.joinable()) {
        ioReaderThread_.join();
    }

    for (auto& t : workerThreads_) {
        if (t.joinable()) {
            t.join();
        }
    }
    workerThreads_.clear();

    udpSocket_.Close();

    {
        std::lock_guard lock(dynamicStreamsMutex_);
        dynamicStreams_.clear();
    }
    {
        std::lock_guard lock(ownedMutex_);
        ownedStreams_.clear();
        ownedEffects_.clear();
    }
    {
        std::lock_guard lock(warnIconMutex_);
        warnedUnknownIcons_.clear();
    }
    hasBuiltGrid_ = false;
    deferredDeleteSink_.ClearAll();
    {
        std::lock_guard lock(timedMutesMutex_);
        timedMutedPlayers_.clear();
        expiredMutesScratch_.clear();
    }
    streamPool_.Clear();
    effectPool_.Clear();
    playerStore_.ClearAll();

    // Drain queues cleanly
    memory::PooledPacket<protocol::kMaxUdpPacketSize> pkt;
    while (voiceQueue_.TryPop(pkt)) {}
    uint16_t pid = 0;
    while (pendingInitQueue_.TryPop(pid)) {}
    IncomingControlEvent ev;
    while (incomingControlQueue_.TryPop(ev)) {}
    controlDrainScratch_.clear();
    syntheticControlQueue_.clear();
    syntheticDrainScratch_.clear();
    nextControlEventSeq_.store(1, std::memory_order_relaxed);
    {
        std::lock_guard lock(controlQueueDropMutex_);
        lastControlQueueDropLogTime_ = {};
        droppedControlQueueEvents_ = 0;
        hasDroppedControlQueueEvents_.store(false, std::memory_order_release);
    }

    effectiveConfigLine_.clear();
    effectiveConfigLogged_ = false;
    voiceStateConnected_.fill(false);
    lastSentVoiceState_.fill(static_cast<uint8_t>(protocol::PlayerVoiceState::Ok));
    speaking_.fill(false);
    lastSpeakingTick_ = {};
    prioritizedStreams_.clear();
    bestActivePrio_.fill(0u);
    prevBestActivePrio_.fill(0u);
    bestActiveDuckPct_.fill(100u);
    prevBestActiveDuckPct_.fill(100u);
    bestActiveDuckFactor_.fill(1.0f);
    prioSeenFlags_.fill(0u);
    nowPrioListenersScratch_.clear();
    prevPrioListeners_.clear();
    activePrioSpeakersScratch_.clear();
    anyListenerDucked_ = false;
    forcePriorityRefresh_ = false;
    for (auto& v : keyBindings_) v.clear();
    for (auto& v : boundSpeakerStreams_) v.clear();
    for (auto& b : boundHeldKeys_) b.fill(0u);
    lastBindLimitWarnAt_.fill({});
    ClearAllPairMutes();
    log::Logger::Log(log::Level::Debug, "SampVoice Plus Core stopped cleanly");
}

void ServerCore::IoReaderLoop() {
    constexpr std::size_t kBatchSize = 32;
    std::array<memory::PooledPacket<protocol::kMaxUdpPacketSize>, kBatchSize> batchPackets{};
    std::array<net::UdpSocket::BatchItem, kBatchSize> batchItems{};

    while (running_.load(std::memory_order_acquire)) {
        const int ready = udpSocket_.WaitReadable(50);
        if (!running_.load(std::memory_order_acquire)) {
            break;
        }
        if (ready <= 0) {
            continue;
        }

        // Top up only missing pooled buffers; retain unconsumed buffers across wakeups
        std::size_t acquired = 0;
        for (std::size_t i = 0; i < kBatchSize; ++i) {
            if (!batchPackets[i]) {
                batchPackets[i] = packetPool_.Acquire();
                if (!batchPackets[i]) {
                    break;
                }
            }
            batchItems[i].data = batchPackets[i]->data.data();
            batchItems[i].capacity = batchPackets[i]->data.size();
            batchItems[i].receivedSize = 0;
            ++acquired;
        }

        if (acquired == 0) {
            std::this_thread::yield();
            continue;
        }

        const int receivedCount = udpSocket_.RecvBatch(batchItems.data(), acquired);
        if (receivedCount <= 0) {
            continue;
        }

        bool pushedAny = false;
        for (int i = 0; i < receivedCount; ++i) {
            auto pkt = std::move(batchPackets[i]);
            const std::size_t len = batchItems[i].receivedSize;
            const net::UdpEndpoint senderEp = batchItems[i].sender;

            if (len < sizeof(protocol::VoicePacketHeader)) {
                totalInvalidPackets_.fetch_add(1, std::memory_order_relaxed);
                batchPackets[i] = std::move(pkt);
                continue;
            }

            auto* hdr = reinterpret_cast<protocol::VoicePacketHeader*>(pkt->data.data());
            if (!crypto::VerifyVoiceHeaderHash(*hdr)) {
                totalInvalidPackets_.fetch_add(1, std::memory_order_relaxed);
                batchPackets[i] = std::move(pkt);
                continue;
            }
            if (len != sizeof(protocol::VoicePacketHeader) + hdr->length) {
                totalInvalidPackets_.fetch_add(1, std::memory_order_relaxed);
                batchPackets[i] = std::move(pkt);
                continue;
            }

            const uint16_t playerId = playerStore_.FindPlayerByUdpKey(senderEp.ipv4Net, hdr->svrkey);
            if (playerId == protocol::kInvalidPlayerId) {
                totalInvalidPackets_.fetch_add(1, std::memory_order_relaxed);
                batchPackets[i] = std::move(pkt);
                continue;
            }

            bool portUpdated = false;
            if (playerStore_.TryIdentifyUdpEndpoint(playerId, senderEp, &portUpdated)) {
                pendingInitQueue_.TryPush(playerId);
            } else if (portUpdated) {
                totalNatPortUpdates_.fetch_add(1, std::memory_order_relaxed);
                PlayerVoiceSlot* natSlot = playerStore_.GetSlot(playerId);
                if (natSlot && natSlot->ShouldLogNatPortUpdate(std::chrono::steady_clock::now())) {
                    log::Logger::Log(
                        log::Level::Debug,
                        "Updated NAT UDP port for player %hu to %hu",
                        playerId, senderEp.portHost
                    );
                }
            }

            if (hdr->packet == static_cast<uint32_t>(protocol::VoicePacketType::KeepAlive)) {
                batchPackets[i] = std::move(pkt);
                continue;
            }

            if (hdr->packet != static_cast<uint32_t>(protocol::VoicePacketType::VoicePacket) ||
                hdr->length == 0 ||
                hdr->length > protocol::kMaxVoicePayloadBytes) {
                totalInvalidPackets_.fetch_add(1, std::memory_order_relaxed);
                batchPackets[i] = std::move(pkt);
                continue;
            }

            PlayerVoiceSlot* slot = playerStore_.GetSlot(playerId);
            if (!slot ||
                slot->muteStatus.load(std::memory_order_acquire) ||
                (!slot->recordStatus.load(std::memory_order_acquire) &&
                 slot->activeKeyCount.load(std::memory_order_acquire) == 0)) {
                batchPackets[i] = std::move(pkt);
                continue;
            }

            uint64_t droppedToLog = 0;
            const bool rateAllowed = slot->ConsumeVoiceToken(std::chrono::steady_clock::now(), droppedToLog);
            if (droppedToLog > 0) {
                log::Logger::Log(
                    log::Level::Warn,
                    "Rate-limited UDP voice flood from player %hu: dropped %llu packets in the last interval",
                    playerId,
                    static_cast<unsigned long long>(droppedToLog)
                );
            }
            if (!rateAllowed) {
                totalFloodVoiceDrops_.fetch_add(1, std::memory_order_relaxed);
                slot->totalDroppedVoicePackets.fetch_add(1, std::memory_order_relaxed);
                batchPackets[i] = std::move(pkt);
                continue;
            }

            pkt->size = len;
            pkt->sourceIpv4 = senderEp.ipv4Net;
            pkt->sourcePort = senderEp.portHost;

            hdr->sender = playerId;
            hdr->svrkey = 0;

            if (voiceQueue_.TryPush(std::move(pkt))) {
                totalRxVoicePackets_.fetch_add(1, std::memory_order_relaxed);
                totalRxVoiceBytes_.fetch_add(len, std::memory_order_relaxed);
                slot->acceptedVoicePackets.fetch_add(1, std::memory_order_relaxed);
                pushedAny = true;
            }
        }

        if (pushedAny) {
            workerWakeCv_.notify_one();
        }
    }
}

void ServerCore::WorkerLoop(std::size_t workerSlot) {
    memory::PooledPacket<protocol::kMaxUdpPacketSize> pkt;

    while (running_.load(std::memory_order_acquire)) {
        if (voiceQueue_.TryPop(pkt)) {
            ProcessVoicePacket(std::move(pkt), workerSlot);
            continue;
        }

        std::unique_lock lock(workerWakeMutex_);
        workerWakeCv_.wait_for(lock, std::chrono::milliseconds(50), [&]() {
            return !running_.load(std::memory_order_acquire) || !voiceQueue_.IsEmpty();
        });
    }

    while (voiceQueue_.TryPop(pkt)) {
        ProcessVoicePacket(std::move(pkt), workerSlot);
    }
}

void ServerCore::ProcessVoicePacket(
    memory::PooledPacket<protocol::kMaxUdpPacketSize> packet,
    std::size_t workerSlot
) {
    if (!packet || packet->size < sizeof(protocol::VoicePacketHeader)) {
        return;
    }

    auto* hdr = reinterpret_cast<protocol::VoicePacketHeader*>(packet->data.data());
    const uint16_t senderId = hdr->sender;

    PlayerVoiceSlot* slot = playerStore_.GetSlot(senderId);
    if (!slot || !slot->connected.load(std::memory_order_acquire)) {
        return;
    }
    if (slot->muteStatus.load(std::memory_order_acquire)) {
        return;
    }
    if (!slot->recordStatus.load(std::memory_order_acquire) &&
        slot->activeKeyCount.load(std::memory_order_acquire) == 0) {
        return;
    }

    thread_local std::vector<uint32_t> speakerStreams;
    speakerStreams.clear();
    {
        std::shared_lock lock(slot->dataMutex);
        speakerStreams.assign(slot->speakerStreams.begin(), slot->speakerStreams.end());
    }

    if (speakerStreams.empty()) {
        return;
    }

    WorkerVoiceCounters* workerCounters =
        (workerVoiceCounters_ && workerSlot < workerStatBlockCount_)
            ? &workerVoiceCounters_[workerSlot]
            : nullptr;

    const int64_t acceptedNowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    slot->lastVoiceFrameNs.store(acceptedNowNs, std::memory_order_relaxed);

    net::UdpEndpoint targetEp{};
    uint64_t localTxPackets = 0;
    uint64_t localTxBytes = 0;

    for (uint32_t streamId : speakerStreams) {
        const auto stream = streamPool_.Get(streamId);
        if (!stream || !stream->HasSpeaker(senderId)) {
            continue;
        }

        const auto listeners = stream->GetListenersSnapshot();
        if (!listeners || listeners->empty()) {
            continue;
        }

        hdr->stream = streamId;
        hdr->hash = crypto::ComputeVoiceHeaderHash(*hdr);

        bool forwardedAny = false;
        const auto* senderMuteRow = pairMuteMatrix_ ? pairMuteMatrix_[senderId].data() : nullptr;
        for (uint16_t listenerId : *listeners) {
            if (listenerId == senderId) {
                continue;
            }
            const auto* listenerSlot = playerStore_.GetSlot(listenerId);
            if (!listenerSlot || !listenerSlot->listenerEnabled.load(std::memory_order_acquire)) {
                continue;
            }
            if (senderMuteRow &&
                (senderMuteRow[listenerId >> 5].load(std::memory_order_relaxed) &
                 (uint32_t{1} << (listenerId & 31))) != 0u) {
                continue;
            }
            if (stream->IsListenerVoicePaused(listenerId)) {
                continue;
            }
            if (playerStore_.GetUdpEndpoint(listenerId, targetEp)) {
                udpSocket_.SendTo(targetEp, packet->data.data(), packet->size);
                forwardedAny = true;
                if (workerCounters) {
                    ++localTxPackets;
                    localTxBytes += packet->size;
                    auto& cell = workerCounters->perPlayerTxPackets[listenerId];
                    cell.store(cell.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
                }
            }
        }
        if (forwardedAny) {
            stream->RecordVoiceForwarded(acceptedNowNs);
        }
    }

    if (workerCounters && localTxPackets > 0u) {
        workerCounters->txPackets.fetch_add(localTxPackets, std::memory_order_relaxed);
        workerCounters->txBytes.fetch_add(localTxBytes, std::memory_order_relaxed);
    }
}

void ServerCore::Tick() {
    if (!running_.load(std::memory_order_acquire)) {
        return;
    }

    const auto tickStart = std::chrono::steady_clock::now();

    // 1. Send deferred pluginInit packets for newly UDP-identified players
    uint16_t initPlayerId = 0;
    while (pendingInitQueue_.TryPop(initPlayerId)) {
        PlayerVoiceSlot* slot = playerStore_.GetSlot(initPlayerId);
        if (!slot ||
            !slot->connected.load(std::memory_order_acquire) ||
            !slot->hasPlugin.load(std::memory_order_acquire) ||
            !slot->udpIdentified.load(std::memory_order_acquire) ||
            slot->voiceReady.load(std::memory_order_acquire)) {
            continue;
        }

        protocol::PluginInitPacket initPkt{};
        initPkt.bitrate = bitrate_.load(std::memory_order_acquire);
        initPkt.mute = slot->muteStatus.load(std::memory_order_acquire) ? 1 : 0;

        const auto buf = ControlPacketBuffer::Create(protocol::ControlPacketType::PluginInit, initPkt);
        adapter_.SendControlPacket(initPlayerId, buf.Data(), buf.Size());

        // Notify SV+ clients of extended server options, capabilities, initial listener state, and voice states
        if (slot->clientProtocol.load(std::memory_order_acquire) >= protocol::kPlusVersion) {
            SendServerOptions(initPlayerId);

            protocol::PlusCapabilitiesPacket capPkt{};
            capPkt.serverCapabilities = static_cast<uint32_t>(
                protocol::PlusCapabilityFlags::AdaptiveJitter |
                protocol::PlusCapabilityFlags::Telemetry |
                protocol::PlusCapabilityFlags::VoiceLatency |
                protocol::PlusCapabilityFlags::VoiceEffects |
                protocol::PlusCapabilityFlags::RadioClicks |
                protocol::PlusCapabilityFlags::KeyBindings |
                protocol::PlusCapabilityFlags::VoiceLimits
            );
            capPkt.recommendedFrameMs = protocol::kLegacyFrameMs;
            const auto capBuf = ControlPacketBuffer::Create(
                protocol::ControlPacketType::PlusCapabilities, capPkt
            );
            adapter_.SendControlPacket(initPlayerId, capBuf.Data(), capBuf.Size());

            const protocol::PlusListenerStatePacket lsPkt{
                slot->listenerEnabled.load(std::memory_order_acquire) ? uint8_t{1} : uint8_t{0}
            };
            const auto lsBuf = ControlPacketBuffer::Create(
                protocol::ControlPacketType::PlusListenerState, lsPkt
            );
            adapter_.SendControlPacket(initPlayerId, lsBuf.Data(), lsBuf.Size());

            // Synchronize any speaker streams already attached prior to handshake completion
            bool hasSpeakerStreams = false;
            {
                std::shared_lock lock(slot->dataMutex);
                hasSpeakerStreams = !slot->speakerStreams.empty();
            }
            if (hasSpeakerStreams) {
                SyncSpeakerStreams(initPlayerId);
            }
            if (!keyBindings_[initPlayerId].empty()) {
                SendKeyBindings(initPlayerId);
            }
            if (maxTalkMs_[initPlayerId] != 0u) {
                SendTalkLimit(initPlayerId);
            }
            if (slot->muteStatus.load(std::memory_order_acquire)) {
                const auto left = slot->muteTimed
                    ? std::chrono::duration_cast<std::chrono::milliseconds>(slot->muteExpireAt - std::chrono::steady_clock::now()).count()
                    : 0;
                SendMuteInfo(initPlayerId, left > 0 ? static_cast<uint32_t>(left) : 0u);
            }

            if (voiceStatus_) {
                SyncPlayerVoiceStateIfChanged(initPlayerId, initPlayerId);
                SendVoiceStateSnapshot(initPlayerId);
            }

            if (ClientSupportsVoiceEffects(initPlayerId)) {
                SendVoiceEffectState(initPlayerId);
                SendVoiceEffectSnapshot(initPlayerId);
            }
        } else if (voiceStatus_) {
            SyncPlayerVoiceStateIfChanged(initPlayerId);
        }

        slot->voiceReady.store(true, std::memory_order_release);
        adapter_.OnPlayerVoiceReady(initPlayerId);
    }

    // 2. Drain incoming network control packets and main-thread synthetic control events
    // before dispatching, then merge them strictly by global arrival/enqueue sequence number.
    // Any synthetic events generated inside callbacks go into syntheticControlQueue_ for the next tick.
    controlDrainScratch_.clear();
    IncomingControlEvent ev;
    while (incomingControlQueue_.TryPop(ev)) {
        controlDrainScratch_.push_back(ev);
    }

    syntheticDrainScratch_.clear();
    syntheticDrainScratch_.swap(syntheticControlQueue_);

    std::size_t netIdx = 0;
    std::size_t synIdx = 0;
    while (netIdx < controlDrainScratch_.size() && synIdx < syntheticDrainScratch_.size()) {
        if (controlDrainScratch_[netIdx].seq <= syntheticDrainScratch_[synIdx].seq) {
            DispatchControlEvent(controlDrainScratch_[netIdx++]);
        } else {
            DispatchControlEvent(syntheticDrainScratch_[synIdx++]);
        }
    }
    while (netIdx < controlDrainScratch_.size()) {
        DispatchControlEvent(controlDrainScratch_[netIdx++]);
    }
    while (synIdx < syntheticDrainScratch_.size()) {
        DispatchControlEvent(syntheticDrainScratch_[synIdx++]);
    }

    // 3. Scan accepted voice frames every fixed 50 ms (independent of updaterate) for Start/Stop callbacks
    const auto now = std::chrono::steady_clock::now();
    if (lastSpeakingTick_.time_since_epoch().count() == 0 ||
        (now - lastSpeakingTick_) >= kSpeakingScanInterval) {
        lastSpeakingTick_ = now;
        const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            now.time_since_epoch()).count();
        const int64_t stopTimeoutNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            kSpeakingStopTimeout).count();

        for (uint16_t pid = 0; pid < kMaxPlayers; ++pid) {
            const auto* slot = playerStore_.GetSlot(pid);
            if (!slot || !slot->connected.load(std::memory_order_acquire)) {
                speaking_[pid] = false;
                continue;
            }
            const int64_t lastNs = slot->lastVoiceFrameNs.load(std::memory_order_relaxed);
            const bool hasRecentFrame = (lastNs > 0) && (nowNs - lastNs <= stopTimeoutNs);

            if (!speaking_[pid]) {
                if (hasRecentFrame) {
                    speaking_[pid] = true;
                    adapter_.OnPlayerVoiceStart(pid);
                }
            } else if (!hasRecentFrame) {
                speaking_[pid] = false;
                adapter_.OnPlayerVoiceStop(pid);
            }
        }

        if (!prioritizedStreams_.empty() || anyListenerDucked_) {
            UpdatePriorityDucking();
        }
    }

    // 4. Flush deferred legacy v11 DeleteStream packets, timed mute expirations, voice-state polling, and spatial grid
    if (hasDroppedControlQueueEvents_.load(std::memory_order_relaxed)) {
        ReportControlQueueDropIfDue(now, false);
    }
    if (hasPendingRateDropSummary_.load(std::memory_order_relaxed)) {
        FlushRateLimitDrops(now, false);
    }
    deferredDeleteSink_.FlushDue(now, adapter_);
    deferredDeleteSink_.FlushDueRecreates(
        now, adapter_, streamPool_, playerStore_.PlusFlags(), bestActiveDuckFactor_);
    ProcessExpiredMutes(now);
    ProcessTalkTimeCaps(now);
    if (now - lastSpatialTick_ >= updateRate_) {
        lastSpatialTick_ = now;
        // Reconcile player voice-status deltas on updateRate_ cadence (~30 ms) to detect non-plugin joins/exits cleanly.
        if (voiceStatus_) {
            for (uint16_t pid = 0; pid < static_cast<uint16_t>(kMaxPlayers); ++pid) {
                SyncPlayerVoiceStateIfChanged(pid);
            }
        }
        RebuildSpatialGridNow();
        hasBuiltGrid_ = true;

        std::vector<std::shared_ptr<Stream>> dynSnapshot;
        {
            std::lock_guard lock(dynamicStreamsMutex_);
            dynSnapshot = dynamicStreams_;
        }

        for (const auto& stream : dynSnapshot) {
            stream->TickDynamic(
                spatialGrid_,
                adapter_,
                playerStore_.PluginFlags(),
                playerStore_.PlusFlags(),
                spatialScratch_,
                desiredMarks_,
                NextDesiredGen(),
                addScratch_,
                &deferredDeleteSink_,
                &bestActivePrio_,
                &bestActiveDuckFactor_
            );
        }
    }

    // 5. Update 1-second RX/TX rate deltas and record Tick execution duration stats
    const auto tickEnd = std::chrono::steady_clock::now();
    if (lastRateCalcAt_.time_since_epoch().count() == 0) {
        lastRateCalcAt_ = tickEnd;
    } else if ((tickEnd - lastRateCalcAt_) >= std::chrono::seconds(1)) {
        const double elapsedSec = std::chrono::duration<double>(tickEnd - lastRateCalcAt_).count();
        const uint64_t curRxPkts = totalRxVoicePackets_.load(std::memory_order_relaxed);
        const uint64_t curRxBytes = totalRxVoiceBytes_.load(std::memory_order_relaxed);
        const uint64_t curTxPkts = SumTotalTxPackets();
        const uint64_t curTxBytes = SumTotalTxBytes();
        if (elapsedSec > 0.0) {
            lastRxVoicePps_ = static_cast<uint64_t>(static_cast<double>(curRxPkts - prevRateRxPackets_) / elapsedSec);
            lastTxVoicePps_ = static_cast<uint64_t>(static_cast<double>(curTxPkts - prevRateTxPackets_) / elapsedSec);
            lastRxVoiceBps_ = static_cast<uint64_t>(static_cast<double>(curRxBytes - prevRateRxBytes_) / elapsedSec);
            lastTxVoiceBps_ = static_cast<uint64_t>(static_cast<double>(curTxBytes - prevRateTxBytes_) / elapsedSec);
        }
        prevRateRxPackets_ = curRxPkts;
        prevRateRxBytes_ = curRxBytes;
        prevRateTxPackets_ = curTxPkts;
        prevRateTxBytes_ = curTxBytes;
        lastRateCalcAt_ = tickEnd;
    }

    const uint64_t tickDurUs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(tickEnd - tickStart).count());
    UpdateTickStatistics(tickEnd, tickDurUs);
}

void ServerCore::HandlePlayerConnectRpc(uint16_t playerId, const uint8_t* rpcBytes, std::size_t rpcSize) {
    if (playerId >= kMaxPlayers) {
        return;
    }
    if (!rpcBytes || rpcSize < 4u) {
        if (const auto* existing = playerStore_.GetSlot(playerId);
            existing && existing->connected.load(std::memory_order_acquire)) {
            HandlePlayerDisconnect(playerId);
        }
        return;
    }

    // Scan for 0xDeadBeef signature inside RPC 25 payload
    const uint8_t* match = nullptr;
    for (std::size_t i = 0; i + sizeof(protocol::ConnectPacket) <= rpcSize; ++i) {
        if (std::memcmp(rpcBytes + i, protocol::kConnectSignatureBytes, 4) == 0) {
            match = rpcBytes + i;
            break;
        }
    }

    if (!match) {
        // Detect CyberMor v4.x signature (0xDEADC0DE) and warn once without routing invalid packets
        for (std::size_t i = 0; i + 4u <= rpcSize; ++i) {
            if (std::memcmp(rpcBytes + i, protocol::kCyberMorV4SignatureBytes, 4) == 0) {
                if (const auto* existing = playerStore_.GetSlot(playerId);
                    existing && existing->connected.load(std::memory_order_acquire)) {
                    HandlePlayerDisconnect(playerId);
                }
                if (playerStore_.RegisterUnsupportedV4(playerId)) {
                    log::Logger::Log(
                        log::Level::Warn,
                        "Player %hu connected with unsupported CyberMor v4.x client (protocol 4); please use SampVoice v3.x or SampVoice Plus",
                        playerId
                    );
                }
                return;
            }
        }
        // Vanilla / non-plugin reconnect on the same ID must still clear any stale session
        if (const auto* existing = playerStore_.GetSlot(playerId);
            existing && existing->connected.load(std::memory_order_acquire)) {
            HandlePlayerDisconnect(playerId);
        }
        return;
    }

    protocol::ConnectPacket conn{};
    std::memcpy(&conn, match, sizeof(conn));

    uint8_t clientProto = conn.version;
    uint32_t caps = 0;
    uint16_t clientBuild = 0;
    const std::size_t offsetAfterConn = static_cast<std::size_t>(match - rpcBytes) + sizeof(conn);
    if (offsetAfterConn + sizeof(protocol::ConnectPlusExtension) <= rpcSize) {
        protocol::ConnectPlusExtension ext{};
        std::memcpy(&ext, rpcBytes + offsetAfterConn, sizeof(ext));
        if (ext.magic == protocol::kPlusExtensionMagic) {
            caps = ext.capabilities;
            clientBuild = ext.clientBuild;
            clientProto = protocol::kPlusVersion;
        }
    }

    const uint32_t ipv4Net = adapter_.GetPlayerIpv4Net(playerId);
    if (ipv4Net == 0) {
        return;
    }

    // Ensure full stream detachment if this player ID reconnected before disconnect cleanup ran
    if (const auto* existing = playerStore_.GetSlot(playerId);
        existing && existing->connected.load(std::memory_order_acquire)) {
        HandlePlayerDisconnect(playerId);
    }

    const uint32_t serverKey = playerStore_.RegisterConnect(
        playerId, ipv4Net, conn.version, clientProto, conn.micro != 0, caps, clientBuild
    );
    if (serverKey == 0) {
        return;
    }
    if (auto* newSlot = playerStore_.GetSlot(playerId)) {
        newSlot->txPacketResetBase = SumPlayerTxPackets(playerId);
    }

    protocol::ServerInfoPacket info{};
    info.serverKey = serverKey;
    info.serverPort = udpSocket_.LocalPort();

    const auto buf = ControlPacketBuffer::Create(protocol::ControlPacketType::ServerInfo, info);
    adapter_.SendControlPacket(playerId, buf.Data(), buf.Size());

    if (clientProto >= protocol::kPlusVersion) {
        const uint32_t decodedVer = protocol::DecodeClientBuildVersion(clientBuild);
        const uint32_t maj = decodedVer / 10000u;
        const uint32_t min = (decodedVer / 100u) % 100u;
        const uint32_t pat = decodedVer % 100u;
        const bool isMobile = (caps & static_cast<uint32_t>(protocol::PlusCapabilityFlags::Mobile)) != 0u;
        log::Logger::Log(
            log::Level::Info,
            "Player %hu voice connected: SampVoice Plus %u.%u.%u (wire v%hhu, proto v%hhu, mic=%s%s)",
            playerId, maj, min, pat, conn.version, clientProto,
            (conn.micro != 0) ? "yes" : "no", isMobile ? ", mobile" : ""
        );
    } else {
        log::Logger::Log(
            log::Level::Info,
            "Player %hu voice connected: legacy v%hhu client (mic=%s)",
            playerId, conn.version, (conn.micro != 0) ? "yes" : "no"
        );
    }
}

void ServerCore::HandleControlPacket(uint16_t playerId, const uint8_t* bytes, std::size_t size) {
    if (playerId >= kMaxPlayers || !bytes || size < sizeof(protocol::ControlPacketHeader)) {
        return;
    }

    protocol::ControlPacketHeader hdr{};
    std::memcpy(&hdr, bytes, sizeof(hdr));
    if (size != sizeof(protocol::ControlPacketHeader) + hdr.length) {
        return;
    }

    const uint8_t* payload = bytes + sizeof(protocol::ControlPacketHeader);
    IncomingControlEvent ev{};
    ev.playerId = playerId;
    ev.type = hdr.packet;

    PlayerVoiceSlot* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->connected.load(std::memory_order_acquire)) {
        return;
    }

    const auto type = static_cast<protocol::ControlPacketType>(hdr.packet);
    auto bucket = PlayerVoiceSlot::ControlBucketKind::KeyEvent;
    if (type == protocol::ControlPacketType::PressKey && hdr.length == sizeof(protocol::PressKeyPacket)) {
        protocol::PressKeyPacket p{};
        std::memcpy(&p, payload, sizeof(p));
        ev.keyId = p.keyId;
        bucket = PlayerVoiceSlot::ControlBucketKind::KeyEvent;
    } else if (type == protocol::ControlPacketType::ReleaseKey && hdr.length == sizeof(protocol::ReleaseKeyPacket)) {
        protocol::ReleaseKeyPacket p{};
        std::memcpy(&p, payload, sizeof(p));
        ev.keyId = p.keyId;
        bucket = PlayerVoiceSlot::ControlBucketKind::KeyEvent;
    } else if (type == protocol::ControlPacketType::PlusTelemetryPing &&
               hdr.length == sizeof(protocol::PlusTelemetryPingPacket)) {
        protocol::PlusTelemetryPingPacket p{};
        std::memcpy(&p, payload, sizeof(p));
        ev.clientTimestampUs = p.clientTimestampUs;
        bucket = PlayerVoiceSlot::ControlBucketKind::TelemetryPing;
    } else if (type == protocol::ControlPacketType::PlusMicroState &&
               hdr.length == sizeof(protocol::PlusMicroStatePacket)) {
        if (slot->clientProtocol.load(std::memory_order_acquire) < protocol::kPlusVersion) {
            return;
        }
        protocol::PlusMicroStatePacket p{};
        std::memcpy(&p, payload, sizeof(p));
        ev.keyId = p.hasMicro ? 1u : 0u;
        bucket = PlayerVoiceSlot::ControlBucketKind::MicroState;
    } else if (type == protocol::ControlPacketType::PlusVoiceLatency &&
               hdr.length == sizeof(protocol::PlusVoiceLatencyPacket)) {
        if (slot->clientProtocol.load(std::memory_order_acquire) < protocol::kPlusVersion ||
            protocol::DecodeClientBuildVersion(slot->clientBuild.load(std::memory_order_acquire)) < 10300u) {
            return;
        }
        protocol::PlusVoiceLatencyPacket p{};
        std::memcpy(&p, payload, sizeof(p));
        ev.timeMs = p.latencyMs;
        bucket = PlayerVoiceSlot::ControlBucketKind::VoiceLatency;
    } else if (type == protocol::ControlPacketType::PlusVoiceEffectSelect &&
               hdr.length == sizeof(protocol::PlusVoiceEffectSelectPacket)) {
        if (slot->clientProtocol.load(std::memory_order_acquire) < protocol::kPlusVersion ||
            (slot->capabilities.load(std::memory_order_acquire) &
             static_cast<uint32_t>(protocol::PlusCapabilityFlags::VoiceEffects)) == 0u) {
            return;
        }
        protocol::PlusVoiceEffectSelectPacket p{};
        std::memcpy(&p, payload, sizeof(p));
        ev.keyId = protocol::IsValidVoiceEffect(p.effect) ? p.effect : uint8_t{0};
        bucket = PlayerVoiceSlot::ControlBucketKind::VoiceEffect;
    } else {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    std::string floodSummary;
    const bool rateAllowed = slot->AcceptControlPacket(
        hdr.packet, ev.keyId, bucket, now, floodSummary);
    if (!floodSummary.empty()) {
        log::Logger::Log(
            log::Level::Warn,
            "Rate-limited control packet flood from player %hu: %s",
            playerId,
            floodSummary.c_str()
        );
    }
    if (!rateAllowed) {
        totalFloodControlDrops_.fetch_add(1, std::memory_order_relaxed);
        slot->totalDroppedControlPackets.fetch_add(1, std::memory_order_relaxed);
        if (bucket == PlayerVoiceSlot::ControlBucketKind::TelemetryPing ||
            bucket == PlayerVoiceSlot::ControlBucketKind::VoiceLatency) {
            ReportRateLimitDrop(playerId, bucket, now);
        }
        return;
    }

    ev.seq = nextControlEventSeq_.fetch_add(1, std::memory_order_relaxed);
    if (!incomingControlQueue_.TryPush(ev)) {
        totalControlQueueDrops_.fetch_add(1, std::memory_order_relaxed);
        ReportControlQueueDropIfDue(now, true);
    } else if (hasDroppedControlQueueEvents_.load(std::memory_order_relaxed)) {
        ReportControlQueueDropIfDue(now, false);
    }
}

void ServerCore::DispatchControlEvent(const IncomingControlEvent& queuedEv) {
    const auto* slot = playerStore_.GetSlot(queuedEv.playerId);
    if (!slot || !slot->connected.load(std::memory_order_acquire)) {
        return;
    }

    if (queuedEv.kind == IncomingControlEvent::Kind::VoiceMute) {
        adapter_.OnVoiceMute(queuedEv.playerId, queuedEv.flag, queuedEv.timeMs, queuedEv.speaking);
        return;
    }
    if (queuedEv.kind == IncomingControlEvent::Kind::VoiceUnmute) {
        adapter_.OnVoiceUnmute(queuedEv.playerId, queuedEv.flag);
        return;
    }
    if (queuedEv.kind == IncomingControlEvent::Kind::VoiceEffectChange) {
        adapter_.OnVoiceEffectChange(
            queuedEv.playerId,
            queuedEv.keyId,
            static_cast<uint8_t>(queuedEv.timeMs & 0xFFu));
        return;
    }

    const auto type = static_cast<protocol::ControlPacketType>(queuedEv.type);
    if (type == protocol::ControlPacketType::PressKey) {
        if (slot->HasKey(queuedEv.keyId)) {
            HandleBoundKeyPress(queuedEv.playerId, queuedEv.keyId);
            adapter_.OnActivationKeyPress(queuedEv.playerId, queuedEv.keyId);
        }
    } else if (type == protocol::ControlPacketType::ReleaseKey) {
        if (queuedEv.bypassKeyCheck || slot->HasKey(queuedEv.keyId)) {
            HandleBoundKeyRelease(queuedEv.playerId, queuedEv.keyId);
            adapter_.OnActivationKeyRelease(queuedEv.playerId, queuedEv.keyId);
        }
    } else if (type == protocol::ControlPacketType::PlusTelemetryPing) {
        protocol::PlusTelemetryPingPacket p{};
        p.clientTimestampUs = queuedEv.clientTimestampUs;
        protocol::PlusTelemetryPongPacket pong{};
        pong.clientTimestampUs = p.clientTimestampUs;
        pong.serverQueueDepth = 0;
        const auto pongBuf = ControlPacketBuffer::Create(
            protocol::ControlPacketType::PlusTelemetryPong, pong
        );
        adapter_.SendControlPacket(queuedEv.playerId, pongBuf.Data(), pongBuf.Size());
    } else if (type == protocol::ControlPacketType::PlusMicroState) {
        if (slot->clientProtocol.load(std::memory_order_acquire) >= protocol::kPlusVersion) {
            const bool hasMicro = (queuedEv.keyId != 0);
            if (auto* mutableSlot = playerStore_.GetSlot(queuedEv.playerId)) {
                const bool prev = mutableSlot->microStatus.exchange(hasMicro, std::memory_order_acq_rel);
                if (prev != hasMicro) {
                    log::Logger::Log(
                        log::Level::Debug,
                        "Player %hu microphone state changed: %s",
                        queuedEv.playerId,
                        hasMicro ? "available" : "unavailable"
                    );
                    adapter_.OnMicroStateChange(queuedEv.playerId, hasMicro);
                    if (voiceStatus_) {
                        SyncPlayerVoiceStateIfChanged(queuedEv.playerId);
                    }
                }
            }
        }
    } else if (type == protocol::ControlPacketType::PlusVoiceLatency) {
        if (slot->clientProtocol.load(std::memory_order_acquire) >= protocol::kPlusVersion &&
            protocol::DecodeClientBuildVersion(slot->clientBuild.load(std::memory_order_acquire)) >= 10300u) {
            if (auto* mutableSlot = playerStore_.GetSlot(queuedEv.playerId)) {
                const int32_t clamped = static_cast<int32_t>((std::min<uint32_t>)(queuedEv.timeMs, 0x7FFFFFFFu));
                mutableSlot->voiceLatencyMs.store(clamped, std::memory_order_release);
            }
        }
    } else if (type == protocol::ControlPacketType::PlusVoiceEffectSelect) {
        HandleVoiceEffectSelect(queuedEv.playerId, queuedEv.keyId);
    }
}

void ServerCore::EnqueueSyntheticControlEvent(IncomingControlEvent& ev) {
    ev.seq = nextControlEventSeq_.fetch_add(1, std::memory_order_relaxed);
    syntheticControlQueue_.push_back(ev);
}

void ServerCore::ReportControlQueueDropIfDue(std::chrono::steady_clock::time_point now, bool droppedNow) {
    uint64_t droppedToLog = 0;
    {
        std::lock_guard lock(controlQueueDropMutex_);
        if (droppedNow) {
            ++droppedControlQueueEvents_;
            hasDroppedControlQueueEvents_.store(true, std::memory_order_release);
        }
        if (droppedControlQueueEvents_ == 0) {
            hasDroppedControlQueueEvents_.store(false, std::memory_order_release);
            return;
        }
        constexpr auto kLogInterval = std::chrono::seconds(PlayerVoiceSlot::kControlFloodLogSec);
        if (lastControlQueueDropLogTime_.time_since_epoch().count() == 0 ||
            (now - lastControlQueueDropLogTime_) >= kLogInterval) {
            droppedToLog = droppedControlQueueEvents_;
            droppedControlQueueEvents_ = 0;
            hasDroppedControlQueueEvents_.store(false, std::memory_order_release);
            lastControlQueueDropLogTime_ = now;
        }
    }
    if (droppedToLog > 0) {
        log::Logger::Log(
            log::Level::Warn,
            "Incoming control queue full: dropped %llu network control packet(s) in the last interval",
            static_cast<unsigned long long>(droppedToLog)
        );
    }
}

void ServerCore::ReportRateLimitDrop(
    uint16_t playerId,
    PlayerVoiceSlot::ControlBucketKind kind,
    std::chrono::steady_clock::time_point now
) {
    if (playerId >= kMaxPlayers) {
        return;
    }
    const std::size_t idx = (kind == PlayerVoiceSlot::ControlBucketKind::TelemetryPing) ? 0u : 1u;
    const char* const label = (idx == 0u) ? "PlusTelemetryPing" : "PlusVoiceLatency";

    bool logImmediate = false;
    uint32_t summaryCount = 0u;
    unsigned summarySecs = 0u;
    {
        std::lock_guard lock(rateDropSummaryMutex_);
        auto& st = rateDropSummaries_[playerId][idx];
        const bool noPrior = (st.lastLogTime.time_since_epoch().count() == 0);
        const bool elapsedSinceLast = !noPrior && ((now - st.lastLogTime) >= kRateDropSummaryInterval);
        if (noPrior || (st.dropped == 0u && elapsedSinceLast)) {
            st.lastLogTime = now;
            logImmediate = true;
        } else {
            ++st.dropped;
            hasPendingRateDropSummary_.store(true, std::memory_order_release);
            if (elapsedSinceLast) {
                summaryCount = st.dropped;
                summarySecs = std::max<unsigned>(
                    1u,
                    static_cast<unsigned>(std::chrono::duration_cast<std::chrono::seconds>(now - st.lastLogTime).count())
                );
                st.dropped = 0u;
                st.lastLogTime = now;
            }
        }
    }

    if (logImmediate) {
        log::Logger::Log(
            log::Level::Debug,
            "Dropped rate-limited %s from player %hu",
            label,
            playerId
        );
    } else if (summaryCount > 0u) {
        log::Logger::Log(
            log::Level::Debug,
            "Dropped %u rate-limited %s packet(s) from player %hu in the last %u s",
            summaryCount,
            label,
            playerId,
            summarySecs
        );
    }
}

void ServerCore::FlushRateLimitDrops(
    std::chrono::steady_clock::time_point now,
    bool forceAll,
    uint16_t onlyPlayerId,
    bool resetPlayer
) {
    struct PendingSummaryLog {
        uint32_t count;
        const char* label;
        uint16_t playerId;
        unsigned secs;
    };
    std::vector<PendingSummaryLog> toLog;
    {
        std::lock_guard lock(rateDropSummaryMutex_);
        const uint16_t startPid = (onlyPlayerId < kMaxPlayers) ? onlyPlayerId : 0u;
        const uint16_t endPid = (onlyPlayerId < kMaxPlayers) ? static_cast<uint16_t>(onlyPlayerId + 1u)
                                                             : static_cast<uint16_t>(kMaxPlayers);
        for (uint16_t pid = startPid; pid < endPid; ++pid) {
            for (std::size_t idx = 0u; idx < 2u; ++idx) {
                auto& st = rateDropSummaries_[pid][idx];
                if (st.dropped > 0u) {
                    const bool due = forceAll || (st.lastLogTime.time_since_epoch().count() == 0) ||
                        ((now - st.lastLogTime) >= kRateDropSummaryInterval);
                    if (due) {
                        const unsigned secs = std::max<unsigned>(
                            1u,
                            static_cast<unsigned>(
                                std::chrono::duration_cast<std::chrono::seconds>(now - st.lastLogTime).count())
                        );
                        toLog.push_back({
                            st.dropped,
                            (idx == 0u) ? "PlusTelemetryPing" : "PlusVoiceLatency",
                            pid,
                            secs
                        });
                        st.dropped = 0u;
                        st.lastLogTime = now;
                    }
                }
                if (resetPlayer) {
                    st = {};
                }
            }
        }
        bool anyLeft = false;
        for (const auto& perPlayer : rateDropSummaries_) {
            if (perPlayer[0].dropped > 0u || perPlayer[1].dropped > 0u) {
                anyLeft = true;
                break;
            }
        }
        hasPendingRateDropSummary_.store(anyLeft, std::memory_order_release);
    }

    for (const auto& entry : toLog) {
        log::Logger::Log(
            log::Level::Debug,
            "Dropped %u rate-limited %s packet(s) from player %hu in the last %u s",
            entry.count,
            entry.label,
            entry.playerId,
            entry.secs
        );
    }
}

void ServerCore::HandlePlayerDisconnect(uint16_t playerId) {
    if (playerId >= kMaxPlayers) {
        return;
    }

    FlushRateLimitDrops(std::chrono::steady_clock::now(), true, playerId, true);

    ClearPlayerKeyBindings(playerId);
    if (maxTalkMs_[playerId] != 0u) {
        maxTalkMs_[playerId] = 0u;
        maxTalkMuteMs_[playerId] = 0u;
        maxTalkReleaseKeys_[playerId] = false;
        talkCappedPlayers_.erase(std::remove(talkCappedPlayers_.begin(), talkCappedPlayers_.end(), playerId),
                                 talkCappedPlayers_.end());
    }
    talkStartAt_[playerId] = {};
    bestActivePrio_[playerId] = 0u;
    prevBestActivePrio_[playerId] = 0u;
    bestActiveDuckPct_[playerId] = 100u;
    prevBestActiveDuckPct_[playerId] = 100u;
    bestActiveDuckFactor_[playerId] = 1.0f;
    duckTransitionAt_[playerId] = {};
    duckTransitionFrom_[playerId] = 0.0f;
    duckTransitionTo_[playerId] = 0.0f;
    duckTransitionDurationMs_[playerId] = 0u;

    std::vector<uint32_t> speakerStreams;
    std::vector<uint32_t> listenerStreams;
    if (const auto* slot = playerStore_.GetSlot(playerId)) {
        std::shared_lock lock(slot->dataMutex);
        speakerStreams = slot->speakerStreams;
        listenerStreams = slot->listenerStreams;
    }

    for (uint32_t sid : speakerStreams) {
        if (const auto stream = streamPool_.Get(sid)) {
            stream->DetachSpeaker(playerId);
        }
    }
    for (uint32_t sid : listenerStreams) {
        if (const auto stream = streamPool_.Get(sid)) {
            stream->DetachListener(playerId, adapter_, false, false, &deferredDeleteSink_);
        }
    }

    {
        std::lock_guard lock(dynamicStreamsMutex_);
        for (const auto& stream : dynamicStreams_) {
            if (stream) {
                stream->DetachListener(playerId, adapter_, false, false);
                stream->UnblockListener(playerId);
                stream->ClearListenerVolumeFactor(playerId);
            }
        }
    }

    speaking_[playerId] = false;
    ClearPairMutesForPlayer(playerId);
    deferredDeleteSink_.ClearPlayer(playerId);
    UntrackTimedMute(playerId);
    uint8_t lastVoiceEffect = 0;
    if (const auto* fxSlot = playerStore_.GetSlot(playerId)) {
        lastVoiceEffect = fxSlot->voiceFxCurrent.load(std::memory_order_acquire);
    }
    playerStore_.RegisterDisconnect(playerId);
    if (lastVoiceEffect != 0u) {
        BroadcastVoiceEffectEntry(playerId, 0u, playerId);
    }
    if (auto* resetSlot = playerStore_.GetSlot(playerId)) {
        resetSlot->txPacketResetBase = SumPlayerTxPackets(playerId);
    }

    if (voiceStatus_) {
        const uint8_t clearState = static_cast<uint8_t>(protocol::PlayerVoiceState::Ok);
        const bool wasTracked = voiceStateConnected_[playerId] || lastSentVoiceState_[playerId] != clearState;
        voiceStateConnected_[playerId] = false;
        lastSentVoiceState_[playerId] = clearState;
        if (wasTracked) {
            BroadcastVoiceStateEntry(playerId, clearState, playerId);
        }
    }
}

// -----------------------------------------------------------------------------
// Pawn Native Operations
// -----------------------------------------------------------------------------

void ServerCore::SvDebug(bool enabled) {
    log::Logger::SetLevel(enabled ? log::Level::Debug : log::Level::Info);
    if (enabled && !effectiveConfigLogged_ && !effectiveConfigLine_.empty()) {
        effectiveConfigLogged_ = true;
        log::Logger::Log(log::Level::Debug, "%s", effectiveConfigLine_.c_str());
    }
}

void ServerCore::SvInit(uint32_t bitrate) {
    bool clamped = false;
    const uint32_t normalized = protocol::clampOpusBitrate(bitrate, &clamped);
    if (clamped) {
        log::Logger::Log(
            log::Level::Warn,
            "SvInit: bitrate %u bps outside valid range [%u..%u]; clamping to %u bps",
            bitrate,
            protocol::kMinBitrate,
            protocol::kMaxBitrate,
            normalized
        );
    }
    bitrate_.store(normalized, std::memory_order_release);
}

uint8_t ServerCore::SvGetVersion(uint16_t playerId) const {
    const auto* slot = playerStore_.GetSlot(playerId);
    return slot ? slot->pluginVersion.load(std::memory_order_acquire) : 0;
}

uint8_t ServerCore::SvGetClientProtocol(uint16_t playerId) const {
    const auto* slot = playerStore_.GetSlot(playerId);
    return slot ? slot->clientProtocol.load(std::memory_order_acquire) : 0;
}

uint32_t ServerCore::SvGetPlusCapabilities(uint16_t playerId) const {
    const auto* slot = playerStore_.GetSlot(playerId);
    return slot ? slot->capabilities.load(std::memory_order_acquire) : 0;
}

uint32_t ServerCore::SvGetPlusClientVersion(uint16_t playerId) const {
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!slot ||
        !slot->connected.load(std::memory_order_acquire) ||
        slot->clientProtocol.load(std::memory_order_acquire) < protocol::kPlusVersion) {
        return 0;
    }
    return protocol::DecodeClientBuildVersion(slot->clientBuild.load(std::memory_order_acquire));
}

bool ServerCore::SvIsPlayerVoiceReady(uint16_t playerId) const {
    const auto* slot = playerStore_.GetSlot(playerId);
    return slot &&
           slot->connected.load(std::memory_order_acquire) &&
           slot->hasPlugin.load(std::memory_order_acquire) &&
           slot->voiceReady.load(std::memory_order_acquire);
}

bool ServerCore::SvIsPlayerSpeaking(uint16_t playerId) const {
    return playerId < kMaxPlayers && speaking_[playerId];
}

int32_t ServerCore::SvGetPlayerVoiceStatus(uint16_t playerId) const {
    if (playerId >= kMaxPlayers || !adapter_.IsPlayerConnected(playerId)) {
        return -1;
    }
    return static_cast<int32_t>(ComputePlayerVoiceState(playerId));
}

int32_t ServerCore::SvGetPlayerVoiceLatency(uint16_t playerId) const {
    if (playerId >= kMaxPlayers || !adapter_.IsPlayerConnected(playerId)) {
        return -1;
    }
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!slot ||
        !slot->connected.load(std::memory_order_acquire) ||
        !slot->hasPlugin.load(std::memory_order_acquire) ||
        slot->clientProtocol.load(std::memory_order_acquire) < protocol::kPlusVersion ||
        playerStore_.PlusClientVersions()[playerId].load(std::memory_order_acquire) < 10300u) {
        return -1;
    }
    return slot->voiceLatencyMs.load(std::memory_order_acquire);
}

bool ServerCore::SvIsValidStream(uint32_t streamId) const {
    return static_cast<bool>(streamPool_.Get(streamId));
}

bool ServerCore::SvIsValidEffect(uint32_t effectId) const {
    return static_cast<bool>(effectPool_.Get(effectId));
}

void ServerCore::ClearPairMutesForPlayer(uint16_t playerId) noexcept {
    if (!pairMuteMatrix_ || playerId >= kMaxPlayers) {
        return;
    }
    for (std::size_t w = 0; w < kPairMuteRowWords; ++w) {
        pairMuteMatrix_[playerId][w].store(0u, std::memory_order_release);
    }
    const std::size_t colWord = static_cast<std::size_t>(playerId) >> 5;
    const uint32_t bitMask = uint32_t{1} << (playerId & 31);
    const uint32_t clearMask = ~bitMask;
    for (uint16_t s = 0; s < kMaxPlayers; ++s) {
        if ((pairMuteMatrix_[s][colWord].load(std::memory_order_relaxed) & bitMask) != 0u) {
            pairMuteMatrix_[s][colWord].fetch_and(clearMask, std::memory_order_acq_rel);
        }
    }
}

void ServerCore::ClearAllPairMutes() noexcept {
    if (!pairMuteMatrix_) {
        return;
    }
    for (uint16_t s = 0; s < kMaxPlayers; ++s) {
        for (std::size_t w = 0; w < kPairMuteRowWords; ++w) {
            pairMuteMatrix_[s][w].store(0u, std::memory_order_relaxed);
        }
    }
}

bool ServerCore::SvMutePlayerForListener(uint16_t speakerId, uint16_t listenerId) {
    if (!pairMuteMatrix_ ||
        speakerId >= kMaxPlayers ||
        listenerId >= kMaxPlayers ||
        speakerId == listenerId ||
        !adapter_.IsPlayerConnected(speakerId) ||
        !adapter_.IsPlayerConnected(listenerId)) {
        return false;
    }
    const std::size_t w = static_cast<std::size_t>(listenerId) >> 5;
    const uint32_t bit = uint32_t{1} << (listenerId & 31);
    return (pairMuteMatrix_[speakerId][w].fetch_or(bit, std::memory_order_acq_rel) & bit) == 0u;
}

bool ServerCore::SvUnmutePlayerForListener(uint16_t speakerId, uint16_t listenerId) {
    if (!pairMuteMatrix_ ||
        speakerId >= kMaxPlayers ||
        listenerId >= kMaxPlayers ||
        speakerId == listenerId ||
        !adapter_.IsPlayerConnected(speakerId) ||
        !adapter_.IsPlayerConnected(listenerId)) {
        return false;
    }
    const std::size_t w = static_cast<std::size_t>(listenerId) >> 5;
    const uint32_t bit = uint32_t{1} << (listenerId & 31);
    return (pairMuteMatrix_[speakerId][w].fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0u;
}

bool ServerCore::SvIsPlayerMutedForListener(uint16_t speakerId, uint16_t listenerId) const {
    if (!pairMuteMatrix_ ||
        speakerId >= kMaxPlayers ||
        listenerId >= kMaxPlayers ||
        speakerId == listenerId ||
        !adapter_.IsPlayerConnected(speakerId) ||
        !adapter_.IsPlayerConnected(listenerId)) {
        return false;
    }
    const std::size_t w = static_cast<std::size_t>(listenerId) >> 5;
    const uint32_t bit = uint32_t{1} << (listenerId & 31);
    return (pairMuteMatrix_[speakerId][w].load(std::memory_order_acquire) & bit) != 0u;
}

bool ServerCore::SvHasMicro(uint16_t playerId) const {
    const auto* slot = playerStore_.GetSlot(playerId);
    return slot && slot->microStatus.load(std::memory_order_acquire);
}

bool ServerCore::SvStartRecord(uint16_t playerId) {
    auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->hasPlugin.load(std::memory_order_acquire)) {
        return false;
    }
    const bool prev = slot->recordStatus.exchange(true, std::memory_order_acq_rel);
    if (!prev) {
        const auto buf = ControlPacketBuffer::CreateEmpty(protocol::ControlPacketType::StartRecord);
        adapter_.SendControlPacket(playerId, buf.Data(), buf.Size());
    }
    return !prev;
}

bool ServerCore::SvStopRecord(uint16_t playerId) {
    auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->hasPlugin.load(std::memory_order_acquire)) {
        return false;
    }
    const bool prev = slot->recordStatus.exchange(false, std::memory_order_acq_rel);
    if (prev) {
        const auto buf = ControlPacketBuffer::CreateEmpty(protocol::ControlPacketType::StopRecord);
        adapter_.SendControlPacket(playerId, buf.Data(), buf.Size());
    }
    return prev;
}

bool ServerCore::SvAddKey(uint16_t playerId, uint8_t keyId) {
    auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->hasPlugin.load(std::memory_order_acquire)) {
        return false;
    }
    if (!slot->AddKey(keyId)) {
        return false;
    }
    const protocol::AddKeyPacket pkt{keyId};
    const auto buf = ControlPacketBuffer::Create(protocol::ControlPacketType::AddKey, pkt);
    adapter_.SendControlPacket(playerId, buf.Data(), buf.Size());
    return true;
}

bool ServerCore::SvHasKey(uint16_t playerId, uint8_t keyId) const {
    const auto* slot = playerStore_.GetSlot(playerId);
    return slot && slot->HasKey(keyId);
}

bool ServerCore::SvRemoveKey(uint16_t playerId, uint8_t keyId) {
    auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->hasPlugin.load(std::memory_order_acquire)) {
        return false;
    }
    bool wasPressed = false;
    if (!slot->RemoveKey(keyId, &wasPressed)) {
        return false;
    }
    auto& bindings = keyBindings_[playerId];
    bindings.erase(
        std::remove_if(bindings.begin(), bindings.end(), [keyId](const PlayerKeyBinding& b) {
            return b.keyId == keyId;
        }),
        bindings.end()
    );
    HandleBoundKeyRelease(playerId, keyId);
    SendKeyBindings(playerId);
    const protocol::RemoveKeyPacket pkt{keyId};
    const auto buf = ControlPacketBuffer::Create(protocol::ControlPacketType::RemoveKey, pkt);
    adapter_.SendControlPacket(playerId, buf.Data(), buf.Size());
    if (wasPressed) {
        IncomingControlEvent relEv{};
        relEv.kind = IncomingControlEvent::Kind::ControlPacket;
        relEv.playerId = playerId;
        relEv.type = static_cast<uint16_t>(protocol::ControlPacketType::ReleaseKey);
        relEv.keyId = keyId;
        relEv.bypassKeyCheck = true;
        EnqueueSyntheticControlEvent(relEv);
    }
    return true;
}

bool ServerCore::SvRemoveAllKeys(uint16_t playerId) {
    auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->hasPlugin.load(std::memory_order_acquire)) {
        return false;
    }
    keyBindings_[playerId].clear();
    SendKeyBindings(playerId);
    boundHeldKeys_[playerId].fill(0u);
    auto toDetach = boundSpeakerStreams_[playerId];
    boundSpeakerStreams_[playerId].clear();
    for (uint32_t sid : toDetach) {
        if (const auto stream = streamPool_.Get(sid)) {
            if (stream->DetachSpeaker(playerId)) {
                playerStore_.DetachSpeakerStream(playerId, sid);
                SyncSpeakerStreams(playerId);
            }
        }
    }
    const std::vector<uint8_t> pressedKeys = slot->ClearKeys();
    const auto buf = ControlPacketBuffer::CreateEmpty(protocol::ControlPacketType::RemoveAllKeys);
    adapter_.SendControlPacket(playerId, buf.Data(), buf.Size());
    for (uint8_t keyId : pressedKeys) {
        IncomingControlEvent relEv{};
        relEv.kind = IncomingControlEvent::Kind::ControlPacket;
        relEv.playerId = playerId;
        relEv.type = static_cast<uint16_t>(protocol::ControlPacketType::ReleaseKey);
        relEv.keyId = keyId;
        relEv.bypassKeyCheck = true;
        EnqueueSyntheticControlEvent(relEv);
    }
    return true;
}

bool ServerCore::SvBindKeyToStream(uint16_t playerId, uint8_t keyId, uint32_t streamId) {
    auto* slot = playerStore_.GetSlot(playerId);
    const auto stream = streamPool_.Get(streamId);
    if (!slot || !slot->hasPlugin.load(std::memory_order_acquire) || !stream) {
        return false;
    }

    auto& bindings = keyBindings_[playerId];
    // Prune any bindings targeting streams that were already deleted
    bindings.erase(
        std::remove_if(bindings.begin(), bindings.end(), [this](const PlayerKeyBinding& b) {
            return !streamPool_.Get(b.streamId);
        }),
        bindings.end()
    );

    for (const auto& b : bindings) {
        if (b.keyId == keyId && b.streamId == streamId) {
            if (!slot->HasKey(keyId)) {
                (void)SvAddKey(playerId, keyId);
            }
            return true;
        }
    }

    if (bindings.size() >= kMaxKeyBindingsPerPlayer) {
        const auto now = std::chrono::steady_clock::now();
        auto& lastWarn = lastBindLimitWarnAt_[playerId];
        if (lastWarn.time_since_epoch().count() == 0 || (now - lastWarn) >= std::chrono::seconds(60)) {
            lastWarn = now;
            log::Logger::Log(
                log::Level::Warn,
                "SvBindKeyToStream: player %hu reached max %zu key-to-stream bindings",
                playerId,
                kMaxKeyBindingsPerPlayer
            );
        }
        return false;
    }

    if (!slot->HasKey(keyId)) {
        if (!SvAddKey(playerId, keyId)) {
            return false;
        }
    }

    bindings.push_back(PlayerKeyBinding{keyId, streamId});
    const bool keyHeld = (boundHeldKeys_[playerId][keyId >> 6] & (uint64_t{1} << (keyId & 63))) != 0u;
    if (keyHeld) {
        (void)AttachSpeakerFromBinding(streamId, playerId);
    }
    SendKeyBindings(playerId);
    return true;
}

bool ServerCore::SvUnbindKeyFromStream(uint16_t playerId, uint8_t keyId, uint32_t streamId) {
    if (playerId >= kMaxPlayers) {
        return false;
    }
    auto& bindings = keyBindings_[playerId];
    bool removed = false;
    for (std::size_t i = 0; i < bindings.size();) {
        if (bindings[i].keyId == keyId && bindings[i].streamId == streamId) {
            bindings[i] = bindings.back();
            bindings.pop_back();
            removed = true;
            break;
        } else {
            ++i;
        }
    }
    if (!removed) {
        return false;
    }
    SendKeyBindings(playerId);

    const bool keyHeld = (boundHeldKeys_[playerId][keyId >> 6] & (uint64_t{1} << (keyId & 63))) != 0u;
    if (keyHeld) {
        auto& boundStreams = boundSpeakerStreams_[playerId];
        const auto bsIt = std::find(boundStreams.begin(), boundStreams.end(), streamId);
        if (bsIt != boundStreams.end()) {
            bool anotherHeldKeyBound = false;
            for (const auto& b : bindings) {
                if (b.streamId == streamId &&
                    (boundHeldKeys_[playerId][b.keyId >> 6] & (uint64_t{1} << (b.keyId & 63))) != 0u) {
                    anotherHeldKeyBound = true;
                    break;
                }
            }
            if (!anotherHeldKeyBound) {
                boundStreams.erase(bsIt);
                if (const auto stream = streamPool_.Get(streamId)) {
                    if (stream->DetachSpeaker(playerId)) {
                        playerStore_.DetachSpeakerStream(playerId, streamId);
                        SyncSpeakerStreams(playerId);
                    }
                }
            }
        }
    }
    return true;
}

bool ServerCore::SvIsKeyBoundToStream(uint16_t playerId, uint8_t keyId, uint32_t streamId) const {
    if (playerId >= kMaxPlayers || !streamPool_.Get(streamId)) {
        return false;
    }
    for (const auto& b : keyBindings_[playerId]) {
        if (b.keyId == keyId && b.streamId == streamId) {
            return true;
        }
    }
    return false;
}

int32_t ServerCore::SvUnbindAllKeys(uint16_t playerId) {
    if (playerId >= kMaxPlayers) {
        return 0;
    }
    auto& bindings = keyBindings_[playerId];
    bindings.erase(
        std::remove_if(bindings.begin(), bindings.end(), [this](const PlayerKeyBinding& b) {
            return !streamPool_.Get(b.streamId);
        }),
        bindings.end()
    );
    const int32_t count = static_cast<int32_t>(bindings.size());
    bindings.clear();
    if (count > 0) {
        SendKeyBindings(playerId);
    }

    auto toDetach = std::move(boundSpeakerStreams_[playerId]);
    boundSpeakerStreams_[playerId].clear();
    for (uint32_t sid : toDetach) {
        if (const auto stream = streamPool_.Get(sid)) {
            if (stream->DetachSpeaker(playerId)) {
                playerStore_.DetachSpeakerStream(playerId, sid);
                SyncSpeakerStreams(playerId);
            }
        }
    }
    return count;
}

bool ServerCore::AttachSpeakerFromBinding(uint32_t streamId, uint16_t playerId) {
    const auto stream = streamPool_.Get(streamId);
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!stream || !slot || !slot->hasPlugin.load(std::memory_order_acquire)) {
        return false;
    }
    if (stream->HasSpeaker(playerId)) {
        return false; // Already attached (manually by script or earlier key press)
    }
    if (!stream->AttachSpeaker(playerId)) {
        return false;
    }
    playerStore_.AttachSpeakerStream(playerId, streamId);
    SyncSpeakerStreams(playerId);
    auto& bound = boundSpeakerStreams_[playerId];
    if (std::find(bound.begin(), bound.end(), streamId) == bound.end()) {
        bound.push_back(streamId);
    }
    return true;
}

void ServerCore::HandleBoundKeyPress(uint16_t playerId, uint8_t keyId) {
    if (playerId >= kMaxPlayers) {
        return;
    }
    boundHeldKeys_[playerId][keyId >> 6] |= (uint64_t{1} << (keyId & 63));
    const auto& bindings = keyBindings_[playerId];
    if (bindings.empty()) {
        return;
    }
    // Copy targets in case streamPool checks mutate stale entries separately
    std::array<uint32_t, kMaxKeyBindingsPerPlayer> targetStreams{};
    std::size_t targetCount = 0;
    for (const auto& b : bindings) {
        if (b.keyId == keyId && targetCount < targetStreams.size()) {
            targetStreams[targetCount++] = b.streamId;
        }
    }
    for (std::size_t i = 0; i < targetCount; ++i) {
        (void)AttachSpeakerFromBinding(targetStreams[i], playerId);
    }
}

void ServerCore::HandleBoundKeyRelease(uint16_t playerId, uint8_t keyId) {
    if (playerId >= kMaxPlayers) {
        return;
    }
    boundHeldKeys_[playerId][keyId >> 6] &= ~(uint64_t{1} << (keyId & 63));
    auto& bound = boundSpeakerStreams_[playerId];
    if (bound.empty()) {
        return;
    }
    const auto& bindings = keyBindings_[playerId];
    std::size_t i = 0;
    while (i < bound.size()) {
        const uint32_t sid = bound[i];
        bool stillHeld = false;
        for (const auto& b : bindings) {
            if (b.streamId == sid &&
                (boundHeldKeys_[playerId][b.keyId >> 6] & (uint64_t{1} << (b.keyId & 63))) != 0u) {
                stillHeld = true;
                break;
            }
        }
        if (!stillHeld) {
            bound[i] = bound.back();
            bound.pop_back();
            if (const auto stream = streamPool_.Get(sid)) {
                if (stream->DetachSpeaker(playerId)) {
                    playerStore_.DetachSpeakerStream(playerId, sid);
                    SyncSpeakerStreams(playerId);
                }
            }
        } else {
            ++i;
        }
    }
}

void ServerCore::ClearPlayerKeyBindings(uint16_t playerId) {
    if (playerId >= kMaxPlayers) {
        return;
    }
    keyBindings_[playerId].clear();
    boundSpeakerStreams_[playerId].clear();
    boundHeldKeys_[playerId].fill(0u);
    lastBindLimitWarnAt_[playerId] = {};
}

void ServerCore::UntrackBoundSpeakerStream(uint16_t playerId, uint32_t streamId) {
    if (playerId >= kMaxPlayers) {
        return;
    }
    auto& bound = boundSpeakerStreams_[playerId];
    const auto it = std::find(bound.begin(), bound.end(), streamId);
    if (it != bound.end()) {
        *it = bound.back();
        bound.pop_back();
    }
}

void ServerCore::TrackTimedMute(uint16_t playerId) {
    std::lock_guard lock(timedMutesMutex_);
    if (std::find(timedMutedPlayers_.begin(), timedMutedPlayers_.end(), playerId) == timedMutedPlayers_.end()) {
        timedMutedPlayers_.push_back(playerId);
    }
}

void ServerCore::UntrackTimedMute(uint16_t playerId) {
    std::lock_guard lock(timedMutesMutex_);
    const auto it = std::find(timedMutedPlayers_.begin(), timedMutedPlayers_.end(), playerId);
    if (it != timedMutedPlayers_.end()) {
        *it = timedMutedPlayers_.back();
        timedMutedPlayers_.pop_back();
    }
}

void ServerCore::ProcessExpiredMutes(std::chrono::steady_clock::time_point now) {
    expiredMutesScratch_.clear();
    {
        std::lock_guard lock(timedMutesMutex_);
        if (timedMutedPlayers_.empty()) {
            return;
        }
        std::size_t i = 0;
        while (i < timedMutedPlayers_.size()) {
            const uint16_t pid = timedMutedPlayers_[i];
            PlayerVoiceSlot* slot = playerStore_.GetSlot(pid);
            if (!slot ||
                !slot->connected.load(std::memory_order_acquire) ||
                !slot->muteTimed ||
                !slot->muteStatus.load(std::memory_order_acquire)) {
                if (slot) {
                    slot->muteTimed = false;
                    slot->muteExpireAt = {};
                }
                timedMutedPlayers_[i] = timedMutedPlayers_.back();
                timedMutedPlayers_.pop_back();
                continue;
            }
            if (now >= slot->muteExpireAt) {
                slot->muteTimed = false;
                slot->muteExpireAt = {};
                timedMutedPlayers_[i] = timedMutedPlayers_.back();
                timedMutedPlayers_.pop_back();
                if (slot->muteStatus.exchange(false, std::memory_order_acq_rel)) {
                    expiredMutesScratch_.push_back(pid);
                }
                continue;
            }
            ++i;
        }
    }

    if (expiredMutesScratch_.empty()) {
        return;
    }

    const auto unmuteBuf = ControlPacketBuffer::CreateEmpty(protocol::ControlPacketType::MuteDisable);
    for (uint16_t pid : expiredMutesScratch_) {
        adapter_.SendControlPacket(pid, unmuteBuf.Data(), unmuteBuf.Size());
    }
    for (uint16_t pid : expiredMutesScratch_) {
        adapter_.OnVoiceUnmute(pid, true);
    }
}

bool ServerCore::SvMutePlayerStatus(uint16_t playerId) const {
    const auto* slot = playerStore_.GetSlot(playerId);
    return slot && slot->muteStatus.load(std::memory_order_acquire);
}

bool ServerCore::SvMutePlayerEnable(uint16_t playerId, bool releaseKeys, uint32_t timeMs) {
    auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->hasPlugin.load(std::memory_order_acquire)) {
        return false;
    }

    // Capture speaker attachment right when SvMutePlayerEnable is called (before releasing keys
    // or muting), because scripts may detach speaker streams in OnPlayerActivationKeyRelease before
    // OnPlayerVoiceMute is dispatched on the next tick.
    bool speaking = false;
    if (!slot->muteStatus.load(std::memory_order_acquire)) {
        std::shared_lock lock(slot->dataMutex);
        speaking = !slot->speakerStreams.empty();
    }

    if (timeMs > kMaxMuteDurationMs) {
        log::Logger::Log(
            log::Level::Warn,
            "SvMutePlayerEnable: player %hu duration %u ms exceeds 24h limit; clamping to %u ms",
            playerId,
            timeMs,
            kMaxMuteDurationMs
        );
        timeMs = kMaxMuteDurationMs;
    }

    const bool wasMuted = slot->muteStatus.exchange(true, std::memory_order_acq_rel);
    if (timeMs > 0) {
        slot->muteTimed = true;
        slot->muteExpireAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeMs);
        TrackTimedMute(playerId);
    } else {
        slot->muteTimed = false;
        slot->muteExpireAt = {};
        UntrackTimedMute(playerId);
    }

    if (!wasMuted) {
        const auto buf = ControlPacketBuffer::CreateEmpty(protocol::ControlPacketType::MuteEnable);
        adapter_.SendControlPacket(playerId, buf.Data(), buf.Size());
    }
    SendMuteInfo(playerId, timeMs); // also when a new duration replaces the running one

    if (releaseKeys) {
        if (slot->clientProtocol.load(std::memory_order_acquire) >= protocol::kPlusVersion) {
            const auto latchBuf = ControlPacketBuffer::CreateEmpty(protocol::ControlPacketType::PlusMuteKeyLatch);
            adapter_.SendControlPacket(playerId, latchBuf.Data(), latchBuf.Size());
        }

        const auto releasedKeys = slot->ReleaseAllPressedKeys();
        for (uint8_t keyId : releasedKeys) {
            IncomingControlEvent relEv{};
            relEv.kind = IncomingControlEvent::Kind::ControlPacket;
            relEv.playerId = playerId;
            relEv.type = static_cast<uint16_t>(protocol::ControlPacketType::ReleaseKey);
            relEv.keyId = keyId;
            relEv.bypassKeyCheck = true;
            EnqueueSyntheticControlEvent(relEv);
        }
    }

    if (!wasMuted) {
        IncomingControlEvent muteEv{};
        muteEv.kind = IncomingControlEvent::Kind::VoiceMute;
        muteEv.playerId = playerId;
        muteEv.flag = releaseKeys;
        muteEv.speaking = speaking;
        muteEv.timeMs = timeMs;
        EnqueueSyntheticControlEvent(muteEv);
    }
    return true;
}

bool ServerCore::SvMutePlayerDisable(uint16_t playerId) {
    auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->hasPlugin.load(std::memory_order_acquire)) {
        return false;
    }
    slot->muteTimed = false;
    slot->muteExpireAt = {};
    UntrackTimedMute(playerId);

    if (slot->muteStatus.exchange(false, std::memory_order_acq_rel)) {
        const auto buf = ControlPacketBuffer::CreateEmpty(protocol::ControlPacketType::MuteDisable);
        adapter_.SendControlPacket(playerId, buf.Data(), buf.Size());

        IncomingControlEvent unmuteEv{};
        unmuteEv.kind = IncomingControlEvent::Kind::VoiceUnmute;
        unmuteEv.playerId = playerId;
        unmuteEv.flag = false;
        EnqueueSyntheticControlEvent(unmuteEv);
        return true;
    }
    return false;
}

int32_t ServerCore::SvMutePlayerRemaining(uint16_t playerId) const {
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->hasPlugin.load(std::memory_order_acquire) || !slot->muteStatus.load(std::memory_order_acquire)) {
        return -1;
    }
    if (!slot->muteTimed) {
        return 0;
    }
    const auto now = std::chrono::steady_clock::now();
    if (slot->muteExpireAt <= now) {
        return 1;
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(slot->muteExpireAt - now).count();
    return ms > 0 ? static_cast<int32_t>(ms) : 1;
}

bool ServerCore::SetListenerEnabled(uint16_t playerId, bool enabled) {
    auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->hasPlugin.load(std::memory_order_acquire)) {
        return false;
    }
    const bool prev = slot->listenerEnabled.exchange(enabled, std::memory_order_acq_rel);
    if (prev == enabled) {
        return false;
    }
    if (slot->clientProtocol.load(std::memory_order_acquire) >= protocol::kPlusVersion &&
        adapter_.IsPlayerConnected(playerId)) {
        const protocol::PlusListenerStatePacket pkt{enabled ? uint8_t{1} : uint8_t{0}};
        const auto buf = ControlPacketBuffer::Create(protocol::ControlPacketType::PlusListenerState, pkt);
        adapter_.SendControlPacket(playerId, buf.Data(), buf.Size());
    }
    if (voiceStatus_) {
        SyncPlayerVoiceStateIfChanged(playerId);
    }
    return true;
}

void ServerCore::SyncSpeakerStreams(uint16_t playerId) {
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!slot ||
        !slot->connected.load(std::memory_order_acquire) ||
        !slot->hasPlugin.load(std::memory_order_acquire) ||
        slot->clientProtocol.load(std::memory_order_acquire) < protocol::kPlusVersion ||
        !adapter_.IsPlayerConnected(playerId)) {
        return;
    }

    std::vector<uint32_t> attachedIds;
    {
        std::shared_lock lock(slot->dataMutex);
        attachedIds = slot->speakerStreams;
    }

    struct StreamMeta {
        uint64_t    seq{0};
        uint32_t    id{0};
        uint32_t    color{0};
        uint8_t     kind{0};
        std::string name{};
    };
    std::vector<StreamMeta> metas;
    metas.reserve(attachedIds.size());
    for (uint32_t sid : attachedIds) {
        if (const auto s = streamPool_.Get(sid)) {
            const uint8_t kind = s->IsLocal() ? 1u : 0u;
            metas.push_back({s->GetCreationSeq(), sid, s->GetColor(), kind, s->GetName()});
        }
    }
    std::sort(metas.begin(), metas.end(), [](const StreamMeta& a, const StreamMeta& b) {
        return a.seq < b.seq;
    });

    std::vector<uint8_t> payload;
    payload.reserve(sizeof(protocol::PlusSpeakerStreamsPacket) + metas.size() * 24u);
    payload.resize(sizeof(protocol::PlusSpeakerStreamsPacket), 0);

    uint16_t written = 0;
    bool truncated = false;
    for (const auto& m : metas) {
        const std::size_t nameLen = (std::min<std::size_t>)(m.name.size(), 128u);
        const std::size_t entryBytes = sizeof(protocol::PlusSpeakerStreamEntryHeader) + nameLen;
        if (payload.size() + entryBytes > protocol::kMaxControlPayloadSize) {
            truncated = true;
            break;
        }
        protocol::PlusSpeakerStreamEntryHeader eh{};
        eh.streamId = m.id;
        eh.color    = m.color;
        eh.nameLen  = static_cast<uint16_t>(nameLen);
        eh.kind     = m.kind;
        const std::size_t off = payload.size();
        payload.resize(off + entryBytes);
        std::memcpy(payload.data() + off, &eh, sizeof(eh));
        if (nameLen > 0) {
            std::memcpy(payload.data() + off + sizeof(eh), m.name.data(), nameLen);
        }
        ++written;
    }

    protocol::PlusSpeakerStreamsPacket hdr{};
    hdr.count = written;
    std::memcpy(payload.data(), &hdr, sizeof(hdr));

    if (truncated) {
        log::Logger::Log(
            log::Level::Warn,
            "PlusSpeakerStreams truncated for player %hu: wrote %hu of %zu stream(s) (limit %zu bytes)",
            playerId,
            written,
            metas.size(),
            protocol::kMaxControlPayloadSize
        );
    }

    const auto buf = ControlPacketBuffer::CreateRaw(
        protocol::ControlPacketType::PlusSpeakerStreams,
        payload.data(),
        payload.size()
    );
    adapter_.SendControlPacket(playerId, buf.Data(), buf.Size());
    log::Logger::Log(
        log::Level::Debug,
        "Sent PlusSpeakerStreams to player %hu (count=%hu, bytes=%zu)",
        playerId,
        written,
        payload.size()
    );
}

uint8_t ServerCore::ComputePlayerVoiceState(uint16_t playerId) const noexcept {
    if (playerId >= kMaxPlayers || !adapter_.IsPlayerConnected(playerId)) {
        return static_cast<uint8_t>(protocol::PlayerVoiceState::Ok);
    }
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!slot ||
        !slot->connected.load(std::memory_order_acquire) ||
        !slot->hasPlugin.load(std::memory_order_acquire) ||
        !slot->listenerEnabled.load(std::memory_order_acquire)) {
        return static_cast<uint8_t>(protocol::PlayerVoiceState::CannotHear);
    }
    return slot->microStatus.load(std::memory_order_acquire)
        ? static_cast<uint8_t>(protocol::PlayerVoiceState::Ok)
        : static_cast<uint8_t>(protocol::PlayerVoiceState::NoMicro);
}

void ServerCore::SendServerOptions(uint16_t playerId) {
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!slot ||
        !slot->connected.load(std::memory_order_acquire) ||
        !slot->hasPlugin.load(std::memory_order_acquire) ||
        slot->clientProtocol.load(std::memory_order_acquire) < protocol::kPlusVersion ||
        !adapter_.IsPlayerConnected(playerId)) {
        return;
    }

    // Talk modes are per player: byte 2 keeps 1.2.0-1.5.x clients in line, byte 4 is the full set.
    const uint8_t talkModes = protocol::SanitizeTalkModes(slot->talkModes.load(std::memory_order_acquire));
    const protocol::PlusServerOptionsPacket pkt{
        voiceStatus_ ? uint8_t{1} : uint8_t{0},
        nearbyList_ ? uint8_t{1} : uint8_t{0},
        (talkModes & protocol::kTalkModeToggle) != 0u ? uint8_t{1} : uint8_t{0},
        voiceOcclusion_ ? uint8_t{1} : uint8_t{0},
        talkModes
    };
    const auto buf = ControlPacketBuffer::Create(protocol::ControlPacketType::PlusServerOptions, pkt);
    adapter_.SendControlPacket(playerId, buf.Data(), buf.Size());
}

void ServerCore::SendVoiceStateChunk(
    uint16_t targetPlayerId,
    const std::vector<protocol::PlusPlayerVoiceStateEntry>& entries
) {
    if (!voiceStatus_ || entries.empty()) {
        return;
    }
    const auto* slot = playerStore_.GetSlot(targetPlayerId);
    if (!slot ||
        !slot->connected.load(std::memory_order_acquire) ||
        !slot->hasPlugin.load(std::memory_order_acquire) ||
        slot->clientProtocol.load(std::memory_order_acquire) < protocol::kPlusVersion ||
        !adapter_.IsPlayerConnected(targetPlayerId)) {
        return;
    }

    std::size_t offset = 0;
    std::vector<uint8_t> payload;
    while (offset < entries.size()) {
        const std::size_t chunkCount = (std::min)(
            entries.size() - offset,
            protocol::kMaxVoiceStateEntriesPerPacket
        );
        payload.resize(
            sizeof(protocol::PlusPlayerVoiceStatePacket) +
            chunkCount * sizeof(protocol::PlusPlayerVoiceStateEntry)
        );
        const protocol::PlusPlayerVoiceStatePacket hdr{static_cast<uint16_t>(chunkCount)};
        std::memcpy(payload.data(), &hdr, sizeof(hdr));
        std::memcpy(
            payload.data() + sizeof(hdr),
            entries.data() + offset,
            chunkCount * sizeof(protocol::PlusPlayerVoiceStateEntry)
        );
        const auto buf = ControlPacketBuffer::CreateRaw(
            protocol::ControlPacketType::PlusPlayerVoiceState,
            payload.data(),
            payload.size()
        );
        adapter_.SendControlPacket(targetPlayerId, buf.Data(), buf.Size());
        offset += chunkCount;
    }
}

void ServerCore::SendVoiceStateSnapshot(uint16_t targetPlayerId) {
    if (!voiceStatus_) {
        return;
    }
    std::vector<protocol::PlusPlayerVoiceStateEntry> snapshot;
    for (uint16_t pid = 0; pid < static_cast<uint16_t>(kMaxPlayers); ++pid) {
        if (!adapter_.IsPlayerConnected(pid)) {
            continue;
        }
        snapshot.push_back(protocol::PlusPlayerVoiceStateEntry{pid, ComputePlayerVoiceState(pid)});
    }
    SendVoiceStateChunk(targetPlayerId, snapshot);
}

void ServerCore::BroadcastVoiceStateEntry(uint16_t subjectId, uint8_t state, uint16_t skipPlayerId) {
    if (!voiceStatus_) {
        return;
    }
    std::array<uint8_t, sizeof(protocol::PlusPlayerVoiceStatePacket) + sizeof(protocol::PlusPlayerVoiceStateEntry)> payload{};
    const protocol::PlusPlayerVoiceStatePacket hdr{1u};
    const protocol::PlusPlayerVoiceStateEntry entry{subjectId, state};
    std::memcpy(payload.data(), &hdr, sizeof(hdr));
    std::memcpy(payload.data() + sizeof(hdr), &entry, sizeof(entry));

    const auto buf = ControlPacketBuffer::CreateRaw(
        protocol::ControlPacketType::PlusPlayerVoiceState,
        payload.data(),
        payload.size()
    );
    for (uint16_t pid = 0; pid < static_cast<uint16_t>(kMaxPlayers); ++pid) {
        if (pid == skipPlayerId) {
            continue;
        }
        const auto* slot = playerStore_.GetSlot(pid);
        if (!slot ||
            !slot->connected.load(std::memory_order_acquire) ||
            !slot->hasPlugin.load(std::memory_order_acquire) ||
            slot->clientProtocol.load(std::memory_order_acquire) < protocol::kPlusVersion ||
            !adapter_.IsPlayerConnected(pid)) {
            continue;
        }
        adapter_.SendControlPacket(pid, buf.Data(), buf.Size());
    }
}

void ServerCore::SyncPlayerVoiceStateIfChanged(uint16_t subjectId, uint16_t skipPlayerId) {
    if (!voiceStatus_ || subjectId >= kMaxPlayers) {
        return;
    }
    const bool connected = adapter_.IsPlayerConnected(subjectId);
    const uint8_t desired = connected
        ? ComputePlayerVoiceState(subjectId)
        : static_cast<uint8_t>(protocol::PlayerVoiceState::Ok);
    if (voiceStateConnected_[subjectId] == connected &&
        lastSentVoiceState_[subjectId] == desired) {
        return;
    }
    voiceStateConnected_[subjectId] = connected;
    lastSentVoiceState_[subjectId] = desired;
    BroadcastVoiceStateEntry(subjectId, desired, skipPlayerId);
}

bool ServerCore::SvEnableListener(uint16_t playerId) {
    return SetListenerEnabled(playerId, true);
}

bool ServerCore::SvDisableListener(uint16_t playerId) {
    return SetListenerEnabled(playerId, false);
}

bool ServerCore::SvCheckListener(uint16_t playerId) const {
    const auto* slot = playerStore_.GetSlot(playerId);
    return slot &&
           slot->hasPlugin.load(std::memory_order_acquire) &&
           slot->listenerEnabled.load(std::memory_order_acquire);
}

uint32_t ServerCore::NextDesiredGen() noexcept {
    ++desiredGen_;
    if (desiredGen_ == 0u) {
        std::fill(desiredMarks_.begin(), desiredMarks_.end(), 0u);
        desiredGen_ = 1u;
    }
    return desiredGen_;
}

void ServerCore::RebuildSpatialGridNow() {
    spatialGrid_.Clear();
    adapter_.CollectPlayerSnapshots([this](const PlayerSpatialSnapshot& snap) {
        if (snap.playerId < kMaxPlayers &&
            playerStore_.PluginFlags()[snap.playerId].load(std::memory_order_acquire)) {
            spatialGrid_.Insert(snap);
        }
    });
}

uint32_t ServerCore::RegisterStream(std::shared_ptr<Stream> stream, void* ownerAmx) {
    if (!stream) {
        return memory::kInvalidHandle;
    }
    const uint32_t id = streamPool_.Insert(stream);
    if (id == memory::kInvalidHandle) {
        return memory::kInvalidHandle;
    }
    stream->SetHandle(id);
    stream->SetCreationSeq(nextStreamCreationSeq_++);
    stream->SetOwnerAmx(ownerAmx);

    if (ownerAmx != nullptr) {
        std::lock_guard lock(ownedMutex_);
        ownedStreams_[id] = ownerAmx;
    }

    if (stream->GetPriority() > 0u) {
        TrackPrioritizedStream(stream);
    }
    if (stream->IsDynamic()) {
        {
            std::lock_guard lock(dynamicStreamsMutex_);
            dynamicStreams_.push_back(stream);
        }
        InitialDynamicPopulate(stream);
    }
    return id;
}

void ServerCore::InitialDynamicPopulate(const std::shared_ptr<Stream>& stream) {
    if (!hasBuiltGrid_) {
        RebuildSpatialGridNow();
        hasBuiltGrid_ = true;
    }
    stream->TickDynamic(
        spatialGrid_,
        adapter_,
        playerStore_.PluginFlags(),
        playerStore_.PlusFlags(),
        spatialScratch_,
        desiredMarks_,
        NextDesiredGen(),
        addScratch_,
        &deferredDeleteSink_,
        &bestActivePrio_,
        &bestActiveDuckFactor_
    );
}

void ServerCore::CleanupAmxResources(void* ownerAmx) {
    if (ownerAmx == nullptr) {
        return;
    }

    std::vector<uint32_t> streamsToDelete;
    std::vector<uint32_t> effectsToDelete;
    {
        std::lock_guard lock(ownedMutex_);
        for (auto it = ownedStreams_.begin(); it != ownedStreams_.end();) {
            if (it->second == ownerAmx) {
                streamsToDelete.push_back(it->first);
                it = ownedStreams_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = ownedEffects_.begin(); it != ownedEffects_.end();) {
            if (it->second == ownerAmx) {
                effectsToDelete.push_back(it->first);
                it = ownedEffects_.erase(it);
            } else {
                ++it;
            }
        }
    }

    for (uint32_t effId : effectsToDelete) {
        (void)SvEffectDelete(effId);
    }
    for (uint32_t streamId : streamsToDelete) {
        (void)SvDeleteStream(streamId);
    }

    if (!streamsToDelete.empty() || !effectsToDelete.empty()) {
        log::Logger::Log(
            log::Level::Debug,
            "AMX script unload cleanup: deleted %zu stream(s) and %zu effect(s)",
            streamsToDelete.size(), effectsToDelete.size()
        );
    }
}

uint32_t ServerCore::SvCreateGStream(
    uint32_t color, const std::string& name, void* ownerAmx, uint32_t priority, uint32_t priorityDuckPct
) {
    auto s = Stream::CreateGlobal(ConvertStreamColor(color, legacyColorFormat_), name);
    if (s) {
        s->SetRawColor(color);
        s->SetPriority(priority);
        s->SetPriorityDuckPct(priorityDuckPct);
    }
    return RegisterStream(std::move(s), ownerAmx);
}

uint32_t ServerCore::SvCreateSLStreamAtPoint(
    float distance, float x, float y, float z, uint32_t color, const std::string& name, void* ownerAmx,
    uint32_t priority, uint32_t priorityDuckPct
) {
    auto s = Stream::CreateStaticLocal(EntityKind::Point, distance, 0, {x, y, z}, ConvertStreamColor(color, legacyColorFormat_), name);
    if (s) {
        s->SetRawColor(color);
        s->SetPriority(priority);
        s->SetPriorityDuckPct(priorityDuckPct);
    }
    return RegisterStream(std::move(s), ownerAmx);
}

uint32_t ServerCore::SvCreateSLStreamAtVehicle(
    float distance, uint16_t vehicleId, uint32_t color, const std::string& name, void* ownerAmx,
    uint32_t priority, uint32_t priorityDuckPct
) {
    auto s = Stream::CreateStaticLocal(EntityKind::Vehicle, distance, vehicleId, {}, ConvertStreamColor(color, legacyColorFormat_), name);
    if (s) {
        s->SetRawColor(color);
        s->SetPriority(priority);
        s->SetPriorityDuckPct(priorityDuckPct);
    }
    return RegisterStream(std::move(s), ownerAmx);
}

uint32_t ServerCore::SvCreateSLStreamAtPlayer(
    float distance, uint16_t playerId, uint32_t color, const std::string& name, void* ownerAmx,
    uint32_t priority, uint32_t priorityDuckPct
) {
    auto s = Stream::CreateStaticLocal(EntityKind::Player, distance, playerId, {}, ConvertStreamColor(color, legacyColorFormat_), name);
    if (s) {
        s->SetRawColor(color);
        s->SetPriority(priority);
        s->SetPriorityDuckPct(priorityDuckPct);
    }
    return RegisterStream(std::move(s), ownerAmx);
}

uint32_t ServerCore::SvCreateSLStreamAtObject(
    float distance, uint16_t objectId, uint32_t color, const std::string& name, void* ownerAmx,
    uint32_t priority, uint32_t priorityDuckPct
) {
    auto s = Stream::CreateStaticLocal(EntityKind::Object, distance, objectId, {}, ConvertStreamColor(color, legacyColorFormat_), name);
    if (s) {
        s->SetRawColor(color);
        s->SetPriority(priority);
        s->SetPriorityDuckPct(priorityDuckPct);
    }
    return RegisterStream(std::move(s), ownerAmx);
}

uint32_t ServerCore::SvCreateDLStreamAtPoint(
    float distance, uint32_t maxPlayers, float x, float y, float z, uint32_t color, const std::string& name, void* ownerAmx,
    int32_t worldId, int32_t interiorId, uint32_t priority, uint32_t priorityDuckPct
) {
    auto s = Stream::CreateDynamicLocal(EntityKind::Point, distance, maxPlayers, 0, {x, y, z}, ConvertStreamColor(color, legacyColorFormat_), name, worldId, interiorId);
    if (s) {
        s->SetRawColor(color);
        s->SetPriority(priority);
        s->SetPriorityDuckPct(priorityDuckPct);
    }
    return RegisterStream(std::move(s), ownerAmx);
}

uint32_t ServerCore::SvCreateDLStreamAtVehicle(
    float distance, uint32_t maxPlayers, uint16_t vehicleId, uint32_t color, const std::string& name, void* ownerAmx,
    uint32_t priority, uint32_t priorityDuckPct
) {
    auto s = Stream::CreateDynamicLocal(EntityKind::Vehicle, distance, maxPlayers, vehicleId, {}, ConvertStreamColor(color, legacyColorFormat_), name);
    if (s) {
        s->SetRawColor(color);
        s->SetPriority(priority);
        s->SetPriorityDuckPct(priorityDuckPct);
    }
    return RegisterStream(std::move(s), ownerAmx);
}

uint32_t ServerCore::SvCreateDLStreamAtPlayer(
    float distance, uint32_t maxPlayers, uint16_t playerId, uint32_t color, const std::string& name, void* ownerAmx,
    uint32_t priority, uint32_t priorityDuckPct
) {
    auto s = Stream::CreateDynamicLocal(EntityKind::Player, distance, maxPlayers, playerId, {}, ConvertStreamColor(color, legacyColorFormat_), name);
    if (s) {
        s->SetRawColor(color);
        s->SetPriority(priority);
        s->SetPriorityDuckPct(priorityDuckPct);
    }
    return RegisterStream(std::move(s), ownerAmx);
}

uint32_t ServerCore::SvCreateDLStreamAtObject(
    float distance, uint32_t maxPlayers, uint16_t objectId, uint32_t color, const std::string& name, void* ownerAmx,
    int32_t worldId, int32_t interiorId, uint32_t priority, uint32_t priorityDuckPct
) {
    auto s = Stream::CreateDynamicLocal(EntityKind::Object, distance, maxPlayers, objectId, {}, ConvertStreamColor(color, legacyColorFormat_), name, worldId, interiorId);
    if (s) {
        s->SetRawColor(color);
        s->SetPriority(priority);
        s->SetPriorityDuckPct(priorityDuckPct);
    }
    return RegisterStream(std::move(s), ownerAmx);
}

void ServerCore::TrackPrioritizedStream(const std::shared_ptr<Stream>& stream) {
    if (!stream || stream->GetPriority() == 0u) {
        return;
    }
    for (const auto& existing : prioritizedStreams_) {
        if (existing && existing->GetHandle() == stream->GetHandle()) {
            return;
        }
    }
    prioritizedStreams_.push_back(stream);
}

void ServerCore::UntrackPrioritizedStream(uint32_t streamId) {
    for (std::size_t i = 0; i < prioritizedStreams_.size();) {
        if (!prioritizedStreams_[i] || prioritizedStreams_[i]->GetHandle() == streamId) {
            prioritizedStreams_[i] = std::move(prioritizedStreams_.back());
            prioritizedStreams_.pop_back();
        } else {
            ++i;
        }
    }
}

void ServerCore::UpdatePriorityDucking() {
    prioritizedStreams_.erase(
        std::remove_if(
            prioritizedStreams_.begin(),
            prioritizedStreams_.end(),
            [this](const std::shared_ptr<Stream>& s) {
                return !s || s->GetPriority() == 0u || !streamPool_.Get(s->GetHandle());
            }
        ),
        prioritizedStreams_.end()
    );

    bestActivePrio_.fill(0u);
    bestActiveDuckPct_.fill(100u);
    nowPrioListenersScratch_.clear();

    for (const auto& stream : prioritizedStreams_) {
        const uint32_t prio = stream->GetPriority();
        if (prio == 0u) {
            continue;
        }
        const uint32_t streamDuckPct = stream->GetPriorityDuckPct();
        activePrioSpeakersScratch_.clear();
        for (uint16_t spkId : stream->SpeakersRef()) {
            if (spkId >= kMaxPlayers || !speaking_[spkId]) {
                continue;
            }
            const auto* spkSlot = playerStore_.GetSlot(spkId);
            if (!spkSlot || spkSlot->muteStatus.load(std::memory_order_acquire)) {
                continue;
            }
            activePrioSpeakersScratch_.push_back(spkId);
        }
        if (activePrioSpeakersScratch_.empty()) {
            continue;
        }

        const auto listeners = stream->GetListenersSnapshot();
        if (!listeners || listeners->empty()) {
            continue;
        }

        for (uint16_t listenerId : *listeners) {
            if (listenerId >= kMaxPlayers) {
                continue;
            }
            if (bestActivePrio_[listenerId] > 0u) {
                if (bestActivePrio_[listenerId] < prio) {
                    continue;
                }
                if (bestActivePrio_[listenerId] == prio &&
                    bestActiveDuckPct_[listenerId] <= streamDuckPct) {
                    continue;
                }
            }
            const std::size_t colWord = static_cast<std::size_t>(listenerId) >> 5;
            const uint32_t colBit = uint32_t{1} << (listenerId & 31);
            bool activeForListener = false;
            for (uint16_t spkId : activePrioSpeakersScratch_) {
                if (spkId == listenerId) {
                    continue;
                }
                const bool mutedForL = pairMuteMatrix_ &&
                    (pairMuteMatrix_[spkId][colWord].load(std::memory_order_relaxed) & colBit) != 0u;
                if (!mutedForL) {
                    activeForListener = true;
                    break;
                }
            }
            if (activeForListener) {
                bestActivePrio_[listenerId] = prio;
                bestActiveDuckPct_[listenerId] = streamDuckPct;
                if (prioSeenFlags_[listenerId] == 0u) {
                    prioSeenFlags_[listenerId] = 1u;
                    nowPrioListenersScratch_.push_back(listenerId);
                }
            }
        }
    }

    const auto scanNow = std::chrono::steady_clock::now();
    auto applyForListener = [this, scanNow](uint16_t listenerId) {
        const uint32_t bestPrio = bestActivePrio_[listenerId];
        const uint32_t prevBestPrio = prevBestActivePrio_[listenerId];
        const uint32_t bestDuckPct = (bestPrio > 0u) ? (std::min)(bestActiveDuckPct_[listenerId], 100u) : 100u;
        const uint32_t prevBestDuckPct = prevBestActiveDuckPct_[listenerId];
        if (!forcePriorityRefresh_ && bestPrio == prevBestPrio && bestDuckPct == prevBestDuckPct) {
            return;
        }
        const float prevTargetFactor = (prevBestPrio > 0u)
            ? (static_cast<float>(prevBestDuckPct) / 100.0f)
            : 1.0f;
        const float targetFactor = (bestPrio > 0u)
            ? (static_cast<float>(bestDuckPct) / 100.0f)
            : 1.0f;
        prevBestActivePrio_[listenerId] = bestPrio;
        prevBestActiveDuckPct_[listenerId] = bestDuckPct;
        bestActiveDuckFactor_[listenerId] = targetFactor;

        const auto* slot = playerStore_.GetSlot(listenerId);
        if (!slot || !slot->connected.load(std::memory_order_acquire)) {
            return;
        }
        listenerDuckStreamIdsScratch_.clear();
        {
            std::shared_lock lock(slot->dataMutex);
            listenerDuckStreamIdsScratch_.assign(slot->listenerStreams.begin(), slot->listenerStreams.end());
        }

        const bool wasListenerDucked = (prevBestPrio > 0u);
        const bool nowListenerDucked = (bestPrio > 0u);
        const bool targetChanged = (wasListenerDucked != nowListenerDucked) || (prevTargetFactor != targetFactor);
        float envelopeStartFactor = prevTargetFactor;
        const float envelopeEndFactor = targetFactor;

        if (targetChanged) {
            if (duckTransitionDurationMs_[listenerId] > 0u &&
                duckTransitionAt_[listenerId].time_since_epoch().count() != 0 &&
                scanNow >= duckTransitionAt_[listenerId]) {
                const double elapsedMs = std::chrono::duration<double, std::milli>(
                    scanNow - duckTransitionAt_[listenerId]).count();
                const double durMs = static_cast<double>(duckTransitionDurationMs_[listenerId]);
                if (elapsedMs < durMs) {
                    const float t = static_cast<float>(elapsedMs / durMs);
                    envelopeStartFactor = duckTransitionFrom_[listenerId] +
                        (duckTransitionTo_[listenerId] - duckTransitionFrom_[listenerId]) * t;
                } else {
                    envelopeStartFactor = duckTransitionTo_[listenerId];
                }
            }
        }
        const uint32_t envelopeDurationMs = (envelopeEndFactor < envelopeStartFactor) ? 150u : 400u;

        std::size_t transitionedStreams = 0u;
        const float startOverride = targetChanged ? envelopeStartFactor : -1.0f;
        for (uint32_t sid : listenerDuckStreamIdsScratch_) {
            if (const auto s = streamPool_.Get(sid)) {
                const uint32_t sp = s->GetPriority();
                const bool shouldDuck = (bestPrio > 0u) && (sp == 0u || sp > bestPrio);
                if (s->SetListenerPriorityDucked(listenerId, shouldDuck, targetFactor, adapter_, startOverride)) {
                    ++transitionedStreams;
                }
            }
        }
        const bool anyTransitioned = (transitionedStreams > 0u);

        if (wasListenerDucked != nowListenerDucked) {
            if (nowListenerDucked) {
                log::Logger::Log(
                    log::Level::Debug,
                    "Priority ducking ON for player %hu (active priority %u, retaining %u%%, %zu stream(s))",
                    listenerId, bestPrio, bestDuckPct, transitionedStreams
                );
            } else {
                log::Logger::Log(
                    log::Level::Debug,
                    "Priority ducking OFF for player %hu (%zu stream(s))",
                    listenerId, transitionedStreams
                );
            }
        }
        if (targetChanged) {
            if (anyTransitioned) {
                duckTransitionAt_[listenerId] = scanNow;
                duckTransitionFrom_[listenerId] = envelopeStartFactor;
                duckTransitionTo_[listenerId] = envelopeEndFactor;
                duckTransitionDurationMs_[listenerId] = envelopeDurationMs;
            } else if (!nowListenerDucked) {
                duckTransitionAt_[listenerId] = {};
                duckTransitionFrom_[listenerId] = 0.0f;
                duckTransitionTo_[listenerId] = 0.0f;
                duckTransitionDurationMs_[listenerId] = 0u;
            }
        }
    };

    for (uint16_t pid : nowPrioListenersScratch_) {
        applyForListener(pid);
    }
    for (uint16_t pid : prevPrioListeners_) {
        if (prioSeenFlags_[pid] == 0u) {
            applyForListener(pid);
        }
    }
    for (uint16_t pid : nowPrioListenersScratch_) {
        prioSeenFlags_[pid] = 0u;
    }

    anyListenerDucked_ = !nowPrioListenersScratch_.empty();
    forcePriorityRefresh_ = false;
    prevPrioListeners_.swap(nowPrioListenersScratch_);
}

bool ServerCore::SvSetStreamPriority(uint32_t streamId, uint32_t priority, uint32_t priorityDuckPct) {
    const auto stream = streamPool_.Get(streamId);
    if (!stream) {
        return false;
    }
    const uint32_t clampedDuck = (std::min)(priorityDuckPct, 100u);
    if (stream->GetPriority() == priority && stream->GetPriorityDuckPct() == clampedDuck) {
        return true;
    }
    stream->SetPriority(priority);
    stream->SetPriorityDuckPct(clampedDuck);
    if (priority > 0u) {
        TrackPrioritizedStream(stream);
    } else {
        UntrackPrioritizedStream(streamId);
    }
    forcePriorityRefresh_ = true;
    return true;
}

int32_t ServerCore::SvGetStreamPriority(uint32_t streamId) const {
    const auto stream = streamPool_.Get(streamId);
    if (!stream) {
        return -1;
    }
    const uint32_t prio = stream->GetPriority();
    const uint32_t maxVal = static_cast<uint32_t>((std::numeric_limits<int32_t>::max)());
    return static_cast<int32_t>((std::min)(prio, maxVal));
}

int32_t ServerCore::SvGetStreamPriorityDuck(uint32_t streamId) const {
    const auto stream = streamPool_.Get(streamId);
    if (!stream) {
        return -1;
    }
    return static_cast<int32_t>(stream->GetPriorityDuckPct());
}

uint64_t ServerCore::SumPlayerTxPackets(uint16_t playerId) const noexcept {
    if (!workerVoiceCounters_ || playerId >= kMaxPlayers) {
        return 0u;
    }
    uint64_t total = 0u;
    for (std::size_t i = 0; i < workerStatBlockCount_; ++i) {
        total += workerVoiceCounters_[i].perPlayerTxPackets[playerId].load(std::memory_order_relaxed);
    }
    return total;
}

uint64_t ServerCore::SumTotalTxPackets() const noexcept {
    if (!workerVoiceCounters_) {
        return 0u;
    }
    uint64_t total = 0u;
    for (std::size_t i = 0; i < workerStatBlockCount_; ++i) {
        total += workerVoiceCounters_[i].txPackets.load(std::memory_order_relaxed);
    }
    return total;
}

uint64_t ServerCore::SumTotalTxBytes() const noexcept {
    if (!workerVoiceCounters_) {
        return 0u;
    }
    uint64_t total = 0u;
    for (std::size_t i = 0; i < workerStatBlockCount_; ++i) {
        total += workerVoiceCounters_[i].txBytes.load(std::memory_order_relaxed);
    }
    return total;
}

void ServerCore::ResetAllStatistics() noexcept {
    if (workerVoiceCounters_) {
        for (std::size_t i = 0; i < workerStatBlockCount_; ++i) {
            workerVoiceCounters_[i].txPackets.store(0u, std::memory_order_relaxed);
            workerVoiceCounters_[i].txBytes.store(0u, std::memory_order_relaxed);
            for (auto& cell : workerVoiceCounters_[i].perPlayerTxPackets) {
                cell.store(0u, std::memory_order_relaxed);
            }
        }
    }
    startedAt_ = {};
    totalRxVoicePackets_.store(0u, std::memory_order_relaxed);
    totalRxVoiceBytes_.store(0u, std::memory_order_relaxed);
    totalFloodVoiceDrops_.store(0u, std::memory_order_relaxed);
    totalFloodControlDrops_.store(0u, std::memory_order_relaxed);
    totalInvalidPackets_.store(0u, std::memory_order_relaxed);
    totalNatPortUpdates_.store(0u, std::memory_order_relaxed);
    totalControlQueueDrops_.store(0u, std::memory_order_relaxed);
    lastRateCalcAt_ = {};
    prevRateRxPackets_ = 0u;
    prevRateRxBytes_ = 0u;
    prevRateTxPackets_ = 0u;
    prevRateTxBytes_ = 0u;
    lastRxVoicePps_ = 0u;
    lastTxVoicePps_ = 0u;
    lastRxVoiceBps_ = 0u;
    lastTxVoiceBps_ = 0u;
    for (auto& b : tickBuckets_) {
        b = TickSecondBucket{};
    }
}

void ServerCore::UpdateTickStatistics(
    std::chrono::steady_clock::time_point now,
    uint64_t tickDurationUs
) noexcept {
    const int64_t nowSec = std::chrono::duration_cast<std::chrono::seconds>(
        now.time_since_epoch()).count();
    if (nowSec < 0) {
        return;
    }
    TickSecondBucket& bucket = tickBuckets_[static_cast<std::size_t>(nowSec % 60)];
    if (bucket.epochSec != nowSec) {
        bucket.epochSec = nowSec;
        bucket.sumUs = 0u;
        bucket.count = 0u;
        bucket.maxUs = 0u;
    }
    bucket.sumUs += tickDurationUs;
    ++bucket.count;
    if (tickDurationUs > bucket.maxUs) {
        bucket.maxUs = tickDurationUs;
    }
}

namespace {
inline int32_t ClampStatI32(uint64_t value) noexcept {
    constexpr uint64_t kMax = static_cast<uint64_t>((std::numeric_limits<int32_t>::max)());
    return static_cast<int32_t>((std::min)(value, kMax));
}
} // namespace

std::size_t ServerCore::SvGetServerStats(int32_t* out, std::size_t maxCount) const {
    if (!out || maxCount == 0u) {
        return 0u;
    }

    const auto now = std::chrono::steady_clock::now();
    uint64_t uptimeSec = 0u;
    if (startedAt_.time_since_epoch().count() != 0 && now >= startedAt_) {
        uptimeSec = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(now - startedAt_).count());
    }

    uint64_t pluginPlayers = 0u;
    uint64_t plusPlayers = 0u;
    uint64_t mobilePlayers = 0u;
    uint64_t legacyPlayers = 0u;
    uint64_t voiceReadyPlayers = 0u;
    uint64_t speakingPlayers = 0u;
    for (uint16_t pid = 0; pid < kMaxPlayers; ++pid) {
        const auto* slot = playerStore_.GetSlot(pid);
        if (!slot || !slot->connected.load(std::memory_order_acquire)) {
            continue;
        }
        if (slot->hasPlugin.load(std::memory_order_acquire)) {
            ++pluginPlayers;
            if (slot->clientProtocol.load(std::memory_order_acquire) >= protocol::kPlusVersion) {
                ++plusPlayers;
                if ((slot->capabilities.load(std::memory_order_acquire) &
                     static_cast<uint32_t>(protocol::PlusCapabilityFlags::Mobile)) != 0u) {
                    ++mobilePlayers;
                }
            } else {
                ++legacyPlayers;
            }
        }
        if (slot->voiceReady.load(std::memory_order_acquire)) {
            ++voiceReadyPlayers;
        }
        if (speaking_[pid]) {
            ++speakingPlayers;
        }
    }

    std::vector<std::shared_ptr<Stream>> streamsSnapshot;
    streamPool_.Snapshot(streamsSnapshot);
    uint64_t streamsGlobal = 0u;
    uint64_t streamsSl = 0u;
    uint64_t streamsDl = 0u;
    uint64_t totalListeners = 0u;
    uint64_t totalSpeakers = 0u;
    for (const auto& s : streamsSnapshot) {
        if (!s) {
            continue;
        }
        switch (s->GetMode()) {
        case Stream::Mode::Global: ++streamsGlobal; break;
        case Stream::Mode::StaticLocal: ++streamsSl; break;
        case Stream::Mode::DynamicLocal: ++streamsDl; break;
        }
        totalListeners += s->GetListenerCount();
        totalSpeakers += s->GetSpeakerCount();
    }

    const int64_t nowSec = std::chrono::duration_cast<std::chrono::seconds>(
        now.time_since_epoch()).count();
    uint64_t tickSumUs = 0u;
    uint64_t tickCount = 0u;
    uint64_t tickMaxUs = 0u;
    for (const auto& b : tickBuckets_) {
        if (b.epochSec >= 0 && b.count > 0u && nowSec >= b.epochSec && (nowSec - b.epochSec) < 60) {
            tickSumUs += b.sumUs;
            tickCount += b.count;
            if (b.maxUs > tickMaxUs) {
                tickMaxUs = b.maxUs;
            }
        }
    }
    const uint64_t tickAvgUs = (tickCount > 0u) ? (tickSumUs / tickCount) : 0u;

    const std::array<int32_t, kServerStatCount> values{{
        ClampStatI32(uptimeSec),
        ClampStatI32(workerThreads_.size()),
        ClampStatI32(pluginPlayers),
        ClampStatI32(plusPlayers),
        ClampStatI32(legacyPlayers),
        ClampStatI32(voiceReadyPlayers),
        ClampStatI32(speakingPlayers),
        ClampStatI32(streamsSnapshot.size()),
        ClampStatI32(streamsGlobal),
        ClampStatI32(streamsSl),
        ClampStatI32(streamsDl),
        ClampStatI32(effectPool_.ActiveCount()),
        ClampStatI32(totalListeners),
        ClampStatI32(totalSpeakers),
        ClampStatI32(totalRxVoicePackets_.load(std::memory_order_relaxed)),
        ClampStatI32(SumTotalTxPackets()),
        ClampStatI32(lastRxVoicePps_),
        ClampStatI32(lastTxVoicePps_),
        ClampStatI32(lastRxVoiceBps_),
        ClampStatI32(lastTxVoiceBps_),
        ClampStatI32(totalFloodVoiceDrops_.load(std::memory_order_relaxed)),
        ClampStatI32(totalFloodControlDrops_.load(std::memory_order_relaxed)),
        ClampStatI32(totalInvalidPackets_.load(std::memory_order_relaxed)),
        ClampStatI32(totalNatPortUpdates_.load(std::memory_order_relaxed)),
        ClampStatI32(totalControlQueueDrops_.load(std::memory_order_relaxed)),
        ClampStatI32(deferredDeleteSink_.PendingDeleteCount()),
        ClampStatI32(deferredDeleteSink_.PendingRecreateCount()),
        ClampStatI32(tickAvgUs),
        ClampStatI32(tickMaxUs),
        ClampStatI32(mobilePlayers)
    }};

    const std::size_t writeCount = (std::min)(maxCount, values.size());
    for (std::size_t i = 0; i < writeCount; ++i) {
        out[i] = values[i];
    }
    return writeCount;
}

std::size_t ServerCore::SvGetPlayerStats(uint16_t playerId, int32_t* out, std::size_t maxCount) const {
    if (!out || maxCount == 0u || playerId >= kMaxPlayers || !adapter_.IsPlayerConnected(playerId)) {
        return 0u;
    }
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!slot) {
        return 0u;
    }

    const uint64_t rawTx = SumPlayerTxPackets(playerId);
    const uint64_t playerTx = (rawTx >= slot->txPacketResetBase) ? (rawTx - slot->txPacketResetBase) : 0u;

    const int64_t lastNs = slot->lastVoiceFrameNs.load(std::memory_order_relaxed);
    int32_t lastVoiceMs = -1;
    if (lastNs > 0) {
        const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const uint64_t deltaMs = (nowNs >= lastNs) ? static_cast<uint64_t>((nowNs - lastNs) / 1'000'000LL) : 0u;
        lastVoiceMs = ClampStatI32(deltaMs);
    }

    std::size_t listenerCount = 0u;
    std::size_t speakerCount = 0u;
    {
        std::shared_lock lock(slot->dataMutex);
        listenerCount = slot->listenerStreams.size();
        speakerCount = slot->speakerStreams.size();
    }

    const std::array<int32_t, kPlayerStatCount> values{{
        ClampStatI32(slot->acceptedVoicePackets.load(std::memory_order_relaxed)),
        ClampStatI32(playerTx),
        ClampStatI32(slot->totalDroppedVoicePackets.load(std::memory_order_relaxed)),
        ClampStatI32(slot->totalDroppedControlPackets.load(std::memory_order_relaxed)),
        lastVoiceMs,
        SvGetPlayerVoiceLatency(playerId),
        ClampStatI32(listenerCount),
        ClampStatI32(speakerCount)
    }};

    const std::size_t writeCount = (std::min)(maxCount, values.size());
    for (std::size_t i = 0; i < writeCount; ++i) {
        out[i] = values[i];
    }
    return writeCount;
}

bool ServerCore::SvUpdatePositionForLPStream(uint32_t streamId, float x, float y, float z) {
    if (const auto stream = streamPool_.Get(streamId)) {
        return stream->UpdatePosition(x, y, z, adapter_);
    }
    return false;
}

bool ServerCore::SvUpdateDistanceForLStream(uint32_t streamId, float distance) {
    if (const auto stream = streamPool_.Get(streamId)) {
        return stream->UpdateDistance(distance, adapter_, &playerStore_.PlusFlags());
    }
    return false;
}

bool ServerCore::AttachListenerInternal(uint32_t streamId, uint16_t playerId, float volume) {
    const auto stream = streamPool_.Get(streamId);
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!stream || !slot || !slot->hasPlugin.load(std::memory_order_acquire)) {
        return false;
    }
    return stream->AttachListener(
        playerId, adapter_, true, &playerStore_.PlusFlags(), &deferredDeleteSink_,
        volume, &bestActivePrio_, &bestActiveDuckFactor_);
}

bool ServerCore::SvAttachListenerToStream(uint32_t streamId, uint16_t playerId) {
    return AttachListenerInternal(streamId, playerId, 1.0f);
}

bool ServerCore::SvAttachListenerToStream(uint32_t streamId, uint16_t playerId, float volume) {
    return AttachListenerInternal(streamId, playerId, volume);
}

bool ServerCore::SvStreamSetListenerVolume(uint32_t streamId, uint16_t playerId, float volume) {
    const auto stream = streamPool_.Get(streamId);
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!stream || !slot || !slot->hasPlugin.load(std::memory_order_acquire)) {
        return false;
    }
    const float duckFactor = (playerId < kMaxPlayers && bestActivePrio_[playerId] > 0u)
        ? bestActiveDuckFactor_[playerId]
        : 1.0f;
    return stream->SetListenerVolumeFactor(playerId, volume, adapter_, duckFactor);
}

float ServerCore::SvStreamGetListenerVolume(uint32_t streamId, uint16_t playerId) const {
    const auto stream = streamPool_.Get(streamId);
    if (!stream || playerId >= kMaxPlayers || !adapter_.IsPlayerConnected(playerId)) {
        return -1.0f;
    }
    return stream->GetListenerVolumeFactor(playerId);
}

int32_t ServerCore::SvGetStreamListenerCount(uint32_t streamId) const {
    const auto stream = streamPool_.Get(streamId);
    return stream ? static_cast<int32_t>(stream->GetListenerCount()) : -1;
}

int32_t ServerCore::SvGetStreamSpeakerCount(uint32_t streamId) const {
    const auto stream = streamPool_.Get(streamId);
    return stream ? static_cast<int32_t>(stream->GetSpeakerCount()) : -1;
}

bool ServerCore::SvHasListenerInStream(uint32_t streamId, uint16_t playerId) const {
    const auto stream = streamPool_.Get(streamId);
    return stream && stream->HasListener(playerId);
}

bool ServerCore::SvDetachListenerFromStream(uint32_t streamId, uint16_t playerId) {
    const auto stream = streamPool_.Get(streamId);
    if (!stream) {
        return false;
    }
    return stream->DetachListener(playerId, adapter_, true, true, &deferredDeleteSink_);
}

bool ServerCore::SvDetachAllListenersFromStream(uint32_t streamId) {
    const auto stream = streamPool_.Get(streamId);
    if (!stream) {
        return false;
    }
    (void)stream->DetachAllListeners(adapter_, true, &deferredDeleteSink_);
    return true;
}

bool ServerCore::SvAttachSpeakerToStream(uint32_t streamId, uint16_t playerId) {
    const auto stream = streamPool_.Get(streamId);
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!stream || !slot || !slot->hasPlugin.load(std::memory_order_acquire)) {
        return false;
    }
    if (!stream->AttachSpeaker(playerId)) {
        return false;
    }
    playerStore_.AttachSpeakerStream(playerId, streamId);
    SyncSpeakerStreams(playerId);
    return true;
}

bool ServerCore::SvHasSpeakerInStream(uint32_t streamId, uint16_t playerId) const {
    const auto stream = streamPool_.Get(streamId);
    return stream && stream->HasSpeaker(playerId);
}

bool ServerCore::SvDetachSpeakerFromStream(uint32_t streamId, uint16_t playerId) {
    const auto stream = streamPool_.Get(streamId);
    if (!stream) {
        return false;
    }
    if (!stream->DetachSpeaker(playerId)) {
        return false;
    }
    UntrackBoundSpeakerStream(playerId, streamId);
    playerStore_.DetachSpeakerStream(playerId, streamId);
    SyncSpeakerStreams(playerId);
    return true;
}

bool ServerCore::SvDetachAllSpeakersFromStream(uint32_t streamId) {
    const auto stream = streamPool_.Get(streamId);
    if (!stream) {
        return false;
    }
    const auto detached = stream->DetachAllSpeakers();
    for (uint16_t pid : detached) {
        UntrackBoundSpeakerStream(pid, streamId);
        playerStore_.DetachSpeakerStream(pid, streamId);
        SyncSpeakerStreams(pid);
    }
    return true;
}

bool ServerCore::SvStreamParameterSet(uint32_t streamId, uint32_t parameterId, float value) {
    if (const auto stream = streamPool_.Get(streamId)) {
        return stream->SetParameter(parameterId, value, adapter_, &bestActiveDuckFactor_);
    }
    return false;
}

bool ServerCore::SvStreamParameterReset(uint32_t streamId, uint32_t parameterId) {
    if (const auto stream = streamPool_.Get(streamId)) {
        return stream->ResetParameter(parameterId, adapter_, &bestActiveDuckFactor_);
    }
    return false;
}

bool ServerCore::SvStreamParameterHas(uint32_t streamId, uint32_t parameterId) const {
    const auto stream = streamPool_.Get(streamId);
    return stream && stream->HasParameter(parameterId);
}

float ServerCore::SvStreamParameterGet(uint32_t streamId, uint32_t parameterId) const {
    const auto stream = streamPool_.Get(streamId);
    return stream ? stream->GetParameter(parameterId) : -1.0f;
}

bool ServerCore::SvStreamParameterSlideFromTo(
    uint32_t streamId, uint32_t parameterId, float startVal, float endVal, uint32_t timeMs
) {
    if (const auto stream = streamPool_.Get(streamId)) {
        return stream->SlideParameterFromTo(parameterId, startVal, endVal, timeMs, adapter_, &bestActiveDuckFactor_);
    }
    return false;
}

bool ServerCore::SvStreamParameterSlideTo(
    uint32_t streamId, uint32_t parameterId, float endVal, uint32_t timeMs
) {
    if (const auto stream = streamPool_.Get(streamId)) {
        return stream->SlideParameterTo(parameterId, endVal, timeMs, adapter_, &bestActiveDuckFactor_);
    }
    return false;
}

bool ServerCore::SvStreamParameterSlide(
    uint32_t streamId, uint32_t parameterId, float deltaVal, uint32_t timeMs
) {
    if (const auto stream = streamPool_.Get(streamId)) {
        return stream->SlideParameter(parameterId, deltaVal, timeMs, adapter_, &bestActiveDuckFactor_);
    }
    return false;
}

bool ServerCore::SvStreamParameterGetEx(uint32_t streamId, uint32_t parameterId, float& outValue) const {
    const auto stream = streamPool_.Get(streamId);
    if (!stream || !StreamParameter::IsValidParameter(parameterId)) {
        return false;
    }
    outValue = stream->GetParameter(parameterId);
    return true;
}

bool ServerCore::SvStreamSetName(uint32_t streamId, const std::string& name) {
    const auto stream = streamPool_.Get(streamId);
    if (!stream) {
        return false;
    }
    const std::string prevName = stream->GetName();
    if (!stream->UpdateName(name, adapter_, &playerStore_.PlusFlags(), &playerStore_.PlusClientVersions(), &deferredDeleteSink_, &bestActiveDuckFactor_)) {
        return false;
    }
    if (stream->GetName() != prevName) {
        deferredDeleteSink_.MarkPendingDeletesOutdated(streamId);
        for (uint16_t pid : stream->GetSpeakersCopy()) {
            SyncSpeakerStreams(pid);
        }
    }
    return true;
}

bool ServerCore::SvStreamSetColor(uint32_t streamId, uint32_t color) {
    const auto stream = streamPool_.Get(streamId);
    if (!stream) {
        return false;
    }
    const uint32_t prevWire = stream->GetColor();
    const uint32_t prevRaw = stream->GetRawColor();
    const uint32_t wireColor = ConvertStreamColor(color, legacyColorFormat_);
    if (!stream->UpdateColor(wireColor, color, adapter_, &playerStore_.PlusFlags(), &playerStore_.PlusClientVersions(), &deferredDeleteSink_, &bestActiveDuckFactor_)) {
        return false;
    }
    if (stream->GetColor() != prevWire || stream->GetRawColor() != prevRaw) {
        deferredDeleteSink_.MarkPendingDeletesOutdated(streamId);
        for (uint16_t pid : stream->GetSpeakersCopy()) {
            SyncSpeakerStreams(pid);
        }
    }
    return true;
}

bool ServerCore::SvStreamGetName(uint32_t streamId, std::string& outName) const {
    const auto stream = streamPool_.Get(streamId);
    if (!stream) {
        return false;
    }
    outName = stream->GetName();
    return true;
}

uint32_t ServerCore::SvStreamGetColor(uint32_t streamId) const {
    const auto stream = streamPool_.Get(streamId);
    return stream ? stream->GetRawColor() : 0u;
}

int32_t ServerCore::SvGetStreamType(uint32_t streamId) const {
    const auto stream = streamPool_.Get(streamId);
    return stream ? stream->GetStreamType() : -1;
}

float ServerCore::SvGetStreamDistance(uint32_t streamId) const {
    const auto stream = streamPool_.Get(streamId);
    if (!stream || !stream->IsLocal()) {
        return -1.0f;
    }
    return stream->GetDistance();
}

bool ServerCore::SvGetStreamPosition(uint32_t streamId, protocol::Vec3f& outPos) const {
    const auto stream = streamPool_.Get(streamId);
    if (!stream || !stream->IsPointStream()) {
        return false;
    }
    outPos = stream->GetPosition();
    return true;
}

int32_t ServerCore::SvGetStreamTarget(uint32_t streamId) const {
    const auto stream = streamPool_.Get(streamId);
    if (!stream || !stream->IsLocal() || stream->IsPointStream()) {
        return -1;
    }
    return static_cast<int32_t>(stream->GetTargetId());
}

int32_t ServerCore::SvGetStreamMaxPlayers(uint32_t streamId) const {
    const auto stream = streamPool_.Get(streamId);
    if (!stream || !stream->IsDynamic()) {
        return -1;
    }
    return static_cast<int32_t>(stream->GetMaxPlayers());
}

std::size_t ServerCore::SvCopyStreamListeners(uint32_t streamId, uint16_t* out, std::size_t maxCount) const {
    if (!out || maxCount == 0u) {
        return 0u;
    }
    const auto stream = streamPool_.Get(streamId);
    if (!stream) {
        return 0u;
    }
    const auto snap = stream->GetListenersSnapshot();
    if (!snap) {
        return 0u;
    }
    const std::size_t n = (std::min)(maxCount, snap->size());
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = (*snap)[i];
    }
    return n;
}

std::size_t ServerCore::SvCopyStreamSpeakers(uint32_t streamId, uint16_t* out, std::size_t maxCount) const {
    if (!out || maxCount == 0u) {
        return 0u;
    }
    const auto stream = streamPool_.Get(streamId);
    if (!stream) {
        return 0u;
    }
    const auto sp = stream->GetSpeakersCopy();
    const std::size_t n = (std::min)(maxCount, sp.size());
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = sp[i];
    }
    return n;
}

std::size_t ServerCore::SvCopyPlayerListenerStreams(uint16_t playerId, uint32_t* out, std::size_t maxCount) const {
    if (!out || maxCount == 0u) {
        return 0u;
    }
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->connected.load(std::memory_order_acquire)) {
        return 0u;
    }
    std::shared_lock lock(slot->dataMutex);
    const std::size_t n = (std::min)(maxCount, slot->listenerStreams.size());
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = slot->listenerStreams[i];
    }
    return n;
}

std::size_t ServerCore::SvCopyPlayerSpeakerStreams(uint16_t playerId, uint32_t* out, std::size_t maxCount) const {
    if (!out || maxCount == 0u) {
        return 0u;
    }
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->connected.load(std::memory_order_acquire)) {
        return 0u;
    }
    std::shared_lock lock(slot->dataMutex);
    const std::size_t n = (std::min)(maxCount, slot->speakerStreams.size());
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = slot->speakerStreams[i];
    }
    return n;
}

bool ServerCore::SvStreamSetWorld(uint32_t streamId, int32_t worldId, int32_t interiorId) {
    const auto stream = streamPool_.Get(streamId);
    return stream && stream->SetWorldAndInterior(worldId, interiorId);
}

int32_t ServerCore::SvGetStreamWorld(uint32_t streamId) const {
    const auto stream = streamPool_.Get(streamId);
    return stream ? stream->GetWorldId() : -2;
}

int32_t ServerCore::SvGetStreamInterior(uint32_t streamId) const {
    const auto stream = streamPool_.Get(streamId);
    return stream ? stream->GetInteriorId() : -2;
}

bool ServerCore::SvStreamSetIcon(uint32_t streamId, const std::string& iconName) {
    const auto stream = streamPool_.Get(streamId);
    if (!stream) {
        return false;
    }

    struct IconEntry {
        const char* name;
        protocol::StreamIconId id;
    };
    static constexpr std::array<IconEntry, 7> kIconTable = {{
        {"speaker",   protocol::StreamIconId::Speaker},
        {"radio",     protocol::StreamIconId::Radio},
        {"phone",     protocol::StreamIconId::Phone},
        {"megaphone", protocol::StreamIconId::Megaphone},
        {"police",    protocol::StreamIconId::Police},
        {"admin",     protocol::StreamIconId::Admin},
        {"global",    protocol::StreamIconId::Global},
    }};

    protocol::StreamIconId resolved = protocol::StreamIconId::Speaker;
    bool matched = false;
    for (const auto& entry : kIconTable) {
        if (iconName == entry.name) {
            resolved = entry.id;
            matched = true;
            break;
        }
    }
    if (!matched) {
        bool shouldWarn = false;
        {
            std::lock_guard lock(warnIconMutex_);
            constexpr std::size_t kMaxWarnedUnknownIcons = 32u;
            if (warnedUnknownIcons_.size() < kMaxWarnedUnknownIcons &&
                warnedUnknownIcons_.insert(iconName).second) {
                shouldWarn = true;
            }
        }
        if (shouldWarn) {
            log::Logger::Log(
                log::Level::Warn,
                "SvStreamSetIcon: unknown icon '%s', falling back to 'speaker'",
                iconName.c_str()
            );
        }
    }

    if (stream->SetIcon(resolved, adapter_, playerStore_.PlusFlags())) {
        deferredDeleteSink_.MarkPendingDeletesOutdated(streamId);
    }
    return true;
}

bool ServerCore::SvStreamSetRadioClicks(uint32_t streamId, bool enabled) {
    const auto stream = streamPool_.Get(streamId);
    if (!stream) {
        return false;
    }
    stream->SetRadioClicks(enabled, adapter_, playerStore_.PlusFlags());
    deferredDeleteSink_.MarkPendingDeletesOutdated(streamId);
    return true;
}

bool ServerCore::SvStreamGetRadioClicks(uint32_t streamId) const {
    const auto stream = streamPool_.Get(streamId);
    return stream && stream->GetRadioClicks();
}

bool ServerCore::SvStreamSetVoiceEffect(uint32_t streamId, uint8_t effect) {
    if (!protocol::IsValidVoiceEffect(effect)) {
        return false;
    }
    const auto stream = streamPool_.Get(streamId);
    if (!stream) {
        return false;
    }
    stream->SetVoiceEffect(effect, adapter_, playerStore_.PlusFlags());
    deferredDeleteSink_.MarkPendingDeletesOutdated(streamId);
    return true;
}

uint8_t ServerCore::SvStreamGetVoiceEffect(uint32_t streamId) const {
    const auto stream = streamPool_.Get(streamId);
    return stream ? stream->GetVoiceEffect() : uint8_t{0};
}

// -----------------------------------------------------------------------------
// Player Voice Effects
// -----------------------------------------------------------------------------

bool ServerCore::ClientSupportsVoiceEffects(uint16_t playerId) const noexcept {
    if (playerId >= kMaxPlayers) {
        return false;
    }
    const auto* slot = playerStore_.GetSlot(playerId);
    return slot &&
           slot->connected.load(std::memory_order_acquire) &&
           slot->hasPlugin.load(std::memory_order_acquire) &&
           slot->clientProtocol.load(std::memory_order_acquire) >= protocol::kPlusVersion &&
           (slot->capabilities.load(std::memory_order_acquire) &
            static_cast<uint32_t>(protocol::PlusCapabilityFlags::VoiceEffects)) != 0u &&
           adapter_.IsPlayerConnected(playerId);
}

bool ServerCore::ClientSupportsKeyBindings(uint16_t playerId) const noexcept {
    if (playerId >= kMaxPlayers) {
        return false;
    }
    const auto* slot = playerStore_.GetSlot(playerId);
    return slot &&
           slot->connected.load(std::memory_order_acquire) &&
           slot->hasPlugin.load(std::memory_order_acquire) &&
           slot->clientProtocol.load(std::memory_order_acquire) >= protocol::kPlusVersion &&
           (slot->capabilities.load(std::memory_order_acquire) &
            static_cast<uint32_t>(protocol::PlusCapabilityFlags::KeyBindings)) != 0u &&
           adapter_.IsPlayerConnected(playerId);
}

void ServerCore::SendKeyBindings(uint16_t playerId) {
    if (!ClientSupportsKeyBindings(playerId)) {
        return;
    }
    auto& bindings = keyBindings_[playerId];
    bindings.erase(
        std::remove_if(bindings.begin(), bindings.end(), [this](const PlayerKeyBinding& b) {
            return !streamPool_.Get(b.streamId);
        }),
        bindings.end()
    );
    std::array<uint8_t, sizeof(protocol::PlusKeyBindingsPacket) +
                            kMaxKeyBindingsPerPlayer * sizeof(protocol::PlusKeyBindingEntry)> payload{};
    const std::size_t count = (std::min)(bindings.size(), kMaxKeyBindingsPerPlayer);
    const protocol::PlusKeyBindingsPacket hdr{static_cast<uint8_t>(count)};
    std::memcpy(payload.data(), &hdr, sizeof(hdr));
    std::size_t offset = sizeof(hdr);
    for (std::size_t i = 0; i < count; ++i) {
        const protocol::PlusKeyBindingEntry entry{bindings[i].keyId, bindings[i].streamId};
        std::memcpy(payload.data() + offset, &entry, sizeof(entry));
        offset += sizeof(entry);
    }
    const auto buf = ControlPacketBuffer::CreateRaw(protocol::ControlPacketType::PlusKeyBindings, payload.data(), offset);
    adapter_.SendControlPacket(playerId, buf.Data(), buf.Size());
}

bool ServerCore::SvSetPlayerMaxTalkTime(uint16_t playerId, uint32_t maxMs, uint32_t muteMs, bool releaseKeys) {
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->connected.load(std::memory_order_acquire)) {
        return false;
    }
    const bool wasCapped = maxTalkMs_[playerId] != 0u;
    if (maxTalkMs_[playerId] != maxMs) {
        talkStartAt_[playerId] = {}; // same cap again keeps the running count
    }
    maxTalkMs_[playerId] = maxMs;
    // Never 0: a 0 ms SvMutePlayerEnable is an indefinite mute.
    maxTalkMuteMs_[playerId] = std::clamp(muteMs, 100u, kMaxMuteDurationMs);
    maxTalkReleaseKeys_[playerId] = releaseKeys;
    SendTalkLimit(playerId);
    if (maxMs != 0u && !wasCapped) {
        talkCappedPlayers_.push_back(playerId);
    } else if (maxMs == 0u && wasCapped) {
        talkCappedPlayers_.erase(std::remove(talkCappedPlayers_.begin(), talkCappedPlayers_.end(), playerId),
                                 talkCappedPlayers_.end());
    }
    return true;
}

bool ServerCore::ClientSupportsVoiceLimits(uint16_t playerId) const {
    const auto* slot = playerStore_.GetSlot(playerId);
    return slot && slot->hasPlugin.load(std::memory_order_acquire) &&
           slot->clientProtocol.load(std::memory_order_acquire) >= protocol::kPlusVersion &&
           (slot->capabilities.load(std::memory_order_acquire) &
            static_cast<uint32_t>(protocol::PlusCapabilityFlags::VoiceLimits)) != 0u &&
           adapter_.IsPlayerConnected(playerId);
}

void ServerCore::SendTalkLimit(uint16_t playerId) {
    if (playerId >= kMaxPlayers || !ClientSupportsVoiceLimits(playerId)) {
        return;
    }
    const protocol::PlusTalkLimitPacket pkt{maxTalkMs_[playerId]};
    const auto buf = ControlPacketBuffer::Create(protocol::ControlPacketType::PlusTalkLimit, pkt);
    adapter_.SendControlPacket(playerId, buf.Data(), buf.Size());
}

void ServerCore::SendMuteInfo(uint16_t playerId, uint32_t remainingMs) {
    if (playerId >= kMaxPlayers || !ClientSupportsVoiceLimits(playerId)) {
        return;
    }
    const protocol::PlusMuteInfoPacket pkt{remainingMs};
    const auto buf = ControlPacketBuffer::Create(protocol::ControlPacketType::PlusMuteInfo, pkt);
    adapter_.SendControlPacket(playerId, buf.Data(), buf.Size());
}

uint32_t ServerCore::SvGetPlayerMaxTalkTime(uint16_t playerId) const {
    return playerId < kMaxPlayers ? maxTalkMs_[playerId] : 0u;
}

void ServerCore::ProcessTalkTimeCaps(std::chrono::steady_clock::time_point now) {
    for (std::size_t i = 0; i < talkCappedPlayers_.size(); ++i) {
        const uint16_t pid = talkCappedPlayers_[i];
        const auto* slot = playerStore_.GetSlot(pid);
        if (!slot || !slot->hasPlugin.load(std::memory_order_acquire) ||
            slot->muteStatus.load(std::memory_order_acquire)) {
            talkStartAt_[pid] = {};
            continue;
        }
        const auto& bits = slot->pressedKeyBits;
        const bool talking = (bits[0] | bits[1] | bits[2] | bits[3]) != 0u;
        if (!talking) {
            talkStartAt_[pid] = {};
            continue;
        }
        if (talkStartAt_[pid].time_since_epoch().count() == 0) {
            talkStartAt_[pid] = now;
            continue;
        }
        if (now - talkStartAt_[pid] >= std::chrono::milliseconds(maxTalkMs_[pid])) {
            talkStartAt_[pid] = {};
            log::Logger::Log(log::Level::Debug, "Player %hu reached the %u ms talk time cap; muting for %u ms%s",
                             pid, maxTalkMs_[pid], maxTalkMuteMs_[pid],
                             maxTalkReleaseKeys_[pid] ? " and releasing keys" : "");
            (void)SvMutePlayerEnable(pid, maxTalkReleaseKeys_[pid], maxTalkMuteMs_[pid]);
        }
    }
}

uint8_t ServerCore::ComputePlayerChoiceEffect(const PlayerVoiceSlot& slot) noexcept {
    const uint8_t requested = slot.voiceFxRequested.load(std::memory_order_acquire);
    if (!slot.voiceFxAllowed.load(std::memory_order_acquire) ||
        !protocol::IsValidVoiceEffect(requested) ||
        !protocol::IsVoiceEffectInMask(requested, slot.voiceFxMask.load(std::memory_order_acquire))) {
        return 0u;
    }
    return requested;
}

void ServerCore::ApplyCurrentVoiceEffect(uint16_t playerId, uint8_t effect, const char* origin) {
    auto* slot = playerStore_.GetSlot(playerId);
    if (!slot) {
        return;
    }
    const uint8_t previous = slot->voiceFxCurrent.exchange(effect, std::memory_order_acq_rel);
    if (previous == effect) {
        return;
    }
    log::Logger::Log(
        log::Level::Debug,
        "Player %hu voice effect %u -> %u (%s)",
        playerId,
        static_cast<unsigned>(previous),
        static_cast<unsigned>(effect),
        (origin && origin[0] != '\0') ? origin : "unknown"
    );
    BroadcastVoiceEffectEntry(playerId, effect);

    IncomingControlEvent fxEv{};
    fxEv.kind = IncomingControlEvent::Kind::VoiceEffectChange;
    fxEv.playerId = playerId;
    fxEv.keyId = previous;
    fxEv.timeMs = effect;
    EnqueueSyntheticControlEvent(fxEv);
}

void ServerCore::SendVoiceEffectState(uint16_t playerId) {
    if (!ClientSupportsVoiceEffects(playerId)) {
        return;
    }
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!slot) {
        return;
    }
    protocol::PlusVoiceEffectStatePacket pkt{};
    pkt.allowed     = slot->voiceFxAllowed.load(std::memory_order_acquire) ? uint8_t{1} : uint8_t{0};
    pkt.locked      = slot->voiceFxLocked.load(std::memory_order_acquire) ? uint8_t{1} : uint8_t{0};
    pkt.current     = slot->voiceFxCurrent.load(std::memory_order_acquire);
    pkt.requested   = slot->voiceFxRequested.load(std::memory_order_acquire);
    pkt.allowedMask = slot->voiceFxMask.load(std::memory_order_acquire);
    const auto buf = ControlPacketBuffer::Create(protocol::ControlPacketType::PlusVoiceEffectState, pkt);
    adapter_.SendControlPacket(playerId, buf.Data(), buf.Size());
}

void ServerCore::SendVoiceEffectSnapshot(uint16_t targetPlayerId) {
    if (!ClientSupportsVoiceEffects(targetPlayerId)) {
        return;
    }
    std::vector<protocol::PlusPlayerVoiceEffectEntry> entries;
    for (uint16_t pid = 0; pid < static_cast<uint16_t>(kMaxPlayers); ++pid) {
        const auto* slot = playerStore_.GetSlot(pid);
        if (!slot || !slot->connected.load(std::memory_order_acquire)) {
            continue;
        }
        const uint8_t effect = slot->voiceFxCurrent.load(std::memory_order_acquire);
        if (effect != 0u) {
            entries.push_back(protocol::PlusPlayerVoiceEffectEntry{pid, effect});
        }
    }
    if (entries.empty()) {
        return;
    }
    std::vector<uint8_t> payload;
    std::size_t offset = 0;
    while (offset < entries.size()) {
        const std::size_t chunkCount = (std::min)(
            entries.size() - offset,
            protocol::kMaxVoiceEffectEntriesPerPacket
        );
        payload.resize(
            sizeof(protocol::PlusPlayerVoiceEffectsPacket) +
            chunkCount * sizeof(protocol::PlusPlayerVoiceEffectEntry)
        );
        const protocol::PlusPlayerVoiceEffectsPacket hdr{static_cast<uint16_t>(chunkCount)};
        std::memcpy(payload.data(), &hdr, sizeof(hdr));
        std::memcpy(
            payload.data() + sizeof(hdr),
            entries.data() + offset,
            chunkCount * sizeof(protocol::PlusPlayerVoiceEffectEntry)
        );
        const auto buf = ControlPacketBuffer::CreateRaw(
            protocol::ControlPacketType::PlusPlayerVoiceEffects,
            payload.data(),
            payload.size()
        );
        adapter_.SendControlPacket(targetPlayerId, buf.Data(), buf.Size());
        offset += chunkCount;
    }
}

void ServerCore::BroadcastVoiceEffectEntry(uint16_t subjectId, uint8_t effect, uint16_t skipPlayerId) {
    std::array<uint8_t, sizeof(protocol::PlusPlayerVoiceEffectsPacket) + sizeof(protocol::PlusPlayerVoiceEffectEntry)> payload{};
    const protocol::PlusPlayerVoiceEffectsPacket hdr{1u};
    const protocol::PlusPlayerVoiceEffectEntry entry{subjectId, effect};
    std::memcpy(payload.data(), &hdr, sizeof(hdr));
    std::memcpy(payload.data() + sizeof(hdr), &entry, sizeof(entry));
    const auto buf = ControlPacketBuffer::CreateRaw(
        protocol::ControlPacketType::PlusPlayerVoiceEffects,
        payload.data(),
        payload.size()
    );
    for (uint16_t pid = 0; pid < static_cast<uint16_t>(kMaxPlayers); ++pid) {
        if (pid == skipPlayerId || !ClientSupportsVoiceEffects(pid)) {
            continue;
        }
        adapter_.SendControlPacket(pid, buf.Data(), buf.Size());
    }
}

void ServerCore::HandleVoiceEffectSelect(uint16_t playerId, uint8_t effect) {
    auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->connected.load(std::memory_order_acquire) || !ClientSupportsVoiceEffects(playerId)) {
        return;
    }
    const uint8_t sanitized = protocol::IsValidVoiceEffect(effect) ? effect : uint8_t{0};
    // A choice is kept only while the server allows that effect; anything else becomes none, and the
    // state reply below puts the player's list back on "None".
    const bool permitted =
        sanitized == 0u ||
        (slot->voiceFxAllowed.load(std::memory_order_acquire) &&
         protocol::IsVoiceEffectInMask(sanitized, slot->voiceFxMask.load(std::memory_order_acquire)));
    slot->voiceFxRequested.store(permitted ? sanitized : uint8_t{0}, std::memory_order_release);
    if (!slot->voiceFxLocked.load(std::memory_order_acquire)) {
        slot->voiceFxFromServer.store(false, std::memory_order_release);
        ApplyCurrentVoiceEffect(playerId, ComputePlayerChoiceEffect(*slot), "player");
    }
    SendVoiceEffectState(playerId);
}

bool ServerCore::SvSetPlayerVoiceEffectsAllowed(uint16_t playerId, bool allowed, uint32_t mask) {
    auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->hasPlugin.load(std::memory_order_acquire)) {
        return false;
    }
    slot->voiceFxAllowed.store(allowed, std::memory_order_release);
    slot->voiceFxMask.store(mask, std::memory_order_release);
    const uint8_t requested = slot->voiceFxRequested.load(std::memory_order_acquire);
    if (requested != 0u && (!allowed || !protocol::IsVoiceEffectInMask(requested, mask))) {
        // Blocked: the player's choice goes back to none right away (their list shows "None"),
        // so granting the permission again never brings an old effect back by itself.
        slot->voiceFxRequested.store(0u, std::memory_order_release);
    }
    if (!slot->voiceFxLocked.load(std::memory_order_acquire) &&
        !slot->voiceFxFromServer.load(std::memory_order_acquire)) {
        ApplyCurrentVoiceEffect(playerId, ComputePlayerChoiceEffect(*slot), "permission");
    }
    SendVoiceEffectState(playerId);
    return true;
}

bool ServerCore::SvGetPlayerVoiceEffectsAllowed(uint16_t playerId, uint32_t* outMask) const {
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->hasPlugin.load(std::memory_order_acquire)) {
        if (outMask) {
            *outMask = 0u;
        }
        return false;
    }
    if (outMask) {
        *outMask = slot->voiceFxMask.load(std::memory_order_acquire);
    }
    return slot->voiceFxAllowed.load(std::memory_order_acquire);
}

bool ServerCore::SvSetPlayerTalkModes(uint16_t playerId, uint32_t modes) {
    auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->connected.load(std::memory_order_acquire)) {
        return false;
    }
    const uint8_t sanitized = protocol::SanitizeTalkModes(modes);
    const uint8_t previous = slot->talkModes.exchange(sanitized, std::memory_order_acq_rel);
    if (previous != sanitized) {
        log::Logger::Log(
            log::Level::Debug,
            "Player %hu talk modes 0x%02X -> 0x%02X",
            playerId,
            static_cast<unsigned>(previous),
            static_cast<unsigned>(sanitized)
        );
        // Before the voice handshake ends, the options go out with PluginInit instead.
        if (slot->voiceReady.load(std::memory_order_acquire)) {
            SendServerOptions(playerId);
        }
    }
    return true;
}

int32_t ServerCore::SvGetPlayerTalkModes(uint16_t playerId) const {
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->connected.load(std::memory_order_acquire)) {
        return 0;
    }
    return static_cast<int32_t>(protocol::SanitizeTalkModes(slot->talkModes.load(std::memory_order_acquire)));
}

bool ServerCore::SvSetPlayerVoiceEffect(uint16_t playerId, uint8_t effect, bool locked) {
    auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->hasPlugin.load(std::memory_order_acquire) || !protocol::IsValidVoiceEffect(effect)) {
        return false;
    }
    if (effect == 0u && !locked) {
        // Release: drop any script effect and restore the player's own (permitted) selection.
        slot->voiceFxLocked.store(false, std::memory_order_release);
        slot->voiceFxFromServer.store(false, std::memory_order_release);
        ApplyCurrentVoiceEffect(playerId, ComputePlayerChoiceEffect(*slot), "script_release");
    } else {
        slot->voiceFxLocked.store(locked, std::memory_order_release);
        slot->voiceFxFromServer.store(true, std::memory_order_release);
        ApplyCurrentVoiceEffect(playerId, effect, locked ? "script_locked" : "script");
    }
    SendVoiceEffectState(playerId);
    return true;
}

int32_t ServerCore::SvGetPlayerVoiceEffect(uint16_t playerId) const {
    const auto* slot = playerStore_.GetSlot(playerId);
    if (!slot || !slot->hasPlugin.load(std::memory_order_acquire)) {
        return 0;
    }
    return static_cast<int32_t>(slot->voiceFxCurrent.load(std::memory_order_acquire));
}

bool ServerCore::SvDeleteStream(uint32_t streamId) {
    {
        std::lock_guard lock(ownedMutex_);
        ownedStreams_.erase(streamId);
    }
    const auto stream = streamPool_.Remove(streamId);
    if (!stream) {
        return false;
    }

    UntrackPrioritizedStream(streamId);
    for (uint16_t pid = 0; pid < kMaxPlayers; ++pid) {
        if (!keyBindings_[pid].empty()) {
            auto& bindings = keyBindings_[pid];
            bindings.erase(
                std::remove_if(bindings.begin(), bindings.end(), [streamId](const PlayerKeyBinding& b) {
                    return b.streamId == streamId;
                }),
                bindings.end()
            );
        }
        if (!boundSpeakerStreams_[pid].empty()) {
            UntrackBoundSpeakerStream(pid, streamId);
        }
    }

    if (stream->IsDynamic()) {
        std::lock_guard lock(dynamicStreamsMutex_);
        const auto it = std::find(dynamicStreams_.begin(), dynamicStreams_.end(), stream);
        if (it != dynamicStreams_.end()) {
            *it = std::move(dynamicStreams_.back());
            dynamicStreams_.pop_back();
        }
    }

    const auto detachedSpeakers = stream->DetachAllSpeakers();
    for (uint16_t pid : detachedSpeakers) {
        playerStore_.DetachSpeakerStream(pid, streamId);
        SyncSpeakerStreams(pid);
    }

    (void)stream->DetachAllListeners(adapter_, true, &deferredDeleteSink_);

    const auto effectIds = stream->ClearEffects();
    for (uint32_t eid : effectIds) {
        if (const auto eff = effectPool_.Get(eid)) {
            eff->DetachFromStream(streamId);
        }
    }
    return true;
}

bool ServerCore::SvEffectAttachStream(uint32_t effectId, uint32_t streamId) {
    const auto effect = effectPool_.Get(effectId);
    const auto stream = streamPool_.Get(streamId);
    if (!effect || !stream) {
        return false;
    }
    if (effect->AttachToStream(streamId)) {
        stream->RegisterEffectPacket(effectId, effect->BuildCreatePacket(streamId), adapter_);
        deferredDeleteSink_.MarkPendingDeletesOutdated(streamId);
        return true;
    }
    return false;
}

bool ServerCore::SvEffectDetachStream(uint32_t effectId, uint32_t streamId) {
    const auto effect = effectPool_.Get(effectId);
    const auto stream = streamPool_.Get(streamId);
    if (!effect || !stream) {
        return false;
    }
    if (effect->DetachFromStream(streamId)) {
        stream->UnregisterEffectPacket(effectId, effect->BuildDeletePacket(streamId), adapter_);
        deferredDeleteSink_.MarkPendingDeletesOutdated(streamId);
        return true;
    }
    return false;
}

bool ServerCore::SvEffectDelete(uint32_t effectId) {
    {
        std::lock_guard lock(ownedMutex_);
        ownedEffects_.erase(effectId);
    }
    const auto effect = effectPool_.Remove(effectId);
    if (!effect) {
        return false;
    }
    for (uint32_t streamId : effect->AttachedStreams()) {
        if (const auto stream = streamPool_.Get(streamId)) {
            stream->UnregisterEffectPacket(effectId, effect->BuildDeletePacket(streamId), adapter_);
            deferredDeleteSink_.MarkPendingDeletesOutdated(streamId);
        }
    }
    effect->ClearAttachedStreams();
    return true;
}

} // namespace svplus::server
