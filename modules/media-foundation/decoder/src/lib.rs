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
pub const LOUDNESS_FLAG_DRC_HOLD: u32 = 1;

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
pub struct DrcEvent {
    pub sample_pos: u64,
    pub gain: f32,
    pub ramp: u32,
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
    drc_events: Vec<DrcEvent>,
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
            reserved: if self.data.drc_hold {
                LOUDNESS_FLAG_DRC_HOLD
            } else {
                0
            },
        }
    }
}
pub struct Decoder {
    pipe: PluginBridge<DolbyPipeline>,
    codec: u32,
    drc_mode: u32,
    queue: VecDeque<Frame>,
    mapping: BTreeMap<u32, u32>,
    pending_events: Vec<Event>,
    anchor: Option<i64>,
    cursor: u64,
    rate: u32,
    error: String,
}
impl Decoder {
    fn reset_stream_state(&mut self) {
        self.pipe = pipeline(self.codec, self.drc_mode);
        self.queue.clear();
        self.mapping.clear();
        self.pending_events.clear();
        self.anchor = None;
        self.cursor = 0;
        self.rate = 0;
    }

    fn fail_ingest(&mut self, msg: &str) -> i32 {
        self.error = msg.into();
        self.reset_stream_state();
        -3
    }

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
                return self.fail_ingest("invalid frame dimensions");
            }
            // Early TrueHD frames may precede the first channel declaration.
            while f.channel_labels.len() < channels {
                f.channel_labels.push(RChannelLabel::Unknown);
            }
            bytes += f.pcm.len() * 4;
            if bytes > 16 * 1024 * 1024 {
                return self.fail_ingest("decoded input exceeds 16 MiB");
            }
            if self.rate != 0 && self.rate != f.sampling_frequency {
                return self.fail_ingest("mid-segment rate change");
            }
            self.rate = f.sampling_frequency;
            if f.is_new_segment {
                self.mapping.clear();
                self.pending_events.clear();
            }
            let mut frame_events = Vec::new();
            for m in f.metadata.iter() {
                if !m.object_channels.is_empty() {
                    for o in m.object_channels.iter() {
                        if o.channel >= f.channel_count {
                            return self.fail_ingest("object channel outside PCM");
                        }
                        if f.channel_labels[o.channel as usize] != RChannelLabel::Object {
                            return self.fail_ingest("object channel targets non-object label");
                        }
                    }
                    self.mapping.clear();
                    for o in m.object_channels.iter() {
                        self.mapping.insert(o.id, o.channel);
                    }
                }
                for cg in m.channel_gains.iter() {
                    if cg.channel >= f.channel_count {
                        return self.fail_ingest("bed gain channel outside PCM");
                    }
                    frame_events.push(Event {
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
                        return self.fail_ingest("nonfinite metadata");
                    }
                    frame_events.push(Event {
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
            let start = self.cursor;
            let end = start + f.sample_count as u64;
            let mut events = std::mem::take(&mut self.pending_events);
            events.extend(frame_events);
            events.sort_by_key(|e| e.sample_pos);
            let split = events.partition_point(|e| e.sample_pos <= end);
            self.pending_events = events.split_off(split);
            let objects = self
                .mapping
                .iter()
                .filter(|&(_, &channel)| {
                    (channel as usize) < channels
                        && f.channel_labels[channel as usize] == RChannelLabel::Object
                })
                .map(|(&id, &channel)| Object { id, channel })
                .collect();
            let mut drc_events: Vec<DrcEvent> = f
                .drc_events
                .iter()
                .map(|e| DrcEvent {
                    sample_pos: start + u64::from(e.sample_offset.min(f.sample_count)),
                    gain: e.gain,
                    ramp: e.ramp_duration,
                })
                .collect();
            drc_events.sort_by_key(|e| e.sample_pos);
            let frame_pts = self.anchor.unwrap_or(0)
                + ((self.cursor as u128 * 10_000_000) / self.rate as u128) as i64;
            self.cursor = end;
            self.queue.push_back(Frame {
                data: f,
                objects,
                events,
                drc_events,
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
            pending_events: Vec::new(),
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
        d.reset_stream_state();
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
            d.reset_stream_state();
            return -3;
        }
        if d.anchor.is_none() {
            d.anchor = Some(pts);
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
pub unsafe extern "C" fn nsp_decoder_front_drc_events(
    p: *const Decoder,
    out_events: *mut *const DrcEvent,
    out_count: *mut u32,
) -> i32 {
    if p.is_null() || out_events.is_null() || out_count.is_null() {
        return -1;
    }
    catch_unwind(AssertUnwindSafe(|| {
        let d = unsafe { &*p };
        let Some(f) = d.queue.front() else {
            unsafe {
                out_events.write(ptr::null());
                out_count.write(0);
            }
            return 0;
        };
        unsafe {
            out_events.write(if f.drc_events.is_empty() {
                ptr::null()
            } else {
                f.drc_events.as_ptr()
            });
            out_count.write(f.drc_events.len() as u32);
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
pub unsafe extern "C" fn nsp_frame_drc_events(
    p: *const Frame,
    out_events: *mut *const DrcEvent,
    out_count: *mut u32,
) -> i32 {
    if p.is_null() || out_events.is_null() || out_count.is_null() {
        return -1;
    }
    catch_unwind(AssertUnwindSafe(|| {
        let f = unsafe { &*p };
        unsafe {
            out_events.write(if f.drc_events.is_empty() {
                ptr::null()
            } else {
                f.drc_events.as_ptr()
            });
            out_count.write(f.drc_events.len() as u32);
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
    use bridge_api::{RChannelGain, RDrcEvent, REvent, RMetadataFrame, RObjectChannel};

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
            drc_events: RVec::new(),
            drc_hold: false,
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
            drc_events: RVec::new(),
            drc_hold: false,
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
    fn future_events_carry_forward_across_truehd_frames_and_render_at_evo_offset() {
        let p = nsp_decoder_create(2);
        assert!(!p.is_null());
        let d = unsafe { &mut *p };
        d.anchor = Some(0);

        // Two 40-sample TrueHD AUs: frame 0 covers [0, 40), frame 1 covers [40, 80).
        // With EVO offset = 8 and OAMD sample_offset = 40, both the bed mute and paired
        // object gain land at frameStart + 48 = 48 (inside frame 1).
        let mut channel_gains = RVec::new();
        channel_gains.push(RChannelGain {
            channel: 0,
            gain_db: i8::MIN,
        });
        let mut object_channels = RVec::new();
        object_channels.push(RObjectChannel { id: 10, channel: 1 });
        let mut obj_events = RVec::new();
        obj_events.push(REvent {
            id: 10,
            sample_pos: 48,
            has_pos: true,
            pos: [0.0, 1.0, 0.0],
            gain_db: -6,
            size: [0.0; 3],
            ramp_duration: 0,
        });
        let mut meta0 = RVec::new();
        meta0.push(RMetadataFrame {
            events: obj_events,
            object_channels,
            channel_gains,
            name_updates: RVec::new(),
            sample_pos: 48,
            ramp_duration: 0,
        });

        // Also schedule an event at sample_pos = 88 (landing in frame 2) on frame 0,
        // and events at 44 and 60 on frame 1 to verify chronological interleaving.
        let mut far_gains = RVec::new();
        far_gains.push(RChannelGain {
            channel: 0,
            gain_db: 0,
        });
        meta0.push(RMetadataFrame {
            events: RVec::new(),
            object_channels: RVec::new(),
            channel_gains: far_gains,
            name_updates: RVec::new(),
            sample_pos: 88,
            ramp_duration: 0,
        });

        let mut meta1 = RVec::new();
        let mut f1_early = RVec::new();
        f1_early.push(RChannelGain {
            channel: 0,
            gain_db: -3,
        });
        meta1.push(RMetadataFrame {
            events: RVec::new(),
            object_channels: RVec::new(),
            channel_gains: f1_early,
            name_updates: RVec::new(),
            sample_pos: 44,
            ramp_duration: 0,
        });
        let mut f1_late = RVec::new();
        f1_late.push(REvent {
            id: 10,
            sample_pos: 60,
            has_pos: false,
            pos: [0.0; 3],
            gain_db: -12,
            size: [0.0; 3],
            ramp_duration: 0,
        });
        meta1.push(RMetadataFrame {
            events: f1_late,
            object_channels: RVec::new(),
            channel_gains: RVec::new(),
            name_updates: RVec::new(),
            sample_pos: 60,
            ramp_duration: 0,
        });

        let pcm_val = 4_194_304i32; // 0.5f full scale
        let make_au = |metadata: RVec<RMetadataFrame>| {
            let mut labels = RVec::new();
            labels.push(RChannelLabel::L);
            labels.push(RChannelLabel::Object);
            RDecodedFrame {
                sampling_frequency: 48_000,
                sample_count: 40,
                channel_count: 2,
                pcm: vec![pcm_val; 80].into(),
                channel_labels: labels,
                metadata,
                drc_gain: 1.0,
                drc_ramp_duration: 0,
                drc_events: RVec::new(),
                drc_hold: false,
                dialogue_level: ROption::RNone,
                is_new_segment: false,
            }
        };

        assert_eq!(
            d.ingest_frames([make_au(meta0), make_au(meta1), make_au(RVec::new())]),
            0
        );

        let f0 = unsafe { nsp_decoder_take(p) };
        let f1 = unsafe { nsp_decoder_take(p) };
        let f2 = unsafe { nsp_decoder_take(p) };
        assert!(!f0.is_null() && !f1.is_null() && !f2.is_null());

        let mut v0 = unsafe { std::mem::zeroed::<View>() };
        let mut v1 = unsafe { std::mem::zeroed::<View>() };
        let mut v2 = unsafe { std::mem::zeroed::<View>() };
        assert_eq!(unsafe { nsp_frame_view(f0, &mut v0) }, 1);
        assert_eq!(unsafe { nsp_frame_view(f1, &mut v1) }, 1);
        assert_eq!(unsafe { nsp_frame_view(f2, &mut v2) }, 1);

        // Frame 0 [0, 40) must not hold future events at 48 or 88.
        assert_eq!(v0.event_count, 0);
        // Frame 1 [40, 80) carries 48 (bed + object) chronologically between 44 and 60.
        assert_eq!(v1.event_count, 4);
        let evs1 = unsafe { std::slice::from_raw_parts(v1.events, v1.event_count as usize) };
        assert_eq!(evs1[0].sample_pos, 44);
        assert_eq!(evs1[0].id, BED_EVENT_ID_FLAG);
        assert_eq!(evs1[1].sample_pos, 48);
        assert_eq!(evs1[1].id, BED_EVENT_ID_FLAG);
        assert_eq!(evs1[1].gain_db, -128.0);
        assert_eq!(evs1[2].sample_pos, 48);
        assert_eq!(evs1[2].id, 10);
        assert_eq!(evs1[2].gain_db, -6.0);
        assert_eq!(evs1[3].sample_pos, 60);
        assert_eq!(evs1[3].id, 10);
        // Frame 2 [80, 120) receives the event at 88 carried across two frame boundaries.
        assert_eq!(v2.event_count, 1);
        let evs2 = unsafe { std::slice::from_raw_parts(v2.events, v2.event_count as usize) };
        assert_eq!(evs2[0].sample_pos, 88);
        assert_eq!(evs2[0].id, BED_EVENT_ID_FLAG);
        assert_eq!(evs2[0].gain_db, 0.0);

        // Render frames 0 and 1 using spatial_submit_run.h retirement semantics
        // (apply events only through active.start + f.samples, then retire).
        let mut bed_gain = 1.0f64;
        let mut obj_gain = 1.0f64;
        let mut bed_out = Vec::with_capacity(80);
        let mut obj_out = Vec::with_capacity(80);
        for owned in [f0, f1] {
            let mut view = unsafe { std::mem::zeroed::<View>() };
            assert_eq!(unsafe { nsp_frame_view(owned, &mut view) }, 1);
            let start = unsafe { nsp_frame_start(owned) };
            let pcm = unsafe {
                std::slice::from_raw_parts(view.pcm, (view.samples * view.channels) as usize)
            };
            let evs = unsafe { std::slice::from_raw_parts(view.events, view.event_count as usize) };
            let mut ev_idx = 0usize;
            let apply_until =
                |sample: u64, ev_idx: &mut usize, bed_gain: &mut f64, obj_gain: &mut f64| {
                    while *ev_idx < evs.len() && evs[*ev_idx].sample_pos <= sample {
                        let e = &evs[*ev_idx];
                        *ev_idx += 1;
                        let g = if e.gain_db <= -128.0 {
                            0.0
                        } else {
                            10.0f64.powf(f64::from(e.gain_db) / 20.0)
                        };
                        if e.id == BED_EVENT_ID_FLAG {
                            *bed_gain = g;
                        } else if e.id == 10 {
                            *obj_gain = g;
                        }
                    }
                };
            for i in 0..view.samples as usize {
                let at = start + i as u64;
                apply_until(at, &mut ev_idx, &mut bed_gain, &mut obj_gain);
                bed_out.push((pcm[i * 2] as f64 / 8_388_608.0) * bed_gain);
                obj_out.push((pcm[i * 2 + 1] as f64 / 8_388_608.0) * obj_gain);
            }
            apply_until(
                start + view.samples as u64,
                &mut ev_idx,
                &mut bed_gain,
                &mut obj_gain,
            );
        }

        // Bed: unity for 0..44, -3 dB for 44..48, muted (0.0) from exact sample 48 onward.
        let gain_m3 = 10.0f64.powf(-3.0 / 20.0);
        let gain_m6 = 10.0f64.powf(-6.0 / 20.0);
        let gain_m12 = 10.0f64.powf(-12.0 / 20.0);
        for (i, &sample) in bed_out.iter().enumerate() {
            let expected = if i < 44 {
                0.5
            } else if i < 48 {
                0.5 * gain_m3
            } else {
                0.0
            };
            assert!(
                (sample - expected).abs() < 1e-6,
                "bed sample {i}: got {sample}, expected {expected}"
            );
        }
        // Object: unity for 0..48, -6 dB for 48..60, -12 dB for 60..80.
        for (i, &sample) in obj_out.iter().enumerate() {
            let expected = if i < 48 {
                0.5
            } else if i < 60 {
                0.5 * gain_m6
            } else {
                0.5 * gain_m12
            };
            assert!(
                (sample - expected).abs() < 1e-6,
                "object sample {i}: got {sample}, expected {expected}"
            );
        }

        unsafe {
            nsp_frame_release(f0);
            nsp_frame_release(f1);
            nsp_frame_release(f2);
            nsp_decoder_destroy(p);
        }
    }

    #[test]
    fn future_events_clear_on_discontinuity_reset_and_error() {
        let p = nsp_decoder_create(2);
        assert!(!p.is_null());
        let d = unsafe { &mut *p };
        d.anchor = Some(0);

        let future_meta = |sample_pos: u64| {
            let mut channel_gains = RVec::new();
            channel_gains.push(RChannelGain {
                channel: 0,
                gain_db: i8::MIN,
            });
            let mut metadata = RVec::new();
            metadata.push(RMetadataFrame {
                events: RVec::new(),
                object_channels: RVec::new(),
                channel_gains,
                name_updates: RVec::new(),
                sample_pos,
                ramp_duration: 0,
            });
            metadata
        };

        // 1. Discontinuity (is_new_segment = true) clears pending future events.
        let frame0 = synthetic_frame(2, 40, future_meta(48), 1.0, 0, ROption::RNone);
        let mut frame1 = synthetic_frame(2, 40, RVec::new(), 1.0, 0, ROption::RNone);
        frame1.is_new_segment = true;
        assert_eq!(d.ingest_frames([frame0, frame1]), 0);
        assert_eq!(unsafe { nsp_decoder_pop(p) }, 1);
        let mut view = unsafe { std::mem::zeroed::<View>() };
        assert_eq!(unsafe { nsp_decoder_front(p, &mut view) }, 1);
        assert_eq!(view.event_count, 0);
        assert_eq!(unsafe { nsp_decoder_pop(p) }, 1);

        // 2. Explicit reset clears pending future events.
        let frame_before_reset = synthetic_frame(2, 40, future_meta(128), 1.0, 0, ROption::RNone);
        assert_eq!(d.ingest_frames([frame_before_reset]), 0);
        assert!(!d.pending_events.is_empty());
        assert_eq!(unsafe { nsp_decoder_reset(p) }, 0);
        assert!(d.pending_events.is_empty());
        d.anchor = Some(0);
        let post0 = synthetic_frame(2, 40, RVec::new(), 1.0, 0, ROption::RNone);
        let post1 = synthetic_frame(2, 40, RVec::new(), 1.0, 0, ROption::RNone);
        assert_eq!(d.ingest_frames([post0, post1]), 0);
        assert_eq!(unsafe { nsp_decoder_pop(p) }, 1);
        assert_eq!(unsafe { nsp_decoder_front(p, &mut view) }, 1);
        assert_eq!(view.event_count, 0);
        assert_eq!(unsafe { nsp_decoder_pop(p) }, 1);

        // 3. Ingest error clears pending future events.
        let frame_before_err = synthetic_frame(2, 40, future_meta(128), 1.0, 0, ROption::RNone);
        assert_eq!(d.ingest_frames([frame_before_err]), 0);
        assert!(!d.pending_events.is_empty());
        let mut bad_frame = synthetic_frame(2, 40, RVec::new(), 1.0, 0, ROption::RNone);
        bad_frame.sampling_frequency = 0;
        assert_eq!(d.ingest_frames([bad_frame]), -3);
        assert!(d.pending_events.is_empty());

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

    #[test]
    fn drc_events_and_hold_flag_cross_ffi_with_absolute_sample_positions() {
        assert_eq!(std::mem::size_of::<DrcEvent>(), 16);
        let p = nsp_decoder_create(1);
        assert!(!p.is_null());
        let d = unsafe { &mut *p };
        d.anchor = Some(0);

        // Frame 0: 1536-sample E-AC-3 frame with 6 per-block DRC events.
        let mut block_events = RVec::new();
        for blk in 0..6u32 {
            block_events.push(RDrcEvent {
                sample_offset: blk * 256,
                gain: 0.25 + 0.125 * blk as f32,
                ramp_duration: 256,
            });
        }
        let mut f0 = synthetic_frame(2, 1536, RVec::new(), 0.875, 256, ROption::RSome(-24));
        f0.drc_events = block_events;

        // Frame 1: 40-sample TrueHD hold frame.
        let mut f1 = synthetic_frame(2, 40, RVec::new(), 0.5, 0, ROption::RSome(-27));
        f1.drc_hold = true;

        assert_eq!(d.ingest_frames([f0, f1]), 0);

        // Inspect Frame 0 via front and owned APIs.
        let mut ptr_front: *const DrcEvent = ptr::null();
        let mut count_front: u32 = 0;
        assert_eq!(
            unsafe { nsp_decoder_front_drc_events(p, &mut ptr_front, &mut count_front) },
            1
        );
        assert_eq!(count_front, 6);
        assert!(!ptr_front.is_null());
        let evs0 = unsafe { std::slice::from_raw_parts(ptr_front, count_front as usize) };
        for (blk, ev) in evs0.iter().enumerate() {
            assert_eq!(ev.sample_pos, (blk as u64) * 256);
            assert!((ev.gain - (0.25 + 0.125 * blk as f32)).abs() < 1e-6);
            assert_eq!(ev.ramp, 256);
        }

        let owned0 = unsafe { nsp_decoder_take(p) };
        assert!(!owned0.is_null());
        let mut ptr_owned: *const DrcEvent = ptr::null();
        let mut count_owned: u32 = 0;
        assert_eq!(
            unsafe { nsp_frame_drc_events(owned0, &mut ptr_owned, &mut count_owned) },
            1
        );
        assert_eq!(count_owned, 6);
        let mut loud0 = unsafe { std::mem::zeroed::<FrameLoudness>() };
        assert_eq!(unsafe { nsp_frame_loudness(owned0, &mut loud0) }, 1);
        assert_eq!(loud0.reserved, 0);
        assert_eq!(loud0.dialogue_level, -24);
        unsafe { nsp_frame_release(owned0) };

        // Inspect Frame 1 (hold frame): empty drc_events, LOUDNESS_FLAG_DRC_HOLD set.
        let mut loud1 = unsafe { std::mem::zeroed::<FrameLoudness>() };
        assert_eq!(unsafe { nsp_decoder_front_loudness(p, &mut loud1) }, 1);
        assert_eq!(loud1.reserved, LOUDNESS_FLAG_DRC_HOLD);
        assert_eq!(loud1.dialogue_level, -27);
        assert_eq!(
            unsafe { nsp_decoder_front_drc_events(p, &mut ptr_front, &mut count_front) },
            1
        );
        assert_eq!(count_front, 0);
        assert!(ptr_front.is_null());

        // Null pointer guards.
        assert_eq!(
            unsafe { nsp_decoder_front_drc_events(ptr::null(), &mut ptr_front, &mut count_front) },
            -1
        );
        assert_eq!(
            unsafe { nsp_frame_drc_events(ptr::null(), &mut ptr_owned, &mut count_owned) },
            -1
        );

        unsafe { nsp_decoder_destroy(p) };
    }

    // Valid TrueHD access unit (2 frames = 80 samples at 48 kHz), matching
    // `truehd::process::EXAMPLE_DATA`.
    const TRUEHD_EXAMPLE_AU: &[u8] = &[
        0x01, 0x10, 0x00, 0x01, 0x00, 0x23, 0x00, 0x45, 0x00, 0x16, 0x00, 0x19, 0x00, 0x11, 0x80,
        0x00, 0xF0, 0x2A, 0xFF, 0xAC, 0xF8, 0x72, 0x6F, 0xBA, 0x00, 0x00, 0x80, 0x01, 0xB7, 0x52,
        0x00, 0x00, 0x00, 0x00, 0x80, 0x80, 0x10, 0x14, 0x03, 0x80, 0x3F, 0x1F, 0xE3, 0x07, 0xE3,
        0x00, 0x52, 0x98, 0xB0, 0x18, 0x03, 0xF0, 0xF1, 0xEA, 0x00, 0x00, 0x01, 0x10, 0x00, 0x00,
        0x02, 0x09, 0x52, 0x80, 0x00, 0x00, 0x00, 0x02, 0xB4, 0x44, 0x01, 0xE8, 0xC4, 0x40, 0x88,
        0xD1, 0xFE, 0x91, 0x00, 0x63, 0x03, 0xE9, 0x18, 0x33, 0x86, 0x20, 0x68, 0xFF, 0xCB, 0x6E,
        0xDB, 0x6D, 0xB6, 0xDB, 0x6D, 0xB7, 0x80, 0x00, 0x64, 0xF9, 0x50, 0x0A, 0x00, 0x00, 0x70,
        0x07, 0x91, 0x40, 0x48, 0x00, 0x11, 0x3D, 0xDB, 0xEF, 0xF3, 0xDE, 0xD0, 0x00, 0xD5, 0x04,
    ];

    fn read_error(p: *const Decoder) -> String {
        let mut buf = [0u8; 256];
        let len = unsafe { nsp_decoder_error(p, buf.as_mut_ptr(), buf.len()) };
        let capped = len.min(buf.len() - 1);
        std::str::from_utf8(&buf[..capped]).unwrap().to_owned()
    }

    fn build_minimal_eac3_frame(fscod: u8) -> Vec<u8> {
        const FRAME_SIZE: usize = 256;
        let mut bits = Vec::new();
        let mut push_bits = |val: u32, count: usize| {
            for shift in (0..count).rev() {
                bits.push(((val >> shift) & 1) as u8);
            }
        };
        let frmsiz = ((FRAME_SIZE / 2) - 1) as u32;
        push_bits(0x0B77, 16); // syncword
        push_bits(0, 2); // strmtyp = Independent
        push_bits(0, 3); // substreamid = 0
        push_bits(frmsiz, 11);
        push_bits(u32::from(fscod), 2); // 0 = 48 kHz, 1 = 44.1 kHz
        push_bits(0, 2); // numblkscod = 0 (1 block = 256 samples)
        push_bits(2, 3); // acmod = 2 (2/0 stereo)
        push_bits(0, 1); // lfeon = false
        push_bits(16, 5); // bsid = 16 (E-AC-3)
        push_bits(31, 5); // dialnorm = -31 dB
        push_bits(0, 1); // compre = false
        push_bits(0, 1); // mixmdate = false
        push_bits(0, 1); // infomdate = false
        push_bits(0, 1); // convsync
        push_bits(0, 1); // addbsie = false
        push_bits(2, 2); // snroffststr = 2
        push_bits(0, 1); // transproce = false
        push_bits(0, 1); // blkswe = false
        push_bits(1, 1); // dithflage = true
        push_bits(0, 1); // bamode = false
        push_bits(0, 1); // frmfgaincode = false
        push_bits(0, 1); // dbaflde = false
        push_bits(0, 1); // skipflde = false
        push_bits(0, 1); // spxattene = false
        push_bits(0, 1); // cplinu[0] = false
        push_bits(3, 2); // expstr ch0 = D45
        push_bits(3, 2); // expstr ch1 = D45
        push_bits(0, 1); // convexpstre = false
        push_bits(0, 1); // dithflag[0] = false
        push_bits(0, 1); // dithflag[1] = false
        push_bits(0, 1); // dynrnge = false
        push_bits(0, 1); // spxinu = false
        for _ in 0..4 {
            push_bits(0, 1); // rematrix flags
        }
        push_bits(0, 6); // chbwcod[0] = 0 -> end_mantissa = 73
        push_bits(0, 6); // chbwcod[1] = 0
        for _ in 0..2 {
            push_bits(15, 4); // absexp = 15 (silent)
            for _ in 0..6 {
                push_bits(124, 7); // D45 groups for 73 mantissas
            }
            push_bits(0, 2); // gainrng
        }
        push_bits(1, 1); // snroffste = true
        push_bits(0, 6); // csnroffst = 0
        push_bits(0, 4); // fsnroffst[0] = 0
        push_bits(0, 4); // fsnroffst[1] = 0
        push_bits(0, 1); // convsnroffste = false

        let mut bytes = vec![0u8; FRAME_SIZE];
        for (i, &bit) in bits.iter().enumerate() {
            if bit != 0 {
                bytes[i / 8] |= 1 << (7 - (i % 8));
            }
        }
        bytes
    }

    #[test]
    fn truehd_decode_error_resets_pipeline_cursor_and_preserves_error() {
        let p = nsp_decoder_create(2);
        assert!(!p.is_null());
        let d = unsafe { &mut *p };

        // Decode a valid TrueHD packet first and drain its frames.
        assert_eq!(
            unsafe {
                nsp_decoder_push(
                    p,
                    TRUEHD_EXAMPLE_AU.as_ptr(),
                    TRUEHD_EXAMPLE_AU.len(),
                    1_000_000,
                )
            },
            0
        );
        assert_eq!(d.cursor, 80);
        assert_eq!(d.rate, 48_000);
        assert_eq!(d.anchor, Some(1_000_000));
        while unsafe { nsp_decoder_pop(p) } == 1 {}

        // Feed a multi-frame packet: valid TrueHD AU (advances internal total_samples)
        // followed by a corrupted TrueHD AU that triggers a strict parse error + reset.
        let mut bad_packet = TRUEHD_EXAMPLE_AU.to_vec();
        let mut corrupt_au = TRUEHD_EXAMPLE_AU.to_vec();
        corrupt_au[60] ^= 0xFF;
        bad_packet.extend_from_slice(&corrupt_au);

        assert_eq!(
            unsafe { nsp_decoder_push(p, bad_packet.as_ptr(), bad_packet.len(), 5_000_000) },
            -3
        );
        let err = read_error(p);
        assert!(!err.is_empty(), "expected non-empty error after -3");
        assert!(d.queue.is_empty());
        assert!(d.mapping.is_empty());
        assert!(d.pending_events.is_empty());
        assert_eq!(d.anchor, None);
        assert_eq!(d.cursor, 0);
        assert_eq!(d.rate, 0);
        assert_eq!(d.pipe.shared().total_samples, 0);

        // Next valid packet must re-anchor cleanly at sample 0 with no +80 offset.
        assert_eq!(
            unsafe {
                nsp_decoder_push(
                    p,
                    TRUEHD_EXAMPLE_AU.as_ptr(),
                    TRUEHD_EXAMPLE_AU.len(),
                    20_000_000,
                )
            },
            0
        );
        assert!(read_error(p).is_empty());
        let owned = unsafe { nsp_decoder_take(p) };
        assert!(!owned.is_null());
        let mut view = unsafe { std::mem::zeroed::<View>() };
        assert_eq!(unsafe { nsp_frame_view(owned, &mut view) }, 1);
        assert_eq!(unsafe { nsp_frame_start(owned) }, 0);
        assert_eq!(view.pts, 20_000_000);
        assert_eq!(view.rate, 48_000);
        assert_eq!(d.pipe.shared().total_samples, d.cursor);

        unsafe {
            nsp_frame_release(owned);
            nsp_decoder_destroy(p);
        }
    }

    #[test]
    fn eac3_decode_error_resets_pipeline_mapping_and_allows_rate_change() {
        let p = nsp_decoder_create(1);
        assert!(!p.is_null());
        let d = unsafe { &mut *p };

        let frame_48k = build_minimal_eac3_frame(0);
        let mut two_48k = frame_48k.clone();
        two_48k.extend_from_slice(&frame_48k);
        assert_eq!(
            unsafe { nsp_decoder_push(p, two_48k.as_ptr(), two_48k.len(), 1_000_000) },
            0
        );
        assert_eq!(d.rate, 48_000);
        assert_eq!(d.cursor, 256);
        assert_eq!(d.anchor, Some(1_000_000));
        while unsafe { nsp_decoder_pop(p) } == 1 {}

        // Simulate a pre-reset E-AC-3 JOC object mapping.
        d.mapping.insert(7, 2);

        // Push valid 48 kHz frames (advancing internal eac3_total_samples) followed by a
        // malformed syncframe with an invalid fscod/bsid that forces an E-AC-3 error + reset.
        let mut bad_packet = two_48k.clone();
        let mut invalid_eac3 = frame_48k.clone();
        invalid_eac3[4] |= 0xC0; // invalid fscod == 3 -> extractor/parse error
        invalid_eac3[5] = 0xFF; // invalid bsid
        bad_packet.extend_from_slice(&invalid_eac3);

        assert_eq!(
            unsafe { nsp_decoder_push(p, bad_packet.as_ptr(), bad_packet.len(), 5_000_000) },
            -3
        );
        let err = read_error(p);
        assert!(!err.is_empty(), "expected non-empty error after E-AC-3 -3");
        assert!(d.queue.is_empty());
        assert!(d.mapping.is_empty());
        assert!(d.pending_events.is_empty());
        assert_eq!(d.anchor, None);
        assert_eq!(d.cursor, 0);
        assert_eq!(d.rate, 0);

        // Post-reset E-AC-3 packets at 44.1 kHz must succeed without "mid-segment rate change"
        // and re-anchor cleanly at sample 0.
        let frame_44k = build_minimal_eac3_frame(1);
        let mut two_44k = frame_44k.clone();
        two_44k.extend_from_slice(&frame_44k);
        assert_eq!(
            unsafe { nsp_decoder_push(p, two_44k.as_ptr(), two_44k.len(), 50_000_000) },
            0
        );
        let owned = unsafe { nsp_decoder_take(p) };
        assert!(!owned.is_null());
        let mut view = unsafe { std::mem::zeroed::<View>() };
        assert_eq!(unsafe { nsp_frame_view(owned, &mut view) }, 1);
        assert_eq!(unsafe { nsp_frame_start(owned) }, 0);
        assert_eq!(view.pts, 50_000_000);
        assert_eq!(view.rate, 44_100);
        unsafe { nsp_frame_release(owned) };

        // Even with is_new_segment: false (as E-AC-3 always emits), pre-reset object
        // mappings must not leak onto post-reset Object channels.
        let mut post_obj = labeled_frame(
            &[RChannelLabel::L, RChannelLabel::R, RChannelLabel::Object],
            256,
            RVec::new(),
            false,
        );
        post_obj.sampling_frequency = 44_100;
        assert_eq!(d.ingest_frames([post_obj]), 0);
        assert_eq!(unsafe { nsp_decoder_front(p, &mut view) }, 1);
        assert_eq!(view.object_count, 0);

        unsafe { nsp_decoder_destroy(p) };
    }

    #[test]
    fn rejected_first_packet_clears_anchor_and_preserves_error() {
        let p = nsp_decoder_create(2);
        assert!(!p.is_null());
        let d = unsafe { &mut *p };
        assert_eq!(d.anchor, None);

        let mut corrupt_au = TRUEHD_EXAMPLE_AU.to_vec();
        corrupt_au[60] ^= 0xFF;
        assert_eq!(
            unsafe { nsp_decoder_push(p, corrupt_au.as_ptr(), corrupt_au.len(), 40_000_000) },
            -3
        );
        assert_eq!(d.anchor, None);
        assert!(!read_error(p).is_empty());

        assert_eq!(
            unsafe {
                nsp_decoder_push(
                    p,
                    TRUEHD_EXAMPLE_AU.as_ptr(),
                    TRUEHD_EXAMPLE_AU.len(),
                    80_000_000,
                )
            },
            0
        );
        let owned = unsafe { nsp_decoder_take(p) };
        assert!(!owned.is_null());
        let mut view = unsafe { std::mem::zeroed::<View>() };
        assert_eq!(unsafe { nsp_frame_view(owned, &mut view) }, 1);
        assert_eq!(unsafe { nsp_frame_start(owned) }, 0);
        assert_eq!(view.pts, 80_000_000);

        unsafe {
            nsp_frame_release(owned);
            nsp_decoder_destroy(p);
        }
    }

    #[test]
    fn mid_batch_ingest_validation_failure_resets_all_stream_state() {
        let p = nsp_decoder_create(2);
        assert!(!p.is_null());
        let d = unsafe { &mut *p };
        d.anchor = Some(10_000_000);

        let mut obj_channels = RVec::new();
        obj_channels.push(RObjectChannel { id: 10, channel: 2 });
        let mut future_gains = RVec::new();
        future_gains.push(RChannelGain {
            channel: 0,
            gain_db: -6,
        });
        let mut good_meta = RVec::new();
        good_meta.push(RMetadataFrame {
            events: RVec::new(),
            object_channels: obj_channels,
            channel_gains: future_gains,
            name_updates: RVec::new(),
            sample_pos: 120,
            ramp_duration: 0,
        });
        let good_frame = labeled_frame(
            &[RChannelLabel::L, RChannelLabel::R, RChannelLabel::Object],
            40,
            good_meta,
            false,
        );

        let mut bad_events = RVec::new();
        bad_events.push(REvent {
            id: 10,
            sample_pos: 40,
            has_pos: true,
            pos: [f64::NAN, 0.0, 0.0],
            gain_db: 0,
            size: [0.0; 3],
            ramp_duration: 0,
        });
        let mut bad_meta = RVec::new();
        bad_meta.push(RMetadataFrame {
            events: bad_events,
            object_channels: RVec::new(),
            channel_gains: RVec::new(),
            name_updates: RVec::new(),
            sample_pos: 40,
            ramp_duration: 0,
        });
        let bad_frame = labeled_frame(
            &[RChannelLabel::L, RChannelLabel::R, RChannelLabel::Object],
            40,
            bad_meta,
            false,
        );

        assert_eq!(d.ingest_frames([good_frame, bad_frame]), -3);
        let err = read_error(p);
        assert!(
            err.contains("nonfinite metadata"),
            "unexpected error: {err}"
        );
        assert!(d.queue.is_empty());
        assert!(d.mapping.is_empty());
        assert!(d.pending_events.is_empty());
        assert_eq!(d.anchor, None);
        assert_eq!(d.cursor, 0);
        assert_eq!(d.rate, 0);

        // Post-error recovery accepts a new sample rate and re-anchors cleanly.
        d.anchor = Some(90_000_000);
        let mut recovered = labeled_frame(
            &[RChannelLabel::L, RChannelLabel::R, RChannelLabel::Object],
            40,
            RVec::new(),
            false,
        );
        recovered.sampling_frequency = 44_100;
        assert_eq!(d.ingest_frames([recovered]), 0);
        let owned = unsafe { nsp_decoder_take(p) };
        assert!(!owned.is_null());
        let mut view = unsafe { std::mem::zeroed::<View>() };
        assert_eq!(unsafe { nsp_frame_view(owned, &mut view) }, 1);
        assert_eq!(unsafe { nsp_frame_start(owned) }, 0);
        assert_eq!(view.pts, 90_000_000);
        assert_eq!(view.rate, 44_100);
        assert_eq!(view.object_count, 0);
        assert_eq!(view.event_count, 0);

        unsafe {
            nsp_frame_release(owned);
            nsp_decoder_destroy(p);
        }
    }

    #[test]
    fn push_invalid_args_and_nonempty_queue_preserve_stream_state() {
        let p = nsp_decoder_create(2);
        assert!(!p.is_null());
        let d = unsafe { &mut *p };

        assert_eq!(
            unsafe {
                nsp_decoder_push(
                    p,
                    TRUEHD_EXAMPLE_AU.as_ptr(),
                    TRUEHD_EXAMPLE_AU.len(),
                    12_345_678,
                )
            },
            0
        );
        let queued = d.queue.len();
        assert!(queued > 0);
        assert_eq!(d.cursor, 80);
        assert_eq!(d.rate, 48_000);
        assert_eq!(d.anchor, Some(12_345_678));

        // -1 (invalid arguments) must not reset stream state.
        assert_eq!(unsafe { nsp_decoder_push(p, ptr::null(), 4, 0) }, -1);
        assert_eq!(
            unsafe { nsp_decoder_push(p, TRUEHD_EXAMPLE_AU.as_ptr(), 0, 0) },
            -1
        );
        assert_eq!(
            unsafe { nsp_decoder_push(p, TRUEHD_EXAMPLE_AU.as_ptr(), 65537, 0) },
            -1
        );
        assert_eq!(d.queue.len(), queued);
        assert_eq!(d.cursor, 80);
        assert_eq!(d.rate, 48_000);
        assert_eq!(d.anchor, Some(12_345_678));

        // -2 (queue not empty) must not reset stream state.
        assert_eq!(
            unsafe {
                nsp_decoder_push(
                    p,
                    TRUEHD_EXAMPLE_AU.as_ptr(),
                    TRUEHD_EXAMPLE_AU.len(),
                    99_000_000,
                )
            },
            -2
        );
        assert_eq!(d.queue.len(), queued);
        assert_eq!(d.cursor, 80);
        assert_eq!(d.rate, 48_000);
        assert_eq!(d.anchor, Some(12_345_678));

        unsafe { nsp_decoder_destroy(p) };
    }
}
