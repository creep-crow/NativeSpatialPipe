// SPDX-License-Identifier: Apache-2.0
#include "audio_platform.h"
#include "asio_backend.h"
#include "speaker_layout.h"
#include "diagnostics.h"
#include "output_deadline.h"
#include "audio_gap_ramp.h"
#include "sinc_resampler.h"
#include "iasiodrv.h"
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <fstream>
#include <thread>

namespace {
void Expect(bool value, const char* text) { if (!value) throw std::runtime_error(text); }
long preferred=128, failCreate=0;
double driverRate=48000;
bool allow48k=true;
std::uint64_t testClockNs=0;
bool slowStart=false;
int opens=0, releases=0, disposes=0, stops=0;
class FakeDriver : public IASIO {
public:
    ASIOCallbacks callbacks{};
    std::vector<ASIOBufferInfo> buffers;
    std::vector<std::vector<float>> memory;
    bool running=false;
    ULONG refs=1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID,void**) override { return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { auto n=--refs; if (!n) { ++releases; delete this; } return n; }
    ASIOBool init(void*) override { return ASIOTrue; }
    void getDriverName(char* s) override { strcpy_s(s,32,"Test"); }
    long getDriverVersion() override { return 1; }
    void getErrorMessage(char* s) override { strcpy_s(s,124,"Test error"); }
    ASIOError start() override {
        running=true;
        if(slowStart) { Sleep(500);callbacks.bufferSwitch(0,ASIOTrue); }
        return ASE_OK;
    }
    ASIOError stop() override { running=false; ++stops; return ASE_OK; }
    ASIOError getChannels(long* i,long* o) override { *i=0;*o=32;return ASE_OK; }
    ASIOError getLatencies(long* i,long* o) override { *i=*o=0;return ASE_OK; }
    ASIOError getBufferSize(long* a,long* b,long* p,long* g) override { *a=64;*b=256;*p=preferred;*g=64;return ASE_OK; }
    ASIOError canSampleRate(double r) override { return (r==44100||(r==48000&&allow48k)||r==96000||r==192000)?ASE_OK:ASE_NoClock; }
    ASIOError getSampleRate(double* r) override { *r=driverRate;return ASE_OK; }
    ASIOError setSampleRate(double r) override {if(canSampleRate(r)!=ASE_OK)return ASE_NoClock;driverRate=r;return ASE_OK;}
    ASIOError getClockSources(ASIOClockSource*,long* n) override { *n=0;return ASE_OK; }
    ASIOError setClockSource(long) override { return ASE_NotPresent; }
    ASIOError getSamplePosition(ASIOSamples*,ASIOTimeStamp*) override { return ASE_NotPresent; }
    ASIOError getChannelInfo(ASIOChannelInfo* i) override { i->type=ASIOSTFloat32LSB;return ASE_OK; }
    ASIOError createBuffers(ASIOBufferInfo* out,long n,long size,ASIOCallbacks* cb) override {
        if (failCreate) return ASE_InvalidMode;
        callbacks=*cb; memory.assign(n*2,std::vector<float>(size,123));
        for(long c=0;c<n;++c) for(int half=0;half<2;++half) out[c].buffers[half]=memory[c*2+half].data();
        buffers.assign(out,out+n); return ASE_OK;
    }
    ASIOError disposeBuffers() override { Expect(!running,"dispose while started"); ++disposes; return ASE_OK; }
    ASIOError controlPanel() override { return ASE_OK; }
    ASIOError future(long,void*) override { return ASE_NotPresent; }
    ASIOError outputReady() override { return ASE_OK; }
    void Tick(int index=0) { Expect(running,"callback without start"); callbacks.bufferSwitch(index,ASIOTrue); }
};
FakeDriver* current=nullptr;
}
namespace spatial {
IASIO* MakeTestAsioDriver() { ++opens; return current=new FakeDriver; }
std::uint64_t TestAsioClockNs(){return testClockNs;}
}
int main() {
    using namespace spatial;
    try {
        for(double rate:{44100.,48000.,96000.,192000.}) {
            AudioGapRamp ramp;ramp.Reset(rate);
            std::array<float,3> preAudio{.25f,-.125f,0.f};
            Expect(!ramp.Process(preAudio,false)&&preAudio[0]==0&&preAudio[1]==0&&preAudio[2]==0,"Pre-audio silence reported active or non-zero");
            std::array<float,3> frame{.25f,-.125f,0.f};
            for(unsigned n=0;n<400;++n){Expect(ramp.Process(frame,true),"Healthy PCM reported inactive");Expect(frame[0]==.25f&&frame[1]==-.125f&&frame[2]==0,"Healthy PCM changed by the gap ramp");}
            const auto length=unsigned(std::lround(rate*.002));float previous=.25f;
            for(unsigned n=0;n<length+5;++n){
                const bool active=ramp.Process(frame,false);
                Expect(active==(n+1<length),"Gap fade-out active state mismatch");
                Expect(frame[0]>=0&&frame[0]<=previous&&previous-frame[0]<.4f/length,"Gap fade-out has a hard edge");
                Expect(frame[1]==-frame[0]/2&&frame[2]==0,"Gap fade-out changed relative channel gain");previous=frame[0];
            }
            Expect(frame[0]==0,"Gap ramp repeated a held sample indefinitely");
            for(unsigned n=0;n<length+5;++n){
                frame={.25f,-.125f,0.f};Expect(ramp.Process(frame,true),"Gap fade-in reported inactive");
                Expect(frame[0]>=previous&&frame[0]<=.25f&&frame[0]-previous<.4f/length,"Gap fade-in has a hard edge");
                Expect(frame[1]==-frame[0]/2&&frame[2]==0,"Gap fade-in split channels");previous=frame[0];
            }
            Expect(frame[0]==.25f,"Gap ramp did not return to exact healthy PCM");
        }
        InterleavedPcmQueue precision(2);
        precision.AppendFloat({1e-8F, -1e-8F});
        Expect(precision.Sample(0,0)==1e-8F && precision.Sample(0,1)==-1e-8F,"float PCM quantized before ASIO");
        SpeakerLayout layout;
        for(int i=0;i<16;++i) { SpeakerDefinition speaker; speaker.name=L"S"+std::to_wstring(i); layout.speakers.push_back(speaker); }
        OutputRouteDefinition route; route.name=L"ASIO";route.endpointFilter=L"asio:test";
        for(int i=0;i<16;++i) { route.speakerIndices.push_back(i);route.physicalChannels.push_back(31-i); }
        layout.outputs.push_back(route);
        const auto diagRoot=std::filesystem::temp_directory_path()/(L"SpatialASIO-AsioTest-"+std::to_wstring(GetCurrentProcessId()));std::filesystem::create_directories(diagRoot);
        const auto profile=diagRoot/L"profile.ini";std::ofstream(profile)<<"test";
        Diagnostics diagnostics(diagRoot,profile);
        {
            AsioRenderer renderer(layout,1,RendererLatencyMode::Balanced);
            renderer.SetDiagnostics(&diagnostics);
            for(int c=0;c<16;++c) {
                Expect(current->buffers[c].channelNum==31-c,"physical mapping lost");
                for(float x:current->memory[c*2]) Expect(x==0,"initial buffer not silent");
            }
            InterleavedPcmQueue queue(16);
            std::vector<std::int16_t> samples(512*16);
            for(int f=0;f<512;++f) for(int c=0;c<16;++c) samples[f*16+c]=static_cast<std::int16_t>(1024*(c+1));
            queue.Append(std::move(samples)); renderer.Prime(queue); renderer.Start();
            renderer.Service(queue,true,0); current->Tick();
            for(int c=0;c<16;++c) Expect(std::abs(current->memory[c*2][63]-(c+1)/32.f)<1e-6,"channel sample mismatch");
            const auto beforePause=renderer.Stats()[0].clockSeconds;
            renderer.Pause();
            Expect(!current->running && !renderer.IsStarted(),"pause did not stop callbacks");
            Expect(renderer.Stats()[0].clockSeconds==beforePause,"pause advanced the hardware clock");
            renderer.Start();
            // Producer pause drains two periods, then emits zeros and counts exact missing frames.
            current->Tick(1); current->Tick();
            Expect(renderer.Stats()[0].starvationFrames==128,"underrun count mismatch");
            for(auto& channel:current->memory) for(float value:channel) (void)value;
            for(int c=0;c<16;++c) for(float x:current->memory[c*2]) Expect(x==0,"underrun was not silent");
            // Buffer-size/reset requests rebuild on Service, preserving source at callback consumption.
            preferred=64;
            Expect(current->callbacks.asioMessage(kAsioBufferSizeChange,64,nullptr,nullptr)==1,"reset not acknowledged");
            renderer.Service(queue,true,0);
            Expect(opens==2 && disposes==1 && renderer.Stats()[0].bufferFrames==64,"reset lifecycle failed");
            current->Tick(); current->Tick(1);
            renderer.Stop();
        }
        Expect(opens==releases && disposes==2 && stops==3,"driver leaked after stop/pause");
        failCreate=1;
        bool failed=false; try { AsioRenderer bad(layout,1,RendererLatencyMode::Balanced); } catch(...) { failed=true; }
        Expect(failed && opens==releases,"createBuffers failure leaked driver");
        failCreate=0;
        { AsioRenderer next(layout,1,RendererLatencyMode::Balanced); }
        Expect(opens==releases,"driver could not reopen after failure");
        diagnostics.Finish(true);Expect(!diagnostics.Failed()&&diagnostics.Dropped()==0,"ASIO diagnostics failed");
        std::ifstream recorded(diagnostics.Directory()/L"asio-0.sad",std::ios::binary);
        DiagnosticHeader header{};AsioDiagnostic info{};recorded.read(reinterpret_cast<char*>(&header),sizeof(header));recorded.read(reinterpret_cast<char*>(&info),sizeof(info));
        Expect(header.kind==3&&info.frames==128&&info.channels==16&&info.missing==0,"ASIO evidence header mismatch");
        std::array<float,128> channel{};for(int c=0;c<16;++c){recorded.read(reinterpret_cast<char*>(channel.data()),sizeof(channel));for(auto sample:channel)Expect(sample==(c+1)/32.f,"diagnostics differs from actual driver buffer");}
        recorded.close();Expect(std::filesystem::weakly_canonical(diagRoot).parent_path()==std::filesystem::weakly_canonical(std::filesystem::temp_directory_path()),"unsafe cleanup");std::filesystem::remove_all(diagRoot);
        // Reproduce gradual depletion with a +500 ppm callback clock and a
        // QPC-paced worker. The corrected scheduling must retain every sample,
        // without changing the ASIO buffer size or interpolating at 48 kHz.
        preferred=128;SpeakerLayout clockLayout=layout;clockLayout.speakers.resize(2);
        clockLayout.outputs[0].speakerIndices={0,1};clockLayout.outputs[0].physicalChannels={0,1};
        // DVS can block start() for 500 ms. Start before capture with silence,
        // keep source frame zero across a long idle, then arm the same running
        // driver. Waiting/partial prebuffer must not leak or consume audio.
        {
            slowStart=true;AsioRenderer driver(clockLayout,1,RendererLatencyMode::Balanced);
            InterleavedPcmQueue pcm(2);driver.Start();slowStart=false;
            Expect(driver.IsStarted()&&driver.RequiredWriteFrame()==0,"silent start released PCM deadline");
            pcm.AppendFloat(std::vector<float>(64*2,.125f));
            for(unsigned n=0;n<400;++n){driver.Service(pcm,false,0);current->Tick();}
            Expect(driver.Stats()[0].sourceFrame==0&&driver.BufferedFrames(pcm)==64,"idle start consumed capture samples");
            Expect(driver.Stats()[0].starvationFrames==0,"waiting for capture counted as starvation");
            for(float x:current->memory[0])Expect(x==0,"partial prebuffer leaked to output");
            pcm.AppendFloat(std::vector<float>(192*2,.25f));driver.Prime(pcm);driver.Service(pcm,true,0);
            current->Tick();
            for(unsigned f=0;f<128;++f)Expect(current->memory[0][f]==(f<64?.125f:.25f),"silent-start handoff skipped or replayed PCM");
            current->Tick(1);Expect(driver.Stats()[0].starvationFrames==0,"primed handoff starved");
            Expect(driver.Stats()[0].sourceFrame==256,"silent start became permanent source offset");driver.Pause();
        }
        auto clockRun=[&](bool paced){
            AsioRenderer driver(clockLayout,1,RendererLatencyMode::Balanced);InterleavedPcmQueue pcm(2);
            auto sample=[](std::uint64_t f,unsigned c){return static_cast<float>((f+17*c)%997)/2048.f;};
            auto append=[&](std::uint64_t until){const auto first=pcm.EndFrame();std::vector<float> block;block.reserve(static_cast<std::size_t>(until-first)*2);for(auto f=first;f<until;++f)for(unsigned c=0;c<2;++c)block.push_back(sample(f,c));pcm.AppendFloat(std::move(block));};
            append(256);driver.Prime(pcm);driver.Start();driver.Service(pcm,true,0);
            for(std::uint64_t n=0;n<10000;++n){
                current->Tick();
                if(paced)for(unsigned c=0;c<2;++c)for(unsigned f=0;f<128;++f)if(current->memory[c*2][f]!=sample(n*128+f,c))throw std::runtime_error("clock pacing sample mismatch: callback="+std::to_string(n)+" frame="+std::to_string(f)+" channel="+std::to_string(c)+" actual="+std::to_string(current->memory[c*2][f])+" expected="+std::to_string(sample(n*128+f,c))+" missing="+std::to_string(driver.Stats()[0].starvationFrames));
                const auto wall=256+static_cast<std::uint64_t>((n+1)*128/1.0005);
                // Input and output audio clocks are close to each other but
                // both differ from QPC (+490 vs +500 ppm in this stress case).
                const auto captured=512+static_cast<std::uint64_t>((n+1)*128*1.00049/1.0005);
                const auto until=paced?OutputDeadline(wall,pcm.EndFrame(),captured,driver.RequiredWriteFrame()):std::max(wall,pcm.EndFrame());
                append(until);driver.Service(pcm,true,0);driver.DiscardConsumed(pcm);
            }
            const auto missing=driver.Stats()[0].starvationFrames;driver.Pause();return missing;
        };
        Expect(clockRun(false)>100,"clock drift regression did not reproduce old starvation");
        Expect(clockRun(true)==0,"sample-clock pacing still starves");
        {
            // In synchronized live mode a real underrun is elapsed output
            // time, not permission to play old source samples late afterwards.
            AsioRenderer driver(clockLayout,1,RendererLatencyMode::Balanced);driver.EnableClockSync();
            InterleavedPcmQueue pcm(2);pcm.AppendFloat(std::vector<float>(2048*2,.125f));
            driver.Prime(pcm);driver.Start();driver.Service(pcm,true,0);
            current->Tick();current->Tick();current->Tick();
            Expect(driver.Stats()[0].starvationFrames==0,"Clustered callbacks exhausted HQ precomputed headroom");
            current->Tick();
            Expect(driver.Stats()[0].starvationFrames==128,"Synchronized underrun count mismatch");
            driver.Service(pcm,true,0);
            Expect(driver.Stats()[0].sourceFrame>895&&driver.Stats()[0].sourceFrame<897,"Missing output time was replayed as stale PCM");
            // Live recovery ramps for 2 ms; healthy audio after the transition
            // is exact and both channels use the same envelope.
            current->Tick();
            for(unsigned f=0;f<128;++f){
                const auto v=current->memory[0][f];
                Expect(v>=0&&v<=.125f&&v==current->memory[2][f],"Underrun ramp overshot or split channel phase");
                if(f)Expect(v>=current->memory[0][f-1]&&v-current->memory[0][f-1]<.0021f,"Underrun recovery introduced a hard edge");
                if(f>=95)Expect(std::abs(v-.125f)<1e-7,"Underrun recovery changed steady PCM");
            }
            Expect(std::abs(driver.Stats()[0].resampleAdjustmentPpm)<10,"A short dropout became a clock-rate jump");driver.Pause();
        }
        for(double rate:{44100.,48000.,96000.,192000.}){
            // Exercise the actual producer/callback through a buffer rebuild,
            // including the last sinc lookahead at EOF, at each device rate.
            clockLayout.outputs[0].asioSampleRate=rate;preferred=128;
            AsioRenderer driver(clockLayout,1,RendererLatencyMode::Balanced);driver.EnableClockSync();
            InterleavedPcmQueue pcm(2);std::vector<float> signal(4096*2);
            for(unsigned f=0;f<4096;++f){signal[f*2]=.125f;signal[f*2+1]=-.125f;}
            pcm.AppendFloat(std::move(signal));driver.SetInputComplete();driver.Prime(pcm);driver.Start();
            double elapsed=0;unsigned nonzero=0;
            for(unsigned tick=0;tick<300;++tick){
                if(tick==4){preferred=64;current->callbacks.asioMessage(kAsioBufferSizeChange,64,nullptr,nullptr);}
                driver.Service(pcm,false,0);const auto frames=driver.Stats()[0].bufferFrames;
                elapsed+=frames/rate;testClockNs=1'000'000'000+std::uint64_t(elapsed*1e9);current->Tick();
                for(unsigned f=0;f<frames;++f){const auto value=current->memory[0][f];
                    Expect(std::isfinite(value)&&value>=0&&value<.15f,"HQ EOF/reset introduced an invalid sample");
                    Expect(current->memory[2][f]==-value,"HQ EOF/reset split channel phase");
                    if(value!=0)++nonzero;
                }
                driver.DiscardConsumed(pcm);
            }
            Expect(std::abs(double(nonzero)-std::ceil(4096*rate/48000))<=1,"HQ EOF/reset skipped or replayed source frames");
            Expect(!driver.Stats()[0].starvationFrames&&driver.MinimumFramesAvailable(pcm)==0,"HQ EOF/reset failed to drain");
            driver.Pause();testClockNs=0;
            std::cout<<"HQ ASIO "<<rate<<" Hz: EOF frames="<<nonzero<<", buffer reset passed\n";
        }
        Expect(opens==releases,"HQ reset/EOF leaked driver");
        {
            SpeakerLayout calibrated;
            calibrated.speakers={{L"L",0,0,-6.020599913279624},{L"R",0,0,0}};
            OutputRouteDefinition route;
            route.name=L"Legacy calibration";route.endpointFilter=L"asio:test";
            route.speakerIndices={0,1};route.delayMilliseconds=1;
            calibrated.outputs.push_back(route);
            AsioRenderer driver(calibrated,.5,RendererLatencyMode::Balanced);
            Expect(driver.Stats()[0].sourceFrame==-48,"Legacy delay mapping changed");
            InterleavedPcmQueue pcm(2);pcm.AppendFloat(std::vector<float>(8192,.25f));
            driver.Prime(pcm);driver.Start();
            for(unsigned tick=0;tick<4;++tick){driver.Service(pcm,false,0);current->Tick();}
            Expect(std::abs(current->memory[0].back()-.0625f)<1e-7f,"Legacy trim/gain changed");
            Expect(std::abs(current->memory[2].back()-.125f)<1e-7f,"Legacy master gain changed");
            driver.Stop();
        }
        Expect(opens==releases,"Legacy calibration leaked driver");
        {
            constexpr double kTwoPi = 6.283185307179586476925286766559;
            auto sineAt48k = [](std::uint64_t f) -> float {
                return static_cast<float>(std::sin(kTwoPi * 1000.0 * static_cast<double>(f) / 48000.0));
            };
            auto expectedSine = [&](std::uint64_t outFrame, double rate) -> float {
                if (std::abs(rate - 48000.0) <= 0.1) return sineAt48k(outFrame);
                const double step = 48000.0 / rate;
                const double pos = static_cast<double>(outFrame) * step;
                float out[1]{};
                float frame[1]{};
                HighQualitySinc::Sample(pos, step, 1, [&](std::int64_t f) -> const float* {
                    if (f < 0) return nullptr;
                    frame[0] = sineAt48k(static_cast<std::uint64_t>(f));
                    return frame;
                }, out);
                return std::clamp(out[0], -1.0f, 1.0f);
            };
            auto makeSinePcm = [&](std::uint64_t sourceFrames) {
                InterleavedPcmQueue pcm(2);
                std::vector<float> block(static_cast<std::size_t>(sourceFrames) * 2);
                for (std::uint64_t f = 0; f < sourceFrames; ++f) {
                    const float s = sineAt48k(f);
                    block[f * 2] = s;
                    block[f * 2 + 1] = -s;
                }
                pcm.AppendFloat(std::move(block));
                return pcm;
            };
            for (double rate : {48000., 96000.}) {
                const unsigned rampFrames = static_cast<unsigned>(std::lround(rate * 0.002));
                Expect(rampFrames == (rate == 48000. ? 96U : 192U), "Unexpected 2ms ramp length");
                for (long bufFrames : {64L, 128L, 256L}) {
                    preferred = bufFrames;
                    driverRate = rate;
                    AsioDeviceConfig cfg;
                    cfg.name = L"PrimeHoldTest";
                    cfg.endpointFilter = L"asio:test";
                    cfg.sourceChannels = 2;
                    cfg.sourceChannelIndices = {0, 1};
                    cfg.physicalChannels = {0, 1};
                    cfg.asioSampleRate = rate;
                    cfg.asioBufferFrames = bufFrames;
                    // 1. Prime-then-start with 1 kHz full-scale sine.
                    {
                        AsioRenderer dev(cfg);
                        auto pcm = makeSinePcm(8192);
                        dev.Prime(pcm);
                        dev.Start();
                        for (unsigned tick = 0; tick < 4; ++tick) {
                            dev.Service(pcm, true, 0);
                            current->Tick(tick & 1);
                            const auto& ch0 = current->memory[tick & 1];
                            const auto& ch1 = current->memory[2 + (tick & 1)];
                            for (long f = 0; f < bufFrames; ++f) {
                                const auto outIdx = static_cast<std::uint64_t>(tick) * bufFrames + f;
                                const float exp = expectedSine(outIdx, rate);
                                Expect(std::abs(ch0[f] - exp) < 1e-5f && std::abs(ch1[f] + exp) < 1e-5f,
                                       "Prime-then-start sine mismatch");
                            }
                        }
                        Expect(dev.Stats()[0].starvationFrames == 0, "Prime-then-start starved");
                        dev.Pause();
                    }
                    // 2. Start-then-prime with concurrent BufferSwitch during Prime.
                    {
                        AsioRenderer dev(cfg);
                        auto pcm = makeSinePcm(8192);
                        dev.Start();
                        dev.Service(pcm, true, 0);
                        std::atomic<bool> cbStarted{false};
                        std::atomic<bool> handedOff{false};
                        std::thread cbThread([&] {
                            while (!handedOff.load(std::memory_order_acquire)) {
                                current->Tick(0);
                                cbStarted.store(true, std::memory_order_release);
                                bool anyNonZero = false;
                                for (long f = 0; f < bufFrames; ++f) {
                                    if (current->memory[0][f] != 0.f) { anyNonZero = true; break; }
                                }
                                if (anyNonZero) {
                                    handedOff.store(true, std::memory_order_release);
                                    break;
                                }
                            }
                        });
                        while (!cbStarted.load(std::memory_order_acquire)) std::this_thread::yield();
                        dev.Prime(pcm);
                        cbThread.join();
                        Expect(dev.Stats()[0].starvationFrames == 0, "Concurrent BufferSwitch during Prime caused starvation");
                        for (long f = 0; f < bufFrames; ++f) {
                            const float exp = expectedSine(static_cast<std::uint64_t>(f), rate);
                            Expect(std::abs(current->memory[0][f] - exp) < 1e-5f &&
                                   std::abs(current->memory[2][f] + exp) < 1e-5f,
                                   "Start-then-prime handoff produced partial or shifted buffer");
                        }
                        dev.Service(pcm, true, 0);
                        current->Tick(1);
                        for (long f = 0; f < bufFrames; ++f) {
                            const float exp = expectedSine(static_cast<std::uint64_t>(bufFrames + f), rate);
                            Expect(std::abs(current->memory[1][f] - exp) < 1e-5f &&
                                   std::abs(current->memory[3][f] + exp) < 1e-5f,
                                   "Post-handoff sine continuity mismatch");
                        }
                        Expect(dev.Stats()[0].starvationFrames == 0, "Start-then-prime starved after handoff");
                        dev.Pause();
                    }
                    // 3. Mid-sine Hold(true) / Hold(false) ramp continuity and zero-drift resume.
                    {
                        AsioRenderer dev(cfg);
                        auto pcm = makeSinePcm(16384);
                        dev.Prime(pcm);
                        dev.Start();
                        const std::uint64_t preHoldFrames = static_cast<std::uint64_t>(bufFrames) * 2;
                        float prev = 0.f;
                        for (unsigned tick = 0; tick < 2; ++tick) {
                            dev.Service(pcm, true, 0);
                            current->Tick(tick & 1);
                            const auto& ch0 = current->memory[tick & 1];
                            for (long f = 0; f < bufFrames; ++f) {
                                const auto outIdx = static_cast<std::uint64_t>(tick) * bufFrames + f;
                                const float exp = expectedSine(outIdx, rate);
                                Expect(std::abs(ch0[f] - exp) < 1e-5f, "Pre-hold sine mismatch");
                                prev = ch0[f];
                            }
                        }
                        Expect(std::abs(prev) > 0.5f, "Hold entry did not land mid-sine");
                        const auto heldBuffered = dev.BufferedFrames(pcm);
                        dev.Hold(true);
                        const unsigned holdTicks = (rampFrames + static_cast<unsigned>(bufFrames) - 1) / static_cast<unsigned>(bufFrames) + 2;
                        for (unsigned tick = 0; tick < holdTicks; ++tick) {
                            dev.Service(pcm, true, 0);
                            current->Tick(tick & 1);
                            const auto& ch0 = current->memory[tick & 1];
                            const auto& ch1 = current->memory[2 + (tick & 1)];
                            for (long f = 0; f < bufFrames; ++f) {
                                const unsigned holdIdx = tick * static_cast<unsigned>(bufFrames) + static_cast<unsigned>(f);
                                const float v = ch0[f];
                                Expect(std::abs(v - prev) <= 0.15f, "Hold entry/mute step exceeded 15% FS");
                                Expect(std::abs(ch1[f] + v) < 1e-6f, "Hold ramp split channel phase");
                                if (holdIdx >= rampFrames) {
                                    Expect(v == 0.f && ch1[f] == 0.f, "Held callback did not reach exact zero after 2 ms");
                                }
                                prev = v;
                            }
                        }
                        Expect(dev.Stats()[0].starvationFrames == 0, "Hold counted starvation");
                        Expect(dev.BufferedFrames(pcm) == heldBuffered, "Hold advanced consumed source");
                        dev.Hold(false);
                        const unsigned resumeTicks = (rampFrames + static_cast<unsigned>(bufFrames) - 1) / static_cast<unsigned>(bufFrames) + 2;
                        for (unsigned tick = 0; tick < resumeTicks; ++tick) {
                            dev.Service(pcm, true, 0);
                            current->Tick(tick & 1);
                            const auto& ch0 = current->memory[tick & 1];
                            const auto& ch1 = current->memory[2 + (tick & 1)];
                            for (long f = 0; f < bufFrames; ++f) {
                                const unsigned resIdx = tick * static_cast<unsigned>(bufFrames) + static_cast<unsigned>(f);
                                const float v = ch0[f];
                                Expect(std::abs(v - prev) <= 0.15f, "Hold resume step exceeded 15% FS");
                                Expect(std::abs(ch1[f] + v) < 1e-6f, "Hold resume split channel phase");
                                if (resIdx >= rampFrames) {
                                    const float exp = expectedSine(preHoldFrames + resIdx, rate);
                                    Expect(std::abs(v - exp) < 1e-5f, "Post-resume steady sine drifted from source");
                                }
                                prev = v;
                            }
                        }
                        Expect(dev.Stats()[0].starvationFrames == 0, "Resume counted starvation");
                        const auto totalOut = preHoldFrames + static_cast<std::uint64_t>(resumeTicks) * bufFrames;
                        const auto expectedConsumed = static_cast<std::uint64_t>(std::floor(static_cast<double>(totalOut) * (48000.0 / rate)));
                        Expect(dev.BufferedFrames(pcm) == pcm.EndFrame() - expectedConsumed, "Post-resume source drift detected");
                        dev.Pause();
                    }
                }
            }
            // 4. Reset during priming must not advance source frames before first audio
            //    and must only restart the device if it was previously started.
            {
                const long bufFrames = 128;
                const double rate = 48000.;
                preferred = bufFrames;
                driverRate = rate;
                AsioDeviceConfig cfg;
                cfg.name = L"ResetDuringPrimeTest";
                cfg.endpointFilter = L"asio:test";
                cfg.sourceChannels = 2;
                cfg.sourceChannelIndices = {0, 1};
                cfg.physicalChannels = {0, 1};
                cfg.asioSampleRate = rate;
                cfg.asioBufferFrames = bufFrames;
                cfg.reopenOnReset = true;
                cfg.advanceOnStarvation = true;
                // 4a. Started device with clockSync + advanceOnStarvation: reset raised during Prime.
                {
                    AsioRenderer dev(cfg);
                    dev.EnableClockSync(true);
                    auto pcm = makeSinePcm(8192);
                    dev.Start();
                    dev.Service(pcm, true, 0);
                    std::atomic<bool> resetSent{false};
                    std::atomic<bool> primeDone{false};
                    std::atomic<bool> nonZeroDuringReset{false};
                    std::thread cbThread([&] {
                        current->callbacks.asioMessage(kAsioResetRequest, 0, nullptr, nullptr);
                        resetSent.store(true, std::memory_order_release);
                        while (!primeDone.load(std::memory_order_acquire)) {
                            current->Tick(0);
                            for (long f = 0; f < bufFrames; ++f) {
                                if (current->memory[0][f] != 0.f || current->memory[2][f] != 0.f) {
                                    nonZeroDuringReset.store(true, std::memory_order_relaxed);
                                }
                            }
                        }
                    });
                    while (!resetSent.load(std::memory_order_acquire)) std::this_thread::yield();
                    dev.Prime(pcm);
                    primeDone.store(true, std::memory_order_release);
                    cbThread.join();
                    Expect(!nonZeroDuringReset.load(std::memory_order_relaxed),
                           "Reset during prime emitted non-zero audio before recovery");
                    // Additional callbacks while primed && resetPending before Service handles reset.
                    for (unsigned tick = 0; tick < 3; ++tick) {
                        current->Tick(tick & 1);
                        for (long f = 0; f < bufFrames; ++f) {
                            Expect(current->memory[tick & 1][f] == 0.f && current->memory[2 + (tick & 1)][f] == 0.f,
                                   "Pending reset callback emitted non-zero audio");
                        }
                    }
                    Expect(dev.BufferedFrames(pcm) == pcm.EndFrame(),
                           "Source frame advanced before first audio during prime reset");
                    Expect(dev.Stats()[0].starvationFrames == 0,
                           "Reset during prime counted starvation before recovery");
                    dev.Service(pcm, true, 0);
                    Expect(dev.IsStarted(), "Reset recovery did not restart previously started device");
                    Expect(dev.Stats()[0].resets >= 1, "Reset counter did not increment");
                    Expect(dev.BufferedFrames(pcm) == pcm.EndFrame(),
                           "Source frame advanced during reset recovery before first audio");
                    current->Tick(0);
                    bool anyAudio = false;
                    for (long f = 0; f < bufFrames; ++f) {
                        if (std::abs(current->memory[0][f]) > 1e-3f) { anyAudio = true; break; }
                    }
                    Expect(anyAudio, "First callback after reset recovery did not emit audio");
                    Expect(dev.BufferedFrames(pcm) == pcm.EndFrame() - static_cast<std::uint64_t>(bufFrames),
                           "First audio after prime reset did not start from frame 0");
                    Expect(dev.Stats()[0].starvationFrames == 0,
                           "Starvation counted on first audio after prime reset");
                    dev.Pause();
                }
                // 4b. Unstarted pre-primed device: reset recovery must not auto-start device.
                {
                    AsioRenderer dev(cfg);
                    auto pcm = makeSinePcm(8192);
                    dev.Prime(pcm);
                    current->callbacks.asioMessage(kAsioResetRequest, 0, nullptr, nullptr);
                    dev.Service(pcm, true, 0);
                    Expect(!dev.IsStarted(), "Reset recovery auto-started an unstarted device");
                    Expect(dev.Stats()[0].resets >= 1, "Pre-start reset counter did not increment");
                    Expect(dev.BufferedFrames(pcm) == pcm.EndFrame(),
                           "Pre-start reset recovery advanced source frame before start");
                    dev.Start();
                    current->Tick(0);
                    for (long f = 0; f < bufFrames; ++f) {
                        const float exp = expectedSine(static_cast<std::uint64_t>(f), rate);
                        Expect(std::abs(current->memory[0][f] - exp) < 1e-5f &&
                               std::abs(current->memory[2][f] + exp) < 1e-5f,
                               "Pre-start reset recovery did not begin cleanly at frame 0");
                    }
                    Expect(dev.BufferedFrames(pcm) == pcm.EndFrame() - static_cast<std::uint64_t>(bufFrames),
                           "Pre-start reset recovery drifted source frame");
                    dev.Pause();
                }
            }
            preferred = 128;
            driverRate = 48000;
            Expect(opens == releases, "Prime/hold signal tests leaked driver");
        }
        {
            // Verify HighQualitySinc is used for non-48 kHz rates and fractional
            // delays even with clockSync disabled, while integer-aligned 48 kHz
            // remains zero-lookahead.
            constexpr double kTwoPi = 6.283185307179586476925286766559;
            auto toneAmplitude = [&](const std::vector<float>& samples, double rate, double freq, std::size_t margin) {
                Expect(samples.size() > margin * 2 + 512, "Insufficient samples for spectral check");
                const std::size_t n = samples.size() - margin * 2;
                double re = 0, im = 0, wsum = 0;
                for (std::size_t k = 0; k < n; ++k) {
                    const double phase = kTwoPi * double(k) / double(n - 1);
                    const double w = 0.35875 - 0.48829 * std::cos(phase)
                        + 0.14128 * std::cos(2.0 * phase) - 0.01168 * std::cos(3.0 * phase);
                    const double angle = kTwoPi * freq * double(k) / rate;
                    const double s = samples[margin + k] * w;
                    re += s * std::cos(angle);
                    im -= s * std::sin(angle);
                    wsum += w;
                }
                return 2.0 * std::hypot(re, im) / wsum;
            };
            auto db = [](double value) { return 20.0 * std::log10(std::max(value, 1e-12)); };

            // Integer-aligned 48 kHz with clockSync disabled stays zero-lookahead.
            {
                preferred = 128; driverRate = 48000;
                SpeakerLayout aligned = clockLayout;
                aligned.outputs[0].asioSampleRate = 48000;
                aligned.outputs[0].delayMilliseconds = 0;
                AsioRenderer driver(aligned, 1, RendererLatencyMode::Balanced);
                Expect(driver.MaximumBufferFrames() == 256, "48 kHz integer-aligned MaximumBufferFrames changed");
                Expect(driver.Stats()[0].resamplerLookaheadMilliseconds == 0, "48 kHz integer-aligned reported sinc lookahead");
            }

            // 48 kHz -> 44.1 kHz without clockSync: passband flatness, alias rejection,
            // MaximumBufferFrames lookahead, DiscardConsumed retention, and EOF drain.
            {
                preferred = 128; driverRate = 48000;
                SpeakerLayout layout441 = clockLayout;
                layout441.outputs[0].asioSampleRate = 44100;
                layout441.outputs[0].delayMilliseconds = 0;
                AsioRenderer driver(layout441, 1, RendererLatencyMode::Balanced);
                const double step = 48000.0 / 44100.0;
                const auto expectedMax = static_cast<std::uint32_t>(std::ceil(128.0 * 2.0 * step))
                    + HighQualitySinc::Radius(step) + 2;
                Expect(driver.MaximumBufferFrames() == expectedMax, "44.1 kHz MaximumBufferFrames missing sinc lookahead");
                const auto initStats = driver.Stats()[0];
                Expect(std::abs(initStats.resamplerLookaheadMilliseconds - HighQualitySinc::Radius(step) / 48.0) < 1e-9,
                    "44.1 kHz resamplerLookaheadMilliseconds mismatch");
                Expect(initStats.resampleAdjustmentPpm == 0 && initStats.clockDiscontinuities == 0,
                    "44.1 kHz without clockSync reported clock servo metrics");

                constexpr std::size_t totalIn = 8192;
                InterleavedPcmQueue pcm(2);
                std::vector<float> input(totalIn * 2);
                for (std::size_t f = 0; f < totalIn; ++f) {
                    input[f * 2] = static_cast<float>(0.5 * std::cos(kTwoPi * 19000.0 * double(f) / 48000.0));
                    input[f * 2 + 1] = static_cast<float>(0.5 * std::cos(kTwoPi * 23000.0 * double(f) / 48000.0));
                }
                pcm.AppendFloat(std::move(input));
                driver.Prime(pcm);
                driver.Start();
                driver.SetInputComplete();

                std::vector<float> outCh0, outCh1;
                bool drained = false;
                for (unsigned tick = 0; tick < 120; ++tick) {
                    driver.Service(pcm, false, 0);
                    current->Tick();
                    outCh0.insert(outCh0.end(), current->memory[0].begin(), current->memory[0].end());
                    outCh1.insert(outCh1.end(), current->memory[2].begin(), current->memory[2].end());
                    driver.DiscardConsumed(pcm);
                    if (driver.IsDrained(pcm)) { drained = true; break; }
                }
                Expect(drained && driver.MinimumFramesAvailable(pcm) == 0, "44.1 kHz without clockSync failed to drain at EOF");
                Expect(driver.Stats()[0].starvationFrames == 0, "44.1 kHz without clockSync starved");
                const std::size_t validOut = static_cast<std::size_t>(std::floor(totalIn * 44100.0 / 48000.0));
                outCh0.resize(std::min(outCh0.size(), validOut));
                outCh1.resize(std::min(outCh1.size(), validOut));
                const double passbandDb = db(toneAmplitude(outCh0, 44100.0, 19000.0, 400) / 0.5);
                const double aliasRejectionDb = -db(toneAmplitude(outCh1, 44100.0, 21100.0, 400) / 0.5);
                Expect(std::abs(passbandDb) < 0.1, "44.1 kHz without clockSync had passband droop");
                Expect(aliasRejectionDb > 80.0, "44.1 kHz without clockSync had poor alias rejection");
                driver.Pause();
                std::cout << "ASIO 44.1 kHz (clockSync=false): 19 kHz error=" << passbandDb
                    << " dB, alias rejection=" << aliasRejectionDb << " dB\n";
            }

            // 48 kHz -> 96 kHz without clockSync: passband flatness, image rejection,
            // MaximumBufferFrames lookahead, and EOF drain.
            {
                preferred = 128; driverRate = 48000;
                SpeakerLayout layout96 = clockLayout;
                layout96.outputs[0].asioSampleRate = 96000;
                layout96.outputs[0].delayMilliseconds = 0;
                AsioRenderer driver(layout96, 1, RendererLatencyMode::Balanced);
                const double step = 48000.0 / 96000.0;
                const auto expectedMax = static_cast<std::uint32_t>(std::ceil(128.0 * 2.0 * step))
                    + HighQualitySinc::Radius(step) + 2;
                Expect(driver.MaximumBufferFrames() == expectedMax, "96 kHz MaximumBufferFrames missing sinc lookahead");
                Expect(std::abs(driver.Stats()[0].resamplerLookaheadMilliseconds - HighQualitySinc::Radius(step) / 48.0) < 1e-9,
                    "96 kHz resamplerLookaheadMilliseconds mismatch");

                constexpr std::size_t totalIn = 6144;
                InterleavedPcmQueue pcm(2);
                std::vector<float> input(totalIn * 2);
                for (std::size_t f = 0; f < totalIn; ++f) {
                    const float s = static_cast<float>(0.5 * std::cos(kTwoPi * 19000.0 * double(f) / 48000.0));
                    input[f * 2] = s;
                    input[f * 2 + 1] = -s;
                }
                pcm.AppendFloat(std::move(input));
                driver.Prime(pcm);
                driver.Start();
                driver.SetInputComplete();

                std::vector<float> outCh0;
                bool drained = false;
                for (unsigned tick = 0; tick < 160; ++tick) {
                    driver.Service(pcm, false, 0);
                    current->Tick();
                    outCh0.insert(outCh0.end(), current->memory[0].begin(), current->memory[0].end());
                    driver.DiscardConsumed(pcm);
                    if (driver.IsDrained(pcm)) { drained = true; break; }
                }
                Expect(drained && driver.MinimumFramesAvailable(pcm) == 0, "96 kHz without clockSync failed to drain at EOF");
                Expect(driver.Stats()[0].starvationFrames == 0, "96 kHz without clockSync starved");
                const std::size_t validOut = totalIn * 2;
                outCh0.resize(std::min(outCh0.size(), validOut));
                const double passbandAmp = toneAmplitude(outCh0, 96000.0, 19000.0, 600);
                const double imageAmp = toneAmplitude(outCh0, 96000.0, 29000.0, 600);
                const double passbandDb = db(passbandAmp / 0.5);
                const double imageRejectionDb = db(passbandAmp / std::max(imageAmp, 1e-12));
                Expect(std::abs(passbandDb) < 0.1, "96 kHz without clockSync had passband droop");
                Expect(imageRejectionDb > 80.0, "96 kHz without clockSync had poor image rejection");
                driver.Pause();
                std::cout << "ASIO 96 kHz (clockSync=false): 19 kHz error=" << passbandDb
                    << " dB, image rejection=" << imageRejectionDb << " dB\n";
            }

            // 48 kHz half-sample fractional delay without clockSync: passband flatness,
            // MaximumBufferFrames lookahead, and EOF drain.
            {
                preferred = 128; driverRate = 48000;
                SpeakerLayout fracLayout = clockLayout;
                fracLayout.outputs[0].asioSampleRate = 48000;
                fracLayout.outputs[0].delayMilliseconds = 0.5 / 48.0; // -0.5 source frame
                AsioRenderer driver(fracLayout, 1, RendererLatencyMode::Balanced);
                const auto expectedMax = static_cast<std::uint32_t>(256 + HighQualitySinc::Radius(1.0) + 2);
                Expect(driver.MaximumBufferFrames() == expectedMax, "Fractional 48 kHz MaximumBufferFrames missing sinc lookahead");
                Expect(std::abs(driver.Stats()[0].resamplerLookaheadMilliseconds - HighQualitySinc::Radius(1.0) / 48.0) < 1e-9,
                    "Fractional 48 kHz resamplerLookaheadMilliseconds mismatch");

                constexpr std::size_t totalIn = 6144;
                InterleavedPcmQueue pcm(2);
                std::vector<float> input(totalIn * 2);
                for (std::size_t f = 0; f < totalIn; ++f) {
                    const float s = static_cast<float>(0.5 * std::cos(kTwoPi * 19000.0 * double(f) / 48000.0));
                    input[f * 2] = s;
                    input[f * 2 + 1] = -s;
                }
                pcm.AppendFloat(std::move(input));
                driver.Prime(pcm);
                driver.Start();
                driver.SetInputComplete();

                std::vector<float> outCh0;
                bool drained = false;
                for (unsigned tick = 0; tick < 80; ++tick) {
                    driver.Service(pcm, false, 0);
                    current->Tick();
                    outCh0.insert(outCh0.end(), current->memory[0].begin(), current->memory[0].end());
                    driver.DiscardConsumed(pcm);
                    if (driver.IsDrained(pcm)) { drained = true; break; }
                }
                Expect(drained && driver.MinimumFramesAvailable(pcm) == 0, "Fractional 48 kHz without clockSync failed to drain at EOF");
                Expect(driver.Stats()[0].starvationFrames == 0, "Fractional 48 kHz without clockSync starved");
                outCh0.resize(std::min(outCh0.size(), totalIn));
                const double passbandDb = db(toneAmplitude(outCh0, 48000.0, 19000.0, 400) / 0.5);
                Expect(std::abs(passbandDb) < 0.1, "Fractional 48 kHz without clockSync had passband droop");
                driver.Pause();
                std::cout << "ASIO 48 kHz half-sample delay (clockSync=false): 19 kHz error=" << passbandDb << " dB\n";
            }

            // Mid-stream rate change from 44.1 kHz back to 48 kHz without clockSync
            // preserves fractional source position on HighQualitySinc.
            {
                preferred = 128; driverRate = 44100; allow48k = false;
                SpeakerLayout resetLayout = clockLayout;
                resetLayout.outputs[0].asioSampleRate = 0; // follow driver rate on open/reset
                resetLayout.outputs[0].delayMilliseconds = 0;
                AsioRenderer driver(resetLayout, 1, RendererLatencyMode::Balanced);
                Expect(std::abs(driver.Stats()[0].sampleRate - 44100.0) < 0.1, "Rate-change test did not open at 44.1 kHz");
                constexpr std::size_t totalIn = 8192;
                InterleavedPcmQueue pcm(2);
                std::vector<float> input(totalIn * 2);
                for (std::size_t f = 0; f < totalIn; ++f) {
                    const float s = static_cast<float>(0.5 * std::cos(kTwoPi * 19000.0 * double(f) / 48000.0));
                    input[f * 2] = s;
                    input[f * 2 + 1] = -s;
                }
                pcm.AppendFloat(std::move(input));
                driver.Prime(pcm);
                driver.Start();
                driver.SetInputComplete();
                driver.Service(pcm, false, 0);
                current->Tick();
                const double posAfter441 = driver.Stats()[0].sourceFrame;
                Expect(std::floor(posAfter441) != posAfter441, "Expected fractional source position after 44.1 kHz tick");

                // Switch driver to 48 kHz mid-stream and trigger ASIO rate change reset.
                allow48k = true; driverRate = 48000;
                current->callbacks.sampleRateDidChange(48000);
                driver.Service(pcm, false, 0);
                const auto resetStats = driver.Stats()[0];
                Expect(std::abs(resetStats.sampleRate - 48000.0) < 0.1, "Rate-change reset did not switch to 48 kHz");
                Expect(std::floor(resetStats.sourceFrame) != resetStats.sourceFrame, "Rate-change reset lost fractional source position");
                Expect(driver.MaximumBufferFrames() == static_cast<std::uint32_t>(256 + HighQualitySinc::Radius(1.0) + 2),
                    "Fractional 48 kHz after rate-change reset lost sinc MaximumBufferFrames");
                Expect(std::abs(resetStats.resamplerLookaheadMilliseconds - HighQualitySinc::Radius(1.0) / 48.0) < 1e-9,
                    "Fractional 48 kHz after rate-change reset lost sinc lookahead stat");

                std::vector<float> out48k;
                bool drained = false;
                for (unsigned tick = 0; tick < 80; ++tick) {
                    driver.Service(pcm, false, 0);
                    current->Tick();
                    out48k.insert(out48k.end(), current->memory[0].begin(), current->memory[0].end());
                    driver.DiscardConsumed(pcm);
                    if (driver.IsDrained(pcm)) { drained = true; break; }
                }
                Expect(drained && driver.MinimumFramesAvailable(pcm) == 0, "Post-reset fractional 48 kHz failed to drain");
                const double passbandDb = db(toneAmplitude(out48k, 48000.0, 19000.0, 400) / 0.5);
                Expect(std::abs(passbandDb) < 0.1, "Post-reset fractional 48 kHz fell back to linear interpolation");
                driver.Pause();
                std::cout << "ASIO 44.1->48 kHz reset (clockSync=false): 19 kHz error=" << passbandDb << " dB\n";
            }
        }
        Expect(opens==releases,"Non-48 kHz / fractional delay tests leaked driver");
        std::cout<<"ASIO 16-channel callback mapping, silence, underrun, reset, stop and failure cleanup passed\n";
        return 0;
    } catch(const std::exception& e) { std::cerr<<e.what()<<'\n';return 1; }
}
