// Native middle-layer adapter: canonical interleaved PCM -> renderer bed packets.
#define NOMINMAX
#include "pcm_ring.h"
#include "../audio-backends/src/sinc_resampler.h"
#include <array>
#include <atomic>
#include <thread>
#include <vector>
#include <span>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <avrt.h>
using Submit=int(*)(void*,uint64_t,uint32_t,const unsigned char*,size_t);
using SubmitLeased=int(*)(void*,uint64_t,uint32_t,const unsigned char*,size_t,uint64_t,uint64_t);
struct PcmIngress {
 static constexpr uint32_t RESAMPLE_RING_FRAMES=8192;
 HANDLE mapping=nullptr,event=nullptr,stop=CreateEventW(nullptr,TRUE,FALSE,nullptr);PcmRing*ring=nullptr;
 void*pipeline=nullptr;Submit submit=nullptr;SubmitLeased submitLeased=nullptr;std::thread worker;
 std::atomic<uint64_t>received{0},submitted{0},frames{0},gaps{0},unsupported{0},sanitizedSamples{0};std::atomic<int>error{0};
 std::array<unsigned char,PCM_MAX_CHANNELS*(32+480*4)> packet{};
 std::vector<float> resampleRing=std::vector<float>(RESAMPLE_RING_FRAMES*PCM_MAX_CHANNELS,0.0f);
 int64_t resampleHead=0,resampleTail=0;uint64_t resampleOutFrames=0;
 uint32_t fill=0,channels=0,mask=0,generation=0,sampleRate=0;uint64_t stream=0,expected=0,lease=0;
 std::atomic<uint32_t>browserPid{0},tabId{0},windowId{0},bindingGeneration{0};std::atomic<uint64_t>sourceKeyHi{0},sourceKeyLo{0};
 static bool rate_supported(uint32_t rate){return rate==44100||rate==48000||rate==96000;}
 static uint32_t bed_type(uint32_t bit){
  switch(bit){
   case 0x00001u:return 2;      // SPEAKER_FRONT_LEFT
   case 0x00002u:return 4;      // SPEAKER_FRONT_RIGHT
   case 0x00004u:return 8;      // SPEAKER_FRONT_CENTER
   case 0x00008u:return 16;     // SPEAKER_LOW_FREQUENCY
   case 0x00010u:return 128;    // SPEAKER_BACK_LEFT
   case 0x00020u:return 256;    // SPEAKER_BACK_RIGHT
   case 0x00040u:return 262144; // SPEAKER_FRONT_LEFT_OF_CENTER
   case 0x00080u:return 524288; // SPEAKER_FRONT_RIGHT_OF_CENTER
   case 0x00100u:return 131072; // SPEAKER_BACK_CENTER
   case 0x00200u:return 32;     // SPEAKER_SIDE_LEFT
   case 0x00400u:return 64;     // SPEAKER_SIDE_RIGHT
   case 0x00800u:return 8192;   // SPEAKER_TOP_CENTER
   case 0x01000u:return 512;    // SPEAKER_TOP_FRONT_LEFT
   case 0x02000u:return 16384;  // SPEAKER_TOP_FRONT_CENTER
   case 0x04000u:return 1024;   // SPEAKER_TOP_FRONT_RIGHT
   case 0x08000u:return 2048;   // SPEAKER_TOP_BACK_LEFT
   case 0x10000u:return 32768;  // SPEAKER_TOP_BACK_CENTER
   case 0x20000u:return 4096;   // SPEAKER_TOP_BACK_RIGHT
   default:return 0;
  }
 }
 void reset_resampler(){resampleHead=0;resampleTail=0;resampleOutFrames=0;}
 bool push_output_frame(const float*frameSamples,const uint32_t*types){
  for(uint32_t channel=0;channel<channels;channel++){
   auto* out=packet.data()+channels*32+(channel*480+fill)*sizeof(float);
   memcpy(out,&frameSamples[channel],sizeof(float));
  }
  fill++;
  if(fill==480){
   for(uint32_t channel=0;channel<channels;channel++){
    uint32_t identity=((uint32_t)gaps.load()&0xffffffu)<<8|(channel+1);
    uint32_t property[8]={identity,480,types[channel],5,0,0,0,0x3f800000};memcpy(packet.data()+channel*32,property,32);
   }
   const size_t size=channels*(32+480*4);
   int code=submitLeased?submitLeased(pipeline,submitted.load(),channels,packet.data(),size,0,lease)
                        :submit(pipeline,submitted.load(),channels,packet.data(),size);
   if(code){error=code;return false;}submitted++;frames+=480;fill=0;
  }
  return true;
 }
 bool consume(const PcmDescriptor&d,const float*pcm){
  if(d.size!=sizeof(d)||!rate_supported(d.sampleRate)||!d.channels||d.channels>PCM_MAX_CHANNELS||!d.frames||d.frames>PCM_MAX_FRAMES||__builtin_popcount(d.channelMask)!=(int)d.channels){unsupported++;return true;}
  uint32_t types[PCM_MAX_CHANNELS]{},count=0;for(uint32_t i=0;i<32;i++)if(d.channelMask&(1u<<i)){uint32_t type=bed_type(1u<<i);if(!type){unsupported++;return true;}types[count++]=type;}
  const bool firstPacket=(lease==0);
  const bool sourceChanged=firstPacket||stream!=d.streamId||generation!=d.generation||channels!=d.channels||mask!=d.channelMask||sampleRate!=d.sampleRate;
  if(sourceChanged)lease++;
  const bool discontinuity=!firstPacket&&(sourceChanged||expected!=d.firstSourceFrame);
  if(firstPacket||discontinuity){fill=0;reset_resampler();if(discontinuity)gaps++;stream=d.streamId;generation=d.generation;channels=d.channels;mask=d.channelMask;sampleRate=d.sampleRate;}
  expected=d.firstSourceFrame+d.frames;
  browserPid=d.browser.browserPid;tabId=d.browser.tabId;windowId=d.browser.windowId;bindingGeneration=d.browser.generation;sourceKeyHi=d.browser.sourceKeyHi;sourceKeyLo=d.browser.sourceKeyLo;
  if(sampleRate==48000){
   std::array<float,PCM_MAX_CHANNELS> cleanFrame{};
   for(uint32_t frame=0;frame<d.frames;frame++){
    for(uint32_t channel=0;channel<channels;channel++){
     float sample=pcm[frame*channels+channel];
     if(!std::isfinite(sample)){sample=0.0f;sanitizedSamples++;}
     cleanFrame[channel]=sample;
    }
    if(!push_output_frame(cleanFrame.data(),types))return false;
   }
  }else{
   for(uint32_t frame=0;frame<d.frames;frame++){
    float* dst=resampleRing.data()+static_cast<size_t>(resampleTail&(RESAMPLE_RING_FRAMES-1))*channels;
    for(uint32_t channel=0;channel<channels;channel++){
     float sample=pcm[frame*channels+channel];
     if(!std::isfinite(sample)){sample=0.0f;sanitizedSamples++;}
     dst[channel]=sample;
    }
    resampleTail++;
   }
   if(resampleTail-resampleHead>static_cast<int64_t>(RESAMPLE_RING_FRAMES)){
    resampleHead=resampleTail-static_cast<int64_t>(RESAMPLE_RING_FRAMES);
   }
   const double step=static_cast<double>(sampleRate)/48000.0;
   const int64_t radius=static_cast<int64_t>(spatial::HighQualitySinc::Radius(step));
   std::array<float,PCM_MAX_CHANNELS> outFrame{};
   while(true){
    const double position=static_cast<double>(resampleOutFrames)*static_cast<double>(sampleRate)/48000.0;
    if(static_cast<int64_t>(std::floor(position))+radius>=resampleTail)break;
    spatial::HighQualitySinc::Sample(
     position,step,channels,
     [&](std::int64_t f)->const float*{
      if(f<resampleHead||f>=resampleTail)return nullptr;
      return resampleRing.data()+static_cast<size_t>(f&(RESAMPLE_RING_FRAMES-1))*channels;
     },
     std::span<float>(outFrame.data(),channels));
    resampleOutFrames++;
    if(!push_output_frame(outFrame.data(),types))return false;
   }
   const double nextPos=static_cast<double>(resampleOutFrames)*static_cast<double>(sampleRate)/48000.0;
   const int64_t keepFrom=static_cast<int64_t>(std::floor(nextPos))-radius-2;
   if(keepFrom>resampleHead)resampleHead=keepFrom;
  }
  return true;
 }
 void run(){
  DWORD taskIndex=0;HANDLE task=AvSetMmThreadCharacteristicsW(L"Pro Audio",&taskIndex);if(task)AvSetMmThreadPriority(task,AVRT_PRIORITY_NORMAL);
  uint32_t index=0;
  while(true){
   auto&slot=ring->blocks[index%PCM_SLOTS];
   if(InterlockedCompareExchange(&slot.ready,0,0)==1){received++;bool ok=consume(slot.descriptor,slot.pcm);InterlockedExchange(&slot.ready,0);index++;if(!ok)break;continue;}
   if(WaitForSingleObject(stop,0)==WAIT_OBJECT_0)break;
   HANDLE waits[]{stop,event};if(WaitForMultipleObjects(2,waits,FALSE,1000)==WAIT_OBJECT_0)break;
  }if(task)AvRevertMmThreadCharacteristics(task);
 }
 ~PcmIngress(){if(stop)SetEvent(stop);if(worker.joinable())worker.join();if(ring)UnmapViewOfFile(ring);if(mapping)CloseHandle(mapping);if(event)CloseHandle(event);if(stop)CloseHandle(stop);}
};
static void*open_ingress(const wchar_t*name,const wchar_t*event,void*pipeline,Submit submit,SubmitLeased leased){
 if(!name||!event||!pipeline||(!submit&&!leased))return nullptr;auto*p=new PcmIngress;p->pipeline=pipeline;p->submit=submit;p->submitLeased=leased;
 p->mapping=OpenFileMappingW(FILE_MAP_READ|FILE_MAP_WRITE,FALSE,name);p->event=OpenEventW(SYNCHRONIZE,FALSE,event);
 if(!p->mapping||!p->event){delete p;return nullptr;}p->ring=(PcmRing*)MapViewOfFile(p->mapping,FILE_MAP_READ|FILE_MAP_WRITE,0,0,sizeof(PcmRing));
 if(!p->ring||p->ring->magic!=PCM_MAGIC||p->ring->version!=PCM_RING_VERSION||p->ring->slots!=PCM_SLOTS||p->ring->slotBytes!=sizeof(PcmSlot)){delete p;return nullptr;}
 p->worker=std::thread([p]{p->run();});return p;
}
extern "C" __declspec(dllexport) void*nsp_pcm_ingress_open(const wchar_t*name,const wchar_t*event,void*pipeline,Submit submit){
 return open_ingress(name,event,pipeline,submit,nullptr);
}
extern "C" __declspec(dllexport) void*nsp_pcm_ingress_open_leased(const wchar_t*name,const wchar_t*event,void*pipeline,SubmitLeased submit){
 return open_ingress(name,event,pipeline,nullptr,submit);
}
extern "C" __declspec(dllexport) void nsp_pcm_ingress_stats(void*ctx,char*out,uint32_t n){if(!ctx||!out)return;auto*p=(PcmIngress*)ctx;snprintf(out,n,"{\"receivedPackets\":%llu,\"submittedBlocks\":%llu,\"submittedFrames\":%llu,\"discontinuities\":%llu,\"unsupported\":%llu,\"sanitizedSamples\":%llu,\"error\":%d,\"browserPid\":%u,\"tabId\":%u,\"windowId\":%u,\"bindingGeneration\":%u,\"sourceKeyHi\":\"%016llx\",\"sourceKeyLo\":\"%016llx\",\"presentationClockSynchronized\":false,\"outputPolicy\":\"host-configured render input\"}",p->received.load(),p->submitted.load(),p->frames.load(),p->gaps.load(),p->unsupported.load(),p->sanitizedSamples.load(),p->error.load(),p->browserPid.load(),p->tabId.load(),p->windowId.load(),p->bindingGeneration.load(),p->sourceKeyHi.load(),p->sourceKeyLo.load());}
extern "C" __declspec(dllexport) void nsp_pcm_ingress_close(void*ctx){delete (PcmIngress*)ctx;}
