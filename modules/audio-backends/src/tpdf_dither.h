// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace spatial {

// Deterministic, distinct non-zero per-channel PRNG seed (SplitMix64).
constexpr std::uint64_t TpdfChannelSeed(std::size_t channel) noexcept {
    std::uint64_t z = 0x9E3779B97F4A7C15ULL * (static_cast<std::uint64_t>(channel) + 1ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    z ^= (z >> 31);
    return z ? z : 0x2545F4914F6CDD1DULL;
}

// Lock-free xorshift64* PRNG step.
inline std::uint64_t NextXorshift64Star(std::uint64_t& state) noexcept {
    std::uint64_t x = state ? state : 0x2545F4914F6CDD1DULL;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

// Triangular PDF dither noise in (-1.0, +1.0) LSB from two independent
// uniform [0, 1) draws (each 1 LSB wide), decorrelating both first and
// second moments of quantization error from the input signal.
inline double NextTpdfLsb(std::uint64_t& state) noexcept {
    constexpr double kInv2Pow32 = 1.0 / 4294967296.0;
    const double u1 = static_cast<double>(NextXorshift64Star(state) >> 32) * kInv2Pow32;
    const double u2 = static_cast<double>(NextXorshift64Star(state) >> 32) * kInv2Pow32;
    return u1 - u2;
}

// Scale by 32768.0, add TPDF dither, round with std::llround, and clamp to [-32768, 32767].
inline std::int16_t QuantizeInt16Tpdf(double sample, std::uint64_t& ditherState) noexcept {
    if (!std::isfinite(sample)) sample = 0.0;
    sample = std::clamp(sample, -2.0, 2.0);
    const double dithered = sample * 32768.0 + NextTpdfLsb(ditherState);
    const long long rounded = std::llround(dithered);
    return static_cast<std::int16_t>(std::clamp<long long>(rounded, -32768LL, 32767LL));
}

}  // namespace spatial
