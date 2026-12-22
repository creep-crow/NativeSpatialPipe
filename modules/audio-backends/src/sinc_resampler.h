// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <array>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <stdexcept>

namespace spatial {
// Band-limited variable-ratio interpolation. All channels use exactly the
// same source position and coefficients. Call only on the worker, never ASIO.
// The coefficients are libsamplerate 0.2.2's best-quality filter (BSD-2-Clause).
// Its documented quality is not a substitute for testing this adapter.
class HighQualitySinc {
public:
    static double Coefficient(double distance);
    static unsigned Radius(double step) {return static_cast<unsigned>(std::ceil(143.*std::max(1.,step)));}

    static void SampleContiguous(
        double position,
        double step,
        std::size_t channels,
        const float* frames,
        std::int64_t baseFrame,
        std::size_t frameCount,
        std::span<float> out);

    static void SampleRing(
        double position,
        double step,
        std::size_t channels,
        const float* ringData,
        std::size_t ringCapacity,
        std::int64_t validBegin,
        std::int64_t validEnd,
        std::span<float> out);

    template<class GetFrame>
    static void Sample(double position,double step,std::size_t channels,GetFrame get,std::span<float> out) {
        SampleCallback(
            position,
            step,
            channels,
            [](void* ctx, std::int64_t f) -> const float* {
                return (*static_cast<GetFrame*>(ctx))(f);
            },
            &get,
            out);
    }

private:
    static void SampleCallback(
        double position,
        double step,
        std::size_t channels,
        const float* (*getFrame)(void*, std::int64_t),
        void* ctx,
        std::span<float> out);
};
}
