// SPDX-License-Identifier: Apache-2.0
#include "native_scene.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <numbers>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void Expect(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

spatial::SpeakerLayout Layout714() {
    const auto canonical = spatial::Canonical916Layout();
    spatial::SpeakerLayout layout;
    layout.name = L"7.1.4";
    constexpr std::size_t indices[]{0, 1, 2, 3, 4, 5, 6, 7, 10, 11, 14, 15};
    for (const auto idx : indices) layout.speakers.push_back(canonical.speakers[idx]);
    return layout;
}

spatial::NativePacket MakeSingleObjectPacket(
    std::uint64_t stream,
    std::uint64_t sequence,
    std::uint32_t frames,
    std::uint32_t candidateId,
    std::uint32_t type,
    std::uint32_t flags,
    float x,
    float y,
    float z,
    float gain,
    const std::vector<float>& pcm) {
    Expect(pcm.size() == frames, "PCM length mismatch");
    spatial::NativePacket p;
    p.header.stream = stream;
    p.header.sequence = sequence;
    p.header.captureNs = 1 + sequence * 10'000'000ULL;
    p.header.sampleRate = 48000;
    p.header.objects = 1;
    p.header.frames = frames;
    p.header.flags = 0;
    p.header.bytes = 32 + frames * 4;
    p.properties.push_back({candidateId, frames, type, flags, x, y, z, gain});
    p.planar = pcm;
    return p;
}

// Compute Hann-windowed DFT magnitude at target frequency (Hz) on a mono channel.
double HannDftMagnitude(const std::vector<float>& samples, double sampleRate, double freqHz) {
    const std::size_t n = samples.size();
    double re = 0.0;
    double im = 0.0;
    const double twoPi = 2.0 * std::numbers::pi;
    for (std::size_t k = 0; k < n; ++k) {
        const double w = 0.5 * (1.0 - std::cos(twoPi * static_cast<double>(k) / static_cast<double>(n - 1)));
        const double angle = twoPi * freqHz * static_cast<double>(k) / sampleRate;
        const double v = static_cast<double>(samples[k]) * w;
        re += v * std::cos(angle);
        im -= v * std::sin(angle);
    }
    return std::hypot(re, im);
}

void Append(std::vector<float>& dst, const std::vector<float>& src) {
    dst.insert(dst.end(), src.begin(), src.end());
}

void TestGainFadeRampAndSidebands() {
    constexpr std::uint32_t kPackets = 20;
    constexpr std::uint32_t kFrames = 480;
    constexpr double kSampleRate = 48000.0;
    constexpr double kFreqHz = 1000.0;
    constexpr std::size_t kChannels = 12;
    constexpr std::size_t kLookahead = 512;
    constexpr std::size_t kFrontCenter = 2;

    spatial::NativeSpatialScene scene(Layout714());
    std::vector<float> rendered;
    rendered.reserve((kPackets * kFrames + kLookahead) * kChannels);

    std::vector<float> sineAll(kPackets * kFrames);
    for (std::size_t i = 0; i < sineAll.size(); ++i) {
        sineAll[i] = static_cast<float>(std::sin(2.0 * std::numbers::pi * kFreqHz * static_cast<double>(i) / kSampleRate));
    }

    for (std::uint32_t p = 0; p < kPackets; ++p) {
        const float gain = 0.05f * static_cast<float>(p + 1);
        const std::uint32_t flags = (p == 0) ? 7U : 2U;
        std::vector<float> pcm(sineAll.begin() + p * kFrames, sineAll.begin() + (p + 1) * kFrames);
        auto out = scene.Render(MakeSingleObjectPacket(1, p, kFrames, 1, 1, flags, 0.0f, 0.0f, -1.0f, gain, pcm));
        Append(rendered, out);
    }
    Append(rendered, scene.FlushStream(1));
    Expect(rendered.size() == (kPackets * kFrames + kLookahead) * kChannels, "Unexpected rendered size");

    // Extract Front Center channel after the 512-frame lookahead delay.
    std::vector<float> fc(kPackets * kFrames);
    for (std::size_t i = 0; i < fc.size(); ++i) {
        fc[i] = rendered[(kLookahead + i) * kChannels + kFrontCenter];
    }

    // Verify per-sample linear gain ramp across every packet.
    double maxErr = 0.0;
    for (std::uint32_t p = 0; p < kPackets; ++p) {
        const double gPrev = (p == 0) ? 0.05 : 0.05 * static_cast<double>(p);
        const double gCurr = 0.05 * static_cast<double>(p + 1);
        for (std::uint32_t f = 0; f < kFrames; ++f) {
            const std::size_t idx = static_cast<std::size_t>(p) * kFrames + f;
            const double expectedGain = (p == 0) ? gCurr : (gPrev + (gCurr - gPrev) * (static_cast<double>(f) / kFrames));
            const double expectedSample = static_cast<double>(sineAll[idx]) * expectedGain;
            maxErr = std::max(maxErr, std::abs(static_cast<double>(fc[idx]) - expectedSample));
        }
    }
    Expect(maxErr < 1e-5, "Per-sample gain ramp error too large: " + std::to_string(maxErr));

    // Verify smooth packet-boundary transitions on a DC-probe equivalent:
    // check that the recovered envelope does not jump by a full 0.05 step at packet boundaries.
    for (std::uint32_t p = 1; p < kPackets; ++p) {
        const std::size_t boundary = static_cast<std::size_t>(p) * kFrames;
        // At 1 kHz / 48 kHz, period is 48 samples, so sin(boundary + 12) == +1.0 and sin(boundary - 36) == +1.0.
        // Packet 0 is constant at 0.05 (MetadataBegin), so boundary 1 only ramps for the 12 frames after boundary;
        // subsequent boundaries ramp continuously across all 48 frames.
        const double peakBefore = fc[boundary - 36];
        const double peakAfter = fc[boundary + 12];
        const double rampFrames = (p == 1) ? 12.0 : 48.0;
        const double expectedDelta = 0.05 * (rampFrames / static_cast<double>(kFrames));
        Expect(std::abs((peakAfter - peakBefore) - expectedDelta) < 1e-4,
               "Discontinuous gain transition across packet boundary " + std::to_string(p));
    }

    // Verify packet-rate sideband suppression (100 Hz packet rate -> 1.1, 1.2, 1.3 kHz sidebands).
    const double magCarrier = HannDftMagnitude(fc, kSampleRate, 1000.0);
    const double mag1100 = HannDftMagnitude(fc, kSampleRate, 1100.0);
    const double mag1200 = HannDftMagnitude(fc, kSampleRate, 1200.0);
    const double mag1300 = HannDftMagnitude(fc, kSampleRate, 1300.0);
    Expect(magCarrier > 0.0, "Carrier magnitude must be positive");

    const double dbc1100 = 20.0 * std::log10(mag1100 / magCarrier);
    const double dbc1200 = 20.0 * std::log10(mag1200 / magCarrier);
    const double dbc1300 = 20.0 * std::log10(mag1300 / magCarrier);
    Expect(dbc1100 < -75.0, "1.1 kHz zipper sideband not suppressed: " + std::to_string(dbc1100) + " dBc");
    Expect(dbc1200 < -95.0, "1.2 kHz zipper sideband not suppressed: " + std::to_string(dbc1200) + " dBc");
    Expect(dbc1300 < -105.0, "1.3 kHz zipper sideband not suppressed: " + std::to_string(dbc1300) + " dBc");
}

void TestMetadataBeginImmediateGain() {
    constexpr std::uint32_t kFrames = 480;
    constexpr std::size_t kChannels = 12;
    constexpr std::size_t kLookahead = 512;
    constexpr std::size_t kFrontCenter = 2;

    spatial::NativeSpatialScene scene(Layout714());
    std::vector<float> ones(kFrames, 1.0f);
    std::vector<float> rendered;
    Append(rendered, scene.Render(MakeSingleObjectPacket(1, 0, kFrames, 1, 1, 7U, 0.0f, 0.0f, -1.0f, 0.25f, ones)));
    Append(rendered, scene.FlushStream(1));

    for (std::uint32_t f = 0; f < kFrames; ++f) {
        const float got = rendered[(kLookahead + f) * kChannels + kFrontCenter];
        Expect(std::abs(got - 0.25f) < 1e-6f,
               "MetadataBegin must apply initial gain immediately at frame " + std::to_string(f));
    }
}

void TestParkedObjectRestartImmediateGain() {
    constexpr std::uint32_t kFrames = 480;
    constexpr std::size_t kChannels = 12;
    constexpr std::size_t kLookahead = 512;
    constexpr std::size_t kFrontCenter = 2;

    spatial::NativeSpatialScene scene(Layout714());
    std::vector<float> ones(kFrames, 1.0f);
    std::vector<float> zeros(kFrames, 0.0f);
    std::vector<float> rendered;

    // Packet 0: active at gain 0.8
    Append(rendered, scene.Render(MakeSingleObjectPacket(1, 0, kFrames, 1, 1, 7U, 0.0f, 0.0f, -1.0f, 0.8f, ones)));
    // Packet 1: parked sentinel (zero pos, zero gain, zero PCM)
    Append(rendered, scene.Render(MakeSingleObjectPacket(1, 1, kFrames, 1, 1, 6U, 0.0f, 0.0f, 0.0f, 0.0f, zeros)));
    // Packet 2: restart at gain 0.3
    Append(rendered, scene.Render(MakeSingleObjectPacket(1, 2, kFrames, 1, 1, 6U, 0.0f, 0.0f, -1.0f, 0.3f, ones)));
    Append(rendered, scene.FlushStream(1));

    Expect(scene.Stats().parkedObjectBlocks == 1, "Expected 1 parked object block");
    Expect(scene.Stats().parkedObjectRestarts == 1, "Expected 1 parked object restart");

    for (std::uint32_t f = 0; f < kFrames; ++f) {
        const float p1 = rendered[(kLookahead + kFrames + f) * kChannels + kFrontCenter];
        Expect(p1 == 0.0f, "Parked packet must be silent");
        const float p2 = rendered[(kLookahead + 2 * kFrames + f) * kChannels + kFrontCenter];
        Expect(std::abs(p2 - 0.3f) < 1e-6f,
               "Parked-object restart must apply gain immediately at frame " + std::to_string(f));
    }
}

void TestBreakRenderingResumeImmediateGain() {
    constexpr std::uint32_t kFrames = 480;
    constexpr std::size_t kChannels = 12;
    constexpr std::size_t kLookahead = 512;
    constexpr std::size_t kFrontCenter = 2;

    spatial::NativeSpatialScene scene(Layout714());
    std::vector<float> ones(kFrames, 1.0f);

    (void)scene.Render(MakeSingleObjectPacket(1, 0, kFrames, 1, 1, 7U, 0.0f, 0.0f, -1.0f, 0.25f, ones));
    (void)scene.BreakRendering(1);

    std::vector<float> resumed;
    Append(resumed, scene.Render(MakeSingleObjectPacket(1, 1, kFrames, 1, 1, 2U, 0.0f, 0.0f, -1.0f, 0.75f, ones)));
    Append(resumed, scene.FlushStream(1));

    for (std::uint32_t f = 0; f < kFrames; ++f) {
        const float got = resumed[(kLookahead + f) * kChannels + kFrontCenter];
        Expect(std::abs(got - 0.75f) < 1e-6f,
               "BreakRendering resume must apply gain immediately at frame " + std::to_string(f));
    }
}

void TestSingleFramePackets() {
    constexpr std::size_t kChannels = 12;
    constexpr std::size_t kLookahead = 512;
    constexpr std::size_t kFrontCenter = 2;

    spatial::NativeSpatialScene scene(Layout714());
    std::vector<float> one{1.0f};
    std::vector<float> rendered;

    // Packet 0 (MetadataBegin): immediate gain 0.2
    Append(rendered, scene.Render(MakeSingleObjectPacket(1, 0, 1, 1, 1, 7U, 0.0f, 0.0f, -1.0f, 0.2f, one)));
    // Packet 1 (continuing, frames == 1): ramp from 0.2 to 0.6 over 1 frame -> sample 0 is 0.2, completes at boundary
    Append(rendered, scene.Render(MakeSingleObjectPacket(1, 1, 1, 1, 1, 2U, 0.0f, 0.0f, -1.0f, 0.6f, one)));
    // Packet 2 (continuing, frames == 1): initial captures 0.6, target 0.6 -> sample 0 is 0.6
    Append(rendered, scene.Render(MakeSingleObjectPacket(1, 2, 1, 1, 1, 2U, 0.0f, 0.0f, -1.0f, 0.6f, one)));
    // Packet 3 (continuing, frames == 1): ramp from 0.6 to 1.0 over 1 frame -> sample 0 is 0.6
    Append(rendered, scene.Render(MakeSingleObjectPacket(1, 3, 1, 1, 1, 2U, 0.0f, 0.0f, -1.0f, 1.0f, one)));
    // Packet 4 (continuing, frames == 1): initial captures 1.0, target 1.0 -> sample 0 is 1.0
    Append(rendered, scene.Render(MakeSingleObjectPacket(1, 4, 1, 1, 1, 2U, 0.0f, 0.0f, -1.0f, 1.0f, one)));
    Append(rendered, scene.FlushStream(1));

    const float expected[]{0.2f, 0.2f, 0.6f, 0.6f, 1.0f};
    for (std::size_t i = 0; i < 5; ++i) {
        const float got = rendered[(kLookahead + i) * kChannels + kFrontCenter];
        Expect(std::abs(got - expected[i]) < 1e-6f,
               "Single-frame packet " + std::to_string(i) + " mismatch: got " + std::to_string(got) +
                   ", want " + std::to_string(expected[i]));
    }
}

void TestConstantGainInvariant() {
    constexpr std::uint32_t kFrames = 480;
    constexpr std::size_t kChannels = 12;
    constexpr std::size_t kLookahead = 512;
    constexpr std::size_t kFrontCenter = 2;

    spatial::NativeSpatialScene scene(Layout714());
    std::vector<float> ones(kFrames, 1.0f);
    std::vector<float> rendered;

    Append(rendered, scene.Render(MakeSingleObjectPacket(1, 0, kFrames, 1, 1, 7U, 0.0f, 0.0f, -1.0f, 0.5f, ones)));
    Append(rendered, scene.Render(MakeSingleObjectPacket(1, 1, kFrames, 1, 1, 2U, 0.0f, 0.0f, -1.0f, 0.5f, ones)));
    Append(rendered, scene.Render(MakeSingleObjectPacket(1, 2, kFrames, 1, 1, 0U, 0.0f, 0.0f, -1.0f, 0.5f, ones)));
    Append(rendered, scene.FlushStream(1));

    for (std::size_t f = 0; f < 3 * kFrames; ++f) {
        const float got = rendered[(kLookahead + f) * kChannels + kFrontCenter];
        Expect(got == 0.5f, "Constant-gain continuing packet drifted at frame " + std::to_string(f));
    }
}

}  // namespace

int main() {
    try {
        TestGainFadeRampAndSidebands();
        TestMetadataBeginImmediateGain();
        TestParkedObjectRestartImmediateGain();
        TestBreakRenderingResumeImmediateGain();
        TestSingleFramePackets();
        TestConstantGainInvariant();
        std::cout << "native_scene_gain_ramp_tests: all tests passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "native_scene_gain_ramp_tests FAILED: " << e.what() << "\n";
        return 1;
    }
}
