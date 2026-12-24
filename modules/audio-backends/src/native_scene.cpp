// SPDX-License-Identifier: Apache-2.0
#include "native_scene.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>
#include <stdexcept>

namespace spatial {
void ValidateNativeHeader(const NativePacketHeader& h) {
    if (h.magic != 0x3150534e || (h.flags & ~NativeStateCheckpoint) || h.sampleRate != 48000 ||
        h.objects < 1 || h.objects > 160 || h.frames < 1 || h.frames > 4096 ||
        h.bytes != h.objects * (32 + h.frames * 4 + ((h.flags&NativeStateCheckpoint)?32:0)) || !h.captureNs)
        throw std::runtime_error("Invalid NSP1 header; only 48 kHz float32 basic objects are supported");
}
NativePacket DecodeNativePacket(const NativePacketHeader& h, std::span<const std::uint8_t> data) {
    ValidateNativeHeader(h);
    if (data.size() != h.bytes) throw std::runtime_error("Truncated NSP1 payload");
    NativePacket p{h};
    p.properties.resize(h.objects);
    p.planar.resize(static_cast<std::size_t>(h.objects) * h.frames);
    std::memcpy(p.properties.data(), data.data(), h.objects * 32);
    std::memcpy(p.planar.data(), data.data() + h.objects * 32, p.planar.size() * 4);
    if(h.flags&NativeStateCheckpoint){
        p.checkpoint.resize(h.objects);
        std::memcpy(p.checkpoint.data(),data.data()+h.objects*(32+h.frames*4),h.objects*32);
        for(std::size_t i=0;i<p.checkpoint.size();++i){
            const auto& s=p.checkpoint[i];const auto& v=p.properties[i];
            if(s.candidateId!=v.candidateId||s.type!=v.type||s.frames!=h.frames||(s.flags&~6U)||
                !std::isfinite(s.x)||!std::isfinite(s.y)||!std::isfinite(s.z)||!std::isfinite(s.gain)||s.gain<0)
                throw std::runtime_error("Invalid native metadata checkpoint");
        }
    }
    for (const auto& v : p.properties) {
        if (v.frames != h.frames || !std::isfinite(v.x) || !std::isfinite(v.y) ||
            !std::isfinite(v.z) || !std::isfinite(v.gain) || v.gain < 0)
            throw std::runtime_error("Invalid native object property");
    }
    if (std::any_of(p.planar.begin(), p.planar.end(), [](float v) { return !std::isfinite(v); }))
        throw std::runtime_error("Nonfinite native object PCM");
    return p;
}
NativeSpatialScene::NativeSpatialScene(const SpeakerLayout& layout) : layout_(layout) {

}
void NativeSpatialScene::RetireStream(std::uint64_t stream) {
    if (auto it = streams_.find(stream); it != streams_.end()) {
        stats_.retires += it->second.slotCount; streams_.erase(it);
    }
}
void NativeSpatialScene::Reset() {
    for (const auto& [id,s] : streams_) stats_.retires += s.slotCount;
    streams_.clear();
}
std::span<const NativeProperty> NativeSpatialScene::BuildStreamCheckpoint(
    std::uint64_t streamId,
    std::span<const NativeProperty> properties,
    std::span<NativeProperty> outCheckpoint) const {
    if (properties.size() > 160 || outCheckpoint.size() < properties.size())
        throw std::runtime_error("Invalid native metadata checkpoint buffer");
    for (std::size_t i = 0; i < properties.size(); ++i) {
        const auto& v = properties[i];
        outCheckpoint[i] = NativeProperty{v.candidateId, v.frames, v.type, 0U, 0.f, 0.f, 0.f, 0.f};
    }
    const auto streamIt = streams_.find(streamId);
    if (streamIt == streams_.end() || streamIt->second.slotCount == 0) {
        return outCheckpoint.first(properties.size());
    }
    const auto& stream = streamIt->second;
    const auto supported = [](std::uint32_t type) {
        return type != 0 && (type & (type - 1)) == 0 && type <= 524288U;
    };
    const auto identity = [](const NativeProperty& v) {
        return (static_cast<std::uint64_t>(v.type) << 32) | v.candidateId;
    };
    std::array<bool, 160> isSupported{};
    std::array<std::uint64_t, 160> identities{};
    std::array<std::uint64_t, 160> sortedIds{};
    std::size_t supCount = 0;
    for (std::size_t i = 0; i < properties.size(); ++i) {
        const auto& v = properties[i];
        if (supported(v.type)) {
            isSupported[i] = true;
            const auto id = identity(v);
            identities[i] = id;
            sortedIds[supCount++] = id;
        }
    }
    std::sort(sortedIds.begin(), sortedIds.begin() + supCount);
    const auto isDuplicateId = [&](std::uint64_t key) {
        const auto endIt = sortedIds.begin() + supCount;
        const auto it = std::lower_bound(sortedIds.begin(), endIt, key);
        return it != endIt && (it + 1) != endIt && *(it + 1) == key;
    };
    const auto slotBegin = stream.slots.begin();
    const auto slotEnd = slotBegin + stream.slotCount;
    for (std::size_t i = 0; i < properties.size(); ++i) {
        const auto& v = properties[i];
        if (!isSupported[i] || (v.flags & 1U)) continue;
        const auto key = identities[i];
        if (isDuplicateId(key)) continue;
        const auto pos = std::lower_bound(slotBegin, slotEnd, key,
            [](const SlotEntry& e, std::uint64_t k) { return e.key < k; });
        if (pos == slotEnd || pos->key != key || pos->slot.type != v.type) continue;
        auto& cp = outCheckpoint[i];
        if (pos->slot.gainKnown) {
            cp.flags |= 2U;
            cp.gain = pos->slot.gain;
        }
        if (pos->slot.positionKnown) {
            cp.flags |= 4U;
            cp.x = pos->slot.x;
            cp.y = pos->slot.y;
            cp.z = pos->slot.z;
        }
    }
    return outCheckpoint.first(properties.size());
}
std::vector<float> NativeSpatialScene::Render(const NativePacket& p) {
    ValidateNativeHeader(p.header);
    std::vector<float> mix(static_cast<std::size_t>(p.header.frames) * layout_.speakers.size());
    RenderInto(p.header, p.properties, p.planar, p.checkpoint, mix);
    return mix;
}
void NativeSpatialScene::RenderInto(const NativePacketHeader& h,
                                    std::span<const NativeProperty> properties,
                                    std::span<const float> planar,
                                    std::span<const NativeProperty> checkpoint,
                                    std::span<float> output) {
    ValidateNativeHeader(h);
    if (properties.size() != h.objects || planar.size() != static_cast<std::size_t>(h.objects) * h.frames ||
        checkpoint.size() != ((h.flags & NativeStateCheckpoint) ? h.objects : 0) ||
        output.size() != static_cast<std::size_t>(h.frames) * layout_.speakers.size())
        throw std::runtime_error("Native packet dimensions do not match its header");
    for (const auto& v : properties) {
        if (v.frames != h.frames || !std::isfinite(v.x) || !std::isfinite(v.y) ||
            !std::isfinite(v.z) || !std::isfinite(v.gain) || v.gain < 0)
            throw std::runtime_error("Invalid native object property");
    }
    if (h.flags & NativeStateCheckpoint) {
        for (std::size_t i = 0; i < checkpoint.size(); ++i) {
            const auto& s = checkpoint[i];
            const auto& v = properties[i];
            if (s.candidateId != v.candidateId || s.type != v.type || s.frames != h.frames || (s.flags & ~6U) ||
                !std::isfinite(s.x) || !std::isfinite(s.y) || !std::isfinite(s.z) || !std::isfinite(s.gain) || s.gain < 0)
                throw std::runtime_error("Invalid native metadata checkpoint");
        }
    }
    if (!streams_.contains(h.stream) && streams_.size() >= 16)
        throw std::runtime_error("Native spatial stream limit (16) exceeded");
    auto& stream = streams_[h.stream];
    if (stream.seen && (stream.sequence == ~std::uint64_t{0} || h.sequence != stream.sequence + 1)) {
        ++stats_.gaps; stats_.retires += stream.slotCount; stream.slotCount = 0;
        if (stream.renderer) stream.renderer->Reset();
    }
    if (!stream.renderer) {
        stream.renderer = std::make_unique<MetadataRenderer>(layout_, 48000, 160);
        stream.events.reserve(512);
        stream.ends.reserve(160);
    }
    stream.events.clear();
    stream.ends.clear();
    stream.seen = true; stream.sequence = h.sequence;
    const auto supported = [](std::uint32_t type) {
        return type != 0 && (type & (type - 1)) == 0 && type <= 524288U;
    };
    constexpr std::uint64_t transient = 1ULL << 63;
    const auto identity = [](const NativeProperty& v) {
        return (static_cast<std::uint64_t>(v.type) << 32) | v.candidateId;
    };
    std::array<bool, 160> isSupported{};
    std::array<std::uint64_t, 160> identities{};
    std::array<std::uint64_t, 160> sortedIds{};
    std::array<std::uint32_t, 160> sortedRawIds{};
    std::size_t supCount = 0;
    for (std::size_t i = 0; i < properties.size(); ++i) {
        const auto& v = properties[i];
        if (supported(v.type)) {
            isSupported[i] = true;
            const auto id = identity(v);
            identities[i] = id;
            sortedIds[supCount] = id;
            sortedRawIds[supCount] = v.candidateId;
            ++supCount;
        }
    }
    std::sort(sortedIds.begin(), sortedIds.begin() + supCount);
    std::sort(sortedRawIds.begin(), sortedRawIds.begin() + supCount);
    bool collision = false;
    for (std::size_t i = 1; i < supCount; ++i) {
        if (sortedRawIds[i] == sortedRawIds[i - 1]) { collision = true; break; }
    }
    stats_.identityCollisionPackets += collision;
    const auto isDuplicateId = [&](std::uint64_t key) {
        const auto endIt = sortedIds.begin() + supCount;
        const auto it = std::lower_bound(sortedIds.begin(), endIt, key);
        return it != endIt && (it + 1) != endIt && *(it + 1) == key;
    };
    const auto validateSliceFinite = [&](std::span<const float> slice) {
        for (float sample : slice) {
            if (!std::isfinite(sample)) throw std::runtime_error("Nonfinite native object PCM");
        }
    };
    std::array<std::pair<std::uint64_t, const NativeProperty*>, 160> present{};
    std::size_t presentCount = 0;
    std::array<std::uint64_t, 160> keys{};
    std::array<bool, 160> accepted{};
    for (std::size_t i = 0; i < properties.size(); ++i) {
        if (!isSupported[i]) continue;
        const auto& v = properties[i];
        auto key = identities[i];
        if (isDuplicateId(key)) {
            ++stats_.ambiguousObjects;
            // No source lifetime can be inferred from two equal candidate IDs.
            // Exact zero PCM needs no state and contributes exactly zero. Do
            // not use a threshold, a stale gain, or a guessed slot association.
            const auto slice = planar.subspan(i * h.frames, h.frames);
            if (std::all_of(slice.begin(), slice.end(), [](float x) { return x == 0.f; })) {
                ++stats_.silentCollisionBlocks; continue;
            }
            // Preserve independently specified audible objects as isolated
            // one-packet lifetimes. Never merge PCM or inherit a sibling's
            // deltas. This cannot reconstruct cross-block position smoothing.
            const bool complete = (v.flags & 1U) || ((v.flags & 2U) && (v.type != 1 || (v.flags & 4U)));
            if (!complete) {
                validateSliceFinite(slice);
                ++stats_.ambiguousStateBlocks; ++stats_.unknownStateBlocks; continue;
            }
            key = transient | i; ++stats_.collisionSnapshotBlocks;
        }
        keys[i] = key; accepted[i] = true;
        present[presentCount++] = {key, &v};
    }
    std::sort(present.begin(), present.begin() + presentCount,
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::array<bool, 160> used{};
    std::size_t writeIdx = 0;
    const auto presentEnd = present.begin() + presentCount;
    for (std::size_t idx = 0; idx < stream.slotCount; ++idx) {
        const auto& entry = stream.slots[idx];
        const auto current = std::lower_bound(present.begin(), presentEnd, entry.key,
            [](const auto& p, std::uint64_t k) { return p.first < k; });
        const bool found = (current != presentEnd && current->first == entry.key);
        if ((entry.key & transient) || !found || current->second->type != entry.slot.type || (current->second->flags & 1U)) {
            stream.events.push_back({0, entry.slot.lane, MetadataEnd});
            ++stats_.retires;
        } else {
            used[entry.slot.lane] = true;
            if (writeIdx != idx) stream.slots[writeIdx] = entry;
            ++writeIdx;
        }
    }
    stream.slotCount = writeIdx;
    std::array<std::uint64_t, 160> ended{};
    std::size_t endedCount = 0;
    std::array<MetadataRenderer::PlanarLaneInput, 160> activeLanes{};
    std::array<bool, 160> activeNonzero{};
    std::size_t activeCount = 0;
    for (std::size_t i = 0; i < properties.size(); ++i) {
        const auto& v = properties[i];
        const auto slice = planar.subspan(i * h.frames, h.frames);
        if (!isSupported[i]) { validateSliceFinite(slice); ++stats_.unknownTypes; continue; }
        if (!accepted[i]) continue;
        const auto key = keys[i];
        const auto slotBegin = stream.slots.begin();
        const auto slotEnd = slotBegin + stream.slotCount;
        const auto pos = std::lower_bound(slotBegin, slotEnd, key,
            [](const SlotEntry& e, std::uint64_t k) { return e.key < k; });
        const bool created = (pos == slotEnd || pos->key != key);
        Slot* slotPtr = nullptr;
        if (created) {
            const auto free = std::find(used.begin(), used.end(), false);
            if (free == used.end() || stream.slotCount >= 160)
                throw std::runtime_error("Native object lane limit exceeded");
            const std::size_t insertIdx = static_cast<std::size_t>(pos - slotBegin);
            for (std::size_t moveIdx = stream.slotCount; moveIdx > insertIdx; --moveIdx)
                stream.slots[moveIdx] = stream.slots[moveIdx - 1];
            ++stream.slotCount;
            stream.slots[insertIdx] = {key, Slot{}};
            slotPtr = &stream.slots[insertIdx].slot;
            slotPtr->candidateId = v.candidateId; slotPtr->type = v.type; ++stats_.creates;
            slotPtr->lane = static_cast<unsigned>(free - used.begin()); used[slotPtr->lane] = true;
            // Only a witnessed creation permits public API defaults. Joining
            // an existing life or recovering a packet gap remains unknown.
            if (v.flags & 1U) { slotPtr->gain = 1; slotPtr->gainKnown = true; slotPtr->positionKnown = true; }
            // A dropped packet may have held the only gain/position update or
            // a complete new lifetime. Seed solely from the capture-side
            // checkpoint; continuous lifetimes still use original deltas.
            if (!checkpoint.empty() && !(key & transient)) {
                const auto& cp = checkpoint[i];
                if (cp.flags & 2U) { slotPtr->gain = cp.gain; slotPtr->gainKnown = true; }
                if (cp.flags & 4U) { slotPtr->x = cp.x; slotPtr->y = cp.y; slotPtr->z = cp.z; slotPtr->positionKnown = true; }
                ++stats_.checkpointRestores;
            }
        } else {
            slotPtr = &pos->slot;
        }
        auto& s = *slotPtr;
        if (v.flags & ~15U) ++stats_.unknownFlagBlocks;
        if ((v.flags & 8U) || (key & transient)) {
            stream.ends.push_back({h.frames, s.lane, MetadataEnd});
            ended[endedCount++] = key;
        }
        if (v.flags & 2) { s.gain = v.gain; s.gainKnown = true; ++stats_.updates; }
        if (v.type == 1 && (v.flags & 4)) {
            s.x = v.x; s.y = v.y; s.z = v.z; s.positionKnown = true;
            ++stats_.updates;
        }
        if (!s.gainKnown || (v.type == 1 && !s.positionKnown)) {
            validateSliceFinite(slice);
            ++stats_.unknownStateBlocks; continue;
        }
        // Wwise reuses persistent native pool slots: an unused slot can carry
        // an explicit zero-position/zero-gain sentinel before another voice
        // takes it. End only its renderer history, not the observed native
        // identity or metadata. Otherwise position smoothing walks towards
        // the sentinel and contaminates the next audible voice. Exact silence
        // is required; ordinary silent PCM, muted motion at a real position,
        // omitted delta fields and unknown state are not pool sentinels.
        const bool parked = v.type == 1 && s.gain == 0.f && s.x == 0.f && s.y == 0.f && s.z == 0.f &&
            std::all_of(slice.begin(), slice.end(), [](float sample) { return sample == 0.f; });
        if (parked) {
            if (s.renderStarted) stream.events.push_back({0, s.lane, MetadataEnd});
            s.renderStarted = false; s.parked = true; ++stats_.parkedObjectBlocks;
            continue;
        }
        if (s.parked) { s.parked = false; ++stats_.parkedObjectRestarts; }
        {
            constexpr std::uint32_t bedTypes[]{2,4,8,16,128,256,32,64,0,0,512,1024,0,0,2048,4096};
            int bed = -1;
            for (int c = 0; c < 16; ++c) if (bedTypes[c] == v.type) bed = c;
            if (v.type == 8192 || v.type == 262144) bed = 0;
            if (v.type == 16384 || v.type == 524288) bed = 1;
            if (v.type == 32768) bed = 4;
            if (v.type == 65536) bed = 5;
            const unsigned flags = MetadataGain | MetadataPosition | MetadataBed | (s.renderStarted ? 0U : MetadataBegin);
            // Native coordinates are metres, X right/Y up/Z rear. Project
            // unsupported negative height onto the floor, then scale all
            // supported axes together for positions outside the unit room.
            // Independent component clamps would turn (2,0,-4) into (1,1,0),
            // changing the direction compared with the same ray (0.5,0,-1).
            // Retain in-room point placement and the producer's PCM/gain;
            // this adapter does not add distance attenuation.
            const float height = std::max(s.y, 0.f);
            const float extent = std::max({1.f, std::abs(s.x), height, std::abs(s.z)});
            stream.events.push_back({0, s.lane, flags, bed,
                s.x / extent, v.type == 131072 ? -1.f : -s.z / extent,
                height / extent, s.gain, h.frames});
            s.renderStarted = true;
        }
        activeNonzero[activeCount] = false;
        activeLanes[activeCount] = {s.lane, slice, v.type == 1 ? &activeNonzero[activeCount] : nullptr};
        ++activeCount;
    }
    // EOS applies after the complete captured block. Windows has already
    // zero-filled any short EOS tail; the private frame field is block length.
    stream.events.insert(stream.events.end(), stream.ends.begin(), stream.ends.end());
    stream.renderer->ProcessPlanar(
        std::span<const MetadataRenderer::PlanarLaneInput>(activeLanes.data(), activeCount),
        h.frames, stream.events, output);
    for (std::size_t ai = 0; ai < activeCount; ++ai) {
        if (activeNonzero[ai]) ++stats_.nonzeroDynamicBlocks;
    }
    for (std::size_t ei = 0; ei < endedCount; ++ei) {
        const auto id = ended[ei];
        const auto slotBegin = stream.slots.begin();
        const auto slotEnd = slotBegin + stream.slotCount;
        const auto pos = std::lower_bound(slotBegin, slotEnd, id,
            [](const SlotEntry& e, std::uint64_t k) { return e.key < k; });
        if (pos != slotEnd && pos->key == id) {
            const std::size_t eraseIdx = static_cast<std::size_t>(pos - slotBegin);
            for (std::size_t moveIdx = eraseIdx + 1; moveIdx < stream.slotCount; ++moveIdx)
                stream.slots[moveIdx - 1] = stream.slots[moveIdx];
            --stream.slotCount;
        }
        ++stats_.retires;
    }
    for (float sample : output) {
        if (!std::isfinite(sample)) throw std::runtime_error("Native spatial mix overflow");
        if (std::abs(sample) > 1) ++stats_.clippedSamples; // Headroom warning, no pre-gain hard clipping.
    }
    ++stats_.packets; stats_.frames += h.frames;
}
std::vector<float> NativeSpatialScene::FlushStream(std::uint64_t id) {
    auto it=streams_.find(id);
    if (it==streams_.end() || !it->second.renderer) return {};
    auto& renderer=*it->second.renderer;
    std::vector<float> result(renderer.Period()*layout_.speakers.size());
    result.resize(renderer.Flush(result)*layout_.speakers.size());
    return result;
}
std::vector<float> NativeSpatialScene::BreakRendering(std::uint64_t id) {
    auto tail=FlushStream(id);
    if(auto it=streams_.find(id);it!=streams_.end()) {
        // The sample clock paused, not the object lifetime. Keep witnessed
        // gain/position deltas, but finish the old lookahead before the gap.
        it->second.renderer.reset();
        for(std::size_t idx=0;idx<it->second.slotCount;++idx)it->second.slots[idx].slot.renderStarted=false;
    }
    return tail;
}
}
