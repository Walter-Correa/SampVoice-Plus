#pragma once

#include <cstdint>

#if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || defined(__x86_64__)
    #include <xmmintrin.h>
    #define SVPLUS_DENORMAL_GUARD_X86 1
#endif

namespace svplus::client::audio {

/// Flushes denormal floats to zero on the current thread while in scope, then restores the
/// previous FPU mode. Decaying filter states, reverb tails and RNNoise's network otherwise hit
/// denormals in near-silence and run several times slower on x86.
class ScopedFlushDenormals {
public:
    ScopedFlushDenormals() noexcept {
#if defined(SVPLUS_DENORMAL_GUARD_X86)
        saved_ = _mm_getcsr();
        _mm_setcsr(static_cast<unsigned int>(saved_) | 0x8040u); // FTZ (bit 15) + DAZ (bit 6)
#elif defined(__aarch64__)
        std::uint64_t fpcr = 0;
        __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr));
        saved_ = fpcr;
        fpcr |= (std::uint64_t{1} << 24); // FZ
        __asm__ __volatile__("msr fpcr, %0" : : "r"(fpcr));
#elif defined(__arm__) && defined(__ARM_FP)
        std::uint32_t fpscr = 0;
        __asm__ __volatile__("vmrs %0, fpscr" : "=r"(fpscr));
        saved_ = fpscr;
        fpscr |= (std::uint32_t{1} << 24); // FZ
        __asm__ __volatile__("vmsr fpscr, %0" : : "r"(fpscr));
#endif
    }

    ~ScopedFlushDenormals() {
#if defined(SVPLUS_DENORMAL_GUARD_X86)
        _mm_setcsr(static_cast<unsigned int>(saved_));
#elif defined(__aarch64__)
        const std::uint64_t fpcr = saved_;
        __asm__ __volatile__("msr fpcr, %0" : : "r"(fpcr));
#elif defined(__arm__) && defined(__ARM_FP)
        const std::uint32_t fpscr = static_cast<std::uint32_t>(saved_);
        __asm__ __volatile__("vmsr fpscr, %0" : : "r"(fpscr));
#endif
    }

    ScopedFlushDenormals(const ScopedFlushDenormals&) = delete;
    ScopedFlushDenormals& operator=(const ScopedFlushDenormals&) = delete;

private:
    [[maybe_unused]] std::uint64_t saved_{0};
};

} // namespace svplus::client::audio
