#include "svplus/client/NoiseSuppressor.hpp"
#include "svplus/client/CoreConfig.hpp"

#include <rnnoise.h>

#include <algorithm>
#include <cmath>

namespace svplus::client::audio {

NoiseSuppressor::~NoiseSuppressor() {
    destroy();
}

bool NoiseSuppressor::ensureModel(bool* outCreated, bool* outFailedNow) noexcept {
    if (outCreated) {
        *outCreated = false;
    }
    if (outFailedNow) {
        *outFailedNow = false;
    }
    if (state_) {
        return true;
    }
    if (failed_) {
        return false;
    }
    if (rnnoise_get_frame_size() != static_cast<int>(kFrameSamples) ||
        (state_ = rnnoise_create(nullptr)) == nullptr) {
        failed_ = true;
        if (outFailedNow) {
            *outFailedNow = true;
        }
        return false;
    }
    in_.fill(0.0f);
    out_.fill(0.0f);
    pos_ = 0;
    if (outCreated) {
        *outCreated = true;
    }
    return true;
}

void NoiseSuppressor::runFrame() noexcept {
    const float speech = rnnoise_process_frame(static_cast<DenoiseState*>(state_), out_.data(), in_.data());
    if (observer_) {
        double sumSq = 0.0;
        for (const float x : in_) {
            sumSq += static_cast<double>(x) * static_cast<double>(x);
        }
        const double rms = std::sqrt(sumSq / static_cast<double>(kFrameSamples)) / 32768.0;
        const float rmsDb = (rms > 1e-5) ? static_cast<float>(20.0 * std::log10(rms)) : -100.0f;
        observer_(observerCtx_, speech, rmsDb);
    }
}

void NoiseSuppressor::process(std::span<std::int16_t> pcm) noexcept {
    if (!state_) {
        return;
    }
    active_ = true;
    for (auto& sample : pcm) {
        const float denoised = out_[pos_];
        in_[pos_] = static_cast<float>(sample);
        sample = static_cast<std::int16_t>(std::clamp(denoised, -32767.0f, 32767.0f));
        if (++pos_ == kFrameSamples) {
            runFrame();
            pos_ = 0;
        }
    }
}

void NoiseSuppressor::analyze(std::span<const std::int16_t> pcm) noexcept {
    if (!state_) {
        return;
    }
    active_ = true;
    for (const std::int16_t sample : pcm) {
        in_[pos_] = static_cast<float>(sample);
        if (++pos_ == kFrameSamples) {
            runFrame();
            pos_ = 0;
        }
    }
}

void NoiseSuppressor::processFrames(std::span<std::int16_t> pcm) noexcept {
    if (!state_) {
        return;
    }
    if (!buffered_ && (pos_ != 0 || (pcm.size() % kFrameSamples) != 0)) {
        // Odd block size: continue buffered for the rest of the stream (one 10 ms gap, once).
        buffered_ = true;
        out_.fill(0.0f);
        pos_ = 0;
    }
    if (buffered_) {
        process(pcm);
        return;
    }
    active_ = true;
    for (std::size_t off = 0; off < pcm.size(); off += kFrameSamples) {
        for (std::size_t i = 0; i < kFrameSamples; ++i) {
            in_[i] = static_cast<float>(pcm[off + i]);
        }
        runFrame();
        for (std::size_t i = 0; i < kFrameSamples; ++i) {
            pcm[off + i] = static_cast<std::int16_t>(std::clamp(out_[i], -32767.0f, 32767.0f));
        }
    }
}

void NoiseSuppressor::reset() noexcept {
    if (state_) {
        rnnoise_init(static_cast<DenoiseState*>(state_), nullptr);
    }
    in_.fill(0.0f);
    out_.fill(0.0f);
    pos_ = 0;
    active_ = false;
    buffered_ = false;
}

void NoiseSuppressor::destroy() noexcept {
    if (state_) {
        rnnoise_destroy(static_cast<DenoiseState*>(state_));
        state_ = nullptr;
    }
    in_.fill(0.0f);
    out_.fill(0.0f);
    pos_ = 0;
    active_ = false;
    failed_ = false;
    buffered_ = false;
}

// -----------------------------------------------------------------------------
// AdaptiveVoiceDenoiser
// -----------------------------------------------------------------------------

void AdaptiveVoiceDenoiser::reset() noexcept {
    ns_.reset();
    prevIn_.fill(0);
    wet_.fill(0);
    blockMinDb_.fill(kNoData);
    blockIdx_ = 0;
    framesInBlock_ = 0;
    blocksFilled_ = 0;
    knownFrames_ = 0;
    floorDb_ = 0.0f;
    shortFloorDb_ = kNoData;
    mix_ = 1.0f;
    engaged_ = true;
    nsRunning_ = false;
    passThrough_ = false;
    denoisedFrames_ = 0;
    totalFrames_ = 0;
    noiseWrite_ = 0;
    noiseCount_ = 0;
}

void AdaptiveVoiceDenoiser::beginUtterance() noexcept {
    if (engaged_ && noiseCount_ >= kMinWarmFrames && ns_.ensureModel()) {
        // Fresh model (also drops the previous utterance's last frame it held), warmed with the
        // saved noise, oldest first; the warm-up output is discarded.
        ns_.reset();
        const std::size_t first = (noiseWrite_ + kNoiseFrames - noiseCount_) % kNoiseFrames;
        for (std::size_t k = 0; k < noiseCount_; ++k) {
            const std::size_t idx = (first + k) % kNoiseFrames;
            std::copy_n(noiseRing_.begin() + static_cast<std::ptrdiff_t>(idx * kFrameSamples), kFrameSamples, wet_.begin());
            ns_.processFrames(std::span<std::int16_t>(wet_));
        }
        nsRunning_ = true;
    } else {
        nsRunning_ = false; // the next denoised frame starts a fresh model
    }
    prevIn_.fill(0);
    wet_.fill(0);
    mix_ = engaged_ ? 1.0f : 0.0f;
    totalFrames_ = 0; // the new utterance's first packet stays out of the floor
    passThrough_ = false;
}

void AdaptiveVoiceDenoiser::process(std::span<std::int16_t> pcm) noexcept {
    if (passThrough_) {
        return;
    }
    if ((pcm.size() % kFrameSamples) != 0) {
        passThrough_ = true;
        return;
    }
    for (std::size_t off = 0; off < pcm.size(); off += kFrameSamples) {
        processFrame(pcm.data() + off);
    }
}

void AdaptiveVoiceDenoiser::updateNoiseFloor(float frameDb) noexcept {
    // The window moves with time; only frames with sound count. Digital silence (decoder warm-up,
    // concealment, a sender's own noise suppression between words) says nothing about this
    // speaker's background noise, and one such frame used to keep the floor low for 3 s.
    // The first packet of an utterance (decoder warm-up, the sender's own start) is left out too.
    const bool known = frameDb > kSilentFrameDb && totalFrames_ > kOnsetFrames;
    if (framesInBlock_ == 0) {
        blockMinDb_[blockIdx_] = known ? frameDb : kNoData;
        blocksFilled_ = (std::min)(kBlocks, blocksFilled_ + 1);
    } else if (known) {
        blockMinDb_[blockIdx_] = (std::min)(blockMinDb_[blockIdx_], frameDb);
    }
    if (known) {
        knownFrames_ = (std::min)(knownFrames_ + 1, kMinKnownFrames);
    }
    const std::size_t current = blockIdx_;
    if (++framesInBlock_ == kFramesPerBlock) {
        framesInBlock_ = 0;
        blockIdx_ = (blockIdx_ + 1) % kBlocks;
    }
    float floorDb = kNoData;
    for (std::size_t i = 0; i < blocksFilled_; ++i) {
        floorDb = (std::min)(floorDb, blockMinDb_[i]);
    }
    float shortDb = kNoData;
    for (std::size_t k = 0; k < (std::min)(kShortBlocks, blocksFilled_); ++k) {
        shortDb = (std::min)(shortDb, blockMinDb_[(current + kBlocks - k) % kBlocks]);
    }
    if (floorDb < kNoData) {
        floorDb_ = floorDb;
    }
    shortFloorDb_ = shortDb;
}

void AdaptiveVoiceDenoiser::processFrame(std::int16_t* frame) noexcept {
    ++totalFrames_;
    std::array<std::int16_t, kFrameSamples> cur{};
    double sumSq = 0.0;
    for (std::size_t i = 0; i < kFrameSamples; ++i) {
        cur[i] = frame[i];
        sumSq += static_cast<double>(frame[i]) * static_cast<double>(frame[i]);
    }
    const double meanSq = sumSq / static_cast<double>(kFrameSamples) / (32768.0 * 32768.0);
    const float frameDb = (meanSq > 0.0)
        ? (std::max)(kSilenceDb, static_cast<float>(10.0 * std::log10(meanSq)))
        : kSilenceDb;
    updateNoiseFloor(frameDb);
    // Keep this speaker's background noise (frames near the floor, once the floor is known) to warm
    // the model at their next utterance.
    if (engaged_ && knownFrames_ >= kMinKnownFrames && totalFrames_ > kOnsetFrames &&
        frameDb > kSilentFrameDb && frameDb <= floorDb_ + kNoiseMarginDb) {
        std::copy_n(cur.begin(), kFrameSamples,
                    noiseRing_.begin() + static_cast<std::ptrdiff_t>(noiseWrite_ * kFrameSamples));
        noiseWrite_ = (noiseWrite_ + 1) % kNoiseFrames;
        noiseCount_ = (std::min)(noiseCount_ + 1, kNoiseFrames);
    }

    // Quick to start (noise in the last 500 ms), slow to stop (no noise in the last 3 s), and on
    // until 500 ms of sound are known, so a noisy voice is clean from its first words.
    if (knownFrames_ < kMinKnownFrames) {
        engaged_ = true;
    } else if (shortFloorDb_ < kNoData && shortFloorDb_ > kEngageFloorDb) {
        engaged_ = true;
    } else if (floorDb_ < kReleaseFloorDb) {
        engaged_ = false;
    }

    const bool needWet = engaged_ || mix_ > 0.0f;
    if (needWet && !nsRunning_ && ns_.ensureModel()) {
        // (Re)start from a clean state primed with the previous frame, so the denoised output
        // lines up with the dry path (both one frame behind).
        ns_.reset();
        wet_ = prevIn_;
        ns_.processFrames(std::span<std::int16_t>(wet_));
        nsRunning_ = true;
    } else if (!needWet) {
        nsRunning_ = false;
    }
    if (nsRunning_) {
        wet_ = cur;
        ns_.processFrames(std::span<std::int16_t>(wet_));
        ++denoisedFrames_;
    }

    const float target = engaged_ ? 1.0f : 0.0f;
    constexpr float kStep = 1.0f / (3.0f * static_cast<float>(kFrameSamples)); // 30 ms crossfade
    for (std::size_t i = 0; i < kFrameSamples; ++i) {
        if (mix_ < target) {
            mix_ = (std::min)(target, mix_ + kStep);
        } else if (mix_ > target) {
            mix_ = (std::max)(target, mix_ - kStep);
        }
        const float dry = static_cast<float>(prevIn_[i]);
        const float wet = nsRunning_ ? static_cast<float>(wet_[i]) : dry;
        frame[i] = static_cast<std::int16_t>(std::clamp(dry + mix_ * (wet - dry), -32767.0f, 32767.0f));
    }
    prevIn_ = cur;
}

// -----------------------------------------------------------------------------
// VoiceActivityGate
// -----------------------------------------------------------------------------

void VoiceActivityGate::setSensitivity(int sensitivity) noexcept {
    sensitivity_ = std::clamp(sensitivity, 0, 100);
    const float t = static_cast<float>(sensitivity_) / 100.0f;
    probThreshold_ = 0.90f - 0.55f * t; // 0.90 .. 0.35
    levelGateDb_   = levelThresholdForSensitivity(sensitivity_); // -30 .. -60 dBFS
}

void VoiceActivityGate::setHoldMs(int holdMs) noexcept {
    hangoverFrames_ = std::clamp(holdMs, kMinVoiceActivationHoldMs, kMaxVoiceActivationHoldMs) / 10;
    if (hangover_ > hangoverFrames_) {
        hangover_ = hangoverFrames_;
    }
}

bool VoiceActivityGate::onFrame(float speechProbability, float levelDb) noexcept {
    const bool speech = (speechProbability >= probThreshold_) && (levelDb >= levelGateDb_);
    if (speech) {
        speechRun_ = (std::min)(speechRun_ + 1, kOpenFrames);
        if (open_ || speechRun_ >= kOpenFrames) {
            open_ = true;
            hangover_ = hangoverFrames_;
        }
    } else {
        speechRun_ = 0;
        if (open_ && --hangover_ <= 0) {
            open_ = false;
            hangover_ = 0;
        }
    }
    return open_;
}

void VoiceActivityGate::reset() noexcept {
    speechRun_ = 0;
    hangover_ = 0;
    open_ = false;
}

} // namespace svplus::client::audio
