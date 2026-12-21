// SPDX-License-Identifier: Apache-2.0
#include "asio_test_driver.h"
#include "asio_output_c.h"
#include "asio_format.h"
#include <atomic>
#include <thread>
#include <limits>
extern "C" uint32_t nsp_asio_c_config_size(void);
extern "C" uint32_t nsp_asio_c_stats_size(void);
extern "C" int32_t nsp_asio_c_open(const nsp_asio_config*,nsp_asio_handle*);
extern "C" uint32_t nsp_asio_test_has_scheduling(nsp_asio_handle);
int main(){
    try {
        Expect(nsp_asio_c_config_size()==sizeof(nsp_asio_config)&&nsp_asio_c_stats_size()==sizeof(nsp_asio_stats),"C/C++ structure mismatch");
        Expect(nsp_asio_abi_version()==1,"ABI version");
        uint32_t sources[]{1,0};int32_t physical[]{7,3};
        nsp_asio_config config{};config.struct_size=sizeof(config);config.abi_version=1;
        config.driver_id_utf8="asio:test";config.source_channels=2;config.output_channels=2;
        config.source_channel_indices=sources;config.physical_channels=physical;config.device_sample_rate=48000;
        nsp_asio_handle h=nullptr;
        auto invalid=config;invalid.abi_version=2;
        Expect(nsp_asio_c_open(&invalid,&h)==NSP_ASIO_INVALID&&!h&&opens==0,"Version rejection opened driver");
        invalid=config;invalid.flags=2;
        Expect(nsp_asio_c_open(&invalid,&h)==NSP_ASIO_INVALID&&!h,"Unknown config flags accepted");
        int32_t mtaResult=0;
        std::thread mta([&]{
            const auto initialized=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
            nsp_asio_handle rejected=nullptr;
            mtaResult=nsp_asio_open(&config,&rejected);
            if(rejected){nsp_asio_stop(rejected);nsp_asio_close(&rejected);mtaResult=0;}
            if(SUCCEEDED(initialized))CoUninitialize();
        });mta.join();
        Expect(mtaResult==NSP_ASIO_DEVICE_ERROR&&opens==0,"MTA caller reached driver activation");
        Expect(nsp_asio_c_open(&config,&h)==0&&h,"C caller open failed");
        const auto apartmentCheck=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
        Expect(apartmentCheck==S_FALSE,"ASIO owner is not an initialized STA");
        if(SUCCEEDED(apartmentCheck))CoUninitialize();
        Expect(nsp_asio_open(&config,&h)==NSP_ASIO_STATE&&h,"Repeated open lost handle");
        sources[0]=31;physical[0]=31; // The module must already own config copies.
        Expect(current->buffers[0].channelNum==7,"Config lifetime leaked across ABI");
        Expect(nsp_asio_service(h)==NSP_ASIO_STATE,"Service before start accepted");
        Expect(nsp_asio_prime(h)==NSP_ASIO_STATE,"Prime before start accepted");
        Expect(nsp_asio_start(h)==0,"Start failed");current->Tick();
        nsp_asio_stats stats{};stats.struct_size=sizeof(stats);
        Expect(nsp_asio_get_stats(h,&stats)==0&&!stats.primed&&stats.source_frame==0,"Silent start advanced source");
        Expect(nsp_asio_close(&h)==NSP_ASIO_STATE&&h,"Close released active device");
        int32_t otherThread=0;
        std::thread foreign([&]{otherThread=nsp_asio_start(h);});foreign.join();
        Expect(otherThread==NSP_ASIO_STATE,"Foreign thread was not rejected");
        std::vector<float> samples(8192);
        for(std::size_t i=0;i<4096;++i){samples[i*2]=.125f;samples[i*2+1]=-.25f;}
        Expect(nsp_asio_submit(h,1,samples.data(),4096)==NSP_ASIO_INVALID,"Frame gap accepted");
        samples[0]=std::numeric_limits<float>::quiet_NaN();
        Expect(nsp_asio_submit(h,0,samples.data(),4096)==NSP_ASIO_INVALID,"Nonfinite PCM accepted");
        samples[0]=.125f;
        Expect(nsp_asio_submit(h,0,samples.data(),4096)==0,"PCM submit failed");
        std::fill(samples.begin(),samples.end(),0); // Caller may reuse immediately.
        Expect(nsp_asio_prime(h)==0&&nsp_asio_prime(h)==NSP_ASIO_STATE,"Prime lifecycle failed");
        Expect(nsp_asio_get_stats(h,&stats)==0,"Hold stats failed");
        const auto heldSource=stats.source_frame;
        const auto heldStarvation=stats.starvation_frames;
        Expect(nsp_asio_hold(h,1)==0,"Hold failed");
        for(unsigned i=0;i<3;++i)current->Tick();
        Expect(nsp_asio_get_stats(h,&stats)==0&&stats.source_frame==heldSource&&stats.starvation_frames==heldStarvation,"Hold advanced source or counted starvation");
        for(float v:current->memory[0])Expect(v==0,"Held callback did not emit silence");
        Expect(nsp_asio_hold(h,0)==0,"Resume failed");
        for(unsigned i=0;i<4;++i){Expect(nsp_asio_service(h)==0,"Service failed");current->Tick();}
        Expect(current->memory[0].back()==-.25f&&current->memory[2].back()==.125f,"Copied PCM mapping failed");
        Expect(nsp_asio_finish_input(h)==0,"EOF failed");
        Expect(nsp_asio_submit(h,4096,samples.data(),1)==NSP_ASIO_STATE,"Submit after EOF accepted");
        const auto priorOpens=opens;
        current->callbacks.asioMessage(kAsioResetRequest,0,nullptr,nullptr);
        Expect(nsp_asio_service(h)==NSP_ASIO_DEVICE_ERROR&&opens==priorOpens,"Reset automatically reopened driver");
        char message[8]{};Expect(nsp_asio_last_error(message,sizeof(message))>sizeof(message)&&message[7]==0,"Error copy-out failed");
        Expect(nsp_asio_get_stats(h,&stats)==0&&stats.faulted,"Driver fault not latched");
        Expect(nsp_asio_service(h)==NSP_ASIO_STATE,"Faulted device continued");
        Expect(nsp_asio_stop(h)==0,"Stop failed");
        Expect(nsp_asio_start(h)==NSP_ASIO_STATE,"Stopped device restarted");
        Expect(nsp_asio_close(&h)==0&&!h&&opens==releases,"Close failed or leaked");
        Expect(nsp_asio_close(&h)==0,"Null close not idempotent");
        sources[0]=1;physical[0]=7;failCreate=1;
        Expect(nsp_asio_c_open(&config,&h)==NSP_ASIO_DEVICE_ERROR&&!h&&opens==releases,"Open failure leaked driver");
        failCreate=0;
        Expect(nsp_asio_c_open(&config,&h)==0&&nsp_asio_close(&h)==0,"Failed open poisoned later open");
        // NSP's existing writer hands off 480-frame, 12-channel interleaved PCM.
        uint32_t layout[]{11,10,9,8,7,6,5,4,3,2,1,0};
        int32_t ports[]{0,2,4,6,8,10,12,14,16,18,20,22};
        config.source_channels=12;config.output_channels=12;
        config.source_channel_indices=layout;config.physical_channels=ports;
        Expect(nsp_asio_open(&config,&h)==0&&nsp_asio_start(h)==0,"714 open/start failed");
        Expect(nsp_asio_get_stats(h,&stats)==0,"714 stats failed");
        const uint32_t blocks=(stats.minimum_prime_frames+479)/480+2;
        std::vector<float> block(480*12);
        for(unsigned f=0;f<480;++f)for(unsigned c=0;c<12;++c)block[f*12+c]=float(c+1)/4.f;
        for(uint32_t b=0;b<blocks;++b)
            Expect(nsp_asio_submit(h,uint64_t(b)*480,block.data(),480)==0,"480-frame continuity failed");
        Expect(nsp_asio_get_stats(h,&stats)==0&&stats.submitted_frames==uint64_t(blocks)*480,"Source frame unit mismatch");
        const auto submitted=stats.submitted_frames;
        Expect(nsp_asio_submit(h,submitted+1,block.data(),480)==NSP_ASIO_INVALID,"714 frame gap accepted");
        Expect(nsp_asio_get_stats(h,&stats)==0&&stats.submitted_frames==submitted,"Rejected frame advanced timeline");
        current->Tick();
        Expect(nsp_asio_get_stats(h,&stats)==0&&stats.source_frame==0&&!stats.primed,"714 silent start consumed data");
        Expect(nsp_asio_prime(h)==0,"714 prime failed");
        bool observed=false;
        for(unsigned tick=0;tick<64&&!observed;++tick){
            Expect(nsp_asio_service(h)==0,"714 service failed");current->Tick();
            if(current->memory[0].back()!=0){
                for(unsigned c=0;c<12;++c){
                    Expect(current->buffers[c].channelNum==ports[c],"714 physical port mismatch");
                    Expect(current->memory[c*2].back()==float(layout[c]+1)/4.f,"714 PCM mapping or float passthrough mismatch");
                }
                observed=true;
            }
        }
        Expect(observed,"714 PCM not observed");
        Expect(nsp_asio_finish_input(h)==0,"714 EOF failed");
        bool drained=false;
        for(unsigned tick=0;tick<128;++tick){
            Expect(nsp_asio_service(h)==0,"714 EOF service failed");current->Tick();
            Expect(nsp_asio_get_stats(h,&stats)==0,"714 EOF stats failed");
            if(stats.drained){drained=true;break;}
        }
        Expect(drained,"714 EOF did not drain");
        Expect(nsp_asio_stop(h)==0&&nsp_asio_close(&h)==0&&!h&&opens==releases,"714 lifecycle leaked");
        // Injected stop error must clear started state, reset scheduling, allow close and reopen.
        Expect(nsp_asio_open(&config,&h)==0&&h,"Stop-fault open failed");
        Expect(nsp_asio_start(h)==0,"Stop-fault start failed");
        Expect(nsp_asio_test_has_scheduling(h)==1,"Scheduling not active before stop fault");
        failStop=1;
        const auto stopsBeforeFault=stops;
        Expect(nsp_asio_stop(h)==NSP_ASIO_DEVICE_ERROR,"Injected stop error was hidden");
        char stopError[128]{};
        Expect(nsp_asio_last_error(stopError,sizeof(stopError))>1&&std::strstr(stopError,"stop")!=nullptr,"Stop error detail missing");
        Expect(nsp_asio_get_stats(h,&stats)==0&&!stats.started&&stats.stopped&&stats.faulted,"Stop fault left started or unstopped");
        Expect(nsp_asio_test_has_scheduling(h)==0,"Scheduling leaked after failed stop");
        Expect(nsp_asio_stop(h)==0&&stops==stopsBeforeFault+1,"Repeated stop after fault not idempotent");
        Expect(nsp_asio_close(&h)==0&&!h&&opens==releases,"Close failed or leaked after stop error");
        failStop=0;
        Expect(nsp_asio_open(&config,&h)==0&&h&&nsp_asio_start(h)==0,"Reopen after stop error failed");
        current->callbacks.asioMessage(kAsioResetRequest,0,nullptr,nullptr);
        Expect(nsp_asio_service(h)==NSP_ASIO_DEVICE_ERROR,"Faulted device service did not fail");
        Expect(nsp_asio_close(&h)==0&&!h&&opens==releases,"Close rejected faulted device");
        Expect(nsp_asio_open(&config,&h)==0&&h&&nsp_asio_stop(h)==0&&nsp_asio_close(&h)==0&&!h&&opens==releases,"Reopen after faulted close failed");
        float floating{};std::int16_t integer{};
        spatial::WriteAsioSample(&floating,ASIOSTFloat32LSB,2.5,true);
        Expect(floating==2.5f,"Float format silently limited output");
        spatial::WriteAsioSample(&floating,ASIOSTFloat32LSB,2.5);
        Expect(floating==1.f,"Legacy format behavior changed");
        spatial::WriteAsioSample(&integer,ASIOSTInt16LSB,2.5,true);
        Expect(integer==32767,"Integer format did not saturate");
        {
            constexpr double kTwoPi = 6.283185307179586476925286766559;
            auto sineAt48k = [](std::uint64_t f) -> float {
                return static_cast<float>(std::sin(kTwoPi * 1000.0 * static_cast<double>(f) / 48000.0));
            };
            auto expectedSine = [&](std::uint64_t outFrame, double rate) -> float {
                const double pos = static_cast<double>(outFrame) * (48000.0 / rate);
                const auto a = static_cast<std::uint64_t>(pos);
                const double frac = pos - std::floor(pos);
                return static_cast<float>(sineAt48k(a) * (1.0 - frac) + sineAt48k(a + 1) * frac);
            };
            std::vector<float> sinePcm(16384 * 2);
            for (std::uint64_t f = 0; f < 16384; ++f) {
                const float s = sineAt48k(f);
                sinePcm[f * 2] = s;
                sinePcm[f * 2 + 1] = -s;
            }
            uint32_t sineSources[]{0, 1};
            int32_t sinePhysical[]{0, 1};
            for (double rate : {48000., 96000.}) {
                const unsigned rampFrames = static_cast<unsigned>(std::lround(rate * 0.002));
                Expect(rampFrames == (rate == 48000. ? 96U : 192U), "Unexpected C API 2ms ramp length");
                for (long bufFrames : {64L, 128L, 256L}) {
                    preferred = bufFrames;
                    driverRate = rate;
                    nsp_asio_config cfg{};
                    cfg.struct_size = sizeof(cfg);
                    cfg.abi_version = 1;
                    cfg.driver_id_utf8 = "asio:test";
                    cfg.source_channels = 2;
                    cfg.output_channels = 2;
                    cfg.source_channel_indices = sineSources;
                    cfg.physical_channels = sinePhysical;
                    cfg.device_buffer_frames = static_cast<int32_t>(bufFrames);
                    cfg.device_sample_rate = rate;
                    // 1. Prime-then-start through C API (pre-start prime allowed once PCM is submitted).
                    {
                        nsp_asio_handle sh = nullptr;
                        Expect(nsp_asio_open(&cfg, &sh) == 0 && sh, "C API prime-then-start open failed");
                        Expect(nsp_asio_prime(sh) == NSP_ASIO_STATE, "C API empty-queue pre-start prime accepted");
                        Expect(nsp_asio_submit(sh, 0, sinePcm.data(), 8192) == 0, "C API prime-then-start submit failed");
                        Expect(nsp_asio_prime(sh) == 0, "C API pre-start prime rejected");
                        Expect(nsp_asio_prime(sh) == NSP_ASIO_STATE, "C API duplicate pre-start prime accepted");
                        Expect(nsp_asio_start(sh) == 0, "C API prime-then-start start failed");
                        for (unsigned tick = 0; tick < 4; ++tick) {
                            Expect(nsp_asio_service(sh) == 0, "C API prime-then-start service failed");
                            current->Tick(tick & 1);
                            const auto& ch0 = current->memory[tick & 1];
                            const auto& ch1 = current->memory[2 + (tick & 1)];
                            for (long f = 0; f < bufFrames; ++f) {
                                const auto outIdx = static_cast<std::uint64_t>(tick) * bufFrames + f;
                                const float exp = expectedSine(outIdx, rate);
                                Expect(std::abs(ch0[f] - exp) < 1e-5f && std::abs(ch1[f] + exp) < 1e-5f,
                                       "C API prime-then-start sine mismatch");
                            }
                        }
                        nsp_asio_stats st{}; st.struct_size = sizeof(st);
                        Expect(nsp_asio_get_stats(sh, &st) == 0 && st.starvation_frames == 0 && st.primed && st.started,
                               "C API prime-then-start stats mismatch");
                        Expect(nsp_asio_stop(sh) == 0 && nsp_asio_close(&sh) == 0 && !sh, "C API prime-then-start cleanup failed");
                    }
                    // 2. Start-then-prime with concurrent BufferSwitch during nsp_asio_prime.
                    {
                        nsp_asio_handle sh = nullptr;
                        Expect(nsp_asio_open(&cfg, &sh) == 0 && sh, "C API start-then-prime open failed");
                        Expect(nsp_asio_start(sh) == 0, "C API start-then-prime start failed");
                        Expect(nsp_asio_submit(sh, 0, sinePcm.data(), 8192) == 0, "C API start-then-prime submit failed");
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
                        Expect(nsp_asio_prime(sh) == 0, "C API start-then-prime prime failed");
                        cbThread.join();
                        nsp_asio_stats st{}; st.struct_size = sizeof(st);
                        Expect(nsp_asio_get_stats(sh, &st) == 0 && st.starvation_frames == 0,
                               "C API concurrent BufferSwitch during prime caused starvation");
                        for (long f = 0; f < bufFrames; ++f) {
                            const float exp = expectedSine(static_cast<std::uint64_t>(f), rate);
                            Expect(std::abs(current->memory[0][f] - exp) < 1e-5f &&
                                   std::abs(current->memory[2][f] + exp) < 1e-5f,
                                   "C API start-then-prime handoff produced partial or shifted buffer");
                        }
                        Expect(nsp_asio_stop(sh) == 0 && nsp_asio_close(&sh) == 0 && !sh, "C API start-then-prime cleanup failed");
                    }
                    // 3. Mid-sine nsp_asio_hold(1) / nsp_asio_hold(0) ramp continuity and zero-drift resume.
                    {
                        nsp_asio_handle sh = nullptr;
                        Expect(nsp_asio_open(&cfg, &sh) == 0 && sh, "C API hold test open failed");
                        Expect(nsp_asio_submit(sh, 0, sinePcm.data(), 16384) == 0, "C API hold test submit failed");
                        Expect(nsp_asio_prime(sh) == 0 && nsp_asio_start(sh) == 0, "C API hold test prime/start failed");
                        const std::uint64_t preHoldFrames = static_cast<std::uint64_t>(bufFrames) * 2;
                        float prev = 0.f;
                        for (unsigned tick = 0; tick < 2; ++tick) {
                            Expect(nsp_asio_service(sh) == 0, "C API pre-hold service failed");
                            current->Tick(tick & 1);
                            const auto& ch0 = current->memory[tick & 1];
                            for (long f = 0; f < bufFrames; ++f) {
                                const auto outIdx = static_cast<std::uint64_t>(tick) * bufFrames + f;
                                Expect(std::abs(ch0[f] - expectedSine(outIdx, rate)) < 1e-5f, "C API pre-hold sine mismatch");
                                prev = ch0[f];
                            }
                        }
                        Expect(std::abs(prev) > 0.5f, "C API hold entry did not land mid-sine");
                        nsp_asio_stats st{}; st.struct_size = sizeof(st);
                        Expect(nsp_asio_get_stats(sh, &st) == 0, "C API pre-hold stats failed");
                        const auto heldBuffered = st.buffered_source_frames;
                        Expect(nsp_asio_hold(sh, 1) == 0, "C API hold(1) failed");
                        const unsigned holdTicks = (rampFrames + static_cast<unsigned>(bufFrames) - 1) / static_cast<unsigned>(bufFrames) + 2;
                        for (unsigned tick = 0; tick < holdTicks; ++tick) {
                            Expect(nsp_asio_service(sh) == 0, "C API hold service failed");
                            current->Tick(tick & 1);
                            const auto& ch0 = current->memory[tick & 1];
                            const auto& ch1 = current->memory[2 + (tick & 1)];
                            for (long f = 0; f < bufFrames; ++f) {
                                const unsigned holdIdx = tick * static_cast<unsigned>(bufFrames) + static_cast<unsigned>(f);
                                const float v = ch0[f];
                                Expect(std::abs(v - prev) <= 0.15f, "C API hold entry/mute step exceeded 15% FS");
                                Expect(std::abs(ch1[f] + v) < 1e-6f, "C API hold ramp split channel phase");
                                if (holdIdx >= rampFrames) {
                                    Expect(v == 0.f && ch1[f] == 0.f, "C API held callback did not reach exact zero after 2 ms");
                                }
                                prev = v;
                            }
                        }
                        Expect(nsp_asio_get_stats(sh, &st) == 0 && st.starvation_frames == 0 && st.buffered_source_frames == heldBuffered,
                               "C API hold advanced source or counted starvation");
                        Expect(nsp_asio_hold(sh, 0) == 0, "C API hold(0) failed");
                        const unsigned resumeTicks = (rampFrames + static_cast<unsigned>(bufFrames) - 1) / static_cast<unsigned>(bufFrames) + 2;
                        for (unsigned tick = 0; tick < resumeTicks; ++tick) {
                            Expect(nsp_asio_service(sh) == 0, "C API resume service failed");
                            current->Tick(tick & 1);
                            const auto& ch0 = current->memory[tick & 1];
                            const auto& ch1 = current->memory[2 + (tick & 1)];
                            for (long f = 0; f < bufFrames; ++f) {
                                const unsigned resIdx = tick * static_cast<unsigned>(bufFrames) + static_cast<unsigned>(f);
                                const float v = ch0[f];
                                Expect(std::abs(v - prev) <= 0.15f, "C API hold resume step exceeded 15% FS");
                                Expect(std::abs(ch1[f] + v) < 1e-6f, "C API hold resume split channel phase");
                                if (resIdx >= rampFrames) {
                                    const float exp = expectedSine(preHoldFrames + resIdx, rate);
                                    Expect(std::abs(v - exp) < 1e-5f, "C API post-resume steady sine drifted from source");
                                }
                                prev = v;
                            }
                        }
                        const auto totalOut = preHoldFrames + static_cast<std::uint64_t>(resumeTicks) * bufFrames;
                        const auto expectedConsumed = static_cast<std::uint64_t>(std::floor(static_cast<double>(totalOut) * (48000.0 / rate)));
                        Expect(nsp_asio_get_stats(sh, &st) == 0 && st.starvation_frames == 0 &&
                               st.buffered_source_frames == st.submitted_frames - expectedConsumed,
                               "C API post-resume source drift or starvation detected");
                        Expect(nsp_asio_stop(sh) == 0 && nsp_asio_close(&sh) == 0 && !sh, "C API hold test cleanup failed");
                    }
                }
            }
            preferred = 128;
            driverRate = 48000;
            Expect(opens == releases, "C API prime/hold signal tests leaked driver");
        }
        std::cout<<"ASIO C ABI: C layout/calls, config/PCM ownership, thread/lifecycle guards, fault latch and cleanup passed\n";
        return 0;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
