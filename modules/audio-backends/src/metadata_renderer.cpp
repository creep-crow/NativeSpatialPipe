// SPDX-License-Identifier: Apache-2.0
#include "metadata_renderer.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace spatial {
SpeakerLayout Canonical916Layout() {
    // MetadataBed indices are a stable input ABI, not the public output order.
    // Output layouts select/reorder these speaker identities through FindSpeaker.
    SpeakerLayout layout;
    layout.name=L"Canonical 9.1.6";
    layout.speakers={{L"FL",-30,0,0},{L"FR",30,0,0},{L"FC",0,0,0},{L"LFE",0,0,0},
        {L"BL",-150,0,0},{L"BR",150,0,0},{L"SL",-90,0,0},{L"SR",90,0,0},
        {L"FWL",-60,0,0},{L"FWR",60,0,0},{L"TFL",-45,45,0},{L"TFR",45,45,0},
        {L"TML",-90,90,0},{L"TMR",90,90,0},{L"TBL",-135,45,0},{L"TBR",135,45,0}};
    return layout;
}
MetadataRenderer::MetadataRenderer(const SpeakerLayout& layout, unsigned rate, unsigned objects)
    : layout_(layout),
      period_(rate==48000 ? 512 : 1024), channels_(static_cast<unsigned>(layout.speakers.size())), objects_(objects) {
    if ((rate!=48000 && rate!=96000) || objects<1 || objects>160)
        throw std::invalid_argument("Metadata renderer supports 48/96 kHz and 1..160 sources");
    const float exponent=-(static_cast<float>(period_)/(static_cast<float>(rate)*.025f));
    oldCoefficient_=static_cast<float>(std::exp(static_cast<double>(exponent)));
    newCoefficient_=1.f-oldCoefficient_;
    lanes_.resize(objects_);
    for (auto& lane:lanes_) {
        lane.pcm.resize(period_);
        lane.segments.reserve(8);
    }
    ready_.resize(period_*channels_);
    // Validate and prepare directly for the selected output geometry.
    std::array<float,16> warmupGains{};
    PanAdmOarPointInto(layout_,0,0,0,warmupGains);
    const auto semantics=Canonical916Layout();
    const std::array<std::array<double,3>,16> positions{{
        {-1,1,0},{1,1,0},{0,1,0},{0,0,0},
        {-1,-1,0},{1,-1,0},{-1,0,0},{1,0,0},
        {-1,1-2*5285./32767,0},{1,1-2*5285./32767,0},
        {2*7928./32767-1,1-2*7928./32767,1},{2*24840./32767-1,1-2*7928./32767,1},
        {2*7928./32767-1,0,1},{2*24840./32767-1,0,1},
        {2*7928./32767-1,1-2*24840./32767,1},{2*24840./32767-1,1-2*24840./32767,1}}};
    for(unsigned source=0;source<16;++source) {
        if(auto destination=layout_.FindSpeaker(semantics.speakers[source].name)) bedGains_[source][*destination]=1;
        else if(source!=3) { // Never invent full-range or LFE content for absent LFE.
            const auto& p=positions[source];
            std::array<float,16> gains{};
            PanAdmOarPointInto(layout_,p[0],p[1],p[2],gains);
            for(unsigned c=0;c<channels_;++c)bedGains_[source][c]=gains[c];
        }
    }
}
void MetadataRenderer::Reset() {
    position_=0; fill_=0; finished_=false; postResetFade_=true;
    std::fill(ready_.begin(),ready_.end(),0.f);
    liveMask_.fill(0);
    touchedMask_.fill(0);
    for (auto& lane:lanes_) {
        auto pcmStorage=std::move(lane.pcm);
        auto segStorage=std::move(lane.segments);
        segStorage.clear();
        lane=Lane{};
        lane.pcm=std::move(pcmStorage);
        lane.segments=std::move(segStorage);
    }
}
double MetadataRenderer::Amplitude(const Lane& lane) const {
    const double alpha=lane.ramp ? std::min(1.0,static_cast<double>(position_-lane.gainStart)/lane.ramp) : 1.0;
    return lane.initial+(lane.target-lane.initial)*alpha;
}
void MetadataRenderer::Apply(const MetadataEvent& e) {
    auto& lane=lanes_[e.object];
    const bool begin=(e.flags&MetadataBegin)!=0;
    if (begin) {
        liveMask_[e.object>>6]|=std::uint64_t{1}<<(e.object&63);
        lane.live=true; ++lane.generation;
        lane.position={0,1,0}; lane.bed=-1; lane.inactive=false;
        lane.initial=lane.target=1; lane.ramp=0; lane.gainStart=position_;
    }
    if (e.flags&MetadataPosition) lane.position={e.x,e.y,e.z};
    if (e.flags&MetadataBed) lane.bed=e.bed;
    if (e.flags&MetadataGain) {
        const bool inactive=(e.flags&MetadataInactive)!=0;
        lane.initial=Amplitude(lane);
        lane.target=e.gain;
        lane.ramp=(begin || inactive || lane.inactive) ? 0 : e.rampSamples;
        lane.gainStart=position_;
        lane.inactive=inactive;
    }
    if (e.flags&MetadataEnd) {
        liveMask_[e.object>>6]&=~(std::uint64_t{1}<<(e.object&63));
        lane.live=false;
    }
}
void MetadataRenderer::AppendSegment(unsigned object, unsigned start, unsigned end) {
    auto& lane=lanes_[object];
    touchedMask_[object>>6]|=std::uint64_t{1}<<(object&63);
    if (!lane.segments.empty()) {
        auto& back=lane.segments.back();
        if (back.end==start && back.generation==lane.generation && back.bed==lane.bed) {
            back.end=end;
            back.position=lane.position;
            return;
        }
    }
    lane.segments.push_back({start,end,lane.generation,lane.bed,lane.position});
}
void MetadataRenderer::ValidateEvents(unsigned frames, std::span<const MetadataEvent> events) const {
    unsigned previous=0;
    for (const auto& e:events) {
        if (e.offset>frames || e.offset<previous || e.object>=objects_ || (e.flags&~63U) ||
            ((e.flags&MetadataPosition) && (!std::isfinite(e.x) || !std::isfinite(e.y) ||
                !std::isfinite(e.z) || (std::abs(e.x)>1 || std::abs(e.y)>1 || e.z<0 || e.z>1))) ||
            ((e.flags&MetadataGain) && (!std::isfinite(e.gain) || e.gain<0)) ||
            ((e.flags&MetadataBed) && (e.bed < -1 || e.bed>=16)))
            throw std::invalid_argument("Invalid metadata event or unsorted event timestamps");
        previous=e.offset;
    }
}
template <typename InputSource>
void MetadataRenderer::ProcessChunks(unsigned frames, std::span<const MetadataEvent> events,
    std::span<float> output, InputSource& source) {
    std::size_t event=0;
    unsigned chunkStart=0;
    while (chunkStart<frames) {
        while (event<events.size() && events[event].offset==chunkStart) Apply(events[event++]);
        unsigned nextStop=frames;
        if (event<events.size() && events[event].offset<nextStop) nextStop=events[event].offset;
        const unsigned periodSpace=period_-fill_;
        if (chunkStart+periodSpace<nextStop) nextStop=chunkStart+periodSpace;
        const unsigned n=nextStop-chunkStart;
        std::copy_n(ready_.data()+fill_*channels_,static_cast<std::size_t>(n)*channels_,
                    output.data()+static_cast<std::size_t>(chunkStart)*channels_);
        source.BeginChunk();
        for (unsigned word=0;word<3;++word) {
            for (std::uint64_t bits=liveMask_[word];bits!=0;bits&=bits-1) {
                const unsigned object=(word<<6)|static_cast<unsigned>(std::countr_zero(bits));
                auto& lane=lanes_[object];
                AppendSegment(object,fill_,fill_+n);
                float* dst=lane.pcm.data()+fill_;
                auto reader=source.BeginLane(object,chunkStart);
                if (!reader.HasInput()) {
                    std::fill_n(dst,n,0.f);
                    continue;
                }
                const bool ramping=lane.ramp!=0 && lane.initial!=lane.target &&
                    position_<lane.gainStart+lane.ramp;
                if (!ramping) {
                    const float amp=static_cast<float>(lane.target);
                    for (unsigned k=0;k<n;++k) {
                        dst[k]=reader.Read(k)*amp;
                    }
                } else {
                    const double diff=lane.target-lane.initial;
                    const double rampDenom=static_cast<double>(lane.ramp);
                    for (unsigned k=0;k<n;++k) {
                        const float s=reader.Read(k);
                        const double alpha=std::min(1.0,static_cast<double>((position_+k)-lane.gainStart)/rampDenom);
                        dst[k]=s*static_cast<float>(lane.initial+diff*alpha);
                    }
                }
                reader.Finish();
            }
        }
        source.FinishChunk(liveMask_,chunkStart,n);
        position_+=n;
        fill_+=n;
        if (fill_==period_) { RenderPeriod(period_); fill_=0; }
        chunkStart=nextStop;
    }
    while (event<events.size()) Apply(events[event++]); // zero-duration boundary events
}
void MetadataRenderer::ProcessPlanar(std::span<const PlanarLaneInput> activeLanes, unsigned frames,
    std::span<const MetadataEvent> events, std::span<float> output) {
    if (finished_ || frames>65536 || output.size()!=static_cast<std::size_t>(frames)*channels_ ||
        events.size()>1048576 || activeLanes.size()>objects_)
        throw std::invalid_argument("Invalid metadata stream block dimensions or finished stream");
    ValidateEvents(frames,events);
    struct PlanarInputSource {
        std::span<const PlanarLaneInput> activeLanes;
        std::array<const PlanarLaneInput*,160> laneInputs{};
        std::size_t activeIngested{};

        struct LaneReader {
            const PlanarLaneInput* input{};
            const float* src{};
            bool nz{};

            bool HasInput() const { return input!=nullptr; }
            float Read(unsigned k) {
                const float s=src[k];
                if (!std::isfinite(s)) throw std::invalid_argument("Nonfinite object PCM");
                nz|=(s!=0.f);
                return s;
            }
            void Finish() const {
                if (input->nonzero && nz) *input->nonzero=true;
            }
        };

        void BeginChunk() { activeIngested=0; }
        LaneReader BeginLane(unsigned object, unsigned chunkStart) {
            const PlanarLaneInput* input=laneInputs[object];
            if (!input) return {};
            ++activeIngested;
            return {input,input->pcm.data()+chunkStart,false};
        }
        void FinishChunk(const std::array<std::uint64_t,3>& liveMask, unsigned chunkStart, unsigned n) const {
            if (activeIngested<activeLanes.size()) {
                for (const auto& entry:activeLanes) {
                    if ((liveMask[entry.lane>>6]&(std::uint64_t{1}<<(entry.lane&63)))!=0) continue;
                    const float* src=entry.pcm.data()+chunkStart;
                    for (unsigned k=0;k<n;++k) {
                        if (!std::isfinite(src[k])) throw std::invalid_argument("Nonfinite object PCM");
                    }
                }
            }
        }
    };
    PlanarInputSource source{activeLanes};
    for (const auto& entry:activeLanes) {
        if (entry.lane>=objects_ || entry.pcm.size()!=frames || source.laneInputs[entry.lane]!=nullptr)
            throw std::invalid_argument("Invalid planar lane input");
        source.laneInputs[entry.lane]=&entry;
    }
    ProcessChunks(frames,events,output,source);
}
void MetadataRenderer::Process(std::span<const float> input, unsigned frames,
    std::span<const MetadataEvent> events, std::span<float> output) {
    if (finished_ || frames>65536 || input.size()!=static_cast<std::size_t>(frames)*objects_ ||
        output.size()!=static_cast<std::size_t>(frames)*channels_ || events.size()>1048576)
        throw std::invalid_argument("Invalid metadata stream block dimensions or finished stream");
    ValidateEvents(frames,events);
    for (float value:input) if (!std::isfinite(value)) throw std::invalid_argument("Nonfinite object PCM");
    struct InterleavedInputSource {
        std::span<const float> input;
        unsigned objects{};

        struct LaneReader {
            const float* base{};
            unsigned stride{};

            static constexpr bool HasInput() { return true; }
            float Read(unsigned k) const {
                return base[static_cast<std::size_t>(k)*stride];
            }
            static constexpr void Finish() {}
        };

        static constexpr void BeginChunk() {}
        LaneReader BeginLane(unsigned object, unsigned chunkStart) const {
            return {input.data()+static_cast<std::size_t>(chunkStart)*objects+object,objects};
        }
        static constexpr void FinishChunk(const std::array<std::uint64_t,3>&, unsigned, unsigned) {}
    };
    InterleavedInputSource source{input,objects_};
    ProcessChunks(frames,events,output,source);
}
bool MetadataRenderer::GainBlock(Lane& lane, const std::array<float,16>& target, bool changed,
                                 std::array<float,16>& steadyGains, unsigned blockLen) {
    bool anyRamp=false;
    std::array<bool,16> chSkip{};
    std::array<bool,16> chRamp{};
    for (unsigned c=0;c<channels_;++c) {
        const bool skip=std::abs(target[c])<1e-6f && std::abs(lane.old[c])<1e-6f;
        const float diff=target[c]-lane.old[c];
        const bool snap=std::abs(diff)<1e-4f && !skip;
        if (snap) { lane.remaining[c]=0; lane.old[c]=target[c]; }
        if (changed && !snap && !skip) {
            lane.remaining[c]=period_/32;
            lane.delta[c]=diff*(1.f/static_cast<float>(period_/32));
        }
        const bool ramp=lane.remaining[c]>0 && !skip;
        chSkip[c]=skip;
        chRamp[c]=ramp;
        if (ramp) {
            anyRamp=true;
        } else {
            steadyGains[c]=skip ? 0.f : target[c];
            if (!skip) lane.old[c]=target[c];
        }
    }
    if (!anyRamp) return false;
    for (unsigned c=0;c<channels_;++c) {
        const bool skip=chSkip[c];
        const bool ramp=chRamp[c];
        if (skip) {
            for (unsigned f=0;f<blockLen;++f) lane.cache[f*16+c]=0.f;
        } else if (ramp) {
            const float d=lane.delta[c];
            const float o=lane.old[c];
            for (unsigned f=0;f<blockLen;++f)
                lane.cache[f*16+c]=(static_cast<float>(f)/32.f)*d+o;
            lane.old[c]+=d;
            --lane.remaining[c];
        } else {
            const float g=target[c];
            for (unsigned f=0;f<blockLen;++f) lane.cache[f*16+c]=g;
        }
    }
    return true;
}
void MetadataRenderer::RenderPeriod(unsigned frames) {
    std::fill(ready_.begin(),ready_.end(),0.f);
    for (unsigned word=0;word<3;++word) {
        std::uint64_t bits=touchedMask_[word];
        touchedMask_[word]=0;
        for (;bits!=0;bits&=bits-1) {
            const unsigned object=(word<<6)|static_cast<unsigned>(std::countr_zero(bits));
            auto& lane=lanes_[object];
            for (const auto& seg:lane.segments) {
                const unsigned start=seg.start;
                const unsigned end=std::min(seg.end,frames);
                if (start>=end) continue;
                const bool restart=lane.renderedGeneration!=seg.generation;
                lane.renderedGeneration=seg.generation;
                std::array<float,16> target{};
                if (seg.bed>=0) target=bedGains_[seg.bed];
                else {
                    auto xyz=seg.position;
                    xyz[0]=(xyz[0]+1.f)*.5f;
                    xyz[1]=(1.f-xyz[1])*.5f;
                    for (unsigned c=0;c<3;++c)
                        lane.smoothed[c]=restart ? xyz[c] : oldCoefficient_*lane.smoothed[c]+newCoefficient_*xyz[c];
                    PanAdmOarPointInto(layout_,2.0*lane.smoothed[0]-1,1.0-2.0*lane.smoothed[1],lane.smoothed[2],target);
                }
                if (restart || seg.bed>=0) { lane.old=target; lane.remaining.fill(0); lane.delta.fill(0); }
                const float* pcm=lane.pcm.data();
                unsigned blockStart=start;
                while (blockStart<end) {
                    const unsigned blockLen=std::min(32u,end-blockStart);
                    std::array<float,16> steadyGains{};
                    if (!GainBlock(lane,target,blockStart==start,steadyGains,blockLen)) {
                        std::array<unsigned,16> activeCh{};
                        std::array<float,16> activeG{};
                        unsigned nActive=0;
                        for (unsigned c=0;c<channels_;++c) {
                            if (steadyGains[c]!=0.f) {
                                activeCh[nActive]=c;
                                activeG[nActive]=steadyGains[c];
                                ++nActive;
                            }
                        }
                        if (nActive==1) {
                            const unsigned c0=activeCh[0];
                            const float g0=activeG[0];
                            for (unsigned f=blockStart;f<end;++f)
                                ready_[f*channels_+c0]+=pcm[f]*g0;
                        } else if (nActive>1) {
                            for (unsigned f=blockStart;f<end;++f) {
                                const float s=pcm[f];
                                float* out=ready_.data()+f*channels_;
                                for (unsigned j=0;j<nActive;++j)
                                    out[activeCh[j]]+=s*activeG[j];
                            }
                        }
                        break;
                    }
                    for (unsigned k=0;k<blockLen;++k) {
                        const float s=pcm[blockStart+k];
                        float* out=ready_.data()+(blockStart+k)*channels_;
                        const float* cacheRow=lane.cache.data()+k*16;
                        for (unsigned c=0;c<channels_;++c)
                            out[c]+=s*cacheRow[c];
                    }
                    blockStart+=blockLen;
                }
            }
            lane.segments.clear();
        }
    }
    if (postResetFade_) {
        const unsigned fadeLen=std::min(frames,64u);
        for (unsigned f=0;f<fadeLen;++f) {
            const float gain=static_cast<float>(f)/64.f;
            float* out=ready_.data()+static_cast<std::size_t>(f)*channels_;
            for (unsigned c=0;c<channels_;++c) out[c]*=gain;
        }
        postResetFade_=false;
    }
    for(float sample:ready_) if(!std::isfinite(sample)) throw std::runtime_error("Metadata render overflow");
}
unsigned MetadataRenderer::Flush(std::span<float> output) {
    if (finished_ || output.size()<static_cast<std::size_t>(period_)*channels_)
        throw std::invalid_argument("Invalid metadata flush buffer or repeated flush");
    finished_=true;
    if (!position_) return 0;
    const unsigned remaining=period_-fill_;
    std::copy_n(ready_.data()+fill_*channels_,remaining*channels_,output.data());
    if (fill_) {
        RenderPeriod(fill_);
        std::copy_n(ready_.data(),fill_*channels_,output.data()+remaining*channels_);
    }
    return period_;
}
}
