// SPDX-License-Identifier: Apache-2.0
#include "sinc_resampler.h"

#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__GNUC__) || defined(__clang__)
#include <cpuid.h>
#endif
#endif

namespace spatial {
namespace {
using coeff_t = double;
#include "../third_party/libsamplerate/high_qual_coeffs.h"

constexpr std::size_t kMaxChannels = 32;

// Phase-major polyphase filter banks:
// - 1x bank (step <= 1.0): 512 phases x 286 taps (padded to 288 floats = 1152 B/row)
// - 2x bank (step == 2.0): 128 phases x 572 taps (padded to 576 floats = 2304 B/row)
// - 4x bank (step == 4.0):  64 phases x 1144 taps (padded to 1152 floats = 4608 B/row)
// - Compact 1D prototype (arbitrary step > 1.0): 512 samples/unit distance (~292 KB, L2-resident)
constexpr std::size_t kPhases1x = 512;
constexpr std::int64_t kFirstOffset1x = -142;
constexpr std::size_t kTaps1x = 286;
constexpr std::size_t kStride1x = 288;

constexpr std::size_t kPhases2x = 128;
constexpr std::int64_t kFirstOffset2x = -285;
constexpr std::size_t kTaps2x = 572;
constexpr std::size_t kStride2x = 576;

constexpr std::size_t kPhases4x = 64;
constexpr std::int64_t kFirstOffset4x = -571;
constexpr std::size_t kTaps4x = 1144;
constexpr std::size_t kStride4x = 1152;

constexpr std::size_t kProtoIncrement = 512;
constexpr std::size_t kProtoMaxDist = 143;
constexpr std::size_t kProtoLen = kProtoMaxDist * kProtoIncrement + 2;

constexpr std::size_t kChunkTaps = 256;

struct PolyphaseTables {
    alignas(32) float bank1x[kPhases1x + 1][kStride1x];
    alignas(32) float bank2x[kPhases2x + 1][kStride2x];
    alignas(32) float bank4x[kPhases4x + 1][kStride4x];
    alignas(32) float proto[kProtoLen];
};

template <std::size_t Phases, std::size_t Taps, std::size_t Stride>
void FillPolyphaseBank(float (&bank)[Phases + 1][Stride], std::int64_t firstOffset, double scale) {
    double raw[Taps];
    for (std::size_t p = 0; p <= Phases; ++p) {
        const double frac = static_cast<double>(p) / static_cast<double>(Phases);
        double dc = 0.0;
        for (std::size_t t = 0; t < Taps; ++t) {
            const double d = (static_cast<double>(firstOffset + static_cast<std::int64_t>(t)) - frac) * scale;
            const double w = HighQualitySinc::Coefficient(d) * scale;
            raw[t] = w;
            dc += w;
        }
        const double invDc = (dc != 0.0) ? (1.0 / dc) : 1.0;
        for (std::size_t t = 0; t < Taps; ++t) {
            bank[p][t] = static_cast<float>(raw[t] * invDc);
        }
        for (std::size_t t = Taps; t < Stride; ++t) {
            bank[p][t] = 0.0f;
        }
    }
}

// Static zero-heap-allocation storage initialized once on first use.
const PolyphaseTables& GetTables() {
    static const PolyphaseTables tables = [] {
        PolyphaseTables t{};
        FillPolyphaseBank<kPhases1x, kTaps1x, kStride1x>(t.bank1x, kFirstOffset1x, 1.0);
        FillPolyphaseBank<kPhases2x, kTaps2x, kStride2x>(t.bank2x, kFirstOffset2x, 0.5);
        FillPolyphaseBank<kPhases4x, kTaps4x, kStride4x>(t.bank4x, kFirstOffset4x, 0.25);
        for (std::size_t i = 0; i < kProtoLen; ++i) {
            t.proto[i] = static_cast<float>(
                HighQualitySinc::Coefficient(static_cast<double>(i) / static_cast<double>(kProtoIncrement)));
        }
        return t;
    }();
    return tables;
}

inline void ValidateRequest(double position, double step, std::size_t channels, std::span<float> out) {
    if (!std::isfinite(position) || !std::isfinite(step) || step <= 0.0 || step > 32.0 ||
        channels > kMaxChannels || out.size() < channels) {
        throw std::runtime_error("Invalid sinc interpolation request");
    }
}

#if defined(__x86_64__) || defined(_M_X64)

#if defined(__GNUC__) || defined(__clang__)
bool DetectAvx2Fma() noexcept {
    unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return false;
    const bool hasOsxsave = (ecx & (1u << 27)) != 0;
    const bool hasAvx = (ecx & (1u << 28)) != 0;
    const bool hasFma = (ecx & (1u << 12)) != 0;
    if (!hasOsxsave || !hasAvx || !hasFma) return false;
    unsigned int xcr0Lo = 0, xcr0Hi = 0;
    __asm__ volatile("xgetbv" : "=a"(xcr0Lo), "=d"(xcr0Hi) : "c"(0));
    if ((xcr0Lo & 0x6u) != 0x6u) return false;
    if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) return false;
    return (ebx & (1u << 5)) != 0;
}

inline bool HasAvx2Fma() noexcept {
    static const bool supported = DetectAvx2Fma();
    return supported;
}

__attribute__((target("avx2,fma")))
void AccumulateSpanExactAvx2(
    const float* pcm,
    const float* w,
    std::size_t count,
    std::size_t channels,
    float* sums) noexcept {
    if (channels == 2) {
        __m256 acc0 = _mm256_setzero_ps();
        __m256 acc1 = _mm256_setzero_ps();
        std::size_t k = 0;
        for (; k + 8 <= count; k += 8) {
            const __m128 wA = _mm_loadu_ps(w + k);
            const __m128 wAlo = _mm_unpacklo_ps(wA, wA);
            const __m128 wAhi = _mm_unpackhi_ps(wA, wA);
            const __m256 wA256 = _mm256_insertf128_ps(_mm256_castps128_ps256(wAlo), wAhi, 1);
            acc0 = _mm256_fmadd_ps(_mm256_loadu_ps(pcm + k * 2), wA256, acc0);

            const __m128 wB = _mm_loadu_ps(w + k + 4);
            const __m128 wBlo = _mm_unpacklo_ps(wB, wB);
            const __m128 wBhi = _mm_unpackhi_ps(wB, wB);
            const __m256 wB256 = _mm256_insertf128_ps(_mm256_castps128_ps256(wBlo), wBhi, 1);
            acc1 = _mm256_fmadd_ps(_mm256_loadu_ps(pcm + (k + 4) * 2), wB256, acc1);
        }
        acc0 = _mm256_add_ps(acc0, acc1);
        for (; k + 4 <= count; k += 4) {
            const __m128 wA = _mm_loadu_ps(w + k);
            const __m128 wAlo = _mm_unpacklo_ps(wA, wA);
            const __m128 wAhi = _mm_unpackhi_ps(wA, wA);
            const __m256 wA256 = _mm256_insertf128_ps(_mm256_castps128_ps256(wAlo), wAhi, 1);
            acc0 = _mm256_fmadd_ps(_mm256_loadu_ps(pcm + k * 2), wA256, acc0);
        }
        const __m128 sum128 = _mm_add_ps(_mm256_castps256_ps128(acc0), _mm256_extractf128_ps(acc0, 1));
        const __m128 sumPairs = _mm_add_ps(sum128, _mm_movehl_ps(sum128, sum128));
        alignas(16) float tmp[4];
        _mm_store_ps(tmp, sumPairs);
        float s0 = sums[0] + tmp[0];
        float s1 = sums[1] + tmp[1];
        for (; k < count; ++k) {
            const float wk = w[k];
            s0 += pcm[k * 2] * wk;
            s1 += pcm[k * 2 + 1] * wk;
        }
        sums[0] = s0;
        sums[1] = s1;
        return;
    }

    if (channels == 8) {
        __m256 acc0 = _mm256_loadu_ps(sums);
        __m256 acc1 = _mm256_setzero_ps();
        __m256 acc2 = _mm256_setzero_ps();
        __m256 acc3 = _mm256_setzero_ps();
        std::size_t k = 0;
        for (; k + 4 <= count; k += 4) {
            acc0 = _mm256_fmadd_ps(_mm256_loadu_ps(pcm + (k + 0) * 8), _mm256_broadcast_ss(w + k + 0), acc0);
            acc1 = _mm256_fmadd_ps(_mm256_loadu_ps(pcm + (k + 1) * 8), _mm256_broadcast_ss(w + k + 1), acc1);
            acc2 = _mm256_fmadd_ps(_mm256_loadu_ps(pcm + (k + 2) * 8), _mm256_broadcast_ss(w + k + 2), acc2);
            acc3 = _mm256_fmadd_ps(_mm256_loadu_ps(pcm + (k + 3) * 8), _mm256_broadcast_ss(w + k + 3), acc3);
        }
        acc0 = _mm256_add_ps(_mm256_add_ps(acc0, acc1), _mm256_add_ps(acc2, acc3));
        for (; k < count; ++k) {
            acc0 = _mm256_fmadd_ps(_mm256_loadu_ps(pcm + k * 8), _mm256_broadcast_ss(w + k), acc0);
        }
        _mm256_storeu_ps(sums, acc0);
        return;
    }

    if (channels == 12) {
        __m256 acc0a = _mm256_loadu_ps(sums);
        __m128 acc0b = _mm_loadu_ps(sums + 8);
        __m256 acc1a = _mm256_setzero_ps();
        __m128 acc1b = _mm_setzero_ps();
        std::size_t k = 0;
        for (; k + 2 <= count; k += 2) {
            const float* p0 = pcm + k * 12;
            const __m256 w0_256 = _mm256_broadcast_ss(w + k);
            acc0a = _mm256_fmadd_ps(_mm256_loadu_ps(p0), w0_256, acc0a);
            acc0b = _mm_fmadd_ps(_mm_loadu_ps(p0 + 8), _mm256_castps256_ps128(w0_256), acc0b);

            const float* p1 = p0 + 12;
            const __m256 w1_256 = _mm256_broadcast_ss(w + k + 1);
            acc1a = _mm256_fmadd_ps(_mm256_loadu_ps(p1), w1_256, acc1a);
            acc1b = _mm_fmadd_ps(_mm_loadu_ps(p1 + 8), _mm256_castps256_ps128(w1_256), acc1b);
        }
        acc0a = _mm256_add_ps(acc0a, acc1a);
        acc0b = _mm_add_ps(acc0b, acc1b);
        for (; k < count; ++k) {
            const float* p = pcm + k * 12;
            const __m256 wk = _mm256_broadcast_ss(w + k);
            acc0a = _mm256_fmadd_ps(_mm256_loadu_ps(p), wk, acc0a);
            acc0b = _mm_fmadd_ps(_mm_loadu_ps(p + 8), _mm256_castps256_ps128(wk), acc0b);
        }
        _mm256_storeu_ps(sums, acc0a);
        _mm_storeu_ps(sums + 8, acc0b);
        return;
    }

    if (channels == 16) {
        __m256 acc0a = _mm256_loadu_ps(sums);
        __m256 acc0b = _mm256_loadu_ps(sums + 8);
        __m256 acc1a = _mm256_setzero_ps();
        __m256 acc1b = _mm256_setzero_ps();
        std::size_t k = 0;
        for (; k + 2 <= count; k += 2) {
            const float* p0 = pcm + k * 16;
            const __m256 w0 = _mm256_broadcast_ss(w + k);
            acc0a = _mm256_fmadd_ps(_mm256_loadu_ps(p0), w0, acc0a);
            acc0b = _mm256_fmadd_ps(_mm256_loadu_ps(p0 + 8), w0, acc0b);

            const float* p1 = p0 + 16;
            const __m256 w1 = _mm256_broadcast_ss(w + k + 1);
            acc1a = _mm256_fmadd_ps(_mm256_loadu_ps(p1), w1, acc1a);
            acc1b = _mm256_fmadd_ps(_mm256_loadu_ps(p1 + 8), w1, acc1b);
        }
        acc0a = _mm256_add_ps(acc0a, acc1a);
        acc0b = _mm256_add_ps(acc0b, acc1b);
        for (; k < count; ++k) {
            const float* p = pcm + k * 16;
            const __m256 wk = _mm256_broadcast_ss(w + k);
            acc0a = _mm256_fmadd_ps(_mm256_loadu_ps(p), wk, acc0a);
            acc0b = _mm256_fmadd_ps(_mm256_loadu_ps(p + 8), wk, acc0b);
        }
        _mm256_storeu_ps(sums, acc0a);
        _mm256_storeu_ps(sums + 8, acc0b);
        return;
    }

    for (std::size_t k = 0; k < count; ++k) {
        const float wk = w[k];
        const __m256 vw = _mm256_set1_ps(wk);
        const float* p = pcm + k * channels;
        std::size_t c = 0;
        for (; c + 8 <= channels; c += 8) {
            _mm256_storeu_ps(sums + c, _mm256_fmadd_ps(_mm256_loadu_ps(p + c), vw, _mm256_loadu_ps(sums + c)));
        }
        for (; c + 4 <= channels; c += 4) {
            _mm_storeu_ps(sums + c, _mm_fmadd_ps(_mm_loadu_ps(p + c), _mm256_castps256_ps128(vw), _mm_loadu_ps(sums + c)));
        }
        for (; c < channels; ++c) {
            sums[c] += p[c] * wk;
        }
    }
}

__attribute__((target("avx2,fma")))
void AccumulateSpanInterpAvx2(
    const float* pcm,
    const float* w0,
    const float* w1,
    float alpha,
    std::size_t count,
    std::size_t channels,
    float* sums) noexcept {
    if (channels == 2) {
        const __m128 vAlpha = _mm_set1_ps(alpha);
        __m256 acc0 = _mm256_setzero_ps();
        __m256 acc1 = _mm256_setzero_ps();
        std::size_t k = 0;
        for (; k + 8 <= count; k += 8) {
            const __m128 a0 = _mm_loadu_ps(w0 + k);
            const __m128 a1 = _mm_loadu_ps(w1 + k);
            const __m128 wA = _mm_fmadd_ps(vAlpha, _mm_sub_ps(a1, a0), a0);
            const __m256 wA256 = _mm256_insertf128_ps(
                _mm256_castps128_ps256(_mm_unpacklo_ps(wA, wA)), _mm_unpackhi_ps(wA, wA), 1);
            acc0 = _mm256_fmadd_ps(_mm256_loadu_ps(pcm + k * 2), wA256, acc0);

            const __m128 b0 = _mm_loadu_ps(w0 + k + 4);
            const __m128 b1 = _mm_loadu_ps(w1 + k + 4);
            const __m128 wB = _mm_fmadd_ps(vAlpha, _mm_sub_ps(b1, b0), b0);
            const __m256 wB256 = _mm256_insertf128_ps(
                _mm256_castps128_ps256(_mm_unpacklo_ps(wB, wB)), _mm_unpackhi_ps(wB, wB), 1);
            acc1 = _mm256_fmadd_ps(_mm256_loadu_ps(pcm + (k + 4) * 2), wB256, acc1);
        }
        acc0 = _mm256_add_ps(acc0, acc1);
        for (; k + 4 <= count; k += 4) {
            const __m128 a0 = _mm_loadu_ps(w0 + k);
            const __m128 a1 = _mm_loadu_ps(w1 + k);
            const __m128 wA = _mm_fmadd_ps(vAlpha, _mm_sub_ps(a1, a0), a0);
            const __m256 wA256 = _mm256_insertf128_ps(
                _mm256_castps128_ps256(_mm_unpacklo_ps(wA, wA)), _mm_unpackhi_ps(wA, wA), 1);
            acc0 = _mm256_fmadd_ps(_mm256_loadu_ps(pcm + k * 2), wA256, acc0);
        }
        const __m128 sum128 = _mm_add_ps(_mm256_castps256_ps128(acc0), _mm256_extractf128_ps(acc0, 1));
        const __m128 sumPairs = _mm_add_ps(sum128, _mm_movehl_ps(sum128, sum128));
        alignas(16) float tmp[4];
        _mm_store_ps(tmp, sumPairs);
        float s0 = sums[0] + tmp[0];
        float s1 = sums[1] + tmp[1];
        for (; k < count; ++k) {
            const float wk = w0[k] + alpha * (w1[k] - w0[k]);
            s0 += pcm[k * 2] * wk;
            s1 += pcm[k * 2 + 1] * wk;
        }
        sums[0] = s0;
        sums[1] = s1;
        return;
    }

    if (channels == 8) {
        __m256 acc0 = _mm256_loadu_ps(sums);
        __m256 acc1 = _mm256_setzero_ps();
        std::size_t k = 0;
        for (; k + 2 <= count; k += 2) {
            const float wa = w0[k] + alpha * (w1[k] - w0[k]);
            const float wb = w0[k + 1] + alpha * (w1[k + 1] - w0[k + 1]);
            acc0 = _mm256_fmadd_ps(_mm256_loadu_ps(pcm + k * 8), _mm256_set1_ps(wa), acc0);
            acc1 = _mm256_fmadd_ps(_mm256_loadu_ps(pcm + (k + 1) * 8), _mm256_set1_ps(wb), acc1);
        }
        acc0 = _mm256_add_ps(acc0, acc1);
        for (; k < count; ++k) {
            const float wk = w0[k] + alpha * (w1[k] - w0[k]);
            acc0 = _mm256_fmadd_ps(_mm256_loadu_ps(pcm + k * 8), _mm256_set1_ps(wk), acc0);
        }
        _mm256_storeu_ps(sums, acc0);
        return;
    }

    if (channels == 12) {
        __m256 acc0a = _mm256_loadu_ps(sums);
        __m128 acc0b = _mm_loadu_ps(sums + 8);
        __m256 acc1a = _mm256_setzero_ps();
        __m128 acc1b = _mm_setzero_ps();
        std::size_t k = 0;
        for (; k + 2 <= count; k += 2) {
            const float* p0 = pcm + k * 12;
            const __m256 wa = _mm256_set1_ps(w0[k] + alpha * (w1[k] - w0[k]));
            acc0a = _mm256_fmadd_ps(_mm256_loadu_ps(p0), wa, acc0a);
            acc0b = _mm_fmadd_ps(_mm_loadu_ps(p0 + 8), _mm256_castps256_ps128(wa), acc0b);

            const float* p1 = p0 + 12;
            const __m256 wb = _mm256_set1_ps(w0[k + 1] + alpha * (w1[k + 1] - w0[k + 1]));
            acc1a = _mm256_fmadd_ps(_mm256_loadu_ps(p1), wb, acc1a);
            acc1b = _mm_fmadd_ps(_mm_loadu_ps(p1 + 8), _mm256_castps256_ps128(wb), acc1b);
        }
        acc0a = _mm256_add_ps(acc0a, acc1a);
        acc0b = _mm_add_ps(acc0b, acc1b);
        for (; k < count; ++k) {
            const float* p = pcm + k * 12;
            const __m256 wk = _mm256_set1_ps(w0[k] + alpha * (w1[k] - w0[k]));
            acc0a = _mm256_fmadd_ps(_mm256_loadu_ps(p), wk, acc0a);
            acc0b = _mm_fmadd_ps(_mm_loadu_ps(p + 8), _mm256_castps256_ps128(wk), acc0b);
        }
        _mm256_storeu_ps(sums, acc0a);
        _mm_storeu_ps(sums + 8, acc0b);
        return;
    }

    if (channels == 16) {
        __m256 acc0a = _mm256_loadu_ps(sums);
        __m256 acc0b = _mm256_loadu_ps(sums + 8);
        __m256 acc1a = _mm256_setzero_ps();
        __m256 acc1b = _mm256_setzero_ps();
        std::size_t k = 0;
        for (; k + 2 <= count; k += 2) {
            const float* p0 = pcm + k * 16;
            const __m256 wa = _mm256_set1_ps(w0[k] + alpha * (w1[k] - w0[k]));
            acc0a = _mm256_fmadd_ps(_mm256_loadu_ps(p0), wa, acc0a);
            acc0b = _mm256_fmadd_ps(_mm256_loadu_ps(p0 + 8), wa, acc0b);

            const float* p1 = p0 + 16;
            const __m256 wb = _mm256_set1_ps(w0[k + 1] + alpha * (w1[k + 1] - w0[k + 1]));
            acc1a = _mm256_fmadd_ps(_mm256_loadu_ps(p1), wb, acc1a);
            acc1b = _mm256_fmadd_ps(_mm256_loadu_ps(p1 + 8), wb, acc1b);
        }
        acc0a = _mm256_add_ps(acc0a, acc1a);
        acc0b = _mm256_add_ps(acc0b, acc1b);
        for (; k < count; ++k) {
            const float* p = pcm + k * 16;
            const __m256 wk = _mm256_set1_ps(w0[k] + alpha * (w1[k] - w0[k]));
            acc0a = _mm256_fmadd_ps(_mm256_loadu_ps(p), wk, acc0a);
            acc0b = _mm256_fmadd_ps(_mm256_loadu_ps(p + 8), wk, acc0b);
        }
        _mm256_storeu_ps(sums, acc0a);
        _mm256_storeu_ps(sums + 8, acc0b);
        return;
    }

    for (std::size_t k = 0; k < count; ++k) {
        const float wk = w0[k] + alpha * (w1[k] - w0[k]);
        const __m256 vw = _mm256_set1_ps(wk);
        const float* p = pcm + k * channels;
        std::size_t c = 0;
        for (; c + 8 <= channels; c += 8) {
            _mm256_storeu_ps(sums + c, _mm256_fmadd_ps(_mm256_loadu_ps(p + c), vw, _mm256_loadu_ps(sums + c)));
        }
        for (; c + 4 <= channels; c += 4) {
            _mm_storeu_ps(sums + c, _mm_fmadd_ps(_mm_loadu_ps(p + c), _mm256_castps256_ps128(vw), _mm_loadu_ps(sums + c)));
        }
        for (; c < channels; ++c) {
            sums[c] += p[c] * wk;
        }
    }
}
#endif

void AccumulateSpanExactSse2(
    const float* pcm,
    const float* w,
    std::size_t count,
    std::size_t channels,
    float* sums) noexcept {
    if (channels == 2) {
        __m128 acc0 = _mm_setzero_ps();
        __m128 acc1 = _mm_setzero_ps();
        std::size_t k = 0;
        for (; k + 4 <= count; k += 4) {
            const __m128 w4 = _mm_loadu_ps(w + k);
            acc0 = _mm_add_ps(acc0, _mm_mul_ps(_mm_loadu_ps(pcm + k * 2), _mm_unpacklo_ps(w4, w4)));
            acc1 = _mm_add_ps(acc1, _mm_mul_ps(_mm_loadu_ps(pcm + (k + 2) * 2), _mm_unpackhi_ps(w4, w4)));
        }
        acc0 = _mm_add_ps(acc0, acc1);
        const __m128 pairs = _mm_add_ps(acc0, _mm_movehl_ps(acc0, acc0));
        alignas(16) float tmp[4];
        _mm_store_ps(tmp, pairs);
        float s0 = sums[0] + tmp[0];
        float s1 = sums[1] + tmp[1];
        for (; k < count; ++k) {
            const float wk = w[k];
            s0 += pcm[k * 2] * wk;
            s1 += pcm[k * 2 + 1] * wk;
        }
        sums[0] = s0;
        sums[1] = s1;
        return;
    }

    for (std::size_t k = 0; k < count; ++k) {
        const float wk = w[k];
        const __m128 vw = _mm_set1_ps(wk);
        const float* p = pcm + k * channels;
        std::size_t c = 0;
        for (; c + 4 <= channels; c += 4) {
            _mm_storeu_ps(sums + c, _mm_add_ps(_mm_loadu_ps(sums + c), _mm_mul_ps(_mm_loadu_ps(p + c), vw)));
        }
        for (; c < channels; ++c) {
            sums[c] += p[c] * wk;
        }
    }
}

void AccumulateSpanInterpSse2(
    const float* pcm,
    const float* w0,
    const float* w1,
    float alpha,
    std::size_t count,
    std::size_t channels,
    float* sums) noexcept {
    if (channels == 2) {
        const __m128 vAlpha = _mm_set1_ps(alpha);
        __m128 acc0 = _mm_setzero_ps();
        __m128 acc1 = _mm_setzero_ps();
        std::size_t k = 0;
        for (; k + 4 <= count; k += 4) {
            const __m128 a0 = _mm_loadu_ps(w0 + k);
            const __m128 a1 = _mm_loadu_ps(w1 + k);
            const __m128 w4 = _mm_add_ps(a0, _mm_mul_ps(vAlpha, _mm_sub_ps(a1, a0)));
            acc0 = _mm_add_ps(acc0, _mm_mul_ps(_mm_loadu_ps(pcm + k * 2), _mm_unpacklo_ps(w4, w4)));
            acc1 = _mm_add_ps(acc1, _mm_mul_ps(_mm_loadu_ps(pcm + (k + 2) * 2), _mm_unpackhi_ps(w4, w4)));
        }
        acc0 = _mm_add_ps(acc0, acc1);
        const __m128 pairs = _mm_add_ps(acc0, _mm_movehl_ps(acc0, acc0));
        alignas(16) float tmp[4];
        _mm_store_ps(tmp, pairs);
        float s0 = sums[0] + tmp[0];
        float s1 = sums[1] + tmp[1];
        for (; k < count; ++k) {
            const float wk = w0[k] + alpha * (w1[k] - w0[k]);
            s0 += pcm[k * 2] * wk;
            s1 += pcm[k * 2 + 1] * wk;
        }
        sums[0] = s0;
        sums[1] = s1;
        return;
    }

    for (std::size_t k = 0; k < count; ++k) {
        const float wk = w0[k] + alpha * (w1[k] - w0[k]);
        const __m128 vw = _mm_set1_ps(wk);
        const float* p = pcm + k * channels;
        std::size_t c = 0;
        for (; c + 4 <= channels; c += 4) {
            _mm_storeu_ps(sums + c, _mm_add_ps(_mm_loadu_ps(sums + c), _mm_mul_ps(_mm_loadu_ps(p + c), vw)));
        }
        for (; c < channels; ++c) {
            sums[c] += p[c] * wk;
        }
    }
}

#else

void AccumulateSpanExactScalar(
    const float* pcm,
    const float* w,
    std::size_t count,
    std::size_t channels,
    float* sums) noexcept {
    for (std::size_t k = 0; k < count; ++k) {
        const float wk = w[k];
        const float* p = pcm + k * channels;
        for (std::size_t c = 0; c < channels; ++c) {
            sums[c] += p[c] * wk;
        }
    }
}

void AccumulateSpanInterpScalar(
    const float* pcm,
    const float* w0,
    const float* w1,
    float alpha,
    std::size_t count,
    std::size_t channels,
    float* sums) noexcept {
    for (std::size_t k = 0; k < count; ++k) {
        const float wk = w0[k] + alpha * (w1[k] - w0[k]);
        const float* p = pcm + k * channels;
        for (std::size_t c = 0; c < channels; ++c) {
            sums[c] += p[c] * wk;
        }
    }
}

#endif

inline void AccumulateSpanExact(
    const float* pcm,
    const float* w,
    std::size_t count,
    std::size_t channels,
    float* sums) noexcept {
    if (count == 0) return;
#if defined(__x86_64__) || defined(_M_X64)
#if defined(__GNUC__) || defined(__clang__)
    if (HasAvx2Fma()) {
        AccumulateSpanExactAvx2(pcm, w, count, channels, sums);
        return;
    }
#endif
    AccumulateSpanExactSse2(pcm, w, count, channels, sums);
#else
    AccumulateSpanExactScalar(pcm, w, count, channels, sums);
#endif
}

inline void AccumulateSpanInterp(
    const float* pcm,
    const float* w0,
    const float* w1,
    float alpha,
    std::size_t count,
    std::size_t channels,
    float* sums) noexcept {
    if (count == 0) return;
#if defined(__x86_64__) || defined(_M_X64)
#if defined(__GNUC__) || defined(__clang__)
    if (HasAvx2Fma()) {
        AccumulateSpanInterpAvx2(pcm, w0, w1, alpha, count, channels, sums);
        return;
    }
#endif
    AccumulateSpanInterpSse2(pcm, w0, w1, alpha, count, channels, sums);
#else
    AccumulateSpanInterpScalar(pcm, w0, w1, alpha, count, channels, sums);
#endif
}

struct PolyphaseSpec {
    const float* row0 = nullptr;
    const float* row1 = nullptr;
    float alpha = 0.0f;
    std::int64_t firstFrame = 0;
    std::size_t tapCount = 0;
    bool exactPhase = true;
};

bool TrySelectPolyphase(double position, double step, const PolyphaseTables& tables, PolyphaseSpec& spec) noexcept {
    const std::int64_t p0 = static_cast<std::int64_t>(std::floor(position));
    const double frac = position - static_cast<double>(p0);

    auto selectBank = [&](const auto& bank, std::size_t phases, std::int64_t firstOffset, std::size_t taps) {
        const double phasePos = frac * static_cast<double>(phases);
        std::size_t idx = static_cast<std::size_t>(phasePos);
        if (idx >= phases) {
            idx = phases;
            spec.row0 = bank[idx];
            spec.row1 = nullptr;
            spec.alpha = 0.0f;
            spec.exactPhase = true;
        } else {
            const float a = static_cast<float>(phasePos - static_cast<double>(idx));
            spec.row0 = bank[idx];
            if (a <= 1e-7f) {
                spec.row1 = nullptr;
                spec.alpha = 0.0f;
                spec.exactPhase = true;
            } else if (a >= 1.0f - 1e-7f) {
                spec.row0 = bank[idx + 1];
                spec.row1 = nullptr;
                spec.alpha = 0.0f;
                spec.exactPhase = true;
            } else {
                spec.row1 = bank[idx + 1];
                spec.alpha = a;
                spec.exactPhase = false;
            }
        }
        spec.firstFrame = p0 + firstOffset;
        spec.tapCount = taps;
    };

    if (step <= 1.0) {
        selectBank(tables.bank1x, kPhases1x, kFirstOffset1x, kTaps1x);
        return true;
    }
    if (std::abs(step - 2.0) <= 1e-12) {
        selectBank(tables.bank2x, kPhases2x, kFirstOffset2x, kTaps2x);
        return true;
    }
    if (std::abs(step - 4.0) <= 1e-12) {
        selectBank(tables.bank4x, kPhases4x, kFirstOffset4x, kTaps4x);
        return true;
    }
    return false;
}

inline double ComputeProtoWeightsChunk(
    const float* proto,
    std::int64_t chunkStartFrame,
    std::size_t count,
    double position,
    double scale,
    float* weightsOut) noexcept {
    constexpr double kMaxIndex = static_cast<double>(kProtoMaxDist * kProtoIncrement);
    const double stepIdx = scale * static_cast<double>(kProtoIncrement);
    const float fScale = static_cast<float>(scale);
    double dc = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        const double dist = std::abs(static_cast<double>(chunkStartFrame + static_cast<std::int64_t>(i)) - position);
        const double idx = dist * stepIdx;
        if (idx >= kMaxIndex) {
            weightsOut[i] = 0.0f;
        } else {
            const std::size_t j = static_cast<std::size_t>(idx);
            const float t = static_cast<float>(idx - static_cast<double>(j));
            const float w = (proto[j] + t * (proto[j + 1] - proto[j])) * fScale;
            weightsOut[i] = w;
            dc += static_cast<double>(w);
        }
    }
    return dc;
}

struct ContiguousSlice {
    const float* pcm = nullptr;
    std::size_t tapOffset = 0;
    std::size_t count = 0;
};

// Splits [firstFrame, firstFrame + tapCount) intersected with [validBegin, validEnd)
// in a power-of-two ring buffer into at most 2 contiguous slices.
std::size_t BuildRingSlices(
    const float* ringData,
    std::size_t ringCapacity,
    std::int64_t validBegin,
    std::int64_t validEnd,
    std::int64_t firstFrame,
    std::size_t tapCount,
    std::size_t channels,
    ContiguousSlice (&slices)[2]) noexcept {
    const std::int64_t windowEnd = firstFrame + static_cast<std::int64_t>(tapCount);
    const std::int64_t effectiveBegin = std::max<std::int64_t>(
        0, std::max<std::int64_t>(validBegin, validEnd - static_cast<std::int64_t>(ringCapacity)));
    const std::int64_t lo = std::max<std::int64_t>(firstFrame, effectiveBegin);
    const std::int64_t hi = std::min<std::int64_t>(windowEnd, validEnd);
    if (lo >= hi) return 0;

    const std::size_t total = static_cast<std::size_t>(hi - lo);
    const std::size_t tapOffset = static_cast<std::size_t>(lo - firstFrame);
    const std::size_t mask = ringCapacity - 1;
    const std::size_t startIdx = static_cast<std::size_t>(lo) & mask;
    const std::size_t untilWrap = ringCapacity - startIdx;

    if (total <= untilWrap) {
        slices[0] = {ringData + startIdx * channels, tapOffset, total};
        return 1;
    }
    slices[0] = {ringData + startIdx * channels, tapOffset, untilWrap};
    slices[1] = {ringData, tapOffset + untilWrap, total - untilWrap};
    return 2;
}

}  // namespace

double HighQualitySinc::Coefficient(double distance) {
    const double index = std::abs(distance) * slow_high_qual_coeffs.increment;
    if (index >= 340237) return 0;
    const auto i = static_cast<unsigned>(index);
    const double t = index - i;
    // Cubic interpolation of the densely sampled filter, not of audio PCM.
    // This avoids the high-frequency error of linear table interpolation.
    const double a = slow_high_qual_coeffs.coeffs[i ? i - 1 : 1];
    const double b = slow_high_qual_coeffs.coeffs[i];
    const double c = slow_high_qual_coeffs.coeffs[i + 1];
    const double d = slow_high_qual_coeffs.coeffs[i + 2];
    return b + .5 * t * (c - a + t * (2 * a - 5 * b + 4 * c - d + t * (3 * (b - c) + d - a)));
}

void HighQualitySinc::SampleContiguous(
    double position,
    double step,
    std::size_t channels,
    const float* frames,
    std::int64_t baseFrame,
    std::size_t frameCount,
    std::span<float> out) {
    ValidateRequest(position, step, channels, out);
    if (channels == 0) return;

    const PolyphaseTables& tables = GetTables();
    alignas(32) float sums[kMaxChannels]{};
    const std::int64_t validBegin = baseFrame;
    const std::int64_t validEnd = baseFrame + static_cast<std::int64_t>(frameCount);

    PolyphaseSpec spec{};
    if (TrySelectPolyphase(position, step, tables, spec)) {
        if (frames != nullptr && frameCount > 0) {
            const std::int64_t windowEnd = spec.firstFrame + static_cast<std::int64_t>(spec.tapCount);
            const std::int64_t lo = std::max<std::int64_t>(spec.firstFrame, validBegin);
            const std::int64_t hi = std::min<std::int64_t>(windowEnd, validEnd);
            if (lo < hi) {
                const std::size_t count = static_cast<std::size_t>(hi - lo);
                const std::size_t tapOff = static_cast<std::size_t>(lo - spec.firstFrame);
                const float* pcm = frames + static_cast<std::size_t>(lo - baseFrame) * channels;
                if (spec.exactPhase) {
                    AccumulateSpanExact(pcm, spec.row0 + tapOff, count, channels, sums);
                } else {
                    AccumulateSpanInterp(pcm, spec.row0 + tapOff, spec.row1 + tapOff, spec.alpha, count, channels, sums);
                }
            }
        }
        for (std::size_t c = 0; c < channels; ++c) out[c] = sums[c];
        return;
    }

    // General downsampling path (arbitrary step > 1.0): chunked L2-resident prototype + SIMD.
    const double scale = 1.0 / step;
    const std::int64_t first = static_cast<std::int64_t>(std::ceil(position - 143.0 / scale));
    const std::int64_t last = static_cast<std::int64_t>(std::floor(position + 143.0 / scale));
    alignas(32) float chunkWeights[kChunkTaps];
    double dc = 0.0;

    for (std::int64_t f = first; f <= last; f += static_cast<std::int64_t>(kChunkTaps)) {
        const std::size_t count = static_cast<std::size_t>(
            std::min<std::int64_t>(static_cast<std::int64_t>(kChunkTaps), last - f + 1));
        dc += ComputeProtoWeightsChunk(tables.proto, f, count, position, scale, chunkWeights);
        if (frames != nullptr && frameCount > 0) {
            const std::int64_t lo = std::max<std::int64_t>(f, validBegin);
            const std::int64_t hi = std::min<std::int64_t>(f + static_cast<std::int64_t>(count), validEnd);
            if (lo < hi) {
                const std::size_t spanCount = static_cast<std::size_t>(hi - lo);
                const std::size_t tapOff = static_cast<std::size_t>(lo - f);
                const float* pcm = frames + static_cast<std::size_t>(lo - baseFrame) * channels;
                AccumulateSpanExact(pcm, chunkWeights + tapOff, spanCount, channels, sums);
            }
        }
    }

    const float invDc = (dc != 0.0) ? static_cast<float>(1.0 / dc) : 0.0f;
    for (std::size_t c = 0; c < channels; ++c) out[c] = sums[c] * invDc;
}

void HighQualitySinc::SampleRing(
    double position,
    double step,
    std::size_t channels,
    const float* ringData,
    std::size_t ringCapacity,
    std::int64_t validBegin,
    std::int64_t validEnd,
    std::span<float> out) {
    ValidateRequest(position, step, channels, out);
    if (ringCapacity == 0 || (ringCapacity & (ringCapacity - 1)) != 0) {
        throw std::runtime_error("Invalid sinc ring buffer capacity");
    }
    if (channels == 0) return;

    const PolyphaseTables& tables = GetTables();
    alignas(32) float sums[kMaxChannels]{};

    PolyphaseSpec spec{};
    if (TrySelectPolyphase(position, step, tables, spec)) {
        if (ringData != nullptr && validEnd > validBegin) {
            ContiguousSlice slices[2];
            const std::size_t numSlices = BuildRingSlices(
                ringData, ringCapacity, validBegin, validEnd, spec.firstFrame, spec.tapCount, channels, slices);
            for (std::size_t s = 0; s < numSlices; ++s) {
                if (spec.exactPhase) {
                    AccumulateSpanExact(slices[s].pcm, spec.row0 + slices[s].tapOffset, slices[s].count, channels, sums);
                } else {
                    AccumulateSpanInterp(
                        slices[s].pcm,
                        spec.row0 + slices[s].tapOffset,
                        spec.row1 + slices[s].tapOffset,
                        spec.alpha,
                        slices[s].count,
                        channels,
                        sums);
                }
            }
        }
        for (std::size_t c = 0; c < channels; ++c) out[c] = sums[c];
        return;
    }

    // General downsampling path (arbitrary step > 1.0): chunked L2-resident prototype + SIMD.
    const double scale = 1.0 / step;
    const std::int64_t first = static_cast<std::int64_t>(std::ceil(position - 143.0 / scale));
    const std::int64_t last = static_cast<std::int64_t>(std::floor(position + 143.0 / scale));
    alignas(32) float chunkWeights[kChunkTaps];
    double dc = 0.0;

    for (std::int64_t f = first; f <= last; f += static_cast<std::int64_t>(kChunkTaps)) {
        const std::size_t count = static_cast<std::size_t>(
            std::min<std::int64_t>(static_cast<std::int64_t>(kChunkTaps), last - f + 1));
        dc += ComputeProtoWeightsChunk(tables.proto, f, count, position, scale, chunkWeights);
        if (ringData != nullptr && validEnd > validBegin) {
            ContiguousSlice slices[2];
            const std::size_t numSlices = BuildRingSlices(
                ringData, ringCapacity, validBegin, validEnd, f, count, channels, slices);
            for (std::size_t s = 0; s < numSlices; ++s) {
                AccumulateSpanExact(slices[s].pcm, chunkWeights + slices[s].tapOffset, slices[s].count, channels, sums);
            }
        }
    }

    const float invDc = (dc != 0.0) ? static_cast<float>(1.0 / dc) : 0.0f;
    for (std::size_t c = 0; c < channels; ++c) out[c] = sums[c] * invDc;
}

void HighQualitySinc::SampleCallback(
    double position,
    double step,
    std::size_t channels,
    const float* (*getFrame)(void*, std::int64_t),
    void* ctx,
    std::span<float> out) {
    ValidateRequest(position, step, channels, out);
    if (channels == 0) return;

    const PolyphaseTables& tables = GetTables();
    alignas(32) float sums[kMaxChannels]{};

    PolyphaseSpec spec{};
    if (TrySelectPolyphase(position, step, tables, spec)) {
        for (std::size_t t = 0; t < spec.tapCount; ++t) {
            if (const float* frame = getFrame(ctx, spec.firstFrame + static_cast<std::int64_t>(t))) {
                const float w = spec.exactPhase
                                    ? spec.row0[t]
                                    : (spec.row0[t] + spec.alpha * (spec.row1[t] - spec.row0[t]));
                for (std::size_t c = 0; c < channels; ++c) {
                    sums[c] += frame[c] * w;
                }
            }
        }
        for (std::size_t c = 0; c < channels; ++c) out[c] = sums[c];
        return;
    }

    const double scale = 1.0 / step;
    const std::int64_t first = static_cast<std::int64_t>(std::ceil(position - 143.0 / scale));
    const std::int64_t last = static_cast<std::int64_t>(std::floor(position + 143.0 / scale));
    alignas(32) float chunkWeights[kChunkTaps];
    double dc = 0.0;

    for (std::int64_t f = first; f <= last; f += static_cast<std::int64_t>(kChunkTaps)) {
        const std::size_t count = static_cast<std::size_t>(
            std::min<std::int64_t>(static_cast<std::int64_t>(kChunkTaps), last - f + 1));
        dc += ComputeProtoWeightsChunk(tables.proto, f, count, position, scale, chunkWeights);
        for (std::size_t i = 0; i < count; ++i) {
            if (const float* frame = getFrame(ctx, f + static_cast<std::int64_t>(i))) {
                const float w = chunkWeights[i];
                for (std::size_t c = 0; c < channels; ++c) {
                    sums[c] += frame[c] * w;
                }
            }
        }
    }

    const float invDc = (dc != 0.0) ? static_cast<float>(1.0 / dc) : 0.0f;
    for (std::size_t c = 0; c < channels; ++c) out[c] = sums[c] * invDc;
}

}  // namespace spatial
