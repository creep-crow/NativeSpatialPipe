//! Source-built Dolby decoder. PCM is borrowed until pop/reset/destroy.
#![allow(clippy::missing_safety_doc)]
use abi_stable::std_types::{ROption, RSlice};
use bridge_api::{FormatBridge, RChannelLabel, RDecodedFrame, RInputTransport};
use bridge_common::family::PluginBridge;
use bridge_family_dolby::DolbyPipeline;
use std::{
    collections::{BTreeMap, VecDeque},
    panic::{AssertUnwindSafe, catch_unwind},
    ptr,
};

pub const BED_EVENT_ID_FLAG: u32 = 0x8000_0000;
pub const FRAME_FLAG_NEW_SEGMENT: u32 = 1;
pub const DIALOGUE_LEVEL_NONE: i32 = i32::MIN;
pub const DRC_MODE_OFF: u32 = 0;
pub const DRC_MODE_STANDARD: u32 = 1;
pub const DRC_MODE_HEAVY: u32 = 2;

fn drc_mode_str(mode: u32) -> Option<&'static str> {
    match mode {
        DRC_MODE_OFF => Some("Off"),
        DRC_MODE_STANDARD => Some("Standard"),
        DRC_MODE_HEAVY => Some("Heavy"),
        _ => None,
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Object {
    pub id: u32,
    pub channel: u32,
}
#[repr(C)]
#[derive(Clone, Copy)]
pub struct Event {
    pub id: u32,
    pub flags: u32,
    pub sample_pos: u64,
    pub pos: [f64; 3],
    pub size: [f64; 3],
    pub gain_db: f32,
    pub ramp: u32,
}
#[repr(C)]
pub struct View {
    pub pcm: *const i32,
    pub labels: *const u8,
    pub objects: *const Object,
    pub events: *const Event,
    pub pts: i64,
    pub rate: u32,
    pub samples: u32,
    pub channels: u32,
    pub object_count: u32,
    pub event_count: u32,
    pub reserved: u32,
}
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct FrameLoudness {
    pub drc_gain: f32,
    pub drc_ramp_duration: u32,
    pub dialogue_level: i32,
    pub reserved: u32,
}
pub struct Frame {
    data: RDecodedFrame,
    objects: Vec<Object>,
    events: Vec<Event>,
    pts: i64,
    start: u64,
}
impl Frame {
    fn view(&self) -> View {
        View {
            pcm: self.data.pcm.as_ptr(),
            labels: self.data.channel_labels.as_ptr().cast(),
            objects: self.objects.as_ptr(),
            events: self.events.as_ptr(),
            pts: self.pts,
            rate: self.data.sampling_frequency,
            samples: self.data.sample_count,
            channels: self.data.channel_count,
            object_count: self.objects.len() as u32,
            event_count: self.events.len() as u32,
            reserved: if self.data.is_new_segment {
                FRAME_FLAG_NEW_SEGMENT
            } else {
                0
            },
        }
    }
    fn loudness(&self) -> FrameLoudness {
        FrameLoudness {
            drc_gain: self.data.drc_gain,
            drc_ramp_duration: self.data.drc_ramp_duration,
            dialogue_level: match self.data.dialogue_level {
                ROption::RSome(level) => i32::from(level),
                ROption::RNone => DIALOGUE_LEVEL_NONE,
            },
            reserved: 0,
        }
    }
}
pub struct Decoder {
    pipe: PluginBridge<DolbyPipeline>,
    codec: u32,
    drc_mode: u32,
    queue: VecDeque<Frame>,
    mapping: BTreeMap<u32, u32>,
    anchor: Option<i64>,
    cursor: u64,
    rate: u32,
    error: String,
}
impl Decoder {
    fn ingest_frames(&mut self, frames: impl IntoIterator<Item = RDecodedFrame>) -> i32 {
        let mut bytes = 0usize;
        for mut f in frames {
            let channels = f.channel_count as usize;
            let n = f.sample_count as usize;
            if channels == 0
                || channels > 160
                || n > 65536
                || f.sampling_frequency == 0
                || f.pcm.len() != channels * n
                || f.channel_labels.len() > channels
            {
                self.error = "invalid frame dimensions".into();
                self.queue.clear();
                return -3;
            }
            // Early TrueHD frames may precede the first channel declaration.
            while f.channel_labels.len() < channels {
                f.channel_labels.push(RChannelLabel::Unknown);
            }
            bytes += f.pcm.len() * 4;
            if bytes > 16 * 1024 * 1024 {
                self.error = "decoded input exceeds 16 MiB".into();
                self.queue.clear();
                return -3;
            }
            if self.rate != 0 && self.rate != f.sampling_frequency {
                self.error = "mid-segment rate change".into();
                self.queue.clear();
                return -3;
            }
            self.rate = f.sampling_frequency;
            if f.is_new_segment {
                self.mapping.clear();
            }
            let mut events = Vec::new();
            for m in f.metadata.iter() {
                if !m.object_channels.is_empty() {
                    for o in m.object_channels.iter() {
                        if o.channel >= f.channel_count {
                            self.error = "object channel outside PCM".into();
                            self.queue.clear();
                            return -3;
                        }
                        if f.channel_labels[o.channel as usize] != RChannelLabel::Object {
                            self.error = "object channel targets non-object label".into();
                            self.queue.clear();
                            return -3;
                        }
                    }
                    self.mapping.clear();
                    for o in m.object_channels.iter() {
                        self.mapping.insert(o.id, o.channel);
                    }
                }
                for cg in m.channel_gains.iter() {
                    if cg.channel >= f.channel_count {
                        self.error = "bed gain channel outside PCM".into();
                        self.queue.clear();
                        return -3;
                    }
                    events.push(Event {
                        id: BED_EVENT_ID_FLAG | cg.channel,
                        flags: 0,
                        sample_pos: m.sample_pos,
                        pos: [0.0; 3],
                        size: [0.0; 3],
                        gain_db: cg.gain_db as f32,
                        ramp: m.ramp_duration,
                    });
                }
                for e in m.events.iter() {
                    if !e.pos.iter().chain(e.size.iter()).all(|x| x.is_finite()) {
                        self.error = "nonfinite metadata".into();
                        self.queue.clear();
                        return -3;
                    }
                    events.push(Event {
                        id: e.id,
                        flags: u32::from(e.has_pos),
                        sample_pos: e.sample_pos,
                        pos: e.pos,
                        size: e.size,
                        gain_db: e.gain_db as f32,
                        ramp: e.ramp_duration,
                    });
                }
            }
            events.sort_by_key(|e| e.sample_pos);
            let objects = self
                .mapping
                .iter()
                .filter(|&(_, &channel)| {
                    (channel as usize) < channels
                        && f.channel_labels[channel as usize] == RChannelLabel::Object
                })
                .map(|(&id, &channel)| Object { id, channel })
                .collect();
            let start = self.cursor;
            let frame_pts = self.anchor.unwrap_or(0)
                + ((self.cursor as u128 * 10_000_000) / self.rate as u128) as i64;
            self.cursor += f.sample_count as u64;
            self.queue.push_back(Frame {
                data: f,
                objects,
                events,
                pts: frame_pts,
                start,
            });
        }
        0
    }
}
fn pipeline(codec: u32, drc_mode: u32) -> PluginBridge<DolbyPipeline> {
    let mut p = PluginBridge::new(true);
    assert!(
        p.configure(
            "input_codec".into(),
            match codec {
                1 => "eac3",
                2 => "truehd",
                3 => "ac3",
                _ => unreachable!(),
            }
            .into()
        )
    );
    assert!(p.set_drc_mode(drc_mode_str(drc_mode).unwrap().into()));
    assert!(p.configure("presentation".into(), "best".into()));
    p
}
#[unsafe(no_mangle)]
pub extern "C" fn nsp_decoder_create(codec: u32) -> *mut Decoder {
    catch_unwind(|| {
        if !(1..=3).contains(&codec) {
            return ptr::null_mut();
        }
        Box::into_raw(Box::new(Decoder {
            pipe: pipeline(codec, DRC_MODE_OFF),
            codec,
            drc_mode: DRC_MODE_OFF,
            queue: VecDeque::new(),
            mapping: BTreeMap::new(),
            anchor: None,
            cursor: 0,
            rate: 0,
            error: String::new(),
        }))
    })
    .unwrap_or(ptr::null_mut())
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_decoder_destroy(p: *mut Decoder) {
    if !p.is_null() {
        let _ = catch_unwind(AssertUnwindSafe(|| unsafe { drop(Box::from_raw(p)) }));
    }
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_decoder_reset(p: *mut Decoder) -> i32 {
    if p.is_null() {
        return -1;
    }
    catch_unwind(AssertUnwindSafe(|| {
        let d = unsafe { &mut *p };
        d.pipe = pipeline(d.codec, d.drc_mode);
        d.queue.clear();
        d.mapping.clear();
        d.anchor = None;
        d.cursor = 0;
        d.rate = 0;
        d.error.clear();
        0
    }))
    .unwrap_or(-1)
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_decoder_set_drc_mode(p: *mut Decoder, mode: u32) -> i32 {
    if p.is_null() {
        return -1;
    }
    let Some(mode_str) = drc_mode_str(mode) else {
        return -1;
    };
    catch_unwind(AssertUnwindSafe(|| {
        let d = unsafe { &mut *p };
        if !d.pipe.set_drc_mode(mode_str.into()) {
            return -1;
        }
        if d.anchor.is_none() && d.cursor == 0 && d.queue.is_empty() {
            assert!(d.pipe.configure("presentation".into(), "best".into()));
        }
        d.drc_mode = mode;
        0
    }))
    .unwrap_or(-1)
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_decoder_push(
    p: *mut Decoder,
    data: *const u8,
    len: usize,
    pts: i64,
) -> i32 {
    if p.is_null() || data.is_null() || len == 0 || len > 65536 {
        return -1;
    }
    catch_unwind(AssertUnwindSafe(|| {
        let d = unsafe { &mut *p };
        if !d.queue.is_empty() {
            return -2;
        }
        d.error.clear();
        if d.anchor.is_none() {
            d.anchor = Some(pts);
        }
        let result = d.pipe.push_packet(
            RSlice::from_slice(unsafe { std::slice::from_raw_parts(data, len) }),
            RInputTransport::Raw,
            0,
        );
        if !result.error_message.is_empty() || result.did_reset {
            d.error = result.error_message.as_str().to_owned();
            if d.error.is_empty() {
                d.error = "decoder reset".into();
            }
            return -3;
        }
        d.ingest_frames(result.frames)
    }))
    .unwrap_or(-4)
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_decoder_front(p: *mut Decoder, v: *mut View) -> i32 {
    if p.is_null() || v.is_null() {
        return -1;
    }
    catch_unwind(AssertUnwindSafe(|| {
        let d = unsafe { &mut *p };
        let Some(f) = d.queue.front() else {
            return 0;
        };
        unsafe {
            v.write(f.view());
        }
        1
    }))
    .unwrap_or(-1)
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_decoder_front_loudness(
    p: *const Decoder,
    out: *mut FrameLoudness,
) -> i32 {
    if p.is_null() || out.is_null() {
        return -1;
    }
    catch_unwind(AssertUnwindSafe(|| {
        let d = unsafe { &*p };
        let Some(f) = d.queue.front() else {
            return 0;
        };
        unsafe {
            out.write(f.loudness());
        }
        1
    }))
    .unwrap_or(-1)
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_decoder_pop(p: *mut Decoder) -> i32 {
    if p.is_null() {
        return -1;
    }
    catch_unwind(AssertUnwindSafe(|| {
        i32::from(unsafe { &mut *p }.queue.pop_front().is_some())
    }))
    .unwrap_or(-1)
}
// Transfer only the frame container. The PCM allocation stays in place.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_decoder_take(p: *mut Decoder) -> *mut Frame {
    if p.is_null() {
        return ptr::null_mut();
    }
    catch_unwind(AssertUnwindSafe(|| {
        unsafe { &mut *p }
            .queue
            .pop_front()
            .map(|f| Box::into_raw(Box::new(f)))
            .unwrap_or(ptr::null_mut())
    }))
    .unwrap_or(ptr::null_mut())
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_frame_release(p: *mut Frame) {
    if !p.is_null() {
        let _ = catch_unwind(AssertUnwindSafe(|| unsafe { drop(Box::from_raw(p)) }));
    }
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_frame_view(p: *const Frame, v: *mut View) -> i32 {
    if p.is_null() || v.is_null() {
        return -1;
    }
    let f = unsafe { &*p };
    unsafe {
        v.write(f.view());
    }
    1
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_frame_loudness(p: *const Frame, out: *mut FrameLoudness) -> i32 {
    if p.is_null() || out.is_null() {
        return -1;
    }
    catch_unwind(AssertUnwindSafe(|| {
        let f = unsafe { &*p };
        unsafe {
            out.write(f.loudness());
        }
        1
    }))
    .unwrap_or(-1)
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_frame_start(p: *const Frame) -> u64 {
    if p.is_null() { 0 } else { unsafe { &*p }.start }
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_decoder_error(
    p: *const Decoder,
    out: *mut u8,
    capacity: usize,
) -> usize {
    if p.is_null() {
        return 0;
    }
    let text = unsafe { &*p }.error.as_bytes();
    if !out.is_null() && capacity > 0 {
        let n = text.len().min(capacity - 1);
        unsafe {
            ptr::copy_nonoverlapping(text.as_ptr(), out, n);
            out.add(n).write(0);
        }
    }
    text.len()
}

#[cfg(test)]
mod tests {
    use super::*;
    use abi_stable::std_types::RVec;
    use bridge_api::{RChannelGain, REvent, RMetadataFrame, RObjectChannel};

    fn synthetic_frame(
        channels: u32,
        samples: u32,
        metadata: RVec<RMetadataFrame>,
        drc_gain: f32,
        drc_ramp_duration: u32,
        dialogue_level: ROption<i8>,
    ) -> RDecodedFrame {
        let mut labels = RVec::new();
        for i in 0..channels {
            labels.push(if i == 0 {
                RChannelLabel::L
            } else if i == 1 {
                RChannelLabel::R
            } else {
                RChannelLabel::Object
            });
        }
        RDecodedFrame {
            sampling_frequency: 48_000,
            sample_count: samples,
            channel_count: channels,
            pcm: vec![0i32; (channels * samples) as usize].into(),
            channel_labels: labels,
            metadata,
            drc_gain,
            drc_ramp_duration,
            dialogue_level,
            is_new_segment: false,
        }
    }

    #[test]
    fn rejects_bad_codec_and_bounds() {
        unsafe {
            assert!(nsp_decoder_create(0).is_null());
            let p = nsp_decoder_create(1);
            assert!(!p.is_null());
            assert_eq!(nsp_decoder_push(p, ptr::null(), 0, 0), -1);
            let b = 0u8;
            assert_eq!(nsp_decoder_push(p, &b, 65537, 0), -1);
            assert_eq!(nsp_decoder_reset(p), 0);
            let mut v = std::mem::zeroed();
            assert_eq!(nsp_decoder_front(p, &mut v), 0);
            let mut l = std::mem::zeroed();
            assert_eq!(nsp_decoder_front_loudness(p, &mut l), 0);
            assert_eq!(nsp_decoder_front_loudness(ptr::null(), &mut l), -1);
            assert_eq!(nsp_decoder_front_loudness(p, ptr::null_mut()), -1);
            assert_eq!(nsp_frame_loudness(ptr::null(), &mut l), -1);
            nsp_decoder_destroy(p);
        }
    }

    #[test]
    fn channel_gains_emit_gain_only_events_and_expose_drc_scalars() {
        let p = nsp_decoder_create(2);
        assert!(!p.is_null());
        let d = unsafe { &mut *p };
        d.anchor = Some(0);

        let mut channel_gains = RVec::new();
        channel_gains.push(RChannelGain {
            channel: 0,
            gain_db: -6,
        });
        channel_gains.push(RChannelGain {
            channel: 1,
            gain_db: i8::MIN,
        });
        let mut object_channels = RVec::new();
        object_channels.push(RObjectChannel { id: 10, channel: 2 });
        let mut obj_events = RVec::new();
        obj_events.push(REvent {
            id: 10,
            sample_pos: 16,
            has_pos: true,
            pos: [0.5, 0.25, 0.75],
            gain_db: -3,
            size: [0.1, 0.2, 0.3],
            ramp_duration: 32,
        });
        let mut metadata = RVec::new();
        metadata.push(RMetadataFrame {
            events: obj_events,
            object_channels,
            channel_gains,
            name_updates: RVec::new(),
            sample_pos: 8,
            ramp_duration: 64,
        });

        let frame = synthetic_frame(3, 40, metadata, 0.75, 40, ROption::RSome(-27));
        assert_eq!(d.ingest_frames([frame]), 0);

        let mut view = unsafe { std::mem::zeroed::<View>() };
        let mut loudness = unsafe { std::mem::zeroed::<FrameLoudness>() };
        assert_eq!(std::mem::size_of::<View>(), 64);
        assert_eq!(std::mem::size_of::<FrameLoudness>(), 16);
        assert_eq!(unsafe { nsp_decoder_front(p, &mut view) }, 1);
        assert_eq!(unsafe { nsp_decoder_front_loudness(p, &mut loudness) }, 1);
        assert_eq!(view.event_count, 3);
        assert_eq!(loudness.drc_gain, 0.75);
        assert_eq!(loudness.drc_ramp_duration, 40);
        assert_eq!(loudness.dialogue_level, -27);
        assert_eq!(loudness.reserved, 0);

        let evs = unsafe { std::slice::from_raw_parts(view.events, view.event_count as usize) };
        // Bed gain events at sample_pos=8 precede object event at sample_pos=16.
        assert_eq!(evs[0].id, BED_EVENT_ID_FLAG);
        assert_eq!(evs[0].flags, 0);
        assert_eq!(evs[0].sample_pos, 8);
        assert_eq!(evs[0].gain_db, -6.0);
        assert_eq!(evs[0].ramp, 64);

        assert_eq!(evs[1].id, BED_EVENT_ID_FLAG | 1);
        assert_eq!(evs[1].flags, 0);
        assert_eq!(evs[1].sample_pos, 8);
        assert_eq!(evs[1].gain_db, -128.0);
        assert_eq!(evs[1].ramp, 64);

        assert_eq!(evs[2].id, 10);
        assert_eq!(evs[2].flags, 1);
        assert_eq!(evs[2].sample_pos, 16);
        assert_eq!(evs[2].gain_db, -3.0);
        assert_eq!(evs[2].ramp, 32);

        // Also verify nsp_frame_loudness matches nsp_decoder_front_loudness and RNone dialogue_level.
        let owned = unsafe { nsp_decoder_take(p) };
        assert!(!owned.is_null());
        let mut owned_view = unsafe { std::mem::zeroed::<View>() };
        let mut owned_loudness = unsafe { std::mem::zeroed::<FrameLoudness>() };
        assert_eq!(unsafe { nsp_frame_view(owned, &mut owned_view) }, 1);
        assert_eq!(unsafe { nsp_frame_loudness(owned, &mut owned_loudness) }, 1);
        assert_eq!(owned_loudness, loudness);
        assert_eq!(unsafe { nsp_frame_loudness(owned, ptr::null_mut()) }, -1);
        unsafe { nsp_frame_release(owned) };

        let no_dialnorm = synthetic_frame(2, 40, RVec::new(), 1.0, 0, ROption::RNone);
        assert_eq!(d.ingest_frames([no_dialnorm]), 0);
        assert_eq!(unsafe { nsp_decoder_front(p, &mut view) }, 1);
        assert_eq!(unsafe { nsp_decoder_front_loudness(p, &mut loudness) }, 1);
        assert_eq!(loudness.dialogue_level, DIALOGUE_LEVEL_NONE);
        assert_eq!(loudness.drc_gain, 1.0);
        assert_eq!(loudness.drc_ramp_duration, 0);

        unsafe { nsp_decoder_destroy(p) };
    }

    #[test]
    fn out_of_range_channel_gain_returns_error_minus_three() {
        let p = nsp_decoder_create(2);
        assert!(!p.is_null());
        let d = unsafe { &mut *p };
        d.anchor = Some(0);

        let mut channel_gains = RVec::new();
        channel_gains.push(RChannelGain {
            channel: 2, // channel_count is 2, so index 2 is out of bounds
            gain_db: -4,
        });
        let mut metadata = RVec::new();
        metadata.push(RMetadataFrame {
            events: RVec::new(),
            object_channels: RVec::new(),
            channel_gains,
            name_updates: RVec::new(),
            sample_pos: 0,
            ramp_duration: 16,
        });

        let frame = synthetic_frame(2, 40, metadata, 1.0, 0, ROption::RNone);
        assert_eq!(d.ingest_frames([frame]), -3);
        assert!(d.queue.is_empty());

        let mut buf = [0u8; 64];
        let len = unsafe { nsp_decoder_error(p, buf.as_mut_ptr(), buf.len()) };
        assert!(len > 0);
        let msg = std::str::from_utf8(&buf[..len]).unwrap();
        assert!(msg.contains("bed gain channel"), "unexpected error: {msg}");

        unsafe { nsp_decoder_destroy(p) };
    }

    fn labeled_frame(
        labels: &[RChannelLabel],
        samples: u32,
        metadata: RVec<RMetadataFrame>,
        is_new_segment: bool,
    ) -> RDecodedFrame {
        let channels = labels.len() as u32;
        RDecodedFrame {
            sampling_frequency: 48_000,
            sample_count: samples,
            channel_count: channels,
            pcm: vec![0i32; (channels * samples) as usize].into(),
            channel_labels: labels.iter().copied().collect(),
            metadata,
            drc_gain: 1.0,
            drc_ramp_duration: 0,
            dialogue_level: ROption::RNone,
            is_new_segment,
        }
    }

    #[test]
    fn new_segment_shrink_to_bed_clears_stale_object_mapping() {
        let p = nsp_decoder_create(2);
        assert!(!p.is_null());
        let d = unsafe { &mut *p };
        d.anchor = Some(0);

        let mut object_channels = RVec::new();
        object_channels.push(RObjectChannel { id: 10, channel: 3 });
        let mut metadata = RVec::new();
        metadata.push(RMetadataFrame {
            events: RVec::new(),
            object_channels,
            channel_gains: RVec::new(),
            name_updates: RVec::new(),
            sample_pos: 0,
            ramp_duration: 0,
        });

        let obj_frame = labeled_frame(
            &[
                RChannelLabel::L,
                RChannelLabel::R,
                RChannelLabel::C,
                RChannelLabel::Object,
            ],
            40,
            metadata,
            false,
        );
        assert_eq!(d.ingest_frames([obj_frame]), 0);

        let mut view = unsafe { std::mem::zeroed::<View>() };
        assert_eq!(unsafe { nsp_decoder_front(p, &mut view) }, 1);
        assert_eq!(view.channels, 4);
        assert_eq!(view.object_count, 1);
        assert_eq!(view.reserved, 0);
        let objs = unsafe { std::slice::from_raw_parts(view.objects, view.object_count as usize) };
        assert_eq!(objs[0].id, 10);
        assert_eq!(objs[0].channel, 3);
        assert_eq!(unsafe { nsp_decoder_pop(p) }, 1);

        let bed_frame = labeled_frame(
            &[RChannelLabel::L, RChannelLabel::R, RChannelLabel::C],
            40,
            RVec::new(),
            true,
        );
        assert_eq!(d.ingest_frames([bed_frame]), 0);
        assert_eq!(unsafe { nsp_decoder_front(p, &mut view) }, 1);
        assert_eq!(view.channels, 3);
        assert_eq!(view.object_count, 0);
        assert_eq!(view.reserved, FRAME_FLAG_NEW_SEGMENT);
        assert_eq!(unsafe { nsp_decoder_pop(p) }, 1);

        // Verify self.mapping was cleared on the new segment boundary.
        let unannounced_obj_frame = labeled_frame(
            &[
                RChannelLabel::L,
                RChannelLabel::R,
                RChannelLabel::C,
                RChannelLabel::Object,
            ],
            40,
            RVec::new(),
            false,
        );
        assert_eq!(d.ingest_frames([unannounced_obj_frame]), 0);
        assert_eq!(unsafe { nsp_decoder_front(p, &mut view) }, 1);
        assert_eq!(view.object_count, 0);

        unsafe { nsp_decoder_destroy(p) };
    }

    #[test]
    fn transient_bed_fallback_omits_objects_and_preserves_mapping_for_resume() {
        let p = nsp_decoder_create(1);
        assert!(!p.is_null());
        let d = unsafe { &mut *p };
        d.anchor = Some(0);

        let mut object_channels = RVec::new();
        object_channels.push(RObjectChannel { id: 10, channel: 3 });
        let mut metadata = RVec::new();
        metadata.push(RMetadataFrame {
            events: RVec::new(),
            object_channels,
            channel_gains: RVec::new(),
            name_updates: RVec::new(),
            sample_pos: 0,
            ramp_duration: 0,
        });

        let initial_obj = labeled_frame(
            &[
                RChannelLabel::L,
                RChannelLabel::R,
                RChannelLabel::C,
                RChannelLabel::Object,
            ],
            40,
            metadata,
            false,
        );
        assert_eq!(d.ingest_frames([initial_obj]), 0);

        let mut view = unsafe { std::mem::zeroed::<View>() };
        assert_eq!(unsafe { nsp_decoder_front(p, &mut view) }, 1);
        assert_eq!(view.object_count, 1);
        assert_eq!(unsafe { nsp_decoder_pop(p) }, 1);

        let bed_fallback = labeled_frame(
            &[RChannelLabel::L, RChannelLabel::R, RChannelLabel::C],
            40,
            RVec::new(),
            false,
        );
        assert_eq!(d.ingest_frames([bed_fallback]), 0);
        assert_eq!(unsafe { nsp_decoder_front(p, &mut view) }, 1);
        assert_eq!(view.channels, 3);
        assert_eq!(view.object_count, 0);
        assert_eq!(unsafe { nsp_decoder_pop(p) }, 1);

        // Resumed JOC frame with sparse empty object_channels restores cached mapping.
        let resumed_obj = labeled_frame(
            &[
                RChannelLabel::L,
                RChannelLabel::R,
                RChannelLabel::C,
                RChannelLabel::Object,
            ],
            40,
            RVec::new(),
            false,
        );
        assert_eq!(d.ingest_frames([resumed_obj]), 0);
        assert_eq!(unsafe { nsp_decoder_front(p, &mut view) }, 1);
        assert_eq!(view.channels, 4);
        assert_eq!(view.object_count, 1);
        let objs = unsafe { std::slice::from_raw_parts(view.objects, view.object_count as usize) };
        assert_eq!(objs[0].id, 10);
        assert_eq!(objs[0].channel, 3);

        unsafe { nsp_decoder_destroy(p) };
    }

    #[test]
    fn rejects_explicit_object_channel_out_of_bounds_or_non_object_label() {
        let p = nsp_decoder_create(2);
        assert!(!p.is_null());
        let d = unsafe { &mut *p };
        d.anchor = Some(0);

        // Out-of-bounds object channel index.
        let mut oob_objs = RVec::new();
        oob_objs.push(RObjectChannel { id: 10, channel: 3 });
        let mut oob_meta = RVec::new();
        oob_meta.push(RMetadataFrame {
            events: RVec::new(),
            object_channels: oob_objs,
            channel_gains: RVec::new(),
            name_updates: RVec::new(),
            sample_pos: 0,
            ramp_duration: 0,
        });
        let oob_frame = labeled_frame(
            &[RChannelLabel::L, RChannelLabel::R, RChannelLabel::Object],
            40,
            oob_meta,
            false,
        );
        assert_eq!(d.ingest_frames([oob_frame]), -3);
        assert!(d.queue.is_empty());

        // In-bounds object channel targeting a bed label instead of Object.
        let mut bad_label_objs = RVec::new();
        bad_label_objs.push(RObjectChannel { id: 10, channel: 1 });
        let mut bad_label_meta = RVec::new();
        bad_label_meta.push(RMetadataFrame {
            events: RVec::new(),
            object_channels: bad_label_objs,
            channel_gains: RVec::new(),
            name_updates: RVec::new(),
            sample_pos: 0,
            ramp_duration: 0,
        });
        let bad_label_frame = labeled_frame(
            &[RChannelLabel::L, RChannelLabel::R, RChannelLabel::Object],
            40,
            bad_label_meta,
            false,
        );
        assert_eq!(d.ingest_frames([bad_label_frame]), -3);
        assert!(d.queue.is_empty());

        let mut buf = [0u8; 64];
        let len = unsafe { nsp_decoder_error(p, buf.as_mut_ptr(), buf.len()) };
        assert!(len > 0);
        let msg = std::str::from_utf8(&buf[..len]).unwrap();
        assert!(msg.contains("non-object"), "unexpected error: {msg}");

        unsafe { nsp_decoder_destroy(p) };
    }

    #[test]
    fn same_width_new_segment_unknown_sets_flag_and_clears_mapping() {
        let p = nsp_decoder_create(2);
        assert!(!p.is_null());
        let d = unsafe { &mut *p };
        d.anchor = Some(0);

        let mut object_channels = RVec::new();
        object_channels.push(RObjectChannel { id: 10, channel: 1 });
        let mut metadata = RVec::new();
        metadata.push(RMetadataFrame {
            events: RVec::new(),
            object_channels,
            channel_gains: RVec::new(),
            name_updates: RVec::new(),
            sample_pos: 0,
            ramp_duration: 0,
        });

        let initial = labeled_frame(
            &[RChannelLabel::L, RChannelLabel::Object],
            40,
            metadata,
            false,
        );
        let same_seg_unknown = labeled_frame(
            &[RChannelLabel::Unknown, RChannelLabel::Unknown],
            40,
            RVec::new(),
            false,
        );
        let new_seg_unknown = labeled_frame(
            &[RChannelLabel::Unknown, RChannelLabel::Unknown],
            40,
            RVec::new(),
            true,
        );
        let new_seg_decl = labeled_frame(
            &[RChannelLabel::L, RChannelLabel::R],
            40,
            RVec::new(),
            false,
        );
        assert_eq!(
            d.ingest_frames([initial, same_seg_unknown, new_seg_unknown, new_seg_decl]),
            0
        );
        assert_eq!(std::mem::size_of::<View>(), 64);

        let mut view = unsafe { std::mem::zeroed::<View>() };
        // Frame 0: [L, Object id=10], not a new segment.
        assert_eq!(unsafe { nsp_decoder_front(p, &mut view) }, 1);
        assert_eq!(view.channels, 2);
        assert_eq!(view.object_count, 1);
        assert_eq!(view.reserved, 0);
        assert_eq!(unsafe { nsp_decoder_pop(p) }, 1);

        // Frame 1: same-segment [Unknown, Unknown] omits objects and keeps reserved=0.
        assert_eq!(unsafe { nsp_decoder_front(p, &mut view) }, 1);
        assert_eq!(view.channels, 2);
        assert_eq!(view.object_count, 0);
        assert_eq!(view.reserved, 0);
        assert_eq!(unsafe { nsp_decoder_pop(p) }, 1);

        // Frame 2: same-width new-segment [Unknown, Unknown] conveys FRAME_FLAG_NEW_SEGMENT
        // via both front() and nsp_frame_view() without changing View ABI size.
        assert_eq!(unsafe { nsp_decoder_front(p, &mut view) }, 1);
        assert_eq!(view.channels, 2);
        assert_eq!(view.object_count, 0);
        assert_eq!(view.reserved, FRAME_FLAG_NEW_SEGMENT);
        let owned = unsafe { nsp_decoder_take(p) };
        assert!(!owned.is_null());
        let mut owned_view = unsafe { std::mem::zeroed::<View>() };
        assert_eq!(unsafe { nsp_frame_view(owned, &mut owned_view) }, 1);
        assert_eq!(owned_view.reserved, FRAME_FLAG_NEW_SEGMENT);
        unsafe { nsp_frame_release(owned) };

        // Frame 3: queued [L, R] declaration has reserved=0.
        assert_eq!(unsafe { nsp_decoder_front(p, &mut view) }, 1);
        assert_eq!(view.channels, 2);
        assert_eq!(view.object_count, 0);
        assert_eq!(view.reserved, 0);
        assert_eq!(unsafe { nsp_decoder_pop(p) }, 1);

        // Verify mapping was cleared on the new segment boundary.
        assert!(d.mapping.is_empty());

        unsafe { nsp_decoder_destroy(p) };
    }

    #[test]
    fn set_drc_mode_validates_inputs_and_persists_across_reset() {
        unsafe {
            assert_eq!(nsp_decoder_set_drc_mode(ptr::null_mut(), DRC_MODE_OFF), -1);
            assert_eq!(
                nsp_decoder_set_drc_mode(ptr::null_mut(), DRC_MODE_STANDARD),
                -1
            );
            assert_eq!(
                nsp_decoder_set_drc_mode(ptr::null_mut(), DRC_MODE_HEAVY),
                -1
            );

            for codec in 1..=3 {
                let p = nsp_decoder_create(codec);
                assert!(!p.is_null());
                let d = &*p;
                assert_eq!(d.drc_mode, DRC_MODE_OFF);

                assert_eq!(nsp_decoder_set_drc_mode(p, DRC_MODE_STANDARD), 0);
                assert_eq!((&*p).drc_mode, DRC_MODE_STANDARD);

                // Invalid modes fail and leave the current mode unchanged.
                assert_eq!(nsp_decoder_set_drc_mode(p, 3), -1);
                assert_eq!((&*p).drc_mode, DRC_MODE_STANDARD);
                assert_eq!(nsp_decoder_set_drc_mode(p, u32::MAX), -1);
                assert_eq!((&*p).drc_mode, DRC_MODE_STANDARD);

                // Reset preserves Standard mode on the recreated pipeline.
                assert_eq!(nsp_decoder_reset(p), 0);
                assert_eq!((&*p).drc_mode, DRC_MODE_STANDARD);

                // Switch to Heavy and verify persistence across reset.
                assert_eq!(nsp_decoder_set_drc_mode(p, DRC_MODE_HEAVY), 0);
                assert_eq!((&*p).drc_mode, DRC_MODE_HEAVY);
                assert_eq!(nsp_decoder_reset(p), 0);
                assert_eq!((&*p).drc_mode, DRC_MODE_HEAVY);

                // Switch back to Off and verify persistence across reset.
                assert_eq!(nsp_decoder_set_drc_mode(p, DRC_MODE_OFF), 0);
                assert_eq!((&*p).drc_mode, DRC_MODE_OFF);
                assert_eq!(nsp_decoder_reset(p), 0);
                assert_eq!((&*p).drc_mode, DRC_MODE_OFF);

                nsp_decoder_destroy(p);
            }
        }
    }
}
