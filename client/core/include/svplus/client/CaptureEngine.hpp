#pragma once

#include "svplus/client/CoreConfig.hpp"
#include "svplus/client/NoiseSuppressor.hpp"
#include "svplus/client/Platform.hpp"
#include "svplus/client/VoiceCodec.hpp"
#include "svplus/client/VoiceEffects.hpp"
#include "svplus/common/Protocol.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace svplus::client::audio {

struct CaptureDeviceInfo {
    int         deviceIndex{0};
    std::string name{};
    bool        isDefault{false};
};

class CaptureEngine {
public:
    using EncodedFrameCallback = std::function<void(std::span<const std::uint8_t> opusPacket, std::uint32_t seq)>;
    using KeyStateCallback     = std::function<void(std::uint8_t keyId, bool pressed)>;

    static CaptureEngine& instance() noexcept;

    // The PC settings menu is open: keyboard voice keys and voice detection work as usual; only new
    // presses of mouse-button keys are ignored (they are clicks in the menu).
    static constexpr const char* kBlockReasonSettingsMenu = "menu_open";
    // Typing in a field of the settings menu or choosing a hotkey there: like chat, new presses are
    // ignored (held keys, toggle latches and voice detection go on).
    static constexpr const char* kBlockReasonMenuTyping = "menu_typing";
    // Chat or a dialog open: new physical presses are typing and ignored; held keys, toggle latches
    // and voice detection go on (the player is still in the game).
    static constexpr const char* kBlockReasonTextInput = "samp_input";

    void setPlatform(const IBassLibrary* bass, const IKeyInput* keyInput) noexcept {
        bass_          = bass;
        cachedBassApi_ = bass ? &bass->api() : nullptr;
        keyInput_      = keyInput;
    }

    /// Must be called on the dedicated audio thread.
    [[nodiscard]] bool initialize(const CoreConfig& cfg);
    /// Must be called on the dedicated audio thread during teardown.
    void shutdown() noexcept;

    void setCallbacks(EncodedFrameCallback onFrame, KeyStateCallback onKeyState);

    void addActivationKey(std::uint8_t vkCode);
    void removeActivationKey(std::uint8_t vkCode);
    void clearActivationKeys();

    void setServerRecordActive(bool active) noexcept;
    void setServerMuted(bool muted) noexcept;
    void latchPressedKeysForMute() noexcept;
    void clearToggleLatches() noexcept;
    void requestBitrate(std::uint32_t rawBitrate, bool fromServer = true) noexcept;

    /// Thread-safe UI requests executed on the dedicated audio thread in tick().
    void requestRefreshDevices() noexcept;
    void requestSelectDevice(std::string_view name);

    /// Controls local microphone loopback self-monitor. Safe to call from UI thread.
    void setMicMonitorEnabled(bool enabled, const char* reason = "user");
    [[nodiscard]] bool isMicMonitorEnabled() const noexcept {
        return micMonitorDesired_.load(std::memory_order_acquire);
    }
    /// Thread-safe. Player voice effect applied to the loopback monitor (the effect others hear).
    void setMonitorVoiceEffect(std::uint8_t effect) noexcept {
        monitorVoiceFxDesired_.store(protocol::IsValidVoiceEffect(effect) ? effect : std::uint8_t{0},
                                     std::memory_order_release);
    }
    [[nodiscard]] std::uint8_t monitorVoiceEffect() const noexcept {
        return monitorVoiceFxDesired_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::vector<CaptureDeviceInfo> devicesSnapshot() const;

    /// Executed periodically on the dedicated audio thread. The server decides per player which talk
    /// modes besides push-to-talk work (VoiceClient::isAllowToggleMode / isAllowVoiceDetection); a
    /// mode it does not allow falls back to push-to-talk without touching the saved choice.
    void tick(const CoreConfig& cfg,
              bool inputBlocked,
              const char* inputBlockReason = nullptr,
              bool allowToggleMode = true,
              bool allowVoiceDetection = false);

    /// Evaluates activation key state transitions using an explicit key-state probe.
    void evaluateActivationKeys(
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
    );

    [[nodiscard]] bool          hasMicrophone() const noexcept { return hasDevice_.load(std::memory_order_acquire); }
    [[nodiscard]] bool          isTransmitting() const noexcept { return transmitting_.load(std::memory_order_acquire); }
    [[nodiscard]] bool          isServerMuted() const noexcept { return serverMuted_.load(std::memory_order_acquire); }
    [[nodiscard]] bool          hasKeyConflict() const noexcept { return hasKeyConflict_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint8_t  conflictingKey() const noexcept { return conflictingKey_.load(std::memory_order_acquire); }
    [[nodiscard]] bool          hasActivationKey(std::uint8_t vkCode) const noexcept;
    [[nodiscard]] std::uint64_t keysGeneration() const noexcept { return keysGeneration_.load(std::memory_order_acquire); }
    [[nodiscard]] std::vector<std::uint8_t> registeredKeysSnapshot(std::uint64_t* outGeneration = nullptr) const;
    struct KeyStateSnapshotEntry {
        std::uint8_t vk{0};
        bool         active{false};
    };
    [[nodiscard]] std::vector<KeyStateSnapshotEntry> registeredKeyStatesSnapshot(
        std::uint64_t* outGeneration = nullptr) const;
    struct TxUtteranceStats {
        std::uint64_t frames{0};
        std::uint64_t encErrors{0};
        float         prePeakDb{-std::numeric_limits<float>::infinity()};
        float         preRmsDb{-std::numeric_limits<float>::infinity()};
        float         postPeakDb{-std::numeric_limits<float>::infinity()};
        float         postRmsDb{-std::numeric_limits<float>::infinity()};
        std::uint64_t txCount{0};
    };
    [[nodiscard]] TxUtteranceStats lastTxStatsSnapshot() const noexcept;
    [[nodiscard]] float         currentInputLevel() const noexcept { return inputLevel_.load(std::memory_order_acquire); }
    /// "Voice detection" talk mode (PC): true while speech holds the activation key.
    [[nodiscard]] bool          voiceDetected() const noexcept { return vadOpenUi_.load(std::memory_order_acquire); }
    /// Voice detection paused: a voice key is held by hand (or was just let go), or the game is
    /// paused or minimized.
    [[nodiscard]] bool          voiceDetectionPaused() const noexcept { return vadPausedUi_.load(std::memory_order_acquire); }
    /// Activation key "Voice detection" holds down (0 while the mode is off or no key is registered).
    [[nodiscard]] std::uint8_t  voiceActivationKeyInUse() const noexcept { return vadKeyInUse_.load(std::memory_order_acquire); }
    /// Voice detection calibration (voice detection mode only): 3 s of silence, then 4 s of normal
    /// speech; the result is a sensitivity for the caller to apply. Speech never presses the key meanwhile.
    enum VadCalibrationPhase : int { kVadCalIdle = 0, kVadCalSilence = 1, kVadCalSpeech = 2, kVadCalDone = 3, kVadCalNoVoice = 4 };
    void startVadCalibration() noexcept { vadCalRequest_.store(1, std::memory_order_release); }
    void cancelVadCalibration() noexcept { vadCalRequest_.store(2, std::memory_order_release); }
    /// Back to idle after the caller showed the result (only from done / no voice).
    void acknowledgeVadCalibration() noexcept {
        int done = kVadCalDone;
        if (!vadCalPhase_.compare_exchange_strong(done, kVadCalIdle, std::memory_order_acq_rel)) {
            int failed = kVadCalNoVoice;
            (void)vadCalPhase_.compare_exchange_strong(failed, kVadCalIdle, std::memory_order_acq_rel);
        }
    }
    [[nodiscard]] int vadCalibrationPhase() const noexcept { return vadCalPhase_.load(std::memory_order_acquire); }
    [[nodiscard]] int vadCalibrationSecondsLeft() const noexcept {
        return (vadCalFramesLeft_.load(std::memory_order_acquire) + 99) / 100;
    }
    [[nodiscard]] int vadCalibrationResult() const noexcept { return vadCalResult_.load(std::memory_order_acquire); }
    /// Sensitivity for the room and voice levels measured by the calibration (-1 when no speech was heard).
    [[nodiscard]] static int computeVadCalibration(std::vector<float> noiseLevels, std::vector<float> noiseProbs,
                                                   const std::vector<float>& speechLevels,
                                                   const std::vector<float>& speechProbs) noexcept;
    [[nodiscard]] std::uint32_t activeBitrate() const noexcept { return activeBitrate_.load(std::memory_order_acquire); }

private:
    CaptureEngine() = default;
    ~CaptureEngine() = default;
    CaptureEngine(const CaptureEngine&) = delete;
    CaptureEngine& operator=(const CaptureEngine&) = delete;

    static constexpr std::size_t kFrameSamples = protocol::kLegacyFrameSamples; // Fixed 100ms (4800 samples)
    static constexpr std::size_t kRingCapacity = kFrameSamples * 6u;
    // "Voice detection": audio kept from just before speech is detected, and how long it waits
    // after the virtual key press so the server script can attach the speaker before audio arrives.
    static constexpr std::size_t kVadPreRollSamples = (protocol::kFrequency / 1000u) * 150u;
    static constexpr auto        kVadSendHold       = std::chrono::milliseconds(150);
    static constexpr auto        kVadResumeDelay    = std::chrono::milliseconds(500); // after a held voice key is let go
    // "Listen to my microphone": silence queued ahead of the first frame (and after a stall), and
    // the most audio allowed to wait in BASS before frames are dropped.
    static constexpr std::size_t kMonitorPrimeSamples = (protocol::kFrequency / 1000u) * 40u;
    static constexpr float       kMonitorMaxQueuedMs  = 450.0f;
    static constexpr std::size_t kMinTailSamples = 480u; // 10ms minimum speech tail to pad on key release

    struct PcmRingBuffer {
        std::array<std::int16_t, kRingCapacity> buf{};
        std::size_t head{0};
        std::size_t tail{0};
        std::size_t count{0};

        void clear() noexcept;
        void push(const std::int16_t* samples, std::size_t n) noexcept;
        bool popFrame(std::int16_t* outFrame) noexcept;
    };

    struct BlockLevelStats {
        std::uint16_t prePeakAbs{0};
        std::uint16_t postPeakAbs{0};
        double        preSumSq{0.0};
        double        postSumSq{0.0};
        std::uint64_t samples{0};
    };
    struct ActiveTxAccum {
        std::uint16_t prePeakAbs{0};
        std::uint16_t postPeakAbs{0};
        double        preSumSq{0.0};
        double        postSumSq{0.0};
        std::uint64_t samples{0};
        std::uint64_t frames{0};
        std::uint64_t encErrors{0};
        void reset() noexcept { *this = ActiveTxAccum{}; }
    };

    void refreshDevicesOnAudioThread();
    bool selectDeviceOnAudioThread(std::string_view name);
    bool openCaptureStream(int deviceIndex, std::string_view deviceName = {});
    void closeCaptureStream() noexcept;
    void processMicDsp(std::span<std::int16_t> pcm,
                       float gain,
                       bool suppressNoise,
                       BlockLevelStats* outStats = nullptr) noexcept;
    void runNoiseSuppressor(std::span<std::int16_t> pcm) noexcept;
    static void onVadFrame(void* ctx, float speechProbability, float inputRmsDb) noexcept;
    void setVoiceActivationMode(bool active) noexcept;
    void pushVadPreRoll(std::span<const std::int16_t> pcm) noexcept;
    void moveVadPreRollToTx() noexcept;
    void playMicBeep(bool on, const CoreConfig& cfg) noexcept;
    [[nodiscard]] float measureMonitorQueuedMs() const noexcept;
    void freeBeepStream() noexcept;
    void resetNoiseSuppressor() noexcept;
    void destroyNoiseSuppressor() noexcept;
    void publishAndLogTxStop() noexcept;

    void startMicMonitorOnAudioThread();
    void stopMicMonitorOnAudioThread(const char* reason) noexcept;

    void flushPaddedTail(const EncodedFrameCallback& frameCb);

    mutable std::mutex mutex_{};
    std::vector<CaptureDeviceInfo> devices_{};
    int     selectedDeviceIndex_{-1};
    std::string selectedDeviceName_{};
    bool    activeDevicePresent_{false};
    HRECORD recordHandle_{0};
    std::chrono::steady_clock::time_point lastDeviceScan_{};
    std::chrono::steady_clock::time_point lastReconnectAttempt_{};
    bool    reconnectLogged_{false};
    int     lastBassError_{0};
    std::string lastFailedDeviceName_{};
    int     consecutiveOpenFailures_{0};
    bool    openFailureErrLogged_{false};

    std::atomic<bool> pendingRefresh_{false};
    std::mutex        pendingDeviceMutex_{};
    bool              hasPendingDeviceSelect_{false};
    std::string       pendingDeviceName_{};

    VoiceEncoder  encoder_{};
    std::uint32_t sequenceCounter_{0};

    struct KeyBinding {
        std::uint8_t vk{0};
        bool         pressed{false};
        bool         rawDownLast{false};
        bool         physDownLast{false};
        bool         toggleLatched{false};
        bool         conflictWarned{false};
        bool         muteLatched{false};
        bool         latchSawMute{false}; // the mute that latched this key has started (ends the latch for voice)
        bool         voiceDownLast{false};
        bool         physHeld{false}; // press by hand counted; survives chat/dialogs/F11 until let go
        bool         swallowed{false}; // went down while typing (soft block): counts after it is let go
        std::chrono::steady_clock::time_point releaseAt{}; // push-to-talk release delay running until then
    };
    std::vector<KeyBinding> activationKeys_{};
    std::vector<std::uint8_t> physDownScratch_{}; // per activationKeys_ entry: bit 0 down, bit 1 counted

    void pollActivationKeys(
        const CoreConfig& cfg,
        bool inputBlocked,
        const char* inputBlockReason,
        bool allowToggleMode,
        bool allowVoiceDetection,
        std::chrono::steady_clock::time_point now,
        bool& outAnyKeyHeld
    );

    void recordKeyTransitionLog(std::uint8_t vk,
                                bool pressed,
                                const char* reason,
                                std::chrono::steady_clock::time_point now);
    void flushKeyTransitionBurst(std::chrono::steady_clock::time_point now, bool force);

    std::deque<std::chrono::steady_clock::time_point> keyTransitionTimes_{};
    bool        keyBurstCoalescing_{false};
    std::size_t coalescedKeyTransitions_{0};
    std::string coalescedKeySummary_{};
    std::chrono::steady_clock::time_point lastKeyBurstLog_{};

    PcmRingBuffer                                         txRing_{};
    PcmRingBuffer                                         monitorRing_{};
    std::array<std::int16_t, kFrameSamples>               encodeScratch_{};
    std::array<std::int16_t, kFrameSamples>               monitorDecodeBuf_{};
    std::vector<std::int16_t>                             captureScratch_{};
    std::vector<std::uint8_t>                             opusOutBuf_{};
    bool                                                  wasTransmitting_{false};

    VoiceEncoder  monitorEncoder_{};
    VoiceDecoder  monitorDecoder_{};
    HSTREAM       monitorBassStream_{0};
    std::uint32_t appliedMonitorBitrate_{protocol::kDefaultBitrate};
    std::atomic<bool> micMonitorDesired_{false};
    std::mutex        monitorReasonMutex_{};
    std::string       monitorStopReason_{};
    bool              micMonitorActive_{false};
    std::atomic<std::uint8_t> monitorVoiceFxDesired_{0};
    VoiceFxProcessor  monitorFx_{};
    std::uint8_t      monitorFxApplied_{0};
    AdaptiveVoiceDenoiser monitorFxNoise_{}; // same noise cleanup listeners run before an effect
    // The monitor goes through the same listener chain as other players' voices
    // (clarity filter, audio leveler, master volume) so it sounds as loud as they do.
    ListenerVoiceDspState monitorListenerDsp_{};
    float                 monitorAppliedVolume_{-1.0f};
    LoudVoiceGuard        monitorLoudGuard_{};
    bool                  monitorLoudGuardRunning_{false};
    bool                  monitorNoiseRunning_{false};
    // The monitor receives 100 ms frames; a little silence ahead of the first one (and after a
    // stall) keeps BASS from running dry between frames, which would be heard as small clicks.
    bool                  monitorNeedsPrime_{true};

    // "Voice detection" talk mode (audio thread). RNNoise reports a speech probability per 10 ms
    // frame: from micNoise_ when "Noise suppression" is on, else from vadNoise_ (analysis only).
    NoiseSuppressor   vadNoise_{};
    VoiceActivityGate vadGate_{};
    bool              vadModeActive_{false};
    bool              vadSpeechOpen_{false};
    // While another voice key is held the gate ignores speech, and for kVadResumeDelay after it is
    // let go, so the end of that sentence never opens the voice key.
    bool                                  vadPausedByKey_{false};
    std::chrono::steady_clock::time_point vadResumeAt_{};
    float             vadGainDb_{0.0f};
    std::array<std::int16_t, kVadPreRollSamples> vadPreRoll_{};
    std::size_t       vadPreRollPos_{0};
    std::size_t       vadPreRollCount_{0};
    bool              keysHeldByVoiceOnly_{false};
    bool              txStartedByVoice_{false};
    std::chrono::steady_clock::time_point vadSendHoldUntil_{};
    std::atomic<bool>         vadOpenUi_{false};
    std::atomic<bool>         vadPausedUi_{false};
    std::atomic<std::uint8_t> vadKeyInUse_{0};
    static constexpr int kVadCalSilenceFrames = 300; // 10 ms frames: 3 s
    static constexpr int kVadCalSkipFrames    = 30;  // the click that started it
    static constexpr int kVadCalSpeechFrames  = 400; // 4 s, time to start talking included
    std::atomic<int>  vadCalRequest_{0};             // 1 start, 2 cancel (UI -> audio thread)
    std::atomic<int>  vadCalPhase_{kVadCalIdle};
    std::atomic<int>  vadCalFramesLeft_{0};
    std::atomic<int>  vadCalResult_{-1};
    int               vadCalFrame_{0};               // audio thread only, like the buffers below
    std::vector<float> vadCalNoiseLevels_{};
    std::vector<float> vadCalNoiseProbs_{};
    std::vector<float> vadCalSpeechLevels_{};
    std::vector<float> vadCalSpeechProbs_{};
    bool processVadCalibrationFrame(float speechProbability, float levelDb) noexcept;

    // Local microphone beep ("Beep when the microphone opens and closes")
    HSTREAM beepBassStream_{0};
    bool    beepFailed_{false};
    bool    beepTxState_{false};
    bool    txBeeped_{false};

    // Persistent high-pass & limiter state
    float hpPrevX_{0.0f};
    float hpPrevY_{0.0f};
    float limiterEnv_{0.0f};

    // RNNoise noise suppression (10 ms frames at 48 kHz, 20 ms latency for arbitrary capture blocks)
    NoiseSuppressor micNoise_{};

    ActiveTxAccum      curTxAccum_{};
    mutable std::mutex txStatsMutex_{};
    TxUtteranceStats   lastTxStats_{};

    std::atomic<bool>          hasDevice_{false};
    std::atomic<bool>          transmitting_{false};
    std::atomic<bool>          serverRecordActive_{false};
    std::atomic<bool>          serverMuted_{false};
    std::atomic<bool>          hasKeyConflict_{false};
    std::atomic<std::uint8_t>  conflictingKey_{0};
    std::atomic<std::uint64_t> keysGeneration_{1};
    std::atomic<float>         inputLevel_{0.0f};
    std::atomic<std::uint64_t> pendingBitratePacked_{static_cast<std::uint64_t>(protocol::kDefaultBitrate)};
    std::uint64_t              appliedBitratePacked_{static_cast<std::uint64_t>(protocol::kDefaultBitrate)};
    std::atomic<std::uint32_t> activeBitrate_{protocol::kDefaultBitrate};

    EncodedFrameCallback onFrame_{};
    KeyStateCallback     onKeyState_{};

    const IBassLibrary*   bass_{nullptr};
    const audio::BassApi* cachedBassApi_{nullptr};
    const IKeyInput*      keyInput_{nullptr};
};

} // namespace svplus::client::audio
