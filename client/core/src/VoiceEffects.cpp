#include "svplus/client/VoiceEffects.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace svplus::client::audio {
namespace {

constexpr float kSampleRate = static_cast<float>(protocol::kFrequency);
constexpr float kPi         = 3.14159265358979323846f;
constexpr float kTwoPi      = 2.0f * kPi;

using Eq   = VoiceFxProcessor::EqStage;
using Kind = VoiceFxProcessor::EqStage::Kind;

constexpr std::array<VoiceFxPresetInfo, protocol::kVoiceEffectCount> kPresetInfo = {{
    {0,  "none",       "None"},
    {1,  "robot",      "Robot"},
    {2,  "radio",      "Radio"},
    {3,  "telephone",  "Telephone"},
    {4,  "megaphone",  "Megaphone"},
    {5,  "cave",       "Cave"},
    {6,  "hall",       "Hall"},
    {7,  "alien",      "Alien"},
    {8,  "muffled",    "Muffled"},
    {9,  "deep",       "Deep Voice"},
    {10, "high",       "High Voice"},
    {11, "monster",    "Monster"},
    {12, "chipmunk",   "Chipmunk"},
    {13, "demon",      "Demon"},
    {14, "giant",      "Giant"},
    {15, "ghost",      "Ghost"},
    {16, "underwater", "Underwater"},
    {17, "cyborg",     "Cyborg"},
    {18, "astronaut",  "Astronaut"},
}};

[[nodiscard]] std::array<VoiceFxProcessor::PresetDef, protocol::kVoiceEffectCount> buildPresetTable() noexcept {
    std::array<VoiceFxProcessor::PresetDef, protocol::kVoiceEffectCount> t{};

    auto& robot = t[1];
    robot.ringHz = 60.0f;  robot.ringMix = 0.85f;
    robot.eq[0] = Eq{Kind::HighPass, 120.0f, 0.707f, 0.0f};
    robot.modDelayMs = 1.6f; robot.modFeedback = 0.55f; robot.modMix = 0.45f;
    robot.outGain = 2.6f;

    auto& radio = t[2];
    radio.eq[0] = Eq{Kind::HighPass, 380.0f, 0.707f, 0.0f};
    radio.eq[1] = Eq{Kind::LowPass, 3200.0f, 0.707f, 0.0f};
    radio.eq[2] = Eq{Kind::Peak, 1600.0f, 1.0f, 5.0f};
    radio.drive = 2.2f; radio.driveMix = 0.85f;
    radio.outGain = 0.95f;

    auto& phone = t[3];
    phone.eq[0] = Eq{Kind::HighPass, 450.0f, 0.707f, 0.0f};
    phone.eq[1] = Eq{Kind::LowPass, 3400.0f, 0.707f, 0.0f};
    phone.eq[2] = Eq{Kind::Peak, 1100.0f, 0.9f, 3.0f};
    phone.drive = 1.4f; phone.driveMix = 0.5f;
    phone.outGain = 1.05f;

    auto& mega = t[4];
    mega.eq[0] = Eq{Kind::HighPass, 550.0f, 0.707f, 0.0f};
    mega.eq[1] = Eq{Kind::LowPass, 4200.0f, 0.707f, 0.0f};
    mega.eq[2] = Eq{Kind::Peak, 2200.0f, 1.2f, 7.0f};
    mega.drive = 3.5f; mega.driveMix = 1.0f;
    mega.outGain = 0.8f;

    auto& cave = t[5];
    cave.eq[0] = Eq{Kind::HighPass, 90.0f, 0.707f, 0.0f};
    cave.echoMs = 320.0f; cave.echoFeedback = 0.42f; cave.echoMix = 0.38f;
    cave.reverbRoom = 0.75f; cave.reverbDamp = 0.45f; cave.reverbMix = 0.22f;
    cave.outGain = 0.9f;

    auto& hall = t[6];
    hall.reverbRoom = 0.88f; hall.reverbDamp = 0.3f; hall.reverbMix = 0.32f;
    hall.outGain = 0.95f;

    auto& alien = t[7];
    alien.pitchSemitones = 3.0f;
    alien.ringHz = 280.0f; alien.ringMix = 0.3f;
    alien.modDelayMs = 2.5f; alien.modDepthMs = 1.5f; alien.modRateHz = 0.35f;
    alien.modFeedback = 0.45f; alien.modMix = 0.5f;
    alien.outGain = 1.9f;

    auto& muffled = t[8];
    muffled.eq[0] = Eq{Kind::LowPass, 950.0f, 0.707f, 0.0f};
    muffled.eq[1] = Eq{Kind::LowPass, 1300.0f, 0.707f, 0.0f};
    muffled.eq[2] = Eq{Kind::Peak, 280.0f, 0.9f, 3.0f};
    muffled.outGain = 1.0f;

    t[9].pitchSemitones  = -4.0f; // Deep voice
    t[9].outGain         = 1.25f;
    t[10].pitchSemitones = 4.0f;  // High voice
    t[10].outGain        = 1.25f;

    auto& monster = t[11];
    monster.pitchSemitones = -8.0f;
    monster.eq[0] = Eq{Kind::LowPass, 5000.0f, 0.707f, 0.0f};
    monster.eq[1] = Eq{Kind::Peak, 140.0f, 0.8f, 3.0f};
    monster.drive = 1.8f; monster.driveMix = 0.45f;
    monster.reverbRoom = 0.5f; monster.reverbDamp = 0.5f; monster.reverbMix = 0.12f;

    auto& chipmunk = t[12];
    chipmunk.pitchSemitones = 7.0f;
    chipmunk.eq[0] = Eq{Kind::HighPass, 150.0f, 0.707f, 0.0f};
    chipmunk.outGain = 1.33f;

    auto& demon = t[13];
    demon.pitchSemitones = -12.0f; demon.pitchMix = 0.65f;
    demon.eq[0] = Eq{Kind::LowPass, 4500.0f, 0.707f, 0.0f};
    demon.drive = 2.6f; demon.driveMix = 0.55f;
    demon.reverbRoom = 0.7f; demon.reverbDamp = 0.4f; demon.reverbMix = 0.2f;
    demon.outGain = 0.95f;

    auto& giant = t[14];
    giant.pitchSemitones = -6.0f;
    giant.eq[0] = Eq{Kind::Peak, 120.0f, 0.8f, 4.0f};
    giant.reverbRoom = 0.9f; giant.reverbDamp = 0.35f; giant.reverbMix = 0.28f;
    giant.outGain = 0.95f;

    auto& ghost = t[15];
    ghost.pitchSemitones = 2.0f; ghost.pitchMix = 0.5f;
    ghost.eq[0] = Eq{Kind::HighPass, 250.0f, 0.707f, 0.0f};
    ghost.modDelayMs = 6.0f; ghost.modDepthMs = 4.0f; ghost.modRateHz = 0.25f;
    ghost.modFeedback = 0.3f; ghost.modMix = 0.45f;
    ghost.reverbRoom = 0.92f; ghost.reverbDamp = 0.2f; ghost.reverbMix = 0.4f;
    ghost.outGain = 1.7f;

    auto& water = t[16];
    water.eq[0] = Eq{Kind::LowPass, 650.0f, 0.707f, 0.0f};
    water.eq[1] = Eq{Kind::LowPass, 900.0f, 0.707f, 0.0f};
    water.eq[2] = Eq{Kind::Peak, 240.0f, 0.8f, 4.0f};
    water.modDelayMs = 8.0f; water.modDepthMs = 3.0f; water.modRateHz = 1.1f;
    water.modFeedback = 0.2f; water.modMix = 0.6f;
    water.outGain = 1.5f;

    auto& cyborg = t[17];
    cyborg.pitchSemitones = -3.0f;
    cyborg.ringHz = 85.0f; cyborg.ringMix = 0.5f;
    cyborg.eq[0] = Eq{Kind::HighPass, 110.0f, 0.707f, 0.0f};
    cyborg.modDelayMs = 1.1f; cyborg.modFeedback = 0.5f; cyborg.modMix = 0.35f;
    cyborg.outGain = 3.1f;

    auto& astro = t[18];
    astro.eq[0] = Eq{Kind::HighPass, 300.0f, 0.707f, 0.0f};
    astro.eq[1] = Eq{Kind::LowPass, 3600.0f, 0.707f, 0.0f};
    astro.eq[2] = Eq{Kind::Peak, 1800.0f, 1.0f, 3.0f};
    astro.drive = 1.6f; astro.driveMix = 0.5f;
    astro.reverbRoom = 0.3f; astro.reverbDamp = 0.6f; astro.reverbMix = 0.12f;

    return t;
}

const std::array<VoiceFxProcessor::PresetDef, protocol::kVoiceEffectCount>& presetTable() noexcept {
    static const auto table = buildPresetTable();
    return table;
}

[[nodiscard]] std::uint32_t nextPow2(std::size_t v) noexcept {
    std::uint32_t p = 1u;
    while (p < v && p < (1u << 30)) {
        p <<= 1u;
    }
    return p;
}

[[nodiscard]] float softClip(float x) noexcept {
    constexpr float kKnee = 0.8f;
    constexpr float kRange = 1.0f - kKnee;
    const float ax = std::fabs(x);
    if (ax <= kKnee) {
        return x;
    }
    const float limited = kKnee + kRange * std::tanh((ax - kKnee) / kRange);
    return (x < 0.0f) ? -limited : limited;
}

// Deterministic white noise in [-1, 1] for click synthesis.
struct Lcg {
    std::uint32_t state{0x9E3779B9u};
    [[nodiscard]] float next() noexcept {
        state = state * 1664525u + 1013904223u;
        return static_cast<float>(static_cast<std::int32_t>(state)) / 2147483648.0f;
    }
};

std::vector<std::int16_t> toPcm16(const std::vector<float>& src, float peakTarget) {
    float peak = 0.0f;
    for (float v : src) {
        peak = (std::max)(peak, std::fabs(v));
    }
    const float scale = (peak > 1e-6f) ? (peakTarget / peak) : 0.0f;
    std::vector<std::int16_t> out(src.size());
    for (std::size_t i = 0; i < src.size(); ++i) {
        out[i] = static_cast<std::int16_t>(std::clamp(src[i] * scale, -1.0f, 1.0f) * 32767.0f);
    }
    return out;
}

std::vector<std::int16_t> buildStartClick() {
    // ~45 ms key-up chirp: short transient + decaying 1750 Hz tone.
    constexpr std::size_t kSamples = 48u * 45u;
    constexpr std::size_t kTransient = 48u * 3u;
    constexpr std::size_t kAttack = 96u;
    constexpr float kDecaySamples = 0.012f * kSampleRate;
    std::vector<float> buf(kSamples, 0.0f);
    Lcg noise{};
    for (std::size_t i = 0; i < kSamples; ++i) {
        const float t = static_cast<float>(i) / kSampleRate;
        float s = 0.0f;
        if (i < kTransient) {
            s += noise.next() * 0.9f * (1.0f - static_cast<float>(i) / static_cast<float>(kTransient));
        }
        const float attack = (std::min)(1.0f, static_cast<float>(i) / static_cast<float>(kAttack));
        const float decay = (i > kAttack) ? std::exp(-static_cast<float>(i - kAttack) / kDecaySamples) : 1.0f;
        const float env = attack * decay;
        s += 0.55f * std::sin(kTwoPi * 1750.0f * t) * env;
        s += 0.05f * noise.next() * env;
        buf[i] = s;
    }
    constexpr std::size_t kFade = 96u;
    for (std::size_t i = 0; i < kFade; ++i) {
        buf[kSamples - 1u - i] *= static_cast<float>(i) / static_cast<float>(kFade);
    }
    return toPcm16(buf, 0.22f);
}

std::vector<std::int16_t> buildMicBeep(bool on) {
    // Two soft 55 ms tones a fifth apart (rising = microphone open, falling = closed).
    constexpr std::size_t kTone = 48u * 55u;
    constexpr std::size_t kGap = 48u * 15u;
    constexpr std::size_t kRamp = 48u * 6u;
    const float first = on ? 880.0f : 1320.0f;
    const float second = on ? 1320.0f : 880.0f;
    std::vector<float> buf(kTone * 2u + kGap, 0.0f);
    for (std::size_t part = 0; part < 2u; ++part) {
        const float freq = (part == 0u) ? first : second;
        const std::size_t base = (part == 0u) ? 0u : (kTone + kGap);
        for (std::size_t i = 0; i < kTone; ++i) {
            const float t = static_cast<float>(i) / kSampleRate;
            float env = 1.0f;
            if (i < kRamp) {
                env = static_cast<float>(i) / static_cast<float>(kRamp);
            } else if (i > kTone - kRamp) {
                env = static_cast<float>(kTone - i) / static_cast<float>(kRamp);
            }
            buf[base + i] = std::sin(kTwoPi * freq * t) * env;
        }
    }
    return toPcm16(buf, 0.16f);
}

std::vector<std::int16_t> buildEndClick() {
    // ~150 ms squelch tail: band-limited noise burst with a soft key-down click.
    constexpr std::size_t kSamples = 48u * 150u;
    constexpr std::size_t kAttack = 48u * 3u;
    constexpr std::size_t kHoldEnd = 48u * 95u;
    constexpr std::size_t kClick = 48u * 2u;
    std::vector<float> buf(kSamples, 0.0f);
    Lcg noise{0x2545F491u};
    const float hpAlpha = std::exp(-kTwoPi * 500.0f / kSampleRate);
    const float lpAlpha = 1.0f - std::exp(-kTwoPi * 3500.0f / kSampleRate);
    float hpPrevX = 0.0f;
    float hpPrevY = 0.0f;
    float lp = 0.0f;
    for (std::size_t i = 0; i < kSamples; ++i) {
        const float n = noise.next();
        const float hp = hpAlpha * (hpPrevY + n - hpPrevX);
        hpPrevX = n;
        hpPrevY = hp;
        lp += lpAlpha * (hp - lp);
        float env = 1.0f;
        if (i < kAttack) {
            env = static_cast<float>(i) / static_cast<float>(kAttack);
        } else if (i > kHoldEnd) {
            env = 1.0f - static_cast<float>(i - kHoldEnd) / static_cast<float>(kSamples - kHoldEnd);
        }
        float s = lp * env;
        if (i < kClick) {
            s += 1.2f * noise.next() * (1.0f - static_cast<float>(i) / static_cast<float>(kClick));
        }
        buf[i] = s;
    }
    return toPcm16(buf, 0.18f);
}

} // namespace

std::span<const VoiceFxPresetInfo> voiceFxPresets() noexcept {
    return kPresetInfo;
}

const char* voiceFxKey(std::uint8_t id) noexcept {
    return (id < kPresetInfo.size()) ? kPresetInfo[id].key : "unknown";
}

const char* voiceFxEnglishName(std::uint8_t id) noexcept {
    return (id < kPresetInfo.size()) ? kPresetInfo[id].englishName : "Unknown";
}

std::uint8_t voiceFxFromKey(std::string_view key) noexcept {
    for (const auto& info : kPresetInfo) {
        if (key == info.key) {
            return info.id;
        }
    }
    return 0u;
}

const VoiceFxProcessor::PresetDef* VoiceFxProcessor::presetDef(std::uint8_t presetId) noexcept {
    if (presetId == 0u || presetId >= protocol::kVoiceEffectCount) {
        return nullptr;
    }
    return &presetTable()[presetId];
}

void VoiceFxProcessor::Biquad::setup(const EqStage& stage, float sampleRate) noexcept {
    const float f = std::clamp(stage.freq, 20.0f, sampleRate * 0.45f);
    const float q = (std::max)(0.1f, stage.q);
    const float w0 = kTwoPi * f / sampleRate;
    const float cosw = std::cos(w0);
    const float alpha = std::sin(w0) / (2.0f * q);
    float nb0 = 1.0f, nb1 = 0.0f, nb2 = 0.0f, na0 = 1.0f, na1 = 0.0f, na2 = 0.0f;
    switch (stage.kind) {
        case Kind::LowPass:
            nb0 = (1.0f - cosw) * 0.5f;
            nb1 = 1.0f - cosw;
            nb2 = (1.0f - cosw) * 0.5f;
            na0 = 1.0f + alpha;
            na1 = -2.0f * cosw;
            na2 = 1.0f - alpha;
            break;
        case Kind::HighPass:
            nb0 = (1.0f + cosw) * 0.5f;
            nb1 = -(1.0f + cosw);
            nb2 = (1.0f + cosw) * 0.5f;
            na0 = 1.0f + alpha;
            na1 = -2.0f * cosw;
            na2 = 1.0f - alpha;
            break;
        case Kind::Peak: {
            const float a = std::pow(10.0f, stage.gainDb / 40.0f);
            nb0 = 1.0f + alpha * a;
            nb1 = -2.0f * cosw;
            nb2 = 1.0f - alpha * a;
            na0 = 1.0f + alpha / a;
            na1 = -2.0f * cosw;
            na2 = 1.0f - alpha / a;
            break;
        }
        case Kind::None:
        default:
            break;
    }
    b0 = nb0 / na0;
    b1 = nb1 / na0;
    b2 = nb2 / na0;
    a1 = na1 / na0;
    a2 = na2 / na0;
    z1 = 0.0f;
    z2 = 0.0f;
}

void VoiceFxProcessor::DelayLine::allocate(std::size_t minSamples) {
    const std::uint32_t size = nextPow2((std::max<std::size_t>)(minSamples, 4u));
    buf.assign(size, 0.0f);
    mask = size - 1u;
    pos = 0u;
}

void VoiceFxProcessor::DelayLine::clear() noexcept {
    std::fill(buf.begin(), buf.end(), 0.0f);
    pos = 0u;
}

float VoiceFxProcessor::DelayLine::tapFrac(float delay) const noexcept {
    const float d = (std::max)(1.0f, delay);
    const auto i = static_cast<std::uint32_t>(d);
    const float f = d - static_cast<float>(i);
    return tap(i) * (1.0f - f) + tap(i + 1u) * f;
}

void VoiceFxProcessor::configure(std::uint8_t presetId) {
    preset_ = (presetId < protocol::kVoiceEffectCount) ? presetId : 0u;
    def_ = presetDef(preset_);
    pitchActive_ = false;
    modActive_ = false;
    echoActive_ = false;
    reverbActive_ = false;
    eqCount_ = 0;
    if (!def_) {
        return;
    }
    const PresetDef& d = *def_;

    if (std::fabs(d.pitchSemitones) > 0.01f) {
        pitchActive_ = true;
        const float ratio = std::pow(2.0f, d.pitchSemitones / 12.0f);
        pitchStep_ = (1.0f - ratio) / pitchWindow_;
        if (pitchLine_.buf.empty()) {
            pitchLine_.allocate(static_cast<std::size_t>(pitchWindow_) + 4u);
        }
    }

    ringInc_ = (d.ringMix > 0.0f && d.ringHz > 0.0f) ? (kTwoPi * d.ringHz / kSampleRate) : 0.0f;

    for (const auto& stage : d.eq) {
        if (stage.kind == Kind::None) {
            continue;
        }
        eq_[eqCount_].setup(stage, kSampleRate);
        ++eqCount_;
    }

    driveNorm_ = (d.drive > 0.0f) ? (1.0f / std::tanh(d.drive)) : 1.0f;

    if (d.modMix > 0.0f && d.modDelayMs > 0.0f) {
        modActive_ = true;
        modBase_ = (std::max)(1.0f, d.modDelayMs * kSampleRate / 1000.0f);
        modDepth_ = (std::max)(0.0f, d.modDepthMs * kSampleRate / 1000.0f);
        modInc_ = kTwoPi * d.modRateHz / kSampleRate;
        const auto needed = static_cast<std::size_t>(modBase_ + modDepth_) + 4u;
        if (modLine_.buf.size() < needed) {
            modLine_.allocate(needed);
        }
    }

    if (d.echoMix > 0.0f && d.echoMs > 0.0f) {
        echoActive_ = true;
        echoSamples_ = (std::max)(1u, static_cast<std::uint32_t>(d.echoMs * kSampleRate / 1000.0f));
        if (echoLine_.buf.size() < echoSamples_ + 2u) {
            echoLine_.allocate(echoSamples_ + 2u);
        }
    }

    if (d.reverbMix > 0.0f) {
        reverbActive_ = true;
        static constexpr std::array<std::uint32_t, 4> kCombLengths{1215u, 1293u, 1390u, 1476u};
        static constexpr std::array<std::uint32_t, 2> kAllpassLengths{605u, 480u};
        for (std::size_t i = 0; i < combs_.size(); ++i) {
            combs_[i].length = kCombLengths[i];
            if (combs_[i].line.buf.size() < kCombLengths[i] + 1u) {
                combs_[i].line.allocate(kCombLengths[i] + 1u);
            }
        }
        for (std::size_t i = 0; i < allpasses_.size(); ++i) {
            allpasses_[i].length = kAllpassLengths[i];
            if (allpasses_[i].line.buf.size() < kAllpassLengths[i] + 1u) {
                allpasses_[i].line.allocate(kAllpassLengths[i] + 1u);
            }
        }
        combFeedback_ = 0.7f + 0.28f * std::clamp(d.reverbRoom, 0.0f, 1.0f);
    }

    reset();
}

void VoiceFxProcessor::reset() noexcept {
    pitchLine_.clear();
    pitchPhase_ = 0.0f;
    ringPhase_ = 0.0f;
    for (auto& bq : eq_) {
        bq.z1 = 0.0f;
        bq.z2 = 0.0f;
    }
    modLine_.clear();
    modPhase_ = 0.0f;
    echoLine_.clear();
    for (auto& c : combs_) {
        c.line.clear();
        c.store = 0.0f;
    }
    for (auto& a : allpasses_) {
        a.line.clear();
    }
}

float VoiceFxProcessor::pitchShift(float x) noexcept {
    pitchLine_.write(x);
    const float window = pitchWindow_;
    float phaseB = pitchPhase_ + 0.5f;
    if (phaseB >= 1.0f) {
        phaseB -= 1.0f;
    }
    const float gainA = 1.0f - std::fabs(2.0f * pitchPhase_ - 1.0f);
    const float gainB = 1.0f - gainA;
    // tapFrac(1) is the sample just written; delays span [1, window + 1).
    const float y = gainA * pitchLine_.tapFrac(1.0f + pitchPhase_ * window) +
                    gainB * pitchLine_.tapFrac(1.0f + phaseB * window);
    pitchPhase_ += pitchStep_;
    if (pitchPhase_ >= 1.0f) {
        pitchPhase_ -= 1.0f;
    } else if (pitchPhase_ < 0.0f) {
        pitchPhase_ += 1.0f;
    }
    return y;
}

float VoiceFxProcessor::reverb(float x) noexcept {
    const float damp = def_ ? std::clamp(def_->reverbDamp, 0.0f, 0.95f) : 0.5f;
    const float input = x * 0.06f;
    float sum = 0.0f;
    for (auto& c : combs_) {
        const float y = c.line.tap(c.length);
        c.store = y * (1.0f - damp) + c.store * damp;
        c.line.write(input + c.store * combFeedback_);
        sum += y;
    }
    float out = sum;
    for (auto& a : allpasses_) {
        const float buffered = a.line.tap(a.length);
        const float y = -out + buffered;
        a.line.write(out + buffered * 0.5f);
        out = y;
    }
    return out * 3.0f;
}

void VoiceFxProcessor::process(std::span<std::int16_t> pcm) noexcept {
    if (!def_ || pcm.empty()) {
        return;
    }
    const PresetDef& d = *def_;
    for (auto& sample : pcm) {
        float x = static_cast<float>(sample) / 32768.0f;

        if (pitchActive_) {
            const float shifted = pitchShift(x);
            x = d.pitchMix * shifted + (1.0f - d.pitchMix) * x;
        }

        if (ringInc_ > 0.0f) {
            const float carrier = std::sin(ringPhase_);
            ringPhase_ += ringInc_;
            if (ringPhase_ >= kTwoPi) {
                ringPhase_ -= kTwoPi;
            }
            x *= (1.0f - d.ringMix) + d.ringMix * carrier;
        }

        for (std::size_t i = 0; i < eqCount_; ++i) {
            x = eq_[i].process(x);
        }

        if (d.drive > 0.0f && d.driveMix > 0.0f) {
            const float sat = std::tanh(d.drive * x) * driveNorm_;
            x = (1.0f - d.driveMix) * x + d.driveMix * sat;
        }

        if (modActive_) {
            const float lfo = (modInc_ > 0.0f) ? (0.5f * (1.0f + std::sin(modPhase_))) : 0.0f;
            if (modInc_ > 0.0f) {
                modPhase_ += modInc_;
                if (modPhase_ >= kTwoPi) {
                    modPhase_ -= kTwoPi;
                }
            }
            const float delayed = modLine_.tapFrac(modBase_ + modDepth_ * lfo);
            modLine_.write(x + delayed * d.modFeedback);
            x = (1.0f - d.modMix) * x + d.modMix * delayed;
        }

        if (echoActive_) {
            const float delayed = echoLine_.tap(echoSamples_);
            echoLine_.write(x + delayed * d.echoFeedback);
            x += d.echoMix * delayed;
        }

        if (reverbActive_) {
            x += d.reverbMix * reverb(x);
        }

        x = softClip(x * d.outGain);
        sample = static_cast<std::int16_t>(std::clamp(x, -1.0f, 1.0f) * 32767.0f);
    }
}

std::span<const std::int16_t> radioClickStartPcm() {
    static const std::vector<std::int16_t> pcm = buildStartClick();
    return pcm;
}

std::span<const std::int16_t> radioClickEndPcm() {
    static const std::vector<std::int16_t> pcm = buildEndClick();
    return pcm;
}

std::span<const std::int16_t> micBeepOnPcm() {
    static const std::vector<std::int16_t> pcm = buildMicBeep(true);
    return pcm;
}

std::span<const std::int16_t> micBeepOffPcm() {
    static const std::vector<std::int16_t> pcm = buildMicBeep(false);
    return pcm;
}

// ---- LoudVoiceGuard ---------------------------------------------------------------------------

namespace {

// The level is measured on 5 ms blocks of the frame that is about to play, so the gain can start
// coming down one block before a loud block (no added latency, decoded frames are 100 ms long). The
// measured level rises at once and decays with a 40 ms time constant.
constexpr std::size_t kGuardBlock        = 240u;       // 5 ms at 48 kHz
constexpr std::size_t kGuardMaxBlocks    = 32u;        // up to 160 ms per call, then it splits
constexpr float       kGuardDecaySamples = 0.040f * 48000.0f;
constexpr float       kGuardAttackCoeff  = 0.0103630f; // 2 ms gain attack:  1 - exp(-1 / (0.002 * fs))
constexpr float       kGuardReleaseCoeff = 0.0000694f; // 300 ms gain release: 1 - exp(-1 / (0.3 * fs))
constexpr float kGuardClipKnee = 0.70f;           // -3.1 dBFS
constexpr float kGuardClipCeil = 0.95f;           // -0.4 dBFS

[[nodiscard]] float guardCeiling(float y) noexcept {
    const float a = std::fabs(y);
    if (a <= kGuardClipKnee) {
        return y;
    }
    constexpr float kRange = kGuardClipCeil - kGuardClipKnee;
    const float shaped = kGuardClipKnee + kRange * std::tanh((a - kGuardClipKnee) / kRange);
    return (y < 0.0f) ? -shaped : shaped;
}

} // namespace

float LoudVoiceGuard::reductionForLevelDb(float levelDb) noexcept {
    const float over = levelDb - kThresholdDb;
    constexpr float kHalfKnee = kKneeDb * 0.5f;
    constexpr float kSlope = 1.0f - 1.0f / kRatio;
    if (!(over > -kHalfKnee)) {
        return 0.0f;
    }
    if (over < kHalfKnee) {
        const float x = over + kHalfKnee;
        return kSlope * x * x / (2.0f * kKneeDb);
    }
    return kSlope * over;
}

void LoudVoiceGuard::reset() noexcept {
    power_      = 0.0f;
    gain_       = 1.0f;
    targetGain_ = 1.0f;
    minGain_    = 1.0f;
}

void LoudVoiceGuard::process(std::span<std::int16_t> pcm) noexcept {
    std::array<float, kGuardMaxBlocks> targets{};
    while (!pcm.empty()) {
        const std::size_t chunk = (std::min)(pcm.size(), kGuardBlock * kGuardMaxBlocks);
        const auto part = pcm.first(chunk);
        pcm = pcm.subspan(chunk);
        const std::size_t blocks = (chunk + kGuardBlock - 1u) / kGuardBlock;

        // 1. Target gain of every block, from the level measured on the block itself.
        for (std::size_t b = 0; b < blocks; ++b) {
            const std::size_t off = b * kGuardBlock;
            const std::size_t n = (std::min)(kGuardBlock, chunk - off);
            float meanSquare = 0.0f;
            for (std::size_t i = 0; i < n; ++i) {
                const float x = static_cast<float>(part[off + i]) * (1.0f / 32768.0f);
                meanSquare += x * x;
            }
            meanSquare /= static_cast<float>(n);
            if (meanSquare > power_) {
                power_ = meanSquare;
            } else {
                power_ += (1.0f - std::exp(-static_cast<float>(n) / kGuardDecaySamples)) * (meanSquare - power_);
            }
            const float reduction = reductionForLevelDb(10.0f * std::log10(power_ + 1e-10f));
            targets[b] = (reduction > 0.0f) ? std::pow(10.0f, -reduction / 20.0f) : 1.0f;
        }

        // 2. Smooth gain: heads for the lower of this block's and the next block's target, so it is
        //    already down when a loud block starts (a fast gain step on the loud audio itself is heard
        //    as a small click), and recovers slowly afterwards.
        for (std::size_t b = 0; b < blocks; ++b) {
            const std::size_t off = b * kGuardBlock;
            const std::size_t n = (std::min)(kGuardBlock, chunk - off);
            targetGain_ = (b + 1u < blocks) ? (std::min)(targets[b], targets[b + 1u]) : targets[b];
            for (std::size_t i = 0; i < n; ++i) {
                const float coeff = (targetGain_ < gain_) ? kGuardAttackCoeff : kGuardReleaseCoeff;
                gain_ += coeff * (targetGain_ - gain_);
                const float x = static_cast<float>(part[off + i]) * (1.0f / 32768.0f);
                const float y = guardCeiling(x * gain_);
                part[off + i] = static_cast<std::int16_t>(std::clamp(y, -1.0f, 1.0f) * 32767.0f);
            }
            if (gain_ < minGain_) {
                minGain_ = gain_;
            }
        }
    }
}

float LoudVoiceGuard::reductionDb() const noexcept {
    return (gain_ < 1.0f) ? -20.0f * std::log10((std::max)(gain_, 1e-6f)) : 0.0f;
}

float LoudVoiceGuard::takeMaxReductionDb() noexcept {
    const float db = (minGain_ < 1.0f) ? -20.0f * std::log10((std::max)(minGain_, 1e-6f)) : 0.0f;
    minGain_ = gain_;
    return db;
}

} // namespace svplus::client::audio
