// SPDX-License-Identifier: Apache-2.0
#include "speaker_layout.h"
#include "audio_platform.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <numbers>
#include <set>
namespace spatial {
constexpr double kPi=std::numbers::pi;
namespace {
struct FlatColumn {
    float x{};
    std::size_t speaker{};
};
struct FlatRow {
    float y{};
    std::array<FlatColumn,4> columns{};
    std::size_t columnCount{};
};
struct FlatLayer {
    int index{};
    std::array<FlatRow,4> rows{};
    std::size_t rowCount{};
};
struct Prepared {
    std::vector<std::wstring> names;
    std::array<FlatLayer,2> layers{};
    std::size_t layerCount{};
};
struct WeightEntry {
    std::size_t index{};
    float gain{};
};
struct Selection {
    std::array<WeightEntry,2> items{};
    std::size_t count{};
};
}
std::size_t PanAdmOarPointInto(const SpeakerLayout& layout, double x, double y,
                               double z, std::array<float,16>& out, double anchorTolerance) {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
        std::abs(x)>1 || std::abs(y)>1 || z<0 || z>1 || anchorTolerance!=0)
        throw std::invalid_argument("OAR point mode requires Cartesian unit-room positions and zero snap tolerance");
    // Numeric geometry and quantization verified against local DSP CPU probes.
    // This is an independent mathematical implementation, with no proprietary
    // binary dependency. The active layout alone builds the panning mesh;
    // no intermediate 9.1.6 signal or post-render downmix is used.
    static const std::map<std::wstring,std::array<int,3>> points = {
        {L"fl",{0,0,0}}, {L"fr",{32767,0,0}}, {L"fc",{16384,0,0}},
        {L"sl",{0,16384,0}}, {L"sr",{32767,16384,0}},
        {L"bl",{0,32767,0}}, {L"br",{32767,32767,0}},
        {L"fwl",{0,5285,0}}, {L"fwr",{32767,5285,0}},
        {L"tfl",{7928,7928,32767}}, {L"tfr",{24840,7928,32767}},
        {L"tml",{7928,16384,32767}}, {L"tmr",{24840,16384,32767}},
        {L"tbl",{7928,24840,32767}}, {L"tbr",{24840,24840,32767}}
    };
    const std::size_t speakerCount=layout.speakers.size();
    if (speakerCount<2 || speakerCount>16)
        throw std::invalid_argument("Point rendering requires 2..16 speakers including FL and FR");
    // One bounded cache per rendering thread, keyed by the complete semantic
    // order (never by a layout pointer whose lifetime could end).
    static thread_local Prepared prepared;
    bool same=prepared.names.size()==speakerCount;
    for(std::size_t i=0;same && i<speakerCount;++i) same=prepared.names[i]==layout.speakers[i].name;
    if(!same) {
        if (!layout.FindSpeaker(L"FL") || !layout.FindSpeaker(L"FR"))
            throw std::invalid_argument("Point rendering requires 2..16 speakers including FL and FR");
        Prepared next;
        std::set<std::wstring> seen;
        std::map<int,std::map<float,std::map<float,std::size_t>>> mesh;
        const bool surroundIsRear=!layout.FindSpeaker(L"BL") && !layout.FindSpeaker(L"BR");
        for (std::size_t i=0;i<speakerCount;++i) {
            const auto name=SpeakerKey(layout.speakers[i].name);
            if (!seen.insert(name).second) throw std::invalid_argument("Duplicate OAR speaker");
            if (name==L"lfe") continue;
            const auto it=points.find(name);
            if (it==points.end()) throw std::invalid_argument("Unsupported OAR speaker");
            auto p=it->second;
            // A 5.x layout has one surround pair and two ground rows. That
            // pair spans the rear of the room; retaining the 7.x side row
            // would collapse the entire rear half of moving trajectories.
            if(surroundIsRear && (name==L"sl" || name==L"sr"))p[1]=32767;
            mesh[p[2]!=0][p[1]/32768.f].emplace(p[0]/32768.f,i);
        }
        for (const auto& [layerIdx,rows]:mesh) {
            auto& dstLayer=next.layers[next.layerCount++];
            dstLayer.index=layerIdx;
            dstLayer.rowCount=0;
            for (const auto& [rowY,cols]:rows) {
                auto& dstRow=dstLayer.rows[dstLayer.rowCount++];
                dstRow.y=rowY;
                dstRow.columnCount=0;
                for (const auto& [colX,spkIdx]:cols) {
                    dstRow.columns[dstRow.columnCount++]={colX,spkIdx};
                }
            }
        }
        next.names.reserve(speakerCount);
        for(const auto& s:layout.speakers) next.names.push_back(s.name);
        prepared=std::move(next);
    }
    const auto quantize=[](double v,int steps) {
        const float input=static_cast<float>(v);
        const long n=std::clamp(std::lround(static_cast<double>(input)*steps),0L,static_cast<long>(steps));
        return std::min(32767L,n*32768/steps)/32768.f;
    };
    const float px=quantize((x+1)/2,310),py=quantize((1-y)/2,310),pz=quantize(z,75);
    const auto pair=[](float t) -> std::array<float,2> {
        if (t<=0) return {1,0};
        if (t>=1) return {0,1};
        const bool flip=t>.5f;
        const float u=flip ? 1.f-t : t;
        const float angle=((u*static_cast<float>(kPi/4))*.5f)*4.f;
        const float co=std::cos(angle),si=std::sin(angle);
        return flip ? std::array<float,2>{si,co} : std::array<float,2>{co,si};
    };
    const auto select=[&](std::size_t count,auto coordAt,float v) -> Selection {
        std::size_t hi=0;
        while (hi<count && coordAt(hi)<v) ++hi;
        if (hi==count) return {{{{count-1,1.f},{}}},1};
        if (hi==0 || coordAt(hi)==v) return {{{{hi,1.f},{}}},1};
        const std::size_t lo=hi-1;
        const float loCoord=coordAt(lo),hiCoord=coordAt(hi);
        const float t=static_cast<float>(static_cast<double>(v-loCoord)/(hiCoord-loCoord));
        const auto g=pair(t);
        return {{{{lo,g[0]},{hi,g[1]}}},2};
    };
    // With no height layer, height has no independent output dimension. Do
    // not attenuate to silence as z approaches one. A two-speaker layout also
    // clamps the unavailable front/back dimension to its single row.
    const auto zg=prepared.layerCount==1 ? std::array<float,2>{1,1} : pair(pz>=32767/32768.f ? 1.f : pz);
    std::array<float,16> values{};
    for (std::size_t li=0;li<prepared.layerCount;++li) {
        const auto& layer=prepared.layers[li];
        const auto ySel=select(layer.rowCount,[&](std::size_t i){return layer.rows[i].y;},py);
        for (std::size_t yi=0;yi<ySel.count;++yi) {
            const auto& row=layer.rows[ySel.items[yi].index];
            const float yg=ySel.items[yi].gain;
            const auto xSel=select(row.columnCount,[&](std::size_t i){return row.columns[i].x;},px);
            for (std::size_t xi=0;xi<xSel.count;++xi) {
                const auto& col=row.columns[xSel.items[xi].index];
                const float xg=xSel.items[xi].gain;
                values[col.speaker]=(xg*yg)*zg[layer.index];
            }
        }
    }
    double power=0;
    for (std::size_t i=0;i<speakerCount;++i) power+=static_cast<double>(values[i]*values[i]);
    const float norm=static_cast<float>(std::sqrt(power));
    out.fill(0.f);
    if (norm>0) for (std::size_t i=0;i<speakerCount;++i) out[i]=values[i]/norm;
    return speakerCount;
}
std::vector<double> PanAdmOarPoint(const SpeakerLayout& layout, double x, double y,
                                  double z, double anchorTolerance) {
    std::array<float,16> gains{};
    const std::size_t count=PanAdmOarPointInto(layout,x,y,z,gains,anchorTolerance);
    std::vector<double> result(count);
    for (std::size_t i=0;i<count;++i) result[i]=static_cast<double>(gains[i]);
    return result;
}
}
