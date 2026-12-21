// SPDX-License-Identifier: Apache-2.0
#include "asio_test_driver.h"
#include "asio_output_c.h"
#include "asio_format.h"
#include "tpdf_dither.h"
#include <algorithm>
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
        // 16-bit TPDF dither: saturation, idle silence, -80 dBFS harmonic suppression, -98 dBFS tone recovery.
        std::uint64_t dither=spatial::TpdfChannelSeed(0);
        for(int i=0;i<1024;++i){
            spatial::WriteAsioSample(&integer,ASIOSTInt16LSB,2.5,true,&dither);
            Expect(integer==32767,"Dithered Int16 positive saturation failed");
            spatial::WriteAsioSample(&integer,ASIOSTInt16LSB,-2.5,true,&dither);
            Expect(integer==-32768,"Dithered Int16 negative saturation failed");
        }
        integer=12345;
        spatial::WriteAsioSample(&integer,ASIOSTInt16LSB,0.0,true,nullptr);
        Expect(integer==0,"Idle silence was not exact zero");
        constexpr double sampleRate=48000.0;
        constexpr std::size_t toneFrames=48000;
        auto measureBinDbfs=[&](const std::vector<double>& signal,double freqHz){
            double re=0.0,im=0.0;
            const double w=2.0*3.14159265358979323846*freqHz/sampleRate;
            for(std::size_t n=0;n<signal.size();++n){
                re+=signal[n]*std::cos(w*static_cast<double>(n));
                im+=signal[n]*std::sin(w*static_cast<double>(n));
            }
            const double mag=2.0*std::hypot(re,im)/static_cast<double>(signal.size());
            return 20.0*std::log10(std::max(mag,1e-15));
        };
        {
            const double amp80=std::pow(10.0,-80.0/20.0);
            std::vector<double> dithered(toneFrames);
            std::uint64_t state=spatial::TpdfChannelSeed(0);
            for(std::size_t n=0;n<toneFrames;++n){
                const double x=amp80*std::sin(2.0*3.14159265358979323846*997.0*static_cast<double>(n)/sampleRate);
                std::int16_t q=0;
                spatial::WriteAsioSample(&q,ASIOSTInt16LSB,x,true,&state);
                dithered[n]=static_cast<double>(q)/32768.0;
            }
            const double f1=measureBinDbfs(dithered,997.0);
            const double h3=measureBinDbfs(dithered,2991.0)-f1;
            const double h5=measureBinDbfs(dithered,4985.0)-f1;
            Expect(std::abs(f1-(-80.0))<0.5,"Dithered -80 dBFS fundamental level mismatch");
            Expect(h3<-45.0,"Dithered Int16 H3 harmonic spur not suppressed");
            Expect(h5<-45.0,"Dithered Int16 H5 harmonic spur not suppressed");
        }
        {
            const double amp98=std::pow(10.0,-98.0/20.0);
            std::vector<double> dithered(toneFrames);
            std::uint64_t state=spatial::TpdfChannelSeed(1);
            bool unditheredNonZero=false;
            for(std::size_t n=0;n<toneFrames;++n){
                const double x=amp98*std::sin(2.0*3.14159265358979323846*997.0*static_cast<double>(n)/sampleRate);
                std::int16_t raw=0,q=0;
                spatial::WriteAsioSample(&raw,ASIOSTInt16LSB,x,true,nullptr);
                if(raw!=0)unditheredNonZero=true;
                spatial::WriteAsioSample(&q,ASIOSTInt16LSB,x,true,&state);
                dithered[n]=static_cast<double>(q)/32768.0;
            }
            Expect(!unditheredNonZero,"Undithered -98 dBFS baseline was expected to quantize to zero");
            const double f1=measureBinDbfs(dithered,997.0);
            double noiseSum=0.0;
            int noiseBins=0;
            for(int hz=980;hz<=1014;++hz){
                if(std::abs(hz-997)<=2)continue;
                noiseSum+=measureBinDbfs(dithered,static_cast<double>(hz));
                ++noiseBins;
            }
            const double noiseFloor=noiseSum/static_cast<double>(noiseBins);
            Expect(std::abs(f1-(-98.0))<2.0,"Dithered -98 dBFS tone level mismatch");
            Expect(f1-noiseFloor>20.0,"Dithered -98 dBFS tone did not rise above noise floor");
        }
        // Synthetic-signal C API matrix with NSP_ASIO_CLOCK_SYNC enabled
        // (advanceOnStarvation = false): 1 kHz sine and linear ramp, 48/96 kHz,
        // 64/128/256 buffer frames, full (50.67 ms) and partial underruns.
        {
            constexpr double kTwoPi=6.28318530717958647692;
            const auto runCApiCell=[&](int signalKind,double rate,long bufFrames,bool partialFault){
                preferred=bufFrames;driverRate=rate;testClockNs=0;
                uint32_t srcIdx[]{0,1};
                int32_t physIdx[]{0,1};
                nsp_asio_config cfg{};
                cfg.struct_size=sizeof(cfg);cfg.abi_version=NSP_ASIO_ABI_VERSION;
                cfg.driver_id_utf8="asio:test";
                cfg.source_channels=2;cfg.output_channels=2;
                cfg.source_channel_indices=srcIdx;cfg.physical_channels=physIdx;
                cfg.device_buffer_frames=static_cast<int32_t>(bufFrames);
                cfg.device_sample_rate=rate;
                cfg.flags=NSP_ASIO_CLOCK_SYNC;
                nsp_asio_handle ch=nullptr;
                Expect(nsp_asio_open(&cfg,&ch)==NSP_ASIO_OK&&ch,"Matrix C API open failed");
                Expect(nsp_asio_start(ch)==NSP_ASIO_OK,"Matrix C API start failed");
                const auto sampleValue=[&](double framePos)->double{
                    return signalKind==0?0.5*std::sin(kTwoPi*1000.0*framePos/48000.0):framePos/400000.0;
                };
                std::uint64_t submitted=0;
                const auto submitTo=[&](std::uint64_t targetEnd){
                    if(targetEnd<=submitted)return;
                    while(submitted<targetEnd){
                        const std::uint32_t chunk=static_cast<std::uint32_t>(std::min<std::uint64_t>(targetEnd-submitted,4096));
                        std::vector<float> block(static_cast<std::size_t>(chunk)*2);
                        for(std::uint32_t i=0;i<chunk;++i){
                            const float v=static_cast<float>(sampleValue(double(submitted+i)));
                            block[static_cast<std::size_t>(i)*2]=v;
                            block[static_cast<std::size_t>(i)*2+1]=-v;
                        }
                        Expect(nsp_asio_submit(ch,submitted,block.data(),chunk)==NSP_ASIO_OK,"Matrix C API submit failed");
                        submitted+=chunk;
                    }
                };
                const auto getStats=[&](){
                    nsp_asio_stats s{};s.struct_size=sizeof(s);
                    Expect(nsp_asio_get_stats(ch,&s)==NSP_ASIO_OK,"Matrix C API get_stats failed");
                    return s;
                };
                const double nominalStep=48000.0/rate;
                const std::uint64_t sincRadius=144;
                std::uint64_t cbIndex=0;
                const auto tick=[&](){
                    ++cbIndex;
                    testClockNs=1'000'000'000ULL+static_cast<std::uint64_t>(double(cbIndex)*double(bufFrames)*1e9/rate);
                    current->Tick();
                };
                submitTo(static_cast<std::uint64_t>(std::ceil(double(bufFrames)*3.0*nominalStep))+sincRadius);
                Expect(nsp_asio_prime(ch)==NSP_ASIO_OK,"Matrix C API prime failed");
                const unsigned warmupTicks=static_cast<unsigned>(std::lround(0.25*rate/double(bufFrames)));
                for(unsigned i=0;i<warmupTicks;++i){
                    tick();
                    const auto s=getStats();
                    submitTo(static_cast<std::uint64_t>(std::ceil(s.source_frame+double(bufFrames)*nominalStep))+sincRadius);
                    Expect(nsp_asio_service(ch)==NSP_ASIO_OK,"Matrix C API warmup service failed");
                }
                Expect(getStats().starvation_frames==0,"Matrix C API warmup starved");
                // Drain the 3 prepared ring buffers without starving before injecting the fault.
                for(unsigned i=0;i<3;++i){
                    Expect(nsp_asio_service(ch)==NSP_ASIO_OK,"Matrix C API drain service failed");
                    tick();
                }
                const auto preFault=getStats();
                Expect(preFault.starvation_frames==0,"Matrix C API clean drain starved");
                const double sourceBeforeFault=preFault.source_frame;
                if(partialFault){
                    const long half=bufFrames/2;
                    submitTo(static_cast<std::uint64_t>(std::ceil(sourceBeforeFault+double(half)*nominalStep+143.0)));
                    Expect(nsp_asio_service(ch)==NSP_ASIO_OK,"Matrix C API partial service failed");
                    tick();
                    const auto st=getStats();
                    Expect(st.starvation_frames>0&&st.starvation_frames<static_cast<std::uint64_t>(bufFrames),"Matrix C API partial underrun count mismatch");
                    Expect(st.source_frame>sourceBeforeFault&&st.source_frame<sourceBeforeFault+double(bufFrames)*nominalStep,"Matrix C API partial source advance mismatch");
                } else {
                    const unsigned faultTicks=static_cast<unsigned>(std::max<long>(1,std::lround(0.0506666667*rate/double(bufFrames))));
                    double frozenSource=0;
                    for(unsigned i=0;i<faultTicks;++i){
                        Expect(nsp_asio_service(ch)==NSP_ASIO_OK,"Matrix C API fault service failed");
                        tick();
                        if(i==0)frozenSource=getStats().source_frame;
                    }
                    const auto st=getStats();
                    const auto expectedFull=static_cast<std::uint64_t>(faultTicks)*static_cast<std::uint64_t>(bufFrames);
                    Expect(st.starvation_frames+static_cast<std::uint64_t>(bufFrames)>=expectedFull&&st.starvation_frames<=expectedFull,"Matrix C API full underrun count mismatch");
                    Expect(std::abs(st.source_frame-frozenSource)<1e-6,"Matrix C API full underrun skipped source frames");
                }
                const auto faultStats=getStats();
                const double sourceAtRecovery=faultStats.source_frame;
                const std::uint64_t starvedAfterFault=faultStats.starvation_frames;
                Expect(starvedAfterFault>0,"Matrix C API fault did not record starvation_frames > 0");
                const unsigned healthyTicks=static_cast<unsigned>(std::lround(5.0*rate/double(bufFrames)));
                const std::uint64_t rampFrames=static_cast<std::uint64_t>(std::lround(rate*0.003));
                std::uint64_t recoveredOutFrames=0;
                bool verifiedWave=false;
                double prevSource=sourceAtRecovery;
                double maxWindowPpm=0.0,endWindowPpm=0.0;
                const unsigned windowTicks=std::max(1u,static_cast<unsigned>(std::lround(0.25*rate/double(bufFrames))));
                double windowStartSource=0.0;
                bool windowArmed=false;
                unsigned windowCount=0;
                for(unsigned i=0;i<healthyTicks;++i){
                    const auto cur=getStats();
                    submitTo(cur.required_write_frame+1024);
                    Expect(nsp_asio_service(ch)==NSP_ASIO_OK,"Matrix C API recovery service failed");
                    tick();
                    const auto st=getStats();
                    Expect(st.starvation_frames==starvedAfterFault,"Matrix C API starvation continued during recovery");
                    if(i==0){
                        // Ring was emptied by the fault; first recovery service refills all 3 software periods.
                        const double expectedFirst=3.0*double(bufFrames)*nominalStep;
                        const double firstDelta=st.source_frame-sourceAtRecovery;
                        const double firstPpm=std::abs((firstDelta/expectedFirst-1.0)*1e6);
                        Expect(firstPpm<=50.0,"Matrix C API first recovery refill rate exceeded 50 ppm");
                    } else if(i==1){
                        const double expectedNext=double(bufFrames)*nominalStep;
                        const double nextDelta=st.source_frame-prevSource;
                        const double nextPpm=std::abs((nextDelta/expectedNext-1.0)*1e6);
                        Expect(nextPpm<=50.0,"Matrix C API second recovery callback rate exceeded 50 ppm");
                    }
                    if(!verifiedWave&&recoveredOutFrames>=rampFrames){
                        for(long f=0;f<bufFrames;++f){
                            const double expectedPos=sourceAtRecovery+double(recoveredOutFrames+static_cast<std::uint64_t>(f))*nominalStep;
                            const double expectedVal=sampleValue(expectedPos);
                            const double actualL=current->memory[0][static_cast<std::size_t>(f)];
                            const double actualR=current->memory[2][static_cast<std::size_t>(f)];
                            const double tol=signalKind==0?0.02:1e-3;
                            Expect(std::abs(actualL-expectedVal)<tol&&std::abs(actualR+expectedVal)<tol,"Matrix C API recovered waveform skipped source frames");
                        }
                        verifiedWave=true;
                    }
                    // After the ring refills on tick 0, measure effective playback rate in 0.25 s windows.
                    if(i>=2){
                        if(!windowArmed){windowStartSource=st.source_frame;windowArmed=true;windowCount=0;}
                        else if(++windowCount==windowTicks){
                            const double expectedDelta=double(windowTicks)*double(bufFrames)*nominalStep;
                            const double actualDelta=st.source_frame-windowStartSource;
                            const double ppm=std::abs((actualDelta/expectedDelta-1.0)*1e6);
                            maxWindowPpm=std::max(maxWindowPpm,ppm);
                            endWindowPpm=ppm;
                            windowStartSource=st.source_frame;
                            windowCount=0;
                        }
                    }
                    Expect(st.source_frame>=prevSource,"Matrix C API source_frame regressed");
                    prevSource=st.source_frame;
                    recoveredOutFrames+=static_cast<std::uint64_t>(bufFrames);
                }
                Expect(verifiedWave,"Matrix C API did not verify post-recovery waveform");
                Expect(maxWindowPpm<=50.0,"Matrix C API post-recovery rate exceeded 50 ppm");
                Expect(endWindowPpm<=10.0,"Matrix C API end playback rate exceeded 10 ppm");
                Expect(nsp_asio_stop(ch)==NSP_ASIO_OK&&nsp_asio_close(&ch)==NSP_ASIO_OK&&!ch,"Matrix C API cleanup failed");
                testClockNs=0;
            };
            for(int signalKind:{0,1})
                for(double rate:{48000.,96000.})
                    for(long bufFrames:{64L,128L,256L})
                        for(bool partialFault:{false,true})
                            runCApiCell(signalKind,rate,bufFrames,partialFault);
            preferred=128;driverRate=48000;testClockNs=0;
            Expect(opens==releases,"Matrix C API leaked driver");
            std::cout<<"ASIO C API starvation matrix (24 cells: sine/ramp x 48/96 kHz x 64/128/256 x full/partial) passed\n";
        }
        std::cout<<"ASIO C ABI: C layout/calls, config/PCM ownership, thread/lifecycle guards, fault latch and cleanup passed\n";
        return 0;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
