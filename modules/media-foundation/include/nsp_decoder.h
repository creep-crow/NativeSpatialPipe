#pragma once
#include <stddef.h>
#include <stdint.h>
typedef struct NspDecoder NspDecoder;
typedef struct NspOwnedFrame NspOwnedFrame;
#define NSP_BED_EVENT_ID_FLAG 0x80000000u
#define NSP_FRAME_FLAG_NEW_SEGMENT 1u
#define NSP_DIALOGUE_LEVEL_NONE INT32_MIN
#define NSP_DRC_MODE_OFF 0u
#define NSP_DRC_MODE_STANDARD 1u
#define NSP_DRC_MODE_HEAVY 2u
#define NSP_LOUDNESS_FLAG_DRC_HOLD 1u
typedef struct {uint32_t id,channel;} NspObject;
typedef struct {uint32_t id,flags;uint64_t sample_pos;double pos[3],size[3];float gain_db;uint32_t ramp;} NspEvent;
typedef struct {uint64_t sample_pos;float gain;uint32_t ramp;} NspDrcEvent;
// reserved bit 0: NSP_FRAME_FLAG_NEW_SEGMENT (set when a new stream segment begins).
typedef struct {const int32_t* pcm;const uint8_t* labels;const NspObject* objects;const NspEvent* events;int64_t pts;uint32_t rate,samples,channels,object_count,event_count,reserved;} NspFrame;
// dialogue_level is exposed as pass-through metadata only and does not change mixer gain.
// reserved bit 0: NSP_LOUDNESS_FLAG_DRC_HOLD (frame holds active DRC ramp without restarting).
typedef struct {float drc_gain;uint32_t drc_ramp_duration;int32_t dialogue_level;uint32_t reserved;} NspFrameLoudness;
// A frame and all pointers remain valid until pop/reset/destroy. No PCM ownership crosses ABI.
#ifdef __cplusplus
extern "C" {
#endif
NspDecoder* nsp_decoder_create(uint32_t codec);
void nsp_decoder_destroy(NspDecoder*);
int32_t nsp_decoder_reset(NspDecoder*);
int32_t nsp_decoder_set_drc_mode(NspDecoder*,uint32_t mode);
int32_t nsp_decoder_push(NspDecoder*,const uint8_t*,size_t,int64_t);
int32_t nsp_decoder_front(NspDecoder*,NspFrame*);
int32_t nsp_decoder_front_loudness(const NspDecoder*,NspFrameLoudness*);
int32_t nsp_decoder_front_drc_events(const NspDecoder*,const NspDrcEvent**,uint32_t*);
int32_t nsp_decoder_pop(NspDecoder*);
size_t nsp_decoder_error(const NspDecoder*,uint8_t*,size_t);
NspOwnedFrame* nsp_decoder_take(NspDecoder*);
void nsp_frame_release(NspOwnedFrame*);
int32_t nsp_frame_view(const NspOwnedFrame*,NspFrame*);
int32_t nsp_frame_loudness(const NspOwnedFrame*,NspFrameLoudness*);
int32_t nsp_frame_drc_events(const NspOwnedFrame*,const NspDrcEvent**,uint32_t*);
uint64_t nsp_frame_start(const NspOwnedFrame*);
#ifdef __cplusplus
}
#endif
