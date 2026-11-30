#include "svplus/client/CaptureEngine.hpp"
#include "svplus/client/DenormalGuard.hpp"

#include "svplus/common/Logger.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace svplus::client::audio {
namespace {

const char* bassErrorName(int err) noexcept {
    switch (err) {
        case BASS_OK:               return "BASS_OK (ok)";
        case BASS_ERROR_MEM:        return "BASS_ERROR_MEM (memory error)";
        case BASS_ERROR_FILEOPEN:   return "BASS_ERROR_FILEOPEN (cannot open)";
        case BASS_ERROR_DRIVER:     return "BASS_ERROR_DRIVER (driver unavailable)";
        case BASS_ERROR_BUFLOST:    return "BASS_ERROR_BUFLOST (sample buffer lost)";
        case BASS_ERROR_HANDLE:     return "BASS_ERROR_HANDLE (invalid handle)";
        case BASS_ERROR_FORMAT:     return "BASS_ERROR_FORMAT (unsupported format)";
        case BASS_ERROR_POSITION:   return "BASS_ERROR_POSITION (invalid position)";
        case BASS_ERROR_INIT:       return "BASS_ERROR_INIT (device not initialized)";
        case BASS_ERROR_START:      return "BASS_ERROR_START (output not started)";
        case BASS_ERROR_ALREADY:    return "BASS_ERROR_ALREADY (already initialized)";
        case BASS_ERROR_NOTAUDIO:   return "BASS_ERROR_NOTAUDIO (not audio)";
        case BASS_ERROR_NOCHAN:     return "BASS_ERROR_NOCHAN (no free channels)";
        case BASS_ERROR_ILLTYPE:    return "BASS_ERROR_ILLTYPE (illegal type)";
        case BASS_ERROR_ILLPARAM:   return "BASS_ERROR_ILLPARAM (illegal parameter)";
        case BASS_ERROR_NO3D:       return "BASS_ERROR_NO3D (no 3D support)";
        case BASS_ERROR_NOEAX:      return "BASS_ERROR_NOEAX (no EAX support)";
        case BASS_ERROR_DEVICE:     return "BASS_ERROR_DEVICE (invalid/unplugged device)";
        case BASS_ERROR_NOPLAY:     return "BASS_ERROR_NOPLAY (not playing)";
        case BASS_ERROR_FREQ:       return "BASS_ERROR_FREQ (illegal sample rate)";
        case BASS_ERROR_NOTFILE:    return "BASS_ERROR_NOTFILE (not a file stream)";
        case BASS_ERROR_NOHW:       return "BASS_ERROR_NOHW (no hardware voices)";
        case BASS_ERROR_EMPTY:      return "BASS_ERROR_EMPTY (empty sound)";
        case BASS_ERROR_NONET:      return "BASS_ERROR_NONET (no network connection)";
        case BASS_ERROR_CREATE:     return "BASS_ERROR_CREATE (cannot create)";
        case BASS_ERROR_NOFX:       return "BASS_ERROR_NOFX (effects unavailable)";
        case BASS_ERROR_NOTAVAIL:   return "BASS_ERROR_NOTAVAIL (requested data/action unavailable)";
        case BASS_ERROR_DECODE:     return "BASS_ERROR_DECODE (decoding channel)";
        case BASS_ERROR_DX:         return "BASS_ERROR_DX (insufficient DirectX version)";
        case BASS_ERROR_TIMEOUT:    return "BASS_ERROR_TIMEOUT (timed out)";
        case BASS_ERROR_FILEFORM:   return "BASS_ERROR_FILEFORM (unsupported file format)";
        case BASS_ERROR_SPEAKER:    return "BASS_ERROR_SPEAKER (unavailable speaker)";
        case BASS_ERROR_VERSION:    return "BASS_ERROR_VERSION (invalid BASS version)";
        case BASS_ERROR_CODEC:      return "BASS_ERROR_CODEC (codec unsupported)";
        case BASS_ERROR_ENDED:      return "BASS_ERROR_ENDED (stream ended)";
        case BASS_ERROR_BUSY:       return "BASS_ERROR_BUSY (device busy/exclusive)";
        case BASS_ERROR_UNSTREAMABLE: return "BASS_ERROR_UNSTREAMABLE (unstreamable)";
        case BASS_ERROR_PROTOCOL:   return "BASS_ERROR_PROTOCOL (unsupported protocol)";
        case BASS_ERROR_UNKNOWN:    return "BASS_ERROR_UNKNOWN (unknown driver error)";
        default:                    return "BASS_ERROR (unspecified)";
    }
}

} // namespace

CaptureEngine& CaptureEngine::instance() noexcept {
    static auto* inst = new CaptureEngine();
    return *inst;
}

void CaptureEngine::setCallbacks(EncodedFrameCallback onFrame, KeyStateCallback onKeyState) {
    std::lock_guard lock(mutex_);
    onFrame_    = std::move(onFrame);
    onKeyState_ = std::move(onKeyState);
}

void CaptureEngine::addActivationKey(std::uint8_t vkCode) {
    std::lock_guard lock(mutex_);
    for (const auto& k : activationKeys_) {
        if (k.vk == vkCode) {
            return;
        }
    }
    activationKeys_.push_back({vkCode, false});
    keysGeneration_.fetch_add(1, std::memory_order_release);
}

void CaptureEngine::removeActivationKey(std::uint8_t vkCode) {
    KeyStateCallback cb;
    bool notifyRelease = false;
    bool removed = false;
    {
        std::lock_guard lock(mutex_);
        auto it = std::remove_if(activationKeys_.begin(), activationKeys_.end(), [&](const KeyBinding& b) {
            if (b.vk == vkCode) {
                if (b.pressed) {
                    notifyRelease = true;
                }
                return true;
            }
            return false;
        });
        if (it != activationKeys_.end()) {
            activationKeys_.erase(it, activationKeys_.end());
            keysGeneration_.fetch_add(1, std::memory_order_release);
            removed = true;
        }
        cb = onKeyState_;
    }
    (void)removed;
    if (notifyRelease && cb) {
        const auto now = std::chrono::steady_clock::now();
        recordKeyTransitionLog(vkCode, false, "key_removed", now);
        cb(vkCode, false);
        flushKeyTransitionBurst(now, true);
    }
}

void CaptureEngine::clearActivationKeys() {
    std::vector<std::uint8_t> toRelease;
    KeyStateCallback cb;
    {
        std::lock_guard lock(mutex_);
        if (!activationKeys_.empty()) {
            for (const auto& b : activationKeys_) {
                if (b.pressed) {
                    toRelease.push_back(b.vk);
                }
            }
            activationKeys_.clear();
            keysGeneration_.fetch_add(1, std::memory_order_release);
        }
        cb = onKeyState_;
    }
    const auto now = std::chrono::steady_clock::now();
    if (cb) {
        for (std::uint8_t vk : toRelease) {
            recordKeyTransitionLog(vk, false, "keys_cleared", now);
            cb(vk, false);
        }
    }
    flushKeyTransitionBurst(now, true);
}

void CaptureEngine::recordKeyTransitionLog(std::uint8_t vk,
                                           bool pressed,
                                           const char* reason,
                                           std::chrono::steady_clock::time_point now) {
    while (!keyTransitionTimes_.empty() &&
           (now - keyTransitionTimes_.front()) >= std::chrono::seconds(1)) {
        keyTransitionTimes_.pop_front();
    }
    keyTransitionTimes_.push_back(now);

    if (keyTransitionTimes_.size() > 20u) {
        if (!keyBurstCoalescing_) {
            keyBurstCoalescing_ = true;
            lastKeyBurstLog_    = now;
        }
    }

    char item[96]{};
    if (reason && reason[0] != '\0') {
        std::snprintf(item, sizeof(item), "0x%02X %s (%s)",
                      static_cast<unsigned>(vk), pressed ? "down" : "up", reason);
    } else {
        std::snprintf(item, sizeof(item), "0x%02X %s",
                      static_cast<unsigned>(vk), pressed ? "down" : "up");
    }

    if (keyBurstCoalescing_) {
        ++coalescedKeyTransitions_;
        if (coalescedKeySummary_.size() < 320u) {
            if (!coalescedKeySummary_.empty()) {
                coalescedKeySummary_ += ", ";
            }
            coalescedKeySummary_ += item;
        }
        if ((now - lastKeyBurstLog_) >= std::chrono::seconds(1)) {
            flushKeyTransitionBurst(now, false);
        }
        return;
    }

    if (reason && reason[0] != '\0') {
        SVPLUS_LOG_INF_CAT("audio", "Activation key 0x%02X %s -> sent (reason=%s)",
                           static_cast<unsigned>(vk), pressed ? "down" : "up", reason);
    } else {
        SVPLUS_LOG_INF_CAT("audio", "Activation key 0x%02X %s -> sent",
                           static_cast<unsigned>(vk), pressed ? "down" : "up");
    }
}

void CaptureEngine::flushKeyTransitionBurst(std::chrono::steady_clock::time_point now, bool force) {
    if (!keyBurstCoalescing_) {
        return;
    }
    if (!force && (now - lastKeyBurstLog_) < std::chrono::seconds(1)) {
        return;
    }
    if (coalescedKeyTransitions_ > 0u) {
        SVPLUS_LOG_WRN_CAT(
            "audio",
            "High activation key transition rate (>20/s): %zu transitions coalesced [%s]",
            coalescedKeyTransitions_,
            coalescedKeySummary_.c_str());
        coalescedKeyTransitions_ = 0;
        coalescedKeySummary_.clear();
    }
    lastKeyBurstLog_ = now;
    while (!keyTransitionTimes_.empty() &&
           (now - keyTransitionTimes_.front()) >= std::chrono::seconds(1)) {
        keyTransitionTimes_.pop_front();
    }
    if (keyTransitionTimes_.size() <= 20u) {
        keyBurstCoalescing_ = false;
    }
}

void CaptureEngine::setServerRecordActive(bool active) noexcept {
    serverRecordActive_.store(active, std::memory_order_release);
}

void CaptureEngine::setServerMuted(bool muted) noexcept {
    serverMuted_.store(muted, std::memory_order_release);
}

void CaptureEngine::latchPressedKeysForMute() noexcept {
    std::vector<std::uint8_t> latchedKeys;
    {
        std::lock_guard lock(mutex_);
        for (auto& binding : activationKeys_) {
            if (binding.pressed) {
                binding.pressed = false;
                binding.toggleLatched = false;
                binding.rawDownLast = false;
                binding.muteLatched = true;
                binding.releaseAt = {};
                binding.latchSawMute = serverMuted_.load(std::memory_order_acquire);
                latchedKeys.push_back(binding.vk);
            }
        }
        if (!serverRecordActive_.load(std::memory_order_acquire)) {
            bool anyStillPressed = false;
            for (const auto& b : activationKeys_) {
                if (b.pressed) {
                    anyStillPressed = true;
                    break;
                }
            }
            if (!anyStillPressed) {
                transmitting_.store(false, std::memory_order_release);
            }
        }
    }
    for (std::uint8_t vk : latchedKeys) {
        SVPLUS_LOG_INF_CAT(
            "audio",
            "Activation key 0x%02X latched by server mute (stopped transmitting; ReleaseKey will follow on physical release)",
            static_cast<unsigned>(vk));
    }
}

void CaptureEngine::clearToggleLatches() noexcept {
    std::lock_guard lock(mutex_);
    for (auto& binding : activationKeys_) {
        binding.toggleLatched = false;
        binding.rawDownLast   = false;
    }
}

void CaptureEngine::requestBitrate(std::uint32_t rawBitrate, bool fromServer) noexcept {
    bool clamped = false;
    const std::uint32_t normalized = protocol::clampOpusBitrate(rawBitrate, &clamped);
    if (clamped) {
        SVPLUS_LOG_WRN_CAT(
            "audio",
            "Server requested voice bitrate %u bps outside valid range [%u..%u]; clamping to %u bps",
            rawBitrate,
            protocol::kMinBitrate,
            protocol::kMaxBitrate,
            normalized);
    }

    std::uint64_t cur = pendingBitratePacked_.load(std::memory_order_relaxed);
    std::uint64_t next = 0;
    do {
        const std::uint32_t nextGen = static_cast<std::uint32_t>(cur >> 33u) + 1u;
        next = (static_cast<std::uint64_t>(nextGen) << 33u) |
               (fromServer ? (std::uint64_t{1} << 32u) : std::uint64_t{0}) |
               static_cast<std::uint64_t>(normalized);
    } while (!pendingBitratePacked_.compare_exchange_weak(
        cur, next, std::memory_order_release, std::memory_order_relaxed));
}

void CaptureEngine::requestRefreshDevices() noexcept {
    pendingRefresh_.store(true, std::memory_order_release);
}

void CaptureEngine::requestSelectDevice(std::string_view name) {
    std::lock_guard lock(pendingDeviceMutex_);
    pendingDeviceName_      = std::string(name);
    hasPendingDeviceSelect_ = true;
}

void CaptureEngine::refreshDevicesOnAudioThread() {
    const IBassLibrary* bass = bass_;
    const BassApi* api = cachedBassApi_;
    if (!bass || !api || !bass->isLoaded() || !api->RecordGetDeviceInfo) {
        hasDevice_.store(false, std::memory_order_release);
        return;
    }

    std::vector<CaptureDeviceInfo> found;
    BASS_DEVICEINFO info{};
    for (DWORD idx = 0; api->RecordGetDeviceInfo(idx, &info); ++idx) {
        if (!(info.flags & BASS_DEVICE_ENABLED)) {
            continue;
        }
        CaptureDeviceInfo item;
        item.deviceIndex = static_cast<int>(idx);
        item.name        = info.name ? info.name : ("Device " + std::to_string(idx));
        item.isDefault   = (info.flags & BASS_DEVICE_DEFAULT) != 0;
        found.push_back(std::move(item));
    }

    std::lock_guard lock(mutex_);
    devices_ = std::move(found);
    hasDevice_.store(!devices_.empty(), std::memory_order_release);

    activeDevicePresent_ = false;
    if (selectedDeviceIndex_ >= 0) {
        for (const auto& d : devices_) {
            if (d.deviceIndex == selectedDeviceIndex_ &&
                (selectedDeviceName_.empty() || d.name == selectedDeviceName_)) {
                activeDevicePresent_ = true;
                break;
            }
        }
    }
}

std::vector<CaptureDeviceInfo> CaptureEngine::devicesSnapshot() const {
    std::lock_guard lock(mutex_);
    return devices_;
}

bool CaptureEngine::openCaptureStream(int deviceIndex, std::string_view deviceName) {
    closeCaptureStream();
    lastFailedDeviceName_ = std::string(deviceName);

    const IBassLibrary* bass = bass_;
    const BassApi* api = cachedBassApi_;
    if (!bass || !api || !bass->isLoaded() || !api->RecordInit || !api->RecordStart) {
        lastBassError_ = BASS_ERROR_UNKNOWN;
        return false;
    }

    if (!api->RecordInit(deviceIndex)) {
        const int err = api->ErrorGetCode ? api->ErrorGetCode() : BASS_ERROR_UNKNOWN;
        if (err != BASS_ERROR_ALREADY) {
            lastBassError_ = err;
            SVPLUS_LOG_WRN_CAT("audio", "BASS_RecordInit(%d) failed (err=%d: %s)", deviceIndex, err, bassErrorName(err));
            return false;
        }
    }
    if (api->RecordSetDevice && deviceIndex >= 0) {
        api->RecordSetDevice(static_cast<DWORD>(deviceIndex));
    }

    // Pull-mode capture (RECORDPROC == nullptr -> drained via BASS_ChannelGetData)
    recordHandle_ = api->RecordStart(
        static_cast<DWORD>(protocol::kFrequency),
        1,
        0,
        nullptr,
        nullptr);
    if (!recordHandle_) {
        const int err = api->ErrorGetCode ? api->ErrorGetCode() : BASS_ERROR_UNKNOWN;
        lastBassError_ = err;
        SVPLUS_LOG_WRN_CAT("audio", "BASS_RecordStart(%d) failed (err=%d: %s)", deviceIndex, err, bassErrorName(err));
        return false;
    }

    const bool hadPersistentErr = openFailureErrLogged_;
    selectedDeviceIndex_     = deviceIndex;
    selectedDeviceName_      = std::string(deviceName);
    activeDevicePresent_     = true;
    reconnectLogged_         = false;
    consecutiveOpenFailures_ = 0;
    lastBassError_           = 0;
    openFailureErrLogged_    = false;
    txRing_.clear();
    limiterEnv_              = 0.0f;
    SVPLUS_LOG_INF_CAT("audio", "Opened microphone capture device '%.*s' (index=%d)",
                       static_cast<int>(deviceName.size()), deviceName.data(), deviceIndex);
    if (hadPersistentErr) {
        SVPLUS_LOG_INF_CAT("audio", "Microphone capture device '%s' recovered and opened cleanly",
                           selectedDeviceName_.c_str());
    }
    return true;
}

void CaptureEngine::closeCaptureStream() noexcept {
    const IBassLibrary* bass = bass_;
    const BassApi* api = cachedBassApi_;
    if (recordHandle_ && bass && api && bass->isLoaded() && api->ChannelStop) {
        api->ChannelStop(recordHandle_);
    }
    recordHandle_ = 0;
    activeDevicePresent_ = false;
    if (bass && api && bass->isLoaded() && api->RecordFree) {
        api->RecordFree();
    }
}

bool CaptureEngine::selectDeviceOnAudioThread(std::string_view name) {
    refreshDevicesOnAudioThread();
    int targetIdx = -1;
    std::string resolvedName;
    {
        std::lock_guard lock(mutex_);
        if (devices_.empty()) {
            selectedDeviceIndex_ = -1;
            selectedDeviceName_.clear();
            return false;
        }
        if (!name.empty()) {
            for (const auto& d : devices_) {
                if (d.name == name) {
                    targetIdx = d.deviceIndex;
                    resolvedName = d.name;
                    break;
                }
            }
        }
        if (targetIdx < 0) {
            for (const auto& d : devices_) {
                if (d.isDefault) {
                    targetIdx = d.deviceIndex;
                    resolvedName = d.name;
                    break;
                }
            }
        }
        if (targetIdx < 0) {
            targetIdx = devices_.front().deviceIndex;
            resolvedName = devices_.front().name;
        }
    }
    if (openCaptureStream(targetIdx, resolvedName)) {
        return true;
    }
    ++consecutiveOpenFailures_;
    constexpr int kMaxRecoveryAttemptsBeforeErr = 5;
    if (consecutiveOpenFailures_ >= kMaxRecoveryAttemptsBeforeErr && !openFailureErrLogged_) {
        openFailureErrLogged_ = true;
        SVPLUS_LOG_ERR_CAT(
            "audio",
            "Failed to open microphone '%s' after %d attempt(s) (bassErr=%d: %s)",
            resolvedName.empty() ? "<default>" : resolvedName.c_str(),
            consecutiveOpenFailures_,
            lastBassError_,
            bassErrorName(lastBassError_));
    }
    return false;
}

bool CaptureEngine::initialize(const CoreConfig& cfg) {
    const std::uint64_t packed = pendingBitratePacked_.load(std::memory_order_acquire);
    const std::uint32_t initBitrate = static_cast<std::uint32_t>(packed & 0xFFFFFFFFu);
    const bool fromServer = ((packed >> 32u) & 1u) != 0u;
    if (!encoder_.initialize(static_cast<int>(initBitrate))) {
        SVPLUS_LOG_ERR_CAT("audio", "Failed to create Opus voice encoder");
        return false;
    }
    appliedBitratePacked_ = packed;
    activeBitrate_.store(initBitrate, std::memory_order_release);
    if (fromServer) {
        SVPLUS_LOG_INF_CAT("audio", "Opus voice bitrate applied: %u bps", initBitrate);
    }
    captureScratch_.reserve(kRingCapacity);
    opusOutBuf_.resize(protocol::kMaxVoicePayloadBytes);
    refreshDevicesOnAudioThread();
    if (hasDevice_.load(std::memory_order_acquire)) {
        selectDeviceOnAudioThread(cfg.microDevice);
    }
    return true;
}

void CaptureEngine::shutdown() noexcept {
    if (isProcessShuttingDown()) {
        hasDevice_.store(false, std::memory_order_release);
        transmitting_.store(false, std::memory_order_release);
        wasTransmitting_ = false;
        curTxAccum_.reset();
        return;
    }
    flushKeyTransitionBurst(std::chrono::steady_clock::now(), true);
    stopMicMonitorOnAudioThread("shutdown");
    freeBeepStream();
    setVoiceActivationMode(false);
    closeCaptureStream();
    encoder_.shutdown();
    txRing_.clear();
    monitorRing_.clear();
    {
        std::lock_guard lock(mutex_);
        devices_.clear();
        selectedDeviceIndex_ = -1;
        selectedDeviceName_.clear();
        activeDevicePresent_ = false;
        if (!activationKeys_.empty()) {
            activationKeys_.clear();
            keysGeneration_.fetch_add(1, std::memory_order_release);
        }
    }
    {
        std::lock_guard lock(pendingDeviceMutex_);
        hasPendingDeviceSelect_ = false;
        pendingDeviceName_.clear();
    }
    {
        std::lock_guard lock(monitorReasonMutex_);
        monitorStopReason_.clear();
    }
    lastDeviceScan_ = {};
    lastReconnectAttempt_ = {};
    reconnectLogged_ = false;
    lastBassError_ = 0;
    lastFailedDeviceName_.clear();
    consecutiveOpenFailures_ = 0;
    openFailureErrLogged_ = false;
    pendingRefresh_.store(false, std::memory_order_release);
    sequenceCounter_ = 0;
    keyTransitionTimes_.clear();
    keyBurstCoalescing_ = false;
    coalescedKeyTransitions_ = 0;
    coalescedKeySummary_.clear();
    lastKeyBurstLog_ = {};
    appliedMonitorBitrate_ = protocol::kDefaultBitrate;
    micMonitorDesired_.store(false, std::memory_order_release);
    micMonitorActive_ = false;
    hpPrevX_ = 0.0f;
    hpPrevY_ = 0.0f;
    limiterEnv_ = 0.0f;
    destroyNoiseSuppressor();
    monitorFx_.configure(0u);
    monitorFxApplied_ = 0u;
    monitorVoiceFxDesired_.store(0u, std::memory_order_release);
    hasDevice_.store(false, std::memory_order_release);
    transmitting_.store(false, std::memory_order_release);
    serverRecordActive_.store(false, std::memory_order_release);
    serverMuted_.store(false, std::memory_order_release);
    hasKeyConflict_.store(false, std::memory_order_release);
    conflictingKey_.store(0, std::memory_order_release);
    inputLevel_.store(0.0f, std::memory_order_release);
    wasTransmitting_ = false;
    curTxAccum_.reset();
    {
        std::lock_guard txLk(txStatsMutex_);
        lastTxStats_ = TxUtteranceStats{};
    }
    pendingBitratePacked_.store(static_cast<std::uint64_t>(protocol::kDefaultBitrate), std::memory_order_release);
    appliedBitratePacked_ = static_cast<std::uint64_t>(protocol::kDefaultBitrate);
    activeBitrate_.store(protocol::kDefaultBitrate, std::memory_order_release);
    bass_ = nullptr;
    cachedBassApi_ = nullptr;
    keyInput_ = nullptr;
}

void CaptureEngine::PcmRingBuffer::clear() noexcept {
    head  = 0;
    tail  = 0;
    count = 0;
}

void CaptureEngine::PcmRingBuffer::push(const std::int16_t* samples, std::size_t n) noexcept {
    if (!samples || n == 0) {
        return;
    }
    if (n >= kRingCapacity) {
        samples += (n - kRingCapacity);
        n        = kRingCapacity;
        clear();
    } else if (count + n > kRingCapacity) {
        const std::size_t drop = (count + n) - kRingCapacity;
        head   = (head + drop) % kRingCapacity;
        count -= drop;
    }

    const std::size_t firstChunk = (std::min)(n, kRingCapacity - tail);
    std::memcpy(buf.data() + tail, samples, firstChunk * sizeof(std::int16_t));
    if (n > firstChunk) {
        std::memcpy(buf.data(), samples + firstChunk, (n - firstChunk) * sizeof(std::int16_t));
    }
    tail   = (tail + n) % kRingCapacity;
    count += n;
}

bool CaptureEngine::PcmRingBuffer::popFrame(std::int16_t* outFrame) noexcept {
    if (count < kFrameSamples) {
        return false;
    }
    const std::size_t firstChunk = (std::min)(kFrameSamples, kRingCapacity - head);
    std::memcpy(outFrame, buf.data() + head, firstChunk * sizeof(std::int16_t));
    if (kFrameSamples > firstChunk) {
        std::memcpy(outFrame + firstChunk, buf.data(), (kFrameSamples - firstChunk) * sizeof(std::int16_t));
    }
    head   = (head + kFrameSamples) % kRingCapacity;
    count -= kFrameSamples;
    return true;
}

void CaptureEngine::setMicMonitorEnabled(bool enabled, const char* reason) {
    if (!enabled) {
        std::lock_guard lk(monitorReasonMutex_);
        monitorStopReason_ = (reason && reason[0] != '\0') ? reason : "user";
    }
    micMonitorDesired_.store(enabled, std::memory_order_release);
}

bool CaptureEngine::hasActivationKey(std::uint8_t vkCode) const noexcept {
    if (vkCode == 0) {
        return false;
    }
    std::lock_guard lock(mutex_);
    for (const auto& b : activationKeys_) {
        if (b.vk == vkCode) {
            return true;
        }
    }
    return false;
}

std::vector<std::uint8_t> CaptureEngine::registeredKeysSnapshot(std::uint64_t* outGeneration) const {
    std::lock_guard lock(mutex_);
    std::vector<std::uint8_t> keys;
    keys.reserve(activationKeys_.size());
    for (const auto& b : activationKeys_) {
        keys.push_back(b.vk);
    }
    if (outGeneration) {
        *outGeneration = keysGeneration_.load(std::memory_order_acquire);
    }
    return keys;
}

std::vector<CaptureEngine::KeyStateSnapshotEntry> CaptureEngine::registeredKeyStatesSnapshot(
    std::uint64_t* outGeneration) const {
    std::lock_guard lock(mutex_);
    std::vector<KeyStateSnapshotEntry> states;
    states.reserve(activationKeys_.size());
    for (const auto& b : activationKeys_) {
        states.push_back(KeyStateSnapshotEntry{b.vk, b.pressed});
    }
    if (outGeneration) {
        *outGeneration = keysGeneration_.load(std::memory_order_acquire);
    }
    return states;
}

CaptureEngine::TxUtteranceStats CaptureEngine::lastTxStatsSnapshot() const noexcept {
    std::lock_guard lock(txStatsMutex_);
    return lastTxStats_;
}

void CaptureEngine::startMicMonitorOnAudioThread() {
    if (micMonitorActive_) {
        return;
    }
    const IBassLibrary* bass = bass_;
    const BassApi* api = cachedBassApi_;
    if (!bass || !api || !bass->isLoaded() || !api->StreamCreate || !api->StreamPutData) {
        micMonitorDesired_.store(false, std::memory_order_release);
        SVPLUS_LOG_WRN_CAT("audio", "Cannot start microphone loopback monitor: BASS unavailable");
        return;
    }

    const std::uint32_t curBitrate = activeBitrate_.load(std::memory_order_acquire);
    if (!monitorEncoder_.initialize(static_cast<int>(curBitrate)) || !monitorDecoder_.initialize()) {
        monitorEncoder_.shutdown();
        monitorDecoder_.shutdown();
        micMonitorDesired_.store(false, std::memory_order_release);
        SVPLUS_LOG_WRN_CAT("audio", "Failed to initialize Opus loopback codec for microphone monitor");
        return;
    }
    appliedMonitorBitrate_ = curBitrate;

    DWORD prevBufferMs = DWORD(-1);
    bool restoredBuffer = false;
    if (api->GetConfig && api->SetConfig) {
        prevBufferMs = api->GetConfig(BASS_CONFIG_BUFFER);
        if (prevBufferMs != DWORD(-1) && prevBufferMs != 200u) {
            restoredBuffer = (api->SetConfig(BASS_CONFIG_BUFFER, 200u) != FALSE);
        }
    }

    monitorBassStream_ = api->StreamCreate(
        static_cast<DWORD>(protocol::kFrequency),
        1,
        0,
        STREAMPROC_PUSH,
        nullptr);

    if (restoredBuffer && prevBufferMs != DWORD(-1) && api->SetConfig) {
        api->SetConfig(BASS_CONFIG_BUFFER, prevBufferMs);
    }

    if (!monitorBassStream_) {
        const int err = api->ErrorGetCode ? api->ErrorGetCode() : BASS_ERROR_UNKNOWN;
        monitorEncoder_.shutdown();
        monitorDecoder_.shutdown();
        micMonitorDesired_.store(false, std::memory_order_release);
        SVPLUS_LOG_WRN_CAT("audio", "Failed to create BASS loopback stream (err=%d: %s)", err, bassErrorName(err));
        return;
    }

    // Volume follows "Master volume" from the first frame (see the monitor loop in tick()).
    monitorAppliedVolume_ = -1.0f;

    monitorRing_.clear();
    monitorFx_.configure(0u);
    monitorFxApplied_ = 0u;
    monitorFxNoise_.reset();
    monitorListenerDsp_ = ListenerVoiceDspState{};
    monitorLoudGuardRunning_ = false;
    monitorNoiseRunning_ = false;
    monitorNeedsPrime_ = true;
    micMonitorActive_ = true;
    SVPLUS_LOG_INF_CAT("audio", "Microphone loopback monitor started (bitrate=%u bps)", curBitrate);
}

void CaptureEngine::stopMicMonitorOnAudioThread(const char* reason) noexcept {
    micMonitorDesired_.store(false, std::memory_order_release);
    const IBassLibrary* bass = bass_;
    const BassApi* api = cachedBassApi_;
    if (monitorBassStream_ && bass && api && bass->isLoaded()) {
        if (api->ChannelStop) {
            api->ChannelStop(monitorBassStream_);
        }
        if (api->StreamFree) {
            api->StreamFree(monitorBassStream_);
        }
    }
    monitorBassStream_ = 0;
    monitorEncoder_.shutdown();
    monitorDecoder_.shutdown();
    monitorRing_.clear();
    if (micMonitorActive_) {
        micMonitorActive_ = false;
        SVPLUS_LOG_INF_CAT("audio", "Microphone loopback monitor stopped (reason=%s)",
                           (reason && reason[0] != '\0') ? reason : "unknown");
    }
}

void CaptureEngine::flushPaddedTail(const EncodedFrameCallback& frameCb) {
    if (!frameCb || txRing_.count < kMinTailSamples) {
        txRing_.clear();
        return;
    }
    const std::size_t n = (std::min)(txRing_.count, kFrameSamples);
    const std::size_t firstChunk = (std::min)(n, kRingCapacity - txRing_.head);
    std::memcpy(encodeScratch_.data(), txRing_.buf.data() + txRing_.head, firstChunk * sizeof(std::int16_t));
    if (n > firstChunk) {
        std::memcpy(encodeScratch_.data() + firstChunk, txRing_.buf.data(), (n - firstChunk) * sizeof(std::int16_t));
    }
    if (n < kFrameSamples) {
        std::fill(encodeScratch_.begin() + static_cast<std::ptrdiff_t>(n), encodeScratch_.end(), std::int16_t{0});
    }
    txRing_.clear();

    const int encodedLen = encoder_.encode(encodeScratch_, opusOutBuf_);
    if (encodedLen > 0) {
        ++curTxAccum_.frames;
        frameCb(std::span<const std::uint8_t>(opusOutBuf_.data(), static_cast<std::size_t>(encodedLen)),
                sequenceCounter_++);
    } else {
        ++curTxAccum_.encErrors;
    }
}

namespace {

float absToDbfs(std::uint16_t peakAbs) noexcept {
    if (peakAbs == 0u) {
        return -std::numeric_limits<float>::infinity();
    }
    return static_cast<float>(20.0 * std::log10(static_cast<double>(peakAbs) / 32768.0));
}

float rmsSqToDbfs(double sumSq, std::uint64_t samples) noexcept {
    if (samples == 0u || sumSq <= 0.0) {
        return -std::numeric_limits<float>::infinity();
    }
    const double rmsNorm = std::sqrt(sumSq / static_cast<double>(samples)) / 32768.0;
    if (rmsNorm <= 0.0) {
        return -std::numeric_limits<float>::infinity();
    }
    return static_cast<float>(20.0 * std::log10(rmsNorm));
}

void formatDbfs(float db, char* out, std::size_t cap) noexcept {
    if (!std::isfinite(db)) {
        std::snprintf(out, cap, "-inf");
    } else {
        std::snprintf(out, cap, "%.1fdB", static_cast<double>(db));
    }
}

constexpr float kMicLimiterKneeNorm         = 0.70794578f; // -3 dBFS in normalized [-1, 1] scale
constexpr float kMicLimiterCeilingNorm      = 0.985f;      // Leave slight safety headroom below +/-32767
constexpr float kMicLimiterHeadroomNorm     = kMicLimiterCeilingNorm - kMicLimiterKneeNorm;
constexpr float kMicLimiterHardMaxSample    = 32767.0f;
constexpr float kMicLimiterAttackCoeff      = 0.35f;
constexpr float kMicLimiterReleaseCoeff     = 0.0005f;     // ~83 ms release at 24 kHz

} // namespace

void CaptureEngine::resetNoiseSuppressor() noexcept {
    micNoise_.reset();
}

void CaptureEngine::onVadFrame(void* ctx, float speechProbability, float inputRmsDb) noexcept {
    auto* self = static_cast<CaptureEngine*>(ctx);
    if (!self || !self->vadModeActive_) {
        return;
    }
    if (self->processVadCalibrationFrame(speechProbability, inputRmsDb + self->vadGainDb_)) {
        // Calibrating: speech is measured, never sent.
        self->vadGate_.reset();
        self->vadSpeechOpen_ = false;
        return;
    }
    if (self->vadPausedByKey_ || std::chrono::steady_clock::now() < self->vadResumeAt_) {
        // Talking on another key (or just let go of it): that speech is not for the voice key.
        self->vadGate_.reset();
        self->vadSpeechOpen_ = false;
        return;
    }
    // RNNoise sees the microphone before "Microphone gain"; judge the level others would hear.
    self->vadSpeechOpen_ = self->vadGate_.onFrame(speechProbability, inputRmsDb + self->vadGainDb_);
}

bool CaptureEngine::processVadCalibrationFrame(float speechProbability, float levelDb) noexcept {
    const int request = vadCalRequest_.exchange(0, std::memory_order_acq_rel);
    if (request == 2) {
        vadCalPhase_.store(kVadCalIdle, std::memory_order_release);
        vadCalFramesLeft_.store(0, std::memory_order_release);
        return false;
    }
    if (request == 1) {
        vadCalNoiseLevels_.clear();
        vadCalNoiseProbs_.clear();
        vadCalSpeechLevels_.clear();
        vadCalSpeechProbs_.clear();
        vadCalNoiseLevels_.reserve(kVadCalSilenceFrames);
        vadCalNoiseProbs_.reserve(kVadCalSilenceFrames);
        vadCalSpeechLevels_.reserve(kVadCalSpeechFrames);
        vadCalSpeechProbs_.reserve(kVadCalSpeechFrames);
        vadCalFrame_ = 0;
        vadCalResult_.store(-1, std::memory_order_release);
        vadCalFramesLeft_.store(kVadCalSilenceFrames, std::memory_order_release);
        vadCalPhase_.store(kVadCalSilence, std::memory_order_release);
        SVPLUS_LOG_INF_CAT("audio", "Voice detection calibration started (3 s silence, then 4 s speech)");
    }
    const int phase = vadCalPhase_.load(std::memory_order_acquire);
    if (phase != kVadCalSilence && phase != kVadCalSpeech) {
        return false;
    }
    ++vadCalFrame_;
    if (phase == kVadCalSilence) {
        if (vadCalFrame_ > kVadCalSkipFrames) {
            vadCalNoiseLevels_.push_back(levelDb);
            vadCalNoiseProbs_.push_back(speechProbability);
        }
        if (vadCalFrame_ >= kVadCalSilenceFrames) {
            vadCalFrame_ = 0;
            vadCalFramesLeft_.store(kVadCalSpeechFrames, std::memory_order_release);
            vadCalPhase_.store(kVadCalSpeech, std::memory_order_release);
        } else {
            vadCalFramesLeft_.store(kVadCalSilenceFrames - vadCalFrame_, std::memory_order_release);
        }
        return true;
    }
    vadCalSpeechLevels_.push_back(levelDb);
    vadCalSpeechProbs_.push_back(speechProbability);
    if (vadCalFrame_ < kVadCalSpeechFrames) {
        vadCalFramesLeft_.store(kVadCalSpeechFrames - vadCalFrame_, std::memory_order_release);
        return true;
    }
    const int result = computeVadCalibration(vadCalNoiseLevels_, vadCalNoiseProbs_,
                                             vadCalSpeechLevels_, vadCalSpeechProbs_);
    vadCalResult_.store(result, std::memory_order_release);
    vadCalFramesLeft_.store(0, std::memory_order_release);
    vadCalPhase_.store(result >= 0 ? kVadCalDone : kVadCalNoVoice, std::memory_order_release);
    if (result >= 0) {
        SVPLUS_LOG_INF_CAT("audio", "Voice detection calibration: sensitivity %d", result);
    } else {
        SVPLUS_LOG_INF_CAT("audio", "Voice detection calibration: no speech heard");
    }
    return true;
}

int CaptureEngine::computeVadCalibration(std::vector<float> noiseLevels, std::vector<float> noiseProbs,
                                         const std::vector<float>& speechLevels,
                                         const std::vector<float>& speechProbs) noexcept {
    try {
        std::vector<float> voiced;
        for (std::size_t i = 0; i < speechLevels.size() && i < speechProbs.size(); ++i) {
            if (speechProbs[i] >= 0.5f) {
                voiced.push_back(speechLevels[i]);
            }
        }
        if (voiced.size() < 40u || noiseLevels.empty()) {
            return -1;
        }
        const auto percentile = [](std::vector<float>& v, float p) {
            std::sort(v.begin(), v.end());
            const auto idx = static_cast<std::size_t>(std::lround(p * static_cast<float>(v.size() - 1u)));
            return v[(std::min)(idx, v.size() - 1u)];
        };
        const float room = percentile(noiseLevels, 0.95f);
        const float roomProb = noiseProbs.empty() ? 0.0f : percentile(noiseProbs, 0.90f);
        const float voice = percentile(voiced, 0.5f);
        // Level gate between the room and the voice, leaning toward catching quieter words.
        const float upper = (std::max)(room + 2.0f, voice - 3.0f);
        const float threshold = std::clamp(((room + 4.0f) + (voice - 8.0f)) * 0.5f, room + 2.0f, upper);
        // VoiceActivityGate: level >= -30 - 30 * s / 100, probability >= 0.90 - 0.55 * s / 100.
        float s = (-30.0f - threshold) * 100.0f / 30.0f;
        const float probCap = (0.90f - (roomProb + 0.05f)) * 100.0f / 0.55f; // stay above what the room scores
        s = (std::min)(s, probCap);
        return std::clamp(static_cast<int>(std::lround(s)), 0, 100);
    } catch (...) {
        return -1;
    }
}

void CaptureEngine::setVoiceActivationMode(bool active) noexcept {
    if (vadModeActive_ == active) {
        return;
    }
    vadModeActive_ = active;
    vadGate_.reset();
    vadSpeechOpen_ = false;
    vadPausedByKey_ = false;
    vadResumeAt_ = {};
    vadPreRollPos_ = 0;
    vadPreRollCount_ = 0;
    vadOpenUi_.store(false, std::memory_order_release);
    if (!active) {
        micNoise_.setFrameObserver(nullptr, nullptr);
        vadNoise_.destroy();
        vadKeyInUse_.store(0u, std::memory_order_release);
        vadCalRequest_.store(0, std::memory_order_release);
        vadCalPhase_.store(kVadCalIdle, std::memory_order_release);
        vadCalFramesLeft_.store(0, std::memory_order_release);
    }
    SVPLUS_LOG_INF_CAT("audio", "Voice detection talk mode %s", active ? "enabled" : "disabled");
}

void CaptureEngine::pushVadPreRoll(std::span<const std::int16_t> pcm) noexcept {
    if (pcm.size() >= kVadPreRollSamples) {
        pcm = pcm.last(kVadPreRollSamples);
    }
    for (const std::int16_t s : pcm) {
        vadPreRoll_[vadPreRollPos_] = s;
        vadPreRollPos_ = (vadPreRollPos_ + 1u) % kVadPreRollSamples;
    }
    vadPreRollCount_ = (std::min)(vadPreRollCount_ + pcm.size(), kVadPreRollSamples);
}

void CaptureEngine::moveVadPreRollToTx() noexcept {
    if (vadPreRollCount_ == 0u) {
        return;
    }
    const std::size_t start = (vadPreRollPos_ + kVadPreRollSamples - vadPreRollCount_) % kVadPreRollSamples;
    const std::size_t first = (std::min)(vadPreRollCount_, kVadPreRollSamples - start);
    txRing_.push(vadPreRoll_.data() + start, first);
    if (vadPreRollCount_ > first) {
        txRing_.push(vadPreRoll_.data(), vadPreRollCount_ - first);
    }
    vadPreRollPos_ = 0;
    vadPreRollCount_ = 0;
}

void CaptureEngine::playMicBeep(bool on, const CoreConfig& cfg) noexcept {
    const IBassLibrary* bass = bass_;
    const BassApi* api = cachedBassApi_;
    if (beepFailed_ || !bass || !api || !bass->isLoaded() || !api->StreamCreate || !api->StreamPutData ||
        !api->ChannelPlay) {
        return;
    }
    if (!beepBassStream_) {
        // Same 200 ms playback buffer as the voice and monitor streams. A buffer as short as BASS's
        // update period cannot be refilled in time and the output keeps repeating the beep.
        DWORD prevBufferMs = DWORD(-1);
        bool changedBuffer = false;
        if (api->GetConfig && api->SetConfig) {
            prevBufferMs = api->GetConfig(BASS_CONFIG_BUFFER);
            if (prevBufferMs != DWORD(-1) && prevBufferMs != 200u) {
                changedBuffer = (api->SetConfig(BASS_CONFIG_BUFFER, 200u) != FALSE);
            }
        }
        beepBassStream_ = api->StreamCreate(static_cast<DWORD>(protocol::kFrequency), 1, 0, STREAMPROC_PUSH, nullptr);
        if (changedBuffer && api->SetConfig) {
            api->SetConfig(BASS_CONFIG_BUFFER, prevBufferMs);
        }
        if (!beepBassStream_) {
            const int err = api->ErrorGetCode ? api->ErrorGetCode() : BASS_ERROR_UNKNOWN;
            beepFailed_ = true;
            SVPLUS_LOG_WRN_CAT("audio", "Failed to create BASS microphone beep stream (err=%d: %s)", err, bassErrorName(err));
            return;
        }
    }
    if (api->ChannelSetAttribute) {
        const float volume = static_cast<float>(std::clamp(cfg.soundVolume, 0, 100)) / 100.0f;
        api->ChannelSetAttribute(beepBassStream_, BASS_ATTRIB_VOL, volume);
    }
    // Restarting a push stream drops whatever is still queued (quick press and release). The beep
    // is followed by silence so the playback buffer never holds the end of the beep when it drains.
    api->ChannelPlay(beepBassStream_, TRUE);
    const auto pcm = on ? micBeepOnPcm() : micBeepOffPcm();
    api->StreamPutData(beepBassStream_, pcm.data(), static_cast<DWORD>(pcm.size() * sizeof(std::int16_t)));
    static const std::array<std::int16_t, (protocol::kFrequency / 1000u) * 250u> kSilence{};
    api->StreamPutData(beepBassStream_, kSilence.data(), static_cast<DWORD>(kSilence.size() * sizeof(std::int16_t)));
}

float CaptureEngine::measureMonitorQueuedMs() const noexcept {
    const BassApi* api = cachedBassApi_;
    if (!monitorBassStream_ || !api || !api->ChannelGetData) {
        return 0.0f;
    }
    const DWORD bytes = api->ChannelGetData(monitorBassStream_, nullptr, BASS_DATA_AVAILABLE);
    if (bytes == DWORD(-1)) {
        return 0.0f;
    }
    return static_cast<float>(bytes) /
           (static_cast<float>(protocol::kFrequency) * static_cast<float>(sizeof(std::int16_t)) / 1000.0f);
}

void CaptureEngine::freeBeepStream() noexcept {
    const IBassLibrary* bass = bass_;
    const BassApi* api = cachedBassApi_;
    if (beepBassStream_ && !isProcessShuttingDown() && bass && api && bass->isLoaded()) {
        if (api->ChannelStop) {
            api->ChannelStop(beepBassStream_);
        }
        if (api->StreamFree) {
            api->StreamFree(beepBassStream_);
        }
    }
    beepBassStream_ = 0;
    beepFailed_ = false;
    beepTxState_ = false;
    txBeeped_ = false;
}

void CaptureEngine::destroyNoiseSuppressor() noexcept {
    micNoise_.destroy();
}

void CaptureEngine::runNoiseSuppressor(std::span<std::int16_t> pcm) noexcept {
    bool created = false;
    bool failedNow = false;
    if (!micNoise_.ensureModel(&created, &failedNow)) {
        if (failedNow) {
            SVPLUS_LOG_WRN_CAT("audio", "RNNoise noise suppression unavailable; microphone audio passes through unfiltered");
        }
        return;
    }
    if (created) {
        SVPLUS_LOG_INF_CAT("audio", "RNNoise noise suppression enabled");
    }
    micNoise_.process(pcm);
}

void CaptureEngine::processMicDsp(std::span<std::int16_t> pcm,
                                  float gain,
                                  bool suppressNoise,
                                  BlockLevelStats* outStats) noexcept {
    const ScopedFlushDenormals noDenormals{};
    const bool useLimiter = (gain > 1.0f);
    if (!useLimiter) {
        limiterEnv_ = 0.0f;
    }

    std::uint32_t prePeak = 0;
    std::uint32_t postPeak = 0;
    double preSumSq = 0.0;
    double sumSq = 0.0;
    for (const std::int16_t sample : pcm) {
        const std::int32_t rawSample = sample;
        const std::uint32_t rawAbs = static_cast<std::uint32_t>(rawSample < 0 ? -rawSample : rawSample);
        if (rawAbs > prePeak) {
            prePeak = rawAbs;
        }
        preSumSq += static_cast<double>(rawSample) * static_cast<double>(rawSample);
    }

    if (suppressNoise) {
        // 80 Hz high-pass rumble/plosive filter, then RNNoise (20 ms of latency: arbitrary block sizes)
        for (auto& sample : pcm) {
            const float x = static_cast<float>(sample);
            const float hp = x - hpPrevX_ + 0.9896f * hpPrevY_;
            hpPrevX_ = x;
            hpPrevY_ = hp;
            sample = static_cast<std::int16_t>(std::clamp(hp, -32767.0f, 32767.0f));
        }
        micNoise_.setFrameObserver(vadModeActive_ ? &CaptureEngine::onVadFrame : nullptr, this);
        runNoiseSuppressor(pcm);
        if (vadNoise_.active()) {
            vadNoise_.destroy();
        }
    } else {
        if (micNoise_.active()) {
            // Start from a clean model state (and no stale buffered frame) if suppression is re-enabled.
            resetNoiseSuppressor();
        }
        if (vadModeActive_ && vadNoise_.ensureModel()) {
            // "Voice detection" still needs RNNoise's speech probability; the audio is left as is.
            vadNoise_.setFrameObserver(&CaptureEngine::onVadFrame, this);
            vadNoise_.analyze(pcm);
        }
    }

    for (auto& sample : pcm) {
        float x = static_cast<float>(sample);
        x *= gain;
        if (useLimiter) {
            const float absNorm = std::fabs(x) / kMicLimiterHardMaxSample;
            if (absNorm > limiterEnv_) {
                limiterEnv_ += kMicLimiterAttackCoeff * (absNorm - limiterEnv_);
            } else {
                limiterEnv_ += kMicLimiterReleaseCoeff * (absNorm - limiterEnv_);
            }
            const float envPeak = (std::max)(absNorm, limiterEnv_);
            if (envPeak > kMicLimiterKneeNorm) {
                const float targetEnv =
                    kMicLimiterKneeNorm +
                    kMicLimiterHeadroomNorm * std::tanh((envPeak - kMicLimiterKneeNorm) / kMicLimiterHeadroomNorm);
                x *= (targetEnv / envPeak);
            }
            // Smooth waveshaper guard for any fast sub-attack transient above ceiling
            const float postAbs = std::fabs(x) / kMicLimiterHardMaxSample;
            if (postAbs > kMicLimiterCeilingNorm) {
                const float excess = (postAbs - kMicLimiterCeilingNorm) / (1.0f - kMicLimiterCeilingNorm);
                const float limitedNorm =
                    kMicLimiterCeilingNorm + (1.0f - kMicLimiterCeilingNorm) * 0.95f * std::tanh(excess);
                const float sign = (x < 0.0f) ? -1.0f : 1.0f;
                x = sign * limitedNorm * kMicLimiterHardMaxSample;
            }
        }
        x = std::clamp(x, -kMicLimiterHardMaxSample, kMicLimiterHardMaxSample);
        const std::int16_t outSample = static_cast<std::int16_t>(x);
        sample = outSample;
        const std::int32_t outAbs = outSample < 0 ? -static_cast<std::int32_t>(outSample) : static_cast<std::int32_t>(outSample);
        if (static_cast<std::uint32_t>(outAbs) > postPeak) {
            postPeak = static_cast<std::uint32_t>(outAbs);
        }
        sumSq += static_cast<double>(outSample) * static_cast<double>(outSample);
    }

    if (outStats) {
        outStats->prePeakAbs  = static_cast<std::uint16_t>((std::min<std::uint32_t>)(prePeak, 32768u));
        outStats->postPeakAbs = static_cast<std::uint16_t>((std::min<std::uint32_t>)(postPeak, 32768u));
        outStats->preSumSq    = preSumSq;
        outStats->postSumSq   = sumSq;
        outStats->samples     = static_cast<std::uint64_t>(pcm.size());
    }

    if (!pcm.empty()) {
        const float rms = static_cast<float>(std::sqrt(sumSq / static_cast<double>(pcm.size())) / 32768.0);
        inputLevel_.store(std::clamp(rms * 3.2f, 0.0f, 1.0f), std::memory_order_release);
    }
}

void CaptureEngine::publishAndLogTxStop() noexcept {
    const float prePeakDb  = absToDbfs(curTxAccum_.prePeakAbs);
    const float preRmsDb   = rmsSqToDbfs(curTxAccum_.preSumSq, curTxAccum_.samples);
    const float postPeakDb = absToDbfs(curTxAccum_.postPeakAbs);
    const float postRmsDb  = rmsSqToDbfs(curTxAccum_.postSumSq, curTxAccum_.samples);

    char prePeakBuf[20]{};
    char preRmsBuf[20]{};
    char postPeakBuf[20]{};
    char postRmsBuf[20]{};
    formatDbfs(prePeakDb, prePeakBuf, sizeof(prePeakBuf));
    formatDbfs(preRmsDb, preRmsBuf, sizeof(preRmsBuf));
    formatDbfs(postPeakDb, postPeakBuf, sizeof(postPeakBuf));
    formatDbfs(postRmsDb, postRmsBuf, sizeof(postRmsBuf));

    SVPLUS_LOG_INF_CAT(
        "audio",
        "Microphone transmission stopped (frames=%llu, pre=[peak=%s, rms=%s], post=[peak=%s, rms=%s], encErr=%llu)",
        static_cast<unsigned long long>(curTxAccum_.frames),
        prePeakBuf,
        preRmsBuf,
        postPeakBuf,
        postRmsBuf,
        static_cast<unsigned long long>(curTxAccum_.encErrors));

    {
        std::lock_guard lock(txStatsMutex_);
        lastTxStats_.frames     = curTxAccum_.frames;
        lastTxStats_.encErrors  = curTxAccum_.encErrors;
        lastTxStats_.prePeakDb  = prePeakDb;
        lastTxStats_.preRmsDb   = preRmsDb;
        lastTxStats_.postPeakDb = postPeakDb;
        lastTxStats_.postRmsDb  = postRmsDb;
        ++lastTxStats_.txCount;
    }
    curTxAccum_.reset();
}

namespace {

bool keyInputIsDown(std::uint8_t vk, void* ctx) noexcept {
    const auto* keyInput = static_cast<const IKeyInput*>(ctx);
    return keyInput && keyInput->isKeyDown(vk);
}

} // namespace

void CaptureEngine::pollActivationKeys(
    const CoreConfig& cfg,
    bool inputBlocked,
    const char* inputBlockReason,
    bool allowToggleMode,
    bool allowVoiceDetection,
    std::chrono::steady_clock::time_point now,
    bool& outAnyKeyHeld
) {
    evaluateActivationKeys(
        cfg,
        inputBlocked,
        inputBlockReason,
        allowToggleMode,
        allowVoiceDetection,
        hasDevice_.load(std::memory_order_acquire),
        &keyInputIsDown,
        const_cast<void*>(static_cast<const void*>(keyInput_)),
        now,
        outAnyKeyHeld);
}

void CaptureEngine::evaluateActivationKeys(
    const CoreConfig& cfg,
    bool inputBlocked,
    const char* inputBlockReason,
    bool allowToggleMode,
    bool allowVoiceDetection,
    bool hasDeviceNow,
    bool (*isKeyPhysicallyDown)(std::uint8_t vk, void* ctx) noexcept,
    void* keyProbeCtx,
    std::chrono::steady_clock::time_point now,
    bool& outAnyKeyHeld
) {
    struct PendingTransitionLog {
        std::uint8_t vk{0};
        bool         pressed{false};
        const char*  reason{nullptr};
    };
    std::vector<PendingTransitionLog> transitions;
    std::vector<std::uint8_t> latchClearedKeys;
    bool anyKeyHeld = false;
    bool anyPhysicalHeld = false;
    bool anyConflictNow = false;
    std::uint8_t conflictVkNow = 0;
    KeyStateCallback keyCb;

    {
        std::lock_guard lock(mutex_);
        keyCb = onKeyState_;
        const bool micAvailable = cfg.microEnable && hasDeviceNow;
        const bool isToggleMode = allowToggleMode && (cfg.talkMode == TalkMode::Toggle);
        const auto releaseDelay = std::chrono::milliseconds(std::clamp(cfg.pttReleaseDelayMs, 0, kMaxPttReleaseDelayMs));
        bool anyNewPress = false;
        std::vector<std::size_t> delayedKeys;
        // "Voice detection" holds the key the player chose for this server while speech is detected,
        // and nothing when no key is chosen or the server did not register it (no automatic pick:
        // each key opens a different channel). Physical keys keep working.
        const bool isVoiceMode = allowVoiceDetection && (cfg.talkMode == TalkMode::VoiceActivation);
        std::uint8_t voiceKey = 0;
        if (isVoiceMode && cfg.voiceActivationKey != 0u &&
            static_cast<std::uint32_t>(cfg.voiceActivationKey) != cfg.menuHotkey) {
            for (const auto& b : activationKeys_) {
                if (b.vk == cfg.voiceActivationKey) {
                    voiceKey = b.vk;
                    break;
                }
            }
        }
        vadKeyInUse_.store(voiceKey, std::memory_order_release);

        // A voice key held by hand wins over voice detection, the voice key itself included: the
        // player took control, so the key follows the hand (released the moment it is let go) and
        // speech meanwhile never counts. Scripts that serve one key at a time (ignoring a second
        // press) would otherwise stop the voice when that other key is released while the voice
        // key still looks held.
        // Chat, a dialog or typing in the F11 menu only stop new physical presses (those keys are
        // typing): a key already held stays held until let go, toggle latches stay and voice detection
        // goes on, since the player is still in the game. With the F11 menu merely open, keyboard keys
        // talk as usual and only mouse-button keys are clicks. Only a paused or minimized game (pause
        // menu, focus lost, app suspended) releases everything.
        const bool menuOpenOnly = inputBlocked && inputBlockReason != nullptr &&
                                  std::strcmp(inputBlockReason, kBlockReasonSettingsMenu) == 0;
        const bool softBlock = menuOpenOnly ||
                               (inputBlocked && inputBlockReason != nullptr &&
                                (std::strcmp(inputBlockReason, kBlockReasonMenuTyping) == 0 ||
                                 std::strcmp(inputBlockReason, kBlockReasonTextInput) == 0));
        const bool hardBlock = inputBlocked && !softBlock;
        physDownScratch_.resize(activationKeys_.size());
        bool otherKeyHeld = false;
        for (std::size_t i = 0; i < activationKeys_.size(); ++i) {
            auto& b = activationKeys_[i];
            const bool down = isKeyPhysicallyDown ? isKeyPhysicallyDown(b.vk, keyProbeCtx) : false;
            const bool mouseButton = b.vk == 0x01u || b.vk == 0x02u || b.vk == 0x04u || b.vk == 0x05u || b.vk == 0x06u;
            const bool newPressBlocked = inputBlocked && !(menuOpenOnly && !mouseButton);
            // A key that went down while typing stays typing until it is let go, so closing chat or a
            // menu field with a letter still held never opens the microphone.
            if (!down) {
                b.swallowed = false;
            } else if (softBlock && newPressBlocked && !b.physHeld) {
                b.swallowed = true;
            }
            const bool held = down && !b.swallowed && (!newPressBlocked || (softBlock && b.physHeld));
            b.physHeld = held;
            physDownScratch_[i] = static_cast<std::uint8_t>((down ? 1u : 0u) | (held ? 2u : 0u));
            if (held && static_cast<std::uint32_t>(b.vk) != cfg.menuHotkey) {
                otherKeyHeld = true;
            }
        }
        const bool voicePausedByKey = isVoiceMode && otherKeyHeld;
        if (voicePausedByKey) {
            // Speech on the other key never counts: after it is let go, only new speech (after a
            // short delay, so the last word of that sentence is skipped) presses the voice key.
            vadPausedByKey_ = true;
            vadGate_.reset();
            vadSpeechOpen_ = false;
        } else if (vadPausedByKey_) {
            vadPausedByKey_ = false;
            vadResumeAt_ = now + kVadResumeDelay;
        }
        vadPausedUi_.store(isVoiceMode && (voicePausedByKey || now < vadResumeAt_ || hardBlock),
                           std::memory_order_release);
        const bool voiceSpeaking = isVoiceMode && vadSpeechOpen_ && !voicePausedByKey;
        const bool serverMutedNow = serverMuted_.load(std::memory_order_acquire);

        for (std::size_t keyIndex = 0; keyIndex < activationKeys_.size(); ++keyIndex) {
            auto& binding = activationKeys_[keyIndex];
            const bool physDown = (physDownScratch_[keyIndex] & 1u) != 0u;
            const bool physHeld = (physDownScratch_[keyIndex] & 2u) != 0u;
            if (static_cast<std::uint32_t>(binding.vk) == cfg.menuHotkey) {
                anyConflictNow = true;
                conflictVkNow  = binding.vk;
                if (!binding.conflictWarned) {
                    binding.conflictWarned = true;
                    SVPLUS_LOG_WRN_CAT(
                        "audio",
                        "Ignoring SvAddKey 0x%02X because it conflicts with the menu hotkey; rebind the menu key in Settings",
                        static_cast<unsigned>(binding.vk));
                }
                binding.toggleLatched = false;
                binding.rawDownLast   = false;
                binding.physDownLast  = physDown;
                if (!physDown && binding.muteLatched) {
                    binding.muteLatched = false;
                    latchClearedKeys.push_back(binding.vk);
                    transitions.push_back({binding.vk, false, "mute_latch_release"});
                } else if (binding.pressed) {
                    binding.pressed = false;
                    transitions.push_back({binding.vk, false, "menu_hotkey_conflict"});
                }
                continue;
            }
            binding.conflictWarned = false;
            // Speech holding this key; it presses the key only while the server does not mute us.
            const bool voiceHeld = voiceSpeaking && binding.vk == voiceKey;
            const bool voiceDown = voiceHeld && !serverMutedNow;

            if (binding.muteLatched) {
                binding.toggleLatched = false;
                binding.rawDownLast   = false;
                binding.physDownLast  = physDown;
                binding.voiceDownLast = voiceDown;
                if (serverMutedNow) {
                    binding.latchSawMute = true;
                }
                // A physical key keeps the latch until it is lifted. Voice detection lifts it when the
                // speech ends or, while the player keeps talking, as soon as that mute is over, so
                // speech right after an unmute transmits again at once.
                const bool muteOver = binding.latchSawMute && !serverMutedNow;
                if (!physDown && (!voiceHeld || muteOver)) {
                    binding.muteLatched = false;
                    binding.latchSawMute = false;
                    latchClearedKeys.push_back(binding.vk);
                    transitions.push_back({binding.vk, false, "mute_latch_release"});
                }
                continue;
            }

            const bool rawDown = micAvailable && (physHeld || (!hardBlock && voiceDown));
            const bool voiceChange = voiceDown != binding.voiceDownLast && physDown == binding.physDownLast;
            const bool wasToggleLatched = binding.toggleLatched;
            bool down = false;
            bool delayExpired = false;
            if (isToggleMode) {
                if (rawDown && !binding.rawDownLast) {
                    binding.toggleLatched = !binding.toggleLatched;
                }
                binding.rawDownLast = rawDown;
                if (!micAvailable || hardBlock) {
                    binding.toggleLatched = false;
                }
                down = binding.toggleLatched;
            } else {
                binding.toggleLatched = false;
                binding.rawDownLast   = rawDown;
                down = rawDown;
                // A key let go by hand keeps transmitting for releaseDelay, so the last syllable is not
                // cut; never after a pause/minimize or with the microphone gone.
                if (rawDown || hardBlock || !micAvailable) {
                    binding.releaseAt = {};
                } else if (binding.pressed) {
                    if (binding.releaseAt.time_since_epoch().count() == 0 && binding.physDownLast && !physDown &&
                        releaseDelay.count() > 0) {
                        binding.releaseAt = now + releaseDelay;
                    }
                    if (binding.releaseAt.time_since_epoch().count() != 0) {
                        if (now < binding.releaseAt) {
                            down = true;
                            delayedKeys.push_back(keyIndex);
                        } else {
                            binding.releaseAt = {};
                            delayExpired = true;
                        }
                    }
                }
            }

            if (down != binding.pressed) {
                const char* reason = nullptr;
                if (!cfg.microEnable) {
                    reason = "micro_disabled";
                } else if (!hasDeviceNow) {
                    reason = "no_mic_device";
                } else if (hardBlock) {
                    reason = (inputBlockReason && inputBlockReason[0] != '\0')
                        ? inputBlockReason
                        : "input_blocked";
                } else if (wasToggleLatched && !allowToggleMode && !down) {
                    reason = "toggle_disallowed_by_server";
                } else if (delayExpired) {
                    reason = "ptt_release_delay";
                } else if (voiceChange) {
                    reason = (!voiceDown && voicePausedByKey) ? "voice_detection_paused_by_held_key"
                                                              : "voice_detection";
                } else if (physDown == binding.physDownLast) {
                    reason = "unblocked_or_mic_restored";
                }
                if (down) {
                    anyNewPress = true;
                }
                binding.pressed = down;
                transitions.push_back({binding.vk, down, reason});
            }
            binding.physDownLast  = physDown;
            binding.voiceDownLast = voiceDown;
            if (binding.pressed) {
                anyKeyHeld = true;
                if (physHeld) {
                    anyPhysicalHeld = true;
                }
            }
        }
        // Another key pressed while one is in its release delay: that one goes now, so scripts that serve
        // one key at a time see the old key released before the new press.
        if (anyNewPress) {
            for (const std::size_t idx : delayedKeys) {
                auto& b = activationKeys_[idx];
                if (b.pressed && b.releaseAt.time_since_epoch().count() != 0) {
                    b.releaseAt = {};
                    b.pressed = false;
                    transitions.push_back({b.vk, false, "ptt_release_delay_cut"});
                }
            }
        }
    }

    hasKeyConflict_.store(anyConflictNow, std::memory_order_release);
    conflictingKey_.store(conflictVkNow, std::memory_order_release);
    keysHeldByVoiceOnly_ = anyKeyHeld && !anyPhysicalHeld;
    outAnyKeyHeld = anyKeyHeld;

    for (std::uint8_t vk : latchClearedKeys) {
        SVPLUS_LOG_INF_CAT(
            "audio",
            "Activation key 0x%02X mute latch cleared after physical release (ready for new press)",
            static_cast<unsigned>(vk));
    }

    // Releases first: a script that serves one key at a time must see the old key go before the
    // new one arrives (voice key let go as another key is pressed, or the reverse).
    std::stable_partition(transitions.begin(), transitions.end(),
                          [](const PendingTransitionLog& t) { return !t.pressed; });
    if (keyCb) {
        for (const auto& t : transitions) {
            recordKeyTransitionLog(t.vk, t.pressed, t.reason, now);
            keyCb(t.vk, t.pressed);
        }
    }
}

void CaptureEngine::tick(const CoreConfig& cfg,
                         bool inputBlocked,
                         const char* inputBlockReason,
                         bool allowToggleMode,
                         bool allowVoiceDetection) {
    const auto now = std::chrono::steady_clock::now();
    const IBassLibrary* bass = bass_;
    const BassApi* api = cachedBassApi_;
    const bool bassLoaded = (bass != nullptr && api != nullptr && bass->isLoaded());
    flushKeyTransitionBurst(now, false);

    // Apply server-configured Opus bitrate safely on the audio thread without recreating the encoder.
    const std::uint64_t pendingPacked = pendingBitratePacked_.load(std::memory_order_acquire);
    if (pendingPacked != appliedBitratePacked_) {
        const std::uint32_t targetBitrate = static_cast<std::uint32_t>(pendingPacked & 0xFFFFFFFFu);
        const bool fromServer = ((pendingPacked >> 32u) & 1u) != 0u;
        if (encoder_.setBitrate(static_cast<int>(targetBitrate))) {
            appliedBitratePacked_ = pendingPacked;
            const std::uint32_t prevBitrate = activeBitrate_.exchange(targetBitrate, std::memory_order_acq_rel);
            if (fromServer) {
                SVPLUS_LOG_INF_CAT("audio", "Opus voice bitrate applied: %u bps", targetBitrate);
            } else if (prevBitrate != targetBitrate) {
                SVPLUS_LOG_INF_CAT("audio", "Opus voice bitrate reset to %u bps", targetBitrate);
            }
        }
    }

    // Detect unplugged / stopped capture device or periodic hot-plug changes every 2s
    bool streamDead = false;
    if (recordHandle_ && bassLoaded && api->ChannelIsActive) {
        if (api->ChannelIsActive(recordHandle_) == BASS_ACTIVE_STOPPED) {
            streamDead = true;
        }
    }

    const bool periodicScanDue =
        lastDeviceScan_.time_since_epoch().count() == 0 ||
        (now - lastDeviceScan_) >= std::chrono::seconds(2);

    if (pendingRefresh_.exchange(false, std::memory_order_acq_rel) || periodicScanDue || streamDead) {
        lastDeviceScan_ = now;
        refreshDevicesOnAudioThread();

        // Check if currently open device vanished OR preferred device reappeared
        if (recordHandle_ && !activeDevicePresent_) {
            streamDead = true;
        } else if (hasDevice_.load(std::memory_order_acquire) && !cfg.microDevice.empty() &&
                   selectedDeviceName_ != cfg.microDevice) {
            std::lock_guard lock(mutex_);
            for (const auto& d : devices_) {
                if (d.name == cfg.microDevice) {
                    streamDead = true;
                    break;
                }
            }
        }
    }

    if (streamDead && recordHandle_) {
        if (!reconnectLogged_) {
            SVPLUS_LOG_WRN_CAT("audio", "Capture device interrupted or unplugged; attempting automatic recovery");
            reconnectLogged_ = true;
        }
        closeCaptureStream();
    }

    {
        std::string devName;
        bool doSelect = false;
        {
            std::lock_guard lock(pendingDeviceMutex_);
            if (hasPendingDeviceSelect_) {
                devName = std::move(pendingDeviceName_);
                hasPendingDeviceSelect_ = false;
                doSelect = true;
            }
        }
        if (doSelect) {
            stopMicMonitorOnAudioThread("device_changed");
            selectDeviceOnAudioThread(devName);
        } else if (!recordHandle_ && hasDevice_.load(std::memory_order_acquire) &&
                   (lastReconnectAttempt_.time_since_epoch().count() == 0 ||
                    (now - lastReconnectAttempt_) >= std::chrono::seconds(1))) {
            lastReconnectAttempt_ = now;
            if (selectDeviceOnAudioThread(cfg.microDevice)) {
                SVPLUS_LOG_INF_CAT("audio", "Capture device restored: '%s'", selectedDeviceName_.c_str());
            }
        }
    }

    const bool voiceMode = allowVoiceDetection && (cfg.talkMode == TalkMode::VoiceActivation);
    setVoiceActivationMode(voiceMode);
    if (voiceMode) {
        vadGate_.setSensitivity(cfg.voiceActivationSensitivity);
        vadGate_.setHoldMs(cfg.voiceActivationHoldMs);
        if (!cfg.microEnable || !hasDevice_.load(std::memory_order_acquire) || !recordHandle_) {
            vadGate_.reset();
            vadSpeechOpen_ = false;
        }
        vadOpenUi_.store(vadSpeechOpen_, std::memory_order_release);
    }

    bool anyKeyHeld = false;
    pollActivationKeys(cfg, inputBlocked, inputBlockReason, allowToggleMode, allowVoiceDetection, now, anyKeyHeld);
    EncodedFrameCallback frameCb;
    {
        std::lock_guard lock(mutex_);
        frameCb = onFrame_;
    }

    const bool hasDeviceNow = hasDevice_.load(std::memory_order_acquire);
    const bool monitorDesiredNow = micMonitorDesired_.load(std::memory_order_acquire);
    if (!cfg.microEnable || !hasDeviceNow || !recordHandle_) {
        if (micMonitorActive_ || monitorDesiredNow) {
            stopMicMonitorOnAudioThread(!cfg.microEnable ? "micro_disabled" : "no_mic_device");
        }
    } else if (monitorDesiredNow != micMonitorActive_) {
        if (monitorDesiredNow) {
            startMicMonitorOnAudioThread();
        } else {
            std::string stopReason;
            {
                std::lock_guard lk(monitorReasonMutex_);
                stopReason = monitorStopReason_;
            }
            stopMicMonitorOnAudioThread(stopReason.empty() ? "user" : stopReason.c_str());
        }
    }

    const bool shouldTransmit =
        cfg.microEnable &&
        hasDeviceNow &&
        !serverMuted_.load(std::memory_order_acquire) &&
        (anyKeyHeld || serverRecordActive_.load(std::memory_order_acquire));
    transmitting_.store(shouldTransmit, std::memory_order_release);

    if (shouldTransmit != beepTxState_) {
        beepTxState_ = shouldTransmit;
        if (shouldTransmit) {
            // No beeps for voice detection: one per sentence would be noise (and the microphone
            // could pick the beep up).
            const bool byVoice = keysHeldByVoiceOnly_ && !serverRecordActive_.load(std::memory_order_acquire);
            txBeeped_ = cfg.microBeep && !byVoice;
            if (txBeeped_) {
                playMicBeep(true, cfg);
            }
        } else {
            if (txBeeped_) {
                playMicBeep(false, cfg);
            }
            txBeeped_ = false;
        }
    }

    if (!recordHandle_ || !bassLoaded || !api->ChannelGetData) {
        inputLevel_.store(0.0f, std::memory_order_release);
        txRing_.clear();
        if (wasTransmitting_) {
            publishAndLogTxStop();
        }
        wasTransmitting_ = false;
        return;
    }

    const DWORD availBytes = api->ChannelGetData(recordHandle_, nullptr, BASS_DATA_AVAILABLE);
    if (availBytes == DWORD(-1)) {
        if (!reconnectLogged_) {
            const int err = api->ErrorGetCode ? api->ErrorGetCode() : BASS_ERROR_UNKNOWN;
            SVPLUS_LOG_WRN_CAT("audio", "BASS_ChannelGetData failed (err=%d: %s); resetting capture stream",
                               err, bassErrorName(err));
            reconnectLogged_ = true;
        }
        stopMicMonitorOnAudioThread("capture_stream_error");
        closeCaptureStream();
        inputLevel_.store(0.0f, std::memory_order_release);
        txRing_.clear();
        if (wasTransmitting_) {
            publishAndLogTxStop();
        }
        wasTransmitting_ = false;
        return;
    }
    if (shouldTransmit && !wasTransmitting_) {
        txStartedByVoice_ = keysHeldByVoiceOnly_ && !serverRecordActive_.load(std::memory_order_acquire);
        if (txStartedByVoice_) {
            moveVadPreRollToTx();
            vadSendHoldUntil_ = now + kVadSendHold;
        }
    }
    if (availBytes > 0) {
        const std::size_t availSamples = availBytes / sizeof(std::int16_t);
        captureScratch_.resize(availSamples);
        const DWORD readBytes = api->ChannelGetData(
            recordHandle_,
            captureScratch_.data(),
            static_cast<DWORD>(availSamples * sizeof(std::int16_t)));
        if (readBytes != DWORD(-1) && readBytes > 0) {
            const std::size_t readSamples = readBytes / sizeof(std::int16_t);
            const float gain = static_cast<float>(std::clamp(cfg.microGain, 0, kMaxMicroGain)) / 100.0f;

            BlockLevelStats blockStats{};
            vadGainDb_ = (gain > 0.0f) ? 20.0f * std::log10(gain) : -100.0f;
            processMicDsp(std::span<std::int16_t>(captureScratch_.data(), readSamples),
                          gain, cfg.microNoiseSuppress, &blockStats);
            if (vadModeActive_ && !shouldTransmit) {
                pushVadPreRoll(std::span<const std::int16_t>(captureScratch_.data(), readSamples));
            }
            if (shouldTransmit) {
                if (blockStats.prePeakAbs > curTxAccum_.prePeakAbs) {
                    curTxAccum_.prePeakAbs = blockStats.prePeakAbs;
                }
                if (blockStats.postPeakAbs > curTxAccum_.postPeakAbs) {
                    curTxAccum_.postPeakAbs = blockStats.postPeakAbs;
                }
                curTxAccum_.preSumSq  += blockStats.preSumSq;
                curTxAccum_.postSumSq += blockStats.postSumSq;
                curTxAccum_.samples   += blockStats.samples;
                txRing_.push(captureScratch_.data(), readSamples);
            }
            if (micMonitorActive_) {
                monitorRing_.push(captureScratch_.data(), readSamples);
            }
        }
    }

    if (micMonitorActive_ && monitorBassStream_ && api->StreamPutData) {
        const std::uint32_t curBitrate = activeBitrate_.load(std::memory_order_acquire);
        if (curBitrate != appliedMonitorBitrate_) {
            if (monitorEncoder_.setBitrate(static_cast<int>(curBitrate))) {
                appliedMonitorBitrate_ = curBitrate;
            }
        }
        const float monitorVolume = static_cast<float>(std::clamp(cfg.soundVolume, 0, 100)) / 100.0f;
        if (api->ChannelSetAttribute && std::fabs(monitorVolume - monitorAppliedVolume_) > 0.001f) {
            api->ChannelSetAttribute(monitorBassStream_, BASS_ATTRIB_VOL, monitorVolume);
            monitorAppliedVolume_ = monitorVolume;
        }
        while (monitorRing_.popFrame(encodeScratch_.data())) {
            const int encodedLen = monitorEncoder_.encode(encodeScratch_, opusOutBuf_);
            if (encodedLen > 0) {
                const int decodedSamples = monitorDecoder_.decode(
                    std::span<const std::uint8_t>(opusOutBuf_.data(), static_cast<std::size_t>(encodedLen)),
                    monitorDecodeBuf_,
                    false);
                if (decodedSamples > 0) {
                    const ScopedFlushDenormals noDenormals{};
                    const std::uint8_t wantFx = monitorVoiceFxDesired_.load(std::memory_order_acquire);
                    if (wantFx != monitorFxApplied_) {
                        monitorFx_.configure(wantFx);
                        if (monitorFxApplied_ == 0u) {
                            monitorFxNoise_.reset();
                        }
                        monitorFxApplied_ = wantFx;
                    }
                    const std::span<std::int16_t> monitorPcm(
                        monitorDecodeBuf_.data(), static_cast<std::size_t>(decodedSamples));
                    // Listeners clean a noisy voice (always with "Noise suppression on incoming voices",
                    // and before any effect); do the same so the monitor matches what they hear.
                    if (monitorFxApplied_ != 0u || cfg.soundNoiseSuppress) {
                        if (!monitorNoiseRunning_) {
                            monitorFxNoise_.reset();
                            monitorNoiseRunning_ = true;
                        }
                        monitorFxNoise_.process(monitorPcm);
                    } else {
                        monitorNoiseRunning_ = false;
                    }
                    if (monitorFxApplied_ != 0u) {
                        monitorFx_.process(monitorPcm);
                    }
                    // Same order as a remote voice: voice effect, then clarity filter + leveler.
                    processListenerVoiceDsp(monitorListenerDsp_, monitorPcm, cfg.soundFilter, cfg.soundBalancer);
                    if (cfg.soundLoudGuard) {
                        if (!monitorLoudGuardRunning_) {
                            monitorLoudGuard_.reset();
                            monitorLoudGuardRunning_ = true;
                        }
                        monitorLoudGuard_.process(monitorPcm);
                    } else {
                        monitorLoudGuardRunning_ = false;
                    }
                    const DWORD activeState =
                        api->ChannelIsActive ? api->ChannelIsActive(monitorBassStream_) : BASS_ACTIVE_PLAYING;
                    if (activeState == BASS_ACTIVE_STALLED) {
                        monitorNeedsPrime_ = true; // ran dry: rebuild the cushion before resuming
                    }
                    const float queuedMs = measureMonitorQueuedMs();
                    if (queuedMs > kMonitorMaxQueuedMs) {
                        // Capture and output clocks drift apart over time: drop a frame rather than
                        // letting the monitor delay grow.
                        continue;
                    }
                    if (monitorNeedsPrime_) {
                        static const std::array<std::int16_t, kMonitorPrimeSamples> kPrime{};
                        api->StreamPutData(monitorBassStream_, kPrime.data(),
                                           static_cast<DWORD>(kPrime.size() * sizeof(std::int16_t)));
                        monitorNeedsPrime_ = false;
                    }
                    api->StreamPutData(
                        monitorBassStream_,
                        monitorDecodeBuf_.data(),
                        static_cast<DWORD>(decodedSamples) * sizeof(std::int16_t));
                    if (api->ChannelPlay && activeState != BASS_ACTIVE_PLAYING) {
                        api->ChannelPlay(monitorBassStream_, FALSE);
                    }
                }
            }
        }
    }

    if (!shouldTransmit) {
        if (wasTransmitting_) {
            flushPaddedTail(frameCb);
            publishAndLogTxStop();
        } else {
            txRing_.clear();
        }
        wasTransmitting_ = false;
        txStartedByVoice_ = false;
        return;
    }

    if (!wasTransmitting_) {
        const char* modeName = "push";
        if (allowToggleMode && cfg.talkMode == TalkMode::Toggle) {
            modeName = "toggle";
        } else if (allowVoiceDetection && cfg.talkMode == TalkMode::VoiceActivation) {
            modeName = "voice";
        }
        SVPLUS_LOG_INF_CAT("audio", "Microphone transmission started (mode=%s, trigger=%s)",
                           modeName,
                           txStartedByVoice_ ? "voice" : (anyKeyHeld ? "key" : "server_record"));
    }
    wasTransmitting_ = true;
    if (!frameCb) {
        txRing_.clear();
        return;
    }
    if (txStartedByVoice_ && now < vadSendHoldUntil_) {
        // Voice detection pressed the key just now: hold the audio (pre-roll included) until the
        // server script had time to attach the speaker, so the first words are not dropped.
        return;
    }

    while (txRing_.popFrame(encodeScratch_.data())) {
        const int encodedLen = encoder_.encode(encodeScratch_, opusOutBuf_);
        if (encodedLen > 0) {
            ++curTxAccum_.frames;
            frameCb(std::span<const std::uint8_t>(opusOutBuf_.data(), static_cast<std::size_t>(encodedLen)),
                    sequenceCounter_++);
        } else {
            ++curTxAccum_.encErrors;
        }
    }
}

} // namespace svplus::client::audio
