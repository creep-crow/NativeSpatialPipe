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
 static constexpr uint32_t kCore714Mask=0x2d63fu;
 static constexpr float kFoldHalfPower=0.7071067811865475f;
 static constexpr float kFoldQuarterPower=0.5f;
 struct RoutePlan {
  struct Target { uint8_t outChannel=0; float gain=0.0f; };
  struct InputRoute { uint8_t count=0; Target targets[4]{}; };
  uint32_t outChannels=0;
  uint32_t outTypes[PCM_BED_MAX_CHANNELS]{};
  InputRoute inputs[PCM_MAX_CHANNELS]{};
  bool folded=false;
 };
 HANDLE mapping=nullptr,event=nullptr,stop=CreateEventW(nullptr,TRUE,FALSE,nullptr);PcmRing*ring=nullptr;
 void*pipeline=nullptr;Submit submit=nullptr;SubmitLeased submitLeased=nullptr;std::thread worker;
 std::atomic<uint64_t>received{0},submitted{0},frames{0},gaps{0},unsupported{0},sanitizedSamples{0},downmixedBlocks{0},backpressureDrops{0};std::atomic<int>error{0};
 std::array<unsigned char,PCM_BED_MAX_CHANNELS*(32+480*4)> packet{};
 std::vector<float> resampleRing=std::vector<float>(RESAMPLE_RING_FRAMES*PCM_BED_MAX_CHANNELS,0.0f);
 int64_t resampleHead=0,resampleTail=0;uint64_t resampleOutFrames=0;
 uint32_t fill=0,channels=0,outChannels=0,mask=0,generation=0,sampleRate=0;uint64_t stream=0,expected=0,lease=0,nextSequence=0;
 std::atomic<uint32_t>browserPid{0},tabId{0},windowId{0},bindingGeneration{0};std::atomic<uint64_t>sourceKeyHi{0},sourceKeyLo{0};
 static bool rate_supported(uint32_t rate){return rate==44100||rate==48000||rate==96000;}
 // Maps the 12 core 7.1.4 Windows speaker bits 1:1 to croksor's ROAR Layout714 BED_TYPES.
 static uint32_t core_bed_type(uint32_t bit){
  switch(bit){
   case 0x00001u:return 2;    // SPEAKER_FRONT_LEFT
   case 0x00002u:return 4;    // SPEAKER_FRONT_RIGHT
   case 0x00004u:return 8;    // SPEAKER_FRONT_CENTER
   case 0x00008u:return 16;   // SPEAKER_LOW_FREQUENCY
   case 0x00010u:return 128;  // SPEAKER_BACK_LEFT
   case 0x00020u:return 256;  // SPEAKER_BACK_RIGHT
   case 0x00200u:return 32;   // SPEAKER_SIDE_LEFT
   case 0x00400u:return 64;   // SPEAKER_SIDE_RIGHT
   case 0x01000u:return 512;  // SPEAKER_TOP_FRONT_LEFT
   case 0x04000u:return 1024; // SPEAKER_TOP_FRONT_RIGHT
   case 0x08000u:return 2048; // SPEAKER_TOP_BACK_LEFT
   case 0x20000u:return 4096; // SPEAKER_TOP_BACK_RIGHT
   default:return 0;
  }
 }
 // Constant-power fold targets inside the 12-channel 7.1.4 bed for extended Windows speaker bits.
 static uint32_t fold_target_mask(uint32_t bit){
  switch(bit){
   case 0x00040u:return 0x00001u|0x00004u;                   // SPEAKER_FRONT_LEFT_OF_CENTER -> FL + C
   case 0x00080u:return 0x00002u|0x00004u;                   // SPEAKER_FRONT_RIGHT_OF_CENTER -> FR + C
   case 0x00100u:return 0x00010u|0x00020u;                   // SPEAKER_BACK_CENTER -> BL + BR
   case 0x00800u:return 0x01000u|0x04000u|0x08000u|0x20000u; // SPEAKER_TOP_CENTER -> TFL + TFR + TBL + TBR
   case 0x02000u:return 0x01000u|0x04000u;                   // SPEAKER_TOP_FRONT_CENTER -> TFL + TFR
   case 0x10000u:return 0x08000u|0x20000u;                   // SPEAKER_TOP_BACK_CENTER -> TBL + TBR
   default:return 0;
  }
 }
 static bool build_route(uint32_t channelMask,uint32_t inChannels,RoutePlan& plan){
  plan={};
  if(!inChannels||inChannels>PCM_MAX_CHANNELS||!channelMask||(channelMask&~PCM_SUPPORTED_SPEAKER_MASK)!=0||__builtin_popcount(channelMask)!=static_cast<int>(inChannels))return false;
  uint32_t outMask=channelMask&kCore714Mask;
  plan.folded=(channelMask&~kCore714Mask)!=0;
  for(uint32_t i=0;i<18;i++){
   const uint32_t bit=1u<<i;
   if((channelMask&bit)==0)continue;
   if(core_bed_type(bit)==0){
    const uint32_t targets=fold_target_mask(bit);
    if(!targets)return false;
    outMask|=targets;
   }
  }
  uint8_t outSlotForBit[18]{};
  for(uint32_t i=0;i<18;i++){
   const uint32_t bit=1u<<i;
   if((outMask&bit)==0)continue;
   outSlotForBit[i]=static_cast<uint8_t>(plan.outChannels);
   plan.outTypes[plan.outChannels++]=core_bed_type(bit);
  }
  if(!plan.outChannels||plan.outChannels>PCM_BED_MAX_CHANNELS)return false;
  uint32_t inIdx=0;
  for(uint32_t i=0;i<18;i++){
   const uint32_t bit=1u<<i;
   if((channelMask&bit)==0)continue;
   auto& route=plan.inputs[inIdx++];
   if(core_bed_type(bit)!=0){
    route.count=1;
    route.targets[0]={outSlotForBit[i],1.0f};
   }else{
    const uint32_t targets=fold_target_mask(bit);
    const float gain=(__builtin_popcount(targets)==4)?kFoldQuarterPower:kFoldHalfPower;
    for(uint32_t j=0;j<18;j++){
     if(targets&(1u<<j))route.targets[route.count++]={outSlotForBit[j],gain};
    }
   }
  }
  return true;
 }
 void fold_frame(const float* inFrame,float* outFrame,const RoutePlan& plan){
  if(!plan.folded){
   for(uint32_t c=0;c<channels;c++){
    float sample=inFrame[c];
    if(!std::isfinite(sample)){sample=0.0f;sanitizedSamples++;}
    outFrame[c]=sample;
   }
   return;
  }
  for(uint32_t oc=0;oc<plan.outChannels;oc++)outFrame[oc]=0.0f;
  for(uint32_t c=0;c<channels;c++){
   float sample=inFrame[c];
   if(!std::isfinite(sample)){sample=0.0f;sanitizedSamples++;}
   const auto& route=plan.inputs[c];
   for(uint8_t k=0;k<route.count;k++){
    outFrame[route.targets[k].outChannel]+=sample*route.targets[k].gain;
   }
  }
 }
 void reset_resampler(){resampleHead=0;resampleTail=0;resampleOutFrames=0;}
 bool push_output_frame(const float*frameSamples,const RoutePlan& plan){
  for(uint32_t channel=0;channel<outChannels;channel++){
   auto* out=packet.data()+outChannels*32+(channel*480+fill)*sizeof(float);
   memcpy(out,&frameSamples[channel],sizeof(float));
  }
  fill++;
  if(fill==480){
   for(uint32_t channel=0;channel<outChannels;channel++){
    uint32_t identity=((uint32_t)gaps.load()&0xffffffu)<<8|(channel+1);
    uint32_t property[8]={identity,480,plan.outTypes[channel],5,0,0,0,0x3f800000};memcpy(packet.data()+channel*32,property,32);
   }
   const size_t size=outChannels*(32+480*4);
   const uint64_t seq=submitLeased?submitted.load():nextSequence;
   int code=submitLeased?submitLeased(pipeline,seq,outChannels,packet.data(),size,0,lease)
                        :submit(pipeline,seq,outChannels,packet.data(),size);
   if(code==-2){backpressureDrops++;gaps++;if(!submitLeased)nextSequence++;fill=0;return true;}
   if(code){error=code;return false;}submitted++;if(!submitLeased)nextSequence++;frames+=480;if(plan.folded)downmixedBlocks++;fill=0;
  }
  return true;
 }
 bool consume(const PcmDescriptor&d,const float*pcm){
  RoutePlan plan{};
  if(d.size!=sizeof(d)||!rate_supported(d.sampleRate)||!d.frames||d.frames>PCM_MAX_FRAMES||!build_route(d.channelMask,d.channels,plan)){unsupported++;return true;}
  const bool firstPacket=(lease==0);
  const bool sourceChanged=firstPacket||stream!=d.streamId||generation!=d.generation||channels!=d.channels||mask!=d.channelMask||sampleRate!=d.sampleRate;
  if(sourceChanged)lease++;
  const bool discontinuity=!firstPacket&&(sourceChanged||expected!=d.firstSourceFrame);
  if(firstPacket||discontinuity){fill=0;reset_resampler();if(discontinuity){gaps++;if(!submitLeased)nextSequence++;}stream=d.streamId;generation=d.generation;channels=d.channels;outChannels=plan.outChannels;mask=d.channelMask;sampleRate=d.sampleRate;}
  expected=d.firstSourceFrame+d.frames;
  browserPid=d.browser.browserPid;tabId=d.browser.tabId;windowId=d.browser.windowId;bindingGeneration=d.browser.generation;sourceKeyHi=d.browser.sourceKeyHi;sourceKeyLo=d.browser.sourceKeyLo;
  if(sampleRate==48000){
   std::array<float,PCM_BED_MAX_CHANNELS> cleanFrame{};
   for(uint32_t frame=0;frame<d.frames;frame++){
    fold_frame(pcm+frame*channels,cleanFrame.data(),plan);
    if(!push_output_frame(cleanFrame.data(),plan))return false;
   }
  }else{
   for(uint32_t frame=0;frame<d.frames;frame++){
    float* dst=resampleRing.data()+static_cast<size_t>(resampleTail&(RESAMPLE_RING_FRAMES-1))*outChannels;
    fold_frame(pcm+frame*channels,dst,plan);
    resampleTail++;
   }
   if(resampleTail-resampleHead>static_cast<int64_t>(RESAMPLE_RING_FRAMES)){
    resampleHead=resampleTail-static_cast<int64_t>(RESAMPLE_RING_FRAMES);
   }
   const double step=static_cast<double>(sampleRate)/48000.0;
   const int64_t radius=static_cast<int64_t>(spatial::HighQualitySinc::Radius(step));
   std::array<float,PCM_BED_MAX_CHANNELS> outFrame{};
   while(true){
    const double position=static_cast<double>(resampleOutFrames)*static_cast<double>(sampleRate)/48000.0;
    if(static_cast<int64_t>(std::floor(position))+radius>=resampleTail)break;
    spatial::HighQualitySinc::SampleRing(
     position,step,outChannels,
     resampleRing.data(),RESAMPLE_RING_FRAMES,resampleHead,resampleTail,
     std::span<float>(outFrame.data(),outChannels));
    resampleOutFrames++;
    if(!push_output_frame(outFrame.data(),plan))return false;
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
extern "C" __declspec(dllexport) void nsp_pcm_ingress_stats(void*ctx,char*out,uint32_t n){if(!ctx||!out)return;auto*p=(PcmIngress*)ctx;snprintf(out,n,"{\"receivedPackets\":%llu,\"submittedBlocks\":%llu,\"submittedFrames\":%llu,\"discontinuities\":%llu,\"unsupported\":%llu,\"sanitizedSamples\":%llu,\"downmixedBlocks\":%llu,\"backpressureDrops\":%llu,\"error\":%d,\"browserPid\":%u,\"tabId\":%u,\"windowId\":%u,\"bindingGeneration\":%u,\"sourceKeyHi\":\"%016llx\",\"sourceKeyLo\":\"%016llx\",\"presentationClockSynchronized\":false,\"outputPolicy\":\"host-configured render input\"}",p->received.load(),p->submitted.load(),p->frames.load(),p->gaps.load(),p->unsupported.load(),p->sanitizedSamples.load(),p->downmixedBlocks.load(),p->backpressureDrops.load(),p->error.load(),p->browserPid.load(),p->tabId.load(),p->windowId.load(),p->bindingGeneration.load(),p->sourceKeyHi.load(),p->sourceKeyLo.load());}
extern "C" __declspec(dllexport) void nsp_pcm_ingress_close(void*ctx){delete (PcmIngress*)ctx;}
