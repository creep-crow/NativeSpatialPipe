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
        TestObjectCountScalingPerformanceCheck();
        std::cout << "spatial_renderer_planar_soa_tests: all tests passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "spatial_renderer_planar_soa_tests FAILED: " << e.what() << "\n";
        return 1;
    }
}
