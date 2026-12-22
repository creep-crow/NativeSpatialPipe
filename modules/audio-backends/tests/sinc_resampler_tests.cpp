// SPDX-License-Identifier: Apache-2.0
// Unit, spectral fidelity, and performance regression tests for polyphase SIMD HighQualitySinc.

#include "sinc_resampler.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 2.0 * kPi;

void Expect(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        std::exit(1);
    }
}

// Reference implementation matching the original scalar double-precision HighQualitySinc::Sample.
template <class GetFrame>
void ReferenceSincSample(double position, double step, std::size_t channels, GetFrame get, std::span<float> out) {
    const double scale = std::min(1.0, 1.0 / step);
    const auto first = static_cast<std::int64_t>(std::ceil(position - 143.0 / scale));
    const auto last = static_cast<std::int64_t>(std::floor(position + 143.0 / scale));
    std::array<double, 32> sums{};
    double dc = 0.0;
    for (auto f = first; f <= last; ++f) {
        const double weight = spatial::HighQualitySinc::Coefficient((static_cast<double>(f) - position) * scale) * scale;
        dc += weight;
        if (const float* frame = get(f)) {
            for (std::size_t c = 0; c < channels; ++c) {
                sums[c] += static_cast<double>(frame[c]) * weight;
            }
        }
    }
    for (std::size_t c = 0; c < channels; ++c) {
        out[c] = static_cast<float>(sums[c] / dc);
    }
}

double ToneAmplitude(const std::vector<float>& samples, double sampleRate, double freqHz, std::size_t margin) {
    if (samples.size() <= margin * 2 + 512) return 0.0;
    const std::size_t n = samples.size() - margin * 2;
    double re = 0.0;
    double im = 0.0;
    double wsum = 0.0;
    for (std::size_t k = 0; k < n; ++k) {
        const double phase = kTwoPi * static_cast<double>(k) / static_cast<double>(n - 1);
        const double w = 0.35875 - 0.48829 * std::cos(phase)
            + 0.14128 * std::cos(2.0 * phase) - 0.01168 * std::cos(3.0 * phase);
        const double angle = kTwoPi * freqHz * static_cast<double>(k) / sampleRate;
        const double s = static_cast<double>(samples[margin + k]) * w;
        re += s * std::cos(angle);
        im -= s * std::sin(angle);
        wsum += w;
    }
    return 2.0 * std::hypot(re, im) / wsum;
}

double ToDb(double ratio) {
    return 20.0 * std::log10(std::max(ratio, 1e-12));
}

void TestRadiusAndValidation() {
    for (double step : {0.25, 0.5, 1.0, 1.0001, 1.002, 48000.0 / 44100.0, 2.0, 4.0, 32.0}) {
        const unsigned expected = static_cast<unsigned>(std::ceil(143.0 * std::max(1.0, step)));
        Expect(spatial::HighQualitySinc::Radius(step) == expected,
               "HighQualitySinc::Radius mismatch for step=" + std::to_string(step));
    }

    std::array<float, 4> dummy{};
    auto expectThrows = [](auto&& fn, const std::string& label) {
        bool threw = false;
        try {
            fn();
        } catch (const std::runtime_error&) {
            threw = true;
        }
        Expect(threw, "Expected std::runtime_error for " + label);
    };

    expectThrows([&] {
        spatial::HighQualitySinc::SampleContiguous(std::numeric_limits<double>::quiet_NaN(), 1.0, 2, dummy.data(), 0, 2, dummy);
    }, "NaN position");
    expectThrows([&] {
        spatial::HighQualitySinc::SampleContiguous(0.0, 0.0, 2, dummy.data(), 0, 2, dummy);
    }, "zero step");
    expectThrows([&] {
        spatial::HighQualitySinc::SampleContiguous(0.0, 33.0, 2, dummy.data(), 0, 2, dummy);
    }, "step > 32");
    expectThrows([&] {
        spatial::HighQualitySinc::SampleContiguous(0.0, 1.0, 33, dummy.data(), 0, 2, dummy);
    }, "channels > 32");
    expectThrows([&] {
        spatial::HighQualitySinc::SampleRing(0.0, 1.0, 2, dummy.data(), 100, 0, 2, dummy);
    }, "non-power-of-two ring capacity");

    std::cout << "[Radius & Validation] PASS\n";
}

void TestReferenceAccuracyAndWrap() {
    struct Case {
        const char* name;
        double step;
        std::size_t channels;
    };
    const Case cases[] = {
        {"unity 2ch", 1.0, 2},
        {"clock-servo up 12ch", 0.9998, 12},
        {"clock-servo down 12ch", 1.0002, 12},
        {"48->44.1kHz 2ch", 48000.0 / 44100.0, 2},
        {"48->96kHz 12ch", 0.5, 12},
        {"96->48kHz 8ch", 2.0, 8},
        {"192->48kHz 8ch", 4.0, 8},
        {"16ch ASIO 9.1.6", 0.5, 16},
        {"1ch mono", 1.0, 1},
        {"3ch odd", 0.75, 3},
        {"24ch generic", 1.0, 24},
        {"32ch max", 1.0, 32},
    };

    constexpr std::size_t kRingCap = 2048;
    constexpr std::size_t kRingMask = kRingCap - 1;

    for (const auto& tc : cases) {
        const std::size_t totalFrames = 2048;
        const std::int64_t baseFrame = 1800; // Deliberately crosses ring wrap boundary 2048!
        std::vector<float> linear(totalFrames * tc.channels);
        std::vector<float> ring(kRingCap * tc.channels, 0.0f);

        for (std::size_t f = 0; f < totalFrames; ++f) {
            for (std::size_t c = 0; c < tc.channels; ++c) {
                const double freq = 1000.0 + 370.0 * static_cast<double>(c);
                const float v = static_cast<float>(
                    0.4 * std::sin(kTwoPi * freq * static_cast<double>(f) / 48000.0) +
                    0.2 * std::cos(kTwoPi * 7300.0 * static_cast<double>(f) / 48000.0 + 0.1 * static_cast<double>(c)));
                linear[f * tc.channels + c] = v;
                const std::size_t ringSlot = static_cast<std::size_t>(baseFrame + static_cast<std::int64_t>(f)) & kRingMask;
                ring[ringSlot * tc.channels + c] = v;
            }
        }

        double maxErrContig = 0.0;
        double maxErrRing = 0.0;
        double maxErrCb = 0.0;
        std::array<float, 32> refOut{}, contigOut{}, ringOut{}, cbOut{};

        // Test positions spanning interior, exact phases, fractional phases, boundary edges, and ring wraparound.
        const double testPositions[] = {
            static_cast<double>(baseFrame) + 0.0,
            static_cast<double>(baseFrame) + 12.37,
            static_cast<double>(baseFrame) + 247.0,
            static_cast<double>(baseFrame) + 247.5,
            static_cast<double>(baseFrame) + 248.123456, // right across ring wrap at frame 2048!
            static_cast<double>(baseFrame) + 700.0,
            static_cast<double>(baseFrame) + 700.25,
            static_cast<double>(baseFrame) + 700.7891,
            static_cast<double>(baseFrame) + 1024.0,
            static_cast<double>(baseFrame) + 2040.5, // near end boundary (partial overlap)
        };

        for (double pos : testPositions) {
            ReferenceSincSample(
                pos, tc.step, tc.channels,
                [&](std::int64_t f) -> const float* {
                    if (f < baseFrame || f >= baseFrame + static_cast<std::int64_t>(totalFrames)) return nullptr;
                    return linear.data() + static_cast<std::size_t>(f - baseFrame) * tc.channels;
                },
                std::span<float>(refOut.data(), tc.channels));

            spatial::HighQualitySinc::SampleContiguous(
                pos, tc.step, tc.channels, linear.data(), baseFrame, totalFrames,
                std::span<float>(contigOut.data(), tc.channels));

            spatial::HighQualitySinc::SampleRing(
                pos, tc.step, tc.channels, ring.data(), kRingCap, baseFrame,
                baseFrame + static_cast<std::int64_t>(totalFrames),
                std::span<float>(ringOut.data(), tc.channels));

            spatial::HighQualitySinc::Sample(
                pos, tc.step, tc.channels,
                [&](std::int64_t f) -> const float* {
                    if (f < baseFrame || f >= baseFrame + static_cast<std::int64_t>(totalFrames)) return nullptr;
                    return linear.data() + static_cast<std::size_t>(f - baseFrame) * tc.channels;
                },
                std::span<float>(cbOut.data(), tc.channels));

            for (std::size_t c = 0; c < tc.channels; ++c) {
                maxErrContig = std::max(maxErrContig, std::abs(static_cast<double>(contigOut[c]) - refOut[c]));
                maxErrRing = std::max(maxErrRing, std::abs(static_cast<double>(ringOut[c]) - refOut[c]));
                maxErrCb = std::max(maxErrCb, std::abs(static_cast<double>(cbOut[c]) - refOut[c]));
                // Ring and contiguous must match within float accumulation noise (< 1e-6).
                Expect(std::abs(ringOut[c] - contigOut[c]) < 1e-5f,
                       std::string("SampleRing vs SampleContiguous mismatch in ") + tc.name);
            }
        }

        std::cout << "[Accuracy " << std::left << std::setw(22) << tc.name << "] "
                  << "maxErr(contig)=" << std::scientific << std::setprecision(2) << maxErrContig
                  << " maxErr(ring)=" << maxErrRing << " maxErr(cb)=" << maxErrCb << std::defaultfloat << "\n";
        Expect(maxErrContig < 5e-5, std::string("Contiguous accuracy exceeded tolerance in ") + tc.name);
        Expect(maxErrRing < 5e-5, std::string("Ring accuracy exceeded tolerance in ") + tc.name);
        Expect(maxErrCb < 5e-5, std::string("Callback accuracy exceeded tolerance in ") + tc.name);
    }
}

void TestSpectralFidelity() {
    // 1. 48 kHz -> 44.1 kHz: passband 19 kHz (< 0.1 dB), alias 23 kHz -> 21.1 kHz (> 80 dB)
    {
        constexpr std::size_t totalIn = 8192;
        std::vector<float> in(totalIn * 2);
        for (std::size_t f = 0; f < totalIn; ++f) {
            in[f * 2] = static_cast<float>(0.5 * std::cos(kTwoPi * 19000.0 * static_cast<double>(f) / 48000.0));
            in[f * 2 + 1] = static_cast<float>(0.5 * std::cos(kTwoPi * 23000.0 * static_cast<double>(f) / 48000.0));
        }
        const double step = 48000.0 / 44100.0;
        const std::size_t totalOut = static_cast<std::size_t>(std::floor(totalIn / step));
        std::vector<float> out0(totalOut), out1(totalOut);
        std::array<float, 2> tmp{};
        for (std::size_t n = 0; n < totalOut; ++n) {
            spatial::HighQualitySinc::SampleContiguous(static_cast<double>(n) * step, step, 2, in.data(), 0, totalIn, tmp);
            out0[n] = tmp[0];
            out1[n] = tmp[1];
        }
        const double passDb = ToDb(ToneAmplitude(out0, 44100.0, 19000.0, 400) / 0.5);
        const double aliasRejDb = -ToDb(ToneAmplitude(out1, 44100.0, 21100.0, 400) / 0.5);
        std::cout << "[Spectral 48->44.1kHz] passband=" << std::fixed << std::setprecision(4) << passDb
                  << " dB, aliasRej=" << std::setprecision(2) << aliasRejDb << " dB\n";
        Expect(std::abs(passDb) < 0.1, "48->44.1 kHz passband droop >= 0.1 dB");
        Expect(aliasRejDb > 80.0, "48->44.1 kHz alias rejection <= 80 dB");
    }

    // 2. 48 kHz -> 96 kHz: passband 19 kHz (< 0.1 dB), image 29 kHz (> 80 dB)
    {
        constexpr std::size_t totalIn = 4096;
        std::vector<float> in(totalIn * 2);
        for (std::size_t f = 0; f < totalIn; ++f) {
            const float s = static_cast<float>(0.5 * std::cos(kTwoPi * 19000.0 * static_cast<double>(f) / 48000.0));
            in[f * 2] = s;
            in[f * 2 + 1] = -s;
        }
        const double step = 0.5;
        const std::size_t totalOut = totalIn * 2;
        std::vector<float> out0(totalOut);
        std::array<float, 2> tmp{};
        for (std::size_t n = 0; n < totalOut; ++n) {
            spatial::HighQualitySinc::SampleContiguous(static_cast<double>(n) * step, step, 2, in.data(), 0, totalIn, tmp);
            out0[n] = tmp[0];
        }
        const double passAmp = ToneAmplitude(out0, 96000.0, 19000.0, 600);
        const double imgAmp = ToneAmplitude(out0, 96000.0, 29000.0, 600);
        const double passDb = ToDb(passAmp / 0.5);
        const double imgRejDb = ToDb(passAmp / std::max(imgAmp, 1e-12));
        std::cout << "[Spectral 48->96kHz]   passband=" << std::fixed << std::setprecision(4) << passDb
                  << " dB, imageRej=" << std::setprecision(2) << imgRejDb << " dB\n";
        Expect(std::abs(passDb) < 0.1, "48->96 kHz passband droop >= 0.1 dB");
        Expect(imgRejDb > 80.0, "48->96 kHz image rejection <= 80 dB");
    }

    // 3. 192 kHz -> 48 kHz (4:1 decimation): passband 19 kHz (< 0.1 dB), stopband 40 kHz -> 8 kHz alias (> 80 dB)
    {
        constexpr std::size_t totalIn = 16384;
        std::vector<float> in(totalIn * 2);
        for (std::size_t f = 0; f < totalIn; ++f) {
            in[f * 2] = static_cast<float>(0.5 * std::cos(kTwoPi * 19000.0 * static_cast<double>(f) / 192000.0));
            in[f * 2 + 1] = static_cast<float>(0.5 * std::cos(kTwoPi * 40000.0 * static_cast<double>(f) / 192000.0));
        }
        const double step = 4.0;
        const std::size_t totalOut = totalIn / 4;
        std::vector<float> out0(totalOut), out1(totalOut);
        std::array<float, 2> tmp{};
        for (std::size_t n = 0; n < totalOut; ++n) {
            spatial::HighQualitySinc::SampleContiguous(static_cast<double>(n) * step, step, 2, in.data(), 0, totalIn, tmp);
            out0[n] = tmp[0];
            out1[n] = tmp[1];
        }
        const double passDb = ToDb(ToneAmplitude(out0, 48000.0, 19000.0, 400) / 0.5);
        const double aliasRejDb = -ToDb(ToneAmplitude(out1, 48000.0, 8000.0, 400) / 0.5);
        std::cout << "[Spectral 192->48kHz]  passband=" << std::fixed << std::setprecision(4) << passDb
                  << " dB, aliasRej=" << std::setprecision(2) << aliasRejDb << " dB\n";
        Expect(std::abs(passDb) < 0.1, "192->48 kHz passband droop >= 0.1 dB");
        Expect(aliasRejDb > 80.0, "192->48 kHz alias rejection <= 80 dB");
    }
}

void TestPerformanceRegression() {
    auto benchPolyphase = [](double outRate, double step, std::size_t channels, std::size_t ringFrames, bool useContig) {
        std::vector<float> buf(ringFrames * channels);
        for (std::size_t i = 0; i < buf.size(); ++i) {
            buf[i] = std::sin(static_cast<float>(i) * 0.013f) * 0.5f;
        }
        const std::size_t outFrames = static_cast<std::size_t>(outRate * 0.25);
        std::array<float, 32> out{};
        double sink = 0.0;

        // Warmup
        double pos = 2000.0;
        for (std::size_t n = 0; n < 256; ++n) {
            spatial::HighQualitySinc::SampleRing(pos, step, channels, buf.data(), ringFrames, 0,
                                                 static_cast<std::int64_t>(ringFrames),
                                                 std::span<float>(out.data(), channels));
            pos += step;
        }

        pos = 2000.0;
        const auto t0 = std::chrono::steady_clock::now();
        for (std::size_t n = 0; n < outFrames; ++n) {
            if (useContig) {
                spatial::HighQualitySinc::SampleContiguous(pos, step, channels, buf.data(), 0, ringFrames,
                                                           std::span<float>(out.data(), channels));
            } else {
                spatial::HighQualitySinc::SampleRing(pos, step, channels, buf.data(), ringFrames, 0,
                                                     static_cast<std::int64_t>(ringFrames),
                                                     std::span<float>(out.data(), channels));
            }
            sink += out[0];
            pos += step;
            if (pos > 6000.0) pos -= 4000.0;
        }
        const auto t1 = std::chrono::steady_clock::now();
        if (sink == 123456789.0) std::cout << sink;
        const double elapsedSec = std::chrono::duration<double>(t1 - t0).count();
        const double audioSec = static_cast<double>(outFrames) / outRate;
        return (elapsedSec / audioSec) * 100.0;
    };

    auto benchStridedReference = [](double outRate, double step, std::size_t channels, std::size_t ringFrames) {
        const std::size_t mask = ringFrames - 1;
        std::vector<float> buf(ringFrames * channels);
        for (std::size_t i = 0; i < buf.size(); ++i) {
            buf[i] = std::sin(static_cast<float>(i) * 0.013f) * 0.5f;
        }
        const std::size_t outFrames = static_cast<std::size_t>(outRate * 0.05);
        std::array<float, 32> out{};
        double sink = 0.0;
        double pos = 2000.0;
        const auto t0 = std::chrono::steady_clock::now();
        for (std::size_t n = 0; n < outFrames; ++n) {
            ReferenceSincSample(
                pos, step, channels,
                [&](std::int64_t f) noexcept -> const float* {
                    return buf.data() + (static_cast<std::size_t>(f) & mask) * channels;
                },
                std::span<float>(out.data(), channels));
            sink += out[0];
            pos += step;
            if (pos > 6000.0) pos -= 4000.0;
        }
        const auto t1 = std::chrono::steady_clock::now();
        if (sink == 123456789.0) std::cout << sink;
        const double elapsedSec = std::chrono::duration<double>(t1 - t0).count();
        const double audioSec = static_cast<double>(outFrames) / outRate;
        return (elapsedSec / audioSec) * 100.0;
    };

    const double pcm192New = benchPolyphase(48000.0, 4.0, 8, 8192, false);
    const double pcm192Old = benchStridedReference(48000.0, 4.0, 8, 8192);
    const double asio96New = benchPolyphase(96000.0, 0.5, 12, 16384, true);
    const double asio96Old = benchStridedReference(96000.0, 0.5, 12, 16384);

    std::cout << std::fixed << std::setprecision(2)
              << "[Perf 192kHz 8ch PCM]  polyphase=" << pcm192New << "% core vs strided=" << pcm192Old
              << "% core (" << (pcm192Old / std::max(pcm192New, 0.001)) << "x speedup)\n"
              << "[Perf 96kHz 12ch ASIO] polyphase=" << asio96New << "% core vs strided=" << asio96Old
              << "% core (" << (asio96Old / std::max(asio96New, 0.001)) << "x speedup)\n";

    Expect(pcm192New < 15.0, "192 kHz 8ch PCM ingress exceeded 15% of 1 CPU core");
    Expect(asio96New < 10.0, "ASIO 7.1.4 96 kHz exceeded 10% of 1 CPU core");
    Expect(pcm192Old / std::max(pcm192New, 0.001) >= 5.0,
           "Expected >= 5x speedup over strided reference at 192 kHz 8ch");
    Expect(asio96Old / std::max(asio96New, 0.001) >= 5.0,
           "Expected >= 5x speedup over strided reference at 96 kHz 12ch");
}

}  // namespace

int main(int argc, char** argv) {
    bool runDeterministic = true;
    bool runBenchmark = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg == "--deterministic") {
            runDeterministic = true;
            runBenchmark = false;
        } else if (arg == "--benchmark" || arg == "--bench") {
            runBenchmark = true;
        } else if (arg == "--benchmark-only") {
            runDeterministic = false;
            runBenchmark = true;
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: sinc_resampler_tests [--deterministic | --benchmark | --benchmark-only]\n";
            return 0;
        } else {
            std::cerr << "Unknown argument: " << arg
                      << "\nUsage: sinc_resampler_tests [--deterministic | --benchmark | --benchmark-only]\n";
            return 2;
        }
    }

    if (runDeterministic) {
        TestRadiusAndValidation();
        TestReferenceAccuracyAndWrap();
        TestSpectralFidelity();
    }
    if (runBenchmark) {
        TestPerformanceRegression();
    }

    std::cout << (runBenchmark ? "ALL SINC RESAMPLER TESTS PASSED\n"
                               : "ALL SINC RESAMPLER DETERMINISTIC TESTS PASSED\n");
    return 0;
}
