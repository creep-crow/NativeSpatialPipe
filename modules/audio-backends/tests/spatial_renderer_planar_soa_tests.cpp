// SPDX-License-Identifier: Apache-2.0
#include "metadata_renderer.h"
#include "native_scene.h"
#include "spatial_renderer_c.h"
#include "speaker_layout.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <new>
#include <numbers>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

thread_local bool gCountAllocations = false;
thread_local std::uint64_t gAllocationCount = 0;

struct ScopedAllocCounter {
    ScopedAllocCounter() {
        gAllocationCount = 0;
        gCountAllocations = true;
    }
    ~ScopedAllocCounter() {
        gCountAllocations = false;
    }
    std::uint64_t Count() const { return gAllocationCount; }
};

void Expect(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

spatial::SpeakerLayout Layout714() {
    const auto canonical = spatial::Canonical916Layout();
    spatial::SpeakerLayout layout;
    layout.name = L"7.1.4";
    constexpr std::size_t indices[]{0, 1, 2, 3, 6, 7, 4, 5, 10, 11, 14, 15};
    for (const auto idx : indices) layout.speakers.push_back(canonical.speakers[idx]);
    return layout;
}

spatial::SpeakerLayout Layout512() {
    const auto canonical = spatial::Canonical916Layout();
    spatial::SpeakerLayout layout;
    layout.name = L"5.1.2";
    constexpr std::size_t indices[]{0, 1, 2, 3, 6, 7, 10, 11};
    for (const auto idx : indices) layout.speakers.push_back(canonical.speakers[idx]);
    return layout;
}

spatial::SpeakerLayout LayoutStereo() {
    const auto canonical = spatial::Canonical916Layout();
    spatial::SpeakerLayout layout;
    layout.name = L"2.0";
    layout.speakers.push_back(canonical.speakers[0]);
    layout.speakers.push_back(canonical.speakers[1]);
    return layout;
}

void TestPanAdmOarPointEquivalenceAndZeroAlloc() {
    for (const auto& layout : {Layout714(), Layout512(), spatial::Canonical916Layout(), LayoutStereo()}) {
        std::array<float, 16> flat{};
        // Warm up thread_local cache for this layout.
        const std::size_t count = spatial::PanAdmOarPointInto(layout, 0.0, 0.0, 0.0, flat);
        Expect(count == layout.speakers.size(), "PanAdmOarPointInto returned wrong speaker count");

        // Verify zero heap allocations on steady-state PanAdmOarPointInto calls.
        {
            ScopedAllocCounter allocs;
            for (int ix = -4; ix <= 4; ++ix) {
                for (int iy = -4; iy <= 4; ++iy) {
                    for (int iz = 0; iz <= 4; ++iz) {
                        const double x = static_cast<double>(ix) / 4.0;
                        const double y = static_cast<double>(iy) / 4.0;
                        const double z = static_cast<double>(iz) / 4.0;
                        spatial::PanAdmOarPointInto(layout, x, y, z, flat);
                    }
                }
            }
            Expect(allocs.Count() == 0,
                   "PanAdmOarPointInto allocated " + std::to_string(allocs.Count()) + " times");
        }

        // Verify numerical equivalence against PanAdmOarPoint.
        for (int ix = -4; ix <= 4; ++ix) {
            for (int iy = -4; iy <= 4; ++iy) {
                for (int iz = 0; iz <= 2; ++iz) {
                    const double x = static_cast<double>(ix) / 4.0;
                    const double y = static_cast<double>(iy) / 4.0;
                    const double z = static_cast<double>(iz) / 2.0;
                    spatial::PanAdmOarPointInto(layout, x, y, z, flat);
                    const auto vec = spatial::PanAdmOarPoint(layout, x, y, z);
                    Expect(vec.size() == count, "PanAdmOarPoint size mismatch");
                    for (std::size_t c = 0; c < count; ++c) {
                        Expect(std::abs(static_cast<double>(flat[c]) - vec[c]) <= 1e-7,
                               "PanAdmOarPointInto mismatch with PanAdmOarPoint");
                    }
                }
            }
        }
    }
}

void TestZeroHeapAllocationsSteadyState(std::uint32_t objects) {
    constexpr std::uint32_t kFrames = 480;
    constexpr std::uint32_t kChannels = 12;
    void* handle = nsp_spatial_create_layout(714);
    Expect(handle != nullptr, "nsp_spatial_create_layout failed");

    std::vector<spatial::NativeProperty> props(objects);
    std::vector<float> planar(static_cast<std::size_t>(objects) * kFrames);
    std::vector<float> output(static_cast<std::size_t>(kFrames) * kChannels);

    for (std::uint32_t o = 0; o < objects; ++o) {
        const bool isBed = (objects >= 12 && o < 4);
        const std::uint32_t type = isBed ? (1U << (o + 1)) : 1U;
        const float angle = 2.0f * static_cast<float>(std::numbers::pi) * static_cast<float>(o) / static_cast<float>(objects);
        props[o] = {o + 1, kFrames, type, 7U, 0.7f * std::cos(angle), 0.25f, -0.7f * std::sin(angle), 0.5f};
        for (std::uint32_t f = 0; f < kFrames; ++f) {
            planar[static_cast<std::size_t>(o) * kFrames + f] =
                0.01f * std::sin(0.05f * static_cast<float>(f + o));
        }
    }

    // Stream initialization (first 2 packets warm up stream, renderer, and panner cache).
    Expect(nsp_spatial_process(handle, 0, objects, kFrames, props.data(), planar.data(), output.data()) == 0,
           "Warmup packet 0 failed");
    for (auto& pr : props) pr.flags = 6U;
    Expect(nsp_spatial_process(handle, 1, objects, kFrames, props.data(), planar.data(), output.data()) == 0,
           "Warmup packet 1 failed");

    // Steady-state calls must perform ZERO heap allocations across moving objects,
    // gain ramps, steady objects, and sequence discontinuity resync.
    {
        ScopedAllocCounter allocs;
        for (std::uint64_t seq = 2; seq < 22; ++seq) {
            const float dt = static_cast<float>(seq) * 0.02f;
            for (std::uint32_t o = 0; o < objects; ++o) {
                if (props[o].type == 1U) {
                    const float angle = 2.0f * static_cast<float>(std::numbers::pi) *
                        static_cast<float>(o) / static_cast<float>(objects) + dt;
                    props[o].x = 0.7f * std::cos(angle);
                    props[o].z = -0.7f * std::sin(angle);
                    props[o].gain = 0.4f + 0.1f * std::sin(dt + static_cast<float>(o));
                }
            }
            const int rc = nsp_spatial_process(handle, seq, objects, kFrames, props.data(), planar.data(), output.data());
            if (rc != 0) throw std::runtime_error(std::string("Steady-state nsp_spatial_process failed: ") + nsp_spatial_error());
        }
        // Trigger a sequence discontinuity resync (seq jump 21 -> 25): still zero allocations.
        for (auto& pr : props) pr.flags = 7U;
        const int rcGap = nsp_spatial_process(handle, 25, objects, kFrames, props.data(), planar.data(), output.data());
        if (rcGap != 0) throw std::runtime_error(std::string("Discontinuity resync failed: ") + nsp_spatial_error());
        const std::uint64_t count = allocs.Count();
        Expect(count == 0,
               "Expected 0 heap allocations in steady-state nsp_spatial_process at " +
                   std::to_string(objects) + " objects, got " + std::to_string(count));
    }

    nsp_spatial_destroy(handle);
}

void TestPlanarVsInterleavedEquivalence() {
    constexpr std::uint32_t kFrames = 480;
    constexpr std::uint32_t kChannels = 12;
    constexpr std::uint32_t kObjects = 8;
    const auto layout = Layout714();

    // 1. Direct MetadataRenderer::ProcessPlanar vs MetadataRenderer::Process (interleaved)
    //    across active ramps, moving objects, bed channels, mid-packet events, and flush.
    {
        spatial::MetadataRenderer ref(layout, 48000, kObjects);
        spatial::MetadataRenderer planarRenderer(layout, 48000, kObjects);

        std::vector<float> refOut(static_cast<std::size_t>(kFrames) * kChannels);
        std::vector<float> planarOut(static_cast<std::size_t>(kFrames) * kChannels);
        std::vector<float> interleaved(static_cast<std::size_t>(kFrames) * kObjects);
        std::vector<std::vector<float>> lanePcm(kObjects, std::vector<float>(kFrames));

        double maxErr = 0.0;
        for (unsigned pkt = 0; pkt < 16; ++pkt) {
            std::fill(interleaved.begin(), interleaved.end(), 0.f);
            std::vector<spatial::MetadataEvent> events;
            std::vector<spatial::MetadataRenderer::PlanarLaneInput> active;
            std::array<bool, kObjects> nz{};

            for (unsigned o = 0; o < kObjects; ++o) {
                for (unsigned f = 0; f < kFrames; ++f) {
                    const float phase = static_cast<float>(pkt * kFrames + f) * (0.01f + 0.003f * static_cast<float>(o));
                    const float sample = 0.1f * std::sin(phase);
                    lanePcm[o][f] = sample;
                    interleaved[static_cast<std::size_t>(f) * kObjects + o] = sample;
                }
                const bool isBed = (o < 2);
                const unsigned flags = spatial::MetadataGain | spatial::MetadataPosition | spatial::MetadataBed |
                    (pkt == 0 ? spatial::MetadataBegin : 0U);
                const float angle = 0.15f * static_cast<float>(pkt) + static_cast<float>(o);
                const float gain = 0.25f + 0.04f * static_cast<float>((pkt + o) % 10);
                events.push_back({0, o, flags, isBed ? static_cast<int>(o) : -1,
                                  0.8f * std::cos(angle), 0.8f * std::sin(angle), 0.3f, gain, kFrames});
                active.push_back({o, lanePcm[o], &nz[o]});
            }
            // Add a mid-packet position & gain change on object 3 at offset 128 on packet 5.
            if (pkt == 5) {
                events.push_back({128, 3, spatial::MetadataPosition | spatial::MetadataGain, -1,
                                  -0.5f, 0.5f, 0.8f, 0.9f, 256});
            }

            ref.Process(interleaved, kFrames, events, refOut);
            planarRenderer.ProcessPlanar(active, kFrames, events, planarOut);

            for (std::size_t i = 0; i < refOut.size(); ++i) {
                maxErr = std::max(maxErr, std::abs(static_cast<double>(refOut[i]) - static_cast<double>(planarOut[i])));
            }
        }

        std::vector<float> refFlush(ref.Period() * kChannels);
        std::vector<float> planarFlush(planarRenderer.Period() * kChannels);
        const unsigned rf = ref.Flush(refFlush);
        const unsigned pf = planarRenderer.Flush(planarFlush);
        Expect(rf == pf, "Flush frame count mismatch between Process and ProcessPlanar");
        for (std::size_t i = 0; i < static_cast<std::size_t>(rf) * kChannels; ++i) {
            maxErr = std::max(maxErr, std::abs(static_cast<double>(refFlush[i]) - static_cast<double>(planarFlush[i])));
        }
        Expect(maxErr <= 1e-5, "ProcessPlanar vs Process max error exceeded 1e-5: " + std::to_string(maxErr));
    }

    // 2. End-to-end nsp_spatial_process (aligned AND unaligned buffers) vs NativeSpatialScene::Render
    //    across active ramps, moving objects, bed channels, candidate-ID collisions,
    //    parked sentinels, and sequence discontinuities.
    {
        spatial::NativeSpatialScene sceneRef(layout);
        void* cAligned = nsp_spatial_create_layout(714);
        void* cUnaligned = nsp_spatial_create_layout(714);
        Expect(cAligned != nullptr && cUnaligned != nullptr, "Failed to create C spatial renderers");

        double maxErr = 0.0;
        const std::vector<std::uint64_t> seqs{0, 1, 2, 3, 4, 5, 8, 9, 10, 11};
        for (std::size_t step = 0; step < seqs.size(); ++step) {
            const std::uint64_t seq = seqs[step];
            std::vector<spatial::NativeProperty> props;
            std::vector<float> planar;

            auto pushObj = [&](std::uint32_t id, std::uint32_t type, std::uint32_t flags,
                               float x, float y, float z, float gain, float amp, float freq) {
                props.push_back({id, kFrames, type, flags, x, y, z, gain});
                for (std::uint32_t f = 0; f < kFrames; ++f) {
                    const float s = amp * std::sin(freq * static_cast<float>(step * kFrames + f));
                    planar.push_back(s);
                }
            };

            const bool firstOrAfterGap = (step == 0 || seq == 8);
            const std::uint32_t contFlag = firstOrAfterGap ? 7U : 6U;
            // Moving dynamic object with gain ramp
            pushObj(10, 1, contFlag, 0.6f * std::cos(0.3f * static_cast<float>(step)), 0.2f,
                    -0.6f * std::sin(0.3f * static_cast<float>(step)), 0.2f + 0.06f * static_cast<float>(step), 0.2f, 0.04f);
            // Bed channel (FL = type 2)
            pushObj(20, 2, firstOrAfterGap ? 3U : 2U, 0.f, 0.f, 0.f, 0.5f, 0.15f, 0.02f);
            // Parked sentinel on step 3, active otherwise
            if (step == 3) {
                pushObj(30, 1, 6U, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f);
            } else {
                pushObj(30, 1, contFlag, -0.4f, 0.5f, -0.5f, 0.35f, 0.12f, 0.03f);
            }
            // Candidate-ID collision on step 4: one silent collision + one complete snapshot collision
            if (step == 4) {
                pushObj(99, 1, 6U, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f);
                pushObj(99, 1, 7U, 0.5f, 0.1f, -0.5f, 0.4f, 0.1f, 0.07f);
            }

            const std::uint32_t objCount = static_cast<std::uint32_t>(props.size());
            spatial::NativePacket pkt;
            pkt.header.stream = 1;
            pkt.header.sequence = seq;
            pkt.header.captureNs = 1;
            pkt.header.sampleRate = 48000;
            pkt.header.objects = objCount;
            pkt.header.frames = kFrames;
            pkt.header.flags = 0;
            pkt.header.bytes = objCount * (32 + kFrames * 4);
            pkt.properties = props;
            pkt.planar = planar;

            const auto refMix = sceneRef.Render(pkt);

            std::vector<float> outAligned(static_cast<std::size_t>(kFrames) * kChannels);
            Expect(nsp_spatial_process(cAligned, seq, objCount, kFrames, props.data(), planar.data(), outAligned.data()) == 0,
                   std::string("Aligned nsp_spatial_process failed: ") + nsp_spatial_error());

            // Intentionally misalign properties and planar buffers by 1 byte.
            std::vector<std::uint8_t> rawProps(props.size() * sizeof(spatial::NativeProperty) + 1);
            std::memcpy(rawProps.data() + 1, props.data(), props.size() * sizeof(spatial::NativeProperty));
            std::vector<std::uint8_t> rawPlanar(planar.size() * sizeof(float) + 1);
            std::memcpy(rawPlanar.data() + 1, planar.data(), planar.size() * sizeof(float));
            std::vector<float> outUnaligned(static_cast<std::size_t>(kFrames) * kChannels);
            Expect(nsp_spatial_process(cUnaligned, seq, objCount, kFrames,
                                       rawProps.data() + 1, rawPlanar.data() + 1, outUnaligned.data()) == 0,
                   std::string("Unaligned nsp_spatial_process failed: ") + nsp_spatial_error());

            for (std::size_t i = 0; i < refMix.size(); ++i) {
                maxErr = std::max(maxErr, std::abs(static_cast<double>(refMix[i]) - static_cast<double>(outAligned[i])));
                maxErr = std::max(maxErr, std::abs(static_cast<double>(refMix[i]) - static_cast<double>(outUnaligned[i])));
            }
        }

        const auto refTail = sceneRef.FlushStream(1);
        std::vector<float> tailAligned(512 * kChannels);
        std::vector<float> tailUnaligned(512 * kChannels);
        Expect(nsp_spatial_flush(cAligned, tailAligned.data(), 512) == 512, "Aligned flush failed");
        Expect(nsp_spatial_flush(cUnaligned, tailUnaligned.data(), 512) == 512, "Unaligned flush failed");
        for (std::size_t i = 0; i < refTail.size(); ++i) {
            maxErr = std::max(maxErr, std::abs(static_cast<double>(refTail[i]) - static_cast<double>(tailAligned[i])));
            maxErr = std::max(maxErr, std::abs(static_cast<double>(refTail[i]) - static_cast<double>(tailUnaligned[i])));
        }
        Expect(maxErr <= 1e-5, "End-to-end planar vs Render max error exceeded 1e-5: " + std::to_string(maxErr));

        nsp_spatial_destroy(cAligned);
        nsp_spatial_destroy(cUnaligned);
    }
}

void TestFailClosedValidation() {
    constexpr std::uint32_t kFrames = 480;
    constexpr std::uint32_t kChannels = 12;
    std::vector<float> output(kFrames * kChannels);
    std::vector<float> goodPcm(kFrames, 0.1f);
    std::vector<float> nanPcm(kFrames, 0.1f);
    nanPcm[123] = std::numeric_limits<float>::quiet_NaN();

    // 1. Negative gain fails closed and latches failure state.
    {
        void* h = nsp_spatial_create();
        spatial::NativeProperty badGain{1, kFrames, 1, 7, 0.f, 0.f, -1.f, -0.1f};
        Expect(nsp_spatial_process(h, 0, 1, kFrames, &badGain, goodPcm.data(), output.data()) == -1,
               "Negative gain must fail");
        spatial::NativeProperty goodProp{1, kFrames, 1, 7, 0.f, 0.f, -1.f, 0.5f};
        Expect(nsp_spatial_process(h, 1, 1, kFrames, &goodProp, goodPcm.data(), output.data()) == -1,
               "Failed renderer must remain latched");
        Expect(nsp_spatial_flush(h, output.data(), 512) == -1, "Failed renderer flush must fail");
        nsp_spatial_destroy(h);
    }

    // 2. Nonfinite PCM on active object fails closed.
    {
        void* h = nsp_spatial_create();
        spatial::NativeProperty prop{1, kFrames, 1, 7, 0.f, 0.f, -1.f, 0.5f};
        Expect(nsp_spatial_process(h, 0, 1, kFrames, &prop, nanPcm.data(), output.data()) == -1,
               "Nonfinite active PCM must fail");
        nsp_spatial_destroy(h);
    }

    // 3. Nonfinite PCM on unknown-type object fails closed.
    {
        void* h = nsp_spatial_create();
        spatial::NativeProperty prop{1, kFrames, 0x123456U, 7, 0.f, 0.f, -1.f, 0.5f};
        Expect(nsp_spatial_process(h, 0, 1, kFrames, &prop, nanPcm.data(), output.data()) == -1,
               "Nonfinite PCM on unknown-type object must fail");
        nsp_spatial_destroy(h);
    }

    // 4. Nonfinite PCM on unknown-state object fails closed.
    {
        void* h = nsp_spatial_create();
        spatial::NativeProperty prop{1, kFrames, 1, 0, 0.f, 0.f, -1.f, 0.5f};
        Expect(nsp_spatial_process(h, 0, 1, kFrames, &prop, nanPcm.data(), output.data()) == -1,
               "Nonfinite PCM on unknown-state object must fail");
        nsp_spatial_destroy(h);
    }

    // 5. Mismatched property.frames and nonfinite coordinates fail closed.
    {
        void* h = nsp_spatial_create();
        spatial::NativeProperty badFrames{1, kFrames - 1, 1, 7, 0.f, 0.f, -1.f, 0.5f};
        Expect(nsp_spatial_process(h, 0, 1, kFrames, &badFrames, goodPcm.data(), output.data()) == -1,
               "Mismatched property.frames must fail");
        nsp_spatial_destroy(h);

        void* h2 = nsp_spatial_create();
        spatial::NativeProperty nanCoord{1, kFrames, 1, 7, std::numeric_limits<float>::infinity(), 0.f, -1.f, 0.5f};
        Expect(nsp_spatial_process(h2, 0, 1, kFrames, &nanCoord, goodPcm.data(), output.data()) == -1,
               "Nonfinite coordinate must fail");
        nsp_spatial_destroy(h2);
    }

    // 6. C ABI version remains 1.
    Expect(nsp_spatial_abi() == 1, "C ABI version must remain 1");
}

void TestOverlappingInputOutputBuffers() {
    constexpr std::uint32_t kFrames = 512;
    constexpr std::uint32_t kChannels = 12;
    constexpr std::size_t kOutSamples = static_cast<std::size_t>(kFrames) * kChannels;
    // Single active FL bed object (type = 2, flags = 3: create + gain, gain = 1.0).
    const spatial::NativeProperty flProp{1, kFrames, 2, 3, 0.f, 0.f, 0.f, 1.0f};

    // Reference non-overlapping impulse run.
    std::vector<float> refPlanar(kFrames, 0.f);
    refPlanar[0] = 0.75f;
    refPlanar[255] = -0.5f;
    refPlanar[511] = 0.25f;
    std::vector<float> refOut(kOutSamples, 1.f);
    std::vector<float> refTail(kOutSamples, 0.f);
    {
        void* h = nsp_spatial_create_layout(714);
        Expect(h != nullptr, "Reference overlap renderer creation failed");
        Expect(nsp_spatial_process(h, 0, 1, kFrames, &flProp, refPlanar.data(), refOut.data()) == 0,
               "Reference overlap process failed");
        Expect(nsp_spatial_flush(h, refTail.data(), kFrames) == static_cast<int>(kFrames),
               "Reference overlap flush failed");
        nsp_spatial_destroy(h);
    }
    // Sanity check: the FL channel (index 0) carries the impulse in the flushed tail.
    Expect(std::abs(refTail[0] - 0.75f) < 1e-6f &&
               std::abs(refTail[255 * kChannels] - (-0.5f)) < 1e-6f &&
               std::abs(refTail[511 * kChannels] - 0.25f) < 1e-6f,
           "Reference FL impulse missing from flushed tail");

    struct OverlapCase {
        const char* name;
        std::size_t planarOffset;
        std::size_t outputOffset;
    };
    const OverlapCase cases[] = {
        {"full_overlap_same_buffer", 0, 0},
        {"partial_overlap_output_before_planar", 128, 0},
        {"partial_overlap_planar_before_output", 0, 256},
        {"partial_overlap_output_tail_hits_planar_head", kOutSamples - 1, 0},
        {"partial_overlap_planar_tail_hits_output_head", 0, kFrames - 1},
    };

    for (const auto& tc : cases) {
        const std::size_t totalFloats =
            std::max(tc.planarOffset + kFrames, tc.outputOffset + kOutSamples);

        // 1. Impulse preservation under overlap.
        {
            std::vector<float> shared(totalFloats, 0.f);
            std::copy(refPlanar.begin(), refPlanar.end(), shared.begin() + tc.planarOffset);
            void* h = nsp_spatial_create_layout(714);
            Expect(h != nullptr, std::string(tc.name) + ": renderer creation failed");
            Expect(nsp_spatial_process(h, 0, 1, kFrames, &flProp,
                                       shared.data() + tc.planarOffset,
                                       shared.data() + tc.outputOffset) == 0,
                   std::string(tc.name) + ": nsp_spatial_process failed: " + nsp_spatial_error());
            for (std::size_t i = 0; i < kOutSamples; ++i) {
                Expect(shared[tc.outputOffset + i] == refOut[i],
                       std::string(tc.name) + ": initial output period mismatch");
            }
            std::vector<float> tail(kOutSamples, 0.f);
            Expect(nsp_spatial_flush(h, tail.data(), kFrames) == static_cast<int>(kFrames),
                   std::string(tc.name) + ": flush failed");
            for (std::size_t i = 0; i < kOutSamples; ++i) {
                Expect(std::abs(tail[i] - refTail[i]) <= 1e-6f,
                       std::string(tc.name) + ": flushed impulse corrupted by overlapping output");
            }
            nsp_spatial_destroy(h);
        }

        // 2. Non-finite sample (NaN) detection under overlap.
        for (const std::size_t nanFrame : {std::size_t{0}, std::size_t{256}, std::size_t{511}}) {
            std::vector<float> shared(totalFloats, 0.f);
            shared[tc.planarOffset + nanFrame] = std::numeric_limits<float>::quiet_NaN();
            void* h = nsp_spatial_create_layout(714);
            Expect(h != nullptr, std::string(tc.name) + ": NaN renderer creation failed");
            Expect(nsp_spatial_process(h, 0, 1, kFrames, &flProp,
                                       shared.data() + tc.planarOffset,
                                       shared.data() + tc.outputOffset) == -1,
                   std::string(tc.name) + ": NaN sample at frame " + std::to_string(nanFrame) +
                       " was masked by overlapping output");
            nsp_spatial_destroy(h);
        }
    }

    // 3. Adjacent non-overlapping buffers remain zero-copy / zero-allocation in steady state.
    {
        std::vector<float> adjacent(kOutSamples + kFrames, 0.f);
        void* h = nsp_spatial_create_layout(714);
        Expect(h != nullptr, "Adjacent renderer creation failed");
        Expect(nsp_spatial_process(h, 0, 1, kFrames, &flProp,
                                   adjacent.data() + kOutSamples, adjacent.data()) == 0,
               "Adjacent warmup failed");
        const spatial::NativeProperty contProp{1, kFrames, 2, 0, 0.f, 0.f, 0.f, 1.0f};
        int rc1 = 0;
        int rc2 = 0;
        std::uint64_t allocCount = 0;
        {
            ScopedAllocCounter allocs;
            rc1 = nsp_spatial_process(h, 1, 1, kFrames, &contProp,
                                      adjacent.data() + kOutSamples, adjacent.data());
            rc2 = nsp_spatial_process(h, 2, 1, kFrames, &contProp,
                                      adjacent.data(), adjacent.data() + kFrames);
            allocCount = allocs.Count();
        }
        Expect(rc1 == 0 && rc2 == 0, "Adjacent steady-state process failed");
        Expect(allocCount == 0,
               "Adjacent non-overlapping buffers unexpectedly allocated " + std::to_string(allocCount) + " times");
        nsp_spatial_destroy(h);
    }
}

void TestTblDefaultCoordinateSymmetryWithoutRearTopSpeakers() {
    const auto canonical = spatial::Canonical916Layout();
    // Custom 7.1 layout (no top speakers at all -> no TBL/TBR; height beds project to floor).
    spatial::SpeakerLayout custom71;
    custom71.name = L"Custom 7.1 (no top speakers)";
    constexpr std::size_t idx71[]{0, 1, 2, 3, 4, 5, 6, 7};
    for (const auto idx : idx71) custom71.speakers.push_back(canonical.speakers[idx]);

    // Custom 7.1.4-front-mid layout (TFL/TFR + TML/TMR, no rear top TBL/TBR).
    spatial::SpeakerLayout custom714FrontMid;
    custom714FrontMid.name = L"Custom 7.1.4 front+mid (no TBL/TBR)";
    constexpr std::size_t idx714FrontMid[]{0, 1, 2, 3, 4, 5, 6, 7, 10, 11, 12, 13};
    for (const auto idx : idx714FrontMid) custom714FrontMid.speakers.push_back(canonical.speakers[idx]);

    auto renderBedImpulse = [](const spatial::SpeakerLayout& layout, int bedIndex) {
        constexpr unsigned kFrames = 512;
        const std::size_t ch = layout.speakers.size();
        spatial::MetadataRenderer renderer(layout, 48000, 1);
        std::vector<float> pcm(kFrames, 0.f);
        pcm[0] = 1.0f;
        const std::array<spatial::MetadataEvent, 1> events{{
            {0, 0, spatial::MetadataBegin | spatial::MetadataBed | spatial::MetadataGain, bedIndex,
             0.f, 0.f, 0.f, 1.f, 0},
        }};
        const std::array<spatial::MetadataRenderer::PlanarLaneInput, 1> active{{{0, pcm, nullptr}}};
        std::vector<float> out(kFrames * ch, 0.f);
        renderer.ProcessPlanar(active, kFrames, events, out);
        std::vector<float> tail(kFrames * ch, 0.f);
        const unsigned flushed = renderer.Flush(tail);
        Expect(flushed == kFrames, "Unexpected flush frame count in TBL symmetry test");
        std::vector<float> gains(ch, 0.f);
        for (std::size_t c = 0; c < ch; ++c) gains[c] = tail[c];
        return gains;
    };

    const double expectedTblX = 2.0 * 7928.0 / 32767.0 - 1.0;
    const double expectedTbrX = 2.0 * 24840.0 / 32767.0 - 1.0;
    const double expectedBackTopY = 1.0 - 2.0 * 24840.0 / 32767.0;

    struct LayoutCase {
        spatial::SpeakerLayout layout;
        bool hasFrontRearDistinction;
    };
    const LayoutCase cases[] = {
        {custom71, true},
        {custom714FrontMid, true},
        {Layout512(), false},
    };

    for (const auto& tc : cases) {
        const auto& layout = tc.layout;
        const auto tbl = renderBedImpulse(layout, 14);
        const auto tbr = renderBedImpulse(layout, 15);
        const auto tfl = renderBedImpulse(layout, 10);

        const auto expectedTbl = spatial::PanAdmOarPoint(layout, expectedTblX, expectedBackTopY, 1.0);
        const auto expectedTbr = spatial::PanAdmOarPoint(layout, expectedTbrX, expectedBackTopY, 1.0);

        for (std::size_t c = 0; c < layout.speakers.size(); ++c) {
            Expect(std::abs(static_cast<double>(tbl[c]) - expectedTbl[c]) <= 1e-6,
                   "TBL bed downmix did not match expected rear-top panner gains");
            Expect(std::abs(static_cast<double>(tbr[c]) - expectedTbr[c]) <= 1e-6,
                   "TBR bed downmix did not match expected rear-top panner gains");
        }

        // Verify left/right mirror symmetry between TBL and TBR on every L/R speaker pair.
        auto checkMirrorPair = [&](const wchar_t* leftName, const wchar_t* rightName) {
            const auto l = layout.FindSpeaker(leftName);
            const auto r = layout.FindSpeaker(rightName);
            if (!l || !r) return;
            Expect(std::abs(tbl[*l] - tbr[*r]) <= 1e-4f && std::abs(tbl[*r] - tbr[*l]) <= 1e-4f,
                   "TBL and TBR downmixes are not left/right symmetric");
        };
        checkMirrorPair(L"FL", L"FR");
        checkMirrorPair(L"SL", L"SR");
        checkMirrorPair(L"BL", L"BR");
        checkMirrorPair(L"TFL", L"TFR");
        checkMirrorPair(L"TML", L"TMR");

        if (tc.hasFrontRearDistinction) {
            // TBL must not collapse to the front-top TFL position when layout distinguishes front/rear.
            double diffFromTfl = 0.0;
            for (std::size_t c = 0; c < layout.speakers.size(); ++c) {
                diffFromTfl = std::max(diffFromTfl, std::abs(static_cast<double>(tbl[c]) - static_cast<double>(tfl[c])));
            }
            Expect(diffFromTfl > 0.1, "TBL bed downmix unexpectedly matched front-top TFL");
        }
    }
}

void TestStableSlotAccumulationOrderAcrossRetirementAndReuse() {
    constexpr std::uint32_t kFrames = 512;
    constexpr std::uint32_t kChannels = 12;
    constexpr std::uint32_t kObjects = 160;
    const auto layout = Layout714();

    // Independent legacy float32 reference for the 160 FL bed objects in ascending slot order:
    // slots 0..39 = +1.0f, 40..79 = 1e-6f, 80..119 = -1.0f, 120..159 = 0.0f.
    auto block2SampleForSlot = [](unsigned slot) -> float {
        if (slot < 40) return 1.0f;
        if (slot < 80) return 1e-6f;
        if (slot < 120) return -1.0f;
        return 0.0f;
    };
    float legacyAscendingFl = 0.0f;
    for (unsigned s = 0; s < kObjects; ++s) {
        legacyAscendingFl += block2SampleForSlot(s);
    }
    Expect(legacyAscendingFl == 0.0f, "Independent legacy ascending FL sum must be exactly 0.0f");

    // Sanity check: the buggy swap-and-pop order (159..80, 0..79) diverges by ~4e-5 (> 1e-5).
    float swapPopOrderFl = 0.0f;
    for (int s = 159; s >= 80; --s) swapPopOrderFl += block2SampleForSlot(static_cast<unsigned>(s));
    for (unsigned s = 0; s < 80; ++s) swapPopOrderFl += block2SampleForSlot(s);
    Expect(std::abs(swapPopOrderFl - legacyAscendingFl) > 3e-5f,
           "Test case must distinguish swap-and-pop order from ascending slot order");

    // 1. Direct MetadataRenderer::ProcessPlanar: two 512-frame blocks, 160 FL bed objects,
    //    recreating slots 0..79 on block 2.
    {
        spatial::MetadataRenderer renderer(layout, 48000, kObjects);
        std::vector<std::vector<float>> block1Pcm(kObjects, std::vector<float>(kFrames, 0.0f));
        std::vector<std::vector<float>> block2Pcm(kObjects, std::vector<float>(kFrames, 0.0f));
        std::vector<spatial::MetadataEvent> block1Events;
        std::vector<spatial::MetadataEvent> block2Events;
        std::vector<spatial::MetadataRenderer::PlanarLaneInput> active1;
        std::vector<spatial::MetadataRenderer::PlanarLaneInput> active2;
        block1Events.reserve(kObjects);
        block2Events.reserve(kObjects);
        active1.reserve(kObjects);
        active2.reserve(kObjects);

        for (unsigned s = 0; s < kObjects; ++s) {
            std::fill(block2Pcm[s].begin(), block2Pcm[s].end(), block2SampleForSlot(s));
            block1Events.push_back({0, s, spatial::MetadataBegin | spatial::MetadataBed | spatial::MetadataGain,
                                    0, 0.f, 0.f, 0.f, 1.f, 0});
            active1.push_back({s, block1Pcm[s], nullptr});
            if (s < 80) {
                block2Events.push_back({0, s, spatial::MetadataEnd, -1, 0.f, 0.f, 0.f, 0.f, 0});
                block2Events.push_back({0, s, spatial::MetadataBegin | spatial::MetadataBed | spatial::MetadataGain,
                                        0, 0.f, 0.f, 0.f, 1.f, 0});
            }
            active2.push_back({s, block2Pcm[s], nullptr});
        }

        std::vector<float> out1(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        std::vector<float> out2(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        std::vector<float> tail(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        renderer.ProcessPlanar(active1, kFrames, block1Events, out1);
        renderer.ProcessPlanar(active2, kFrames, block2Events, out2);
        Expect(renderer.Flush(tail) == kFrames, "Flush frame count mismatch in 160-object FL test");

        double maxErr = 0.0;
        for (unsigned f = 0; f < kFrames; ++f) {
            maxErr = std::max(maxErr, std::abs(static_cast<double>(tail[f * kChannels]) -
                                               static_cast<double>(legacyAscendingFl)));
            for (unsigned c = 1; c < kChannels; ++c) {
                Expect(tail[f * kChannels + c] == 0.0f,
                       "Non-FL channel must remain silent for FL-only bed mix");
            }
        }
        Expect(maxErr <= 1e-6,
               "MetadataRenderer::ProcessPlanar FL accumulation diverged from ascending legacy reference: " +
                   std::to_string(maxErr));
    }

    // 2. End-to-end nsp_spatial_process: two 512-frame blocks, 160 FL bed objects (type = 2),
    //    recreating slots 0..79 on block 2 via flags = 3 (create + gain).
    {
        void* h = nsp_spatial_create_layout(714);
        Expect(h != nullptr, "Failed to create C renderer for 160-object FL test");

        std::vector<spatial::NativeProperty> props1(kObjects);
        std::vector<spatial::NativeProperty> props2(kObjects);
        std::vector<float> planar1(static_cast<std::size_t>(kObjects) * kFrames, 0.0f);
        std::vector<float> planar2(static_cast<std::size_t>(kObjects) * kFrames, 0.0f);
        for (std::uint32_t s = 0; s < kObjects; ++s) {
            props1[s] = {s + 1, kFrames, 2U, 3U, 0.f, 0.f, 0.f, 1.0f};
            props2[s] = {s + 1, kFrames, 2U, (s < 80) ? 3U : 0U, 0.f, 0.f, 0.f, 1.0f};
            const float val = block2SampleForSlot(s);
            std::fill_n(planar2.data() + static_cast<std::size_t>(s) * kFrames, kFrames, val);
        }

        std::vector<float> out1(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        std::vector<float> out2(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        std::vector<float> tail(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        Expect(nsp_spatial_process(h, 0, kObjects, kFrames, props1.data(), planar1.data(), out1.data()) == 0,
               std::string("Block 1 nsp_spatial_process failed: ") + nsp_spatial_error());
        Expect(nsp_spatial_process(h, 1, kObjects, kFrames, props2.data(), planar2.data(), out2.data()) == 0,
               std::string("Block 2 nsp_spatial_process failed: ") + nsp_spatial_error());
        Expect(nsp_spatial_flush(h, tail.data(), kFrames) == static_cast<int>(kFrames),
               "nsp_spatial_flush failed in 160-object FL test");

        double maxErr = 0.0;
        for (unsigned f = 0; f < kFrames; ++f) {
            maxErr = std::max(maxErr, std::abs(static_cast<double>(tail[f * kChannels]) -
                                               static_cast<double>(legacyAscendingFl)));
            for (unsigned c = 1; c < kChannels; ++c) {
                Expect(tail[f * kChannels + c] == 0.0f,
                       "Non-FL channel must remain silent in C API FL-only bed mix");
            }
        }
        Expect(maxErr <= 1e-6,
               "nsp_spatial_process FL accumulation diverged from ascending legacy reference: " +
                   std::to_string(maxErr));
        nsp_spatial_destroy(h);
    }

    // 3. Independent legacy reference across multi-block retirement and slot reuse
    //    mixing bed objects and static point objects (no shared RenderPeriod comparison).
    {
        struct VoiceSpec {
            std::uint32_t candidateId;
            bool isBed;
            float x, y, z;  // Native coords for point object (type=1): x right, y up, z back
            float gain;
            float sample;
            bool create;
        };

        auto runIndependentLegacyBlock = [&](const std::array<const VoiceSpec*, kObjects>& slotMap) {
            std::vector<float> ref(static_cast<std::size_t>(kFrames) * kChannels, 0.0f);
            for (unsigned slot = 0; slot < kObjects; ++slot) {
                const VoiceSpec* v = slotMap[slot];
                if (!v) continue;
                std::array<float, kChannels> chGains{};
                if (v->isBed) {
                    chGains[0] = 1.0f;  // FL bed
                } else {
                    // Match NativeSpatialScene coordinate mapping: admX = x, admY = -z, admZ = y
                    const auto g = spatial::PanAdmOarPoint(layout, v->x, -v->z, v->y);
                    for (unsigned c = 0; c < kChannels; ++c) chGains[c] = static_cast<float>(g[c]);
                }
                const float pcm = v->sample * v->gain;
                for (unsigned f = 0; f < kFrames; ++f) {
                    for (unsigned c = 0; c < kChannels; ++c) {
                        ref[f * kChannels + c] += pcm * chGains[c];
                    }
                }
            }
            return ref;
        };

        void* h = nsp_spatial_create_layout(714);
        Expect(h != nullptr, "Failed to create C renderer for retirement/reuse legacy reference test");

        // Block 0: 120 voices created in slots 0..119 (40 FL beds + 40 point objects + 40 FL beds).
        std::vector<VoiceSpec> b0;
        b0.reserve(120);
        for (std::uint32_t i = 0; i < 120; ++i) {
            const bool isPoint = (i >= 40 && i < 80);
            b0.push_back({1000 + i, !isPoint, isPoint ? 0.35f : 0.f, isPoint ? 0.2f : 0.f,
                          isPoint ? -0.6f : 0.f, isPoint ? 0.5f : 1.0f, 0.25f, true});
        }
        // Block 1: retire IDs 1000..1039 (freeing slots 0..39), keep 1040..1119 in slots 40..119,
        //          and introduce 40 brand-new IDs 2000..2039 that reuse slots 0..39.
        //          Put +1 on reused slots 0..39, point objects on slots 40..79, -1 on surviving 80..119.
        std::vector<VoiceSpec> b1;
        b1.reserve(120);
        for (std::uint32_t i = 40; i < 120; ++i) {
            const bool isPoint = (i < 80);
            const float sample = isPoint ? 0.05f : -1.0f;
            const float gain = isPoint ? 0.5f : 1.0f;
            b1.push_back({1000 + i, !isPoint, isPoint ? 0.35f : 0.f, isPoint ? 0.2f : 0.f,
                          isPoint ? -0.6f : 0.f, gain, sample, false});
        }
        for (std::uint32_t i = 0; i < 40; ++i) {
            b1.push_back({2000 + i, true, 0.f, 0.f, 0.f, 1.0f, 1.0f, true});
        }
        // Block 2: retire IDs 1040..1079 (freeing slots 40..79) and reuse slots 40..79 with
        //          new FL bed IDs 3000..3039 carrying 1e-6f while slots 0..39 carry +1.0f and 80..119 carry -1.0f.
        std::vector<VoiceSpec> b2;
        b2.reserve(120);
        for (std::uint32_t i = 0; i < 40; ++i) {
            b2.push_back({2000 + i, true, 0.f, 0.f, 0.f, 1.0f, 1.0f, false});
        }
        for (std::uint32_t i = 80; i < 120; ++i) {
            b2.push_back({1000 + i, true, 0.f, 0.f, 0.f, 1.0f, -1.0f, false});
        }
        for (std::uint32_t i = 0; i < 40; ++i) {
            b2.push_back({3000 + i, true, 0.f, 0.f, 0.f, 1.0f, 1e-6f, true});
        }

        auto submitBlock = [&](std::uint64_t seq, const std::vector<VoiceSpec>& voices, std::vector<float>& out) {
            const std::uint32_t n = static_cast<std::uint32_t>(voices.size());
            std::vector<spatial::NativeProperty> props(n);
            std::vector<float> planar(static_cast<std::size_t>(n) * kFrames, 0.0f);
            for (std::uint32_t i = 0; i < n; ++i) {
                const auto& v = voices[i];
                const std::uint32_t type = v.isBed ? 2U : 1U;
                const std::uint32_t flags = v.create ? (v.isBed ? 3U : 7U) : 0U;
                props[i] = {v.candidateId, kFrames, type, flags, v.x, v.y, v.z, v.gain};
                std::fill_n(planar.data() + static_cast<std::size_t>(i) * kFrames, kFrames, v.sample);
            }
            Expect(nsp_spatial_process(h, seq, n, kFrames, props.data(), planar.data(), out.data()) == 0,
                   std::string("Retirement/reuse block failed: ") + nsp_spatial_error());
        };

        std::vector<float> out0(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        std::vector<float> out1(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        std::vector<float> out2(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        std::vector<float> tail(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        submitBlock(0, b0, out0);
        submitBlock(1, b1, out1);  // emits rendered Block 0
        submitBlock(2, b2, out2);  // emits rendered Block 1
        Expect(nsp_spatial_flush(h, tail.data(), kFrames) == static_cast<int>(kFrames),
               "Retirement/reuse flush failed");  // emits rendered Block 2

        // Build independent expected slot maps for Blocks 0, 1, 2:
        std::array<const VoiceSpec*, kObjects> map0{};
        for (unsigned i = 0; i < 120; ++i) map0[i] = &b0[i];

        std::array<const VoiceSpec*, kObjects> map1{};
        for (unsigned i = 0; i < 40; ++i) map1[i] = &b1[80 + i];      // new IDs 2000..2039 reused slots 0..39
        for (unsigned i = 40; i < 120; ++i) map1[i] = &b1[i - 40];    // surviving IDs 1040..1119 in slots 40..119

        std::array<const VoiceSpec*, kObjects> map2{};
        for (unsigned i = 0; i < 40; ++i) map2[i] = &b2[i];           // IDs 2000..2039 in slots 0..39
        for (unsigned i = 0; i < 40; ++i) map2[40 + i] = &b2[80 + i]; // new IDs 3000..3039 reused slots 40..79
        for (unsigned i = 0; i < 40; ++i) map2[80 + i] = &b2[40 + i]; // IDs 1080..1119 in slots 80..119

        const auto ref0 = runIndependentLegacyBlock(map0);
        const auto ref1 = runIndependentLegacyBlock(map1);
        const auto ref2 = runIndependentLegacyBlock(map2);

        double maxErr = 0.0;
        for (std::size_t i = 0; i < ref0.size(); ++i) {
            maxErr = std::max(maxErr, std::abs(static_cast<double>(out1[i]) - static_cast<double>(ref0[i])));
            maxErr = std::max(maxErr, std::abs(static_cast<double>(out2[i]) - static_cast<double>(ref1[i])));
            maxErr = std::max(maxErr, std::abs(static_cast<double>(tail[i]) - static_cast<double>(ref2[i])));
        }
        Expect(maxErr <= 1e-5,
               "Multi-block retirement/reuse output diverged from independent legacy reference: " +
                   std::to_string(maxErr));
        // Specifically verify Block 2 FL cancellation matches legacy 0.0f.
        Expect(tail[0] == 0.0f, "Block 2 FL cancellation after slot reuse did not match legacy 0.0f");
        nsp_spatial_destroy(h);
    }
}

void TestMetadataRendererPlanarEdgeCases() {
    constexpr unsigned kFrames = 480;
    constexpr unsigned kChannels = 12;
    constexpr unsigned kObjects = 3;
    const auto layout = Layout714();

    // 1. Non-finite PCM rejection on both live and non-live active lanes.
    {
        spatial::MetadataRenderer renderer(layout, 48000, kObjects);
        std::vector<float> goodPcm(kFrames, 0.25f);
        std::vector<float> nanPcm(kFrames, 0.25f);
        nanPcm[200] = std::numeric_limits<float>::quiet_NaN();
        std::vector<float> out(static_cast<std::size_t>(kFrames) * kChannels, 0.f);

        // Live active lane with NaN must throw std::invalid_argument.
        bool liveThrew = false;
        try {
            const std::array<spatial::MetadataEvent, 1> events{{
                {0, 0, spatial::MetadataBegin | spatial::MetadataBed | spatial::MetadataGain, 0,
                 0.f, 0.f, 0.f, 1.f, 0},
            }};
            bool nz = false;
            const std::array<spatial::MetadataRenderer::PlanarLaneInput, 1> active{{{0, nanPcm, &nz}}};
            renderer.ProcessPlanar(active, kFrames, events, out);
        } catch (const std::invalid_argument&) {
            liveThrew = true;
        }
        Expect(liveThrew, "Live active planar lane with NaN must throw std::invalid_argument");

        // Non-live active lane with NaN must also throw std::invalid_argument.
        renderer.Reset();
        bool nonLiveThrew = false;
        try {
            const std::array<spatial::MetadataEvent, 1> events{{
                {0, 0, spatial::MetadataBegin | spatial::MetadataBed | spatial::MetadataGain, 0,
                 0.f, 0.f, 0.f, 1.f, 0},
            }};
            const std::array<spatial::MetadataRenderer::PlanarLaneInput, 2> active{{
                {0, goodPcm, nullptr},
                {1, nanPcm, nullptr},  // lane 1 is not live
            }};
            renderer.ProcessPlanar(active, kFrames, events, out);
        } catch (const std::invalid_argument&) {
            nonLiveThrew = true;
        }
        Expect(nonLiveThrew, "Non-live active planar lane with NaN must throw std::invalid_argument");
    }

    // 2. Unmapped live lane zero-fill, nonzero flag tracking, trailing boundary events,
    //    and multi-chunk / cross-period gain ramp equivalence against Process.
    {
        spatial::MetadataRenderer ref(layout, 48000, kObjects);
        spatial::MetadataRenderer planar(layout, 48000, kObjects);

        std::vector<float> refOut(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        std::vector<float> planarOut(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        std::vector<float> interleaved(static_cast<std::size_t>(kFrames) * kObjects, 0.f);

        // Packet 0: lane 0 (FL bed, nonzero), lane 1 (FR bed, all zeros), lane 2 (FC bed, nonzero).
        // End lane 2 at trailing boundary offset == kFrames.
        std::vector<float> lane0Pcm(kFrames, 0.5f);
        std::vector<float> lane1Pcm(kFrames, 0.0f);
        std::vector<float> lane2Pcm(kFrames, 0.25f);
        for (unsigned f = 0; f < kFrames; ++f) {
            interleaved[static_cast<std::size_t>(f) * kObjects + 0] = lane0Pcm[f];
            interleaved[static_cast<std::size_t>(f) * kObjects + 1] = lane1Pcm[f];
            interleaved[static_cast<std::size_t>(f) * kObjects + 2] = lane2Pcm[f];
        }
        const std::array<spatial::MetadataEvent, 4> pkt0Events{{
            {0, 0, spatial::MetadataBegin | spatial::MetadataBed | spatial::MetadataGain, 0, 0.f, 0.f, 0.f, 0.5f, 0},
            {0, 1, spatial::MetadataBegin | spatial::MetadataBed | spatial::MetadataGain, 1, 0.f, 0.f, 0.f, 1.0f, 0},
            {0, 2, spatial::MetadataBegin | spatial::MetadataBed | spatial::MetadataGain, 2, 0.f, 0.f, 0.f, 1.0f, 0},
            {kFrames, 2, spatial::MetadataEnd, -1, 0.f, 0.f, 0.f, 0.f, 0},
        }};
        bool nz0 = false;
        bool nz1 = false;
        bool nz2 = false;
        const std::array<spatial::MetadataRenderer::PlanarLaneInput, 3> pkt0Active{{
            {0, lane0Pcm, &nz0},
            {1, lane1Pcm, &nz1},
            {2, lane2Pcm, &nz2},
        }};
        ref.Process(interleaved, kFrames, pkt0Events, refOut);
        planar.ProcessPlanar(pkt0Active, kFrames, pkt0Events, planarOut);
        Expect(nz0, "Nonzero lane 0 must set nonzero flag");
        Expect(!nz1, "All-zero lane 1 must leave nonzero flag false");
        Expect(nz2, "Nonzero lane 2 must set nonzero flag");

        // Packet 1: lane 0 is live and unmapped in ProcessPlanar (must zero-fill instead of keeping
        // stale 0.5f PCM); lane 1 ramps gain across period boundary (512) and mid-packet event;
        // lane 2 was ended at offset == kFrames in Packet 0 so its non-zero PCM must be ignored.
        std::fill(interleaved.begin(), interleaved.end(), 0.f);
        std::vector<float> pkt1Lane1(kFrames, 0.0f);
        pkt1Lane1[10] = 0.4f;   // non-zero in first chunk (before period boundary at 32)
        pkt1Lane1[300] = -0.3f; // non-zero in later chunk
        for (unsigned f = 0; f < kFrames; ++f) {
            interleaved[static_cast<std::size_t>(f) * kObjects + 0] = 0.0f;  // unmapped in planar
            interleaved[static_cast<std::size_t>(f) * kObjects + 1] = pkt1Lane1[f];
            interleaved[static_cast<std::size_t>(f) * kObjects + 2] = 0.9f;  // ended at pkt0 boundary
        }
        const std::array<spatial::MetadataEvent, 2> pkt1Events{{
            {0, 1, spatial::MetadataGain, 1, 0.f, 0.f, 0.f, 0.2f, 600},
            {200, 1, spatial::MetadataGain, 1, 0.f, 0.f, 0.f, 0.9f, 400},
        }};
        bool pkt1Nz1 = false;
        const std::array<spatial::MetadataRenderer::PlanarLaneInput, 2> pkt1Active{{
            {1, pkt1Lane1, &pkt1Nz1},
            {2, lane2Pcm, nullptr},  // non-live finite lane
        }};
        ref.Process(interleaved, kFrames, pkt1Events, refOut);
        planar.ProcessPlanar(pkt1Active, kFrames, pkt1Events, planarOut);
        Expect(pkt1Nz1, "Lane 1 with non-zero sample in chunk must set nonzero flag");

        double maxErr = 0.0;
        for (std::size_t i = 0; i < refOut.size(); ++i) {
            maxErr = std::max(maxErr, std::abs(static_cast<double>(refOut[i]) - static_cast<double>(planarOut[i])));
        }
        std::vector<float> refFlush(ref.Period() * kChannels, 0.f);
        std::vector<float> planarFlush(planar.Period() * kChannels, 0.f);
        const unsigned rf = ref.Flush(refFlush);
        const unsigned pf = planar.Flush(planarFlush);
        Expect(rf == pf, "Flush frame count mismatch in edge-case test");
        for (std::size_t i = 0; i < static_cast<std::size_t>(rf) * kChannels; ++i) {
            maxErr = std::max(maxErr, std::abs(static_cast<double>(refFlush[i]) - static_cast<double>(planarFlush[i])));
        }
        Expect(maxErr <= 1e-5,
               "ProcessPlanar vs Process edge-case max error exceeded 1e-5: " + std::to_string(maxErr));
        // Verify unmapped live lane 0 produced silence in flushed Packet 1 frames (after the 32 frames from Packet 0).
        for (unsigned f = 32; f < rf; ++f) {
            Expect(planarFlush[static_cast<std::size_t>(f) * kChannels + 0] == 0.0f,
                   "Unmapped live lane 0 did not zero-fill in Packet 1");
            Expect(planarFlush[static_cast<std::size_t>(f) * kChannels + 2] == 0.0f,
                   "Lane 2 ended at trailing boundary offset == frames was not silenced");
        }
    }
}

void TestObjectCountScalingPerformanceCheck() {
    constexpr std::uint32_t kFrames = 480;
    constexpr std::uint32_t kChannels = 12;
    constexpr std::uint32_t kPackets = 200;

    auto measureUsPerPacket = [&](std::uint32_t objects) -> double {
        void* h = nsp_spatial_create_layout(714);
        std::vector<spatial::NativeProperty> props(objects);
        std::vector<float> planar(static_cast<std::size_t>(objects) * kFrames, 0.01f);
        std::vector<float> out(static_cast<std::size_t>(kFrames) * kChannels);
        for (std::uint32_t o = 0; o < objects; ++o) {
            props[o] = {o + 1, kFrames, 1, 7, 0.3f, 0.2f, -0.7f, 0.5f};
        }
        Expect(nsp_spatial_process(h, 0, objects, kFrames, props.data(), planar.data(), out.data()) == 0,
               "Perf warmup failed");
        for (auto& pr : props) pr.flags = 0;

        ScopedAllocCounter allocs;
        const auto t0 = std::chrono::steady_clock::now();
        for (std::uint32_t p = 1; p <= kPackets; ++p) {
            if (nsp_spatial_process(h, p, objects, kFrames, props.data(), planar.data(), out.data()) != 0)
                throw std::runtime_error("Perf run failed");
        }
        const auto t1 = std::chrono::steady_clock::now();
        const std::uint64_t count = allocs.Count();
        if (count != 0) throw std::runtime_error("Perf regression: heap allocation detected during steady-state rendering");
        nsp_spatial_destroy(h);
        return std::chrono::duration<double, std::micro>(t1 - t0).count() / static_cast<double>(kPackets);
    };

    const double us1 = measureUsPerPacket(1);
    const double us160 = measureUsPerPacket(160);
    // If unconditional 160-lane zero-initialization returns, 1-object cost will be close to 160-object cost.
    Expect(us160 > us1 * 5.0,
           "1-object cost did not scale below 160-object cost (us1=" + std::to_string(us1) +
               ", us160=" + std::to_string(us160) + ")");
}

void TestDiscontinuityUnknownSlotSilenceAndPostResetFade() {
    constexpr std::uint32_t kFrames = 480;
    constexpr std::uint32_t kChannels = 12;

    // 1. Refreshed post-gap bed + dynamic object recovery across a dropped packet via C API:
    //    must recover with zero heap allocations and apply the 64-frame linear fade-in
    //    starting at frame 32 of the post-gap block (after 512 frames of reset priming).
    {
        void* h = nsp_spatial_create_layout(714);
        Expect(h != nullptr, "Failed to create C renderer for refreshed gap fade test");

        std::array<spatial::NativeProperty, 2> initProps{{
            {1, kFrames, 2, 3, 0.f, 0.f, 0.f, 0.5f},    // FL bed, gain 0.5
            {2, kFrames, 1, 7, 0.f, 0.f, -1.f, 0.6f},   // FC point object, gain 0.6
        }};
        std::array<spatial::NativeProperty, 2> contProps{{
            {1, kFrames, 2, 0, 0.f, 0.f, 0.f, 0.f},     // flags == 0 continuation
            {2, kFrames, 1, 0, 0.f, 0.f, 0.f, 0.f},     // flags == 0 continuation
        }};
        std::vector<float> planar(2 * kFrames);
        std::fill_n(planar.data(), kFrames, 0.8f);                  // FL steady = 0.8 * 0.5 = 0.4
        std::fill_n(planar.data() + kFrames, kFrames, 0.5f);        // FC steady = 0.5 * 0.6 = 0.3
        std::vector<float> out(static_cast<std::size_t>(kFrames) * kChannels, 0.f);

        // Warm up packets 0..3 (seq 0 creates, seq 1..3 continue with flags == 0).
        Expect(nsp_spatial_process(h, 0, 2, kFrames, initProps.data(), planar.data(), out.data()) == 0,
               std::string("Gap fade seq 0 failed: ") + nsp_spatial_error());
        for (std::uint64_t seq = 1; seq <= 3; ++seq) {
            Expect(nsp_spatial_process(h, seq, 2, kFrames, contProps.data(), planar.data(), out.data()) == 0,
                   std::string("Gap fade warmup failed: ") + nsp_spatial_error());
        }
        // Verify pre-gap steady output is unfaded.
        Expect(std::abs(out[0] - 0.4f) < 1e-5f, "Pre-gap FL level mismatch");
        Expect(std::abs(out[2] - 0.3f) < 1e-5f, "Pre-gap FC level mismatch");

        // Drop seq 4; seq 5 refreshes metadata explicitly, seq 6..8 continue with flags == 0,
        // all under strict zero-allocation verification.
        std::vector<float> out5(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        std::vector<float> out6(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        std::vector<float> out7(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        std::vector<float> out8(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        std::uint64_t resyncAllocs = 0;
        {
            ScopedAllocCounter allocs;
            if (nsp_spatial_process(h, 5, 2, kFrames, initProps.data(), planar.data(), out5.data()) != 0)
                throw std::runtime_error(std::string("Gap fade seq 5 failed: ") + nsp_spatial_error());
            if (nsp_spatial_process(h, 6, 2, kFrames, contProps.data(), planar.data(), out6.data()) != 0)
                throw std::runtime_error(std::string("Gap fade seq 6 failed: ") + nsp_spatial_error());
            if (nsp_spatial_process(h, 7, 2, kFrames, contProps.data(), planar.data(), out7.data()) != 0)
                throw std::runtime_error(std::string("Gap fade seq 7 failed: ") + nsp_spatial_error());
            if (nsp_spatial_process(h, 8, 2, kFrames, contProps.data(), planar.data(), out8.data()) != 0)
                throw std::runtime_error(std::string("Gap fade seq 8 failed: ") + nsp_spatial_error());
            resyncAllocs = allocs.Count();
        }
        Expect(resyncAllocs == 0,
               "Expected 0 heap allocations during refreshed resync, got " +
                   std::to_string(resyncAllocs));
        for (float s : out5) Expect(s == 0.f, "Discontinuity priming block seq 5 must be silence");
        // Frames 0..31 are remaining priming zeros (512 - 480 = 32).
        for (unsigned f = 0; f < 32; ++f) {
            for (unsigned c = 0; c < kChannels; ++c) {
                Expect(out6[static_cast<std::size_t>(f) * kChannels + c] == 0.f,
                       "Expected priming silence before frame 32 on post-gap block");
            }
        }
        // Frames 32..95 ramp linearly from 0/64 to 63/64.
        for (unsigned k = 0; k < 64; ++k) {
            const float ramp = static_cast<float>(k) / 64.f;
            const float fl = out6[static_cast<std::size_t>(32 + k) * kChannels + 0];
            const float fc = out6[static_cast<std::size_t>(32 + k) * kChannels + 2];
            Expect(std::abs(fl - 0.4f * ramp) < 1e-5f,
                   "Post-reset FL fade mismatch at offset " + std::to_string(k));
            Expect(std::abs(fc - 0.3f * ramp) < 1e-5f,
                   "Post-reset FC fade mismatch at offset " + std::to_string(k));
        }
        // Frame 96 onward is full steady amplitude.
        Expect(std::abs(out6[96 * kChannels + 0] - 0.4f) < 1e-5f, "Post-fade FL level mismatch at frame 96");
        Expect(std::abs(out6[96 * kChannels + 2] - 0.3f) < 1e-5f, "Post-fade FC level mismatch at frame 96");
        Expect(std::abs(out7[0] - 0.4f) < 1e-5f, "Steady post-gap seq 7 FL mismatch");
        Expect(std::abs(out7[2] - 0.3f) < 1e-5f, "Steady post-gap seq 7 FC mismatch");
        Expect(std::abs(out8[0] - 0.4f) < 1e-5f, "Steady post-gap seq 8 FL mismatch");
        Expect(std::abs(out8[2] - 0.3f) < 1e-5f, "Steady post-gap seq 8 FC mismatch");
        nsp_spatial_destroy(h);
    }

    // 2. Lost mute regression:
    //    512-frame FL id=42, input 0.8, seq0 flags=3 gain=0.5, seq1 flags=2 gain=0, seq2..4 flags=0.
    //    Yields steady-state 0 normally. Dropping seq1 must NOT revive the pre-gap gain 0.5
    //    (frame 128 of seq4 must remain 0.0, not 0.4). Only an explicit refresh may resume output.
    {
        constexpr std::uint32_t kBlockFrames = 512;
        const spatial::NativeProperty seq0Prop{42, kBlockFrames, 2, 3, 0.f, 0.f, 0.f, 0.5f};
        const spatial::NativeProperty seq1Mute{42, kBlockFrames, 2, 2, 0.f, 0.f, 0.f, 0.0f};
        const spatial::NativeProperty contProp{42, kBlockFrames, 2, 0, 0.f, 0.f, 0.f, 0.0f};
        const spatial::NativeProperty refreshProp{42, kBlockFrames, 2, 2, 0.f, 0.f, 0.f, 0.25f};
        const std::vector<float> pcm(kBlockFrames, 0.8f);
        std::vector<float> out(static_cast<std::size_t>(kBlockFrames) * kChannels, 0.f);

        // Baseline without drop: seq0..4 -> steady-state 0.
        void* hNormal = nsp_spatial_create_layout(714);
        Expect(hNormal != nullptr, "Failed to create baseline renderer for lost mute test");
        Expect(nsp_spatial_process(hNormal, 0, 1, kBlockFrames, &seq0Prop, pcm.data(), out.data()) == 0,
               "Lost mute baseline seq 0 failed");
        Expect(nsp_spatial_process(hNormal, 1, 1, kBlockFrames, &seq1Mute, pcm.data(), out.data()) == 0,
               "Lost mute baseline seq 1 failed");
        for (std::uint64_t seq = 2; seq <= 4; ++seq) {
            Expect(nsp_spatial_process(hNormal, seq, 1, kBlockFrames, &contProp, pcm.data(), out.data()) == 0,
                   "Lost mute baseline continuation failed");
        }
        Expect(out[128 * kChannels + 0] == 0.f, "Baseline muted FL frame 128 of seq 4 must be 0");
        nsp_spatial_destroy(hNormal);

        // Dropped seq1 (lost mute): unknown post-gap slot must stay silent until refreshed.
        void* hDrop = nsp_spatial_create_layout(714);
        Expect(hDrop != nullptr, "Failed to create drop renderer for lost mute test");
        Expect(nsp_spatial_process(hDrop, 0, 1, kBlockFrames, &seq0Prop, pcm.data(), out.data()) == 0,
               "Lost mute drop seq 0 failed");
        for (std::uint64_t seq = 2; seq <= 4; ++seq) {
            Expect(nsp_spatial_process(hDrop, seq, 1, kBlockFrames, &contProp, pcm.data(), out.data()) == 0,
                   "Lost mute drop post-gap continuation failed");
            for (float s : out) {
                Expect(s == 0.f,
                       "Lost mute regression: pre-gap gain revived on seq " + std::to_string(seq));
            }
        }
        Expect(out[128 * kChannels + 0] == 0.f,
               "Lost mute regression: frame 128 of seq 4 revived pre-gap gain");

        // Explicit refresh on seq 5 resumes cleanly at the new gain (0.8 * 0.25 = 0.2) on seq 6.
        Expect(nsp_spatial_process(hDrop, 5, 1, kBlockFrames, &refreshProp, pcm.data(), out.data()) == 0,
               "Lost mute refresh seq 5 failed");
        Expect(nsp_spatial_process(hDrop, 6, 1, kBlockFrames, &contProp, pcm.data(), out.data()) == 0,
               "Lost mute post-refresh seq 6 failed");
        Expect(std::abs(out[128 * kChannels + 0] - 0.2f) < 1e-5f,
               "Post-refresh FL level mismatch after lost mute");
        nsp_spatial_destroy(hDrop);
    }

    // 3. Source reassignment regression:
    //    Dynamic object id=42 plays at FL (-1, 0, -1) gain 0.5 before a gap. The dropped packet
    //    reassigns id=42 to a different voice; unrefreshed post-gap flags==0 packets must stay
    //    silent instead of reviving the old FL voice, and an explicit refresh at FR (1, 0, -1)
    //    gain 0.25 must render only at FR with no stale FL energy.
    {
        constexpr std::uint32_t kBlockFrames = 512;
        const spatial::NativeProperty oldVoice{42, kBlockFrames, 1, 7, -1.f, 0.f, -1.f, 0.5f};
        const spatial::NativeProperty contProp{42, kBlockFrames, 1, 0, 0.f, 0.f, 0.f, 0.f};
        const spatial::NativeProperty reassignedVoice{42, kBlockFrames, 1, 7, 1.f, 0.f, -1.f, 0.25f};
        const std::vector<float> pcm(kBlockFrames, 0.8f);
        std::vector<float> out(static_cast<std::size_t>(kBlockFrames) * kChannels, 0.f);

        void* h = nsp_spatial_create_layout(714);
        Expect(h != nullptr, "Failed to create renderer for source reassignment test");
        Expect(nsp_spatial_process(h, 0, 1, kBlockFrames, &oldVoice, pcm.data(), out.data()) == 0,
               "Reassignment seq 0 failed");
        Expect(nsp_spatial_process(h, 1, 1, kBlockFrames, &contProp, pcm.data(), out.data()) == 0,
               "Reassignment seq 1 failed");
        // Confirm pre-gap voice is audible on FL and silent on FR.
        Expect(out[128 * kChannels + 0] > 0.2f, "Expected pre-gap voice energy on FL");
        Expect(std::abs(out[128 * kChannels + 1]) < 1e-5f, "Expected pre-gap voice silent on FR");

        // Drop seq 2 (reassignment packet); unrefreshed seq 3..4 must remain completely silent.
        for (std::uint64_t seq = 3; seq <= 4; ++seq) {
            Expect(nsp_spatial_process(h, seq, 1, kBlockFrames, &contProp, pcm.data(), out.data()) == 0,
                   "Reassignment post-gap continuation failed");
            for (float s : out) {
                Expect(s == 0.f,
                       "Source reassignment regression: old voice revived on seq " + std::to_string(seq));
            }
        }

        // Explicit refresh on seq 5 with reassigned FR voice renders at FR on seq 6 with no FL bleed.
        Expect(nsp_spatial_process(h, 5, 1, kBlockFrames, &reassignedVoice, pcm.data(), out.data()) == 0,
               "Reassignment refresh seq 5 failed");
        Expect(nsp_spatial_process(h, 6, 1, kBlockFrames, &contProp, pcm.data(), out.data()) == 0,
               "Reassignment post-refresh seq 6 failed");
        Expect(std::abs(out[128 * kChannels + 0]) < 1e-5f,
               "Source reassignment regression: stale FL energy leaked after refresh");
        Expect(out[128 * kChannels + 1] > 0.1f,
               "Expected reassigned voice energy on FR after explicit refresh");
        nsp_spatial_destroy(h);
    }

    // 4. Invalid post-gap packets (negative gain and NaN PCM) fail validation and latch r->failed.
    {
        std::vector<float> goodPcm(kFrames, 0.5f);
        std::vector<float> nanPcm(kFrames, 0.5f);
        nanPcm[10] = std::numeric_limits<float>::quiet_NaN();
        std::vector<float> out(static_cast<std::size_t>(kFrames) * kChannels, 0.f);
        spatial::NativeProperty initProp{1, kFrames, 2, 3, 0.f, 0.f, 0.f, 0.5f};
        spatial::NativeProperty contProp{1, kFrames, 2, 0, 0.f, 0.f, 0.f, 0.f};

        // Negative gain on sequence jump.
        void* h1 = nsp_spatial_create_layout(714);
        Expect(nsp_spatial_process(h1, 0, 1, kFrames, &initProp, goodPcm.data(), out.data()) == 0,
               "Init for post-gap negative gain test failed");
        spatial::NativeProperty negGain{1, kFrames, 2, 2, 0.f, 0.f, 0.f, -0.5f};
        Expect(nsp_spatial_process(h1, 3, 1, kFrames, &negGain, goodPcm.data(), out.data()) == -1,
               "Negative gain on sequence jump must fail");
        Expect(nsp_spatial_process(h1, 4, 1, kFrames, &contProp, goodPcm.data(), out.data()) == -1,
               "Failed state must remain latched after post-gap negative gain");
        nsp_spatial_destroy(h1);

        // NaN PCM on sequence jump.
        void* h2 = nsp_spatial_create_layout(714);
        Expect(nsp_spatial_process(h2, 0, 1, kFrames, &initProp, goodPcm.data(), out.data()) == 0,
               "Init for post-gap NaN PCM test failed");
        Expect(nsp_spatial_process(h2, 3, 1, kFrames, &contProp, nanPcm.data(), out.data()) == -1,
               "NaN PCM on sequence jump must fail");
        Expect(nsp_spatial_process(h2, 4, 1, kFrames, &contProp, goodPcm.data(), out.data()) == -1,
               "Failed state must remain latched after post-gap NaN PCM");
        nsp_spatial_destroy(h2);
    }

    // 5. Back-to-back discontinuities with refreshed post-gap metadata re-arm postResetFade_ cleanly.
    {
        void* h = nsp_spatial_create_layout(714);
        spatial::NativeProperty initProp{1, kFrames, 2, 3, 0.f, 0.f, 0.f, 0.5f};
        spatial::NativeProperty contProp{1, kFrames, 2, 0, 0.f, 0.f, 0.f, 0.f};
        std::vector<float> pcm(kFrames, 0.8f);
        std::vector<float> out(static_cast<std::size_t>(kFrames) * kChannels, 0.f);

        Expect(nsp_spatial_process(h, 0, 1, kFrames, &initProp, pcm.data(), out.data()) == 0, "b2b seq 0 failed");
        Expect(nsp_spatial_process(h, 1, 1, kFrames, &contProp, pcm.data(), out.data()) == 0, "b2b seq 1 failed");
        Expect(nsp_spatial_process(h, 4, 1, kFrames, &initProp, pcm.data(), out.data()) == 0, "b2b seq 4 failed");
        Expect(nsp_spatial_process(h, 7, 1, kFrames, &initProp, pcm.data(), out.data()) == 0, "b2b seq 7 failed");
        for (float s : out) Expect(s == 0.f, "Second back-to-back gap block must be priming silence");
        Expect(nsp_spatial_process(h, 8, 1, kFrames, &contProp, pcm.data(), out.data()) == 0, "b2b seq 8 failed");
        for (unsigned k = 0; k < 64; ++k) {
            const float expected = 0.4f * (static_cast<float>(k) / 64.f);
            const float got = out[static_cast<std::size_t>(32 + k) * kChannels + 0];
            Expect(std::abs(got - expected) < 1e-5f,
                   "Back-to-back discontinuity fade mismatch at offset " + std::to_string(k));
        }
        Expect(std::abs(out[96 * kChannels + 0] - 0.4f) < 1e-5f, "Back-to-back post-fade FL mismatch");
        nsp_spatial_destroy(h);
    }

    // 6. Short Flush() (< 64 frames) after MetadataRenderer::Reset() scales only available frames
    //    linearly from 0/64 to (fadeLen - 1)/64 without out-of-bounds access.
    {
        spatial::MetadataRenderer renderer(Layout714(), 48000, 1);
        constexpr unsigned kShortFrames = 20;
        std::vector<float> pcm(kShortFrames, 1.0f);
        std::vector<float> out(static_cast<std::size_t>(kShortFrames) * kChannels, 0.f);
        const std::array<spatial::MetadataEvent, 1> events{{
            {0, 0, spatial::MetadataBegin | spatial::MetadataBed | spatial::MetadataGain, 0,
             0.f, 0.f, 0.f, 0.5f, 0},
        }};
        const std::array<spatial::MetadataRenderer::PlanarLaneInput, 1> active{{{0, pcm, nullptr}}};

        renderer.Reset();
        renderer.ProcessPlanar(active, kShortFrames, events, out);
        std::vector<float> tail(renderer.Period() * kChannels, 0.f);
        const unsigned flushed = renderer.Flush(tail);
        Expect(flushed == renderer.Period(), "Short post-reset Flush returned unexpected frame count");
        const unsigned prefixZeros = renderer.Period() - kShortFrames;
        for (unsigned f = 0; f < prefixZeros; ++f) {
            Expect(tail[static_cast<std::size_t>(f) * kChannels + 0] == 0.f,
                   "Expected priming zeros before short flushed tail");
        }
        for (unsigned f = 0; f < kShortFrames; ++f) {
            const float expected = 0.5f * (static_cast<float>(f) / 64.f);
            const float got = tail[static_cast<std::size_t>(prefixZeros + f) * kChannels + 0];
            Expect(std::abs(got - expected) < 1e-5f,
                   "Short post-reset Flush fade mismatch at frame " + std::to_string(f));
        }
    }
}

}  // namespace

void* operator new(std::size_t size) {
    if (gCountAllocations) ++gAllocationCount;
    if (size == 0) size = 1;
    void* p = std::malloc(size);
    if (!p) throw std::bad_alloc();
    return p;
}

void operator delete(void* p) noexcept {
    std::free(p);
}

void operator delete(void* p, std::size_t) noexcept {
    std::free(p);
}

int main() {
    try {
        TestPanAdmOarPointEquivalenceAndZeroAlloc();
        TestZeroHeapAllocationsSteadyState(1);
        TestZeroHeapAllocationsSteadyState(160);
        TestPlanarVsInterleavedEquivalence();
        TestFailClosedValidation();
        TestOverlappingInputOutputBuffers();
        TestTblDefaultCoordinateSymmetryWithoutRearTopSpeakers();
        TestStableSlotAccumulationOrderAcrossRetirementAndReuse();
        TestMetadataRendererPlanarEdgeCases();
        TestObjectCountScalingPerformanceCheck();
        TestDiscontinuityUnknownSlotSilenceAndPostResetFade();
        std::cout << "spatial_renderer_planar_soa_tests: all tests passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "spatial_renderer_planar_soa_tests FAILED: " << e.what() << "\n";
        return 1;
    }
}
