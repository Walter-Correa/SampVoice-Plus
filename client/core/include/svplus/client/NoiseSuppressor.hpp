#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace svplus::client::audio {

/// RNNoise speech denoiser for 48 kHz mono 16-bit PCM (10 ms frames). RNNoise itself delays the
/// audio by one frame (10 ms); process() adds one more buffered frame for arbitrary block sizes
/// (20 ms total), while processFrames() works in place on whole frames (10 ms total).
/// Used on the microphone ("Noise suppression") and, on the listener side, on voices that get a
/// voice effect, so the effect does not amplify the speaker's background noise.
class NoiseSuppressor {
public:
    static constexpr std::size_t kFrameSamples = 480u;

    /// Called for every 10 ms frame the model runs on, with RNNoise's speech probability (0 .. 1)
    /// and the frame's input RMS in dBFS (-100 on silence). Audio thread only.
    using FrameObserver = void (*)(void* ctx, float speechProbability, float inputRmsDb) noexcept;
    void setFrameObserver(FrameObserver observer, void* ctx) noexcept {
        observer_    = observer;
        observerCtx_ = ctx;
    }

    NoiseSuppressor() = default;
    ~NoiseSuppressor();
    NoiseSuppressor(const NoiseSuppressor&) = delete;
    NoiseSuppressor& operator=(const NoiseSuppressor&) = delete;

    /// Creates the model on first use. Returns false (and stays a no-op) if RNNoise is unavailable.
    /// outCreated / outFailedNow report the transition so callers can log it once.
    [[nodiscard]] bool ensureModel(bool* outCreated = nullptr, bool* outFailedNow = nullptr) noexcept;

    /// Denoises pcm of any length in place (20 ms total delay). No-op until ensureModel() succeeds.
    void process(std::span<std::int16_t> pcm) noexcept;

    /// Denoises whole 10 ms frames in place (10 ms total delay). Meant for streams whose blocks are
    /// always a multiple of kFrameSamples (decoded voice frames); the first block that is not
    /// switches this instance to process() until reset(), so the delay never changes back and forth.
    void processFrames(std::span<std::int16_t> pcm) noexcept;

    /// Runs the model on pcm of any length without changing it: frame observer only (voice detection
    /// while "Noise suppression" is off).
    void analyze(std::span<const std::int16_t> pcm) noexcept;

    /// Clears the model state and the buffered frame, keeping the model allocated.
    void reset() noexcept;
    /// Frees the model; the next ensureModel() creates a fresh one.
    void destroy() noexcept;

    /// True once process() ran since the last reset()/destroy().
    [[nodiscard]] bool active() const noexcept { return active_; }

private:
    void runFrame() noexcept;

    void*                              state_{nullptr}; // DenoiseState*
    FrameObserver                      observer_{nullptr};
    void*                              observerCtx_{nullptr};
    std::array<float, kFrameSamples>   in_{};
    std::array<float, kFrameSamples>   out_{};
    std::size_t                        pos_{0};
    bool                               active_{false};
    bool                               failed_{false};
    bool                               buffered_{false}; // processFrames() fell back to process()
};

/// Listener-side cleaner for voices that get a voice effect. It tracks the voice's noise floor
/// (quietest 10 ms frames over the last 3 s) and runs RNNoise only while the incoming audio
/// carries real background noise (older clients, Plus clients with suppression off). Audio that
/// already arrives clean (Plus clients with "Noise suppression" on, or a quiet room) is passed
/// through without a second pass and without the CPU cost. The output is always delayed by one
/// frame (10 ms), and switching between the two paths crossfades over 30 ms.
class AdaptiveVoiceDenoiser {
public:
    static constexpr std::size_t kFrameSamples = NoiseSuppressor::kFrameSamples;
    static constexpr float kEngageFloorDb  = -58.0f; // floor of the last 500 ms above this: denoise
    static constexpr float kReleaseFloorDb = -64.0f; // floor of the last 3 s below this: pass through
    static constexpr float kSilentFrameDb  = -90.0f; // digital silence: says nothing about noise
    static constexpr std::size_t kMinKnownFrames = 50; // 500 ms of non-silent audio before passing through
    static constexpr std::size_t kOnsetFrames    = 10; // first 100 ms (first voice packet) left out of the floor
    static constexpr std::size_t kNoiseFrames    = 50; // background noise kept for the next utterance (500 ms)
    static constexpr std::size_t kMinWarmFrames  = 20; // at least 200 ms of it to warm a fresh model
    static constexpr float       kNoiseMarginDb  = 4.0f; // a frame within this of the floor is background noise

    /// Processes pcm in place. Blocks must be whole frames (decoded voice frames are); the first
    /// block that is not makes this instance pass audio through untouched until reset().
    void process(std::span<std::int16_t> pcm) noexcept;
    void reset() noexcept;
    /// Starts a new utterance of the same speaker. A fresh RNNoise model needs about 2 s of a voice
    /// before it removes the noise well, and the model left by the previous utterance is tuned to
    /// speech (worse still), so the model restarts and is first warmed with up to 500 ms of this
    /// speaker's background noise saved from earlier utterances (between words): the noise is gone
    /// from the first packet. The noise floor verdict carries over; nothing of the previous audio plays.
    void beginUtterance() noexcept;

    [[nodiscard]] bool  denoising() const noexcept { return engaged_; }
    [[nodiscard]] float noiseFloorDb() const noexcept { return floorDb_; }
    /// Frames that went through RNNoise since reset() (diagnostics and tests).
    [[nodiscard]] std::uint64_t denoisedFrames() const noexcept { return denoisedFrames_; }
    [[nodiscard]] std::uint64_t totalFrames() const noexcept { return totalFrames_; }

private:
    static constexpr std::size_t kFramesPerBlock = 10;  // 100 ms
    static constexpr std::size_t kBlocks         = 30;  // 3 s window
    static constexpr std::size_t kShortBlocks    = 5;   // 500 ms window
    static constexpr float       kSilenceDb      = -100.0f;
    static constexpr float       kNoData         = 1000.0f; // block with silent frames only

    void processFrame(std::int16_t* frame) noexcept;
    void updateNoiseFloor(float frameDb) noexcept;

    NoiseSuppressor                         ns_{};
    std::array<std::int16_t, kFrameSamples> prevIn_{};  // dry path, delayed one frame like RNNoise
    std::array<std::int16_t, kFrameSamples> wet_{};
    std::array<float, kBlocks>              blockMinDb_{};
    std::size_t                             blockIdx_{0};
    std::size_t                             framesInBlock_{0};
    std::size_t                             blocksFilled_{0};
    std::size_t                             knownFrames_{0};
    float                                   floorDb_{0.0f};
    float                                   shortFloorDb_{kNoData};
    float                                   mix_{1.0f};     // 0 = dry, 1 = denoised
    bool                                    engaged_{true}; // start denoising until the floor is known
    bool                                    nsRunning_{false};
    bool                                    passThrough_{false};
    std::uint64_t                           denoisedFrames_{0};
    std::uint64_t                           totalFrames_{0};
    std::array<std::int16_t, kNoiseFrames * kFrameSamples> noiseRing_{}; // saved background noise frames
    std::size_t                             noiseWrite_{0};
    std::size_t                             noiseCount_{0};
};

/// "Voice detection" talk mode: opens on speech and holds through short pauses. Fed with one
/// RNNoise speech probability and level per 10 ms frame. A frame counts as speech when the
/// probability and the level both pass the thresholds set by the sensitivity.
class VoiceActivityGate {
public:
    static constexpr int kOpenFrames     = 2;  // consecutive speech frames (20 ms) to open
    // 3 s without speech before closing, so a pause to think or breathe does not release the key
    // (600 ms until 1.7.0 cut players off mid-sentence).
    static constexpr int kHangoverFrames = 300;

    /// 0 .. 100 (higher = reacts to quieter and less certain speech).
    void setSensitivity(int sensitivity) noexcept;
    /// Level (dBFS, microphone gain included) a frame needs to count as speech at this sensitivity.
    [[nodiscard]] static float levelThresholdForSensitivity(int sensitivity) noexcept {
        const float t = static_cast<float>(sensitivity < 0 ? 0 : (sensitivity > 100 ? 100 : sensitivity)) / 100.0f;
        return -30.0f - 30.0f * t;
    }
    /// How long the gate stays open after the last speech frame (1000 .. 5000 ms, default 3000).
    void setHoldMs(int holdMs) noexcept;
    [[nodiscard]] int holdFrames() const noexcept { return hangoverFrames_; }
    [[nodiscard]] float probabilityThreshold() const noexcept { return probThreshold_; }
    [[nodiscard]] float levelThresholdDb() const noexcept { return levelGateDb_; }

    /// Returns open() after the frame.
    bool onFrame(float speechProbability, float levelDb) noexcept;
    [[nodiscard]] bool open() const noexcept { return open_; }
    void reset() noexcept;

private:
    float probThreshold_{0.625f};
    float levelGateDb_{-45.0f};
    int   sensitivity_{50};
    int   speechRun_{0};
    int   hangover_{0};
    int   hangoverFrames_{kHangoverFrames};
    bool  open_{false};
};

} // namespace svplus::client::audio
