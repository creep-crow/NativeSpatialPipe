// SPDX-License-Identifier: Apache-2.0
#include "spatial_renderer_c.h"
#include "native_scene.h"
#include "layout_presets.h"
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <vector>

namespace {
thread_local std::string error;
spatial::SpeakerLayout Layout(unsigned code) {
    const auto canonical=spatial::Canonical916Layout();
    spatial::SpeakerLayout result; result.name=L"NSP OLR order 7.1.4";
    for(const auto i:NspLayoutIndices(code))result.speakers.push_back(canonical.speakers[i]);
    return result;
}
bool RangesOverlap(const void* a, std::size_t aBytes, const void* b, std::size_t bBytes) noexcept {
    if (aBytes == 0 || bBytes == 0) return false;
    const auto aBegin = reinterpret_cast<std::uintptr_t>(a);
    const auto bBegin = reinterpret_cast<std::uintptr_t>(b);
    return aBegin < bBegin ? (bBegin - aBegin) < aBytes : (aBegin - bBegin) < bBytes;
}
struct Renderer {
    unsigned channels;
    spatial::NativeSpatialScene scene;
    explicit Renderer(unsigned code):channels(static_cast<unsigned>(NspLayoutIndices(code).size())),scene(Layout(code)){}
    std::optional<uint64_t> last;
    std::array<spatial::NativeProperty,160> propScratch{};
    std::array<spatial::NativeProperty,160> checkpointScratch{};
    std::vector<float> planarScratch;
    bool sealed{},failed{};
};
}
uint32_t nsp_spatial_abi(void){return 1;}
void* nsp_spatial_create(void){
    return nsp_spatial_create_layout(714);
}
void* nsp_spatial_create_layout(uint32_t code){
    try { error.clear();return new Renderer(code); }
    catch(const std::exception& e){error=e.what();return nullptr;}
    catch(...){error="Spatial renderer creation failed";return nullptr;}
}
int nsp_spatial_process(void* handle,uint64_t sequence,uint32_t objects,uint32_t frames,
    const void* properties,const void* planar,float* output){
    auto* r=static_cast<Renderer*>(handle);
    try {
        error.clear();
        if(!r||r->failed||r->sealed||!properties||!planar||!output||objects<1||objects>160||frames<1||frames>4096)
            throw std::runtime_error("Invalid spatial renderer input/state");
        // Allow recoverable sequence discontinuity resync via NativeSpatialScene::RenderInto;
        // fatal input, property, nonfinite PCM, and state errors still fail closed.
        spatial::NativePacketHeader h;h.stream=1;h.sequence=sequence;h.captureNs=1;
        h.objects=objects;h.frames=frames;h.bytes=objects*(32+frames*4);
        const std::size_t outCount=static_cast<std::size_t>(frames)*r->channels;
        const std::size_t outBytes=outCount*sizeof(float);
        const std::size_t propBytes=static_cast<std::size_t>(objects)*sizeof(spatial::NativeProperty);
        std::span<const spatial::NativeProperty> propSpan;
        if((reinterpret_cast<std::uintptr_t>(properties)%alignof(spatial::NativeProperty))==0 &&
            !RangesOverlap(properties,propBytes,output,outBytes)){
            propSpan={static_cast<const spatial::NativeProperty*>(properties),objects};
        } else {
            std::memcpy(r->propScratch.data(),properties,propBytes);
            propSpan={r->propScratch.data(),objects};
        }
        const std::size_t sampleCount=static_cast<std::size_t>(objects)*frames;
        const std::size_t planarBytes=sampleCount*sizeof(float);
        std::span<const float> planarSpan;
        if((reinterpret_cast<std::uintptr_t>(planar)%alignof(float))==0 &&
            !RangesOverlap(planar,planarBytes,output,outBytes)){
            planarSpan={static_cast<const float*>(planar),sampleCount};
        } else {
            if(r->planarScratch.size()<sampleCount)r->planarScratch.resize(sampleCount);
            std::memcpy(r->planarScratch.data(),planar,planarBytes);
            planarSpan={r->planarScratch.data(),sampleCount};
        }
        std::span<const spatial::NativeProperty> checkpointSpan;
        if(r->last && (*r->last==~std::uint64_t{0} || sequence!=*r->last+1)){
            checkpointSpan=r->scene.BuildStreamCheckpoint(h.stream,propSpan,r->checkpointScratch);
            h.flags|=spatial::NativeStateCheckpoint;
            h.bytes+=static_cast<std::uint32_t>(objects*sizeof(spatial::NativeProperty));
        }
        r->scene.RenderInto(h,propSpan,planarSpan,checkpointSpan,std::span<float>(output,outCount));
        r->last=sequence;
        return 0;
    }catch(const std::exception& e){if(r)r->failed=true;error=e.what();return -1;}
    catch(...){if(r)r->failed=true;error="Spatial renderer failed";return -1;}
}
int nsp_spatial_flush(void* handle,float* output,uint32_t capacity){
    auto* r=static_cast<Renderer*>(handle);
    try {
        error.clear();
        if(!r||r->sealed||r->failed||!output||capacity<512)throw std::runtime_error("Invalid spatial flush/state");
        const auto tail=r->scene.FlushStream(1);r->sealed=true;
        if(!tail.empty())std::memcpy(output,tail.data(),tail.size()*sizeof(float));return static_cast<int>(tail.size()/r->channels);
    }catch(const std::exception& e){if(r)r->failed=true;error=e.what();return -1;}
    catch(...){if(r)r->failed=true;error="Spatial flush failed";return -1;}
}
void nsp_spatial_destroy(void* p){delete static_cast<Renderer*>(p);}
const char* nsp_spatial_error(void){return error.c_str();}
