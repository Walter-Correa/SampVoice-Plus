#pragma once

#include "svplus/common/Protocol.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace svplus::client::audio {

/// Voice effect preset metadata, shared by player and stream effects (index == protocol::VoiceEffectId).
struct VoiceFxPresetInfo {
    std::uint8_t id;
    const char*  key;         // Stable lowercase key (config files, logs)
    const char*  englishName; // Display name for SDK hosts without their own localization
};

[[nodiscard]] std::span<const VoiceFxPresetInfo> voiceFxPresets() noexcept;
[[nodiscard]] const char*  voiceFxKey(std::uint8_t id) noexcept;
[[nodiscard]] const char*  voiceFxEnglishName(std::uint8_t id) noexcept;
/// Returns protocol::VoiceEffectId for `key`, or 0 (none) when unknown.
[[nodiscard]] std::uint8_t voiceFxFromKey(std::string_view key) noexcept;

/// Self-contained voice effect DSP (pitch shift, ring modulation, EQ, saturation,
/// modulated delay, echo, reverb). Runs on decoded 48 kHz mono PCM on the audio thread,
/// identical on PC and Android, independent of the game's BASS build.
class VoiceFxProcessor {
public:
    VoiceFxProcessor() = default;

    /// Selects a preset and clears all DSP state (allocates only the delay lines it needs).
    void configure(std::uint8_t presetId);
    [[nodiscard]] std::uint8_t preset() const noexcept { return preset_; }
    void reset() noexcept;

    /// Processes `pcm` in place. A no-op for preset 0 (none).
    void process(std::span<std::int16_t> pcm) noexcept;

    struct EqStage {
        enum class Kind : std::uint8_t { None = 0, LowPass, HighPass, Peak };
        Kind  kind{Kind::None};
        float freq{1000.0f};
        float q{0.707f};
        float gainDb{0.0f};
    };

    struct PresetDef {
        float pitchSemitones{0.0f};
        float pitchMix{1.0f};
        float ringHz{0.0f};
        float ringMix{0.0f};
        std::array<EqStage, 4> eq{};
        float drive{0.0f};
        float driveMix{0.0f};
        float modDelayMs{0.0f};
        float modDepthMs{0.0f};
        float modRateHz{0.0f};
        float modFeedback{0.0f};
        float modMix{0.0f};
        float echoMs{0.0f};
        float echoFeedback{0.0f};
        float echoMix{0.0f};
        float reverbRoom{0.0f};
        float reverbDamp{0.0f};
        float reverbMix{0.0f};
        float outGain{1.0f};
    };

    [[nodiscard]] static const PresetDef* presetDef(std::uint8_t presetId) noexcept;

private:
    struct Biquad {
        float b0{1.0f}, b1{0.0f}, b2{0.0f}, a1{0.0f}, a2{0.0f};
        float z1{0.0f}, z2{0.0f};
        void setup(const EqStage& stage, float sampleRate) noexcept;
        [[nodiscard]] float process(float x) noexcept {
            const float y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            return y;
        }
    };

    struct DelayLine {
        std::vector<float> buf{};
        std::uint32_t mask{0};
        std::uint32_t pos{0};
        void allocate(std::size_t minSamples);
        void clear() noexcept;
        void write(float x) noexcept { buf[pos & mask] = x; ++pos; }
        /// Sample written `delay` samples before the last write (delay >= 1).
        [[nodiscard]] float tap(std::uint32_t delay) const noexcept { return buf[(pos - delay) & mask]; }
        [[nodiscard]] float tapFrac(float delay) const noexcept;
    };

    struct Comb {
        DelayLine line{};
        std::uint32_t length{1};
        float store{0.0f};
    };
    struct Allpass {
        DelayLine line{};
        std::uint32_t length{1};
    };

    [[nodiscard]] float pitchShift(float x) noexcept;
    [[nodiscard]] float reverb(float x) noexcept;

    std::uint8_t     preset_{0};
    const PresetDef* def_{nullptr};

    // Pitch shifter (dual-tap granular delay with triangular crossfade)
    DelayLine pitchLine_{};
    float     pitchPhase_{0.0f};
    float     pitchStep_{0.0f};
    float     pitchWindow_{2048.0f};
    bool      pitchActive_{false};

    // Ring modulator
    float ringPhase_{0.0f};
    float ringInc_{0.0f};

    std::array<Biquad, 4> eq_{};
    std::size_t           eqCount_{0};

    float driveNorm_{1.0f};

    // Chorus / flanger
    DelayLine modLine_{};
    float     modPhase_{0.0f};
    float     modInc_{0.0f};
    float     modBase_{0.0f};
    float     modDepth_{0.0f};
    bool      modActive_{false};

    // Echo
    DelayLine     echoLine_{};
    std::uint32_t echoSamples_{0};
    bool          echoActive_{false};

    // Reverb (4 parallel damped combs + 2 series allpasses)
    std::array<Comb, 4>    combs_{};
    std::array<Allpass, 2> allpasses_{};
    float                  combFeedback_{0.0f};
    bool                   reverbActive_{false};
};

/// Radio transmission clicks (48 kHz mono 16-bit PCM, generated once on first use).
[[nodiscard]] std::span<const std::int16_t> radioClickStartPcm();
[[nodiscard]] std::span<const std::int16_t> radioClickEndPcm();

/// Local microphone beeps (48 kHz mono 16-bit PCM): rising tones when transmission starts,
/// falling tones when it stops. Played only to the local player, never transmitted.
[[nodiscard]] std::span<const std::int16_t> micBeepOnPcm();
[[nodiscard]] std::span<const std::int16_t> micBeepOffPcm();

// ---- Listener-side speech clarity filter and audio leveler ----------------------------------
// Shared by other players' voices (AudioStream) and the "Listen to my microphone" monitor, so
// the monitor is as loud as everyone else under the same Audio settings.

/// "Speech clarity filter": 1st-order 80 Hz high-pass on a 16-bit-range sample.
[[nodiscard]] inline float listenerClarityHighPass(float x, float& prevX, float& prevY) noexcept {
    const float y = x - prevX + 0.9896f * prevY;
    prevX = x;
    prevY = y;
    return y;
}

/// "Audio leveler" state (one per voice).
struct ListenerLevelerState {
    float         power{0.0f};    // RMS detector (mean square, full scale = 1)
    float         gainDb{0.0f};   // smoothed gain reached at the last control step
    float         gainLin{1.0f};  // gain applied to the current sample
    float         gainStep{0.0f}; // per-sample ramp towards the next control value
    std::uint32_t phase{0};
};

/// "Audio leveler": brings speech towards -18 dBFS RMS with -6 dB .. +9 dB of gain (0.5x .. 2.8x),
/// so quiet and loud microphones sound alike. RMS detector with 10 ms attack and 250 ms release;
/// the gain is worked out every 32 samples, glides there (5 ms down, 120 ms up) and is ramped
/// sample by sample, so it never jumps (a jump is heard as a click). Quiet room noise (below
/// -50 .. -40 dBFS RMS, blended) keeps unity gain.
[[nodiscard]] inline float listenerLeveler(float x, ListenerLevelerState& st) noexcept {
    constexpr std::uint32_t kControlSamples = 32;
    constexpr float kTargetDb   = -18.0f;
    constexpr float kMinGainDb  = -6.0f;
    constexpr float kMaxGainDb  = 9.0f;
    constexpr float kGateLowDb  = -50.0f;
    constexpr float kGateSpanDb = 10.0f;
    constexpr float kAttack     = 0.0020812f;  // 1 - exp(-1 / (10 ms * 48 kHz))
    constexpr float kRelease    = 0.0000833f;  // 1 - exp(-1 / (250 ms * 48 kHz))
    constexpr float kGainDown   = 0.1248265f;  // per control step: 1 - exp(-32 / (5 ms * 48 kHz))
    constexpr float kGainUp     = 0.0055402f;  // per control step: 1 - exp(-32 / (120 ms * 48 kHz))
    const float v = x * (1.0f / 32768.0f);
    const float e = v * v;
    st.power += ((e > st.power) ? kAttack : kRelease) * (e - st.power);
    if (st.phase == 0u) {
        const float levelDb = 10.0f * std::log10(st.power + 1e-12f);
        float want = std::clamp(kTargetDb - levelDb, kMinGainDb, kMaxGainDb);
        want *= std::clamp((levelDb - kGateLowDb) / kGateSpanDb, 0.0f, 1.0f);
        st.gainDb += ((want < st.gainDb) ? kGainDown : kGainUp) * (want - st.gainDb);
        const float target = std::pow(10.0f, st.gainDb * 0.05f);
        st.gainStep = (target - st.gainLin) / static_cast<float>(kControlSamples);
    }
    st.phase = (st.phase + 1u) % kControlSamples;
    st.gainLin += st.gainStep;
    return x * st.gainLin;
}

/// Soft ceiling for a 16-bit-range sample: untouched up to 70% of full scale, then a tanh
/// shoulder towards 95%, so the listener DSP never hard-clips (a hard clip crackles).
[[nodiscard]] inline float listenerSoftCeiling(float x) noexcept {
    constexpr float kKnee  = 0.70f * 32767.0f;
    constexpr float kRange = 0.25f * 32767.0f;
    const float a = std::fabs(x);
    if (a <= kKnee) {
        return x;
    }
    return std::copysign(kKnee + kRange * std::tanh((a - kKnee) / kRange), x);
}

struct ListenerVoiceDspState {
    float                hpPrevX{0.0f};
    float                hpPrevY{0.0f};
    ListenerLevelerState leveler{};
};

inline void processListenerVoiceDsp(ListenerVoiceDspState& st,
                                    std::span<std::int16_t> pcm,
                                    bool applyFilter,
                                    bool applyLeveler) noexcept {
    if (!applyFilter && !applyLeveler) {
        return;
    }
    for (auto& sample : pcm) {
        float x = static_cast<float>(sample);
        if (applyFilter) {
            x = listenerClarityHighPass(x, st.hpPrevX, st.hpPrevY);
        }
        if (applyLeveler) {
            x = listenerLeveler(x, st.leveler);
        }
        sample = static_cast<std::int16_t>(listenerSoftCeiling(x));
    }
}

/// "Loud voice protection": per-voice limiter at the very end of the listener chain (after the
/// effects, clarity filter, leveler and wall occlusion), before your volume settings. Normal
/// speech passes untouched; shouting into a clipping microphone, distorted audio and loud music
/// are held near a loud-speech level, and the first milliseconds of a sudden blast are rounded
/// off below full scale while the limiter reacts. Works for every speaker, old clients included.
class LoudVoiceGuard {
public:
    /// Short-term (5 ms block) RMS above which the gain comes down, with a soft knee around it.
    static constexpr float kThresholdDb = -10.0f;
    static constexpr float kKneeDb      = 4.0f;
    static constexpr float kRatio       = 10.0f;

    void reset() noexcept;
    /// Processes `pcm` in place.
    void process(std::span<std::int16_t> pcm) noexcept;

    /// Current gain reduction in dB (0 = untouched).
    [[nodiscard]] float reductionDb() const noexcept;
    /// Largest gain reduction in dB since the last call; resets the tracker.
    [[nodiscard]] float takeMaxReductionDb() noexcept;

    /// Static gain curve (dB of reduction for a given short-term RMS level in dBFS).
    [[nodiscard]] static float reductionForLevelDb(float levelDb) noexcept;

private:
    float power_{0.0f};
    float gain_{1.0f};
    float targetGain_{1.0f};
    float minGain_{1.0f};
};

} // namespace svplus::client::audio
